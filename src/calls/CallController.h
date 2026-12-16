#pragma once

#include <QElapsedTimer>
#include <QHash>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QVariantMap>
#include <QtQml/qqmlregistration.h>
#include <QString>
#include <QStringList>
#include <QTimer>

#include <functional>

#include "matrix/CallSignal.h"

class CallMediaBackend;
class MatrixClient;

class CallController : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("CallController is exposed via app.calls")
    Q_PROPERTY(int state READ stateInt NOTIFY stateChanged)
    Q_PROPERTY(bool ringing READ ringing NOTIFY stateChanged)
    Q_PROPERTY(bool rtcRing READ rtcRing NOTIFY stateChanged)
    Q_PROPERTY(QString activeRoomId READ activeRoomId NOTIFY stateChanged)
    Q_PROPERTY(QString callerUserId READ activeSenderId NOTIFY stateChanged)
    Q_PROPERTY(QString callerDisplayName READ callerDisplayName
                   NOTIFY callerDisplayNameChanged)
    Q_PROPERTY(QString remoteUserId READ remoteUserId NOTIFY stateChanged)
    Q_PROPERTY(QString remoteDisplayName READ remoteDisplayName
                   NOTIFY callerDisplayNameChanged)
    Q_PROPERTY(QString activeCallId READ activeCallId NOTIFY stateChanged)
    Q_PROPERTY(int endReason READ endReasonInt NOTIFY endReasonChanged)
    Q_PROPERTY(bool mediaBackendAvailable READ mediaBackendAvailable
                   NOTIFY mediaBackendAvailableChanged)
    Q_PROPERTY(bool muteControlAvailable READ muteControlAvailable
                   NOTIFY mediaBackendAvailableChanged)
    Q_PROPERTY(bool microphoneMuted READ microphoneMuted
                   NOTIFY audioStateChanged)
    Q_PROPERTY(bool deafened READ deafened NOTIFY audioStateChanged)
    Q_PROPERTY(bool videoSupported READ videoSupported
                   NOTIFY mediaBackendAvailableChanged)
    Q_PROPERTY(bool videoCall READ videoCall NOTIFY videoStateChanged)
    Q_PROPERTY(bool cameraOn READ cameraOn NOTIFY videoStateChanged)
    Q_PROPERTY(bool remoteVideoVisible READ remoteVideoVisible
                   NOTIFY videoStateChanged)
    Q_PROPERTY(bool remoteMicrophoneMuted READ remoteMicrophoneMuted
                   NOTIFY videoStateChanged)
    Q_PROPERTY(bool mediaConnectionWarning READ mediaConnectionWarning
                   NOTIFY mediaConnectionWarningChanged)
    Q_PROPERTY(bool mediaPacketStallWarning READ mediaPacketStallWarning
                   NOTIFY mediaPacketStallWarningChanged)

public:
    enum class State { Idle, Inviting, Ringing, Connecting, Active, Ended };
    Q_ENUM(State)

    enum class Direction { None, Outbound, Inbound };
    Q_ENUM(Direction)

    enum class EndReason {
        None,
        LocalHangup,
        RemoteHangup,
        LocalReject,
        RemoteReject,
        InviteTimeout,
        AnsweredElsewhere,
        DeclinedElsewhere,
        GlareReplaced,
        Busy,
        SendFailed,
        MediaFailed,
        SessionLost,
    };
    Q_ENUM(EndReason)

    explicit CallController(QObject *parent = nullptr);

    void setClient(MatrixClient *client);
    void setOwnUserId(const QString &userId);

    State state() const { return m_state; }
    int stateInt() const { return static_cast<int>(m_state); }
    bool ringing() const { return m_state == State::Ringing; }
    /// False unless actually ringing: `m_session.rtc` outlives the ring.
    bool rtcRing() const
    {
        return m_state == State::Ringing && m_session.rtc;
    }
    bool rtcSession() const { return sessionLive() && m_session.rtc; }
    EndReason endReason() const { return m_endReason; }
    int endReasonInt() const { return static_cast<int>(m_endReason); }
    QString activeRoomId() const;
    QString activeCallId() const;
    QString activeSenderId() const;
    QString callerDisplayName() const;
    QString remoteUserId() const;
    QString remoteDisplayName() const;
    static QString presentableCallerName(const QString &userId,
                                         const QString &displayName,
                                         bool ambiguous = false);
    static QString sanitizedCallerName(const QString &displayName);
    static QString callerNameIn(const MatrixClient *client,
                                const QString &roomId, const QString &userId);
    bool sessionLive() const;

    void setMediaBackend(CallMediaBackend *backend);
    // Out of line: comparing a QPointer to a forward-declared type needs the
    // complete type on Qt 6.8.
    bool mediaBackendAvailable() const;

    Q_INVOKABLE void setMicrophoneMuted(bool muted);
    Q_INVOKABLE void toggleMicrophoneMuted();
    Q_INVOKABLE void setDeafened(bool deafened);
    Q_INVOKABLE void toggleDeafened();
    bool muteControlAvailable() const;
    bool microphoneMuted() const { return m_microphoneMuted; }
    bool deafened() const { return m_deafened; }

    bool videoSupported() const;
    bool videoCall() const { return sessionLive() && m_session.video; }
    bool cameraOn() const { return sessionLive() && m_cameraOn; }
    bool remoteVideoVisible() const
    {
        return sessionLive() && m_session.remoteVideoReceiving
            && !m_session.remoteVideoMuted;
    }
    bool remoteMicrophoneMuted() const
    {
        return sessionLive() && m_session.remoteAudioMuted;
    }
    // True while a live call has lost its transport but may still recover.
    bool mediaConnectionWarning() const
    {
        return sessionLive() && m_session.disconnectWarning;
    }
    // True while the connected transport keeps reporting no audio movement.
    bool mediaPacketStallWarning() const
    {
        return sessionLive() && m_session.packetStallWarning;
    }
    Q_INVOKABLE bool setCameraOn(bool on);
    Q_INVOKABLE bool toggleCamera() { return setCameraOn(!m_cameraOn); }
    /// Attempt the current camera choice again under `serial` after a failure.
    bool retryCameraSelection(quint64 serial);
    Q_INVOKABLE void attachVideoSink(bool self, QObject *sink);

    Q_INVOKABLE bool placeCall(const QString &roomId,
                               const QString &invitee = QString(),
                               bool video = false);
    Q_INVOKABLE bool answer(bool camera = false);
    Q_INVOKABLE QString lastRefusal() const { return m_lastRefusal; }

    bool placeCallWithOffer(const QString &roomId, const QString &offerSdp,
                            qint64 lifetimeMs = 60000,
                            const QString &invitee = QString());

    Q_INVOKABLE bool rejectIncoming();
    void noteAnsweredByOtherLane(const QString &roomId);
    Q_INVOKABLE bool hangup();

    // Resume from sleep: a pre-suspend observation is stale, so ask the
    // backend now and treat no answer as unknown.
    Q_SLOT void requestTransportHealthAfterResume();

    void setTurnWaitTimeoutForTest(int ms) { m_turnWaitTimer.setInterval(qMax(1, ms)); }
    void setMediaConnectionTimeoutForTest(int ms) { m_mediaConnectionTimeoutMs = qMax(1, ms); }
    void setDisconnectBudgetForTest(int ms) { m_disconnectBudgetMs = qMax(1, ms); }
    void setDisconnectClockForTest(std::function<qint64()> clock);

    static bool isMissedCallReason(EndReason reason)
    {
        return reason == EndReason::InviteTimeout
            || reason == EndReason::RemoteHangup;
    }

    // Ring policy inputs. Backlog suppression defaults to true so a starting
    // app never rings for cold-start backlog; the sync owner lowers it once
    // live.
    // Lowering it re-announces a ring that arrived while it was raised and is
    // still live, with its real remaining time: a call that reached us during
    // the initial sync is not lost to it.
    void setBacklogSuppressed(bool suppressed);
    void setSenderIgnoredCheck(std::function<bool(const QString &)> check);
    void setRoomMutedCheck(std::function<bool(const QString &)> check);
    void setRingPolicyCheck(std::function<bool(const QString &roomId)> check);
    void noteRtcSession(const QString &roomId, qint64 ownMembershipJoinedAtMs,
                        int memberCount);
    static constexpr qint64 kOwnMembershipSkewMs = 5000;
    bool shouldRing() const;
    bool noticeAllowed(const QString &roomId, const QString &senderId) const;

    static QString mediaFailureNotice(const QString &category, bool wasActive);

Q_SIGNALS:
    void audioStateChanged();
    void videoStateChanged();
    void stateChanged();
    void mediaConnectionWarningChanged();
    void mediaPacketStallWarningChanged();
    void endReasonChanged();
    void cameraFailed(const QString &category);
    void mediaFailureEnded(const QString &category, bool wasActive);
    void callerDisplayNameChanged();
    void mediaBackendAvailableChanged();
    void incomingCallStarted(const QString &roomId, const QString &callId,
                             const QString &senderId, qint64 remainingMs);
    void incomingCallEnded(const QString &roomId, const QString &callId,
                           int reason, bool missed);
    void callEnded(quint64 accountGeneration, quint64 callGeneration,
                   const QString &roomId, const QString &callId,
                   int direction, int reason, bool wasActive);
    void callStartedNotice(const QString &roomId, const QString &eventId,
                           const QString &senderId, qint64 remainingMs);
    void sendFailed(const QString &category);

private:
    struct MembershipSnapshot {
        bool valid = false;
        int joinedCount = 0;
        QSet<QString> joined;
    };

    struct Session {
        QString roomId;
        QString callId;
        QString ourPartyId;
        QString remotePartyId;
        QString senderId;
        QString remoteUserId;
        QString inviteEventId;
        QString invitee;
        Direction direction = Direction::None;
        quint64 accountGeneration = 0;
        quint64 callGeneration = 0;
        bool reachedActive = false;
        bool rtc = false;
        bool video = false;
        bool cameraOnAnswer = false;
        bool remoteAudioMuted = false;
        bool remoteVideoMuted = false;
        bool remoteVideoReceiving = false;
        qint64 lifetimeMs = 0;
        bool selectAnswerSent = false;
        bool offerPending = false;
        bool answerPending = false;
        quint64 answerSendOpId = 0;
        // TURN must reach the backend before it creates its webrtcbin.
        bool mediaWaitingForTurn = false;
        QString pendingRemoteOffer;
        bool inviteDispatched = false;
        bool announcedLive = false;
        qint64 ringDeadlineMs = 0;
        qint64 ringStartedAtMs = 0;
        qint64 disconnectDeadlineMs = 0;
        bool disconnectWarning = false;
        bool packetStallWarning = false;
        bool rtcSessionSeen = false;
        QVariantList earlyRemoteCandidates;
    };

    struct DeferredSignal {
        CallSignal signal;
        quint64 accountGeneration = 0;
    };

    void onCallSignal(const CallSignal &signal);
    void onCallSendFinished(quint64 opId, bool ok, const QString &category,
                            const QString &callId, const QString &eventId);
    void onLoggedOut();

    void handleInvite(const CallSignal &signal);
    void acceptIncomingInvite(const CallSignal &signal, qint64 remainingMs);
    void requestIncomingMembership(const CallSignal &signal,
                                   qint64 remainingMs);
    void onRoomMembersReceived(quint64 opId, const QString &roomId,
                               const QVariantMap &snapshot);
    void onMembershipRefreshTimeout();
    enum class RosterAnswer { Failed, Incomplete, Complete };
    RosterAnswer readRoster(const QVariantMap &snapshot,
                            MembershipSnapshot &out) const;
    bool rosterIsExactlyTwo(const QString &sender) const;
    bool pendingInviteTerminal(const CallSignal &signal) const;
    void cancelPendingInvite();
    void settlePendingInvite();
    void invalidateMembership(const QString &roomId);
    void invalidateRoomMembership(const QString &roomId);
    void requestCallerMembershipCheck(const QString &roomId,
                                      const QString &caller,
                                      bool forAnswer = false);
    void onRoomMemberCheckFinished(quint64 opId, const QString &roomId,
                                   const QStringList &members,
                                   const QStringList &absent);
    bool membershipHasPair(const MembershipSnapshot &snapshot,
                           const QString &sender) const;
    void dispatchAnswer(const QString &sdp);
    void beginAnswer(bool camera, const QString &offer);
    void handleAnswer(const CallSignal &signal);
    void handleHangup(const CallSignal &signal);
    void handleReject(const CallSignal &signal);
    void handleSelectAnswer(const CallSignal &signal);
    void handleRtcNotification(const CallSignal &signal);
    void handleRtcDecline(const CallSignal &signal);
    void handleNegotiate(const CallSignal &signal);
    void handleStreamMetadata(const CallSignal &signal);
    void noteRemoteMetadata(const CallSignal &signal);
    QString streamMetadataJson() const;
    void publishStreamMetadata();
    bool rtcNotificationRingsUs(const CallSignal &signal) const;
    void rememberNotice(const QString &eventId);
    Q_SLOT void onLifetimeExpired();
    Q_SLOT void onDisconnectDeadlineExpired();
    void onTransportHealth(const QString &callId, int health);
    void onTransportHealthProbe(const QString &callId, quint64 probeId,
                                int health);
    void applyTransportHealth(const QString &callId, int health, bool fresh);
    Q_SLOT void onPacketStallChanged(const QString &callId, bool stalled);
    void beginDisconnectDeadline();
    void clearDisconnectDeadline();
    bool disconnectDeadlineReached() const;
    void setMediaConnectionWarning(bool warning);
    void setPacketStallWarning(bool warning);
    qint64 monotonicNow() const;
    void onMediaOfferReady(const QString &callId, const QString &sdp);
    void onMediaAnswerReady(const QString &callId, const QString &sdp);
    void onMediaConnected(const QString &callId);
    void onMediaFailed(const QString &callId, const QString &category);
    void onMediaNegotiationReady(const QString &callId, const QString &type,
                                 const QString &sdp);
    void onRemoteVideoChanged(const QString &callId, bool receiving);
    void onCameraFailed(const QString &callId, const QString &category);
    void onMediaLocalCandidate(const QString &callId,
                               const QString &candidate,
                               const QString &sdpMid, int sdpMLineIndex);
    void onMediaGatheringComplete(const QString &callId);
    void onRemoteCandidates(const QString &roomId, const QString &callId,
                            const QString &partyId, const QString &sender, bool own,
                            const QVariantList &candidates);
    void onTurnServers(quint64 opId, bool ok, const QString &username,
                       const QString &password, const QStringList &uris,
                       qint64 ttlSeconds, const QString &category);
    void flushLocalCandidates();
    void requestTurnServersIfStale();
    void startPendingMedia();

    bool matchesSession(const CallSignal &signal) const;
    bool fromExpectedPeer(const CallSignal &signal) const;
    bool recentlyEnded(const QString &callId) const;
    void rememberEnded(const QString &callId);
    bool installSession(Session &session, State state);
    void handleCallSignal(const CallSignal &signal);
    void deferSignal(const CallSignal &signal);
    void dispatchDeferredSignals();
    void scheduleDeferredDispatch();
    void setEndReason(EndReason reason);
    void endSession(EndReason reason);
    void setState(State state);
    void armLifetimeTimer(qint64 remainingMs);
    qint64 remainingInviteMs(qint64 originServerTs, qint64 senderTs,
                             qint64 lifetimeMs) const;
    void trackOp(quint64 opId, const QString &callId);
    void sendAutoReject(const QString &roomId, const QString &callId,
                        bool countTowardBusyCap);
    QString ownUserId() const;
    static QString freshPartyId();

    MatrixClient *m_client = nullptr;
    // QPointer: not owned, and a destroyed backend must read as absent.
    QPointer<CallMediaBackend> m_mediaBackend;
    State m_state = State::Idle;
    EndReason m_endReason = EndReason::None;
    bool m_endingSession = false;
    bool m_dispatchingDeferredSignals = false;
    bool m_deferredDispatchPending = false;
    quint64 m_accountGeneration = 0;
    quint64 m_callGeneration = 0;
    Session m_session;
    QTimer m_lifetimeTimer;
    QTimer m_turnWaitTimer;
    QTimer m_disconnectTimer;
    QTimer m_membershipTimer;
    struct PendingInvite {
        bool active = false;
        CallSignal signal;
        qint64 deadlineMs = 0;
        QVariantList earlyCandidates;
    };
    struct PendingAnswer {
        bool active = false;
        bool camera = false;
        QString offer;
    };
    PendingInvite m_pendingInvite;
    PendingAnswer m_pendingAnswer;
    QString m_membershipRoom;
    quint64 m_membershipOp = 0;
    QString m_answerRoom;
    QString m_answerCallId;
    quint64 m_answerOp = 0;
    QString m_checkRoom;
    QString m_checkCaller;
    quint64 m_checkOp = 0;
    quint64 m_checkRevision = 0;
    bool m_checkForAnswer = false;
    bool m_answerMembershipStale = false;
    quint64 m_membershipRevision = 0;
    QString m_heldAnswerSdp;
    MembershipSnapshot m_membership;
    int m_mediaConnectionTimeoutMs = 30000;
    int m_disconnectBudgetMs = 15000;
    quint64 m_resumeProbeSeq = 0;
    quint64 m_resumeProbeId = 0;
    QElapsedTimer m_monotonicClock;
    std::function<qint64()> m_testClock;
    QStringList m_recentEnded;
    QList<DeferredSignal> m_deferredSignals;
    QHash<quint64, QString> m_pendingOps;
    QList<quint64> m_pendingOpOrder;
    // Bounds busy auto-rejects per session, or any room member could make us
    // send unbounded m.call.reject events.
    int m_busyRejectsThisSession = 0;
    QSet<QString> m_autoRejectedCalls;
    QString m_ownUserId;
    void applyAudioStateToBackend();
    void resetAudioIntent();

    QString m_lastRefusal;
    bool m_microphoneMuted = false;
    bool m_cameraOn = false;
    bool m_deafened = false;
    bool m_micMutedBeforeDeafen = false;
    QVariantList m_pendingLocalCandidates;
    bool m_gatheringComplete = false;
    QTimer m_candidateFlushTimer;
    quint64 m_turnOp = 0;
    qint64 m_turnRequestedAtMs = 0;
    qint64 m_turnExpiryMs = 0;
    QStringList m_turnUris;
    QString m_turnUsername;
    QString m_turnPassword;
    bool m_backlogSuppressed = true;
    std::function<bool(const QString &)> m_senderIgnoredCheck;
    std::function<bool(const QString &)> m_roomMutedCheck;
    std::function<bool(const QString &)> m_ringPolicyCheck;
    QStringList m_recentNotices;
};
