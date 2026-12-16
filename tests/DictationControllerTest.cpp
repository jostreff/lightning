// Dictation is bound to the composer that started it: every stop path releases
// the microphone and a stale or different composer never receives the text.

#include "ai/AiController.h"
#include "ai/AiModelManager.h"
#include "ai/DictationAudioInput.h"
#include "ai/UtteranceSegmenter.h"
#include "app/AppController.h"
#include "auth/AuthManager.h"
#include "calls/CallController.h"
#include "calls/SfuCallController.h"
#include "matrix/CallSignal.h"
#include "matrix/MockMatrixClient.h"
#include "media/VoiceRecorder.h"

#include <QAudioFormat>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QVariantMap>
#include <QtTest>

#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>

using lightning::ai::AiController;
using lightning::ai::DictationAudioInput;
using lightning::ai::UtteranceSegmenter;

namespace {

constexpr double kPi = 3.14159265358979323846;

QByteArray silenceS16(int ms)
{
    return QByteArray(ms * UtteranceSegmenter::kSampleRate / 1000
                          * DictationAudioInput::kBytesPerSample,
                      '\0');
}

QByteArray toneS16(int ms, double amplitude, double frequency = 440.0)
{
    const int samples = ms * UtteranceSegmenter::kSampleRate / 1000;
    QByteArray out(samples * DictationAudioInput::kBytesPerSample, '\0');
    auto *dst = reinterpret_cast<qint16 *>(out.data());
    for (int i = 0; i < samples; ++i) {
        const double value =
            amplitude * std::sin(2.0 * kPi * frequency * i
                                 / UtteranceSegmenter::kSampleRate);
        dst[i] = static_cast<qint16>(
            std::lround(std::clamp(value, -1.0, 1.0) * 32767.0));
    }
    return out;
}

QAudioFormat s16Format()
{
    QAudioFormat format;
    format.setSampleRate(16000);
    format.setChannelCount(1);
    format.setSampleFormat(QAudioFormat::Int16);
    return format;
}

struct FakeCaptureState
{
    QAudioFormat format = s16Format();
    std::function<void(const QByteArray &)> data;
    std::function<void()> failed;
    bool started = false;
    bool released = false;

    void deliver(const QByteArray &bytes)
    {
        if (data)
            data(bytes);
    }

    void fail()
    {
        const std::function<void()> callback = failed;
        if (callback)
            callback();
    }
};

class FakeCaptureStream final : public DictationAudioInput::CaptureStream
{
public:
    explicit FakeCaptureStream(std::shared_ptr<FakeCaptureState> state)
        : m_state(std::move(state))
    {
    }

    QAudioFormat format() const override { return m_state->format; }

    void start(std::function<void(const QByteArray &)> data,
               std::function<void()> failed) override
    {
        m_state->data = std::move(data);
        m_state->failed = std::move(failed);
        m_state->started = true;
        m_state->released = false;
    }

    void stop() override
    {
        m_state->released = true;
        m_state->data = nullptr;
        m_state->failed = nullptr;
    }

    bool released() const override { return m_state->released; }

private:
    std::shared_ptr<FakeCaptureState> m_state;
};

class FakeRecorder : public VoiceRecorder
{
public:
    bool isRecording = false;
    bool isProcessing = false;

    bool recording() const override { return isRecording; }
    bool processing() const override { return isProcessing; }

    bool start() override
    {
        if (isRecording || isProcessing)
            return false;
        isRecording = true;
        return true;
    }

    void cancel() override
    {
        isRecording = false;
        isProcessing = false;
    }

    void stop() override
    {
        if (!isRecording && !isProcessing)
            return;
        isRecording = false;
        isProcessing = false;
        Q_EMIT ready(QString(), QString(), 0, {});
    }
};

} // namespace

class DictationControllerTest : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_dataHome;
    QTemporaryDir m_configHome;
    std::unique_ptr<AppController> m_app;
    AiController *m_ai = nullptr;
    QObject *m_dictation = nullptr;
    std::shared_ptr<FakeCaptureState> m_audioState;
    DictationAudioInput *m_audio = nullptr;

    QString runtimeDir() const
    {
        return QFileInfo(QStringLiteral(AI_MOCK_RUNTIME)).absolutePath();
    }

    bool login()
    {
        QSignalSpy spy(m_app->auth(), &AuthManager::loginSucceeded);
        m_app->auth()->login(QStringLiteral("https://mock.local"),
                             QStringLiteral("alice"), QStringLiteral("unused"));
        return spy.wait(3000);
    }

    bool writeModel(const QString &root)
    {
        const QString dir =
            root + QStringLiteral("/mock/mock-dictation");
        if (!QDir().mkpath(dir))
            return false;
        QFile file(dir + QStringLiteral("/model.bin"));
        if (!file.open(QIODevice::WriteOnly))
            return false;
        file.write("MOCKMODEL");
        file.close();

        const QJsonObject record{
            { QStringLiteral("id"), QStringLiteral("mock-dictation") },
            { QStringLiteral("engine"), QStringLiteral("mock") },
            { QStringLiteral("format"), QStringLiteral("mock") },
            { QStringLiteral("displayName"), QStringLiteral("Mock dictation") },
            { QStringLiteral("size"), 9 },
            { QStringLiteral("capabilities"),
              QJsonArray{ QStringLiteral("dictation") } },
            { QStringLiteral("languages"),
              QJsonArray{ QStringLiteral("en"), QStringLiteral("de") } },
            { QStringLiteral("files"),
              QJsonArray{ QJsonObject{
                  { QStringLiteral("name"), QStringLiteral("model.bin") },
                  { QStringLiteral("size"), 9 } } } },
        };
        QFile modelJson(dir + QStringLiteral("/model.json"));
        if (!modelJson.open(QIODevice::WriteOnly | QIODevice::Truncate))
            return false;
        modelJson.write(QJsonDocument(record).toJson());
        return true;
    }

    bool prepare()
    {
        m_app = std::make_unique<AppController>(AppController::MockBackend);
        if (!login())
            return false;
        m_ai = qobject_cast<AiController *>(m_app->ai());
        if (!m_ai)
            return false;
        if (!writeModel(m_ai->modelManager()->storeRoot()))
            return false;
        m_ai->engineRegistry()->setSearchDirectoriesForTest({ runtimeDir() });
        m_ai->setEnabled(true);
        m_ai->setCapabilityEnabled(QStringLiteral("dictation"), true);
        m_ai->setLabsVisible(true);
        m_dictation = m_ai->property("dictation").value<QObject *>();
        if (!m_dictation)
            return false;

        m_audioState = std::make_shared<FakeCaptureState>();
        m_audio = new DictationAudioInput(this);
        const std::shared_ptr<FakeCaptureState> state = m_audioState;
        m_audio->setStreamFactoryForTest(
            [state](const QByteArray &, QString *) {
                return std::make_unique<FakeCaptureStream>(state);
            });
        QMetaObject::invokeMethod(m_dictation, "setAudioInputForTest",
                                  Q_ARG(QObject *, m_audio));
        QMetaObject::invokeMethod(m_dictation, "setCaptureCapForTest",
                                  Q_ARG(int, 5000));
        return QTest::qWaitFor(
            [this] {
                return m_ai->availability(QStringLiteral("dictation"))
                    == QLatin1String("ready");
            },
            5000);
    }

    QVariantMap ownerOf(const QString &kind) const
    {
        QVariantMap owner;
        QMetaObject::invokeMethod(
            m_app.get(), "dictationOwner", Qt::DirectConnection,
            Q_RETURN_ARG(QVariantMap, owner), Q_ARG(QString, kind),
            Q_ARG(QString, QString()));
        return owner;
    }

    bool startCapture(const QVariantMap &owner)
    {
        if (m_audioState) {
            m_audioState->started = false;
            m_audioState->released = false;
        }
        bool started = false;
        const bool invoked = QMetaObject::invokeMethod(
            m_dictation, "start", Qt::DirectConnection,
            Q_RETURN_ARG(bool, started), Q_ARG(QVariantMap, owner));
        return invoked && started;
    }

    void feedUtterance()
    {
        m_audioState->deliver(toneS16(1000, 0.5));
        m_audioState->deliver(silenceS16(700));
    }

    QString stoppedReason(const QSignalSpy &spy) const
    {
        if (spy.isEmpty())
            return {};
        return spy.last().at(0).toString();
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_dataHome.isValid());
        QVERIFY(m_configHome.isValid());
        qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        qputenv("LIGHTNING_AI_ALLOW_MOCK", "1");
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClient"));
        QCoreApplication::setApplicationName(QStringLiteral("matrix-client"));
        qRegisterMetaType<lightning::ai::JobResult>("lightning::ai::JobResult");
    }

    void init()
    {
        m_audioState.reset();
        m_audio = nullptr;
        m_dictation = nullptr;
        m_ai = nullptr;
        m_app.reset();
        QSettings().clear();
        QDir(m_dataHome.path()).removeRecursively();
        QDir(m_configHome.path()).removeRecursively();
        QDir().mkpath(m_dataHome.path());
        QDir().mkpath(m_configHome.path());
    }

    void emitsUtteranceForTheStartingComposer()
    {
        QVERIFY(prepare());
        m_app->setCurrentRoomId(QStringLiteral("!room-a:mock.local"));
        const QVariantMap owner = ownerOf(QStringLiteral("room"));
        QVERIFY(startCapture(owner));
        QSignalSpy utterances(
            m_dictation, SIGNAL(utteranceReady(QVariantMap, QString)));

        feedUtterance();

        QTRY_VERIFY_WITH_TIMEOUT(utterances.count() == 1, 15000);
        const QVariantMap delivered =
            utterances.first().at(0).value<QVariantMap>();
        QCOMPARE(delivered.value(QStringLiteral("accountId")).toString(),
                 owner.value(QStringLiteral("accountId")).toString());
        QCOMPARE(delivered.value(QStringLiteral("roomId")).toString(),
                 owner.value(QStringLiteral("roomId")).toString());
        QCOMPARE(delivered.value(QStringLiteral("paneId")).toString(),
                 owner.value(QStringLiteral("paneId")).toString());
        QVERIFY(!utterances.first().at(1).toString().isEmpty());
    }

    void twoOwnersCannotShareOneCapture()
    {
        QVERIFY(prepare());
        const QString room = QStringLiteral("!general:mock.local");
        m_app->setCurrentRoomId(room);
        m_app->thread()->openThread(room, QStringLiteral("$dictation-root"));
        QTRY_VERIFY_WITH_TIMEOUT(m_app->thread()->active(), 3000);
        const QVariantMap roomOwner = ownerOf(QStringLiteral("room"));
        const QVariantMap threadOwner = ownerOf(QStringLiteral("thread"));
        QVERIFY(!roomOwner.value(QStringLiteral("paneId")).toString().isEmpty());
        QVERIFY(startCapture(roomOwner));
        QSignalSpy utterances(
            m_dictation, SIGNAL(utteranceReady(QVariantMap, QString)));

        QVERIFY(!startCapture(threadOwner));
        QCOMPARE(m_dictation->property("errorId").toString(),
                 QStringLiteral("microphone_busy"));
        QVERIFY(QMetaObject::invokeMethod(m_dictation, "revalidate"));
        feedUtterance();

        QTRY_VERIFY_WITH_TIMEOUT(utterances.count() == 1, 15000);
        const QVariantMap delivered = utterances.first().at(0).toMap();
        QCOMPARE(delivered.value(QStringLiteral("paneId")).toString(),
                 roomOwner.value(QStringLiteral("paneId")).toString());
        QVERIFY(delivered.value(QStringLiteral("threadRootId"))
                    .toString().isEmpty());
    }

    void stopReleasesAndReportsStopped()
    {
        QVERIFY(prepare());
        m_app->setCurrentRoomId(QStringLiteral("!room-a:mock.local"));
        QVERIFY(startCapture(ownerOf(QStringLiteral("room"))));
        QSignalSpy stopped(m_dictation, SIGNAL(stopped(QString)));
        QSignalSpy utterances(
            m_dictation, SIGNAL(utteranceReady(QVariantMap, QString)));

        QVERIFY(QMetaObject::invokeMethod(m_dictation, "stop"));
        QTRY_VERIFY_WITH_TIMEOUT(stopped.count() > 0, 3000);
        QCOMPARE(stoppedReason(stopped), QStringLiteral("stopped"));
        QTRY_VERIFY_WITH_TIMEOUT(m_audio->released(), 3000);
        QCOMPARE(m_audio->bufferedBytesForTest(), qint64(0));
        QTest::qWait(100);
        QCOMPARE(utterances.count(), 0);
    }

    void restartWaitsForTheStoppedCaptureToFinish()
    {
        QVERIFY(prepare());
        m_app->setCurrentRoomId(QStringLiteral("!room-a:mock.local"));
        const QVariantMap owner = ownerOf(QStringLiteral("room"));
        QVERIFY(startCapture(owner));
        QSignalSpy stopped(m_dictation, SIGNAL(stopped(QString)));
        QSignalSpy utterances(m_dictation,
                              SIGNAL(utteranceReady(QVariantMap, QString)));
        m_audioState->deliver(toneS16(250, 0.5));

        QVERIFY(QMetaObject::invokeMethod(m_dictation, "stop"));
        QVERIFY(m_dictation->property("processing").toBool());
        bool restarted = true;
        QVERIFY(QMetaObject::invokeMethod(
            m_dictation, "start", Qt::DirectConnection,
            Q_RETURN_ARG(bool, restarted), Q_ARG(QVariantMap, owner)));
        QVERIFY(!restarted);

        QTRY_COMPARE_WITH_TIMEOUT(utterances.count(), 1, 15000);
        QCOMPARE(stopped.count(), 1);
        QCOMPARE(stoppedReason(stopped), QStringLiteral("stopped"));
        QVERIFY(m_audio->released());
    }

    void cancelDropsThePendingUtteranceAndReleases()
    {
        QVERIFY(prepare());
        m_app->setCurrentRoomId(QStringLiteral("!room-a:mock.local"));
        QVERIFY(startCapture(ownerOf(QStringLiteral("room"))));
        QSignalSpy stopped(m_dictation, SIGNAL(stopped(QString)));
        QSignalSpy utterances(
            m_dictation, SIGNAL(utteranceReady(QVariantMap, QString)));
        m_audioState->deliver(toneS16(250, 0.5));

        QVERIFY(QMetaObject::invokeMethod(m_dictation, "cancel"));
        QTRY_VERIFY_WITH_TIMEOUT(stopped.count() > 0, 3000);
        QCOMPARE(stoppedReason(stopped), QStringLiteral("cancelled"));
        QTRY_VERIFY_WITH_TIMEOUT(m_audio->released(), 3000);
        QTest::qWait(100);
        QCOMPARE(utterances.count(), 0);
    }

    void captureCapStopsAndReleases()
    {
        QVERIFY(prepare());
        m_app->setCurrentRoomId(QStringLiteral("!room-a:mock.local"));
        QVERIFY(startCapture(ownerOf(QStringLiteral("room"))));
        QSignalSpy stopped(m_dictation, SIGNAL(stopped(QString)));
        QVERIFY(QMetaObject::invokeMethod(m_dictation, "setCaptureCapForTest",
                                          Q_ARG(int, 200)));
        QVERIFY(QMetaObject::invokeMethod(m_dictation, "stop"));
        QVERIFY(startCapture(ownerOf(QStringLiteral("room"))));

        QTRY_COMPARE_WITH_TIMEOUT(stoppedReason(stopped),
                                  QStringLiteral("time_limit"), 3000);
        QTRY_VERIFY_WITH_TIMEOUT(m_audio->released(), 3000);
        QVERIFY(!m_dictation->property("active").toBool());
    }

    void roomChangeCancelsAndReleases()
    {
        QVERIFY(prepare());
        m_app->setCurrentRoomId(QStringLiteral("!room-a:mock.local"));
        QVERIFY(startCapture(ownerOf(QStringLiteral("room"))));
        QSignalSpy stopped(m_dictation, SIGNAL(stopped(QString)));
        QSignalSpy utterances(
            m_dictation, SIGNAL(utteranceReady(QVariantMap, QString)));
        m_audioState->deliver(toneS16(250, 0.5));

        m_app->setCurrentRoomId(QStringLiteral("!room-b:mock.local"));

        QTRY_VERIFY_WITH_TIMEOUT(stopped.count() > 0, 3000);
        QCOMPARE(stoppedReason(stopped), QStringLiteral("room_changed"));
        QTRY_VERIFY_WITH_TIMEOUT(m_audio->released(), 3000);
        QTest::qWait(100);
        QCOMPARE(utterances.count(), 0);
    }

    void accountChangeCancelsAndReleases()
    {
        QVERIFY(prepare());
        m_app->setCurrentRoomId(QStringLiteral("!room-a:mock.local"));
        QVERIFY(startCapture(ownerOf(QStringLiteral("room"))));
        QSignalSpy stopped(m_dictation, SIGNAL(stopped(QString)));
        m_audioState->deliver(toneS16(250, 0.5));

        m_ai->clearAll();

        QTRY_VERIFY_WITH_TIMEOUT(stopped.count() > 0, 3000);
        QCOMPARE(stoppedReason(stopped), QStringLiteral("account_changed"));
        QTRY_VERIFY_WITH_TIMEOUT(m_audio->released(), 3000);
    }

    void deviceLossCancelsAndReleases()
    {
        QVERIFY(prepare());
        m_app->setCurrentRoomId(QStringLiteral("!room-a:mock.local"));
        QVERIFY(startCapture(ownerOf(QStringLiteral("room"))));
        QSignalSpy stopped(m_dictation, SIGNAL(stopped(QString)));
        m_audioState->deliver(toneS16(250, 0.5));

        m_audioState->fail();

        QTRY_VERIFY_WITH_TIMEOUT(stopped.count() > 0, 3000);
        QCOMPARE(stoppedReason(stopped), QStringLiteral("device_lost"));
        QTRY_VERIFY_WITH_TIMEOUT(m_audio->released(), 3000);
        QVERIFY(!m_dictation->property("errorId").toString().isEmpty());
    }

    void capabilityOffCancelsAndReleases()
    {
        QVERIFY(prepare());
        m_app->setCurrentRoomId(QStringLiteral("!room-a:mock.local"));
        QVERIFY(startCapture(ownerOf(QStringLiteral("room"))));
        QSignalSpy stopped(m_dictation, SIGNAL(stopped(QString)));

        m_ai->setCapabilityEnabled(QStringLiteral("dictation"), false);

        QTRY_VERIFY_WITH_TIMEOUT(stopped.count() > 0, 3000);
        QCOMPARE(stoppedReason(stopped),
                 QStringLiteral("capability_disabled"));
        QTRY_VERIFY_WITH_TIMEOUT(m_audio->released(), 3000);
    }

    void masterOffCancelsAndReleases()
    {
        QVERIFY(prepare());
        m_app->setCurrentRoomId(QStringLiteral("!room-a:mock.local"));
        QVERIFY(startCapture(ownerOf(QStringLiteral("room"))));
        QSignalSpy stopped(m_dictation, SIGNAL(stopped(QString)));

        m_ai->setEnabled(false);

        QTRY_VERIFY_WITH_TIMEOUT(stopped.count() > 0, 3000);
        QCOMPARE(stoppedReason(stopped),
                 QStringLiteral("capability_disabled"));
        QTRY_VERIFY_WITH_TIMEOUT(m_audio->released(), 3000);
    }

    void recordingAndDictationExcludeEachOther()
    {
        QVERIFY(prepare());
        m_app->setCurrentRoomId(QStringLiteral("!room-a:mock.local"));
        auto owned = std::make_unique<FakeRecorder>();
        FakeRecorder *recorder = owned.get();
        m_app->setVoiceRecorderForTest(std::move(owned));

        QVERIFY(m_app->startVoiceRecording(QStringLiteral("room")));
        QVERIFY(recorder->isRecording);
        QVERIFY(!startCapture(ownerOf(QStringLiteral("room"))));
        QCOMPARE(m_dictation->property("errorId").toString(),
                 QStringLiteral("microphone_busy"));
        m_app->cancelVoiceRecording();

        const QVariantMap owner = ownerOf(QStringLiteral("room"));
        QVERIFY(startCapture(owner));
        QVERIFY(m_app->voiceRecordingBusy());
        QVERIFY(!m_app->startVoiceRecording(QStringLiteral("room")));
        QVERIFY(!m_app->startVoiceRecording(QStringLiteral("thread")));
        QVERIFY(QMetaObject::invokeMethod(m_dictation, "cancel"));
        QVERIFY(!m_app->voiceRecordingBusy());
    }

    void fakeRecorderStopThroughBaseFiresReady()
    {
        FakeRecorder recorder;
        VoiceRecorder *base = &recorder;
        QSignalSpy ready(base, &VoiceRecorder::ready);

        QVERIFY(base->start());
        QVERIFY(recorder.isRecording);
        base->stop();

        QCOMPARE(ready.count(), 1);
        QVERIFY(!recorder.isRecording);
        QVERIFY(!recorder.isProcessing);
    }

    void threadCloseCancelsThreadCapture()
    {
        QVERIFY(prepare());
        const QString room = QStringLiteral("!general:mock.local");
        m_app->setCurrentRoomId(room);
        m_app->thread()->openThread(room, QStringLiteral("$dictation-root"));
        QTRY_VERIFY_WITH_TIMEOUT(m_app->thread()->active(), 3000);
        const QVariantMap owner = ownerOf(QStringLiteral("thread"));
        QCOMPARE(owner.value(QStringLiteral("threadRootId")).toString(),
                 QStringLiteral("$dictation-root"));
        QVERIFY(startCapture(owner));
        QSignalSpy stopped(m_dictation, SIGNAL(stopped(QString)));
        QSignalSpy utterances(
            m_dictation, SIGNAL(utteranceReady(QVariantMap, QString)));
        m_audioState->deliver(toneS16(250, 0.5));

        m_app->thread()->close();

        QTRY_COMPARE_WITH_TIMEOUT(stoppedReason(stopped),
                                  QStringLiteral("thread_changed"), 3000);
        QTRY_VERIFY_WITH_TIMEOUT(m_audio->released(), 3000);
        QTest::qWait(100);
        QCOMPARE(utterances.count(), 0);
    }

    void windowCloseCancelsAndReleases()
    {
        QVERIFY(prepare());
        m_app->setCurrentRoomId(QStringLiteral("!room-a:mock.local"));
        QVERIFY(startCapture(ownerOf(QStringLiteral("room"))));
        QSignalSpy stopped(m_dictation, SIGNAL(stopped(QString)));
        QSignalSpy utterances(
            m_dictation, SIGNAL(utteranceReady(QVariantMap, QString)));
        m_audioState->deliver(toneS16(250, 0.5));

        QVERIFY(QMetaObject::invokeMethod(m_app.get(),
                                          "applicationQuitIntended"));

        QTRY_COMPARE_WITH_TIMEOUT(stoppedReason(stopped),
                                  QStringLiteral("window_closed"), 3000);
        QTRY_VERIFY_WITH_TIMEOUT(m_audio->released(), 3000);
        QTest::qWait(100);
        QCOMPARE(utterances.count(), 0);
    }

    void legacyCallRefusesDictation()
    {
        QVERIFY(prepare());
        const QString room = QStringLiteral("!dm-bob:mock.local");
        m_app->setCurrentRoomId(QStringLiteral("!general:mock.local"));
        auto *mock = m_app->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        MemberInfo self;
        self.userId = QStringLiteral("@alice:mock.local");
        self.displayName = QStringLiteral("Alice");
        m_app->calls()->setOwnUserId(self.userId);
        mock->setRoomMemberForTest(room, self);
        CallSignal invite;
        invite.kind = CallSignal::Kind::Invite;
        invite.roomId = room;
        invite.eventId = QStringLiteral("$dictation-invite");
        invite.sender = QStringLiteral("@bob:mock.local");
        invite.callId = QStringLiteral("dictation-call");
        invite.partyId = QStringLiteral("peer-party");
        invite.lifetimeMs = 60000;
        invite.originServerTs = QDateTime::currentMSecsSinceEpoch();
        invite.version = QStringLiteral("1");
        invite.sessionType = QStringLiteral("offer");
        invite.hasDescription = true;
        mock->emitCallSignalForTest(invite);
        QTRY_COMPARE_WITH_TIMEOUT(m_app->calls()->state(),
                                  CallController::State::Ringing, 3000);

        QVERIFY(!startCapture(ownerOf(QStringLiteral("room"))));
        QCOMPARE(m_dictation->property("errorId").toString(),
                 QStringLiteral("call_active"));
    }

    void activeCallRefusesDictation()
    {
        QVERIFY(prepare());
        m_app->setCurrentRoomId(QStringLiteral("!room-a:mock.local"));
        m_app->groupCall()->setCallStateForTest(
            SfuCallController::State::Connected);
        QVERIFY(QMetaObject::invokeMethod(m_app->groupCall(), "stateChanged"));

        QVERIFY(!startCapture(ownerOf(QStringLiteral("room"))));
        QCOMPARE(m_dictation->property("errorId").toString(),
                 QStringLiteral("call_active"));
    }

    void callStartCancelsRunningDictation()
    {
        QVERIFY(prepare());
        m_app->setCurrentRoomId(QStringLiteral("!room-a:mock.local"));
        QVERIFY(startCapture(ownerOf(QStringLiteral("room"))));
        QSignalSpy stopped(m_dictation, SIGNAL(stopped(QString)));
        m_audioState->deliver(toneS16(250, 0.5));

        m_app->groupCall()->setCallStateForTest(
            SfuCallController::State::Connected);
        QVERIFY(QMetaObject::invokeMethod(m_app->groupCall(), "stateChanged"));

        QTRY_VERIFY_WITH_TIMEOUT(stopped.count() > 0, 3000);
        QCOMPARE(stoppedReason(stopped), QStringLiteral("call_started"));
        QTRY_VERIFY_WITH_TIMEOUT(m_audio->released(), 3000);
    }
};

QTEST_MAIN(DictationControllerTest)

#include "DictationControllerTest.moc"
