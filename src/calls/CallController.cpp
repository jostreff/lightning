#include "CallController.h"

#include <QDateTime>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLoggingCategory>
#include <QUuid>

#include <utility>

#include "CallMediaBackend.h"
#include "OneToOneDm.h"
#include "matrix/MatrixClient.h"
#include "matrix/PresentableName.h"

Q_LOGGING_CATEGORY(lcCalls, "matrix.calls")

namespace {
constexpr int kRecentEndedCap = 32;
constexpr qint64 kSenderClockSkewToleranceMs = 10000;
constexpr qint64 kMinLifetimeMs = 5000;
constexpr qint64 kMaxLifetimeMs = 300000;
constexpr int kRecentNoticesCap = 32;
// At most this many busy auto-rejects per session; further unsolicited
// invites are dropped silently so a hostile sender cannot pump outbound sends.
constexpr int kMaxBusyRejectsPerSession = 8;
constexpr int kMaxDeferredSignals = 8;
constexpr int kMaxPendingOps = 64;
constexpr qint64 kMediaProductionTimeoutMs = 15000;
// Qt coarse timers may fire a little early; a ring this close to its deadline
// was the timer's reason, not the media production bound.
constexpr qint64 kTimerEarlyToleranceMs = 1000;
constexpr quint64 kNegotiateLifetimeMs = 60000;
constexpr qint64 kNoTurnRecheckMs = 10 * 60 * 1000;

QString glareWinner(const QString &a, const QString &b)
{
    return a.compare(b) <= 0 ? a : b;
}
}

CallController::CallController(QObject *parent)
    : QObject(parent)
{
    m_monotonicClock.start();
    m_lifetimeTimer.setSingleShot(true);
    connect(&m_lifetimeTimer, &QTimer::timeout, this,
            &CallController::onLifetimeExpired);
    m_disconnectTimer.setSingleShot(true);
    connect(&m_disconnectTimer, &QTimer::timeout, this,
            &CallController::onDisconnectDeadlineExpired);
    m_turnWaitTimer.setSingleShot(true);
    m_turnWaitTimer.setInterval(5000);
    connect(&m_turnWaitTimer, &QTimer::timeout, this,
            &CallController::startPendingMedia);
    m_candidateFlushTimer.setSingleShot(true);
    m_candidateFlushTimer.setInterval(150);
    connect(&m_candidateFlushTimer, &QTimer::timeout, this,
            &CallController::flushLocalCandidates);
    m_membershipTimer.setSingleShot(true);
    connect(&m_membershipTimer, &QTimer::timeout, this,
            &CallController::onMembershipRefreshTimeout);
}

void CallController::setDisconnectClockForTest(std::function<qint64()> clock)
{
    m_testClock = std::move(clock);
}

qint64 CallController::monotonicNow() const
{
    return m_testClock ? m_testClock() : m_monotonicClock.elapsed();
}

void CallController::onDisconnectDeadlineExpired()
{
    if (!sessionLive() || m_session.rtc
        || m_session.disconnectDeadlineMs == 0)
        return;
    const qint64 now = monotonicNow();
    if (now < m_session.disconnectDeadlineMs) {
        m_disconnectTimer.start(static_cast<int>(
            qMax<qint64>(1, m_session.disconnectDeadlineMs - now)));
        return;
    }
    m_session.disconnectDeadlineMs = 0;
    onMediaFailed(m_session.callId, QStringLiteral("media_connection"));
}

void CallController::onTransportHealth(const QString &callId, int health)
{
    applyTransportHealth(callId, health, false);
}

void CallController::onTransportHealthProbe(const QString &callId,
                                            quint64 probeId, int health)
{
    if (probeId == 0 || probeId != m_resumeProbeId)
        return;
    applyTransportHealth(callId, health, true);
}

void CallController::applyTransportHealth(const QString &callId, int health,
                                          bool fresh)
{
    if (!sessionLive() || m_session.rtc || callId != m_session.callId
        || (m_state != State::Connecting && m_state != State::Active))
        return;
    switch (static_cast<CallMediaBackend::TransportHealth>(health)) {
    case CallMediaBackend::TransportHealth::Connected: {
        // While a resume probe is pending, only its tagged result may confirm
        // recovery; an untagged sample can be the pre-wake value.
        if (!fresh && m_resumeProbeId != 0)
            break;
        if (disconnectDeadlineReached()) {
            m_resumeProbeId = 0;
            m_session.disconnectDeadlineMs = 0;
            m_disconnectTimer.stop();
            onMediaFailed(callId, QStringLiteral("media_connection"));
            break;
        }
        const bool wasConnecting = m_state == State::Connecting;
        const quint64 accountGeneration = m_session.accountGeneration;
        const quint64 callGeneration = m_session.callGeneration;
        // Consume the probe before the warning clear, whose slots run
        // synchronously and may start their own probe.
        if (fresh)
            m_resumeProbeId = 0;
        clearDisconnectDeadline();
        if (!sessionLive() || callId != m_session.callId
            || m_state != (wasConnecting ? State::Connecting : State::Active)
            || m_session.accountGeneration != accountGeneration
            || m_session.callGeneration != callGeneration)
            break;
        if (!wasConnecting)
            break;
        if (fresh) {
            m_lifetimeTimer.stop();
            m_session.reachedActive = true;
            setState(State::Active);
            applyAudioStateToBackend();
        } else if (!m_lifetimeTimer.isActive()) {
            armLifetimeTimer(m_mediaConnectionTimeoutMs);
        }
        break;
    }
    case CallMediaBackend::TransportHealth::Disconnected:
        if (m_session.disconnectDeadlineMs == 0)
            beginDisconnectDeadline();
        break;
    case CallMediaBackend::TransportHealth::Failed:
        m_resumeProbeId = 0;
        m_session.disconnectDeadlineMs = 0;
        m_disconnectTimer.stop();
        onMediaFailed(callId, QStringLiteral("media_connection"));
        break;
    }
}

void CallController::requestTransportHealthAfterResume()
{
    if (!sessionLive() || m_session.rtc
        || (m_state != State::Connecting && m_state != State::Active))
        return;
    const quint64 accountGeneration = m_accountGeneration;
    const quint64 callGeneration = m_session.callGeneration;
    const QString callId = m_session.callId;
    CallMediaBackend *const probeBackend = m_mediaBackend.data();
    // Claim the probe before the synchronous warning so an observer's old
    // untagged Connected cannot clear the budget this request owns.
    const quint64 probeId = probeBackend ? ++m_resumeProbeSeq : 0;
    if (probeId != 0)
        m_resumeProbeId = probeId;
    if (m_session.disconnectDeadlineMs == 0)
        beginDisconnectDeadline();
    if (!probeBackend)
        return;
    // A warning slot may retire or replace the call, swap the backend, or
    // start a newer probe; only then may this request reach the backend.
    if (m_resumeProbeId != probeId
        || accountGeneration != m_accountGeneration
        || callGeneration != m_session.callGeneration
        || callId != m_session.callId
        || probeBackend != m_mediaBackend.data()
        || !sessionLive() || m_session.rtc
        || (m_state != State::Connecting && m_state != State::Active))
        return;
    probeBackend->requestTransportHealthAfterResume(callId, probeId);
}

void CallController::beginDisconnectDeadline()
{
    m_session.disconnectDeadlineMs = monotonicNow() + m_disconnectBudgetMs;
    m_disconnectTimer.start(m_disconnectBudgetMs);
    setMediaConnectionWarning(true);
}

void CallController::clearDisconnectDeadline()
{
    m_disconnectTimer.stop();
    m_session.disconnectDeadlineMs = 0;
    setMediaConnectionWarning(false);
}

bool CallController::disconnectDeadlineReached() const
{
    return m_session.disconnectDeadlineMs != 0
        && monotonicNow() >= m_session.disconnectDeadlineMs;
}

void CallController::setMediaConnectionWarning(bool warning)
{
    if (m_session.disconnectWarning == warning)
        return;
    m_session.disconnectWarning = warning;
    Q_EMIT mediaConnectionWarningChanged();
}

void CallController::onPacketStallChanged(const QString &callId, bool stalled)
{
    if (!sessionLive() || m_session.rtc || callId != m_session.callId)
        return;
    setPacketStallWarning(stalled);
}

void CallController::setPacketStallWarning(bool warning)
{
    if (m_session.packetStallWarning == warning)
        return;
    m_session.packetStallWarning = warning;
    Q_EMIT mediaPacketStallWarningChanged();
}

void CallController::onLifetimeExpired()
{
    if (!sessionLive())
        return;
    // The answer-production deadline can fire before the invite expires; fail the accepted call, not re-arm the ring.
    const qint64 ringRemaining =
        m_session.ringDeadlineMs - QDateTime::currentMSecsSinceEpoch();
    if (m_state == State::Ringing && m_session.answerPending
        && ringRemaining > kTimerEarlyToleranceMs) {
        onMediaFailed(m_session.callId, QStringLiteral("media_connection"));
        return;
    }
    if (m_state == State::Ringing && m_session.ringDeadlineMs > 0) {
        const qint64 remaining =
            m_session.ringDeadlineMs - QDateTime::currentMSecsSinceEpoch();
        if (remaining > 0) {
            armLifetimeTimer(remaining);
            return;
        }
        endSession(EndReason::InviteTimeout);
        return;
    }
    if (m_state == State::Connecting) {
        if (m_session.disconnectDeadlineMs != 0) {
            if (disconnectDeadlineReached()) {
                m_session.disconnectDeadlineMs = 0;
                m_disconnectTimer.stop();
                onMediaFailed(m_session.callId,
                              QStringLiteral("media_connection"));
            }
            return;
        }
        onMediaFailed(m_session.callId, QStringLiteral("connection_timeout"));
        return;
    }
    if (m_session.offerPending || m_session.answerPending) {
        endSession(EndReason::MediaFailed);
        return;
    }
    if (m_state == State::Inviting && m_session.inviteDispatched
        && m_client) {
        trackOp(m_client->callHangup(m_session.roomId, m_session.callId,
                                     m_session.ourPartyId,
                                     QStringLiteral("invite_timeout")),
                m_session.callId);
    }
    endSession(EndReason::InviteTimeout);
}

void CallController::setClient(MatrixClient *client)
{
    if (m_client == client)
        return;
    const quint64 accountGeneration = m_accountGeneration;
    m_pendingInvite.active = false;
    m_pendingInvite.earlyCandidates.clear();
    m_pendingAnswer = PendingAnswer();
    m_membershipTimer.stop();
    m_membershipRoom.clear();
    m_membershipOp = 0;
    m_answerRoom.clear();
    m_answerCallId.clear();
    m_answerOp = 0;
    m_checkOp = 0;
    m_checkRoom.clear();
    m_checkCaller.clear();
    m_checkForAnswer = false;
    m_answerMembershipStale = false;
    m_heldAnswerSdp.clear();
    m_membershipRevision = 0;
    m_membership = MembershipSnapshot();
    if (sessionLive())
        endSession(EndReason::SessionLost);
    // A terminal observer may have chosen a newer client or retired the
    // account; its choice must stand.
    if (m_accountGeneration != accountGeneration)
        return;
    if (m_mediaBackend && (m_client || m_turnOp != 0 || m_turnExpiryMs != 0))
        m_mediaBackend->setIceServers({}, {}, {});
    if (m_client) {
        disconnect(m_client, nullptr, this, nullptr);
    }
    ++m_accountGeneration;
    m_client = client;
    m_turnOp = 0;
    m_turnExpiryMs = 0;
    m_turnUris.clear();
    m_turnUsername.clear();
    m_turnPassword.clear();
    resetAudioIntent();
    if (!m_client)
        return;
    connect(m_client, &MatrixClient::callSignalReceived, this,
            &CallController::onCallSignal);
    connect(m_client, &MatrixClient::callSendFinished, this,
            &CallController::onCallSendFinished);
    connect(m_client, &MatrixClient::loggedOut, this,
            &CallController::onLoggedOut);
    connect(m_client, &MatrixClient::callCandidatesReceived, this,
            &CallController::onRemoteCandidates);
    connect(m_client, &MatrixClient::callTurnServersReceived, this,
            &CallController::onTurnServers);
    connect(m_client, &MatrixClient::membersChanged, this,
            [this](const QString &roomId) {
                const bool answerCall =
                    sessionLive() && !m_session.rtc
                    && m_session.direction == Direction::Inbound
                    && m_session.roomId == roomId
                    && m_session.answerPending;
                if (answerCall) {
                    const RoomInfo room = m_client->roomInfo(roomId);
                    const bool definitive =
                        room.membership == RoomInfo::Left
                        || room.membership == RoomInfo::Knocked
                        || (room.joinedMemberCount > 0
                            && room.joinedMemberCount != 2);
                    if (definitive) {
                        invalidateRoomMembership(roomId);
                    } else {
                        ++m_membershipRevision;
                        m_answerMembershipStale = true;
                        requestCallerMembershipCheck(
                            roomId, m_session.senderId, true);
                    }
                } else {
                    invalidateMembership(roomId);
                    if (m_pendingInvite.active
                        && m_pendingInvite.signal.roomId == roomId) {
                        requestCallerMembershipCheck(
                            roomId, m_pendingInvite.signal.sender);
                    } else if (sessionLive() && !m_session.rtc
                               && m_session.direction == Direction::Inbound
                               && m_session.roomId == roomId) {
                        requestCallerMembershipCheck(roomId,
                                                     m_session.senderId);
                    }
                }
                if (sessionLive() && roomId == m_session.roomId)
                    Q_EMIT callerDisplayNameChanged();
            });
    connect(m_client, &MatrixClient::roomMembershipLost, this,
            [this](const QString &roomId, const QString &, const QString &) {
                invalidateRoomMembership(roomId);
            });
    connect(m_client, &MatrixClient::roomMembersReceived, this,
            &CallController::onRoomMembersReceived);
    connect(m_client, &MatrixClient::roomMemberCheckFinished, this,
            &CallController::onRoomMemberCheckFinished);
    m_client->setCallMediaCapable(m_mediaBackend != nullptr);
    if (m_mediaBackend)
        requestTurnServersIfStale();
}

bool CallController::muteControlAvailable() const
{
    return !m_mediaBackend.isNull()
        && m_mediaBackend->supportsMuteControl();
}

void CallController::setMicrophoneMuted(bool muted)
{
    if (m_microphoneMuted == muted)
        return;
    m_microphoneMuted = muted;
    if (!muted && m_deafened) {
        m_deafened = false;
        applyAudioStateToBackend();
        Q_EMIT audioStateChanged();
        return;
    }
    applyAudioStateToBackend();
    Q_EMIT audioStateChanged();
}

void CallController::toggleMicrophoneMuted()
{
    setMicrophoneMuted(!m_microphoneMuted);
}

void CallController::setDeafened(bool deafened)
{
    if (m_deafened == deafened)
        return;
    if (deafened) {
        m_micMutedBeforeDeafen = m_microphoneMuted;
        m_deafened = true;
        m_microphoneMuted = true;
    } else {
        m_deafened = false;
        m_microphoneMuted = m_micMutedBeforeDeafen;
    }
    applyAudioStateToBackend();
    Q_EMIT audioStateChanged();
}

void CallController::toggleDeafened() { setDeafened(!m_deafened); }

void CallController::resetAudioIntent()
{
    if (!m_microphoneMuted && !m_deafened && !m_micMutedBeforeDeafen)
        return;
    m_microphoneMuted = false;
    m_deafened = false;
    m_micMutedBeforeDeafen = false;
    Q_EMIT audioStateChanged();
}

void CallController::applyAudioStateToBackend()
{
    if (m_mediaBackend.isNull() || !sessionLive()
        || m_session.callId.isEmpty())
        return;
    m_mediaBackend->setMicrophoneMuted(m_session.callId, m_microphoneMuted);
    m_mediaBackend->setOutputMuted(m_session.callId, m_deafened);
    publishStreamMetadata();
}

bool CallController::videoSupported() const
{
    return m_mediaBackend && m_mediaBackend->supportsVideo();
}

bool CallController::setCameraOn(bool on)
{
    if (!m_mediaBackend || !sessionLive() || m_session.rtc
        || !m_mediaBackend->supportsVideo())
        return false;
    if (on == m_cameraOn)
        return true;
    const bool up = m_state == State::Connecting || m_state == State::Active;
    if (!up && !(m_state == State::Inviting && m_session.video))
        return false;
    const QPointer<CallMediaBackend> backend = m_mediaBackend;
    const QString callId = m_session.callId;
    const quint64 accountGeneration = m_accountGeneration;
    const quint64 callGeneration = m_session.callGeneration;
    const auto currentSession = [this, backend, accountGeneration, callGeneration] {
        return !backend.isNull() && m_mediaBackend == backend
            && sessionLive() && m_accountGeneration == accountGeneration
            && m_session.callGeneration == callGeneration;
    };
    m_cameraOn = on;
    m_session.cameraOnAnswer = on;
    Q_EMIT videoStateChanged();
    if (!currentSession())
        return false;
    backend->setCameraEnabled(callId, on);
    if (!currentSession())
        return false;
    if (m_cameraOn && !m_session.video) {
        m_session.video = true;
        Q_EMIT videoStateChanged();
        if (!currentSession())
            return false;
    }
    publishStreamMetadata();
    return currentSession() && m_cameraOn == on;
}

bool CallController::retryCameraSelection(quint64 serial)
{
    if (!m_mediaBackend || !sessionLive() || m_session.rtc
        || !m_mediaBackend->supportsVideo() || serial == 0)
        return false;
    const bool wasOn = m_cameraOn;
    if (!m_mediaBackend->retryCameraSelection(m_session.callId, serial))
        return false;
    if (!wasOn) {
        m_cameraOn = true;
        m_session.cameraOnAnswer = true;
        m_session.video = true;
        Q_EMIT videoStateChanged();
        publishStreamMetadata();
    }
    return true;
}

void CallController::attachVideoSink(bool self, QObject *sink)
{
    if (m_mediaBackend)
        m_mediaBackend->attachVideoSink(self, sink);
}

QString CallController::streamMetadataJson() const
{
    const QString stream =
        m_mediaBackend ? m_mediaBackend->localStreamId() : QString();
    if (stream.isEmpty())
        return {};
    QJsonObject entry;
    entry.insert(QStringLiteral("purpose"), QStringLiteral("m.usermedia"));
    entry.insert(QStringLiteral("audio_muted"), m_microphoneMuted);
    entry.insert(QStringLiteral("video_muted"), !m_cameraOn);
    QJsonObject map;
    map.insert(stream, entry);
    return QString::fromUtf8(QJsonDocument(map).toJson(QJsonDocument::Compact));
}

void CallController::publishStreamMetadata()
{
    if (!m_client || m_session.rtc
        || (m_state != State::Connecting && m_state != State::Active))
        return;
    const QString metadata = streamMetadataJson();
    if (metadata.isEmpty())
        return;
    trackOp(m_client->callStreamMetadata(m_session.roomId, m_session.callId,
                                         m_session.ourPartyId, metadata),
            m_session.callId);
}

bool CallController::mediaBackendAvailable() const
{
    return !m_mediaBackend.isNull();
}

void CallController::setMediaBackend(CallMediaBackend *backend)
{
    if (m_mediaBackend == backend)
        return;
    if (m_mediaBackend && sessionLive())
        endSession(EndReason::SessionLost);
    if (m_mediaBackend) {
        disconnect(m_mediaBackend, nullptr, this, nullptr);
    }
    m_mediaBackend = backend;
    if (m_mediaBackend) {
        connect(m_mediaBackend, &CallMediaBackend::offerReady, this,
                &CallController::onMediaOfferReady);
        connect(m_mediaBackend, &CallMediaBackend::answerReady, this,
                &CallController::onMediaAnswerReady);
        connect(m_mediaBackend, &CallMediaBackend::connected, this,
                &CallController::onMediaConnected);
        connect(m_mediaBackend, &CallMediaBackend::failed, this,
                &CallController::onMediaFailed);
        connect(m_mediaBackend, &CallMediaBackend::transportHealthChanged,
                this,
                [this](const QString &callId,
                       CallMediaBackend::TransportHealth health) {
                    onTransportHealth(callId, static_cast<int>(health));
                });
        connect(m_mediaBackend, &CallMediaBackend::transportHealthProbeResult,
                this,
                [this](const QString &callId, quint64 probeId,
                       CallMediaBackend::TransportHealth health) {
                    onTransportHealthProbe(callId, probeId,
                                           static_cast<int>(health));
                });
        connect(m_mediaBackend, &CallMediaBackend::packetStallChanged, this,
                &CallController::onPacketStallChanged);
        connect(m_mediaBackend, &CallMediaBackend::localCandidate, this,
                &CallController::onMediaLocalCandidate);
        connect(m_mediaBackend, &CallMediaBackend::gatheringComplete, this,
                &CallController::onMediaGatheringComplete);
        connect(m_mediaBackend, &CallMediaBackend::negotiationReady, this,
                &CallController::onMediaNegotiationReady);
        connect(m_mediaBackend, &CallMediaBackend::remoteVideoChanged, this,
                &CallController::onRemoteVideoChanged);
        connect(m_mediaBackend, &CallMediaBackend::cameraFailed, this,
                &CallController::onCameraFailed);
    }
    if (m_client)
        m_client->setCallMediaCapable(m_mediaBackend != nullptr);
    if (m_mediaBackend)
        requestTurnServersIfStale();
    Q_EMIT mediaBackendAvailableChanged();
}

void CallController::requestTurnServersIfStale()
{
    if (!m_client || !m_mediaBackend)
        return;
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    if (m_turnOp != 0) {
        if (nowMs - m_turnRequestedAtMs < 30000)
            return;
        m_turnOp = 0;
    }
    if (m_turnExpiryMs > nowMs + 60000) {
        m_mediaBackend->setIceServers(m_turnUris, m_turnUsername,
                                      m_turnPassword);
        return;
    }
    if (m_turnExpiryMs != 0) {
        m_turnExpiryMs = 0;
        m_turnUris.clear();
        m_turnUsername.clear();
        m_turnPassword.clear();
        m_mediaBackend->setIceServers({}, {}, {});
    }
    m_turnOp = m_client->requestCallTurnServers();
    m_turnRequestedAtMs = nowMs;
}

void CallController::onTurnServers(quint64 opId, bool ok,
                                   const QString &username,
                                   const QString &password,
                                   const QStringList &uris,
                                   qint64 ttlSeconds,
                                   const QString &category)
{
    if (opId == 0 || opId != m_turnOp)
        return;
    m_turnOp = 0;
    if (!ok) {
        if (category == QLatin1String("none_configured")) {
            qCInfo(lcCalls) << "no TURN server configured on the homeserver; "
                               "calls use direct candidates only";
            m_turnUris.clear();
            m_turnUsername.clear();
            m_turnPassword.clear();
            m_turnExpiryMs = QDateTime::currentMSecsSinceEpoch()
                + kNoTurnRecheckMs;
            if (m_mediaBackend)
                m_mediaBackend->setIceServers({}, QString(), QString());
        } else {
            qCInfo(lcCalls) << "TURN fetch failed category=" << category;
            if (m_mediaBackend)
                m_mediaBackend->setIceServers({}, {}, {});
        }
        startPendingMedia();
        return;
    }
    if (uris.isEmpty()) {
        qCInfo(lcCalls) << "no TURN server configured on the homeserver; "
                           "calls use direct candidates only";
    }
    m_turnUris = uris.mid(0, 16);
    m_turnUsername = username.left(1024);
    m_turnPassword = password.left(1024);
    m_turnExpiryMs = QDateTime::currentMSecsSinceEpoch()
        + qBound<qint64>(qint64(60), ttlSeconds, qint64(86400)) * 1000;
    if (m_mediaBackend)
        m_mediaBackend->setIceServers(m_turnUris, m_turnUsername,
                                      m_turnPassword);
    startPendingMedia();
}

void CallController::startPendingMedia()
{
    m_turnWaitTimer.stop();
    if (!sessionLive() || !m_session.mediaWaitingForTurn || !m_mediaBackend)
        return;
    const QPointer<CallMediaBackend> backend = m_mediaBackend;
    const quint64 accountGeneration = m_accountGeneration;
    const quint64 callGeneration = m_session.callGeneration;
    const auto current = [this, backend, accountGeneration, callGeneration] {
        return !backend.isNull() && m_mediaBackend == backend
            && sessionLive() && m_accountGeneration == accountGeneration
            && m_session.callGeneration == callGeneration;
    };
    m_session.mediaWaitingForTurn = false;
    if (m_turnOp != 0)
        backend->setIceServers({}, {}, {});
    const QString callId = m_session.callId;
    if (m_session.direction == Direction::Inbound
        && m_session.ringDeadlineMs > 0) {
        const qint64 remaining =
            m_session.ringDeadlineMs - QDateTime::currentMSecsSinceEpoch();
        if (remaining <= 0) {
            endSession(EndReason::InviteTimeout);
            return;
        }
        armLifetimeTimer(qMin<qint64>(kMediaProductionTimeoutMs, remaining));
    } else {
        armLifetimeTimer(kMediaProductionTimeoutMs);
    }
    backend->prepareCall(callId, m_session.video,
                         m_session.video && m_session.cameraOnAnswer);
    if (!current())
        return;
    m_cameraOn = m_session.video && m_session.cameraOnAnswer;
    Q_EMIT videoStateChanged();
    if (!current())
        return;
    if (m_session.direction == Direction::Outbound) {
        backend->createOffer(callId);
    } else {
        const QString offer = std::exchange(m_session.pendingRemoteOffer, {});
        backend->createAnswer(callId, offer);
    }
    if (!current())
        return;
    applyAudioStateToBackend();
    const QVariantList early = std::exchange(m_session.earlyRemoteCandidates, {});
    for (const QVariant &value : early) {
        const QVariantMap entry = value.toMap();
        backend->addRemoteCandidate(
            callId, entry.value(QStringLiteral("candidate")).toString(),
            entry.value(QStringLiteral("sdpMid")).toString(),
            entry.value(QStringLiteral("sdpMLineIndex"), 0).toInt());
    }
}

void CallController::onRemoteCandidates(const QString &roomId,
                                        const QString &callId,
                                        const QString &partyId,
                                        const QString &sender, bool own,
                                        const QVariantList &candidates)
{
    if (own)
        return;
    if (m_pendingInvite.active && m_mediaBackend) {
        const CallSignal &pending = m_pendingInvite.signal;
        if (roomId == pending.roomId && callId == pending.callId
            && !sender.isEmpty() && sender == pending.sender
            && (pending.partyId.isEmpty()
                || partyId == pending.partyId)) {
            for (const QVariant &value : candidates) {
                if (m_pendingInvite.earlyCandidates.size() >= 64)
                    break;
                m_pendingInvite.earlyCandidates.append(value);
            }
            return;
        }
    }
    if (!sessionLive() || !m_mediaBackend || m_session.rtc
        || roomId != m_session.roomId || callId != m_session.callId)
        return;
    // Call and party IDs are room-visible. Only the bound peer may direct
    // connectivity checks, including before their answering device is known.
    if (m_session.remoteUserId.isEmpty() || sender != m_session.remoteUserId)
        return;
    if (!m_session.remotePartyId.isEmpty()
        && partyId != m_session.remotePartyId)
        return;
    if (m_session.mediaWaitingForTurn
        || (m_session.direction == Direction::Inbound
            && m_state == State::Ringing && !m_session.answerPending)) {
        for (const QVariant &value : candidates) {
            if (m_session.earlyRemoteCandidates.size() >= 64)
                break;
            m_session.earlyRemoteCandidates.append(value);
        }
        return;
    }
    for (const QVariant &value : candidates) {
        const QVariantMap entry = value.toMap();
        m_mediaBackend->addRemoteCandidate(
            callId, entry.value(QStringLiteral("candidate")).toString(),
            entry.value(QStringLiteral("sdpMid")).toString(),
            entry.contains(QStringLiteral("sdpMLineIndex"))
                ? entry.value(QStringLiteral("sdpMLineIndex")).toInt()
                : 0);
    }
}

void CallController::onMediaLocalCandidate(const QString &callId,
                                           const QString &candidate,
                                           const QString &sdpMid,
                                           int sdpMLineIndex)
{
    if (!sessionLive() || callId != m_session.callId)
        return;
    if (candidate.trimmed().isEmpty())
        return;
    QVariantMap entry;
    entry.insert(QStringLiteral("candidate"), candidate);
    if (!sdpMid.isEmpty())
        entry.insert(QStringLiteral("sdpMid"), sdpMid);
    entry.insert(QStringLiteral("sdpMLineIndex"), sdpMLineIndex);
    m_pendingLocalCandidates.append(entry);
    while (m_pendingLocalCandidates.size() > 64)
        m_pendingLocalCandidates.removeFirst();
    if (!m_candidateFlushTimer.isActive())
        m_candidateFlushTimer.start();
}

void CallController::onMediaGatheringComplete(const QString &callId)
{
    if (!sessionLive() || callId != m_session.callId)
        return;
    m_gatheringComplete = true;
    m_candidateFlushTimer.stop();
    flushLocalCandidates();
}

void CallController::flushLocalCandidates()
{
    if (!m_client || !sessionLive())
        return;
    if (m_gatheringComplete) {
        QVariantMap end;
        end.insert(QStringLiteral("candidate"), QString());
        m_pendingLocalCandidates.append(end);
        m_gatheringComplete = false;
    }
    if (m_pendingLocalCandidates.isEmpty())
        return;
    constexpr int kMaxPerEvent = 32;
    while (!m_pendingLocalCandidates.isEmpty()) {
        const QVariantList chunk = m_pendingLocalCandidates.mid(0, kMaxPerEvent);
        m_pendingLocalCandidates =
            m_pendingLocalCandidates.mid(chunk.size());
        trackOp(m_client->callCandidates(m_session.roomId, m_session.callId,
                                         m_session.ourPartyId, chunk),
                m_session.callId);
    }
}

void CallController::setOwnUserId(const QString &userId)
{
    m_ownUserId = userId;
}

QString CallController::activeRoomId() const
{
    return sessionLive() ? m_session.roomId : QString();
}

QString CallController::activeCallId() const
{
    return sessionLive() ? m_session.callId : QString();
}

QString CallController::activeSenderId() const
{
    return sessionLive() ? m_session.senderId : QString();
}

QString CallController::callerDisplayName() const
{
    const QString sender = activeSenderId();
    if (sender.isEmpty())
        return {};
    return callerNameIn(m_client, m_session.roomId, sender);
}

QString CallController::remoteUserId() const
{
    if (sessionLive() && !m_session.remoteUserId.isEmpty())
        return m_session.remoteUserId;
    return activeSenderId();
}

QString CallController::remoteDisplayName() const
{
    const QString remote = remoteUserId();
    if (remote.isEmpty())
        return {};
    return callerNameIn(m_client, m_session.roomId, remote);
}

QString CallController::callerNameIn(const MatrixClient *client,
                                     const QString &roomId,
                                     const QString &userId)
{
    if (!client || userId.isEmpty())
        return presentableCallerName(userId, QString());
    QString name = client->displayNameFor(roomId, userId);
    if (name.isEmpty() || name == userId) {
        // The DM's members may not be loaded yet; its own name is the peer's.
        const RoomInfo dm = client->roomInfo(roomId);
        if (dm.isDirect && dm.nameResolved && dm.directUserId == userId
            && dm.directUserIds.size() <= 1)
            name = dm.name;
    }
    // Another member showing the same name is someone the card could be
    // mistaken for. Compared as DISPLAYED: "Alice" plus an invisible mark
    // renders as "Alice", so the raw strings must not decide.
    // NFKC as well, so "Zoë" typed as one code point and as "e" plus a
    // combining diaeresis, or a compatibility variant, is the same name.
    const auto collisionKey = [](const QString &displayName) {
        return sanitizedCallerName(displayName)
            .normalized(QString::NormalizationForm_KC);
    };
    bool ambiguous = false;
    const QString wanted = collisionKey(name);
    if (!wanted.isEmpty() && wanted != userId) {
        const RoomInfo room = client->roomInfo(roomId);
        for (auto it = room.members.cbegin(); it != room.members.cend(); ++it) {
            if (it.key() != userId
                && collisionKey(it->displayName)
                        .compare(wanted, Qt::CaseInsensitive)
                    == 0) {
                ambiguous = true;
                break;
            }
        }
    }
    return presentableCallerName(userId, name, ambiguous);
}

QString CallController::sanitizedCallerName(const QString &displayName)
{
    return matrix::presentable_name::sanitized(displayName);
}

QString CallController::presentableCallerName(const QString &userId,
                                              const QString &displayName,
                                              bool ambiguous)
{
    return matrix::presentable_name::presentable(userId, displayName,
                                                 ambiguous);
}

bool CallController::sessionLive() const
{
    if (m_endingSession)
        return false;
    switch (m_state) {
    case State::Inviting:
    case State::Ringing:
    case State::Connecting:
    case State::Active:
        return true;
    case State::Idle:
    case State::Ended:
        return false;
    }
    return false;
}

bool CallController::placeCall(const QString &roomId, const QString &invitee,
                               bool video)
{
    m_lastRefusal.clear();
    if (m_endingSession) {
        m_lastRefusal = QStringLiteral("call_in_progress");
        return false;
    }
    if (m_client && m_client->networkRouteActive()) {
        // A routed account does not call: the media would leave directly
        // (docs/network-profiles.md). CallControllerTest pins this token.
        m_lastRefusal = QStringLiteral("network_route");
        return false;
    }
    if (!m_mediaBackend) {
        m_lastRefusal = QStringLiteral("no_media_backend");
        return false;
    }
    if (!m_client || !m_client->supportsCallSignaling()) {
        m_lastRefusal = QStringLiteral("unsupported_backend");
        return false;
    }
    if (roomId.isEmpty()) {
        m_lastRefusal = QStringLiteral("invalid_arguments");
        return false;
    }
    if (sessionLive()) {
        m_lastRefusal = QStringLiteral("call_in_progress");
        return false;
    }
    if (video && !m_mediaBackend->supportsVideo()) {
        m_lastRefusal = QStringLiteral("no_video_engine");
        return false;
    }
    Session session;
    session.roomId = roomId;
    session.callId = freshPartyId() + freshPartyId();
    session.ourPartyId = freshPartyId();
    session.direction = Direction::Outbound;
    session.lifetimeMs = 60000;
    session.video = video;
    session.cameraOnAnswer = video;
    m_cameraOn = video;
    session.offerPending = true;
    session.mediaWaitingForTurn = true;
    session.invitee = invitee;
    session.remoteUserId = invitee;
    if (!installSession(session, State::Inviting))
        return true;
    requestTurnServersIfStale();
    armLifetimeTimer(kMediaProductionTimeoutMs);
    if (m_turnOp != 0)
        m_turnWaitTimer.start();
    else
        startPendingMedia();
    return true;
}

bool CallController::answer(bool camera)
{
    m_lastRefusal.clear();
    if (m_endingSession) {
        m_lastRefusal = QStringLiteral("call_in_progress");
        return false;
    }
    if (m_state != State::Ringing) {
        m_lastRefusal = QStringLiteral("not_ringing");
        return false;
    }
    if (m_session.answerPending || m_pendingAnswer.active) {
        m_lastRefusal = QStringLiteral("call_in_progress");
        return false;
    }
    if (m_client && m_client->networkRouteActive()) {
        m_lastRefusal = QStringLiteral("network_route");
        return false;
    }
    if (!m_mediaBackend) {
        m_lastRefusal = QStringLiteral("no_media_backend");
        return false;
    }
    if (m_session.rtc) {
        m_lastRefusal = QStringLiteral("rtc_unsupported");
        return false;
    }
    if (!m_client) {
        m_lastRefusal = QStringLiteral("unsupported_backend");
        return false;
    }
    const QString offer =
        m_client->takeCallSessionDescription(m_session.inviteEventId);
    if (offer.trimmed().isEmpty()) {
        m_lastRefusal = QStringLiteral("no_remote_offer");
        return false;
    }
    m_pendingAnswer = PendingAnswer();
    m_pendingAnswer.active = true;
    m_pendingAnswer.camera = camera;
    m_pendingAnswer.offer = offer;
    m_answerRoom = m_session.roomId;
    m_answerCallId = m_session.callId;
    m_answerOp = 0;
    const quint64 op = m_client->requestRoomMembers(m_answerRoom);
    if (op == 0) {
        m_pendingAnswer = PendingAnswer();
        m_answerRoom.clear();
        m_answerCallId.clear();
        m_lastRefusal = QStringLiteral("membership_unverified");
        endSession(EndReason::SessionLost);
        return false;
    }
    m_answerOp = op;
    if (!m_pendingAnswer.active)
        return m_session.answerPending;
    return true;
}

void CallController::beginAnswer(bool camera, const QString &remoteOffer)
{
    if (!sessionLive() || m_state != State::Ringing || !m_client)
        return;
    if (remoteOffer.trimmed().isEmpty()) {
        m_lastRefusal = QStringLiteral("no_remote_offer");
        return;
    }
    const qint64 remaining =
        m_session.ringDeadlineMs - QDateTime::currentMSecsSinceEpoch();
    if (remaining <= 0) {
        m_lastRefusal = QStringLiteral("membership_not_two");
        endSession(EndReason::InviteTimeout);
        return;
    }
    m_session.cameraOnAnswer = camera && m_session.video;
    m_session.answerPending = true;
    m_answerMembershipStale = false;
    m_heldAnswerSdp.clear();
    m_session.mediaWaitingForTurn = true;
    m_session.pendingRemoteOffer = remoteOffer;
    requestTurnServersIfStale();
    armLifetimeTimer(qMin<qint64>(kMediaProductionTimeoutMs, remaining));
    if (m_turnOp != 0)
        m_turnWaitTimer.start();
    else
        startPendingMedia();
}

bool CallController::placeCallWithOffer(const QString &roomId,
                                        const QString &offerSdp,
                                        qint64 lifetimeMs,
                                        const QString &invitee)
{
    m_lastRefusal.clear();
    if (m_endingSession) {
        m_lastRefusal = QStringLiteral("call_in_progress");
        return false;
    }
    if (m_client && m_client->networkRouteActive()) {
        m_lastRefusal = QStringLiteral("network_route");
        return false;
    }
    if (!m_client || !m_client->supportsCallSignaling()) {
        m_lastRefusal = QStringLiteral("unsupported_backend");
        return false;
    }
    if (roomId.isEmpty() || offerSdp.trimmed().isEmpty()) {
        m_lastRefusal = QStringLiteral("invalid_arguments");
        return false;
    }
    if (sessionLive()) {
        m_lastRefusal = QStringLiteral("call_in_progress");
        return false;
    }
    const qint64 lifetime =
        qBound(kMinLifetimeMs, lifetimeMs, kMaxLifetimeMs);
    Session session;
    session.roomId = roomId;
    session.callId = freshPartyId() + freshPartyId();
    session.ourPartyId = freshPartyId();
    session.direction = Direction::Outbound;
    session.lifetimeMs = lifetime;
    session.invitee = invitee;
    session.remoteUserId = invitee;
    const quint64 opId = m_client->callInvite(
        roomId, session.callId, session.ourPartyId, QStringLiteral("offer"),
        offerSdp, static_cast<quint64>(lifetime), invitee);
    if (opId == 0) {
        m_lastRefusal = QStringLiteral("dispatch_failed");
        return false;
    }
    trackOp(opId, session.callId);
    session.inviteDispatched = true;
    if (!installSession(session, State::Inviting))
        return true;
    armLifetimeTimer(lifetime);
    qCInfo(lcCalls) << "outbound call invite dispatched call_id="
                    << m_session.callId;
    return true;
}

bool CallController::rejectIncoming()
{
    if (m_endingSession || m_state != State::Ringing || !m_client)
        return false;
    if (m_session.rtc) {
        trackOp(m_client->callRtcDecline(m_session.roomId,
                                         m_session.inviteEventId),
                m_session.callId);
    } else {
        trackOp(m_client->callReject(m_session.roomId, m_session.callId,
                                     m_session.ourPartyId),
                m_session.callId);
    }
    endSession(EndReason::LocalReject);
    return true;
}

void CallController::noteAnsweredByOtherLane(const QString &roomId)
{
    if (m_endingSession || m_state != State::Ringing || roomId.isEmpty())
        return;
    if (m_session.roomId != roomId)
        return;
    qCInfo(lcCalls) << "ring cleared: answered through the MatrixRTC lane";
    endSession(EndReason::AnsweredElsewhere);
}

bool CallController::hangup()
{
    if (m_endingSession || !m_client || !sessionLive())
        return false;
    const bool answerable = m_session.direction == Direction::Outbound
        || m_state == State::Connecting || m_state == State::Active;
    if (!answerable)
        return false;
    const bool announced = m_session.inviteDispatched
        || m_session.direction == Direction::Inbound;
    if (announced) {
        trackOp(m_client->callHangup(m_session.roomId, m_session.callId,
                                     m_session.ourPartyId,
                                     QStringLiteral("user_hangup")),
                m_session.callId);
    }
    endSession(EndReason::LocalHangup);
    return true;
}

void CallController::setBacklogSuppressed(bool suppressed)
{
    const bool lowered = m_backlogSuppressed && !suppressed;
    m_backlogSuppressed = suppressed;
    if (!lowered)
        return;
    if (m_state != State::Ringing
        || m_session.direction != Direction::Inbound
        || m_session.announcedLive || m_session.answerPending)
        return;
    const qint64 remaining = m_session.ringDeadlineMs
        - QDateTime::currentMSecsSinceEpoch();
    if (remaining <= 0)
        return;
    m_session.announcedLive = true;
    qCInfo(lcCalls) << "ring announced once the initial sync finished";
    Q_EMIT incomingCallStarted(m_session.roomId, m_session.callId,
                               m_session.senderId, remaining);
}

void CallController::setSenderIgnoredCheck(
    std::function<bool(const QString &)> check)
{
    m_senderIgnoredCheck = std::move(check);
}

void CallController::setRoomMutedCheck(
    std::function<bool(const QString &)> check)
{
    m_roomMutedCheck = std::move(check);
}

void CallController::setRingPolicyCheck(
    std::function<bool(const QString &roomId)> check)
{
    m_ringPolicyCheck = std::move(check);
}

void CallController::noteRtcSession(const QString &roomId,
                                    qint64 ownMembershipJoinedAtMs,
                                    int memberCount)
{
    if (m_state != State::Ringing || !m_session.rtc || roomId.isEmpty()
        || roomId != m_session.roomId)
        return;
    const bool answeredElsewhere = ownMembershipJoinedAtMs > 0
        && ownMembershipJoinedAtMs
            >= m_session.ringStartedAtMs - kOwnMembershipSkewMs;
    if (answeredElsewhere) {
        qCInfo(lcCalls) << "ring cleared: answered on another of our devices";
        endSession(EndReason::AnsweredElsewhere);
        return;
    }
    if (memberCount < 0)
        return;
    if (memberCount > 0) {
        m_session.rtcSessionSeen = true;
        return;
    }
    if (!m_session.rtcSessionSeen)
        return;
    qCInfo(lcCalls) << "ring cleared: the call ended before it was answered";
    endSession(EndReason::RemoteHangup);
}

bool CallController::shouldRing() const
{
    if (m_state != State::Ringing)
        return false;
    if (m_backlogSuppressed)
        return false;
    if (m_senderIgnoredCheck && m_senderIgnoredCheck(m_session.senderId))
        return false;
    if (m_roomMutedCheck && m_roomMutedCheck(m_session.roomId))
        return false;
    if (m_ringPolicyCheck && !m_ringPolicyCheck(m_session.roomId))
        return false;
    return true;
}

bool CallController::noticeAllowed(const QString &roomId,
                                   const QString &senderId) const
{
    if (m_backlogSuppressed || roomId.isEmpty())
        return false;
    if (m_senderIgnoredCheck && m_senderIgnoredCheck(senderId))
        return false;
    if (m_roomMutedCheck && m_roomMutedCheck(roomId))
        return false;
    if (m_ringPolicyCheck && !m_ringPolicyCheck(roomId))
        return false;
    return true;
}

void CallController::onCallSignal(const CallSignal &signal)
{
    // Arrival order decides meaning, so nothing may overtake a queued signal
    // or a teardown it arrived during.
    if (m_endingSession || m_dispatchingDeferredSignals
        || !m_deferredSignals.isEmpty()) {
        deferSignal(signal);
        return;
    }
    handleCallSignal(signal);
}

void CallController::handleCallSignal(const CallSignal &signal)
{
    switch (signal.kind) {
    case CallSignal::Kind::Invite:          handleInvite(signal); break;
    case CallSignal::Kind::Answer:          handleAnswer(signal); break;
    case CallSignal::Kind::Hangup:          handleHangup(signal); break;
    case CallSignal::Kind::Reject:          handleReject(signal); break;
    case CallSignal::Kind::SelectAnswer:    handleSelectAnswer(signal); break;
    case CallSignal::Kind::RtcNotification: handleRtcNotification(signal); break;
    case CallSignal::Kind::RtcDecline:      handleRtcDecline(signal); break;
    case CallSignal::Kind::Negotiate:       handleNegotiate(signal); break;
    case CallSignal::Kind::StreamMetadata:  handleStreamMetadata(signal); break;
    }
}

void CallController::onCallSendFinished(quint64 opId, bool ok,
                                        const QString &category,
                                        const QString &callId,
                                        const QString &eventId)
{
    Q_UNUSED(callId);
    const auto it = m_pendingOps.constFind(opId);
    if (it == m_pendingOps.constEnd())
        return;
    const QString opCallId = it.value();
    m_pendingOps.erase(it);
    m_pendingOpOrder.removeOne(opId);
    const bool forLiveSession =
        sessionLive() && opCallId == m_session.callId;
    const bool answerOp =
        forLiveSession && m_session.answerSendOpId == opId;
    if (answerOp)
        m_session.answerSendOpId = 0;
    if (ok) {
        if (forLiveSession && m_state == State::Inviting
            && m_session.inviteEventId.isEmpty())
            m_session.inviteEventId = eventId;
        return;
    }
    qCWarning(lcCalls) << "call signaling send failed category=" << category;
    if (!forLiveSession)
        return;
    const quint64 accountGeneration = m_accountGeneration;
    const quint64 callGeneration = m_session.callGeneration;
    const QString endedCallId = m_session.callId;
    const bool inviting = m_state == State::Inviting;
    Q_EMIT sendFailed(category);
    // An observer may have ended this call or started a replacement.
    if (!sessionLive() || m_accountGeneration != accountGeneration
        || m_session.callGeneration != callGeneration
        || m_session.callId != endedCallId)
        return;
    if (answerOp || inviting)
        endSession(EndReason::SendFailed);
}

void CallController::onLoggedOut()
{
    const bool ending = m_endingSession;
    m_pendingInvite.active = false;
    m_pendingInvite.earlyCandidates.clear();
    m_pendingAnswer = PendingAnswer();
    m_membershipTimer.stop();
    m_membershipRoom.clear();
    m_membershipOp = 0;
    m_answerRoom.clear();
    m_answerCallId.clear();
    m_answerOp = 0;
    m_checkOp = 0;
    m_checkRoom.clear();
    m_checkCaller.clear();
    m_checkForAnswer = false;
    m_answerMembershipStale = false;
    m_heldAnswerSdp.clear();
    m_membershipRevision = 0;
    m_membership = MembershipSnapshot();
    m_pendingOps.clear();
    m_pendingOpOrder.clear();
    m_busyRejectsThisSession = 0;
    m_autoRejectedCalls.clear();
    m_lifetimeTimer.stop();
    m_candidateFlushTimer.stop();
    m_pendingLocalCandidates.clear();
    m_gatheringComplete = false;
    m_turnOp = 0;
    m_turnExpiryMs = 0;
    m_turnUris.clear();
    m_turnUsername.clear();
    m_turnPassword.clear();
    m_deferredSignals.clear();
    if (m_mediaBackend)
        m_mediaBackend->setIceServers({}, {}, {});
    resetAudioIntent();
    m_resumeProbeId = 0;
    if (!ending) {
        if (sessionLive())
            endSession(EndReason::SessionLost);
        else {
            m_session = Session();
            setEndReason(EndReason::None);
            setState(State::Idle);
        }
    }
    ++m_accountGeneration;
    m_recentEnded.clear();
    m_recentNotices.clear();
}

void CallController::sendAutoReject(const QString &roomId, const QString &callId,
                                    bool countTowardBusyCap)
{
    if (!m_client)
        return;
    if (countTowardBusyCap
        && m_busyRejectsThisSession >= kMaxBusyRejectsPerSession)
        return;
    const QString key = roomId + u'\x1f' + callId;
    if (m_autoRejectedCalls.contains(key))
        return;
    m_autoRejectedCalls.insert(key);
    if (countTowardBusyCap)
        ++m_busyRejectsThisSession;
    trackOp(m_client->callReject(roomId, callId, freshPartyId()), callId);
}

void CallController::handleInvite(const CallSignal &signal)
{
    if (signal.own)
        return;
    if (recentlyEnded(signal.callId))
        return;
    // An ignored sender gets nothing from us, not even a reject: any outbound
    // event would confirm we are online (see
    // NotificationManager::senderIsIgnored).
    if (m_senderIgnoredCheck && m_senderIgnoredCheck(signal.sender))
        return;
    if (m_pendingInvite.active)
        return;
    if (sessionLive() && signal.roomId == m_session.roomId
        && signal.callId == m_session.callId)
        return;
    if (m_state == State::Ringing && m_session.rtc
        && signal.roomId == m_session.roomId
        && !signal.sender.isEmpty() && signal.sender == m_session.senderId)
        return;
    const QString ownUser = ownUserId();
    if (!signal.invitee.isEmpty() && !ownUser.isEmpty()
        && signal.invitee != ownUser)
        return;
    const qint64 remaining = remainingInviteMs(
        signal.originServerTs, 0, signal.lifetimeMs);
    if (remaining <= 0) {
        return;
    }
    if (sessionLive()) {
        const bool glareCandidate =
            m_state == State::Inviting && m_session.roomId == signal.roomId
            && (m_session.invitee.isEmpty()
                || signal.sender == m_session.invitee);
        if (!glareCandidate) {
            sendAutoReject(signal.roomId, signal.callId, true);
            return;
        }
    }
    // A summary that counts more or fewer than two joined members is
    // conclusive. Everything else needs the current joined identities; the
    // member map is a display cache and cannot admit the call.
    const RoomInfo room =
        m_client ? m_client->roomInfo(signal.roomId) : RoomInfo();
    if (room.joinedMemberCount > 0 && room.joinedMemberCount != 2)
        return;
    requestIncomingMembership(signal, remaining);
}

void CallController::requestIncomingMembership(const CallSignal &signal,
                                               qint64 remainingMs)
{
    if (!m_client)
        return;
    m_pendingInvite.active = true;
    m_pendingInvite.signal = signal;
    m_pendingInvite.deadlineMs =
        QDateTime::currentMSecsSinceEpoch() + remainingMs;
    m_pendingInvite.earlyCandidates.clear();
    m_membershipRoom = signal.roomId;
    m_membershipOp = 0;
    m_membership = MembershipSnapshot();
    m_membershipTimer.start(static_cast<int>(
        qBound<qint64>(1, remainingMs, kMaxLifetimeMs)));
    const quint64 op = m_client->requestRoomMembers(signal.roomId);
    if (op == 0) {
        cancelPendingInvite();
        return;
    }
    m_membershipOp = op;
}

void CallController::onMembershipRefreshTimeout()
{
    m_pendingInvite.active = false;
    m_pendingInvite.earlyCandidates.clear();
}

void CallController::onRoomMembersReceived(quint64 opId, const QString &roomId,
                                           const QVariantMap &snapshot)
{
    const QString rosterRoom = roomId;
    if (m_pendingAnswer.active && rosterRoom == m_answerRoom
        && (m_answerOp == 0 || opId == m_answerOp)) {
        MembershipSnapshot parsed;
        const RosterAnswer answer = readRoster(snapshot, parsed);
        if (answer == RosterAnswer::Incomplete)
            return;
        const QString answerCallId = m_answerCallId;
        const bool camera = m_pendingAnswer.camera;
        const QString offer = m_pendingAnswer.offer;
        m_pendingAnswer = PendingAnswer();
        m_answerRoom.clear();
        m_answerCallId.clear();
        m_answerOp = 0;
        if (answer == RosterAnswer::Complete)
            m_membership = parsed;
        if (m_senderIgnoredCheck
            && m_senderIgnoredCheck(m_session.senderId)) {
            m_lastRefusal = QStringLiteral("ignored_sender");
            endSession(EndReason::SessionLost);
            return;
        }
        const bool current = answer == RosterAnswer::Complete
            && m_session.roomId == rosterRoom
            && !answerCallId.isEmpty()
            && m_session.callId == answerCallId
            && rosterIsExactlyTwo(m_session.senderId);
        const qint64 remaining =
            m_session.ringDeadlineMs - QDateTime::currentMSecsSinceEpoch();
        if (!current || remaining <= 0) {
            m_lastRefusal = QStringLiteral("membership_not_two");
            endSession(remaining <= 0 ? EndReason::InviteTimeout
                                      : EndReason::SessionLost);
            return;
        }
        beginAnswer(camera, offer);
        return;
    }
    MembershipSnapshot observed;
    if (readRoster(snapshot, observed) == RosterAnswer::Complete) {
        const bool forPending = m_pendingInvite.active
            && m_pendingInvite.signal.roomId == rosterRoom;
        const bool forRing = sessionLive() && !m_session.rtc
            && m_session.direction == Direction::Inbound
            && m_session.roomId == rosterRoom;
        if (forPending || forRing) {
            const QString expected = forPending
                ? m_pendingInvite.signal.sender : m_session.senderId;
            if (!membershipHasPair(observed, expected)) {
                invalidateRoomMembership(rosterRoom);
                return;
            }
            m_membership = observed;
        }
    }
    if (rosterRoom != m_membershipRoom)
        return;
    if (m_membershipOp != 0 && opId != m_membershipOp)
        return;
    MembershipSnapshot parsed;
    const RosterAnswer status = readRoster(snapshot, parsed);
    if (status == RosterAnswer::Incomplete)
        return;
    if (status == RosterAnswer::Failed) {
        cancelPendingInvite();
        return;
    }
    m_membership = parsed;
    if (!m_pendingInvite.active
        || m_pendingInvite.signal.roomId != rosterRoom)
        return;
    const CallSignal signal = m_pendingInvite.signal;
    const qint64 deadline = m_pendingInvite.deadlineMs;
    QVariantList early =
        std::exchange(m_pendingInvite.earlyCandidates, {});
    cancelPendingInvite();
    const qint64 remaining =
        deadline - QDateTime::currentMSecsSinceEpoch();
    if (remaining <= 0)
        return;
    if (!rosterIsExactlyTwo(signal.sender))
        return;
    if (m_senderIgnoredCheck && m_senderIgnoredCheck(signal.sender))
        return;
    m_pendingInvite.earlyCandidates = early;
    acceptIncomingInvite(signal, remaining);
}

bool CallController::rosterIsExactlyTwo(const QString &sender) const
{
    return membershipHasPair(m_membership, sender);
}

CallController::RosterAnswer
CallController::readRoster(const QVariantMap &snapshot,
                           MembershipSnapshot &out) const
{
    if (!snapshot.value(QStringLiteral("ok")).toBool())
        return RosterAnswer::Failed;
    if (snapshot.value(QStringLiteral("partial")).toBool())
        return RosterAnswer::Incomplete;
    if (snapshot.value(QStringLiteral("truncated")).toBool())
        return RosterAnswer::Failed;
    // A stale store/deferred result or an older bridge without freshness is
    // not a live membership answer.
    if (!snapshot.value(QStringLiteral("current")).toBool())
        return RosterAnswer::Failed;
    MembershipSnapshot parsed;
    const QVariantList rows = snapshot.value(QStringLiteral("members")).toList();
    for (const QVariant &value : rows) {
        const QVariantMap row = value.toMap();
        const QString membership =
            row.value(QStringLiteral("membership")).toString();
        if (membership != QLatin1String("joined")
            && membership != QLatin1String("join"))
            continue;
        ++parsed.joinedCount;
        QString user = row.value(QStringLiteral("user_id")).toString();
        if (user.isEmpty())
            user = row.value(QStringLiteral("userId")).toString();
        parsed.joined.insert(user);
    }
    const int reported =
        snapshot.value(QStringLiteral("joinedCount"), -1).toInt();
    if (reported >= 0 && reported != parsed.joinedCount)
        return RosterAnswer::Failed;
    parsed.valid = true;
    out = parsed;
    return RosterAnswer::Complete;
}

bool CallController::pendingInviteTerminal(const CallSignal &signal) const
{
    if (!m_pendingInvite.active)
        return false;
    const CallSignal &pending = m_pendingInvite.signal;
    if (signal.roomId != pending.roomId
        || signal.callId != pending.callId)
        return false;
    switch (signal.kind) {
    case CallSignal::Kind::Hangup:
    case CallSignal::Kind::Reject:
        return signal.own
            || (!pending.sender.isEmpty()
                && signal.sender == pending.sender);
    case CallSignal::Kind::Answer:
    case CallSignal::Kind::SelectAnswer:
        return signal.own;
    default:
        return false;
    }
}

void CallController::cancelPendingInvite()
{
    m_pendingInvite.active = false;
    m_pendingInvite.earlyCandidates.clear();
    m_membershipTimer.stop();
}

void CallController::settlePendingInvite()
{
    const QString callId = m_pendingInvite.signal.callId;
    cancelPendingInvite();
    rememberEnded(callId);
}

void CallController::invalidateMembership(const QString &roomId)
{
    if (!m_client || roomId.isEmpty())
        return;
    const RoomInfo room = m_client->roomInfo(roomId);
    const bool left = room.membership == RoomInfo::Left
        || room.membership == RoomInfo::Knocked;
    const bool pairInvalid =
        room.joinedMemberCount > 0 && room.joinedMemberCount != 2;
    if (left || pairInvalid)
        invalidateRoomMembership(roomId);
}

void CallController::invalidateRoomMembership(const QString &roomId)
{
    if (roomId.isEmpty())
        return;
    if (m_pendingInvite.active
        && m_pendingInvite.signal.roomId == roomId)
        cancelPendingInvite();
    if (m_pendingAnswer.active && m_answerRoom == roomId)
        m_pendingAnswer = PendingAnswer();
    if (sessionLive() && !m_session.rtc && m_session.roomId == roomId
        && m_session.direction == Direction::Inbound
        && (m_state == State::Ringing || m_state == State::Connecting
            || m_state == State::Active)) {
        m_lastRefusal = QStringLiteral("membership_not_two");
        endSession(EndReason::SessionLost);
    }
}

void CallController::requestCallerMembershipCheck(const QString &roomId,
                                                  const QString &caller,
                                                  bool forAnswer)
{
    if (!m_client || roomId.isEmpty() || caller.isEmpty())
        return;
    const QString ownUser = ownUserId();
    if (ownUser.isEmpty())
        return;
    if (!forAnswer && m_checkOp != 0 && m_checkRoom == roomId
        && m_checkCaller == caller)
        return;
    m_checkOp = 0;
    m_checkRoom = roomId;
    m_checkCaller = caller;
    m_checkRevision = m_membershipRevision;
    m_checkForAnswer = forAnswer;
    const quint64 op = m_client->requestRoomMemberCheck(
        roomId, QStringList{ownUser, caller});
    if (op == 0 || m_checkRoom.isEmpty()) {
        m_checkRoom.clear();
        m_checkCaller.clear();
        m_checkForAnswer = false;
        return;
    }
    m_checkOp = op;
}

void CallController::onRoomMemberCheckFinished(
    quint64 opId, const QString &roomId, const QStringList &members,
    const QStringList &absent)
{
    if (m_checkRoom != roomId)
        return;
    if (m_checkOp != 0 && opId != m_checkOp)
        return;
    const QString caller = m_checkCaller;
    const bool forAnswer = m_checkForAnswer;
    const quint64 revision = m_checkRevision;
    m_checkOp = 0;
    m_checkRoom.clear();
    m_checkCaller.clear();
    m_checkForAnswer = false;
    const QString ownUser = ownUserId();
    const bool valid = !ownUser.isEmpty() && !caller.isEmpty()
        && !absent.contains(ownUser) && !absent.contains(caller)
        && members.contains(ownUser) && members.contains(caller);
    if (!valid) {
        m_answerMembershipStale = false;
        m_heldAnswerSdp.clear();
        invalidateRoomMembership(roomId);
        return;
    }
    if (!forAnswer)
        return;
    if (revision != m_membershipRevision)
        return;
    m_answerMembershipStale = false;
    if (!m_heldAnswerSdp.isEmpty()) {
        const QString sdp = std::exchange(m_heldAnswerSdp, {});
        dispatchAnswer(sdp);
    }
}

bool CallController::membershipHasPair(const MembershipSnapshot &snapshot,
                                       const QString &sender) const
{
    if (!snapshot.valid || snapshot.joinedCount != 2)
        return false;
    const QString ownUser = ownUserId();
    if (ownUser.isEmpty() || !snapshot.joined.contains(ownUser))
        return false;
    return !sender.isEmpty() && snapshot.joined.contains(sender);
}

void CallController::acceptIncomingInvite(const CallSignal &signal,
                                          qint64 remaining)
{
    bool glareAnswer = false;
    bool glareVideo = false;
    if (sessionLive()) {
        if (m_state == State::Inviting && m_session.roomId == signal.roomId
            && (m_session.invitee.isEmpty()
                || signal.sender == m_session.invitee)) {
            if (glareWinner(m_session.callId, signal.callId)
                == signal.callId) {
                if (m_client && m_session.inviteDispatched) {
                    trackOp(m_client->callHangup(
                                m_session.roomId, m_session.callId,
                                m_session.ourPartyId,
                                QStringLiteral("replaced")),
                            m_session.callId);
                }
                glareAnswer = !m_session.invitee.isEmpty();
                glareVideo = m_session.video;
                const quint64 accountGeneration = m_accountGeneration;
                endSession(EndReason::GlareReplaced);
                // A terminal observer may have retired the account while the
                // winner was still uninstalled.
                if (m_accountGeneration != accountGeneration)
                    return;
            } else {
                sendAutoReject(signal.roomId, signal.callId, false);
                return;
            }
        } else {
            sendAutoReject(signal.roomId, signal.callId, true);
            return;
        }
    }
    Session session;
    session.roomId = signal.roomId;
    session.callId = signal.callId;
    session.ourPartyId = freshPartyId();
    session.remotePartyId = signal.partyId;
    session.senderId = signal.sender;
    session.remoteUserId = signal.sender;
    session.inviteEventId = signal.eventId;
    session.invitee = signal.invitee;
    session.direction = Direction::Inbound;
    session.lifetimeMs = signal.lifetimeMs;
    session.announcedLive = !m_backlogSuppressed;
    session.ringDeadlineMs = QDateTime::currentMSecsSinceEpoch() + remaining;
    session.video = signal.hasVideo && videoSupported();
    session.remoteAudioMuted = signal.remoteAudioMuted;
    session.remoteVideoMuted = signal.remoteVideoMuted;
    session.earlyRemoteCandidates =
        std::exchange(m_pendingInvite.earlyCandidates, {});
    m_pendingAnswer = PendingAnswer();
    m_answerRoom.clear();
    m_answerCallId.clear();
    m_answerOp = 0;
    m_membershipRevision = 0;
    m_answerMembershipStale = false;
    m_heldAnswerSdp.clear();
    if (!installSession(session, State::Ringing))
        return;
    const quint64 accountGeneration = m_accountGeneration;
    const quint64 callGeneration = m_session.callGeneration;
    const auto currentSession = [this, accountGeneration, callGeneration] {
        return sessionLive() && m_accountGeneration == accountGeneration
            && m_session.callGeneration == callGeneration;
    };
    Q_EMIT videoStateChanged();
    if (!currentSession())
        return;
    armLifetimeTimer(remaining);
    if (m_client
        && m_client->roomInfo(signal.roomId)
               .members.value(signal.sender).displayName.isEmpty()) {
        m_client->requestRoomMembers(signal.roomId);
        if (!currentSession())
            return;
    }
    if (glareAnswer) {
        qCInfo(lcCalls) << "glare: answering the surviving call";
        if (answer(glareVideo))
            return;
        if (!currentSession())
            return;
    }
    Q_EMIT incomingCallStarted(signal.roomId, signal.callId, signal.sender,
                               remaining);
}

void CallController::handleAnswer(const CallSignal &signal)
{
    if (pendingInviteTerminal(signal)) {
        settlePendingInvite();
        return;
    }
    if (!matchesSession(signal))
        return;
    if (signal.own) {
        if (m_state == State::Ringing
            && signal.partyId != m_session.ourPartyId)
            endSession(EndReason::AnsweredElsewhere);
        return;
    }
    if (m_state != State::Inviting)
        return;
    if (!fromExpectedPeer(signal))
        return;
    if (m_session.remotePartyId.isEmpty()) {
        const quint64 accountGeneration = m_accountGeneration;
        const quint64 callGeneration = m_session.callGeneration;
        const QString callId = m_session.callId;
        const auto currentSession = [this, accountGeneration, callGeneration] {
            return sessionLive() && m_accountGeneration == accountGeneration
                && m_session.callGeneration == callGeneration;
        };
        m_session.remotePartyId = signal.partyId;
        m_session.remoteUserId = signal.sender;
        noteRemoteMetadata(signal);
        if (!currentSession() || m_state != State::Inviting)
            return;
        if (m_session.video && signal.hasDescription && !signal.hasVideo) {
            setCameraOn(false);
            if (!currentSession() || m_state != State::Inviting)
                return;
            m_session.video = false;
            Q_EMIT videoStateChanged();
            if (!currentSession() || m_state != State::Inviting)
                return;
        }
        if (m_client && !m_session.selectAnswerSent) {
            m_session.selectAnswerSent = true;
            trackOp(m_client->callSelectAnswer(
                        m_session.roomId, callId,
                        m_session.ourPartyId, signal.partyId),
                    callId);
        }
        if (!currentSession() || m_state != State::Inviting)
            return;
        armLifetimeTimer(m_mediaConnectionTimeoutMs);
        setState(State::Connecting);
        if (!currentSession() || m_state != State::Connecting)
            return;
        if (m_mediaBackend && m_client) {
            const QString remoteAnswer =
                m_client->takeCallSessionDescription(signal.eventId);
            if (currentSession() && m_state == State::Connecting
                && m_mediaBackend && !remoteAnswer.trimmed().isEmpty())
                m_mediaBackend->setRemoteAnswer(callId, remoteAnswer);
        }
        return;
    }
}

void CallController::noteRemoteMetadata(const CallSignal &signal)
{
    if (!signal.hasStreamMetadata)
        return;
    m_session.remoteAudioMuted = signal.remoteAudioMuted;
    m_session.remoteVideoMuted = signal.remoteVideoMuted;
    Q_EMIT videoStateChanged();
}

void CallController::handleNegotiate(const CallSignal &signal)
{
    if (!matchesSession(signal) || signal.own || !fromExpectedPeer(signal))
        return;
    if ((m_state != State::Connecting && m_state != State::Active)
        || signal.partyId != m_session.remotePartyId)
        return;
    noteRemoteMetadata(signal);
    if (signal.sessionType == QLatin1String("offer") && signal.hasVideo
        && videoSupported() && !m_session.video) {
        m_session.video = true;
        Q_EMIT videoStateChanged();
    }
    if (!m_mediaBackend || !m_client)
        return;
    const QString sdp = m_client->takeCallSessionDescription(signal.eventId);
    if (!sdp.trimmed().isEmpty())
        m_mediaBackend->applyNegotiation(m_session.callId, signal.sessionType,
                                         sdp);
}

void CallController::handleStreamMetadata(const CallSignal &signal)
{
    if (!matchesSession(signal) || signal.own || !fromExpectedPeer(signal))
        return;
    if (!m_session.remotePartyId.isEmpty()
        && signal.partyId != m_session.remotePartyId)
        return;
    noteRemoteMetadata(signal);
}

void CallController::handleHangup(const CallSignal &signal)
{
    if (pendingInviteTerminal(signal)) {
        settlePendingInvite();
        return;
    }
    if (!matchesSession(signal))
        return;
    if (signal.own) {
        if (m_state == State::Ringing
            && signal.partyId != m_session.ourPartyId)
            endSession(EndReason::DeclinedElsewhere);
        return;
    }
    // Only the peer can hang up; otherwise a stranger could end the call or,
    // while ringing, fake a missed call.
    if (!fromExpectedPeer(signal))
        return;
    endSession(EndReason::RemoteHangup);
}

void CallController::handleReject(const CallSignal &signal)
{
    if (pendingInviteTerminal(signal)) {
        settlePendingInvite();
        return;
    }
    if (!matchesSession(signal))
        return;
    if (signal.own) {
        if (m_state == State::Ringing
            && signal.partyId != m_session.ourPartyId)
            endSession(EndReason::DeclinedElsewhere);
        return;
    }
    if (!fromExpectedPeer(signal))
        return;
    if (m_state == State::Inviting)
        endSession(EndReason::RemoteReject);
}

void CallController::handleSelectAnswer(const CallSignal &signal)
{
    if (pendingInviteTerminal(signal)) {
        settlePendingInvite();
        return;
    }
    if (!matchesSession(signal))
        return;
    if (!signal.own && !fromExpectedPeer(signal))
        return;
    if (m_state == State::Ringing
        && signal.selectedPartyId != m_session.ourPartyId)
        endSession(EndReason::AnsweredElsewhere);
}

bool CallController::rtcNotificationRingsUs(const CallSignal &signal) const
{
    if (m_client && !signal.sender.isEmpty()
        && calls::oneToOneDmPeer(m_client->roomInfo(signal.roomId))
            == signal.sender)
        return true;
    if (signal.notificationType != QLatin1String("ring"))
        return false;
    if (signal.mentionsRoom || signal.mentionsMe)
        return true;
    const QString own = ownUserId();
    return !own.isEmpty() && signal.mentionUserIds.contains(own);
}

void CallController::rememberNotice(const QString &eventId)
{
    if (eventId.isEmpty())
        return;
    m_recentNotices.removeOne(eventId);
    m_recentNotices.append(eventId);
    while (m_recentNotices.size() > kRecentNoticesCap)
        m_recentNotices.removeFirst();
}

void CallController::handleRtcNotification(const CallSignal &signal)
{
    if (signal.own)
        return;
    if (recentlyEnded(signal.eventId) || m_recentNotices.contains(signal.eventId))
        return;
    if (m_senderIgnoredCheck && m_senderIgnoredCheck(signal.sender))
        return;
    const qint64 remaining = remainingInviteMs(
        signal.originServerTs, signal.senderTs, signal.lifetimeMs);
    if (remaining <= 0)
        return;
    if (!rtcNotificationRingsUs(signal)) {
        rememberNotice(signal.eventId);
        qCInfo(lcCalls) << "call announcement, not a ring for us type="
                        << (signal.notificationType.isEmpty()
                                ? QStringLiteral("unstated")
                                : signal.notificationType);
        if (sessionLive() && m_session.roomId == signal.roomId)
            return;
        Q_EMIT callStartedNotice(signal.roomId, signal.eventId,
                                 signal.sender, remaining);
        return;
    }
    if (sessionLive()) {
        return;
    }
    Session session;
    session.roomId = signal.roomId;
    session.callId = signal.eventId;
    session.senderId = signal.sender;
    session.inviteEventId = signal.eventId;
    session.direction = Direction::Inbound;
    session.rtc = true;
    session.lifetimeMs = signal.lifetimeMs;
    session.announcedLive = !m_backlogSuppressed;
    session.ringStartedAtMs = signal.originServerTs > 0
        ? signal.originServerTs
        : (signal.senderTs > 0 ? signal.senderTs
                               : QDateTime::currentMSecsSinceEpoch());
    session.ringDeadlineMs = QDateTime::currentMSecsSinceEpoch() + remaining;
    if (!installSession(session, State::Ringing))
        return;
    armLifetimeTimer(remaining);
    Q_EMIT incomingCallStarted(signal.roomId, session.callId, signal.sender,
                               remaining);
}

void CallController::handleRtcDecline(const CallSignal &signal)
{
    if (!signal.own)
        return;
    if (m_state == State::Ringing && m_session.rtc
        && signal.targetEventId == m_session.inviteEventId)
        endSession(EndReason::DeclinedElsewhere);
}

void CallController::onMediaOfferReady(const QString &callId,
                                       const QString &sdp)
{
    if (!sessionLive() || m_state != State::Inviting
        || callId != m_session.callId || !m_session.offerPending)
        return;
    m_session.offerPending = false;
    if (!m_client || sdp.trimmed().isEmpty()) {
        endSession(EndReason::MediaFailed);
        return;
    }
    const quint64 opId = m_client->callInvite(
        m_session.roomId, m_session.callId, m_session.ourPartyId,
        QStringLiteral("offer"), sdp,
        static_cast<quint64>(m_session.lifetimeMs), m_session.invitee,
        streamMetadataJson());
    if (opId == 0) {
        endSession(EndReason::SendFailed);
        return;
    }
    trackOp(opId, m_session.callId);
    m_session.inviteDispatched = true;
    armLifetimeTimer(m_session.lifetimeMs);
}

void CallController::onMediaAnswerReady(const QString &callId,
                                        const QString &sdp)
{
    if (m_state != State::Ringing || callId != m_session.callId
        || !m_session.answerPending)
        return;
    if (m_session.ringDeadlineMs > 0
        && QDateTime::currentMSecsSinceEpoch() >= m_session.ringDeadlineMs) {
        endSession(EndReason::InviteTimeout);
        return;
    }
    if (m_answerMembershipStale) {
        m_heldAnswerSdp = sdp;
        return;
    }
    dispatchAnswer(sdp);
}

void CallController::dispatchAnswer(const QString &sdp)
{
    if (m_state != State::Ringing || !m_session.answerPending)
        return;
    if (m_session.ringDeadlineMs > 0
        && QDateTime::currentMSecsSinceEpoch() >= m_session.ringDeadlineMs) {
        m_heldAnswerSdp.clear();
        endSession(EndReason::InviteTimeout);
        return;
    }
    m_heldAnswerSdp.clear();
    m_session.answerPending = false;
    if (!m_client || sdp.trimmed().isEmpty()) {
        endSession(EndReason::MediaFailed);
        return;
    }
    const quint64 opId = m_client->callAnswer(
        m_session.roomId, m_session.callId, m_session.ourPartyId,
        QStringLiteral("answer"), sdp, streamMetadataJson());
    if (opId == 0) {
        endSession(EndReason::SendFailed);
        return;
    }
    m_session.answerSendOpId = opId;
    trackOp(opId, m_session.callId);
    armLifetimeTimer(m_mediaConnectionTimeoutMs);
    setState(State::Connecting);
}

void CallController::onMediaConnected(const QString &callId)
{
    if (!sessionLive() || m_session.rtc || m_state != State::Connecting
        || callId != m_session.callId)
        return;
    // A pre-wake connection-state callback carries no probe id, so it cannot
    // complete a call while the resume probe is still pending.
    if (m_resumeProbeId != 0)
        return;
    if (disconnectDeadlineReached()) {
        onMediaFailed(callId, QStringLiteral("media_connection"));
        return;
    }
    const quint64 accountGeneration = m_session.accountGeneration;
    const quint64 callGeneration = m_session.callGeneration;
    m_lifetimeTimer.stop();
    clearDisconnectDeadline();
    if (!sessionLive() || m_state != State::Connecting
        || callId != m_session.callId
        || m_session.accountGeneration != accountGeneration
        || m_session.callGeneration != callGeneration)
        return;
    m_session.reachedActive = true;
    setState(State::Active);
    if (!sessionLive() || m_state != State::Active
        || m_session.accountGeneration != accountGeneration
        || m_session.callGeneration != callGeneration)
        return;
    applyAudioStateToBackend();
}

void CallController::onMediaNegotiationReady(const QString &callId,
                                             const QString &type,
                                             const QString &sdp)
{
    if (!sessionLive() || callId != m_session.callId || !m_client
        || m_session.rtc || sdp.trimmed().isEmpty())
        return;
    trackOp(m_client->callNegotiate(m_session.roomId, m_session.callId,
                                    m_session.ourPartyId, type, sdp,
                                    kNegotiateLifetimeMs, streamMetadataJson()),
            m_session.callId);
}

void CallController::onRemoteVideoChanged(const QString &callId, bool receiving)
{
    if (!sessionLive() || callId != m_session.callId
        || m_session.remoteVideoReceiving == receiving)
        return;
    m_session.remoteVideoReceiving = receiving;
    Q_EMIT videoStateChanged();
}

void CallController::onCameraFailed(const QString &callId,
                                    const QString &category)
{
    if (!sessionLive() || callId != m_session.callId)
        return;
    const bool changed = m_cameraOn;
    m_cameraOn = false;
    if (changed)
        Q_EMIT videoStateChanged();
    Q_EMIT cameraFailed(category);
    publishStreamMetadata();
}

void CallController::onMediaFailed(const QString &callId,
                                   const QString &category)
{
    if (!sessionLive() || callId != m_session.callId)
        return;
    const bool announced = m_session.inviteDispatched
        || m_state == State::Connecting || m_state == State::Active
        || (m_state == State::Ringing && m_session.answerPending);
    if (announced && m_client && !m_session.rtc) {
        trackOp(m_client->callHangup(m_session.roomId, m_session.callId,
                                     m_session.ourPartyId,
                                     QStringLiteral("user_media_failed")),
                m_session.callId);
    }
    const bool wasActive = m_state == State::Active;
    endSession(EndReason::MediaFailed);
    Q_EMIT mediaFailureEnded(category, wasActive);
}

QString CallController::mediaFailureNotice(const QString &category,
                                           bool wasActive)
{
    const bool lostConnection = category == QLatin1String("media_connection")
        || category == QLatin1String("media_receive")
        || category == QLatin1String("connection_timeout");
    if (wasActive) {
        return lostConnection
            ? tr("The call ended because the connection was lost.")
            : tr("The call ended because its audio or video stopped working.");
    }
    return lostConnection
        ? tr("The call could not connect.")
        : tr("The call ended because its audio or video could not be set up.");
}

bool CallController::matchesSession(const CallSignal &signal) const
{
    return sessionLive() && !m_session.rtc
        && signal.roomId == m_session.roomId
        && signal.callId == m_session.callId;
}

bool CallController::fromExpectedPeer(const CallSignal &signal) const
{
    // (room, call_id) identifies the call, not who may speak for the other
    // side (call_id is readable by every room member). Once known, only the
    // peer counts, as in matrix-js-sdk (`getSender() !== getOpponentMember()`).
    if (m_session.remoteUserId.isEmpty())
        return true;
    return signal.sender == m_session.remoteUserId;
}

bool CallController::recentlyEnded(const QString &callId) const
{
    return m_recentEnded.contains(callId);
}

void CallController::rememberEnded(const QString &callId)
{
    if (callId.isEmpty())
        return;
    m_recentEnded.removeOne(callId);
    m_recentEnded.append(callId);
    while (m_recentEnded.size() > kRecentEndedCap)
        m_recentEnded.removeFirst();
}

bool CallController::installSession(Session &session, State state)
{
    m_disconnectTimer.stop();
    m_resumeProbeId = 0;
    session.accountGeneration = m_accountGeneration;
    session.callGeneration = ++m_callGeneration;
    m_session = session;
    m_busyRejectsThisSession = 0;
    m_autoRejectedCalls.clear();
    const bool reasonChanged = m_endReason != EndReason::None;
    m_endReason = EndReason::None;
    setState(state);
    if (reasonChanged)
        Q_EMIT endReasonChanged();
    return sessionLive() && m_session.callGeneration == session.callGeneration;
}

void CallController::setEndReason(EndReason reason)
{
    if (m_endReason == reason)
        return;
    m_endReason = reason;
    Q_EMIT endReasonChanged();
}

void CallController::deferSignal(const CallSignal &signal)
{
    if (m_deferredSignals.size() >= kMaxDeferredSignals)
        return;
    m_deferredSignals.append({signal, m_accountGeneration});
    scheduleDeferredDispatch();
}

void CallController::scheduleDeferredDispatch()
{
    if (m_deferredDispatchPending || m_dispatchingDeferredSignals
        || m_endingSession || m_deferredSignals.isEmpty())
        return;
    m_deferredDispatchPending = true;
    QMetaObject::invokeMethod(
        this,
        [this] {
            m_deferredDispatchPending = false;
            dispatchDeferredSignals();
        },
        Qt::QueuedConnection);
}

void CallController::dispatchDeferredSignals()
{
    if (m_endingSession || m_dispatchingDeferredSignals)
        return;
    m_dispatchingDeferredSignals = true;
    while (!m_deferredSignals.isEmpty() && !m_endingSession) {
        const DeferredSignal entry = m_deferredSignals.takeFirst();
        if (entry.accountGeneration != m_accountGeneration)
            continue;
        handleCallSignal(entry.signal);
    }
    m_dispatchingDeferredSignals = false;
    scheduleDeferredDispatch();
}

void CallController::endSession(EndReason reason)
{
    if (!sessionLive())
        return;
    m_endingSession = true;
    m_lifetimeTimer.stop();
    m_disconnectTimer.stop();
    m_turnWaitTimer.stop();
    m_resumeProbeId = 0;
    m_session.disconnectDeadlineMs = 0;
    m_pendingAnswer = PendingAnswer();
    m_answerRoom.clear();
    m_answerCallId.clear();
    m_answerOp = 0;
    m_checkOp = 0;
    m_checkRoom.clear();
    m_checkCaller.clear();
    m_checkForAnswer = false;
    m_answerMembershipStale = false;
    m_heldAnswerSdp.clear();
    m_session.mediaWaitingForTurn = false;
    m_session.pendingRemoteOffer.clear();
    m_session.earlyRemoteCandidates.clear();
    rememberEnded(m_session.callId);
    const QString callId = m_session.callId;
    const QString roomId = m_session.roomId;
    const quint64 accountGeneration = m_session.accountGeneration;
    const quint64 callGeneration = m_session.callGeneration;
    const int direction = static_cast<int>(m_session.direction);
    const bool wasActive = m_session.reachedActive || m_state == State::Active;
    const bool wasInbound = m_session.direction == Direction::Inbound;
    const bool missed = wasInbound && m_state == State::Ringing
        && isMissedCallReason(reason);
    if (m_client && !m_session.inviteEventId.isEmpty())
        m_client->takeCallSessionDescription(m_session.inviteEventId);
    m_candidateFlushTimer.stop();
    m_pendingLocalCandidates.clear();
    m_gatheringComplete = false;
    if (m_mediaBackend)
        m_mediaBackend->close(callId);
    m_disconnectTimer.stop();
    m_session.disconnectDeadlineMs = 0;
    setEndReason(reason);
    m_cameraOn = false;
    setState(State::Ended);
    Q_EMIT videoStateChanged();
    if (wasInbound)
        Q_EMIT incomingCallEnded(roomId, callId, static_cast<int>(reason),
                                 missed);
    Q_EMIT callEnded(accountGeneration, callGeneration, roomId, callId,
                     direction, static_cast<int>(reason), wasActive);
    qCInfo(lcCalls) << "call ended reason=" << static_cast<int>(reason);
    setMediaConnectionWarning(false);
    setPacketStallWarning(false);
    m_endingSession = false;
    scheduleDeferredDispatch();
}

void CallController::setState(State state)
{
    if (m_state == state)
        return;
    m_state = state;
    Q_EMIT stateChanged();
    Q_EMIT callerDisplayNameChanged();
}

void CallController::armLifetimeTimer(qint64 remainingMs)
{
    const qint64 bounded =
        qBound<qint64>(0, remainingMs, kMaxLifetimeMs);
    m_lifetimeTimer.start(static_cast<int>(bounded));
}

qint64 CallController::remainingInviteMs(qint64 originServerTs,
                                         qint64 senderTs,
                                         qint64 lifetimeMs) const
{
    const qint64 lifetime = qBound(kMinLifetimeMs,
                                   lifetimeMs > 0 ? lifetimeMs : kMinLifetimeMs,
                                   kMaxLifetimeMs);
    qint64 base = originServerTs;
    if (senderTs > 0
        && (originServerTs <= 0
            || qAbs(senderTs - originServerTs) <= kSenderClockSkewToleranceMs))
        base = senderTs;
    if (base <= 0)
        return lifetime;
    const qint64 elapsed = QDateTime::currentMSecsSinceEpoch() - base;
    return qBound<qint64>(0, lifetime - elapsed, lifetime);
}

void CallController::trackOp(quint64 opId, const QString &callId)
{
    if (opId == 0)
        return;
    m_pendingOps.insert(opId, callId);
    m_pendingOpOrder.append(opId);
    while (m_pendingOpOrder.size() > kMaxPendingOps)
        m_pendingOps.remove(m_pendingOpOrder.takeFirst());
}

QString CallController::ownUserId() const
{
    if (!m_ownUserId.isEmpty())
        return m_ownUserId;
    return m_client ? m_client->currentUserId() : QString();
}

QString CallController::freshPartyId()
{
    return QUuid::createUuid().toString(QUuid::Id128).left(16);
}
