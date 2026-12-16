// The app-owned voice/audio player (app.voicePlayback), on a real
// AppController with the mock backend:
//   * a clip keeps its identity, play state and position through a room
//     switch, and holds audibility again afterwards;
//   * starting a second clip unloads the first, and a late fetch completion
//     for the first cannot take the player back;
//   * sign-out and account switch clear it, a redaction stops it;
//   * a timeline row rebuilt after the switch shows the live clip;
//   * auto-play-next follows the clip's OWN timeline, through a room switch;
//   * a call pauses the clip and its end resumes it; Space still reaches a
//     clip paused before a room switch; voice and file speeds are separate;
//   * an audio file's tags outlive its play; an idle row starts mid-clip;
//   * losing the audio output pauses with a privacy pause that only an
//     explicit resume clears, and the end of a call cannot override it;
//   * opt-in silence skipping and volume leveling act on voice messages
//     only, locally, and seek/clock stay in original media time;
//   * the popped-out player shows wherever the clip's row is not (Settings
//     included), the docked strip by default, and both choices persist.
//
// Sources are silent WAV files from a test resolver, so no homeserver and no
// audible output are involved. MediaBridge's own fetch path is covered by its
// own suite.

#include "app/AppController.h"
#include "app/SettingsManager.h"
#include "auth/AuthManager.h"
#include "matrix/MatrixClient.h"
#include "matrix/MockMatrixClient.h"
#include "media/MediaBridge.h"
#include "media/MediaPlaybackController.h"
#include "media/QtAudioGate.h"
#include "media/VoicePlaybackController.h"
#include "media/VoiceRecorder.h"
#include "models/TimelineModel.h"
#include "threads/ThreadController.h"
#include "calls/SfuCallController.h"
#include "storage/SecretStore.h"

#include <QFile>
#include <QJSValue>
#include <QHash>
#include <QAudioOutput>
#include <QMediaPlayer>
#include <QAudioDevice>
#include <QMediaDevices>
#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSettings>
#include <QTemporaryDir>
#include <QElapsedTimer>
#include <QtTest>

#include <cmath>

namespace {

inline QList<QVariantMap> paintedWaveBars(QQuickItem *wave)
{
    QVariant out;
    QMetaObject::invokeMethod(wave, "bars", Q_RETURN_ARG(QVariant, out));
    if (out.metaType() == QMetaType::fromType<QJSValue>())
        out = out.value<QJSValue>().toVariant();
    QList<QVariantMap> bars;
    for (QVariant bar : out.toList()) {
        if (bar.metaType() == QMetaType::fromType<QJSValue>())
            bar = bar.value<QJSValue>().toVariant();
        bars.append(bar.toMap());
    }
    return bars;
}

class FakeSecretStore final : public SecretStore
{
    Q_OBJECT

public:
    explicit FakeSecretStore(QObject *parent = nullptr) : SecretStore(parent) {}
    bool isSecure() const override { return true; }
    bool isAvailable() const override { return true; }
    QString backendName() const override { return QStringLiteral("test"); }
    bool storeSecret(const QString &userId, const QString &key,
                     const QString &value) override
    {
        m_values.insert(userId + QLatin1Char('/') + key, value);
        return true;
    }
    QString readSecret(const QString &userId,
                       const QString &key) const override
    {
        return m_values.value(userId + QLatin1Char('/') + key);
    }
    bool deleteSecret(const QString &userId, const QString &key) override
    {
        m_values.remove(userId + QLatin1Char('/') + key);
        return true;
    }
    bool clearAccountSecrets(const QString &userId) override
    {
        const QString prefix = userId + QLatin1Char('/');
        for (auto it = m_values.begin(); it != m_values.end();) {
            if (it.key().startsWith(prefix))
                it = m_values.erase(it);
            else
                ++it;
        }
        return true;
    }
    QString lastError() const override { return {}; }

private:
    QHash<QString, QString> m_values;
};

class FakeRecorder final : public VoiceRecorder
{
public:
    bool isRecording = false;
    bool recording() const override { return isRecording; }
    bool processing() const override { return false; }
    bool start() override
    {
        if (isRecording)
            return false;
        isRecording = true;
        return true;
    }
    void cancel() override { isRecording = false; }
    void stop() override
    {
        if (!isRecording)
            return;
        isRecording = false;
        Q_EMIT ready(QString(), QString(), 0, {});
    }
};

const QString kAlice = QStringLiteral("@alice:one.example");
const QString kBob = QStringLiteral("@bob:two.example");
const QString kRoomA = QStringLiteral("!a:one.example");
const QString kRoomB = QStringLiteral("!b:one.example");

bool writeSilentWav(const QString &path, int seconds)
{
    const quint32 rate = 8000;
    const quint32 dataBytes = rate * 2 * quint32(seconds);
    QByteArray out;
    QDataStream s(&out, QIODevice::WriteOnly);
    s.setByteOrder(QDataStream::LittleEndian);
    s.writeRawData("RIFF", 4);
    s << quint32(36 + dataBytes);
    s.writeRawData("WAVE", 4);
    s.writeRawData("fmt ", 4);
    s << quint32(16) << quint16(1) << quint16(1) << rate << (rate * 2)
      << quint16(2) << quint16(16);
    s.writeRawData("data", 4);
    s << dataBytes;
    out.append(QByteArray(int(dataBytes), '\0'));
    QFile f(path);
    return f.open(QIODevice::WriteOnly) && f.write(out) == out.size();
}

bool writeTaggedWav(const QString &path, int seconds, const QByteArray &title,
                    const QByteArray &artist)
{
    const quint32 rate = 8000;
    const quint32 dataBytes = rate * 2 * quint32(seconds);
    const auto chunk = [](const char *id, QByteArray text) {
        text.append('\0');
        if (text.size() % 2)
            text.append('\0');
        QByteArray out(id, 4);
        QDataStream s(&out, QIODevice::Append);
        s.setByteOrder(QDataStream::LittleEndian);
        s << quint32(text.size());
        out.append(text);
        return out;
    };
    QByteArray info("INFO");
    info.append(chunk("INAM", title));
    info.append(chunk("IART", artist));
    QByteArray list("LIST");
    {
        QDataStream s(&list, QIODevice::Append);
        s.setByteOrder(QDataStream::LittleEndian);
        s << quint32(info.size());
    }
    list.append(info);
    QByteArray body;
    QDataStream s(&body, QIODevice::WriteOnly);
    s.setByteOrder(QDataStream::LittleEndian);
    s.writeRawData("WAVE", 4);
    s.writeRawData("fmt ", 4);
    s << quint32(16) << quint16(1) << quint16(1) << rate << (rate * 2)
      << quint16(2) << quint16(16);
    s.writeRawData(list.constData(), int(list.size()));
    s.writeRawData("data", 4);
    s << dataBytes;
    body.append(QByteArray(int(dataBytes), '\0'));
    QByteArray out("RIFF");
    {
        QDataStream h(&out, QIODevice::Append);
        h.setByteOrder(QDataStream::LittleEndian);
        h << quint32(body.size());
    }
    out.append(body);
    QFile f(path);
    return f.open(QIODevice::WriteOnly) && f.write(out) == out.size();
}

bool writeToneWav(const QString &path,
                  const QList<QPair<qreal, qreal>> &segments)
{
    const quint32 rate = 8000;
    quint32 dataBytes = 0;
    for (const auto &segment : segments)
        dataBytes += 2 * quint32(segment.second * rate);
    QByteArray out;
    QDataStream s(&out, QIODevice::WriteOnly);
    s.setByteOrder(QDataStream::LittleEndian);
    s.writeRawData("RIFF", 4);
    s << quint32(36 + dataBytes);
    s.writeRawData("WAVE", 4);
    s.writeRawData("fmt ", 4);
    s << quint32(16) << quint16(1) << quint16(1) << rate << (rate * 2)
      << quint16(2) << quint16(16);
    s.writeRawData("data", 4);
    s << dataBytes;
    for (const auto &segment : segments) {
        const quint32 count = quint32(segment.second * rate);
        for (quint32 i = 0; i < count; ++i) {
            const qreal sample =
                segment.first * std::sin(2.0 * 3.14159265358979323846
                                         * 440.0 * qreal(i) / qreal(rate));
            s << qint16(qBound(-1.0, sample, 1.0) * 32767.0);
        }
    }
    QFile f(path);
    return f.open(QIODevice::WriteOnly) && f.write(out) == out.size();
}

QVariantMap voiceMeta(const QString &sender)
{
    return { { QStringLiteral("senderName"), sender },
             { QStringLiteral("isVoice"), true } };
}

TimelineEvent voiceEvent(const QString &room, const QString &id,
                         const QString &mediaKey, bool voice = true)
{
    TimelineEvent e;
    e.type = TimelineEvent::Audio;
    e.roomId = room;
    e.eventId = id;
    e.sender = QStringLiteral("@alice:mock.local");
    e.body = QStringLiteral("clip.ogg");
    e.mediaKey = mediaKey;
    e.mediaSourceAvailable = true;
    e.mediaIsVoice = voice;
    return e;
}

TimelineEvent plainEvent(const QString &room, const QString &id,
                         TimelineEvent::Type type)
{
    TimelineEvent e;
    e.type = type;
    e.roomId = room;
    e.eventId = id;
    e.sender = QStringLiteral("@alice:mock.local");
    e.body = QStringLiteral("x");
    return e;
}

}

class VoicePlaybackTest : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_configHome;
    QTemporaryDir m_dataHome;
    QTemporaryDir m_media;
    QString m_clipOne;
    QString m_clipTwo;
    // Speech, two seconds of silence, speech: the silence-skip fixture.
    QString m_gapClip;
    // A quiet recording for the volume-leveling fixture.
    QString m_quietClip;

    void installSources(VoicePlaybackController *vp)
    {
        const QString one = QUrl::fromLocalFile(m_clipOne).toString();
        const QString two = QUrl::fromLocalFile(m_clipTwo).toString();
        vp->setSourceResolverForTest([one, two](const QString &mediaKey) {
            if (mediaKey == QLatin1String("mk-one"))
                return one;
            if (mediaKey == QLatin1String("mk-two"))
                return two;
            return QString();
        });
    }

    static void signIn(AppController &app, FakeSecretStore &secrets)
    {
        app.settings()->setSecretStore(&secrets);
        app.settings()->saveSession(QStringLiteral("https://one.example"),
                                    kAlice, QStringLiteral("ALICEDEV"),
                                    QStringLiteral("alice-token-fixture"));
        app.settings()->saveSession(QStringLiteral("https://two.example"),
                                    kBob, QStringLiteral("BOBDEV"),
                                    QStringLiteral("bob-token-fixture"));
        app.switchToAccount(kAlice);
        QTRY_VERIFY(!app.accountSwitching());
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        QVERIFY(m_dataHome.isValid());
        QVERIFY(m_media.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
        QCoreApplication::setOrganizationName(
            QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("voice-playback-test"));
        m_clipOne = m_media.filePath(QStringLiteral("one.wav"));
        m_clipTwo = m_media.filePath(QStringLiteral("two.wav"));
        QVERIFY(writeSilentWav(m_clipOne, 4));
        QVERIFY(writeSilentWav(m_clipTwo, 4));
        m_gapClip = m_media.filePath(QStringLiteral("gap.wav"));
        QVERIFY(writeToneWav(m_gapClip, {
            { 0.04, 0.4 }, { 0.0, 2.0 }, { 0.04, 1.6 } }));
        m_quietClip = m_media.filePath(QStringLiteral("quiet.wav"));
        QVERIFY(writeToneWav(m_quietClip, { { 0.03, 3.0 } }));
    }

    void init()
    {
        QSettings settings;
        settings.clear();
        settings.sync();
    }

    void aClipSurvivesARoomSwitchWithItsPosition()
    {
        AppController app(AppController::MockBackend);
        auto *vp = app.voicePlayback();
        QVERIFY(vp);
        installSources(vp);

        app.setCurrentRoomId(kRoomA);
        vp->play(QStringLiteral("$one"), kRoomA, QStringLiteral("mk-one"),
                 voiceMeta(QStringLiteral("Alice")));
        QVERIFY(vp->active());
        QVERIFY(vp->loaded());
        QTRY_VERIFY_WITH_TIMEOUT(vp->duration() > 3000, 5000);
        vp->pause();
        QTRY_VERIFY(!vp->playing());
        QTRY_VERIFY(vp->seekable());
        vp->seek(1500);
        QTRY_VERIFY(qAbs(vp->position() - 1500) < 100);
        const qint64 before = vp->position();

        app.setCurrentRoomId(kRoomB);
        QCoreApplication::processEvents();
        QVERIFY2(vp->active(), "the room switch unloaded the clip");
        QCOMPARE(vp->eventId(), QStringLiteral("$one"));
        QCOMPARE(vp->roomId(), kRoomA);
        QCOMPARE(vp->senderName(), QStringLiteral("Alice"));
        QVERIFY(vp->loaded());
        QVERIFY2(qAbs(vp->position() - before) < 100,
                 qPrintable(QStringLiteral("position %1 after the switch, %2 "
                                           "before")
                                .arg(vp->position()).arg(before)));
        QVERIFY(!vp->playing());

        vp->resume();
        QTRY_VERIFY(vp->playing());
        app.setCurrentRoomId(kRoomA);
        QCoreApplication::processEvents();
        QVERIFY(vp->playing());
        QCOMPARE(app.playback()->audibleOwner(), vp->ownerKey());
        vp->stop();
    }

    void aFinishedVoiceMessageStartsTheNextOne()
    {
        AppController app(AppController::MockBackend);
        FakeSecretStore secrets;
        signIn(app, secrets);
        auto *vp = app.voicePlayback();
        installSources(vp);
        auto *client = app.findChild<MatrixClient *>();
        QVERIFY(client);
        const QString general = QStringLiteral("!general:mock.local");
        app.setCurrentRoomId(general);
        TimelineModel *tl = app.timeline();
        QTRY_VERIFY(tl->rowCount() > 4);

        Q_EMIT client->eventAppended(general,
            voiceEvent(general, QStringLiteral("$v1"), QStringLiteral("mk-one")));
        Q_EMIT client->eventAppended(general,
            plainEvent(general, QStringLiteral("$state"),
                       TimelineEvent::StateChange));
        Q_EMIT client->eventAppended(general,
            voiceEvent(general, QStringLiteral("$v2"), QStringLiteral("mk-two")));
        Q_EMIT client->eventAppended(general,
            plainEvent(general, QStringLiteral("$text"),
                       TimelineEvent::TextMessage));
        Q_EMIT client->eventAppended(general,
            voiceEvent(general, QStringLiteral("$v3"), QStringLiteral("mk-one")));
        Q_EMIT client->eventAppended(general,
            voiceEvent(general, QStringLiteral("$file"),
                       QStringLiteral("mk-two"),false));

        QCOMPARE(tl->nextVoiceMessage(general, QStringLiteral("$v1"))
                     .value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$v2"));
        QVERIFY(tl->nextVoiceMessage(general, QStringLiteral("$v2")).isEmpty());
        QVERIFY(tl->nextVoiceMessage(general, QStringLiteral("$v3")).isEmpty());
        QVERIFY(tl->nextVoiceMessage(QStringLiteral("!devs:mock.local"),
                                     QStringLiteral("$v1")).isEmpty());
        QVERIFY(tl->nextVoiceMessage(general, QStringLiteral("$gone")).isEmpty());

        app.settings()->setVoicePlaybackRate(1.5);
        vp->play(QStringLiteral("$v1"), general, QStringLiteral("mk-one"),
                 voiceMeta(QStringLiteral("A")));
        QVERIFY(vp->player());
        Q_EMIT vp->player()->mediaStatusChanged(QMediaPlayer::EndOfMedia);
        QTRY_COMPARE(vp->eventId(), QStringLiteral("$v2"));
        QVERIFY(vp->isVoice());
        QCOMPARE(vp->rate(), 1.5);
        QCOMPARE(vp->player()->playbackRate(), 1.5);

        Q_EMIT vp->player()->mediaStatusChanged(QMediaPlayer::EndOfMedia);
        QTRY_VERIFY(!vp->active());
    }

    void aPartlyHeardVoiceMessageResumesWhereItWasLeft()
    {
        AppController app(AppController::MockBackend);
        auto *vp = app.voicePlayback();
        installSources(vp);
        vp->play(QStringLiteral("$one"), kRoomA, QStringLiteral("mk-one"),
                 voiceMeta(QStringLiteral("Alice")));
        QTRY_VERIFY_WITH_TIMEOUT(vp->duration() > 3000, 5000);
        vp->pause();
        QTRY_VERIFY(!vp->playing());
        QTRY_VERIFY(vp->seekable());
        vp->seek(2500);
        QTRY_VERIFY(qAbs(vp->position() - 2500) < 100);

        vp->play(QStringLiteral("$two"), kRoomA, QStringLiteral("mk-two"),
                 voiceMeta(QStringLiteral("Bob")));
        QTRY_VERIFY_WITH_TIMEOUT(vp->isCurrent(QStringLiteral("$two"))
                                     && vp->playing(),
                                 5000);
        QTest::qWait(800);
        QVERIFY2(vp->position() < 2000,
                 qPrintable(QStringLiteral("the next clip inherited the "
                                           "previous position: ")
                            + QString::number(vp->position())));
        vp->play(QStringLiteral("$one"), kRoomA, QStringLiteral("mk-one"),
                 voiceMeta(QStringLiteral("Alice")));
        QTRY_VERIFY_WITH_TIMEOUT(vp->isCurrent(QStringLiteral("$one"))
                                     && vp->playing(),
                                 5000);
        QTest::qWait(800);
        QVERIFY2(vp->position() > 2200,
                 qPrintable(QStringLiteral("the clip restarted at ")
                            + QString::number(vp->position())));
        vp->stop();
    }

    void aFinishedVoiceMessageDoesNotResume()
    {
        AppController app(AppController::MockBackend);
        auto *vp = app.voicePlayback();
        installSources(vp);
        vp->play(QStringLiteral("$one"), kRoomA, QStringLiteral("mk-one"),
                 voiceMeta(QStringLiteral("Alice")));
        QTRY_VERIFY_WITH_TIMEOUT(vp->duration() > 3000, 5000);
        vp->pause();
        QTRY_VERIFY(!vp->playing());
        QTRY_VERIFY(vp->seekable());
        vp->seek(2500);
        QTRY_VERIFY(qAbs(vp->position() - 2500) < 100);

        Q_EMIT vp->player()->mediaStatusChanged(QMediaPlayer::EndOfMedia);
        QTRY_VERIFY(!vp->active());
        vp->play(QStringLiteral("$one"), kRoomA, QStringLiteral("mk-one"),
                 voiceMeta(QStringLiteral("Alice")));
        QTRY_VERIFY_WITH_TIMEOUT(vp->isCurrent(QStringLiteral("$one"))
                                     && vp->playing(),
                                 5000);
        QTest::qWait(800);
        QVERIFY2(vp->position() < 2000,
                 qPrintable(QStringLiteral("a finished clip resumed at ")
                            + QString::number(vp->position())));
        vp->stop();
    }

    void anExplicitStartBeatsTheRememberedVoicePosition()
    {
        AppController app(AppController::MockBackend);
        auto *vp = app.voicePlayback();
        installSources(vp);
        vp->play(QStringLiteral("$one"), kRoomA, QStringLiteral("mk-one"),
                 voiceMeta(QStringLiteral("Alice")));
        QTRY_VERIFY_WITH_TIMEOUT(vp->duration() > 3000, 5000);
        vp->pause();
        QTRY_VERIFY(!vp->playing());
        QTRY_VERIFY(vp->seekable());
        vp->seek(2500);
        QTRY_VERIFY(qAbs(vp->position() - 2500) < 100);

        vp->play(QStringLiteral("$two"), kRoomA, QStringLiteral("mk-two"),
                 voiceMeta(QStringLiteral("Bob")));
        QTRY_VERIFY_WITH_TIMEOUT(vp->isCurrent(QStringLiteral("$two"))
                                     && vp->seekable(),
                                 5000);
        QVariantMap meta = voiceMeta(QStringLiteral("Alice"));
        meta.insert(QStringLiteral("startAtMs"), 1000);
        vp->play(QStringLiteral("$one"), kRoomA, QStringLiteral("mk-one"), meta);
        QTRY_VERIFY_WITH_TIMEOUT(vp->isCurrent(QStringLiteral("$one"))
                                     && vp->playing(),
                                 5000);
        QTest::qWait(800);
        QVERIFY2(vp->position() > 1200 && vp->position() < 2600,
                 qPrintable(QString::number(vp->position())));

        vp->play(QStringLiteral("$two"), kRoomA, QStringLiteral("mk-two"),
                 voiceMeta(QStringLiteral("Bob")));
        QTRY_VERIFY_WITH_TIMEOUT(vp->isCurrent(QStringLiteral("$two"))
                                     && vp->playing(),
                                 5000);
        meta.insert(QStringLiteral("startAtMs"), 0);
        vp->play(QStringLiteral("$one"), kRoomA, QStringLiteral("mk-one"), meta);
        QTRY_VERIFY_WITH_TIMEOUT(vp->isCurrent(QStringLiteral("$one"))
                                     && vp->playing(),
                                 5000);
        QTest::qWait(800);
        QVERIFY2(vp->position() < 2000,
                 qPrintable(QStringLiteral("an explicit start at 0 resumed at ")
                            + QString::number(vp->position())));
        vp->stop();
    }

    void anAccountSwitchForgetsRememberedVoicePositions()
    {
        AppController app(AppController::MockBackend);
        FakeSecretStore secrets;
        signIn(app, secrets);
        auto *vp = app.voicePlayback();
        installSources(vp);
        vp->play(QStringLiteral("$one"), kRoomA, QStringLiteral("mk-one"),
                 voiceMeta(QStringLiteral("Alice")));
        QTRY_VERIFY_WITH_TIMEOUT(vp->duration() > 3000, 5000);
        vp->pause();
        QTRY_VERIFY(!vp->playing());
        QTRY_VERIFY(vp->seekable());
        vp->seek(2500);
        QTRY_VERIFY(qAbs(vp->position() - 2500) < 100);

        app.switchToAccount(kBob);
        QTRY_VERIFY(!app.accountSwitching());
        QVERIFY2(!vp->active(), "the clip survived an account switch");
        vp->play(QStringLiteral("$one"), kRoomA, QStringLiteral("mk-one"),
                 voiceMeta(QStringLiteral("Bob")));
        QTRY_VERIFY_WITH_TIMEOUT(vp->isCurrent(QStringLiteral("$one"))
                                     && vp->playing(),
                                 5000);
        QTest::qWait(800);
        QVERIFY2(vp->position() < 2000,
                 qPrintable(QStringLiteral("the previous account's position "
                                           "survived: ")
                            + QString::number(vp->position())));
        vp->stop();
    }

    void anUnplayableClipInTheChainIsSkipped()
    {
        AppController app(AppController::MockBackend);
        FakeSecretStore secrets;
        signIn(app, secrets);
        auto *vp = app.voicePlayback();
        installSources(vp);
        auto *client = app.findChild<MatrixClient *>();
        QVERIFY(client);
        const QString general = QStringLiteral("!general:mock.local");
        app.setCurrentRoomId(general);
        QTRY_VERIFY(app.timeline()->rowCount() > 4);
        const auto append = [&](const TimelineEvent &e) {
            Q_EMIT client->eventAppended(general, e);
        };
        append(voiceEvent(general, QStringLiteral("$v1"), QStringLiteral("mk-one")));
        append(voiceEvent(general, QStringLiteral("$bad"), QStringLiteral("mk-bad")));
        append(voiceEvent(general, QStringLiteral("$v2"), QStringLiteral("mk-two")));
        append(plainEvent(general, QStringLiteral("$text"),
                          TimelineEvent::TextMessage));
        append(voiceEvent(general, QStringLiteral("$w1"), QStringLiteral("mk-one")));
        for (int i = 1; i <= 4; ++i)
            append(voiceEvent(general, QStringLiteral("$b%1").arg(i),
                              QStringLiteral("mk-b%1").arg(i)));
        append(voiceEvent(general, QStringLiteral("$w2"), QStringLiteral("mk-two")));
        append(plainEvent(general, QStringLiteral("$text2"),
                          TimelineEvent::TextMessage));
        append(voiceEvent(general, QStringLiteral("$c1"), QStringLiteral("mk-one")));
        append(voiceEvent(general, QStringLiteral("$c2"), QStringLiteral("mk-c2")));
        append(voiceEvent(general, QStringLiteral("$c3"), QStringLiteral("mk-two")));
        const auto failCurrent = [vp] {
            Q_EMIT vp->player()->mediaStatusChanged(QMediaPlayer::InvalidMedia);
        };

        vp->play(QStringLiteral("$v1"), general, QStringLiteral("mk-one"),
                 voiceMeta(QStringLiteral("A")));
        QVERIFY(vp->player());
        Q_EMIT vp->player()->mediaStatusChanged(QMediaPlayer::EndOfMedia);
        QTRY_COMPARE(vp->eventId(), QStringLiteral("$bad"));
        failCurrent();
        QTRY_COMPARE(vp->eventId(), QStringLiteral("$v2"));
        Q_EMIT vp->player()->mediaStatusChanged(QMediaPlayer::EndOfMedia);
        QTRY_VERIFY(!vp->active());

        vp->play(QStringLiteral("$bad"), general, QStringLiteral("mk-bad"),
                 voiceMeta(QStringLiteral("A")));
        failCurrent();
        QTest::qWait(100);
        QCOMPARE(vp->eventId(), QStringLiteral("$bad"));
        QCOMPARE(vp->fetchState(), QStringLiteral("failed"));

        vp->play(QStringLiteral("$w1"), general, QStringLiteral("mk-one"),
                 voiceMeta(QStringLiteral("A")));
        Q_EMIT vp->player()->mediaStatusChanged(QMediaPlayer::EndOfMedia);
        QTRY_COMPARE(vp->eventId(), QStringLiteral("$b1"));
        for (int i = 2; i <= 4; ++i) {
            failCurrent();
            QTRY_COMPARE(vp->eventId(), QStringLiteral("$b%1").arg(i));
        }
        failCurrent();
        QTest::qWait(100);
        QCOMPARE(vp->eventId(), QStringLiteral("$b4"));
        QCOMPARE(vp->fetchState(), QStringLiteral("failed"));

        vp->play(QStringLiteral("$c1"), general, QStringLiteral("mk-one"),
                 voiceMeta(QStringLiteral("A")));
        Q_EMIT vp->player()->mediaStatusChanged(QMediaPlayer::EndOfMedia);
        QTRY_COMPARE(vp->eventId(), QStringLiteral("$c2"));
        vp->stop();
        vp->play(QStringLiteral("$c2"), general, QStringLiteral("mk-c2"),
                 voiceMeta(QStringLiteral("A")));
        failCurrent();
        QTest::qWait(100);
        QCOMPARE(vp->eventId(), QStringLiteral("$c2"));
        QCOMPARE(vp->fetchState(), QStringLiteral("failed"));
        vp->stop();
    }

    void aFetchFailureSaysWhyAndAPermanentOneIsNotRetried()
    {
        AppController app(AppController::MockBackend);
        FakeSecretStore secrets;
        signIn(app, secrets);
        auto *vp = app.voicePlayback();
        auto *bridge = app.mediaBridge();
        QVERIFY(vp && bridge);
        installSources(vp);

        vp->play(QStringLiteral("$missing"), kRoomA,
                 QStringLiteral("mk-missing"),
                 voiceMeta(QStringLiteral("Alice")));
        QCOMPARE(vp->fetchState(), QStringLiteral("fetching"));
        Q_EMIT bridge->mediaFetchFailed(QStringLiteral("full:mk-missing"),
                                        QStringLiteral("not_found"));
        QCOMPARE(vp->fetchState(), QStringLiteral("failed"));
        QCOMPARE(vp->property("failureReason").toString(),
                 QStringLiteral("unavailable"));
        QCOMPARE(vp->property("failureRetryable").toBool(), false);
        vp->togglePlayPause();
        QCOMPARE(vp->fetchState(), QStringLiteral("failed"));

        vp->play(QStringLiteral("$slow"), kRoomA, QStringLiteral("mk-slow"),
                 voiceMeta(QStringLiteral("Alice")));
        QCOMPARE(vp->fetchState(), QStringLiteral("fetching"));
        Q_EMIT bridge->mediaFetchFailed(QStringLiteral("full:mk-slow"),
                                        QStringLiteral("timeout"));
        QCOMPARE(vp->property("failureReason").toString(),
                 QStringLiteral("network"));
        QCOMPARE(vp->property("failureRetryable").toBool(), true);
        vp->togglePlayPause();
        QCOMPARE(vp->fetchState(), QStringLiteral("fetching"));

        vp->play(QStringLiteral("$gone"), kRoomA, QStringLiteral("mk-gone"),
                 voiceMeta(QStringLiteral("Alice")));
        QCOMPARE(vp->fetchState(), QStringLiteral("fetching"));
        Q_EMIT bridge->mediaFetchFailed(QStringLiteral("full:mk-gone"),
                                        QStringLiteral("unavailable"));
        QCOMPARE(vp->property("failureReason").toString(),
                 QStringLiteral("resource"));
        QCOMPARE(vp->property("failureRetryable").toBool(), true);

        // A category this build does not know must stay recoverable, not stuck.
        vp->play(QStringLiteral("$unknown"), kRoomA,
                 QStringLiteral("mk-unknown"), voiceMeta(QStringLiteral("Alice")));
        QCOMPARE(vp->fetchState(), QStringLiteral("fetching"));
        Q_EMIT bridge->mediaFetchFailed(QStringLiteral("full:mk-unknown"),
                                        QStringLiteral("unknown"));
        QCOMPARE(vp->property("failureReason").toString(),
                 QStringLiteral("failed"));
        QCOMPARE(vp->property("failureRetryable").toBool(), true);
        vp->togglePlayPause();
        QCOMPARE(vp->fetchState(), QStringLiteral("fetching"));

        vp->play(QStringLiteral("$empty"), kRoomA,
                 QStringLiteral("mk-empty"), voiceMeta(QStringLiteral("Alice")));
        QCOMPARE(vp->fetchState(), QStringLiteral("fetching"));
        Q_EMIT bridge->mediaFetchFailed(QStringLiteral("full:mk-empty"),
                                        QString());
        QCOMPARE(vp->property("failureReason").toString(),
                 QStringLiteral("failed"));
        QCOMPARE(vp->property("failureRetryable").toBool(), true);
        vp->togglePlayPause();
        QCOMPARE(vp->fetchState(), QStringLiteral("fetching"));

        vp->play(QStringLiteral("$unrecognized"), kRoomA,
                 QStringLiteral("mk-unrecognized"),
                 voiceMeta(QStringLiteral("Alice")));
        QCOMPARE(vp->fetchState(), QStringLiteral("fetching"));
        Q_EMIT bridge->mediaFetchFailed(QStringLiteral("full:mk-unrecognized"),
                                        QStringLiteral("unrecognized"));
        QCOMPARE(vp->property("failureReason").toString(),
                 QStringLiteral("network"));
        QCOMPARE(vp->property("failureRetryable").toBool(), true);

        vp->play(QStringLiteral("$refused"), kRoomA,
                 QStringLiteral("mk-refused"), voiceMeta(QStringLiteral("Alice")));
        QCOMPARE(vp->fetchState(), QStringLiteral("fetching"));
        Q_EMIT bridge->mediaFetchFailed(QStringLiteral("full:mk-refused"),
                                        QStringLiteral("rejected"));
        QCOMPARE(vp->property("failureReason").toString(),
                 QStringLiteral("refused"));
        QCOMPARE(vp->property("failureRetryable").toBool(), false);
    }

    void aLocalDecodeFailureIsReportedAsAFormatProblem()
    {
        AppController app(AppController::MockBackend);
        FakeSecretStore secrets;
        signIn(app, secrets);
        auto *vp = app.voicePlayback();
        QVERIFY(vp);
        installSources(vp);
        app.setCurrentRoomId(kRoomA);

        vp->play(QStringLiteral("$bad-format"), kRoomA,
                 QStringLiteral("mk-one"), voiceMeta(QStringLiteral("Alice")));
        QVERIFY(vp->active());
        QVERIFY(vp->player());
        Q_EMIT vp->player()->errorOccurred(QMediaPlayer::FormatError,
                                           QStringLiteral("cannot decode"));
        QCOMPARE(vp->fetchState(), QStringLiteral("failed"));
        QCOMPARE(vp->property("failureReason").toString(), QStringLiteral("format"));
        QCOMPARE(vp->property("failureRetryable").toBool(), false);
        vp->stop();
    }

    void onlyANaturalEndOfAVoiceMessageAdvances()
    {
        AppController app(AppController::MockBackend);
        FakeSecretStore secrets;
        signIn(app, secrets);
        auto *vp = app.voicePlayback();
        installSources(vp);
        auto *client = app.findChild<MatrixClient *>();
        QVERIFY(client);
        const QString general = QStringLiteral("!general:mock.local");
        app.setCurrentRoomId(general);
        QTRY_VERIFY(app.timeline()->rowCount() > 4);
        Q_EMIT client->eventAppended(general,
            voiceEvent(general, QStringLiteral("$v1"), QStringLiteral("mk-one")));
        Q_EMIT client->eventAppended(general,
            voiceEvent(general, QStringLiteral("$v2"), QStringLiteral("mk-two")));

        vp->play(QStringLiteral("$v1"), general, QStringLiteral("mk-one"),
                 voiceMeta(QStringLiteral("A")));
        vp->pause();
        QTest::qWait(50);
        QCOMPARE(vp->eventId(), QStringLiteral("$v1"));
        vp->stop();
        QTest::qWait(50);
        QVERIFY(!vp->active());

        Q_EMIT vp->clipFinished(QStringLiteral("$v1"), general, QString(), false);
        Q_EMIT vp->clipFinished(QStringLiteral("$v1"), general,
                                QStringLiteral("$root"), true);
        QVERIFY(!vp->active());

        Q_EMIT vp->clipFinished(QStringLiteral("$v1"), general, QString(), true);
        QCOMPARE(vp->eventId(), QStringLiteral("$v2"));
    }

    // The clip auto-play-next would start is prefetched: one at a time, it
    // follows the playing clip, and goes when the clip stops or the room
    // changes. (Whether MediaBridge actually fetches needs a homeserver; the
    // mock bridge is unsupported, so this pins the decision, not the bytes.)
    void theNextVoiceMessageIsPrefetchedAndDroppedWithTheClip()
    {
        AppController app(AppController::MockBackend);
        FakeSecretStore secrets;
        signIn(app, secrets);
        auto *vp = app.voicePlayback();
        installSources(vp);
        auto *client = app.findChild<MatrixClient *>();
        QVERIFY(client);
        const QString general = QStringLiteral("!general:mock.local");
        app.setCurrentRoomId(general);
        QTRY_VERIFY(app.timeline()->rowCount() > 4);
        Q_EMIT client->eventAppended(general,
            voiceEvent(general, QStringLiteral("$v1"), QStringLiteral("mk-one")));
        Q_EMIT client->eventAppended(general,
            voiceEvent(general, QStringLiteral("$v2"), QStringLiteral("mk-two")));
        Q_EMIT client->eventAppended(general,
            plainEvent(general, QStringLiteral("$text"),
                       TimelineEvent::TextMessage));

        QVERIFY(app.voicePrefetchKey().isEmpty());
        vp->play(QStringLiteral("$v1"), general, QStringLiteral("mk-one"),
                 voiceMeta(QStringLiteral("A")));
        QTRY_COMPARE(app.voicePrefetchKey(), QStringLiteral("mk-two"));
        vp->play(QStringLiteral("$v2"), general, QStringLiteral("mk-two"),
                 voiceMeta(QStringLiteral("A")));
        QTRY_VERIFY(app.voicePrefetchKey().isEmpty());
        vp->play(QStringLiteral("$v1"), general, QStringLiteral("mk-one"),
                 voiceMeta(QStringLiteral("A")));
        QTRY_COMPARE(app.voicePrefetchKey(), QStringLiteral("mk-two"));
        vp->stop();
        QTRY_VERIFY(app.voicePrefetchKey().isEmpty());
        vp->play(QStringLiteral("$v1"), general, QStringLiteral("mk-one"),
                 voiceMeta(QStringLiteral("A")));
        QTRY_COMPARE(app.voicePrefetchKey(), QStringLiteral("mk-two"));
        app.setCurrentRoomId(QStringLiteral("!devs:mock.local"));
        QTest::qWait(100);
        QCOMPARE(app.voicePrefetchKey(), QStringLiteral("mk-two"));
        vp->stop();
        app.setCurrentRoomId(general);
        vp->play(QStringLiteral("$t1"), general, QStringLiteral("mk-one"),
                 { { QStringLiteral("isVoice"), true },
                   { QStringLiteral("threadRootId"), QStringLiteral("$root") } });
        QTest::qWait(100);
        QVERIFY(app.voicePrefetchKey().isEmpty());

        vp->stop();
        app.setCurrentRoomId(general);
        QTRY_VERIFY(app.timeline()->rowCount() > 4);
        Q_EMIT client->eventAppended(general,
            voiceEvent(general, QStringLiteral("$w1"), QStringLiteral("mk-one")));
        Q_EMIT client->eventAppended(general,
            voiceEvent(general, QStringLiteral("$w2"), QStringLiteral("mk-two")));
        Q_EMIT client->eventAppended(general,
            plainEvent(general, QStringLiteral("$wtext"),
                       TimelineEvent::TextMessage));
        QTRY_VERIFY(app.voicePrefetchKey().isEmpty());
        const int dropsBefore = app.voicePrefetchDropsForTest();
        vp->play(QStringLiteral("$w1"), general, QStringLiteral("mk-one"),
                 voiceMeta(QStringLiteral("A")));
        QTRY_COMPARE(app.voicePrefetchKey(), QStringLiteral("mk-two"));
        Q_EMIT vp->player()->mediaStatusChanged(QMediaPlayer::EndOfMedia);
        QTRY_COMPARE(vp->eventId(), QStringLiteral("$w2"));
        QTRY_VERIFY(app.voicePrefetchKey().isEmpty());
        QTest::qWait(100);
        QCOMPARE(app.voicePrefetchDropsForTest(), dropsBefore);
    }

    void aSecondClipStopsTheFirst()
    {
        AppController app(AppController::MockBackend);
        auto *vp = app.voicePlayback();
        installSources(vp);

        vp->play(QStringLiteral("$pending"), kRoomA,
                 QStringLiteral("mk-pending"), voiceMeta(QStringLiteral("A")));
        QCOMPARE(vp->fetchState(), QStringLiteral("fetching"));

        vp->play(QStringLiteral("$one"), kRoomA, QStringLiteral("mk-one"),
                 voiceMeta(QStringLiteral("B")));
        QCOMPARE(vp->eventId(), QStringLiteral("$one"));
        QVERIFY(!vp->isCurrent(QStringLiteral("$pending")));
        QCOMPARE(vp->fetchState(), QStringLiteral("idle"));
        QCOMPARE(vp->player()->source(), QUrl::fromLocalFile(m_clipOne));

        Q_EMIT app.mediaBridge()->playableMediaReady(
            QStringLiteral("full:mk-pending"));
        QCOMPARE(vp->eventId(), QStringLiteral("$one"));
        QCOMPARE(vp->player()->source(), QUrl::fromLocalFile(m_clipOne));

        vp->play(QStringLiteral("$two"), kRoomB, QStringLiteral("mk-two"),
                 voiceMeta(QStringLiteral("C")));
        QCOMPARE(vp->eventId(), QStringLiteral("$two"));
        QCOMPARE(vp->roomId(), kRoomB);
        QVERIFY(!vp->isCurrent(QStringLiteral("$one")));
        QCOMPARE(vp->player()->source(), QUrl::fromLocalFile(m_clipTwo));
        QCOMPARE(app.playback()->audibleOwner(), vp->ownerKey());
        vp->stop();
        QVERIFY(!vp->active());
        QVERIFY(app.playback()->audibleOwner().isEmpty());
    }

    void anAccountSwitchClearsTheClip()
    {
        AppController app(AppController::MockBackend);
        FakeSecretStore secrets;
        signIn(app, secrets);
        auto *vp = app.voicePlayback();
        installSources(vp);

        vp->play(QStringLiteral("$one"), kRoomA, QStringLiteral("mk-one"),
                 voiceMeta(QStringLiteral("Alice")));
        QVERIFY(vp->active());
        app.switchToAccount(kBob);
        QVERIFY2(!vp->active(), "the clip survived an account switch");
        QVERIFY(vp->player()->source().isEmpty());
        QTRY_VERIFY(!app.accountSwitching());
    }

    void aPlainSignOutClearsTheClip()
    {
        AppController app(AppController::MockBackend);
        FakeSecretStore secrets;
        app.settings()->setSecretStore(&secrets);
        app.settings()->saveSession(QStringLiteral("https://one.example"),
                                    kAlice, QStringLiteral("ALICEDEV"),
                                    QStringLiteral("alice-token-fixture"));
        app.switchToAccount(kAlice);
        QTRY_VERIFY(!app.accountSwitching());
        QTRY_COMPARE(app.auth()->currentUserId(), kAlice);
        auto *vp = app.voicePlayback();
        installSources(vp);

        vp->play(QStringLiteral("$two"), kRoomA, QStringLiteral("mk-two"),
                 voiceMeta(QStringLiteral("Alice")));
        QVERIFY(vp->active());
        vp->pause();
        QTRY_VERIFY(!vp->playing());
        app.auth()->logout();
        QTRY_VERIFY2_WITH_TIMEOUT(!vp->active(), "the clip survived sign-out",
                                  2000);
        QVERIFY(vp->player()->source().isEmpty());
    }

    void thePlayerFollowsTheRememberedVolumeAndSpeed()
    {
        AppController app(AppController::MockBackend);
        auto *vp = app.voicePlayback();
        installSources(vp);
        app.settings()->setMediaVolume(0.3);
        app.settings()->setVoicePlaybackRate(1.5);
        vp->play(QStringLiteral("$one"), kRoomA, QStringLiteral("mk-one"),
                 voiceMeta(QStringLiteral("Alice")));
        vp->pause();
        QVERIFY(vp->audioOutput());
        QVERIFY(qAbs(vp->audioOutput()->volume() - 0.3f) < 0.001f);
        QCOMPARE(vp->player()->playbackRate(), 1.5);
        app.settings()->setMediaVolume(0.6);
        app.settings()->setVoicePlaybackRate(0.75);
        QVERIFY(qAbs(vp->audioOutput()->volume() - 0.6f) < 0.001f);
        QCOMPARE(vp->player()->playbackRate(), 0.75);
        QVERIFY(vp->audioOutput()->setProperty("userUnmuted", true));
        vp->stop();
    }

    void aRedactionStopsTheClip()
    {
        AppController app(AppController::MockBackend);
        auto *vp = app.voicePlayback();
        installSources(vp);
        auto *client = app.findChild<MatrixClient *>();
        QVERIFY(client);

        vp->play(QStringLiteral("$one"), kRoomA, QStringLiteral("mk-one"),
                 voiceMeta(QStringLiteral("Alice")));
        Q_EMIT client->eventRedacted(kRoomA, QStringLiteral("$other"));
        QVERIFY(vp->active());
        Q_EMIT client->eventRedacted(kRoomB, QStringLiteral("$one"));
        QVERIFY2(vp->active(), "a redaction in another room stopped the clip");
        Q_EMIT client->eventRedacted(kRoomA, QStringLiteral("$one"));
        QVERIFY(!vp->active());
    }

    void aRedactionTheRustSdkOnlyShowsInATimelineStillStopsTheClip()
    {
        AppController app(AppController::MockBackend);
        FakeSecretStore secrets;
        signIn(app, secrets);
        auto *vp = app.voicePlayback();
        installSources(vp);
        auto *client = app.findChild<MatrixClient *>();
        QVERIFY(client);
        const QString general = QStringLiteral("!general:mock.local");
        const QString devs = QStringLiteral("!devs:mock.local");

        app.setCurrentRoomId(general);
        TimelineModel *tl = app.timeline();
        QTRY_VERIFY(tl->rowCount() > 4);
        QStringList plain;
        QString threadRoot;
        for (int row = 0; row < tl->rowCount(); ++row) {
            const QModelIndex idx = tl->index(row);
            const QString id = tl->eventIdAt(row);
            if (id.isEmpty() || idx.data(TimelineModel::RedactedRole).toBool())
                continue;
            if (idx.data(TimelineModel::IsThreadRootRole).toBool())
                threadRoot = id;
            else if (plain.size() < 2)
                plain << id;
        }
        QCOMPARE(plain.size(), 2);
        QVERIFY(!threadRoot.isEmpty());

        vp->play(plain[0], general, QStringLiteral("mk-one"),
                 voiceMeta(QStringLiteral("Alice")));
        QVERIFY(vp->active());
        QVERIFY(QMetaObject::invokeMethod(tl, "onEventRedacted",
                                          Q_ARG(QString, general),
                                          Q_ARG(QString, plain[0])));
        QVERIFY2(!vp->active(),
                 "a redaction the room timeline shows did not stop the clip");

        app.thread()->openThread(general, threadRoot);
        TimelineModel *threadModel = app.thread()->model();
        QString reply;
        QTRY_VERIFY_WITH_TIMEOUT(
            [&] {
                for (int row = 0; row < threadModel->rowCount(); ++row) {
                    const QString id = threadModel->eventIdAt(row);
                    if (!id.isEmpty() && id != threadRoot) {
                        reply = id;
                        return true;
                    }
                }
                return false;
            }(), 3000);
        vp->play(reply, general, QStringLiteral("mk-two"),
                 { { QStringLiteral("senderName"), QStringLiteral("Bob") },
                   { QStringLiteral("isVoice"), true },
                   { QStringLiteral("threadRootId"), threadRoot } });
        QVERIFY(vp->active());
        QVERIFY(QMetaObject::invokeMethod(threadModel, "onEventRedacted",
                                          Q_ARG(QString, threadModel->roomId()),
                                          Q_ARG(QString, reply)));
        QVERIFY2(!vp->active(),
                 "a redaction the thread timeline shows did not stop the clip");

        client->redactEvent(general, plain[1], QString());
        app.setCurrentRoomId(devs);
        vp->play(plain[1], general, QStringLiteral("mk-one"),
                 voiceMeta(QStringLiteral("Alice")));
        QVERIFY(vp->active());
        app.setCurrentRoomId(general);
        // Checked at once, not after a wait: the mock later rewrites rows on
        // its own schedule, which the Rust SDK need not do, so only the
        // reload itself may count here.
        QVERIFY2(!vp->active(),
                 "reopening the room did not notice the clip was redacted");
    }

    void aCallPausesTheClipOnlyOnItsWayIn()
    {
        AppController app(AppController::MockBackend);
        auto *vp = app.voicePlayback();
        installSources(vp);
        auto *call = app.groupCall();
        QVERIFY(call);

        vp->play(QStringLiteral("$one"), kRoomA, QStringLiteral("mk-one"),
                 voiceMeta(QStringLiteral("Alice")));
        QTRY_VERIFY(vp->playing());

        call->setCallStateForTest(SfuCallController::State::Connected);
        QVERIFY(call->active());
        Q_EMIT call->stateChanged();
        QTRY_VERIFY2(!vp->playing(), "the call did not pause the clip");

        vp->resume();
        QTRY_VERIFY(vp->playing());
        Q_EMIT call->stateChanged();
        QTest::qWait(150);
        QVERIFY2(vp->playing(),
                 "a clip resumed mid-call was paused again by the same call");

        call->setCallStateForTest(SfuCallController::State::Idle);
        Q_EMIT call->stateChanged();
        call->setCallStateForTest(SfuCallController::State::Connected);
        Q_EMIT call->stateChanged();
        QTRY_VERIFY2(!vp->playing(), "the next call did not pause the clip");
        call->setCallStateForTest(SfuCallController::State::Idle);
        Q_EMIT call->stateChanged();
        vp->stop();
    }

    void startingARecordingPausesTheClip()
    {
        AppController app(AppController::MockBackend);
        auto *vp = app.voicePlayback();
        installSources(vp);
        auto owned = std::make_unique<FakeRecorder>();
        auto *rec = owned.get();
        app.setVoiceRecorderForTest(std::move(owned));

        vp->play(QStringLiteral("$one"), kRoomA, QStringLiteral("mk-one"),
                 voiceMeta(QStringLiteral("Alice")));
        QTRY_VERIFY(vp->playing());
        QVERIFY(app.startVoiceRecording(QStringLiteral("room")));
        QTRY_VERIFY2(!vp->playing(), "the clip played on through the recording");
        QVERIFY(vp->active());
        QCOMPARE(vp->eventId(), QStringLiteral("$one"));
        rec->cancel();

        vp->play(QStringLiteral("$pending"), kRoomA,
                 QStringLiteral("mk-pending"),
                 voiceMeta(QStringLiteral("Alice")));
        QCOMPARE(vp->fetchState(), QStringLiteral("fetching"));
        QVERIFY(app.startVoiceRecording(QStringLiteral("room")));
        QCOMPARE(vp->fetchState(), QStringLiteral("idle"));
        QVERIFY(vp->active());
        QVERIFY(!vp->playing());
        rec->cancel();
        vp->stop();
    }

    void aRebuiltRowShowsTheLiveClip()
    {
        QQmlApplicationEngine engine;
        auto *app = new AppController(AppController::MockBackend, false,
                                      &engine);
        engine.rootContext()->setContextProperty(QStringLiteral("app"), app);
        auto *vp = app->voicePlayback();
        installSources(vp);
        auto *mock = app->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        mock->setSupportsMediaBridgeForTest(true);
        QVERIFY(app->mediaBridge()->supported());

        QQmlComponent cardComponent(&engine);
        cardComponent.setData(R"(
import QtQuick
import MatrixClient
AudioPlayerCard { width: 360; isVoice: true; durationMs: 4000 }
)", QUrl(QStringLiteral("qrc:/voicePlaybackCard.qml")));
        QVERIFY2(cardComponent.errors().isEmpty(),
                 qPrintable(cardComponent.errorString()));
        const auto makeCard = [&](const QString &eventId) {
            QObject *card = cardComponent.create(engine.rootContext());
            if (card) {
                card->setProperty("eventId", eventId);
                card->setProperty("mediaKey", QStringLiteral("mk-one"));
                card->setProperty("roomId", kRoomA);
                card->setProperty("senderName", QStringLiteral("Alice"));
            }
            return std::unique_ptr<QObject>(card);
        };

        app->setCurrentRoomId(kRoomA);
        auto first = makeCard(QStringLiteral("$one"));
        QVERIFY(first);
        QVERIFY(!first->property("isCurrent").toBool());
        QVERIFY(QMetaObject::invokeMethod(first.get(), "togglePlay"));
        QVERIFY(first->property("isCurrent").toBool());
        QCOMPARE(vp->senderName(), QStringLiteral("Alice"));
        QTRY_VERIFY_WITH_TIMEOUT(vp->duration() > 3000, 5000);
        vp->pause();
        QTRY_VERIFY(vp->seekable());
        vp->seek(2000);
        QTRY_VERIFY(qAbs(vp->position() - 2000) < 100);

        first.reset();
        app->setCurrentRoomId(kRoomB);
        QVERIFY(vp->active());

        app->setCurrentRoomId(kRoomA);
        auto again = makeCard(QStringLiteral("$one"));
        auto other = makeCard(QStringLiteral("$other"));
        QVERIFY2(again->property("isCurrent").toBool(),
                 "the rebuilt row lost the playing clip");
        QVERIFY(qAbs(again->property("livePosition").toDouble() - 2000) < 100);
        QVERIFY(!other->property("isCurrent").toBool());
        QCOMPARE(other->property("livePosition").toDouble(), 0.0);
        vp->stop();
        QVERIFY(!again->property("isCurrent").toBool());
    }

    void aWaveformFillsTheRowAndAnIdleTapStartsThere()
    {
        QQuickWindow window;
        window.resize(420, 200);
        QQmlApplicationEngine engine;
        auto *app = new AppController(AppController::MockBackend, false,
                                      &engine);
        engine.rootContext()->setContextProperty(QStringLiteral("app"), app);
        auto *mock = app->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        mock->setSupportsMediaBridgeForTest(true);
        auto *vp = app->voicePlayback();
        installSources(vp);
        QQmlComponent component(&engine);
        component.setData(R"(
import QtQuick
import MatrixClient
AudioPlayerCard { width: 360; isVoice: true; durationMs: 4000
                  eventId: "$wave"; roomId: "!a:one.example"; mediaKey: "mk-one" }
)", QUrl(QStringLiteral("qrc:/voiceWaveformCard.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> card(component.create(engine.rootContext()));
        auto *cardItem = qobject_cast<QQuickItem *>(card.get());
        QVERIFY(cardItem);
        QVariantList buckets;
        for (int i = 0; i < 20; ++i)
            buckets.append(50);
        cardItem->setProperty("waveform", buckets);
        cardItem->setParentItem(window.contentItem());
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));

        auto *wave = cardItem->findChild<QQuickItem *>(
            QStringLiteral("voiceSeekWave"));
        QVERIFY(wave);
        QTRY_VERIFY(wave->isVisible());
        qreal right = 0;
        int bars = 0;
        for (const QVariantMap &bar : paintedWaveBars(wave)) {
            if (bar.value(QStringLiteral("width")).toReal() <= 0
                || bar.value(QStringLiteral("height")).toReal() <= 0)
                continue;
            ++bars;
            right = qMax(right, bar.value(QStringLiteral("x")).toReal()
                                    + bar.value(QStringLiteral("width")).toReal());
        }
        QCOMPARE(bars, int((wave->width() + 1) / 3));
        QVERIFY2(right >= wave->width() * 0.97,
                 qPrintable(QStringLiteral("20 bars end at %1 of %2 px")
                                .arg(right).arg(wave->width())));

        auto *seek = cardItem->findChild<QQuickItem *>(
            QStringLiteral("audioWaveRow"));
        QVERIFY(seek);
        const QPointF at = seek->mapToScene(
            QPointF(seek->width() * 0.5, seek->height() / 2));
        QTest::mouseClick(&window, Qt::LeftButton, {}, at.toPoint());
        QTRY_COMPARE(vp->eventId(), QStringLiteral("$wave"));
        QTRY_VERIFY_WITH_TIMEOUT(vp->loaded() && vp->seekable(), 5000);
        QTRY_VERIFY2(qAbs(vp->position() - 2000) < 400,
                     qPrintable(QString::number(vp->position())));
        vp->stop();
    }

    void seekHoverLabelSitsOnTheBarInsideTheCardAndOffTheTitle_data()
    {
        QTest::addColumn<double>("scale");
        QTest::newRow("default") << 1.0;
        QTest::newRow("largest") << 1.5;
    }

    void seekHoverLabelSitsOnTheBarInsideTheCardAndOffTheTitle()
    {
        QFETCH(double, scale);
        QQuickWindow window;
        window.resize(440, 260);
        QQmlApplicationEngine engine;
        auto *app = new AppController(AppController::MockBackend, false,
                                      &engine);
        engine.rootContext()->setContextProperty(QStringLiteral("app"), app);
        auto *mock = app->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        mock->setSupportsMediaBridgeForTest(true);
        QVERIFY(app->mediaBridge()->supported());

        QQmlComponent component(&engine);
        component.setData(R"(
import QtQuick
import MatrixClient
AudioPlayerCard { width: 360; isVoice: false; durationMs: 224000
                  eventId: "$seek"; roomId: "!a:one.example"
                  mediaKey: "mk-one"; filename: "song.mp3" }
)", QUrl(QStringLiteral("qrc:/voiceSeekHoverCard.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> card(component.create(engine.rootContext()));
        auto *cardItem = qobject_cast<QQuickItem *>(card.get());
        QVERIFY(cardItem);
        cardItem->setParentItem(window.contentItem());
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        QTest::qWait(50);

        auto *theme = engine.singletonInstance<QObject *>(
            QStringLiteral("MatrixClient"), QStringLiteral("AppTheme"));
        QVERIFY(theme != nullptr);
        const qreal originalScale = theme->property("textScale").toReal();
        const auto restore = qScopeGuard(
            [&] { theme->setProperty("textScale", originalScale); });
        QVERIFY(theme->setProperty("textScale", scale));
        QTest::qWait(50);
        cardItem->setHeight(cardItem->implicitHeight());

        auto *title = cardItem->findChild<QQuickItem *>(
            QStringLiteral("audioTitle"));
        auto *seek = cardItem->findChild<QQuickItem *>(
            QStringLiteral("audioSeekSlider"));
        auto *label = cardItem->findChild<QQuickItem *>(
            QStringLiteral("voiceSeekHoverLabel"));
        auto *time = cardItem->findChild<QQuickItem *>(
            QStringLiteral("voiceSeekHoverTime"));
        QVERIFY(title && seek && label && time);
        QVERIFY2(!label->isVisible(), "the hover label shows before a hover");
        QTRY_VERIFY(seek->width() > 100);
        QTRY_VERIFY(title->isVisible());

        const auto rectInCard = [&](QQuickItem *item) {
            return QRectF(item->mapToItem(cardItem, QPointF(0, 0)),
                          item->size());
        };
        const auto checkLabel = [&](const char *where, bool atRightEdge) {
            QTRY_VERIFY(label->isVisible());
            QTRY_VERIFY(seek->property("hovered").toBool());
            const QRectF cardRect(QPointF(0, 0), cardItem->size());
            const QRectF labelRect = rectInCard(label);
            const QRectF titleRect = rectInCard(title);
            const QRectF seekRect = rectInCard(seek);
            QVERIFY2(!labelRect.intersects(titleRect),
                     qPrintable(QStringLiteral("%1: label %2,%3 %4x%5 covers "
                                               "the title %6,%7 %8x%9")
                         .arg(QLatin1String(where))
                         .arg(labelRect.x()).arg(labelRect.y())
                         .arg(labelRect.width()).arg(labelRect.height())
                         .arg(titleRect.x()).arg(titleRect.y())
                         .arg(titleRect.width()).arg(titleRect.height())));
            QVERIFY2(labelRect.left() >= cardRect.left() - 0.5
                         && labelRect.top() >= cardRect.top() - 0.5
                         && labelRect.right() <= cardRect.right() + 0.5
                         && labelRect.bottom() <= cardRect.bottom() + 0.5,
                     qPrintable(QStringLiteral("%1: label escapes the card")
                         .arg(QLatin1String(where))));
            QVERIFY2(labelRect.intersects(seekRect),
                     qPrintable(QStringLiteral("%1: label is off the bar")
                         .arg(QLatin1String(where))));
            if (atRightEdge) {
                QVERIFY2(qAbs(labelRect.right() - seekRect.right()) <= 1.0,
                         "the label is not clamped to the bar's right edge");
            } else {
                QVERIFY2(qAbs(labelRect.left() - seekRect.left()) <= 1.0,
                         "the label is not clamped to the bar's left edge");
            }
            const QString text = time->property("text").toString();
            QVERIFY2(!text.isEmpty() && !text.contains(QLatin1String("Seek"))
                         && !text.contains(QLatin1Char('\n'))
                         && time->property("lineCount").toInt() == 1,
                     qPrintable(QStringLiteral("%1: hover text is %2")
                         .arg(QLatin1String(where), text)));
            QVERIFY2(labelRect.width() >= time->width()
                         && labelRect.width() <= time->width() + 20.0,
                     qPrintable(QStringLiteral("%1: label is not sized to "
                                               "its time text")
                         .arg(QLatin1String(where))));
        };

        const QPointF rightAt = seek->mapToScene(
            QPointF(seek->width() * 0.98, seek->height() / 2));
        QTest::mouseMove(&window, rightAt.toPoint());
        checkLabel("right edge", true);

        const QPointF leftAt = seek->mapToScene(
            QPointF(seek->width() * 0.02, seek->height() / 2));
        QTest::mouseMove(&window, leftAt.toPoint());
        checkLabel("left edge", false);
    }

    void thePopOutCardShowsWhereverTheRowIsNotAndPersists()
    {
        QQuickWindow window;
        window.resize(900, 700);
        QQmlApplicationEngine engine;
        auto *app = new AppController(AppController::MockBackend, false,
                                      &engine);
        engine.rootContext()->setContextProperty(QStringLiteral("app"), app);
        app->showMain();
        QVERIFY2(app->settings()->voicePlayerDocked(),
                 "the player is not docked by default");
        auto *vp = app->voicePlayback();
        installSources(vp);

        QQmlComponent component(&engine);
        component.setData(R"(
import QtQuick
import MatrixClient
Item {
    width: 900; height: 700
    VoiceMiniPlayer { objectName: "host"; anchors.fill: parent }
}
)", QUrl(QStringLiteral("qrc:/voiceMiniPlayer.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> scene(component.create(engine.rootContext()));
        auto *sceneItem = qobject_cast<QQuickItem *>(scene.get());
        QVERIFY(sceneItem);
        sceneItem->setParentItem(window.contentItem());
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        auto *host = sceneItem->findChild<QQuickItem *>(QStringLiteral("host"));
        auto *card = host->findChild<QQuickItem *>(
            QStringLiteral("voiceMiniPlayer"));
        QVERIFY(host && card);

        app->setCurrentRoomId(kRoomA);
        vp->play(QStringLiteral("$one"), kRoomA, QStringLiteral("mk-one"),
                 { { QStringLiteral("senderName"), QStringLiteral("Alice") },
                   { QStringLiteral("isVoice"), true },
                   { QStringLiteral("roomName"), QStringLiteral("Lounge") } });
        vp->pause();
        QTest::qWait(250);
        QVERIFY2(!card->isVisible(), "the card showed while docked");

        app->settings()->setVoicePlayerDocked(false);
        QTRY_COMPARE(card->opacity(), 1.0);
        auto *room = card->findChild<QObject *>(
            QStringLiteral("voiceMiniPlayerRoom"));
        QVERIFY(room);
        QCOMPARE(room->property("text").toString(),
                 QStringLiteral("Voice message · Lounge"));
        {
            QObject row;
            vp->reportRowVisible(&row, QStringLiteral("$one"), true);
            QVERIFY(vp->rowOnScreen());
            QVERIFY(!host->property("wanted").toBool());
            app->showSettings();
            QVERIFY(host->property("wanted").toBool());
            app->showMain();
            QVERIFY(!host->property("wanted").toBool());
        }
        QVERIFY2(!vp->rowOnScreen(), "a destroyed row still counted");
        QVERIFY(host->property("wanted").toBool());

        const QPointF from = card->mapToScene(QPointF(14, 14));
        QTest::mousePress(&window, Qt::LeftButton, {}, from.toPoint());
        for (int step = 1; step <= 10; ++step)
            QTest::mouseMove(&window,
                             (from - QPointF(30.0 * step, 30.0 * step))
                                 .toPoint());
        QTest::mouseRelease(&window, Qt::LeftButton, {},
                            (from - QPointF(300, 300)).toPoint());
        const QRectF placed = app->settings()->voiceMiniPlayerGeometry();
        QVERIFY2(placed.width() > 0, "the drop was not remembered");
        QVERIFY(placed.x() >= 0 && placed.x() <= 1);
        QVERIFY(placed.y() >= 0 && placed.y() <= 1);
        QVERIFY2(app->currentRoomId() == kRoomA,
                 "the drag also counted as a click on the title");

        vp->stop();
        QTRY_VERIFY(!card->isVisible());

        {
            AppController next(AppController::MockBackend);
            QCOMPARE(next.settings()->voicePlayerDocked(), false);
            QCOMPARE(next.settings()->voiceMiniPlayerGeometry(), placed);
            QSettings raw;
            raw.setValue(QStringLiteral("media/miniPlayerGeometry"),
                         QRectF(qInf(), 0.5, 300, 90));
            raw.sync();
            QVERIFY(!next.settings()->voiceMiniPlayerGeometry().isValid());
            raw.setValue(QStringLiteral("media/miniPlayerGeometry"),
                         QRectF(7, -2, 300, 90));
            raw.sync();
            const QRectF bounded = next.settings()->voiceMiniPlayerGeometry();
            QCOMPARE(bounded.x(), 1.0);
            QCOMPARE(bounded.y(), 0.0);
        }
        scene.reset();
    }

    void theChainPlaysOnAfterLeavingTheRoom()
    {
        AppController app(AppController::MockBackend);
        FakeSecretStore secrets;
        signIn(app, secrets);
        auto *vp = app.voicePlayback();
        installSources(vp);
        auto *client = app.findChild<MatrixClient *>();
        QVERIFY(client);
        const QString general = QStringLiteral("!general:mock.local");
        app.setCurrentRoomId(general);
        QTRY_VERIFY(app.timeline()->rowCount() > 4);
        Q_EMIT client->eventAppended(general,
            voiceEvent(general, QStringLiteral("$v1"), QStringLiteral("mk-one")));
        Q_EMIT client->eventAppended(general,
            voiceEvent(general, QStringLiteral("$v2"), QStringLiteral("mk-two")));
        Q_EMIT client->eventAppended(general,
            voiceEvent(general, QStringLiteral("$v3"), QStringLiteral("mk-one")));
        Q_EMIT client->eventAppended(general,
            plainEvent(general, QStringLiteral("$text"),
                       TimelineEvent::TextMessage));

        vp->play(QStringLiteral("$v1"), general, QStringLiteral("mk-one"),
                 voiceMeta(QStringLiteral("A")));
        QTRY_COMPARE(vp->upNext().size(), 2);
        QVERIFY(vp->hasNext());
        app.setCurrentRoomId(QStringLiteral("!devs:mock.local"));
        QTRY_COMPARE(app.timeline()->roomId(),
                     QStringLiteral("!devs:mock.local"));
        QTest::qWait(50);
        QCOMPARE(vp->upNext().size(), 2);

        Q_EMIT vp->player()->mediaStatusChanged(QMediaPlayer::EndOfMedia);
        QTRY_COMPARE(vp->eventId(), QStringLiteral("$v2"));
        QCOMPARE(vp->roomId(), general);
        QCOMPARE(vp->upNext().size(), 1);
        QVERIFY(vp->playNext());
        QCOMPARE(vp->eventId(), QStringLiteral("$v3"));
        QVERIFY(!vp->hasNext());
        Q_EMIT vp->player()->mediaStatusChanged(QMediaPlayer::EndOfMedia);
        QTRY_VERIFY(!vp->active());
    }

    void aRedactedClipLeavesTheRun()
    {
        AppController app(AppController::MockBackend);
        auto *vp = app.voicePlayback();
        installSources(vp);
        auto *client = app.findChild<MatrixClient *>();
        vp->play(QStringLiteral("$one"), kRoomA, QStringLiteral("mk-one"),
                 voiceMeta(QStringLiteral("A")));
        vp->setUpNext({ QVariantMap{ { QStringLiteral("eventId"),
                                       QStringLiteral("$two") },
                                     { QStringLiteral("mediaKey"),
                                       QStringLiteral("mk-two") } } });
        QVERIFY(vp->hasNext());
        Q_EMIT client->eventRedacted(kRoomA, QStringLiteral("$two"));
        QVERIFY(!vp->hasNext());
        vp->stop();
    }

    void theEndOfACallResumesTheClipItPaused()
    {
        AppController app(AppController::MockBackend);
        auto *vp = app.voicePlayback();
        installSources(vp);
        auto *call = app.groupCall();
        vp->play(QStringLiteral("$one"), kRoomA, QStringLiteral("mk-one"),
                 voiceMeta(QStringLiteral("Alice")));
        QTRY_VERIFY(vp->playing());
        call->setCallStateForTest(SfuCallController::State::Connected);
        Q_EMIT call->stateChanged();
        QTRY_VERIFY(!vp->playing());
        QVERIFY2(vp->pausedForCall(), "the call's pause is not marked");
        call->setCallStateForTest(SfuCallController::State::Idle);
        Q_EMIT call->stateChanged();
        QTRY_VERIFY2(vp->playing(), "the hang-up did not resume the clip");
        QVERIFY(!vp->pausedForCall());

        call->setCallStateForTest(SfuCallController::State::Connected);
        Q_EMIT call->stateChanged();
        QTRY_VERIFY(!vp->playing());
        vp->resume();
        QTRY_VERIFY(vp->playing());
        vp->pause();
        QTRY_VERIFY(!vp->playing());
        QVERIFY(!vp->pausedForCall());
        call->setCallStateForTest(SfuCallController::State::Idle);
        Q_EMIT call->stateChanged();
        QTest::qWait(200);
        QVERIFY2(!vp->playing(), "the hang-up undid the reader's own pause");
        vp->stop();
    }

    void aPausedClipStillAnswersSpaceAfterARoomSwitch()
    {
        AppController app(AppController::MockBackend);
        auto *vp = app.voicePlayback();
        installSources(vp);
        app.setCurrentRoomId(kRoomA);
        vp->play(QStringLiteral("$one"), kRoomA, QStringLiteral("mk-one"),
                 voiceMeta(QStringLiteral("Alice")));
        QTRY_VERIFY(vp->playing());
        vp->pause();
        QTRY_VERIFY(!vp->playing());
        app.setCurrentRoomId(kRoomB);
        QCoreApplication::processEvents();
        QCOMPARE(app.playback()->audibleOwner(), vp->ownerKey());
        app.playback()->requestTogglePlayPause();
        QTRY_VERIFY2(vp->playing(), "Space did not resume the paused clip");
        vp->stop();
    }

    void voiceAndFileSpeedsAreSeparate()
    {
        AppController app(AppController::MockBackend);
        auto *vp = app.voicePlayback();
        installSources(vp);
        app.settings()->setVoicePlaybackRate(1.5);
        vp->play(QStringLiteral("$file"), kRoomA, QStringLiteral("mk-one"),
                 { { QStringLiteral("isVoice"), false },
                   { QStringLiteral("filename"), QStringLiteral("song.wav") } });
        QVERIFY(vp->player());
        QCOMPARE(vp->rate(), 1.0);
        QCOMPARE(vp->player()->playbackRate(), 1.0);
        vp->setRate(2.0);
        QCOMPARE(vp->player()->playbackRate(), 2.0);
        QCOMPARE(app.settings()->voicePlaybackRate(), 1.5);
        vp->play(QStringLiteral("$voice"), kRoomA, QStringLiteral("mk-two"),
                 voiceMeta(QStringLiteral("A")));
        QCOMPARE(vp->rate(), 1.5);
        QCOMPARE(vp->player()->playbackRate(), 1.5);
        vp->play(QStringLiteral("$file2"), kRoomA, QStringLiteral("mk-one"),
                 { { QStringLiteral("isVoice"), false } });
        QCOMPARE(vp->player()->playbackRate(), 1.0);
        vp->stop();
        {
            QSettings raw;
            raw.remove(QStringLiteral("media/voicePlaybackRate"));
            raw.setValue(QStringLiteral("media/playbackRate"), 1.25);
            raw.sync();
            AppController fresh(AppController::MockBackend);
            QCOMPARE(fresh.settings()->voicePlaybackRate(), 1.25);
            fresh.settings()->setMediaPlaybackRate(2.0);
            QCOMPARE(fresh.settings()->voicePlaybackRate(), 1.25);
        }
    }

    void anAudioFilesTagsOutliveItsPlay()
    {
        const QString tagged = m_media.filePath(QStringLiteral("tagged.wav"));
        QVERIFY(writeTaggedWav(tagged, 2, "Short Test Song", "The Band"));
        AppController app(AppController::MockBackend);
        auto *vp = app.voicePlayback();
        const QString url = QUrl::fromLocalFile(tagged).toString();
        vp->setSourceResolverForTest([url](const QString &key) {
            return key == QLatin1String("mk-tagged") ? url : QString();
        });
        QVERIFY(vp->clipInfo(QStringLiteral("mk-tagged")).isEmpty());
        vp->play(QStringLiteral("$tagged"), kRoomA, QStringLiteral("mk-tagged"),
                 { { QStringLiteral("isVoice"), false },
                   { QStringLiteral("filename"), QStringLiteral("t.wav") } });
        QTRY_COMPARE_WITH_TIMEOUT(vp->trackTitle(),
                                  QStringLiteral("Short Test Song"), 5000);
        QCOMPARE(vp->trackArtist(), QStringLiteral("The Band"));
        vp->stop();
        const QVariantMap info = vp->clipInfo(QStringLiteral("mk-tagged"));
        QCOMPARE(info.value(QStringLiteral("title")).toString(),
                 QStringLiteral("Short Test Song"));
        QCOMPARE(info.value(QStringLiteral("artist")).toString(),
                 QStringLiteral("The Band"));
    }

    void aClipCanStartPartWayIn()
    {
        AppController app(AppController::MockBackend);
        auto *vp = app.voicePlayback();
        installSources(vp);
        QVariantMap meta = voiceMeta(QStringLiteral("A"));
        meta.insert(QStringLiteral("startAtMs"), 2500);
        vp->play(QStringLiteral("$one"), kRoomA, QStringLiteral("mk-one"), meta);
        QTRY_VERIFY_WITH_TIMEOUT(vp->loaded() && vp->seekable(), 5000);
        QTRY_VERIFY2(qAbs(vp->position() - 2500) < 300,
                     qPrintable(QString::number(vp->position())));
        vp->stop();
        vp->play(QStringLiteral("$pending"), kRoomA,
                 QStringLiteral("mk-pending"), voiceMeta(QStringLiteral("A")));
        QCOMPARE(vp->fetchState(), QStringLiteral("fetching"));
        vp->seek(1200);
        QCOMPARE(vp->position(), qint64(1200));
        vp->stop();
    }

    void anAccountSwitchForgetsTheFilesTags()
    {
        const QString tagged = m_media.filePath(QStringLiteral("tagged2.wav"));
        QVERIFY(writeTaggedWav(tagged, 2, "Private Title", "Private Artist"));
        AppController app(AppController::MockBackend);
        FakeSecretStore secrets;
        signIn(app, secrets);
        auto *vp = app.voicePlayback();
        const QString url = QUrl::fromLocalFile(tagged).toString();
        vp->setSourceResolverForTest([url](const QString &key) {
            return key == QLatin1String("mk-tagged") ? url : QString();
        });
        vp->play(QStringLiteral("$tagged"), kRoomA, QStringLiteral("mk-tagged"),
                 { { QStringLiteral("isVoice"), false } });
        QTRY_COMPARE_WITH_TIMEOUT(vp->trackTitle(),
                                  QStringLiteral("Private Title"), 5000);
        vp->stop();
        QVERIFY(!vp->clipInfo(QStringLiteral("mk-tagged")).isEmpty());
        app.switchToAccount(kBob);
        QVERIFY2(vp->clipInfo(QStringLiteral("mk-tagged")).isEmpty(),
                 "the previous account's file tags survived the switch");
        QTRY_VERIFY(!app.accountSwitching());
    }

    void leavingTheClipsRoomStopsIt()
    {
        AppController app(AppController::MockBackend);
        auto *vp = app.voicePlayback();
        installSources(vp);
        auto *client = app.findChild<MatrixClient *>();
        QVERIFY(client);
        app.setCurrentRoomId(kRoomB);
        vp->play(QStringLiteral("$one"), kRoomA, QStringLiteral("mk-one"),
                 voiceMeta(QStringLiteral("Alice")));
        vp->setUpNext({ QVariantMap{
            { QStringLiteral("eventId"), QStringLiteral("$two") },
            { QStringLiteral("mediaKey"), QStringLiteral("mk-two") } } });
        Q_EMIT client->roomMembershipLost(QStringLiteral("!other:x"),
                                          QStringLiteral("left"), QString());
        QVERIFY(vp->active());
        Q_EMIT client->roomMembershipLost(kRoomA, QStringLiteral("left"),
                                          QStringLiteral("A"));
        QVERIFY2(!vp->active(), "a clip from a left room kept playing");
        QVERIFY(!vp->hasNext());
    }

    void theVisibleRowIsExposed()
    {
        AppController app(AppController::MockBackend);
        auto *vp = app.voicePlayback();
        installSources(vp);
        vp->play(QStringLiteral("$one"), kRoomA, QStringLiteral("mk-one"),
                 voiceMeta(QStringLiteral("Alice")));
        QCOMPARE(vp->visibleRow(), nullptr);
        {
            QObject row;
            vp->reportRowVisible(&row, QStringLiteral("$one"), true);
            QCOMPARE(vp->visibleRow(), &row);
        }
        QCOMPARE(vp->visibleRow(), nullptr);
        vp->stop();
    }

    void aLostOutputPausesPlaybackAndWaitsForAnExplicitResume()
    {
        AppController app(AppController::MockBackend);
        auto *vp = app.voicePlayback();
        installSources(vp);
        vp->play(QStringLiteral("$one"), kRoomA, QStringLiteral("mk-one"),
                 voiceMeta(QStringLiteral("Alice")));
        QTRY_VERIFY(vp->playing());
        // A device event that changes nothing about the bound route must
        // not pause.
        vp->handleAudioOutputsChanged();
        QVERIFY2(vp->playing(), "an unrelated device event paused playback");

        vp->setOutputRouteForTest(QStringLiteral("test-headphones"));
        vp->handleAudioOutputsChanged();
        QVERIFY2(!vp->playing(),
                 "playing continued across the lost output device");
        QVERIFY(vp->pausedForDeviceLoss());
        QVERIFY2(!vp->pausedForCall(),
                 "the device loss was recorded as a call pause");
        const QAudioDevice fallback = QMediaDevices::defaultAudioOutput();
        QCOMPARE(vp->newOutputName().isEmpty(), fallback.isNull());
        if (!fallback.isNull())
            QCOMPARE(vp->newOutputName(), fallback.description());

        vp->resume();
        QTRY_VERIFY(vp->playing());
        QVERIFY2(!vp->pausedForDeviceLoss(),
                 "the explicit resume did not clear the privacy pause");

        vp->setOutputRouteForTest(QStringLiteral("test-headphones"));
        vp->handleAudioOutputsChanged();
        QVERIFY(vp->pausedForDeviceLoss());
        vp->stop();
        QVERIFY2(!vp->pausedForDeviceLoss(), "stopping kept the pause");
    }

    void theEndOfACallDoesNotOverrideADeviceLossPause()
    {
        AppController app(AppController::MockBackend);
        auto *vp = app.voicePlayback();
        installSources(vp);
        auto *call = app.groupCall();
        QVERIFY(call);
        vp->play(QStringLiteral("$one"), kRoomA, QStringLiteral("mk-one"),
                 voiceMeta(QStringLiteral("Alice")));
        QTRY_VERIFY(vp->playing());
        vp->setOutputRouteForTest(QStringLiteral("test-headphones"));
        vp->handleAudioOutputsChanged();
        QVERIFY(vp->pausedForDeviceLoss());

        call->setCallStateForTest(SfuCallController::State::Connected);
        Q_EMIT call->stateChanged();
        QTest::qWait(200);
        QVERIFY2(!vp->playing(),
                 "joining a call started a device-loss-paused clip");
        call->setCallStateForTest(SfuCallController::State::Idle);
        Q_EMIT call->stateChanged();
        QTest::qWait(200);
        QVERIFY2(!vp->playing(),
                 "the end of a call resumed the device-loss pause");
        QVERIFY(vp->pausedForDeviceLoss());
        QVERIFY(!vp->pausedForCall());

        vp->resume();
        QTRY_VERIFY(vp->playing());
        vp->stop();
    }

    void aDeviceLossDuringAGatedStartStartsNothingOnTheNewRoute()
    {
        AppController app(AppController::MockBackend);
        auto *vp = app.voicePlayback();
        installSources(vp);
        bool open = false;
        lightning::media::QtAudioGate gate(
            lightning::media::QtAudioGate::Mode::Pulse,
            { [&open] { return open; }, [&open] { return open; } });
        gate.setTimingForTest(10, 0);
        vp->setAudioGateForTest(&gate);

        vp->play(QStringLiteral("$one"), kRoomA, QStringLiteral("mk-one"),
                 voiceMeta(QStringLiteral("Alice")));
        QVERIFY(vp->loaded());
        QTest::qWait(100);
        QVERIFY2(!vp->playing(), "the gate did not hold the start");
        QCOMPARE(vp->playerStartsForTest(), 0);

        vp->setOutputRouteForTest(QStringLiteral("test-headphones"));
        vp->handleAudioOutputsChanged();
        QVERIFY(vp->pausedForDeviceLoss());
        open = true;
        QTest::qWait(150);
        QCOMPARE(vp->playerStartsForTest(), 0);
        QVERIFY2(!vp->playing(),
                 "the released gate started audio on the replacement route");

        vp->resume();
        QTRY_VERIFY(vp->playing());
        QCOMPARE(vp->playerStartsForTest(), 1);
        vp->stop();
    }

    void theDeviceLossOptOutKeepsFollowingTheOutput()
    {
        AppController app(AppController::MockBackend);
        auto *vp = app.voicePlayback();
        installSources(vp);
        app.settings()->setPauseOnDeviceLoss(false);
        vp->play(QStringLiteral("$one"), kRoomA, QStringLiteral("mk-one"),
                 voiceMeta(QStringLiteral("Alice")));
        QTRY_VERIFY(vp->playing());
        vp->setOutputRouteForTest(QStringLiteral("test-headphones"));
        vp->handleAudioOutputsChanged();
        QVERIFY2(vp->playing(),
                 "the opt-out did not keep following the output");
        QVERIFY(!vp->pausedForDeviceLoss());

        app.settings()->setPauseOnDeviceLoss(true);
        vp->setOutputRouteForTest(QStringLiteral("test-headphones"));
        vp->handleAudioOutputsChanged();
        QVERIFY(vp->pausedForDeviceLoss());
        vp->stop();
    }

    void aDeviceLossWhileFetchingCancelsTheFetch()
    {
        AppController app(AppController::MockBackend);
        auto *vp = app.voicePlayback();
        installSources(vp);
        vp->play(QStringLiteral("$pending"), kRoomA,
                 QStringLiteral("mk-pending"), voiceMeta(QStringLiteral("A")));
        QCOMPARE(vp->fetchState(), QStringLiteral("fetching"));
        vp->setOutputRouteForTest(QStringLiteral("test-headphones"));
        vp->handleAudioOutputsChanged();
        QVERIFY(vp->pausedForDeviceLoss());
        QCOMPARE(vp->fetchState(), QStringLiteral("idle"));

        Q_EMIT app.mediaBridge()->playableMediaReady(
            QStringLiteral("full:mk-pending"));
        QTest::qWait(100);
        QCOMPARE(vp->fetchState(), QStringLiteral("idle"));
        QVERIFY2(!vp->playing(),
                 "a late fetch completion started the paused clip");
        vp->stop();
    }

    void silenceSkippingJumpsLongSilencesAndKeepsOriginalTime()
    {
        AppController app(AppController::MockBackend);
        auto *vp = app.voicePlayback();
        app.settings()->setVoiceSkipSilence(true);
        const QString tone = QUrl::fromLocalFile(m_gapClip).toString();
        vp->setSourceResolverForTest([tone](const QString &mediaKey) {
            return mediaKey == QLatin1String("mk-gap") ? tone : QString();
        });
        vp->play(QStringLiteral("$gap"), kRoomA, QStringLiteral("mk-gap"),
                 voiceMeta(QStringLiteral("Alice")));
        QVERIFY(vp->isVoice());
        QTRY_VERIFY_WITH_TIMEOUT(vp->loaded() && vp->seekable(), 5000);
        QTRY_VERIFY_WITH_TIMEOUT(vp->duration() > 3500, 5000);
        QVERIFY2(qAbs(vp->duration() - 4000) <= 50,
                 qPrintable(QString::number(vp->duration())));

        // The silence sits at 0.4-2.4 s of the clip. Without the skip the
        // position can only cross 2400 after 2.4 s of real playback, so a
        // crossing within 1.8 s of readiness can only come from the skip.
        QElapsedTimer sinceReady;
        sinceReady.start();
        QTRY_VERIFY_WITH_TIMEOUT(vp->position() >= 2400, 15000);
        QVERIFY2(sinceReady.elapsed() < 1800,
                 qPrintable(QStringLiteral("the position crossed 2400 after "
                                          "%1 ms of playback")
                                .arg(sinceReady.elapsed())));
        QVERIFY(vp->silenceSkippedRecently());
        vp->pause();
        QTRY_VERIFY(!vp->playing());
        QTest::qWait(2700);
        QVERIFY2(!vp->silenceSkippedRecently(),
                 "the skipped-silence note never cleared");
        vp->stop();
        QVERIFY(!vp->silenceSkippedRecently());
    }

    void silenceSkippingStaysOffByDefaultAndForAudioFiles()
    {
        AppController app(AppController::MockBackend);
        auto *vp = app.voicePlayback();
        const QString tone = QUrl::fromLocalFile(m_gapClip).toString();
        vp->setSourceResolverForTest([tone](const QString &mediaKey) {
            return mediaKey == QLatin1String("mk-gap") ? tone : QString();
        });
        vp->play(QStringLiteral("$gap"), kRoomA, QStringLiteral("mk-gap"),
                 voiceMeta(QStringLiteral("Alice")));
        QTRY_VERIFY_WITH_TIMEOUT(vp->loaded(), 5000);
        QTest::qWait(1600);
        QVERIFY2(vp->position() < 2000,
                 qPrintable(QStringLiteral("position %1 without the setting")
                                .arg(vp->position())));
        QVERIFY(!vp->silenceSkippedRecently());
        vp->stop();

        app.settings()->setVoiceSkipSilence(true);
        vp->play(QStringLiteral("$gapfile"), kRoomA, QStringLiteral("mk-gap"),
                 { { QStringLiteral("isVoice"), false },
                   { QStringLiteral("filename"), QStringLiteral("song.wav") } });
        QTRY_VERIFY_WITH_TIMEOUT(vp->loaded(), 5000);
        QTest::qWait(1600);
        QVERIFY2(vp->position() < 2200,
                 qPrintable(QStringLiteral("audio file position %1")
                                .arg(vp->position())));
        QVERIFY(!vp->silenceSkippedRecently());
        vp->stop();
    }

    void voiceLevelingScalesQuietClipsAndOnlyVoiceOnes()
    {
        AppController app(AppController::MockBackend);
        auto *vp = app.voicePlayback();
        installSources(vp);
        app.settings()->setMediaVolume(0.25);
        vp->play(QStringLiteral("$one"), kRoomA, QStringLiteral("mk-one"),
                 voiceMeta(QStringLiteral("Alice")));
        QTRY_VERIFY(vp->loaded());
        QTRY_VERIFY_WITH_TIMEOUT(
            qAbs(vp->audioOutput()->volume() - 0.25f) < 0.01f, 5000);
        vp->stop();

        app.settings()->setVoiceLevelVolume(true);
        const QString quiet = QUrl::fromLocalFile(m_quietClip).toString();
        vp->setSourceResolverForTest([quiet](const QString &mediaKey) {
            return mediaKey == QLatin1String("mk-quiet") ? quiet : QString();
        });
        vp->play(QStringLiteral("$quiet"), kRoomA, QStringLiteral("mk-quiet"),
                 voiceMeta(QStringLiteral("Alice")));
        // The clip's speech level (~0.021 RMS) is under a quarter of the
        // target, so the gain is clamped at 4x: 0.25 * 4 = 1.0.
        QTRY_VERIFY_WITH_TIMEOUT(
            qAbs(vp->audioOutput()->volume() - 1.0f) < 0.02f, 8000);
        app.settings()->setVoiceLevelVolume(false);
        QTRY_VERIFY_WITH_TIMEOUT(
            qAbs(vp->audioOutput()->volume() - 0.25f) < 0.02f, 5000);

        app.settings()->setVoiceLevelVolume(true);
        vp->play(QStringLiteral("$file"), kRoomA, QStringLiteral("mk-quiet"),
                 { { QStringLiteral("isVoice"), false },
                   { QStringLiteral("filename"), QStringLiteral("song.wav") } });
        QTRY_VERIFY(vp->loaded());
        QTest::qWait(300);
        QVERIFY2(qAbs(vp->audioOutput()->volume() - 0.25f) < 0.02f,
                 qPrintable(QString::number(vp->audioOutput()->volume())));
        vp->stop();
    }
};

QTEST_MAIN(VoicePlaybackTest)
#include "VoicePlaybackTest.moc"
