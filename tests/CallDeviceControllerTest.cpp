#include <QtTest/QtTest>

#include <QFile>
#include <QRegularExpression>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>

#include "app/SettingsManager.h"
#include "calls/CallDeviceController.h"

class CallDeviceControllerTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        QStandardPaths::setTestModeEnabled(true);
        QVERIFY(m_configHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        QCoreApplication::setOrganizationName(
            QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("call-device-controller-test"));
    }

    void aChosenCameraThatIsNotConnectedIsReportedMissing()
    {
        SettingsManager settings;
        CallDeviceController devices;
        devices.setSettings(&settings);

        settings.setPreferredCameraId(QString());
        auto selection = devices.cameraSelection();
        QVERIFY(selection.id.isEmpty());
        QVERIFY(!selection.preferredMissing);

        settings.setPreferredCameraId(
            QStringLiteral("/dev/video-lightning-test-missing"));
        selection = devices.cameraSelection();
        QVERIFY(selection.id.isEmpty());
        QVERIFY2(selection.preferredMissing,
                 "an unplugged chosen camera left as 'system default'; the "
                 "engine would open the default camera");
        QVERIFY(devices.activeCameraId().isEmpty());

        devices.selectCamera(QString());
        QVERIFY(!devices.cameraSelection().preferredMissing);
        QVERIFY(settings.preferredCameraDescription().isEmpty());
    }

    void aRePickAndTheEndOfAMissingCameraAreAnnounced()
    {
        SettingsManager settings;
        CallDeviceController devices;
        devices.setSettings(&settings);
        const QString gone = QStringLiteral("/dev/video-lightning-test-gone");
        devices.selectCamera(gone);
        QVERIFY(devices.preferredCameraMissing());

        QSignalSpy selection(&devices, &CallDeviceController::selectionChanged);
        QSignalSpy active(&devices,
                          &CallDeviceController::activeDevicesChanged);
        devices.selectCamera(gone);
        QVERIFY2(!selection.isEmpty(),
                 "re-picking the same camera announced nothing");

        selection.clear();
        active.clear();
        devices.selectCamera(QString());
        QVERIFY(!devices.preferredCameraMissing());
        QVERIFY(!selection.isEmpty());
        QVERIFY2(!active.isEmpty(),
                 "missing -> system default keeps the empty id, and the "
                 "engine was never told the camera may open again");
    }

    void aMissingCameraSelectsNoRowAndSaysSo()
    {
        const auto read = [](const char *name) {
            QFile file(QStringLiteral(QML_DIR "/") + QLatin1String(name));
            return file.open(QIODevice::ReadOnly)
                ? QString::fromUtf8(file.readAll()).simplified()
                : QString();
        };
        const QString menu = read("CallDeviceMenu.qml");
        QVERIFY(!menu.isEmpty());
        QVERIFY2(QRegularExpression(QStringLiteral(
                     "root\\.kind === \"camera\"\\) return "
                     "app\\.callDevices\\.activeCameraId === \"\" && "
                     "!app\\.callDevices\\.preferredCameraMissing"))
                     .match(menu)
                     .hasMatch(),
                 "the menu's 'System default' radio is selected while the "
                 "chosen camera is missing");
        QVERIFY(menu.contains(QStringLiteral("\"callMenuCameraMissing\"")));

        const QString settingsUi = read("CallDeviceSettings.qml");
        QVERIFY(!settingsUi.isEmpty());
        QVERIFY2(settingsUi.contains(QStringLiteral(
                     "if (picker.missing) return -1;")),
                 "Settings selects 'System default' while the chosen camera "
                 "is missing");
        QVERIFY(settingsUi.contains(QStringLiteral(
            "return root.activated && app.callDevices.preferredCameraMissing;")));
        QVERIFY(settingsUi.contains(
            QStringLiteral("\"callDeviceCameraMissing\"")));
    }

    void aChosenSpeakerThatIsNotConnectedIsReportedMissing()
    {
        SettingsManager settings;
        CallDeviceController devices;
        devices.setSettings(&settings);

        settings.setPreferredSpeakerId(QString());
        QVERIFY(devices.activeSpeakerId().isEmpty());
        QVERIFY(!devices.preferredSpeakerMissing());
        devices.speakers();

        const QString gone = QStringLiteral("lightning-test-missing-speaker");
        QSignalSpy active(&devices,
                          &CallDeviceController::activeDevicesChanged);
        devices.selectSpeaker(gone);
        QVERIFY2(devices.preferredSpeakerMissing(),
                 "a removed chosen output left no missing state for the menu");
        QVERIFY2(devices.activeSpeakerId().isEmpty(),
                 "the absent chosen output is reported in use");
        QVERIFY(devices.speakerSelection().id.isEmpty());
        QCOMPARE(active.count(), 1);

        QSignalSpy selection(&devices,
                             &CallDeviceController::selectionChanged);
        devices.refreshDevices();
        QVERIFY2(!selection.isEmpty(),
                 "refreshing the device list announced nothing");
        QVERIFY(devices.preferredSpeakerMissing());
        QCOMPARE(active.count(), 1);

        for (const QVariant &row : devices.speakers()) {
            const QVariantMap device = row.toMap();
            QVERIFY(device.value(QStringLiteral("id")).toString() != gone);
            QVERIFY2(!device.value(QStringLiteral("chosen")).toBool(),
                     "a row claims the absent output is chosen");
        }

        devices.selectSpeaker(QString());
        QVERIFY(!devices.preferredSpeakerMissing());
        QVERIFY(settings.preferredSpeakerId().isEmpty());

        devices.speakers();
        disconnect(&settings, nullptr, &devices, nullptr);
        settings.setPreferredSpeakerId(gone);
        QSignalSpy outputs(&devices,
                           &CallDeviceController::audioOutputsChanged);
        devices.refreshDevices();
        QVERIFY(devices.preferredSpeakerMissing());
        QCOMPARE(outputs.count(), 1);
        devices.refreshDevices();
        QCOMPARE(outputs.count(), 1);

        const auto read = [](const char *name) {
            QFile file(QStringLiteral(QML_DIR "/") + QLatin1String(name));
            return file.open(QIODevice::ReadOnly)
                ? QString::fromUtf8(file.readAll()).simplified()
                : QString();
        };
        const QString menu = read("CallDeviceMenu.qml");
        QVERIFY(!menu.isEmpty());
        QVERIFY(menu.contains(QStringLiteral("\"callMenuSpeakerMissing\"")));
        QVERIFY(menu.contains(QStringLiteral(
            "app.callDevices.preferredSpeakerMissing")));
        QVERIFY(menu.contains(
            QStringLiteral("app.callDevices.refreshDevices()")));

        const QString settingsUi = read("CallDeviceSettings.qml");
        QVERIFY(!settingsUi.isEmpty());
        QVERIFY(settingsUi.contains(QStringLiteral(
            "\"callDeviceSpeakerMissing\"")));
        QVERIFY(settingsUi.contains(QStringLiteral(
            "active: root.activated && app.callDevices.preferredSpeakerMissing")));
        QVERIFY(read("CallHeaderBar.qml").contains(QStringLiteral(
            "warn: app.callDevices.preferredSpeakerMissing")));
    }

    void aStaleChosenSpeakerDropsWhenTheServerSaysItIsGone()
    {
        SettingsManager settings;
        CallDeviceController devices;
        devices.setSettings(&settings);
        const auto row = [](const QString &id, bool isDefault) {
            QVariantMap device;
            device.insert(QStringLiteral("id"), id);
            device.insert(QStringLiteral("description"), id);
            device.insert(QStringLiteral("isDefault"), isDefault);
            return QVariant(device);
        };
        // Qt still lists null2; nothing has contradicted it yet.
        devices.setAudioDevicesForTest(
            {row(QStringLiteral("null"), true),
             row(QStringLiteral("null2"), false)},
            {});

        devices.selectSpeaker(QStringLiteral("null2"));
        QVERIFY(!devices.preferredSpeakerMissing());
        QCOMPARE(devices.activeSpeakerId(), QStringLiteral("null2"));
        QCOMPARE(devices.speakers().size(), 2);

        // The sound server no longer has null2.
        devices.applyPresentAudioForTest({QStringLiteral("null")}, {});
        QVERIFY2(devices.preferredSpeakerMissing(),
                 "the stale Qt list kept the removed output in use");
        QVERIFY2(devices.activeSpeakerId().isEmpty(),
                 "the removed output is reported as the active one");
        QVERIFY(devices.speakerSelection().id.isEmpty());

        const QVariantList speakers = devices.speakers();
        QCOMPARE(speakers.size(), 1);
        const QVariantMap only = speakers.first().toMap();
        QCOMPARE(only.value(QStringLiteral("id")).toString(),
                 QStringLiteral("null"));
        QVERIFY2(only.value(QStringLiteral("active")).toBool(),
                 "the checkmark did not move to the default output");
        QVERIFY2(!only.value(QStringLiteral("chosen")).toBool(),
                 "the default output claims to be the chosen one");

        devices.refreshDevices();
        QVERIFY(devices.preferredSpeakerMissing());
        QCOMPARE(devices.speakers().size(), 1);
    }

    void aStalePinnedMicrophoneDropsWhenTheServerSaysItIsGone()
    {
        SettingsManager settings;
        CallDeviceController devices;
        devices.setSettings(&settings);
        const auto row = [](const QString &id, bool isDefault) {
            QVariantMap device;
            device.insert(QStringLiteral("id"), id);
            device.insert(QStringLiteral("description"), id);
            device.insert(QStringLiteral("isDefault"), isDefault);
            return QVariant(device);
        };
        devices.setAudioDevicesForTest(
            {row(QStringLiteral("null"), true)},
            {row(QStringLiteral("null.monitor"), true),
             row(QStringLiteral("virtmic"), false)});

        devices.selectMicrophone(QStringLiteral("virtmic"));
        devices.setMicrophonePinned(true);
        QVERIFY(!devices.preferredMicrophoneMissing());
        QCOMPARE(devices.activeMicrophoneId(), QStringLiteral("virtmic"));
        QCOMPARE(devices.microphones().size(), 2);

        devices.applyPresentAudioForTest({QStringLiteral("null")},
                                         {QStringLiteral("null.monitor")});
        QVERIFY2(devices.preferredMicrophoneMissing(),
                 "the stale Qt list kept the removed pinned microphone");
        QVERIFY(devices.activeMicrophoneId().isEmpty());
        const auto selection = devices.microphoneSelection();
        QCOMPARE(selection.id, QStringLiteral("virtmic"));
        QVERIFY(selection.preferredMissing);
        QVERIFY(selection.requireIdentity);

        const QVariantList microphones = devices.microphones();
        QCOMPARE(microphones.size(), 1);
        QCOMPARE(microphones.first().toMap()
                     .value(QStringLiteral("id"))
                     .toString(),
                 QStringLiteral("null.monitor"));

        devices.refreshDevices();
        QVERIFY(devices.preferredMicrophoneMissing());
        QCOMPARE(devices.microphones().size(), 1);
    }

    void aProbeThatNamesNoListedDeviceChangesNothing()
    {
        SettingsManager settings;
        CallDeviceController devices;
        devices.setSettings(&settings);
        const auto row = [](const QString &id) {
            QVariantMap device;
            device.insert(QStringLiteral("id"), id);
            device.insert(QStringLiteral("description"), id);
            device.insert(QStringLiteral("isDefault"), true);
            return QVariant(device);
        };
        devices.setAudioDevicesForTest(
            {row(QStringLiteral("dev-speaker"))},
            {row(QStringLiteral("dev-mic"))});

        devices.selectSpeaker(QStringLiteral("dev-speaker"));
        // Another backend's names: filtering by them would empty the menus.
        devices.applyPresentAudioForTest(
            {QStringLiteral("other-speaker")}, {QStringLiteral("other-mic")});
        QVERIFY(!devices.preferredSpeakerMissing());
        QCOMPARE(devices.activeSpeakerId(),
                 QStringLiteral("dev-speaker"));
        QCOMPARE(devices.speakers().size(), 1);

        devices.selectMicrophone(QStringLiteral("dev-mic"));
        QVERIFY(!devices.preferredMicrophoneMissing());
        QCOMPARE(devices.microphones().size(), 1);
    }

    void anUnappliedProbeAppliesWhenTheRowsCatchUp()
    {
        SettingsManager settings;
        CallDeviceController devices;
        devices.setSettings(&settings);
        const auto row = [](const QString &id, bool isDefault) {
            QVariantMap device;
            device.insert(QStringLiteral("id"), id);
            device.insert(QStringLiteral("description"), id);
            device.insert(QStringLiteral("isDefault"), isDefault);
            return QVariant(device);
        };
        devices.setAudioDevicesForTest(
            {row(QStringLiteral("speaker-gone"), false),
             row(QStringLiteral("speaker-b"), true)},
            {});

        devices.selectSpeaker(QStringLiteral("speaker-gone"));
        devices.applyPresentAudioForTest({QStringLiteral("speaker-a")}, {});
        QVERIFY2(!devices.preferredSpeakerMissing(),
                 "a probe naming no listed device was applied anyway");
        QCOMPARE(devices.activeSpeakerId(), QStringLiteral("speaker-gone"));
        QCOMPARE(devices.speakers().size(), 2);

        // The rows catch up with the probed name; the identical sets must
        // apply now, not be remembered as already handled.
        devices.setAudioDevicesForTest(
            {row(QStringLiteral("speaker-a"), true),
             row(QStringLiteral("speaker-gone"), false)},
            {});
        devices.applyPresentAudioForTest({QStringLiteral("speaker-a")}, {});
        QVERIFY2(devices.preferredSpeakerMissing(),
                 "the identical probe sets never applied after the rows changed");
        QCOMPARE(devices.speakers().size(), 1);
        QCOMPARE(devices.speakers().first().toMap()
                     .value(QStringLiteral("id"))
                     .toString(),
                 QStringLiteral("speaker-a"));
    }

    void deviceNoticesWrapInsideTheMenu()
    {
        const auto read = [](const char *name) {
            QFile file(QStringLiteral(QML_DIR "/") + QLatin1String(name));
            return file.open(QIODevice::ReadOnly)
                ? QString::fromUtf8(file.readAll()).simplified()
                : QString();
        };
        const QString menu = read("CallDeviceMenu.qml");
        QVERIFY(!menu.isEmpty());
        QVERIFY(menu.contains(QStringLiteral("component NoticeRow")));
        QVERIFY(menu.contains(QStringLiteral("wrapMode: Text.WordWrap")));
        const auto noticeUsesWrappingRow = [&menu](const QString &name) {
            const qsizetype at = menu.indexOf(name);
            return at >= 0
                && menu.mid(at, 500).contains(QStringLiteral("NoticeRow"));
        };
        QVERIFY2(noticeUsesWrappingRow(
                     QStringLiteral("\"callMenuMicrophoneMissing\"")),
                 "the chosen-microphone notice still elides in one line");
        QVERIFY2(noticeUsesWrappingRow(
                     QStringLiteral("\"callMenuMicrophoneUnusable\"")),
                 "the could-not-be-opened notice still elides in one line");
        QVERIFY2(noticeUsesWrappingRow(
                     QStringLiteral("\"callMenuSpeakerMissing\"")),
                 "the chosen-output notice still elides in one line");

        const QString settingsUi = read("CallDeviceSettings.qml");
        QVERIFY(!settingsUi.isEmpty());
        QVERIFY(settingsUi.contains(
            QStringLiteral("Chosen output not connected")));
    }

    void aPinnedMicrophoneNeverFallsBackToTheDefault()
    {
        SettingsManager settings;
        CallDeviceController devices;
        devices.setSettings(&settings);
        const QString chosen = QStringLiteral("lightning-test-pinned-mic");
        devices.selectMicrophone(chosen);
        auto selection = devices.microphoneSelection();
        QVERIFY(!selection.requireIdentity);
        QVERIFY2(!selection.preferredMissing,
                 "the permissive default stopped following the system input");

        QSignalSpy active(&devices, &CallDeviceController::activeDevicesChanged);
        devices.setMicrophonePinned(true);
        QVERIFY(devices.microphonePinned());
        QCOMPARE(active.count(), 1);
        selection = devices.microphoneSelection();
        QCOMPARE(selection.id, chosen);
        QVERIFY(selection.requireIdentity);
        QVERIFY(selection.preferredMissing);

        devices.selectMicrophone(chosen);
        QVERIFY2(devices.microphonePinned(),
                 "re-picking the pinned microphone dropped the pin");
        QCOMPARE(devices.microphoneSelection().id, chosen);

        devices.selectMicrophone(QStringLiteral("lightning-test-other-mic"));
        QVERIFY(!devices.microphonePinned());
        QVERIFY(!devices.microphoneSelection().requireIdentity);
        devices.selectMicrophone(chosen);
        QVERIFY2(!devices.microphonePinned(),
                 "a pin returned without being asked for");
        devices.selectMicrophone(QString());
    }

    void aChosenMicrophoneTheCallCouldNotOpenIsReported()
    {
        SettingsManager settings;
        CallDeviceController devices;
        devices.setSettings(&settings);
        const QString chosen = QStringLiteral("lightning-test-mic-a");
        devices.selectMicrophone(chosen);
        QVERIFY(!devices.preferredMicrophoneUnusable());

        QSignalSpy selection(&devices, &CallDeviceController::selectionChanged);
        devices.noteMicrophoneBinding(chosen, true);
        QVERIFY(devices.preferredMicrophoneUnusable());
        QCOMPARE(selection.count(), 1);

        devices.noteMicrophoneBinding(QString(), false);
        devices.noteMicrophoneBinding(QStringLiteral("lightning-test-mic-b"),
                                      false);
        QVERIFY2(devices.preferredMicrophoneUnusable(),
                 "a report about another microphone cleared the fallback");

        devices.noteMicrophoneBinding(chosen, false);
        QVERIFY(!devices.preferredMicrophoneUnusable());
        QCOMPARE(selection.count(), 2);

        devices.noteMicrophoneBinding(chosen, true);
        devices.selectMicrophone(QStringLiteral("lightning-test-mic-b"));
        QVERIFY2(!devices.preferredMicrophoneUnusable(),
                 "choosing another microphone kept the old fallback notice");
        devices.selectMicrophone(QString());
        QVERIFY(!devices.preferredMicrophoneUnusable());

        const auto read = [](const char *name) {
            QFile file(QStringLiteral(QML_DIR "/") + QLatin1String(name));
            return file.open(QIODevice::ReadOnly)
                ? QString::fromUtf8(file.readAll()).simplified()
                : QString();
        };
        QVERIFY(read("CallDeviceMenu.qml")
                    .contains(QStringLiteral("\"callMenuMicrophoneUnusable\"")));
        QVERIFY(read("CallDeviceSettings.qml")
                    .contains(QStringLiteral(
                        "\"callDeviceMicrophoneUnusable\"")));
        QVERIFY(read("CallHeaderBar.qml")
                    .contains(QStringLiteral(
                        "|| app.callDevices.preferredMicrophoneUnusable")));
    }

    void onlyTheNewestCameraSwitchCanFinish()
    {
        CallDeviceController devices;
        QSignalSpy changed(&devices,
                           &CallDeviceController::cameraSwitchChanged);
        QCOMPARE(devices.cameraSwitchPhase(), QStringLiteral("idle"));

        const quint64 gen = 41;
        const quint64 a = devices.noteCameraSwitchStarted(
            gen, QStringLiteral("camera-a"));
        QVERIFY(a != 0);
        QCOMPARE(changed.count(), 1);
        QCOMPARE(devices.cameraSwitchPhase(), QStringLiteral("switching"));
        QVERIFY(devices.appliedCameraId().isEmpty());

        QVERIFY(devices.noteCameraSwitchApplied(
            a, gen, QStringLiteral("camera-a")));
        QCOMPARE(changed.count(), 2);
        QCOMPARE(devices.cameraSwitchPhase(), QStringLiteral("active"));
        QCOMPARE(devices.appliedCameraId(), QStringLiteral("camera-a"));

        const quint64 b = devices.noteCameraSwitchStarted(
            gen, QStringLiteral("camera-b"));
        const quint64 c = devices.noteCameraSwitchStarted(
            gen, QStringLiteral("camera-c"));
        QVERIFY(b > a);
        QVERIFY(c > b);
        QCOMPARE(changed.count(), 4);

        QVERIFY(!devices.noteCameraSwitchFailed(
            c, gen + 1, QStringLiteral("busy")));
        QVERIFY(!devices.noteCameraSwitchApplied(
            b, gen, QStringLiteral("camera-b")));
        QCOMPARE(changed.count(), 4);
        QCOMPARE(devices.cameraSwitchPhase(), QStringLiteral("switching"));
        QVERIFY(devices.appliedCameraId().isEmpty());

        QVERIFY(devices.noteCameraSwitchApplied(
            c, gen, QStringLiteral("camera-c")));
        QCOMPARE(changed.count(), 5);
        QCOMPARE(devices.appliedCameraId(), QStringLiteral("camera-c"));

        QVERIFY(!devices.noteCameraSwitchApplied(
            a, gen, QStringLiteral("camera-a")));
        QCOMPARE(changed.count(), 5);
        QCOMPARE(devices.appliedCameraId(), QStringLiteral("camera-c"));
    }

    void aDeniedCameraSwitchSaysTheCameraIsOff()
    {
        CallDeviceController devices;
        QSignalSpy changed(&devices,
                           &CallDeviceController::cameraSwitchChanged);
        const quint64 gen = 3;
        const quint64 serial = devices.noteCameraSwitchStarted(
            gen, QStringLiteral("camera-b"));
        QVERIFY(devices.noteCameraSwitchFailed(
            serial, gen, QStringLiteral("denied")));
        QCOMPARE(changed.count(), 2);
        QCOMPARE(devices.cameraSwitchPhase(), QStringLiteral("failed"));
        QCOMPARE(devices.cameraSwitchFailure(), QStringLiteral("denied"));
        QVERIFY(devices.appliedCameraId().isEmpty());
        const QString text = devices.cameraSwitchFailureText();
        QVERIFY2(text.contains(QStringLiteral("denied"), Qt::CaseInsensitive),
                 qPrintable(text));
        QVERIFY2(text.contains(QStringLiteral("off"), Qt::CaseInsensitive),
                 qPrintable(text));

        QVERIFY(!devices.noteCameraSwitchFailed(
            serial, gen, QStringLiteral("busy")));
        QCOMPARE(devices.cameraSwitchFailure(), QStringLiteral("denied"));
        QCOMPARE(changed.count(), 2);
    }

    void aCameraFailureCategoryIsKept_data()
    {
        QTest::addColumn<QString>("category");
        QTest::newRow("denied") << QStringLiteral("denied");
        QTest::newRow("busy") << QStringLiteral("busy");
        QTest::newRow("timeout") << QStringLiteral("timeout");
        QTest::newRow("start_failed") << QStringLiteral("start_failed");
    }
    void aCameraFailureCategoryIsKept()
    {
        QFETCH(QString, category);
        CallDeviceController devices;
        const quint64 gen = 8;
        const quint64 serial = devices.noteCameraSwitchStarted(
            gen, QStringLiteral("camera-b"));
        QVERIFY(devices.noteCameraSwitchFailed(serial, gen, category));
        QCOMPARE(devices.cameraSwitchFailure(), category);
        QVERIFY(!devices.cameraSwitchFailureText().isEmpty());
    }

    void anUnpluggedCameraIsNotReplacedByAnother()
    {
        CallDeviceController devices;
        const quint64 gen = 9;
        const quint64 b = devices.noteCameraSwitchStarted(
            gen, QStringLiteral("/dev/video-b"));
        QVERIFY(devices.noteCameraSwitchFailed(
            b, gen, QStringLiteral("unplugged")));
        QCOMPARE(devices.cameraSwitchPhase(), QStringLiteral("failed"));
        QCOMPARE(devices.cameraSwitchFailure(),
                 QStringLiteral("unplugged"));
        QVERIFY(devices.appliedCameraId().isEmpty());
        const QString text = devices.cameraSwitchFailureText();
        QVERIFY2(text.contains(QStringLiteral("no longer connected")),
                 qPrintable(text));

        QVERIFY2(!devices.noteCameraSwitchApplied(
                     b, gen, QStringLiteral("/dev/video-default")),
                 "a failed pick was completed with another camera");
        QCOMPARE(devices.cameraSwitchPhase(), QStringLiteral("failed"));
        QVERIFY(devices.appliedCameraId().isEmpty());

        const quint64 systemDefault =
            devices.noteCameraSwitchStarted(gen, QString());
        QCOMPARE(devices.cameraSwitchPhase(), QStringLiteral("switching"));
        QVERIFY(devices.noteCameraSwitchApplied(systemDefault, gen,
                                                QString()));
        QCOMPARE(devices.cameraSwitchPhase(), QStringLiteral("active"));
        QVERIFY(devices.appliedCameraId().isEmpty());
        QVERIFY(devices.cameraSwitchFailure().isEmpty());
        QVERIFY(devices.cameraSwitchFailureText().isEmpty());
    }

    void aStaleCameraFailureIsNormalised()
    {
        CallDeviceController devices;
        const quint64 gen = 10;
        const quint64 serial = devices.noteCameraSwitchStarted(
            gen, QStringLiteral("/dev/video-b"));
        QVERIFY(devices.noteCameraSwitchFailed(
            serial, gen, QStringLiteral("something_new")));
        QCOMPARE(devices.cameraSwitchFailure(),
                 QStringLiteral("start_failed"));

        const quint64 defaultSerial =
            devices.noteCameraSwitchStarted(gen, QString());
        QVERIFY(devices.noteCameraSwitchFailed(
            defaultSerial, gen, QStringLiteral("unplugged")));
        QCOMPARE(devices.cameraSwitchFailure(),
                 QStringLiteral("start_failed"));
    }

    void aCallEndInvalidatesAPendingCameraSwitch()
    {
        CallDeviceController devices;
        QSignalSpy changed(&devices,
                           &CallDeviceController::cameraSwitchChanged);
        const quint64 gen = 15;
        const quint64 pending = devices.noteCameraSwitchStarted(
            gen, QStringLiteral("camera-b"));
        QCOMPARE(changed.count(), 1);
        devices.noteCameraCallEnded(gen);
        QCOMPARE(changed.count(), 2);
        QCOMPARE(devices.cameraSwitchPhase(), QStringLiteral("idle"));
        QVERIFY(devices.appliedCameraId().isEmpty());
        QVERIFY(devices.cameraSwitchFailure().isEmpty());

        QVERIFY(!devices.noteCameraSwitchApplied(
            pending, gen, QStringLiteral("camera-b")));
        QVERIFY(!devices.noteCameraSwitchFailed(
            pending, gen, QStringLiteral("busy")));
        QCOMPARE(changed.count(), 2);
        QCOMPARE(devices.cameraSwitchPhase(), QStringLiteral("idle"));

        const quint64 next = devices.noteCameraSwitchStarted(
            gen + 1, QStringLiteral("camera-c"));
        devices.noteCameraCallEnded(gen);
        QCOMPARE(devices.cameraSwitchPhase(), QStringLiteral("switching"));
        QVERIFY(devices.noteCameraSwitchApplied(
            next, gen + 1, QStringLiteral("camera-c")));
        QCOMPARE(devices.appliedCameraId(), QStringLiteral("camera-c"));

        devices.noteCameraCallEnded(gen + 2);
        QCOMPARE(devices.cameraSwitchPhase(), QStringLiteral("idle"));
        QVERIFY(!devices.noteCameraSwitchApplied(
            next, gen + 2, QStringLiteral("camera-c")));
        QVERIFY(devices.appliedCameraId().isEmpty());
    }

    void cameraOffWhileSwitchingClearsThePendingSwitch()
    {
        CallDeviceController devices;
        QSignalSpy changed(&devices,
                           &CallDeviceController::cameraSwitchChanged);
        const quint64 gen = 31;
        const quint64 pending = devices.noteCameraSwitchStarted(
            gen, QStringLiteral("camera-b"));
        QCOMPARE(devices.cameraSwitchPhase(), QStringLiteral("switching"));
        QCOMPARE(changed.count(), 1);

        devices.noteCameraSwitchedOff(gen);
        QCOMPARE(devices.cameraSwitchPhase(), QStringLiteral("idle"));
        QCOMPARE(changed.count(), 2);
        QVERIFY(devices.appliedCameraId().isEmpty());
        QVERIFY(devices.cameraSwitchFailure().isEmpty());
        QVERIFY2(!devices.noteCameraSwitchApplied(
                     pending, gen, QStringLiteral("camera-b")),
                 "a camera-off did not invalidate its pending switch");
    }

    void cameraOffRetainsAnAcceptedFailure()
    {
        CallDeviceController devices;
        const quint64 gen = 32;
        const quint64 serial = devices.noteCameraSwitchStarted(
            gen, QStringLiteral("camera-b"));
        QVERIFY(devices.noteCameraSwitchFailed(
            serial, gen, QStringLiteral("busy")));
        QCOMPARE(devices.cameraSwitchPhase(), QStringLiteral("failed"));
        QCOMPARE(devices.cameraSwitchFailure(), QStringLiteral("busy"));

        devices.noteCameraSwitchedOff(gen);
        QCOMPARE(devices.cameraSwitchPhase(), QStringLiteral("failed"));
        QCOMPARE(devices.cameraSwitchFailure(), QStringLiteral("busy"));
        QVERIFY2(!devices.noteCameraSwitchFailed(
                     serial, gen, QStringLiteral("timeout")),
                 "a second terminal result replaced the accepted failure");
    }

    void aTeardownClearsATerminalCameraFailure()
    {
        CallDeviceController devices;
        QSignalSpy changed(&devices,
                           &CallDeviceController::cameraSwitchChanged);
        const quint64 gen = 33;
        const quint64 serial = devices.noteCameraSwitchStarted(
            gen, QStringLiteral("camera-b"));
        QVERIFY(devices.noteCameraSwitchFailed(
            serial, gen, QStringLiteral("denied")));
        QCOMPARE(devices.cameraSwitchPhase(), QStringLiteral("failed"));
        const int before = changed.count();

        devices.noteCameraCallEnded(gen);
        QCOMPARE(devices.cameraSwitchPhase(), QStringLiteral("idle"));
        QVERIFY(devices.cameraSwitchFailure().isEmpty());
        QVERIFY(devices.appliedCameraId().isEmpty());
        QVERIFY(changed.count() > before);
    }

    void aFailureKeepsItsCategoryWhenTheCameraTurnsOff()
    {
        CallDeviceController devices;
        const quint64 gen = 34;
        const quint64 serial = devices.noteCameraSwitchStarted(
            gen, QStringLiteral("camera-b"));
        // The backend emits the switch failure before the camera-off state.
        QVERIFY(devices.noteCameraSwitchFailed(
            serial, gen, QStringLiteral("busy")));
        devices.noteCameraSwitchedOff(gen);
        QCOMPARE(devices.cameraSwitchPhase(), QStringLiteral("failed"));
        QCOMPARE(devices.cameraSwitchFailure(), QStringLiteral("busy"));
        QVERIFY(devices.appliedCameraId().isEmpty());
    }

    void aProvenCameraThatFailsClearsItsAppliedId()
    {
        CallDeviceController devices;
        const quint64 gen = 35;
        const quint64 serial = devices.noteCameraSwitchStarted(
            gen, QStringLiteral("camera-b"));
        QVERIFY(devices.noteCameraSwitchApplied(
            serial, gen, QStringLiteral("camera-b")));
        QCOMPARE(devices.cameraSwitchPhase(), QStringLiteral("active"));
        QCOMPARE(devices.appliedCameraId(), QStringLiteral("camera-b"));

        QVERIFY(devices.noteCameraSwitchFailed(
            serial, gen, QStringLiteral("denied")));
        QCOMPARE(devices.cameraSwitchPhase(), QStringLiteral("failed"));
        QCOMPARE(devices.cameraSwitchFailure(), QStringLiteral("denied"));
        QVERIFY(devices.appliedCameraId().isEmpty());
        QVERIFY2(!devices.noteCameraSwitchApplied(
                     serial, gen, QStringLiteral("camera-b")),
                 "a failed camera was re-applied");
    }

    void cameraOffClearsAProvenCamera()
    {
        CallDeviceController devices;
        const quint64 gen = 36;
        const quint64 serial = devices.noteCameraSwitchStarted(
            gen, QStringLiteral("camera-b"));
        QVERIFY(devices.noteCameraSwitchApplied(
            serial, gen, QStringLiteral("camera-b")));
        QCOMPARE(devices.appliedCameraId(), QStringLiteral("camera-b"));

        devices.noteCameraSwitchedOff(gen);
        QCOMPARE(devices.cameraSwitchPhase(), QStringLiteral("idle"));
        QVERIFY(devices.appliedCameraId().isEmpty());
        QVERIFY(devices.cameraSwitchFailure().isEmpty());
    }

    void selectingACameraWithoutABackendStartsNoSwitch()
    {
        SettingsManager settings;
        CallDeviceController devices;
        devices.setSettings(&settings);
        QSignalSpy changed(&devices,
                           &CallDeviceController::cameraSwitchChanged);
        devices.selectCamera(
            QStringLiteral("/dev/video-lightning-test-before-backend"));
        QCOMPARE(changed.count(), 0);
        QCOMPARE(devices.cameraSwitchPhase(), QStringLiteral("idle"));
    }

    void aFailedCameraCanBeRetriedWithoutChangingTheSelection()
    {
        SettingsManager settings;
        CallDeviceController devices;
        devices.setSettings(&settings);
        devices.selectCamera(QStringLiteral("camera-b"));
        QSignalSpy retries(&devices,
                           SIGNAL(cameraSwitchRetryRequested(QString)));

        QVERIFY(QMetaObject::invokeMethod(&devices, "retryCameraSwitch"));
        QCOMPARE(retries.count(), 0);

        const quint64 gen = 34;
        const quint64 serial = devices.noteCameraSwitchStarted(
            gen, QStringLiteral("camera-b"));
        QVERIFY(devices.noteCameraSwitchFailed(
            serial, gen, QStringLiteral("busy")));
        QVERIFY(QMetaObject::invokeMethod(&devices, "retryCameraSwitch"));
        QCOMPARE(retries.count(), 1);
        QCOMPARE(retries.at(0).at(0).toString(), QStringLiteral("camera-b"));
        QCOMPARE(settings.preferredCameraId(), QStringLiteral("camera-b"));
        QCOMPARE(devices.cameraSwitchPhase(), QStringLiteral("failed"));
    }

    void aNewSelectionCancelsAFailedRetry()
    {
        SettingsManager settings;
        CallDeviceController devices;
        devices.setSettings(&settings);
        devices.selectCamera(QStringLiteral("camera-b"));
        const quint64 gen = 41;
        const quint64 failed = devices.noteCameraSwitchStarted(
            gen, QStringLiteral("camera-b"));
        QVERIFY(devices.noteCameraSwitchFailed(
            failed, gen, QStringLiteral("busy")));
        QCOMPARE(devices.cameraSwitchPhase(), QStringLiteral("failed"));

        devices.selectCamera(QString());
        QCOMPARE(devices.cameraSwitchPhase(), QStringLiteral("idle"));
        QVERIFY(devices.cameraSwitchFailure().isEmpty());
        QVERIFY(devices.cameraSwitchFailureText().isEmpty());
        QSignalSpy retries(&devices,
                           SIGNAL(cameraSwitchRetryRequested(QString)));
        devices.retryCameraSwitch();
        QCOMPARE(retries.count(), 0);

        const quint64 next = devices.noteCameraSwitchStarted(gen, QString());
        QVERIFY(next != 0);
        QCOMPARE(devices.requestedCameraId(), QString());
        QVERIFY(devices.noteCameraSwitchApplied(next, gen, QString()));
        QCOMPARE(devices.cameraSwitchPhase(), QStringLiteral("active"));
        QVERIFY2(devices.appliedCameraId().isEmpty(),
                 "a successful system-default capture claimed the failed "
                 "camera");
        QVERIFY(!devices.cameraSelection().preferredMissing);
        QCOMPARE(settings.preferredCameraId(), QString());
    }

    void aRetryIsCancelledWhenTheSelectionChangedAnotherWay()
    {
        SettingsManager settings;
        CallDeviceController devices;
        devices.setSettings(&settings);
        devices.selectCamera(QStringLiteral("camera-b"));
        const quint64 gen = 42;
        const quint64 serial = devices.noteCameraSwitchStarted(
            gen, QStringLiteral("camera-b"));
        QVERIFY(devices.noteCameraSwitchFailed(
            serial, gen, QStringLiteral("denied")));

        settings.setPreferredCameraId(QStringLiteral("camera-c"));
        QSignalSpy retries(&devices,
                           SIGNAL(cameraSwitchRetryRequested(QString)));
        devices.retryCameraSwitch();
        QCOMPARE(retries.count(), 0);
        QCOMPARE(devices.cameraSwitchPhase(), QStringLiteral("idle"));
        QVERIFY(devices.cameraSwitchFailure().isEmpty());
    }

    void cameraOffForgetsAnAppliedCamera()
    {
        CallDeviceController devices;
        const quint64 gen = 35;
        const quint64 serial = devices.noteCameraSwitchStarted(
            gen, QStringLiteral("camera-b"));
        QVERIFY(devices.noteCameraSwitchApplied(
            serial, gen, QStringLiteral("camera-b")));
        QCOMPARE(devices.cameraSwitchPhase(), QStringLiteral("active"));
        QCOMPARE(devices.appliedCameraId(), QStringLiteral("camera-b"));

        devices.noteCameraSwitchedOff(gen);
        QCOMPARE(devices.cameraSwitchPhase(), QStringLiteral("idle"));
        QVERIFY(devices.appliedCameraId().isEmpty());
        QVERIFY(devices.cameraSwitchFailure().isEmpty());
    }

    void theDesktopChosenCameraSaysTheDesktopPicksIt()
    {
        const QByteArray old = qgetenv("FLATPAK_ID");
        qputenv("FLATPAK_ID", "org.lightning.MatrixClient");
        CallDeviceController devices;
        const bool desktop = devices.camerasChosenByDesktop();
        const quint64 serial = devices.noteCameraSwitchStarted(
            1, QStringLiteral("camera-b"));
        const bool failed = devices.noteCameraSwitchFailed(
            serial, 1, QStringLiteral("denied"));
        const QString text = devices.cameraSwitchFailureText();
        if (old.isNull())
            qunsetenv("FLATPAK_ID");
        else
            qputenv("FLATPAK_ID", old);

        QVERIFY2(desktop, "the test environment did not look like a portal");
        QVERIFY(failed);
        QVERIFY2(text.contains(QStringLiteral("desktop"), Qt::CaseInsensitive),
                 qPrintable(text));
    }

private:
    QTemporaryDir m_configHome;
};

QTEST_GUILESS_MAIN(CallDeviceControllerTest)
#include "CallDeviceControllerTest.moc"
