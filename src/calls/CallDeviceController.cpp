#include "calls/CallDeviceController.h"

#include <QCoreApplication>
#include <QFileInfo>
#include <QAudioDevice>
#include <QCameraDevice>
#include <QLoggingCategory>
#include <QMediaDevices>
#include <QVariantMap>

#include <chrono>
#include <functional>
#include <thread>

#include "app/SandboxEnvironment.h"
#include "app/SettingsManager.h"
#include "calls/CaptureDeviceSelection.h"
#include "calls/PulseServerProbe.h"

#if defined(LIGHTNING_HAVE_LIBPULSE)
#include <pulse/pulseaudio.h>
#endif

Q_LOGGING_CATEGORY(lcCallDevices, "lightning.calls.devices")

namespace {
enum DeviceKind { Microphone, Speaker, Camera };

#if defined(LIGHTNING_HAVE_LIBPULSE)
struct PulseDeviceNames {
    QStringList sinks;
    QStringList sources;
};

struct PulseNameSink {
    QStringList names;
    bool done = false;
};

void collectPulseSourceName(pa_context *, const pa_source_info *info, int eol,
                            void *userdata)
{
    auto *sink = static_cast<PulseNameSink *>(userdata);
    if (eol) {
        sink->done = true;
        return;
    }
    if (info && info->name)
        sink->names.append(QString::fromUtf8(info->name));
}

void collectPulseSinkName(pa_context *, const pa_sink_info *info, int eol,
                          void *userdata)
{
    auto *sink = static_cast<PulseNameSink *>(userdata);
    if (eol) {
        sink->done = true;
        return;
    }
    if (info && info->name)
        sink->names.append(QString::fromUtf8(info->name));
}

bool pumpPulseUntil(pa_mainloop *mainloop, pa_context *context,
                    const std::function<bool()> &done, int budgetMs)
{
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(budgetMs);
    while (!done() && std::chrono::steady_clock::now() < deadline) {
        const pa_context_state state = pa_context_get_state(context);
        if (state == PA_CONTEXT_FAILED || state == PA_CONTEXT_TERMINATED)
            return false;
        int retval = 0;
        pa_mainloop_iterate(mainloop, 0, &retval);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return done();
}

bool probePulseAudioNames(PulseDeviceNames *out)
{
    if (!lightning::calls::qtPulseThreadRunning()
        || !lightning::calls::pulseServerReachable())
        return false;
    pa_mainloop *mainloop = pa_mainloop_new();
    if (!mainloop)
        return false;
    pa_context *context =
        pa_context_new(pa_mainloop_get_api(mainloop), "Lightning audio devices");
    if (!context) {
        pa_mainloop_free(mainloop);
        return false;
    }
    const auto cleanup = [&] {
        pa_context_disconnect(context);
        pa_context_unref(context);
        pa_mainloop_free(mainloop);
    };
    if (pa_context_connect(context, nullptr, PA_CONTEXT_NOFLAGS, nullptr) < 0) {
        cleanup();
        return false;
    }
    if (!pumpPulseUntil(mainloop, context,
                        [context] {
                            return pa_context_get_state(context)
                                == PA_CONTEXT_READY;
                        },
                        800)) {
        cleanup();
        return false;
    }
    PulseNameSink sinks;
    pa_operation *operation = pa_context_get_sink_info_list(
        context, collectPulseSinkName, &sinks);
    if (!operation) {
        cleanup();
        return false;
    }
    const bool sinksDone =
        pumpPulseUntil(mainloop, context, [&sinks] { return sinks.done; }, 800);
    pa_operation_unref(operation);
    if (!sinksDone) {
        cleanup();
        return false;
    }
    PulseNameSink sources;
    operation = pa_context_get_source_info_list(context, collectPulseSourceName,
                                                &sources);
    if (!operation) {
        cleanup();
        return false;
    }
    const bool sourcesDone = pumpPulseUntil(
        mainloop, context, [&sources] { return sources.done; }, 800);
    pa_operation_unref(operation);
    cleanup();
    if (!sourcesDone)
        return false;
    out->sinks = sinks.names;
    out->sources = sources.names;
    return true;
}
#endif

} // namespace

CallDeviceController::CallDeviceController(QObject *parent) : QObject(parent)
{
    // Empty on purpose: touching QMediaDevices initialises the Qt Multimedia
    // backend, which is slow and noisy on PipeWire. Nothing is enumerated
    // until a device menu opens or a call starts.
}

void CallDeviceController::ensureBackend() const
{
    if (m_devices)
        return;
    auto *self = const_cast<CallDeviceController *>(this);
    self->m_devices = new QMediaDevices(self);
    connect(m_devices, &QMediaDevices::audioInputsChanged, self,
            &CallDeviceController::onDeviceListChanged);
    connect(m_devices, &QMediaDevices::audioOutputsChanged, self,
            &CallDeviceController::onDeviceListChanged);
    connect(m_devices, &QMediaDevices::audioOutputsChanged, self,
            &CallDeviceController::audioOutputsChanged);
    connect(m_devices, &QMediaDevices::videoInputsChanged, self,
            &CallDeviceController::onDeviceListChanged);
    self->m_lastActiveMic = activeMicrophoneId();
    self->m_lastActiveSpeaker = activeSpeakerId();
    self->m_lastActiveCamera = activeCameraId();
    self->m_lastCameraMissing = preferredCameraMissing();
    self->m_lastSpeakerMissing = preferredSpeakerMissing();
}

void CallDeviceController::setSettings(SettingsManager *settings)
{
    if (m_settings == settings)
        return;
    if (m_settings)
        disconnect(m_settings, nullptr, this, nullptr);
    m_pinnedMicrophoneId.clear();
    m_settings = settings;
    if (m_settings) {
        connect(m_settings, &SettingsManager::callDevicePreferenceChanged,
                this, &CallDeviceController::onDeviceListChanged);
    }
    Q_EMIT devicesChanged();
    Q_EMIT selectionChanged();
}

QString CallDeviceController::resolveActive(const QString &preferred,
                                            int kind) const
{
    if (preferred.isEmpty())
        return QString();
    const auto present = [&](const QString &id) {
        switch (kind) {
        case Microphone:
            for (const AudioDeviceRow &row : microphoneRows()) {
                if (row.id == id)
                    return rowPresent(row, false);
            }
            return false;
        case Speaker:
            for (const AudioDeviceRow &row : speakerRows()) {
                if (row.id == id)
                    return rowPresent(row, true);
            }
            return false;
        default:
            for (const QCameraDevice &d : QMediaDevices::videoInputs()) {
                if (QString::fromUtf8(d.id()) == id)
                    return true;
            }
            return false;
        }
    };
    return present(preferred) ? preferred : QString();
}

QString CallDeviceController::activeMicrophoneId() const
{
    return resolveActive(
        m_settings ? m_settings->preferredMicrophoneId() : QString(),
        Microphone);
}

QString CallDeviceController::activeSpeakerId() const
{
    return resolveActive(
        m_settings ? m_settings->preferredSpeakerId() : QString(), Speaker);
}

QString CallDeviceController::activeCameraId() const
{
    return cameraSelection().id;
}

bool CallDeviceController::microphonePinned() const
{
    return m_settings && !m_pinnedMicrophoneId.isEmpty()
        && m_pinnedMicrophoneId == m_settings->preferredMicrophoneId();
}

void CallDeviceController::setMicrophonePinned(bool pinned)
{
    const QString id = pinned && m_settings ? m_settings->preferredMicrophoneId() : QString();
    if (m_pinnedMicrophoneId == id)
        return;
    m_pinnedMicrophoneId = id;
    m_microphoneFellBackFrom.clear();
    Q_EMIT selectionChanged();
    Q_EMIT activeDevicesChanged();
}

bool CallDeviceController::preferredMicrophoneMissing() const
{
    if (!m_settings)
        return false;
    const QString preferred = m_settings->preferredMicrophoneId();
    return !preferred.isEmpty() && activeMicrophoneId().isEmpty();
}

bool CallDeviceController::preferredMicrophoneUnusable() const
{
    return m_settings && !m_microphoneFellBackFrom.isEmpty()
        && m_microphoneFellBackFrom == m_settings->preferredMicrophoneId();
}

void CallDeviceController::noteMicrophoneBinding(const QString &chosenId,
                                                 bool fellBack)
{
    QMetaObject::invokeMethod(this, [this, chosenId, fellBack] {
        if (chosenId.isEmpty())
            return;
        QString next = m_microphoneFellBackFrom;
        if (fellBack)
            next = chosenId;
        else if (next == chosenId)
            next.clear();
        if (next == m_microphoneFellBackFrom)
            return;
        m_microphoneFellBackFrom = next;
        Q_EMIT selectionChanged();
    });
}

bool CallDeviceController::preferredCameraMissing() const
{
    return !camerasChosenByDesktop() && cameraSelection().preferredMissing;
}

bool CallDeviceController::preferredSpeakerMissing() const
{
    if (!m_settings)
        return false;
    const QString preferred = m_settings->preferredSpeakerId();
    return !preferred.isEmpty() && activeSpeakerId().isEmpty();
}

void CallDeviceController::refreshDevices()
{
    // A new QMediaDevices re-enumerates; baselines are restored after it so
    // a change found this way is announced against the last-announced state.
    const bool hadBackend = m_devices != nullptr;
    const QString micBefore = m_lastActiveMic;
    const QString speakerBefore = m_lastActiveSpeaker;
    const QString cameraBefore = m_lastActiveCamera;
    const bool cameraMissingBefore = m_lastCameraMissing;
    const bool speakerMissingBefore = m_lastSpeakerMissing;
    delete m_devices;
    m_devices = nullptr;
    ensureBackend();
    if (hadBackend) {
        m_lastActiveMic = micBefore;
        m_lastActiveSpeaker = speakerBefore;
        m_lastActiveCamera = cameraBefore;
        m_lastCameraMissing = cameraMissingBefore;
        m_lastSpeakerMissing = speakerMissingBefore;
    }
    onDeviceListChanged();
    if (activeSpeakerId() != speakerBefore
        || preferredSpeakerMissing() != speakerMissingBefore)
        Q_EMIT audioOutputsChanged();
}

bool CallDeviceController::hasMicrophone() const
{
    ensureBackend();
    for (const AudioDeviceRow &row : microphoneRows()) {
        if (rowPresent(row, false))
            return true;
    }
    return false;
}

bool CallDeviceController::hasSpeaker() const
{
    ensureBackend();
    for (const AudioDeviceRow &row : speakerRows()) {
        if (rowPresent(row, true))
            return true;
    }
    return false;
}

bool CallDeviceController::camerasChosenByDesktop() const
{
#if defined(Q_OS_LINUX)
    return sandboxenv::isFlatpak();
#else
    return false;
#endif
}

bool CallDeviceController::hasCamera() const
{
    ensureBackend();
    return !QMediaDevices::videoInputs().isEmpty();
}

QVariantList CallDeviceController::microphones() const
{
    ensureBackend();
    QVariantList out;
    const QString active = activeMicrophoneId();
    const QString preferred =
        m_settings ? m_settings->preferredMicrophoneId() : QString();
    for (const AudioDeviceRow &device : microphoneRows()) {
        if (!rowPresent(device, false))
            continue;
        const QString id = device.id;
        QVariantMap row;
        row.insert(QStringLiteral("id"), id);
        row.insert(QStringLiteral("description"), device.description);
        row.insert(QStringLiteral("isDefault"), device.isDefault);
        row.insert(QStringLiteral("active"),
                   active.isEmpty() ? device.isDefault : id == active);
        row.insert(QStringLiteral("chosen"), id == preferred);
        out.append(row);
    }
    return out;
}

QVariantList CallDeviceController::speakers() const
{
    ensureBackend();
    QVariantList out;
    const QString active = activeSpeakerId();
    const QString preferred =
        m_settings ? m_settings->preferredSpeakerId() : QString();
    for (const AudioDeviceRow &device : speakerRows()) {
        if (!rowPresent(device, true))
            continue;
        const QString id = device.id;
        QVariantMap row;
        row.insert(QStringLiteral("id"), id);
        row.insert(QStringLiteral("description"), device.description);
        row.insert(QStringLiteral("isDefault"), device.isDefault);
        row.insert(QStringLiteral("active"),
                   active.isEmpty() ? device.isDefault : id == active);
        row.insert(QStringLiteral("chosen"), id == preferred);
        out.append(row);
    }
    return out;
}

QVariantList CallDeviceController::cameras() const
{
    ensureBackend();
    QVariantList out;
    const Selection selection = cameraSelection();
    const QString active = selection.id;
    const bool missing = selection.preferredMissing;
    const QString preferred =
        m_settings ? m_settings->preferredCameraId() : QString();
    for (const QCameraDevice &device : QMediaDevices::videoInputs()) {
        const QString id = QString::fromUtf8(device.id());
        QVariantMap row;
        row.insert(QStringLiteral("id"), id);
        row.insert(QStringLiteral("description"), device.description());
        row.insert(QStringLiteral("isDefault"), device.isDefault());
        row.insert(QStringLiteral("active"),
                   active.isEmpty() ? device.isDefault() : id == active);
        row.insert(QStringLiteral("chosen"), id == preferred && !missing);
        out.append(row);
    }
    return out;
}

void CallDeviceController::selectMicrophone(const QString &id)
{
    if (!m_settings)
        return;
    if (id == m_settings->preferredMicrophoneId()) {
        Q_EMIT activeDevicesChanged();
        return;
    }
    m_settings->setPreferredMicrophoneId(id);
}

void CallDeviceController::selectSpeaker(const QString &id)
{
    if (m_settings)
        m_settings->setPreferredSpeakerId(id);
}

void CallDeviceController::selectCamera(const QString &id)
{
    if (!m_settings)
        return;
    ensureBackend();
    QString description;
    for (const QCameraDevice &device : QMediaDevices::videoInputs()) {
        if (QString::fromUtf8(device.id()) == id) {
            description = device.description();
            break;
        }
    }
    const bool sameId = m_settings->preferredCameraId() == id;
    if (m_cameraSwitch.phase() == lightning::calls::CameraSwitchState::Phase::Failed
        && id != m_cameraSwitch.requestedId())
        cancelCameraSwitchFailure();
    m_settings->setPreferredCameraDescription(id.isEmpty() ? QString()
                                                           : description);
    m_settings->setPreferredCameraId(id);
    if (sameId)
        onDeviceListChanged();
}

void CallDeviceController::cancelCameraSwitchFailure()
{
    const auto before = m_cameraSwitch;
    m_cameraSwitch.reset(m_cameraSwitch.callGeneration());
    if (cameraSwitchStateChanged(before))
        Q_EMIT cameraSwitchChanged();
}

QString CallDeviceController::cameraSwitchPhase() const
{
    using Phase = lightning::calls::CameraSwitchState::Phase;
    switch (m_cameraSwitch.phase()) {
    case Phase::Switching:
        return QStringLiteral("switching");
    case Phase::Active:
        return QStringLiteral("active");
    case Phase::Failed:
        return QStringLiteral("failed");
    case Phase::Idle:
        break;
    }
    return QStringLiteral("idle");
}

QString CallDeviceController::appliedCameraId() const
{
    return m_cameraSwitch.appliedId();
}

QString CallDeviceController::requestedCameraId() const
{
    return m_cameraSwitch.requestedId();
}

QString CallDeviceController::cameraSwitchFailure() const
{
    return m_cameraSwitch.failure();
}

void CallDeviceController::retryCameraSwitch()
{
    using Phase = lightning::calls::CameraSwitchState::Phase;
    if (m_cameraSwitch.phase() != Phase::Failed)
        return;
    if (m_settings && m_settings->preferredCameraId()
            != m_cameraSwitch.requestedId()) {
        cancelCameraSwitchFailure();
        return;
    }
    Q_EMIT cameraSwitchRetryRequested(m_cameraSwitch.requestedId());
}

QString CallDeviceController::cameraSwitchFailureText() const
{
    using Phase = lightning::calls::CameraSwitchState::Phase;
    if (m_cameraSwitch.phase() != Phase::Failed)
        return QString();
    const QString failure = m_cameraSwitch.failure();
    const bool desktopChooses = camerasChosenByDesktop();
    if (failure == QLatin1String("denied")) {
        return desktopChooses
            ? tr("Your desktop picks the camera, and access was denied. "
                 "Your camera is off.")
            : tr("Camera access was denied. Your camera is off.");
    }
    if (failure == QLatin1String("unplugged")) {
        return desktopChooses
            ? tr("Your desktop picks the camera, and it is no longer "
                 "connected. Your camera is off.")
            : tr("The camera you picked is no longer connected. Your camera "
                 "is off.");
    }
    if (failure == QLatin1String("busy")) {
        return desktopChooses
            ? tr("Your desktop picks the camera, and it is in use by another "
                 "app. Your camera is off.")
            : tr("The camera is in use by another app. Your camera is off.");
    }
    if (failure == QLatin1String("timeout")) {
        return desktopChooses
            ? tr("Your desktop picks the camera, and it did not start in "
                 "time. Your camera is off.")
            : tr("The camera did not start in time. Your camera is off.");
    }
    return desktopChooses
        ? tr("Your desktop picks the camera, and it could not be started. "
             "Your camera is off.")
        : tr("The camera could not be started. Your camera is off.");
}

bool CallDeviceController::cameraSwitchStateChanged(
    const lightning::calls::CameraSwitchState &before) const
{
    return before.phase() != m_cameraSwitch.phase()
        || before.requestedId() != m_cameraSwitch.requestedId()
        || before.appliedId() != m_cameraSwitch.appliedId()
        || before.failure() != m_cameraSwitch.failure()
        || before.callGeneration() != m_cameraSwitch.callGeneration()
        || before.serial() != m_cameraSwitch.serial();
}

quint64 CallDeviceController::noteCameraSwitchStarted(
    quint64 callGeneration, const QString &requestedId)
{
    if (callGeneration < m_cameraSwitch.callGeneration())
        return 0;
    const auto before = m_cameraSwitch;
    const quint64 serial =
        m_cameraSwitch.begin(callGeneration, requestedId);
    if (cameraSwitchStateChanged(before))
        Q_EMIT cameraSwitchChanged();
    return serial;
}

bool CallDeviceController::noteCameraSwitchApplied(quint64 serial,
                                                   quint64 callGeneration,
                                                   const QString &id)
{
    if (!m_cameraSwitch.complete(serial, callGeneration, id))
        return false;
    Q_EMIT cameraSwitchChanged();
    return true;
}

bool CallDeviceController::noteCameraSwitchFailed(quint64 serial,
                                                  quint64 callGeneration,
                                                  const QString &category)
{
    if (!m_cameraSwitch.fail(serial, callGeneration, category))
        return false;
    Q_EMIT cameraSwitchChanged();
    return true;
}

void CallDeviceController::noteCameraSwitchedOff(quint64 callGeneration)
{
    if (callGeneration < m_cameraSwitch.callGeneration())
        return;
    const auto phase = m_cameraSwitch.phase();
    if (phase != lightning::calls::CameraSwitchState::Phase::Switching
        && phase != lightning::calls::CameraSwitchState::Phase::Active)
        return;
    const auto before = m_cameraSwitch;
    m_cameraSwitch.reset(callGeneration);
    if (cameraSwitchStateChanged(before))
        Q_EMIT cameraSwitchChanged();
}

void CallDeviceController::noteCameraCallEnded(quint64 callGeneration)
{
    if (callGeneration < m_cameraSwitch.callGeneration())
        return;
    const auto before = m_cameraSwitch;
    m_cameraSwitch.reset(callGeneration);
    if (cameraSwitchStateChanged(before))
        Q_EMIT cameraSwitchChanged();
}

namespace {

QString describe(const QList<CallDeviceController::AudioDeviceRow> &devices,
                 const QString &id)
{
    if (id.isEmpty())
        return {};
    for (const auto &device : devices) {
        if (device.id == id)
            return device.description;
    }
    return {};
}

}

CallDeviceController::Selection CallDeviceController::cameraSelection() const
{
    ensureBackend();
    if (!m_settings)
        return {};
    QList<lightning::calls::PresentCamera> present;
    for (const QCameraDevice &device : QMediaDevices::videoInputs())
        present.append({QString::fromUtf8(device.id()), device.description()});
    const lightning::calls::CameraSelection chosen =
        lightning::calls::resolveCameraPreference(
            m_settings->preferredCameraId(),
            m_settings->preferredCameraDescription(), present);
    return {chosen.id, chosen.description, chosen.preferredMissing};
}

CallDeviceController::Selection CallDeviceController::microphoneSelection() const
{
    ensureBackend();
    const QString id = activeMicrophoneId();
    if (microphonePinned())
        return {m_pinnedMicrophoneId, describe(microphoneRows(), id),
                id.isEmpty(), true};
    return {id, describe(microphoneRows(), id)};
}

CallDeviceController::Selection CallDeviceController::speakerSelection() const
{
    ensureBackend();
    const QString id = activeSpeakerId();
    return {id, describe(speakerRows(), id)};
}

void CallDeviceController::onDeviceListChanged()
{
    launchPresentAudioProbe();
    announceDeviceState();
}

void CallDeviceController::announceDeviceState()
{
    const bool unpinned = !m_pinnedMicrophoneId.isEmpty() && !microphonePinned();
    if (unpinned)
        m_pinnedMicrophoneId.clear();
    Q_EMIT devicesChanged();
    Q_EMIT selectionChanged();

    const QString mic = activeMicrophoneId();
    const QString speaker = activeSpeakerId();
    const bool speakerMissing = preferredSpeakerMissing();
    const Selection cameraNow = cameraSelection();
    const QString camera = cameraNow.id;
    const bool moved = unpinned || mic != m_lastActiveMic
        || speaker != m_lastActiveSpeaker || camera != m_lastActiveCamera
        || cameraNow.preferredMissing != m_lastCameraMissing
        || speakerMissing != m_lastSpeakerMissing;
    m_lastActiveMic = mic;
    m_lastActiveSpeaker = speaker;
    m_lastActiveCamera = camera;
    m_lastCameraMissing = cameraNow.preferredMissing;
    m_lastSpeakerMissing = speakerMissing;
    if (moved)
        Q_EMIT activeDevicesChanged();
}

QList<CallDeviceController::AudioDeviceRow>
CallDeviceController::speakerRows() const
{
    ensureBackend();
    if (m_hasTestAudioDevices)
        return m_testSpeakers;
    QList<AudioDeviceRow> rows;
    for (const QAudioDevice &device : QMediaDevices::audioOutputs()) {
        rows.append({QString::fromUtf8(device.id()), device.description(),
                     device.isDefault()});
    }
    return rows;
}

QList<CallDeviceController::AudioDeviceRow>
CallDeviceController::microphoneRows() const
{
    ensureBackend();
    if (m_hasTestAudioDevices)
        return m_testMicrophones;
    QList<AudioDeviceRow> rows;
    for (const QAudioDevice &device : QMediaDevices::audioInputs()) {
        rows.append({QString::fromUtf8(device.id()), device.description(),
                     device.isDefault()});
    }
    return rows;
}

bool CallDeviceController::rowPresent(const AudioDeviceRow &row,
                                      bool speaker) const
{
    if (!m_presentAudioKnown)
        return true;
    return speaker ? m_presentSpeakers.contains(row.id)
                   : m_presentMicrophones.contains(row.id);
}

void CallDeviceController::launchPresentAudioProbe()
{
#if defined(LIGHTNING_HAVE_LIBPULSE)
    if (m_hasTestAudioDevices)
        return;
    bool expected = false;
    if (!m_probeRunning.compare_exchange_strong(expected, true)) {
        m_probePending.store(true);
        return;
    }
    QPointer<CallDeviceController> guard(this);
    std::thread([guard] {
        PulseDeviceNames names;
        const bool answered = probePulseAudioNames(&names);
        QCoreApplication *app = QCoreApplication::instance();
        if (!app)
            return;
        QMetaObject::invokeMethod(
            app,
            [guard, answered, names] {
                auto *devices = guard.data();
                if (!devices)
                    return;
                devices->m_probeRunning.store(false);
                if (answered)
                    devices->applyPresentAudio(names.sinks, names.sources);
                if (devices->m_probePending.exchange(false))
                    devices->launchPresentAudioProbe();
            },
            Qt::QueuedConnection);
    }).detach();
#endif
}

void CallDeviceController::applyPresentAudio(const QStringList &speakers,
                                             const QStringList &microphones)
{
    const QSet<QString> presentSpeakers(speakers.begin(), speakers.end());
    const QSet<QString> presentMicrophones(microphones.begin(),
                                           microphones.end());
    if (m_presentAudioKnown && presentSpeakers == m_presentSpeakers
        && presentMicrophones == m_presentMicrophones)
        return;

    bool anyListed = false;
    for (const AudioDeviceRow &row : speakerRows()) {
        if (presentSpeakers.contains(row.id)) {
            anyListed = true;
            break;
        }
    }
    if (!anyListed) {
        for (const AudioDeviceRow &row : microphoneRows()) {
            if (presentMicrophones.contains(row.id)) {
                anyListed = true;
                break;
            }
        }
    }
    if (!anyListed) {
        // The probe's names match nothing Qt lists (another audio backend),
        // so filtering by them would empty the menus; trust Qt instead.
        qCWarning(lcCallDevices)
            << "audio device probe names no listed device; trusting Qt's list";
        return;
    }

    const QString speakerBefore = activeSpeakerId();
    const bool speakerMissingBefore = preferredSpeakerMissing();
    const bool wasKnown = m_presentAudioKnown;
    m_presentSpeakers = presentSpeakers;
    m_presentMicrophones = presentMicrophones;
    m_presentAudioKnown = true;
    qCInfo(lcCallDevices)
        << "audio devices probed: sinks=" << presentSpeakers.size()
        << "sources=" << presentMicrophones.size() << "known-before=" << wasKnown;
    announceDeviceState();
    if (activeSpeakerId() != speakerBefore
        || preferredSpeakerMissing() != speakerMissingBefore)
        Q_EMIT audioOutputsChanged();
}

void CallDeviceController::setAudioDevicesForTest(
    const QVariantList &speakers, const QVariantList &microphones)
{
    const auto rows = [](const QVariantList &list) {
        QList<AudioDeviceRow> out;
        for (const QVariant &value : list) {
            const QVariantMap row = value.toMap();
            out.append({row.value(QStringLiteral("id")).toString(),
                        row.value(QStringLiteral("description")).toString(),
                        row.value(QStringLiteral("isDefault")).toBool()});
        }
        return out;
    };
    m_testSpeakers = rows(speakers);
    m_testMicrophones = rows(microphones);
    m_hasTestAudioDevices = true;
    m_presentSpeakers.clear();
    m_presentMicrophones.clear();
    m_presentAudioKnown = false;
    announceDeviceState();
}

void CallDeviceController::applyPresentAudioForTest(
    const QSet<QString> &presentSpeakers,
    const QSet<QString> &presentMicrophones)
{
    applyPresentAudio(QStringList(presentSpeakers.begin(), presentSpeakers.end()),
                      QStringList(presentMicrophones.begin(),
                                  presentMicrophones.end()));
}
