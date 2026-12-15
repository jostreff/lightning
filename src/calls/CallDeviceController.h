#pragma once

#include "calls/CameraSwitchState.h"
#include "calls/CaptureDeviceSelection.h"

#include <QObject>
#include <QPointer>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVariantList>

#include <atomic>
#include <QtQml/qqmlregistration.h>

class QMediaDevices;
class SettingsManager;

class CallDeviceController : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("CallDeviceController is exposed via app.callDevices")

    Q_PROPERTY(QVariantList microphones READ microphones NOTIFY devicesChanged)
    Q_PROPERTY(QVariantList speakers READ speakers NOTIFY devicesChanged)
    Q_PROPERTY(QVariantList cameras READ cameras NOTIFY devicesChanged)
    /// True inside a Flatpak, where Qt lists no camera (no /dev/video*) yet
    /// the camera works through the xdg Camera portal, which picks the
    /// device. Lets Settings say so instead of "No camera was found". Not
    /// Snap, whose camera plug exposes the real device.
    Q_PROPERTY(bool camerasChosenByDesktop READ camerasChosenByDesktop
                   CONSTANT)
    Q_PROPERTY(QString activeMicrophoneId READ activeMicrophoneId
                   NOTIFY selectionChanged)
    Q_PROPERTY(QString activeSpeakerId READ activeSpeakerId
                   NOTIFY selectionChanged)
    Q_PROPERTY(QString activeCameraId READ activeCameraId
                   NOTIFY selectionChanged)
    Q_PROPERTY(QString cameraSwitchPhase READ cameraSwitchPhase
                   NOTIFY cameraSwitchChanged)
    Q_PROPERTY(QString appliedCameraId READ appliedCameraId
                   NOTIFY cameraSwitchChanged)
    Q_PROPERTY(QString requestedCameraId READ requestedCameraId
                   NOTIFY cameraSwitchChanged)
    Q_PROPERTY(QString cameraSwitchFailure READ cameraSwitchFailure
                   NOTIFY cameraSwitchChanged)
    Q_PROPERTY(bool microphonePinned READ microphonePinned WRITE setMicrophonePinned NOTIFY selectionChanged)
    Q_PROPERTY(bool preferredMicrophoneMissing READ preferredMicrophoneMissing
                   NOTIFY selectionChanged)
    /// A capture pipeline could not open the chosen microphone and used the
    /// system default instead. Says nothing about whether it is connected.
    Q_PROPERTY(bool preferredMicrophoneUnusable
                   READ preferredMicrophoneUnusable NOTIFY selectionChanged)
    Q_PROPERTY(bool preferredCameraMissing READ preferredCameraMissing
                   NOTIFY selectionChanged)
    Q_PROPERTY(bool preferredSpeakerMissing READ preferredSpeakerMissing
                   NOTIFY selectionChanged)
    Q_PROPERTY(bool hasMicrophone READ hasMicrophone NOTIFY devicesChanged)
    Q_PROPERTY(bool hasCamera READ hasCamera NOTIFY devicesChanged)

public:
    explicit CallDeviceController(QObject *parent = nullptr);

    void setSettings(SettingsManager *settings);

    QVariantList microphones() const;
    QVariantList speakers() const;
    QVariantList cameras() const;
    bool camerasChosenByDesktop() const;

    QString activeMicrophoneId() const;
    QString activeSpeakerId() const;
    QString activeCameraId() const;
    bool microphonePinned() const;
    void setMicrophonePinned(bool pinned);
    bool preferredMicrophoneMissing() const;
    bool preferredCameraMissing() const;
    bool preferredSpeakerMissing() const;
    /// Re-enumerates devices and announces any change, for menus a missed
    /// backend change signal would otherwise leave stale.
    Q_INVOKABLE void refreshDevices();
    bool preferredMicrophoneUnusable() const;
    /// What a capture pipeline did with microphone `chosenId`; any thread.
    void noteMicrophoneBinding(const QString &chosenId, bool fellBack);
    bool hasMicrophone() const;
    bool hasCamera() const;
    bool hasSpeaker() const;

    Q_INVOKABLE void selectMicrophone(const QString &id);
    Q_INVOKABLE void selectSpeaker(const QString &id);
    Q_INVOKABLE void selectCamera(const QString &id);
    /// Ask the owning live call to attempt the requested camera again. The
    /// stored selection is unchanged; only a failed switch may be retried.
    Q_INVOKABLE void retryCameraSwitch();

    QString cameraSwitchPhase() const;
    QString appliedCameraId() const;
    QString requestedCameraId() const;
    QString cameraSwitchFailure() const;
    Q_INVOKABLE QString cameraSwitchFailureText() const;

    /// The lanes call these with the call's generation; a stale generation or
    /// serial changes nothing and returns false (started returns 0).
    quint64 noteCameraSwitchStarted(quint64 callGeneration,
                                    const QString &requestedId);
    bool noteCameraSwitchApplied(quint64 serial, quint64 callGeneration,
                                 const QString &id);
    bool noteCameraSwitchFailed(quint64 serial, quint64 callGeneration,
                                const QString &category);
    /// The camera was turned off during the call. Withdraws a switch that is
    /// still pending and forgets an applied camera; an accepted failure keeps
    /// its category.
    void noteCameraSwitchedOff(quint64 callGeneration);
    void noteCameraCallEnded(quint64 callGeneration);

    struct AudioDeviceRow {
        QString id;
        QString description;
        bool isDefault = false;
    };

    using Selection = lightning::calls::DeviceChoice;
    Selection cameraSelection() const;
    Selection microphoneSelection() const;
    Selection speakerSelection() const;

    /// Test seam: replaces Qt's speaker/microphone enumeration (which may
    /// be stale); the rows are trusted until `applyPresentAudioForTest`
    /// feeds independently probed names through the production apply path.
    void setAudioDevicesForTest(const QVariantList &speakers,
                                const QVariantList &microphones);
    void applyPresentAudioForTest(const QSet<QString> &presentSpeakers,
                                  const QSet<QString> &presentMicrophones);

Q_SIGNALS:
    void devicesChanged();
    void selectionChanged();
    void activeDevicesChanged();
    void audioOutputsChanged();
    void cameraSwitchChanged();
    void cameraSwitchRetryRequested(const QString &requestedId);

private Q_SLOTS:
    void onDeviceListChanged();

private:
    void ensureBackend() const;
    QString resolveActive(const QString &preferred, int kind) const;
    bool cameraSwitchStateChanged(
        const lightning::calls::CameraSwitchState &before) const;
    void cancelCameraSwitchFailure();
    QList<AudioDeviceRow> speakerRows() const;
    QList<AudioDeviceRow> microphoneRows() const;
    bool rowPresent(const AudioDeviceRow &row, bool speaker) const;
    void launchPresentAudioProbe();
    void applyPresentAudio(const QStringList &speakers,
                           const QStringList &microphones);
    void announceDeviceState();

    mutable QMediaDevices *m_devices = nullptr;
    lightning::calls::CameraSwitchState m_cameraSwitch;
    QPointer<SettingsManager> m_settings;
    QString m_pinnedMicrophoneId;
    QString m_lastActiveMic;
    QString m_lastActiveSpeaker;
    QString m_lastActiveCamera;
    bool m_lastCameraMissing = false;
    bool m_lastSpeakerMissing = false;
    QString m_microphoneFellBackFrom;
    mutable QList<AudioDeviceRow> m_testSpeakers;
    mutable QList<AudioDeviceRow> m_testMicrophones;
    mutable bool m_hasTestAudioDevices = false;
    mutable QSet<QString> m_presentSpeakers;
    mutable QSet<QString> m_presentMicrophones;
    mutable bool m_presentAudioKnown = false;
    std::atomic_bool m_probeRunning{false};
    std::atomic_bool m_probePending{false};
};
