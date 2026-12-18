#include <QAccessible>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QAccessible>
#include <QGuiApplication>
#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlExpression>
#include <QQmlProperty>
#include <QColor>
#include <QQuickItem>
#include <QQuickWindow>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QSize>
#include <QStringList>
#include <QTemporaryDir>
#include <QWindow>
#include <QtTest>

#include <cmath>
#include <functional>

#include <utility>

#include <memory>

#include "app/AppController.h"
#include "app/SettingsManager.h"
#include "app/ShortcutRegistry.h"
#include "auth/AuthManager.h"
#include "calls/CallController.h"
#include "calls/RtcController.h"
#include "calls/CallMediaBackend.h"
#include "calls/RtcController.h"
#include "calls/CallShareModel.h"
#include "calls/CallStageState.h"
#include "calls/SfuCallController.h"
#include "calls/SfuMediaEngine.h"
#include "calls/captions/CallCaptionController.h"
#include "matrix/CallSignal.h"
#include "matrix/MockMatrixClient.h"
#include "storage/InMemorySecretStore.h"
#include "support/FakeCaptionRecognizer.h"
#include "support/SettledClick.h"

#ifdef LIGHTNING_ENABLE_LOCAL_AI
#include "ai/AiController.h"
#include "ai/AiEngineRegistry.h"
#endif

#ifdef HAVE_LIGHTNING_WEBRTC
#include <QVideoSink>

#include "calls/GstCallMediaBackend.h"
#include "calls/SfuVideoRouter.h"
#endif

namespace {
QStringList s_captionAnnouncements;

void captureCaptionAnnouncement(QAccessibleEvent *event)
{
    if (event->type() == QAccessible::Announcement) {
        s_captionAnnouncements.append(
            static_cast<QAccessibleAnnouncementEvent *>(event)->message());
    }
}

QStringList *s_capturedLogMessages = nullptr;

void captureLogMessage(QtMsgType, const QMessageLogContext &,
                       const QString &message)
{
    if (s_capturedLogMessages)
        s_capturedLogMessages->append(message);
}
}

class StubRtc : public QObject
{
    Q_OBJECT
public:
    using QObject::QObject;

    int count = 0;
    bool ended = false;
    bool ownDevice = false;
    bool ownUser = false;
    QString block;
    QString capability;
    int discovers = 0;
    int serverRefreshes = 0;
    QVariantList faces;
    QVariantList ownOtherDevices;

    Q_INVOKABLE int participantCount(const QString &) const { return count; }
    Q_INVOKABLE bool hasLiveSession(const QString &) const { return count > 0; }
    Q_INVOKABLE bool hasEndedSession(const QString &) const { return ended; }
    Q_INVOKABLE bool ownUserInSession(const QString &) const { return ownUser; }
    Q_INVOKABLE bool ownDeviceInSession(const QString &) const
    { return ownDevice; }
    Q_INVOKABLE QString joinBlockReason(const QString &) const { return block; }
    Q_INVOKABLE QString capabilityReason(const QString &) const
    {
        if (!capability.isEmpty())
            return capability;
        if (block.isEmpty())
            return QStringLiteral("legacy_available");
        return block == QLatin1String("session_closed")
            ? QStringLiteral("closed_slot") : block;
    }
    Q_INVOKABLE void discover(const QString &) { ++discovers; }
    Q_INVOKABLE void refreshFromServer(const QString &) { ++serverRefreshes; }
    Q_INVOKABLE QVariantList participantFaces(const QString &, int) const
    { return faces; }
    Q_INVOKABLE QVariantList ownOtherDeviceCandidates(const QString &) const
    { return ownOtherDevices; }
    Q_INVOKABLE void refresh(const QString &) {}

Q_SIGNALS:
    void sessionChanged(const QString &roomId);
    void availabilityChanged();
};

class CapabilityClient : public MockMatrixClient
{
public:
    using MockMatrixClient::MockMatrixClient;

    bool supportedFlag = true;
    quint64 nextOp = 0;
    quint64 lastTransportsOp = 0;
    quint64 lastSessionOp = 0;

    bool supportsMatrixRtc() const override { return supportedFlag; }
    quint64 rtcTransports(const QString &) override
    {
        if (!supportedFlag)
            return 0;
        lastTransportsOp = ++nextOp;
        return lastTransportsOp;
    }
    quint64 rtcSession(const QString &, bool) override
    {
        if (!supportedFlag)
            return 0;
        lastSessionOp = ++nextOp;
        return lastSessionOp;
    }
};

class StubGroupCall : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool active READ active NOTIFY activeChanged)
    Q_PROPERTY(QString roomId READ roomId NOTIFY roomIdChanged)
    Q_PROPERTY(int participantsRevision READ participantsRevision
               NOTIFY participantsRevisionChanged)
    Q_PROPERTY(QString handoffState READ handoffState NOTIFY handoffStateChanged)
    Q_PROPERTY(QString handoffReason READ handoffReason NOTIFY handoffStateChanged)
    Q_PROPERTY(QString handoffRole READ handoffRole NOTIFY handoffStateChanged)
    Q_PROPERTY(QString handoffRoom READ handoffRoom NOTIFY handoffStateChanged)
    Q_PROPERTY(bool handoffJoinAnywayAvailable READ handoffJoinAnywayAvailable
                   NOTIFY handoffStateChanged)
public:
    using QObject::QObject;

    bool active() const { return m_active; }
    QString roomId() const { return m_roomId; }
    int participantsRevision() const { return m_revision; }
    QString handoffState() const { return m_handoffState; }
    QString handoffReason() const { return m_handoffReason; }
    QString handoffRole() const { return m_handoffRole; }
    QString handoffRoom() const { return m_handoffRoom; }
    bool handoffJoinAnywayAvailable() const { return m_handoffJoinAnyway; }
    void setHandoff(const QString &state, const QString &reason = {},
                    bool joinAnyway = false,
                    const QString &role = QStringLiteral("target"),
                    const QString &room = QStringLiteral("!r:mock.local"))
    {
        m_handoffState = state;
        m_handoffReason = reason;
        m_handoffJoinAnyway = joinAnyway;
        m_handoffRole = role;
        m_handoffRoom = room;
        Q_EMIT handoffStateChanged();
    }
    Q_INVOKABLE bool moveCallHere(const QString &room, const QString &device,
                                  bool microphone, bool camera)
    {
        ++moveCalls;
        lastMoveRoom = room;
        lastMoveDevice = device;
        lastMoveMicrophone = microphone;
        lastMoveCamera = camera;
        return moveResult;
    }
    Q_INVOKABLE void joinHereAnyway() { ++joinAnywayCalls; }
    Q_INVOKABLE void cancelHandoff() { ++cancelHandoffCalls; }
    Q_INVOKABLE void moveCallBackHere(bool, bool) { ++reverseCalls; }
    Q_INVOKABLE void dismissHandoff() { ++dismissCalls; }
    Q_INVOKABLE void leave() { ++leaveCalls; }

    int moveCalls = 0;
    int joinAnywayCalls = 0;
    int cancelHandoffCalls = 0;
    int reverseCalls = 0;
    int dismissCalls = 0;
    int leaveCalls = 0;
    bool moveResult = true;
    QString lastMoveRoom;
    QString lastMoveDevice;
    bool lastMoveMicrophone = false;
    bool lastMoveCamera = false;
    void setActive(bool v) { if (m_active != v) { m_active = v; Q_EMIT activeChanged(); } }
    void setRoomId(const QString &v)
    { if (m_roomId != v) { m_roomId = v; Q_EMIT roomIdChanged(); } }
    void setUnsupportedVideo(const QString &codec, const QString &reason)
    {
        m_codec = codec;
        m_reason = reason;
        ++m_revision;
        Q_EMIT participantsRevisionChanged();
    }

    Q_INVOKABLE void join(const QString &) {}
    Q_INVOKABLE QString unsupportedVideoCodec(const QString &) const
    { return m_codec; }
    Q_INVOKABLE QString unsupportedVideoReason(const QString &) const
    { return m_reason; }
    Q_INVOKABLE QString callKeyRepairState(const QString &identity) const
    { return repairStates.value(identity); }
    Q_INVOKABLE QString callKeyRepairBlockReason(const QString &identity) const
    { return repairBlocks.value(identity); }
    Q_INVOKABLE bool callKeyRepairCanRequest(const QString &identity) const
    { return repairCans.value(identity, false); }
    Q_INVOKABLE bool requestCallKeyRepair(const QString &identity)
    {
        repairRequests.append(identity);
        repairStates.insert(identity, QStringLiteral("requested"));
        repairCans.insert(identity, false);
        repairBlocks.insert(identity, QStringLiteral("pending"));
        Q_EMIT callKeyRepairChanged();
        return true;
    }
    QHash<QString, QString> repairStates;
    QHash<QString, QString> repairBlocks;
    QHash<QString, bool> repairCans;
    QStringList repairRequests;
    void setKeyRepair(const QString &identity, const QString &state,
                      bool can, const QString &block)
    {
        repairStates.insert(identity, state);
        repairCans.insert(identity, can);
        repairBlocks.insert(identity, block);
        ++m_revision;
        Q_EMIT participantsRevisionChanged();
        Q_EMIT callKeyRepairChanged();
    }

Q_SIGNALS:
    void activeChanged();
    void roomIdChanged();
    void participantsRevisionChanged();
    void handoffStateChanged();
    void callKeyRepairChanged();

private:
    bool m_active = false;
    QString m_roomId;
    QString m_codec;
    QString m_reason;
    int m_revision = 0;
    QString m_handoffState = QStringLiteral("idle");
    QString m_handoffReason;
    QString m_handoffRole = QStringLiteral("target");
    QString m_handoffRoom = QStringLiteral("!r:mock.local");
    bool m_handoffJoinAnyway = false;
};

class StubApp : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QObject *rtc READ rtc CONSTANT)
    Q_PROPERTY(QObject *groupCall READ groupCall CONSTANT)
public:
    explicit StubApp(QObject *parent = nullptr)
        : QObject(parent), m_rtc(new StubRtc(this)),
          m_groupCall(new StubGroupCall(this)) {}

    QObject *rtc() const { return m_rtc; }
    QObject *groupCall() const { return m_groupCall; }
    StubRtc *rtcStub() const { return m_rtc; }
    StubGroupCall *callStub() const { return m_groupCall; }
    Q_INVOKABLE void showSettingsSection(const QString &section)
    {
        settingsSections.append(section);
    }
    QStringList settingsSections;

private:
    StubRtc *m_rtc = nullptr;
    StubGroupCall *m_groupCall = nullptr;
};

class FakeHandoffClient : public MockMatrixClient
{
public:
    using MockMatrixClient::MockMatrixClient;

    QString currentDeviceId() const override
    { return QStringLiteral("OWNDEV"); }
    QString currentUserId() const override
    { return QStringLiteral("@me:mock.local"); }
    quint64 sessionGeneration() const override { return 7; }
    bool supportsMatrixRtc() const override { return true; }
    quint64 rtcSession(const QString &, bool = false) override
    { return lastReadOp = ++m_readSeq; }
    bool callHandoffBegin(const CallHandoffCommand &command) override
    {
        begins.append(command);
        return beginOk;
    }
    quint64 callHandoffSend(const CallHandoffCommand &command) override
    {
        sends.append(command);
        return ++m_sendSeq;
    }
    void callHandoffFinish(const QString &handoffId) override
    {
        finishes.append(handoffId);
    }
    void emitControl(const CallHandoffControl &control)
    { Q_EMIT callHandoffControl(control); }
    void emitOutcome(quint64 opId, CallHandoffOp op, bool ok,
                     bool indeterminate = false)
    {
        CallHandoffOutcome outcome;
        outcome.opId = opId;
        outcome.op = op;
        outcome.ok = ok;
        outcome.indeterminate = indeterminate;
        Q_EMIT callHandoffSendOutcome(outcome);
    }

    QVector<CallHandoffCommand> begins;
    QVector<CallHandoffCommand> sends;
    QStringList finishes;
    bool beginOk = true;
    quint64 lastReadOp = 0;

private:
    quint64 m_readSeq = 0;
    quint64 m_sendSeq = 100;
};

class CameraSettingsStub : public QObject
{
    Q_OBJECT
    Q_PROPERTY(int microphoneGain READ microphoneGain WRITE setMicrophoneGain
                   NOTIFY microphoneGainChanged)
    Q_PROPERTY(QString noiseSuppressionMode READ noiseSuppressionMode
                   WRITE setNoiseSuppressionMode
                   NOTIFY noiseSuppressionModeChanged)
    Q_PROPERTY(QString clockTimeFormat READ clockTimeFormat CONSTANT)
public:
    using QObject::QObject;
    QString clockTimeFormat() const { return QStringLiteral("HH:mm"); }
    int microphoneGain() const { return m_gain; }
    void setMicrophoneGain(int gain)
    {
        if (m_gain == gain)
            return;
        m_gain = gain;
        Q_EMIT microphoneGainChanged();
    }
    QString noiseSuppressionMode() const { return m_noise; }
    void setNoiseSuppressionMode(const QString &mode)
    {
        if (m_noise == mode)
            return;
        m_noise = mode;
        Q_EMIT noiseSuppressionModeChanged();
    }
    Q_INVOKABLE void holdWritesWhileDragging(bool) {}
    Q_INVOKABLE bool shareQualityDemandingAt(int, int) const { return false; }

Q_SIGNALS:
    void microphoneGainChanged();
    void noiseSuppressionModeChanged();

private:
    int m_gain = 100;
    QString m_noise = QStringLiteral("off");
};

class CameraGroupCallStub : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool active READ active NOTIFY activeChanged)
    Q_PROPERTY(QString roomId READ roomId NOTIFY roomIdChanged)
    Q_PROPERTY(int state READ state CONSTANT)
    Q_PROPERTY(bool cameraOn READ cameraOn NOTIFY cameraOnChanged)
    Q_PROPERTY(bool cameraPermissionPending READ cameraPermissionPending
                   NOTIFY cameraPermissionChanged)
    Q_PROPERTY(bool cameraPermissionCancelled READ cameraPermissionCancelled
                   NOTIFY cameraPermissionChanged)
    Q_PROPERTY(bool microphoneMuted READ microphoneMuted
                   NOTIFY audioChanged)
    Q_PROPERTY(bool microphoneSilent READ microphoneSilent CONSTANT)
    Q_PROPERTY(double microphoneLevel READ microphoneLevel CONSTANT)
    Q_PROPERTY(bool deafened READ deafened NOTIFY audioChanged)
    Q_PROPERTY(bool screenSharing READ screenSharing CONSTANT)
    Q_PROPERTY(bool screenShareStarting READ screenShareStarting CONSTANT)
    Q_PROPERTY(bool sharePermissionCancelled READ sharePermissionCancelled
                   CONSTANT)
    Q_PROPERTY(QString noiseSuppressionFailedMode READ noiseSuppressionFailedMode
                   CONSTANT)
    Q_PROPERTY(bool noiseSuppressionFallbackToWebrtc
                   READ noiseSuppressionFallbackToWebrtc CONSTANT)
public:
    using QObject::QObject;
    bool active() const { return m_active; }
    void setActive(bool active)
    {
        if (m_active == active)
            return;
        m_active = active;
        Q_EMIT activeChanged();
    }
    QString roomId() const { return QStringLiteral("!room:mock.local"); }
    int state() const { return 0; }
    bool cameraOn() const { return m_cameraOn; }
    void setCameraOn(bool on)
    {
        if (m_cameraOn == on)
            return;
        m_cameraOn = on;
        Q_EMIT cameraOnChanged();
    }
    bool cameraPermissionPending() const { return false; }
    bool cameraPermissionCancelled() const { return false; }
    bool microphoneMuted() const { return false; }
    bool microphoneSilent() const { return false; }
    double microphoneLevel() const { return 0; }
    bool deafened() const { return false; }
    bool screenSharing() const { return false; }
    bool screenShareStarting() const { return false; }
    bool sharePermissionCancelled() const { return false; }
    QString noiseSuppressionFailedMode() const { return {}; }
    bool noiseSuppressionFallbackToWebrtc() const { return false; }
    Q_INVOKABLE QVariantList noiseSuppressionChoices() const { return {}; }
    Q_INVOKABLE void retryNoiseSuppression() {}
    Q_INVOKABLE void toggleCamera() { setCameraOn(!m_cameraOn); }
    Q_INVOKABLE void toggleMicrophoneMuted() {}
    Q_INVOKABLE void toggleDeafened() {}
    Q_INVOKABLE void requestScreenShare() {}
    Q_INVOKABLE void stopScreenShare() {}

Q_SIGNALS:
    void activeChanged();
    void roomIdChanged();
    void cameraOnChanged();
    void cameraPermissionChanged();
    void audioChanged();

private:
    bool m_active = false;
    bool m_cameraOn = false;
};

class CameraCallsStub : public QObject
{
    Q_OBJECT
    Q_PROPERTY(int state READ state NOTIFY stateChanged)
    Q_PROPERTY(bool videoSupported READ videoSupported CONSTANT)
    Q_PROPERTY(bool microphoneMuted READ microphoneMuted CONSTANT)
    Q_PROPERTY(bool deafened READ deafened CONSTANT)
    Q_PROPERTY(bool muteControlAvailable READ muteControlAvailable CONSTANT)
    Q_PROPERTY(bool videoCall READ videoCall CONSTANT)
    Q_PROPERTY(bool cameraOn READ cameraOn NOTIFY cameraOnChanged)
    Q_PROPERTY(QString activeRoomId READ activeRoomId CONSTANT)
public:
    using QObject::QObject;
    int state() const { return m_state; }
    void setState(int state)
    {
        if (m_state == state)
            return;
        m_state = state;
        Q_EMIT stateChanged();
    }
    bool videoSupported() const { return true; }
    bool microphoneMuted() const { return false; }
    bool deafened() const { return false; }
    bool muteControlAvailable() const { return true; }
    bool videoCall() const { return true; }
    bool cameraOn() const { return m_cameraOn; }
    void setCameraOn(bool on)
    {
        if (m_cameraOn == on)
            return;
        m_cameraOn = on;
        Q_EMIT cameraOnChanged();
    }
    QString activeRoomId() const
    { return QStringLiteral("!room:mock.local"); }
    Q_INVOKABLE void toggleCamera() { setCameraOn(!m_cameraOn); }
    Q_INVOKABLE void toggleMicrophoneMuted() {}
    Q_INVOKABLE void toggleDeafened() {}

Q_SIGNALS:
    void stateChanged();
    void cameraOnChanged();

private:
    int m_state = static_cast<int>(CallController::State::Idle);
    bool m_cameraOn = false;
};

class CameraDevicesStub : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QVariantList cameras READ cameras NOTIFY devicesChanged)
    Q_PROPERTY(QVariantList microphones READ microphones NOTIFY devicesChanged)
    Q_PROPERTY(QVariantList speakers READ speakers NOTIFY devicesChanged)
    Q_PROPERTY(QString activeCameraId READ activeCameraId
                   NOTIFY selectionChanged)
    Q_PROPERTY(QString appliedCameraId READ appliedCameraId
                   NOTIFY cameraSwitchChanged)
    Q_PROPERTY(QString requestedCameraId READ requestedCameraId
                   NOTIFY cameraSwitchChanged)
    Q_PROPERTY(QString cameraSwitchPhase READ cameraSwitchPhase
                   NOTIFY cameraSwitchChanged)
    Q_PROPERTY(QString cameraSwitchFailure READ cameraSwitchFailure
                   NOTIFY cameraSwitchChanged)
    Q_PROPERTY(bool camerasChosenByDesktop READ camerasChosenByDesktop CONSTANT)
    Q_PROPERTY(bool preferredCameraMissing READ preferredCameraMissing CONSTANT)
    Q_PROPERTY(bool microphonePinned READ microphonePinned CONSTANT)
    Q_PROPERTY(QString activeMicrophoneId READ activeMicrophoneId
                   NOTIFY selectionChanged)
    Q_PROPERTY(QString activeSpeakerId READ activeSpeakerId CONSTANT)
    Q_PROPERTY(bool preferredMicrophoneUnusable
                   READ preferredMicrophoneUnusable CONSTANT)
    Q_PROPERTY(bool preferredMicrophoneMissing READ preferredMicrophoneMissing
                   CONSTANT)
    Q_PROPERTY(bool preferredSpeakerMissing READ preferredSpeakerMissing CONSTANT)
public:
    using QObject::QObject;
    QVariantList cameras() const
    {
        QVariantList out;
        for (int i = 0; i < 2; ++i) {
            const QString id = i == 0 ? QStringLiteral("camera-a")
                                      : QStringLiteral("camera-b");
            out.append(QVariantMap{
                { QStringLiteral("id"), id },
                { QStringLiteral("description"),
                  i == 0 ? QStringLiteral("Camera A")
                         : QStringLiteral("Camera B") },
                { QStringLiteral("isDefault"), i == 0 },
                { QStringLiteral("active"), id == m_active },
                { QStringLiteral("chosen"), id == m_active },
            });
        }
        return out;
    }
    QVariantList microphones() const { return {}; }
    QVariantList speakers() const { return {}; }
    QString activeCameraId() const { return m_active; }
    QString appliedCameraId() const { return m_applied; }
    QString requestedCameraId() const { return m_requested; }
    QString cameraSwitchPhase() const { return m_phase; }
    QString cameraSwitchFailure() const { return m_failure; }
    bool camerasChosenByDesktop() const { return false; }
    bool preferredCameraMissing() const { return false; }
    bool microphonePinned() const { return false; }
    QString activeMicrophoneId() const { return {}; }
    QString activeSpeakerId() const { return {}; }
    bool preferredMicrophoneUnusable() const { return false; }
    bool preferredMicrophoneMissing() const { return false; }
    bool preferredSpeakerMissing() const { return false; }
    Q_INVOKABLE void refreshDevices() {}
    Q_INVOKABLE void selectCamera(const QString &id)
    {
        selectedId = id;
        m_active = id;
        Q_EMIT selectionChanged();
    }
    Q_INVOKABLE void selectMicrophone(const QString &) {}
    Q_INVOKABLE void selectSpeaker(const QString &) {}
    Q_INVOKABLE void retryCameraSwitch() {}
    Q_INVOKABLE QString cameraSwitchFailureText() const
    {
        if (m_phase != QLatin1String("failed"))
            return {};
        if (m_failure == QLatin1String("denied"))
            return QStringLiteral("Camera access was denied. Your camera is off.");
        return QStringLiteral("The camera could not be started. Your camera is off.");
    }
    quint64 noteCameraSwitchStarted(quint64, const QString &requested)
    {
        m_requested = requested;
        m_applied.clear();
        m_failure.clear();
        m_phase = QStringLiteral("switching");
        Q_EMIT cameraSwitchChanged();
        return ++m_serial;
    }
    bool noteCameraSwitchApplied(quint64 serial, quint64, const QString &id)
    {
        if (serial != m_serial || m_phase != QLatin1String("switching"))
            return false;
        m_applied = id;
        m_phase = QStringLiteral("active");
        Q_EMIT cameraSwitchChanged();
        return true;
    }
    bool noteCameraSwitchFailed(quint64 serial, quint64,
                                const QString &category)
    {
        if (serial != m_serial || m_phase != QLatin1String("switching"))
            return false;
        m_failure = category;
        m_phase = QStringLiteral("failed");
        Q_EMIT cameraSwitchChanged();
        return true;
    }
    void noteCameraCallEnded(quint64)
    {
        m_phase = QStringLiteral("idle");
        m_requested.clear();
        m_applied.clear();
        m_failure.clear();
        Q_EMIT cameraSwitchChanged();
    }

    QString selectedId;

Q_SIGNALS:
    void devicesChanged();
    void selectionChanged();
    void cameraSwitchChanged();

private:
    QString m_active = QStringLiteral("camera-a");
    QString m_applied;
    QString m_requested;
    QString m_phase = QStringLiteral("idle");
    QString m_failure;
    quint64 m_serial = 0;
};

class CameraUiApp : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QObject *calls READ calls CONSTANT)
    Q_PROPERTY(QObject *groupCall READ groupCall CONSTANT)
    Q_PROPERTY(QObject *callDevices READ callDevices CONSTANT)
    Q_PROPERTY(QObject *settings READ settings CONSTANT)
    Q_PROPERTY(QString currentRoomId READ currentRoomId CONSTANT)
public:
    CameraUiApp(QObject *devices, QObject *settings, QObject *parent = nullptr)
        : QObject(parent), m_calls(new CameraCallsStub(this)),
          m_groupCall(new CameraGroupCallStub(this)),
          m_devices(devices), m_settings(settings) {}
    QObject *calls() const { return m_calls; }
    QObject *groupCall() const { return m_groupCall; }
    QObject *callDevices() const { return m_devices; }
    QObject *settings() const { return m_settings; }
    QString currentRoomId() const { return QStringLiteral("!room:mock.local"); }
    Q_INVOKABLE void showSettingsSection(const QString &) {}
    CameraCallsStub *callsStub() const { return m_calls; }
    CameraGroupCallStub *groupCallStub() const { return m_groupCall; }

private:
    CameraCallsStub *m_calls = nullptr;
    CameraGroupCallStub *m_groupCall = nullptr;
    QObject *m_devices = nullptr;
    QObject *m_settings = nullptr;
};

class OtherRoomList;

class AppLockStub : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool locked READ locked NOTIFY lockedChanged)
public:
    using QObject::QObject;
    bool locked() const { return false; }
Q_SIGNALS:
    void lockedChanged();
};

class HandoffStageApp : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QObject *groupCall READ groupCall CONSTANT)
    Q_PROPERTY(QObject *calls READ calls CONSTANT)
    Q_PROPERTY(QObject *callDevices READ callDevices CONSTANT)
    Q_PROPERTY(QObject *rtc READ rtc CONSTANT)
    Q_PROPERTY(QObject *appLock READ appLock CONSTANT)
    Q_PROPERTY(QObject *settings READ settings CONSTANT)
    Q_PROPERTY(QObject *roomList READ roomList CONSTANT)
    Q_PROPERTY(QString emojiFontFamily READ emojiFontFamily CONSTANT)
    Q_PROPERTY(bool softwareRenderer READ softwareRenderer CONSTANT)
    Q_PROPERTY(QString currentRoomId READ currentRoomId CONSTANT)
public:
    HandoffStageApp(QObject *groupCall, QObject *rtc, QObject *parent = nullptr);
    QObject *groupCall() const { return m_groupCall; }
    QObject *calls() const { return m_calls; }
    QObject *callDevices() const { return m_devices; }
    QObject *rtc() const { return m_rtc; }
    QObject *appLock() const { return m_appLock; }
    QObject *settings() const { return m_settings; }
    QObject *roomList() const;
    QString emojiFontFamily() const { return {}; }
    bool softwareRenderer() const { return false; }
    Q_INVOKABLE void openRoom(const QString &) {}
    Q_INVOKABLE void showSettingsSection(const QString &) {}
    Q_INVOKABLE QUrl defaultFileDialogFolder() const { return QUrl(); }
    QString currentRoomId() const
    { return QStringLiteral("!handoff:mock.local"); }

private:
    QObject *m_groupCall = nullptr;
    CameraCallsStub *m_calls = nullptr;
    CameraDevicesStub *m_devices = nullptr;
    QObject *m_rtc = nullptr;
    AppLockStub *m_appLock = nullptr;
    CameraSettingsStub *m_settings = nullptr;
    OtherRoomList *m_roomList = nullptr;
};

class VolumeGroupCall : public QObject
{
    Q_OBJECT
public:
    using QObject::QObject;
    Q_INVOKABLE int participantVolume(const QString &) const { return stored; }
    Q_INVOKABLE void setParticipantVolume(const QString &id, int percent)
    {
        lastId = id;
        stored = percent;
        ++writes;
    }
    int stored = 100;
    int writes = 0;
    QString lastId;
};

class VolumeApp : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QObject *groupCall READ groupCall CONSTANT)
public:
    explicit VolumeApp(QObject *parent = nullptr)
        : QObject(parent), m_call(new VolumeGroupCall(this)) {}
    QObject *groupCall() const { return m_call; }
    VolumeGroupCall *call() const { return m_call; }

private:
    VolumeGroupCall *m_call = nullptr;
};

class OtherRoomCall : public QObject
{
    Q_OBJECT
    Q_PROPERTY(int state READ stateInt NOTIFY changed)
    Q_PROPERTY(QString activeRoomId READ activeRoomId NOTIFY changed)
    Q_PROPERTY(bool microphoneMuted READ microphoneMuted NOTIFY changed)
    Q_PROPERTY(bool deafened READ deafened NOTIFY changed)
    Q_PROPERTY(bool muteControlAvailable READ muteControlAvailable CONSTANT)
    Q_PROPERTY(bool videoSupported READ videoSupported CONSTANT)
    Q_PROPERTY(bool videoCall READ videoCall NOTIFY changed)
    Q_PROPERTY(bool cameraOn READ cameraOn NOTIFY changed)
public:
    using QObject::QObject;

    int stateInt() const { return static_cast<int>(m_state); }
    void setState(CallController::State state)
    {
        if (m_state == state)
            return;
        m_state = state;
        Q_EMIT changed();
    }
    QString activeRoomId() const { return m_roomId; }
    void setActiveRoomId(const QString &roomId)
    {
        if (m_roomId == roomId)
            return;
        m_roomId = roomId;
        Q_EMIT changed();
    }
    bool microphoneMuted() const { return false; }
    bool deafened() const { return false; }
    bool muteControlAvailable() const { return true; }
    bool videoSupported() const { return false; }
    bool videoCall() const { return false; }
    bool cameraOn() const { return false; }

    Q_INVOKABLE void toggleMicrophoneMuted() { ++micToggles; }
    Q_INVOKABLE void toggleDeafened() { ++deafenToggles; }
    Q_INVOKABLE void toggleCamera() { ++cameraToggles; }
    Q_INVOKABLE void hangup() { ++hangups; }

    int hangups = 0;
    int micToggles = 0;
    int deafenToggles = 0;
    int cameraToggles = 0;

Q_SIGNALS:
    void changed();

private:
    CallController::State m_state = CallController::State::Idle;
    QString m_roomId;
};

class OtherRoomGroupCall : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool active READ active CONSTANT)
    Q_PROPERTY(QString roomId READ roomId CONSTANT)
public:
    using QObject::QObject;
    bool active() const { return false; }
    QString roomId() const { return {}; }
};

class OtherRoomDevices : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool preferredMicrophoneMissing READ missing CONSTANT)
    Q_PROPERTY(bool preferredMicrophoneUnusable READ unusable CONSTANT)
    Q_PROPERTY(bool preferredSpeakerMissing READ speakerMissing CONSTANT)
public:
    using QObject::QObject;
    bool missing() const { return false; }
    bool unusable() const { return false; }
    bool speakerMissing() const { return false; }
};

class OtherRoomList : public QObject
{
    Q_OBJECT
public:
    using QObject::QObject;
    Q_INVOKABLE QVariantMap findRoom(const QString &roomId) const
    {
        if (!m_names.contains(roomId))
            return {};
        return { { QStringLiteral("name"), m_names.value(roomId) } };
    }
    void setName(const QString &roomId, const QString &name)
    {
        m_names.insert(roomId, name);
    }
private:
    QHash<QString, QString> m_names;
};

inline HandoffStageApp::HandoffStageApp(QObject *groupCall, QObject *rtc,
                                        QObject *parent)
    : QObject(parent)
    , m_groupCall(groupCall)
    , m_calls(new CameraCallsStub(this))
    , m_devices(new CameraDevicesStub(this))
    , m_rtc(rtc)
    , m_appLock(new AppLockStub(this))
    , m_settings(new CameraSettingsStub(this))
    , m_roomList(new OtherRoomList(this))
{
}

inline QObject *HandoffStageApp::roomList() const { return m_roomList; }

class OtherRoomApp : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QObject *calls READ calls CONSTANT)
    Q_PROPERTY(QObject *groupCall READ groupCall CONSTANT)
    Q_PROPERTY(QObject *callDevices READ callDevices CONSTANT)
    Q_PROPERTY(QObject *roomList READ roomList CONSTANT)
    Q_PROPERTY(QString currentRoomId READ currentRoomId NOTIFY changed)
public:
    explicit OtherRoomApp(QObject *parent = nullptr)
        : QObject(parent), m_calls(new OtherRoomCall(this)),
          m_groupCall(new OtherRoomGroupCall(this)),
          m_devices(new OtherRoomDevices(this)),
          m_roomList(new OtherRoomList(this))
    {
    }

    QObject *calls() const { return m_calls; }
    QObject *groupCall() const { return m_groupCall; }
    QObject *callDevices() const { return m_devices; }
    QObject *roomList() const { return m_roomList; }
    OtherRoomCall *call() const { return m_calls; }
    OtherRoomList *rooms() const { return m_roomList; }
    QString currentRoomId() const { return m_currentRoomId; }
    void setCurrentRoomId(const QString &roomId)
    {
        if (m_currentRoomId == roomId)
            return;
        m_currentRoomId = roomId;
        Q_EMIT changed();
    }
    Q_INVOKABLE void openRoom(const QString &roomId)
    {
        openedRooms.append(roomId);
    }

    QStringList openedRooms;

Q_SIGNALS:
    void changed();

private:
    OtherRoomCall *m_calls = nullptr;
    OtherRoomGroupCall *m_groupCall = nullptr;
    OtherRoomDevices *m_devices = nullptr;
    OtherRoomList *m_roomList = nullptr;
    QString m_currentRoomId;
};

class StubMediaBackend : public CallMediaBackend
{
public:
    using CallMediaBackend::CallMediaBackend;
    void createOffer(const QString &callId) override { Q_UNUSED(callId); }
    void createAnswer(const QString &callId, const QString &sdp) override
    { Q_UNUSED(callId); Q_UNUSED(sdp); }
    void setRemoteAnswer(const QString &callId, const QString &sdp) override
    { Q_UNUSED(callId); Q_UNUSED(sdp); }
    void addRemoteCandidate(const QString &callId, const QString &candidate,
                            const QString &sdpMid, int sdpMLineIndex) override
    { Q_UNUSED(callId); Q_UNUSED(candidate); Q_UNUSED(sdpMid);
      Q_UNUSED(sdpMLineIndex); }
    void setIceServers(const QStringList &uris, const QString &username,
                       const QString &password) override
    { Q_UNUSED(uris); Q_UNUSED(username); Q_UNUSED(password); }
    void close(const QString &callId) override { Q_UNUSED(callId); }
};

class OutboundCallClient : public MockMatrixClient
{
public:
    using MockMatrixClient::MockMatrixClient;

    bool supportsCallSignaling() const override { return true; }

    quint64 callInvite(const QString &roomId, const QString &callId,
                       const QString &partyId, const QString &offerType,
                       const QString &offerSdp, quint64 lifetimeMs,
                       const QString &invitee,
                       const QString &streamMetadataJson) override
    {
        Q_UNUSED(roomId);
        Q_UNUSED(partyId);
        Q_UNUSED(offerType);
        Q_UNUSED(offerSdp);
        Q_UNUSED(lifetimeMs);
        Q_UNUSED(invitee);
        Q_UNUSED(streamMetadataJson);
        lastCallId = callId;
        lastOp = ++opCounter;
        ++invites;
        return lastOp;
    }
    quint64 callAnswer(const QString &roomId, const QString &callId,
                       const QString &partyId, const QString &answerType,
                       const QString &answerSdp,
                       const QString &streamMetadataJson) override
    {
        Q_UNUSED(roomId);
        Q_UNUSED(partyId);
        Q_UNUSED(answerType);
        Q_UNUSED(answerSdp);
        Q_UNUSED(streamMetadataJson);
        lastCallId = callId;
        lastOp = ++opCounter;
        ++answers;
        return lastOp;
    }
    quint64 callHangup(const QString &roomId, const QString &callId,
                       const QString &partyId,
                       const QString &reason) override
    {
        Q_UNUSED(roomId);
        Q_UNUSED(callId);
        Q_UNUSED(partyId);
        Q_UNUSED(reason);
        return ++opCounter;
    }
    QString takeCallSessionDescription(const QString &eventId) override
    {
        Q_UNUSED(eventId);
        return QStringLiteral("v=0 sdp");
    }
    void finishLastSend(bool ok, const QString &category)
    {
        Q_EMIT callSendFinished(lastOp, ok, category, lastCallId, QString());
    }

    quint64 opCounter = 0;
    quint64 lastOp = 0;
    QString lastCallId;
    int invites = 0;
    int answers = 0;
};

class OfferMediaBackend : public StubMediaBackend
{
public:
    using StubMediaBackend::StubMediaBackend;
    void createOffer(const QString &callId) override
    {
        Q_EMIT offerReady(callId, QStringLiteral("v=0 sdp"));
    }
    void createAnswer(const QString &callId,
                      const QString &remoteOfferSdp) override
    {
        Q_UNUSED(remoteOfferSdp);
        Q_EMIT answerReady(callId, QStringLiteral("v=0 sdp"));
    }
    bool supportsVideo() const override { return true; }
    void markConnected(const QString &callId) { Q_EMIT connected(callId); }
    void fail(const QString &callId, const QString &category)
    {
        Q_EMIT failed(callId, category);
    }
};

class ImmediateFailureMediaBackend : public StubMediaBackend
{
public:
    using StubMediaBackend::StubMediaBackend;
    void createOffer(const QString &callId) override
    {
        Q_EMIT failed(callId, QStringLiteral("media_init"));
    }
    bool supportsVideo() const override { return true; }
};

static QQuickItem *findVisualChild(QObject *root, const QString &name)
{
    auto *item = qobject_cast<QQuickItem *>(root);
    if (!item) {
        if (QObject *content = root
                ? root->property("contentItem").value<QObject *>()
                : nullptr)
            item = qobject_cast<QQuickItem *>(content);
    }
    if (!item)
        return nullptr;
    if (item->objectName() == name)
        return item;
    const auto children = item->childItems();
    for (QQuickItem *child : children) {
        if (QQuickItem *found = findVisualChild(child, name))
            return found;
    }
    return nullptr;
}

namespace {
const QString kLegacyCallRoom = QStringLiteral("!dm-bob:mock.local");

void addLegacyCallMember(MockMatrixClient *mock, const QString &own)
{
    MemberInfo self;
    self.userId = own;
    self.displayName = QStringLiteral("Alice");
    mock->setRoomMemberForTest(kLegacyCallRoom, self);
}
}

class CallUiContractTest : public QObject
{
    Q_OBJECT
private:
    static QString read(const QString &path)
    {
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly))
            return {};
        return QString::fromUtf8(f.readAll());
    }

    static QString code(const QString &s)
    {
        QString out = s;
        out.remove(QRegularExpression(QStringLiteral("(?m)^[ \\t]*//.*$")));
        return out;
    }

    static CallCaptionController *captionController(AppController &app)
    {
        return qobject_cast<CallCaptionController *>(
            app.property("callCaptions").value<QObject *>());
    }

    static CaptionSegment captionSegment(const CaptionStreamId &id,
                                         quint64 sequence,
                                         const QString &text, bool final,
                                         qint64 atMs = 0)
    {
        CaptionSegment segment;
        segment.id = id;
        segment.sequence = sequence;
        segment.startMs = atMs;
        segment.endMs = atMs;
        segment.text = text;
        segment.final = final;
        return segment;
    }

    static QQuickItem *captionPanel(QQuickItem *stage)
    {
        return stage->findChild<QQuickItem *>(
            QStringLiteral("callCaptionsPanel"));
    }

    static QQuickItem *captionRow(QObject *repeater, int index)
    {
        QQuickItem *row = nullptr;
        if (!repeater
            || !QMetaObject::invokeMethod(repeater, "itemAt",
                                          Q_RETURN_ARG(QQuickItem *, row),
                                          Q_ARG(int, index)))
            return nullptr;
        return row;
    }

    static QObject *captionRowText(QObject *repeater, int index)
    {
        QQuickItem *row = captionRow(repeater, index);
        return row ? row->findChild<QObject *>(
                         QStringLiteral("callCaptionSegmentText"))
                   : nullptr;
    }

    QObject *openSpeakerMenu(QQmlEngine &engine, AppController &app,
                             QQuickWindow &window,
                             std::unique_ptr<QObject> &owner)
    {
        engine.rootContext()->setContextProperty(
            QStringLiteral("app"), static_cast<QObject *>(&app));
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import MatrixClient
Item {
    width: 420
    height: 700
    CallDeviceChevron {
        objectName: "fixtureSpeakerChevron"
        kind: "speaker"
        x: 20
        y: 20
    }
}
)"), QUrl(QStringLiteral("qrc:/captionspeaker.qml")));
        if (!component.errors().isEmpty()) {
            qWarning("%s", qPrintable(component.errorString()));
            return nullptr;
        }
        owner.reset(component.create());
        auto *outer = qobject_cast<QQuickItem *>(owner.get());
        if (!outer)
            return nullptr;
        outer->setParentItem(window.contentItem());
        if (!window.isVisible()) {
            window.show();
            if (!QTest::qWaitForWindowExposed(&window))
                return nullptr;
        }
        settle();
        auto *chevron = outer->findChild<QQuickItem *>(
            QStringLiteral("fixtureSpeakerChevron"));
        if (!chevron)
            return nullptr;
        auto *menu = chevron->findChild<QObject *>(
            QStringLiteral("callDeviceMenu"));
        if (!menu)
            return nullptr;
        QMetaObject::invokeMethod(chevron, "openMenu");
        return menu;
    }

    QQuickItem *buildCaptionStage(QQmlEngine &engine, AppController &app,
                                  QQuickWindow &window,
                                  std::unique_ptr<QObject> &owner,
                                  bool withSpeakerMenu = false)
    {
        engine.rootContext()->setContextProperty(
            QStringLiteral("app"), static_cast<QObject *>(&app));
        QQmlComponent component(&engine);
        component.setData((withSpeakerMenu ? QByteArrayLiteral(R"(
import QtQuick
import MatrixClient
Item {
    width: 1280
    height: 720
    CallDeviceChevron {
        objectName: "fixtureSpeakerChevron"
        kind: "speaker"
        x: 20
        y: 10
    }
    CallStage {
        objectName: "fixtureCaptionStage"
        y: 50
        width: parent.width
        height: parent.height - 50
    }
}
)") : QByteArrayLiteral(R"(
import QtQuick
import MatrixClient
Item {
    width: 1280
    height: 720
    CallStage {
        objectName: "fixtureCaptionStage"
        width: parent.width
        height: parent.height
    }
}
)")), withSpeakerMenu
            ? QUrl(QStringLiteral("qrc:/captionstagewithmenu.qml"))
            : QUrl(QStringLiteral("qrc:/captionstage.qml")));
        if (!component.errors().isEmpty()) {
            qWarning("%s", qPrintable(component.errorString()));
            return nullptr;
        }
        owner.reset(component.create());
        auto *outer = qobject_cast<QQuickItem *>(owner.get());
        if (!outer)
            return nullptr;
        outer->setParentItem(window.contentItem());
        if (!window.isVisible()) {
            window.show();
            if (!QTest::qWaitForWindowExposed(&window))
                return nullptr;
        }
        settle();
        return outer->findChild<QQuickItem *>(
            QStringLiteral("fixtureCaptionStage"));
    }

    static void settle(int rounds = 3)
    {
        for (int i = 0; i < rounds; ++i) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        }
    }

    // A CallHeaderBar with a fully faked app: the real app needs a joined
    // call and a live RTC session, and this fixture only exercises what the
    // bar renders and which local methods its controls call.
    static QString fakeCallBarQml()
    {
        return QString::fromUtf8(R"QML(
import QtQuick
import MatrixClient

Item {
    id: outer
    width: 900
    height: 220
    property bool rtl: false
    LayoutMirroring.enabled: rtl
    LayoutMirroring.childrenInherit: true

    QtObject {
        id: fakeRtc
        objectName: "fakeRtc"
        property var candidates: []
        signal sessionChanged(string roomId)
        signal availabilityChanged()
        function ownOtherDeviceCandidates(roomId) {
            return roomId === app.currentRoomId ? candidates : []
        }
        function announceSessionChange() {
            sessionChanged(app.currentRoomId)
        }
    }

    QtObject {
        id: fakeCalls
        objectName: "fakeCalls"
        property int state: CallController.Idle
        property string activeRoomId: ""
        property bool microphoneMuted: false
        property bool deafened: false
        property bool muteControlAvailable: false
        property bool videoCall: false
        property bool videoSupported: false
        property bool cameraOn: false
        property int hangups: 0
        property int micToggles: 0
        function toggleMicrophoneMuted() {
            microphoneMuted = !microphoneMuted
            micToggles++
        }
        function toggleDeafened() {}
        function toggleCamera() {}
        function hangup() { hangups++ }
    }

    QtObject {
        id: fakeCallDevices
        objectName: "fakeCallDevices"
        property bool preferredMicrophoneMissing: false
        property bool preferredMicrophoneUnusable: false
        property bool preferredCameraMissing: false
        property bool preferredSpeakerMissing: false
        property string activeMicrophoneId: ""
        property string activeCameraId: ""
        property string activeSpeakerId: ""
        property bool microphonePinned: false
        property var microphones: []
        property var cameras: []
        property var speakers: []
        signal devicesChanged()
        signal selectionChanged()
        function refreshDevices() {}
        function selectMicrophone(id) {}
        function selectCamera(id) {}
        function selectSpeaker(id) {}
    }

    QtObject {
        id: fakeGroupCall
        objectName: "fakeGroupCall"
        property bool active: true
        property string roomId: "!r:mock.local"
        property int state: SfuCallController.Connected
        property bool microphoneMuted: false
        property bool deafened: false
        property bool handRaised: false
        property int participantCount: 2
        property bool cameraOn: false
        property bool screenSharing: false
        property bool screenShareStarting: false
        property bool cameraPermissionPending: false
        property bool cameraPermissionCancelled: false
        property bool sharePermissionCancelled: false
        property bool microphoneSilent: false
        property real microphoneLevel: 0
        property var noiseSuppressionChoices: []
        property string noiseSuppressionFailedMode: ""
        property bool noiseSuppressionFallbackToWebrtc: false
        property bool shareAudioSupported: false
        property bool shareAudioExcludesOwnPlayback: false
        property int shareAudioMode: 0
        property var shareAudioApps: []
        property bool shareAudioCanChooseApps: false
        property var shareAudioApplications: []
        property string shareAudioStatus: ""
        property bool shareAudioHeard: false
        property bool shareAudioMuted: false
        property bool shareHasAudio: false
        property real shareVolume: 1
        property bool streamInfoVisible: false
        property var streamInfo: []
        property var callHealth: []
        property var stageState: null
        property var participantModel: null
        property var shareModel: null
        property int participantsRevision: 0
        property var screenShareSources: []
        property bool windowCaptureSupported: false
        property string unsupportedVideoCodec: ""
        property bool remoteMediaBlocked: false
        property bool mediaEncrypted: true
        property int micToggles: 0
        property int leaves: 0
        function toggleMicrophoneMuted() {
            microphoneMuted = !microphoneMuted
            micToggles++
        }
        function toggleDeafened() { deafened = !deafened }
        function toggleCamera() { cameraOn = !cameraOn }
        function toggleHandRaised() { handRaised = !handRaised }
        function requestScreenShare() {}
        function stopScreenShare() {}
        function sendCallReaction(emoji, target) {}
        function leave() { leaves++ }
        function participantVolume(id) { return 100 }
        function setParticipantVolume(id, percent) {}
    }

    QtObject {
        id: fakeSettings
        objectName: "fakeSettings"
        property int microphoneGain: 100
        property string noiseSuppressionMode: ""
        property int shareMaxHeight: 1080
        property int shareFps: 30
        property int shareBitrateCapKbps: 0
        property bool holdWritesWhileDragging: false
        property int shareQualityDemandingAt: 0
    }

    QtObject {
        id: fakeEmojiCatalog
        objectName: "fakeEmojiCatalog"
        property var categories: []
        property string category: ""
        property int count: 0
        property string preferredTone: ""
        property var recentEmoji: []
        property string searchText: ""
        function recordUse(emoji) {}
        function variantsFor(baseEmoji) { return [] }
    }

    QtObject {
        id: fakeStickers
        objectName: "fakeStickers"
        property bool available: false
        property int revision: 0
        function isFavourite(url) { return false }
        function packEmoticons(packId) { return [] }
        function reactionEmoticons() { return [] }
        function recordCustomUse(row) {}
        function refreshIfStale() {}
        function toggleFavourite(url) {}
    }

    QtObject {
        id: app
        objectName: "fakeApp"
        property QtObject rtc: fakeRtc
        property QtObject calls: fakeCalls
        property QtObject callDevices: fakeCallDevices
        property QtObject groupCall: fakeGroupCall
        property QtObject settings: fakeSettings
        property QtObject emojiCatalog: fakeEmojiCatalog
        property QtObject stickers: fakeStickers
        property string currentRoomId: "!r:mock.local"
        property string emojiFontFamily: "sans"
    }

    CallHeaderBar {
        id: fixtureBar
        objectName: "fixtureBar"
        placement: "dock"
        width: outer.width
    }
}
)QML");
    }

    static bool logInMock(AppController &app)
    {
        QSignalSpy loginSpy(app.auth(), &AuthManager::loginSucceeded);
        app.auth()->login(QStringLiteral("https://mock.local"),
                          QStringLiteral("alice"),
                          QStringLiteral("unused"));
        return loginSpy.wait(3000);
    }

    // Invoked by name so the same tests build against the pre-change tree.
    static QVariantMap callResultFor(AppController &app, const QString &room,
                                     bool *called)
    {
        QVariantMap out;
        const bool ok = QMetaObject::invokeMethod(
            &app, "callResultNotice", Q_RETURN_ARG(QVariantMap, out),
            Q_ARG(QString, room));
        if (called)
            *called = ok;
        return out;
    }

    static bool invokeBool(AppController &app, const char *method,
                           const QString &room, bool *value = nullptr)
    {
        bool out = false;
        const bool ok = QMetaObject::invokeMethod(
            &app, method, Q_RETURN_ARG(bool, out), Q_ARG(QString, room));
        if (value)
            *value = out;
        return ok;
    }

    static void recordSendFailure(AppController &app, OutboundCallClient &client,
                                  const QString &room,
                                  const QString &category = QStringLiteral(
                                      "network"))
    {
        QVERIFY(app.calls()->placeCallWithOffer(room, QStringLiteral("v=0 sdp")));
        client.finishLastSend(false, category);
    }

    QQuickItem *buildBanner(QQmlEngine &engine, StubApp &stub,
                            const QString &room)
    {
        engine.rootContext()->setContextProperty(
            QStringLiteral("app"), static_cast<QObject *>(&stub));
        auto *ctx = new QQmlContext(engine.rootContext(), this);
        auto *component = new QQmlComponent(&engine, this);
        component->loadFromModule(QStringLiteral("MatrixClient"),
                                  QStringLiteral("RoomCallBanner"));
        if (!component->errors().isEmpty()) {
            qWarning("%s", qPrintable(component->errorString()));
            return nullptr;
        }
        auto *item = qobject_cast<QQuickItem *>(component->create(ctx));
        if (item) {
            item->setParent(component);
            item->setParentItem(m_fixtureWindow.contentItem());
            item->setProperty("roomId", room);
        }
        return item;
    }

    QQuickWindow m_fixtureWindow;

    static QString capabilityReasonFor(RtcController &controller,
                                       const QString &room, bool *called = nullptr)
    {
        QString out = QStringLiteral("missing");
        const bool ok = QMetaObject::invokeMethod(
            &controller, "capabilityReason", Q_RETURN_ARG(QString, out),
            Q_ARG(QString, room));
        if (called)
            *called = ok;
        return out;
    }

    static RtcParticipant capabilityParticipant(const QString &userId,
                                                const QString &protocol,
                                                const QString &authenticatedDevice)
    {
        RtcParticipant participant;
        participant.userId = userId;
        participant.deviceId = authenticatedDevice;
        participant.intent = QStringLiteral("audio");
        participant.joinedAtMs = 1000;
        participant.expiresAtMs =
            QDateTime::currentMSecsSinceEpoch() + 3600000;
        participant.protocol = protocol;
        participant.wireFormat = protocol == QLatin1String("stable4143")
            ? QStringLiteral("rtc") : QStringLiteral("session");
        participant.authenticatedDevice = authenticatedDevice;
        participant.memberInstance = QStringLiteral("member-1");
        participant.protocolMemberId = participant.memberInstance;
        return participant;
    }

    static void injectSession(RtcController &controller,
                              CapabilityClient &client, const QString &room,
                              const QVector<RtcParticipant> &participants,
                              bool slotClosed = false)
    {
        controller.refresh(room);
        RtcSessionData session;
        session.roomId = room;
        session.participants = participants;
        session.slotClosed = slotClosed;
        session.slotPresent = true;
        Q_EMIT client.rtcSessionReceived(client.lastSessionOp, session);
    }

    static QString normalized(const QString &s)
    {
        QString out = s;
        out.replace(QRegularExpression(QStringLiteral("\\s+")),
                    QStringLiteral(" "));
        return out.trimmed();
    }

    struct ShareRow {
        QString name;
        QString application;
        quint64 handle;
    };
    static QVariantList pickerRows(const QList<ShareRow> &rows)
    {
        QVariantList out;
        int display = 0;
        for (const ShareRow &row : rows) {
            out.append(QVariantMap{
                { QStringLiteral("index"),
                  row.handle != 0 ? -1 : display++ },
                { QStringLiteral("windowHandle"), row.handle },
                { QStringLiteral("name"), row.name },
                { QStringLiteral("application"), row.application },
                { QStringLiteral("geometry"), QStringLiteral("1920 x 1080") },
                { QStringLiteral("primary"), false },
                { QStringLiteral("current"), false },
            });
        }
        return out;
    }

    static void clickCentre(QQuickWindow *window, QQuickItem *item)
    {
        testsupport::clickWhenSettled(window, item);
        QCoreApplication::processEvents();
    }

    static void clickItem(QQuickWindow *window, QQuickItem *view, int viewIndex)
    {
        QQuickItem *item = nullptr;
        QMetaObject::invokeMethod(view, "itemAtIndex",
                                  Q_RETURN_ARG(QQuickItem *, item),
                                  Q_ARG(int, viewIndex));
        QVERIFY2(item != nullptr, "no delegate was created for that row");
        clickCentre(window, item);
    }

private Q_SLOTS:
    void theGroupCallIsHandedItsSettings()
    {
        const QString app = normalized(
            read(QStringLiteral(QML_DIR "/../src/app/AppController.cpp")));
        QVERIFY2(!app.isEmpty(), "AppController.cpp did not read");
        QVERIFY2(app.contains(QStringLiteral("m_groupCall->setSettings(")),
                 "AppController never hands SfuCallController a "
                 "SettingsManager: microphone gain and every per-participant "
                 "volume are inert and nothing is remembered");
    }

    void everyPathThatTakesTheSessionAwayLeavesTheCallFirst()
    {
        const QString app = normalized(
            code(read(QStringLiteral(QML_DIR "/../src/app/AppController.cpp"))));
        QVERIFY2(!app.isEmpty(), "AppController.cpp did not read");

        struct Path { const char *fn; const char *teardown; };
        const Path paths[] = {
            { "void AppController::prepareForShutdown", "stopSync()" },
            { "void AppController::switchToAccount", "detachSession()" },
        };
        for (const Path &path : paths) {
            const int at = app.indexOf(QLatin1String(path.fn));
            QVERIFY2(at >= 0,
                     qPrintable(QStringLiteral("%1 is gone, so this test is "
                                               "pinning nothing")
                                    .arg(QLatin1String(path.fn))));
            const int next = app.indexOf(QStringLiteral("\nvoid AppController::"),
                                         at + 1);
            const QString body =
                next > at ? app.mid(at, next - at) : app.mid(at);
            const int leave = body.indexOf(QStringLiteral("m_groupCall->leave()"));
            const int down = body.indexOf(QLatin1String(path.teardown));
            QVERIFY2(leave >= 0,
                     qPrintable(QStringLiteral(
                         "%1 never leaves the call, so a live membership is "
                         "stranded in the room until it expires")
                                    .arg(QLatin1String(path.fn))));
            QVERIFY2(down >= 0,
                     qPrintable(QStringLiteral("%1 no longer calls %2")
                                    .arg(QLatin1String(path.fn),
                                         QLatin1String(path.teardown))));
            QVERIFY2(leave < down,
                     qPrintable(QStringLiteral(
                         "%1 tears the session down BEFORE leaving the call, "
                         "so the retraction has no client to reach")
                                    .arg(QLatin1String(path.fn))));
        }
    }

    void inCallControlsLiveAtTheTopOfTheConversation()
    {
        const QString bar = normalized(
            read(QStringLiteral(QML_DIR "/CallHeaderBar.qml")));
        QVERIFY(!bar.isEmpty());

        for (const auto &name : {"callBarMicButton", "callBarDeafenButton",
                                 "callBarCameraButton",
                                 "callBarScreenShareButton",
                                 "callBarHangUpButton"}) {
            QVERIFY2(bar.contains(QStringLiteral("objectName: \"%1\"")
                                      .arg(QLatin1String(name))),
                     qPrintable(QStringLiteral("missing %1")
                                    .arg(QLatin1String(name))));
        }
        QVERIFY(bar.contains(QStringLiteral("objectName: \"callBarMicChevron\"")));
        QVERIFY(bar.contains(
            QStringLiteral("objectName: \"callBarSpeakerChevron\"")));
        QVERIFY(bar.contains(QStringLiteral("callRoomId === app.currentRoomId")));
        QVERIFY(bar.contains(QStringLiteral("app.groupCall.requestScreenShare()")));
    }

    void theShareBarSaysWhatTheAudienceSeesAndCanPause()
    {
        const QString bar = normalized(
            read(QStringLiteral(QML_DIR "/CallHeaderBar.qml")));
        QVERIFY(!bar.isEmpty());
        QVERIFY2(bar.contains(QStringLiteral(
                     "objectName: \"callBarSharePauseButton\"")),
                 "sharing has no pause control beside the stop control");
        QVERIFY(bar.contains(
            QStringLiteral("app.groupCall.toggleScreenSharePaused()")));
        QVERIFY(bar.contains(
            QStringLiteral("qsTr(\"Pause sharing the screen\")")));
        QVERIFY(bar.contains(
            QStringLiteral("qsTr(\"Resume sharing the screen\")")));

        const QString tile = normalized(
            read(QStringLiteral(QML_DIR "/CallShareTile.qml")));
        QVERIFY(!tile.isEmpty());
        QVERIFY2(tile.contains(QStringLiteral(
                     "objectName: \"callSharePresenterState\"")),
                 "the presenter cannot see what the audience receives");
        QVERIFY(tile.contains(
            QStringLiteral("app.groupCall.screenSharePointerVisible")));
        QVERIFY(tile.contains(QStringLiteral("app.groupCall.screenShareBoundary")));
        QVERIFY(tile.contains(QStringLiteral("qsTr(\"pointer shown\")")));
        QVERIFY(tile.contains(QStringLiteral("qsTr(\"pointer hidden\")")));
        QVERIFY(tile.contains(QStringLiteral("qsTr(\"Sharing a window\")")));
        QVERIFY(tile.contains(QStringLiteral("qsTr(\"Sharing a display\")")));
        QVERIFY2(tile.contains(QStringLiteral(
                     "visible: root.local && root._presenterSummary.length > 0")),
                 "the pointer state must stay local chrome, never part of the "
                 "captured picture");

        const QString main = normalized(
            read(QStringLiteral(QML_DIR "/MainScreen.qml")));
        QVERIFY(main.contains(
            QStringLiteral("call.toggleScreenSharePause")));
        QVERIFY(main.contains(
            QStringLiteral("app.groupCall.toggleScreenSharePaused()")));
    }

    void theCornerCardNoLongerOwnsALiveCall()
    {
        const QString card = normalized(
            read(QStringLiteral(QML_DIR "/IncomingCallPrompt.qml")));
        QVERIFY(!card.isEmpty());
        QVERIFY2(!card.contains(QStringLiteral("inCallMuteButton")),
                 "mute moved to the top bar and must not be duplicated here");
        QVERIFY(card.contains(QStringLiteral("(inCall && !barCovers)")));
        QVERIFY(card.contains(QStringLiteral(
            "app.calls.activeRoomId === app.currentRoomId")));
        QVERIFY(card.contains(QStringLiteral("incomingCallPromptHangup")));
    }

    void promptBindsToCallStateNotPolicy()
    {
        const QString norm = normalized(
            read(QStringLiteral(QML_DIR "/IncomingCallPrompt.qml")));
        QVERIFY(!norm.isEmpty());
        QVERIFY(norm.contains(
            QStringLiteral("app.calls.activeCallId !== dismissedCallId")));
        QVERIFY(norm.contains(QStringLiteral("app.currentScreen === 1")));
        QVERIFY(!norm.contains(QStringLiteral("shouldRing")));
        QVERIFY(norm.contains(
            QStringLiteral("onClicked: app.calls.rejectIncoming()")));
        QVERIFY(norm.contains(QStringLiteral("onClicked: root.dismiss()")));
        QVERIFY(norm.contains(QStringLiteral(
            "root.dismissedCallId = id")));
        QVERIFY(norm.contains(QStringLiteral("app.callSounds.dismissRing(id)")));
        QVERIFY(norm.contains(
            QStringLiteral("objectName: \"incomingCallPromptDecline\"")));
        QVERIFY(norm.contains(
            QStringLiteral("objectName: \"incomingCallPromptDismiss\"")));
        QVERIFY(norm.contains(
            QStringLiteral("objectName: \"incomingCallPromptHangup\"")));
        QVERIFY(norm.contains(
            QStringLiteral("onClicked: app.calls.hangup()")));
        QVERIFY(norm.contains(QStringLiteral(
            "readonly property bool legacyAcceptOffered: root.ringing && "
            "!root.rtcRing && app.calls.mediaBackendAvailable")));
        QVERIFY(norm.contains(
            QStringLiteral("visible: root.legacyAcceptOffered")));
        QVERIFY(norm.contains(
            QStringLiteral("if (!app.calls.answer(true))")));
        QVERIFY(norm.contains(QStringLiteral("isn't supported yet")));
        QVERIFY(!norm.contains(QStringLiteral("sdp"),
                               Qt::CaseInsensitive));
    }

    void placeCallEntryIsDmAndEngineGated()
    {
        const QString norm = normalized(
            read(QStringLiteral(QML_DIR "/TimelinePane.qml")));
        QVERIFY(!norm.isEmpty());
        const int button = norm.indexOf(
            QStringLiteral("objectName: \"startVoiceCallButton\""));
        QVERIFY(button >= 0);
        const QString scope = norm.mid(button, 2000);
        QVERIFY(scope.contains(
            QStringLiteral("app.canStartCall(pane.roomId)")));
        QVERIFY(scope.contains(QStringLiteral(
            "if (app.canStartCall(pane.roomId))")));
        QVERIFY(scope.contains(QStringLiteral(
            "app.startCall(pane.roomId, false)")));
        QVERIFY(scope.contains(QStringLiteral(
            "callFormatMenu.popup(")));
        QVERIFY(scope.contains(QStringLiteral("!app.groupCall.active")));
        QVERIFY(scope.contains(QStringLiteral("enabled: true")));
        QVERIFY2(!norm.contains(QStringLiteral("Voice calls are coming soon")),
                 "the coming-soon wording must not outlive the disabled state");
        const int visible = scope.indexOf(QStringLiteral("visible:"));
        const int enabled = scope.indexOf(QStringLiteral("enabled: true"));
        QVERIFY(visible >= 0 && enabled > visible);
        QVERIFY(scope.mid(visible, enabled - visible)
                    .contains(QStringLiteral("app.canStartCall(")));
    }

    void mainHostsTheCallPromptAboveThePassiveOnes()
    {
        const QString norm =
            normalized(read(QStringLiteral(QML_DIR "/Main.qml")));
        QVERIFY(!norm.isEmpty());
        const int host =
            norm.indexOf(QStringLiteral("objectName: \"cornerPromptHost\""));
        QVERIFY(host >= 0);
        const int call = norm.indexOf(
            QStringLiteral("IncomingCallPrompt {"), host);
        const int update = norm.indexOf(
            QStringLiteral("UpdateAvailablePrompt {"), host);
        const int verify = norm.indexOf(
            QStringLiteral("VerifySessionPrompt {"), host);
        QVERIFY(call > host);
        QVERIFY(update > call);
        QVERIFY(verify > update);
    }

    void settingsExposeTheRingToggle()
    {
        const QString norm = normalized(
            read(QStringLiteral(QML_DIR "/SettingsScreen.qml")));
        QVERIFY(!norm.isEmpty());
        QVERIFY(norm.contains(
            QStringLiteral("objectName: \"ringForCallsCheck\"")));
        QVERIFY(norm.contains(
            QStringLiteral("checked: app.settings.ringForCalls")));
        QVERIFY(norm.contains(
            QStringLiteral("app.settings.ringForCalls = checked")));
    }

    void callHeaderBarInstantiatesAndLaysOutItsControls()
    {
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(),
                            &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QSignalSpy createdSpy(&engine,
                              &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"),
                              QStringLiteral("CallHeaderBar"));
        if (createdSpy.isEmpty())
            QVERIFY(createdSpy.wait(3000));
        auto *root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY2(root != nullptr, "CallHeaderBar must instantiate");

        QCOMPARE(root->property("live").toBool(), false);
        QCOMPARE(root->property("visible").toBool(), false);
        QCOMPARE(root->property("height").toDouble(), 0.0);

        for (const auto &name : {"callBarMicButton", "callBarMicChevron",
                                 "callBarDeafenButton",
                                 "callBarSpeakerChevron",
                                 "callBarHangUpButton"}) {
            auto *item = root->findChild<QQuickItem *>(QLatin1String(name));
            QVERIFY2(item != nullptr,
                     qPrintable(QStringLiteral("missing %1")
                                    .arg(QLatin1String(name))));
            QVERIFY2(item->implicitWidth() > 0 && item->implicitHeight() > 0,
                     qPrintable(QStringLiteral("%1 has no size")
                                    .arg(QLatin1String(name))));
        }
    }

    void aCallControlButtonExposesItsToggledStateToScreenReaders()
    {
        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import MatrixClient
Item {
    implicitWidth: 132
    implicitHeight: 44
    CallControlButton {
        objectName: "accessibleToggleProbe"
        x: 0
        toggle: true
        tooltip: "Probe toggle"
    }
    CallControlButton {
        objectName: "accessibleActiveActionProbe"
        x: 44
        role: "active"
        tooltip: "Probe active action"
    }
    CallControlButton {
        objectName: "accessibleDangerProbe"
        x: 88
        role: "danger"
        tooltip: "Probe danger action"
    }
}
)"),
                          QUrl());
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> holder(component.create());
        auto *root = qobject_cast<QQuickItem *>(holder.get());
        QVERIFY(root != nullptr);
        auto *toggle = root->findChild<QQuickItem *>(
            QStringLiteral("accessibleToggleProbe"));
        auto *activeAction = root->findChild<QQuickItem *>(
            QStringLiteral("accessibleActiveActionProbe"));
        auto *danger = root->findChild<QQuickItem *>(
            QStringLiteral("accessibleDangerProbe"));
        QVERIFY2(toggle && activeAction && danger,
                 "the probe controls must instantiate");
        QQuickWindow window;
        window.resize(132, 44);
        root->setParentItem(window.contentItem());
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));

        QAccessibleInterface *toggleIface =
            QAccessible::queryAccessibleInterface(toggle);
        QVERIFY2(toggleIface != nullptr,
                 "the call control must have an accessible interface");
        QVERIFY2(toggleIface->state().checkable,
                 "a toggle control must read as checkable while it is off");
        QVERIFY2(!toggleIface->state().checked,
                 "an off toggle must not read as checked");
        QVERIFY(toggle->setProperty("role",
                                    QVariant(QStringLiteral("active"))));
        toggleIface = QAccessible::queryAccessibleInterface(toggle);
        QVERIFY2(toggleIface->state().checkable,
                 "a toggle control must stay checkable while it is on");
        QVERIFY2(toggleIface->state().checked,
                 "the mute/deafen state must reach screen readers as checked");

        QAccessibleInterface *activeIface =
            QAccessible::queryAccessibleInterface(activeAction);
        QVERIFY2(activeIface != nullptr,
                 "the probe action must have an accessible interface");
        QVERIFY2(!activeIface->state().checkable,
                 "an action that merely looks active is not a toggle");
        QVERIFY2(!activeIface->state().checked,
                 "an action that merely looks active must not read as checked");

        QAccessibleInterface *dangerIface =
            QAccessible::queryAccessibleInterface(danger);
        QVERIFY2(dangerIface != nullptr,
                 "the danger probe must have an accessible interface");
        QVERIFY2(!dangerIface->state().checkable,
                 "a danger action is not a toggle");
        QVERIFY2(!dangerIface->state().checked,
                 "a danger action must not read as checked");
    }

    void theHeaderMicAndDeafenTogglesCarryTheCallStateToScreenReaders()
    {
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(),
                            &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QSignalSpy createdSpy(&engine,
                              &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"),
                              QStringLiteral("CallHeaderBar"));
        if (createdSpy.isEmpty())
            QVERIFY(createdSpy.wait(3000));
        auto *root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY2(root != nullptr, "CallHeaderBar must instantiate");

        auto *mic = root->findChild<QQuickItem *>(
            QStringLiteral("callBarMicButton"));
        auto *deafen = root->findChild<QQuickItem *>(
            QStringLiteral("callBarDeafenButton"));
        QVERIFY2(mic && deafen, "the header's mic and deafen controls exist");
        QAccessibleInterface *micIface = QAccessible::queryAccessibleInterface(mic);
        QAccessibleInterface *deafenIface =
            QAccessible::queryAccessibleInterface(deafen);
        QVERIFY(micIface && deafenIface);
        QVERIFY2(micIface->state().checkable,
                 "the mic control must be a toggle while it is off");
        QVERIFY2(deafenIface->state().checkable,
                 "the deafen control must be a toggle while it is off");
        QVERIFY2(!micIface->state().checked,
                 "an unmuted microphone must not read as checked");
        QVERIFY2(!deafenIface->state().checked,
                 "an undeafened output must not read as checked");

        auto *hangUp = root->findChild<QQuickItem *>(
            QStringLiteral("callBarHangUpButton"));
        QVERIFY2(hangUp != nullptr, "the header's leave-call control exists");
        QAccessibleInterface *hangUpIface =
            QAccessible::queryAccessibleInterface(hangUp);
        QVERIFY(hangUpIface != nullptr);
        QVERIFY2(!hangUpIface->state().checkable,
                 "leaving the call is an action, not a toggle");
        QVERIFY2(!hangUpIface->state().checked,
                 "leaving the call must not read as checked");

        QVERIFY(QMetaObject::invokeMethod(controller.calls(),
                                          "toggleDeafened"));
        QTRY_VERIFY(deafenIface->state().checked);
        QVERIFY2(deafenIface->state().checkable,
                 "the deafen toggle must stay checkable while it is on");
        QVERIFY2(micIface->state().checked,
                 "deafening mutes the microphone too");

        QVERIFY(QMetaObject::invokeMethod(controller.calls(),
                                          "toggleDeafened"));
        QTRY_VERIFY(!deafenIface->state().checked);
        QVERIFY2(!micIface->state().checked,
                 "undeafening restores the pre-deafen mute state");

        QVERIFY(QMetaObject::invokeMethod(controller.calls(),
                                          "toggleMicrophoneMuted"));
        QTRY_VERIFY(micIface->state().checked);
        QVERIFY2(micIface->state().checkable,
                 "the mic toggle must stay checkable while it is on");
        QVERIFY2(!deafenIface->state().checked,
                 "muting must not mark the deafen control checked");

        QVERIFY(QMetaObject::invokeMethod(controller.calls(),
                                          "toggleMicrophoneMuted"));
        QTRY_VERIFY(!micIface->state().checked);
    }

    void theCallBarNamesTheOtherDeviceAndItsActionsStayLocal()
    {
        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData(fakeCallBarQml().toUtf8(), QUrl());
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> holder(component.create());
        auto *outer = qobject_cast<QQuickItem *>(holder.get());
        QVERIFY2(outer, "the fake call bar fixture did not load");

        QQuickWindow window;
        window.resize(900, 220);
        outer->setParentItem(window.contentItem());
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        settle(8);

        auto *bar = outer->findChild<QQuickItem *>(
            QStringLiteral("fixtureBar"));
        auto *groupCall = outer->findChild<QObject *>(
            QStringLiteral("fakeGroupCall"));
        auto *calls = outer->findChild<QObject *>(QStringLiteral("fakeCalls"));
        auto *rtc = outer->findChild<QObject *>(QStringLiteral("fakeRtc"));
        QVERIFY(bar && groupCall && calls && rtc);
        auto *notice = bar->findChild<QQuickItem *>(
            QStringLiteral("callBarOtherDeviceNotice"));
        auto *mic = bar->findChild<QQuickItem *>(
            QStringLiteral("callBarMicButton"));
        auto *hangUp = bar->findChild<QQuickItem *>(
            QStringLiteral("callBarHangUpButton"));
        QVERIFY(notice && mic && hangUp);
        QVERIFY2(!notice->isVisible(), "the notice appeared with no candidate");
        QCOMPARE(mic->property("tooltip").toString(),
                 QStringLiteral("Mute microphone"));
        QCOMPARE(hangUp->property("tooltip").toString(),
                 QStringLiteral("Leave call"));

        rtc->setProperty("candidates", QVariantList{
            otherDeviceCandidate(QStringLiteral("@me:mock.local"),
                                 QStringLiteral("PHONE")),
        });
        QVERIFY(QMetaObject::invokeMethod(rtc, "announceSessionChange"));
        settle(8);

        QVERIFY2(notice->isVisible(),
                 "the call bar never said this account is in the call on "
                 "another device");
        QCOMPARE(mic->property("tooltip").toString(),
                 QStringLiteral("Mute here"));
        QCOMPARE(hangUp->property("tooltip").toString(),
                 QStringLiteral("Leave here"));

        clickCentre(&window, mic);
        QCOMPARE(groupCall->property("micToggles").toInt(), 1);
        QCOMPARE(groupCall->property("leaves").toInt(), 0);
        QCOMPARE(calls->property("micToggles").toInt(), 0);
        QCOMPARE(calls->property("hangups").toInt(), 0);

        clickCentre(&window, hangUp);
        QCOMPARE(groupCall->property("leaves").toInt(), 1);
        QCOMPARE(calls->property("hangups").toInt(), 0);

        rtc->setProperty("candidates", QVariantList{});
        QVERIFY(QMetaObject::invokeMethod(rtc, "announceSessionChange"));
        settle(8);

        QVERIFY2(!notice->isVisible(),
                 "the notice stayed after the other device left the call");
        QCOMPARE(mic->property("tooltip").toString(),
                 QStringLiteral("Unmute microphone"));
        QCOMPARE(hangUp->property("tooltip").toString(),
                 QStringLiteral("Leave call"));
    }

    void aDirectCallDoesNotClaimTheSeparateRtcCallIsOnAnotherDevice()
    {
        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData(fakeCallBarQml().toUtf8(), QUrl());
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> holder(component.create());
        auto *outer = qobject_cast<QQuickItem *>(holder.get());
        QVERIFY(outer);
        auto *bar = outer->findChild<QQuickItem *>(QStringLiteral("fixtureBar"));
        auto *groupCall = outer->findChild<QObject *>(QStringLiteral("fakeGroupCall"));
        auto *calls = outer->findChild<QObject *>(QStringLiteral("fakeCalls"));
        auto *rtc = outer->findChild<QObject *>(QStringLiteral("fakeRtc"));
        QVERIFY(bar && groupCall && calls && rtc);
        groupCall->setProperty("active", false);
        calls->setProperty("state", static_cast<int>(CallController::State::Active));
        calls->setProperty("activeRoomId", QStringLiteral("!r:mock.local"));
        calls->setProperty("muteControlAvailable", true);
        rtc->setProperty("candidates", QVariantList{
            otherDeviceCandidate(QStringLiteral("@me:mock.local"),
                                 QStringLiteral("PHONE")),
        });
        QVERIFY(QMetaObject::invokeMethod(rtc, "announceSessionChange"));

        QQuickWindow window;
        window.resize(900, 220);
        outer->setParentItem(window.contentItem());
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        settle(8);

        auto *notice = bar->findChild<QQuickItem *>(
            QStringLiteral("callBarOtherDeviceNotice"));
        auto *mic = bar->findChild<QQuickItem *>(QStringLiteral("callBarMicButton"));
        auto *hangUp = bar->findChild<QQuickItem *>(QStringLiteral("callBarHangUpButton"));
        QVERIFY(notice && mic && hangUp);
        QVERIFY(bar->isVisible());
        QVERIFY2(!notice->isVisible(),
                 "a separate MatrixRTC membership was presented as this direct call");
        QCOMPARE(bar->property("ownDeviceNoticeHeight").toInt(), 0);
        QCOMPARE(mic->property("tooltip").toString(), QStringLiteral("Mute microphone"));
        QCOMPARE(hangUp->property("tooltip").toString(), QStringLiteral("Leave call"));

        clickCentre(&window, mic);
        QCOMPARE(calls->property("micToggles").toInt(), 1);
        QCOMPARE(calls->property("hangups").toInt(), 0);
        QCOMPARE(groupCall->property("micToggles").toInt(), 0);
        QCOMPARE(groupCall->property("leaves").toInt(), 0);
        QCOMPARE(mic->property("tooltip").toString(), QStringLiteral("Unmute microphone"));

        clickCentre(&window, hangUp);
        QCOMPARE(calls->property("hangups").toInt(), 1);
        QCOMPARE(calls->property("micToggles").toInt(), 1);
        QCOMPARE(groupCall->property("micToggles").toInt(), 0);
        QCOMPARE(groupCall->property("leaves").toInt(), 0);
    }

    void theOtherDeviceNoticeRechecksTheControllerWhenReturningToTheCallRoom()
    {
        StubRtc rtc;
        const QString room = QStringLiteral("!r:mock.local");
        const QVariantList candidates{
            otherDeviceCandidate(QStringLiteral("@me:mock.local"),
                                 QStringLiteral("PHONE")),
        };
        rtc.ownOtherDevices = candidates;

        QQmlEngine engine;
        QQmlEngine::setObjectOwnership(&rtc, QQmlEngine::CppOwnership);
        QQmlComponent component(&engine);
        component.setData(fakeCallBarQml().toUtf8(), QUrl());
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> holder(component.create());
        QVERIFY(holder);
        auto *app = holder->findChild<QObject *>(QStringLiteral("fakeApp"));
        auto *bar = holder->findChild<QQuickItem *>(QStringLiteral("fixtureBar"));
        QVERIFY(app && bar);
        QVERIFY(app->setProperty("rtc", QVariant::fromValue(
                                     static_cast<QObject *>(&rtc))));
        QTRY_VERIFY(bar->property("otherOwnDeviceInCall").toBool());

        rtc.ownOtherDevices.clear();
        QVERIFY(app->setProperty("currentRoomId",
                                 QStringLiteral("!other:mock.local")));
        QTRY_VERIFY(!bar->property("otherOwnDeviceInCall").toBool());

        rtc.ownOtherDevices = candidates;
        QVERIFY(app->setProperty("currentRoomId", room));
        QTRY_VERIFY(bar->property("otherOwnDeviceInCall").toBool());

        rtc.ownOtherDevices.clear();
        Q_EMIT rtc.availabilityChanged();
        QTRY_VERIFY(!bar->property("otherOwnDeviceInCall").toBool());

        rtc.ownOtherDevices = candidates;
        Q_EMIT rtc.sessionChanged(room);
        QTRY_VERIFY(bar->property("otherOwnDeviceInCall").toBool());
    }

    void theCompactOtherDeviceNoticeFitsTheCollapsedCallStage_data()
    {
        QTest::addColumn<bool>("rtl");
        QTest::newRow("ltr") << false;
        QTest::newRow("rtl") << true;
    }

    void theCompactOtherDeviceNoticeFitsTheCollapsedCallStage()
    {
        QFETCH(bool, rtl);
        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData(fakeCallBarQml().toUtf8(), QUrl());
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> holder(component.create());
        auto *outer = qobject_cast<QQuickItem *>(holder.get());
        QVERIFY(outer);
        auto *bar = outer->findChild<QQuickItem *>(
            QStringLiteral("fixtureBar"));
        auto *rtc = outer->findChild<QObject *>(QStringLiteral("fakeRtc"));
        auto *groupCall = outer->findChild<QObject *>(
            QStringLiteral("fakeGroupCall"));
        auto *calls = outer->findChild<QObject *>(QStringLiteral("fakeCalls"));
        QVERIFY(bar && rtc && groupCall && calls);
        QVERIFY(bar->setProperty("compact", true));
        QVERIFY(outer->setProperty("rtl", rtl));
        outer->setWidth(480);
        outer->setHeight(64);
        bar->setY(8);

        QQmlExpression scale(qmlContext(outer), outer,
                             QStringLiteral("AppTheme.textScale = 1.8"));
        QCOMPARE(scale.evaluate().toDouble(), 1.8);
        QVERIFY2(!scale.hasError(), qPrintable(scale.error().toString()));

        QQuickWindow window;
        window.resize(480, 220);
        outer->setParentItem(window.contentItem());
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        settle(8);

        const qreal normalHeight = bar->implicitHeight();
        QVERIFY(normalHeight > 0 && normalHeight <= 48);

        rtc->setProperty("candidates", QVariantList{
            otherDeviceCandidate(QStringLiteral("@me:mock.local"),
                                 QStringLiteral("PHONE")),
        });
        QVERIFY(QMetaObject::invokeMethod(rtc, "announceSessionChange"));
        settle(8);
        QVERIFY(bar->property("otherOwnDeviceInCall").toBool());
        QCOMPARE(bar->implicitHeight(), normalHeight);
        QCOMPARE(bar->property("ownDeviceNoticeHeight").toInt(), 0);

        auto *notice = bar->findChild<QQuickItem *>(
            QStringLiteral("callBarOtherDeviceNotice"));
        auto *badge = bar->findChild<QQuickItem *>(
            QStringLiteral("callBarCompactOtherDeviceNotice"));
        auto *mic = bar->findChild<QQuickItem *>(
            QStringLiteral("callBarMicButton"));
        auto *hangUp = bar->findChild<QQuickItem *>(
            QStringLiteral("callBarHangUpButton"));
        QVERIFY(notice && badge && mic && hangUp);
        QVERIFY(!notice->isVisible());
        for (auto *item : {badge, mic, hangUp}) {
            QVERIFY(item->isVisible());
            const QPointF top = item->mapToItem(outer, QPointF());
            QVERIFY(top.x() >= -0.5
                    && top.x() + item->width() <= outer->width() + 0.5);
            QVERIFY(top.y() >= 7.5
                    && top.y() + item->height() <= outer->height() - 7.5);
        }
        QVERIFY(badge->property("activeFocusOnTab").toBool());
        QQmlExpression tip(qmlContext(badge), badge,
                           QStringLiteral("ToolTip.text"));
        QCOMPARE(tip.evaluate().toString(),
                 QStringLiteral("You're in this call on another device\n"
                                "Mute and leave here only affect this device"));
        QVERIFY(!tip.hasError());
        QQmlExpression name(qmlContext(badge), badge,
                            QStringLiteral("Accessible.name"));
        QQmlExpression description(qmlContext(badge), badge,
                                   QStringLiteral("Accessible.description"));
        QCOMPARE(name.evaluate().toString(),
                 QStringLiteral("You're in this call on another device"));
        QCOMPARE(description.evaluate().toString(),
                 QStringLiteral("Mute and leave here only affect this device"));
        QVERIFY(!name.hasError() && !description.hasError());
        badge->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(badge->hasActiveFocus());
        QQmlExpression tipVisible(qmlContext(badge), badge,
                                  QStringLiteral("ToolTip.visible"));
        QTRY_VERIFY(tipVisible.evaluate().toBool());
        mic->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(mic->hasActiveFocus());

        QCOMPARE(mic->property("tooltip").toString(), QStringLiteral("Mute here"));
        QCOMPARE(hangUp->property("tooltip").toString(), QStringLiteral("Leave here"));
        clickCentre(&window, mic);
        QCOMPARE(groupCall->property("micToggles").toInt(), 1);
        QCOMPARE(mic->property("tooltip").toString(), QStringLiteral("Unmute here"));
        QCOMPARE(groupCall->property("leaves").toInt(), 0);
        clickCentre(&window, hangUp);
        QCOMPARE(groupCall->property("leaves").toInt(), 1);
        QCOMPARE(calls->property("micToggles").toInt(), 0);
        QCOMPARE(calls->property("hangups").toInt(), 0);

        rtc->setProperty("candidates", QVariantList{});
        QVERIFY(QMetaObject::invokeMethod(rtc, "announceSessionChange"));
        settle(8);
        QVERIFY(!badge->isVisible());
        QVERIFY(!badge->property("activeFocusOnTab").toBool());
        QCOMPARE(bar->implicitHeight(), normalHeight);
        QCOMPARE(mic->property("tooltip").toString(), QStringLiteral("Unmute microphone"));
        QCOMPARE(hangUp->property("tooltip").toString(), QStringLiteral("Leave call"));

        window.resize(900, 220);
        outer->setWidth(900);
        outer->setHeight(220);
        QVERIFY(bar->setProperty("compact", false));
        rtc->setProperty("candidates", QVariantList{
            otherDeviceCandidate(QStringLiteral("@me:mock.local"),
                                 QStringLiteral("PHONE")),
        });
        QVERIFY(QMetaObject::invokeMethod(rtc, "announceSessionChange"));
        QTRY_VERIFY(notice->isVisible());
        QVERIFY(!badge->isVisible());
        QVERIFY(bar->property("ownDeviceNoticeHeight").toInt() > 0);
    }

    void otherPeopleInTheCallDoNotRaiseTheOtherDeviceNotice()
    {
        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData(fakeCallBarQml().toUtf8(), QUrl());
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> holder(component.create());
        auto *outer = qobject_cast<QQuickItem *>(holder.get());
        QVERIFY(outer);
        auto *groupCall = outer->findChild<QObject *>(
            QStringLiteral("fakeGroupCall"));
        QVERIFY(groupCall);
        groupCall->setProperty("participantCount", 3);
        auto *bar = outer->findChild<QQuickItem *>(
            QStringLiteral("fixtureBar"));
        QVERIFY(bar);
        auto *notice = bar->findChild<QQuickItem *>(
            QStringLiteral("callBarOtherDeviceNotice"));
        QVERIFY(notice);
        QVERIFY2(!notice->property("visible").toBool(),
                 "other participants in the call were mistaken for this "
                 "account's other device");
    }

    void theHeaderPlacementFoldsInsteadOfOverflowingANarrowPane()
    {
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(),
                            &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));

        QQmlEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import MatrixClient
Item {
    id: outer
    width: 1000
    height: 80
    property alias bar: hb
    CallHeaderBar {
        id: hb
        objectName: "fixtureHeader"
        previewMode: true
        width: outer.width
    }
}
)"),
                          QUrl());
        QVERIFY2(component.isReady(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> holder(component.create());
        auto *outer = qobject_cast<QQuickItem *>(holder.get());
        QVERIFY(outer != nullptr);
        QQuickWindow window;
        window.resize(1000, 200);
        outer->setParentItem(window.contentItem());
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        settle(6);

        auto *bar = outer->findChild<QQuickItem *>(
            QStringLiteral("fixtureHeader"));
        QVERIFY(bar != nullptr);
        QVERIFY(bar->isVisible());
        const auto fits = [&](int width) -> QString {
            outer->setWidth(width);
            QTest::qWait(80);
            settle(6);
            auto *row = bar->findChild<QQuickItem *>(
                QStringLiteral("callHeaderBarRow"));
            if (!row)
                return QStringLiteral("row missing");
            const qreal left = row->mapToItem(outer, QPointF(0, 0)).x();
            const qreal right =
                row->mapToItem(outer, QPointF(row->width(), 0)).x();
            if (left < -0.5 || right > width + 0.5)
                return QStringLiteral("at %1 px the control row spans %2..%3 "
                                      "(narrow=%4 need=%5)")
                    .arg(width).arg(left).arg(right)
                    .arg(bar->property("narrow").toBool())
                    .arg(bar->property("fullNeed").toDouble());
            return QString();
        };
        QCOMPARE(fits(1000), QString());
        QVERIFY(!bar->property("narrow").toBool());
        const QString narrowResult = fits(420);
        QVERIFY2(narrowResult.isEmpty(), qPrintable(narrowResult));
        QVERIFY(bar->property("narrow").toBool());
        QCOMPARE(fits(1000), QString());
        QVERIFY(!bar->property("narrow").toBool());
    }

    // Real instantiation of the speaker strip, fed a ListModel because the
    // mock backend's participant model cannot be populated. A ListModel
    // supplies roles by name exactly as the real model does.
    void speakerBubblesInstantiateAndSizeThemselves()
    {
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(),
                            &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));

        QQmlEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this,
                [&warnings](const QList<QQmlError> &errors) {
                    for (const auto &e : errors)
                        warnings << e.toString();
                });

        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import MatrixClient
Item {
    id: outer
    width: 320
    height: 80
    property alias bubbles: strip
    ListModel {
        id: people
        ListElement {
            identity: "PA_one"; userId: "@alice:mock.local"
            displayName: "Alice"; avatarMxc: ""; local: true
            speaking: true; micKnown: false; micMuted: false
            screenSharing: false
        }
        ListElement {
            identity: "PA_two"; userId: "@bob:mock.local"
            displayName: "Bob"; avatarMxc: ""; local: false
            speaking: false; micKnown: true; micMuted: true
            screenSharing: true
        }
    }
    CallSpeakerBubbles {
        id: strip
        objectName: "fixtureBubbles"
        width: outer.width
        model: people
    }
}
)"), QUrl(QStringLiteral("qrc:/callbubblestest.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        auto *outer = qobject_cast<QQuickItem *>(owner.get());
        QVERIFY2(outer != nullptr, "CallSpeakerBubbles must instantiate");
        QCoreApplication::processEvents();
        outer->polish();
        QCoreApplication::processEvents();

        auto *bubbles = qobject_cast<QQuickItem *>(
            outer->property("bubbles").value<QObject *>());
        QVERIFY(bubbles != nullptr);
        QVERIFY2(bubbles->property("height").toDouble() > 0.0,
                 "the bubble row has no height with people in the call");
        auto *strip =
            outer->findChild<QQuickItem *>(QStringLiteral("callSpeakerBubbles"));
        QVERIFY(strip != nullptr);
        QCOMPARE(strip->property("count").toInt(), 2);

        bubbles->setProperty("model", QVariant::fromValue<QObject *>(nullptr));
        QCoreApplication::processEvents();
        QCOMPARE(bubbles->property("height").toDouble(), 0.0);
        QCOMPARE(bubbles->property("visible").toBool(), false);

        for (const QString &warning : warnings) {
            QVERIFY2(!warning.contains(QStringLiteral("Unable to assign"))
                         && !warning.contains(QStringLiteral("is not available")),
                     qPrintable(warning));
        }
    }

    void theBubbleStripAsksForTheWidthItDraws()
    {
        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData(QByteArray(R"(
import QtQuick
import QtQuick.Controls
import MatrixClient
Item {
    width: 900
    height: 80
    property alias bubbles: strip
    ListModel {
        id: people
        ListElement {
            identity: "PA_one"; userId: "@alice:mock.local"
            displayName: "Alice"; avatarMxc: ""; local: true
            speaking: true; micKnown: false; micMuted: false
            screenSharing: false
        }
        ListElement {
            identity: "PA_two"; userId: "@bob:mock.local"
            displayName: "Bob"; avatarMxc: ""; local: false
            speaking: false; micKnown: true; micMuted: true
            screenSharing: true
        }
    }
    CallSpeakerBubbles {
        id: strip
        objectName: "fixtureBubbles"
        model: people
    }
}
)"), QUrl(QStringLiteral("qrc:/callbubblewidth.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        auto *outer = qobject_cast<QQuickItem *>(owner.get());
        QVERIFY(outer != nullptr);
        QCoreApplication::processEvents();
        outer->polish();
        QCoreApplication::processEvents();

        auto *bubbles = qobject_cast<QQuickItem *>(
            outer->property("bubbles").value<QObject *>());
        QVERIFY(bubbles != nullptr);
        const double want = bubbles->property("implicitWidth").toDouble();
        QVERIFY2(want > 0.0, "the strip reports no implicit width at all");

        auto *strip =
            outer->findChild<QQuickItem *>(QStringLiteral("callSpeakerBubbles"));
        QVERIFY(strip != nullptr);
        QCOMPARE(strip->property("count").toInt(), 2);

        const double drawn = strip->property("contentWidth").toDouble();
        QVERIFY2(drawn > 0.0, "the ListView reports no content width — the "
                              "delegates never built, so this case would "
                              "pass on anything");
        QVERIFY2(want >= drawn,
                 qPrintable(QStringLiteral(
                                "the strip asks for %1 px and draws %2 px, so "
                                "its own clip cuts %3 px off the last avatar")
                                .arg(want).arg(drawn).arg(drawn - want)));
    }

    void everyCallControllerMemberQmlUsesActuallyExists()
    {
        auto members = [&](const QString &header) {
            const QString src = read(QStringLiteral(QML_DIR "/../src/calls/")
                                     + header);
            QSet<QString> out;
            QRegularExpression prop(
                QStringLiteral("Q_PROPERTY\\s*\\([^)]*?([A-Za-z_][A-Za-z0-9_]*)"
                               "\\s+(?:READ|MEMBER)"));
            auto pi = prop.globalMatch(src);
            while (pi.hasNext())
                out.insert(pi.next().captured(1));
            QRegularExpression inv(
                QStringLiteral("Q_INVOKABLE[^;{]*?([A-Za-z_][A-Za-z0-9_]*)"
                               "\\s*\\("));
            auto ii = inv.globalMatch(src);
            while (ii.hasNext())
                out.insert(ii.next().captured(1));
            QRegularExpression sig(
                QStringLiteral("(?m)^\\s*(?:void|bool|int|QString)\\s+"
                               "([A-Za-z_][A-Za-z0-9_]*)\\s*\\("));
            auto si = sig.globalMatch(src);
            while (si.hasNext())
                out.insert(si.next().captured(1));
            return out;
        };

        const QSet<QString> calls = members(QStringLiteral("CallController.h"));
        const QSet<QString> group =
            members(QStringLiteral("SfuCallController.h"));
        QVERIFY2(calls.size() > 10 && group.size() > 10,
                 qPrintable(QStringLiteral("parsed only %1/%2 members out of "
                                           "the two headers — the scan is "
                                           "broken, not the code")
                                .arg(calls.size()).arg(group.size())));

        QDir dir(QStringLiteral(QML_DIR));
        const auto files =
            dir.entryList({ QStringLiteral("*.qml") }, QDir::Files);
        QVERIFY(!files.isEmpty());
        QRegularExpression use(
            QStringLiteral("app\\.(calls|groupCall)\\."
                           "([A-Za-z_][A-Za-z0-9_]*)"));
        QStringList missing;
        int seen = 0;
        for (const QString &name : files) {
            const QString body = code(read(dir.filePath(name)));
            auto it = use.globalMatch(body);
            while (it.hasNext()) {
                const auto m = it.next();
                ++seen;
                const bool isGroup = m.captured(1) == QLatin1String("groupCall");
                const QSet<QString> &have = isGroup ? group : calls;
                if (!have.contains(m.captured(2))) {
                    const QString entry =
                        QStringLiteral("%1: app.%2.%3")
                            .arg(name, m.captured(1), m.captured(2));
                    if (!missing.contains(entry))
                        missing.append(entry);
                }
            }
        }
        QVERIFY2(seen > 30,
                 qPrintable(QStringLiteral("only %1 controller uses found in "
                                           "qml/ — the sweep is matching the "
                                           "wrong thing")
                                .arg(seen)));
        QVERIFY2(missing.isEmpty(),
                 qPrintable(QStringLiteral(
                                "these QML lines name something the "
                                "controller does not have, and will throw the "
                                "moment they run: %1")
                                .arg(missing.join(QStringLiteral("; ")))));
    }

    void theSharePickerLoadsAndKnowsAWindowRowFromAScreen()
    {
        AppController controller(AppController::MockBackend);
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this,
                [&warnings](const QList<QQmlError> &errors) {
                    for (const auto &e : errors)
                        warnings << e.toString();
                });

        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 700
    height: 500
    property alias picker: pick
    ScreenSharePicker { id: pick; objectName: "sharePicker" }
}
)"), QUrl(QStringLiteral("qrc:/sharepickertest.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        QVERIFY2(owner != nullptr, "ScreenSharePicker must instantiate");
        QCoreApplication::processEvents();

        auto *picker = owner->property("picker").value<QObject *>();
        QVERIFY(picker != nullptr);

        QCOMPARE(picker->property("screenCount").toInt(), 0);
        QCOMPARE(picker->property("windowCount").toInt(), 0);

        auto classify = [picker](const QVariantMap &row) {
            QVariant out;
            const bool called = QMetaObject::invokeMethod(
                picker, "isWindowRow", Q_RETURN_ARG(QVariant, out),
                Q_ARG(QVariant, QVariant::fromValue(row)));
            return called && out.toBool();
        };
        QVERIFY2(classify({{QStringLiteral("windowHandle"), quint64(4660)}}),
                 "a row with a window handle is not treated as a window");
        QVERIFY2(!classify({{QStringLiteral("windowHandle"), quint64(0)},
                            {QStringLiteral("index"), 0}}),
                 "a display row is being treated as a window");
        QVERIFY2(!classify({{QStringLiteral("index"), 1}}),
                 "a row with no handle at all is being treated as a window");

        auto label = [picker](const char *fn, const QVariantMap &row) {
            QVariant out;
            const bool called = QMetaObject::invokeMethod(
                picker, fn, Q_RETURN_ARG(QVariant, out),
                Q_ARG(QVariant, QVariant::fromValue(row)));
            return called ? out.toString() : QString();
        };

        const QVariantMap brave{
            { QStringLiteral("index"), -1 },
            { QStringLiteral("windowHandle"), quint64(4660) },
            { QStringLiteral("name"), QStringLiteral("Anthropic Console") },
            { QStringLiteral("application"), QStringLiteral("Brave Browser") },
            { QStringLiteral("geometry"), QStringLiteral("3840 x 2160") },
        };
        QCOMPARE(label("primaryLabel", brave), QStringLiteral("Brave Browser"));
        QCOMPARE(label("secondaryLabel", brave),
                 QStringLiteral("Anthropic Console"));

        const QVariantMap explorer{
            { QStringLiteral("index"), -1 },
            { QStringLiteral("windowHandle"), quint64(4661) },
            { QStringLiteral("name"), QStringLiteral("Windows Explorer") },
            { QStringLiteral("application"),
              QStringLiteral("Windows Explorer") },
            { QStringLiteral("geometry"), QStringLiteral("1600 x 900") },
        };
        QCOMPARE(label("primaryLabel", explorer),
                 QStringLiteral("Windows Explorer"));
        QCOMPARE(label("secondaryLabel", explorer), QString());

        const QVariantMap unknownApp{
            { QStringLiteral("index"), -1 },
            { QStringLiteral("windowHandle"), quint64(4662) },
            { QStringLiteral("name"), QStringLiteral("Untitled - Notepad") },
            { QStringLiteral("application"), QString() },
            { QStringLiteral("geometry"), QStringLiteral("800 x 600") },
        };
        QCOMPARE(label("primaryLabel", unknownApp),
                 QStringLiteral("Untitled - Notepad"));

        const QVariantMap screen{
            { QStringLiteral("index"), 0 },
            { QStringLiteral("name"), QStringLiteral("\\\\.\\DISPLAY1") },
            { QStringLiteral("application"), QString() },
            { QStringLiteral("geometry"), QStringLiteral("3840 x 2160") },
            { QStringLiteral("primary"), true },
            { QStringLiteral("current"), true },
        };
        QCOMPARE(label("primaryLabel", screen),
                 QStringLiteral("\\\\.\\DISPLAY1"));
        QCOMPARE(label("secondaryLabel", screen), QStringLiteral("This screen"));

        for (const QVariantMap &row : { brave, screen }) {
            const QString geometry =
                row.value(QStringLiteral("geometry")).toString();
            QVERIFY(!geometry.isEmpty());
            QVERIFY2(!label("primaryLabel", row).contains(geometry),
                     "the tile's own label is carrying the geometry again");
            QVERIFY2(!label("secondaryLabel", row).contains(geometry),
                     "the tile's second line is carrying the geometry again");
            QVERIFY2(label("accessibleLabel", row).contains(geometry),
                     "the accessible name dropped the geometry with it");
        }

        for (const QString &warning : warnings) {
            QVERIFY2(!warning.contains(QStringLiteral("Unable to assign"))
                         && !warning.contains(QStringLiteral("is not available"))
                         && !warning.contains(QStringLiteral("Binding loop")),
                     qPrintable(warning));
        }
    }

    void pressingATileSelectsItIncludingOnTheApplicationsTab()
    {
        AppController controller(AppController::MockBackend);
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);

        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 1100
    height: 760
    visible: true
    property alias picker: pick
    ScreenSharePicker { id: pick; objectName: "sharePicker" }
}
)"), QUrl(QStringLiteral("qrc:/sharepickerclicktest.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        auto *window = qobject_cast<QQuickWindow *>(owner.get());
        QVERIFY(window != nullptr);
        auto *picker = owner->property("picker").value<QObject *>();
        QVERIFY(picker != nullptr);

        const QVariantList rows = pickerRows({
            { QStringLiteral("Screen A"), QString(), 0 },
            { QStringLiteral("Screen B"), QString(), 0 },
            { QStringLiteral("Window A"), QStringLiteral("Brave Browser"),
              4660 },
            { QStringLiteral("Window B"), QStringLiteral("Brave Browser"),
              4661 },
        });
        picker->setProperty("sources", rows);
        QMetaObject::invokeMethod(picker, "open");
        QTRY_VERIFY(picker->property("visible").toBool());
        QCoreApplication::processEvents();

        QCOMPARE(picker->property("screenCount").toInt(), 2);
        QCOMPARE(picker->property("windowCount").toInt(), 2);

        auto *grid = picker->findChild<QQuickItem *>(
            QStringLiteral("sourceGrid"));
        QVERIFY2(grid != nullptr, "the picker's grid has no objectName to find");

        QTRY_COMPARE(grid->property("count").toInt(), 2);
        QCOMPARE(picker->property("tab").toString(), QStringLiteral("screens"));

        clickItem(window, grid, 0);
        QCOMPARE(picker->property("selected").toInt(), 0);
        clickItem(window, grid, 1);
        QCOMPARE(picker->property("selected").toInt(), 1);

        auto *applicationsTab = findVisualChild(
            picker, QStringLiteral("shareTabs_applications"));
        QVERIFY2(applicationsTab != nullptr,
                 "the Applications tab has no objectName to find");
        clickCentre(window, applicationsTab);
        QTRY_COMPARE(picker->property("tab").toString(),
                     QStringLiteral("applications"));
        QTRY_COMPARE(grid->property("count").toInt(), 2);

        QCOMPARE(picker->property("selected").toInt(), 2);

        clickItem(window, grid, 1);
        QCOMPARE(picker->property("selected").toInt(), 3);
    }

    void thePreviewImageIsNeverRequestedOffWindows()
    {
        AppController controller(AppController::MockBackend);
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);

        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 1100
    height: 760
    visible: true
    property alias picker: pick
    ScreenSharePicker { id: pick; objectName: "sharePicker" }
}
)"), QUrl(QStringLiteral("qrc:/sharepickerpreviewtest.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        auto *window = qobject_cast<QQuickWindow *>(owner.get());
        QVERIFY(window != nullptr);
        auto *picker = owner->property("picker").value<QObject *>();
        QVERIFY(picker != nullptr);

        const QVariantList screenRows = pickerRows({
            { QStringLiteral("Screen A"), QString(), 0 },
        });
        picker->setProperty("sources", screenRows);
        QMetaObject::invokeMethod(picker, "open");
        QTRY_VERIFY(picker->property("visible").toBool());
        QCoreApplication::processEvents();

        auto *screenPreview = findVisualChild(
            picker, QStringLiteral("sharePickerPreview_s0"));
        QVERIFY2(screenPreview != nullptr,
                 "the screen tile's preview Image has no matching objectName");
        QVERIFY2(screenPreview->property("source").toUrl().isEmpty(),
                 "a screen tile still asks image://lightning-sharesource off "
                 "Windows");

        QMetaObject::invokeMethod(picker, "close");

        const QVariantList windowRows = pickerRows({
            { QStringLiteral("Window A"), QStringLiteral("Brave Browser"),
              4660 },
        });
        picker->setProperty("sources", windowRows);
        picker->setProperty("tab", QStringLiteral("applications"));
        QMetaObject::invokeMethod(picker, "open");
        QTRY_VERIFY(picker->property("visible").toBool());
        QCoreApplication::processEvents();

        auto *windowPreview = findVisualChild(
            picker, QStringLiteral("sharePickerPreview_w4660"));
        QVERIFY2(windowPreview != nullptr,
                 "the window tile's preview Image has no matching objectName");
        QVERIFY2(windowPreview->property("source").toUrl().isEmpty(),
                 "a window tile still asks image://lightning-sharesource off "
                 "Windows");
    }

    void anX11WindowFindsItsAudioByProcessId()
    {
        AppController controller(AppController::MockBackend);
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import MatrixClient

Item { property alias picker: pick
    ScreenSharePicker { id: pick } }
)"), QUrl(QStringLiteral("qrc:/sharepickeraudiokey.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        auto *picker = owner->property("picker").value<QObject *>();
        QVERIFY(picker != nullptr);

        const QVariantList apps{
            QVariantMap{ { QStringLiteral("key"), QStringLiteral("spotify") },
                         { QStringLiteral("pids"), QVariantList{ qint64(10) } } },
            QVariantMap{ { QStringLiteral("key"), QStringLiteral("game") },
                         { QStringLiteral("pids"),
                           QVariantList{ qint64(41), qint64(4242) } } },
        };
        const auto keyFor = [picker, &apps](const QVariantMap &row) {
            QVariant out;
            QMetaObject::invokeMethod(picker, "windowAudioKey",
                                      Q_RETURN_ARG(QVariant, out),
                                      Q_ARG(QVariant, row),
                                      Q_ARG(QVariant, apps));
            return out.toString();
        };
        QVariantMap window{ { QStringLiteral("windowHandle"), 0x3a00007 },
                            { QStringLiteral("audioAppKey"), QString() },
                            { QStringLiteral("audioPid"), qint64(4242) } };
        QCOMPARE(keyFor(window), QStringLiteral("game"));
        window.insert(QStringLiteral("audioPid"), qint64(5));
        QCOMPARE(keyFor(window), QString());
        window.insert(QStringLiteral("audioPid"), qint64(0));
        QCOMPARE(keyFor(window), QString());
        window.insert(QStringLiteral("audioAppKey"), QStringLiteral("game.exe"));
        QCOMPARE(keyFor(window), QStringLiteral("game.exe"));
        const QVariantList twoFlatpaks{
            QVariantMap{ { QStringLiteral("key"), QStringLiteral("spotify") },
                         { QStringLiteral("pids"), QVariantList{ qint64(2) } } },
            QVariantMap{ { QStringLiteral("key"), QStringLiteral("firefox") },
                         { QStringLiteral("pids"), QVariantList{ qint64(2) } } },
        };
        QVariant ambiguous;
        window.insert(QStringLiteral("audioAppKey"), QString());
        window.insert(QStringLiteral("audioPid"), qint64(2));
        QMetaObject::invokeMethod(picker, "windowAudioKey",
                                  Q_RETURN_ARG(QVariant, ambiguous),
                                  Q_ARG(QVariant, window),
                                  Q_ARG(QVariant, twoFlatpaks));
        QVERIFY2(ambiguous.toString().isEmpty(),
                 "a pid two applications share picked one of them");
        const QVariantMap screen{ { QStringLiteral("index"), 0 },
                                  { QStringLiteral("audioPid"), qint64(10) } };
        QCOMPARE(keyFor(screen), QString());
    }

    void theFilteredGridMapsBackToTheUnfilteredSourceIndex()
    {
        AppController controller(AppController::MockBackend);
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);

        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 1100
    height: 760
    visible: true
    property alias picker: pick
    ScreenSharePicker { id: pick; objectName: "sharePicker" }
}
)"), QUrl(QStringLiteral("qrc:/sharepickermaptest.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        auto *window = qobject_cast<QQuickWindow *>(owner.get());
        QVERIFY(window != nullptr);
        auto *picker = owner->property("picker").value<QObject *>();
        QVERIFY(picker != nullptr);

        const QVariantList rows = pickerRows({
            { QStringLiteral("Screen A"), QString(), 0 },
            { QStringLiteral("Window A"), QStringLiteral("Brave Browser"),
              4660 },
            { QStringLiteral("Screen B"), QString(), 0 },
            { QStringLiteral("Window B"), QStringLiteral("Brave Browser"),
              4661 },
            { QStringLiteral("Window C"), QStringLiteral("Slack"), 4662 },
        });
        picker->setProperty("sources", rows);
        QMetaObject::invokeMethod(picker, "open");
        QTRY_VERIFY(picker->property("visible").toBool());
        QCoreApplication::processEvents();

        auto *grid = picker->findChild<QQuickItem *>(
            QStringLiteral("sourceGrid"));
        QVERIFY(grid != nullptr);

        auto chosenName = [picker, &rows]() {
            const int at = picker->property("selected").toInt();
            if (at < 0 || at >= rows.size())
                return QStringLiteral("<out of range>");
            return rows.at(at).toMap().value(QStringLiteral("name")).toString();
        };

        QTRY_COMPARE(grid->property("count").toInt(), 2);
        clickItem(window, grid, 1);
        QCOMPARE(chosenName(), QStringLiteral("Screen B"));
        QCOMPARE(picker->property("selected").toInt(), 2);

        auto *applicationsTab = findVisualChild(
            picker, QStringLiteral("shareTabs_applications"));
        QVERIFY(applicationsTab != nullptr);
        clickCentre(window, applicationsTab);
        QTRY_COMPARE(grid->property("count").toInt(), 3);

        clickItem(window, grid, 1);
        QCOMPARE(chosenName(), QStringLiteral("Window B"));
        QCOMPARE(picker->property("selected").toInt(), 3);

        clickItem(window, grid, 2);
        QCOMPARE(chosenName(), QStringLiteral("Window C"));
        QCOMPARE(picker->property("selected").toInt(), 4);

        QTRY_VERIFY2(grid->hasActiveFocus(),
                     "the grid never took focus, so the picker cannot be "
                     "driven from the keyboard");
        QTest::keyClick(window, Qt::Key_Left);
        QCoreApplication::processEvents();
        QCOMPARE(chosenName(), QStringLiteral("Window B"));
        QCOMPARE(picker->property("selected").toInt(), 3);

        QTest::keyClick(window, Qt::Key_Home);
        QCoreApplication::processEvents();
        QCOMPARE(chosenName(), QStringLiteral("Window A"));
        QCOMPARE(picker->property("selected").toInt(), 1);

        const QString qml = normalized(
            code(read(QStringLiteral(QML_DIR "/ScreenSharePicker.qml"))));
        QVERIFY2(!qml.isEmpty(), "ScreenSharePicker.qml did not read");
        QVERIFY2(qml.contains(QStringLiteral("var chosen = root.selected;")),
                 "the confirm no longer sends the selected SOURCE index");
        QVERIFY2(qml.contains(
                     QStringLiteral("chooseScreenShareSource(chosen)")),
                 "the confirm no longer hands the controller the chosen index");
    }

    void noScreenShareRefusalForgetsThatAWindowCarriesNoNodeId()
    {
        struct Site { const char *file; const char *guard; };
        const Site sites[] = {
            { SRC_DIR "/calls/SfuCallController.cpp",
              "if (pipewireNodeId < 0 && windowHandle == 0 "
              "&& !captureRect.isValid())" },
            { SRC_DIR "/calls/SfuMediaEngine.cpp",
              "if (nodeId < 0 && windowHandle == 0 "
              "&& !captureRect.isValid()) {" },
        };
        for (const Site &site : sites) {
            const QString src = read(QString::fromUtf8(site.file));
            QVERIFY2(!src.isEmpty(), site.file);
            QVERIFY2(src.contains(QLatin1String(site.guard)),
                     qPrintable(QStringLiteral(
                         "%1 refuses a share on the node id without asking "
                         "whether a window was chosen").arg(
                         QString::fromUtf8(site.file))));
            QVERIFY2(!src.contains(QLatin1String("if (pipewireNodeId < 0)\n")),
                     "a bare node-id refusal survives alongside the fixed one");
        }
    }

    void theInRoomStageStandsDownForPictureInPicture()
    {
        const QString src = read(QStringLiteral(QML_DIR "/TimelinePane.qml"));
        QVERIFY2(!src.isEmpty(), "TimelinePane.qml is gone");
        const int at = src.indexOf(
            QStringLiteral("readonly property bool callStageOwnsColumn:"));
        QVERIFY2(at > 0, "callStageOwnsColumn is gone — re-anchor this test "
                         "rather than deleting it");
        const int end = src.indexOf(QStringLiteral("\n\n"), at);
        const QString expr = src.mid(at, (end < 0 ? src.size() : end) - at);
        QVERIFY2(expr.contains(QStringLiteral("pictureInPicture")),
                 "the in-room call stage is built without consulting "
                 "picture-in-picture: popping the call out while looking at "
                 "the room gives two surfaces for one track, and the sink "
                 "goes to whichever attached last");

        const int hostAt = src.indexOf(
            QStringLiteral("objectName: \"timelineCallStageHost\""));
        QVERIFY2(hostAt > 0, "the call stage host is gone");
        const QString host = src.mid(hostAt, 1200);
        QVERIFY2(host.contains(QStringLiteral("active: root.callStageOwnsColumn")),
                 "the stage host no longer keys on callStageOwnsColumn, so "
                 "the clause above guards nothing");
    }

    void theCallStageHostIncubatesAsynchronously()
    {
        const QString src = read(QStringLiteral(QML_DIR "/TimelinePane.qml"));
        QVERIFY2(!src.isEmpty(), "TimelinePane.qml is gone");
        const int hostAt = src.indexOf(
            QStringLiteral("objectName: \"timelineCallStageHost\""));
        QVERIFY2(hostAt > 0, "the call stage host is gone");
        const int sourceAt = src.indexOf(QStringLiteral("sourceComponent:"),
                                         hostAt);
        QVERIFY2(sourceAt > hostAt, "the call stage host loads nothing");
        const QString host = src.mid(hostAt, sourceAt - hostAt);
        QVERIFY2(host.contains(QStringLiteral("active: root.callStageOwnsColumn")),
                 "the sliced host no longer keys on callStageOwnsColumn, so "
                 "the clause below guards nothing");
        QVERIFY2(host.contains(QStringLiteral("asynchronous: true")),
                 "the call stage host instantiates synchronously: navigating "
                 "to the call room rebuilds every tile in the input turn");
    }

    void deviceSurfacesDeferReenumerationPastTheirOpeningFrame()
    {
        const QString menu = read(QStringLiteral(QML_DIR "/CallDeviceMenu.qml"));
        QVERIFY2(!menu.isEmpty(), "CallDeviceMenu.qml is gone");
        QVERIFY2(menu.contains(QStringLiteral(
                     "Qt.callLater(function() { "
                     "app.callDevices.refreshDevices() })")),
                 "the device menu re-enumerates devices synchronously on "
                 "open, before its first frame");
        const QString settings =
            read(QStringLiteral(QML_DIR "/CallDeviceSettings.qml"));
        QVERIFY2(!settings.isEmpty(), "CallDeviceSettings.qml is gone");
        QVERIFY2(settings.contains(QStringLiteral(
                     "Qt.callLater(function() { "
                     "app.callDevices.refreshDevices(); })")),
                 "call device settings re-enumerate devices synchronously "
                 "when activated");
    }

    void theFloatingWindowFlagDiesWithTheCall()
    {
        const QString src = read(QStringLiteral(QML_DIR "/CallPipWindow.qml"));
        QVERIFY2(!src.isEmpty(), "CallPipWindow.qml is gone");
        const int at = src.indexOf(QStringLiteral("onCallLiveChanged"));
        QVERIFY2(at > 0,
                 "nothing clears pictureInPicture when the call ends, so the "
                 "next call on the legacy lane reopens the floating window "
                 "by itself");
        const QString handler = src.mid(at, 400);
        QVERIFY2(handler.contains(QStringLiteral("setPictureInPicture(false)")),
                 "the call-ended handler does not actually drop the flag");
    }

    void expandedLegacyCallShowsBothParticipants()
    {
        QQmlEngine engine;
        QQmlComponent holderComponent(&engine);
        holderComponent.setData(QByteArrayLiteral(R"(
import QtQuick
import MatrixClient

Item {
    QtObject {
        id: fakeStageState
        property bool pictureInPicture: true
        property string spotlightShareId: ""
        property string pinnedIdentity: ""
        function setPictureInPicture(value) { pictureInPicture = value }
    }
    QtObject {
        id: fakeGroupCall
        property bool active: false
        property var stageState: fakeStageState
        property var participantModel: null
        property var shareModel: null
        property int participantsRevision: 0
        property bool microphoneMuted: false
        property bool deafened: false
        property bool cameraOn: false
        function toggleMicrophoneMuted() {}
        function toggleDeafened() {}
        function leave() {}
    }
    QtObject {
        id: fakeCalls
        property int state: CallController.Active
        property bool microphoneMuted: false
        property bool deafened: true
        property bool remoteMicrophoneMuted: true
        property bool remoteVideoVisible: false
        property bool cameraOn: false
        property string callerUserId: ""
        property string callerDisplayName: ""
        property string remoteUserId: "@bob:mock.local"
        property string remoteDisplayName: "Bob"
        property string activeRoomId: "!r:mock.local"
        function toggleMicrophoneMuted() {}
        function toggleDeafened() {}
        function hangup() {}
    }
    QtObject {
        id: fakeAppLock
        property bool locked: false
    }
    QtObject {
        id: fakeAccounts
        property string activeUserId: "@alice:mock.local"
    }
    QtObject {
        id: fakeSettings
        property bool holdWritesWhileDragging: false
        property bool developerTools: false
    }
    QtObject {
        id: fakeShortcuts
        property int bindingRevision: 0
        function sequenceFor(id) {
            if (id === "call.toggleMute") return "Ctrl+Shift+M"
            if (id === "call.toggleDeafen") return "Ctrl+Shift+D"
            if (id === "call.toggleCamera") return "Ctrl+Shift+V"
            if (id === "call.leave") return "Ctrl+Shift+Y"
            if (id === "call.toggleScreenShare") return "Ctrl+Shift+S"
            return ""
        }
    }
    QtObject {
        id: app
        objectName: "fakeApp"
        property QtObject calls: fakeCalls
        property QtObject groupCall: fakeGroupCall
        property QtObject appLock: fakeAppLock
        property QtObject accounts: fakeAccounts
        property QtObject settings: fakeSettings
        property QtObject shortcuts: fakeShortcuts
    }
}
)"), QUrl());
        QVERIFY2(holderComponent.isReady(),
                 qPrintable(holderComponent.errorString()));
        std::unique_ptr<QObject> holder(holderComponent.create());
        QVERIFY(holder != nullptr);
        auto *fakeApp = holder->findChild<QObject *>(
            QStringLiteral("fakeApp"));
        QVERIFY2(fakeApp != nullptr, "the fake app did not materialise");
        engine.rootContext()->setContextProperty(QStringLiteral("app"),
                                                 fakeApp);

        QQmlComponent component(&engine, this);
        component.loadFromModule(QStringLiteral("MatrixClient"),
                                 QStringLiteral("CallPipWindow"));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> pipHolder(component.create());
        auto *pip = qobject_cast<QWindow *>(pipHolder.get());
        QVERIFY2(pip != nullptr, "CallPipWindow must instantiate");
        pip->show();

        QTRY_VERIFY(pip->property("legacyLive").toBool());
        QCOMPARE(pip->property("participantCount").toInt(), 2);
        QCOMPARE(pip->property("total").toInt(), 2);

        auto *empty = pipHolder->findChild<QQuickItem *>(
            QStringLiteral("pipEmptyState"));
        QVERIFY2(empty != nullptr, "the pip empty state is gone");
        QVERIFY2(!empty->property("visible").toBool(),
                 "a connected legacy call still renders the "
                 "'0 participants' empty state");

        QQuickItem *selfTile = nullptr;
        QQuickItem *remoteTile = nullptr;
        QTRY_VERIFY((selfTile = pipHolder->findChild<QQuickItem *>(
                         QStringLiteral("pipLegacySelfTile"))) != nullptr
                    && (remoteTile = pipHolder->findChild<QQuickItem *>(
                            QStringLiteral("pipLegacyRemoteTile")))
                           != nullptr);
        QTRY_VERIFY(!selfTile->property("micMuted").toBool());
        QTRY_VERIFY(remoteTile->property("micMuted").toBool());
        QVERIFY(selfTile->property("local").toBool());
        QCOMPARE(remoteTile->property("userId").toString(),
                 QStringLiteral("@bob:mock.local"));
        QCOMPARE(remoteTile->property("displayName").toString(),
                 QStringLiteral("Bob"));
        QCOMPARE(remoteTile->property("_label").toString(),
                 QStringLiteral("Bob"));
    }

    void theFloatingWindowAnswersTheCallShortcuts()
    {
        QQmlEngine engine;
        QQmlComponent holderComponent(&engine);
        holderComponent.setData(QByteArrayLiteral(R"(
import QtQuick
import MatrixClient

Item {
    QtObject {
        id: fakeStageState
        property bool pictureInPicture: true
        property string spotlightShareId: ""
        property string pinnedIdentity: ""
        function setPictureInPicture(value) { pictureInPicture = value }
    }
    QtObject {
        id: fakeGroupCall
        objectName: "fakeGroupCall"
        property bool active: false
        property var stageState: fakeStageState
        property var participantModel: null
        property var shareModel: null
        property int participantsRevision: 0
        property bool microphoneMuted: false
        property bool deafened: false
        property bool cameraOn: false
        property bool screenSharing: false
        property int muteToggles: 0
        property int deafenToggles: 0
        property int cameraToggles: 0
        property int leaves: 0
        property int shareRequests: 0
        property int shareStops: 0
        function toggleMicrophoneMuted() { muteToggles++ }
        function toggleDeafened() { deafenToggles++ }
        function toggleCamera() { cameraToggles++ }
        function leave() { leaves++ }
        function requestScreenShare() { shareRequests++ }
        function stopScreenShare() { shareStops++ }
    }
    QtObject {
        id: fakeCalls
        objectName: "fakeCalls"
        property int state: CallController.Active
        property bool microphoneMuted: false
        property bool deafened: true
        property bool remoteMicrophoneMuted: true
        property bool remoteVideoVisible: false
        property bool cameraOn: false
        property string callerUserId: ""
        property string callerDisplayName: ""
        property string remoteUserId: "@bob:mock.local"
        property string remoteDisplayName: "Bob"
        property string activeRoomId: "!r:mock.local"
        property int muteToggles: 0
        property int deafenToggles: 0
        property int cameraToggles: 0
        property int hangups: 0
        function toggleMicrophoneMuted() { muteToggles++ }
        function toggleDeafened() { deafenToggles++ }
        function toggleCamera() { cameraToggles++ }
        function hangup() { hangups++ }
    }
    QtObject {
        id: fakeAppLock
        property bool locked: false
    }
    QtObject {
        id: fakeAccounts
        property string activeUserId: "@alice:mock.local"
    }
    QtObject {
        id: fakeSettings
        property bool holdWritesWhileDragging: false
        property bool developerTools: false
    }
    QtObject {
        id: fakeShortcuts
        property int bindingRevision: 0
        function sequenceFor(id) {
            if (id === "call.toggleMute") return "Ctrl+Shift+M"
            if (id === "call.toggleDeafen") return "Ctrl+Shift+D"
            if (id === "call.toggleCamera") return "Ctrl+Shift+V"
            if (id === "call.leave") return "Ctrl+Shift+Y"
            if (id === "call.toggleScreenShare") return "Ctrl+Shift+S"
            return ""
        }
    }
    QtObject {
        id: app
        objectName: "fakeApp"
        property QtObject calls: fakeCalls
        property QtObject groupCall: fakeGroupCall
        property QtObject appLock: fakeAppLock
        property QtObject accounts: fakeAccounts
        property QtObject settings: fakeSettings
        property QtObject shortcuts: fakeShortcuts
    }
}
)"), QUrl());
        QVERIFY2(holderComponent.isReady(),
                 qPrintable(holderComponent.errorString()));
        std::unique_ptr<QObject> holder(holderComponent.create());
        QVERIFY(holder != nullptr);
        auto *fakeApp = holder->findChild<QObject *>(
            QStringLiteral("fakeApp"));
        QVERIFY2(fakeApp != nullptr, "the fake app did not materialise");
        engine.rootContext()->setContextProperty(QStringLiteral("app"),
                                                 fakeApp);

        QQmlComponent component(&engine, this);
        component.loadFromModule(QStringLiteral("MatrixClient"),
                                 QStringLiteral("CallPipWindow"));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> pipHolder(component.create());
        auto *pip = qobject_cast<QWindow *>(pipHolder.get());
        QVERIFY2(pip != nullptr, "CallPipWindow must instantiate");
        pip->show();
        pip->requestActivate();
        QVERIFY(QTest::qWaitForWindowExposed(pip));
        QTRY_VERIFY(pip->property("legacyLive").toBool());

        auto *calls = holder->findChild<QObject *>(
            QStringLiteral("fakeCalls"));
        auto *group = holder->findChild<QObject *>(
            QStringLiteral("fakeGroupCall"));
        QVERIFY(calls != nullptr && group != nullptr);
        for (const auto *name : { "pipMuteShortcut", "pipDeafenShortcut",
                                  "pipCameraShortcut", "pipLeaveShortcut",
                                  "pipScreenShareShortcut" }) {
            QVERIFY2(pipHolder->findChild<QObject *>(
                         QString::fromLatin1(name)) != nullptr,
                     qPrintable(QStringLiteral(
                         "the floating window has no %1").arg(
                         QString::fromLatin1(name))));
        }

        const auto send = [pip](Qt::Key key) {
            QTest::keyClick(pip, key,
                            Qt::ControlModifier | Qt::ShiftModifier);
            QTest::qWait(30);
        };

        send(Qt::Key_M);
        QTRY_COMPARE(calls->property("muteToggles").toInt(), 1);
        QCOMPARE(group->property("muteToggles").toInt(), 0);
        send(Qt::Key_D);
        QTRY_COMPARE(calls->property("deafenToggles").toInt(), 1);
        QCOMPARE(group->property("deafenToggles").toInt(), 0);
        send(Qt::Key_V);
        QTRY_COMPARE(calls->property("cameraToggles").toInt(), 1);
        QCOMPARE(group->property("cameraToggles").toInt(), 0);
        send(Qt::Key_S);
        QCOMPARE(group->property("shareRequests").toInt(), 0);
        send(Qt::Key_Y);
        QTRY_COMPARE(calls->property("hangups").toInt(), 1);
        QCOMPARE(group->property("leaves").toInt(), 0);

        group->setProperty("active", true);
        QTRY_VERIFY(pip->property("groupLive").toBool());
        send(Qt::Key_M);
        QTRY_COMPARE(group->property("muteToggles").toInt(), 1);
        QCOMPARE(calls->property("muteToggles").toInt(), 1);
        send(Qt::Key_D);
        QTRY_COMPARE(group->property("deafenToggles").toInt(), 1);
        QCOMPARE(calls->property("deafenToggles").toInt(), 1);
        send(Qt::Key_V);
        QTRY_COMPARE(group->property("cameraToggles").toInt(), 1);
        QCOMPARE(calls->property("cameraToggles").toInt(), 1);
        send(Qt::Key_S);
        QTRY_COMPARE(group->property("shareRequests").toInt(), 1);
        group->setProperty("screenSharing", true);
        send(Qt::Key_S);
        QTRY_COMPARE(group->property("shareStops").toInt(), 1);
        send(Qt::Key_Y);
        QTRY_COMPARE(group->property("leaves").toInt(), 1);
        QCOMPARE(calls->property("hangups").toInt(), 1);
    }

    void theCallControlsMayShrinkRatherThanOverflow()
    {
        const QString stage = read(QStringLiteral(QML_DIR "/CallStage.qml"));
        QVERIFY2(!stage.isEmpty(), "CallStage.qml is missing");
        const QString code = normalized(stage);

        QVERIFY2(!code.contains(QStringLiteral(
                     "Layout.minimumWidth: implicitWidth")),
                 "the controls host has a floor at its implicit width again, "
                 "so a row too narrow for it overflows instead of shrinking "
                 "and the end of the control row leaves the window");

        QVERIFY2(code.contains(QStringLiteral(
                     "compact: root.collapsed || controlsHost.cramped")),
                 "the control bar no longer goes compact when the room it is "
                 "given is too small for it");
    }

    void aVideoSurfaceOutsideTheCallExplainsTheSoftwareRendererToo()
    {
        AppController controller(AppController::MockBackend);
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import MatrixClient

Item {
    width: 640
    height: 360
    property alias big: big
    property alias small: small
    property bool playing: true
    SoftwareVideoNotice { id: big; anchors.fill: parent; shown: parent.playing }
    SoftwareVideoNotice { id: small; width: 120; height: 40 }
}
)"), QUrl(QStringLiteral("qrc:/softwarevideonoticetest.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        QVERIFY(owner != nullptr);
        QQuickWindow window;
        window.resize(640, 360);
        auto *rootItem = qobject_cast<QQuickItem *>(owner.get());
        QVERIFY(rootItem);
        rootItem->setParentItem(window.contentItem());
        auto *big = owner->property("big").value<QQuickItem *>();
        auto *small = owner->property("small").value<QQuickItem *>();
        QVERIFY(big && small);

        QVERIFY(!controller.softwareRenderer());
        QVERIFY2(!big->isVisible(),
                 "the notice covers video on a machine that draws it");
        controller.setSoftwareRenderer(true);
        QTRY_VERIFY(big->isVisible());
        auto *text = big->findChild<QQuickItem *>(
            QStringLiteral("softwareVideoNoticeText"));
        QVERIFY(text && text->isVisible());
        QVERIFY(text->property("text").toString().contains(
            QStringLiteral("graphics acceleration")));
        auto *plate = big->findChild<QQuickItem *>(
            QStringLiteral("softwareVideoNoticePlate"));
        QVERIFY(plate);
        const QRectF inBig = plate->mapRectToItem(big, plate->boundingRect());
        QVERIFY2(QRectF(0, 0, big->width(), big->height()).contains(inBig),
                 "the notice draws outside the video it explains");

        owner->setProperty("playing", false);
        QTRY_VERIFY(!big->isVisible());

        QVERIFY(small->isVisible());
        auto *smallText = small->findChild<QQuickItem *>(
            QStringLiteral("softwareVideoNoticeText"));
        QVERIFY(smallText && !smallText->isVisible());
        auto *smallPlate = small->findChild<QQuickItem *>(
            QStringLiteral("softwareVideoNoticePlate"));
        QVERIFY(smallPlate);
        QVERIFY(smallPlate->width() <= small->width());
        QVERIFY(smallPlate->height() <= small->height());
    }

    void theVideoCardAndItsViewerExplainTheSoftwareRenderer()
    {
        AppController controller(AppController::MockBackend);
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import MatrixClient

Item {
    width: 640
    height: 360
    property alias card: card
    property alias viewer: viewer
    property QtObject fakePlayer: QtObject {}
    VideoPlayerCard {
        id: card
        width: 480
        height: 270
        mediaKey: "fixture-software-video"
        ownerKey: "fixture-owner"
    }
    VideoViewerOverlay { id: viewer }
}
)"), QUrl(QStringLiteral("qrc:/videosoftwarenoticetest.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        QVERIFY(owner != nullptr);
        auto *card = owner->property("card").value<QQuickItem *>();
        auto *viewer = owner->property("viewer").value<QObject *>();
        QVERIFY(card && viewer);

        auto *cardNotice = card->findChild<QQuickItem *>(
            QStringLiteral("videoCardSoftwareNotice"));
        QVERIFY2(cardNotice != nullptr,
                 "the inline video card has no software-renderer notice");
        QCOMPARE(cardNotice->width(), card->width());
        QCOMPARE(cardNotice->height(), card->height());
        const auto agrees = [&] {
            return cardNotice->property("shown").toBool()
                == card->property("pictureExpected").toBool();
        };
        QVERIFY(agrees());
        QObject *player = nullptr;
        for (QObject *o : card->findChildren<QObject *>()) {
            if (o->inherits("QMediaPlayer"))
                player = o;
        }
        QVERIFY2(player != nullptr, "the card has no MediaPlayer");
        card->setProperty("fetchState", QStringLiteral("idle"));
        player->setProperty("source",
                            QUrl::fromLocalFile(QStringLiteral(
                                QML_DIR "/../data/sounds/connected.wav")));
        if (!QTest::qWaitFor(
                [card] { return card->property("pictureExpected").toBool(); },
                10000))
            QSKIP("this Qt Multimedia could not load the fixture source");
        QVERIFY(agrees());
        QVERIFY2(!cardNotice->property("active").toBool(),
                 "the notice covers video on a machine that draws it");
        controller.setSoftwareRenderer(true);
        QVERIFY2(cardNotice->property("active").toBool(),
                 "a card expecting a picture on the software renderer says "
                 "nothing");
        controller.setSoftwareRenderer(false);

        card->setProperty("fetchState", QStringLiteral("failed"));
        QVERIFY(!card->property("pictureExpected").toBool());
        QVERIFY(agrees());
        controller.setSoftwareRenderer(true);
        QVERIFY2(!cardNotice->property("active").toBool(),
                 "the notice speaks over a card that is showing a failure");

        QObject *viewerNotice = nullptr;
        for (QObject *o : viewer->findChildren<QObject *>()) {
            if (o->objectName() == QLatin1String("videoViewerSoftwareNotice"))
                viewerNotice = o;
        }
        if (!viewerNotice) {
            if (auto *content = viewer->property("contentItem")
                                    .value<QQuickItem *>()) {
                viewerNotice = content->findChild<QQuickItem *>(
                    QStringLiteral("videoViewerSoftwareNotice"));
            }
        }
        QVERIFY2(viewerNotice != nullptr,
                 "the full-window video viewer has no software-renderer "
                 "notice");
        QVERIFY(!viewerNotice->property("active").toBool());
        viewer->setProperty("player", QVariant::fromValue(
                                          owner->property("fakePlayer")
                                              .value<QObject *>()));
        QVERIFY(viewerNotice->property("active").toBool());
        controller.setSoftwareRenderer(false);
        QVERIFY2(!viewerNotice->property("active").toBool(),
                 "the notice covers video on a machine that draws it");
        viewer->setProperty("player", QVariant());
    }

    void theComposerVideoChipKeepsItsGlyphOnTheSoftwareRenderer()
    {
        const QString src = read(QStringLiteral(QML_DIR "/MessageComposerBar.qml"));
        const int loader = src.indexOf(QStringLiteral("id: chipVideoLoader"));
        QVERIFY2(loader > 0, "the composer's video chip Loader moved");
        const int activeAt = src.indexOf(QStringLiteral("active:"), loader);
        const int end = src.indexOf(QStringLiteral("property bool posterFailed"),
                                    activeAt);
        QVERIFY(activeAt > 0 && end > activeAt);
        const QString active = src.mid(activeAt, end - activeAt);
        QVERIFY2(active.contains(QStringLiteral("app.softwareRenderer")),
                 qPrintable(QStringLiteral("the chip's poster player ignores "
                                           "the software renderer: %1")
                                .arg(active)));
        QVERIFY2(src.contains(QStringLiteral("!chipVideoLoader.active")),
                 "the videocam glyph no longer shows for an inactive poster");
    }

    void aRendererThatCannotDrawVideoSaysSoOnTheStage()
    {
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QSignalSpy createdSpy(&engine,
                              &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"),
                              QStringLiteral("CallStage"));
        if (createdSpy.isEmpty())
            QVERIFY(createdSpy.wait(5000));
        auto *root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY(root != nullptr);

        QQuickWindow window;
        window.resize(900, 600);
        root->setParentItem(window.contentItem());

        auto *notice = root->findChild<QQuickItem *>(
            QStringLiteral("callSoftwareRendererNotice"));
        QVERIFY2(notice != nullptr, "the stage has no software-renderer notice");

        QVERIFY(!controller.softwareRenderer());
        QTest::qWait(50);
        QVERIFY2(!notice->property("visible").toBool(),
                 "the notice is shown on a machine that renders video fine");
        QCOMPARE(notice->property("implicitHeight").toReal(), 0.0);

        controller.setSoftwareRenderer(true);
        QTest::qWait(50);
        QVERIFY2(notice->property("visible").toBool(),
                 "a call that cannot draw video shows the user nothing but an "
                 "empty rectangle and no explanation");
        QVERIFY2(notice->property("implicitHeight").toReal() > 0.0,
                 "the notice is visible but has no height");
    }

    void theVideoTilesConsultTheRendererBeforeShowingAFrame()
    {
        for (const auto *file : { QML_DIR "/CallParticipantTile.qml",
                                  QML_DIR "/CallShareTile.qml" }) {
            const QString src = read(QString::fromUtf8(file));
            QVERIFY2(!src.isEmpty(), file);
            const QString code = normalized(src);
            QVERIFY2(code.contains(QStringLiteral(
                         "property bool softwareRendererHidesVideo")),
                     qPrintable(QStringLiteral("%1 no longer declares "
                                               "softwareRendererHidesVideo")
                                    .arg(QString::fromUtf8(file))));
            QVERIFY2(code.contains(QStringLiteral(
                         "&& !root.softwareRendererHidesVideo")),
                     qPrintable(QStringLiteral(
                         "%1 shows its VideoOutput without asking whether this "
                         "renderer can draw one, so it paints an empty "
                         "rectangle over the placeholder")
                                    .arg(QString::fromUtf8(file))));
        }
    }

    void theCallStageComponentActuallyLoads()
    {
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(),
                            &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QSignalSpy createdSpy(&engine,
                              &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"),
                              QStringLiteral("CallStage"));
        if (createdSpy.isEmpty())
            QVERIFY(createdSpy.wait(5000));
        auto *root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY2(root != nullptr,
                 "CallStage.qml failed to load — see the qWarning above for "
                 "the property or type that does not exist");

        QVERIFY(root->findChild<QObject *>(QStringLiteral("callStageControls"))
                != nullptr);
    }

    void theUnidentifiedWarningShowsWithoutOutboundEncryption()
    {
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));

        SfuCallController *call = controller.groupCall();
        QVERIFY(call);
        QVERIFY(QMetaObject::invokeMethod(
            call, "setMediaEncryptedForTest", Qt::DirectConnection,
            Q_ARG(bool, false)));
        QVERIFY(QMetaObject::invokeMethod(
            call, "setMediaBlockGenerationForTest", Qt::DirectConnection,
            Q_ARG(quint64, 1)));
        QVERIFY(QMetaObject::invokeMethod(
            call, "setMediaProbeSequenceForTest", Qt::DirectConnection,
            Q_ARG(quint64, 0)));
        call->setMembershipForTest(QStringLiteral("!warning:mock.local"),
                                   QString());
        call->setCallStateForTest(SfuCallController::State::Connected);
        QVERIFY(QMetaObject::invokeMethod(
            call, "ingestRemoteMediaBlockedForTest", Qt::DirectConnection,
            Q_ARG(QString, QStringLiteral("PA_unknown")),
            Q_ARG(QString, QStringLiteral("no_key")),
            Q_ARG(quint64, 1), Q_ARG(QString, QString()),
            Q_ARG(quint64, 1), Q_ARG(bool, false)));
        QVERIFY(!call->mediaEncrypted());
        int unidentified = -1;
        QVERIFY(QMetaObject::invokeMethod(
            call, "unidentifiedMediaBlockCount", Qt::DirectConnection,
            Q_RETURN_ARG(int, unidentified)));
        QCOMPARE(unidentified, 1);

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QSignalSpy createdSpy(&engine,
                              &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"),
                              QStringLiteral("CallStage"));
        if (createdSpy.isEmpty())
            QVERIFY(createdSpy.wait(5000));
        auto *root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY2(root != nullptr, "CallStage must instantiate");
        auto *warning = root->findChild<QObject *>(
            QStringLiteral("callStageUnidentifiedMediaBlock"));
        QVERIFY2(warning != nullptr, "the unidentified warning is gone");
        QVERIFY2(warning->property("visible").toBool(),
                 "a positive unidentified count with outbound encryption off "
                 "must still show the receive warning");
        auto *lock = root->findChild<QObject *>(
            QStringLiteral("callStageEncryptionBadge"));
        QVERIFY(lock != nullptr);
        QVERIFY2(!lock->property("visible").toBool(),
                 "the encryption lock claimed encryption while outbound "
                 "media was not encrypted");
    }

    void theControlDockStaysInsideTheStageAtEveryWidth()
    {
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(),
                            &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QSignalSpy createdSpy(&engine,
                              &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"),
                              QStringLiteral("CallStage"));
        if (createdSpy.isEmpty())
            QVERIFY(createdSpy.wait(5000));
        auto *root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY2(root != nullptr, "CallStage must instantiate");

        QQuickWindow window;
        window.resize(1100, 620);
        root->setParentItem(window.contentItem());
        root->setHeight(620);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window, 5000));

        auto *bar = root->findChild<QQuickItem *>(
            QStringLiteral("callStageControls"));
        QVERIFY2(bar != nullptr, "the stage has no control bar");

        auto *host = qobject_cast<QQuickItem *>(bar->parentItem());
        QVERIFY(host != nullptr);
        auto *row = qobject_cast<QQuickItem *>(host->parentItem());
        QVERIFY(row != nullptr);

        for (const int width : { 1100, 900, 760, 700, 640, 560, 480 }) {
            root->setWidth(width);
            settle(4);
            QTest::qWait(80);
            settle(4);

            const QPointF rowRight = row->mapToItem(nullptr,
                                                    QPointF(row->width(), 0));
            const QPointF stageRight = root->mapToItem(
                nullptr, QPointF(root->width(), 0));
            QVERIFY2(rowRight.x() <= stageRight.x() + 0.5,
                     qPrintable(QStringLiteral(
                         "at a %1 px stage the control row reaches x=%2 but "
                         "the stage ends at x=%3 — the end of the control "
                         "row, hang-up included, is outside the panel")
                                    .arg(width)
                                    .arg(rowRight.x())
                                    .arg(stageRight.x())));

            auto *hangUp = root->findChild<QQuickItem *>(
                QStringLiteral("callBarHangUpButton"));
            QVERIFY2(hangUp != nullptr,
                     qPrintable(QStringLiteral(
                         "no hang-up button at a %1 px stage").arg(width)));
            const QPointF hangRight = hangUp->mapToItem(
                nullptr, QPointF(hangUp->width(), 0));
            QVERIFY2(hangRight.x() <= stageRight.x() + 0.5,
                     qPrintable(QStringLiteral(
                         "at a %1 px stage the hang-up button ends at x=%2, "
                         "past the stage's own right edge at x=%3")
                                    .arg(width)
                                    .arg(hangRight.x())
                                    .arg(stageRight.x())));
        }
    }

    void theControlDockDoesNotStretchOnAWidePanel()
    {
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(),
                            &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QSignalSpy createdSpy(&engine,
                              &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"),
                              QStringLiteral("CallStage"));
        if (createdSpy.isEmpty())
            QVERIFY(createdSpy.wait(5000));
        auto *root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY(root != nullptr);

        QQuickWindow window;
        window.resize(1400, 620);
        root->setParentItem(window.contentItem());
        root->setWidth(1400);
        root->setHeight(620);
        settle(6);

        auto *bar = root->findChild<QQuickItem *>(
            QStringLiteral("callStageControls"));
        QVERIFY(bar != nullptr);
        auto *host = qobject_cast<QQuickItem *>(bar->parentItem());
        QVERIFY(host != nullptr);
        QVERIFY2(host->width() <= host->implicitWidth() + 0.5,
                 qPrintable(QStringLiteral(
                     "the control dock stretched to %1 px in a 1400 px "
                     "panel; it asks for %2 and must never be given more")
                                .arg(host->width())
                                .arg(host->implicitWidth())));
    }

    void theControlDockComesBackWhenThePanelIsWidenedAgain()
    {
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(),
                            &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));

        auto *call = controller.groupCall();
        QVERIFY(call != nullptr);
        call->setCallStateForTest(SfuCallController::State::Connected);

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QSignalSpy createdSpy(&engine,
                              &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"),
                              QStringLiteral("CallStage"));
        if (createdSpy.isEmpty())
            QVERIFY(createdSpy.wait(5000));
        auto *root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY2(root != nullptr, "CallStage must instantiate");

        QQuickWindow window;
        window.resize(1100, 620);
        root->setParentItem(window.contentItem());
        root->setHeight(620);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window, 5000));

        auto *bar = root->findChild<QQuickItem *>(
            QStringLiteral("callStageControls"));
        QVERIFY2(bar != nullptr, "the stage has no control bar");
        auto *host = qobject_cast<QQuickItem *>(bar->parentItem());
        QVERIFY(host != nullptr);
        auto *hangUp = root->findChild<QQuickItem *>(
            QStringLiteral("callBarHangUpButton"));
        QVERIFY(hangUp != nullptr);

        const auto resize = [&](int w) {
            root->setWidth(w);
            root->setHeight(window.height());
            settle(4);
            QTest::qWait(80);
            settle(4);
        };

        resize(1100);
        QVERIFY2(bar->property("visible").toBool(),
                 "the dock is not visible, so this case is measuring an "
                 "empty bar and proves nothing about the latch");
        QVERIFY2(!host->property("cramped").toBool(),
                 "the dock is already compact in an 1100 px panel");
        const qreal expanded = host->width();
        QVERIFY2(expanded > 400,
                 qPrintable(QStringLiteral("the expanded dock is only %1 px "
                                           "wide; the control set is gone")
                                .arg(expanded)));

        resize(600);
        QVERIFY2(host->property("cramped").toBool(),
                 "a 600 px panel did not compact the dock, so the rest of "
                 "this case cannot test the way back");
        QVERIFY2(host->width() + 0.5 < expanded,
                 "the dock did not actually shrink");

        resize(1100);
        QVERIFY2(!host->property("cramped").toBool(),
                 qPrintable(QStringLiteral(
                     "the dock is still compact at %1 px after one narrow "
                     "moment: cramped latched and nothing can clear it, so "
                     "camera, Share, Raise hand, React, Participants, PiP "
                     "and every device chevron are gone for the rest of the "
                     "call")
                                .arg(host->width())));
        QCOMPARE(host->width(), expanded);

        for (const int width : { 1100, 900, 760, 740, 700, 640, 560, 480,
                                 560, 640, 700, 740, 760, 900, 1100 }) {
            resize(width);
            const qreal stageRight =
                root->mapToItem(nullptr, QPointF(root->width(), 0)).x();
            const qreal hangRight =
                hangUp->mapToItem(nullptr, QPointF(hangUp->width(), 0)).x();
            QVERIFY2(hangRight <= stageRight + 0.5,
                     qPrintable(QStringLiteral(
                         "at a %1 px stage the hang-up ends at x=%2, past "
                         "the stage's right edge at x=%3")
                                    .arg(width).arg(hangRight)
                                    .arg(stageRight)));
        }
    }

    void theFullScreenIdleTimerIsNeverStopped()
    {
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QSignalSpy createdSpy(&engine, &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"),
                              QStringLiteral("CallStage"));
        if (createdSpy.isEmpty())
            QVERIFY(createdSpy.wait(5000));
        auto *stage = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY(stage != nullptr);

        auto *surface = stage->findChild<QQuickItem *>(
            QStringLiteral("fullScreenSurface"));
        QVERIFY2(surface != nullptr, "the full-screen surface is gone");
        QCOMPARE(surface->property("overlaysIdle").toBool(), false);

        auto *timer = surface->findChild<QObject *>(
            QStringLiteral("fullScreenIdleTimer"));
        QVERIFY2(timer != nullptr, "the idle timer is gone");
        QVERIFY2(timer->property("interval").toInt() > 0,
                 "the idle timer has no interval, so it can never fire");
        QVERIFY2(timer->property("repeat").toBool(),
                 "the idle timer fires once; after any interruption the "
                 "chrome can never retire again");

        const QString src = read(QStringLiteral(QML_DIR "/CallStage.qml"));
        QVERIFY(!src.isEmpty());
        QVERIFY2(!src.contains(QStringLiteral("fullScreenIdleTimer.stop()")),
                 "the idle timer is stopped somewhere; a stop with no "
                 "guaranteed restart is what left the controls on screen "
                 "over a full-screen share");
        const int ticksToHide = surface->property("idleTicksToHide").toInt();
        QVERIFY2(ticksToHide > 0, "no idle tick budget, so nothing can hide");
        QVERIFY2(timer->property("interval").toInt() * ticksToHide >= 2000,
                 "the chrome retires in under two seconds of stillness, which "
                 "is too eager to reach a control with");
        surface->setProperty("idleTicks", 0);
        for (int i = 0; i < ticksToHide - 1; ++i)
            QMetaObject::invokeMethod(timer, "triggered");
        QVERIFY2(!surface->property("overlaysIdle").toBool(),
                 "the chrome retired before its full idle budget elapsed");
        QMetaObject::invokeMethod(timer, "triggered");
        QVERIFY2(surface->property("overlaysIdle").toBool(),
                 "the chrome never retires: a still pointer leaves the "
                 "controls drawn over a full-screen share forever, which is "
                 "what a single-monitor desktop always does");

        QVERIFY2(src.contains(QStringLiteral("id: fullScreenHover")),
                 "there is no pointer-movement handler over the share, so "
                 "nothing can reveal the chrome again");
        QVERIFY2(!src.contains(QStringLiteral("fullScreenDockHover")),
                 "the chrome is still held open by a hover on the dock; a "
                 "pointer resting there never leaves on a single monitor");

        QVERIFY2(!src.contains(QStringLiteral("fullScreenIdleTimer.restart()")),
                 "the idle timer is restarted somewhere; the count is what "
                 "carries the idle budget, so re-phasing alone leaves the "
                 "chrome retiring on the next tick");
        QVERIFY2(src.count(QStringLiteral("idleTicks = 0")) >= 2,
                 "something wakes the chrome without clearing the idle "
                 "count, so it retires again immediately");

        QVERIFY2(src.count(QStringLiteral("enabled: !fullScreenSurface.overlaysIdle")) >= 2,
                 "a faded full-screen surface still accepts clicks: the "
                 "reveal arrow is unreachable under the invisible dock, and "
                 "a still click hits a control nobody can see");
    }

    void callHeaderBarShowsForALiveCallInItsOwnRoomOnly()
    {
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(),
                            &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QSignalSpy createdSpy(&engine,
                              &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"),
                              QStringLiteral("CallHeaderBar"));
        if (createdSpy.isEmpty())
            QVERIFY(createdSpy.wait(3000));
        auto *root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY(root != nullptr);

        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock != nullptr);
        addLegacyCallMember(mock, controller.auth()->currentUserId());
        CallSignal invite;
        invite.kind = CallSignal::Kind::Invite;
        invite.roomId = kLegacyCallRoom;
        invite.eventId = QStringLiteral("$invite-bar");
        invite.sender = QStringLiteral("@bob:mock.local");
        invite.callId = QStringLiteral("bar-call");
        invite.partyId = QStringLiteral("peer-party");
        invite.lifetimeMs = 60000;
        invite.originServerTs = QDateTime::currentMSecsSinceEpoch();
        mock->emitCallSignalForTest(invite);
        QTRY_COMPARE_WITH_TIMEOUT(controller.calls()->state(),
                                  CallController::State::Ringing, 3000);
        QCOMPARE(root->property("live").toBool(), false);

        QCOMPARE(root->property("callRoomId").toString(), kLegacyCallRoom);
    }

    void otherRoomCallBarReturnsToTheLiveCallOnly()
    {
        const QString roomName =
            QStringLiteral("<b>Devices</b> &amp; <img src=x>");
        OtherRoomApp fake;
        fake.setCurrentRoomId(QStringLiteral("!general:mock.local"));
        fake.rooms()->setName(QStringLiteral("!devices:mock.local"), roomName);
        fake.call()->setActiveRoomId(QStringLiteral("!devices:mock.local"));
        fake.call()->setState(CallController::State::Active);

        QQmlEngine engine;
        engine.rootContext()->setContextProperty("app", &fake);
        QQmlComponent component(&engine);
        component.loadFromModule(QStringLiteral("MatrixClient"),
                                 QStringLiteral("CallHeaderBar"));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> holder(component.create());
        auto *bar = qobject_cast<QQuickItem *>(holder.get());
        QVERIFY(bar != nullptr);

        QQuickWindow window;
        window.resize(700, 120);
        bar->setParentItem(window.contentItem());
        bar->setWidth(700);
        bar->setProperty("placement", "otherRoom");
        bar->setProperty("compact", true);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        settle(6);

        QCOMPARE(bar->property("visible").toBool(), true);
        QVERIFY(bar->implicitHeight() > 0);
        QCOMPARE(bar->property("otherRoomLabel").toString(), roomName);

        auto *label = bar->findChild<QQuickItem *>(
            QStringLiteral("callBarFormatLabel"));
        auto *back = bar->findChild<QQuickItem *>(
            QStringLiteral("callBarReturnButton"));
        auto *hangUp = bar->findChild<QQuickItem *>(
            QStringLiteral("callBarHangUpButton"));
        QVERIFY(label != nullptr && back != nullptr && hangUp != nullptr);
        QVERIFY(label->isVisible());
        QCOMPARE(label->property("text").toString(), roomName);
        QCOMPARE(label->property("textFormat").toInt(), int(Qt::PlainText));
        QVERIFY(label->width() <=
                bar->property("otherRoomLabelWidth").toDouble() + 0.5);
        QVERIFY(back->isVisible());
        QVERIFY(hangUp->isVisible());
        QVERIFY(back->mapToItem(bar, back->width(), 0).x()
                <= bar->width() + 0.5);
        QVERIFY(hangUp->mapToItem(bar, hangUp->width(), 0).x()
                <= bar->width() + 0.5);

        const QString barCode = normalized(
            code(read(QStringLiteral(QML_DIR "/CallHeaderBar.qml"))));
        QVERIFY(barCode.contains(
            QStringLiteral("textFormat: Text.PlainText")));
        QVERIFY(barCode.contains(QStringLiteral("PlainToolTip {")));
        auto *tooltip = bar->findChild<QObject *>(
            QStringLiteral("callBarFormatTooltip"));
        QVERIFY(tooltip != nullptr);
        auto *tooltipText = tooltip->property("contentItem").value<QObject *>();
        QVERIFY(tooltipText != nullptr);
        QCOMPARE(tooltipText->property("textFormat").toInt(),
                 int(Qt::PlainText));
        QCOMPARE(tooltipText->property("text").toString(), roomName);

        clickCentre(&window, back);
        QCOMPARE(fake.openedRooms.size(), 1);
        QCOMPARE(fake.openedRooms.first(),
                 fake.call()->activeRoomId());
        clickCentre(&window, back);
        QCOMPARE(fake.openedRooms.size(), 2);

        back->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(back->hasActiveFocus());
        QTest::keyClick(&window, Qt::Key_Space);
        settle(3);
        QCOMPARE(fake.openedRooms.size(), 3);
        QCOMPARE(fake.openedRooms.last(), fake.call()->activeRoomId());

        clickCentre(&window, hangUp);
        QCOMPARE(fake.call()->hangups, 1);
        clickCentre(&window, hangUp);
        QCOMPARE(fake.call()->hangups, 2);

        hangUp->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(hangUp->hasActiveFocus());
        QTest::keyClick(&window, Qt::Key_Space);
        settle(3);
        QCOMPARE(fake.call()->hangups, 3);

        fake.setCurrentRoomId(QStringLiteral("!devices:mock.local"));
        settle(6);
        QCOMPARE(bar->property("visible").toBool(), false);
        QCOMPARE(bar->property("height").toDouble(), 0.0);

        fake.setCurrentRoomId(QStringLiteral("!general:mock.local"));
        fake.call()->setState(CallController::State::Idle);
        fake.call()->setActiveRoomId(QString());
        settle(6);
        QCOMPARE(bar->property("visible").toBool(), false);
        QCOMPARE(bar->property("height").toDouble(), 0.0);

        fake.call()->setState(CallController::State::Connecting);
        fake.call()->setActiveRoomId(QStringLiteral("!devices:mock.local"));
        settle(6);
        QCOMPARE(bar->property("visible").toBool(), true);
        fake.call()->setActiveRoomId(QStringLiteral("!other:mock.local"));
        settle(6);
        clickCentre(&window, back);
        QCOMPARE(fake.openedRooms.size(), 4);
        QCOMPARE(fake.openedRooms.last(), QStringLiteral("!other:mock.local"));
    }

    void otherRoomCallBarStaysReachableOverAFullWidthSidePane()
    {
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(),
                            &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));
        controller.openRoom(QStringLiteral("!general:mock.local"));

        QQmlEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.loadFromModule(QStringLiteral("MatrixClient"),
                                 QStringLiteral("TimelinePane"));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> holder(component.create());
        auto *pane = qobject_cast<QQuickItem *>(holder.get());
        QVERIFY(pane != nullptr);

        QQuickWindow window;
        window.resize(640, 600);
        pane->setParentItem(window.contentItem());
        pane->setWidth(640);
        pane->setHeight(600);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        settle(10);

        pane->setProperty("infoOpen", true);
        settle(10);
        auto *roomColumn = pane->findChild<QQuickItem *>(
            QStringLiteral("roomColumn"));
        auto *infoPanel = pane->findChild<QQuickItem *>(
            QStringLiteral("roomInfoPanel"));
        auto *bar = pane->findChild<QQuickItem *>(
            QStringLiteral("otherRoomCallHeaderBar"));
        QVERIFY(roomColumn != nullptr && infoPanel != nullptr
                && bar != nullptr);
        QCOMPARE(roomColumn->property("visible").toBool(), false);
        QVERIFY(infoPanel->isVisible());

        // The mock backend cannot place a legacy call; previewMode is the
        // component's existing visibility override.
        bar->setProperty("previewMode", true);
        QTest::qWait(250);
        settle(10);
        QCOMPARE(bar->property("visible").toBool(), true);
        QVERIFY(bar->implicitHeight() > 0);
        for (QQuickItem *parent = bar->parentItem(); parent != nullptr;
             parent = parent->parentItem()) {
            QVERIFY(parent != roomColumn);
        }
        auto *back = bar->findChild<QQuickItem *>(
            QStringLiteral("callBarReturnButton"));
        auto *hangUp = bar->findChild<QQuickItem *>(
            QStringLiteral("callBarHangUpButton"));
        QVERIFY(back != nullptr && hangUp != nullptr);
        QVERIFY(back->isVisible());
        QVERIFY(hangUp->isVisible());
        const QPointF barBottom =
            bar->mapToItem(pane, QPointF(0, bar->height()));
        const QPointF infoTop = infoPanel->mapToItem(pane, QPointF(0, 0));
        QVERIFY2(infoTop.y() + 0.5 >= barBottom.y(),
                 qPrintable(QStringLiteral("bar y=%1 h=%2 bottom=%3 "
                                           "infoTop=%4")
                            .arg(bar->y()).arg(bar->height())
                            .arg(barBottom.y()).arg(infoTop.y())));
        back->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(back->hasActiveFocus());

        bar->setProperty("previewMode", false);
        settle(10);
        QCOMPARE(bar->property("visible").toBool(), false);
        QCOMPARE(bar->property("height").toDouble(), 0.0);
        QCOMPARE(pane->property("infoOpen").toBool(), true);
    }

    void otherRoomCallBarKeepsTheChatSafeAreaAligned()
    {
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(),
                            &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));
        controller.openRoom(QStringLiteral("!general:mock.local"));

        QQmlEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.loadFromModule(QStringLiteral("MatrixClient"),
                                 QStringLiteral("TimelinePane"));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> holder(component.create());
        auto *pane = qobject_cast<QQuickItem *>(holder.get());
        QVERIFY(pane != nullptr);

        QQuickWindow window;
        window.resize(900, 700);
        pane->setParentItem(window.contentItem());
        pane->setWidth(900);
        pane->setHeight(700);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        settle(10);

        auto *bar = pane->findChild<QQuickItem *>(
            QStringLiteral("otherRoomCallHeaderBar"));
        auto *row = pane->findChild<QQuickItem *>(
            QStringLiteral("timelineRow"));
        auto *header = pane->findChild<QQuickItem *>(
            QStringLiteral("roomHeaderBand"));
        QVERIFY(bar != nullptr && row != nullptr && header != nullptr);
        QCOMPARE(bar->property("visible").toBool(), false);
        const auto safeArea = [pane] {
            return pane->property("chatSafeArea").toRectF();
        };
        const auto expectedTop = [pane, header] {
            return header->mapToItem(
                pane, QPointF(0, header->height())).y() + 1.0;
        };
        const QRectF before = safeArea();
        QVERIFY(qAbs(row->y()) < 0.5);
        QVERIFY2(qAbs(before.top() - expectedTop()) < 0.5,
                 qPrintable(QStringLiteral("before: safe %1 expected %2")
                            .arg(before.top()).arg(expectedTop())));

        bar->setProperty("previewMode", true);
        QTest::qWait(250);
        settle(10);
        QCOMPARE(bar->property("visible").toBool(), true);
        QVERIFY(row->y() > 0.5);
        const QRectF shown = safeArea();
        QVERIFY(shown.top() > before.top() + 0.5);
        QVERIFY2(qAbs(shown.top() - expectedTop()) < 0.5,
                 qPrintable(QStringLiteral("shown: safe %1 expected %2")
                            .arg(shown.top()).arg(expectedTop())));

        bar->setProperty("previewMode", false);
        QTest::qWait(250);
        settle(10);
        QCOMPARE(bar->property("visible").toBool(), false);
        QVERIFY(qAbs(row->y()) < 0.5);
        const QRectF after = safeArea();
        QVERIFY(qAbs(after.top() - before.top()) < 0.5);
        QVERIFY2(qAbs(after.top() - expectedTop()) < 0.5,
                 qPrintable(QStringLiteral("after: safe %1 expected %2")
                            .arg(after.top()).arg(expectedTop())));
    }

    void promptInstantiatesAndReactsToARealRing()
    {
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(),
                            &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QSignalSpy createdSpy(&engine,
                              &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"),
                              QStringLiteral("IncomingCallPrompt"));
        if (createdSpy.isEmpty())
            QVERIFY(createdSpy.wait(3000));
        auto *root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY(root != nullptr);

        QCOMPARE(root->property("shouldShow").toBool(), false);

        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock != nullptr);
        addLegacyCallMember(mock, controller.auth()->currentUserId());
        CallSignal invite;
        invite.kind = CallSignal::Kind::Invite;
        invite.roomId = kLegacyCallRoom;
        invite.eventId = QStringLiteral("$invite-ui");
        invite.sender = QStringLiteral("@bob:mock.local");
        invite.callId = QStringLiteral("ui-call");
        invite.partyId = QStringLiteral("peer-party");
        invite.lifetimeMs = 60000;
        invite.originServerTs = QDateTime::currentMSecsSinceEpoch();
        mock->emitCallSignalForTest(invite);
        QTRY_COMPARE_WITH_TIMEOUT(controller.calls()->state(),
                                  CallController::State::Ringing, 3000);
        QTRY_COMPARE_WITH_TIMEOUT(root->property("shouldShow").toBool(),
                                  true, 3000);

        QVERIFY(controller.calls()->rejectIncoming());
        QTRY_COMPARE_WITH_TIMEOUT(root->property("shouldShow").toBool(),
                                  false, 3000);
    }

    void aRingingCallTakesKeyboardFocusAndReturnAccepts()
    {
        OfferMediaBackend media;
        OutboundCallClient client;
        AppController controller(AppController::MockBackend);
        QVERIFY(logInMock(controller));
        controller.calls()->setMediaBackend(&media);
        controller.calls()->setClient(&client);
        controller.calls()->setOwnUserId(QStringLiteral("@alice:mock.local"));

        QQmlEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.setData(QByteArray(R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient
ApplicationWindow {
    width: 800; height: 600
    TextInput { objectName: "composer"; activeFocusOnTab: true; width: 200; height: 30 }
    Column {
        parent: Overlay.overlay
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        IncomingCallPrompt { objectName: "prompt" }
    }
}
)QML"),
                            QUrl(QStringLiteral("qrc:/ring-focus-scene.qml")));
        std::unique_ptr<QObject> sceneObject(component.create());
        QVERIFY2(sceneObject, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(sceneObject.get());
        QVERIFY(window);
        window->show();
        QVERIFY(QTest::qWaitForWindowExposed(window));
        window->requestActivate();

        auto *composer = sceneObject->findChild<QQuickItem *>(
            QStringLiteral("composer"));
        auto *accept = sceneObject->findChild<QQuickItem *>(
            QStringLiteral("incomingCallPromptAccept"));
        auto *decline = sceneObject->findChild<QQuickItem *>(
            QStringLiteral("incomingCallPromptDecline"));
        QVERIFY(composer && accept && decline);
        composer->forceActiveFocus();
        QVERIFY(composer->hasActiveFocus());

        MemberInfo self;
        self.userId = QStringLiteral("@alice:mock.local");
        client.setRoomMemberForTest(kLegacyCallRoom, self);
        CallSignal invite;
        invite.kind = CallSignal::Kind::Invite;
        invite.roomId = kLegacyCallRoom;
        invite.eventId = QStringLiteral("$invite-focus");
        invite.sender = QStringLiteral("@bob:mock.local");
        invite.callId = QStringLiteral("focus-call");
        invite.partyId = QStringLiteral("peer-party");
        invite.lifetimeMs = 60000;
        invite.originServerTs = QDateTime::currentMSecsSinceEpoch();
        client.emitCallSignalForTest(invite);
        QTRY_COMPARE_WITH_TIMEOUT(controller.calls()->state(),
                                  CallController::State::Ringing, 3000);

        QTRY_VERIFY2_WITH_TIMEOUT(
            accept->hasActiveFocus(),
            "the ring must put keyboard focus on Accept", 3000);
        QVERIFY2(accept->property("visualFocus").toBool(),
                 "Accept must show its focus ring");
        QTest::keyClick(window, Qt::Key_Tab);
        QVERIFY2(decline->hasActiveFocus(),
                 "Tab from Accept must reach Decline");
        QTest::keyClick(window, Qt::Key_Backtab);
        QVERIFY2(accept->hasActiveFocus(),
                 "Shift+Tab from Decline must return to Accept");
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(controller.calls()->state(),
                                  CallController::State::Connecting, 3000);
    }

    void theAcceptRingStandsOutFromTheCardAndItsFill()
    {
        OfferMediaBackend media;
        OutboundCallClient client;
        AppController controller(AppController::MockBackend);
        QVERIFY(logInMock(controller));
        controller.calls()->setMediaBackend(&media);
        controller.calls()->setClient(&client);
        controller.calls()->setOwnUserId(QStringLiteral("@alice:mock.local"));

        QQmlEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.setData(QByteArray(R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient
ApplicationWindow {
    width: 800; height: 600
    TextInput { objectName: "composer"; activeFocusOnTab: true; width: 200; height: 30 }
    Item { objectName: "fillProbe"; property color fill: AppTheme.buttonPrimaryFill }
    Column {
        parent: Overlay.overlay
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        IncomingCallPrompt { objectName: "prompt" }
    }
}
)QML"),
                            QUrl(QStringLiteral("qrc:/ring-visibility-scene.qml")));
        std::unique_ptr<QObject> sceneObject(component.create());
        QVERIFY2(sceneObject, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(sceneObject.get());
        QVERIFY(window);
        window->show();
        QVERIFY(QTest::qWaitForWindowExposed(window));
        window->requestActivate();

        auto *composer = sceneObject->findChild<QQuickItem *>(
            QStringLiteral("composer"));
        auto *accept = sceneObject->findChild<QQuickItem *>(
            QStringLiteral("incomingCallPromptAccept"));
        auto *prompt = sceneObject->findChild<QQuickItem *>(
            QStringLiteral("prompt"));
        QVERIFY(composer && accept && prompt);
        composer->forceActiveFocus();
        QVERIFY(composer->hasActiveFocus());

        MemberInfo self;
        self.userId = QStringLiteral("@alice:mock.local");
        client.setRoomMemberForTest(kLegacyCallRoom, self);
        CallSignal invite;
        invite.kind = CallSignal::Kind::Invite;
        invite.roomId = kLegacyCallRoom;
        invite.eventId = QStringLiteral("$invite-ring-visibility");
        invite.sender = QStringLiteral("@bob:mock.local");
        invite.callId = QStringLiteral("ring-visibility-call");
        invite.partyId = QStringLiteral("peer-party");
        invite.lifetimeMs = 60000;
        invite.originServerTs = QDateTime::currentMSecsSinceEpoch();
        client.emitCallSignalForTest(invite);
        QTRY_COMPARE_WITH_TIMEOUT(controller.calls()->state(),
                                  CallController::State::Ringing, 3000);
        QTRY_VERIFY2_WITH_TIMEOUT(
            accept->hasActiveFocus(),
            "the ring must put keyboard focus on Accept", 3000);

        auto *ring = accept->findChild<QQuickItem *>(
            QStringLiteral("focusRing"));
        QVERIFY2(ring && ring->property("visible").toBool(),
                 "Accept must show its focus ring");
        const QColor ringInk =
            ring->property("border.color").value<QColor>();
        const QColor card = prompt->property("color").value<QColor>();
        auto *probe = sceneObject->findChild<QQuickItem *>(
            QStringLiteral("fillProbe"));
        QVERIFY(probe);
        const QColor fill = probe->property("fill").value<QColor>();
        const auto luminance = [](const QColor &c) {
            const auto lin = [](double v) {
                return v <= 0.03928 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4);
            };
            return 0.2126 * lin(c.redF()) + 0.7152 * lin(c.greenF())
                + 0.0722 * lin(c.blueF());
        };
        const auto contrast = [&luminance](const QColor &a, const QColor &b) {
            const double la = luminance(a);
            const double lb = luminance(b);
            return (qMax(la, lb) + 0.05) / (qMin(la, lb) + 0.05);
        };
        QVERIFY2(contrast(ringInk, card) >= 3.0,
                 qPrintable(QStringLiteral(
                                "Accept ring %1 must stand out from the card %2")
                                .arg(ringInk.name(), card.name())));
        QVERIFY2(contrast(ringInk, fill) >= 1.5,
                 qPrintable(QStringLiteral(
                                "Accept ring %1 must stand out from its fill %2")
                                .arg(ringInk.name(), fill.name())));
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(controller.calls()->state(),
                                  CallController::State::Connecting, 3000);
    }

    void ringingPromptTabNeverLeavesThePrompt()
    {
        OfferMediaBackend media;
        OutboundCallClient client;
        AppController controller(AppController::MockBackend);
        QVERIFY(logInMock(controller));
        controller.calls()->setMediaBackend(&media);
        controller.calls()->setClient(&client);
        controller.calls()->setOwnUserId(QStringLiteral("@alice:mock.local"));

        QQmlEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.setData(QByteArray(R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient
ApplicationWindow {
    width: 800; height: 600
    TextInput { objectName: "composer"; activeFocusOnTab: true; width: 200; height: 30 }
    Column {
        parent: Overlay.overlay
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        IncomingCallPrompt { objectName: "prompt" }
    }
}
)QML"),
                            QUrl(QStringLiteral("qrc:/ring-tab-cycle-scene.qml")));
        std::unique_ptr<QObject> sceneObject(component.create());
        QVERIFY2(sceneObject, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(sceneObject.get());
        QVERIFY(window);
        window->show();
        QVERIFY(QTest::qWaitForWindowExposed(window));
        window->requestActivate();

        auto *composer = sceneObject->findChild<QQuickItem *>(
            QStringLiteral("composer"));
        auto *accept = sceneObject->findChild<QQuickItem *>(
            QStringLiteral("incomingCallPromptAccept"));
        auto *decline = sceneObject->findChild<QQuickItem *>(
            QStringLiteral("incomingCallPromptDecline"));
        auto *dismiss = sceneObject->findChild<QQuickItem *>(
            QStringLiteral("incomingCallPromptDismiss"));
        auto *silence = sceneObject->findChild<QQuickItem *>(
            QStringLiteral("incomingCallPromptSilence"));
        QVERIFY(composer && accept && decline && dismiss && silence);
        composer->forceActiveFocus();
        QVERIFY(composer->hasActiveFocus());

        MemberInfo self;
        self.userId = QStringLiteral("@alice:mock.local");
        client.setRoomMemberForTest(kLegacyCallRoom, self);
        CallSignal invite;
        invite.kind = CallSignal::Kind::Invite;
        invite.roomId = kLegacyCallRoom;
        invite.eventId = QStringLiteral("$invite-tab-cycle");
        invite.sender = QStringLiteral("@bob:mock.local");
        invite.callId = QStringLiteral("tab-cycle-call");
        invite.partyId = QStringLiteral("peer-party");
        invite.lifetimeMs = 60000;
        invite.originServerTs = QDateTime::currentMSecsSinceEpoch();
        client.emitCallSignalForTest(invite);
        QTRY_COMPARE_WITH_TIMEOUT(controller.calls()->state(),
                                  CallController::State::Ringing, 3000);
        QTRY_VERIFY2_WITH_TIMEOUT(
            accept->hasActiveFocus(),
            "the ring must put keyboard focus on Accept", 3000);

        const auto insidePrompt = [&] {
            return accept->hasActiveFocus() || decline->hasActiveFocus()
                || dismiss->hasActiveFocus() || silence->hasActiveFocus();
        };
        QTest::keyClick(window, Qt::Key_Tab);
        QVERIFY2(decline->hasActiveFocus(),
                 "Tab from Accept must reach Decline");
        QTest::keyClick(window, Qt::Key_Tab);
        QVERIFY2(dismiss->hasActiveFocus(),
                 "Tab from Decline must reach Dismiss");
        QTest::keyClick(window, Qt::Key_Tab);
        QVERIFY2(insidePrompt(),
                 "Tab from Dismiss must stay in the prompt, not the shell");
        QVERIFY2(!composer->hasActiveFocus(),
                 "Tab from Dismiss must not reach the composer");

        for (int i = 0; i < 12; ++i) {
            QTest::keyClick(window, Qt::Key_Tab);
            QVERIFY2(insidePrompt(),
                     "Tab must never leave the ringing prompt");
            QVERIFY2(!composer->hasActiveFocus(),
                     "Tab must not walk back to the composer");
        }
        QTest::keyClick(window, Qt::Key_Backtab);
        QVERIFY2(insidePrompt(),
                 "Shift+Tab must never leave the ringing prompt either");

        for (int i = 0; i < 8 && !accept->hasActiveFocus(); ++i)
            QTest::keyClick(window, Qt::Key_Tab);
        QVERIFY2(accept->hasActiveFocus(),
                 "cycling must come back to Accept within a few Tabs");
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(controller.calls()->state(),
                                  CallController::State::Connecting, 3000);
    }

    void aRingingCallInAnInactiveWindowTakesFocusOnActivation()
    {
        OfferMediaBackend media;
        OutboundCallClient client;
        AppController controller(AppController::MockBackend);
        QVERIFY(logInMock(controller));
        controller.calls()->setMediaBackend(&media);
        controller.calls()->setClient(&client);
        controller.calls()->setOwnUserId(QStringLiteral("@alice:mock.local"));

        QQmlEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.setData(QByteArray(R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient
ApplicationWindow {
    width: 800; height: 600
    TextInput { objectName: "composer"; activeFocusOnTab: true; width: 200; height: 30 }
    Column {
        parent: Overlay.overlay
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        IncomingCallPrompt { objectName: "prompt" }
    }
}
)QML"),
                            QUrl(QStringLiteral("qrc:/ring-inactive-scene.qml")));
        std::unique_ptr<QObject> sceneObject(component.create());
        QVERIFY2(sceneObject, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(sceneObject.get());
        QVERIFY(window);
        window->show();
        QVERIFY(QTest::qWaitForWindowExposed(window));

        auto *accept = sceneObject->findChild<QQuickItem *>(
            QStringLiteral("incomingCallPromptAccept"));
        QVERIFY(accept != nullptr);

        MemberInfo self;
        self.userId = QStringLiteral("@alice:mock.local");
        client.setRoomMemberForTest(kLegacyCallRoom, self);
        CallSignal invite;
        invite.kind = CallSignal::Kind::Invite;
        invite.roomId = kLegacyCallRoom;
        invite.eventId = QStringLiteral("$invite-inactive");
        invite.sender = QStringLiteral("@bob:mock.local");
        invite.callId = QStringLiteral("inactive-call");
        invite.partyId = QStringLiteral("peer-party");
        invite.lifetimeMs = 60000;
        invite.originServerTs = QDateTime::currentMSecsSinceEpoch();
        client.emitCallSignalForTest(invite);
        QTRY_COMPARE_WITH_TIMEOUT(controller.calls()->state(),
                                  CallController::State::Ringing, 3000);
        settle(10);

        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));
        QTRY_VERIFY2_WITH_TIMEOUT(
            accept->hasActiveFocus(),
            "activating the window must land focus on Accept", 3000);
        QVERIFY2(accept->property("visualFocus").toBool(),
                 "Accept must show its focus ring once the window is active");
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(controller.calls()->state(),
                                  CallController::State::Connecting, 3000);
    }

    void theRingPromptActivationRetryLogsNoQmlWindowWarning()
    {
        OfferMediaBackend media;
        OutboundCallClient client;
        AppController controller(AppController::MockBackend);
        QVERIFY(logInMock(controller));
        controller.calls()->setMediaBackend(&media);
        controller.calls()->setClient(&client);
        controller.calls()->setOwnUserId(QStringLiteral("@alice:mock.local"));

        QStringList messages;
        s_capturedLogMessages = &messages;
        const QtMessageHandler previousHandler =
            qInstallMessageHandler(captureLogMessage);
        const auto restoreHandler = qScopeGuard([&] {
            qInstallMessageHandler(previousHandler);
            s_capturedLogMessages = nullptr;
        });

        QQmlEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.setData(QByteArray(R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient
ApplicationWindow {
    width: 800; height: 600
    TextInput { objectName: "composer"; activeFocusOnTab: true; width: 200; height: 30 }
    Column {
        parent: Overlay.overlay
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        IncomingCallPrompt { objectName: "prompt" }
    }
}
)QML"),
                            QUrl(QStringLiteral("qrc:/ring-warning-scene.qml")));
        std::unique_ptr<QObject> sceneObject(component.create());
        QVERIFY2(sceneObject, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(sceneObject.get());
        QVERIFY(window);
        window->show();
        QVERIFY(QTest::qWaitForWindowExposed(window));

        auto *prompt = sceneObject->findChild<QQuickItem *>(
            QStringLiteral("prompt"));
        auto *accept = sceneObject->findChild<QQuickItem *>(
            QStringLiteral("incomingCallPromptAccept"));
        QVERIFY(prompt && accept);

        MemberInfo self;
        self.userId = QStringLiteral("@alice:mock.local");
        client.setRoomMemberForTest(kLegacyCallRoom, self);
        CallSignal invite;
        invite.kind = CallSignal::Kind::Invite;
        invite.roomId = kLegacyCallRoom;
        invite.eventId = QStringLiteral("$invite-warning");
        invite.sender = QStringLiteral("@bob:mock.local");
        invite.callId = QStringLiteral("warning-call");
        invite.partyId = QStringLiteral("peer-party");
        invite.lifetimeMs = 60000;
        invite.originServerTs = QDateTime::currentMSecsSinceEpoch();
        client.emitCallSignalForTest(invite);
        QTRY_COMPARE_WITH_TIMEOUT(controller.calls()->state(),
                                  CallController::State::Ringing, 3000);
        settle(10);

        // Arm the activation retry the way an inactive-window ring leaves it.
        prompt->setProperty("focusGrabPending", true);
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));
        QTRY_VERIFY2_WITH_TIMEOUT(
            accept->hasActiveFocus(),
            "activating the window must land focus on Accept", 3000);

        QVERIFY(controller.calls()->rejectIncoming());
        settle(10);

        QStringList attachedWarnings;
        for (const QString &message : messages) {
            if (message.contains(
                    QStringLiteral("only supports types derived from Item")))
                attachedWarnings.append(message);
        }
        QVERIFY2(attachedWarnings.isEmpty(),
                 qPrintable(attachedWarnings.join(QLatin1Char('\n'))));
    }

    void anRtcRingOffersJoinInsteadOfAnAnswerThatCannotWork()
    {

        StubMediaBackend media;
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(),
                            &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));

        controller.calls()->setMediaBackend(&media);
        QVERIFY(controller.calls()->mediaBackendAvailable());

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QSignalSpy createdSpy(&engine,
                              &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"),
                              QStringLiteral("IncomingCallPrompt"));
        if (createdSpy.isEmpty())
            QVERIFY(createdSpy.wait(3000));
        auto *root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY(root != nullptr);
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock != nullptr);
        addLegacyCallMember(mock, controller.auth()->currentUserId());

        CallSignal invite;
        invite.kind = CallSignal::Kind::Invite;
        invite.roomId = kLegacyCallRoom;
        invite.eventId = QStringLiteral("$invite-lane");
        invite.sender = QStringLiteral("@bob:mock.local");
        invite.callId = QStringLiteral("lane-call");
        invite.partyId = QStringLiteral("peer-party");
        invite.lifetimeMs = 60000;
        invite.originServerTs = QDateTime::currentMSecsSinceEpoch();
        mock->emitCallSignalForTest(invite);
        QTRY_COMPARE_WITH_TIMEOUT(controller.calls()->state(),
                                  CallController::State::Ringing, 3000);
        QVERIFY(!controller.calls()->rtcRing());
        settle();
        QCOMPARE(root->property("rtcRing").toBool(), false);
        QCOMPARE(root->property("legacyAcceptOffered").toBool(), true);
        QCOMPARE(root->property("canJoinRtc").toBool(), false);

        QVERIFY(controller.calls()->rejectIncoming());
        settle();

        CallSignal notify;
        notify.kind = CallSignal::Kind::RtcNotification;
        notify.notificationType = QStringLiteral("ring");
        notify.mentionsRoom = true;
        notify.roomId = kLegacyCallRoom;
        notify.eventId = QStringLiteral("$notify-lane");
        notify.sender = QStringLiteral("@bob:mock.local");
        notify.lifetimeMs = 30000;
        notify.senderTs = QDateTime::currentMSecsSinceEpoch();
        notify.originServerTs = notify.senderTs;
        mock->emitCallSignalForTest(notify);
        QTRY_COMPARE_WITH_TIMEOUT(controller.calls()->state(),
                                  CallController::State::Ringing, 3000);
        QVERIFY(controller.calls()->rtcRing());
        settle();
        QCOMPARE(root->property("rtcRing").toBool(), true);
        QCOMPARE(root->property("legacyAcceptOffered").toBool(), false);
        QVERIFY2(!controller.calls()->answer(),
                 "the legacy answer path claims to accept an RTC ring");

        QTRY_COMPARE_WITH_TIMEOUT(controller.calls()->state(),
                                  CallController::State::Ringing, 3000);
        QTRY_COMPARE_WITH_TIMEOUT(root->property("shouldShow").toBool(),
                                  true, 3000);
    }

    void theRingCardJoinsThroughTheOneSharedGate()
    {
        const QString norm = normalized(
            read(QStringLiteral(QML_DIR "/IncomingCallPrompt.qml")));
        QVERIFY(!norm.isEmpty());
        QVERIFY(norm.contains(
            QStringLiteral("objectName: \"incomingCallPromptJoin\"")));
        QVERIFY(norm.contains(QStringLiteral(
            "onClicked: app.groupCall.join(root.callRoomId, false)")));
        QVERIFY(norm.contains(
            QStringLiteral("app.rtc.joinBlockReason(root.callRoomId)")));
        QVERIFY(norm.contains(
            QStringLiteral("visible: root.canJoinRtc")));
        QVERIFY(norm.contains(QStringLiteral("case \"no_transport\":")));
        QVERIFY(norm.contains(QStringLiteral("case \"session_closed\":")));
        const int joinAt = norm.indexOf(
            QStringLiteral("objectName: \"incomingCallPromptJoin\""));
        const int acceptAt = norm.indexOf(
            QStringLiteral("objectName: \"incomingCallPromptAccept\""));
        QVERIFY(joinAt >= 0);
        QVERIFY(acceptAt > joinAt);
        QVERIFY2(!norm.mid(joinAt, acceptAt - joinAt)
                      .contains(QStringLiteral("rejectIncoming")),
                 "the Join button also declines the call");
        QVERIFY2(!norm.contains(QStringLiteral("app.calls.placeCall")),
                 "the ring card can place a legacy call");
    }

    void theFullScreenWindowOpensOnTheApplicationsOwnScreen()
    {
        const QString stage = read(QStringLiteral(QML_DIR "/CallStage.qml"));
        QVERIFY(!stage.isEmpty());
        const QString stageCode = normalized(code(stage));
        QVERIFY(stageCode.contains(QStringLiteral("objectName: \"callStage\"")));

        const int place =
            stageCode.indexOf(QStringLiteral("placeOnThisApplicationsScreen()"));
        const int show =
            stageCode.indexOf(QStringLiteral("fullScreenWindow.showFullScreen()"));
        QVERIFY2(place >= 0, "nothing places the full-screen window");
        QVERIFY2(show > place,
                 "the window is shown before it is placed on a screen");

        QVERIFY(stageCode.contains(QStringLiteral("var target = root.Screen")));
        QVERIFY(stageCode.contains(
            QStringLiteral("fullScreenWindow.screen = target")));
        QVERIFY2(stageCode.contains(
                     QStringLiteral("fullScreenWindow.x = target.virtualX")),
                 "the window's geometry is not moved onto the target screen");
        QVERIFY(stageCode.contains(
            QStringLiteral("fullScreenWindow.y = target.virtualY")));

        QVERIFY2(!code(stage).contains(QStringLiteral("visibility:")),
                 "the full-screen window binds Window.visibility");
        QVERIFY(stageCode.contains(
            QStringLiteral("onClosing: root.exitFullScreen()")));
        QVERIFY2(!stageCode.contains(QStringLiteral("close.accepted = false")),
                 "the full-screen window refuses its close event");
        QVERIFY2(!stageCode.contains(QStringLiteral("Qt.application.screens")),
                 "the full-screen window picks a screen from a global list "
                 "rather than from the application's own window");
    }

    void theRaiseHandControlIsOnTheWireAndSaysNothingElse()
    {
        const QString bar = normalized(
            read(QStringLiteral(QML_DIR "/CallHeaderBar.qml")));
        QVERIFY(!bar.isEmpty());
        QVERIFY(bar.contains(
            QStringLiteral("objectName: \"callBarHandButton\"")));
        QVERIFY2(!bar.contains(QStringLiteral("only shown on this device")),
                 "the raise-hand control still claims no peer can see it, "
                 "which stopped being true when it went on the wire");
        QVERIFY(bar.contains(QStringLiteral("iconName: \"front_hand\"")));

        const QString rtc =
            read(QStringLiteral(QML_DIR "/../rust/src/rtc.rs"));
        QVERIFY(!rtc.isEmpty());
        QVERIFY2(rtc.contains(QStringLiteral(
                     "HAND_RAISED_KEY: &str = \"\\u{1F590}\\u{FE0F}\"")),
                 "the raised-hand reaction key is not element-call's, so no "
                 "Element client will ever see one of ours");
        QVERIFY2(rtc.contains(QStringLiteral("RelationType::Annotation")),
                 "the join-time sweep does not ask for annotations, so a hand "
                 "raised before we joined stays invisible");
        const QString controller = read(QStringLiteral(
            QML_DIR "/../src/calls/RtcController.cpp"));
        QVERIFY(!controller.isEmpty());
        const int at = controller.indexOf(
            QStringLiteral("RtcController::identityForMembership"));
        QVERIFY2(at >= 0, "there is no way to attribute a raised hand");
        QVERIFY2(controller.mid(at, 900)
                     .contains(QStringLiteral("participant.userId != sender")),
                 "a raised hand is attributed without checking that the "
                 "sender owns the membership it annotates");
    }

    void theCallReactionControlSendsElementCallsOwnPairs()
    {
        const QString bar = normalized(
            read(QStringLiteral(QML_DIR "/CallHeaderBar.qml")));
        QVERIFY(!bar.isEmpty());
        QVERIFY2(bar.contains(
                     QStringLiteral("objectName: \"callBarReactButton\"")),
                 "there is no control for sending a call reaction");
        QVERIFY(bar.contains(QStringLiteral("iconName: \"add_reaction\"")));
        QVERIFY2(bar.contains(
                     QStringLiteral("app.groupCall.sendCallReaction(")),
                 "the reaction control does not reach the controller");

        struct Pair {
            const char *utf8;
            const char *name;
            const char *rustEntry;
        };
        const Pair firstRow[] = {
            { "\xF0\x9F\x91\x8D", "thumbsup", "(\"thumbsup\", \"\\u{1F44D}\")" },
            { "\xF0\x9F\x8E\x89", "party", "(\"party\", \"\\u{1F389}\")" },
            { "\xF0\x9F\x91\x8F", "clapping", "(\"clapping\", \"\\u{1F44F}\")" },
            { "\xF0\x9F\x90\xB6", "dog", "(\"dog\", \"\\u{1F436}\")" },
            { "\xF0\x9F\x90\xB1", "cat", "(\"cat\", \"\\u{1F431}\")" },
        };
        const QString rtc =
            read(QStringLiteral(QML_DIR "/../rust/src/rtc.rs"));
        QVERIFY(!rtc.isEmpty());
        for (const Pair &pair : firstRow) {
            const QString expected =
                QStringLiteral("emoji: \"%1\", name: \"%2\"")
                    .arg(QString::fromUtf8(pair.utf8),
                         QString::fromUtf8(pair.name));
            QVERIFY2(bar.contains(expected),
                     qPrintable(QStringLiteral(
                                    "the picker no longer offers element-"
                                    "call's own pair for %1")
                                    .arg(QString::fromUtf8(pair.name))));
            QVERIFY2(rtc.contains(QString::fromUtf8(pair.rustEntry)),
                     qPrintable(QStringLiteral(
                                    "rust/src/rtc.rs no longer carries "
                                    "element-call's own entry for %1")
                                    .arg(QString::fromUtf8(pair.name))));
        }
    }

    void theCallReactionMoreChoiceUsesTheUnicodePickerAndSameSendPath()
    {
        const QString bar = normalized(
            read(QStringLiteral(QML_DIR "/CallHeaderBar.qml")));
        const QString picker = normalized(
            read(QStringLiteral(QML_DIR "/EmojiPicker.qml")));
        QVERIFY(bar.contains(QStringLiteral("objectName: \"callReactionMore\"")));
        QVERIFY(bar.contains(QStringLiteral("EmojiPicker {")));
        QVERIFY(bar.contains(QStringLiteral("mode: \"reaction\"")));
        QVERIFY(bar.contains(QStringLiteral("allowCustomEmoji: false")));
        QVERIFY(bar.contains(QStringLiteral("callEmojiPicker.openExpanded = true")));
        QVERIFY(bar.contains(QStringLiteral("callEmojiPicker.open()")));
        QVERIFY(bar.contains(QStringLiteral(
            "onEmojiChosen: (emoji) => app.groupCall.sendCallReaction(emoji, \"\")")));
        QVERIFY(picker.contains(QStringLiteral("app.emojiCatalog.recordUse(emoji)")));
    }

    void theCallReactionWireFormatIsElementCallsOwn()
    {
        const QString rtc =
            read(QStringLiteral(QML_DIR "/../rust/src/rtc.rs"));
        QVERIFY(!rtc.isEmpty());
        QVERIFY2(rtc.contains(QStringLiteral(
                     "#[ruma_event(type = \"io.element.call.reaction\", "
                     "kind = MessageLike)]")),
                 "the call reaction is not element-call's event type");
        QVERIFY2(rtc.contains(QStringLiteral("pub relates_to: Reference,")),
                 "a call reaction's relation is not typed as an m.reference");
        QVERIFY(rtc.contains(QStringLiteral("relates_to: Reference::new(")));

        const QString controller = read(
            QStringLiteral(QML_DIR "/../src/calls/SfuCallController.h"));
        QVERIFY(!controller.isEmpty());
        QVERIFY2(controller.contains(QStringLiteral(
                     "static constexpr int kReactionActiveMs = 3000;")),
                 "the reaction window is no longer element-call's own "
                 "REACTION_ACTIVE_TIME_MS");
        QVERIFY(normalized(controller).contains(
            QStringLiteral("REACTION_ACTIVE_TIME_MS = 3000")));
    }

    void aCallReactionIsDrawnTransientlyAndNeverAsMarkup()
    {
        const QString tile =
            read(QStringLiteral(QML_DIR "/CallParticipantTile.qml"));
        QVERIFY(!tile.isEmpty());
        QVERIFY(tile.contains(QStringLiteral("property string reactionEmoji")));

        const QString normalizedTile = normalized(tile);
        const int at = normalizedTile.indexOf(
            QStringLiteral("active: root.reactionEmoji.length > 0"));
        QVERIFY2(at >= 0,
                 "the reaction indicator is not gated on there being one");
        const QString block = normalizedTile.mid(at, 1200);
        const int loaderAt =
            normalizedTile.lastIndexOf(QStringLiteral("Loader {"), at);
        QVERIFY2(loaderAt >= 0 && at - loaderAt < 200,
                 "the reaction indicator is not behind a Loader, so an empty "
                 "Text is created on every tile of every call");
        QVERIFY2(block.contains(QStringLiteral("textFormat: Text.PlainText")),
                 "a REMOTE emoji is rendered as something other than plain "
                 "text");
        QVERIFY2(block.contains(QStringLiteral("app.emojiFontFamily")),
                 "the reaction glyph does not use the resolved emoji family, "
                 "so Qt's own fallback may draw it monochrome");

        QVERIFY2(!block.contains(QStringLiteral("Timer")),
                 "the tile runs its own reaction timer");

        const QString stage = read(QStringLiteral(QML_DIR "/CallStage.qml"));
        QVERIFY(!stage.isEmpty());
        QCOMPARE(stage.count(
                     QStringLiteral("required property string reactionEmoji")),
                 2);
        QCOMPARE(stage.count(
                     QStringLiteral("reactionEmoji: spotPerson.reactionEmoji")),
                 1);
        QCOMPARE(stage.count(QStringLiteral(
                     "reactionEmoji: stripPerson.reactionEmoji")),
                 1);
    }

    void ourOwnReactionIsDrawnFromTheEventAndNotOptimistically()
    {
        const QString controller = code(read(
            QStringLiteral(QML_DIR "/../src/calls/SfuCallController.cpp")));
        QVERIFY(!controller.isEmpty());
        const int at = controller.indexOf(
            QStringLiteral("void SfuCallController::sendCallReaction("));
        QVERIFY2(at >= 0, "there is no way to send a call reaction");
        const int end = controller.indexOf(
            QStringLiteral("void SfuCallController::onRtcSendFinished("), at);
        QVERIFY(end > at);
        const QString body = controller.mid(at, end - at);
        QVERIFY2(!body.contains(QStringLiteral("setReaction(")),
                 "the sender's own tile is lit before the event exists");
        QVERIFY2(!body.contains(QStringLiteral("applyCallReaction(")),
                 "the sender's own tile is lit before the event exists");
        QVERIFY(body.contains(QStringLiteral("ownMembershipEventId(")));
    }

    void exactlyOneSurfaceOwnsTheMediaControls()
    {
        const QString stage = read(QStringLiteral(QML_DIR "/CallStage.qml"));
        QVERIFY(!stage.isEmpty());
        QVERIFY2(!stage.contains(QStringLiteral("CallControlBar {")),
                 "the call stage instantiates a control bar again");
        QVERIFY2(!QFile::exists(QStringLiteral(QML_DIR "/CallControlBar.qml")),
                 "the dead CallControlBar.qml is back in the tree");

        QVERIFY(stage.contains(QStringLiteral("CallHeaderBar {")));
        QVERIFY(stage.contains(QStringLiteral("placement: \"dock\"")));

        const QString header =
            read(QStringLiteral(QML_DIR "/CallHeaderBar.qml"));
        QVERIFY(!header.isEmpty());
        QVERIFY(header.contains(QStringLiteral("stageOwnsControls")));
        QVERIFY(header.contains(QStringLiteral("root.dock || !root.stageOwnsControls")));
        for (const QString &button : { QStringLiteral("callBarMicButton"),
                                       QStringLiteral("callBarDeafenButton"),
                                       QStringLiteral("callBarCameraButton"),
                                       QStringLiteral("callBarScreenShareButton"),
                                       QStringLiteral("callBarHandButton"),
                                       QStringLiteral("callBarParticipantsButton"),
                                       QStringLiteral("callBarHangUpButton") }) {
            QVERIFY2(header.contains(button),
                     qPrintable(button + " is missing from the header bar"));
        }
    }

    void theSpotlightRendersVideoRatherThanDescribingIt()
    {
        const QString stage = read(QStringLiteral(QML_DIR "/CallStage.qml"));
        QVERIFY(!stage.isEmpty());
        const int surface = stage.indexOf(QStringLiteral("id: focusedSurface"));
        QVERIFY2(surface >= 0, "the focused surface is no longer defined once");
        const QString block = stage.mid(surface, 6000);
        QVERIFY2(block.contains(QStringLiteral("CallShareTile {")),
                 "the spotlight cannot show a screen share");
        QVERIFY2(block.contains(QStringLiteral("CallParticipantTile {")),
                 "the spotlight cannot show a pinned participant");
        QVERIFY(block.contains(
            QStringLiteral("root.stageState.spotlightShareId")));
        QVERIFY(block.contains(
            QStringLiteral("root.stageState.pinnedIdentity")));
        const int spotlight =
            stage.indexOf(QStringLiteral("objectName: \"callSpotlight\""));
        QVERIFY(spotlight >= 0);
        QVERIFY2(stage.mid(spotlight, 1200)
                     .contains(QStringLiteral("sourceComponent: focusedSurface")),
                 "the spotlight does not host the shared focused surface");
        QVERIFY(!stage.contains(
            QStringLiteral("Someone is sharing their screen")));
    }

    void aScreenShareAndACameraAreRoutedAsSeparateTracks()
    {
        const QString tile =
            read(QStringLiteral(QML_DIR "/CallParticipantTile.qml"));
        QVERIFY(!tile.isEmpty());
        QVERIFY(tile.contains(QStringLiteral("property string mediaKind")));
        QVERIFY(tile.contains(QStringLiteral("attachScreenSink(")));
        QVERIFY(tile.contains(QStringLiteral("attachLocalScreenSink(")));
        QVERIFY(tile.contains(
            QStringLiteral("app.groupCall.detachSink(output.videoSink)")));
        QVERIFY(tile.contains(QStringLiteral("onActiveTrackKeyChanged:")));
        QVERIFY(tile.contains(QStringLiteral("VideoOutput.PreserveAspectFit")));
    }

    void theCallStageCarriesSpeakerBubbles()
    {
        const QString stage = read(QStringLiteral(QML_DIR "/CallStage.qml"));
        const QString bubbles =
            read(QStringLiteral(QML_DIR "/CallSpeakerBubbles.qml"));
        QVERIFY(!stage.isEmpty());
        QVERIFY(!bubbles.isEmpty());
        QVERIFY(stage.contains(QStringLiteral("CallSpeakerBubbles {")));
        QVERIFY(bubbles.contains(QStringLiteral("objectName: \"callSpeakerBubbles\"")));
        QVERIFY(bubbles.contains(QStringLiteral("Avatar {")));
        QVERIFY(bubbles.contains(QStringLiteral("required property bool speaking")));
        QVERIFY(bubbles.contains(QStringLiteral("opacity: bubble.speaking ? 1 : 0")));
        QVERIFY(bubbles.contains(QStringLiteral("border.color: AppTheme.success")));
        QVERIFY(bubbles.contains(QStringLiteral("name: bubble.displayName")));
        QVERIFY2(!bubbles.contains(QStringLiteral("modelData")),
                 "the bubble strip is bound to a JS array again");
        QVERIFY(bubbles.contains(
            QStringLiteral("property var model: app.groupCall.participantModel")));
    }

    void stoppingOneTrackNamesItRatherThanTakingTheLastOne()
    {
        QFile file(QStringLiteral(SRC_DIR "/calls/SfuCallController.cpp"));
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QString source = QString::fromUtf8(file.readAll());
        QVERIFY(source.contains(QStringLiteral("unpublishTrack(m_cameraCid)")));
        QVERIFY(source.contains(QStringLiteral("unpublishTrack(m_screenCid)")));
        QVERIFY2(!source.contains(QStringLiteral(
                     "for (int i = m_publishedTrackIds.size() - 1")),
                 "a track is still stopped by taking the last published one");
    }

    void aVoiceOnlyCallDrawsAvatarsNotPanels()
    {
        const QString stage = read(QStringLiteral(QML_DIR "/CallStage.qml"));
        const QString tile =
            read(QStringLiteral(QML_DIR "/CallParticipantTile.qml"));
        QVERIFY(!stage.isEmpty());
        QVERIFY(!tile.isEmpty());
        const QString grid = read(QStringLiteral(QML_DIR "/CallTileGrid.qml"));
        QVERIFY2(!grid.isEmpty(), "CallTileGrid.qml is missing");
        QVERIFY(stage.contains(QStringLiteral("readonly property bool voiceOnly")));
        QVERIFY(stage.contains(QStringLiteral("voiceOnly: root.voiceOnly")));
        QVERIFY(grid.contains(QStringLiteral("bare: root.voiceOnly")));
        QVERIFY(tile.contains(QStringLiteral("property bool bare")));
        QVERIFY(tile.contains(QStringLiteral("readonly property bool _drawsCard")));
        QVERIFY(tile.contains(QStringLiteral("root.focused || root.activeFocus")));
    }

    void theJoinButtonActuallyJoins()
    {
        const QString banner =
            read(QStringLiteral(QML_DIR "/RoomCallBanner.qml"));
        QVERIFY(!banner.isEmpty());
        const int at = banner.indexOf(QStringLiteral("roomCallJoinButton"));
        QVERIFY2(at >= 0, "the Join button is gone");
        QString body = banner.mid(at, 900);
        body.remove(QRegularExpression(QStringLiteral("(?m)^\\s*//.*$")));
        body = normalized(body);
        QVERIFY2(body.contains(QStringLiteral("app.groupCall.join(")),
                 "the Join button does not call join()");
        QVERIFY2(!body.contains(QStringLiteral("onClicked: { }")),
                 "the Join handler is empty again");
    }

    void aGhostMembershipDoesNotHideTheBanner()
    {
        QQmlEngine engine;
        StubApp stub;
        const QString room = QStringLiteral("!r:mock.local");

        stub.rtcStub()->count = 3;
        stub.rtcStub()->ownDevice = true;
        stub.callStub()->setActive(false);

        QQuickItem *banner = buildBanner(engine, stub, room);
        QVERIFY2(banner, "RoomCallBanner did not instantiate");
        QVERIFY2(banner->property("visible").toBool(),
                 "a membership left behind by this device's own previous "
                 "process hid the banner, and with it the only way back into "
                 "a call the user is not in");
    }

    void theBannerStandsDownOnceThisDeviceIsInTheCall()
    {
        QQmlEngine engine;
        StubApp stub;
        const QString room = QStringLiteral("!r:mock.local");

        stub.rtcStub()->count = 3;
        stub.callStub()->setRoomId(room);
        stub.callStub()->setActive(true);

        QQuickItem *banner = buildBanner(engine, stub, room);
        QVERIFY(banner);
        QVERIFY2(!banner->property("visible").toBool(),
                 "the banner offers Join to a device already in the call");

        stub.callStub()->setActive(false);
        QVERIFY2(banner->property("visible").toBool(),
                 "the banner did not come back when this device left the "
                 "call, so `visible` is not tracking the controller");
    }

    void aCallInAnotherRoomLeavesThisRoomsBannerUp()
    {
        QQmlEngine engine;
        StubApp stub;
        const QString room = QStringLiteral("!r:mock.local");

        stub.rtcStub()->count = 2;
        stub.callStub()->setRoomId(QStringLiteral("!elsewhere:mock.local"));
        stub.callStub()->setActive(true);

        QQuickItem *banner = buildBanner(engine, stub, room);
        QVERIFY(banner);
        QVERIFY2(banner->property("visible").toBool(),
                 "a call in a DIFFERENT room hid this room's banner");
    }

    void noCallMeansNoBannerAndNoReservedHeight()
    {
        QQmlEngine engine;
        StubApp stub;

        stub.rtcStub()->count = 0;
        QQuickItem *banner =
            buildBanner(engine, stub, QStringLiteral("!r:mock.local"));
        QVERIFY(banner);
        QVERIFY(!banner->property("visible").toBool());
        QCOMPARE(banner->property("implicitHeight").toReal(), 0.0);
    }

    void capabilityStatesStayFiniteAndTruthful()
    {
        CapabilityClient client;
        client.supportedFlag = false;
        RtcController controller;
        controller.setClient(&client);
        controller.setMediaAvailable(true);
        controller.setMediaEncryptionAvailable(true);
        const QString plain = QStringLiteral("!cap-plain:mock.local");
        const QString encrypted = QStringLiteral("!cap-encrypted:mock.local");
        controller.setRoomEncrypted(plain, false);

        bool called = false;
        QCOMPARE(capabilityReasonFor(controller, plain, &called),
                 QStringLiteral("unsupported"));
        QVERIFY2(called, "capabilityReason is not exposed");

        client.supportedFlag = true;
        QCOMPARE(capabilityReasonFor(controller, plain),
                 QStringLiteral("undiscovered"));

        controller.discover(plain);
        Q_EMIT client.rtcTransportsReceived(client.lastTransportsOp, true,
                                            QStringLiteral("unsupported"), {},
                                            QString());
        QCOMPARE(capabilityReasonFor(controller, plain),
                 QStringLiteral("no_transport"));

        controller.discover(plain);
        Q_EMIT client.rtcTransportsReceived(client.lastTransportsOp, false,
                                            QStringLiteral("network"), {},
                                            QString());
        QCOMPARE(capabilityReasonFor(controller, plain),
                 QStringLiteral("discovery_failed"));

        controller.setMediaAvailable(false);
        controller.discover(plain);
        Q_EMIT client.rtcTransportsReceived(
            client.lastTransportsOp, true, QString(),
            QStringList{QStringLiteral("https://sfu.example.org/")},
            QString());
        QCOMPARE(capabilityReasonFor(controller, plain),
                 QStringLiteral("no_media_transport"));

        controller.setMediaAvailable(true);
        QCOMPARE(capabilityReasonFor(controller, plain),
                 QStringLiteral("legacy_available"));

        client.setProperty("simulatedNetworkRoute", true);
        QCOMPARE(capabilityReasonFor(controller, plain),
                 QStringLiteral("network_route"));
        client.setProperty("simulatedNetworkRoute", false);
        QCOMPARE(capabilityReasonFor(controller, plain),
                 QStringLiteral("legacy_available"));

        injectSession(controller, client, plain, {}, true);
        QCOMPARE(capabilityReasonFor(controller, plain),
                 QStringLiteral("closed_slot"));

        injectSession(controller, client, plain,
                      { capabilityParticipant(QStringLiteral("@bob:mock.local"),
                                              QStringLiteral("legacy3401"),
                                              QString()) });
        QCOMPARE(capabilityReasonFor(controller, plain),
                 QStringLiteral("legacy_available"));

        controller.setCanPublishMembership(plain, false);
        QCOMPARE(capabilityReasonFor(controller, plain),
                 QStringLiteral("no_permission"));
        controller.setCanPublishMembership(plain, true);
        QCOMPARE(capabilityReasonFor(controller, plain),
                 QStringLiteral("legacy_available"));

        injectSession(controller, client, plain,
                      { capabilityParticipant(QStringLiteral("@bob:mock.local"),
                                              QStringLiteral("stable4143"),
                                              QString()) });
        QCOMPARE(capabilityReasonFor(controller, plain),
                 QStringLiteral("legacy_available"));

        controller.setRoomEncrypted(encrypted, true);
        injectSession(controller, client, encrypted,
                      { capabilityParticipant(QStringLiteral("@bob:mock.local"),
                                              QStringLiteral("stable4143"),
                                              QString()) });
        QCOMPARE(capabilityReasonFor(controller, plain),
                 QStringLiteral("legacy_available"));
        QCOMPARE(capabilityReasonFor(controller, encrypted),
                 QStringLiteral("unresolved_trust"));
        QCOMPARE(controller.joinBlock(encrypted),
                 RtcController::JoinBlock::UnresolvedTrust);
        QCOMPARE(controller.joinBlockReason(encrypted),
                 QStringLiteral("unresolved_trust"));

        injectSession(controller, client, encrypted,
                      { capabilityParticipant(QStringLiteral("@bob:mock.local"),
                                              QStringLiteral("stable4143"),
                                              QStringLiteral("DEVICE")) });
        QCOMPARE(controller.joinBlock(encrypted),
                 RtcController::JoinBlock::None);
        QVERIFY(controller.joinBlockReason(encrypted).isEmpty());
        QCOMPARE(capabilityReasonFor(controller, encrypted),
                 QStringLiteral("legacy_available"));

        controller.setStableQualified(true);
        QCOMPARE(capabilityReasonFor(controller, encrypted),
                 QStringLiteral("stable_available"));
        controller.setStableQualified(false);
        QCOMPARE(capabilityReasonFor(controller, encrypted),
                 QStringLiteral("legacy_available"));

        injectSession(controller, client, encrypted,
                      { capabilityParticipant(QStringLiteral("@bob:mock.local"),
                                              QStringLiteral("legacy3401"),
                                              QString()) });
        QCOMPARE(capabilityReasonFor(controller, encrypted),
                 QStringLiteral("legacy_available"));

        const QString noEncryptionMedia =
            QStringLiteral("!cap-noenc:mock.local");
        controller.setRoomEncrypted(noEncryptionMedia, true);
        controller.setMediaEncryptionAvailable(false);
        QCOMPARE(capabilityReasonFor(controller, noEncryptionMedia),
                 QStringLiteral("media_encryption_unavailable"));
        QCOMPARE(controller.joinBlockReason(noEncryptionMedia),
                 QStringLiteral("media_encryption_unavailable"));
        controller.setMediaEncryptionAvailable(true);
        QCOMPARE(capabilityReasonFor(controller, noEncryptionMedia),
                 QStringLiteral("legacy_available"));
    }

    void aStaleDiscoveryReplyCannotEnableTheNextAccount()
    {
        CapabilityClient client;
        RtcController controller;
        controller.setClient(&client);
        controller.setMediaAvailable(true);
        controller.setMediaEncryptionAvailable(true);
        const QString room = QStringLiteral("!cap-stale:mock.local");
        controller.setRoomEncrypted(room, false);

        controller.discover(room);
        const quint64 staleOp = client.lastTransportsOp;
        QVERIFY(staleOp != 0);
        Q_EMIT client.loggedOut();
        QCOMPARE(capabilityReasonFor(controller, room),
                 QStringLiteral("undiscovered"));

        Q_EMIT client.rtcTransportsReceived(
            staleOp, true, QString(),
            QStringList{QStringLiteral("https://sfu.example.org/")},
            QString());
        QCOMPARE(capabilityReasonFor(controller, room),
                 QStringLiteral("undiscovered"));
        QVERIFY(!controller.callingAvailable());

        controller.discover(room);
        const quint64 firstOp = client.lastTransportsOp;
        controller.discover(room);
        const quint64 secondOp = client.lastTransportsOp;
        QVERIFY(firstOp != secondOp);
        Q_EMIT client.rtcTransportsReceived(
            firstOp, true, QString(),
            QStringList{QStringLiteral("https://sfu.example.org/")},
            QString());
        QCOMPARE(capabilityReasonFor(controller, room),
                 QStringLiteral("undiscovered"));
        Q_EMIT client.rtcTransportsReceived(
            secondOp, true, QString(),
            QStringList{QStringLiteral("https://sfu.example.org/")},
            QString());
        QCOMPARE(capabilityReasonFor(controller, room),
                 QStringLiteral("legacy_available"));

        controller.setStableQualified(true);
        Q_EMIT client.loggedOut();
        controller.setRoomEncrypted(room, true);
        controller.discover(room);
        Q_EMIT client.rtcTransportsReceived(
            client.lastTransportsOp, true, QString(),
            QStringList{QStringLiteral("https://sfu.example.org/")},
            QString());
        injectSession(controller, client, room,
                      { capabilityParticipant(QStringLiteral("@bob:mock.local"),
                                              QStringLiteral("stable4143"),
                                              QStringLiteral("DEVICE")) });
        QCOMPARE(capabilityReasonFor(controller, room),
                 QStringLiteral("legacy_available"));
    }

    void unresolvedTrustPausesJoinAndOffersRetry()
    {
        QQmlEngine engine;
        StubApp stub;
        const QString room = QStringLiteral("!r:mock.local");
        stub.rtcStub()->count = 2;
        stub.rtcStub()->capability = QStringLiteral("unresolved_trust");

        QQuickItem *banner = buildBanner(engine, stub, room);
        QVERIFY(banner);
        auto *join = banner->findChild<QQuickItem *>(
            QStringLiteral("roomCallJoinButton"));
        QVERIFY2(join && !join->property("visible").toBool(),
                 "Join stayed offered while identity trust is unresolved");
        auto *retry = banner->findChild<QQuickItem *>(
            QStringLiteral("roomCallRetryButton"));
        QVERIFY2(retry && retry->property("visible").toBool(),
                 "no retry offered for an unresolved-trust pause");
        auto *block = banner->findChild<QQuickItem *>(
            QStringLiteral("roomCallBlockText"));
        QVERIFY(block);
        const QString text = block->property("text").toString();
        QVERIFY2(!text.isEmpty(), "the pause is silent");
        QVERIFY2(!text.contains(QStringLiteral("http"))
                     && !text.contains(QStringLiteral("@"))
                     && !text.contains(QStringLiteral("mock.local")),
                 qPrintable(QStringLiteral(
                     "the pause leaks an endpoint or identity: %1").arg(text)));

        QVERIFY(QMetaObject::invokeMethod(retry, "clicked"));
        QCOMPARE(stub.rtcStub()->serverRefreshes, 1);
        QCOMPARE(stub.rtcStub()->discovers, 1);
    }

    void unsupportedCapabilityOffersSettingsNotJoin()
    {
        QQmlEngine engine;
        StubApp stub;
        const QString room = QStringLiteral("!r:mock.local");
        stub.rtcStub()->count = 2;
        stub.rtcStub()->capability = QStringLiteral("unsupported");

        QQuickItem *banner = buildBanner(engine, stub, room);
        QVERIFY(banner);
        auto *join = banner->findChild<QQuickItem *>(
            QStringLiteral("roomCallJoinButton"));
        QVERIFY2(join && !join->property("visible").toBool(),
                 "Join stayed offered when the SDK cannot join calls");
        auto *settings = banner->findChild<QQuickItem *>(
            QStringLiteral("roomCallSettingsButton"));
        QVERIFY2(settings && settings->property("visible").toBool(),
                 "no settings action offered for an unsupported build");
        QVERIFY(QMetaObject::invokeMethod(settings, "clicked"));
        QCOMPARE(stub.settingsSections,
                 QStringList{QStringLiteral("sound")});
    }

    void availableCapabilitiesOfferJoinAndClosedSlotDoesNot()
    {
        QQmlEngine engine;
        StubApp stub;
        const QString room = QStringLiteral("!r:mock.local");
        stub.rtcStub()->count = 2;

        stub.rtcStub()->capability = QStringLiteral("legacy_available");
        QQuickItem *banner = buildBanner(engine, stub, room);
        QVERIFY(banner);
        auto *join = banner->findChild<QQuickItem *>(
            QStringLiteral("roomCallJoinButton"));
        QVERIFY2(join && join->property("visible").toBool(),
                 "legacy calling lost its Join");

        stub.rtcStub()->capability = QStringLiteral("stable_available");
        QVERIFY(QMetaObject::invokeMethod(banner, "refresh"));
        settle();
        QVERIFY2(join->property("visible").toBool(),
                 "a qualified stable capability lost its Join");
        auto *block = banner->findChild<QQuickItem *>(
            QStringLiteral("roomCallBlockText"));
        QVERIFY(block);
        QVERIFY2(block->property("text").toString()
                     .contains(QStringLiteral("Stable")),
                 "a qualified stable capability is not named");

        stub.rtcStub()->capability = QStringLiteral("closed_slot");
        QVERIFY(QMetaObject::invokeMethod(banner, "refresh"));
        settle();
        QVERIFY2(!join->property("visible").toBool(),
                 "Join stayed offered for a closed slot");
    }

    void closedSlotBannerShowsEndedWithoutJoinOrRetry()
    {
        QQmlEngine engine;
        StubApp stub;
        const QString room = QStringLiteral("!r:mock.local");
        stub.rtcStub()->ended = true;
        stub.rtcStub()->capability = QStringLiteral("closed_slot");

        QQuickItem *banner = buildBanner(engine, stub, room);
        QVERIFY(banner);
        settle();
        QVERIFY2(banner->property("visible").toBool(),
                 "an ended call behind a closed slot lost its banner");
        auto *join = banner->findChild<QQuickItem *>(
            QStringLiteral("roomCallJoinButton"));
        auto *retry = banner->findChild<QQuickItem *>(
            QStringLiteral("roomCallRetryButton"));
        auto *block = banner->findChild<QQuickItem *>(
            QStringLiteral("roomCallBlockText"));
        QVERIFY(join && retry && block);
        QVERIFY2(!join->property("visible").toBool(),
                 "Join stayed offered for a closed slot");
        QVERIFY2(!retry->property("visible").toBool(),
                 "Try again stayed offered for a closed slot");
        const QString text = block->property("text").toString();
        QVERIFY2(text.contains(QStringLiteral("ended")),
                 qPrintable(QStringLiteral(
                     "a closed slot banner does not say the call ended: %1")
                                .arg(text)));
    }

    void blockedCapabilitiesHideJoinWithoutLeakingDetails()
    {
        QQmlEngine engine;
        StubApp stub;
        const QString room = QStringLiteral("!r:mock.local");
        stub.rtcStub()->count = 2;

        QQuickItem *banner = buildBanner(engine, stub, room);
        QVERIFY(banner);
        auto *join = banner->findChild<QQuickItem *>(
            QStringLiteral("roomCallJoinButton"));
        auto *retry = banner->findChild<QQuickItem *>(
            QStringLiteral("roomCallRetryButton"));
        auto *block = banner->findChild<QQuickItem *>(
            QStringLiteral("roomCallBlockText"));
        QVERIFY(join && retry && block);

        const QStringList blocked = {
            QStringLiteral("discovery_failed"),
            QStringLiteral("undiscovered"),
            QStringLiteral("no_transport"),
            QStringLiteral("no_permission"),
            QStringLiteral("network_route"),
            QStringLiteral("media_encryption_unavailable"),
            QStringLiteral("no_media_transport"),
        };
        for (const QString &capability : blocked) {
            stub.rtcStub()->capability = capability;
            QVERIFY(QMetaObject::invokeMethod(banner, "refresh"));
            settle();
            QVERIFY2(!join->property("visible").toBool(),
                     qPrintable(QStringLiteral(
                         "Join stayed offered under `%1`").arg(capability)));
            QCOMPARE(retry->property("visible").toBool(),
                     capability == QLatin1String("discovery_failed"));
            const QString text = block->property("text").toString();
            QVERIFY2(!text.isEmpty(),
                     qPrintable(QStringLiteral(
                         "`%1` is silent").arg(capability)));
            QVERIFY2(!text.contains(QStringLiteral("http"))
                         && !text.contains(QStringLiteral("@"))
                         && !text.contains(QStringLiteral("mock.local")),
                     qPrintable(QStringLiteral(
                         "`%1` leaks an endpoint or identity: %2")
                         .arg(capability, text)));
            QVERIFY2(!text.contains(QStringLiteral("livekit")),
                     qPrintable(QStringLiteral(
                         "`%1` leaks a transport detail: %2")
                     .arg(capability, text)));
        }
    }

    void capabilityStatesDriveTheOwnedSurfaces()
    {
        const QString controller = read(QStringLiteral(
            SRC_DIR "/calls/RtcController.cpp"));
        QVERIFY(!controller.isEmpty());
        const int at = controller.indexOf(QStringLiteral(
            "QString RtcController::capabilityReason("));
        QVERIFY2(at >= 0, "capabilityReason is gone");
        const QString body = controller.mid(at, 1600);
        for (const auto *token : { "legacy_available", "stable_available",
                                   "discovery_failed", "unsupported",
                                   "closed_slot", "unresolved_trust" }) {
            QVERIFY2(body.contains(QStringLiteral("\"%1\"")
                                       .arg(QLatin1String(token))),
                     qPrintable(QStringLiteral(
                         "capabilityReason has no `%1` state")
                         .arg(QLatin1String(token))));
        }

        const QString banner = normalized(
            read(QStringLiteral(QML_DIR "/RoomCallBanner.qml")));
        QVERIFY(!banner.isEmpty());
        for (const auto *token : { "legacy_available", "stable_available",
                                   "discovery_failed", "unsupported",
                                   "closed_slot", "unresolved_trust" }) {
            QVERIFY2(banner.contains(QStringLiteral("case \"%1\":")
                                         .arg(QLatin1String(token))),
                     qPrintable(QStringLiteral(
                         "the banner has no wording for `%1`")
                         .arg(QLatin1String(token))));
        }
        QVERIFY2(banner.contains(QStringLiteral(
                     "root.capability === \"legacy_available\"")),
                 "the banner's Join does not key on legacy_available");
        QVERIFY2(banner.contains(QStringLiteral(
                     "root.capability === \"stable_available\"")),
                 "the banner's Join does not key on stable_available");
        const int textAt = banner.indexOf(
            QStringLiteral("readonly property string blockText"));
        const int textEnd = banner.indexOf(
            QStringLiteral("readonly property var faces"), textAt);
        QVERIFY(textAt >= 0 && textEnd > textAt);
        const QString blockWords = banner.mid(textAt, textEnd - textAt);
        QVERIFY2(!blockWords.contains(QStringLiteral("http"))
                     && !blockWords.contains(QStringLiteral("livekit")),
                 "banner wording carries a raw endpoint");

        for (const auto *path : { QML_DIR "/CallFormatMenu.qml",
                                  QML_DIR "/CallPreflightPanel.qml" }) {
            const QString surface = read(QString::fromUtf8(path));
            QVERIFY2(surface.contains(
                         QStringLiteral("case \"unresolved_trust\":")),
                     qPrintable(QStringLiteral(
                         "%1 has no unresolved_trust wording")
                     .arg(QString::fromUtf8(path))));
        }

        const QString stage = normalized(
            read(QStringLiteral(QML_DIR "/CallStage.qml")));
        QVERIFY(!stage.isEmpty());
        QVERIFY2(stage.contains(QStringLiteral("capabilityReason")),
                 "the stage never asks the controller its capability");
        QVERIFY2(stage.contains(QStringLiteral(
                     "callCapability === \"unresolved_trust\"")),
                 "the stage does not warn on unresolved trust");
    }

    static QVariantMap otherDeviceCandidate(const QString &userId,
                                            const QString &deviceId)
    {
        return QVariantMap{
            { QStringLiteral("protocol"), QStringLiteral("legacy3401") },
            { QStringLiteral("memberId"), QStringLiteral("member-") + deviceId },
            { QStringLiteral("joinedAtMs"), 1000 },
            { QStringLiteral("userId"), userId },
            { QStringLiteral("deviceId"), deviceId },
            { QStringLiteral("displayName"), deviceId },
            { QStringLiteral("trusted"), true },
        };
    }

    void theBannerNamesTheCallThisAccountHasOnAnotherDevice()
    {
        QQmlEngine engine;
        StubApp stub;
        const QString room = QStringLiteral("!r:mock.local");

        stub.rtcStub()->count = 2;
        stub.rtcStub()->ownUser = true;
        QQuickItem *banner = buildBanner(engine, stub, room);
        QVERIFY(banner);
        auto *title = banner->findChild<QQuickItem *>(
            QStringLiteral("roomCallBannerTitle"));
        QVERIFY2(title, "the banner has no title text");
        QVERIFY2(!title->property("text").toString().contains(
                     QStringLiteral("another device")),
                 "the banner claimed another device before one joined");

        stub.rtcStub()->ownOtherDevices = {
            otherDeviceCandidate(QStringLiteral("@me:mock.local"),
                                 QStringLiteral("PHONE")),
        };
        QVERIFY(QMetaObject::invokeMethod(banner, "refresh"));
        settle();

        QVERIFY2(title->property("text").toString().contains(
                     QStringLiteral("another device")),
                 qPrintable(QStringLiteral(
                     "the banner still says \"%1\" while this account is "
                     "also in the call on another device")
                     .arg(title->property("text").toString())));
        auto *join = banner->findChild<QQuickItem *>(
            QStringLiteral("roomCallJoinButton"));
        QVERIFY2(join && join->property("visible").toBool(),
                 "the other-device notice hid the normal Join control");
    }

    void theBannerDropsTheOtherDeviceWhenItLeaves()
    {
        QQmlEngine engine;
        StubApp stub;
        const QString room = QStringLiteral("!r:mock.local");

        stub.rtcStub()->count = 2;
        stub.rtcStub()->ownUser = true;
        stub.rtcStub()->ownOtherDevices = {
            otherDeviceCandidate(QStringLiteral("@me:mock.local"),
                                 QStringLiteral("PHONE")),
        };
        QQuickItem *banner = buildBanner(engine, stub, room);
        QVERIFY(banner);
        auto *title = banner->findChild<QQuickItem *>(
            QStringLiteral("roomCallBannerTitle"));
        QVERIFY(title);
        QVERIFY(title->property("text").toString().contains(
                    QStringLiteral("another device")));

        stub.rtcStub()->ownOtherDevices.clear();
        QVERIFY(QMetaObject::invokeMethod(banner, "refresh"));
        settle();

        QCOMPARE(title->property("text").toString(),
                 QStringLiteral("2 people in call"));
    }

    void otherParticipantsInTheCallAreNotThisAccountsOtherDevice()
    {
        QQmlEngine engine;
        StubApp stub;
        const QString room = QStringLiteral("!r:mock.local");

        stub.rtcStub()->count = 2;
        stub.rtcStub()->faces = {
            QVariantMap{
                { QStringLiteral("userId"), QStringLiteral("@them:mock.local") },
                { QStringLiteral("displayName"), QStringLiteral("Them") },
                { QStringLiteral("avatarMxc"), QString() },
            },
        };
        QQuickItem *banner = buildBanner(engine, stub, room);
        QVERIFY(banner);
        auto *title = banner->findChild<QQuickItem *>(
            QStringLiteral("roomCallBannerTitle"));
        QVERIFY(title);
        QCOMPARE(title->property("text").toString(),
                 QStringLiteral("2 people in call"));
    }

    void theBannerOffersMoveOnlyForATrustedCandidate()
    {
        QQmlEngine engine;
        StubApp stub;
        const QString room = QStringLiteral("!r:mock.local");
        stub.rtcStub()->count = 2;
        stub.rtcStub()->ownUser = true;
        QVariantMap untrusted =
            otherDeviceCandidate(QStringLiteral("@me:mock.local"),
                                 QStringLiteral("PHONE"));
        untrusted.insert(QStringLiteral("trusted"), false);
        stub.rtcStub()->ownOtherDevices = { untrusted };
        QQuickItem *banner = buildBanner(engine, stub, room);
        QVERIFY(banner);
        banner->setWidth(900);
        auto *move = banner->findChild<QQuickItem *>(
            QStringLiteral("roomCallMoveButton"));
        QVERIFY2(move && !move->property("visible").toBool(),
                 "an unverified candidate was offered as a move target");

        QVariantMap trusted =
            otherDeviceCandidate(QStringLiteral("@me:mock.local"),
                                 QStringLiteral("PHONE"));
        stub.rtcStub()->ownOtherDevices = { trusted };
        QVERIFY(QMetaObject::invokeMethod(banner, "refresh"));
        settle();
        QVERIFY2(move->property("visible").toBool(),
                 "the trusted candidate produced no Move call here action");

        m_fixtureWindow.resize(900, 320);
        m_fixtureWindow.show();
        QVERIFY(QTest::qWaitForWindowExposed(&m_fixtureWindow));
        settle(8);
        clickCentre(&m_fixtureWindow, move);
        auto *mic = banner->findChild<QQuickItem *>(
            QStringLiteral("roomCallMoveMicrophoneButton"));
        auto *cam = banner->findChild<QQuickItem *>(
            QStringLiteral("roomCallMoveCameraButton"));
        auto *confirm = banner->findChild<QQuickItem *>(
            QStringLiteral("roomCallMoveConfirmButton"));
        QVERIFY(mic && cam && confirm);
        QVERIFY2(banner->findChild<QQuickItem *>(
                     QStringLiteral("roomCallMoveChooser"))->property("visible").toBool(),
                 "the move chooser did not open");
        QVERIFY(mic->property("checked").toBool());
        QVERIFY(!cam->property("checked").toBool());
        clickCentre(&m_fixtureWindow, cam);
        QVERIFY(cam->property("checked").toBool());
        clickCentre(&m_fixtureWindow, confirm);
        QCOMPARE(stub.callStub()->moveCalls, 1);
        QCOMPARE(stub.callStub()->lastMoveRoom, room);
        QCOMPARE(stub.callStub()->lastMoveDevice, QStringLiteral("PHONE"));
        QVERIFY(stub.callStub()->lastMoveMicrophone);
        QVERIFY(stub.callStub()->lastMoveCamera);
    }

    void theBannerHidesMoveWhenTheCandidateDisappears()
    {
        QQmlEngine engine;
        StubApp stub;
        const QString room = QStringLiteral("!r:mock.local");
        stub.rtcStub()->count = 2;
        stub.rtcStub()->ownUser = true;
        stub.rtcStub()->ownOtherDevices = {
            otherDeviceCandidate(QStringLiteral("@me:mock.local"),
                                 QStringLiteral("PHONE")),
        };
        QQuickItem *banner = buildBanner(engine, stub, room);
        QVERIFY(banner);
        auto *move = banner->findChild<QQuickItem *>(
            QStringLiteral("roomCallMoveButton"));
        QVERIFY(move && move->property("visible").toBool());

        stub.rtcStub()->ownOtherDevices.clear();
        QVERIFY(QMetaObject::invokeMethod(banner, "refresh"));
        settle();
        QVERIFY2(!move->property("visible").toBool(),
                 "Move stayed offered after the other device left the call");
    }

    void theBannerOffersJoinAnywayAfterAFailedMove()
    {
        QQmlEngine engine;
        StubApp stub;
        const QString room = QStringLiteral("!r:mock.local");
        stub.rtcStub()->count = 2;
        stub.rtcStub()->ownUser = true;
        stub.rtcStub()->ownOtherDevices = {
            otherDeviceCandidate(QStringLiteral("@me:mock.local"),
                                 QStringLiteral("PHONE")),
        };
        stub.callStub()->setHandoff(QStringLiteral("failed"),
                                    QStringLiteral("expired"), true);
        QQuickItem *banner = buildBanner(engine, stub, room);
        QVERIFY(banner);
        banner->setWidth(900);
        auto *failure = banner->findChild<QQuickItem *>(
            QStringLiteral("roomCallHandoffFailure"));
        auto *text = banner->findChild<QQuickItem *>(
            QStringLiteral("roomCallHandoffFailureText"));
        auto *joinAnyway = banner->findChild<QQuickItem *>(
            QStringLiteral("roomCallJoinAnywayButton"));
        QVERIFY(failure && text && joinAnyway);
        QVERIFY2(failure->property("visible").toBool(),
                 "the failed move was not reported in the banner");
        const QString shown = text->property("text").toString();
        QVERIFY2(shown.contains(QStringLiteral("did not answer in time")),
                 qPrintable(QStringLiteral("the failure reason was \"%1\"").arg(shown)));
        QVERIFY2(shown.contains(QStringLiteral("second participant")),
                 "join-anyway did not warn that it creates a second participant");
        QVERIFY2(shown.contains(QStringLiteral("camera off")),
                 "join-anyway did not say it starts muted with the camera off");
        auto *move = banner->findChild<QQuickItem *>(
            QStringLiteral("roomCallMoveButton"));
        QVERIFY2(move && !move->property("visible").toBool(),
                 "the failed state still offered the ordinary Move action");

        m_fixtureWindow.resize(900, 320);
        m_fixtureWindow.show();
        QVERIFY(QTest::qWaitForWindowExposed(&m_fixtureWindow));
        settle(8);
        clickCentre(&m_fixtureWindow, joinAnyway);
        QCOMPARE(stub.callStub()->joinAnywayCalls, 1);
    }

    void theBannerReportsACancelledMoveWithoutJoinAnyway()
    {
        QQmlEngine engine;
        StubApp stub;
        const QString room = QStringLiteral("!r:mock.local");
        stub.rtcStub()->count = 2;
        stub.rtcStub()->ownUser = true;
        stub.rtcStub()->ownOtherDevices = {
            otherDeviceCandidate(QStringLiteral("@me:mock.local"),
                                 QStringLiteral("PHONE")),
        };
        stub.callStub()->setHandoff(
            QStringLiteral("failed"), QStringLiteral("cancelled"), false,
            QStringLiteral("target"), QStringLiteral("!other:mock.local"));
        QQuickItem *banner = buildBanner(engine, stub, room);
        QVERIFY(banner);
        banner->setWidth(900);
        auto *failure = banner->findChild<QQuickItem *>(
            QStringLiteral("roomCallHandoffFailure"));
        QVERIFY(failure);
        QVERIFY2(!failure->property("visible").toBool(),
                 "another room's failure was shown in this room's banner");
        auto *moveOtherRoom = banner->findChild<QQuickItem *>(
            QStringLiteral("roomCallMoveButton"));
        QVERIFY2(moveOtherRoom && moveOtherRoom->property("visible").toBool(),
                 "another room's failure suppressed this room's Move action");

        stub.rtcStub()->ownOtherDevices = {
            otherDeviceCandidate(QStringLiteral("@me:mock.local"),
                                 QStringLiteral("PHONE")),
        };
        stub.callStub()->setHandoff(QStringLiteral("failed"),
                                    QStringLiteral("cancelled"), false);
        QVERIFY(QMetaObject::invokeMethod(banner, "refresh"));
        settle();
        QVERIFY2(failure->property("visible").toBool(),
                 "the cancelled move was not reported in its own room");
        auto *text = banner->findChild<QQuickItem *>(
            QStringLiteral("roomCallHandoffFailureText"));
        auto *joinAnyway = banner->findChild<QQuickItem *>(
            QStringLiteral("roomCallJoinAnywayButton"));
        auto *dismiss = banner->findChild<QQuickItem *>(
            QStringLiteral("roomCallHandoffDismissButton"));
        QVERIFY(text && joinAnyway && dismiss);
        QVERIFY(text->property("text").toString().contains(
            QStringLiteral("Move cancelled")));
        QVERIFY2(!text->property("text").toString().contains(
                     QStringLiteral("second participant")),
                 "a cancelled move still warned about joining anyway");
        QVERIFY2(!joinAnyway->property("visible").toBool(),
                 "join-anyway was offered after a cancellation");

        m_fixtureWindow.resize(900, 320);
        m_fixtureWindow.show();
        QVERIFY(QTest::qWaitForWindowExposed(&m_fixtureWindow));
        settle(8);
        clickCentre(&m_fixtureWindow, dismiss);
        QCOMPARE(stub.callStub()->dismissCalls, 1);
    }

    static CallHandoffControl handoffMoveControl(CallHandoffOp op)
    {
        CallHandoffControl control;
        control.op = op;
        control.handoffId = QStringLiteral("00112233445566778899aabbccddeeff");
        control.roomId = QStringLiteral("!handoff:mock.local");
        control.slotId = QStringLiteral("m.call#room");
        control.sourceDevice = QStringLiteral("SOURCEDEV");
        control.targetDevice = QStringLiteral("TARGETDEV");
        control.sourceMember.protocol = QStringLiteral("stable4143");
        control.sourceMember.memberId = QStringLiteral("source-instance");
        control.targetMember.protocol = QStringLiteral("stable4143");
        control.targetMember.memberId = QStringLiteral("target-instance");
        return control;
    }

    void aFullFakeTransportHandoffMovesOnlyAfterReadyAndComplete()
    {
        FakeHandoffClient client;
        SfuCallController call;
        call.setClient(&client);
        call.setHandoffTrustResolver([](const QString &device) {
            return device == QStringLiteral("OWNDEV")
                || device == QStringLiteral("TARGETDEV");
        });
        call.setMembershipForTest(QStringLiteral("!handoff:mock.local"),
                                  QString());
        call.setCallStateForTest(SfuCallController::State::Connected);
        call.setLocalMediaStateForTest(false, true);
        const quint64 token = 41;
        call.setHandoffQuiesceHookForTest([token] { return token; });

        CallHandoffControl request =
            handoffMoveControl(CallHandoffOp::Request);
        request.sourceDevice = QStringLiteral("OWNDEV");
        client.emitControl(request);
        QCOMPARE(client.begins.size(), 1);
        QCOMPARE(client.begins.first().role, QStringLiteral("source"));
        QCOMPARE(client.begins.first().handoffId, request.handoffId);
        QCOMPARE(client.begins.first().sourceDevice,
                 QStringLiteral("OWNDEV"));
        QCOMPARE(client.begins.first().targetDevice,
                 QStringLiteral("TARGETDEV"));
        QCOMPARE(client.begins.first().sourceMember.memberId,
                 QStringLiteral("source-instance"));
        QCOMPARE(client.begins.first().sourceMember.protocol,
                 QStringLiteral("stable4143"));
        QCOMPARE(client.begins.first().targetMember.memberId,
                 QStringLiteral("target-instance"));
        QCOMPARE(client.begins.first().targetMember.protocol,
                 QStringLiteral("stable4143"));

        QVERIFY(call.handoffPauseActive());
        QVERIFY(call.microphoneMuted());
        QVERIFY(!call.screenSharing());
        QCOMPARE(call.handoffState(), QStringLiteral("moving"));
        QVERIFY(client.sends.isEmpty());

        QVERIFY(call.confirmHandoffQuiescedForTest(token));
        QCOMPARE(client.sends.size(), 1);
        QCOMPARE(int(client.sends.first().op), int(CallHandoffOp::Ready));
        QVERIFY(client.sends.first().microphone);
        QVERIFY(!client.sends.first().camera);
        QCOMPARE(call.handoffState(), QStringLiteral("paused"));
        QVERIFY2(call.handoffState() != QStringLiteral("moved"),
                 "an unacknowledged ready was labelled Moved");
        QVERIFY(call.handoffReadyMayHaveBeenSent());

        client.emitOutcome(101, CallHandoffOp::Ready, true);
        settle();
        QVERIFY(call.microphoneMuted());
        QCOMPARE(call.handoffState(), QStringLiteral("paused"));

        CallHandoffControl complete =
            handoffMoveControl(CallHandoffOp::Complete);
        complete.sourceDevice = QStringLiteral("OWNDEV");
        complete.sourceEpoch = client.sends.first().sourceEpoch;
        client.emitControl(complete);
        QVERIFY(!call.active());
        QVERIFY(!call.handoffPauseActive());
        QVERIFY(!client.finishes.isEmpty());
    }

    void aRejectedSourceRequestFinishesItsBindingAndASecondRequestCanPause()
    {
        FakeHandoffClient client;
        SfuCallController call;
        call.setClient(&client);
        bool trusted = false;
        call.setHandoffTrustResolver(
            [&trusted](const QString &device) {
                return device == QStringLiteral("OWNDEV")
                    || (trusted && device == QStringLiteral("TARGETDEV"));
            });
        call.setMembershipForTest(QStringLiteral("!handoff:mock.local"),
                                  QString());
        call.setCallStateForTest(SfuCallController::State::Connected);
        call.setLocalMediaStateForTest(false, true);
        call.setHandoffQuiesceHookForTest([] { return quint64(41); });

        CallHandoffControl first =
            handoffMoveControl(CallHandoffOp::Request);
        first.sourceDevice = QStringLiteral("OWNDEV");
        client.emitControl(first);
        QCOMPARE(client.sends.size(), 1);
        QCOMPARE(int(client.sends.first().op), int(CallHandoffOp::Reject));
        QCOMPARE(int(client.sends.first().reason),
                 int(CallHandoffReason::Untrusted));
        QVERIFY(client.finishes.contains(first.handoffId));
        QVERIFY(!call.handoffPauseActive());

        trusted = true;
        CallHandoffControl second =
            handoffMoveControl(CallHandoffOp::Request);
        second.handoffId =
            QStringLiteral("11112222333344445555666677778888");
        second.sourceDevice = QStringLiteral("OWNDEV");
        client.emitControl(second);
        QVERIFY(call.confirmHandoffQuiescedForTest(41));
        QCOMPARE(call.handoffState(), QStringLiteral("paused"));
        QCOMPARE(client.begins.size(), 2);
        QCOMPARE(client.begins.last().handoffId, second.handoffId);
        QCOMPARE(int(client.sends.last().op), int(CallHandoffOp::Ready));
        QCOMPARE(client.sends.last().handoffId, second.handoffId);
    }

    void aQuiescenceTimeoutFinishesItsBindingAndASecondRequestCanPause()
    {
        FakeHandoffClient client;
        SfuCallController call;
        call.setClient(&client);
        qint64 now = 1000;
        call.setHandoffClockForTest([&now] { return now; });
        call.setHandoffTrustResolver([](const QString &device) {
            return device == QStringLiteral("OWNDEV")
                || device == QStringLiteral("TARGETDEV");
        });
        call.setMembershipForTest(QStringLiteral("!handoff:mock.local"),
                                  QString());
        call.setCallStateForTest(SfuCallController::State::Connected);
        call.setLocalMediaStateForTest(false, true);
        call.setHandoffQuiesceHookForTest([] { return quint64(7); });

        CallHandoffControl first =
            handoffMoveControl(CallHandoffOp::Request);
        first.sourceDevice = QStringLiteral("OWNDEV");
        client.emitControl(first);
        QCOMPARE(call.handoffState(), QStringLiteral("moving"));

        QSignalSpy changed(&call, &SfuCallController::handoffStateChanged);
        now += 20000;
        QVERIFY(changed.wait(3000));
        settle();
        QCOMPARE(call.handoffState(), QStringLiteral("failed"));
        QVERIFY(client.finishes.contains(first.handoffId));
        QVERIFY(!call.handoffPauseActive());

        CallHandoffControl second =
            handoffMoveControl(CallHandoffOp::Request);
        second.handoffId =
            QStringLiteral("11112222333344445555666677778888");
        second.sourceDevice = QStringLiteral("OWNDEV");
        client.emitControl(second);
        QVERIFY(call.confirmHandoffQuiescedForTest(7));
        QCOMPARE(call.handoffState(), QStringLiteral("paused"));
        QCOMPARE(client.begins.last().handoffId, second.handoffId);
        QCOMPARE(int(client.sends.last().op), int(CallHandoffOp::Ready));
        QCOMPARE(client.sends.last().handoffId, second.handoffId);
    }

    void aPausedSourceCancelledThenRetriedGetsAPromptReject()
    {
        FakeHandoffClient client;
        SfuCallController call;
        call.setClient(&client);
        driveHandoffSourcePaused(client, call, 9);
        const QString firstId = client.sends.last().handoffId;

        CallHandoffControl cancel =
            handoffMoveControl(CallHandoffOp::Cancel);
        cancel.sourceDevice = QStringLiteral("OWNDEV");
        cancel.reason = CallHandoffReason::Cancelled;
        client.emitControl(cancel);
        QVERIFY(client.finishes.contains(firstId));

        CallHandoffControl retry =
            handoffMoveControl(CallHandoffOp::Request);
        retry.handoffId =
            QStringLiteral("22223333444455556666777788889999");
        retry.sourceDevice = QStringLiteral("OWNDEV");
        client.emitControl(retry);
        QCOMPARE(int(client.sends.last().op), int(CallHandoffOp::Reject));
        QCOMPARE(client.sends.last().handoffId, retry.handoffId);
        QCOMPARE(int(client.sends.last().reason),
                 int(CallHandoffReason::Busy));
        QCOMPARE(call.handoffState(), QStringLiteral("paused"));
    }

    void aPausedSourceDeadlineFinishesItsBindingAndARetryGetsAPromptReject()
    {
        FakeHandoffClient client;
        SfuCallController call;
        call.setClient(&client);
        qint64 now = 1000;
        call.setHandoffClockForTest([&now] { return now; });
        driveHandoffSourcePaused(client, call, 9);
        const QString firstId = client.sends.last().handoffId;

        now += 20000;
        QTRY_VERIFY_WITH_TIMEOUT(client.finishes.contains(firstId), 3000);

        CallHandoffControl retry =
            handoffMoveControl(CallHandoffOp::Request);
        retry.handoffId =
            QStringLiteral("22223333444455556666777788889999");
        retry.sourceDevice = QStringLiteral("OWNDEV");
        client.emitControl(retry);
        QCOMPARE(int(client.sends.last().op), int(CallHandoffOp::Reject));
        QCOMPARE(client.sends.last().handoffId, retry.handoffId);
        QCOMPARE(int(client.sends.last().reason),
                 int(CallHandoffReason::Busy));
        QCOMPARE(call.handoffState(), QStringLiteral("paused"));
    }

    void aPausedSourceTrustLossFinishesItsBindingAndARetryGetsAPromptReject()
    {
        FakeHandoffClient client;
        SfuCallController call;
        call.setClient(&client);
        bool trusted = true;
        driveHandoffSourcePaused(client, call, 9);
        call.setHandoffTrustResolver([&trusted](const QString &device) {
            return trusted
                && (device == QStringLiteral("OWNDEV")
                    || device == QStringLiteral("TARGETDEV"));
        });
        const QString firstId = client.sends.last().handoffId;

        trusted = false;
        QTRY_VERIFY_WITH_TIMEOUT(client.finishes.contains(firstId), 3000);

        CallHandoffControl retry =
            handoffMoveControl(CallHandoffOp::Request);
        retry.handoffId =
            QStringLiteral("22223333444455556666777788889999");
        retry.sourceDevice = QStringLiteral("OWNDEV");
        client.emitControl(retry);
        QCOMPARE(int(client.sends.last().op), int(CallHandoffOp::Reject));
        QCOMPARE(client.sends.last().handoffId, retry.handoffId);
        QCOMPARE(int(client.sends.last().reason),
                 int(CallHandoffReason::Busy));
        QCOMPARE(call.handoffState(), QStringLiteral("paused"));
    }

    void aSourceRequestWithARefusedBindingIsNotAccepted()
    {
        FakeHandoffClient client;
        client.beginOk = false;
        SfuCallController call;
        call.setClient(&client);
        call.setHandoffTrustResolver([](const QString &device) {
            return device == QStringLiteral("OWNDEV")
                || device == QStringLiteral("TARGETDEV");
        });
        call.setMembershipForTest(QStringLiteral("!handoff:mock.local"),
                                  QString());
        call.setCallStateForTest(SfuCallController::State::Connected);
        call.setLocalMediaStateForTest(true, true);
        call.setHandoffQuiesceHookForTest([] { return quint64(7); });
        const bool mutedBefore = call.microphoneMuted();
        const bool cameraBefore = call.cameraOn();

        CallHandoffControl request =
            handoffMoveControl(CallHandoffOp::Request);
        request.sourceDevice = QStringLiteral("OWNDEV");
        client.emitControl(request);

        QVERIFY(client.sends.isEmpty());
        QVERIFY(!call.handoffPauseActive());
        QCOMPARE(call.handoffState(), QStringLiteral("idle"));
        QCOMPARE(call.microphoneMuted(), mutedBefore);
        QCOMPARE(call.cameraOn(), cameraBefore);
    }

    void aHandoffCancelledBeforeReadyRestoresMicAndCameraButNotTheShare()
    {
        FakeHandoffClient client;
        SfuCallController call;
        call.setClient(&client);
        call.setHandoffTrustResolver([](const QString &device) {
            return device == QStringLiteral("OWNDEV")
                || device == QStringLiteral("TARGETDEV");
        });
        call.setMembershipForTest(QStringLiteral("!handoff:mock.local"),
                                  QString());
        call.setCallStateForTest(SfuCallController::State::Connected);
        call.setLocalMediaStateForTest(true, true);
        call.setHandoffQuiesceHookForTest([] { return quint64(7); });

        CallHandoffControl request =
            handoffMoveControl(CallHandoffOp::Request);
        request.sourceDevice = QStringLiteral("OWNDEV");
        client.emitControl(request);
        QVERIFY(call.handoffPauseActive());
        QVERIFY(!call.cameraOn());

        CallHandoffControl cancel =
            handoffMoveControl(CallHandoffOp::Cancel);
        cancel.sourceDevice = QStringLiteral("OWNDEV");
        cancel.reason = CallHandoffReason::Cancelled;
        client.emitControl(cancel);

        QVERIFY(!call.handoffPauseActive());
        QVERIFY(!call.microphoneMuted());
        QVERIFY(call.cameraOn());
        QVERIFY2(!call.screenSharing(),
                 "a screen share was restarted by a failed handoff");
        QCOMPARE(call.handoffState(), QStringLiteral("failed"));
        for (const CallHandoffCommand &sent : client.sends)
            QVERIFY(int(sent.op) != int(CallHandoffOp::Ready));
    }

    void anUnverifiedTargetIsRejectedWithoutPausingTheSource()
    {
        FakeHandoffClient client;
        SfuCallController call;
        call.setClient(&client);
        call.setHandoffTrustResolver([](const QString &device) {
            return device == QStringLiteral("OWNDEV");
        });
        call.setMembershipForTest(QStringLiteral("!handoff:mock.local"),
                                  QString());
        call.setCallStateForTest(SfuCallController::State::Connected);
        call.setLocalMediaStateForTest(true, false);

        CallHandoffControl request =
            handoffMoveControl(CallHandoffOp::Request);
        request.sourceDevice = QStringLiteral("OWNDEV");
        client.emitControl(request);

        QCOMPARE(client.sends.size(), 1);
        QCOMPARE(int(client.sends.first().op), int(CallHandoffOp::Reject));
        QCOMPARE(int(client.sends.first().reason),
                 int(CallHandoffReason::Untrusted));
        QVERIFY(!call.handoffPauseActive());
        QVERIFY(!call.microphoneMuted());
        QVERIFY(call.cameraOn());
    }

    static RtcParticipant handoffParticipant(const QString &device,
                                             const QString &memberId,
                                             bool ownDevice, qint64 joined)
    {
        RtcParticipant participant;
        participant.userId = QStringLiteral("@me:mock.local");
        participant.deviceId = device;
        participant.protocolMemberId = memberId;
        participant.rtcIdentity = memberId;
        participant.wireFormat = QStringLiteral("rtc");
        participant.joinedAtMs = joined;
        participant.expiresAtMs =
            QDateTime::currentMSecsSinceEpoch() + 3600000;
        participant.encrypted = true;
        participant.authenticated = true;
        participant.ownUser = true;
        participant.ownDevice = ownDevice;
        participant.displayName = device;
        return participant;
    }

    static RtcSessionData handoffSession(
        const QString &room, const QVector<RtcParticipant> &people)
    {
        RtcSessionData session;
        session.roomId = room;
        session.participants = people;
        return session;
    }

    void seedHandoffTargetRoom(FakeHandoffClient &client,
                               RtcController &rtc,
                               const QString &room)
    {
        rtc.setClient(&client);
        rtc.setCurrentRoom(room, true);
        rtc.refresh(room);
        Q_EMIT client.rtcSessionReceived(
            client.lastReadOp,
            handoffSession(room,
                           { handoffParticipant(QStringLiteral("SOURCEDEV"),
                                                QStringLiteral("source-instance"),
                                                false, 1000) }));
        const QVariantList candidates = rtc.ownOtherDeviceCandidates(room);
        QCOMPARE(candidates.size(), 1);
    }

    void theTargetNeverPublishesBeforeReadyAndMovesAfterIt()
    {
        FakeHandoffClient client;
        RtcController rtc;
        SfuCallController call;
        call.setClient(&client);
        call.setRtcController(&rtc);
        call.setHandoffTrustResolver([](const QString &device) {
            return device == QStringLiteral("OWNDEV")
                || device == QStringLiteral("SOURCEDEV");
        });
        rtc.setDeviceTrustResolver(
            [](const QString &, const QString &device) {
                return device == QStringLiteral("SOURCEDEV");
            });
        const QString room = QStringLiteral("!handoff:mock.local");
        seedHandoffTargetRoom(client, rtc, room);
        QString joinedRoom;
        bool joinedMic = false;
        bool joinedCamera = true;
        call.setHandoffJoinHookForTest(
            [&](const QString &r, bool microphone, bool camera) {
                joinedRoom = r;
                joinedMic = microphone;
                joinedCamera = camera;
                return true;
            });

        QVERIFY(call.moveCallHere(room, QStringLiteral("SOURCEDEV"), true,
                                  false));
        QCOMPARE(joinedRoom, room);
        QVERIFY(joinedMic);
        QVERIFY(!joinedCamera);
        QVERIFY(call.handoffTargetFenceHeld());
        QVERIFY(call.microphoneMuted());
        QCOMPARE(call.handoffState(), QStringLiteral("joining"));
        QVERIFY(client.sends.isEmpty());

        rtc.refresh(room);
        Q_EMIT client.rtcSessionReceived(
            client.lastReadOp,
            handoffSession(room,
                           { handoffParticipant(QStringLiteral("SOURCEDEV"),
                                                QStringLiteral("source-instance"),
                                                false, 1000),
                             handoffParticipant(QStringLiteral("OWNDEV"),
                                                QStringLiteral("target-instance"),
                                                true, 2000) }));
        settle();
        QCOMPARE(call.handoffState(), QStringLiteral("waiting"));
        QCOMPARE(client.sends.size(), 1);
        QCOMPARE(int(client.sends.first().op), int(CallHandoffOp::Request));
        QVERIFY(call.microphoneMuted());
        QVERIFY2(call.handoffState() != QStringLiteral("moved"),
                 "the target claimed Moved before any ready arrived");

        CallHandoffControl ready = handoffMoveControl(CallHandoffOp::Ready);
        ready.handoffId = client.sends.last().handoffId;
        ready.targetDevice = QStringLiteral("OWNDEV");
        ready.sourceEpoch = QStringLiteral("ffeeddccbbaa99887766554433221100");
        ready.hasPreviousIntent = true;
        ready.microphone = true;
        ready.camera = true;
        client.emitControl(ready);
        QCOMPARE(call.handoffState(), QStringLiteral("moving"));
        QVERIFY(call.microphoneMuted());
        QVERIFY(call.handoffTargetFenceHeld());

        call.setCallStateForTest(SfuCallController::State::Connecting);
        QVERIFY(QMetaObject::invokeMethod(
            &call, "onSfuJoined", Qt::DirectConnection,
            Q_ARG(QString, QStringLiteral("@me:mock.local:OWNDEV")),
            Q_ARG(QVariantList, QVariantList()),
            Q_ARG(QVariantList, QVariantList()),
            Q_ARG(QByteArray, QByteArray())));
        settle();
        QCOMPARE(call.handoffState(), QStringLiteral("moved"));
        QVERIFY(!call.microphoneMuted());
        QVERIFY2(!call.cameraOn(),
                 "the camera was enabled without a local camera choice");
        QCOMPARE(client.sends.size(), 2);
        QCOMPARE(int(client.sends.last().op), int(CallHandoffOp::Complete));
        QCOMPARE(client.sends.last().sourceEpoch, ready.sourceEpoch);
    }

    void aMoveCallHereWithTwoLiveSourceInstancesTargetsTheNewest()
    {
        FakeHandoffClient client;
        RtcController rtc;
        SfuCallController call;
        call.setClient(&client);
        call.setRtcController(&rtc);
        call.setHandoffTrustResolver([](const QString &device) {
            return device == QStringLiteral("OWNDEV")
                || device == QStringLiteral("SOURCEDEV");
        });
        rtc.setDeviceTrustResolver(
            [](const QString &, const QString &device) {
                return device == QStringLiteral("SOURCEDEV");
            });
        const QString room = QStringLiteral("!handoff:mock.local");
        rtc.setClient(&client);
        rtc.setCurrentRoom(room, true);
        rtc.refresh(room);
        Q_EMIT client.rtcSessionReceived(
            client.lastReadOp,
            handoffSession(room,
                           { handoffParticipant(QStringLiteral("SOURCEDEV"),
                                                QStringLiteral("old-instance"),
                                                false, 1000),
                             handoffParticipant(QStringLiteral("SOURCEDEV"),
                                                QStringLiteral("new-instance"),
                                                false, 2000) }));
        QCOMPARE(rtc.ownOtherDeviceCandidates(room).size(), 2);
        call.setHandoffJoinHookForTest(
            [](const QString &, bool, bool) { return true; });

        QVERIFY(call.moveCallHere(room, QStringLiteral("SOURCEDEV"), true,
                                  false));
        rtc.refresh(room);
        Q_EMIT client.rtcSessionReceived(
            client.lastReadOp,
            handoffSession(room,
                           { handoffParticipant(QStringLiteral("SOURCEDEV"),
                                                QStringLiteral("new-instance"),
                                                false, 2000),
                             handoffParticipant(QStringLiteral("OWNDEV"),
                                                QStringLiteral("target-instance"),
                                                true, 3000) }));
        settle();
        QCOMPARE(call.handoffState(), QStringLiteral("waiting"));
        QCOMPARE(client.sends.size(), 1);
        QCOMPARE(int(client.sends.first().op), int(CallHandoffOp::Request));
        QCOMPARE(client.sends.first().sourceMember.memberId,
                 QStringLiteral("new-instance"));
        QCOMPARE(client.sends.first().sourceMember.joinedAtMs, qint64(2000));
    }

    void aTargetMoveTimesOutAndOffersJoinAnywayMuted()
    {
        FakeHandoffClient client;
        RtcController rtc;
        SfuCallController call;
        call.setClient(&client);
        call.setRtcController(&rtc);
        call.setHandoffTrustResolver([](const QString &device) {
            return device == QStringLiteral("OWNDEV")
                || device == QStringLiteral("SOURCEDEV");
        });
        rtc.setDeviceTrustResolver(
            [](const QString &, const QString &) { return true; });
        const QString room = QStringLiteral("!handoff:mock.local");
        seedHandoffTargetRoom(client, rtc, room);
        qint64 now = 1000;
        call.setHandoffClockForTest([&now] { return now; });
        QString joinedRoom;
        bool joinedMic = true;
        bool joinedCamera = true;
        call.setHandoffJoinHookForTest(
            [&](const QString &r, bool microphone, bool camera) {
                joinedRoom = r;
                joinedMic = microphone;
                joinedCamera = camera;
                return true;
            });
        QVERIFY(call.moveCallHere(room, QStringLiteral("SOURCEDEV"), true,
                                  false));
        rtc.refresh(room);
        Q_EMIT client.rtcSessionReceived(
            client.lastReadOp,
            handoffSession(room,
                           { handoffParticipant(QStringLiteral("SOURCEDEV"),
                                                QStringLiteral("source-instance"),
                                                false, 1000),
                             handoffParticipant(QStringLiteral("OWNDEV"),
                                                QStringLiteral("target-instance"),
                                                true, 2000) }));
        settle();
        QCOMPARE(call.handoffState(), QStringLiteral("waiting"));

        QSignalSpy failed(&call, &SfuCallController::handoffStateChanged);
        now += 60000;
        QVERIFY(failed.wait(3000));
        settle();
        QCOMPARE(call.handoffState(), QStringLiteral("failed"));
        QCOMPARE(call.handoffReason(), QStringLiteral("expired"));
        QVERIFY(call.microphoneMuted());
        QVERIFY(!call.cameraOn());
        QVERIFY(call.handoffJoinAnywayAvailable());

        call.joinHereAnyway();
        QCOMPARE(joinedRoom, room);
        QVERIFY(!joinedMic);
        QVERIFY(!joinedCamera);
        QVERIFY(call.microphoneMuted());
        QVERIFY(!call.cameraOn());
        QCOMPARE(call.handoffState(), QStringLiteral("idle"));
    }

    void appControllerHandoffTrustFlipsCandidateAndAllowsMove()
    {
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(),
                            &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));

        FakeHandoffClient client;
        SfuCallController *call = controller.groupCall();
        RtcController *rtc = controller.rtc();
        call->setClient(&client);
        rtc->setClient(&client);
        call->setHandoffJoinHookForTest(
            [](const QString &, bool, bool) { return true; });

        const QString room = QStringLiteral("!handoff:mock.local");
        controller.openRoom(room);
        rtc->setCurrentRoom(room, true);
        rtc->refresh(room);
        Q_EMIT client.rtcSessionReceived(
            client.lastReadOp,
            handoffSession(room,
                           { handoffParticipant(QStringLiteral("SOURCEDEV"),
                                                QStringLiteral("source-instance"),
                                                false, 1000) }));
        settle();

        const auto firstCandidateTrusted = [&rtc, &room] {
            const QVariantList rows = rtc->ownOtherDeviceCandidates(room);
            if (rows.size() != 1)
                return false;
            return rows.first().toMap()
                .value(QStringLiteral("trusted")).toBool();
        };
        QVERIFY(!firstCandidateTrusted());
        QVERIFY(!call->moveCallHere(room, QStringLiteral("SOURCEDEV"), true,
                                     false));

        QSignalSpy sessionSpy(rtc, &RtcController::sessionChanged);
        const auto sawRoomSessionChanged = [&sessionSpy, &room] {
            for (const QList<QVariant> &args : sessionSpy) {
                if (args.at(0).toString() == room)
                    return true;
            }
            return false;
        };
        sessionSpy.clear();
        controller.crypto()->noteOwnDeviceTrustListRequest();
        controller.crypto()->applyOwnDeviceTrustList(
            true,
            { QVariantMap{
                  {QStringLiteral("deviceId"), QStringLiteral("SOURCEDEV")},
                  {QStringLiteral("hasCryptoIdentity"), true},
                  {QStringLiteral("crossSigned"), true}},
              QVariantMap{
                  {QStringLiteral("deviceId"), QStringLiteral("OWNDEV")},
                  {QStringLiteral("hasCryptoIdentity"), true},
                  {QStringLiteral("crossSigned"), true}} });
        settle();
        QVERIFY2(sawRoomSessionChanged(),
                 "applying trust must re-evaluate the banner without a new "
                 "participant row");
        QVERIFY(firstCandidateTrusted());
        QVERIFY(call->moveCallHere(room, QStringLiteral("SOURCEDEV"), true,
                                    false));
        QCOMPARE(call->handoffState(), QStringLiteral("joining"));

        sessionSpy.clear();
        controller.crypto()->clearOwnDeviceTrust();
        settle();
        QVERIFY(!firstCandidateTrusted());
        QVERIFY2(sawRoomSessionChanged(),
                 "clearing trust must re-evaluate the banner");
        QVERIFY2(!controller.crypto()->noteOwnDeviceTrustListRequest(),
                 "clearing trust must re-attempt the device-list fetch");

        const QVariantList trustRows{
            QVariantMap{
                {QStringLiteral("deviceId"), QStringLiteral("SOURCEDEV")},
                {QStringLiteral("hasCryptoIdentity"), true},
                {QStringLiteral("crossSigned"), true}},
            QVariantMap{
                {QStringLiteral("deviceId"), QStringLiteral("OWNDEV")},
                {QStringLiteral("hasCryptoIdentity"), true},
                {QStringLiteral("crossSigned"), true}}};
        controller.crypto()->applyOwnDeviceTrustList(true, trustRows);
        controller.crypto()->applyOwnDeviceTrustList(true, trustRows);
        settle();
        QVERIFY(firstCandidateTrusted());
        controller.crypto()->retireOwnDeviceTrust();
        settle();
        QVERIFY2(controller.crypto()->noteOwnDeviceTrustListRequest(),
                 "retiring trust must leave no device-list request in "
                 "flight");
    }

    void aPausedSourceCanReverseTheMove()
    {
        FakeHandoffClient client;
        SfuCallController call;
        call.setClient(&client);
        call.setHandoffTrustResolver([](const QString &device) {
            return device == QStringLiteral("OWNDEV")
                || device == QStringLiteral("TARGETDEV");
        });
        call.setMembershipForTest(QStringLiteral("!handoff:mock.local"),
                                  QString());
        call.setCallStateForTest(SfuCallController::State::Connected);
        call.setLocalMediaStateForTest(false, false);
        call.setHandoffQuiesceHookForTest([] { return quint64(9); });

        CallHandoffControl request =
            handoffMoveControl(CallHandoffOp::Request);
        request.sourceDevice = QStringLiteral("OWNDEV");
        client.emitControl(request);
        QVERIFY(call.confirmHandoffQuiescedForTest(9));
        QCOMPARE(call.handoffState(), QStringLiteral("paused"));
        QVERIFY(call.microphoneMuted());

        QVERIFY(call.moveCallBackHere(true, false));
        QVERIFY(call.microphoneMuted());
        QVERIFY2(call.handoffState() != QStringLiteral("moved"),
                 "the reverse move claimed Moved before any ready arrived");
        QCOMPARE(call.handoffState(), QStringLiteral("waiting"));
        QCOMPARE(client.sends.size(), 2);
        QCOMPARE(int(client.sends.last().op), int(CallHandoffOp::Request));
        QCOMPARE(client.sends.last().role, QStringLiteral("target"));

        CallHandoffControl ready = handoffMoveControl(CallHandoffOp::Ready);
        ready.handoffId = client.sends.last().handoffId;
        ready.sourceMember = handoffMoveControl(CallHandoffOp::Request).targetMember;
        ready.targetMember = handoffMoveControl(CallHandoffOp::Request).sourceMember;
        ready.sourceDevice = QStringLiteral("TARGETDEV");
        ready.targetDevice = QStringLiteral("OWNDEV");
        ready.sourceEpoch = QStringLiteral("ffeeddccbbaa99887766554433221100");
        ready.hasPreviousIntent = true;
        ready.microphone = true;
        ready.camera = false;
        client.emitControl(ready);
        settle();
        QVERIFY2(!call.handoffTargetFenceHeld(),
                 "the reverse fence stayed held after a valid ready");
        QCOMPARE(call.handoffState(), QStringLiteral("moved"));
        QVERIFY(!call.microphoneMuted());
        QCOMPARE(int(client.sends.last().op), int(CallHandoffOp::Complete));
        QVERIFY(call.active());
    }

    void driveHandoffSourcePaused(FakeHandoffClient &client,
                                  SfuCallController &call, quint64 token)
    {
        call.setHandoffTrustResolver([](const QString &device) {
            return device == QStringLiteral("OWNDEV")
                || device == QStringLiteral("TARGETDEV");
        });
        call.setMembershipForTest(QStringLiteral("!handoff:mock.local"),
                                  QString());
        call.setCallStateForTest(SfuCallController::State::Connected);
        call.setLocalMediaStateForTest(false, false);
        call.setHandoffQuiesceHookForTest([token] { return token; });
        CallHandoffControl request =
            handoffMoveControl(CallHandoffOp::Request);
        request.sourceDevice = QStringLiteral("OWNDEV");
        client.emitControl(request);
        QVERIFY(call.confirmHandoffQuiescedForTest(token));
        QCOMPARE(call.handoffState(), QStringLiteral("paused"));
    }

    void aReverseMoveTimeoutRestoresThePausedSource()
    {
        FakeHandoffClient client;
        SfuCallController call;
        call.setClient(&client);
        qint64 now = 1000;
        call.setHandoffClockForTest([&now] { return now; });
        driveHandoffSourcePaused(client, call, 9);

        QVERIFY(call.moveCallBackHere(true, false));
        QCOMPARE(call.handoffState(), QStringLiteral("waiting"));
        QVERIFY(call.microphoneMuted());

        QSignalSpy changed(&call, &SfuCallController::handoffStateChanged);
        now += 60000;
        QVERIFY(changed.wait(3000));
        settle();
        QVERIFY2(call.active(), "a timed-out reverse move left the call");
        QVERIFY(call.microphoneMuted());
        QVERIFY(!call.cameraOn());
        QCOMPARE(call.handoffState(), QStringLiteral("paused"));
        QCOMPARE(call.handoffRole(), QStringLiteral("source"));
        QVERIFY(!call.handoffJoinAnywayAvailable());

        call.leave();
        QVERIFY(!call.active());
    }

    void aReverseMoveCancelledWhileWaitingRestoresThePausedSource()
    {
        FakeHandoffClient client;
        SfuCallController call;
        call.setClient(&client);
        driveHandoffSourcePaused(client, call, 9);

        QVERIFY(call.moveCallBackHere(true, false));
        QCOMPARE(call.handoffState(), QStringLiteral("waiting"));
        QVERIFY(call.microphoneMuted());

        call.cancelHandoff();
        settle();
        QVERIFY2(call.active(), "cancelling a reverse move left the call");
        QVERIFY(call.microphoneMuted());
        QVERIFY(!call.cameraOn());
        QCOMPARE(call.handoffState(), QStringLiteral("paused"));

        call.leave();
        QVERIFY(!call.active());
    }

    void anUntrustedMoveCandidateFailsWithRoomAndReason()
    {
        FakeHandoffClient client;
        RtcController rtc;
        SfuCallController call;
        call.setClient(&client);
        call.setRtcController(&rtc);
        call.setHandoffTrustResolver([](const QString &device) {
            return device == QStringLiteral("OWNDEV");
        });
        rtc.setDeviceTrustResolver(
            [](const QString &, const QString &) { return true; });
        const QString room = QStringLiteral("!handoff:mock.local");
        seedHandoffTargetRoom(client, rtc, room);
        int joins = 0;
        call.setHandoffJoinHookForTest(
            [&](const QString &, bool, bool) {
                ++joins;
                return true;
            });

        QVERIFY(!call.moveCallHere(room, QStringLiteral("SOURCEDEV"), true,
                                   false));
        QCOMPARE(joins, 0);
        QCOMPARE(call.handoffState(), QStringLiteral("failed"));
        QCOMPARE(call.handoffReason(), QStringLiteral("untrusted"));
        QCOMPARE(call.handoffRoom(), room);
        QVERIFY(!call.handoffJoinAnywayAvailable());
        QVERIFY(!call.microphoneMuted());
        QVERIFY(client.sends.isEmpty());
    }

    void aSecondUntrustedFailureInAnotherRoomEmitsHandoffStateChanged()
    {
        FakeHandoffClient client;
        RtcController rtc;
        SfuCallController call;
        call.setClient(&client);
        call.setRtcController(&rtc);
        call.setHandoffTrustResolver([](const QString &device) {
            return device == QStringLiteral("OWNDEV");
        });
        rtc.setDeviceTrustResolver(
            [](const QString &, const QString &) { return true; });
        call.setHandoffJoinHookForTest(
            [](const QString &, bool, bool) { return true; });

        const QString roomA = QStringLiteral("!handoff-a:mock.local");
        const QString roomB = QStringLiteral("!handoff-b:mock.local");
        seedHandoffTargetRoom(client, rtc, roomA);
        QVERIFY(!call.moveCallHere(roomA, QStringLiteral("SOURCEDEV"), true,
                                   false));
        QCOMPARE(call.handoffRoom(), roomA);
        QCOMPARE(call.handoffState(), QStringLiteral("failed"));

        QSignalSpy changed(&call, &SfuCallController::handoffStateChanged);
        seedHandoffTargetRoom(client, rtc, roomB);
        QVERIFY(!call.moveCallHere(roomB, QStringLiteral("SOURCEDEV"), true,
                                   false));
        QVERIFY2(changed.count() > 0,
                 "the second room's failure never emitted handoffStateChanged");
        QCOMPARE(call.handoffRoom(), roomB);
        QCOMPARE(call.handoffReason(), QStringLiteral("untrusted"));
    }

    QQuickItem *buildHandoffStage(QQmlApplicationEngine &engine, QObject &app)
    {
        engine.rootContext()->setContextProperty(
            QStringLiteral("app"), &app);
        QSignalSpy createdSpy(&engine,
                              &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"),
                              QStringLiteral("CallStage"));
        if (createdSpy.isEmpty())
            createdSpy.wait(5000);
        if (createdSpy.isEmpty())
            return nullptr;
        auto *root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        if (root) {
            root->setParentItem(m_fixtureWindow.contentItem());
            root->setWidth(900);
            root->setHeight(620);
        }
        return root;
    }

    void showHandoffStageWindow()
    {
        m_fixtureWindow.resize(900, 620);
        m_fixtureWindow.show();
        QVERIFY(QTest::qWaitForWindowExposed(&m_fixtureWindow));
        settle(8);
    }

    void driveHandoffTargetToReady(FakeHandoffClient &client,
                                   RtcController &rtc,
                                   SfuCallController &call)
    {
        call.setHandoffTrustResolver([](const QString &device) {
            return device == QStringLiteral("OWNDEV")
                || device == QStringLiteral("SOURCEDEV");
        });
        rtc.setDeviceTrustResolver(
            [](const QString &, const QString &device) {
                return device == QStringLiteral("SOURCEDEV");
            });
        const QString room = QStringLiteral("!handoff:mock.local");
        seedHandoffTargetRoom(client, rtc, room);
        call.setHandoffJoinHookForTest(
            [](const QString &, bool, bool) { return true; });
        QVERIFY(call.moveCallHere(room, QStringLiteral("SOURCEDEV"), true,
                                  false));
        rtc.refresh(room);
        Q_EMIT client.rtcSessionReceived(
            client.lastReadOp,
            handoffSession(room,
                           { handoffParticipant(QStringLiteral("SOURCEDEV"),
                                                QStringLiteral("source-instance"),
                                                false, 1000),
                             handoffParticipant(QStringLiteral("OWNDEV"),
                                                QStringLiteral("target-instance"),
                                                true, 2000) }));
        settle();
        QCOMPARE(call.handoffState(), QStringLiteral("waiting"));
        CallHandoffControl ready = handoffMoveControl(CallHandoffOp::Ready);
        ready.handoffId = client.sends.last().handoffId;
        ready.targetDevice = QStringLiteral("OWNDEV");
        ready.sourceEpoch = QStringLiteral("ffeeddccbbaa99887766554433221100");
        ready.hasPreviousIntent = true;
        ready.microphone = true;
        ready.camera = true;
        client.emitControl(ready);
        QCOMPARE(call.handoffState(), QStringLiteral("moving"));
    }

    void theStageShowsPausedSourceControlsAndLeaveEndsTheCall()
    {
        FakeHandoffClient client;
        SfuCallController call;
        call.setClient(&client);
        driveHandoffSourcePaused(client, call, 9);
        StubRtc rtc;
        HandoffStageApp app(&call, &rtc);
        QQmlApplicationEngine engine;
        QQuickItem *stage = buildHandoffStage(engine, app);
        QVERIFY2(stage, "CallStage did not load over the handoff fixture");
        showHandoffStageWindow();
        auto *notice = stage->findChild<QQuickItem *>(
            QStringLiteral("callHandoffNotice"));
        auto *text = stage->findChild<QQuickItem *>(
            QStringLiteral("callHandoffNoticeText"));
        auto *leave = stage->findChild<QQuickItem *>(
            QStringLiteral("callHandoffLeaveButton"));
        auto *reverse = stage->findChild<QQuickItem *>(
            QStringLiteral("callHandoffReverseButton"));
        auto *mic = stage->findChild<QQuickItem *>(
            QStringLiteral("callHandoffReverseMicrophoneButton"));
        auto *cam = stage->findChild<QQuickItem *>(
            QStringLiteral("callHandoffReverseCameraButton"));
        QVERIFY(notice && text && leave && reverse && mic && cam);
        QVERIFY2(notice->property("visible").toBool(),
                 "the paused notice did not show");
        QVERIFY(text->property("text").toString().contains(
            QStringLiteral("Paused for move")));
        QVERIFY(leave->property("visible").toBool());
        QVERIFY(reverse->property("visible").toBool());
        QVERIFY(mic->property("checked").toBool());
        QVERIFY(!cam->property("checked").toBool());

        clickCentre(&m_fixtureWindow, leave);
        QVERIFY2(!call.active(), "Leave here did not end the paused call");
    }

    void theStageReverseButtonStartsTheMoveBack()
    {
        FakeHandoffClient client;
        SfuCallController call;
        call.setClient(&client);
        driveHandoffSourcePaused(client, call, 9);
        StubRtc rtc;
        HandoffStageApp app(&call, &rtc);
        QQmlApplicationEngine engine;
        QQuickItem *stage = buildHandoffStage(engine, app);
        QVERIFY(stage);
        showHandoffStageWindow();
        auto *cam = stage->findChild<QQuickItem *>(
            QStringLiteral("callHandoffReverseCameraButton"));
        auto *reverse = stage->findChild<QQuickItem *>(
            QStringLiteral("callHandoffReverseButton"));
        QVERIFY(cam && reverse);
        clickCentre(&m_fixtureWindow, cam);
        QVERIFY(cam->property("checked").toBool());
        clickCentre(&m_fixtureWindow, reverse);
        settle();
        QCOMPARE(call.handoffState(), QStringLiteral("waiting"));
        QVERIFY(call.microphoneMuted());
        QCOMPARE(int(client.sends.last().op), int(CallHandoffOp::Request));
        QCOMPARE(client.sends.last().role, QStringLiteral("target"));
        QVERIFY(client.sends.last().microphone);
        QVERIFY(client.sends.last().camera);
    }

    void theStageTargetMovingNoticeCancelsTheMove()
    {
        FakeHandoffClient client;
        RtcController rtc;
        SfuCallController call;
        call.setClient(&client);
        call.setRtcController(&rtc);
        driveHandoffTargetToReady(client, rtc, call);
        HandoffStageApp app(&call, &rtc);
        QQmlApplicationEngine engine;
        QQuickItem *stage = buildHandoffStage(engine, app);
        QVERIFY(stage);
        showHandoffStageWindow();
        auto *text = stage->findChild<QQuickItem *>(
            QStringLiteral("callHandoffNoticeText"));
        auto *cancel = stage->findChild<QQuickItem *>(
            QStringLiteral("callHandoffCancelButton"));
        QVERIFY(text && cancel);
        QVERIFY(text->property("text").toString().contains(
            QStringLiteral("Moving the call to this device")));
        QVERIFY(cancel->property("visible").toBool());
        QCOMPARE(call.handoffState(), QStringLiteral("moving"));

        clickCentre(&m_fixtureWindow, cancel);
        settle();
        QCOMPARE(call.handoffState(), QStringLiteral("failed"));
        QCOMPARE(call.handoffReason(), QStringLiteral("cancelled"));
        QVERIFY(text->property("text").toString().contains(
            QStringLiteral("The call move did not finish.")));
    }

    void theStageFailedNoticeDismisses()
    {
        FakeHandoffClient client;
        SfuCallController call;
        call.setClient(&client);
        call.setHandoffTrustResolver([](const QString &device) {
            return device == QStringLiteral("OWNDEV")
                || device == QStringLiteral("TARGETDEV");
        });
        call.setMembershipForTest(QStringLiteral("!handoff:mock.local"),
                                  QString());
        call.setCallStateForTest(SfuCallController::State::Connected);
        call.setLocalMediaStateForTest(true, false);
        call.setHandoffQuiesceHookForTest([] { return quint64(7); });
        CallHandoffControl request =
            handoffMoveControl(CallHandoffOp::Request);
        request.sourceDevice = QStringLiteral("OWNDEV");
        client.emitControl(request);
        CallHandoffControl cancel =
            handoffMoveControl(CallHandoffOp::Cancel);
        cancel.sourceDevice = QStringLiteral("OWNDEV");
        cancel.reason = CallHandoffReason::Cancelled;
        client.emitControl(cancel);
        QCOMPARE(call.handoffState(), QStringLiteral("failed"));
        QVERIFY(call.cameraOn());

        StubRtc rtc;
        HandoffStageApp app(&call, &rtc);
        QQmlApplicationEngine engine;
        QQuickItem *stage = buildHandoffStage(engine, app);
        QVERIFY(stage);
        showHandoffStageWindow();
        auto *notice = stage->findChild<QQuickItem *>(
            QStringLiteral("callHandoffNotice"));
        auto *text = stage->findChild<QQuickItem *>(
            QStringLiteral("callHandoffNoticeText"));
        auto *dismiss = stage->findChild<QQuickItem *>(
            QStringLiteral("callHandoffDismissButton"));
        QVERIFY(notice && text && dismiss);
        QVERIFY(notice->property("visible").toBool());
        QCOMPARE(text->property("text").toString(),
                 QStringLiteral("The call move did not finish."));
        clickCentre(&m_fixtureWindow, dismiss);
        settle();
        QCOMPARE(call.handoffState(), QStringLiteral("idle"));
        QVERIFY2(!notice->property("visible").toBool(),
                 "the dismissed failure stayed on the stage");
    }

    void theStageMovedTargetNoticeDismisses()
    {
        FakeHandoffClient client;
        RtcController rtc;
        SfuCallController call;
        call.setClient(&client);
        call.setRtcController(&rtc);
        driveHandoffTargetToReady(client, rtc, call);
        call.setCallStateForTest(SfuCallController::State::Connecting);
        QVERIFY(QMetaObject::invokeMethod(
            &call, "onSfuJoined", Qt::DirectConnection,
            Q_ARG(QString, QStringLiteral("@me:mock.local:OWNDEV")),
            Q_ARG(QVariantList, QVariantList()),
            Q_ARG(QVariantList, QVariantList()),
            Q_ARG(QByteArray, QByteArray())));
        settle();
        QCOMPARE(call.handoffState(), QStringLiteral("moved"));

        HandoffStageApp app(&call, &rtc);
        QQmlApplicationEngine engine;
        QQuickItem *stage = buildHandoffStage(engine, app);
        QVERIFY(stage);
        showHandoffStageWindow();
        auto *notice = stage->findChild<QQuickItem *>(
            QStringLiteral("callHandoffNotice"));
        auto *text = stage->findChild<QQuickItem *>(
            QStringLiteral("callHandoffNoticeText"));
        auto *dismiss = stage->findChild<QQuickItem *>(
            QStringLiteral("callHandoffMovedDismissButton"));
        QVERIFY(notice && text && dismiss);
        QVERIFY(notice->property("visible").toBool());
        QCOMPARE(text->property("text").toString(),
                 QStringLiteral("Call moved to this device."));
        clickCentre(&m_fixtureWindow, dismiss);
        settle();
        QVERIFY2(!notice->property("visible").toBool(),
                 "the moved notice stayed after dismissing it");
        QCOMPARE(call.handoffState(), QStringLiteral("moved"));
    }

    void theSiblingJoinSurfacesAskTheControllerToo()
    {
        for (const auto *file : { QML_DIR "/CallEventDelegate.qml",
                                  QML_DIR "/RoomCallGlyph.qml",
                                  QML_DIR "/RoomCallBanner.qml" }) {
            const QString src = read(QString::fromUtf8(file));
            QVERIFY2(!src.isEmpty(), file);
            QString code = src;
            code.remove(QRegularExpression(QStringLiteral("(?m)^\\s*//.*$")));
            code.remove(QRegularExpression(QStringLiteral("(?m)^\\s*///.*$")));
            QVERIFY2(!code.contains(QStringLiteral("ownDeviceInSession(")),
                     qPrintable(QStringLiteral(
                         "%1 still decides whether this device is in the call "
                         "from room state, so a membership left behind by a "
                         "previous process hides its Join").arg(
                         QString::fromUtf8(file))));
        }
    }

    void theCallPanelSitsAboveTheTimelineRatherThanReplacingIt()
    {
        const QString pane =
            normalized(code(read(QStringLiteral(QML_DIR "/TimelinePane.qml"))));
        QVERIFY(!pane.isEmpty());
        QVERIFY(pane.contains(QStringLiteral("objectName: \"timelineCallStageHost\"")));
        QVERIFY2(pane.contains(QStringLiteral(
                     "readonly property bool callStageOwnsColumn: "
                     "app.groupCall.active && app.groupCall.roomId === "
                     "pane.roomId")),
                 "TimelinePane has no single call-stage ownership condition");
        QVERIFY2(pane.contains(QStringLiteral("active: root.callStageOwnsColumn")),
                 "the call stage host does not read the ownership condition");
        QVERIFY2(pane.contains(QStringLiteral(
                     "Layout.preferredHeight: active ? root.callPanelHeight "
                     ": 0")),
                 "the call panel does not take a bounded height");
        QVERIFY2(!pane.contains(QStringLiteral("Layout.fillHeight: active")),
                 "the call stage host is fighting the timeline for the column "
                 "again");
        QVERIFY2(!pane.contains(QStringLiteral("visible: !root.callStageOwnsColumn")),
                 "the timeline still stands down for the call");
        QVERIFY2(!pane.contains(QStringLiteral(
                     "visible: pane.roomId !== \"\" && "
                     "!root.callStageOwnsColumn")),
                 "the composer still stands down for the call");
    }

    void theCallPanelDividerCommitsOnTheFallingEdgeOfTheDrag()
    {
        const QString raw = read(QStringLiteral(QML_DIR "/TimelinePane.qml"));
        QVERIFY(!raw.isEmpty());
        const int at =
            raw.indexOf(QStringLiteral("objectName: \"callPanelDivider\""));
        QVERIFY2(at >= 0, "there is no call panel divider");
        const QString block = normalized(raw.mid(at, 2600));
        QVERIFY2(block.contains(QStringLiteral("DragHandler {")),
                 "the divider cannot be dragged");
        QVERIFY2(block.contains(QStringLiteral("onActiveChanged:")),
                 "the divider does not watch the drag's own active flag");
        QVERIFY2(block.contains(QStringLiteral(
                     "root.callPanelUserHeight = root.clampCallPanelHeight("
                     "root.callPanelHeight);")),
                 "the divider never commits the released height");
        const QString pane = normalized(code(raw));
        QVERIFY2(!pane.contains(QStringLiteral(
                     "onHeightChanged: root.callPanelUserHeight")),
                 "the panel height is being persisted from a height change, "
                 "which never fires on release");
        const QString stage = read(QStringLiteral(QML_DIR "/CallStage.qml"));
        QVERIFY(stage.contains(QStringLiteral("signal collapseToggled()")));
        QVERIFY(pane.contains(QStringLiteral(
            "onCollapseToggled: root.callPanelCollapsed = "
            "!root.callPanelCollapsed")));
    }

    void aScreenShareIsATileNotAMode()
    {
        const QString grid = read(QStringLiteral(QML_DIR "/CallTileGrid.qml"));
        const QString share = read(QStringLiteral(QML_DIR "/CallShareTile.qml"));
        const QString stage = read(QStringLiteral(QML_DIR "/CallStage.qml"));
        QVERIFY2(!grid.isEmpty(), "CallTileGrid.qml is missing");
        QVERIFY2(!share.isEmpty(), "CallShareTile.qml is missing");
        QVERIFY(!stage.isEmpty());

        QVERIFY(grid.contains(QStringLiteral("model: root.shareModel")));
        QVERIFY(grid.contains(QStringLiteral("model: root.participantModel")));
        QVERIFY2(grid.contains(QStringLiteral(
                     "root.cellX(root.shareCount + personCell.index)")),
                 "the grid does not place people after the shares");
        QVERIFY(grid.contains(QStringLiteral("mediaKind: \"camera\"")));
        QVERIFY(share.contains(QStringLiteral("attachScreenSink(")));
        QVERIFY(share.contains(QStringLiteral("attachLocalScreenSink(")));
        QVERIFY(share.contains(
            QStringLiteral("app.groupCall.detachSink(output.videoSink)")));
        QVERIFY(share.contains(QStringLiteral("VideoOutput.PreserveAspectFit")));
        QVERIFY2(!stage.contains(QStringLiteral("sharingPerson")),
                 "the stage still resolves 'the one person who is sharing'");
        QVERIFY2(!stage.contains(QStringLiteral("spotlightKind")),
                 "the spotlight still has a single track kind, which is the "
                 "one-share assumption in another spelling");
    }

    void theLocalShareNamesItsSourceAndWhetherItCarriesSound()
    {
        const QString raw = read(QStringLiteral(QML_DIR "/CallShareTile.qml"));
        QVERIFY2(!raw.isEmpty(), "CallShareTile.qml is missing");
        const QString share = normalized(code(raw));

        QVERIFY2(share.contains(QStringLiteral(
                     "app.groupCall.screenShareSourceLabel")),
                 "the local share tile never says which source is shared");
        QVERIFY2(share.contains(QStringLiteral(
                     "objectName: \"callShareSourceLabel\"")),
                 "the shared source label has no stable name to test or "
                 "announce");
        QVERIFY2(share.contains(QStringLiteral("qsTr(\"Sound on\")"))
                     && share.contains(QStringLiteral("qsTr(\"Sound off\")")),
                 "the local share tile does not show whether share sound is "
                 "on");
        QVERIFY2(share.contains(QStringLiteral(
                     "app.groupCall.shareAudioLive")),
                 "the sound label follows the chosen settings instead of the "
                 "audio track that is actually live");
        QVERIFY2(!share.contains(QStringLiteral(
                     "app.groupCall.shareAudioEnabled"))
                     && !share.contains(QStringLiteral(
                         "app.groupCall.shareAudioMuted")),
                 "the sound label still derives from intent rather than the "
                 "live track");
        QVERIFY2(share.contains(QStringLiteral(
                     "app.groupCall.shareAudioStatus")),
                 "the sound label cannot explain what is actually sent");
        QVERIFY2(share.contains(QStringLiteral(
                     "plateAutoHides: root.width >= 480 && !root.local")),
                 "your own share's source label still hides after a few "
                 "seconds");
    }

    void multipleSimultaneousSharesEachGetTheirOwnSurface()
    {
        const QString stage = read(QStringLiteral(QML_DIR "/CallStage.qml"));
        const QString grid = read(QStringLiteral(QML_DIR "/CallTileGrid.qml"));
        QVERIFY(!stage.isEmpty());
        QVERIFY(!grid.isEmpty());
        QVERIFY(stage.contains(QStringLiteral("shareModel: root.shareModel")));
        QVERIFY(stage.contains(
            QStringLiteral("readonly property var shareModel: "
                           "app.groupCall.shareModel")));
        QVERIFY2(!stage.contains(QStringLiteral("people[i].screenSharing")),
                 "the stage scans participants for a sharer again");
        QVERIFY2(!stage.contains(QStringLiteral("readonly property var people")),
                 "the stage rebuilt the participant JS array");
        QVERIFY(normalized(stage).contains(QStringLiteral(
            "stripShare.shareId !== root.stageState.spotlightShareId")));
    }

    void aLiveShareIsAlwaysReachableAgain()
    {
        const QString stage = read(QStringLiteral(QML_DIR "/CallStage.qml"));
        QVERIFY(!stage.isEmpty());
        const QString norm = normalized(stage);

        QVERIFY2(norm.contains(
                     QStringLiteral("objectName: \"callRestoreShareButton\"")),
                 "there is no control that restores a dismissed share");
        QVERIFY(norm.contains(
            QStringLiteral("root.stageState.restorableShareAvailable")));
        QVERIFY(norm.contains(
            QStringLiteral("onClicked: root.stageState.restoreAllShares()")));

        QVERIFY(norm.contains(QStringLiteral("root.stageState.restoreShare(")));

        QVERIFY(norm.contains(QStringLiteral(
            "root.stageState.dismissShare(root.stageState.spotlightShareId);")));
        QVERIFY(norm.contains(QStringLiteral("root.stageState.clearPin();")));
        const int back =
            norm.indexOf(QStringLiteral("objectName: \"callBackToGridButton\""));
        QVERIFY2(back >= 0, "the Back to grid control is gone");
        QVERIFY2(norm.mid(qMax<qsizetype>(0, back - 80), 80)
                     .contains(QStringLiteral("CallControlButton {")),
                 "Back to grid is not a filled call control over the video");
        QVERIFY2(norm.mid(back, 400)
                     .contains(QStringLiteral("onClicked: root.leaveSpotlight()")),
                 "Back to grid does not go through the dismiss path");

        const QString stageCode = code(stage);
        QVERIFY(stageCode.contains(QStringLiteral("objectName: \"callStage\"")));
        QVERIFY2(!stageCode.contains(QStringLiteral("layoutMode")),
                 "the terminal layout-mode latch is back on the call stage");
        QVERIFY2(!stageCode.contains(QStringLiteral("setLayoutPreference")),
                 "the stage writes a layout preference with no writer back");
        QVERIFY2(!stageCode.contains(QStringLiteral("layoutPreference = \"")),
                 "the stage assigns a layout preference directly");
    }

    void theSpeakingRingReadsALevelNotABoolean()
    {
        const QString tile =
            read(QStringLiteral(QML_DIR "/CallParticipantTile.qml"));
        const QString grid = read(QStringLiteral(QML_DIR "/CallTileGrid.qml"));
        QVERIFY(!tile.isEmpty());
        QVERIFY(!grid.isEmpty());
        const QString norm = normalized(tile);

        QVERIFY(tile.contains(QStringLiteral("property real speakingLevel")));
        QVERIFY2(norm.contains(QStringLiteral(
                     "readonly property real ringTarget: root.speaking ? 3 + 6 "
                     "* Math.max(0, Math.min(1, root.speakingLevel)) : 0")),
                 "the ring does not read the level");
        QVERIFY2(norm.contains(QStringLiteral(
                     "ringMotion.duration = root.ringTarget > root.ringGap ? "
                     "60 : 220")),
                 "the ring has no attack/release asymmetry");
        QVERIFY2(!norm.contains(QStringLiteral("speakingLevel: root.speaking ?")),
                 "a level is being fabricated from the speaking boolean");
        QVERIFY2(!tile.contains(QStringLiteral("scale: root.speaking")),
                 "the speaking cue scales the avatar again");
        QVERIFY(norm.contains(QStringLiteral("width: parent.width + 2 * root.ringGap")));
        QVERIFY(grid.contains(
            QStringLiteral("speakingLevel: personCell.speakingLevel")));
    }

    void theStageBindsTheModelsRatherThanCopyingThem()
    {
        const QString stage = read(QStringLiteral(QML_DIR "/CallStage.qml"));
        QVERIFY(!stage.isEmpty());
        QVERIFY(stage.contains(QStringLiteral(
            "readonly property var participantModel: "
            "app.groupCall.participantModel")));
        QVERIFY(stage.contains(QStringLiteral(
            "readonly property var stageState: app.groupCall.stageState")));
        const QString stageCode = code(stage);
        QVERIFY(stageCode.contains(QStringLiteral("objectName: \"callStage\"")));
        QVERIFY2(!stageCode.contains(QStringLiteral("refreshTick")),
                 "the stage is back on a hand-bumped tick");
        QVERIFY2(!stageCode.contains(QStringLiteral("app.groupCall.participants()")),
                 "the stage copies the participant list into a JS array again");
    }

    void theVoiceStripOnlyShowsWhenTheCallIsElsewhere()
    {
        const QString strip =
            normalized(read(QStringLiteral(QML_DIR "/VoiceConnectedBar.qml")));
        QVERIFY(!strip.isEmpty());
        QVERIFY2(strip.contains(QStringLiteral(
                     "app.groupCall.roomId === app.currentRoomId")),
                 "the Voice Connected strip does not exclude the call's own "
                 "room");
    }

    void noVideoSurfaceEverReleasesARouteByKey()
    {
        QDir dir(QStringLiteral(QML_DIR));
        const QStringList files =
            dir.entryList({ QStringLiteral("*.qml") }, QDir::Files);
        QVERIFY(!files.isEmpty());

        bool sawARelease = false;
        for (const QString &name : files) {
            const QString body = read(dir.filePath(name));
            for (const auto &banned : { "detachVideoSink(", "detachScreenSink(",
                                        "detachLocalCameraSink(",
                                        "detachLocalScreenSink(" }) {
                QVERIFY2(!body.contains(QLatin1String(banned)),
                         qPrintable(QStringLiteral(
                                        "%1 releases a video route BY KEY (%2)")
                                        .arg(name, QLatin1String(banned))));
            }
            int at = 0;
            while ((at = body.indexOf(QStringLiteral("detachSink("), at)) >= 0) {
                at += 11;
                QVERIFY2(body.mid(at, 1) != QLatin1String(")"),
                         qPrintable(QStringLiteral(
                                        "%1 calls detachSink() with no sink")
                                        .arg(name)));
                sawARelease = true;
            }
        }
        QVERIFY2(sawARelease,
                 "no QML surface releases a video sink at all — the scan is "
                 "asserting nothing");

        for (const auto &name : { "CallParticipantTile.qml",
                                  "CallShareTile.qml" }) {
            const QString body =
                code(read(dir.filePath(QLatin1String(name))));
            QVERIFY(body.contains(QStringLiteral("function attach()")));
            QVERIFY2(!normalized(body).contains(
                         QStringLiteral("function onParticipantsChanged() { "
                                        "attach() }")),
                     qPrintable(QStringLiteral(
                                    "%1 re-arms its sink on every participant "
                                    "update, which lets a dying tile steal the "
                                    "key back from its successor")
                                    .arg(QLatin1String(name))));
        }
        QVERIFY(read(dir.filePath(QStringLiteral("CallParticipantTile.qml")))
                    .contains(QStringLiteral("onActiveTrackKeyChanged:")));
        QVERIFY(read(dir.filePath(QStringLiteral("CallShareTile.qml")))
                    .contains(QStringLiteral("onTrackKeyChanged:")));
    }

    void theRouterRefusesAReleaseFromASupersededSurface()
    {
#ifndef HAVE_LIGHTNING_WEBRTC
        QSKIP("built without the SFU media engine");
#else
        SfuVideoRouter router;
        auto first = std::make_unique<QVideoSink>();
        auto second = std::make_unique<QVideoSink>();
        const QString key = QStringLiteral("TR_share_a");

        router.attachSink(key, first.get());
        QVERIFY(router.watchedBy(key, first.get()));

        router.attachSink(key, second.get());
        QVERIFY(router.watchedBy(key, second.get()));

        router.releaseSink(first.get());
        QVERIFY2(router.watching(key), "a dying surface unhooked a live one");
        QVERIFY(router.watchedBy(key, second.get()));

        router.releaseSink(second.get());
        QVERIFY(!router.watching(key));

        router.attachSink(key, first.get());
        router.attachSink(QStringLiteral("PA_alice"), first.get());
        router.attachSink(QStringLiteral("TR_other"), second.get());
        router.releaseSink(first.get());
        QVERIFY(!router.watching(key));
        QVERIFY(!router.watching(QStringLiteral("PA_alice")));
        QVERIFY(router.watching(QStringLiteral("TR_other")));

        router.attachSink(QStringLiteral("TR_other"), nullptr);
        QVERIFY(router.watching(QStringLiteral("TR_other")));

        router.releaseSink(nullptr);
        QVERIFY(router.watching(QStringLiteral("TR_other")));
#endif
    }

    void theVideoRouteSurvivesTheStagesOwnLayoutChanges()
    {
#ifndef HAVE_LIGHTNING_WEBRTC
        QSKIP("built without the SFU media engine");
#else
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));

        SfuCallController *call = controller.groupCall();
        QVERIFY(call);

        QVariantMap track;
        track.insert(QStringLiteral("source"), QStringLiteral("screen_share"));
        track.insert(QStringLiteral("sid"), QStringLiteral("TR_share_a"));
        track.insert(QStringLiteral("muted"), false);
        QVariantMap sharer;
        sharer.insert(QStringLiteral("identity"), QStringLiteral("bob"));
        sharer.insert(QStringLiteral("sid"), QStringLiteral("PA_bob"));
        sharer.insert(QStringLiteral("tracks"), QVariantList { track });
        call->ingestParticipantsForTest({ sharer });
        QCOMPARE(call->shareModel()->rowCount(), 1);

        CallStageState *stage = call->stageState();
        QVERIFY(stage);

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QSignalSpy createdSpy(&engine,
                              &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"),
                              QStringLiteral("CallStage"));
        if (createdSpy.isEmpty())
            QVERIFY(createdSpy.wait(3000));
        auto *root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY2(root != nullptr, "CallStage must instantiate");
        root->setWidth(900);
        root->setHeight(500);
        settle();

        const QString key = QStringLiteral("TR_share_a");

        stage->dismissShare(key);
        settle();
        QCOMPARE(stage->spotlightShareId(), QString());
        QVERIFY2(call->isRoutingVideoTo(key),
                 "the grid's share tile never attached a sink");

        stage->restoreShare(key);
        settle();
        QCOMPARE(stage->spotlightShareId(), key);
        QVERIFY2(call->isRoutingVideoTo(key),
                 "the dying grid tile unhooked the spotlight's sink");

        stage->setFullScreen(true);
        QCOMPARE(stage->fullScreen(), true);
        settle();
        QVERIFY2(call->isRoutingVideoTo(key),
                 "going full screen lost the video route");

        stage->setFullScreen(false);
        settle();
        QVERIFY2(call->isRoutingVideoTo(key),
                 "leaving full screen lost the video route");

        QVariantMap stopped = sharer;
        track.insert(QStringLiteral("muted"), true);
        stopped.insert(QStringLiteral("tracks"), QVariantList { track });
        call->ingestParticipantsForTest({ stopped });
        settle();
        QCOMPARE(call->shareModel()->rowCount(), 0);
        QVERIFY2(!call->isRoutingVideoTo(key),
                 "the route outlived the share it belonged to");
#endif
    }

    void aLiveShareFollowsTheQualitySettings()
    {
        const QString src = read(QStringLiteral(QML_DIR "/../src/calls/SfuCallController.cpp"));
        QVERIFY(!src.isEmpty());
        QVERIFY2(src.contains(QStringLiteral(
                     "&SettingsManager::shareQualityChanged")),
                 "the controller no longer listens for share quality changes");
        const int at = src.indexOf(QStringLiteral(
            "void SfuCallController::applyShareQualityToLiveShare()"));
        QVERIFY(at >= 0);
        const QString body = src.mid(at, 1400);
        QVERIFY2(body.contains(QStringLiteral("applyShareQualityLive(")),
                 "a quality change is not applied to the running share");
        QVERIFY2(!body.contains(QStringLiteral("stopScreenShare"))
                     && !body.contains(QStringLiteral("startScreenShare")),
                 "a quality change must not restart the share");
    }

    void theTwoShareQualityLaddersCannotDisagree()
    {
#ifndef HAVE_LIGHTNING_WEBRTC
        QSKIP("built without the SFU media engine");
#else
        SettingsManager settings;
        SfuMediaEngine engine;

        const QList<int> heights = { -100, 1, 480, 719, 720, 721, 900,
                                     901, 1080, 1081, 1260, 1261, 1440,
                                     1441, 1800, 1801, 2160, 2161, 4320 };
        for (int h : heights) {
            settings.setShareMaxHeight(h);
            engine.setShareQuality(h, 30);
            QVERIFY2(engine.shareMaxHeight() == settings.shareMaxHeight(),
                     qPrintable(QStringLiteral(
                         "height %1 snapped to %2 in settings but %3 in the "
                         "engine")
                             .arg(h).arg(settings.shareMaxHeight())
                             .arg(engine.shareMaxHeight())));
            QVERIFY2(engine.shareMaxHeight() == 720
                         || engine.shareMaxHeight() == 1080
                         || engine.shareMaxHeight() == 1440
                         || engine.shareMaxHeight() == 2160,
                     "a share height outside the offered set reached the "
                     "encoder");
        }

        const QList<int> rates = { -5, 1, 10, 15, 16, 22, 23, 30, 31,
                                   45, 46, 60, 61, 240 };
        for (int f : rates) {
            settings.setShareFps(f);
            engine.setShareQuality(1080, f);
            QVERIFY2(engine.shareFps() == settings.shareFps(),
                     qPrintable(QStringLiteral(
                         "fps %1 snapped to %2 in settings but %3 in the "
                         "engine")
                             .arg(f).arg(settings.shareFps())
                             .arg(engine.shareFps())));
            QVERIFY2(engine.shareFps() == 15 || engine.shareFps() == 30
                         || engine.shareFps() == 60,
                     "a share frame rate outside the offered set reached the "
                     "encoder");
        }
#endif
    }

    void theShareMenuStaysOpenWhileSettingsAreChanged()
    {
        AppController controller(AppController::MockBackend);
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 800
    height: 600
    property alias menu: m
    CallShareOptionsMenu { id: m }
}
)"), QUrl(QStringLiteral("qrc:/sharemenustaysopentest.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        QVERIFY(owner != nullptr);
        QCoreApplication::processEvents();
        auto *menu = owner->property("menu").value<QObject *>();
        QVERIFY(menu != nullptr);
        QMetaObject::invokeMethod(menu, "open");
        QTRY_VERIFY_WITH_TIMEOUT(menu->property("visible").toBool(), 3000);

        SettingsManager *settings = controller.settings();
        QVERIFY(settings);
        settings->setShareMaxHeight(1080);

        QQuickItem *target = nullptr;
        const int rows = menu->property("count").toInt();
        QVERIFY2(rows > 0, "the menu reports no rows at all");
        QStringList order;
        for (int i = 0; i < rows; ++i) {
            QQuickItem *item = nullptr;
            QMetaObject::invokeMethod(menu, "itemAt",
                                      Q_RETURN_ARG(QQuickItem *, item),
                                      Q_ARG(int, i));
            order << (item ? item->property("text").toString() : QString());
            if (item && !target
                && item->property("text").toString() == QStringLiteral("720p")) {
                target = item;
            }
        }
        QVERIFY2(target != nullptr, "no 720p row found in the menu");
        const auto at = [&order](const char *text) {
            return order.indexOf(QString::fromUtf8(text));
        };
        QVERIFY2(at("Resolution") >= 0 && at("Resolution") < at("720p")
                     && at("720p") < at("Frame rate")
                     && at("Frame rate") < at("30 fps")
                     && at("30 fps") < at("Bitrate limit")
                     && at("Bitrate limit") < at("2 Mbps")
                     && at("Entire system") < at("Resolution"),
                 qPrintable(QStringLiteral("rows are not under their labels: ")
                                + order.join(QStringLiteral(" | "))));
        QMetaObject::invokeMethod(target, "triggered");
        QCoreApplication::processEvents();

        QCOMPARE(settings->shareMaxHeight(), 720);
        QTRY_VERIFY_WITH_TIMEOUT(menu->property("visible").toBool(), 3000);
    }

    void theShareOptionsMenuExplainsWhyShareSoundIsOff()
    {
        AppController controller(AppController::MockBackend);
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        SfuCallController *call = controller.groupCall();
        QVERIFY(call);
        call->setShareAudioUnavailableForTest(
            SfuCallController::ShareAudioUnavailable::NoPipeWire);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 800
    height: 600
    property alias menu: m
    CallShareOptionsMenu { id: m }
}
)"), QUrl(QStringLiteral("qrc:/sharesoundoffmenutest.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        QVERIFY(owner != nullptr);
        auto *menu = owner->property("menu").value<QObject *>();
        QVERIFY(menu != nullptr);
        QMetaObject::invokeMethod(menu, "open");
        QCoreApplication::processEvents();
        QTRY_VERIFY_WITH_TIMEOUT(menu->property("visible").toBool(), 3000);

        QVERIFY(!call->shareAudioSupported());
        auto *status = menu->findChild<QQuickItem *>(
            QStringLiteral("shareAudioStatusLabel"));
        auto *system = menu->findChild<QQuickItem *>(
            QStringLiteral("shareAudioMenuItem"));
        auto *apps = menu->findChild<QQuickItem *>(
            QStringLiteral("shareAudioAppsItem"));
        QVERIFY(status && system && apps);
        QVERIFY2(status->isVisible(),
                 "share sound is off and the menu does not say why");
        QVERIFY(status->height() > 0);
        QCOMPARE(status->property("text").toString(), call->shareAudioStatus());
        QVERIFY2(status->property("text").toString().contains(
                     QStringLiteral("PipeWire")),
                 qPrintable(status->property("text").toString()));
        QCOMPARE(status->property("textFormat").toInt(),
                 int(Qt::PlainText));
        QVERIFY2(system->isVisible() && !system->isEnabled(),
                 "the choice is hidden or still usable where nothing can "
                 "capture");
        QVERIFY2(!apps->isVisible(), "chosen apps offered with no capture");
    }

    void theSharePickerExplainsWhyShareSoundIsOff()
    {
        AppController controller(AppController::MockBackend);
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        SfuCallController *call = controller.groupCall();
        QVERIFY(call);
        call->setShareAudioUnavailableForTest(
            SfuCallController::ShareAudioUnavailable::MissingPlugin);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 900
    height: 700
    property alias picker: pick
    ScreenSharePicker { id: pick; objectName: "sharePicker" }
}
)"), QUrl(QStringLiteral("qrc:/shareaudiooffpickertest.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        QVERIFY(owner != nullptr);
        QCoreApplication::processEvents();
        auto *picker = owner->property("picker").value<QObject *>();
        QVERIFY(picker != nullptr);
        QMetaObject::invokeMethod(picker, "open");
        QCoreApplication::processEvents();
        QTRY_VERIFY_WITH_TIMEOUT(picker->property("visible").toBool(), 3000);

        QVERIFY(!call->shareAudioSupported());
        auto *section = picker->findChild<QQuickItem *>(
            QStringLiteral("shareAudioSection"));
        auto *combo = picker->findChild<QQuickItem *>(
            QStringLiteral("shareAudioCombo"));
        auto *status = picker->findChild<QQuickItem *>(
            QStringLiteral("shareAudioStatus"));
        QVERIFY(section && combo && status);
        QVERIFY2(section->isVisible() && status->isVisible(),
                 "share sound is off and the picker says nothing about it");
        QVERIFY2(!combo->isEnabled(),
                 "the sound choice is usable where nothing can capture");
        QCOMPARE(status->property("text").toString(), call->shareAudioStatus());
        QVERIFY2(status->property("text").toString().contains(
                     QStringLiteral("plugins")),
                 qPrintable(status->property("text").toString()));
        QCOMPARE(status->property("textFormat").toInt(), int(Qt::PlainText));
    }

    void theShareSoundChoiceKeepsFollowingTheControllerAfterAPick()
    {
        AppController controller(AppController::MockBackend);
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 900
    height: 700
    property alias picker: pick
    ScreenSharePicker { id: pick; objectName: "sharePicker" }
}
)"), QUrl(QStringLiteral("qrc:/shareaudiosynctest.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        QVERIFY(owner != nullptr);
        QCoreApplication::processEvents();
        auto *picker = owner->property("picker").value<QObject *>();
        QVERIFY(picker != nullptr);
        QMetaObject::invokeMethod(picker, "open");
        QCoreApplication::processEvents();
        QTRY_VERIFY_WITH_TIMEOUT(picker->property("visible").toBool(), 3000);

        auto *combo = picker->findChild<QQuickItem *>(
            QStringLiteral("shareAudioCombo"));
        QVERIFY2(combo != nullptr, "the share sound choice is gone");
        auto *section = picker->findChild<QQuickItem *>(
            QStringLiteral("shareAudioSection"));
        QVERIFY(section != nullptr);
        if (!combo->isEnabled())
            QSKIP("no excluding capture here, so the sound choice is "
                  "disabled (theSharePickerExplainsWhyShareSoundIsOff)");

        SfuCallController *call = controller.groupCall();
        QVERIFY(call);

        combo->setProperty("currentIndex", 0);
        QMetaObject::invokeMethod(combo, "activated", Q_ARG(int, 0));
        QCoreApplication::processEvents();
        QCOMPARE(call->shareAudioMode(), 0);

        call->setShareAudioMode(1);
        QCoreApplication::processEvents();
        QTRY_COMPARE_WITH_TIMEOUT(combo->property("currentValue").toInt(), 1,
                                  3000);
        call->setShareAudioMode(0);
        QCoreApplication::processEvents();
        QTRY_COMPARE_WITH_TIMEOUT(combo->property("currentValue").toInt(), 0,
                                  3000);
        call->setShareAudioMode(1);

        auto *status = picker->findChild<QQuickItem *>(
            QStringLiteral("shareAudioStatus"));
        QVERIFY(status != nullptr);
        QCOMPARE(status->property("text").toString(), call->shareAudioStatus());
    }

    void theCallBarOffersNoSoundTheSystemOrChosenApps()
    {
        AppController controller(AppController::MockBackend);
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 800
    height: 600
    property alias menu: m
    property int asked: 0
    CallShareOptionsMenu { id: m; onChooseAppsRequested: asked = asked + 1 }
}
)"), QUrl(QStringLiteral("qrc:/sharesoundmenutest.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        QVERIFY(owner != nullptr);
        auto *menu = owner->property("menu").value<QObject *>();
        QVERIFY(menu != nullptr);
        QMetaObject::invokeMethod(menu, "open");
        QCoreApplication::processEvents();
        QTRY_VERIFY_WITH_TIMEOUT(menu->property("visible").toBool(), 3000);

        SfuCallController *call = controller.groupCall();
        QVERIFY(call);
        auto *off = menu->findChild<QQuickItem *>(
            QStringLiteral("shareAudioOffItem"));
        auto *system = menu->findChild<QQuickItem *>(
            QStringLiteral("shareAudioMenuItem"));
        auto *apps = menu->findChild<QQuickItem *>(
            QStringLiteral("shareAudioAppsItem"));
        auto *status = menu->findChild<QQuickItem *>(
            QStringLiteral("shareAudioStatusLabel"));
        QVERIFY2(off && system && apps && status,
                 "a sound row or the status line is gone from the menu");
        if (!call->shareAudioSupported())
            QSKIP("no excluding capture here, so the sound choices are "
                  "disabled (theShareOptionsMenuExplainsWhyShareSoundIsOff)");
        QVERIFY(off->isVisible());
        QCOMPARE(apps->isVisible(), call->shareAudioCanChooseApps());

        QMetaObject::invokeMethod(off, "triggered");
        QCoreApplication::processEvents();
        QCOMPARE(call->shareAudioMode(), 0);
        QVERIFY(off->property("radioSelected").toBool());
        QMetaObject::invokeMethod(system, "triggered");
        QCoreApplication::processEvents();
        QCOMPARE(call->shareAudioMode(), 1);
        QVERIFY(system->property("radioSelected").toBool());
        QCOMPARE(status->property("text").toString(), call->shareAudioStatus());

        if (call->shareAudioCanChooseApps()) {
            QMetaObject::invokeMethod(apps, "triggered");
            QCoreApplication::processEvents();
            QCOMPARE(owner->property("asked").toInt(), 1);
            QCOMPARE(call->shareAudioMode(), 1);
        }
    }

    void theCallBarMutesTheShareSoundWhileASharePlaysIt()
    {
        AppController controller(AppController::MockBackend);
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 800
    height: 600
    property alias menu: m
    CallShareOptionsMenu { id: m }
}
)"), QUrl(QStringLiteral("qrc:/sharesoundmutetest.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        QVERIFY(owner != nullptr);
        auto *menu = owner->property("menu").value<QObject *>();
        QVERIFY(menu != nullptr);
        QMetaObject::invokeMethod(menu, "open");
        QCoreApplication::processEvents();
        QTRY_VERIFY_WITH_TIMEOUT(menu->property("visible").toBool(), 3000);

        SfuCallController *call = controller.groupCall();
        QVERIFY(call);
        auto *mute = menu->findChild<QQuickItem *>(
            QStringLiteral("shareAudioMuteItem"));
        QVERIFY2(mute != nullptr, "the share-sound mute row is missing");
        if (!call->shareAudioSupported())
            QSKIP("no loopback capture element here, so the sound rows are "
                  "absent");
        call->setShareAudioMode(1);
        QVERIFY2(!mute->isVisible(), "a mute row with no share running");
        call->setScreenSharingForTest(true);
        QTRY_VERIFY(mute->isVisible());
        const QString unmutedText = mute->property("text").toString();

        QMetaObject::invokeMethod(mute, "triggered");
        QCoreApplication::processEvents();
        QVERIFY(call->shareAudioMuted());
        QVERIFY2(!call->microphoneMuted(),
                 "the share-sound row muted the microphone");
        QVERIFY2(mute->property("text").toString() != unmutedText,
                 "the row does not say the sound is now muted");
        QMetaObject::invokeMethod(mute, "triggered");
        QCoreApplication::processEvents();
        QVERIFY(!call->shareAudioMuted());

        call->setShareAudioCanChooseAppsForTest(true);
        QVERIFY(call->shareAudioApps().isEmpty());
        call->setShareAudioMode(2);
        QCOMPARE(call->shareAudioMode(), 2);
        QTRY_VERIFY2(!mute->isVisible(),
                     "a mute row for a share that carries no app");
        call->setShareAudioMode(1);
        QTRY_VERIFY(mute->isVisible());

        call->setShareAudioMode(0);
        QTRY_VERIFY(!mute->isVisible());
        call->setScreenSharingForTest(false);
    }

    void theApplicationListTicksWhatIsChosenAndUntickingReachesTheController()
    {
        AppController controller(AppController::MockBackend);
        SfuCallController *call = controller.groupCall();
        QVERIFY(call);
        call->setShareAudioCanChooseAppsForTest(true);
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 500
    height: 400
    visible: true
    property alias list: l
    ShareAudioAppList { id: l; width: 460 }
}
)"), QUrl(QStringLiteral("qrc:/shareaudioapplisttest.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        QVERIFY(owner != nullptr);
        call->setShareAudioAppChosen(QStringLiteral("NotPlayingApp"),
                                     QStringLiteral("Not Playing App"), true);
        QCOMPARE(call->shareAudioMode(), 2);
        auto *list = owner->property("list").value<QQuickItem *>();
        QVERIFY(list != nullptr);
        std::function<QQuickItem *(QQuickItem *)> walk =
            [&](QQuickItem *at) -> QQuickItem * {
            if (at->objectName() == QLatin1String("shareAudioAppCheck")
                && at->property("appKey").toString()
                       == QLatin1String("notplayingapp"))
                return at;
            for (QQuickItem *child : at->childItems()) {
                if (QQuickItem *hit = walk(child))
                    return hit;
            }
            return nullptr;
        };
        auto findTick = [&]() -> QQuickItem * { return walk(list); };
        QTRY_VERIFY_WITH_TIMEOUT(findTick() != nullptr, 3000);
        QQuickItem *tick = findTick();
        QVERIFY(tick->property("checked").toBool());
        {
            QQmlExpression write(qmlContext(tick), tick,
                                 QStringLiteral("checked = false"));
            write.evaluate();
            QVERIFY2(!write.hasError(), qPrintable(write.error().toString()));
        }
        QMetaObject::invokeMethod(tick, "toggled");
        QCoreApplication::processEvents();
        QVERIFY2(!call->shareAudioApps().contains(QStringLiteral("notplayingapp")),
                 "unticking did not reach the controller");
        QTRY_VERIFY_WITH_TIMEOUT(findTick() == nullptr, 3000);
        call->setShareAudioMode(1);
    }

    void bothShareSurfacesOfferTheSameRungsAndTheSameWarning()
    {
        const QString menu =
            read(QStringLiteral(QML_DIR "/CallShareOptionsMenu.qml"));
        const QString picker =
            read(QStringLiteral(QML_DIR "/ScreenSharePicker.qml"));
        QVERIFY(!menu.isEmpty() && !picker.isEmpty());

        for (int rung : { 720, 1080, 1440, 2160 }) {
            const QString needle = QStringLiteral("value: %1").arg(rung);
            QVERIFY2(menu.contains(needle),
                     qPrintable(QStringLiteral("the menu does not offer %1")
                                    .arg(rung)));
            QVERIFY2(picker.contains(needle),
                     qPrintable(QStringLiteral("the picker does not offer %1")
                                    .arg(rung)));
        }
        for (int rate : { 15, 30, 60 }) {
            const QString needle = QStringLiteral("value: %1").arg(rate);
            QVERIFY2(menu.contains(needle), qPrintable(
                         QStringLiteral("the menu does not offer %1 fps")
                             .arg(rate)));
            QVERIFY2(picker.contains(needle), qPrintable(
                         QStringLiteral("the picker does not offer %1 fps")
                             .arg(rate)));
        }

        for (const QString &src : { menu, picker }) {
            QVERIFY2(src.contains(QStringLiteral("shareQualityDemanding")),
                     "a share surface decides for itself whether a "
                     "combination is too slow, so the two can disagree");
        }
        QVERIFY2(menu.contains(QStringLiteral("shareQualityDemandingAt")),
                 "the menu no longer marks the individual rate rows, so the "
                 "warning is back to being a block of prose");

        SettingsManager settings;
        struct Row { int h; int fps; bool warn; };
        const QList<Row> rows = {
            { 720, 30, false }, { 720, 60, false },
            { 1080, 15, false }, { 1080, 30, false }, { 1080, 60, false },
            { 1440, 15, false }, { 1440, 30, false }, { 1440, 60, true },
            { 2160, 15, true }, { 2160, 30, true }, { 2160, 60, true },
        };
        for (const Row &r : rows) {
            QCOMPARE(settings.shareQualityDemandingAt(r.h, r.fps), r.warn);
            settings.setShareMaxHeight(r.h);
            settings.setShareFps(r.fps);
            QVERIFY2(settings.shareQualityDemanding() == r.warn,
                     qPrintable(QStringLiteral("%1p%2 warned=%3, expected %4")
                                    .arg(r.h).arg(r.fps)
                                    .arg(settings.shareQualityDemanding())
                                    .arg(r.warn)));
        }
    }

    void startingACallAnnouncesItOnceAndOnlyByTheFirstArrival()
    {
        const QString src =
            read(QStringLiteral(SRC_DIR "/calls/SfuCallController.cpp"));
        QVERIFY(!src.isEmpty());

        const int sampled = src.indexOf(QStringLiteral(
            "startsCallForAnnouncement(m_rtc->participants(roomId))"));
        const int published = src.indexOf(QStringLiteral(
            "m_publishOp = m_client->rtcPublishMembership"));
        QVERIFY2(sampled >= 0, "nothing decides whether we started the call");
        QVERIFY2(published >= 0, "the membership publish call site moved");
        QVERIFY2(sampled < published,
                 "the first-arrival check runs AFTER our own membership "
                 "publishes, so it can only ever answer no");

        QVERIFY2(src.contains(QStringLiteral("m_client->rtcNotify(")),
                 "nothing announces the call, so the room still gets no "
                 "timeline row when a call starts");
        const int notify = src.indexOf(QStringLiteral("m_client->rtcNotify("));
        const int typed = src.indexOf(QStringLiteral(
            "announcementTypeFor(m_client->roomInfo(m_roomId))"));
        QVERIFY2(typed >= 0 && typed < notify,
                 "the announcement's type is not decided from the room");
        const QString args = src.mid(notify, 320);
        QVERIFY2(!args.contains(QStringLiteral("\"ring\"")),
                 qPrintable(QStringLiteral("the announcement rings whatever "
                                           "the room: %1").arg(args)));

        QVERIFY2(src.contains(QStringLiteral("m_announceOnPublish = false;")),
                 "the announcement flag is never cleared, so a membership "
                 "refresh would announce the call again");
    }

    void everyPrivateQtHeaderIncludeStaysGuarded()
    {
        QDir dir(QStringLiteral(SRC_DIR));
        const QStringList files =
            dir.entryList(QStringList{}, QDir::Dirs | QDir::NoDotAndDotDot);
        int includes = 0;
        QStringList offenders;
        std::function<void(const QString &)> walk = [&](const QString &path) {
            QDir d(path);
            for (const QFileInfo &fi :
                 d.entryInfoList(QDir::Files | QDir::Dirs
                                 | QDir::NoDotAndDotDot)) {
                if (fi.isDir()) {
                    walk(fi.absoluteFilePath());
                    continue;
                }
                if (!fi.fileName().endsWith(QStringLiteral(".cpp"))
                    && !fi.fileName().endsWith(QStringLiteral(".h")))
                    continue;
                QFile f(fi.absoluteFilePath());
                if (!f.open(QIODevice::ReadOnly))
                    continue;
                const QStringList lines =
                    QString::fromUtf8(f.readAll()).split(QLatin1Char('\n'));
                for (int i = 0; i < lines.size(); ++i) {
                    if (!lines.at(i).contains(QStringLiteral("#include <qpa/")))
                        continue;
                    ++includes;
                    bool guarded = false;
                    for (int j = std::max(0, i - 20); j < i; ++j) {
                        if (lines.at(j).trimmed().startsWith(
                                QStringLiteral("#if"))) {
                            guarded = true;
                            break;
                        }
                    }
                    if (!guarded)
                        offenders << (fi.fileName() + QStringLiteral(":")
                                      + QString::number(i + 1));
                }
            }
        };
        walk(QStringLiteral(SRC_DIR));

        QVERIFY2(includes > 0,
                 "no private Qt include found anywhere, so this scan is "
                 "checking nothing -- has the header been renamed?");
        QVERIFY2(offenders.isEmpty(),
                 qPrintable(QStringLiteral(
                     "unguarded private Qt header include(s), which build "
                     "here and break the Windows package: %1")
                         .arg(offenders.join(QStringLiteral(", ")))));
    }

    void compactCallBarKeepsShareOptionsReachable()
    {
        AppController controller(AppController::MockBackend);
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        QByteArray fixture(R"(
import QtQuick
import QtQuick.Controls
import MatrixClient
ApplicationWindow {
    width: 600
    height: 200
    visible: true
    property alias bar: b
    CallHeaderBar { id: b; anchors.fill: parent; previewMode: true; placement: "dock"; compact: true }
}
)" );
        const QString copyDir = qEnvironmentVariable("LIGHTNING_REGRESSION_QML_COPY");
        if (!copyDir.isEmpty()) {
            fixture.replace("import MatrixClient", QByteArray("import MatrixClient\nimport \"")
                            + QUrl::fromLocalFile(copyDir).toEncoded() + "\" as Reverted");
            fixture.replace("CallHeaderBar {", "Reverted.CallHeaderBar {");
        }
        component.setData(fixture, QUrl(QStringLiteral("qrc:/regressionfixture.qml")));
        std::unique_ptr<QObject> owner(component.create());
        QVERIFY2(owner, qPrintable(component.errorString()));
        auto *bar = owner->property("bar").value<QQuickItem *>();
        QVERIFY(bar);
        auto *chevron = bar->findChild<QQuickItem *>(
            QStringLiteral("callBarShareOptionsChevron"));
        QVERIFY(chevron);
        QTRY_VERIFY(chevron->isVisible());
        QTRY_VERIFY(chevron->width() > 0);
        const QPointF start = chevron->mapToItem(bar, QPointF());
        QVERIFY(start.x() >= 0);
        QVERIFY(start.x() + chevron->width() <= bar->width());
        QVERIFY(QMetaObject::invokeMethod(chevron, "clicked"));
        QObject *menu = nullptr;
        for (auto *child : chevron->findChildren<QObject *>()) {
            if (child->metaObject()->indexOfSignal("chooseAppsRequested()") >= 0)
                menu = child;
        }
        QVERIFY(menu);
        QTRY_VERIFY(menu->property("opened").toBool());
        QVERIFY(menu->findChild<QObject *>(QStringLiteral("shareAudioOffItem")));
        QVERIFY(menu->findChild<QObject *>(QStringLiteral("shareAudioMenuItem")));
    }

    void theShareChevronSitsAsCloseAsEveryOtherChevron()
    {
        AppController controller(AppController::MockBackend);
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 1200
    height: 200
    visible: true
    property alias bar: b
    CallHeaderBar { id: b; anchors.fill: parent; previewMode: true }
}
)"), QUrl(QStringLiteral("qrc:/sharechevrongaptest.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        QVERIFY2(owner != nullptr, "CallHeaderBar must instantiate");
        QCoreApplication::processEvents();
        auto *bar = owner->property("bar").value<QQuickItem *>();
        QVERIFY(bar != nullptr);

        auto gapFor = [bar](const char *button, const char *chevron) -> double {
            auto *b = bar->findChild<QQuickItem *>(QString::fromLatin1(button));
            auto *c = bar->findChild<QQuickItem *>(QString::fromLatin1(chevron));
            if (!b || !c || !b->isVisible() || !c->isVisible())
                return -1.0;
            const QPointF bEnd = b->mapToScene(QPointF(b->width(), 0));
            const QPointF cStart = c->mapToScene(QPointF(0, 0));
            return cStart.x() - bEnd.x();
        };

        double cameraGap = -1.0;
        double shareGap = -1.0;
        QTRY_VERIFY_WITH_TIMEOUT(
            (cameraGap = gapFor("callBarCameraButton", "callBarCameraChevron"))
                >= 0.0
            && (shareGap = gapFor("callBarScreenShareButton",
                                  "callBarShareOptionsChevron")) >= 0.0,
            5000);

        QVERIFY2(qAbs(shareGap - cameraGap) < 1.5,
                 qPrintable(QStringLiteral(
                     "the share chevron sits %1 px from its button while the "
                     "camera's sits %2 px from its own")
                         .arg(shareGap).arg(cameraGap)));
    }

    void theShareOptionsMenuShowsItsLabelsWithoutEliding()
    {
        AppController controller(AppController::MockBackend);
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 800
    height: 600
    property alias menu: m
    CallShareOptionsMenu { id: m }
}
)"), QUrl(QStringLiteral("qrc:/shareoptionsmenutest.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        QVERIFY2(owner != nullptr, "CallShareOptionsMenu must instantiate");
        QCoreApplication::processEvents();
        auto *menu = owner->property("menu").value<QObject *>();
        QVERIFY(menu != nullptr);

        QMetaObject::invokeMethod(menu, "open");
        QCoreApplication::processEvents();
        QTRY_VERIFY_WITH_TIMEOUT(menu->property("visible").toBool(), 3000);

        auto *item = menu->findChild<QQuickItem *>(
            QStringLiteral("shareAudioMenuItem"));
        QVERIFY2(item != nullptr, "the sound row is gone from the menu");

        if (!item->isVisible())
            QSKIP("no loopback capture element here, so the sound row is "
                  "absent and its width cannot be measured");

        QList<QQuickItem *> rows{ item };
        for (const char *name : { "shareAudioOffItem", "shareAudioAppsItem" }) {
            if (auto *row = menu->findChild<QQuickItem *>(
                    QString::fromLatin1(name));
                row && row->isVisible())
                rows << row;
        }
        int checked = 0;
        for (QQuickItem *row : rows) {
            for (QQuickItem *label : row->findChildren<QQuickItem *>()) {
                if (!label->inherits("QQuickLabel")
                    && !label->inherits("QQuickText"))
                    continue;
                const QString text = label->property("text").toString();
                if (text.isEmpty())
                    continue;
                ++checked;
                QVERIFY2(label->implicitWidth() <= label->width() + 0.5,
                         qPrintable(QStringLiteral(
                             "\"%1\" is elided: it wants %2 px and has %3")
                                 .arg(text)
                                 .arg(label->implicitWidth())
                                 .arg(label->width())));
            }
        }
        QVERIFY2(checked >= 2,
                 "fewer than two sound labels were measured, so this case "
                 "proved little");
    }

    void theShareAudioToggleLivesWhereWaylandCanReachIt()
    {
        const QString bar = read(QStringLiteral(QML_DIR "/CallHeaderBar.qml"));
        QVERIFY(!bar.isEmpty());
        QVERIFY2(bar.contains(QStringLiteral("callBarShareOptionsChevron")),
                 "the share options are not on the call bar, so a Wayland "
                 "user -- whose picker never opens -- has no way to reach "
                 "sound, resolution or frame rate");
        const QString menu =
            read(QStringLiteral(QML_DIR "/CallShareOptionsMenu.qml"));
        QVERIFY2(!menu.isEmpty(), "the share options menu is gone");
        QVERIFY2(menu.contains(QStringLiteral("shareAudioSupported")),
                 "the menu offers sound without asking whether anything can "
                 "capture it, so it appears where it cannot work");
        QVERIFY2(menu.contains(QStringLiteral("shareMaxHeight"))
                     && menu.contains(QStringLiteral("shareFps")),
                 "resolution or frame rate is missing from the one surface "
                 "Wayland shows");

        const QString picker =
            read(QStringLiteral(QML_DIR "/ScreenSharePicker.qml"));
        QVERIFY(!picker.isEmpty());
        QVERIFY2(picker.contains(QStringLiteral("shareAudioCombo")),
                 "the picker lost its share-sound choice, leaving the "
                 "non-portal platforms without one");

        for (const QString &src : { menu, picker }) {
            QVERIFY2(src.contains(QStringLiteral("shareAudioMode")),
                     "a share-sound control does not read the controller's "
                     "state");
        }
        QVERIFY2(menu.contains(QStringLiteral("chooseAppsRequested"))
                     && bar.contains(QStringLiteral("ShareAudioAppsDialog")),
                 "the call bar cannot open the application chooser, so a "
                 "Wayland user cannot pick which apps are heard");

        const QString ctrl =
            read(QStringLiteral(SRC_DIR "/calls/SfuCallController.cpp"));
        QVERIFY(!ctrl.isEmpty());
        QVERIFY2(ctrl.contains(QStringLiteral("case LinuxShareRoute::Portal")),
                 "the portal route is gone; if the picker now opens on "
                 "Wayland this case is describing a world that no longer "
                 "exists and should be revisited");
    }

    void theSharePickerOffersShareAudioOnlyWhereItCanWork()
    {
        // A real load: a binding to a missing property is a load-time error
        // that text scans and qmlformat cannot see.
        AppController controller(AppController::MockBackend);
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 700
    height: 500
    property alias picker: pick
    ScreenSharePicker { id: pick; objectName: "sharePicker" }
}
)"), QUrl(QStringLiteral("qrc:/shareaudiopickertest.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        QVERIFY2(owner != nullptr, "ScreenSharePicker must instantiate");
        QCoreApplication::processEvents();
        auto *picker = owner->property("picker").value<QObject *>();
        QVERIFY(picker != nullptr);

        QMetaObject::invokeMethod(picker, "open");
        QCoreApplication::processEvents();
        QTRY_VERIFY_WITH_TIMEOUT(picker->property("visible").toBool(), 3000);

        auto *section = picker->findChild<QObject *>(
            QStringLiteral("shareAudioSection"));
        auto *combo = picker->findChild<QObject *>(
            QStringLiteral("shareAudioCombo"));
        QVERIFY2(section != nullptr && combo != nullptr,
                 "the share-sound choice is gone");

        const bool supported =
            controller.groupCall()
                ? controller.groupCall()->shareAudioSupported() : false;
        if (!supported) {
            QSKIP("no loopback capture element here, so the visible branch "
                  "of this case cannot be exercised");
        }
        QCOMPARE(section->property("visible").toBool(), supported);

        QCOMPARE(combo->property("currentValue").toInt(),
                 controller.groupCall()->shareAudioMode());
        QCOMPARE(combo->property("count").toInt(),
                 controller.groupCall()->shareAudioCanChooseApps() ? 3 : 2);
        controller.groupCall()->setShareAudioEnabled(false);
        QCoreApplication::processEvents();
        QTRY_COMPARE_WITH_TIMEOUT(combo->property("currentValue").toInt(), 0,
                                  3000);
        controller.groupCall()->setShareAudioEnabled(true);
        auto *list = picker->findChild<QObject *>(
            QStringLiteral("shareAudioAppsScroll"));
        QVERIFY(list != nullptr);
        QVERIFY(!list->property("visible").toBool());
    }

    void chromeRetiresWithThePointerParkedOverIt()
    {
#ifndef HAVE_LIGHTNING_WEBRTC
        QSKIP("built without the SFU media engine");
#else
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));
        SfuCallController *call = controller.groupCall();
        QVERIFY(call);
        QVariantMap track;
        track.insert(QStringLiteral("source"), QStringLiteral("screen_share"));
        track.insert(QStringLiteral("sid"), QStringLiteral("TR_parked"));
        track.insert(QStringLiteral("muted"), false);
        QVariantMap sharer;
        sharer.insert(QStringLiteral("identity"), QStringLiteral("bob"));
        sharer.insert(QStringLiteral("sid"), QStringLiteral("PA_bob"));
        sharer.insert(QStringLiteral("tracks"), QVariantList { track });
        call->ingestParticipantsForTest({ sharer });
        CallStageState *stage = call->stageState();
        QVERIFY(stage);

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QSignalSpy createdSpy(&engine, &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"),
                              QStringLiteral("CallStage"));
        if (createdSpy.isEmpty())
            QVERIFY(createdSpy.wait(5000));
        auto *root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY(root);
        stage->restoreShare(QStringLiteral("TR_parked"));

        QQuickWindow window;
        window.resize(1200, 800);
        root->setParentItem(window.contentItem());
        root->setSize(QSizeF(1200, 800));
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window, 5000));
        window.requestActivate();
        QCoreApplication::processEvents();
        QVERIFY2(root->property("spotlightHasSurface").toBool(),
                 "no spotlight, so nothing draws over a picture and this "
                 "measures nothing");

        const int budgetMs = root->property("idleTickMs").toInt()
                             * root->property("idleTicksToHide").toInt();

        QTest::mouseMove(&window, QPoint(600, 300));
        QCoreApplication::processEvents();
        QVERIFY2(!root->property("stageChromeIdle").toBool(),
                 "retired before any time passed");
        QTRY_VERIFY_WITH_TIMEOUT(root->property("stageChromeIdle").toBool(),
                                 budgetMs + 20000);

        for (int i = 0; i < 20; ++i) {
            QTest::qWait(200);
            QVERIFY2(root->property("stageChromeIdle").toBool(),
                     "the chrome woke itself with the pointer parked and "
                     "unmoved -- a hide that re-delivers a hover event and "
                     "counts it as movement");
        }

        QCOMPARE(window.cursor().shape(), Qt::BlankCursor);

        QTest::mouseMove(&window, QPoint(640, 340));
        QCoreApplication::processEvents();
        QVERIFY2(!root->property("stageChromeIdle").toBool(),
                 "moving the pointer did not bring the controls back");
        QVERIFY2(window.cursor().shape() != Qt::BlankCursor,
                 "the pointer stayed hidden after the chrome came back");

        QTRY_VERIFY_WITH_TIMEOUT(root->property("stageChromeIdle").toBool(),
                                 budgetMs + 20000);
#endif
    }

    void chromeOverAPictureRetiresOnItsOwnTimerInBothPlaces()
    {
#ifndef HAVE_LIGHTNING_WEBRTC
        QSKIP("built without the SFU media engine");
#else
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));

        SfuCallController *call = controller.groupCall();
        QVERIFY(call);

        QVariantMap track;
        track.insert(QStringLiteral("source"), QStringLiteral("screen_share"));
        track.insert(QStringLiteral("sid"), QStringLiteral("TR_share_idle"));
        track.insert(QStringLiteral("muted"), false);
        QVariantMap sharer;
        sharer.insert(QStringLiteral("identity"), QStringLiteral("bob"));
        sharer.insert(QStringLiteral("sid"), QStringLiteral("PA_bob"));
        sharer.insert(QStringLiteral("tracks"), QVariantList { track });
        call->ingestParticipantsForTest({ sharer });
        QCOMPARE(call->shareModel()->rowCount(), 1);

        CallStageState *stage = call->stageState();
        QVERIFY(stage);

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QSignalSpy createdSpy(&engine, &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"),
                              QStringLiteral("CallStage"));
        if (createdSpy.isEmpty())
            QVERIFY(createdSpy.wait(5000));
        auto *root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY2(root != nullptr, "CallStage must instantiate");
        root->setWidth(1200);
        root->setHeight(800);

        const QString key = QStringLiteral("TR_share_idle");
        stage->restoreShare(key);
        settle();
        QCOMPARE(stage->spotlightShareId(), key);
        QVERIFY2(root->property("spotlightHasSurface").toBool(),
                 "no spotlight surface, so nothing draws over a picture and "
                 "this test would pass without measuring anything");

        QVERIFY2(!root->property("stageChromeIdle").toBool(),
                 "the overlay is retired before any time has passed");
        const int budgetMs = root->property("idleTickMs").toInt()
                             * root->property("idleTicksToHide").toInt();
        QVERIFY2(budgetMs >= 2000 && budgetMs <= 6000,
                 "the idle budget is outside the few seconds asked for");
        QTRY_VERIFY_WITH_TIMEOUT(root->property("stageChromeIdle").toBool(),
                                 budgetMs + 20000);

        root->setProperty("stageIdleTicks", 0);
        QVERIFY2(!root->property("stageChromeIdle").toBool(),
                 "the overlay stayed retired after the idle count cleared, "
                 "so nothing can bring it back");

        stage->setFullScreen(true);
        settle();
        QVERIFY(root->property("fullScreenActive").toBool());
        auto *surface = root->findChild<QQuickItem *>(
            QStringLiteral("fullScreenSurface"));
        QVERIFY2(surface != nullptr, "the full-screen surface is gone");
        QVERIFY2(!surface->property("overlaysIdle").toBool(),
                 "the full-screen chrome is retired before any time passes");
        QTRY_VERIFY_WITH_TIMEOUT(surface->property("overlaysIdle").toBool(),
                                 budgetMs + 20000);

        stage->setFullScreen(false);
        settle();

        root->setProperty("stageIdleTicks", 0);
        QVERIFY(!root->property("stageChromeIdle").toBool());

        for (const char *name : { "callSpotlightCursor",
                                  "callFullScreenCursor" }) {
            auto *cursor = root->findChild<QObject *>(
                QString::fromLatin1(name));
            QVERIFY2(cursor != nullptr,
                     qPrintable(QStringLiteral("no cursor handler %1: the "
                                               "pointer never hides")
                                    .arg(QString::fromLatin1(name))));
            QCOMPARE(cursor->property("cursorShape").toInt(),
                     int(Qt::BlankCursor));
            QVERIFY2(!cursor->property("visible").toBool(),
                     qPrintable(QStringLiteral("%1 is present while the "
                                               "chrome is up, so it flattens "
                                               "the cursor of every control "
                                               "beneath it")
                                    .arg(QString::fromLatin1(name))));
            QVERIFY2(cursor->property("z").toReal() > 0,
                     qPrintable(QStringLiteral("%1 is not stacked above the "
                                               "picture, and the window "
                                               "takes its cursor from the "
                                               "TOP-MOST item that sets one")
                                    .arg(QString::fromLatin1(name))));
        }
#endif
    }

    void fullScreenIsItsOwnWindowThatEscapeLeaves()
    {
        const QString stage = read(QStringLiteral(QML_DIR "/CallStage.qml"));
        QVERIFY(!stage.isEmpty());
        const QString norm = normalized(stage);
        const QString stageCode = code(stage);
        QVERIFY(stageCode.contains(QStringLiteral("objectName: \"callStage\"")));

        QVERIFY(norm.contains(
            QStringLiteral("objectName: \"callFullScreenWindow\"")));
        QVERIFY(norm.contains(
            QStringLiteral("objectName: \"callFullScreenButton\"")));

        QVERIFY(norm.contains(
            QStringLiteral("objectName: \"callExitFullScreenButton\"")));
        QVERIFY(norm.contains(QStringLiteral(
            "objectName: \"callExitFullScreenFromStageButton\"")));

        QVERIFY2(norm.contains(QStringLiteral("Keys.onPressed: function")),
                 "full screen has no key handling at all");
        QVERIFY2(norm.contains(QStringLiteral("event.key === Qt.Key_Escape")),
                 "Escape does not leave full screen");
        QVERIFY2(!stageCode.contains(QStringLiteral("Shortcut {")),
                 "the call stage registers a Shortcut, which can shadow a "
                 "reserved sequence");

        QVERIFY(norm.contains(QStringLiteral("onClosing: root.exitFullScreen()")));
        QVERIFY2(!stageCode.contains(QStringLiteral("close.accepted = false")),
                 "the full-screen window refuses its close event");

        QVERIFY2(norm.contains(QStringLiteral(
                     "active: !root.collapsed && !root.fullScreenActive && "
                     "root.effectiveLayout === \"grid\"")),
                 "the grid stays up behind the full-screen window");
        QVERIFY2(norm.contains(QStringLiteral(
                     "active: !root.collapsed && !root.fullScreenActive && "
                     "root.effectiveLayout === \"spotlight\"")),
                 "the spotlight stays up behind the full-screen window");

        QVERIFY(norm.contains(QStringLiteral(
            "readonly property bool fullScreenActive: root.stageState ? "
            "(root.stageState.fullScreen && root.spotlightHasSurface) : "
            "false")));

        QVERIFY(norm.contains(QStringLiteral("fullScreenWindow.showFullScreen()")));
        QVERIFY2(!stageCode.contains(QStringLiteral("visibility:")),
                 "the full-screen window binds Window.visibility");
    }

    void theFullScreenWindowStaysHiddenUntilItIsAskedFor()
    {
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QSignalSpy createdSpy(&engine,
                              &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"),
                              QStringLiteral("CallStage"));
        if (createdSpy.isEmpty())
            QVERIFY(createdSpy.wait(3000));
        auto *root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY2(root != nullptr, "CallStage must instantiate");
        settle();

        QCOMPARE(root->property("fullScreenActive").toBool(), false);

        QWindow *window = nullptr;
        for (QWindow *w : QGuiApplication::allWindows()) {
            if (w->objectName() == QLatin1String("callFullScreenWindow")) {
                window = w;
                break;
            }
        }
        QVERIFY2(window != nullptr, "the full-screen window is not declared");
        QVERIFY2(!window->isVisible(),
                 "the full-screen window opened without being asked for");

        auto *stage = controller.groupCall()->stageState();
        QVERIFY(stage);
        stage->setFullScreen(true);
        settle();
        QCOMPARE(stage->fullScreen(), false);
        QCOMPARE(root->property("fullScreenActive").toBool(), false);
        QVERIFY(!window->isVisible());
    }

    void aParticipantsVolumeIsAdjustableAndSurvivesTheCall()
    {
        const QString raw =
            read(QStringLiteral(QML_DIR "/CallParticipantTile.qml"));
        QVERIFY(!raw.isEmpty());
        const QString tile = normalized(raw);

        QVERIFY(tile.contains(
            QStringLiteral("objectName: \"callParticipantVolumeSlider\"")));
        QVERIFY(tile.contains(
            QStringLiteral("objectName: \"callParticipantVolumeButton\"")));
        QVERIFY(tile.contains(QStringLiteral("acceptedButtons: Qt.RightButton")));
        QVERIFY(tile.contains(QStringLiteral("Qt.Key_Menu")));

        QVERIFY(tile.contains(QStringLiteral("from: 0")));
        QVERIFY(tile.contains(QStringLiteral("to: 200")));
        QVERIFY(tile.contains(QStringLiteral(
            "objectName: \"callParticipantVolumeNeutralMark\"")));

        QVERIFY(tile.contains(QStringLiteral("function currentVolumePercent()")));
        QVERIFY(tile.contains(QStringLiteral(
            "app.groupCall.participantVolume(root.identity)")));
        QVERIFY(tile.contains(QStringLiteral(
            "onOpened: volumeSlider.value = root.currentVolumePercent()")));

        QVERIFY(tile.contains(
            QStringLiteral("onMoved: root.applyVolumePercent(value)")));
        QVERIFY2(!code(raw).contains(QStringLiteral("onValueChanged")),
                 "the volume slider must react to onMoved, not to "
                 "onValueChanged");
        QVERIFY(tile.contains(QStringLiteral("property int volumeRevision")));
        QVERIFY(tile.contains(QStringLiteral("var _ = root.volumeRevision;")));

        QVERIFY(tile.contains(
            QStringLiteral("Above 100% amplifies and can clip.")));

        QVERIFY(tile.contains(QStringLiteral(
            "readonly property bool _volumeOffered: !root.local")));

        QVERIFY2(tile.contains(QStringLiteral(
                     "MouseArea { anchors.fill: parent acceptedButtons: "
                     "Qt.AllButtons")),
                 "the volume popup does not sink its own presses");
    }

    void theVolumeSurfaceGoesThroughTheControllerAndNeverTheStore()
    {
        const QString tile =
            code(read(QStringLiteral(QML_DIR "/CallParticipantTile.qml")));
        QVERIFY(!tile.isEmpty());

        QVERIFY2(tile.contains(QStringLiteral("app.groupCall.setParticipantVolume")),
                 "the volume write must go through the controller");

        QVERIFY2(!tile.contains(QStringLiteral("setCallParticipantVolume")),
                 "the tile must not write the store directly — the controller "
                 "owns the identity-to-user-id mapping");
        QVERIFY2(!tile.contains(QStringLiteral("QSettings")),
                 "no QML surface may touch QSettings");
    }

    void aFlatpakIsNotToldItHasNoCamera()
    {
        const QString qml =
            read(QStringLiteral(QML_DIR "/CallDeviceSettings.qml"));
        const int empty = qml.indexOf(QStringLiteral("emptyText: app.callDevices.camerasChosenByDesktop"));
        QVERIFY2(empty >= 0, "the camera list's empty text does not ask "
                             "whether the desktop chooses the camera");
        const QString cpp =
            read(QStringLiteral(SRC_DIR "/calls/CallDeviceController.cpp"));
        const int fn = cpp.indexOf(QStringLiteral(
            "bool CallDeviceController::camerasChosenByDesktop() const"));
        QVERIFY(fn >= 0);
        const QString body = cpp.mid(fn, cpp.indexOf(QLatin1Char('}'), fn) - fn);
        QVERIFY2(body.contains(QStringLiteral("sandboxenv::isFlatpak()")),
                 "the answer must come from the sandbox, not a constant");
        const QString detector =
            read(QStringLiteral(SRC_DIR "/app/SandboxEnvironment.h"));
        QVERIFY(detector.contains(QStringLiteral("\"FLATPAK_ID\"")));
        QVERIFY(detector.contains(QStringLiteral("/.flatpak-info")));
        QVERIFY2(!detector.contains(QStringLiteral("exists(flatpakInfoPath")),
                 "never gate /.flatpak-info on exists()");
    }

    void microphoneGainIsOfferedWithItsMicrophoneAndSaysWhatItCosts()
    {
        const QString raw =
            read(QStringLiteral(QML_DIR "/CallDeviceSettings.qml"));
        QVERIFY(!raw.isEmpty());
        const QString devices = normalized(raw);

        QVERIFY(devices.contains(
            QStringLiteral("objectName: \"microphoneGainSlider\"")));
        QVERIFY(devices.contains(QStringLiteral("to: 200")));
        QVERIFY(devices.contains(QStringLiteral(
            "objectName: \"microphoneGainNeutralMark\"")));
        QVERIFY(devices.contains(
            QStringLiteral("Above 100% amplifies and can clip.")));

        QVERIFY(devices.contains(
            QStringLiteral("value: app.settings.microphoneGain")));
        QVERIFY(devices.contains(QStringLiteral(
            "onMoved: app.settings.microphoneGain = Math.round(value)")));
        QVERIFY2(!code(raw).contains(QStringLiteral("onValueChanged")),
                 "the gain slider must react to onMoved, not onValueChanged");
        QVERIFY2(!code(raw).contains(QStringLiteral("QSettings")),
                 "no QML surface may touch QSettings");
    }

    void thePreflightPanelChecksEveryDeviceBeforeJoining()
    {
        const QString raw =
            read(QStringLiteral(QML_DIR "/CallPreflightPanel.qml"));
        QVERIFY2(!raw.isEmpty(), "the call preflight panel is missing");
        const QString panel = normalized(raw);
        QVERIFY(panel.contains(
            QStringLiteral("objectName: \"callPreflightPanel\"")));
        QVERIFY(panel.contains(QStringLiteral("CallDeviceSettings {")));
        QVERIFY(panel.contains(QStringLiteral("settingsOnly: false")));
        QVERIFY(panel.contains(
            QStringLiteral("onClosed: app.audioTester.stop()")));
        QVERIFY(panel.contains(QStringLiteral("Component.onDestruction")));
        QVERIFY(panel.contains(QStringLiteral("refreshFromServer")));
        QVERIFY(panel.contains(QStringLiteral("discover")));

        const QString panelCode = code(raw);
        QVERIFY2(!panelCode.contains(QStringLiteral("startCall("))
                     && !panelCode.contains(QStringLiteral("placeCall("))
                     && !panelCode.contains(QStringLiteral("groupCall.join")),
                 "the preflight panel must never join a call");
        QVERIFY2(!panelCode.contains(QStringLiteral("setRoomEncrypted"))
                     && !panelCode.contains(QStringLiteral("setIceServers")),
                 "the preflight panel must not touch call encryption or "
                 "transport");

        const QString devices = normalized(
            read(QStringLiteral(QML_DIR "/CallDeviceSettings.qml")));
        QVERIFY(devices.contains(
            QStringLiteral("objectName: \"cameraPreviewSection\"")));
        QVERIFY(devices.contains(
            QStringLiteral("objectName: \"cameraPreviewButton\"")));
        QVERIFY(devices.contains(
            QStringLiteral("app.audioTester.attachCameraSink(videoSink)")));
        QVERIFY(devices.contains(
            QStringLiteral("app.audioTester.detachCameraSink(videoSink)")));
        QVERIFY(devices.contains(
            QStringLiteral("app.audioTester.startCameraPreview()")));
        QVERIFY(devices.contains(
            QStringLiteral("app.audioTester.stopCameraPreview()")));
        QVERIFY(devices.contains(
            QStringLiteral("cameraPreview.running ? qsTr(\"Stop preview\")")));
        QVERIFY2(!code(read(QStringLiteral(QML_DIR "/CallDeviceSettings.qml")))
                      .contains(QStringLiteral("QSettings")),
                 "no QML surface may touch QSettings");
    }

    void theCallMenuOffersThePreflightCheck()
    {
        const QString menu = normalized(
            read(QStringLiteral(QML_DIR "/CallFormatMenu.qml")));
        QVERIFY(menu.contains(
            QStringLiteral("objectName: \"callFormatMenuPreflight\"")));
        QVERIFY(menu.contains(QStringLiteral("signal preflightRequested")));
        QVERIFY(menu.contains(
            QStringLiteral("Check camera and microphone")));

        const QString pane = normalized(
            read(QStringLiteral(QML_DIR "/TimelinePane.qml")));
        QVERIFY(pane.contains(QStringLiteral("CallPreflightPanel {")));
        QVERIFY(pane.contains(QStringLiteral("onPreflightRequested")));
        QVERIFY(pane.contains(QStringLiteral("callPreflightPanel.open()")));
    }

    void closingThePreflightPanelStopsTheCameraPreview()
    {
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));
        QVERIFY(controller.audioTester() != nullptr);

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 640
    height: 900
    visible: true
    property alias panel: p
    CallPreflightPanel { id: p; roomId: "!call:mock.local" }
}
)"), QUrl(QStringLiteral("qrc:/preflighttest.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        QVERIFY2(owner != nullptr, qPrintable(component.errorString()));
        auto *panel = owner->property("panel").value<QObject *>();
        QVERIFY(panel != nullptr);

        QVERIFY(QMetaObject::invokeMethod(panel, "open"));
        settle();
        QVERIFY(panel->property("opened").toBool());

#ifdef HAVE_LIGHTNING_WEBRTC
        if (!controller.audioTester()->built())
            QSKIP("this build has no call media engine");
        controller.audioTester()->setTestSourceMode(true);
        controller.audioTester()->setRuntimeAvailable(true);
        bool started = false;
        QVERIFY(QMetaObject::invokeMethod(controller.audioTester(),
                                          "startCameraPreview",
                                          Q_RETURN_ARG(bool, started)));
        if (!started) {
            const QString why =
                controller.audioTester()->property("cameraError").toString();
            if (why == QLatin1String("unavailable"))
                QSKIP("the GStreamer runtime is unavailable");
            QFAIL(qPrintable(QStringLiteral("the preview did not start: %1")
                                 .arg(why)));
        }
        QTRY_VERIFY_WITH_TIMEOUT(
            controller.audioTester()
                ->property("cameraPreviewRunning").toBool(),
            8000);

        QVERIFY(QMetaObject::invokeMethod(panel, "close"));
        settle();
        QVERIFY(!panel->property("opened").toBool());
        QTRY_VERIFY_WITH_TIMEOUT(
            !controller.audioTester()
                 ->property("cameraPreviewRunning").toBool(),
            8000);
#endif
    }

    void thePreflightPanelScrollsToTheCameraSectionAtSmallWindows()
    {
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 640
    height: 900
    visible: true
    property alias panel: p
    CallPreflightPanel { id: p; roomId: "!call:mock.local" }
}
)"), QUrl(QStringLiteral("qrc:/preflightscrolltest.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        QVERIFY2(owner != nullptr, qPrintable(component.errorString()));
        auto *panel = owner->property("panel").value<QObject *>();
        QVERIFY(panel != nullptr);
        auto *window = qobject_cast<QQuickWindow *>(owner.get());
        QVERIFY(window);

        QVERIFY(QMetaObject::invokeMethod(panel, "open"));
        settle();
        QVERIFY(panel->property("opened").toBool());

        auto *scroller = panel->findChild<QQuickItem *>(
            QStringLiteral("callPreflightScroller"));
        QVERIFY(scroller);
        auto *flick = scroller->property("contentItem").value<QQuickItem *>();
        QVERIFY(flick);
        auto *cameraSection = panel->findChild<QQuickItem *>(
            QStringLiteral("cameraPreviewSection"));
        QVERIFY(cameraSection);

        // At a tall window the viewport is the capped 520, still shorter
        // than the body: the flickable must report the full body height.
        QTRY_VERIFY_WITH_TIMEOUT(
            scroller->property("contentHeight").toReal()
                > scroller->property("height").toReal(),
            3000);

        window->resize(640, 360);
        QTRY_VERIFY_WITH_TIMEOUT(panel->property("height").toReal() <= 360,
                                 3000);
        settle();
        QVERIFY2(scroller->property("contentHeight").toReal()
                     > scroller->property("height").toReal(),
                 "the body must stay taller than the small viewport");
        QCOMPARE(flick->property("contentY").toReal(), 0.0);

        auto *slider = panel->findChild<QQuickItem *>(
            QStringLiteral("microphoneGainSlider"));
        QVERIFY(slider);
        slider->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY_WITH_TIMEOUT(flick->property("contentY").toReal() > 0.0,
                                 3000);
        const QPointF sliderTop = slider->mapToItem(flick, QPointF(0, 0));
        QVERIFY2(sliderTop.y() >= -1.0
                     && sliderTop.y() + slider->height()
                         <= flick->height() + 1.0,
                 qPrintable(QStringLiteral("slider at %1 in a %2 viewport")
                                .arg(sliderTop.y()).arg(flick->height())));

        const qreal maxY = flick->property("contentHeight").toReal()
                           - flick->property("height").toReal();
        QVERIFY(maxY > 0.0);
        QVERIFY(flick->setProperty("contentY", maxY));
        settle();
        const QPointF sectionTop =
            cameraSection->mapToItem(flick, QPointF(0, 0));
        QVERIFY2(sectionTop.y() < flick->height()
                     && sectionTop.y() + cameraSection->height()
                         <= flick->height() + 2.0,
                 qPrintable(QStringLiteral("camera section at %1+%2 in a %3 "
                                           "viewport")
                                .arg(sectionTop.y())
                                .arg(cameraSection->height())
                                .arg(flick->height())));
    }

    void noiseSuppressionIsOneChoiceThatReachesTheEngine()
    {
        const QString settings =
            normalized(read(QStringLiteral(QML_DIR "/SettingsScreen.qml")));
        QVERIFY(settings.contains(QStringLiteral("NoiseSuppressionSelector {")));
        QVERIFY2(settings.contains(QStringLiteral(
                     "selected: app.settings.noiseSuppressionMode")),
                 "the selector must show the stored mode");
        QVERIFY2(settings.contains(QStringLiteral(
                     "app.settings.noiseSuppressionMode = key")),
                 "a choice must be written to the setting, nowhere else");
        QVERIFY(settings.contains(
            QStringLiteral("app.groupCall.noiseSuppressionChoices()")));
        QVERIFY(settings.contains(
            QStringLiteral("app.groupCall.noiseSuppressionFailedMode")));

        const QString selector =
            read(QStringLiteral(QML_DIR "/NoiseSuppressionSelector.qml"));
        QVERIFY(!selector.isEmpty());
        QVERIFY(selector.contains(QStringLiteral("Accessible.RadioButton")));
        QVERIFY2(!code(selector).contains(QStringLiteral("CheckBox"))
                     && !code(selector).contains(QStringLiteral("Switch {")),
                 "a toggle per engine would let two run at once");
        QVERIFY2(!code(selector).contains(QStringLiteral("QSettings")),
                 "no QML surface may touch QSettings");

        const QString controller =
            read(QStringLiteral(SRC_DIR "/calls/SfuCallController.cpp"));
        const int connectAt = controller.indexOf(
            QStringLiteral("&SettingsManager::noiseSuppressionModeChanged"));
        QVERIFY2(connectAt >= 0, "nothing listens to the setting");
        QVERIFY2(controller.mid(connectAt, 160).contains(
                     QStringLiteral("applyAudioState()")),
                 "a change must reach a running call");
        const int fn = controller.indexOf(
            QStringLiteral("void SfuCallController::applyAudioState()"));
        QVERIFY(fn >= 0);
        const QString body =
            controller.mid(fn, controller.indexOf(QStringLiteral("\n}\n"), fn) - fn);
        QVERIFY2(body.contains(QStringLiteral("m_engine->setNoiseSuppressionMode(")),
                 "applyAudioState() must hand the mode to the engine");
        QVERIFY(body.contains(QStringLiteral("m_settings->noiseSuppressionMode()")));
    }

    void noiseSuppressionChoicesSayWhyAModeIsMissing()
    {
        SfuCallController call;
        const QVariantList choices = call.noiseSuppressionChoices();
        const QStringList keys = {QStringLiteral("off"), QStringLiteral("webrtc"),
                                  QStringLiteral("rnnoise"),
                                  QStringLiteral("deepfilternet")};
        QCOMPARE(choices.size(), keys.size());
        for (int i = 0; i < keys.size(); ++i) {
            const QVariantMap choice = choices.at(i).toMap();
            QCOMPARE(choice.value(QStringLiteral("key")).toString(), keys.at(i));
            const bool off = i == 0;
            QCOMPARE(choice.value(QStringLiteral("available")).toBool(), off);
            QCOMPARE(choice.value(QStringLiteral("reason")).toString(),
                     off ? QString() : QStringLiteral("no-call-engine"));
        }
        QVERIFY(call.noiseSuppressionFailedMode().isEmpty());
    }

    void theNoiseSuppressionSelectorDisablesWhatCannotRun()
    {
        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import MatrixClient

NoiseSuppressionSelector {
    width: 480
    selected: "webrtc"
    choices: [
        { key: "off", available: true, reason: "" },
        { key: "webrtc", available: true, reason: "" },
        { key: "rnnoise", available: false, reason: "not-in-build" },
        { key: "deepfilternet", available: true, reason: "" }
    ]
}
)"), QUrl(QStringLiteral("qrc:/noiseselectortest.qml")));
        QScopedPointer<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *item = qobject_cast<QQuickItem *>(root.data());
        QVERIFY(item);
        settle();
        std::function<QQuickItem *(QQuickItem *, const QString &)> find =
            [&find](QQuickItem *from, const QString &name) -> QQuickItem * {
            for (QQuickItem *child : from->childItems()) {
                if (child->objectName() == name)
                    return child;
                if (QQuickItem *deeper = find(child, name))
                    return deeper;
            }
            return nullptr;
        };
        QQuickItem *rnnoise =
            find(item, QStringLiteral("noiseSuppressionOption_rnnoise"));
        QQuickItem *dfn =
            find(item, QStringLiteral("noiseSuppressionOption_deepfilternet"));
        QQuickItem *webrtc =
            find(item, QStringLiteral("noiseSuppressionOption_webrtc"));
        QVERIFY(rnnoise && dfn && webrtc);
        QVERIFY(!rnnoise->isEnabled());
        QVERIFY(dfn->isEnabled());
        QVERIFY(webrtc->property("current").toBool());
        QVERIFY(!dfn->property("current").toBool());
        QQuickItem *reason =
            find(item, QStringLiteral("noiseSuppressionReason_rnnoise"));
        QVERIFY(reason);
        QVERIFY(reason->property("visible").toBool());
        QCOMPARE(reason->property("text").toString(),
                 QStringLiteral("Not included in this build."));
        QQuickItem *noReason =
            find(item, QStringLiteral("noiseSuppressionReason_deepfilternet"));
        QVERIFY(noReason && !noReason->property("visible").toBool());

        QSignalSpy chosen(root.data(), SIGNAL(chosen(QString)));
        QVERIFY(QMetaObject::invokeMethod(dfn, "clicked"));
        QCOMPARE(chosen.count(), 1);
        QCOMPARE(chosen.first().at(0).toString(), QStringLiteral("deepfilternet"));
    }

    void theNoiseSelectorIsOneRadioGroupForTheKeyboard()
    {
        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import MatrixClient

NoiseSuppressionSelector {
    width: 480
    selected: "webrtc"
    choices: [
        { key: "off", available: true, reason: "" },
        { key: "webrtc", available: true, reason: "" },
        { key: "rnnoise", available: false, reason: "not-in-build" },
        { key: "deepfilternet", available: true, reason: "" }
    ]
}
)"), QUrl(QStringLiteral("qrc:/noisekeys.qml")));
        QScopedPointer<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        settle();
        auto *item = qobject_cast<QQuickItem *>(root.data());
        QVERIFY(item);
        std::function<QQuickItem *(QQuickItem *, const QString &)> find =
            [&find](QQuickItem *from, const QString &name) -> QQuickItem * {
            for (QQuickItem *child : from->childItems()) {
                if (child->objectName() == name)
                    return child;
                if (QQuickItem *deeper = find(child, name))
                    return deeper;
            }
            return nullptr;
        };
        int strong = 0;
        for (const char *key : {"off", "webrtc", "rnnoise", "deepfilternet"}) {
            QQuickItem *o = find(item, QStringLiteral("noiseSuppressionOption_")
                                           + QLatin1String(key));
            QVERIFY(o);
            if (o->property("focusPolicy").toInt() == Qt::StrongFocus)
                ++strong;
        }
        QCOMPARE(strong, 1);
        QCOMPARE(find(item, QStringLiteral("noiseSuppressionOption_webrtc"))
                     ->property("focusPolicy").toInt(),
                 int(Qt::StrongFocus));

        QSignalSpy chosen(root.data(), SIGNAL(chosen(QString)));
        QVERIFY(QMetaObject::invokeMethod(root.data(), "step",
                                          Q_ARG(QVariant, 1), Q_ARG(QVariant, 1)));
        QCOMPARE(chosen.count(), 1);
        QCOMPARE(chosen.last().at(0).toString(), QStringLiteral("deepfilternet"));
        QVERIFY(QMetaObject::invokeMethod(root.data(), "step",
                                          Q_ARG(QVariant, 0), Q_ARG(QVariant, -1)));
        QCOMPARE(chosen.last().at(0).toString(), QStringLiteral("deepfilternet"));
    }

    void theMicrophoneSliderIsKeyboardCompleteAndMirrorsItsFill()
    {
        AppController controller(AppController::MockBackend);
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import MatrixClient
Item {
    id: outer
    width: 520
    height: 900
    property bool rtl: false
    LayoutMirroring.enabled: rtl
    LayoutMirroring.childrenInherit: true
    CallDeviceSettings { id: s; width: 480 }
}
)"), QUrl(QStringLiteral("qrc:/micslider.qml")));
        QScopedPointer<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *outer = qobject_cast<QQuickItem *>(root.data());
        QVERIFY(outer);
        QQuickWindow window;
        window.resize(520, 900);
        outer->setParentItem(window.contentItem());
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        settle();

        std::function<QQuickItem *(QQuickItem *, const QString &)> find =
            [&find](QQuickItem *from, const QString &name) -> QQuickItem * {
            for (QQuickItem *child : from->childItems()) {
                if (child->objectName() == name)
                    return child;
                if (QQuickItem *deeper = find(child, name))
                    return deeper;
            }
            return nullptr;
        };
        QQuickItem *slider = find(outer, QStringLiteral("microphoneGainSlider"));
        QVERIFY(slider);
        slider->forceActiveFocus();
        QVERIFY(slider->hasActiveFocus());
        SettingsManager *settings = controller.settings();

        auto press = [&](Qt::Key key, int from, int expected) {
            settings->setMicrophoneGain(from);
            settle();
            QTest::keyClick(&window, key);
            settle();
            QCOMPARE(settings->microphoneGain(), expected);
            QVERIFY(slider->hasActiveFocus());
        };
        const int to = slider->property("to").toInt();
        press(Qt::Key_Home, 80, int(slider->property("from").toDouble()));
        press(Qt::Key_End, 80, to);
        press(Qt::Key_PageUp, 80, 90);
        press(Qt::Key_PageUp, to - 3, to);
        press(Qt::Key_PageDown, 80, 70);
        press(Qt::Key_PageDown, 5, 0);
        press(Qt::Key_Down, 0, 0);
        press(Qt::Key_Up, 0, 1);
        press(Qt::Key_Down, 50, 49);

        settings->setMicrophoneGain(to * 3 / 4);
        settle();
        QQuickItem *fill = find(outer, QStringLiteral("microphoneGainFill"));
        QVERIFY(fill);
        const qreal track = fill->parentItem()->width();
        QVERIFY(track > 50);
        QVERIFY2(qAbs(fill->width() - track * 0.75) < 2.0,
                 qPrintable(QString::number(fill->width())));
        QVERIFY(qAbs(fill->x()) < 1.0);

        root->setProperty("rtl", true);
        settle();
        QVERIFY2(qAbs(fill->width() - track * 0.75) < 2.0,
                 qPrintable(QString::number(fill->width())));
        QVERIFY2(qAbs(fill->x() - (track - fill->width())) < 2.0,
                 qPrintable(QString::number(fill->x())));
    }

    void theCallMenuCarriesTheMicrophoneLevelAndWritesTheSharedSetting()
    {
        const QString raw = read(QStringLiteral(QML_DIR "/CallDeviceMenu.qml"));
        QVERIFY2(!raw.isEmpty(), "CallDeviceMenu.qml is missing");
        const QString menu = normalized(code(raw));

        QVERIFY2(menu.contains(
                     QStringLiteral("objectName: \"callMenuMicGainSlider\"")),
                 "the in-call device menu has no level control");
        QVERIFY(menu.contains(QStringLiteral("to: 200")));
        QVERIFY(menu.contains(QStringLiteral(
            "objectName: \"callMenuMicGainNeutralMark\"")));
        QVERIFY(menu.contains(
            QStringLiteral("objectName: \"callMenuMicGainReset\"")));

        QVERIFY2(menu.contains(
                     QStringLiteral("value: app.settings.microphoneGain")),
                 "the menu's level is not bound to the stored setting, so it "
                 "cannot follow a change made in Settings");
        QVERIFY2(menu.contains(QStringLiteral(
                     "onMoved: app.settings.microphoneGain = Math.round(value)")),
                 "the menu's level does not WRITE the stored setting — "
                 "SfuCallController reaches the engine's volume element only "
                 "through microphoneGainChanged, so a local-only slider would "
                 "move and change nothing");
        QVERIFY2(!code(raw).contains(QStringLiteral("onValueChanged")),
                 "the level must react to onMoved, not onValueChanged — the "
                 "latter also fires when the binding delivers a value that "
                 "came FROM the store, and writes it straight back");
        QVERIFY2(!code(raw).contains(QStringLiteral("QSettings")),
                 "no QML surface may touch QSettings");
    }

    void theCallMenuHeightDoesNotJumpWhenTheMicrophoneGainCrosses100()
    {
        AppController controller(AppController::MockBackend);
        SettingsManager *settings = controller.settings();
        QVERIFY(settings);
        settings->setMicrophoneGain(99);
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 800
    height: 900
    property alias menu: m
    CallDeviceMenu { id: m; kind: "microphone" }
}
)"), QUrl(QStringLiteral("qrc:/callmenugainheighttest.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        QVERIFY(owner != nullptr);
        auto *menu = owner->property("menu").value<QObject *>();
        QVERIFY(menu != nullptr);
        QVERIFY(QMetaObject::invokeMethod(menu, "open"));
        QTRY_VERIFY_WITH_TIMEOUT(menu->property("visible").toBool(), 3000);
        settle(5);

        auto *slider = menu->findChild<QQuickItem *>(
            QStringLiteral("callMenuMicGainSlider"));
        auto *gainRow = menu->findChild<QQuickItem *>(
            QStringLiteral("callMenuMicGainRow"));
        auto *reset = menu->findChild<QQuickItem *>(
            QStringLiteral("callMenuMicGainReset"));
        QVERIFY2(slider && gainRow && reset,
                 "the in-call menu lost its microphone gain rows");
        QVERIFY(gainRow->property("visible").toBool());

        auto heightsAt = [&settings, slider, gainRow, menu](
                             int gain, qreal &rowHeight, qreal &menuHeight) {
            settings->setMicrophoneGain(gain);
            settle(5);
            QCOMPARE(int(slider->property("value").toDouble()), gain);
            rowHeight = gainRow->property("implicitHeight").toReal();
            menuHeight = menu->property("implicitHeight").toReal();
            QVERIFY2(rowHeight > 0 && menuHeight > rowHeight,
                     "the menu height was not realised");
        };

        qreal row99 = 0, menu99 = 0, row101 = 0, menu101 = 0, row100 = 0,
              menu100 = 0;
        heightsAt(99, row99, menu99);
        const qreal reset99 = reset->property("implicitHeight").toReal();
        QVERIFY(reset->property("visible").toBool());

        heightsAt(101, row101, menu101);
        QVERIFY2(qAbs(row101 - row99) < 0.01 && qAbs(menu101 - menu99) < 0.01,
                 qPrintable(QStringLiteral(
                     "gain row %1 -> %2, menu %3 -> %4 across 100%")
                                 .arg(row99).arg(row101)
                                 .arg(menu99).arg(menu101)));
        QVERIFY(reset->property("visible").toBool());

        heightsAt(100, row100, menu100);
        QVERIFY2(qAbs(row100 - row99) < 0.01 && qAbs(menu100 - menu99) < 0.01,
                 qPrintable(QStringLiteral(
                     "gain row %1 -> %2, menu %3 -> %4 at 100%")
                                 .arg(row99).arg(row100)
                                 .arg(menu99).arg(menu100)));
        QVERIFY(!reset->property("visible").toBool());
        QCOMPARE(reset->property("implicitHeight").toReal(), reset99);

        auto *warning = menu->findChild<QQuickItem *>(
            QStringLiteral("callMenuMicGainClipWarning"));
        QVERIFY(warning);
        settings->setMicrophoneGain(101);
        settle(5);
        QVERIFY(warning->property("visible").toBool());
        settings->setMicrophoneGain(100);
        settle(5);
        QVERIFY(!warning->property("visible").toBool());
    }

    void theCallMenuMicrophoneSliderIsReachedByKeyboard()
    {
        CameraSettingsStub settings;
        settings.setMicrophoneGain(80);
        CameraDevicesStub devices;
        CameraUiApp app(&devices, &settings);

        QQmlEngine engine;
        engine.rootContext()->setContextProperty("app", &app);
        QQuickWindow window;
        window.resize(400, 600);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import MatrixClient
Item {
    width: 400
    height: 600
    CallDeviceChevron {
        objectName: "fixtureMicChevron"
        kind: "microphone"
        x: 20
        y: 20
    }
}
)"), QUrl(QStringLiteral("qrc:/micmenukeyboard.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        auto *outer = qobject_cast<QQuickItem *>(owner.get());
        QVERIFY2(outer != nullptr, "the keyboard fixture must instantiate");
        outer->setParentItem(window.contentItem());
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        settle();

        auto *chevron =
            outer->findChild<QQuickItem *>(QStringLiteral("fixtureMicChevron"));
        QVERIFY(chevron != nullptr);
        chevron->forceActiveFocus();
        settle();
        QVERIFY(chevron->hasActiveFocus());

        auto *menu =
            chevron->findChild<QObject *>(QStringLiteral("callDeviceMenu"));
        QVERIFY(menu != nullptr);
        QMetaObject::invokeMethod(chevron, "openMenu");
        QTRY_VERIFY(menu->property("opened").toBool());
        QTRY_VERIFY(menu->property("activeFocus").toBool());

        auto *slider = menu->findChild<QQuickItem *>(
            QStringLiteral("callMenuMicGainSlider"));
        QVERIFY2(slider != nullptr, "the menu lost its microphone slider");
        auto *reset = menu->findChild<QQuickItem *>(
            QStringLiteral("callMenuMicGainReset"));
        QVERIFY(reset != nullptr);

        for (int i = 0; i < 12 && !slider->hasActiveFocus(); ++i) {
            QTest::keyClick(&window, Qt::Key_Down);
            settle();
        }
        qInfo() << "after Down navigation: menu currentIndex ="
                << menu->property("currentIndex").toInt()
                << "slider activeFocusOnTab ="
                << slider->property("activeFocusOnTab").toBool()
                << "window activeFocusItem ="
                << (window.activeFocusItem()
                        ? window.activeFocusItem()->objectName()
                        : QStringLiteral("(null)"));
        QVERIFY2(slider->hasActiveFocus(),
                 "Down navigation never reached the in-call microphone slider");
        QCOMPARE(settings.microphoneGain(), 80);

        auto press = [&](Qt::Key key, int expected) {
            QTest::keyClick(&window, key);
            settle();
            QCOMPARE(settings.microphoneGain(), expected);
            QVERIFY(slider->hasActiveFocus());
        };
        press(Qt::Key_Up, 81);
        press(Qt::Key_Right, 82);
        press(Qt::Key_Down, 81);
        press(Qt::Key_Left, 80);
        press(Qt::Key_PageUp, 90);
        press(Qt::Key_PageDown, 80);

        QTest::keyClick(&window, Qt::Key_Tab);
        settle();
        QVERIFY(!slider->hasActiveFocus());
        QVERIFY2(reset->hasActiveFocus(),
                 "Tab did not move on from the slider to the next menu item");
        QVERIFY(menu->property("opened").toBool());

        QTest::keyClick(&window, Qt::Key_Up);
        settle();
        QVERIFY2(slider->hasActiveFocus(),
                 "Up from the next item did not return to the slider");

        press(Qt::Key_Home, 0);
        press(Qt::Key_End, 200);
    }

    void theCallMenuPointsAtTheSoundSectionOfSettings()
    {
        const QString menu =
            normalized(code(read(QStringLiteral(QML_DIR "/CallDeviceMenu.qml"))));
        QVERIFY(!menu.isEmpty());
        QVERIFY2(menu.contains(
                     QStringLiteral("app.showSettingsSection(\"sound\")")),
                 "the call's device menu offers no way to the rest of the "
                 "sound settings");

        const QString screen =
            normalized(code(read(QStringLiteral(QML_DIR "/SettingsScreen.qml"))));
        QVERIFY(!screen.isEmpty());
        QVERIFY2(screen.contains(
                     QStringLiteral("visible: root.section === \"sound\"")),
                 "SettingsScreen has no pane for the \"sound\" section the "
                 "call menu links to");
        QVERIFY2(screen.contains(QStringLiteral("sectionKey: \"sound\"")),
                 "the sound section has no navigation row, so it is reachable "
                 "only by deep link");

        QCOMPARE(screen.count(
                     QStringLiteral("objectName: \"callDeviceSettings\"")), 1);
    }

    void everyIconTheVolumeSurfacesAskForIsInTheBundledSubset()
    {
        const QString icons = read(QStringLiteral(QML_DIR "/IconGlyphs.js"));
        QVERIFY(!icons.isEmpty());
        for (const auto &name : {"volume_up", "volume_off", "graphic_eq",
                                 "mic", "settings"}) {
            QVERIFY2(icons.contains(
                         QStringLiteral("\"%1\":").arg(QLatin1String(name))),
                     qPrintable(QStringLiteral("icon '%1' is not mapped")
                                    .arg(QLatin1String(name))));
        }
    }

    void everyGlobalShortcutRowIsActuallyBoundInQml()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);

        QDir dir(QStringLiteral(QML_DIR));
        QVERIFY2(dir.exists(), QML_DIR);
        const auto files =
            dir.entryList({ QStringLiteral("*.qml") }, QDir::Files);
        QVERIFY(!files.isEmpty());
        QString all;
        for (const QString &name : files)
            all += code(read(dir.filePath(name)));

        QVERIFY2(all.count(QStringLiteral("sequenceFor(")) > 10,
                 "the sweep found almost no sequenceFor() call sites, so it is "
                 "matching the wrong thing and would pass on anything");

        QVERIFY2(all.contains(QStringLiteral("timelineActionForKey(")),
                 "no view resolves timeline keys, so the TimelineContext "
                 "rows below cannot be wired");
        QVERIFY2(all.contains(QStringLiteral("messageSelectionActionForKey(")),
                 "no view resolves message-selection keys, so the "
                 "MessageSelectionContext rows below cannot be wired");

        QStringList unwired;
        int timelineRows = 0;
        int selectionRows = 0;
        int dialogRows = 0;
        int settingsRows = 0;
        int repliesRows = 0;
        int composerRows = 0;
        const QStringList dialogFiles = {
            QStringLiteral("ActivityCenterPanel.qml"),
            QStringLiteral("QuickSwitcher.qml"),
        };
        for (int row = 0; row < registry.rowCount(); ++row) {
            const QModelIndex idx = registry.index(row);
            const int context =
                registry.data(idx, ShortcutRegistry::ContextRole).toInt();
            if (context == ShortcutRegistry::EditorContext)
                continue;
            const QString id =
                registry.data(idx, ShortcutRegistry::IdRole).toString();
            if (context == ShortcutRegistry::ComposerInsertContext
                || context == ShortcutRegistry::ComposerNormalContext) {
                ++composerRows;
                const bool handler =
                    context == ShortcutRegistry::ComposerInsertContext
                        ? (all.contains(QStringLiteral("_vimInsertEscape("))
                           || all.contains(QStringLiteral("vimInsertEscape(")))
                        : (all.contains(QStringLiteral("_vimNormalEscape("))
                           || all.contains(QStringLiteral("vimNormalEscape(")));
                if (!all.contains(QStringLiteral("\"%1\"").arg(id))
                    || !all.contains(QStringLiteral("actionChords("))
                    || !all.contains(QStringLiteral("actionMatches("))
                    || !handler)
                    unwired.append(id);
                continue;
            }
            if (context == ShortcutRegistry::SettingsContext) {
                ++settingsRows;
                const QString source = code(read(dir.filePath(QStringLiteral("SettingsScreen.qml"))));
                if (!source.contains(QStringLiteral("action === \"%1\"").arg(id)))
                    unwired.append(id);
                continue;
            }
            if (context == ShortcutRegistry::DialogContext) {
                ++dialogRows;
                // Activity and the quick switcher deliberately ignore Submit.
                const QStringList files = id == QStringLiteral("dialog.submit")
                    ? QStringList{QStringLiteral("ForwardRoomPickerKeys.qml"),
                                  QStringLiteral("MessageDelegate.qml")}
                    : dialogFiles;
                for (const QString &file : files) {
                    const QString source = code(read(dir.filePath(file)));
                    if (!source.contains(QStringLiteral("dialogActionForKey("))
                        || (!source.contains(QStringLiteral("action === \"%1\"").arg(id))
                            && !source.contains(QStringLiteral("case \"%1\":").arg(id))))
                        unwired.append(id + QStringLiteral(" in ") + file);
                }
                continue;
            }
            if (context == ShortcutRegistry::RepliesPopupContext) {
                ++repliesRows;
                const QString source = code(read(dir.filePath(QStringLiteral("MessageDelegate.qml"))));
                if (!source.contains(QStringLiteral("repliesPopupActionForKey("))
                    || !source.contains(QStringLiteral("action === \"%1\"").arg(id)))
                    unwired.append(id);
                continue;
            }
            if (context == ShortcutRegistry::MessageSelectionContext) {
                ++selectionRows;
                if (!all.contains(QStringLiteral("case \"%1\":").arg(id)))
                    unwired.append(id);
                continue;
            }
            if (context == ShortcutRegistry::TimelineContext) {
                ++timelineRows;
                if (!all.contains(QStringLiteral("case \"%1\":").arg(id)))
                    unwired.append(id);
                continue;
            }
            if (!all.contains(QStringLiteral("sequenceFor(\"%1\")").arg(id)))
                unwired.append(id);
        }
        QVERIFY2(timelineRows >= 4, "no TimelineContext rows were checked");
        QCOMPARE(dialogRows, 6);
        QCOMPARE(settingsRows, 6);
        QCOMPARE(repliesRows, 3);
        QCOMPARE(composerRows, 2);
        const QString settingsSource = code(read(dir.filePath(QStringLiteral("SettingsScreen.qml"))));
        QVERIFY(settingsSource.contains(QStringLiteral("installSettingsNavigation(root)")));
        for (const QString &id : {QStringLiteral("dialog.previousItem"),
                                 QStringLiteral("dialog.nextItem"), QStringLiteral("dialog.close")})
            QVERIFY2(settingsSource.contains(QStringLiteral("action === \"%1\"").arg(id)), qPrintable(id));
        QVERIFY2(selectionRows >= 5,
                 "no MessageSelectionContext rows were checked");
        QVERIFY2(unwired.isEmpty(),
                 qPrintable(QStringLiteral(
                                "these registry rows report a key and do "
                                "nothing — no Shortcut in qml/ asks for them: "
                                "%1")
                                .arg(unwired.join(QStringLiteral(", ")))));
    }

    void theStartCallKeyIsGatedLikeTheCallButton()
    {
        const QString button = normalized(
            code(read(QStringLiteral(QML_DIR "/TimelinePane.qml"))));
        const QString shell = normalized(
            code(read(QStringLiteral(QML_DIR "/MainScreen.qml"))));
        QVERIFY(!button.isEmpty());
        QVERIFY(!shell.isEmpty());

        const QString vis =
            QStringLiteral("property bool available: app.callGateRevision >= 0"
                           " && pane.roomId !== \"\""
                           " && app.canStartCall");
        const int from = button.indexOf(vis);
        QVERIFY2(from >= 0,
                 "TimelinePane's call button no longer opens with "
                 "callGateRevision, then currentRoomId + canStartCall; a "
                 "revision read after a false canStartCall() is never bound");
        const int to = button.indexOf(QStringLiteral(" enabled:"), from);
        QVERIFY2(to > from, "the call button's available: expression is not "
                            "terminated by an enabled: property");
        const char *kGate = "property bool available:";
        const QString expr =
            button.mid(from + int(qstrlen(kGate)), to - from
                       - int(qstrlen(kGate)))
                .trimmed();

        QStringList clauses;
        int depth = 0;
        int last = 0;
        for (int i = 0; i < expr.size(); ++i) {
            const QChar c = expr.at(i);
            if (c == QLatin1Char('('))
                ++depth;
            else if (c == QLatin1Char(')'))
                --depth;
            else if (depth == 0 && c == QLatin1Char('&')
                     && i + 1 < expr.size()
                     && expr.at(i + 1) == QLatin1Char('&')) {
                clauses << expr.mid(last, i - last).trimmed();
                last = i + 2;
            }
        }
        clauses << expr.mid(last).trimmed();
        clauses.removeAll(QString());

        QVERIFY2(expr.contains(QStringLiteral("app.callGateRevision")),
                 "the call button gates on canStartCall() without reading "
                 "callGateRevision, so RTC state arriving after the room was "
                 "opened never reaches the button");

        QVERIFY2(clauses.size() >= 4,
                 qPrintable(QStringLiteral("only %1 conjuncts came out of the "
                                           "call button's gate — the slice is "
                                           "wrong and this case is vacuous")
                                .arg(clauses.size())));

        const int at = shell.indexOf(
            QStringLiteral("sequenceFor(\"call.startCall\")"));
        QVERIFY2(at >= 0, "no Shortcut in MainScreen.qml asks for "
                          "call.startCall");
        const int end = shell.indexOf(QStringLiteral("onActivated"), at);
        QVERIFY2(end > at, "the call.startCall Shortcut has no onActivated");
        const QString gate = shell.mid(at, end - at);
        const int revisionAt = gate.indexOf(QStringLiteral("app.callGateRevision"));
        const int gateAt = gate.indexOf(QStringLiteral("app.canStartCall("));
        QVERIFY2(revisionAt >= 0 && gateAt > revisionAt,
                 "the call.startCall Shortcut reads callGateRevision after "
                 "canStartCall(), so while that is false it is never bound");

        for (const QString &clause : std::as_const(clauses)) {
            QString focusClause = clause;
            focusClause.replace(QStringLiteral("pane.roomId"),
                                QStringLiteral("app.currentRoomId"));
            QVERIFY2(gate.contains(focusClause),
                     qPrintable(QStringLiteral(
                                    "the call.startCall shortcut is missing "
                                    "'%1', which the call button gates on — "
                                    "the key can act where the button refuses")
                                    .arg(focusClause)));
        }
    }

    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        qputenv("XDG_DATA_HOME", m_configHome.filePath(QStringLiteral("data")).toUtf8());
        QCoreApplication::setOrganizationName(
            QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("call-ui-contract-test"));
    }

    void hearYourselfSurvivesReopeningSettingsAtGroupCallStart()
    {
        AppController app(AppController::MockBackend, false, [](QObject *parent) {
            return std::make_unique<InMemorySecretStore>(parent);
        });
        auto *tester = app.audioTester();
        if (!tester->built())
            QSKIP("The microphone tester requires the call media engine");
        tester->setTestSourceMode(true);
        tester->setRuntimeAvailable(true);
        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("app"), &app);
        QQmlComponent component(&engine);
        component.loadFromModule(QStringLiteral("MatrixClient"),
                                 QStringLiteral("CallDeviceSettings"));
        std::unique_ptr<QObject> page(component.create());
        QVERIFY2(page != nullptr, qPrintable(component.errorString()));
        const auto checkbox = [&] {
            return page->findChild<QObject *>(QStringLiteral("microphoneTestPlayBack"));
        };
        QVERIFY(checkbox());
        QVERIFY(checkbox()->property("enabled").toBool());
        QVERIFY(checkbox()->property("checked").toBool());
        QVERIFY(checkbox()->setProperty("checked", false));
        QVERIFY(QMetaObject::invokeMethod(checkbox(), "toggled"));
        page.reset();

        app.groupCall()->beginMembershipPublishForTest(
            QStringLiteral("!call:mock.local"), QStringLiteral("https://focus.invalid"), false);
        QVERIFY(tester->blockedByCall());
        page.reset(component.create());
        QVERIFY2(page != nullptr, qPrintable(component.errorString()));
        QVERIFY(checkbox());
        QVERIFY(!checkbox()->property("checked").toBool());
        QCOMPARE(app.settings()->property("microphoneTestPlayback"), QVariant(false));
        QCOMPARE(tester->mode(), AudioDeviceTester::Mode::Idle);
        QVERIFY(!tester->pipelineRunningForTest());
        app.settings()->flushPendingWrites();
        SettingsManager reopened;
        QCOMPARE(reopened.property("microphoneTestPlayback"), QVariant(false));

        QVERIFY(checkbox()->property("enabled").toBool());
        QVERIFY(checkbox()->setProperty("checked", true));
        QVERIFY(QMetaObject::invokeMethod(checkbox(), "toggled"));
        QVERIFY(!tester->startMicrophoneTest(true));
        QCOMPARE(tester->error(), QStringLiteral("in_call"));
        QCOMPARE(tester->mode(), AudioDeviceTester::Mode::Idle);
        app.groupCall()->leave();
        app.settings()->flushPendingWrites();
        SettingsManager afterCall;
        QCOMPARE(afterCall.property("microphoneTestPlayback"), QVariant(true));
    }

    void aRingingLegacyCallDoesNotBlockDeviceTests()
    {
        AppController app(AppController::MockBackend);
        QSignalSpy loginSpy(app.auth(), &AuthManager::loginSucceeded);
        app.auth()->login(QStringLiteral("https://mock.local"),
                          QStringLiteral("alice"),
                          QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));
        auto *tester = app.audioTester();
        QVERIFY(tester != nullptr);
        QVERIFY(!tester->blockedByCall());

        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock != nullptr);
        addLegacyCallMember(mock, app.auth()->currentUserId());
        CallSignal invite;
        invite.kind = CallSignal::Kind::Invite;
        invite.roomId = kLegacyCallRoom;
        invite.eventId = QStringLiteral("$invite-gt171");
        invite.sender = QStringLiteral("@bob:mock.local");
        invite.callId = QStringLiteral("gt171-call");
        invite.partyId = QStringLiteral("peer-party");
        invite.lifetimeMs = 60000;
        invite.originServerTs = QDateTime::currentMSecsSinceEpoch();
        mock->emitCallSignalForTest(invite);
        QTRY_COMPARE_WITH_TIMEOUT(app.calls()->state(),
                                  CallController::State::Ringing, 3000);
        QVERIFY2(!tester->blockedByCall(),
                 "a ringing legacy call holds no media yet, so the device "
                 "tests must not read as blocked by a call");

        app.groupCall()->beginMembershipPublishForTest(
            QStringLiteral("!call:mock.local"),
            QStringLiteral("https://focus.invalid"), false);
        QVERIFY(tester->blockedByCall());
        app.groupCall()->leave();
        QVERIFY2(!tester->blockedByCall(),
                 "after the group join tore down, blockedByCall stayed set "
                 "while only the ringing legacy session remained");

        QVERIFY(app.calls()->rejectIncoming());
    }

    void theRoomRowCallGlyphNeverAsksForARefresh()
    {
        const QString glyph = read(QStringLiteral(QML_DIR "/RoomCallGlyph.qml"));
        QVERIFY2(!glyph.isEmpty(), "RoomCallGlyph.qml is missing");
        QVERIFY2(glyph.contains(QStringLiteral("app.rtc.hasLiveSession")),
                 "the glyph does not ask whether a call is live");
        QVERIFY2(!glyph.contains(QStringLiteral("app.rtc.refresh")),
                 "the room-row call glyph refreshes the session itself, which "
                 "is one /state request per idle room in the list");
        QVERIFY2(glyph.contains(QStringLiteral("onSessionChanged")),
                 "the glyph never re-reads, so it freezes on whatever was "
                 "known when the row was built");
        QVERIFY2(glyph.contains(QStringLiteral("Loader")),
                 "the glyph's Icon is not behind a Loader, so every room row "
                 "adds a permanent viewport observer");

        for (const QString &file : { QStringLiteral(QML_DIR "/RoomDelegate.qml"),
                                     QStringLiteral(QML_DIR "/ChannelDelegate.qml") }) {
            const QString source = read(file);
            QVERIFY(!source.isEmpty());
            QVERIFY2(source.contains(QStringLiteral("RoomCallGlyph")),
                     qPrintable(QStringLiteral("%1 shows no call indicator")
                                    .arg(file)));
            QVERIFY2(!source.contains(QStringLiteral("app.rtc.hasLiveSession")),
                     qPrintable(QStringLiteral(
                         "%1 reimplements the call indicator instead of using "
                         "the shared component").arg(file)));
        }
    }

    void theMemberRosterStaysCompact()
    {
        const QString panel = read(QStringLiteral(QML_DIR "/RoomInfoPanel.qml"));
        QVERIFY(!panel.isEmpty());

        QVERIFY2(panel.contains(QStringLiteral("id: memberSearch")),
                 "the member search field is gone");
        const int searchAt = panel.indexOf(QStringLiteral("id: memberSearch"));
        const int listAt = panel.indexOf(QStringLiteral("id: memberList"));
        QVERIFY(searchAt > 0 && listAt > searchAt);
        const QString chrome = panel.mid(searchAt, listAt - searchAt);
        for (const QString &glyph : { QStringLiteral("person_search"),
                                      QStringLiteral("unfold_more"),
                                      QStringLiteral("person_add") }) {
            QVERIFY2(chrome.contains(glyph),
                     qPrintable(QStringLiteral(
                         "the %1 control left the search row, so the roster "
                         "has a second row of chrome above it again")
                                    .arg(glyph)));
        }
        QVERIFY2(!chrome.contains(QStringLiteral("text: qsTr(\"A to Z\")")),
                 "the sort control went back to a text button");

        const QString list = panel.mid(listAt);
        QVERIFY2(list.contains(QStringLiteral("font.pixelSize: AppTheme.textTitle")),
                 "the member name does not follow the text-size slider");
        QVERIFY2(list.contains(QStringLiteral("Math.max(34, AppTheme.textTitle")),
                 "the member row height is a literal again, so it clips its "
                 "own text at a larger slider position");
        QVERIFY2(list.contains(QStringLiteral("Math.max(24, AppTheme.textTitle")),
                 "the member avatar no longer follows the row");
        QVERIFY2(list.contains(QStringLiteral("spacing: 3")),
                 "the member rows touch, so two names read as one block");
        const QString clean = code(panel);
        const int tabsAt = clean.indexOf(QStringLiteral("objectName: \"roomInfoTabs\""));
        QVERIFY(tabsAt > 0);
        const int tabsEnd = clean.indexOf(QStringLiteral("onActivated:"), tabsAt);
        QVERIFY(tabsEnd > tabsAt);
        const QString tabs = clean.mid(tabsAt, tabsEnd - tabsAt);
        QVERIFY2(tabs.contains(QStringLiteral("dense:")),
                 "the tab window no longer contains the control it scans");
        QVERIFY2(!tabs.contains(QStringLiteral("section === \"people\"")),
                 "the section tabs still resize themselves when People is "
                 "selected");
        QVERIFY2(tabs.contains(QStringLiteral("fitWidth: true"))
                     && tabs.contains(QStringLiteral("Layout.fillWidth: true")),
                 "the tab strip cannot compact into the panel: fitWidth only "
                 "acts on a width the host actually gives it, so without "
                 "fillWidth the row keeps its implicit width and the last tab "
                 "runs off the edge");

        const QString pane = read(QStringLiteral(QML_DIR "/TimelinePane.qml"));
        QVERIFY(!pane.isEmpty());
        QVERIFY2(pane.contains(QStringLiteral("Math.min(app.settings.sidePanelWidth")),
                 "the info panel takes its stored width uncapped, so a window "
                 "narrower than it was dragged in pushes the panel off the "
                 "right edge");
        QVERIFY2(panel.contains(QStringLiteral("clip: true")),
                 "the info panel does not clip, so anything wider than it "
                 "paints over the timeline");

        const int rowAt = panel.indexOf(QStringLiteral("id: memberRowComponent"));
        QVERIFY2(rowAt > 0, "the member row component is gone");
        const int rowEnd = panel.indexOf(QStringLiteral("visible: root.section === \"widgets\""), rowAt);
        QVERIFY2(rowEnd > rowAt,
                 "the section after the roster is gone: re-anchor this scope "
                 "rather than deleting the bound, or the check silently "
                 "covers the whole file");
        const QString row = panel.mid(rowAt, rowEnd - rowAt);
        QVERIFY2(!row.contains(QRegularExpression(
                     QStringLiteral("font\\.pixelSize:\\s*\\d"))),
                 "a member row sets a fixed font size, so it ignores the "
                 "text-size slider every other surface honours");
        QVERIFY2(!row.contains(QStringLiteral("AppTheme.scaled(AppTheme.text")),
                 "the member row scales an already-scaled text token twice");
    }

    void compactCallControlsStayInsideTheBoxTheLayoutGivesThem()
    {
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));

        QQmlEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQuickWindow window;
        window.resize(900, 90);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import QtQuick.Layouts
import MatrixClient
Item {
    id: outer
    width: 900
    height: 90
    RowLayout {
        anchors.fill: parent
        spacing: 8
        // Stands in for the speaker bubbles: the elastic cell that takes
        // whatever the controls do not.
        Item {
            objectName: "fixtureElastic"
            Layout.fillWidth: true
            implicitHeight: 10
        }
        CallHeaderBar {
            objectName: "fixtureCompactDock"
            previewMode: true
            placement: "dock"
            compact: true
        }
        // Stands in for the collapse button, which is what the control row
        // was drawing straight through.
        Rectangle {
            objectName: "fixtureTrailing"
            implicitWidth: 30
            implicitHeight: 30
            color: "transparent"
        }
    }
}
)"), QUrl(QStringLiteral("qrc:/callcompactdocktest.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        auto *outer = qobject_cast<QQuickItem *>(owner.get());
        QVERIFY2(outer != nullptr, "the fixture must instantiate");

        outer->setParentItem(window.contentItem());
        window.show();
        settle();
        outer->polish();
        settle();

        auto *dock =
            outer->findChild<QQuickItem *>(QStringLiteral("fixtureCompactDock"));
        QVERIFY(dock != nullptr);
        auto *trailing =
            outer->findChild<QQuickItem *>(QStringLiteral("fixtureTrailing"));
        QVERIFY(trailing != nullptr);
        QVERIFY2(dock->property("visible").toBool(),
                 "previewMode no longer shows the bar, so this fixture proves "
                 "nothing");

        QTRY_VERIFY(dock->width() > 0.0);
        QVERIFY2(dock->width() > 100.0,
                 qPrintable(QStringLiteral("the compact control row was given "
                                           "%1 px by its layout — it reports "
                                           "no implicit width, so its controls "
                                           "draw over whatever is beside it")
                                .arg(dock->width())));

        const qreal trailingLeft =
            trailing->mapToItem(outer, QPointF(0, 0)).x();
        for (const auto &name : { "callBarMicButton", "callBarDeafenButton",
                                  "callBarCameraButton",
                                  "callBarScreenShareButton",
                                  "callBarHangUpButton" }) {
            auto *control = dock->findChild<QQuickItem *>(QLatin1String(name));
            QVERIFY2(control != nullptr,
                     qPrintable(QStringLiteral("missing %1")
                                    .arg(QLatin1String(name))));
            const qreal left = control->mapToItem(outer, QPointF(0, 0)).x();
            const qreal right =
                control->mapToItem(outer, QPointF(control->width(), 0)).x();
            QVERIFY2(right <= trailingLeft + 0.5,
                     qPrintable(QStringLiteral("%1 ends at %2, past the "
                                               "trailing control at %3 — the "
                                               "compact dock is drawing "
                                               "through its neighbour")
                                    .arg(QLatin1String(name))
                                    .arg(right)
                                    .arg(trailingLeft)));
            const qreal dockLeft = dock->mapToItem(outer, QPointF(0, 0)).x();
            QVERIFY2(left >= dockLeft - 0.5,
                     qPrintable(QStringLiteral("%1 starts at %2, left of the "
                                               "bar's own box at %3")
                                    .arg(QLatin1String(name))
                                    .arg(left)
                                    .arg(dockLeft)));
        }
    }

    void aTileNameplateNeverOverflowsItsOwnPill()
    {
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));

        QQmlEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQuickWindow window;
        window.resize(400, 220);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import MatrixClient
Item {
    id: outer
    width: 400
    height: 220
    CallParticipantTile {
        objectName: "fixtureTile"
        width: 140
        height: 88
        compact: true
        identity: "PA_one"
        userId: "@bartholomew:mock.local"
        displayName: "Bartholomew Featherstonehaugh III"
        micKnown: true
        micMuted: true
    }
    CallShareTile {
        objectName: "fixtureShare"
        y: 96
        width: 140
        height: 88
        compact: true
        shareId: "S1"
        // No ownerIdentity ON PURPOSE: the label does not need one, and an
        // identity would activate the tile's VideoOutput, which drags Qt
        // Multimedia (and its ~1 s first-sink cost) into a layout test.
        ownerDisplayName: "Bartholomew Featherstonehaugh III"
    }
}
)"), QUrl(QStringLiteral("qrc:/callnameplatetest.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        auto *outer = qobject_cast<QQuickItem *>(owner.get());
        QVERIFY2(outer != nullptr, "the fixture must instantiate");

        outer->setParentItem(window.contentItem());
        window.show();
        settle();
        outer->polish();
        settle();

        const auto check = [&](const char *tileName, const char *plateName,
                               const char *rowName) {
            auto *tile =
                outer->findChild<QQuickItem *>(QLatin1String(tileName));
            QVERIFY2(tile != nullptr, tileName);
            auto *plate =
                tile->findChild<QQuickItem *>(QLatin1String(plateName));
            QVERIFY2(plate != nullptr,
                     qPrintable(QStringLiteral("%1 is gone, so this test "
                                               "measures nothing")
                                    .arg(QLatin1String(plateName))));
            auto *row = tile->findChild<QQuickItem *>(QLatin1String(rowName));
            QVERIFY2(row != nullptr, rowName);
            QTRY_VERIFY(plate->width() > 0.0 && row->width() > 0.0);
            QVERIFY2(plate->width() <= tile->width() + 0.5,
                     qPrintable(QStringLiteral("%1 is %2 wide on a %3 px tile")
                                    .arg(QLatin1String(plateName))
                                    .arg(plate->width())
                                    .arg(tile->width())));
            QVERIFY2(row->width() > 0.0,
                     "the nameplate row has no width at all");
            QVERIFY2(row->width() <= plate->width() + 0.5,
                     qPrintable(QStringLiteral("the nameplate row is %1 wide "
                                               "inside a %2 px pill — the name "
                                               "is running out past its own "
                                               "plate instead of eliding")
                                    .arg(row->width())
                                    .arg(plate->width())));
        };
        check("fixtureTile", "callTileNameplate", "callTileNameplateRow");
        check("fixtureShare", "callShareNameplate", "callShareNameplateRow");
    }

    void anUndecodableCodecIsNamedInTheTileInsteadOfWaiting()
    {
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));

        QQmlEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQuickWindow window;
        window.resize(700, 400);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import MatrixClient
Item {
    width: 700
    height: 400
    CallShareTile {
        objectName: "waiting"
        width: 240; height: 168
        shareId: "S1"; ownerDisplayName: "Bartholomew"
    }
    CallShareTile {
        objectName: "wide"
        x: 250; width: 240; height: 168
        shareId: "S2"; ownerDisplayName: "Bartholomew"
        unsupportedCodec: "AV1"
    }
    CallShareTile {
        objectName: "compact"
        y: 180; width: 148; height: 96
        compact: true
        shareId: "S3"; ownerDisplayName: "Bartholomew Featherstonehaugh III"
        unsupportedCodec: "AV1"
    }
    CallParticipantTile {
        objectName: "camera"
        x: 250; y: 180; width: 140; height: 88
        identity: "PA_one"; displayName: "Bartholomew"
        unsupportedCodec: "AV1"
    }
    CallParticipantTile {
        objectName: "plainCamera"
        x: 400; y: 180; width: 140; height: 88
        identity: "PA_two"; displayName: "Bartholomew"
    }
}
)"), QUrl(QStringLiteral("qrc:/callcodectest.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        auto *outer = qobject_cast<QQuickItem *>(owner.get());
        QVERIFY2(outer != nullptr, "the fixture must instantiate");
        outer->setParentItem(window.contentItem());
        window.show();
        settle();

        const auto status = [&](const char *tile) {
            auto *item = outer->findChild<QQuickItem *>(QLatin1String(tile));
            return item ? item->findChild<QQuickItem *>(
                              QStringLiteral("callShareStatus"))
                        : nullptr;
        };
        QVERIFY(status("waiting"));
        QVERIFY(!status("waiting")->property("text").toString().contains(
            QLatin1String("AV1")));
        for (const char *name : {"wide", "compact"}) {
            QQuickItem *text = status(name);
            QVERIFY2(text != nullptr, name);
            const QString shown = text->property("text").toString();
            QVERIFY2(shown.contains(QLatin1String("AV1 isn't supported")),
                     qPrintable(shown));
            QVERIFY2(!text->property("truncated").toBool(), name);
            auto *tile = outer->findChild<QQuickItem *>(QLatin1String(name));
            auto *plate = tile->findChild<QQuickItem *>(
                QStringLiteral("callShareNameplate"));
            QVERIFY(plate != nullptr);
            QTRY_VERIFY(text->height() > 0.0 && plate->height() > 0.0);
            const qreal bottom =
                text->mapToItem(tile, QPointF(0, text->height())).y();
            const qreal plateTop = plate->mapToItem(tile, QPointF(0, 0)).y();
            QVERIFY2(bottom <= plateTop + 0.5,
                     qPrintable(QStringLiteral("%1: the reason ends at %2, "
                                               "under the nameplate at %3")
                                    .arg(QLatin1String(name))
                                    .arg(bottom).arg(plateTop)));
        }

        const auto badge = [&](const char *tile) {
            return outer->findChild<QQuickItem *>(QLatin1String(tile))
                ->findChild<QQuickItem *>(
                    QStringLiteral("callTileUnsupportedCodec"));
        };
        QVERIFY(badge("camera") != nullptr);
        QVERIFY(badge("camera")->property("tooltip").toString().contains(
            QLatin1String("AV1 isn't supported")));
        QVERIFY(badge("plainCamera") == nullptr);
    }

    void onlyTheAffectedTileWarnsAboutBlockedMedia()
    {
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));

        QQmlEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQuickWindow window;
        window.resize(500, 260);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import MatrixClient
Item {
    width: 500
    height: 260
    CallParticipantTile {
        objectName: "blockedTile"
        width: 160; height: 100
        identity: "PA_blocked"
        displayName: "Blocked"
        mediaBlockReason: "missing_key"
    }
    CallParticipantTile {
        objectName: "cleanTile"
        x: 180; width: 160; height: 100
        identity: "PA_clean"
        displayName: "Clean"
    }
    CallParticipantTile {
        objectName: "trustTile"
        y: 120; width: 160; height: 100
        identity: "PA_trust"
        displayName: "Untrusted"
        mediaBlockReason: "device_trust_refused"
    }
}
)"), QUrl(QStringLiteral("qrc:/callmediablocktest.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        auto *outer = qobject_cast<QQuickItem *>(owner.get());
        QVERIFY2(outer != nullptr, "the fixture must instantiate");
        outer->setParentItem(window.contentItem());
        window.show();
        settle();

        auto *blocked = outer->findChild<QQuickItem *>(
            QStringLiteral("blockedTile"));
        auto *clean = outer->findChild<QQuickItem *>(
            QStringLiteral("cleanTile"));
        QVERIFY(blocked && clean);
        auto *badge = blocked->findChild<QQuickItem *>(
            QStringLiteral("callTileMediaBlocked"));
        QVERIFY2(badge != nullptr,
                 "the affected participant's tile has no media warning");
        const QString tooltip = badge->property("tooltip").toString();
        QVERIFY2(tooltip.contains(QStringLiteral("call key hasn't reached")),
                 qPrintable(tooltip));
        QVERIFY2(clean->findChild<QQuickItem *>(
                     QStringLiteral("callTileMediaBlocked")) == nullptr,
                 "a peer whose media is fine showed a media warning");
        auto *trust = outer->findChild<QQuickItem *>(
            QStringLiteral("trustTile"));
        QVERIFY(trust);
        auto *trustBadge = trust->findChild<QQuickItem *>(
            QStringLiteral("callTileMediaBlocked"));
        QVERIFY2(trustBadge != nullptr,
                 "the trust-refusal reason never reached the tile");
        QVERIFY2(trustBadge->property("tooltip").toString().contains(
                     QStringLiteral("isn't trusted")),
                 qPrintable(trustBadge->property("tooltip").toString()));
    }

    void onlyTheAffectedTileOffersCallAudioRepair()
    {
        StubApp stub;
        stub.callStub()->setKeyRepair(QStringLiteral("alice-id"),
                                      QStringLiteral(""), true, QString());
        stub.callStub()->setKeyRepair(QStringLiteral("dave-id"),
                                      QStringLiteral(""), false,
                                      QStringLiteral("cooldown"));

        QQmlEngine engine;
        engine.rootContext()->setContextProperty("app", &stub);
        QQuickWindow window;
        window.resize(640, 260);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import MatrixClient
Item {
    width: 640
    height: 260
    CallParticipantTile {
        objectName: "aliceTile"
        width: 200; height: 140
        identity: "alice-id"
        displayName: "Alice"
        mediaBlockReason: "missing_key"
    }
    CallParticipantTile {
        objectName: "bobTile"
        x: 210; width: 200; height: 140
        identity: "bob-id"
        displayName: "Bob"
    }
    CallParticipantTile {
        objectName: "carolTile"
        y: 150; width: 200; height: 140
        identity: "carol-id"
        displayName: "Carol"
        mediaBlockReason: "device_trust_refused"
    }
    CallParticipantTile {
        objectName: "daveTile"
        x: 210; y: 150; width: 200; height: 140
        identity: "dave-id"
        displayName: "Dave"
        mediaBlockReason: "missing_key"
    }
}
)"), QUrl(QStringLiteral("qrc:/callkeyrepairtest.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        auto *outer = qobject_cast<QQuickItem *>(owner.get());
        QVERIFY2(outer != nullptr, "the fixture must instantiate");
        outer->setParentItem(window.contentItem());
        window.show();
        settle();

        const auto tile = [&](const char *name) {
            return outer->findChild<QQuickItem *>(QLatin1String(name));
        };
        const auto button = [&](QQuickItem *tileItem) {
            return tileItem->findChild<QQuickItem *>(
                QStringLiteral("callTileRepairButton"));
        };
        const auto status = [&](QQuickItem *tileItem) {
            auto *label = tileItem->findChild<QQuickItem *>(
                QStringLiteral("callTileRepairStatus"));
            return label ? label->property("text").toString() : QString();
        };
        auto *aliceTile = tile("aliceTile");
        auto *bobTile = tile("bobTile");
        auto *carolTile = tile("carolTile");
        auto *daveTile = tile("daveTile");
        QVERIFY(aliceTile && bobTile && carolTile && daveTile);

        auto *aliceButton = button(aliceTile);
        QVERIFY2(aliceButton != nullptr,
                 "the missing-key tile has no repair action");
        QVERIFY(aliceButton->isVisible());
        QVERIFY(aliceButton->property("enabled").toBool());
        auto *bobButton = button(bobTile);
        QVERIFY(bobButton == nullptr || !bobButton->property("visible").toBool());
        auto *carolButton = button(carolTile);
        QVERIFY2(carolButton == nullptr
                     || !carolButton->property("visible").toBool(),
                 "a trust-blocked tile offered call-audio repair instead of "
                 "verification guidance");
        auto *daveButton = button(daveTile);
        QVERIFY(daveButton != nullptr && daveButton->isVisible());
        QVERIFY2(!daveButton->property("enabled").toBool(),
                 "the repair action ignored the controller's pacing");
        QVERIFY2(status(daveTile).contains(QStringLiteral("minute")),
                 qPrintable(status(daveTile)));

        stub.callStub()->repairCans.insert(QStringLiteral("bob-id"), true);
        bobTile->setProperty("mediaBlockReason", QStringLiteral("missing_key"));
        QTRY_VERIFY(button(bobTile) && button(bobTile)->isVisible());
        QVERIFY(button(bobTile)->isEnabled());

        QVERIFY(QMetaObject::invokeMethod(aliceButton, "clicked"));
        settle();
        QCOMPARE(stub.callStub()->repairRequests,
                 QStringList{QStringLiteral("alice-id")});
        QVERIFY2(!aliceButton->property("enabled").toBool(),
                 "the repair action stayed enabled while a repair is pending");
        QVERIFY2(status(aliceTile).contains(
                     QStringLiteral("fresh call membership")),
                 qPrintable(status(aliceTile)));

        stub.callStub()->setKeyRepair(QStringLiteral("alice-id"),
                                      QStringLiteral("recovered"), false,
                                      QStringLiteral("pending"));
        aliceTile->setProperty("mediaBlockReason", QStringLiteral(""));
        settle();
        QVERIFY2(status(aliceTile).contains(QStringLiteral("recovered")),
                 qPrintable(status(aliceTile)));
        QVERIFY(!aliceButton->property("visible").toBool());

        stub.callStub()->setKeyRepair(QStringLiteral("alice-id"),
                                      QStringLiteral("requested"), false,
                                      QStringLiteral("limit"));
        aliceTile->setProperty("mediaBlockReason",
                               QStringLiteral("missing_key"));
        settle();
        QVERIFY2(status(aliceTile).contains(
                     QStringLiteral("No more call-audio repair attempts")),
                 qPrintable(status(aliceTile)));
    }

    void theSdkTrustRefusalReachesOnlyTheAffectedTile()
    {
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));

        SfuCallController *call = controller.groupCall();
        QVERIFY(call);
        call->setMembershipForTest(QStringLiteral("!trust:example.org"),
                                   QString());
        const auto audioTrack = [](const QString &sid) {
            QVariantMap track;
            track.insert(QStringLiteral("source"), QStringLiteral("microphone"));
            track.insert(QStringLiteral("kind"), QStringLiteral("audio"));
            track.insert(QStringLiteral("sid"), sid);
            track.insert(QStringLiteral("muted"), false);
            return track;
        };
        QVariantMap alice;
        alice.insert(QStringLiteral("identity"),
                     QStringLiteral("@alice:example.org:ALICEDEV"));
        alice.insert(QStringLiteral("sid"), QStringLiteral("PA_ALICE"));
        alice.insert(QStringLiteral("tracks"),
                     QVariantList{audioTrack(QStringLiteral("TR_alice"))});
        QVariantMap bob;
        bob.insert(QStringLiteral("identity"),
                   QStringLiteral("@bob:example.org:BOBDEV"));
        bob.insert(QStringLiteral("sid"), QStringLiteral("PA_BOB"));
        bob.insert(QStringLiteral("tracks"),
                   QVariantList{audioTrack(QStringLiteral("TR_bob"))});
        call->ingestParticipantsForTest({alice, bob});
        call->setCallStateForTest(SfuCallController::State::Connected);
        QVERIFY(QMetaObject::invokeMethod(
            call, "setMediaBlockGenerationForTest", Qt::DirectConnection,
            Q_ARG(quint64, 7)));
        QVERIFY(QMetaObject::invokeMethod(
            call, "setSfuGenerationForTest", Qt::DirectConnection,
            Q_ARG(quint64, 7)));

        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        Q_EMIT mock->rtcMediaKeyTrustRefused(
            QStringLiteral("!trust:example.org"), 7,
            QStringLiteral("@alice:example.org"), QStringLiteral("ALICEDEV"));

        QQmlEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQuickWindow window;
        window.resize(500, 260);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import MatrixClient
Item {
    width: 500
    height: 260
    CallParticipantTile {
        objectName: "aliceTile"
        width: 160; height: 100
        identity: "@alice:example.org:ALICEDEV"
        displayName: "Alice"
        property bool callBlocked: app.groupCall.remoteMediaBlocked
        mediaBlockReason: callBlocked
            ? app.groupCall.mediaBlockReasonFor(identity) : ""
    }
    CallParticipantTile {
        objectName: "bobTile"
        x: 180; width: 160; height: 100
        identity: "@bob:example.org:BOBDEV"
        displayName: "Bob"
        property bool callBlocked: app.groupCall.remoteMediaBlocked
        mediaBlockReason: callBlocked
            ? app.groupCall.mediaBlockReasonFor(identity) : ""
    }
}
)"), QUrl(QStringLiteral("qrc:/calltrustrefusaltest.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        auto *outer = qobject_cast<QQuickItem *>(owner.get());
        QVERIFY2(outer != nullptr, "the fixture must instantiate");
        outer->setParentItem(window.contentItem());
        window.show();
        settle();

        auto *aliceTile =
            outer->findChild<QQuickItem *>(QStringLiteral("aliceTile"));
        auto *bobTile =
            outer->findChild<QQuickItem *>(QStringLiteral("bobTile"));
        QVERIFY(aliceTile && bobTile);
        auto *aliceBadge = aliceTile->findChild<QQuickItem *>(
            QStringLiteral("callTileMediaBlocked"));
        QVERIFY2(aliceBadge != nullptr,
                 "the affected participant's tile has no media warning");
        QVERIFY2(aliceBadge->property("tooltip").toString().contains(
                     QStringLiteral("isn't trusted")),
                 qPrintable(aliceBadge->property("tooltip").toString()));
        QVERIFY2(bobTile->findChild<QQuickItem *>(
                     QStringLiteral("callTileMediaBlocked")) == nullptr,
                 "a peer whose key was not refused showed a warning");
    }

    void aMissingDecoderIsSaidDifferentlyFromAnUnsupportedShape()
    {
        StubApp stub;
        stub.callStub()->setUnsupportedVideo(QStringLiteral("H264"),
                                             QStringLiteral("missing_plugin"));
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("app", &stub);
        QQuickWindow window;
        window.resize(500, 300);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import MatrixClient
Item {
    width: 500
    height: 300
    CallShareTile {
        objectName: "share"
        width: 240; height: 168
        shareId: "S1"; trackKey: "TR_h264"; ownerDisplayName: "Bob"
    }
    CallParticipantTile {
        objectName: "camera"
        x: 250; width: 140; height: 88
        displayName: "Bob"; mediaKind: "camera"; cameraTrackKey: "TR_h264"
    }
}
)"), QUrl(QStringLiteral("qrc:/callcodecreasontest.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        auto *outer = qobject_cast<QQuickItem *>(owner.get());
        QVERIFY(outer != nullptr);
        outer->setParentItem(window.contentItem());
        window.show();
        settle();

        const auto share = outer->findChild<QQuickItem *>(QStringLiteral("share"));
        const auto camera = outer->findChild<QQuickItem *>(QStringLiteral("camera"));
        QVERIFY(share && camera);
        QCOMPARE(share->property("unsupportedCodec").toString(),
                 QStringLiteral("H264"));
        QCOMPARE(share->property("unsupportedReason").toString(),
                 QStringLiteral("missing_plugin"));
        QCOMPARE(camera->property("unsupportedReason").toString(),
                 QStringLiteral("missing_plugin"));
        const auto status = [&] {
            return share->findChild<QQuickItem *>(
                QStringLiteral("callShareStatus"));
        };
        QVERIFY(status() != nullptr);
        QVERIFY2(status()->property("text").toString().contains(
                     QStringLiteral("H264 can't be played: this build is "
                                    "missing its decoder")),
                 qPrintable(status()->property("text").toString()));
        QVERIFY2(!status()->property("text").toString().contains(
                     QStringLiteral("Waiting for the picture")),
                 "the share still waits while it has a finite reason");
        const auto badge = camera->findChild<QQuickItem *>(
            QStringLiteral("callTileUnsupportedCodec"));
        QVERIFY(badge != nullptr);
        QVERIFY2(badge->property("tooltip").toString().contains(
                     QStringLiteral("H264 can't be played: this build is "
                                    "missing its decoder")),
                 qPrintable(badge->property("tooltip").toString()));

        stub.callStub()->setUnsupportedVideo(QStringLiteral("AV1"),
                                             QStringLiteral("unsupported_codec"));
        settle();
        QCOMPARE(share->property("unsupportedReason").toString(),
                 QStringLiteral("unsupported_codec"));
        QVERIFY2(status()->property("text").toString().contains(
                     QStringLiteral("AV1 isn't supported")),
                 qPrintable(status()->property("text").toString()));
        QVERIFY2(badge->property("tooltip").toString().contains(
                     QStringLiteral("AV1 isn't supported")),
                 qPrintable(badge->property("tooltip").toString()));

        stub.callStub()->setUnsupportedVideo(QString(), QString());
        settle();
        QCOMPARE(share->property("unsupportedCodec").toString(), QString());
        QVERIFY2(status()->property("text").toString().contains(
                     QStringLiteral("Waiting for the picture")),
                 qPrintable(status()->property("text").toString()));
        QTRY_VERIFY(camera->findChild<QQuickItem *>(
                        QStringLiteral("callTileUnsupportedCodec")) == nullptr);
    }

    void aLateBackupCodecClearsTheNoticeAtTheSameParticipantCount()
    {
#ifndef HAVE_LIGHTNING_WEBRTC
        QSKIP("the group-call media engine is not built in");
#else
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));
        SfuCallController *call = controller.groupCall();
        QVERIFY(call);

        QVariantMap track;
        track.insert(QStringLiteral("source"), QStringLiteral("screen_share"));
        track.insert(QStringLiteral("kind"), QStringLiteral("video"));
        track.insert(QStringLiteral("sid"), QStringLiteral("TR_av1"));
        track.insert(QStringLiteral("muted"), false);
        track.insert(QStringLiteral("codecs"), QStringList{QStringLiteral("video/AV1")});
        QVariantMap sharer;
        sharer.insert(QStringLiteral("identity"), QStringLiteral("bob"));
        sharer.insert(QStringLiteral("sid"), QStringLiteral("PA_bob"));
        sharer.insert(QStringLiteral("tracks"), QVariantList{track});
        call->ingestParticipantsForTest({sharer});
        QCOMPARE(call->unsupportedVideoCodec(QStringLiteral("TR_av1")),
                 QStringLiteral("AV1"));

        QQmlEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import MatrixClient
Item {
    width: 400; height: 200
    CallShareTile {
        objectName: "share"
        width: 240; height: 168
        shareId: "TR_av1"; trackKey: "TR_av1"; ownerDisplayName: "Bob"
    }
    CallParticipantTile {
        objectName: "camera"
        x: 250; width: 140; height: 88
        displayName: "Bob"; mediaKind: "screen"; screenTrackKey: "TR_av1"
    }
}
)"), QUrl(QStringLiteral("qrc:/callcodecbindingtest.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        QVERIFY(owner != nullptr);
        auto *share = owner->findChild<QQuickItem *>(QStringLiteral("share"));
        auto *camera = owner->findChild<QQuickItem *>(QStringLiteral("camera"));
        QVERIFY(share && camera);
        QCOMPARE(share->property("unsupportedCodec").toString(),
                 QStringLiteral("AV1"));
        QCOMPARE(camera->property("unsupportedCodec").toString(),
                 QStringLiteral("AV1"));

        const int count = call->participantCount();
        track.insert(QStringLiteral("codecs"),
                     QStringList{QStringLiteral("video/AV1"),
                                 QStringLiteral("video/VP8")});
        sharer.insert(QStringLiteral("tracks"), QVariantList{track});
        call->ingestParticipantsForTest({sharer});
        QCOMPARE(call->participantCount(), count);
        QCOMPARE(share->property("unsupportedCodec").toString(), QString());
        QCOMPARE(camera->property("unsupportedCodec").toString(), QString());
#endif
    }

    void anAv1OnlyScreenShareStillGetsATileAndItsReason()
    {
#ifndef HAVE_LIGHTNING_WEBRTC
        QSKIP("the group-call media engine is not built in");
#else
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));

        SfuCallController *call = controller.groupCall();
        QVERIFY(call);

        QVariantMap track;
        track.insert(QStringLiteral("source"), QStringLiteral("screen_share"));
        track.insert(QStringLiteral("kind"), QStringLiteral("video"));
        track.insert(QStringLiteral("sid"), QStringLiteral("TR_av1_tile"));
        track.insert(QStringLiteral("muted"), false);
        track.insert(QStringLiteral("codecs"),
                     QStringList{QStringLiteral("video/AV1")});
        QVariantMap sharer;
        sharer.insert(QStringLiteral("identity"), QStringLiteral("bob"));
        sharer.insert(QStringLiteral("sid"), QStringLiteral("PA_bob"));
        sharer.insert(QStringLiteral("tracks"), QVariantList{track});
        call->ingestParticipantsForTest({sharer});

        // An undecodable share must still have a tile, or its reason has
        // nowhere to appear and the viewer waits for a picture that cannot come.
        QCOMPARE(call->shareModel()->rowCount(), 1);
        const QVariantMap share = call->shareModel()->get(0);
        QCOMPARE(share.value(QStringLiteral("trackKey")).toString(),
                 QStringLiteral("TR_av1_tile"));
        QCOMPARE(share.value(QStringLiteral("ownerIdentity")).toString(),
                 QStringLiteral("bob"));
        QCOMPARE(call->unsupportedVideoCodec(QStringLiteral("TR_av1_tile")),
                 QStringLiteral("AV1"));

        track.insert(QStringLiteral("muted"), true);
        sharer.insert(QStringLiteral("tracks"), QVariantList{track});
        call->ingestParticipantsForTest({sharer});
        QCOMPARE(call->shareModel()->rowCount(), 0);
#endif
    }

    void aVideoCallPanelKeepsEnoughHeightToShowAPicture()
    {
        QQmlEngine engine;
        engine.addImportPath(QStringLiteral(":/qt/qml"));
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import MatrixClient
Item {
    width: 900
    height: 520
    property alias pane: paneItem
    TimelinePane { id: paneItem; anchors.fill: parent }
}
)"), QUrl(QStringLiteral("qrc:/callpanelfloortest.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        QVERIFY(owner != nullptr);
        auto *pane = owner->property("pane").value<QObject *>();
        QVERIFY(pane != nullptr);

        const QString stage = read(QStringLiteral(QML_DIR "/CallStage.qml"));
        QVERIFY2(normalized(stage).contains(
                     QStringLiteral("readonly property int minimumUsefulHeight")),
                 "the stage no longer declares how short it can usefully be");
        const QString pane_ = normalized(
            read(QStringLiteral(QML_DIR "/TimelinePane.qml")));
        QVERIFY2(pane_.contains(
                     QStringLiteral("callStageHost.item.minimumUsefulHeight")),
                 "the pane no longer ASKS the stage for that minimum, so the "
                 "two can drift");
        QVERIFY2(pane_.contains(QStringLiteral(
                     "var floor = root.callPanelHasVideo")),
                 "the clamp no longer distinguishes a call showing video, so "
                 "a share is squeezed to the voice-only floor again");
        QVERIFY2(pane_.contains(QStringLiteral(
                     "Math.min(root.callPanelVideoFloor,")),
                 "the clamp no longer applies the stage's own minimum");

        const auto floorFor = [pane](bool video) {
            pane->setProperty("callPanelUserHeight", 0.0);
            QVariant out;
            QMetaObject::invokeMethod(
                pane, "clampCallPanelHeight", Q_RETURN_ARG(QVariant, out),
                Q_ARG(QVariant, 0.0));
            Q_UNUSED(video);
            return out.toReal();
        };
        const qreal clamped = floorFor(false);
        QVERIFY2(clamped >= 64.0,
                 qPrintable(QStringLiteral("the clamp collapsed to %1")
                                .arg(clamped)));
        QCOMPARE(qRound(clamped), 220);

        QVERIFY2(normalized(stage).contains(QStringLiteral(
                     "visible: parent.height >= root.spotlightOverlayHeight")),
                 "the spotlight overlay is drawn whatever height the tile "
                 "has, so it can overflow a clipped rectangle again");
    }

    void theSpotlightStripYieldsHeightOnAShortStage()
    {
        const QString stage = read(QStringLiteral(QML_DIR "/CallStage.qml"));
        QVERIFY(!stage.isEmpty());
        const int strip =
            stage.indexOf(QStringLiteral("objectName: \"callStrip\""));
        QVERIFY2(strip > 0, "the spotlight strip is gone");
        const QString block = normalized(stage.mid(strip, 1600));
        QVERIFY2(block.contains(
                     QStringLiteral("Layout.preferredHeight: visible ? "
                                    "spotlightColumn.stripHeight : 0")),
                 "the strip no longer asks the stage how much height it may "
                 "take");
        QVERIFY2(!block.contains(QStringLiteral("Layout.preferredHeight: 96")),
                 "the strip is back to a fixed height");
        QVERIFY2(block.contains(
                     QStringLiteral("visible: spotlightColumn.stripMode === "
                                    "\"tiles\"")),
                 "the tile strip is drawn whatever the stage's height is");
        QVERIFY(block.contains(QStringLiteral("spotlightColumn.stripTileHeight")));
        QVERIFY2(!stage.contains(QStringLiteral("width: active ? 140 : 0")),
                 "a strip tile is back to a hardcoded width");
        const QString whole = normalized(stage);
        QVERIFY2(whole.contains(
                     QStringLiteral("objectName: \"callStripBubblesHost\"")),
                 "the short-stage strip has no host");
        QVERIFY2(whole.contains(
                     QStringLiteral("active: spotlightColumn.stripMode !== "
                                    "\"tiles\"")),
                 "the bubble strip is not wired to the stage's own policy");

        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QSignalSpy createdSpy(&engine, &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"),
                              QStringLiteral("CallStage"));
        if (createdSpy.isEmpty())
            QVERIFY(createdSpy.wait(3000));
        auto *root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY2(root != nullptr, "CallStage must instantiate");

        const auto stripFor = [&](int available) {
            QVariant out;
            const bool ok = QMetaObject::invokeMethod(
                root, "stripHeightForStage", Q_RETURN_ARG(QVariant, out),
                Q_ARG(QVariant, QVariant(available)));
            return ok ? out.toInt() : -1;
        };
        const auto modeFor = [&](int available) {
            QVariant out;
            const bool ok = QMetaObject::invokeMethod(
                root, "stripModeForStage", Q_RETURN_ARG(QVariant, out),
                Q_ARG(QVariant, QVariant(available)));
            return ok ? out.toString() : QString();
        };

        const int shortStage = 165;
        const int shortStrip = stripFor(shortStage);
        QVERIFY2(shortStrip > 0, "stripHeightForStage is not invokable");
        const int spotlight = shortStage - 8 - shortStrip;
        QVERIFY2(spotlight > shortStrip,
                 qPrintable(QStringLiteral("on a %1 px stage the strip takes "
                                           "%2 and leaves the picture %3")
                                .arg(shortStage)
                                .arg(shortStrip)
                                .arg(spotlight)));
        QVERIFY2(spotlight > 61,
                 "the picture is no better off than the fixed 96 px band left "
                 "it on the maintainer's own capture");
        QCOMPARE(modeFor(shortStage), QStringLiteral("bubbles"));

        QCOMPARE(modeFor(400), QStringLiteral("tiles"));
        QCOMPARE(stripFor(400), 96);
        QCOMPARE(stripFor(1000), 96);
        QCOMPARE(stripFor(0), 96);
        QCOMPARE(modeFor(0), QStringLiteral("tiles"));
        for (int available = 120; available <= 900; available += 7) {
            const int band = stripFor(available);
            if (modeFor(available) == QStringLiteral("tiles")) {
                QVERIFY2(band >= 80,
                         qPrintable(QStringLiteral("a %1 px stage draws a %2 px "
                                                   "tile strip, which cannot "
                                                   "carry an avatar and a "
                                                   "nameplate")
                                        .arg(available)
                                        .arg(band)));
            }
            QVERIFY2(band <= 96, "the strip is over its own cap");
            QVERIFY2(available - 8 - band >= band,
                     qPrintable(QStringLiteral("a %1 px stage gives the strip "
                                               "%2 and the picture %3")
                                    .arg(available)
                                    .arg(band)
                                    .arg(available - 8 - band)));
        }
    }

    void theLinuxScreenShareBranchActuallyConsultsTheRoutePolicy()
    {
        QFile file(QStringLiteral(SRC_DIR "/calls/SfuCallController.cpp"));
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QString source = QString::fromUtf8(file.readAll());

        const int begin =
            source.indexOf(QStringLiteral("void SfuCallController::"
                                          "requestScreenShare()"));
        QVERIFY2(begin > 0, "requestScreenShare() is gone or was renamed");
        const int end = source.indexOf(
            QStringLiteral("void SfuCallController::chooseScreenShareSource"),
            begin);
        QVERIFY2(end > begin, "could not find the end of requestScreenShare()");
        const QString body = source.mid(begin, end - begin);
        QVERIFY2(body.contains(QStringLiteral("screenShareSourcesAvailable")),
                 "the slice does not contain a line this function is known "
                 "to have, so it is not the function");

        QVERIFY2(body.contains(QStringLiteral("linuxShareRoute(")),
                 "requestScreenShare() does not consult the route policy, so "
                 "every case that tests the policy tests nothing reachable");
        QVERIFY2(body.contains(QStringLiteral(
                     "linuxShareRefusal(route, runningSandboxed())")),
                 "the Linux refusals do not come from the policy, or no "
                 "longer tell it whether the build is sandboxed — a Flatpak "
                 "would be told to install a host package it cannot load");
        QVERIFY2(body.contains(QStringLiteral("offerLinuxDisplayPicker(true)")),
                 "the no-portal route does not offer Lightning's own picker");
        const int helperBegin = source.indexOf(
            QStringLiteral("void SfuCallController::offerLinuxDisplayPicker("));
        QVERIFY2(helperBegin > 0, "offerLinuxDisplayPicker() is gone");
        const QString helper = source.mid(helperBegin, 1600);
        QVERIFY2(helper.contains(QStringLiteral("populateLinuxDisplaySources()")),
                 "the fallback does not populate the shared picker's rows");
        QVERIFY2(helper.contains(QStringLiteral("screenShareSourcesAvailable()")),
                 "the fallback never opens the picker");

        QVERIFY2(body.contains(QStringLiteral("m_portal->requestShare(")),
                 "the portal path is gone from requestScreenShare()");
        const int portalAt = body.indexOf(QStringLiteral(
            "LinuxShareRoute::Portal"));
        const int fallbackAt = body.indexOf(QStringLiteral(
            "LinuxShareRoute::FallbackDisplays"));
        QVERIFY2(portalAt >= 0, "the Portal route is not handled at all");
        QVERIFY2(fallbackAt >= 0, "the fallback route is not handled at all");
        QVERIFY2(portalAt < fallbackAt,
                 "the fallback is considered before the portal");

        const int oldRefusal = body.indexOf(QStringLiteral(
            "Screen sharing isn't available on this desktop."));
        if (oldRefusal >= 0) {
            const int guard = body.indexOf(QStringLiteral(
                "#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)"));
            QVERIFY2(guard >= 0 && guard < oldRefusal,
                     "the unactionable refusal is reachable on Linux again");
        }

        const QRegularExpression spelledInAString(
            QStringLiteral("\"[^\"\n]*ximagesrc"));
        QVERIFY2(!spelledInAString.match(source).hasMatch(),
                 "the controller spells the capture element inside a string "
                 "instead of asking the engine for its name");
        QVERIFY2(body.contains(QStringLiteral("x11ScreenCaptureElementName()")),
                 "the element probe does not ask the engine which element it "
                 "should be probing for");
    }

    void theStageHasOneControlSurfaceAndItIsNotAlongTheBottom()
    {
        const QString stage = read(QStringLiteral(QML_DIR "/CallStage.qml"));
        QVERIFY(!stage.isEmpty());

        QCOMPARE(stage.count(QStringLiteral("objectName: \"callStageControls\"")), 1);
        QCOMPARE(stage.count(QStringLiteral("objectName: \"callFullScreenDock\"")), 1);
        QVERIFY2(!stage.contains(QStringLiteral("callStageDock")),
                 "the bottom dock is back: it costs a strip of every screen "
                 "share and moves the controls between states");

        const int at = stage.indexOf(QStringLiteral("objectName: \"callStageControls\""));
        QVERIFY(at > 0);
        const int loader = stage.lastIndexOf(QStringLiteral("Loader {"), at);
        QVERIFY(loader > 0);
        const QString block = stage.mid(loader, at - loader);
        QVERIFY2(!block.contains(QStringLiteral("active: root.collapsed")),
                 "the one control surface is collapsed-only again");
        QVERIFY2(block.contains(QStringLiteral("active: true")),
                 "the control surface must be live in both states");

        const int barEnd =
            stage.indexOf(QStringLiteral("onParticipantsRequested"), at);
        QVERIFY2(barEnd > at, "the control bar block did not close as expected");
        const QString barBlock = stage.mid(at, barEnd - at);
        QVERIFY2(barBlock.contains(QStringLiteral("compact: root.collapsed")),
                 "the expanded stage must get the FULL control set: compact "
                 "hides screen share, raise hand and every device chevron");
        QVERIFY2(!barBlock.contains(QStringLiteral("compact: true")),
                 "an always-compact surface loses Share and Raise hand when "
                 "the call is expanded");
    }

    void compactIsAReducedControlSetNotJustASmallerOne()
    {
        const QString bar = read(QStringLiteral(QML_DIR "/CallHeaderBar.qml"));
        QVERIFY(!bar.isEmpty());
        QVERIFY(bar.contains(QStringLiteral("readonly property bool tight: root.compact || root.narrow")));
        const int hidden = bar.count(QStringLiteral("!root.compact"))
            + bar.count(QStringLiteral("!root.tight"));
        QVERIFY2(hidden >= 4,
                 qPrintable(QStringLiteral("expected compact to gate several "
                                           "controls, found %1").arg(hidden)));
    }

    void fullScreenOverlaysRetireWhenThePointerIsStill()
    {
        const QString stage = read(QStringLiteral(QML_DIR "/CallStage.qml"));
        QVERIFY(stage.contains(QStringLiteral("overlaysIdle")));
        QVERIFY2(stage.contains(QStringLiteral("HoverHandler")),
                 "movement must wake the chrome without consuming a click");
        QCOMPARE(stage.count(
                     QStringLiteral("opacity: fullScreenSurface.overlaysIdle ? 0 : 1")),
                 2);
        QVERIFY2(stage.contains(QStringLiteral("onFullScreenActiveChanged")),
                 "the idle flag outlives the state it belongs to");
    }

    void aGenericToDeviceDiscardDoesNotClaimMediaIsBlocked()
    {
        const QString source = read(QStringLiteral(SRC_DIR "/matrix/RustSdkMatrixClient.cpp"));
        const int begin = source.indexOf(QStringLiteral("if (type == QLatin1String(\"rtc_key_discarded\"))"));
        QVERIFY(begin >= 0);
        const int end = source.indexOf(QStringLiteral("if (type.startsWith(QLatin1String(\"sfu_\")))"), begin);
        QVERIFY(end > begin);
        const QString body = source.mid(begin, end - begin);
        const int warning = body.indexOf(QStringLiteral("qCWarning(lcRust)"));
        QVERIFY(warning >= 0);
        const QString diagnostic = body.mid(warning);
        QVERIFY(diagnostic.contains(QStringLiteral("to-device event discarded")));
        QVERIFY(!diagnostic.contains(QStringLiteral("<< sender")));
        QVERIFY(!diagnostic.contains(QStringLiteral("audio and video will be dropped")));
    }

    void theUnidentifiedWarningIsIndependentOfOutboundEncryption()
    {
        const QString norm = normalized(read(QStringLiteral(QML_DIR "/CallStage.qml")));
        QVERIFY(!norm.isEmpty());
        QVERIFY2(norm.contains(QStringLiteral(
                     "objectName: \"callStageUnidentifiedMediaBlock\"")),
                 "the unidentified receive warning is gone");
        QVERIFY2(norm.contains(QStringLiteral(
                     "active: root.hasUnidentifiedMediaBlock")),
                 "the receive warning is not driven by the unidentified count");
        QVERIFY2(norm.contains(QStringLiteral("unidentifiedMediaBlockNotice")),
                 "the warning does not name the finite unidentified reason");
        QVERIFY2(norm.contains(QStringLiteral(
                     "objectName: \"callStageEncryptionBadge\"")),
                 "the encryption badge is gone");
        QVERIFY2(norm.contains(QStringLiteral(
                     "active: app.groupCall.mediaEncrypted")),
                 "the lock is no longer conditional on outbound encryption");
        QVERIFY2(norm.contains(QStringLiteral(
                     "This call is end-to-end encrypted.")),
                 "the lock lost its encryption claim");
    }

    void everyJoinBlockTokenHasWordingOnEverySurface()
    {
        const QString controller = read(QStringLiteral(
            SRC_DIR "/calls/RtcController.cpp"));
        QVERIFY(!controller.isEmpty());

        const int at = controller.indexOf(QStringLiteral(
            "QString RtcController::joinBlockReason("));
        QVERIFY2(at >= 0, "joinBlockReason is gone; this contract is aimed "
                          "at nothing");
        int depth = 0;
        bool started = false;
        int end = controller.size();
        for (int i = at; i < controller.size(); ++i) {
            if (controller.at(i) == QLatin1Char('{')) {
                ++depth;
                started = true;
            } else if (controller.at(i) == QLatin1Char('}')) {
                --depth;
                if (started && depth <= 0) {
                    end = i;
                    break;
                }
            }
        }
        QVERIFY(started);
        const QString body = controller.mid(at, end - at);

        static const QRegularExpression token(
            QStringLiteral("QStringLiteral\\(\"([a-z_]+)\"\\)"));
        QStringList tokens;
        auto it = token.globalMatch(body);
        while (it.hasNext()) {
            const QString found = it.next().captured(1);
            if (!tokens.contains(found))
                tokens.append(found);
        }
        QVERIFY2(tokens.size() >= 7,
                 qPrintable(QStringLiteral("the token derivation found only "
                                           "%1 tokens, so it is not reading "
                                           "joinBlockReason at all")
                                .arg(tokens.size())));
        QVERIFY2(tokens.contains(QStringLiteral("media_encryption_unavailable")),
                 "the derivation missed the encryption block, which is the "
                 "token this contract exists for");

        struct Surface { const char *path; const char *what; };
        const QList<Surface> surfaces = {
            { QML_DIR "/RoomCallBanner.qml",    "the room's call banner" },
            { QML_DIR "/IncomingCallPrompt.qml", "the incoming-call card" },
            { QML_DIR "/CallEventDelegate.qml",  "the timeline's call row" },
        };
        for (const Surface &surface : surfaces) {
            const QString source = read(QString::fromUtf8(surface.path));
            QVERIFY2(!source.isEmpty(), surface.path);
            for (const QString &name : std::as_const(tokens)) {
                QVERIFY2(source.contains(QStringLiteral("case \"%1\":")
                                             .arg(name)),
                         qPrintable(QStringLiteral(
                                        "%1 has no wording for the join "
                                        "block `%2`, so it falls into the "
                                        "default and says nothing useful")
                                        .arg(QString::fromUtf8(surface.what),
                                             name)));
            }
        }

        const QString sfu = read(QStringLiteral(
            SRC_DIR "/calls/SfuCallController.cpp"));
        QVERIFY(!sfu.isEmpty());
        const int refusal = sfu.indexOf(QStringLiteral(
            "SfuCallController::joinRefusalMessage("));
        QVERIFY2(refusal >= 0,
                 "join() has no wording for a block it refuses on");
        const QString refusalBody = sfu.mid(refusal, 2400);
        for (const QString &name : std::as_const(tokens)) {
            QVERIFY2(refusalBody.contains(QStringLiteral("QLatin1String(\"%1\")")
                                              .arg(name)),
                     qPrintable(QStringLiteral(
                                    "joinRefusalMessage() has no wording for "
                                    "`%1`").arg(name)));
        }
    }

    void joinRefusesEveryBlockInsteadOfPublishingAMembership()
    {
        const QString sfu = read(QStringLiteral(
            SRC_DIR "/calls/SfuCallController.cpp"));
        QVERIFY(!sfu.isEmpty());
        const int gate = sfu.indexOf(QStringLiteral(
            "m_rtc->joinBlockReason(roomId)"));
        QVERIFY2(gate >= 0, "join() no longer consults the join gate at all");
        const int publish = sfu.indexOf(
            QStringLiteral("m_client->rtcPublishMembership("), gate);
        QVERIFY2(publish > gate,
                 "the membership publish moved; this contract is aimed at "
                 "nothing");
        const QString between = sfu.mid(gate, publish - gate);

        const int branch =
            between.indexOf(QStringLiteral("if (!block.isEmpty()) {"));
        QVERIFY2(branch >= 0,
                 "join() does not refuse on a standing join block at all, so "
                 "it publishes a membership for a call it has just decided "
                 "it cannot join");
        int depth = 0;
        bool started = false;
        int close = between.size();
        for (int i = branch; i < between.size(); ++i) {
            if (between.at(i) == QLatin1Char('{')) {
                ++depth;
                started = true;
            } else if (between.at(i) == QLatin1Char('}')) {
                --depth;
                if (started && depth <= 0) {
                    close = i;
                    break;
                }
            }
        }
        QVERIFY(started);
        QVERIFY2(between.mid(branch, close - branch)
                     .contains(QStringLiteral("return false;")),
                 "join()'s block branch falls through instead of returning, "
                 "so the warning it logs says the opposite of what happens");
        QVERIFY2(!between.contains(QStringLiteral(
                     "if (block == QLatin1String(\"media_encryption_unavailable\")) {")),
                 "join() still refuses only the encryption block and goes on "
                 "to publish for every other one");
    }

    void aDefinitiveNoMatrixRtcAnswerIsNotReportedAsAFailedCheck()
    {
        const QString rtc = read(QStringLiteral(
            QML_DIR "/../rust/src/rtc.rs"));
        QVERIFY(!rtc.isEmpty());
        QVERIFY2(!rtc.contains(QStringLiteral(
                     "\"server_answered\": category.is_empty()")),
                 "a homeserver that answered 404 (no MSC4143) is still "
                 "reported as a check that failed, so the UI says "
                 "\"couldn't check\" and discovery re-runs on every room "
                 "change for the whole session");
        QVERIFY2(rtc.contains(QStringLiteral(
                     "\"server_answered\": discovery_answer_is_definitive(&category)")),
                 "the discovery payload no longer routes through the helper "
                 "that decides what counts as an answer");
        QVERIFY2(rtc.contains(QStringLiteral(
                     "fn discovery_answer_is_definitive(category: &str) -> bool")),
                 "the helper is gone");
    }

    void anOlderCallRowOffersNoJoinButton()
    {
        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData(QByteArray(R"(
import QtQuick
import MatrixClient
Item {
    property alias newest: newestRow
    property alias older: olderRow
    CallEventDelegate {
        id: newestRow
        roomId: "!r:mock.local"
        sentence: "Alice started a call."
        isLatestCallRow: true
    }
    CallEventDelegate {
        id: olderRow
        roomId: "!r:mock.local"
        sentence: "Alice started a call."
        isLatestCallRow: false
    }
}
)"), QUrl(QStringLiteral("qrc:/fixture/CallRowJoin.qml")));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));

        auto *older = root->property("older").value<QObject *>();
        auto *newest = root->property("newest").value<QObject *>();
        QVERIFY(older);
        QVERIFY(newest);
        QVERIFY2(older->property("isLatestCallRow").isValid(),
                 "CallEventDelegate does not declare isLatestCallRow, so the "
                 "host cannot tell it which row owns the live session");
        QVERIFY2(older->property("supersededByNewerCall").toBool(),
                 "an older call row does not consider itself superseded");
        QVERIFY2(!newest->property("supersededByNewerCall").toBool(),
                 "the newest call row believes it has been superseded");

        QFile delegateSource(QStringLiteral(QML_DIR "/CallEventDelegate.qml"));
        QVERIFY2(delegateSource.open(QIODevice::ReadOnly | QIODevice::Text),
                 qPrintable(delegateSource.errorString()));
        const QString qml = QString::fromUtf8(delegateSource.readAll());
        const int canJoinAt = qml.indexOf(QStringLiteral("readonly property bool canJoin:"));
        QVERIFY2(canJoinAt >= 0, "canJoin is gone from CallEventDelegate");
        const int exprEnd =
            qml.indexOf(QRegularExpression(QStringLiteral("\n    [A-Za-z/]")),
                        canJoinAt + 1);
        QVERIFY2(exprEnd > canJoinAt,
                 "could not find the end of the canJoin expression, so the "
                 "slice below would cover the rest of the file and pass "
                 "trivially");
        const QString canJoinExpr = qml.mid(canJoinAt, exprEnd - canJoinAt);
        QVERIFY2(canJoinExpr.contains(QStringLiteral("supersededByNewerCall")),
                 qPrintable(QStringLiteral(
                     "canJoin does not consult supersededByNewerCall, so every "
                     "call row in a room offers Join while any call is live. "
                     "Expression was: %1").arg(canJoinExpr)));
    }

    void theCallRowIsToldWhichRowIsTheNewest()
    {
        QFile hostSource(QStringLiteral(QML_DIR "/MessageDelegate.qml"));
        QVERIFY2(hostSource.open(QIODevice::ReadOnly | QIODevice::Text),
                 qPrintable(hostSource.errorString()));
        const QString host = QString::fromUtf8(hostSource.readAll());
        const int bindAt = host.indexOf(QStringLiteral("isLatestCallRow:"));
        QVERIFY2(bindAt >= 0,
                 "MessageDelegate no longer tells CallEventDelegate which row "
                 "is the newest call, so the delegate's permissive default "
                 "puts Join back on every call row in the room");
        const int bindEnd =
            host.indexOf(QRegularExpression(QStringLiteral("\n            [A-Za-z]")),
                         bindAt + 1);
        QVERIFY2(bindEnd > bindAt,
                 "could not find the end of the isLatestCallRow binding");
        const QString bindExpr = host.mid(bindAt, bindEnd - bindAt);
        QVERIFY2(bindExpr.contains(QStringLiteral("latestCallEventId")),
                 qPrintable(QStringLiteral(
                     "isLatestCallRow is not bound to the model's "
                     "latestCallEventId, so it cannot know which row is "
                     "newest. Expression was: %1").arg(bindExpr)));
        QVERIFY2(bindExpr.contains(QStringLiteral("model.eventId")),
                 qPrintable(QStringLiteral(
                     "isLatestCallRow does not compare against this row's own "
                     "event id, so every row would answer the same. "
                     "Expression was: %1").arg(bindExpr)));
    }

    void theCallMicMenuSwitchesNoiseSuppressionLive()
    {
        const QString menu = normalized(
            read(QStringLiteral(QML_DIR "/CallDeviceMenu.qml")));
        QVERIFY(menu.contains(QStringLiteral("objectName: \"callMenuNoiseHeading\"")));
        QVERIFY(menu.contains(
            QStringLiteral("app.groupCall.noiseSuppressionChoices()")));
        QVERIFY(menu.contains(QStringLiteral(
            "app.settings.noiseSuppressionMode = modeKey")));
        QVERIFY(menu.contains(QStringLiteral(
            "app.groupCall.retryNoiseSuppression()")));
        QVERIFY(menu.contains(QStringLiteral(
            "enabled: choice !== null && choice.available")));
        for (const char *key : { "off", "webrtc", "rnnoise", "deepfilternet" })
            QVERIFY(menu.contains(QStringLiteral("NoiseModeItem { modeKey: \"%1\" }")
                                      .arg(QLatin1String(key))));
        QVERIFY(menu.contains(QStringLiteral(
            "onTriggered: app.showSettingsSection(\"labs\")")));
        const QString controller = read(
            QStringLiteral(QML_DIR "/../src/calls/SfuCallController.cpp"));
        QVERIFY(controller.contains(QStringLiteral("setNoiseSuppressionMode(")));
    }

    void everyTileStateBadgeNamesItselfOnHover()
    {
        const QString tile = normalized(
            read(QStringLiteral(QML_DIR "/CallParticipantTile.qml")));
        const QString badge = normalized(
            read(QStringLiteral(QML_DIR "/CallTileBadge.qml")));
        QVERIFY(!tile.isEmpty() && !badge.isEmpty());
        QVERIFY(badge.contains(QStringLiteral("ToolTip.text: root.tooltip")));
        for (const char *tip : { "Poor connection", "Hand raised",
                                 "Sharing their screen", "Camera off",
                                 "Microphone muted" }) {
            QVERIFY2(tile.contains(QStringLiteral("tooltip: qsTr(\"%1\")")
                                       .arg(QLatin1String(tip)))
                         || tile.contains(QStringLiteral("ToolTip.text: qsTr(\"%1\")")
                                              .arg(QLatin1String(tip))),
                     tip);
        }
    }

    void aParticipantsSessionShowsOnlyWithDeveloperTools()
    {
        AppController app(AppController::MockBackend);
        QSignalSpy loginSpy(app.auth(), &AuthManager::loginSucceeded);
        app.auth()->login(QStringLiteral("https://mock.local"),
                          QStringLiteral("alice"), QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));
        app.settings()->setDeveloperTools(false);
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("app", &app);
        QQuickWindow window;
        window.resize(400, 300);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import MatrixClient
Item {
    width: 400
    height: 300
    CallParticipantTile {
        objectName: "infoTile"
        x: 20; y: 20
        width: 300
        height: 180
        identity: "PA_remote"
        userId: "@bob:mock.local"
        deviceId: "BOBDEVICE"
        displayName: "Bob"
    }
}
)"), QUrl(QStringLiteral("qrc:/callclientinfotest.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        auto *outer = qobject_cast<QQuickItem *>(owner.get());
        QVERIFY(outer != nullptr);
        outer->setParentItem(window.contentItem());
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        auto *tile = outer->findChild<QQuickItem *>(QStringLiteral("infoTile"));
        QVERIFY(tile != nullptr);
        QMetaObject::invokeMethod(tile, "openVolumeControl");
        settle(6);
        auto *popup = tile->findChild<QObject *>(
            QStringLiteral("callParticipantVolumePopup"));
        QVERIFY(popup != nullptr);
        QTRY_VERIFY(popup->property("opened").toBool());
        auto *host = tile->findChild<QObject *>(
            QStringLiteral("callParticipantClientInfo"));
        QVERIFY(host != nullptr);
        QVERIFY2(!host->property("active").toBool(),
                 "the switch is off and the tile built the session view anyway");

        app.settings()->setDeveloperTools(true);
        QTRY_VERIFY(host->property("active").toBool());
        auto *info = qvariant_cast<QObject *>(host->property("item"));
        QVERIFY(info != nullptr);
        QCOMPARE(info->property("userId").toString(),
                 QStringLiteral("@bob:mock.local"));
        QCOMPARE(info->property("deviceId").toString(),
                 QStringLiteral("BOBDEVICE"));
        QVERIFY(info->property("visible").toBool());
        app.settings()->setDeveloperTools(false);
        QTRY_VERIFY(!host->property("active").toBool());
    }

    void theVolumeControlIsReachableByKeyboardAndWheel()
    {
        VolumeApp app;
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("app", &app);
        QQuickWindow window;
        window.resize(400, 300);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import MatrixClient
Item {
    width: 400
    height: 300
    CallParticipantTile {
        objectName: "volTile"
        x: 20; y: 20
        width: 300
        height: 180
        identity: "PA_remote"
        userId: "@bob:mock.local"
        displayName: "Bob"
        activeFocusOnTab: true
    }
}
)"), QUrl(QStringLiteral("qrc:/callvolumefocustest.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        auto *outer = qobject_cast<QQuickItem *>(owner.get());
        QVERIFY(outer != nullptr);
        outer->setParentItem(window.contentItem());
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        settle();

        auto *tile = outer->findChild<QQuickItem *>(QStringLiteral("volTile"));
        QVERIFY(tile != nullptr);
        QVERIFY2(tile->property("_volumeOffered").toBool(),
                 "the fixture must offer the volume control");
        const auto button = [&]() {
            return tile->findChild<QQuickItem *>(
                QStringLiteral("callParticipantVolumeButton"));
        };
        QVERIFY2(button() == nullptr, "no hover and no focus: no button yet");

        tile->forceActiveFocus();
        settle();
        QVERIFY(tile->hasActiveFocus());
        QVERIFY2(button() != nullptr, "tile focus must reveal the button");

        button()->forceActiveFocus();
        settle();
        QVERIFY(window.activeFocusItem() != nullptr);
        QVERIFY2(button() != nullptr && button()->hasActiveFocus(),
                 "the focused volume button was destroyed as it took focus");

        QMetaObject::invokeMethod(tile, "openVolumeControl");
        settle(6);
        auto *slider = tile->findChild<QQuickItem *>(
            QStringLiteral("callParticipantVolumeSlider"));
        QVERIFY(slider != nullptr);
        QTRY_VERIFY(slider->hasActiveFocus());
        auto *popup = tile->findChild<QObject *>(
            QStringLiteral("callParticipantVolumePopup"));
        QVERIFY(popup != nullptr);
        QTRY_VERIFY(popup->property("opened").toBool());
        QTRY_COMPARE(popup->property("opacity").toDouble(), 1.0);

        const QPointF local(slider->width() / 2, slider->height() / 2);
        const QPointF scene = slider->mapToScene(local);
        QTest::mouseMove(&window, scene.toPoint());
        settle();
        QWheelEvent wheel(scene, window.mapToGlobal(scene.toPoint()),
                          QPoint(), QPoint(0, 120), Qt::NoButton,
                          Qt::NoModifier, Qt::NoScrollPhase, false);
        QGuiApplication::sendEvent(&window, &wheel);
        settle();

        QVERIFY2(app.call()->writes > 0 && app.call()->stored > 100,
                 qPrintable(QStringLiteral("the wheel did not change the "
                                           "volume (slider value %1, wheelEnabled %2, writes %3)")
                                .arg(slider->property("value").toDouble())
                                .arg(slider->property("wheelEnabled").toBool())
                                .arg(app.call()->writes)));
        QCOMPARE(app.call()->lastId, QStringLiteral("PA_remote"));

        QTest::keyClick(&window, Qt::Key_Escape);
        QTRY_VERIFY(!popup->property("visible").toBool());
        settle();
        QVERIFY2(window.activeFocusItem() != nullptr,
                 "no item has focus after the volume popup closed");
        QVERIFY2(tile->hasActiveFocus() || button() != nullptr,
                 "the tile lost its keyboard focus when the popup closed");
    }

    void theCameraMenuShowsSwitchingAndAFailedRetry()
    {
        AppController app(AppController::MockBackend);
        QSignalSpy loginSpy(app.auth(), &AuthManager::loginSucceeded);
        app.auth()->login(QStringLiteral("https://mock.local"),
                          QStringLiteral("alice"), QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));
        app.groupCall()->setLocalMediaStateForTest(true, false);

        QQmlEngine engine;
        engine.rootContext()->setContextProperty("app", &app);
        QQuickWindow window;
        window.resize(420, 700);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import MatrixClient
Item {
    width: 420
    height: 700
    CallDeviceChevron {
        objectName: "fixtureCameraChevron"
        kind: "camera"
        x: 20
        y: 20
    }
}
)"), QUrl(QStringLiteral("qrc:/cameramenuphase.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        auto *outer = qobject_cast<QQuickItem *>(owner.get());
        QVERIFY2(outer != nullptr, "the camera menu fixture must instantiate");
        outer->setParentItem(window.contentItem());
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        settle();

        auto *chevron =
            outer->findChild<QQuickItem *>(QStringLiteral("fixtureCameraChevron"));
        QVERIFY(chevron != nullptr);
        auto *menu =
            chevron->findChild<QObject *>(QStringLiteral("callDeviceMenu"));
        QVERIFY(menu != nullptr);
        QMetaObject::invokeMethod(chevron, "openMenu");
        QTRY_VERIFY(menu->property("opened").toBool());

        CallDeviceController *devices = app.callDevices();
        const quint64 generation = 7;
        const quint64 first = devices->noteCameraSwitchStarted(
            generation, QStringLiteral("camera-a"));
        QVERIFY(first != 0);
        auto *switching =
            menu->findChild<QQuickItem *>(QStringLiteral("callMenuCameraSwitching"));
        QVERIFY(switching != nullptr);
        QTRY_VERIFY(switching->property("active").toBool());
        auto *switchingRow = switching->property("item").value<QQuickItem *>();
        QVERIFY(switchingRow != nullptr);
        QVERIFY2(switchingRow->property("text").toString()
                     .startsWith(QStringLiteral("Switching camera")),
                 qPrintable(switchingRow->property("text").toString()));

        QMetaObject::invokeMethod(menu, "close");
        QTRY_VERIFY(!menu->property("visible").toBool());
        QMetaObject::invokeMethod(chevron, "openMenu");
        QTRY_VERIFY(menu->property("opened").toBool());
        QTRY_VERIFY2(switching->property("active").toBool(),
                     "reopening the menu while switching lost the phase");

        QVERIFY(devices->noteCameraSwitchApplied(
            first, generation, QStringLiteral("camera-a")));
        QTRY_VERIFY(!switching->property("active").toBool());
        auto *applied =
            menu->findChild<QQuickItem *>(QStringLiteral("callMenuCameraApplied"));
        QVERIFY(applied != nullptr);
        QTRY_VERIFY(applied->property("active").toBool());

        app.settings()->setPreferredCameraId(QStringLiteral("camera-b"));
        app.groupCall()->setLocalMediaStateForTest(false, false);
        const quint64 second = devices->noteCameraSwitchStarted(
            generation, QStringLiteral("camera-b"));
        QVERIFY(devices->noteCameraSwitchFailed(second, generation,
                                                QStringLiteral("denied")));
        auto *failed =
            menu->findChild<QQuickItem *>(QStringLiteral("callMenuCameraFailed"));
        QVERIFY(failed != nullptr);
        QTRY_VERIFY(failed->property("active").toBool());
        auto *failureText = menu->findChild<QQuickItem *>(
            QStringLiteral("callMenuCameraFailureText"));
        QVERIFY(failureText != nullptr);
        QTRY_COMPARE(failureText->property("text").toString(),
                     devices->cameraSwitchFailureText());
        auto *retry =
            menu->findChild<QQuickItem *>(QStringLiteral("callMenuCameraRetry"));
        QVERIFY(retry != nullptr);
        QTRY_VERIFY(retry->property("visible").toBool());
        auto *systemDefault = menu->findChild<QQuickItem *>(
            QStringLiteral("callMenuCameraSystemDefault"));
        QVERIFY(systemDefault != nullptr);
        QVERIFY2(systemDefault->property("enabled").toBool(),
                 "a failed switch must leave the system default usable");

        QSignalSpy retries(devices,
                           SIGNAL(cameraSwitchRetryRequested(QString)));
        QVERIFY(QMetaObject::invokeMethod(retry, "triggered"));
        QTRY_COMPARE(retries.count(), 1);
        QCOMPARE(retries.at(0).at(0).toString(), QStringLiteral("camera-b"));
        QCOMPARE(app.settings()->preferredCameraId(),
                 QStringLiteral("camera-b"));
        QVERIFY2(!app.groupCall()->cameraOn(),
                 "the failed camera must stay off until an attempt starts");

        app.groupCall()->setLocalMediaStateForTest(true, false);
        const quint64 third = devices->noteCameraSwitchStarted(
            generation, QStringLiteral("camera-a"));
        QVERIFY(devices->noteCameraSwitchApplied(
            third, generation, QStringLiteral("camera-a")));
        QTRY_VERIFY(applied->property("active").toBool());
        app.groupCall()->setLocalMediaStateForTest(false, false);
        QTRY_VERIFY2(!applied->property("active").toBool(),
                     "the in-use row survived the camera being turned off");
        QMetaObject::invokeMethod(menu, "close");
        QTRY_VERIFY(!menu->property("visible").toBool());
        QMetaObject::invokeMethod(chevron, "openMenu");
        QTRY_VERIFY(menu->property("opened").toBool());
        auto *systemDefaultAfterOff = menu->findChild<QQuickItem *>(
            QStringLiteral("callMenuCameraSystemDefault"));
        QVERIFY(systemDefaultAfterOff != nullptr);
        QVERIFY2(!systemDefaultAfterOff->property("text").toString()
                      .contains(QStringLiteral("(in use)")),
                 qPrintable(systemDefaultAfterOff->property("text").toString()));
        QCOMPARE(app.settings()->preferredCameraId(),
                 QStringLiteral("camera-b"));
    }

    void theMicrophonePinRowShowsItsWholeLabelInsideTheMenu()
    {
        AppController app(AppController::MockBackend);
        QSignalSpy loginSpy(app.auth(), &AuthManager::loginSucceeded);
        app.auth()->login(QStringLiteral("https://mock.local"),
                          QStringLiteral("alice"), QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));

        const auto row = [](const QString &id, bool isDefault) {
            QVariantMap device;
            device.insert(QStringLiteral("id"), id);
            device.insert(QStringLiteral("description"), id);
            device.insert(QStringLiteral("isDefault"), isDefault);
            return QVariant(device);
        };
        CallDeviceController *devices = app.callDevices();
        devices->setAudioDevicesForTest(
            {row(QStringLiteral("null"), true)},
            {row(QStringLiteral("null.monitor"), true),
             row(QStringLiteral("virtmic"), false)});
        devices->selectMicrophone(QStringLiteral("virtmic"));
        QCOMPARE(devices->activeMicrophoneId(), QStringLiteral("virtmic"));

        QQmlEngine engine;
        engine.rootContext()->setContextProperty("app", &app);
        QQuickWindow window;
        window.resize(600, 900);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import MatrixClient
Item {
    width: 600
    height: 900
    CallDeviceChevron {
        objectName: "fixtureMicrophoneChevron"
        kind: "microphone"
        x: 20
        y: 20
    }
}
)"), QUrl(QStringLiteral("qrc:/microphonepinrow.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        auto *outer = qobject_cast<QQuickItem *>(owner.get());
        QVERIFY2(outer != nullptr,
                 "the microphone menu fixture must instantiate");
        outer->setParentItem(window.contentItem());
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        settle();

        auto *chevron = outer->findChild<QQuickItem *>(
            QStringLiteral("fixtureMicrophoneChevron"));
        QVERIFY(chevron != nullptr);
        auto *menu = chevron->findChild<QObject *>(
            QStringLiteral("callDeviceMenu"));
        QVERIFY(menu != nullptr);
        QMetaObject::invokeMethod(chevron, "openMenu");
        QTRY_VERIFY(menu->property("opened").toBool());

        QQuickItem *pinRow = nullptr;
        const int count = menu->property("count").toInt();
        for (int i = 0; i < count; ++i) {
            QQuickItem *candidate = nullptr;
            QMetaObject::invokeMethod(menu, "itemAt",
                                      Q_RETURN_ARG(QQuickItem *, candidate),
                                      Q_ARG(int, i));
            if (candidate && candidate->property("text").toString()
                    == QStringLiteral("Use only this microphone for this session"))
                pinRow = candidate;
        }
        QVERIFY2(pinRow != nullptr,
                 "the pin row is missing with a microphone chosen");
        QVERIFY2(pinRow->property("visible").toBool(),
                 "the pin row is hidden with a microphone chosen");
        auto *pinLabel = pinRow->findChild<QQuickItem *>(
            QStringLiteral("menuItemLabel"));
        QVERIFY(pinLabel != nullptr);
        QTRY_VERIFY(pinLabel->width() > 0);
        QTRY_VERIFY2(!pinLabel->property("truncated").toBool(),
                     qPrintable(QStringLiteral(
                         "'%1' is clipped at %2 px in a %3 px menu (needs "
                         "%4 px, %5 line(s))")
                         .arg(pinRow->property("text").toString())
                         .arg(pinLabel->width())
                         .arg(menu->property("width").toInt())
                         .arg(pinLabel->property("contentWidth").toReal())
                         .arg(pinLabel->property("lineCount").toInt())));
        const auto labelInsideRow = [pinRow, pinLabel]() {
            const QPointF topLeft = pinLabel->mapToItem(pinRow, QPointF(0, 0));
            return topLeft.x() >= 0 && topLeft.y() >= 0
                   && topLeft.x() + pinLabel->width() <= pinRow->width() + 0.5
                   && topLeft.y() + pinLabel->height()
                          <= pinRow->height() + 0.5;
        };
        QTRY_VERIFY2(labelInsideRow(),
                     qPrintable(QStringLiteral(
                         "pin label (%1x%2) ends outside its %3x%4 row")
                         .arg(pinLabel->width())
                         .arg(pinLabel->height())
                         .arg(pinRow->width())
                         .arg(pinRow->height())));
        QVERIFY2(pinRow->width()
                     <= menu->property("width").toInt() + 0.5,
                 "the pin row is wider than the menu panel");

        QMetaObject::invokeMethod(menu, "close");
        QTRY_VERIFY(!menu->property("visible").toBool());
    }

    void theCameraPanelTellsSelectedFromAppliedAndOffersRetry()
    {
        AppController app(AppController::MockBackend);
        QSignalSpy loginSpy(app.auth(), &AuthManager::loginSucceeded);
        app.auth()->login(QStringLiteral("https://mock.local"),
                          QStringLiteral("alice"), QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));
        app.groupCall()->setLocalMediaStateForTest(true, false);

        QQmlEngine engine;
        engine.rootContext()->setContextProperty("app", &app);
        QQuickWindow window;
        window.resize(480, 900);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import MatrixClient
Item {
    width: 480
    height: 900
    CallDeviceSettings {
        objectName: "fixtureCameraSettings"
        width: 460
        activated: true
        settingsOnly: false
    }
}
)"), QUrl(QStringLiteral("qrc:/camerapanelphase.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        auto *outer = qobject_cast<QQuickItem *>(owner.get());
        QVERIFY2(outer != nullptr, "the camera panel fixture must instantiate");
        outer->setParentItem(window.contentItem());
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        settle();

        auto *panel =
            outer->findChild<QQuickItem *>(QStringLiteral("fixtureCameraSettings"));
        QVERIFY(panel != nullptr);
        CallDeviceController *devices = app.callDevices();
        const quint64 generation = 11;

        const quint64 switchingSerial = devices->noteCameraSwitchStarted(
            generation, QStringLiteral("camera-a"));
        auto *switching = panel->findChild<QQuickItem *>(
            QStringLiteral("callDeviceCameraSwitching"));
        QVERIFY(switching != nullptr);
        QTRY_VERIFY(switching->property("active").toBool());
        auto *switchingText = panel->findChild<QQuickItem *>(
            QStringLiteral("callDeviceCameraSwitchingText"));
        QVERIFY(switchingText != nullptr);
        QVERIFY2(switchingText->property("text").toString()
                     .startsWith(QStringLiteral("Switching camera")),
                 qPrintable(switchingText->property("text").toString()));
        QVERIFY(devices->noteCameraSwitchApplied(
            switchingSerial, generation, QStringLiteral("camera-a")));
        QTRY_VERIFY(!switching->property("active").toBool());
        auto *applied = panel->findChild<QQuickItem *>(
            QStringLiteral("callDeviceCameraApplied"));
        QVERIFY(applied != nullptr);
        QTRY_VERIFY(applied->property("active").toBool());
        auto *appliedText = panel->findChild<QQuickItem *>(
            QStringLiteral("callDeviceCameraAppliedText"));
        QVERIFY(appliedText != nullptr);
        QVERIFY2(appliedText->property("text").toString()
                     .startsWith(QStringLiteral("In use now")),
                 qPrintable(appliedText->property("text").toString()));

        app.settings()->setPreferredCameraId(QStringLiteral("camera-b"));
        app.groupCall()->setLocalMediaStateForTest(false, false);
        const quint64 failedSerial = devices->noteCameraSwitchStarted(
            generation, QStringLiteral("camera-b"));
        QVERIFY(devices->noteCameraSwitchFailed(
            failedSerial, generation, QStringLiteral("busy")));
        auto *failed = panel->findChild<QQuickItem *>(
            QStringLiteral("callDeviceCameraFailed"));
        QVERIFY(failed != nullptr);
        QTRY_VERIFY(failed->property("active").toBool());
        auto *failureText = panel->findChild<QQuickItem *>(
            QStringLiteral("callDeviceCameraFailedText"));
        QVERIFY(failureText != nullptr);
        QTRY_COMPARE(failureText->property("text").toString(),
                     devices->cameraSwitchFailureText());
        auto *retry = panel->findChild<QQuickItem *>(
            QStringLiteral("callDeviceCameraRetry"));
        QVERIFY(retry != nullptr);
        QSignalSpy retries(devices,
                           SIGNAL(cameraSwitchRetryRequested(QString)));
        QVERIFY(QMetaObject::invokeMethod(retry, "clicked"));
        QTRY_COMPARE(retries.count(), 1);
        QCOMPARE(retries.at(0).at(0).toString(), QStringLiteral("camera-b"));
        QCOMPARE(app.settings()->preferredCameraId(),
                 QStringLiteral("camera-b"));
        QVERIFY2(!app.groupCall()->cameraOn(),
                 "the failed camera must stay off until an attempt starts");

        app.groupCall()->setLocalMediaStateForTest(true, false);
        const quint64 freshSerial = devices->noteCameraSwitchStarted(
            generation, QStringLiteral("camera-a"));
        QVERIFY(devices->noteCameraSwitchApplied(
            freshSerial, generation, QStringLiteral("camera-a")));
        QTRY_VERIFY(applied->property("active").toBool());
        app.groupCall()->setLocalMediaStateForTest(false, false);
        QTRY_VERIFY2(!applied->property("active").toBool(),
                     "the in-use line survived the camera being turned off");
        QCOMPARE(app.settings()->preferredCameraId(),
                 QStringLiteral("camera-b"));
    }

#ifdef HAVE_LIGHTNING_WEBRTC
    void aRefusedLegacyReplacementKeepsItsCategoryAndTurnsTheHeaderOff()
    {
        QString whyNot;
        if (!GstCallMediaBackend::runtimeAvailable(&whyNot))
            QSKIP(qPrintable(
                QStringLiteral("webrtc runtime unavailable: ") + whyNot));
        OutboundCallClient client;
        SettingsManager settings;
        CallDeviceController devices;
        devices.setSettings(&settings);
        GstCallMediaBackend backend;
        backend.setTestToneMode(true);
        QString camera = QStringLiteral("red");
        int attempts = 0;
        backend.setCameraResolver([&camera, &attempts](int) {
            ++attempts;
            GstCallMediaBackend::CameraPlan plan;
            plan.front = camera == QLatin1String("broken")
                ? QStringLiteral(
                      "videotestsrc is-live=true name=capsrc "
                      "! video/x-raw,width=160,height=120,"
                      "framerate=(fraction)15/1 ! no-such-element")
                : QStringLiteral(
                      "videotestsrc is-live=true pattern=red name=capsrc "
                      "! video/x-raw,width=160,height=120,"
                      "framerate=(fraction)15/1");
            return plan;
        });
        CallController calls;
        calls.setClient(&client);
        calls.setMediaBackend(&backend);

        quint64 generation = 0;
        QObject::connect(
            &backend, &GstCallMediaBackend::cameraSelectionFailed, &devices,
            [&devices, &generation](const QString &, quint64 serial,
                                    const QString &category) {
                devices.noteCameraSwitchFailed(serial, generation, category);
            });
        QObject::connect(&calls, &CallController::videoStateChanged, &devices,
                         [&calls, &devices, &generation] {
                             if (!calls.cameraOn())
                                 devices.noteCameraSwitchedOff(generation);
                         });
        QObject::connect(
            &devices, &CallDeviceController::cameraSwitchRetryRequested,
            &calls, [&calls, &devices, &generation](const QString &requestedId) {
                const quint64 retrySerial = devices.noteCameraSwitchStarted(
                    ++generation, requestedId);
                if (retrySerial != 0 && !calls.retryCameraSelection(retrySerial))
                    devices.noteCameraSwitchFailed(
                        retrySerial, generation, QStringLiteral("start_failed"));
            });

        QVERIFY2(calls.placeCall(QStringLiteral("!r:x"),
                                 QStringLiteral("@peer:x"), true),
                 qPrintable(calls.lastRefusal()));
        const QString callId = calls.activeCallId();
        QVERIFY(!callId.isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(backend.cameraFrontLiveForTest(), 15000);
        QVERIFY(calls.cameraOn());

        const quint64 serial = devices.noteCameraSwitchStarted(
            ++generation, QStringLiteral("camera-b"));
        QVERIFY(serial != 0);
        camera = QStringLiteral("broken");
        backend.cameraSelectionChanged(callId, serial);

        QTRY_COMPARE_WITH_TIMEOUT(devices.cameraSwitchPhase(),
                                  QStringLiteral("failed"), 6000);
        QCOMPARE(devices.cameraSwitchFailure(),
                 QStringLiteral("start_failed"));
        QVERIFY2(devices.cameraSwitchFailureText().contains(
                     QStringLiteral("could not be started")),
                 qPrintable(devices.cameraSwitchFailureText()));
        QVERIFY2(!calls.cameraOn(),
                 "the header still reads the camera as on after a refusal");
        QVERIFY(!backend.cameraFrontLiveForTest());

        QTRY_VERIFY_WITH_TIMEOUT(!backend.cameraReleasePendingForTest(), 5000);
        const int attemptsBeforeRetry = attempts;
        QSignalSpy retries(&devices,
                           SIGNAL(cameraSwitchRetryRequested(QString)));
        devices.retryCameraSwitch();
        QCOMPARE(retries.count(), 1);
        QCOMPARE(retries.at(0).at(0).toString(),
                 QStringLiteral("camera-b"));
        QTRY_VERIFY2_WITH_TIMEOUT(attempts > attemptsBeforeRetry,
                                  "retry did not start a new capture attempt", 6000);
        QTRY_COMPARE_WITH_TIMEOUT(devices.cameraSwitchPhase(),
                                  QStringLiteral("failed"), 6000);
        QVERIFY2(!calls.cameraOn(),
                 "a refused retry marked the camera on");
        QVERIFY(!backend.cameraFrontLiveForTest());

        QVERIFY(calls.hangup());
    }
#endif

    void theCameraInUseRowsFollowTheOwningCallsCapture()
    {
        CameraSettingsStub settings;
        CameraDevicesStub devices;
        CameraUiApp app(&devices, &settings);
        app.callsStub()->setState(
            static_cast<int>(CallController::State::Active));
        app.callsStub()->setCameraOn(true);

        const quint64 serial = devices.noteCameraSwitchStarted(
            4, QStringLiteral("camera-b"));
        QVERIFY(devices.noteCameraSwitchApplied(
            serial, 4, QStringLiteral("camera-b")));

        QQmlEngine engine;
        engine.rootContext()->setContextProperty("app", &app);
        QQuickWindow window;
        window.resize(400, 600);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import MatrixClient
Item {
    width: 400
    height: 600
    CallDeviceChevron {
        objectName: "fixtureCameraChevron"
        kind: "camera"
        x: 20
        y: 20
    }
}
)"), QUrl(QStringLiteral("qrc:/camerainusecapture.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        auto *outer = qobject_cast<QQuickItem *>(owner.get());
        QVERIFY2(outer != nullptr, "the in-use fixture must instantiate");
        outer->setParentItem(window.contentItem());
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        settle();

        auto *chevron =
            outer->findChild<QQuickItem *>(QStringLiteral("fixtureCameraChevron"));
        QVERIFY(chevron != nullptr);
        auto *menu =
            chevron->findChild<QObject *>(QStringLiteral("callDeviceMenu"));
        QVERIFY(menu != nullptr);
        QMetaObject::invokeMethod(chevron, "openMenu");
        QTRY_VERIFY(menu->property("opened").toBool());

        auto *rows =
            menu->findChild<QObject *>(QStringLiteral("callMenuCameraRows"));
        QVERIFY(rows != nullptr);
        const auto row = [rows](int index) {
            QQuickItem *item = nullptr;
            QMetaObject::invokeMethod(rows, "itemAt",
                                      Q_RETURN_ARG(QQuickItem *, item),
                                      Q_ARG(int, index));
            return item;
        };
        auto *selectedRow = row(0);
        auto *appliedRow = row(1);
        QVERIFY(selectedRow != nullptr);
        QVERIFY(appliedRow != nullptr);
        auto *appliedLoader = menu->findChild<QQuickItem *>(
            QStringLiteral("callMenuCameraApplied"));
        QVERIFY(appliedLoader != nullptr);

        QTRY_VERIFY(appliedLoader->property("active").toBool());
        QTRY_VERIFY2(appliedRow->property("text").toString()
                         .contains(QStringLiteral("(in use)")),
                     qPrintable(appliedRow->property("text").toString()));
        QVERIFY(selectedRow->property("radioSelected").toBool());

        app.callsStub()->setCameraOn(false);
        QTRY_VERIFY(!appliedLoader->property("active").toBool());
        QTRY_VERIFY2(!appliedRow->property("text").toString()
                         .contains(QStringLiteral("(in use)")),
                     qPrintable(appliedRow->property("text").toString()));
        QMetaObject::invokeMethod(menu, "close");
        QTRY_VERIFY(!menu->property("visible").toBool());
        QMetaObject::invokeMethod(chevron, "openMenu");
        QTRY_VERIFY(menu->property("opened").toBool());
        QTRY_VERIFY(!appliedLoader->property("active").toBool());
        QVERIFY2(!appliedRow->property("text").toString()
                      .contains(QStringLiteral("(in use)")),
                 qPrintable(appliedRow->property("text").toString()));
        QVERIFY2(selectedRow->property("radioSelected").toBool(),
                 "turning the camera off dropped the selected camera");
        QCOMPARE(devices.activeCameraId(), QStringLiteral("camera-a"));

        app.callsStub()->setCameraOn(false);
        app.groupCallStub()->setActive(true);
        app.groupCallStub()->setCameraOn(true);
        QTRY_VERIFY(appliedLoader->property("active").toBool());
        QTRY_VERIFY2(appliedRow->property("text").toString()
                         .contains(QStringLiteral("(in use)")),
                     qPrintable(appliedRow->property("text").toString()));
        app.groupCallStub()->setCameraOn(false);
        QTRY_VERIFY2(!appliedLoader->property("active").toBool(),
                     "the SFU lane kept an in-use row with no capture");
        QTRY_VERIFY2(!appliedRow->property("text").toString()
                         .contains(QStringLiteral("(in use)")),
                     qPrintable(appliedRow->property("text").toString()));
    }

    void theCameraChevronMenuIsKeyboardOperable()
    {
        CameraSettingsStub settings;
        CameraDevicesStub devices;
        CameraUiApp app(&devices, &settings);
        app.groupCallStub()->setCameraOn(true);

        QQmlEngine engine;
        engine.rootContext()->setContextProperty("app", &app);
        QQuickWindow window;
        window.resize(400, 600);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import MatrixClient
Item {
    width: 400
    height: 600
    CallDeviceChevron {
        objectName: "fixtureCameraChevron"
        kind: "camera"
        x: 20
        y: 20
    }
}
)"), QUrl(QStringLiteral("qrc:/cameramenukeyboard.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        auto *outer = qobject_cast<QQuickItem *>(owner.get());
        QVERIFY2(outer != nullptr, "the keyboard fixture must instantiate");
        outer->setParentItem(window.contentItem());
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        settle();

        auto *chevron =
            outer->findChild<QQuickItem *>(QStringLiteral("fixtureCameraChevron"));
        QVERIFY(chevron != nullptr);
        chevron->forceActiveFocus();
        settle();
        QVERIFY(chevron->hasActiveFocus());

        const quint64 appliedSerial = devices.noteCameraSwitchStarted(
            3, QStringLiteral("camera-b"));
        QVERIFY(devices.noteCameraSwitchApplied(
            appliedSerial, 3, QStringLiteral("camera-b")));
        auto *menu =
            chevron->findChild<QObject *>(QStringLiteral("callDeviceMenu"));
        QVERIFY(menu != nullptr);
        QMetaObject::invokeMethod(chevron, "openMenu");
        QTRY_VERIFY(menu->property("opened").toBool());
        QTRY_VERIFY(menu->property("activeFocus").toBool());

        auto *rows =
            menu->findChild<QObject *>(QStringLiteral("callMenuCameraRows"));
        QVERIFY(rows != nullptr);
        QQuickItem *selectedRow = nullptr;
        QTRY_VERIFY(QMetaObject::invokeMethod(
                        rows, "itemAt",
                        Q_RETURN_ARG(QQuickItem *, selectedRow),
                        Q_ARG(int, 0))
                    && selectedRow != nullptr);
        QVERIFY2(selectedRow->property("radioSelected").toBool(),
                 "the selected camera row is not marked selected");
        QQuickItem *appliedCameraRow = nullptr;
        QTRY_VERIFY(QMetaObject::invokeMethod(
                        rows, "itemAt",
                        Q_RETURN_ARG(QQuickItem *, appliedCameraRow),
                        Q_ARG(int, 1))
                    && appliedCameraRow != nullptr);
        QVERIFY2(appliedCameraRow->property("text").toString()
                     .contains(QStringLiteral("(in use)")),
                 qPrintable(appliedCameraRow->property("text").toString()));
        auto *appliedLoader =
            menu->findChild<QQuickItem *>(QStringLiteral("callMenuCameraApplied"));
        QVERIFY(appliedLoader != nullptr);
        auto *appliedRow = appliedLoader->property("item").value<QQuickItem *>();
        QVERIFY(appliedRow != nullptr);
        QVERIFY2(appliedRow->property("text").toString()
                     .contains(QStringLiteral("Camera B")),
                 qPrintable(appliedRow->property("text").toString()));

        QTest::keyClick(&window, Qt::Key_Down);
        QTest::keyClick(&window, Qt::Key_Down);
        QTest::keyClick(&window, Qt::Key_Down);
        QTest::keyClick(&window, Qt::Key_Return);
        QTRY_COMPARE(devices.selectedId, QStringLiteral("camera-b"));
        QTRY_VERIFY(!menu->property("opened").toBool());
        QTRY_VERIFY2(chevron->hasActiveFocus(),
                     "focus did not return to the camera chevron");
    }

    void theCameraMenuKeepsItsStatusInsideANarrowWindow()
    {
        AppController app(AppController::MockBackend);
        QSignalSpy loginSpy(app.auth(), &AuthManager::loginSucceeded);
        app.auth()->login(QStringLiteral("https://mock.local"),
                          QStringLiteral("alice"), QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));

        QQmlEngine engine;
        engine.rootContext()->setContextProperty("app", &app);
        QQuickWindow window;
        window.resize(360, 640);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import MatrixClient
Item {
    width: 360
    height: 640
    CallDeviceChevron {
        objectName: "fixtureCameraChevron"
        kind: "camera"
        x: 20
        y: 20
    }
}
)"), QUrl(QStringLiteral("qrc:/cameramenunarrow.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        auto *outer = qobject_cast<QQuickItem *>(owner.get());
        QVERIFY2(outer != nullptr, "the narrow fixture must instantiate");
        outer->setParentItem(window.contentItem());
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        settle();

        auto *chevron =
            outer->findChild<QQuickItem *>(QStringLiteral("fixtureCameraChevron"));
        QVERIFY(chevron != nullptr);
        auto *menu =
            chevron->findChild<QObject *>(QStringLiteral("callDeviceMenu"));
        QVERIFY(menu != nullptr);
        QMetaObject::invokeMethod(chevron, "openMenu");
        QTRY_VERIFY(menu->property("opened").toBool());
        auto *content = menu->property("contentItem").value<QQuickItem *>();
        QVERIFY(content != nullptr);

        const auto insideMenu = [content](QQuickItem *row) {
            const qreal left = row->mapToItem(content, QPointF(0, 0)).x();
            const qreal right =
                row->mapToItem(content, QPointF(row->width(), 0)).x();
            return row->width() > 0.0 && left >= -0.5
                && right <= content->width() + 0.5;
        };

        CallDeviceController *devices = app.callDevices();
        const quint64 serial = devices->noteCameraSwitchStarted(
            21, QStringLiteral("camera-b"));
        auto *switching = menu->findChild<QQuickItem *>(
            QStringLiteral("callMenuCameraSwitching"));
        QVERIFY(switching != nullptr);
        QTRY_VERIFY(switching->property("active").toBool());
        auto *switchingRow = switching->property("item").value<QQuickItem *>();
        QVERIFY(switchingRow != nullptr);
        QVERIFY2(insideMenu(switchingRow),
                 "the switching row is wider than the narrow menu");

        QVERIFY(devices->noteCameraSwitchFailed(serial, 21,
                                                QStringLiteral("denied")));
        auto *failureText = menu->findChild<QQuickItem *>(
            QStringLiteral("callMenuCameraFailureText"));
        QVERIFY(failureText != nullptr);
        auto *retry =
            menu->findChild<QQuickItem *>(QStringLiteral("callMenuCameraRetry"));
        QVERIFY(retry != nullptr);
        QTRY_VERIFY(retry->property("visible").toBool());
        QVERIFY2(insideMenu(failureText),
                 "the failure text overflows the narrow menu");
        QVERIFY2(insideMenu(retry),
                 "the retry item overflows the narrow menu");
        QVERIFY2(retry->mapToItem(content, QPointF(retry->width(), 0)).x()
                     <= 360.0,
                 "the retry item is drawn outside the window");
    }

    void theCallBarCameraButtonsReadTheRealCapture()
    {
        SettingsManager settings;
        CallDeviceController devices;
        devices.setSettings(&settings);
        CameraSettingsStub settingsStub;
        CameraUiApp app(&devices, &settingsStub);
        app.callsStub()->setState(
            static_cast<int>(CallController::State::Active));
        app.callsStub()->setCameraOn(true);
        app.groupCallStub()->setCameraOn(true);

        QQmlEngine engine;
        engine.rootContext()->setContextProperty("app", &app);
        QQuickWindow window;
        window.resize(760, 260);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import MatrixClient
Item {
    width: 760
    height: 260
    CallHeaderBar { objectName: "legacyBar"; y: 0 }
    CallHeaderBar { objectName: "groupBar"; y: 110; previewMode: true }
}
)"), QUrl(QStringLiteral("qrc:/callbarcameracapture.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        auto *outer = qobject_cast<QQuickItem *>(owner.get());
        QVERIFY2(outer != nullptr, "the header fixture must instantiate");
        outer->setParentItem(window.contentItem());
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        settle();

        auto *legacyBar =
            outer->findChild<QQuickItem *>(QStringLiteral("legacyBar"));
        auto *groupBar =
            outer->findChild<QQuickItem *>(QStringLiteral("groupBar"));
        QVERIFY(legacyBar != nullptr);
        QVERIFY(groupBar != nullptr);
        QQuickItem *legacyButton = nullptr;
        QQuickItem *groupButton = nullptr;
        QTRY_VERIFY((legacyButton = legacyBar->findChild<QQuickItem *>(
                         QStringLiteral("callBarLegacyCameraButton")))
                    != nullptr);
        QTRY_VERIFY((groupButton = groupBar->findChild<QQuickItem *>(
                         QStringLiteral("callBarCameraButton")))
                    != nullptr);

        const auto accessible = [](QQuickItem *item) {
            return QQmlProperty::read(item, QStringLiteral("Accessible.name"),
                                      qmlContext(item))
                .toString();
        };
        const auto captureMatches = [&](const QString &icon,
                                        const QString &role,
                                        const QString &name) {
            for (QQuickItem *button : { legacyButton, groupButton }) {
                const bool iconed = QTest::qWaitFor(
                    [button, &icon] {
                        return button->property("iconName").toString() == icon;
                    },
                    5000);
                if (!iconed || button->property("role").toString() != role)
                    return false;
                if (!accessible(button).contains(name))
                    return false;
            }
            return true;
        };

        QVERIFY2(captureMatches(QStringLiteral("videocam"),
                                QStringLiteral("active"),
                                QStringLiteral("Turn off")),
                 "a live camera did not read as on");

        const quint64 generation = 31;
        const quint64 switching = devices.noteCameraSwitchStarted(
            generation, QStringLiteral("camera-b"));
        QVERIFY2(captureMatches(QStringLiteral("videocam_off"),
                                QStringLiteral("neutral"),
                                QStringLiteral("Switching camera")),
                 "a switching camera still read as on");
        QVERIFY(devices.noteCameraSwitchFailed(switching, generation,
                                               QStringLiteral("denied")));
        app.callsStub()->setCameraOn(false);
        app.groupCallStub()->setCameraOn(false);
        QVERIFY2(captureMatches(QStringLiteral("videocam_off"),
                                QStringLiteral("neutral"),
                                QStringLiteral("failed")),
                 "a failed switch did not read as off");
        app.callsStub()->setCameraOn(true);
        app.groupCallStub()->setCameraOn(true);
        QVERIFY2(captureMatches(QStringLiteral("videocam"),
                                QStringLiteral("active"),
                                QStringLiteral("Turn off")),
                 "a camera recovered after a failed switch still read as off");

        const quint64 applied = devices.noteCameraSwitchStarted(
            generation, QStringLiteral("camera-b"));
        QVERIFY(devices.noteCameraSwitchApplied(
            applied, generation, QStringLiteral("camera-b")));
        QVERIFY2(captureMatches(QStringLiteral("videocam"),
                                QStringLiteral("active"),
                                QStringLiteral("Turn off")),
                 "an applied camera did not read as on");
    }

    void theCaptionToggleOnlyAppearsDuringAnSfuCall()
    {
        AppController app(AppController::MockBackend);
        QSignalSpy loginSpy(app.auth(), &AuthManager::loginSucceeded);
        app.auth()->login(QStringLiteral("https://mock.local"),
                          QStringLiteral("alice"), QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));

        QQmlEngine engine;
        QQuickWindow window;
        window.resize(420, 700);
        {
            std::unique_ptr<QObject> owner;
            QObject *menu = openSpeakerMenu(engine, app, window, owner);
            QVERIFY2(menu != nullptr, "the speaker menu must instantiate");
            QTRY_VERIFY(menu->property("opened").toBool());
            auto *toggle = menu->findChild<QObject *>(
                QStringLiteral("callMenuCaptionsToggle"));
            QVERIFY2(toggle != nullptr,
                     "the speaker menu has no live-captions toggle");
            QVERIFY2(!toggle->property("visible").toBool(),
                     "the captions toggle is offered outside a call");
        }

        app.groupCall()->setCallStateForTest(
            SfuCallController::State::Connected);
        std::unique_ptr<QObject> owner;
        QObject *menu = openSpeakerMenu(engine, app, window, owner);
        QVERIFY2(menu != nullptr, "the speaker menu must instantiate");
        QTRY_VERIFY(menu->property("opened").toBool());
        auto *toggle =
            menu->findChild<QObject *>(QStringLiteral("callMenuCaptionsToggle"));
        QVERIFY(toggle != nullptr);
        QTRY_VERIFY2(toggle->property("visible").toBool(),
                     "the captions toggle is missing from a live SFU call");
    }

    void theCaptionToggleExplainsHowToEnableLocalAi()
    {
        AppController app(AppController::MockBackend);
        QSignalSpy loginSpy(app.auth(), &AuthManager::loginSucceeded);
        app.auth()->login(QStringLiteral("https://mock.local"),
                          QStringLiteral("alice"), QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));
        app.groupCall()->setCallStateForTest(
            SfuCallController::State::Connected);

        CallCaptionController *captions = captionController(app);
        QVERIFY2(captions != nullptr,
                 "AppController does not expose a caption controller");
        QCOMPARE(captions->state(), QStringLiteral("unavailable"));

        QQmlEngine engine;
        QQuickWindow window;
        window.resize(420, 700);
        std::unique_ptr<QObject> owner;
        QObject *menu = openSpeakerMenu(engine, app, window, owner);
        QVERIFY(menu != nullptr);
        QTRY_VERIFY(menu->property("opened").toBool());
        auto *toggle =
            menu->findChild<QObject *>(QStringLiteral("callMenuCaptionsToggle"));
        QVERIFY(toggle != nullptr);

        QVERIFY(QMetaObject::invokeMethod(toggle, "triggered"));
        QObject *explanation = nullptr;
        QTRY_VERIFY((explanation = menu->findChild<QObject *>(
                         QStringLiteral("callMenuCaptionsExplanation")))
                    != nullptr);
        QTRY_VERIFY(explanation->property("visible").toBool());
        QVERIFY2(explanation->property("text").toString().contains(
                     QStringLiteral("Local AI transcription")),
                 qPrintable(explanation->property("text").toString()));
        QVERIFY2(!toggle->property("checked").toBool(),
                 "a missing recognizer must not look enabled");
        QCOMPARE(captions->state(), QStringLiteral("unavailable"));
        QVERIFY(!captions->active());

#ifdef LIGHTNING_ENABLE_LOCAL_AI
        auto *ai = qobject_cast<lightning::ai::AiController *>(app.ai());
        QVERIFY(ai);
        QTemporaryDir emptyRuntime;
        QVERIFY(emptyRuntime.isValid());
        const bool originalEnabled = ai->enabled();
        const QString capability = QStringLiteral("transcription");
        const bool originalCapability = ai->capabilityEnabled(capability);
        const auto restoreAi = qScopeGuard([&] {
            ai->setCapabilityEnabled(capability, originalCapability);
            ai->setEnabled(originalEnabled);
        });
        ai->engineRegistry()->setSearchDirectoriesForTest({emptyRuntime.path()});
        ai->setEnabled(true);
        ai->setCapabilityEnabled(capability, true);
        QTRY_VERIFY(explanation->property("text").toString().contains(
            QStringLiteral("Not installed in this build")));
        QCOMPARE(captions->state(), QStringLiteral("unavailable"));
        QVERIFY(!captions->active());
        QCOMPARE(ai->spawnCountForTest(), 0);
#endif

        auto *settings = menu->findChild<QObject *>(
            QStringLiteral("callMenuCaptionsSettings"));
        QVERIFY2(settings != nullptr, "the explanation offers no way to Labs");
        QVERIFY(settings->property("visible").toBool());
        QSignalSpy sectionSpy(&app, &AppController::settingsSectionRequested);
        QVERIFY(QMetaObject::invokeMethod(settings, "triggered"));
        QTRY_COMPARE(sectionSpy.count(), 1);
        QCOMPARE(sectionSpy.at(0).at(0).toString(), QStringLiteral("labs"));
    }

    void aReadyCaptionToggleShowsThePanelAndRevisesProvisionalText()
    {
        AppController app(AppController::MockBackend);
        QSignalSpy loginSpy(app.auth(), &AuthManager::loginSucceeded);
        app.auth()->login(QStringLiteral("https://mock.local"),
                          QStringLiteral("alice"), QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));
        app.groupCall()->setCallStateForTest(
            SfuCallController::State::Connected);

        CallCaptionController *captions = captionController(app);
        QVERIFY(captions != nullptr);
        FakeCaptionRecognizer fake;
        captions->setRecognizer(&fake);
        captions->setCallContext(0, 1, true);

        QQmlEngine engine;
        QQuickWindow window;
        std::unique_ptr<QObject> owner;
        QQuickItem *stage =
            buildCaptionStage(engine, app, window, owner, true);
        QVERIFY2(stage != nullptr, "the call stage must instantiate");
        auto *chevron = stage->parentItem()->findChild<QQuickItem *>(
            QStringLiteral("fixtureSpeakerChevron"));
        QVERIFY(chevron != nullptr);
        auto *menu = chevron->findChild<QObject *>(
            QStringLiteral("callDeviceMenu"));
        QVERIFY(menu != nullptr);
        QMetaObject::invokeMethod(chevron, "openMenu");
        QTRY_VERIFY(menu->property("opened").toBool());
        auto *toggle =
            menu->findChild<QObject *>(QStringLiteral("callMenuCaptionsToggle"));
        QVERIFY(toggle != nullptr);
        QVERIFY(QMetaObject::invokeMethod(toggle, "triggered"));

        QTRY_COMPARE(captions->state(), QStringLiteral("loading"));
        QVERIFY(captions->active());
        QCOMPARE(fake.startCount, 1);

        QQuickItem *panel = nullptr;
        QTRY_VERIFY((panel = captionPanel(stage)) != nullptr);
        auto *status = panel->findChild<QObject *>(
            QStringLiteral("callCaptionsStatus"));
        QVERIFY(status != nullptr);
        QCOMPARE(status->property("text").toString(),
                 QStringLiteral("Experimental · processed on this device"));

        fake.emitRunning(fake.startedId());
        QTRY_COMPARE(captions->state(), QStringLiteral("running"));

        const CaptionStreamId id = fake.startedId();
        fake.emitSegment(captionSegment(id, 1, QStringLiteral("Hel"), false));
        settle(4);
        auto *rows = panel->findChild<QObject *>(
            QStringLiteral("callCaptionsRows"));
        QVERIFY(rows != nullptr);
        QTRY_COMPARE(rows->property("count").toInt(), 1);
        auto *first = captionRowText(rows, 0);
        QVERIFY(first != nullptr);
        QCOMPARE(first->property("text").toString(), QStringLiteral("Hel"));

        fake.emitSegment(captionSegment(id, 1, QStringLiteral("Hello"), false));
        settle(4);
        QTRY_COMPARE(rows->property("count").toInt(), 1);
        QTRY_COMPARE(first->property("text").toString(),
                     QStringLiteral("Hello"));

        fake.emitSegment(
            captionSegment(id, 1, QStringLiteral("Hello."), true));
        settle(4);
        QTRY_COMPARE(rows->property("count").toInt(), 1);
        QTRY_COMPARE(first->property("text").toString(),
                     QStringLiteral("Hello."));

        fake.emitSegment(
            captionSegment(id, 2, QStringLiteral("World"), true));
        settle(4);
        QTRY_COMPARE(rows->property("count").toInt(), 2);
        auto *second = captionRowText(rows, 1);
        QVERIFY(second != nullptr);
        QTRY_COMPARE(second->property("text").toString(),
                     QStringLiteral("World"));
    }

    void captionsRenderPlainTextWithoutLinksAndKeepBoundedHistory()
    {
        AppController app(AppController::MockBackend);
        QSignalSpy loginSpy(app.auth(), &AuthManager::loginSucceeded);
        app.auth()->login(QStringLiteral("https://mock.local"),
                          QStringLiteral("alice"), QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));
        app.groupCall()->setCallStateForTest(
            SfuCallController::State::Connected);

        CallCaptionController *captions = captionController(app);
        QVERIFY(captions != nullptr);
        FakeCaptionRecognizer fake;
        captions->setRecognizer(&fake);
        captions->setCallContext(0, 1, true);
        captions->setEnabledForCall(true);
        fake.emitRunning(fake.startedId());
        QTRY_COMPARE(captions->state(), QStringLiteral("running"));

        QQmlEngine engine;
        engine.rootContext()->setContextProperty("app", &app);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import MatrixClient
Item {
    width: 700
    height: 300
    CallCaptions {
        width: parent.width
    }
}
)"), QUrl(QStringLiteral("qrc:/captionsplain.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        auto *outer = qobject_cast<QQuickItem *>(owner.get());
        QVERIFY(outer != nullptr);
        QQuickItem *panel = outer->findChild<QQuickItem *>(
            QStringLiteral("callCaptionsPanel"));
        QVERIFY(panel != nullptr);

        const CaptionStreamId id = fake.startedId();
        const QString markup =
            QStringLiteral("<b>x</b><img src=\"https://example.org/a.png\">");
        fake.emitSegment(captionSegment(id, 1, markup, true));
        settle(4);
        auto *richRepeater = panel->findChild<QObject *>(
            QStringLiteral("callCaptionsRows"));
        QVERIFY(richRepeater != nullptr);
        QTRY_COMPARE(richRepeater->property("count").toInt(), 1);
        auto *rich = captionRowText(richRepeater, 0);
        QVERIFY(rich != nullptr);
        QTRY_COMPARE(rich->property("text").toString(), markup);
        QCOMPARE(rich->property("textFormat").toInt(),
                 panel->property("plainTextFormat").toInt());

        for (quint64 sequence = 2; sequence <= 206; ++sequence)
            fake.emitSegment(captionSegment(
                id, sequence, QStringLiteral("line %1").arg(sequence), true));
        settle(8);

        auto *model = qobject_cast<CallCaptionModel *>(captions->segments());
        QVERIFY(model != nullptr);
        QTRY_COMPARE(model->rowCount(), CallCaptionModel::kMaxSegments);
        auto *rows = panel->findChild<QObject *>(
            QStringLiteral("callCaptionsRows"));
        QVERIFY(rows != nullptr);
        QTRY_COMPARE(rows->property("count").toInt(),
                     CallCaptionModel::kMaxSegments);
        auto *viewport = panel->findChild<QQuickItem *>(
            QStringLiteral("callCaptionsRowsViewport"));
        QVERIFY(viewport != nullptr);
        const int rowHeight = panel->property("rowHeight").toInt();
        const int maxSegments = panel->property("maxSegments").toInt();
        QCOMPARE(maxSegments, 3);
        QVERIFY2(viewport->height() <= maxSegments * rowHeight + 0.5,
                 "the caption strip grew past its bounded row window");
        auto *last = captionRowText(rows, CallCaptionModel::kMaxSegments - 1);
        QVERIFY(last != nullptr);
        QTRY_COMPARE(last->property("text").toString(),
                     QStringLiteral("line 206"));
    }

    void captionAnnouncementsQueueEveryFinalOnceAndSpaceThem()
    {
        AppController app(AppController::MockBackend);
        QSignalSpy loginSpy(app.auth(), &AuthManager::loginSucceeded);
        app.auth()->login(QStringLiteral("https://mock.local"),
                          QStringLiteral("alice"), QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));
        app.groupCall()->setCallStateForTest(
            SfuCallController::State::Connected);

        CallCaptionController *captions = captionController(app);
        QVERIFY(captions != nullptr);
        FakeCaptionRecognizer fake;
        captions->setRecognizer(&fake);
        captions->setCallContext(0, 1, true);
        captions->setEnabledForCall(true);
        fake.emitRunning(fake.startedId());
        QTRY_COMPARE(captions->state(), QStringLiteral("running"));

        QQmlEngine engine;
        QQuickWindow window;
        std::unique_ptr<QObject> owner;
        QQuickItem *stage = buildCaptionStage(engine, app, window, owner);
        QVERIFY(stage != nullptr);
        QQuickItem *panel = nullptr;
        QTRY_VERIFY((panel = captionPanel(stage)) != nullptr);

        s_captionAnnouncements.clear();
        QAccessible::setActive(true);
        const auto previous =
            QAccessible::installUpdateHandler(captureCaptionAnnouncement);
        const auto restore = qScopeGuard([&] {
            QAccessible::installUpdateHandler(previous);
            QAccessible::setActive(false);
        });

        const CaptionStreamId id = fake.startedId();
        fake.emitSegment(captionSegment(id, 1, QStringLiteral("Hel"), false));
        settle(4);
        QVERIFY2(s_captionAnnouncements.isEmpty(),
                 qPrintable(s_captionAnnouncements.join(" | ")));

        fake.emitSegment(captionSegment(id, 1, QStringLiteral("Hello."), true));
        QTRY_COMPARE(s_captionAnnouncements.size(), 1);
        QCOMPARE(s_captionAnnouncements.first(),
                 QStringLiteral("Hello."));
        QCOMPARE(panel->property("lastAnnouncement").toString(),
                 QStringLiteral("Hello."));

        fake.emitSegment(captionSegment(id, 2, QStringLiteral("World"), true));
        fake.emitSegment(captionSegment(id, 3, QStringLiteral("Again."), true));
        settle(4);
        QCOMPARE(s_captionAnnouncements.size(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(s_captionAnnouncements.size(), 2, 3000);
        QCOMPARE(s_captionAnnouncements.at(1), QStringLiteral("World\nAgain."));
        QTest::qWait(2200);
        QCOMPARE(s_captionAnnouncements.size(), 2);
    }

    void queuedCaptionAnnouncementsAreClearedOnAStreamReset()
    {
        AppController app(AppController::MockBackend);
        QSignalSpy loginSpy(app.auth(), &AuthManager::loginSucceeded);
        app.auth()->login(QStringLiteral("https://mock.local"),
                          QStringLiteral("alice"), QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));
        app.groupCall()->setCallStateForTest(
            SfuCallController::State::Connected);

        CallCaptionController *captions = captionController(app);
        QVERIFY(captions != nullptr);
        FakeCaptionRecognizer fake;
        captions->setRecognizer(&fake);
        captions->setCallContext(0, 1, true);
        captions->setEnabledForCall(true);
        fake.emitRunning(fake.startedId());
        QTRY_COMPARE(captions->state(), QStringLiteral("running"));

        QQmlEngine engine;
        QQuickWindow window;
        std::unique_ptr<QObject> owner;
        QQuickItem *stage = buildCaptionStage(engine, app, window, owner);
        QVERIFY(stage != nullptr);
        QQuickItem *panel = nullptr;
        QTRY_VERIFY((panel = captionPanel(stage)) != nullptr);

        s_captionAnnouncements.clear();
        QAccessible::setActive(true);
        const auto previous =
            QAccessible::installUpdateHandler(captureCaptionAnnouncement);
        const auto restore = qScopeGuard([&] {
            QAccessible::installUpdateHandler(previous);
            QAccessible::setActive(false);
        });

        const CaptionStreamId id = fake.startedId();
        fake.emitSegment(captionSegment(id, 1, QStringLiteral("first"), true));
        QTRY_COMPARE(s_captionAnnouncements.size(), 1);
        QCOMPARE(s_captionAnnouncements.first(), QStringLiteral("first"));

        fake.emitSegment(captionSegment(id, 2, QStringLiteral("queued"), true));
        settle(4);
        QCOMPARE(s_captionAnnouncements.size(), 1);

        captions->setLanguage(QStringLiteral("de"));
        QTRY_COMPARE(captions->state(), QStringLiteral("loading"));
        QTRY_VERIFY(captionPanel(stage) != nullptr);
        const auto *model = qobject_cast<QAbstractItemModel *>(captions->segments());
        QVERIFY(model != nullptr);
        QCOMPARE(model->rowCount(), 2);
        QCOMPARE(panel->property("lastAnnouncement").toString(), QString());
        QTest::qWait(2400);
        QCOMPARE(s_captionAnnouncements.size(), 1);
        QCOMPARE(s_captionAnnouncements.first(), QStringLiteral("first"));

        fake.emitRunning(fake.startedId());
        fake.emitSegment(captionSegment(fake.startedId(), 2,
                                        QStringLiteral("new stream"), true));
        QTRY_COMPARE(s_captionAnnouncements.size(), 2);
        QCOMPARE(s_captionAnnouncements.last(), QStringLiteral("new stream"));
    }

    void anUnsupportedCaptionLanguageExplainsAndOffersRetryAndStop()
    {
        AppController app(AppController::MockBackend);
        QSignalSpy loginSpy(app.auth(), &AuthManager::loginSucceeded);
        app.auth()->login(QStringLiteral("https://mock.local"),
                          QStringLiteral("alice"), QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));
        app.groupCall()->setCallStateForTest(
            SfuCallController::State::Connected);

        CallCaptionController *captions = captionController(app);
        QVERIFY(captions != nullptr);
        FakeCaptionRecognizer fake;
        captions->setRecognizer(&fake);
        captions->setCallContext(0, 1, true);
        captions->setEnabledForCall(true);
        fake.emitRunning(fake.startedId());
        QTRY_COMPARE(captions->state(), QStringLiteral("running"));

        QQmlEngine engine;
        QQuickWindow window;
        std::unique_ptr<QObject> owner;
        QQuickItem *stage = buildCaptionStage(engine, app, window, owner);
        QVERIFY(stage != nullptr);
        QQuickItem *panel = nullptr;
        QTRY_VERIFY((panel = captionPanel(stage)) != nullptr);

        fake.emitFailed(fake.startedId(),
                        QStringLiteral("unsupported_language"));
        QTRY_COMPARE(captions->state(),
                     QStringLiteral("unsupported_language"));
        QVERIFY(!captions->active());
        QTRY_VERIFY(captionPanel(stage) != nullptr);
        panel = captionPanel(stage);

        auto *stateText = panel->findChild<QObject *>(
            QStringLiteral("callCaptionsStateText"));
        QVERIFY(stateText != nullptr);
        QCOMPARE(stateText->property("text").toString(),
                 QStringLiteral("The installed speech model doesn't support "
                                "this language."));

        auto *retry = panel->findChild<QObject *>(
            QStringLiteral("callCaptionsRetry"));
        auto *stop = panel->findChild<QObject *>(
            QStringLiteral("callCaptionsStop"));
        QVERIFY2(retry != nullptr, "an unsupported language offers no Retry");
        QVERIFY2(stop != nullptr, "an unsupported language offers no Stop");
        QTRY_VERIFY(retry->property("visible").toBool());

        QVERIFY(QMetaObject::invokeMethod(retry, "clicked"));
        QTRY_COMPARE(captions->state(), QStringLiteral("loading"));
        QTRY_VERIFY(fake.startCount >= 2);

        fake.emitFailed(fake.startedId(),
                        QStringLiteral("unsupported_language"));
        QTRY_COMPARE(captions->state(),
                     QStringLiteral("unsupported_language"));

        QVERIFY(QMetaObject::invokeMethod(stop, "clicked"));
        QTRY_COMPARE(captions->state(), QStringLiteral("stopped"));
        QVERIFY(!captions->active());
        QTRY_VERIFY(captionPanel(stage) == nullptr);
        auto *model = qobject_cast<CallCaptionModel *>(captions->segments());
        QVERIFY(model != nullptr);
        QCOMPARE(model->rowCount(), 0);
    }

    void captionRowsMirrorRtlTextOnceAndKeepLtrRowsLeft()
    {
        AppController app(AppController::MockBackend);
        QSignalSpy loginSpy(app.auth(), &AuthManager::loginSucceeded);
        app.auth()->login(QStringLiteral("https://mock.local"),
                          QStringLiteral("alice"), QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));
        app.groupCall()->setCallStateForTest(
            SfuCallController::State::Connected);

        CallCaptionController *captions = captionController(app);
        QVERIFY(captions != nullptr);
        FakeCaptionRecognizer fake;
        captions->setRecognizer(&fake);
        captions->setCallContext(0, 1, true);
        captions->setEnabledForCall(true);
        fake.emitRunning(fake.startedId());
        QTRY_COMPARE(captions->state(), QStringLiteral("running"));

        QQmlEngine engine;
        engine.rootContext()->setContextProperty("app", &app);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import MatrixClient
Item {
    width: 700
    height: 300
    CallCaptions { width: parent.width }
}
)"), QUrl(QStringLiteral("qrc:/captionmirror.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        auto *outer = qobject_cast<QQuickItem *>(owner.get());
        QVERIFY(outer != nullptr);
        QQuickItem *panel = outer->findChild<QQuickItem *>(
            QStringLiteral("callCaptionsPanel"));
        QVERIFY(panel != nullptr);

        const QString arabic = QStringLiteral("مرحبا");
        const QString hebrew = QStringLiteral("שלום");
        const QString ltr = QStringLiteral("hello");
        const CaptionStreamId id = fake.startedId();
        fake.emitSegment(captionSegment(id, 1, arabic, true));
        fake.emitSegment(captionSegment(id, 2, hebrew, true));
        fake.emitSegment(captionSegment(id, 3, ltr, true));
        settle(6);

        auto *rows = panel->findChild<QObject *>(
            QStringLiteral("callCaptionsRows"));
        QVERIFY(rows != nullptr);
        QTRY_COMPARE(rows->property("count").toInt(), 3);

        const auto attached = [](QObject *item, const char *name) {
            return QQmlProperty::read(item, QString::fromLatin1(name),
                                      qmlContext(item));
        };
        const int left = static_cast<int>(Qt::AlignLeft);
        const int right = static_cast<int>(Qt::AlignRight);
        for (int index = 0; index < 2; ++index) {
            auto *text = captionRowText(rows, index);
            QVERIFY(text != nullptr);
            QCOMPARE(attached(text, "LayoutMirroring.enabled").toBool(), true);
            QCOMPARE(text->property("horizontalAlignment").toInt(), left);
            QCOMPARE(text->property("effectiveHorizontalAlignment").toInt(),
                     right);
        }
        auto *ltrText = captionRowText(rows, 2);
        QVERIFY(ltrText != nullptr);
        QCOMPARE(ltrText->property("text").toString(), ltr);
        QCOMPARE(attached(ltrText, "LayoutMirroring.enabled").toBool(), false);
        QCOMPARE(ltrText->property("horizontalAlignment").toInt(), left);
        QCOMPARE(ltrText->property("effectiveHorizontalAlignment").toInt(),
                 left);
    }

    void aCaptionFailureOffersRetryAndRetryRestarts()
    {
        AppController app(AppController::MockBackend);
        QSignalSpy loginSpy(app.auth(), &AuthManager::loginSucceeded);
        app.auth()->login(QStringLiteral("https://mock.local"),
                          QStringLiteral("alice"), QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));
        app.groupCall()->setCallStateForTest(
            SfuCallController::State::Connected);

        CallCaptionController *captions = captionController(app);
        QVERIFY(captions != nullptr);
        FakeCaptionRecognizer fake;
        captions->setRecognizer(&fake);
        captions->setCallContext(0, 1, true);
        captions->setEnabledForCall(true);
        fake.emitRunning(fake.startedId());
        QTRY_COMPARE(captions->state(), QStringLiteral("running"));

        QQmlEngine engine;
        QQuickWindow window;
        std::unique_ptr<QObject> owner;
        QQuickItem *stage = buildCaptionStage(engine, app, window, owner);
        QVERIFY(stage != nullptr);
        QQuickItem *panel = nullptr;
        QTRY_VERIFY((panel = captionPanel(stage)) != nullptr);

        fake.emitSegment(captionSegment(fake.startedId(), 1,
                                        QStringLiteral("before failure"),
                                        true));
        fake.emitFailed(fake.startedId(), QStringLiteral("engine_failed"));
        QTRY_COMPARE(captions->state(), QStringLiteral("failed"));
        QVERIFY(captions->active() == false);

        auto *retry = panel->findChild<QObject *>(
            QStringLiteral("callCaptionsRetry"));
        QVERIFY2(retry != nullptr, "a failed stream offers no Retry");
        QTRY_VERIFY(retry->property("visible").toBool());
        QVERIFY(QMetaObject::invokeMethod(retry, "clicked"));
        QTRY_VERIFY(fake.startCount >= 2);
        QTRY_COMPARE(captions->state(), QStringLiteral("loading"));
    }

    void stoppingOrEndingTheCallHidesTheCaptionsAndClearsTheirText()
    {
        AppController app(AppController::MockBackend);
        QSignalSpy loginSpy(app.auth(), &AuthManager::loginSucceeded);
        app.auth()->login(QStringLiteral("https://mock.local"),
                          QStringLiteral("alice"), QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));
        app.groupCall()->setCallStateForTest(
            SfuCallController::State::Connected);

        CallCaptionController *captions = captionController(app);
        QVERIFY(captions != nullptr);
        FakeCaptionRecognizer fake;
        captions->setRecognizer(&fake);
        captions->setCallContext(0, 1, true);
        captions->setEnabledForCall(true);
        fake.emitRunning(fake.startedId());
        QTRY_COMPARE(captions->state(), QStringLiteral("running"));

        QQmlEngine engine;
        QQuickWindow window;
        std::unique_ptr<QObject> owner;
        QQuickItem *stage = buildCaptionStage(engine, app, window, owner);
        QVERIFY(stage != nullptr);
        QQuickItem *panel = nullptr;
        QTRY_VERIFY((panel = captionPanel(stage)) != nullptr);
        fake.emitSegment(captionSegment(fake.startedId(), 1,
                                        QStringLiteral("spoken"), true));
        settle(4);

        auto *stop =
            panel->findChild<QObject *>(QStringLiteral("callCaptionsStop"));
        QVERIFY2(stop != nullptr, "the caption panel has no Stop button");
        QVERIFY(QMetaObject::invokeMethod(stop, "clicked"));
        QTRY_COMPARE(captions->state(), QStringLiteral("stopped"));
        QVERIFY(!captions->active());
        auto *model = qobject_cast<CallCaptionModel *>(captions->segments());
        QVERIFY(model != nullptr);
        QTRY_COMPARE(model->rowCount(), 0);
        QTRY_VERIFY(captionPanel(stage) == nullptr);

        captions->setEnabledForCall(true);
        fake.emitRunning(fake.startedId());
        fake.emitSegment(captionSegment(fake.startedId(), 1,
                                        QStringLiteral("again"), true));
        QTRY_COMPARE(model->rowCount(), 1);
        QTRY_VERIFY(captionPanel(stage) != nullptr);

        captions->setCallContext(0, 1, false);
        QTRY_VERIFY(!captions->active());
        QTRY_COMPARE(model->rowCount(), 0);
        QTRY_VERIFY(captionPanel(stage) == nullptr);
    }

    void theCaptionPanelReservesItsOwnSpaceAtEveryWindowSize()
    {
        AppController app(AppController::MockBackend);
        QSignalSpy loginSpy(app.auth(), &AuthManager::loginSucceeded);
        app.auth()->login(QStringLiteral("https://mock.local"),
                          QStringLiteral("alice"), QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));
        app.groupCall()->setCallStateForTest(
            SfuCallController::State::Connected);

        CallCaptionController *captions = captionController(app);
        QVERIFY(captions != nullptr);
        FakeCaptionRecognizer fake;
        captions->setRecognizer(&fake);
        captions->setCallContext(0, 1, true);
        captions->setEnabledForCall(true);
        fake.emitRunning(fake.startedId());
        fake.emitSegment(captionSegment(fake.startedId(), 1,
                                        QStringLiteral("caption"), true));

        QQmlEngine engine;
        engine.rootContext()->setContextProperty("app", &app);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import MatrixClient
Item {
    width: 1280
    height: 720
    CallHeaderBar {
        id: fixtureHeader
        width: parent.width
        previewMode: true
    }
    CallStage {
        objectName: "geometryStage"
        y: fixtureHeader.height
        width: parent.width
        height: parent.height - fixtureHeader.height
    }
}
)"), QUrl(QStringLiteral("qrc:/captiongeometry.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        QQuickWindow window;
        window.resize(1280, 720);
        std::unique_ptr<QObject> owner(component.create());
        auto *outer = qobject_cast<QQuickItem *>(owner.get());
        QVERIFY(outer != nullptr);
        outer->setParentItem(window.contentItem());
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));

        const auto rectOf = [](QQuickItem *item) {
            return QRectF(item->mapToItem(nullptr, QPointF(0, 0)),
                          QSizeF(item->width(), item->height()));
        };
        for (const QSize &size : { QSize(1280, 720), QSize(480, 640) }) {
            window.resize(size);
            outer->setSize(QSizeF(size));
            settle(6);
            QTest::qWait(60);
            settle(4);

            auto *stage = outer->findChild<QQuickItem *>(
                QStringLiteral("geometryStage"));
            QVERIFY(stage != nullptr);
            auto *header = outer->findChild<QQuickItem *>(
                QStringLiteral("callHeaderBar"));
            auto *controls = stage->findChild<QQuickItem *>(
                QStringLiteral("callStageControls"));
            QQuickItem *panel = captionPanel(stage);
            QVERIFY2(header != nullptr, "the fixture has no call header bar");
            QVERIFY2(controls != nullptr, "the stage has no controls");
            QVERIFY2(panel != nullptr, "the caption panel did not appear");

            const QRectF panelRect = rectOf(panel);
            const QRectF headerRect = rectOf(header);
            const QRectF controlsRect = rectOf(controls);
            const QRectF stageRect = rectOf(stage);
            QVERIFY2(!panelRect.intersects(headerRect),
                     qPrintable(QStringLiteral(
                         "%1x%2: captions overlap the call header")
                                    .arg(size.width()).arg(size.height())));
            QVERIFY2(!panelRect.intersects(controlsRect),
                     qPrintable(QStringLiteral(
                         "%1x%2: captions overlap the call controls")
                                    .arg(size.width()).arg(size.height())));
            QVERIFY2(panelRect.top() >= stageRect.top() - 0.5,
                     "the caption panel starts above the call stage");
            QVERIFY2(panelRect.bottom() <= stageRect.bottom() + 0.5,
                     "the caption panel runs past the bottom of the stage");
        }
    }

    void theCaptionControlsAreReachableFromTheKeyboard()
    {
        AppController app(AppController::MockBackend);
        QSignalSpy loginSpy(app.auth(), &AuthManager::loginSucceeded);
        app.auth()->login(QStringLiteral("https://mock.local"),
                          QStringLiteral("alice"), QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));
        app.groupCall()->setCallStateForTest(
            SfuCallController::State::Connected);

        CallCaptionController *captions = captionController(app);
        QVERIFY(captions != nullptr);
        FakeCaptionRecognizer fake;
        captions->setRecognizer(&fake);
        captions->setCallContext(0, 1, true);
        captions->setEnabledForCall(true);
        fake.emitRunning(fake.startedId());
        fake.emitFailed(fake.startedId(), QStringLiteral("engine_failed"));
        QTRY_COMPARE(captions->state(), QStringLiteral("failed"));

        QQmlEngine engine;
        QQuickWindow window;
        std::unique_ptr<QObject> owner;
        QQuickItem *stage = buildCaptionStage(engine, app, window, owner);
        QVERIFY(stage != nullptr);
        QQuickItem *panel = nullptr;
        QTRY_VERIFY((panel = captionPanel(stage)) != nullptr);
        auto *stop = qobject_cast<QQuickItem *>(panel->findChild<QObject *>(
            QStringLiteral("callCaptionsStop")));
        auto *retry = qobject_cast<QQuickItem *>(panel->findChild<QObject *>(
            QStringLiteral("callCaptionsRetry")));
        QVERIFY2(stop != nullptr, "the caption panel has no Stop button");
        QVERIFY2(retry != nullptr, "a failed caption panel has no Retry");

        const auto accessible = [](QQuickItem *item) {
            return QQmlProperty::read(item, QStringLiteral("Accessible.name"),
                                      qmlContext(item))
                .toString();
        };
        QVERIFY(!accessible(stop).isEmpty());
        QVERIFY(!accessible(retry).isEmpty());
        QVERIFY(stop->focusPolicy() & Qt::TabFocus);
        QVERIFY(retry->focusPolicy() & Qt::TabFocus);

        stop->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(stop->hasActiveFocus());
        QTest::keyClick(&window, Qt::Key_Tab);
        QTRY_VERIFY2(retry->hasActiveFocus(),
                     "Tab from Stop does not reach Retry");
    }

    void theCallResultNoticeSurvivesRoomChangesAndDismissesOneRoom()
    {
        OutboundCallClient client;
        AppController app(AppController::MockBackend);
        QVERIFY(logInMock(app));
        app.calls()->setClient(&client);

        const QString first = QStringLiteral("!call-first:example.org");
        const QString second = QStringLiteral("!call-second:example.org");
        recordSendFailure(app, client, first);
        recordSendFailure(app, client, second);

        app.openRoom(first);
        bool called = false;
        const QVariantMap firstResult = callResultFor(app, first, &called);
        QVERIFY2(called, "AppController has no per-room call result notice");
        QVERIFY(!firstResult.value(QStringLiteral("text")).toString().isEmpty());
        app.openRoom(second);
        QVERIFY(!callResultFor(app, second, &called)
                     .value(QStringLiteral("text")).toString().isEmpty());

        bool dismissed = QMetaObject::invokeMethod(
            &app, "dismissCallResultNotice", Q_ARG(QString, first));
        QVERIFY2(dismissed, "AppController has no call result dismiss action");
        QVERIFY(callResultFor(app, first, &called)
                    .value(QStringLiteral("text")).toString().isEmpty());
        QVERIFY2(!callResultFor(app, second, &called)
                      .value(QStringLiteral("text")).toString().isEmpty(),
                 "dismissing one room's call result cleared another room's");
    }

    void aNewAttemptClearsOnlyItsRoomsCallResult()
    {
        OfferMediaBackend media;
        OutboundCallClient client;
        AppController app(AppController::MockBackend);
        QVERIFY(logInMock(app));
        app.calls()->setMediaBackend(&media);
        app.calls()->setClient(&client);
        app.settings()->setCallFormat(QStringLiteral("legacy"));

        const QString dm = QStringLiteral("!dm-bob:mock.local");
        const QString other = QStringLiteral("!call-other:example.org");
        recordSendFailure(app, client, other);
        QVERIFY(app.startCall(dm, false));
        client.finishLastSend(false, QStringLiteral("forbidden"));

        bool called = false;
        QVERIFY2(!callResultFor(app, dm, &called)
                      .value(QStringLiteral("text")).toString().isEmpty(),
                 "a failed outbound call produced no in-room result");
        QCOMPARE(callResultFor(app, dm, &called)
                     .value(QStringLiteral("category")).toString(),
                 QStringLiteral("forbidden"));

        QVERIFY(app.startCall(dm, false));
        QVERIFY2(callResultFor(app, dm, &called)
                     .value(QStringLiteral("text")).toString().isEmpty(),
                 "a new attempt left the old result in the room");
        QVERIFY2(!callResultFor(app, other, &called)
                      .value(QStringLiteral("text")).toString().isEmpty(),
                 "a new attempt in one room cleared another room's result");
        client.finishLastSend(false, QStringLiteral("network"));

        // A refused overlapping request must send nothing and leave the
        // target room's existing video result untouched.
        QVERIFY(app.startCall(dm, true));
        client.finishLastSend(false, QStringLiteral("network"));
        QCOMPARE(callResultFor(app, dm, &called)
                     .value(QStringLiteral("video")).toBool(),
                 true);
        QVERIFY(app.calls()->placeCallWithOffer(dm, QStringLiteral("v=0 sdp")));
        const int invitesBeforeOverlap = client.invites;
        QVERIFY(!app.startCall(dm, true));
        QCOMPARE(client.invites, invitesBeforeOverlap);
        const QVariantMap preserved = callResultFor(app, dm, &called);
        QVERIFY2(!preserved.value(QStringLiteral("text")).toString().isEmpty(),
                 "a refused overlapping request cleared that room's result");
        QCOMPARE(preserved.value(QStringLiteral("video")).toBool(), true);
        app.calls()->hangup();
        app.settings()->setCallFormat(QStringLiteral("auto"));
    }

    void anAccountRetirementClearsCallResults()
    {
        OutboundCallClient client;
        AppController app(AppController::MockBackend);
        QVERIFY(logInMock(app));
        app.calls()->setClient(&client);
        const QString room = QStringLiteral("!call-account:example.org");
        recordSendFailure(app, client, room);

        bool called = false;
        QVERIFY(!callResultFor(app, room, &called)
                     .value(QStringLiteral("text")).toString().isEmpty());

        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock != nullptr);
        Q_EMIT mock->loggedOut();
        QVERIFY2(callResultFor(app, room, &called)
                     .value(QStringLiteral("text")).toString().isEmpty(),
                 "an account retirement left another account's call result");
    }

    void theCallResultMapIsBoundedToSixtyFourRooms()
    {
        OutboundCallClient client;
        AppController app(AppController::MockBackend);
        QVERIFY(logInMock(app));
        app.calls()->setClient(&client);

        QStringList rooms;
        for (int i = 0; i < 65; ++i) {
            const QString room =
                QStringLiteral("!call-%1:example.org").arg(i);
            rooms.append(room);
            recordSendFailure(app, client, room);
        }
        bool called = false;
        int kept = 0;
        for (const QString &room : std::as_const(rooms)) {
            if (!callResultFor(app, room, &called)
                     .value(QStringLiteral("text")).toString().isEmpty()) {
                ++kept;
            }
        }
        QCOMPARE(kept, 64);
        QVERIFY2(callResultFor(app, rooms.first(), &called)
                     .value(QStringLiteral("text")).toString().isEmpty(),
                 "the oldest room was not evicted at the cap");
        QVERIFY(!callResultFor(app, rooms.last(), &called)
                     .value(QStringLiteral("text")).toString().isEmpty());
    }

    void redialObeysCurrentCallReadiness()
    {
        OfferMediaBackend media;
        OutboundCallClient client;
        AppController app(AppController::MockBackend);
        QVERIFY(logInMock(app));
        app.calls()->setMediaBackend(&media);
        app.calls()->setClient(&client);
        app.settings()->setCallFormat(QStringLiteral("legacy"));

        const QString dm = QStringLiteral("!dm-bob:mock.local");
        app.openRoom(dm);
        settle();
        QVERIFY(app.startCall(dm, false));
        client.finishLastSend(false, QStringLiteral("network"));
        QCOMPARE(client.invites, 1);

        app.calls()->setMediaBackend(nullptr);
        bool allowed = true;
        QVERIFY2(invokeBool(app, "canRedialCall", dm, &allowed),
                 "AppController has no call redial readiness check");
        QVERIFY2(!allowed, "redial was offered with no call media backend");
        bool redialed = true;
        QVERIFY2(invokeBool(app, "redialCall", dm, &redialed),
                 "AppController has no call redial action");
        QVERIFY2(!redialed, "redial ran while calling was unavailable");
        QCOMPARE(client.invites, 1);

        app.calls()->setMediaBackend(&media);
        QVERIFY(invokeBool(app, "canRedialCall", dm, &allowed));
        QVERIFY(allowed);

        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock != nullptr);
        mock->setProperty("simulatedNetworkRoute", true);
        QVERIFY(invokeBool(app, "canRedialCall", dm, &allowed));
        QVERIFY2(!allowed, "redial was offered while the account uses a route");
        QVERIFY(invokeBool(app, "redialCall", dm, &redialed));
        QVERIFY2(!redialed, "redial ran while the account uses a route");
        QCOMPARE(client.invites, 1);
        mock->setProperty("simulatedNetworkRoute", false);

        QVERIFY(invokeBool(app, "canRedialCall", dm, &allowed));
        QVERIFY(allowed);
        QVERIFY(invokeBool(app, "redialCall", dm, &redialed));
        QVERIFY(redialed);
        QCOMPARE(client.invites, 2);
        app.calls()->hangup();

        // A forbidden send produces its notice but never invites a retry
        // until the room's permission facts are revalidated.
        QSignalSpy reported(&app, &AppController::errorReported);
        QVERIFY(app.startCall(dm, false));
        client.finishLastSend(false, QStringLiteral("forbidden"));
        QCOMPARE(client.invites, 3);
        QCOMPARE(reported.count(), 0);
        bool called = false;
        QCOMPARE(callResultFor(app, dm, &called)
                     .value(QStringLiteral("category")).toString(),
                 QStringLiteral("forbidden"));
        QVERIFY(called);
        QVERIFY(invokeBool(app, "canRedialCall", dm, &allowed));
        QVERIFY2(!allowed, "redial was offered after a forbidden send");
        QVERIFY(invokeBool(app, "redialCall", dm, &redialed));
        QVERIFY2(!redialed, "redial ran after a forbidden send");
        QCOMPARE(client.invites, 3);

        // Chat may be allowed while the legacy invite is denied.
        mock->setOwnPermissionsForTest(
            dm, {{QStringLiteral("canSendMessages"), true},
                 {QStringLiteral("canSendCallInvite"), false}});
        settle();
        QVERIFY(invokeBool(app, "canRedialCall", dm, &allowed));
        QVERIFY2(!allowed,
                 "redial followed the chat permission, not the call invite");
        QVERIFY(invokeBool(app, "redialCall", dm, &redialed));
        QVERIFY2(!redialed, "redial ran while the call invite was denied");
        QCOMPARE(client.invites, 3);

        // The legacy invite may be allowed while chat is denied.
        mock->setOwnPermissionsForTest(
            dm, {{QStringLiteral("canSendMessages"), false},
                 {QStringLiteral("canSendCallInvite"), true}});
        settle();
        QVERIFY(invokeBool(app, "canRedialCall", dm, &allowed));
        QVERIFY2(allowed, "redial did not follow the call-invite permission");
        QVERIFY(invokeBool(app, "redialCall", dm, &redialed));
        QVERIFY(redialed);
        QCOMPARE(client.invites, 4);
        app.calls()->hangup();

        // A forbidden send re-arms the wait: Redial stays hidden until the
        // current call permission answer arrives.
        QVERIFY(app.startCall(dm, false));
        client.finishLastSend(false, QStringLiteral("forbidden"));
        QCOMPARE(client.invites, 5);
        QVERIFY(invokeBool(app, "canRedialCall", dm, &allowed));
        QVERIFY2(!allowed,
                 "redial was offered while the current call permission was "
                 "outstanding");
        mock->setOwnPermissionsForTest(
            dm, {{QStringLiteral("canSendCallInvite"), true}});
        settle();
        QVERIFY(invokeBool(app, "canRedialCall", dm, &allowed));
        QVERIFY2(allowed,
                 "a current call permission did not authorize redial");
        QCOMPARE(client.invites, 5);
        app.settings()->setCallFormat(QStringLiteral("auto"));
    }

    void anAnsweredInboundMediaFailureKeepsTheVisibleNotice()
    {
        OfferMediaBackend media;
        OutboundCallClient client;
        AppController app(AppController::MockBackend);
        QVERIFY(logInMock(app));
        app.calls()->setMediaBackend(&media);
        app.calls()->setClient(&client);

        CallSignal invite;
        invite.kind = CallSignal::Kind::Invite;
        invite.roomId = QStringLiteral("!dm-bob:mock.local");
        invite.eventId = QStringLiteral("$incoming-media");
        invite.sender = QStringLiteral("@bob:mock.local");
        invite.callId = QStringLiteral("incoming-media");
        invite.partyId = QStringLiteral("peer-party");
        invite.lifetimeMs = 60000;
        invite.originServerTs = QDateTime::currentMSecsSinceEpoch();
        MemberInfo self;
        self.userId = QStringLiteral("@alice:mock.local");
        app.calls()->setOwnUserId(self.userId);
        client.setRoomMemberForTest(invite.roomId, self);
        client.emitCallSignalForTest(invite);
        QTRY_COMPARE(app.calls()->state(), CallController::State::Ringing);
        QVERIFY(app.calls()->answer(false));
        QTRY_COMPARE(app.calls()->state(), CallController::State::Connecting);
        media.markConnected(client.lastCallId);
        QCOMPARE(app.calls()->state(), CallController::State::Active);

        QSignalSpy reported(&app, &AppController::errorReported);
        media.fail(client.lastCallId, QStringLiteral("media_connection"));
        QCOMPARE(app.calls()->state(), CallController::State::Ended);
        QCOMPARE(app.calls()->endReason(),
                 CallController::EndReason::MediaFailed);
        QCOMPARE(reported.count(), 1);
        QCOMPARE(reported.constLast().at(0).toString(),
                 CallController::mediaFailureNotice(
                     QStringLiteral("media_connection"), true));
    }

    void anOutboundMediaFailureUsesOneInRoomNotice()
    {
        OfferMediaBackend media;
        OutboundCallClient client;
        AppController app(AppController::MockBackend);
        QVERIFY(logInMock(app));
        app.calls()->setMediaBackend(&media);
        app.calls()->setClient(&client);
        app.settings()->setCallFormat(QStringLiteral("legacy"));

        const QString dm = QStringLiteral("!dm-bob:mock.local");
        QVERIFY(app.startCall(dm, false));
        QSignalSpy reported(&app, &AppController::errorReported);
        media.fail(client.lastCallId, QStringLiteral("media_connection"));
        QCOMPARE(app.calls()->endReason(),
                 CallController::EndReason::MediaFailed);
        QCOMPARE(reported.count(), 0);
        bool called = false;
        const QVariantMap result = callResultFor(app, dm, &called);
        QVERIFY2(called, "AppController has no per-room call result notice");
        QCOMPARE(result.value(QStringLiteral("text")).toString(),
                 CallController::mediaFailureNotice(
                     QStringLiteral("media_connection"), false));
        QCOMPARE(result.value(QStringLiteral("reason")).toInt(),
                 int(CallController::EndReason::MediaFailed));
        app.settings()->setCallFormat(QStringLiteral("auto"));
    }

    void anAttemptsVideoIntentStaysOnItsOwnRoomsResult()
    {
        OfferMediaBackend media;
        OutboundCallClient client;
        AppController app(AppController::MockBackend);
        QVERIFY(logInMock(app));
        app.calls()->setMediaBackend(&media);
        app.calls()->setClient(&client);
        app.settings()->setCallFormat(QStringLiteral("legacy"));

        const QString dm = QStringLiteral("!dm-bob:mock.local");
        const QString other = QStringLiteral("!call-other:example.org");
        recordSendFailure(app, client, other);
        QVERIFY(app.startCall(dm, true));

        // The outstanding video attempt must survive a refused overlapping
        // request, which must also send nothing.
        const int invitesBeforeOverlap = client.invites;
        QVERIFY(!app.startCall(dm, false));
        QCOMPARE(client.invites, invitesBeforeOverlap);
        bool called = false;
        QVERIFY2(!callResultFor(app, other, &called)
                      .value(QStringLiteral("text")).toString().isEmpty(),
                 "the refused request clobbered another room's result");

        client.finishLastSend(false, QStringLiteral("network"));
        const QVariantMap first = callResultFor(app, dm, &called);
        QVERIFY2(called, "AppController has no per-room call result notice");
        QCOMPARE(first.value(QStringLiteral("video")).toBool(), true);

        const QVariantMap second = callResultFor(app, other, &called);
        QVERIFY(called);
        QCOMPARE(second.value(QStringLiteral("video")).toBool(), false);
        QCOMPARE(callResultFor(app, dm, &called)
                     .value(QStringLiteral("video")).toBool(),
                 true);
        QVERIFY(callResultFor(app, QStringLiteral("!call-unused:example.org"),
                              &called)
                    .isEmpty());
        QVERIFY(called);
        app.settings()->setCallFormat(QStringLiteral("auto"));
    }

    void anImmediateMediaFailureKeepsTheNewAttemptsResult()
    {
        ImmediateFailureMediaBackend media;
        OutboundCallClient client;
        AppController app(AppController::MockBackend);
        QVERIFY(logInMock(app));
        app.calls()->setMediaBackend(&media);
        app.calls()->setClient(&client);
        app.settings()->setCallFormat(QStringLiteral("legacy"));

        const QString dm = QStringLiteral("!dm-bob:mock.local");
        QSignalSpy reported(&app, &AppController::errorReported);
        QVERIFY(app.startCall(dm, true));
        QCOMPARE(app.calls()->endReason(),
                 CallController::EndReason::MediaFailed);
        QCOMPARE(reported.count(), 0);
        bool called = false;
        const QVariantMap result = callResultFor(app, dm, &called);
        QVERIFY2(called, "AppController has no per-room call result notice");
        QCOMPARE(result.value(QStringLiteral("reason")).toInt(),
                 int(CallController::EndReason::MediaFailed));
        QCOMPARE(result.value(QStringLiteral("video")).toBool(), true);
        QVERIFY(!result.value(QStringLiteral("text")).toString().isEmpty());
        app.settings()->setCallFormat(QStringLiteral("auto"));
    }

    void theHostedCallResultNoticeFollowsTheRoomAndRedial()
    {
        OfferMediaBackend media;
        StubMediaBackend audioOnly;
        OutboundCallClient client;
        AppController app(AppController::MockBackend);
        QVERIFY(logInMock(app));
        app.calls()->setMediaBackend(&media);
        app.calls()->setClient(&client);
        app.settings()->setCallFormat(QStringLiteral("legacy"));

        const QString dm = QStringLiteral("!dm-bob:mock.local");
        const QString otherRoom = QStringLiteral("!call-elsewhere:mock.local");
        app.openRoom(dm);

        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("app"), &app);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import MatrixClient
Item {
    width: 900
    height: 620
    property alias pane: paneItem
    TimelinePane { id: paneItem; anchors.fill: parent }
}
)"), QUrl(QStringLiteral("qrc:/callresultnoticehosttest.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        QVERIFY(owner != nullptr);
        auto *outer = qobject_cast<QQuickItem *>(owner.get());
        QVERIFY(outer != nullptr);
        QQuickWindow window;
        window.resize(900, 620);
        outer->setParentItem(window.contentItem());
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        settle(6);

        auto *pane = owner->property("pane").value<QObject *>();
        QVERIFY(pane != nullptr);
        const auto notice = [pane] {
            return pane->findChild<QQuickItem *>(
                QStringLiteral("timelineCallResultNotice"));
        };
        QVERIFY(notice() != nullptr);
        QVERIFY2(!notice()->isVisible(),
                 "a result notice is visible before any call failed");

        QVERIFY(app.startCall(dm, false));
        media.fail(client.lastCallId, QStringLiteral("media_connection"));
        QTRY_VERIFY_WITH_TIMEOUT(notice()->isVisible(), 3000);

        app.openRoom(otherRoom);
        QTRY_VERIFY_WITH_TIMEOUT(!notice()->isVisible(), 3000);
        app.openRoom(dm);
        QTRY_VERIFY_WITH_TIMEOUT(notice()->isVisible(), 3000);

        auto *dismiss = pane->findChild<QQuickItem *>(
            QStringLiteral("callResultNoticeDismiss"));
        QVERIFY(dismiss != nullptr);
        clickCentre(&window, dismiss);
        settle(4);
        QVERIFY2(!notice()->isVisible(),
                 "Dismiss left the current room's result in place");
        bool called = false;
        QVERIFY(callResultFor(app, dm, &called).isEmpty());
        QVERIFY(called);

        QVERIFY(app.startCall(dm, false));
        media.fail(client.lastCallId, QStringLiteral("media_connection"));
        QTRY_VERIFY_WITH_TIMEOUT(notice()->isVisible(), 3000);
        auto *redial = pane->findChild<QQuickItem *>(
            QStringLiteral("callResultNoticeRedial"));
        QVERIFY(redial != nullptr);
        QTRY_VERIFY_WITH_TIMEOUT(redial->isVisible(), 3000);
        const int before = client.invites;
        clickCentre(&window, redial);
        settle(4);
        QCOMPARE(client.invites, before + 1);
        QVERIFY(!notice()->isVisible());
        app.calls()->hangup();
        settle(2);

        QVERIFY(app.startCall(dm, true));
        client.finishLastSend(false, QStringLiteral("network"));
        QTRY_VERIFY_WITH_TIMEOUT(notice()->isVisible(), 3000);
        QTRY_VERIFY_WITH_TIMEOUT(redial->isVisible(), 3000);

        app.calls()->setMediaBackend(&audioOnly);
        QTRY_VERIFY_WITH_TIMEOUT(!redial->isVisible(), 3000);
        const int videoBefore = client.invites;
        bool redialed = true;
        QVERIFY(invokeBool(app, "redialCall", dm, &redialed));
        QVERIFY2(!redialed,
                 "redial started a saved video mode without a video backend");
        QCOMPARE(client.invites, videoBefore);

        app.calls()->setMediaBackend(&media);
        QTRY_VERIFY_WITH_TIMEOUT(redial->isVisible(), 3000);

        // A refused send hides Redial until the room's permission is
        // revalidated; the control must re-evaluate on that change.
        QVERIFY(app.startCall(dm, false));
        client.finishLastSend(false, QStringLiteral("forbidden"));
        QTRY_VERIFY_WITH_TIMEOUT(notice()->isVisible(), 3000);
        QTRY_VERIFY_WITH_TIMEOUT(!redial->isVisible(), 3000);
        auto *mock = app.findChild<MockMatrixClient *>();
        QVERIFY(mock != nullptr);
        mock->setOwnPermissionsForTest(
            dm, {{QStringLiteral("canSendMessages"), true},
                 {QStringLiteral("canSendCallInvite"), false}});
        QTRY_VERIFY_WITH_TIMEOUT(!redial->isVisible(), 3000);
        mock->setOwnPermissionsForTest(
            dm, {{QStringLiteral("canSendMessages"), false},
                 {QStringLiteral("canSendCallInvite"), true}});
        QTRY_VERIFY_WITH_TIMEOUT(redial->isVisible(), 3000);
        app.settings()->setCallFormat(QStringLiteral("auto"));
    }

    void theTimelineRendersTheCallResultNotice()
    {
        const QString pane = normalized(
            read(QStringLiteral(QML_DIR "/TimelinePane.qml")));
        QVERIFY2(!pane.isEmpty(), "TimelinePane.qml is gone");
        QVERIFY2(pane.contains(
                     QStringLiteral("objectName: \"timelineCallResultNotice\"")),
                 "TimelinePane has no in-room call result notice");
        QVERIFY2(pane.contains(
                     QStringLiteral("app.callResultNotice(pane.roomId)")),
                 "the notice does not read the room's call result");
        QVERIFY2(pane.contains(QStringLiteral("app.callResultRevision")),
                 "the notice cannot re-evaluate when a result changes");
        QVERIFY2(pane.contains(QStringLiteral(
                     "var permissions = pane.openRoomPermissions")),
                 "the Redial control does not follow its pane's send permission");
        QVERIFY2(pane.contains(QStringLiteral("callSendKnown"))
                     && pane.contains(QStringLiteral("canSendCallInvite")),
                 "the Redial control cannot re-evaluate on a permission change");
        QVERIFY2(pane.contains(QStringLiteral(
                     "app.dismissCallResultNotice(pane.roomId)")),
                 "the notice has no Dismiss action");
        QVERIFY2(pane.contains(
                     QStringLiteral("app.redialCall(pane.roomId)")),
                 "the notice has no Redial action");
        QVERIFY2(pane.contains(QStringLiteral(
                     "objectName: \"callResultNoticeDismiss\"")),
                 "the Dismiss control has no object name");
        QVERIFY2(pane.contains(QStringLiteral(
                     "objectName: \"callResultNoticeRedial\"")),
                 "the Redial control has no object name");
    }

private:
    QTemporaryDir m_configHome;

};

QTEST_MAIN(CallUiContractTest)
#include "CallUiContractTest.moc"
