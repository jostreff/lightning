#include "app/SettingsManager.h"
#include "calls/CallSoundPcm.h"
#include "calls/SoundEvents.h"
#include "calls/SoundRegistry.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtEndian>
#include <QtTest/QtTest>

namespace {

QByteArray wavOf(int seconds, int sampleRate, int channels)
{
    const QByteArray data(qint64(seconds) * sampleRate * channels * 2, '\0');
    QByteArray out;
    auto u16 = [&out](quint16 v) {
        const quint16 le = qToLittleEndian(v);
        out.append(reinterpret_cast<const char *>(&le), 2);
    };
    auto u32 = [&out](quint32 v) {
        const quint32 le = qToLittleEndian(v);
        out.append(reinterpret_cast<const char *>(&le), 4);
    };
    out.append("RIFF", 4);
    u32(quint32(36 + data.size()));
    out.append("WAVEfmt ", 8);
    u32(16);
    u16(1);
    u16(quint16(channels));
    u32(quint32(sampleRate));
    u32(quint32(sampleRate * channels * 2));
    u16(quint16(channels * 2));
    u16(16);
    out.append("data", 4);
    u32(quint32(data.size()));
    out.append(data);
    return out;
}

QByteArray brokenDataChunk(const QByteArray &wav)
{
    QByteArray broken = wav;
    // The data chunk size at byte 40 claims far more than the file carries.
    broken[40] = char(0xff);
    broken[41] = char(0xff);
    broken[42] = char(0xff);
    broken[43] = char(0x7f);
    return broken;
}

qint64 storedDurationMs(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return -1;
    const auto pcm = callsound::decodeWav(file.readAll());
    return pcm ? pcm->durationMs() : -1;
}

void writeFile(const QString &path, const QByteArray &bytes)
{
    QFile file(path);
    QVERIFY2(file.open(QIODevice::WriteOnly), qPrintable(path));
    QCOMPARE(file.write(bytes), qint64(bytes.size()));
}

}

class SoundRegistryTest : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_config;
    QTemporaryDir m_data;
    QTemporaryDir m_sounds;

    QString fixture(const char *name) const
    {
        return QStringLiteral(SOUND_FIXTURES_DIR "/") + QLatin1String(name);
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_config.isValid());
        QVERIFY(m_data.isValid());
        QVERIFY(m_sounds.isValid());
        qputenv("XDG_CONFIG_HOME", m_config.path().toUtf8());
        qputenv("XDG_DATA_HOME", m_data.path().toUtf8());
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("sound-registry-test"));
    }

    void builtinsResolveUntilAFileIsChosen()
    {
        SettingsManager settings;
        SoundRegistry registry(&settings, m_sounds.path());
        for (const QString &event : SoundRegistry::events()) {
            QCOMPARE(registry.sourcePath(event),
                     QStringLiteral(":/sounds/%1.wav").arg(event));
            QCOMPARE(registry.sourceUrl(event),
                     QUrl(QStringLiteral("qrc:/sounds/%1.wav").arg(event)));
            QVERIFY(!registry.hasCustom(event));
        }
        QCOMPARE(registry.sourcePath(QStringLiteral("unknown")), QString());
    }

    void importCopiesTheFileAndResolvesTheCopy()
    {
        SettingsManager settings;
        SoundRegistry registry(&settings, m_sounds.path());
        QSignalSpy changed(&registry, &SoundRegistry::changed);
        QCOMPARE(registry.importFile(QStringLiteral("message"), QUrl::fromLocalFile(fixture("tone.wav"))),
                 SoundRegistry::ImportError::None);
        QVERIFY(changed.count() >= 1);
        QVERIFY(registry.hasCustom(QStringLiteral("message")));
        QCOMPARE(registry.customFileName(QStringLiteral("message")),
                 QStringLiteral("message.wav"));
        const QString path = m_sounds.filePath(QStringLiteral("message.wav"));
        QCOMPARE(registry.sourcePath(QStringLiteral("message")), path);
        QVERIFY(QFileInfo::exists(path));
        QFile stored(path);
        QVERIFY(stored.open(QIODevice::ReadOnly));
        QVERIFY(stored.read(12).startsWith("RIFF"));
        QVERIFY(registry.sourcePath(QStringLiteral("mention"))
                == QStringLiteral(":/sounds/mention.wav"));
    }

    void aMissingCustomFileFallsBackToTheBuiltin()
    {
        SettingsManager settings;
        SoundRegistry registry(&settings, m_sounds.path());
        QCOMPARE(registry.importFile(QStringLiteral("message"), QUrl::fromLocalFile(fixture("tone.wav"))),
                 SoundRegistry::ImportError::None);
        const QString path = m_sounds.filePath(QStringLiteral("message.wav"));
        QVERIFY(QFile::remove(path));
        QCOMPARE(registry.sourcePath(QStringLiteral("message")),
                 QStringLiteral(":/sounds/message.wav"));
    }

    void aCorruptCustomFileFallsBackToTheBuiltin()
    {
        SettingsManager settings;
        SoundRegistry registry(&settings, m_sounds.path());
        QCOMPARE(registry.importFile(QStringLiteral("ring"), QUrl::fromLocalFile(fixture("tone.wav"))),
                 SoundRegistry::ImportError::None);
        writeFile(m_sounds.filePath(QStringLiteral("ring.wav")),
                  QByteArrayLiteral("not a wave file at all"));
        QCOMPARE(registry.sourcePath(QStringLiteral("ring")),
                 QStringLiteral(":/sounds/ring.wav"));
    }

    void resetRemovesTheCopyAndTheSetting()
    {
        SettingsManager settings;
        SoundRegistry registry(&settings, m_sounds.path());
        QCOMPARE(registry.importFile(QStringLiteral("join"), QUrl::fromLocalFile(fixture("tone.wav"))),
                 SoundRegistry::ImportError::None);
        QVERIFY(QFileInfo::exists(m_sounds.filePath(QStringLiteral("join.wav"))));
        registry.resetSound(QStringLiteral("join"));
        QVERIFY(!QFileInfo::exists(m_sounds.filePath(QStringLiteral("join.wav"))));
        QVERIFY(!registry.hasCustom(QStringLiteral("join")));
        QVERIFY(settings.customSoundFile(QStringLiteral("join")).isEmpty());
        QCOMPARE(registry.sourcePath(QStringLiteral("join")),
                 QStringLiteral(":/sounds/join.wav"));
    }

    void rejectsOversizeTooLongAndUndecodableFiles()
    {
        SettingsManager settings;
        SoundRegistry registry(&settings, m_sounds.path());
        QCOMPARE(registry.importFile(QStringLiteral("leave"), QUrl::fromLocalFile(fixture("tone.wav"))),
                 SoundRegistry::ImportError::None);
        const QString original = registry.sourcePath(QStringLiteral("leave"));

        const QString oversized = m_sounds.filePath(QStringLiteral("oversized.bin"));
        writeFile(oversized, QByteArray(2 * 1024 * 1024 + 1, 'x'));
        QCOMPARE(registry.importFile(QStringLiteral("leave"),
                                     QUrl::fromLocalFile(oversized)),
                 SoundRegistry::ImportError::TooLarge);

        const QString longWav = m_sounds.filePath(QStringLiteral("long.wav"));
        writeFile(longWav, wavOf(11, 8000, 1));
        QCOMPARE(registry.importFile(QStringLiteral("leave"),
                                     QUrl::fromLocalFile(longWav)),
                 SoundRegistry::ImportError::TooLong);

        const QString junk = m_sounds.filePath(QStringLiteral("junk.dat"));
        writeFile(junk, QByteArrayLiteral("this is not audio"));
        QCOMPARE(registry.importFile(QStringLiteral("leave"),
                                     QUrl::fromLocalFile(junk)),
                 SoundRegistry::ImportError::Undecodable);

        QCOMPARE(registry.sourcePath(QStringLiteral("leave")), original);
        QVERIFY(!SoundRegistry::errorText(SoundRegistry::ImportError::TooLong)
                     .isEmpty());
    }

    void anInvalidChunkBehindTheRiffPrefixFallsBack()
    {
        SettingsManager settings;
        SoundRegistry registry(&settings, m_sounds.path());
        const QByteArray broken = brokenDataChunk(wavOf(1, 48000, 2));
        writeFile(m_sounds.filePath(QStringLiteral("message.wav")), broken);
        settings.setCustomSoundFile(QStringLiteral("message"),
                                    QStringLiteral("message.wav"));
        QCOMPARE(registry.sourcePath(QStringLiteral("message")),
                 QStringLiteral(":/sounds/message.wav"));

        QByteArray badFormat = wavOf(1, 48000, 2);
        badFormat[20] = 3;
        badFormat[21] = 0;
        writeFile(m_sounds.filePath(QStringLiteral("message.wav")), badFormat);
        QCOMPARE(registry.sourcePath(QStringLiteral("message")),
                 QStringLiteral(":/sounds/message.wav"));

        const QString source = m_sounds.filePath(QStringLiteral("broken.wav"));
        writeFile(source, broken);
        SoundRegistry::setFallbackDecodeForTest(true);
        QCOMPARE(registry.importFile(QStringLiteral("message"),
                                     QUrl::fromLocalFile(source)),
                 SoundRegistry::ImportError::Undecodable);
        SoundRegistry::setFallbackDecodeForTest(false);
    }

    void theFallbackRejectsANon48kWav()
    {
        SettingsManager settings;
        SoundRegistry registry(&settings, m_sounds.path());
        const QString source = m_sounds.filePath(QStringLiteral("8k.wav"));
        writeFile(source, wavOf(1, 8000, 1));
        SoundRegistry::setFallbackDecodeForTest(true);
        QCOMPARE(registry.importFile(QStringLiteral("connected"),
                                     QUrl::fromLocalFile(source)),
                 SoundRegistry::ImportError::Undecodable);
        SoundRegistry::setFallbackDecodeForTest(false);
        QVERIFY(!registry.hasCustom(QStringLiteral("connected")));
        QVERIFY(!QFileInfo::exists(
            m_sounds.filePath(QStringLiteral("connected.wav"))));
    }

    void anOversizedReplacementBeforeTheWorkerOpensIsRejected()
    {
        SettingsManager settings;
        SoundRegistry registry(&settings, m_sounds.path());
        const QString source = m_sounds.filePath(QStringLiteral("chosen.wav"));
        writeFile(source, wavOf(1, 48000, 1));
        QSignalSpy finished(&registry, &SoundRegistry::importFinished);

        SoundRegistry::setImportDelayForTest(300);
        const int request = registry.importSound(
            QStringLiteral("disconnected"), QUrl::fromLocalFile(source));
        writeFile(source, QByteArray(2 * 1024 * 1024 + 1, 'x'));
        SoundRegistry::setImportDelayForTest(0);

        QTRY_VERIFY(([&finished, request] {
            for (const QList<QVariant> &args : finished) {
                if (args.at(0).toInt() == request)
                    return true;
            }
            return false;
        }()));
        QCOMPARE(finished.last().at(0).toInt(), request);
        QVERIFY(!finished.last().at(2).toString().isEmpty());
        QVERIFY(!registry.hasCustom(QStringLiteral("disconnected")));
        QVERIFY(!QFileInfo::exists(
            m_sounds.filePath(QStringLiteral("disconnected.wav"))));
    }

    void destroyingTheRegistryDropsOutstandingImportWork()
    {
        SettingsManager settings;
        auto *registry = new SoundRegistry(&settings, m_sounds.path());
        SoundRegistry::setImportDelayForTest(300);
        registry->importSound(QStringLiteral("hand-raised"),
                              QUrl::fromLocalFile(fixture("tone.wav")));
        delete registry;
        SoundRegistry::setImportDelayForTest(0);
        QTest::qWait(500);
        QVERIFY(!QFileInfo::exists(
            m_sounds.filePath(QStringLiteral("hand-raised.wav"))));
    }

    void aFailedAsyncImportKeepsThePreviousSound()
    {
        SettingsManager settings;
        SoundRegistry registry(&settings, m_sounds.path());
        QSignalSpy finished(&registry, &SoundRegistry::importFinished);

        const int first = registry.importSound(
            QStringLiteral("message"),
            QUrl::fromLocalFile(fixture("tone.wav")));
        QVERIFY(first > 0);
        QTRY_VERIFY(finished.count() >= 1);
        QCOMPARE(finished.last().at(0).toInt(), first);
        QVERIFY(finished.last().at(2).toString().isEmpty());
        const QString previous = registry.sourcePath(QStringLiteral("message"));
        QVERIFY(previous != QStringLiteral(":/sounds/message.wav"));
        QVERIFY(QFileInfo::exists(previous));

        const QString junk = m_sounds.filePath(QStringLiteral("junk-async.dat"));
        writeFile(junk, QByteArrayLiteral("this is not audio"));
        const int second = registry.importSound(
            QStringLiteral("message"), QUrl::fromLocalFile(junk));
        QTRY_VERIFY(finished.count() >= 2);
        QCOMPARE(finished.last().at(0).toInt(), second);
        QVERIFY(!finished.last().at(2).toString().isEmpty());
        QCOMPARE(registry.sourcePath(QStringLiteral("message")), previous);
        QVERIFY(QFileInfo::exists(previous));
    }

    void aSupersededImportDoesNotReplaceTheNewerChoice()
    {
        SettingsManager settings;
        SoundRegistry registry(&settings, m_sounds.path());
        QSignalSpy finished(&registry, &SoundRegistry::importFinished);
        const QString firstPath = m_sounds.filePath(QStringLiteral("first.wav"));
        const QString secondPath = m_sounds.filePath(QStringLiteral("second.wav"));
        writeFile(firstPath, wavOf(1, 48000, 1));
        writeFile(secondPath, wavOf(2, 48000, 1));

        SoundRegistry::setImportDelayForTest(500);
        const int first = registry.importSound(
            QStringLiteral("message"), QUrl::fromLocalFile(firstPath));
        SoundRegistry::setImportDelayForTest(0);
        const int second = registry.importSound(
            QStringLiteral("message"), QUrl::fromLocalFile(secondPath));
        QVERIFY(first != second);
        QTRY_VERIFY(([&finished, second] {
            for (const QList<QVariant> &args : finished) {
                if (args.at(0).toInt() == second)
                    return true;
            }
            return false;
        }()));
        QTest::qWait(700);
        SoundRegistry::setImportDelayForTest(0);
        const qint64 duration =
            storedDurationMs(m_sounds.filePath(QStringLiteral("message.wav")));
        QVERIFY2(duration >= 1900 && duration <= 2100,
                 qPrintable(QString::number(duration)));
    }

    void theChosenFileNamePersistsInSettings()
    {
        {
            SettingsManager settings;
            SoundRegistry registry(&settings, m_sounds.path());
            QCOMPARE(registry.importFile(QStringLiteral("ring"),
                                         QUrl::fromLocalFile(fixture("tone.wav"))),
                     SoundRegistry::ImportError::None);
            QCOMPARE(settings.customSoundFile(QStringLiteral("ring")),
                     QStringLiteral("ring.wav"));
            settings.flushPendingWrites();
        }
        SettingsManager reopened;
        SoundRegistry registry(&reopened, m_sounds.path());
        QCOMPARE(reopened.customSoundFile(QStringLiteral("ring")),
                 QStringLiteral("ring.wav"));
        QCOMPARE(registry.sourcePath(QStringLiteral("ring")),
                 m_sounds.filePath(QStringLiteral("ring.wav")));
    }

    void theSettingsSectionListsEverySoundWithItsControls()
    {
        QFile screen(QStringLiteral(QML_DIR "/SettingsScreen.qml"));
        QVERIFY2(screen.open(QIODevice::ReadOnly), qPrintable(screen.fileName()));
        const QString qml = QString::fromUtf8(screen.readAll());
        QVERIFY(qml.contains(QStringLiteral("objectName: \"soundEventList\"")));
        for (const QString &event : SoundRegistry::events()) {
            QVERIFY2(qml.contains(QStringLiteral("{ event: \"%1\",").arg(event)),
                     qPrintable(event));
        }
        for (const char *needle : { "soundEventRow_", "soundPreview_",
                                    "soundChoose_", "soundReset_",
                                    "app.soundRegistry.importSound",
                                    "app.soundRegistry.resetSound",
                                    "app.callSounds.preview",
                                    "soundFilePicker",
                                    "soundImportRequest",
                                    "onImportFinished" }) {
            QVERIFY2(qml.contains(QLatin1String(needle)), needle);
        }
        for (const char *extension : { "wav", "mp3", "flac", "ogg", "opus",
                                       "m4a", "aac", "aiff" }) {
            QVERIFY2(qml.contains(QLatin1String(extension)), extension);
        }

        QFile player(QStringLiteral(SRC_DIR "/calls/CallSoundPlayer.cpp"));
        QVERIFY(player.open(QIODevice::ReadOnly));
        const QString source = QString::fromUtf8(player.readAll());
        QVERIFY(source.contains(QStringLiteral("m_sourceSnapshot")));
        QVERIFY(source.contains(QStringLiteral("setSourceSnapshot")));

        QFile settings(QStringLiteral(SRC_DIR "/app/SettingsManager.h"));
        QVERIFY(settings.open(QIODevice::ReadOnly));
        QVERIFY(QString::fromUtf8(settings.readAll())
                    .contains(QStringLiteral("customSoundFile")));

        QFile notifications(
            QStringLiteral(SRC_DIR "/notifications/NotificationManager.h"));
        QVERIFY(notifications.open(QIODevice::ReadOnly));
        QVERIFY(QString::fromUtf8(notifications.readAll())
                    .contains(QStringLiteral("setOwnSoundOverride")));
    }

#ifdef HAVE_LIGHTNING_WEBRTC
    void theDecoderHasEveryAdvertisedFormat()
    {
        const QStringList missing = SoundRegistry::missingDecoderElements();
        QVERIFY2(missing.isEmpty(), qPrintable(missing.join(QStringLiteral(", "))));
        QVERIFY(!SoundRegistry::decoderElements().contains(QStringLiteral("filesrc")));
    }

    void commonAudioFormatsDecodeAndResolve()
    {
        SettingsManager settings;
        SoundRegistry registry(&settings, m_sounds.path());
        for (const char *name : { "tone.wav", "tone.mp3", "tone.flac",
                                  "tone.ogg", "tone.m4a", "tone.aac",
                                  "tone.opus", "tone.aiff" }) {
            const QString source = fixture(name);
            QVERIFY2(QFileInfo::exists(source), qPrintable(source));
            QCOMPARE(registry.importFile(QStringLiteral("message"),
                                         QUrl::fromLocalFile(source)),
                     SoundRegistry::ImportError::None);
            const QString stored = m_sounds.filePath(QStringLiteral("message.wav"));
            QCOMPARE(registry.sourcePath(QStringLiteral("message")), stored);
            QFile file(stored);
            QVERIFY(file.open(QIODevice::ReadOnly));
            QCOMPARE(file.read(4), QByteArrayLiteral("RIFF"));
            QVERIFY(file.size() > 44);
            registry.resetSound(QStringLiteral("message"));
        }
    }
#endif
};

QTEST_GUILESS_MAIN(SoundRegistryTest)
#include "SoundRegistryTest.moc"
