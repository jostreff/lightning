#include "calls/SfuCallController.h"

#include "calls/WindowCaptureSrc.h"

#include <QLoggingCategory>

#include <QGuiApplication>
#include <QScreen>
#include <QWindow>

#if defined(Q_OS_LINUX) && defined(LIGHTNING_HAVE_QPA_SCREEN)
// The only way to get a screen's native, root-relative rectangle, which is
// what the X11 capture element addresses. Private Qt API: no public accessor
// exposes it and the arithmetic alternative is wrong (see nativeScreenRect()
// in the header). Linux-only and gated on the CMake probe; without it the
// fallback refuses rather than guessing.
#include <qpa/qplatformscreen.h>
#endif
#include <QDateTime>
#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QRandomGenerator>
#include <QSet>
#include <QTextBoundaryFinder>
#include <QUuid>
#include <QVariantMap>

#include <algorithm>
#include <utility>

#ifdef Q_OS_UNIX
#include <unistd.h>
#endif

#include "calls/CallParticipantModel.h"
#include "calls/CallShareModel.h"
#include "calls/CallStageState.h"
#include "calls/CameraPortal.h"
#include "calls/RtcController.h"
#include "calls/ScreenCastPortal.h"
#include "calls/OneToOneDm.h"
#include "calls/SfuMediaEngine.h"
#include "calls/noise/MicProcessing.h"
#include "app/SandboxEnvironment.h"
#include "app/SettingsManager.h"
#include "matrix/MatrixClient.h"
#include "calls/CallFrameCryptor.h"
#include "crypto/E2eeDiagnostics.h"

#ifdef HAVE_LIGHTNING_WEBRTC
#include <QVideoFrame>
#include <QVideoSink>

#include "calls/SfuVideoRouter.h"
#endif
#ifdef LIGHTNING_ENABLE_SCREENSHOT_DEMO
#include <QImage>
#include <QVideoFrame>
#include <QVideoSink>
#endif

Q_LOGGING_CATEGORY(lcSfuCall, "lightning.calls.group")

namespace {
// Element caps a notification's lifetime at 90 s and the Rust side clamps to
// the same value.
constexpr quint64 kAnnounceLifetimeMs = 90000;

QString diagnosticVideoCodec(const QString &codec)
{
    for (const char *known : {"VP8", "H.264", "VP9", "AV1"}) {
        if (codec == QLatin1String(known))
            return codec;
    }
    return QStringLiteral("other");
}

lightning::calls::HandoffMember
handoffMemberFromHandle(const RtcMembershipHandle &handle)
{
    lightning::calls::HandoffMember member;
    member.protocol = handle.protocol;
    member.memberId = handle.memberId;
    member.joinedAtMs = handle.joinedAtMs;
    return member;
}

RtcMembershipHandle
handleFromHandoffMember(const lightning::calls::HandoffMember &member)
{
    RtcMembershipHandle handle;
    handle.protocol = member.protocol;
    handle.memberId = member.memberId;
    handle.joinedAtMs = member.joinedAtMs;
    return handle;
}

lightning::calls::HandoffMember
handoffMemberFromVariant(const QVariantMap &row)
{
    RtcMembershipHandle handle;
    handle.protocol = row.value(QStringLiteral("protocol")).toString();
    handle.memberId = row.value(QStringLiteral("memberId")).toString();
    handle.joinedAtMs = row.value(QStringLiteral("joinedAtMs")).toLongLong();
    return handoffMemberFromHandle(handle);
}

QString handoffSlotForProtocol(const QString &protocol)
{
    return protocol == QLatin1String("legacy3401")
        ? QStringLiteral("m.call#ROOM")
        : QStringLiteral("m.call#room");
}

QString handoffReasonCategory(lightning::calls::HandoffReason reason)
{
    using lightning::calls::HandoffReason;
    switch (reason) {
    case HandoffReason::None:
        return QStringLiteral("failed");
    case HandoffReason::Busy:
        return QStringLiteral("busy");
    case HandoffReason::AlreadyMoved:
        return QStringLiteral("already_moved");
    case HandoffReason::Untrusted:
        return QStringLiteral("untrusted");
    case HandoffReason::InvalidEnvelope:
        return QStringLiteral("invalid");
    case HandoffReason::QuiescenceTimeout:
        return QStringLiteral("quiescence_timeout");
    case HandoffReason::ActivationTimeout:
        return QStringLiteral("activation_timeout");
    case HandoffReason::PublishFailed:
        return QStringLiteral("publish_failed");
    case HandoffReason::JoinFailed:
        return QStringLiteral("join_failed");
    case HandoffReason::TrustChanged:
        return QStringLiteral("trust_changed");
    case HandoffReason::Expired:
        return QStringLiteral("expired");
    case HandoffReason::Cancelled:
        return QStringLiteral("cancelled");
    case HandoffReason::Rejected:
        return QStringLiteral("rejected");
    }
    return QStringLiteral("failed");
}

CallHandoffOp handoffClientOp(lightning::calls::HandoffOp op)
{
    using lightning::calls::HandoffOp;
    switch (op) {
    case HandoffOp::Request:
        return CallHandoffOp::Request;
    case HandoffOp::Ready:
        return CallHandoffOp::Ready;
    case HandoffOp::Complete:
        return CallHandoffOp::Complete;
    case HandoffOp::Cancel:
        return CallHandoffOp::Cancel;
    case HandoffOp::Reject:
        return CallHandoffOp::Reject;
    }
    return CallHandoffOp::Request;
}

lightning::calls::HandoffOp handoffStateMachineOp(CallHandoffOp op)
{
    using lightning::calls::HandoffOp;
    switch (op) {
    case CallHandoffOp::Request:
        return HandoffOp::Request;
    case CallHandoffOp::Ready:
        return HandoffOp::Ready;
    case CallHandoffOp::Complete:
        return HandoffOp::Complete;
    case CallHandoffOp::Cancel:
        return HandoffOp::Cancel;
    case CallHandoffOp::Reject:
        return HandoffOp::Reject;
    }
    return HandoffOp::Request;
}

CallHandoffReason handoffClientReason(lightning::calls::HandoffReason reason)
{
    using lightning::calls::HandoffReason;
    switch (reason) {
    case HandoffReason::None:
        return CallHandoffReason::None;
    case HandoffReason::Busy:
    case HandoffReason::AlreadyMoved:
        return CallHandoffReason::Busy;
    case HandoffReason::Untrusted:
    case HandoffReason::TrustChanged:
        return CallHandoffReason::Untrusted;
    case HandoffReason::InvalidEnvelope:
        return CallHandoffReason::Failed;
    case HandoffReason::QuiescenceTimeout:
        return CallHandoffReason::Quiescence;
    case HandoffReason::ActivationTimeout:
    case HandoffReason::Expired:
        return CallHandoffReason::Timeout;
    case HandoffReason::PublishFailed:
    case HandoffReason::JoinFailed:
    case HandoffReason::Rejected:
        return CallHandoffReason::Failed;
    case HandoffReason::Cancelled:
        return CallHandoffReason::Cancelled;
    }
    return CallHandoffReason::Failed;
}

lightning::calls::HandoffReason
handoffStateMachineReason(CallHandoffReason reason)
{
    using lightning::calls::HandoffReason;
    switch (reason) {
    case CallHandoffReason::None:
        return HandoffReason::None;
    case CallHandoffReason::Timeout:
        return HandoffReason::Expired;
    case CallHandoffReason::Cancelled:
        return HandoffReason::Cancelled;
    case CallHandoffReason::Quiescence:
        return HandoffReason::QuiescenceTimeout;
    case CallHandoffReason::Untrusted:
        return HandoffReason::Untrusted;
    case CallHandoffReason::Busy:
        return HandoffReason::Busy;
    case CallHandoffReason::Failed:
        return HandoffReason::Rejected;
    case CallHandoffReason::Unsupported:
        return HandoffReason::InvalidEnvelope;
    case CallHandoffReason::Closed:
        return HandoffReason::Cancelled;
    }
    return HandoffReason::Rejected;
}
}

namespace {
/// Closes a descriptor the desktop portal handed us (it is ours, so every
/// path out, refusals included, must close it). Compiles everywhere: there is
/// no portal off Unix and `::close` is undeclared on MinGW.
void closePortalFd(int fd)
{
#ifdef Q_OS_UNIX
    if (fd >= 0)
        ::close(fd);
#else
    Q_UNUSED(fd);
#endif
}

#ifdef HAVE_LIGHTNING_WEBRTC

bool runningSandboxed()
{
#ifdef Q_OS_LINUX
    return sandboxenv::isSandboxed();
#else
    return false;
#endif
}

bool v4l2DeviceNodeVisible()
{
#ifdef Q_OS_LINUX
    QDir dev(QStringLiteral("/dev"));
    return !dev.entryList(QStringList{ QStringLiteral("video*") },
                          QDir::System | QDir::Files | QDir::Dirs
                              | QDir::NoDotAndDotDot)
                .isEmpty();
#else
    return true;
#endif
}

#endif

constexpr int kRefreshIntervalMs = 5000;
/// How often the membership state event is re-published when no delayed
/// retraction is armed, so a crashed client does not linger. Must stay well
/// under MEMBERSHIP_EXPIRY_NO_DELAYED_MS in rust/src/rtc.rs (5 min); change
/// the two together.
constexpr qint64 kMembershipRepublishIntervalMs = 60 * 1000;
constexpr qint64 kMembershipExpiryNoDelayedMs = 5 * 60 * 1000;
static_assert(kMembershipRepublishIntervalMs < kMembershipExpiryNoDelayedMs,
              "the re-publish cadence must beat the membership's expiry");
constexpr qint64 kRetractOwedForMs = kMembershipExpiryNoDelayedMs + 60 * 1000;
constexpr qint64 kMembershipExpiryLongMs = 4LL * 60 * 60 * 1000;
constexpr qint64 kRetractOwedLongForMs = kMembershipExpiryLongMs + 60 * 1000;
constexpr int kRetractAnswerTimeoutMs = 35 * 1000;
constexpr int kRetractRetryDelayMs = 2000;
constexpr int kRetractRetryMaxDelayMs = 60 * 1000;
constexpr int kUseKeyDelayMs = 5000;
constexpr int kKeySwitchFallbackMs = 15000;
constexpr int kJoinKeyGraceMs = 10000;
constexpr auto kMediaKeyProtocol = CallFrameCryptor::MediaKeyProtocol::Legacy;

// The one publication-mode gate: stable only for a room other participants
// already publish stably on and a CS LiveKit focus; legacy otherwise. Rust
// re-checks the server sticky capability before sending.
QString publicationProtocolFor(const RtcController *rtc, const QString &roomId,
                               const QString &focusUrl)
{
    if (rtc && rtc->hasStableParticipants(roomId)
        && focusUrl.startsWith(QStringLiteral("wss://")))
        return QStringLiteral("stable4143");
    return QStringLiteral("legacy3401");
}

bool stablePublicationLatched(const QString &protocol)
{
    return protocol == QLatin1String("stable4143");
}
constexpr int kMaxParticipants = 64;
constexpr int kMaxPendingAnnotations = kMaxParticipants;

constexpr int kReconnectFirstBackoffMs = 1000;
constexpr int kReconnectMaxBackoffMs = 8000;
constexpr int kReconnectAttemptTimeoutMs = 15000;
constexpr int kReconnectBudgetMs = 45000;
constexpr int kIceDisconnectedGraceMs = 10000;
constexpr int kMaxReconnectEpisodes = 3;
constexpr qint64 kReconnectEpisodeWindowMs = 10 * 60 * 1000;

bool containsFocusUrl(const QStringList &urls, const QString &url)
{
    return std::any_of(urls.cbegin(), urls.cend(), [&url](const QString &existing) {
        return RtcController::sameFocusUrl(existing, url);
    });
}

int mediaBlockReasonRank(const QString &reason)
{
    if (reason == QLatin1String("missing_key"))
        return 0;
    if (reason == QLatin1String("authentication_failure"))
        return 1;
    if (reason == QLatin1String("device_trust_refused"))
        return 2;
    return 3;
}

QString finiteMediaBlockReason(const QString &reason)
{
    const QString normalized = reason.trimmed().toLower();
    if (normalized.isEmpty())
        return {};
    if (normalized == QLatin1String("no_key")
        || normalized == QLatin1String("missing_key")) {
        return QStringLiteral("missing_key");
    }
    if (normalized == QLatin1String("authentication_failure")
        || normalized == QLatin1String("auth_failed")) {
        return QStringLiteral("authentication_failure");
    }
    if (normalized == QLatin1String("device_untrusted")
        || normalized == QLatin1String("untrusted_device")
        || normalized == QLatin1String("device_trust_refused")
        || normalized == QLatin1String("trust_refused")
        || normalized == QLatin1String("unverified_device")) {
        return QStringLiteral("device_trust_refused");
    }
    return QStringLiteral("unknown");
}
}

SfuCallController::SfuCallController(QObject *parent) : QObject(parent)
{
    connect(this, &SfuCallController::participantsChanged, this,
            [this] { ++m_participantsRevision; });
    connect(this, &SfuCallController::stateChanged, this, [this] {
        if (!active()) setStreamInfoVisible(false);
    });
    connect(this, &SfuCallController::callFailed, this,
            [this](const QString &message) { m_shownNotice = message; });
#ifdef HAVE_LIGHTNING_WEBRTC
    m_videoRouter = new SfuVideoRouter(this);
#endif
    m_participantModel = new CallParticipantModel(this);
    connect(m_participantModel, &CallParticipantModel::countChanged, this,
            &SfuCallController::participantCountChanged);
    m_shareModel = new CallShareModel(this);
    m_stageState = new CallStageState(this);
    m_stageState->setShareModel(m_shareModel);
    connect(this, &SfuCallController::mediaStateChanged, this,
            [this] { rebuildModels(); });
    m_refreshTimer.setInterval(kRefreshIntervalMs);
    connect(&m_refreshTimer, &QTimer::timeout, this,
            &SfuCallController::refreshMembership);
    m_handoffTickTimer.setInterval(250);
    connect(&m_handoffTickTimer, &QTimer::timeout, this,
            &SfuCallController::tickHandoff);
    connect(this, &SfuCallController::sourceQuiesced, this, [this] {
        if (m_handoffSource
            && m_handoffSource->state()
                == lightning::calls::CallHandoffSource::State::Quiescing) {
            m_handoffSource->quiescenceConfirmed();
            pumpHandoffCommands();
        }
    });
    m_shareAudioAppsTimer.setInterval(1500);
    connect(&m_shareAudioAppsTimer, &QTimer::timeout, this,
            &SfuCallController::refreshShareAudioApplications);
    connect(&m_refreshTimer, &QTimer::timeout, this,
            &SfuCallController::reconcileKeyLane);
    m_retractRetryTimer.setSingleShot(true);
    connect(&m_retractRetryTimer, &QTimer::timeout, this,
            &SfuCallController::retryRetraction);
    m_retractOwedForMs = kRetractOwedForMs;
    m_retractOwedLongForMs = kRetractOwedLongForMs;
    m_retractAnswerTimeoutMs = kRetractAnswerTimeoutMs;
    m_retractAnswerTimer.setSingleShot(true);
    connect(&m_retractAnswerTimer, &QTimer::timeout, this, [this] {
        if (m_retractOp == 0)
            return;
        qCWarning(lcSfuCall)
            << "no answer to a call retraction attempt; counting it as failed";
        onMembershipRetracted(m_retractOp, false, QStringLiteral("network"));
    });
    m_useKeyTimer.setSingleShot(true);
    // Precise: a coarse timer may fire up to 5% early, which comes out of the
    // time a peer has to receive the key.
    m_useKeyTimer.setTimerType(Qt::PreciseTimer);
    m_useKeyTimer.setInterval(kUseKeyDelayMs);
    connect(&m_useKeyTimer, &QTimer::timeout, this,
            &SfuCallController::onUseKeyDelayExpired);
    m_keySwitchFallbackTimer.setSingleShot(true);
    m_keySwitchFallbackTimer.setTimerType(Qt::PreciseTimer);
    m_keySwitchFallbackTimer.setInterval(kKeySwitchFallbackMs);
    connect(&m_keySwitchFallbackTimer, &QTimer::timeout, this, [this] {
        qCWarning(lcSfuCall)
            << "media key switch at the fallback,"
            << m_keySwitchFallbackTimer.interval()
            << "ms after the send index=" << m_newestKey.index
            << "answered=" << m_useKeyTimer.isActive();
        adoptNewestKey();
    });
    m_joinKeyGraceMs = kJoinKeyGraceMs;
    m_keyClock.start();
    m_membershipGapRereadTimer.setSingleShot(true);
    connect(&m_membershipGapRereadTimer, &QTimer::timeout, this,
            &SfuCallController::retryServerMembershipRead);
    m_inboundRingGraceTimer.setSingleShot(true);
    connect(&m_inboundRingGraceTimer, &QTimer::timeout, this,
            &SfuCallController::onInboundRingGraceTimer);

    m_reconnectFirstBackoffMs = kReconnectFirstBackoffMs;
    m_reconnectMaxBackoffMs = kReconnectMaxBackoffMs;
    m_maxReconnectEpisodes = kMaxReconnectEpisodes;
    m_reconnectEpisodeWindowMs = kReconnectEpisodeWindowMs;
    m_episodeClock.start();
    m_keyRepairClock.start();
    m_keyRepairTimeoutTimer.setSingleShot(true);
    m_keyRepairTimeoutTimer.setInterval(kKeyRepairTimeoutMs);
    connect(&m_keyRepairTimeoutTimer, &QTimer::timeout, this,
            &SfuCallController::onKeyRepairTimeout);
    m_keyRepairCooldownTimer.setSingleShot(true);
    connect(&m_keyRepairCooldownTimer, &QTimer::timeout, this,
            [this] { Q_EMIT callKeyRepairChanged(); });
    m_reconnectTimer.setSingleShot(true);
    connect(&m_reconnectTimer, &QTimer::timeout, this,
            &SfuCallController::launchReconnectAttempt);
    m_reconnectAttemptTimer.setSingleShot(true);
    m_reconnectAttemptTimer.setInterval(kReconnectAttemptTimeoutMs);
    connect(&m_reconnectAttemptTimer, &QTimer::timeout, this, [this] {
        reconnectAttemptFailed(QStringLiteral("attempt_timeout"));
    });
    m_reconnectDeadlineTimer.setSingleShot(true);
    m_reconnectDeadlineTimer.setInterval(kReconnectBudgetMs);
    connect(&m_reconnectDeadlineTimer, &QTimer::timeout, this, [this] {
        if (m_state != State::Reconnecting)
            return;
        qCWarning(lcSfuCall)
            << "reconnect budget spent attempts=" << m_reconnectAttempts
            << "budgetMs=" << m_reconnectDeadlineTimer.interval();
        giveUpReconnect(connectionLostMessage());
    });
    m_iceDisconnectedTimer.setSingleShot(true);
    m_iceDisconnectedTimer.setInterval(kIceDisconnectedGraceMs);
    connect(&m_iceDisconnectedTimer, &QTimer::timeout, this, [this] {
        if (m_state == State::Connected)
            beginReconnect(QStringLiteral("ice_disconnected"));
    });
}

SfuCallController::~SfuCallController()
{
    teardown(State::Ended);
}

void SfuCallController::setCameraSwitchReporter(CameraSwitchReporter reporter)
{
    m_cameraSwitchReporter = std::move(reporter);
}

void SfuCallController::setClient(MatrixClient *client)
{
    if (m_client == client)
        return;
    if (m_client)
        disconnect(m_client, nullptr, this, nullptr);
    teardown(State::Idle);
    abandonOutstandingMembershipWrites();
    m_client = client;
    if (!m_client)
        return;
    connect(m_client, &MatrixClient::rtcMembershipPublished, this,
            &SfuCallController::onMembershipPublished);
    connect(m_client, &MatrixClient::rtcMembershipPublishOutcome, this,
            &SfuCallController::onMembershipPublishOutcome);
    connect(m_client, &MatrixClient::rtcMembershipRetracted, this,
            &SfuCallController::onMembershipRetracted);
    connect(m_client, &MatrixClient::homeserverReachable, this,
            &SfuCallController::onHomeserverReachable);
    connect(m_client, &MatrixClient::sfuStateChanged, this,
            &SfuCallController::onSfuState);
    connect(m_client, &MatrixClient::sfuConnectionEvent, this,
            &SfuCallController::onSfuConnectionEvent);
    connect(m_client, &MatrixClient::sfuJoined, this,
            &SfuCallController::onSfuJoined);
    connect(m_client, &MatrixClient::sfuParticipantsChanged, this,
            &SfuCallController::onSfuParticipants);
    connect(m_client, &MatrixClient::sfuTrackPublished, this,
            [this](const QString &cid, const QString &sid) {
                m_publishedTrackSids.insert(cid, sid);
                const bool screen = !m_screenCid.isEmpty()
                    && (cid == m_screenCid
                        || cid.startsWith(m_screenCid
                                          + QLatin1String("-vp8")));
                if (screen && m_screenSharePaused)
                    m_client->sfuMuteTrackFor(m_sfuGeneration, 0, sid, true);
                const bool camera = !cid.isEmpty() && cid == m_cameraCid;
                qCInfo(lcSfuCall)
                    << "sfu published our track kind="
                    << (cid == m_audioCid ? "microphone"
                                          : camera ? "camera" : "other")
                    << "sid=" << sid;
                if (camera && cid != m_cameraNoticeCid
                    && !m_cameraNoticeCategory.isEmpty()) {
                    if (withdrawNotice(
                            userFacingError(m_cameraNoticeCategory))) {
                        qCInfo(lcSfuCall)
                            << "a camera works again; its notice withdrawn";
                    }
                    m_cameraNoticeCategory.clear();
                    m_cameraNoticeCid.clear();
                }
            });
    connect(m_client, &MatrixClient::sfuSpeakersChanged, this,
            &SfuCallController::onSfuSpeakers);
    connect(m_client, &MatrixClient::sfuConnectionQuality, this,
            &SfuCallController::onSfuConnectionQuality);
    connect(m_client, &MatrixClient::sfuRemoteDescription, this,
            &SfuCallController::onSfuRemoteDescription);
    connect(m_client, &MatrixClient::sfuRemoteCandidate, this,
            &SfuCallController::onSfuRemoteCandidate);
    connect(m_client, &MatrixClient::rtcMediaKeyReceived, this,
            static_cast<void (SfuCallController::*)(
                const QString &, const QString &, const QString &, int,
                const QString &, const QString &, const QString &)>(
                &SfuCallController::onMediaKeyReceived));
    connect(m_client, &MatrixClient::rtcMediaKeyTrustRefused, this,
            &SfuCallController::onMediaKeyTrustRefused);
    connect(m_client, &MatrixClient::rtcHandResult, this,
            &SfuCallController::onHandResult);
    connect(m_client, &MatrixClient::rtcHandChanged, this,
            &SfuCallController::onHandChanged);
    connect(m_client, &MatrixClient::rtcHandsReceived, this,
            &SfuCallController::onHandsReceived);
    connect(m_client, &MatrixClient::rtcHandsReadFailed, this,
            &SfuCallController::onHandsReadFailed);
    connect(m_client, &MatrixClient::rtcCallReactionReceived, this,
            &SfuCallController::onCallReactionReceived);
    connect(m_client, &MatrixClient::rtcSendFinished, this,
            &SfuCallController::onRtcSendFinished);
    connect(m_client, &MatrixClient::callSignalReceived, this,
            &SfuCallController::onCallSignal);
    connect(m_client, &MatrixClient::rtcMediaKeySent, this,
            &SfuCallController::onMediaKeySent);
    connect(m_client, &MatrixClient::loggedOut, this,
            [this] { teardown(State::Ended); });
    connect(m_client, &MatrixClient::callHandoffControl, this,
            &SfuCallController::onHandoffControl, Qt::UniqueConnection);
    connect(m_client, &MatrixClient::callHandoffSendOutcome, this,
            &SfuCallController::onHandoffOutcome, Qt::UniqueConnection);
}

void SfuCallController::setRtcController(RtcController *rtc)
{
    if (m_rtc == rtc)
        return;
    if (m_rtc)
        disconnect(m_rtc, nullptr, this, nullptr);
    m_rtc = rtc;
    if (!m_rtc)
        return;
    connect(m_rtc, &RtcController::sessionChanged, this,
            [this](const QString &roomId) {
                if (roomId == m_handoffTargetRoomId
                    && feedHandoffMembershipJoined())
                    pumpHandoffCommands();
                if (!active() || roomId != m_roomId)
                    return;
                noteParticipantIdentities();
                distributeKeyIfNeeded();
                rebuildModels();
                reconcileBlockedMediaStreams();
                drainPendingTrustRefusals();
                retryPendingAnnotations();
                if (m_state == State::Connected && m_sfuGeneration != 0
                    && !m_publishFallbackTried) {
                    const QString selected = m_rtc->focusUrlFor(roomId);
                    if (!selected.isEmpty()
                        && !RtcController::sameFocusUrl(selected, m_focusUrl)) {
                        m_focusUrl = selected;
                        republishMembership();
                    }
                }
                if (m_state == State::Connected && m_sfuGeneration != 0) {
                    QStringList desired{m_focusUrl};
                    for (const QString &url : m_rtc->subscriberFocusUrlsFor(roomId)) {
                        if (!containsFocusUrl(desired, url) && desired.size() < 8)
                            desired.append(url);
                    }
                    if (desired.size() != m_connectionFocusUrls.size()
                        || !std::equal(desired.cbegin(), desired.cend(),
                                       m_connectionFocusUrls.cbegin(),
                                       RtcController::sameFocusUrl))
                        beginReconnect(QStringLiteral("focus_plan_changed"));
                }
                Q_EMIT callKeyRepairChanged();
            });
}

void SfuCallController::setCaptionTap(std::shared_ptr<CaptionAudioMixer> mixer,
                                      const CaptionStreamId &stream)
{
#ifdef HAVE_LIGHTNING_WEBRTC
    m_captionMixer = std::move(mixer);
    m_captionStream = stream;
    applyCaptionTap(m_engine);
    for (const auto &engine : std::as_const(m_subscriberEngines))
        applyCaptionTap(engine);
#else
    Q_UNUSED(mixer);
    Q_UNUSED(stream);
#endif
}

#ifdef HAVE_LIGHTNING_WEBRTC
void SfuCallController::applyCaptionTap(SfuMediaEngine *engine) const
{
    if (!engine)
        return;
    if (!m_captionMixer)
        engine->setCaptionTapEnabled(false);
    engine->setCaptionStreamId(m_captionStream);
    engine->setCaptionMixer(m_captionMixer);
    if (m_captionMixer)
        engine->setCaptionTapEnabled(true);
}
#endif

void SfuCallController::setMediaEngine(SfuMediaEngine *engine)
{
#ifdef HAVE_LIGHTNING_WEBRTC
    // The assignment is inside the guard: assigning a QPointer<T> needs T
    // complete, and without WebRTC SfuMediaEngine is only forward-declared.
    if (m_engine && m_engine != engine) {
        m_engine->setCaptionTapEnabled(false);
        m_engine->setCaptionMixer(nullptr);
    }
    m_engine = engine;
    if (!m_engine)
        return;
    applyCaptionTap(m_engine);
    m_engine->setVideoRouter(m_videoRouter);
    connect(m_engine, &SfuMediaEngine::localDescription, this,
            &SfuCallController::onEngineLocalDescription);
    connect(m_engine, &SfuMediaEngine::localCandidate, this,
            &SfuCallController::onEngineLocalCandidate);
    connect(m_engine, &SfuMediaEngine::remoteTrackAdded, this,
            [this](const QString &sid, const QString &mid, const QString &kind) {
                logRemoteSubscription(0, sid, mid, kind);
            });
    connect(m_engine, &SfuMediaEngine::failed, this,
            &SfuCallController::onEngineFailed);
    connect(m_engine, &SfuMediaEngine::transportStateChanged, this,
            &SfuCallController::onEngineTransportState);
    connect(m_engine, &SfuMediaEngine::handoffQuiesced, this,
            [this](quint64 generation) {
                acceptHandoffQuiesced(generation);
            });
    // Not failed(): onEngineFailed ends the call, and one broken capture
    // device must not.
    connect(m_engine, &SfuMediaEngine::publishFailed, this,
            &SfuCallController::onEnginePublishFailed);
    connect(m_engine, &SfuMediaEngine::cameraPortalReleased, this,
            &SfuCallController::onCameraPortalReleased);
    connect(m_engine, &SfuMediaEngine::cameraCaptureReleased, this,
            &SfuCallController::onCameraCaptureReleased);
    connect(m_engine, &SfuMediaEngine::cameraCaptureReady, this,
            &SfuCallController::onCameraCaptureReady);
    connect(m_engine, &SfuMediaEngine::cameraChoiceChanged, this,
            &SfuCallController::onCameraChoiceChanged);
    connect(m_engine, &SfuMediaEngine::microphoneRecovered, this,
            [this](const QString &) {
                withdrawNotice(
                    userFacingError(QStringLiteral("audio_source_failed")));
            });
    connect(m_engine, &SfuMediaEngine::echoCancellationFailed, this, [this] {
        Q_EMIT callFailed(
            userFacingError(QStringLiteral("echo_cancellation_failed")));
    });
    connect(m_engine, &SfuMediaEngine::remoteMediaBlocked, this,
            [this](const QString &streamId, const QString &reason,
                   quint64 generation, const QString &trackId,
                   quint64 probeId, bool authenticatedFrame) {
                applyRemoteMediaBlock(streamId, trackId, reason, generation,
                                      probeId, authenticatedFrame);
            });
    connect(m_engine, &SfuMediaEngine::remotePlaybackFailed, this,
            &SfuCallController::onRemotePlaybackFailed);
    connect(m_engine, &SfuMediaEngine::localAudioSilent, this,
            [this](bool silent, double peakDb) {
                Q_UNUSED(peakDb);
                if (m_microphoneSilent == silent)
                    return;
                m_microphoneSilent = silent;
                Q_EMIT microphoneSilentChanged();
            });
    connect(m_engine, &SfuMediaEngine::localAudioLevel, this,
            [this](double peakDb) {
                static QElapsedTimer monotonic;
                if (!monotonic.isValid())
                    monotonic.start();
                noteMicrophoneLevelAt(peakDb, monotonic.elapsed());
            });
    connect(m_engine, &SfuMediaEngine::noiseSuppressionStatus, this,
            [this](const QString &mode, bool ok) {
                setNoiseSuppressionFailedMode(
                    ok ? QString() : mode,
                    !ok && m_engine
                        && m_engine->noiseSuppressionFellBackToWebrtc());
            });
    connect(m_engine, &SfuMediaEngine::shareAudioLevel, this,
            [this](double peakDb) {
                constexpr double kAudibleDb = -60.0;
                if (peakDb > kAudibleDb)
                    m_shareAudioLastHeard.start();
                const bool heard = m_shareAudioLastHeard.isValid()
                    && m_shareAudioLastHeard.elapsed() < 3000;
                if (heard == m_shareAudioHeard && m_shareAudioLevelKnown)
                    return;
                m_shareAudioHeard = heard;
                m_shareAudioLevelKnown = true;
                Q_EMIT shareAudioStatusChanged();
            });
    connect(m_engine, &SfuMediaEngine::shareAudioReport, this,
            [this](bool live, bool perApplication, bool excludesUs,
                   const QStringList &carried, const QStringList &failedKeys,
                   bool limitReached) {
                m_shareAudioReportLive = live;
                m_shareAudioReportPerApp = perApplication;
                m_shareAudioReportExcludesUs = excludesUs;
                m_shareAudioCarried = carried;
                m_shareAudioFailed = failedKeys;
                m_shareAudioLimitReached = limitReached;
                rebuildShareAudioApplications();
                Q_EMIT shareAudioStatusChanged();
            });
    connect(m_engine, &SfuMediaEngine::shareAudioRebuildWanted, this,
            &SfuCallController::onShareAudioRebuildWanted);
#else
    Q_UNUSED(engine);
#endif
}

void SfuCallController::onShareAudioRebuildWanted(const QString &cid)
{
    if (!active() || !m_screenSharing || cid.isEmpty()
        || cid != m_shareAudioCid)
        return;
    if (m_shareAudioRebuilds >= kMaxShareAudioRebuildsPerShare) {
        qCInfo(lcSfuCall) << "screen share audio NOT republished after the "
                             "audio daemon restarted: already done"
                          << m_shareAudioRebuilds
                          << "times in this share; recapturing in place";
        return;
    }
    ++m_shareAudioRebuilds;
#ifdef HAVE_LIGHTNING_WEBRTC
    if (m_engine.isNull())
        return;
    qCInfo(lcSfuCall) << "screen share audio republished after the audio "
                         "daemon restarted";
    unpublishTrack(m_shareAudioCid);
    m_shareAudioCid.clear();
    resetShareAudioLevel();
    publishShareAudioTrack();
    Q_EMIT shareAudioStatusChanged();
#else
    Q_UNUSED(cid);
#endif
}

void SfuCallController::setSettings(SettingsManager *settings)
{
    if (m_settings == settings)
        return;
    if (m_settings)
        disconnect(m_settings, nullptr, this, nullptr);
    m_settings = settings;
    if (!m_settings)
        return;
    restoreStoredShareAudioChoice();
    connect(m_settings, &SettingsManager::callParticipantVolumeChanged, this,
            [this](const QString &, int) { applyStoredVolumes(); });
    connect(m_settings, &SettingsManager::callShareVolumeChanged, this,
            [this](const QString &, int) { applyStoredShareVolumes(); });
    connect(m_settings, &SettingsManager::microphoneGainChanged, this,
            [this] { applyAudioState(); });
    connect(m_settings, &SettingsManager::noiseSuppressionModeChanged, this,
            [this] { applyAudioState(); });
    connect(m_settings, &SettingsManager::shareQualityChanged, this,
            [this] { applyShareQualityToLiveShare(); });
}

void SfuCallController::applyShareQualityToLiveShare()
{
#ifdef HAVE_LIGHTNING_WEBRTC
    if (!m_screenSharing || m_screenCid.isEmpty() || m_engine.isNull()
        || !m_settings)
        return;
    m_engine->setShareQuality(m_settings->effectiveShareMaxHeight(),
                              m_settings->effectiveShareFps(),
                              m_settings->shareBitrateCapKbps());
    if (!m_engine->applyShareQualityLive(m_screenCid)) {
        qCWarning(lcSfuCall)
            << "screen share quality changed but the live share could not be "
               "retargeted";
    }
#endif
}

void SfuCallController::restoreStoredShareAudioChoice()
{
    if (!m_settings)
        return;
    const int mode = m_settings->callShareAudioMode();
    const QStringList apps = m_settings->callShareAudioApps();
    if (m_screenSharing)
        return;
    m_shareAudioMode = mode;
    m_shareAudioLastOnMode = mode != 0 ? mode : 1;
    m_shareAudioApps = mode == 2 ? apps : QStringList();
    Q_EMIT mediaStateChanged();
    Q_EMIT shareAudioStatusChanged();
    rebuildShareAudioApplications();
}

void SfuCallController::persistShareAudioChoice()
{
    if (!m_settings)
        return;
    m_settings->setCallShareAudioMode(m_shareAudioMode);
    if (m_shareAudioMode == 2)
        m_settings->setCallShareAudioApps(m_shareAudioApps);
}

void SfuCallController::setScreenCastPortal(ScreenCastPortal *portal)
{
    if (m_portal == portal)
        return;
    if (m_portal)
        disconnect(m_portal, nullptr, this, nullptr);
    m_portal = portal;
    if (!m_portal)
        return;
    connect(m_portal, &ScreenCastPortal::ready, this,
            [this](unsigned nodeId, int pipewireFd, std::optional<quint64> serial) {
                qCInfo(lcSfuCall) << "screen share portal ready node="
                                  << nodeId << "remote_fd="
                                  << (pipewireFd >= 0);
                const bool reconnecting = m_state == State::Reconnecting;
                if (!active() || reconnecting
                    || !startScreenShareWithTarget(static_cast<int>(nodeId), pipewireFd,
                                                   0, {}, serial, true)) {
                    qCWarning(lcSfuCall)
                        << "screen share refused after portal grant active="
                        << active() << "reconnecting=" << reconnecting;
                    closePortalFd(pipewireFd);
                    if (m_portal)
                        m_portal->cancel();
                    Q_EMIT mediaStateChanged();
                    if (reconnecting)
                        Q_EMIT callFailed(shareWhileReconnectingMessage());
                }
            });
    connect(m_portal, &ScreenCastPortal::sessionClosed, this, [this] {
        if (m_screenSharing)
            onEnginePublishFailed(m_screenCid, QStringLiteral("screen_share_session_closed"));
    });
    connect(m_portal, &ScreenCastPortal::cancelled, this, [this] {
        qCInfo(lcSfuCall) << "screen share declined in the portal";
        Q_EMIT mediaStateChanged();
    });
    connect(m_portal, &ScreenCastPortal::failed, this,
            [this](const QString &category) {
                qCWarning(lcSfuCall) << "screen share portal failed category="
                                     << category;
                Q_EMIT mediaStateChanged();
#if defined(HAVE_LIGHTNING_WEBRTC) && !defined(Q_OS_WIN) && !defined(Q_OS_MACOS)
                if (active()
                    && portalFailureFallsBackToDisplays(
                        category, QGuiApplication::platformName(),
                        qEnvironmentVariable("XDG_SESSION_TYPE"),
                        qEnvironmentVariable("WAYLAND_DISPLAY"),
                        qEnvironmentVariable("DISPLAY"),
                        SfuMediaEngine::elementAvailable(
                            SfuMediaEngine::x11ScreenCaptureElementName()))) {
                    qCInfo(lcSfuCall)
                        << "screen share route=fallback-displays after portal "
                           "refusal category=" << category
                        << "(X11 session; Lightning's own display picker, no "
                           "auto-select)";
                    offerLinuxDisplayPicker(false);
                    return;
                }
#endif
                if (category == QLatin1String("not_allowed")) {
                    Q_EMIT callFailed(tr("Screen sharing permission was denied. Check your desktop’s privacy settings, then try sharing again."));
                    return;
                }
                Q_EMIT callFailed(category == QLatin1String("no_portal")
                                      ? tr("Screen sharing isn't available on "
                                           "this desktop.")
                                      : tr("Screen sharing couldn't start."));
            });
}

bool SfuCallController::cameraPermissionCancelled() const
{
    return m_cameraPortal && m_cameraPortal->wasCancelled();
}

bool SfuCallController::sharePermissionCancelled() const
{
    return m_portal && m_portal->wasCancelled();
}

void SfuCallController::setCameraPortal(CameraPortal *portal)
{
    if (m_cameraPortal == portal)
        return;
    if (m_cameraPortal)
        disconnect(m_cameraPortal, nullptr, this, nullptr);
    m_cameraPortal = portal;
    if (!m_cameraPortal)
        return;
    connect(m_cameraPortal, &CameraPortal::ready, this, [this](int pipewireFd) {
        qCInfo(lcSfuCall) << "camera portal ready remote_fd="
                          << (pipewireFd >= 0);
        if (!m_cameraAwaitingPortal) {
            qCInfo(lcSfuCall) << "camera portal grant arrived for a camera "
                                 "that is no longer wanted; releasing";
            closePortalFd(pipewireFd);
            return;
        }
        m_cameraAwaitingPortal = false;
        if (!active() || !cameraEngineReady() || !m_client) {
            closePortalFd(pipewireFd);
            abandonPendingCamera();
            return;
        }
        publishCameraTrack(pipewireFd);
        applyVideoState();
        Q_EMIT mediaStateChanged();
    });
    connect(m_cameraPortal, &CameraPortal::cancelled, this, [this] {
        qCInfo(lcSfuCall) << "camera portal declined";
        if (m_cameraSwitchCancellingPortal)
            return;
        if (m_cameraSwitchPending) {
            if (!m_cameraAwaitingPortal)
                return;
            m_cameraAwaitingPortal = false;
            finishCameraSwitch(QStringLiteral("denied"));
            return;
        }
        abandonPendingCamera();
    });
    connect(m_cameraPortal, &CameraPortal::failed, this,
            [this](const QString &category) {
                qCWarning(lcSfuCall) << "camera portal failed category="
                                     << category;
                if (m_cameraSwitchPending) {
                    if (!m_cameraAwaitingPortal)
                        return;
                    m_cameraAwaitingPortal = false;
                    finishCameraSwitch(cameraSwitchFailure(category));
                    return;
                }
                if (m_cameraAwaitingPortal && active()
                    && cameraFailureStep(category,true,
                                         cameraDeviceNodeVisible(),
                                         m_cameraFellBack
                                             || m_cameraFellBackToPortal)
                        == CameraFailureStep::OpenDeviceNode) {
                    m_cameraAwaitingPortal = false;
                    fallBackToDeviceCamera(category);
                    return;
                }
                abandonPendingCamera();
                announceCameraNotice(
                    cameraNoticeCategory(category,true,
                                         m_cameraPortalReportedCamera),
                    QString());
            });
}

SfuCallController::LinuxCameraRoute SfuCallController::linuxCameraRoute(
    bool sandboxed, bool portalUsable, bool directDeviceVisible,
    bool cameraChosen)
{
    if (cameraChosen)
        return LinuxCameraRoute::Direct;
    if (sandboxed && directDeviceVisible && !portalUsable)
        return LinuxCameraRoute::Direct;
    if (sandboxed)
        return LinuxCameraRoute::Portal;
    if (portalUsable && !cameraChosen)
        return LinuxCameraRoute::Portal;
    if (directDeviceVisible)
        return LinuxCameraRoute::Direct;
    if (portalUsable)
        return LinuxCameraRoute::Portal;
    return LinuxCameraRoute::Direct;
}

bool SfuCallController::directCameraFallsBackToPortal(const QString &category,
                                                      bool viaPortal,
                                                      bool portalWired,
                                                      bool alreadyFellBack)
{
    return !viaPortal && portalWired && !alreadyFellBack
        && (category == QLatin1String("camera_busy")
            || category == QLatin1String("camera_resource"));
}

SfuCallController::CameraFailureStep SfuCallController::cameraFailureStep(
    const QString &category, bool viaPortal, bool directDeviceVisible,
    bool alreadyFellBack)
{
    if (!viaPortal || !directDeviceVisible || alreadyFellBack)
        return CameraFailureStep::Notice;
    if (category == QLatin1String("camera_no_frames")
        || category == QLatin1String("camera_failed")
        || category == QLatin1String("no_portal")
        || category == QLatin1String("no_pipewire_remote"))
        return CameraFailureStep::OpenDeviceNode;
    return CameraFailureStep::Notice;
}

QString SfuCallController::cameraNoticeCategory(const QString &category,
                                                bool viaPortal,
                                                bool portalReportedCamera)
{
    if (category == QLatin1String("no_portal"))
        return QStringLiteral("camera_portal_unavailable");
    if (category == QLatin1String("not_allowed"))
        return QStringLiteral("camera_not_allowed");
    if (category == QLatin1String("no_pipewire_remote")
        || category == QLatin1String("portal_failed")
        || category == QLatin1String("timeout")
        || category == QLatin1String("busy"))
        return QStringLiteral("camera_failed");
    if (category == QLatin1String("camera_resource"))
        return QStringLiteral("camera_busy");
    if (viaPortal
        && (category == QLatin1String("camera_no_frames")
            || category == QLatin1String("camera_failed"))) {
        return portalReportedCamera
            ? QStringLiteral("camera_portal_no_picture")
            : QStringLiteral("camera_portal_no_camera");
    }
    return category;
}

QString SfuCallController::cameraPortalNotice(const QString &category,
                                              bool flatpak)
{
    if (category == QLatin1String("camera_portal_no_camera")) {
        return flatpak
            ? tr("Your desktop's camera portal offered Lightning no camera. "
                 "If the camera works in other apps, allow Lightning to "
                 "use all devices (in Flatseal: \"All devices\"), then turn "
                 "the camera on again.")
            : tr("Your desktop's camera portal offered Lightning no "
                 "camera.");
    }
    if (category == QLatin1String("camera_portal_no_picture")) {
        return flatpak
            ? tr("Your desktop's camera portal sent no picture. To let "
                 "Lightning open the camera itself, allow it to use all "
                 "devices (in Flatseal: \"All devices\"), then turn the "
                 "camera on again.")
            : tr("Your desktop's camera portal sent no picture from the "
                 "camera.");
    }
    if (category == QLatin1String("camera_portal_unavailable")) {
        return flatpak
            ? tr("This desktop has no camera portal. Install "
                 "xdg-desktop-portal, or allow Lightning to use all devices "
                 "(in Flatseal: \"All devices\").")
            : tr("This desktop has no camera portal, so the camera can't be "
                 "used.");
    }
    return {};
}

bool SfuCallController::cameraDeviceNodeVisible() const
{
    if (m_deviceNodeVisibleForTest >= 0)
        return m_deviceNodeVisibleForTest == 1;
#ifdef HAVE_LIGHTNING_WEBRTC
    return v4l2DeviceNodeVisible();
#else
    return false;
#endif
}

bool SfuCallController::cameraEngineReady() const
{
#ifdef HAVE_LIGHTNING_WEBRTC
    if (!m_engine.isNull())
        return true;
#endif
    return static_cast<bool>(m_cameraPublisherForTest);
}

bool SfuCallController::cameraSandboxed() const
{
    if (m_cameraSandboxedForTest >= 0)
        return m_cameraSandboxedForTest == 1;
#ifdef HAVE_LIGHTNING_WEBRTC
    return runningSandboxed();
#else
    return false;
#endif
}

bool SfuCallController::cameraPortalUsable() const
{
    if (m_cameraPortal.isNull())
        return false;
    if (m_cameraPortalUsableForTest >= 0)
        return m_cameraPortalUsableForTest == 1;
    return m_cameraPortal->cameraPresence() == portal::Capability::Available;
}

bool SfuCallController::cameraPortalWired() const
{
    if (m_cameraPortal.isNull())
        return false;
    if (m_cameraPortalUsableForTest >= 0)
        return true;
    return m_cameraPortal->capability() != portal::Capability::Unavailable;
}

void SfuCallController::requestCameraAccess()
{
    if (m_cameraRequestForTest) {
        m_cameraRequestForTest();
        return;
    }
    if (m_cameraPortal)
        m_cameraPortal->requestAccess();
}

void SfuCallController::fallBackToDeviceCamera(const QString &category,
                                               const QString &retiredCid)
{
    clearCameraReopenPending();
    m_cameraFellBack = true;
    m_deviceFallbackGeneration = m_generation;
    ++m_deviceFallbackToken;
    m_deviceFallbackBusyRetries = 0;
    m_deviceFallbackDeadlineMs = 0;
    const bool alreadyReleased =
        !retiredCid.isEmpty() && retiredCid == m_releasedPortalCid;
    m_waitingPortalReleaseCid = alreadyReleased ? QString() : retiredCid;
    qCWarning(lcSfuCall) << "camera portal gave no picture; waiting for "
                            "capture teardown before direct device category="
                         << category << "retiredCid=" << retiredCid
                         << "alreadyReleased=" << alreadyReleased;
    m_cameraOn = false;
    applyVideoState();
    m_cameraOn = true;
    m_cameraViaPortal = false;
    if (m_waitingPortalReleaseCid.isEmpty()) {
        publishDeviceFallback(m_deviceFallbackToken);
    } else {
        const quint64 token = m_deviceFallbackToken;
        const quint64 generation = m_generation;
        const QString waitingFor = m_waitingPortalReleaseCid;
        QTimer::singleShot(m_deviceFallbackWindowMs, this,
                           [this, token, generation, waitingFor] {
            if (token != m_deviceFallbackToken || generation != m_generation
                || m_waitingPortalReleaseCid != waitingFor)
                return;
            qCWarning(lcSfuCall) << "portal camera release not reported "
                                    "within the fallback window; opening the "
                                    "device anyway";
            m_waitingPortalReleaseCid.clear();
            publishDeviceFallback(token);
        });
    }
    Q_EMIT mediaStateChanged();
}

void SfuCallController::onCameraPortalReleased(const QString &cid)
{
    m_releasedPortalCid = cid;
    if (cid != m_waitingPortalReleaseCid
        || m_deviceFallbackGeneration != m_generation)
        return;
    m_waitingPortalReleaseCid.clear();
    qCInfo(lcSfuCall) << "portal camera remote closed; direct fallback may start";
    publishDeviceFallback(m_deviceFallbackToken);
}

void SfuCallController::publishDeviceFallback(quint64 token)
{
    if (token != m_deviceFallbackToken
        || m_deviceFallbackGeneration != m_generation || !active() || !m_cameraOn
        || !m_cameraFellBack || !m_waitingPortalReleaseCid.isEmpty()
        || !cameraEngineReady())
        return;
    if (!m_cameraRetiringCid.isEmpty()) {
        m_cameraFallbackPendingDevice = true;
        armCameraReopenDeadline();
        return;
    }
    m_cameraFallbackPendingDevice = false;
    if (m_deviceFallbackDeadlineMs == 0)
        m_deviceFallbackDeadlineMs = QDateTime::currentMSecsSinceEpoch()
            + m_deviceFallbackWindowMs;
    qCInfo(lcSfuCall) << "direct camera fallback attempt="
                      << (m_deviceFallbackBusyRetries + 1);
    publishCameraTrack(-1);
}

void SfuCallController::fallBackToPortalCamera(const QString &category)
{
    m_cameraFellBackToPortal = true;
    qCWarning(lcSfuCall) << "camera device could not be opened; trying the "
                            "camera portal, which shares the device "
                            "category=" << category;
    m_cameraOn = false;
    applyVideoState();
    m_cameraOn = true;
    m_cameraViaPortal = true;
    m_cameraPortalReportedCamera = cameraPortalUsable();
    m_cameraAwaitingPortal = true;
    m_cameraFallbackPendingDevice = false;
    Q_EMIT mediaStateChanged();
    if (m_cameraRetiringCid.isEmpty()) {
        requestCameraAccess();
    } else {
        m_cameraFallbackPendingPortal = true;
        armCameraReopenDeadline();
    }
}

bool SfuCallController::cameraCaptureRegistered(const QString &cid) const
{
#ifdef HAVE_LIGHTNING_WEBRTC
    if (!m_engine.isNull())
        return m_engine->cameraCaptureRegistered(cid);
#else
    Q_UNUSED(cid);
#endif
    return true;
}

bool SfuCallController::cameraChosen() const
{
    if (m_cameraChosenForTest >= 0)
        return m_cameraChosenForTest == 1;
#ifdef HAVE_LIGHTNING_WEBRTC
    if (!m_engine.isNull()) {
        const SfuMediaEngine::DeviceChoice choice = m_engine->cameraChoice();
        return !choice.id.isEmpty() || choice.preferredMissing;
    }
#endif
    return false;
}

SfuCallController::LinuxShareRoute SfuCallController::linuxShareRoute(
    bool portalAvailable, const QString &platformName,
    const QString &sessionType, const QString &waylandDisplay,
    const QString &x11Display, bool captureElementPresent)
{
    if (portalAvailable)
        return LinuxShareRoute::Portal;

    // Wayland is refused before any X11 clause: there is no way to capture a
    // Wayland desktop without the portal, and XWayland provides a DISPLAY
    // whose root window is black, so an X11 pipeline would send a black
    // rectangle. Any of the three signals is enough.
    if (platformName.startsWith(QLatin1String("wayland"), Qt::CaseInsensitive)
        || sessionType.compare(QLatin1String("wayland"), Qt::CaseInsensitive)
            == 0
        || !waylandDisplay.isEmpty()) {
        return LinuxShareRoute::RefuseWaylandNeedsPortal;
    }

    if (x11Display.isEmpty())
        return LinuxShareRoute::RefuseNoDisplayServer;
    if (!captureElementPresent)
        return LinuxShareRoute::RefuseNoCaptureElement;
    return LinuxShareRoute::FallbackDisplays;
}

bool SfuCallController::portalFailureFallsBackToDisplays(
    const QString &category, const QString &platformName,
    const QString &sessionType, const QString &waylandDisplay,
    const QString &x11Display, bool captureElementPresent)
{
    static const QStringList kFallbackCategories{
        QStringLiteral("x11_unsupported"), QStringLiteral("session_refused"),
        QStringLiteral("no_answer"), QStringLiteral("timeout")};
    if (!kFallbackCategories.contains(category))
        return false;
    if (platformName.startsWith(QLatin1String("wayland"), Qt::CaseInsensitive)
        || sessionType.compare(QLatin1String("wayland"), Qt::CaseInsensitive)
            == 0
        || !waylandDisplay.isEmpty())
        return false;
    if (!platformName.startsWith(QLatin1String("xcb"), Qt::CaseInsensitive))
        return false;
    return !x11Display.isEmpty() && captureElementPresent;
}

QString SfuCallController::linuxShareRefusal(LinuxShareRoute route,
                                             bool sandboxed)
{
    switch (route) {
    case LinuxShareRoute::Portal:
    case LinuxShareRoute::FallbackDisplays:
        return {};
    case LinuxShareRoute::RefuseWaylandNeedsPortal:
        return tr("Screen sharing on Wayland needs xdg-desktop-portal, and "
                  "it isn't responding. Install or start the portal for your "
                  "desktop — for example xdg-desktop-portal-kde or "
                  "xdg-desktop-portal-gnome — then try again.");
    case LinuxShareRoute::RefuseNoCaptureElement:
        if (sandboxed) {
            return tr("Screen sharing isn't available in this sandboxed "
                      "(Flatpak or Snap) build on an X11 session: it can "
                      "only share through the desktop's screen-sharing "
                      "portal, and none is available, and GStreamer plugins "
                      "installed on your system cannot be used from the "
                      "sandbox. To share your screen, use the AppImage or a "
                      "distribution package of Lightning, which capture an "
                      "X11 screen directly, or log into a Wayland session, "
                      "where your desktop's portal provides screen sharing. "
                      "If your desktop's xdg-desktop-portal supports screen "
                      "casting on X11, make sure it is installed and "
                      "running.");
        }
        return tr("Screen sharing needs GStreamer's %1 element, which isn't "
                  "installed. Install the gst-plugins-good package and try "
                  "again.")
            .arg(QLatin1String(
                SfuMediaEngine::x11ScreenCaptureElementName()));
    case LinuxShareRoute::RefuseNoDisplayServer:
        return tr("Screen sharing isn't available: no display server was "
                  "found.");
    }
    return tr("Screen sharing isn't available on this desktop.");
}

QRect SfuCallController::validX11CaptureRect(const QRect &nativeGeometry)
{
    // No arithmetic: the rectangle must already be native and root-relative
    // (see nativeScreenRect()). Only refuses shapes ximagesrc cannot take;
    // its coordinates are unsigned, so a negative origin would wrap.
    if (nativeGeometry.width() <= 0 || nativeGeometry.height() <= 0)
        return {};
    if (nativeGeometry.x() < 0 || nativeGeometry.y() < 0)
        return {};
    return nativeGeometry;
}

QRect SfuCallController::nativeScreenRect(const QScreen *screen)
{
    if (!screen)
        return {};
#if defined(Q_OS_LINUX) && defined(LIGHTNING_HAVE_QPA_SCREEN)
    const QPlatformScreen *platform = screen->handle();
    if (!platform)
        return {};
    return validX11CaptureRect(platform->geometry());
#else
    Q_UNUSED(screen);
    return {};
#endif
}

QRect SfuCallController::physicalRectForScreenNamed(const QString &name)
{
    if (name.isEmpty())
        return {};
    const QList<QScreen *> screens = QGuiApplication::screens();
    for (const QScreen *screen : screens) {
        if (screen && screen->name() == name)
            return nativeScreenRect(screen);
    }
    return {};
}

void SfuCallController::offerLinuxDisplayPicker(bool autoSelectSingle)
{
#if defined(HAVE_LIGHTNING_WEBRTC) && !defined(Q_OS_WIN) && !defined(Q_OS_MACOS)
    if (m_state == State::Reconnecting) {
        Q_EMIT callFailed(shareWhileReconnectingMessage());
        return;
    }
    if (!populateLinuxDisplaySources()) {
        Q_EMIT callFailed(tr("No display is available to share."));
        return;
    }
    Q_EMIT screenShareSourcesChanged();
    if (autoSelectSingle && m_screenShareSources.size() == 1) {
        chooseScreenShareSource(0);
        return;
    }
    Q_EMIT screenShareSourcesAvailable();
#else
    Q_UNUSED(autoSelectSingle);
#endif
}

bool SfuCallController::populateLinuxDisplaySources()
{
    m_screenShareSources.clear();
    const QList<QScreen *> screens = QGuiApplication::screens();
    const QWindow *ownWindow = QGuiApplication::focusWindow();
    const QScreen *ownScreen = ownWindow ? ownWindow->screen() : nullptr;
    if (!ownScreen)
        ownScreen = QGuiApplication::primaryScreen();
    for (int i = 0; i < screens.size(); ++i) {
        const QScreen *screen = screens.at(i);
        if (!screen)
            continue;
        const QRect rect = nativeScreenRect(screen);
        if (!rect.isValid())
            continue;
        m_screenShareSources.append(QVariantMap{
            { QStringLiteral("index"), i },
            { QStringLiteral("name"), screen->name() },
            { QStringLiteral("application"), QString() },
            { QStringLiteral("geometry"), QStringLiteral("%1 x %2")
                                              .arg(rect.width())
                                              .arg(rect.height()) },
            { QStringLiteral("primary"),
              screen == QGuiApplication::primaryScreen() },
            { QStringLiteral("current"), screen == ownScreen },
            { QStringLiteral("nativeRect"), QStringLiteral("%1,%2,%3,%4")
                                                .arg(rect.x())
                                                .arg(rect.y())
                                                .arg(rect.width())
                                                .arg(rect.height()) },
        });
    }
    if (m_screenShareSources.isEmpty())
        return false;
#ifdef HAVE_LIGHTNING_WEBRTC
    m_screenShareSources.append(
        windowShareRows(lightning::wincap::enumerateWindows()));
#endif
    return true;
}

QVariantList SfuCallController::windowShareRows(
    const QList<lightning::wincap::WindowInfo> &windows)
{
    QSet<qint64> ourAncestors;
#ifdef HAVE_LIGHTNING_WEBRTC
    if (!windows.isEmpty())
        ourAncestors = lightning::shareaudio::ancestorsOf(
            QCoreApplication::applicationPid(),
            lightning::shareaudio::processParents());
#endif
    return windowShareRows(windows, ourAncestors);
}

QVariantList SfuCallController::windowShareRows(
    const QList<lightning::wincap::WindowInfo> &windows,
    const QSet<qint64> &ourAncestors)
{
    QVariantList rows;
    for (const lightning::wincap::WindowInfo &window : windows) {
        const bool containsUs =
            ourAncestors.contains(static_cast<qint64>(window.pid));
        rows.append(QVariantMap{
            { QStringLiteral("index"), -1 },
            { QStringLiteral("windowHandle"), window.handle },
            { QStringLiteral("name"), window.title },
            { QStringLiteral("application"), window.application },
            { QStringLiteral("geometry"),
              QStringLiteral("%1 x %2").arg(window.width).arg(window.height) },
            { QStringLiteral("primary"), false },
            { QStringLiteral("current"), false },
            // Windows keys share audio by executable; PipeWire streams are
            // matched to the window's process id instead.
            { QStringLiteral("audioAppKey"),
              containsUs ? QString() : window.executable },
            { QStringLiteral("audioPid"),
              containsUs ? qint64(0) : static_cast<qint64>(window.pid) },
            { QStringLiteral("audioAppContainsUs"), containsUs },
        });
    }
    return rows;
}

QString SfuCallController::shareSourceLabel(const QVariantMap &source)
{
    const QString name =
        source.value(QStringLiteral("name")).toString().trimmed();
    const QString application =
        source.value(QStringLiteral("application")).toString().trimmed();
    if (source.value(QStringLiteral("windowHandle")).toULongLong() == 0)
        return name;
    if (application.isEmpty())
        return name;
    if (name.isEmpty())
        return application;
    if (name.contains(application, Qt::CaseInsensitive))
        return name;
    return application + QStringLiteral(" — ") + name;
}

void SfuCallController::setScreenShareSourcesForTest(const QVariantList &rows)
{
    m_screenShareSources = rows;
    Q_EMIT screenShareSourcesChanged();
}

void SfuCallController::requestScreenShare()
{
#ifdef HAVE_LIGHTNING_WEBRTC
    if (m_handoffFence != HandoffFence::None)
        return;
    if (!active() || m_engine.isNull())
        return;
    if (m_state == State::Reconnecting) {
        Q_EMIT callFailed(shareWhileReconnectingMessage());
        return;
    }
    // Unknown counts as usable: the request itself is bounded and a missing
    // portal fails it with a category.
    const bool portalUsable = !m_portal.isNull()
        && m_portal->capability() != portal::Capability::Unavailable;
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
    if (!portalUsable) {
        qCWarning(lcSfuCall) << "screen share unavailable portal="
                             << !m_portal.isNull();
        Q_EMIT callFailed(
            tr("Screen sharing isn't available on this desktop."));
        return;
    }
#endif
    if (m_screenSharing)
        stopScreenShare();
    if (screenShareStarting()) {
        stopScreenShare();
        return;
    }
    m_screenShareSourceLabel.clear();
    qCInfo(lcSfuCall) << "screen share requested";
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
    m_screenShareSources.clear();
    const QList<QScreen *> screens = QGuiApplication::screens();
    const QWindow *ownWindow = QGuiApplication::focusWindow();
    const QScreen *ownScreen = ownWindow ? ownWindow->screen() : nullptr;
    if (!ownScreen)
        ownScreen = QGuiApplication::primaryScreen();
    for (int i = 0; i < screens.size(); ++i) {
        const QScreen *screen = screens.at(i);
        QSize g = screen->geometry().size() * screen->devicePixelRatio();
        int captureIndex = i;
        int pixelWidth = 0;
        int pixelHeight = 0;
        if (lightning::wincap::displayForDeviceName(screen->name(),
                                                    &captureIndex,
                                                    &pixelWidth,
                                                    &pixelHeight)
            && pixelWidth > 0 && pixelHeight > 0) {
            g = QSize(pixelWidth, pixelHeight);
        }
        m_screenShareSources.append(QVariantMap{
            { QStringLiteral("index"), captureIndex },
            { QStringLiteral("name"), screen->name() },
            { QStringLiteral("application"), QString() },
            { QStringLiteral("geometry"),
              QStringLiteral("%1 x %2").arg(g.width()).arg(g.height()) },
            { QStringLiteral("primary"),
              screen == QGuiApplication::primaryScreen() },
            { QStringLiteral("current"), screen == ownScreen },
        });
    }
    m_screenShareSources.append(
        windowShareRows(lightning::wincap::enumerateWindows()));

    if (m_screenShareSources.isEmpty()) {
        Q_EMIT callFailed(tr("No display is available to share."));
        return;
    }
    Q_EMIT screenShareSourcesChanged();
    if (m_screenShareSources.size() == 1) {
        chooseScreenShareSource(0);
        return;
    }
    Q_EMIT screenShareSourcesAvailable();
#else
    const LinuxShareRoute route = linuxShareRoute(
        portalUsable, QGuiApplication::platformName(),
        qEnvironmentVariable("XDG_SESSION_TYPE"),
        qEnvironmentVariable("WAYLAND_DISPLAY"),
        qEnvironmentVariable("DISPLAY"),
        SfuMediaEngine::elementAvailable(
            SfuMediaEngine::x11ScreenCaptureElementName()));
    qCInfo(lcSfuCall) << "screen share route=" << static_cast<int>(route);
    switch (route) {
    case LinuxShareRoute::Portal: {
        const bool x11FallbackPossible = portalFailureFallsBackToDisplays(
            QStringLiteral("no_answer"), QGuiApplication::platformName(),
            qEnvironmentVariable("XDG_SESSION_TYPE"),
            qEnvironmentVariable("WAYLAND_DISPLAY"),
            qEnvironmentVariable("DISPLAY"),
            SfuMediaEngine::elementAvailable(
                SfuMediaEngine::x11ScreenCaptureElementName()));
        constexpr int kX11PortalPreparationBoundMs = 8000;
        constexpr int kX11PortalPickerBoundMs = 30000;
        if (x11FallbackPossible)
            qCInfo(lcSfuCall) << "screen share portal bounded (X11 session) "
                                 "preparation-ms="
                              << kX11PortalPreparationBoundMs
                              << "picker-ms=" << kX11PortalPickerBoundMs;
        m_portal->requestShare(
            ScreenCastPortal::Monitor | ScreenCastPortal::Window,
            x11FallbackPossible ? kX11PortalPreparationBoundMs : 0,
            x11FallbackPossible ? kX11PortalPickerBoundMs : 0);
        Q_EMIT mediaStateChanged();
        return;
    }
    case LinuxShareRoute::FallbackDisplays:
        offerLinuxDisplayPicker(true);
        return;
    case LinuxShareRoute::RefuseWaylandNeedsPortal:
    case LinuxShareRoute::RefuseNoCaptureElement:
    case LinuxShareRoute::RefuseNoDisplayServer:
        Q_EMIT callFailed(linuxShareRefusal(route, runningSandboxed()));
        return;
    }
#endif
#endif
}

void SfuCallController::chooseScreenShareSource(int index)
{
#ifdef HAVE_LIGHTNING_WEBRTC
    if (m_screenShareSources.isEmpty())
        return;
    if (m_state == State::Reconnecting) {
        m_screenShareSources.clear();
        Q_EMIT screenShareSourcesChanged();
        Q_EMIT callFailed(shareWhileReconnectingMessage());
        return;
    }
    if (index < 0 || index >= m_screenShareSources.size()) {
        qCWarning(lcSfuCall) << "screen share source out of range";
        cancelScreenShareSelection();
        return;
    }
    const QVariantMap chosen = m_screenShareSources.at(index).toMap();
    const quint64 windowHandle =
        chosen.value(QStringLiteral("windowHandle")).toULongLong();
    const int displayIndex = chosen.value(QStringLiteral("index")).toInt();
    const bool isWindow = windowHandle != 0;

    QRect captureRect;
    bool displayGone = false;
#if !defined(Q_OS_WIN) && !defined(Q_OS_MACOS)
    if (!isWindow) {
        captureRect =
            physicalRectForScreenNamed(chosen.value(QStringLiteral("name"))
                                           .toString());
        displayGone = !captureRect.isValid();
    }
#endif

    m_screenShareSources.clear();
    Q_EMIT screenShareSourcesChanged();
    if (displayGone) {
        qCWarning(lcSfuCall) << "chosen display is no longer connected";
        Q_EMIT callFailed(tr("That display isn't connected any more."));
        return;
    }
    m_screenShareSourceLabel = shareSourceLabel(chosen);
    if (!startScreenShare(isWindow ? -1 : displayIndex, -1, windowHandle,
                          captureRect)) {
        m_screenShareSourceLabel.clear();
        Q_EMIT mediaStateChanged();
        Q_EMIT callFailed(isWindow
                              ? tr("Couldn't start sharing that window.")
                              : tr("Couldn't start sharing that display."));
    }
#else
    Q_UNUSED(index);
#endif
}

void SfuCallController::cancelScreenShareSelection()
{
    if (m_screenShareSources.isEmpty())
        return;
    m_screenShareSources.clear();
    Q_EMIT screenShareSourcesChanged();
}

bool SfuCallController::active() const
{
    return m_state != State::Idle && m_state != State::Ended
        && m_state != State::Failed;
}

bool SfuCallController::sfuSessionLive() const
{
    return active()
        && (m_state != State::Reconnecting
            || m_reconnectPhase == ReconnectPhase::Joined);
}

#ifdef LIGHTNING_ENABLE_SCREENSHOT_DEMO
void SfuCallController::startDemoCall(const QString &roomId,
                                      bool withScreenShare)
{
    if (roomId.isEmpty())
        return;
    m_roomId = roomId;
    m_demoCall = true;

    struct DemoPerson {
        const char *id;
        const char *name;
        const char *avatar;
        bool local;
        bool micMuted;
        bool hand;
    };
    static const DemoPerson kPeople[] = {
        { "@alex:lightning.example",   "Alex Morgan", "mxc://lightning.example/avatar-alex",   true,  false, false },
        { "@maya:lightning.example",   "Maya Chen",   "mxc://lightning.example/avatar-maya",   false, false, false },
        { "@jordan:lightning.example", "Jordan Lee",  "mxc://lightning.example/avatar-jordan", false, true,  true  },
        { "@sam:lightning.example",    "Sam Rivera",  "mxc://lightning.example/avatar-sam",    false, false, false },
        { "@aisha:lightning.example",  "Aisha Khan",  "mxc://lightning.example/avatar-aisha",  false, true,  false },
        { "@priya:lightning.example",  "Priya Shah",  "mxc://lightning.example/avatar-priya",  false, false, false },
    };

    QVector<CallParticipantRow> rows;
    rows.reserve(int(std::size(kPeople)));
    for (const DemoPerson &p : kPeople) {
        CallParticipantRow row;
        row.identity = QString::fromLatin1(p.id);
        row.sid = QStringLiteral("PA_demo_") + QString::fromLatin1(p.name)
                      .remove(QLatin1Char(' '));
        row.userId = QString::fromLatin1(p.id);
        row.displayName = QString::fromLatin1(p.name);
        row.avatarMxc = QString::fromLatin1(p.avatar);
        row.local = p.local;
        row.micKnown = true;
        row.micMuted = p.micMuted;
        row.cameraKnown = true;
        row.cameraOn = false;
        rows.append(row);
    }
    if (withScreenShare) {
        rows.resize(4);
        rows[1].screenSharing = true;
        rows[1].screenTrackKey = QStringLiteral("TR_demo_screen");
    }
    if (m_participantModel) {
        m_participantModel->applyParticipants(rows);
        for (const DemoPerson &p : kPeople) {
            if (p.hand)
                m_participantModel->setHandRaised(QString::fromLatin1(p.id),
                                                  true);
        }
        QHash<QString, bool> active;
        QHash<QString, qreal> level;
        active.insert(rows[1].sid, true);
        level.insert(rows[1].sid, 0.62);
        m_participantModel->applySpeakers(active, level);
    }
    rebuildShareModel();

    m_micMuted = false;
    m_cameraOn = false;
    m_screenSharing = false;
    clearScreenSharePaused();
    setState(State::Connected);
    Q_EMIT mediaStateChanged();
    Q_EMIT participantsChanged();
}

void SfuCallController::endDemoCall()
{
    if (!m_demoCall && m_state == State::Idle)
        return;
    m_demoCall = false;
    if (m_participantModel)
        m_participantModel->applyParticipants({});
    rebuildShareModel();
    m_screenSharing = false;
    clearScreenSharePaused();
    m_cameraOn = false;
    m_roomId.clear();
    setState(State::Idle);
    Q_EMIT mediaStateChanged();
    Q_EMIT participantsChanged();
}
#endif

void SfuCallController::setState(State state, const QString &error)
{
    if (m_state == state && m_lastError == error)
        return;
    const bool hadOutstandingFailure = m_failureAnnounced;
    m_state = state;
    m_lastError = error;
    if (!error.isEmpty()) {
        m_failureAnnounced = true;
        m_announcedFailure = error;
    }
    Q_EMIT stateChanged();

    const bool pastTheJoinGate = state == State::Authorizing
        || state == State::Connecting || state == State::Connected
        || state == State::Reconnecting;
    if (hadOutstandingFailure && error.isEmpty() && pastTheJoinGate) {
        m_failureAnnounced = false;
        qCInfo(lcSfuCall) << "the previous call failure no longer applies; "
                             "withdrawing it";
        withdrawNotice(m_announcedFailure);
        return;
    }
    if (state == State::Idle)
        m_failureAnnounced = false;
}

QString SfuCallController::userFacingError(const QString &category) const
{
    if (category == QLatin1String("membership_forbidden"))
        return tr("You don't have permission to join calls in this room. "
                  "A room admin can raise your power level in it; Lightning "
                  "can't change what call membership itself requires.");
    if (category == QLatin1String("forbidden")
        || category == QLatin1String("sfu_forbidden")
        || category == QLatin1String("publish_denied"))
        return tr("The calling service refused to connect you to this call.");
    if (category == QLatin1String("unsupported")
        || category == QLatin1String("sfu_not_found"))
        return tr("The calling service this call uses didn't answer. It's "
                  "chosen by whoever started the call, not by your "
                  "homeserver.");
    if (category == QLatin1String("unrecognized")
        || category == QLatin1String("not_found"))
        return tr("Your homeserver doesn't support Matrix calls.");
    if (category == QLatin1String("rate_limited"))
        return tr("Too many attempts. Try again in a moment.");
    if (category == QLatin1String("share_audio_failed"))
        return tr("Your screen is being shared without its sound — the "
                  "audio capture couldn't be started.");
    if (category == QLatin1String("share_audio_unavailable"))
        return tr("Your screen is being shared without its sound — this "
                  "system has no way to capture what it is playing.");
    if (category == QLatin1String("share_audio_apps_unavailable"))
        return tr("Your screen is being shared without its sound — the "
                  "apps you chose can't be captured on this system.");
    if (category == QLatin1String("focus_unroutable"))
        return tr("This call's service is on a private network address, "
                  "which Lightning won't connect to. Whoever set up the call "
                  "needs to give it an address reachable from the internet.");

    if (category == QLatin1String("focus_unresolved")
        || category == QLatin1String("focus_resolve_timeout"))
        return tr("Lightning couldn't look up this call's service. Its name "
                  "doesn't resolve, or this network's DNS isn't answering.");
    if (category == QLatin1String("focus_private_name"))
        return tr("This call's service is advertised under a name that only "
                  "means \"this computer\", so Lightning won't connect to "
                  "it. Whoever set up the call needs to give it a real "
                  "address.");
    if (category == QLatin1String("sfu_unreachable"))
        return tr("This network has no route to the call's service. If "
                  "you're on a VPN or a restricted network, that's the "
                  "first thing to check.");
    if (category == QLatin1String("sfu_refused_connection"))
        return tr("The call's service refused the connection — nothing is "
                  "listening at the address it published.");
    if (category == QLatin1String("connect_blocked"))
        return tr("Something on this computer blocked the connection to the "
                  "call's service — a firewall or a security policy.");
    if (category == QLatin1String("connect_timeout"))
        return tr("The call's service didn't answer at any of its addresses "
                  "in time.");
    if (category == QLatin1String("tls_failed"))
        return tr("Lightning couldn't open a secure connection to the "
                  "call's service. Its certificate or its TLS setup was "
                  "refused.");
    if (category == QLatin1String("ws_rejected")
        || category == QLatin1String("ws_handshake_failed"))
        return tr("The call's service answered, but not as a call service. "
                  "Something between you and it — a proxy or a sign-in "
                  "portal — may be intercepting the connection.");
    if (category == QLatin1String("network")
        || category == QLatin1String("connect_failed")
        || category == QLatin1String("connection_lost")
        || category == QLatin1String("transport_failed")
        || category == QLatin1String("send_failed"))
        return tr("Couldn't connect to the call.");
    if (category == QLatin1String("server_error"))
        return tr("The calling service is having trouble.");
    if (category == QLatin1String("invalid")
        || category == QLatin1String("invalid_transport")
        || category == QLatin1String("invalid_request")
        || category == QLatin1String("focus_url_invalid")
        || category == QLatin1String("ws_frame_too_large")
        || category == QLatin1String("unknown"))
        return tr("This call's service isn't set up correctly, so Lightning "
                  "couldn't connect to it.");
    if (category == QLatin1String("screen_share_session_closed"))
        return tr("Your desktop ended screen sharing. Choose a source to share again.");
    if (category == QLatin1String("screen_share_source_closed"))
        return tr("The window you were sharing was closed.");
    if (category == QLatin1String("screen_share_source_lost"))
        return tr("Screen sharing stopped: what you were sharing is no "
                  "longer available.");
    if (category.startsWith(QLatin1String("screen_share")))
        return tr("Screen sharing couldn't start.");
    if (category == QLatin1String("camera_source_closed"))
        return tr("Your camera stopped.");
    if ((category == QLatin1String("camera_failed")
         || category == QLatin1String("camera_no_frames"))
        && sandboxenv::isSnap()) {
        return tr("Your camera isn't available. Lightning is a snap: run "
                  "snap connect lightning:camera");
    }
    if (category == QLatin1String("camera_failed"))
        return tr("Your camera isn't available.");
    if (category == QLatin1String("camera_busy"))
        return tr("Lightning couldn't open the camera. It may be in use by "
                  "another app, or unplugged.");
    if (category == QLatin1String("camera_no_frames"))
        return tr("The camera sent no picture. If it's a virtual camera, "
                  "make sure something is feeding it.");
    if (category == QLatin1String("camera_not_allowed"))
        return tr("Camera permission was denied. Check your desktop’s camera privacy settings, then turn the camera on again.");
    if (category.startsWith(QLatin1String("camera_portal_"))) {
        const QString notice =
            cameraPortalNotice(category, sandboxenv::isFlatpak());
        if (!notice.isEmpty())
            return notice;
    }
    if (category == QLatin1String("camera_unavailable"))
        return tr("The camera you chose isn't available, so no camera was "
                  "turned on. Choose a camera in Settings.");
    if (category == QLatin1String("camera_list_unavailable"))
        return tr("Lightning couldn't read the list of cameras, so no camera "
                  "was turned on. Restart Lightning, or choose the system "
                  "default camera in Settings.");
    if (category == QLatin1String("audio_source_failed"))
        return tr("Your microphone isn't available.");
    if (category == QLatin1String("echo_cancellation_failed"))
        return tr("Echo cancellation stopped working and is off for this "
                  "call. Others can still hear you.");
    return tr("The call ended unexpectedly.");
}

QString SfuCallController::joinRefusalMessage(const QString &block)
{
    if (block == QLatin1String("unsupported"))
        return tr("This build can't join Matrix calls.");
    if (block == QLatin1String("undiscovered"))
        return tr("Still checking whether calling is available here. Try "
                  "again in a moment.");
    if (block == QLatin1String("no_transport"))
        return tr("There's no Matrix calling service on this homeserver.");
    if (block == QLatin1String("discovery_failed"))
        return tr("Lightning couldn't check whether calling is available "
                  "here.");
    if (block == QLatin1String("session_closed"))
        return tr("This call has ended.");
    if (block == QLatin1String("no_media_transport"))
        return tr("This build has no calling media support.");
    if (block == QLatin1String("network_route"))
        return tr("Calls aren't available while this account uses a proxy.");
    if (block == QLatin1String("media_encryption_unavailable"))
        return tr("This room is encrypted, and encrypted calls aren't "
                  "available yet on this build.");
    if (block == QLatin1String("unresolved_trust"))
        return tr("Joining is paused until the identities here are verified.");
    if (block == QLatin1String("no_permission"))
        return tr("You don't have permission to start or join calls in this "
                  "room. A room admin can raise your power level in it.");
    return tr("This call can't be joined right now.");
}

bool SfuCallController::startsCallForAnnouncement(
    const QVariantList &participants)
{
    for (const QVariant &row : participants) {
        if (!row.toMap().value(QStringLiteral("ownDevice")).toBool())
            return false;
    }
    return true;
}

QString SfuCallController::announcementTypeFor(const RoomInfo &room)
{
    return calls::oneToOneDmPeer(room).isEmpty()
        ? QStringLiteral("notification")
        : QStringLiteral("ring");
}

void SfuCallController::refuseJoin(const QString &message, bool announce)
{
    if (active()) {
        qCWarning(lcSfuCall) << "join refused while a call is active; "
                                "keeping that call";
        m_failureAnnounced = true;
        m_announcedFailure = message;
        Q_EMIT callFailed(message);
        return;
    }
    setState(State::Failed, message);
    if (announce)
        Q_EMIT callFailed(m_lastError);
}

void SfuCallController::resetKeyLane()
{
    m_useKeyTimer.stop();
    m_keySwitchFallbackTimer.stop();
    m_unaddressableLogged = -1;
    m_newestKey.raw.fill('\0');
    m_newestKey = OutboundKey{};
    m_adoptedKeySerial = 0;
    m_adoptedKeyIndex = -1;
    m_keyRecipients.clear();
    m_keyHolders.clear();
    m_answeredKeyRecipients.clear();
    m_adoptedKeyRecipients.clear();
    m_keySwitchConfirming = false;
    m_keySwitchConfirmed = false;
    m_deliveredKeyIndex = -1;
    m_keySendOps.clear();
    m_keyResendBackoff.clear();
    m_keyResendsHeldBack = 0;
}

void SfuCallController::noteKeyDeliveryFailed(const QString &device)
{
    KeyResendBackoff &backoff = m_keyResendBackoff[device];
    ++backoff.failures;
    qint64 gap = 0;
    if (backoff.failures >= 2) {
        const int shift = qMin(backoff.failures - 2, 16);
        gap = qMin<qint64>(qint64(m_keyResendBaseMs) << shift,
                           kKeyResendCeilingMs);
    }
    backoff.notBeforeMs = m_keyClock.elapsed() + gap;
}

bool SfuCallController::join(const QString &roomId, bool withVideo)
{
    return joinRoom(roomId, withVideo, false);
}

bool SfuCallController::joinForHandoff(const QString &roomId, bool microphone,
                                       bool camera)
{
    return joinRoom(roomId, false, true, microphone, camera);
}

bool SfuCallController::joinRoom(const QString &roomId, bool withVideo,
                                 bool forHandoffTarget, bool targetMicrophone,
                                 bool targetCamera)
{
    if (roomId.isEmpty())
        return false;
    if (!m_client || !m_client->supportsSfu()) {
        refuseJoin(tr("This build can't join Matrix calls."), false);
        return false;
    }
#ifndef HAVE_LIGHTNING_WEBRTC
    refuseJoin(tr("This build has no calling media support."), false);
    return false;
#else
    if (m_engine.isNull()) {
        qCWarning(lcSfuCall) << "join refused: no media engine";
        refuseJoin(tr("This build has no calling media support."), false);
        return false;
    }
    if (!m_rtc) {
        qCWarning(lcSfuCall) << "join refused: no rtc controller";
        refuseJoin(tr("Calling isn't ready yet."), false);
        return false;
    }

    // Every join block refuses, and fails closed. An encrypted room whose
    // media cannot be encrypted must never be joined in the clear, and no
    // membership may be published for a session we cannot join.
    const QString block = m_rtc->joinBlockReason(roomId);
    if (!block.isEmpty()) {
        qCWarning(lcSfuCall) << "join refused: block=" << block;
        refuseJoin(joinRefusalMessage(block), true);
        return false;
    }

    // A handoff target fence armed before this join survives tearing down
    // the call it replaces; an ordinary join abandons an armed target.
    const bool restoreTarget = forHandoffTarget
        && m_handoffFence == HandoffFence::Target && m_handoffTargetToken != 0;
    const quint64 targetToken = m_handoffTargetToken;
    const bool targetPending = m_targetReleasePending;
    const bool targetPendingPriorMicrophone = m_targetPendingPriorMicrophone;
    const bool targetPendingPriorCamera = m_targetPendingPriorCamera;
    const bool targetPendingCameraPermitted = m_targetPendingCameraPermitted;
    const bool targetStopped = m_targetStopped;
    if (!forHandoffTarget) {
        clearHandoffTargetJoin();
        resetHandoffStateMachines();
    }

    if (active())
        teardown(State::Ended);

    if (restoreTarget) {
        m_handoffFence = HandoffFence::Target;
        m_handoffTargetToken = targetToken;
        m_targetLocalIntent = {targetMicrophone, targetCamera, false};
        m_targetTransportReady = false;
        m_targetReleasePending = targetPending;
        m_targetPendingPriorMicrophone = targetPendingPriorMicrophone;
        m_targetPendingPriorCamera = targetPendingPriorCamera;
        m_targetPendingCameraPermitted = targetPendingCameraPermitted;
        m_targetPendingIntent = targetPending
            ? effectiveHandoffTargetIntent(targetPendingPriorMicrophone,
                                           targetPendingPriorCamera,
                                           targetPendingCameraPermitted)
            : HandoffIntentState{};
        m_targetStopped = targetStopped;
    } else if (forHandoffTarget) {
        m_handoffTargetToken = ++m_handoffTargetSerial;
        if (m_handoffTargetToken == 0)
            m_handoffTargetToken = ++m_handoffTargetSerial;
        m_targetLocalIntent = {targetMicrophone, targetCamera, false};
        m_targetPendingIntent = {};
        m_targetPendingPriorMicrophone = false;
        m_targetPendingPriorCamera = false;
        m_targetPendingCameraPermitted = false;
        m_targetReleasePending = false;
        m_targetStopped = false;
        m_targetTransportReady = false;
        m_handoffFence = HandoffFence::Target;
    }

    m_rtc->forgetUnresolvedIdentityDiagnostics();

    qCInfo(lcSfuCall) << "join begin encrypted="
                      << m_rtc->roomEncrypted(roomId)
                      << "focus=" << (m_rtc->focusUrlFor(roomId).isEmpty()
                                      ? QStringLiteral("<none>")
                                      : QStringLiteral("<set>"));
    ++m_generation;
    m_handsReadOp = 0;
    ++m_deviceFallbackToken;
    m_waitingPortalReleaseCid.clear();
    m_releasedPortalCid.clear();
    stopReconnect();
    m_shareSourceReusable = false;
    m_transportEverConnected = false;
    m_transportStates.clear();
    m_reconnectEpisodeStarts.clear();
    m_roomId = roomId;
    m_withVideo = withVideo;
    m_cameraOn = withVideo;
    if (m_handoffFence == HandoffFence::Target) {
        m_micMuted = true;
        m_cameraOn = false;
    }
    m_cameraFellBack = false;
    m_cameraFellBackToPortal = false;
    m_screenSharing = false;
    clearScreenSharePaused();
    m_handRaised = false;
    m_handReactionId.clear();
    m_handOp = 0;
    m_handReactions.clear();
    m_pendingAnnotations.clear();
    m_reactionOp = 0;
    m_lastReactionSentMs = 0;
    m_participants.clear();
    m_remoteTrackMuted.clear();
    m_publisherParticipants.clear();
    m_inboundRingKeys.clear();
    m_inboundKeyInstalls = 0;
    clearIdentityReconciliationState();
    m_pendingTrustRefusals.clear();
    m_pendingTrustRefusalSequence = 0;
    if (!m_blockedMediaTracks.isEmpty() || !m_trustRefusedPeers.isEmpty()) {
        m_blockedMediaTracks.clear();
        m_trustRefusedPeers.clear();
        Q_EMIT remoteMediaBlockedChanged();
    }
    m_retiredProbeLimits.clear();
    m_streamOwners.clear();
    if (m_microphoneSilent) {
        m_microphoneSilent = false;
        Q_EMIT microphoneSilentChanged();
    }
    resetMicrophoneLevel();
    setNoiseSuppressionFailedMode(QString());
    expireParkedKeys();
    m_speaking.clear();
    m_speakingLevel.clear();
    m_connectionQuality.clear();
    if (m_participantModel)
        m_participantModel->clear();
    if (m_shareModel)
        m_shareModel->clear();
    if (m_stageState)
        m_stageState->clear();
    m_publishedTrackIds.clear();
    m_publishedTrackSids.clear();
    m_shareVolumes.clear();
    m_engineParticipantVolume.clear();
    m_engineShareVolume.clear();
    m_audioCid.clear();
    m_cameraCid.clear();
    m_screenCid.clear();
    m_membershipEventId.clear();
    m_membershipPublished = false;
    m_delayId.clear();
    m_delayedCategory.clear();
    m_ownIdentity.clear();
    m_mediaEncrypted = false;
    resetKeyLane();
    m_playbackLostAnnounced = false;
    m_cameraNoticeCategory.clear();
    m_cameraNoticeCid.clear();
    m_candidatesSent = 0;
    m_lastPublishMs = 0;
    m_membershipAcceptedMs = 0;
    m_membershipLongExpiryUnguarded = false;
    m_refreshOp = 0;
    resetKeyRepair();
    m_delayedRestartOp = 0;
    supersedeOwedRetractionFor(roomId);

    m_roomEncrypted = m_rtc->roomEncrypted(roomId);
    m_engine->setEncryptionRequired(m_roomEncrypted);
    m_engine->clearKeys();

    ++m_callGeneration;
    m_callGenerationArmed = true;
    m_publishFallbackTried = false;
    m_publicationProtocol.clear();
    m_stableFallbackTried = false;
    m_sfuGeneration = 0;
    m_connectionFocusUrls.clear();
    clearSubscriberEngines();
    m_focusUrl = m_rtc->focusUrlFor(roomId);

    setState(State::Preparing);
    Q_EMIT mediaStateChanged();
    Q_EMIT participantsChanged();

    m_announceOnPublish =
        m_rtc && startsCallForAnnouncement(m_rtc->participants(roomId));
    m_announceIntent = withVideo ? QStringLiteral("video")
                                 : QStringLiteral("audio");

    m_publicationProtocol =
        publicationProtocolFor(m_rtc.data(), roomId, m_focusUrl);
    m_publishOp = m_client->rtcPublishMembership(
        roomId, m_focusUrl, withVideo ? QStringLiteral("video")
                                      : QStringLiteral("audio"),
        !m_rtc->ownFocusUrlFor().isEmpty()
            && RtcController::sameFocusUrl(m_focusUrl, m_rtc->ownFocusUrlFor())
            && (!m_rtc->usesLegacyFocusFor(roomId) || m_publishFallbackTried),
        false, m_publicationProtocol);
    qCInfo(lcSfuCall) << "membership publish op=" << m_publishOp;
    if (m_publishOp == 0) {
        teardown(State::Failed, tr("Couldn't announce you in the call."));
        Q_EMIT callFailed(m_lastError);
        return false;
    }
    return true;
#endif
}

namespace {
QString membershipRefusalCategory(const QString &category)
{
    if (category == QLatin1String("forbidden"))
        return QStringLiteral("membership_forbidden");
    if (category == QLatin1String("sticky_unsupported"))
        return QStringLiteral("unrecognized");
    return category;
}
}

namespace {
struct MembershipSettleGuard
{
    SfuCallController *controller;
    bool pendingBefore;
    explicit MembershipSettleGuard(SfuCallController *c)
        : controller(c), pendingBefore(c->membershipWritesPending())
    {
    }
    ~MembershipSettleGuard()
    {
        if (pendingBefore && !controller->membershipWritesPending())
            Q_EMIT controller->membershipWritesSettled();
    }
};
}

void SfuCallController::onMembershipPublished(quint64 opId, bool ok,
                                              const QString &category,
                                              const QString &eventId,
                                              const QString &delayId,
                                              const QString &delayedCategory)
{
    const MembershipSettleGuard settle(this);
    if (opId == 0)
        return;
    const bool repairOp = opId == m_keyRepair.opId;
    const bool staleRepairOp = opId == m_keyRepairStaleOp;
    if (!repairOp && !staleRepairOp && opId != m_abandonedPublishOp
        && opId != m_refreshOp && opId != m_publishOp) {
        return;
    }
    if (!delayId.isEmpty())
        m_delayedCategory.clear();
    else if (!delayedCategory.isEmpty())
        m_delayedCategory = delayedCategory;
    if (m_abandonedPublishOp != 0 && opId == m_abandonedPublishOp) {
        const QString room = m_abandonedPublishRoomId;
        m_abandonedPublishOp = 0;
        m_abandonedPublishRoomId.clear();
        if (!ok && eventId.isEmpty()) {
            qCInfo(lcSfuCall)
                << "an abandoned membership publish was refused; nothing to "
                   "retract category=" << category;
            return;
        }
        if (active() && room == m_roomId) {
            qCInfo(lcSfuCall)
                << "a membership publish from a previous join landed while "
                   "we are back in the same room; its state event has "
                   "already been replaced by this call's own";
            return;
        }
        qCWarning(lcSfuCall)
            << "a membership publish landed AFTER we left; retracting it "
               "delayed=" << !delayId.isEmpty()
            << "delayed_reason=" << m_delayedCategory;
        startRetraction(room, delayId, QDateTime::currentMSecsSinceEpoch(),
                        !ok && delayId.isEmpty());
        return;
    }
    if (repairOp || staleRepairOp) {
        if (staleRepairOp)
            m_keyRepairStaleOp = 0;
        if (!active())
            return;
        if (ok) {
            m_membershipPublished = true;
            m_membershipAcceptedMs = QDateTime::currentMSecsSinceEpoch();
            m_membershipLongExpiryUnguarded = false;
            m_delayId = delayId;
        } else if (!eventId.isEmpty() && delayId.isEmpty()) {
            m_membershipAcceptedMs = QDateTime::currentMSecsSinceEpoch();
            m_membershipLongExpiryUnguarded = true;
            m_delayId.clear();
        }
        if (repairOp) {
            m_keyRepairTimeoutTimer.stop();
            m_keyRepair.opId = 0;
            const bool accepted = ok || !eventId.isEmpty();
            if (accepted || m_keyRepair.indeterminate)
                consumeKeyRepairAttempt();
            if (!accepted && m_keyRepair.state == KeyRepairStatus::Requested) {
                m_keyRepair.state = m_keyRepair.indeterminate
                    ? KeyRepairStatus::Indeterminate : KeyRepairStatus::Failed;
            }
            Q_EMIT callKeyRepairChanged();
        }
        qCInfo(lcSfuCall) << "fresh membership for call key repair published ok="
                         << ok << "category=" << category;
        return;
    }
    if (m_refreshOp != 0 && opId == m_refreshOp) {
        m_refreshOp = 0;
        Q_EMIT callKeyRepairChanged();
        if (!active())
            return;
        if (!ok) {
            qCWarning(lcSfuCall)
                << "membership refresh FAILED category=" << category;
            if (!eventId.isEmpty() && delayId.isEmpty()) {
                m_membershipAcceptedMs = QDateTime::currentMSecsSinceEpoch();
                m_membershipLongExpiryUnguarded = true;
            }
            return;
        }
        m_membershipPublished = true;
        m_membershipAcceptedMs = QDateTime::currentMSecsSinceEpoch();
        m_membershipLongExpiryUnguarded = false;
        m_delayId = delayId;
        qCInfo(lcSfuCall) << "membership refreshed delayed="
                          << !delayId.isEmpty()
                          << "delayed_reason=" << m_delayedCategory;
        return;
    }
    if (opId != m_publishOp)
        return;
    m_publishOp = 0;
    qCInfo(lcSfuCall) << "membership published ok=" << ok
                      << "category=" << category
                      << "delayed=" << !delayId.isEmpty()
                      << "delayed_reason=" << m_delayedCategory;
    if (ok || !eventId.isEmpty()) {
        m_membershipPublished = true;
        m_membershipAcceptedMs = QDateTime::currentMSecsSinceEpoch();
        m_membershipLongExpiryUnguarded = !ok && delayId.isEmpty();
    }
    if (m_state != State::Preparing)
        return;
    if (!ok) {
        if (((category == QLatin1String("sticky_unsupported")
              && stablePublicationLatched(m_publicationProtocol))
             || category == QLatin1String("publication_conflict"))
            && !m_stableFallbackTried && eventId.isEmpty() && m_client) {
            // Nothing was sent on the latched lane, so this call can still
            // join on the other lane without dual-publishing.
            m_stableFallbackTried = true;
            m_publicationProtocol =
                stablePublicationLatched(m_publicationProtocol)
                    ? QStringLiteral("legacy3401")
                    : QStringLiteral("stable4143");
            m_publishOp = m_client->rtcPublishMembership(
                m_roomId, m_focusUrl, m_announceIntent,
                m_rtc && !m_rtc->ownFocusUrlFor().isEmpty()
                    && RtcController::sameFocusUrl(m_focusUrl,
                                                   m_rtc->ownFocusUrlFor())
                    && (!m_rtc->usesLegacyFocusFor(m_roomId)
                        || m_publishFallbackTried),
                false, m_publicationProtocol);
            if (m_publishOp != 0)
                return;
            m_publishOp = 0;
        }
        const QString reported = membershipRefusalCategory(category);
        qCWarning(lcSfuCall)
            << "membership REFUSED by the homeserver category=" << category
            << "reportedAs=" << reported;
        const QString refusedRoom = m_roomId;
        teardown(State::Failed, userFacingError(reported));
        Q_EMIT callFailed(m_lastError);
        if (m_rtc)
            m_rtc->noteMembershipRefused(refusedRoom, category);
        return;
    }
    m_membershipEventId = eventId;

    if (m_announceOnPublish && m_client && !m_membershipEventId.isEmpty()) {
        m_announceOnPublish = false;
        const QString type =
            announcementTypeFor(m_client->roomInfo(m_roomId));
        const quint64 op = m_client->rtcNotify(
            m_roomId, type, m_announceIntent, kAnnounceLifetimeMs,
            m_membershipEventId);
        const QString peer =
            calls::oneToOneDmPeer(m_client->roomInfo(m_roomId));
        if (!peer.isEmpty()) {
            m_announceOp = op;
            m_announcePeer = peer;
        }
        qCInfo(lcSfuCall) << "call announced to the room op=" << op
                          << "intent=" << m_announceIntent
                          << "type=" << type;
    }
    m_delayId = delayId;
    if (delayId.isEmpty()) {
        qCWarning(lcSfuCall)
            << "no MSC4140 delayed retraction armed — an unclean exit will "
               "leave this membership until it expires";
    }
    m_lastPublishMs = QDateTime::currentMSecsSinceEpoch();
    m_refreshTimer.start();

    if (m_client && !m_roomId.isEmpty())
        m_handsReadOp = m_client->rtcReadRaisedHands(m_roomId);

    if (m_focusUrl.isEmpty()) {
        teardown(State::Failed,
                 tr("Calling isn't available on this homeserver."));
        Q_EMIT callFailed(m_lastError);
        return;
    }
    setState(State::Authorizing);
    const quint64 connectOp = connectFocusPlan();
    qCInfo(lcSfuCall) << "sfu connect op=" << connectOp;
    if (connectOp == 0) {
        teardown(State::Failed, tr("Couldn't connect to the call."));
        Q_EMIT callFailed(m_lastError);
    }
}

void SfuCallController::clearSubscriberEngines()
{
    m_subscriberParticipants.clear();
    m_subscriberResumeSnapshotPending.clear();
    m_connectionOwnIdentity.clear();
#ifdef HAVE_LIGHTNING_WEBRTC
    const auto engines = m_subscriberEngines;
    m_subscriberEngines.clear();
    for (const auto &engine : engines) {
        if (!engine.isNull()) {
            engine->stop();
            engine->deleteLater();
        }
    }
#else
    m_subscriberEngines.clear();
#endif
}

void SfuCallController::logRemoteSubscription(
    int id, const QString &sid, const QString &trackSid, const QString &kind) const
{
    const QString routedSid = id == 0 ? sid
        : QStringLiteral("c%1:").arg(id) + sid;
    const auto connectionRows = id == 0 ? m_publisherParticipants
        : m_subscriberParticipants.value(id);
    for (const QVariantMap &row : connectionRows) {
        if (row.value(QStringLiteral("sid")).toString() != routedSid)
            continue;
        const QString identity = row.value(QStringLiteral("identity")).toString();
        if (identity.isEmpty())
            break;
        bool trackMatched = false;
        for (const QVariant &trackValue : row.value(QStringLiteral("tracks")).toList()) {
            const QString knownSid = trackValue.toMap()
                .value(QStringLiteral("sid")).toString();
            const QString routedTrackSid = id == 0 ? trackSid
                : QStringLiteral("c%1:").arg(id) + trackSid;
            if (!trackSid.isEmpty() && knownSid == routedTrackSid) {
                trackMatched = true;
                break;
            }
        }
        const QByteArray hash = QCryptographicHash::hash(
            identity.toUtf8(), QCryptographicHash::Sha256).toHex().left(12);
        qCInfo(lcSfuCall) << "remote receive pad installed"
            << "connection=" << id << "participantHash=" << hash
            << "trackMatched=" << trackMatched << "kind=" << kind;
        return;
    }
    qCInfo(lcSfuCall) << "remote receive pad unattributed"
                      << "connection=" << id << "kind=" << kind;
}

void SfuCallController::updateSubscriberParticipants(
    int id, const QVariantList &rows, bool replace)
{
    QVariantList previous;
    for (const QVariantMap &row : m_subscriberParticipants.value(id))
        previous.append(row);
    const QString expectedOwn = m_client
        ? m_client->currentUserId() + QLatin1Char(':')
            + m_client->currentDeviceId() : QString();
    const auto ownIdentity = [this, id, &expectedOwn](const QString &identity) {
        return !identity.isEmpty()
            && (identity == m_connectionOwnIdentity.value(id)
                || identity == m_ownIdentity || identity == expectedOwn);
    };
    QSet<QString> present;
    bool confirmedSnapshot = replace;
    for (const QVariant &value : rows) {
        const QString identity =
            value.toMap().value(QStringLiteral("identity")).toString();
        if (!identity.isEmpty())
            present.insert(identity);
        if (!confirmedSnapshot
            && m_subscriberResumeSnapshotPending.contains(id)
            && ownIdentity(identity))
            confirmedSnapshot = true;
    }
    retireRemovedCaptionTracks(id, previous, rows, confirmedSnapshot);
    if (confirmedSnapshot) {
        m_subscriberResumeSnapshotPending.remove(id);
        // The resume snapshot lists everyone on this connection, us included.
        for (auto it = m_subscriberParticipants[id].begin();
             it != m_subscriberParticipants[id].end();) {
            if (present.contains(it.key()))
                ++it;
            else
                it = m_subscriberParticipants[id].erase(it);
        }
    }
    if (replace)
        m_subscriberParticipants.remove(id);
    auto &known = m_subscriberParticipants[id];
    QVariantList forwarded;
    for (const QVariant &value : rows) {
        QVariantMap row = value.toMap();
        const QString identity = row.value(QStringLiteral("identity")).toString();
        if (identity.isEmpty() || identity == m_connectionOwnIdentity.value(id)
            || identity == m_ownIdentity || identity == expectedOwn)
            continue;
        if (row.value(QStringLiteral("state")).toString()
            == QLatin1String("disconnected")) {
            known.remove(identity);
        } else if (known.size() < kMaxParticipants || known.contains(identity)) {
            const QString prefix = QStringLiteral("c%1:").arg(id);
            const QString sid = row.value(QStringLiteral("sid")).toString();
            if (!sid.isEmpty())
                row.insert(QStringLiteral("sid"), prefix + sid);
            QVariantList tracks;
            for (const QVariant &trackValue : row.value(QStringLiteral("tracks")).toList()) {
                QVariantMap track = trackValue.toMap();
                const QString trackSid = track.value(QStringLiteral("sid")).toString();
                if (!trackSid.isEmpty())
                    track.insert(QStringLiteral("sid"), prefix + trackSid);
                tracks.append(track);
            }
            row.insert(QStringLiteral("tracks"), tracks);
            known.insert(identity, row);
        } else {
            continue;
        }
        if (row.value(QStringLiteral("state")).toString()
            != QLatin1String("disconnected"))
            forwarded.append(row);
    }
    noteRemoteTrackMutes(forwarded, id);
    onSfuParticipants({});
}

quint64 SfuCallController::connectFocusPlan()
{
    if (!m_client || m_focusUrl.isEmpty())
        return 0;
    clearSubscriberEngines();
    m_sfuGeneration = 0;
    m_connectionFocusUrls = {m_focusUrl};
    for (const QString &url : m_rtc ? m_rtc->subscriberFocusUrlsFor(m_roomId)
                                    : QStringList()) {
        if (!containsFocusUrl(m_connectionFocusUrls, url)
            && m_connectionFocusUrls.size() < 8)
            m_connectionFocusUrls.append(url);
    }
#ifdef HAVE_LIGHTNING_WEBRTC
    for (int id = 1; id < m_connectionFocusUrls.size(); ++id) {
        auto *engine = new SfuMediaEngine(this);
        m_subscriberEngines.insert(id, engine);
        engine->setVideoRouter(m_videoRouter);
        engine->setReceiveNamespace(QStringLiteral("c%1:").arg(id));
        applyCaptionTap(engine);
        engine->setEncryptionRequired(m_roomEncrypted);
        if (!m_engine.isNull()) {
            engine->setPreferredDevices(m_engine->cameraChoice(),
                                        m_engine->microphoneChoice(),
                                        m_engine->speakerChoice());
            engine->setTestSourceMode(m_engine->testSourceMode());
            engine->shareEchoReferenceFrom(*m_engine);
            engine->setVoiceProcessing(m_settings && m_settings->echoCancellation(), false);
        }
        engine->setOutputMuted(m_deafened);
        replayInboundKeys(engine);
        const quint64 callGeneration = m_callGeneration;
        connect(engine, &SfuMediaEngine::localDescription, this,
                [this, engine, id, callGeneration](int target,
                    const QString &kind, const QString &sdp) {
                    if (!m_client || m_callGeneration != callGeneration
                        || m_subscriberEngines.value(id) != engine)
                        return;
                    m_client->sfuLocalDescriptionFor(
                        m_sfuGeneration, id, kind,
                        target == 0 ? QStringLiteral("publisher")
                                    : QStringLiteral("subscriber"), sdp);
                });
        connect(engine, &SfuMediaEngine::localCandidate, this,
                [this, engine, id, callGeneration](int target,
                    const QString &candidate) {
                    if (!m_client || m_callGeneration != callGeneration
                        || m_subscriberEngines.value(id) != engine)
                        return;
                    m_client->sfuLocalCandidateFor(
                        m_sfuGeneration, id,
                        target == 0 ? QStringLiteral("publisher")
                                    : QStringLiteral("subscriber"), candidate);
                });
        connect(engine, &SfuMediaEngine::remoteTrackAdded, this,
                [this, id](const QString &sid, const QString &mid, const QString &kind) {
                    logRemoteSubscription(id, sid, mid, kind);
                    if (m_engine && kind == QLatin1String("audio"))
                        m_engine->engageEchoCancellation();
                });
        connect(engine, &SfuMediaEngine::failed, this,
                [this, engine, id, callGeneration](const QString &category) {
                    if (m_callGeneration == callGeneration
                        && m_subscriberEngines.value(id) == engine && active())
                        beginReconnect(category);
                });
        connect(engine, &SfuMediaEngine::transportStateChanged, this,
                [this, engine, id, callGeneration](int target,
                                                   const QString &state) {
                    if (m_callGeneration != callGeneration
                        || m_subscriberEngines.value(id) != engine || !active())
                        return;
                    if (target == 1) {
                        qCInfo(lcSfuCall) << "subscriber transport"
                                          << "connection=" << id
                                          << "state=" << state;
                        if (state == QLatin1String("failed"))
                            beginReconnect(QStringLiteral("subscriber_ice_failed"));
                    }
                });
    }
#endif
    return m_client->sfuConnectMany(m_connectionFocusUrls, m_roomId);
}

void SfuCallController::onSfuConnectionEvent(const QVariantMap &event)
{
    if (!active())
        return;
    const quint64 generation = event.value(QStringLiteral("generation")).toULongLong();
    const int id = event.contains(QStringLiteral("connection_id"))
        ? event.value(QStringLiteral("connection_id")).toInt() : -1;
    if (id < 0 || id >= m_connectionFocusUrls.size() || generation == 0)
        return;
    if (m_sfuGeneration == 0)
        learnSfuGeneration(generation);
    if (generation != m_sfuGeneration || id == 0)
        return;
    const QString type = event.value(QStringLiteral("type")).toString();
    if (type == QLatin1String("sfu_state")) {
        const QString state = event.value(QStringLiteral("state")).toString();
        if (state == QLatin1String("resumed")) {
            onSubscriberSignalResumed(id);
            return;
        }
#ifdef HAVE_LIGHTNING_WEBRTC
        if (state == QLatin1String("failed")
            || state == QLatin1String("reconnecting")
            || state == QLatin1String("closed")
            || state == QLatin1String("ended")) {
            onSfuState(state, event.value(QStringLiteral("category")).toString());
        }
#endif
        return;
    }
#ifdef HAVE_LIGHTNING_WEBRTC
    auto *engine = m_subscriberEngines.value(id).data();
    if (!engine)
        return;
    if (type == QLatin1String("sfu_joined")) {
        engine->start();
        engine->setOutputMuted(m_deafened);
        const QByteArray trailer = QByteArray::fromBase64(
            event.value(QStringLiteral("sif_trailer")).toString().toLatin1(),
            QByteArray::AbortOnBase64DecodingErrors);
        engine->setServerInjectedTrailer(trailer);
        engine->setIceServers(event.value(QStringLiteral("ice_servers")).toList());
        const QString self = event.value(QStringLiteral("identity")).toString();
        m_connectionOwnIdentity.insert(id, self);
        updateSubscriberParticipants(
            id, event.value(QStringLiteral("participants")).toList(), true);
        noteParticipantIdentities();
        return;
    }
    if (type == QLatin1String("sfu_participants")) {
        updateSubscriberParticipants(
            id, event.value(QStringLiteral("participants")).toList(), false);
    } else if (type == QLatin1String("sfu_remote_description")) {
        if (event.value(QStringLiteral("target")).toString()
            == QLatin1String("subscriber")) {
            engine->applyRemoteDescription(SfuMediaEngine::Target::Subscriber,
                event.value(QStringLiteral("kind")).toString(),
                event.value(QStringLiteral("sdp")).toString());
        }
    } else if (type == QLatin1String("sfu_remote_candidate")) {
        if (event.value(QStringLiteral("target")).toString()
            == QLatin1String("subscriber")) {
            engine->applyRemoteCandidate(SfuMediaEngine::Target::Subscriber,
                event.value(QStringLiteral("candidate_init")).toString());
        }
    } else if (type == QLatin1String("sfu_speakers")) {
        QVariantList rows;
        for (const QVariant &value : event.value(QStringLiteral("speakers")).toList()) {
            QVariantMap row = value.toMap();
            const QString sid = row.value(QStringLiteral("sid")).toString();
            if (!sid.isEmpty())
                row.insert(QStringLiteral("sid"), QStringLiteral("c%1:").arg(id) + sid);
            rows.append(row);
        }
        onSfuSpeakers(rows);
    } else if (type == QLatin1String("sfu_quality")) {
        QVariantList rows;
        for (const QVariant &value : event.value(QStringLiteral("updates")).toList()) {
            QVariantMap row = value.toMap();
            const QString sid = row.value(QStringLiteral("sid")).toString();
            if (!sid.isEmpty())
                row.insert(QStringLiteral("sid"), QStringLiteral("c%1:").arg(id) + sid);
            rows.append(row);
        }
        onSfuConnectionQuality(rows);
    }
#else
    Q_UNUSED(event);
#endif
}

void SfuCallController::onSfuState(const QString &state,
                                    const QString &category)
{
    qCInfo(lcSfuCall) << "sfu state=" << state << "category=" << category
                      << "active=" << active();
    if (!active())
        return;
    // The signalling task is reattaching the same LiveKit session; tearing the
    // media down here would turn a resume into the full rejoin it avoids.
    if (state == QLatin1String("resume_requested")
        || state == QLatin1String("resuming")) {
        return;
    }
    if (state == QLatin1String("resumed")) {
        onSignalResumed();
        return;
    }
    if (state == QLatin1String("failed")
        && category == QLatin1String("publish_denied")
        && !m_publishFallbackTried && m_rtc && m_client) {
        const QString own = m_rtc->ownFocusUrlFor();
        if (!own.isEmpty() && !RtcController::sameFocusUrl(own, m_focusUrl)) {
            m_publishFallbackTried = true;
            m_client->sfuDisconnect();
            m_focusUrl = own;
            republishMembership();
            const quint64 retryOp = connectFocusPlan();
            qCInfo(lcSfuCall) << "publisher moved to own focus after denial"
                               << "retryOp=" << retryOp;
            if (retryOp != 0)
                return;
        }
    }
    if (m_state == State::Reconnecting) {
        onReconnectSfuState(state, category);
        return;
    }
    if (m_state == State::Connected
        && (state == QLatin1String("reconnecting")
            || state == QLatin1String("closed")
            || (state == QLatin1String("failed")
                && !sfuFailureIsRefusal(category)))) {
        beginReconnect(category.isEmpty() ? state : category);
        return;
    }
    if (state == QLatin1String("reconnecting")) {
        if (m_state == State::Connecting) {
            teardown(State::Failed, connectionLostMessage());
            Q_EMIT callFailed(m_lastError);
        }
        return;
    }
    if (state == QLatin1String("authorized")) {
        setState(State::Connecting);
        return;
    }
    if (state == QLatin1String("signalling")) {
        setState(State::Connecting);
        return;
    }
    if (state == QLatin1String("failed")) {
        const bool serviceAnswered =
            category == QLatin1String("forbidden")
            || category == QLatin1String("publish_denied")
            || category == QLatin1String("sfu_forbidden")
            || category == QLatin1String("unsupported")
            || category == QLatin1String("sfu_not_found")
            || category == QLatin1String("rate_limited")
            || category == QLatin1String("server_error")
            || category == QLatin1String("ws_rejected")
            || category == QLatin1String("membership_forbidden");
        if (serviceAnswered) {
            qCWarning(lcSfuCall)
                << "the call SERVICE refused this call category=" << category;
        } else {
            qCWarning(lcSfuCall)
                << "this call could not reach its service category="
                << category;
        }
        teardown(State::Failed, userFacingError(category));
        Q_EMIT callFailed(m_lastError);
        return;
    }
    if (state == QLatin1String("ended") || state == QLatin1String("closed")) {
        if (m_state == State::Connected || m_state == State::Connecting) {
            teardown(State::Failed, connectionLostMessage());
            Q_EMIT callFailed(m_lastError);
        }
    }
}

QString SfuCallController::connectionLostMessage() const
{
    if (!m_transportEverConnected)
        return tr("Couldn't connect to the call.");
    return tr("The call ended because the connection was lost.");
}

QString SfuCallController::shareWhileReconnectingMessage()
{
    return tr("You can share your screen once the call has reconnected.");
}

bool SfuCallController::admitReconnectEpisode()
{
    const qint64 now = m_episodeClock.elapsed();
    while (!m_reconnectEpisodeStarts.isEmpty()
           && now - m_reconnectEpisodeStarts.constFirst()
                  >= m_reconnectEpisodeWindowMs) {
        m_reconnectEpisodeStarts.removeFirst();
    }
    if (m_reconnectEpisodeStarts.size() >= m_maxReconnectEpisodes)
        return false;
    m_reconnectEpisodeStarts.append(now);
    return true;
}

bool SfuCallController::sfuFailureIsRefusal(const QString &category)
{
    static const QSet<QString> refusals = {
        QStringLiteral("forbidden"),
        QStringLiteral("sfu_forbidden"),
        QStringLiteral("publish_denied"),
        QStringLiteral("membership_forbidden"),
        QStringLiteral("unsupported"),
        QStringLiteral("sfu_not_found"),
        QStringLiteral("focus_private_name"),
        QStringLiteral("focus_unroutable"),
        QStringLiteral("focus_url_invalid"),
    };
    return refusals.contains(category);
}

void SfuCallController::beginReconnect(const QString &reason)
{
    if (!active() || !m_client || m_roomId.isEmpty()
        || m_focusUrl.isEmpty()) {
        if (active()) {
            teardown(State::Failed, connectionLostMessage());
            Q_EMIT callFailed(m_lastError);
        }
        return;
    }
    const bool fresh = m_state != State::Reconnecting;
    if (fresh && !admitReconnectEpisode()) {
        qCWarning(lcSfuCall)
            << "call lost its session again; reconnect episodes exhausted"
            << "max=" << m_maxReconnectEpisodes
            << "windowMs=" << m_reconnectEpisodeWindowMs
            << "reason=" << reason;
        teardown(State::Failed, connectionLostMessage());
        Q_EMIT callFailed(m_lastError);
        return;
    }
    qCWarning(lcSfuCall) << "call RECONNECTING reason=" << reason
                         << "fresh=" << fresh
                         << "attempts=" << m_reconnectAttempts;
    m_iceDisconnectedTimer.stop();
    if (fresh) {
        m_reconnectAttempts = 0;
        m_reconnectClock.start();
        m_reconnectDeadlineTimer.start();
        setState(State::Reconnecting);
        if (m_portal && m_portal->busy()) {
            m_portal->cancel();
            Q_EMIT mediaStateChanged();
        }
        if (!m_screenShareSources.isEmpty()) {
            m_screenShareSources.clear();
            Q_EMIT screenShareSourcesChanged();
        }
    }
    suspendSfuSession();
    scheduleReconnectAttempt();
}

void SfuCallController::suspendSfuSession()
{
    m_reconnectAttemptTimer.stop();
    m_reconnectPhase = ReconnectPhase::Waiting;
#ifdef HAVE_LIGHTNING_WEBRTC
    if (!m_engine.isNull())
        m_engine->suspend();
    clearSubscriberEngines();
#endif
    m_sfuGeneration = 0;
    m_connectionFocusUrls.clear();
    m_transportStates.clear();
    m_resumeSnapshotPending = false;
    if (m_client)
        m_client->sfuDisconnect();
    endCameraSwitchForCall();
    if (m_cameraAwaitingPortal) {
        m_cameraAwaitingPortal = false;
        if (m_cameraPortal) {
            m_cameraSwitchCancellingPortal = true;
            m_cameraPortal->cancel();
            m_cameraSwitchCancellingPortal = false;
        }
    }
    m_audioCid.clear();
    m_cameraCid.clear();
    m_screenCid.clear();
    m_shareAudioCid.clear();
    resetShareAudioLevel();
    m_publishedTrackIds.clear();
    m_publishedTrackSids.clear();
    m_candidatesSent = 0;
    if (m_screenSharing && !m_shareSourceReusable) {
        qCInfo(lcSfuCall) << "screen share ended by the reconnect (a portal "
                             "share cannot be resumed)";
        m_screenSharing = false;
        m_screenShareSourceLabel.clear();
        clearScreenSharePaused();
        shareAudioShareEnded();
        if (m_portal)
            m_portal->cancel();
#ifdef HAVE_LIGHTNING_WEBRTC
        clearLocalVideoSurface(SfuMediaEngine::localScreenStreamId());
#endif
        Q_EMIT mediaStateChanged();
        Q_EMIT shareAudioStatusChanged();
    }
    m_pendingTrustRefusals.clear();
    m_pendingTrustRefusalSequence = 0;
    if (!m_blockedMediaTracks.isEmpty() || !m_trustRefusedPeers.isEmpty()) {
        m_blockedMediaTracks.clear();
        m_trustRefusedPeers.clear();
        Q_EMIT remoteMediaBlockedChanged();
        Q_EMIT participantsChanged();
    }
    m_retiredProbeLimits.clear();
    m_streamOwners.clear();
    resetMicrophoneLevel();
}

void SfuCallController::scheduleReconnectAttempt()
{
    if (m_state != State::Reconnecting)
        return;
    int delay = m_reconnectFirstBackoffMs;
    for (int i = 0; i < m_reconnectAttempts && delay < m_reconnectMaxBackoffMs;
         ++i) {
        delay *= 2;
    }
    delay = qMin(delay, m_reconnectMaxBackoffMs);
    const qint64 left = m_reconnectDeadlineTimer.remainingTime();
    if (left >= 0 && delay >= left) {
        qCWarning(lcSfuCall) << "no time left for another reconnect attempt"
                             << "attempts=" << m_reconnectAttempts;
        giveUpReconnect(connectionLostMessage());
        return;
    }
    m_reconnectPhase = ReconnectPhase::Waiting;
    m_reconnectTimer.start(delay);
    qCInfo(lcSfuCall) << "reconnect attempt" << (m_reconnectAttempts + 1)
                      << "in" << delay << "ms";
}

void SfuCallController::launchReconnectAttempt()
{
    if (m_state != State::Reconnecting
        || m_reconnectPhase != ReconnectPhase::Waiting || !m_client) {
        return;
    }
    ++m_reconnectAttempts;
    m_reconnectPhase = ReconnectPhase::Dialing;
    m_reconnectAttemptTimer.start();
    const quint64 op = connectFocusPlan();
    qCInfo(lcSfuCall) << "reconnect attempt" << m_reconnectAttempts
                      << "dispatched op=" << op
                      << "elapsedMs=" << m_reconnectClock.elapsed();
    if (op == 0)
        reconnectAttemptFailed(QStringLiteral("dispatch_failed"));
}

void SfuCallController::reconnectAttemptFailed(const QString &why)
{
    if (m_state != State::Reconnecting
        || m_reconnectPhase == ReconnectPhase::Waiting) {
        return;
    }
    qCWarning(lcSfuCall) << "reconnect attempt" << m_reconnectAttempts
                         << "failed why=" << why
                         << "elapsedMs=" << m_reconnectClock.elapsed();
    suspendSfuSession();
    scheduleReconnectAttempt();
}

void SfuCallController::finishReconnect()
{
    qCInfo(lcSfuCall) << "call RECONNECTED attempts=" << m_reconnectAttempts
                      << "elapsedMs=" << m_reconnectClock.elapsed();
    stopReconnect();
    setState(State::Connected);
    if (m_handoffFence == HandoffFence::Target && m_targetReleasePending)
        applyHandoffTargetRelease(m_targetPendingIntent);
}

void SfuCallController::giveUpReconnect(const QString &error)
{
    if (m_state != State::Reconnecting)
        return;
    teardown(State::Failed, error);
    Q_EMIT callFailed(m_lastError);
}

void SfuCallController::stopReconnect()
{
    m_reconnectTimer.stop();
    m_reconnectAttemptTimer.stop();
    m_reconnectDeadlineTimer.stop();
    m_iceDisconnectedTimer.stop();
    m_reconnectPhase = ReconnectPhase::None;
    m_reconnectAttempts = 0;
}

void SfuCallController::onReconnectSfuState(const QString &state,
                                            const QString &category)
{
    const bool dialing = m_reconnectPhase == ReconnectPhase::Dialing;
    const bool live = m_reconnectPhase == ReconnectPhase::Signalling
        || m_reconnectPhase == ReconnectPhase::Joined;
    if (state == QLatin1String("authorized")) {
        return;
    }
    if (state == QLatin1String("signalling")) {
        if (dialing)
            m_reconnectPhase = ReconnectPhase::Signalling;
        return;
    }
    if (state == QLatin1String("failed")) {
        if (!dialing && !live) {
            qCInfo(lcSfuCall) << "stale sfu failure ignored while waiting to"
                                 " reconnect category=" << category;
            return;
        }
        if (sfuFailureIsRefusal(category)) {
            qCWarning(lcSfuCall)
                << "the call service refused the reconnect category="
                << category;
            giveUpReconnect(userFacingError(category));
            return;
        }
        reconnectAttemptFailed(category);
        return;
    }
    if (state == QLatin1String("reconnecting")
        || state == QLatin1String("closed")
        || state == QLatin1String("ended")) {
        if (!live) {
            qCInfo(lcSfuCall) << "stale sfu report ignored while reconnecting"
                              << "state=" << state;
            return;
        }
        if (state == QLatin1String("ended")) {
            giveUpReconnect(connectionLostMessage());
            return;
        }
        reconnectAttemptFailed(category.isEmpty() ? state : category);
        return;
    }
}

void SfuCallController::onSignalResumed()
{
    // Whatever the old socket was carrying is lost: an offer whose answer never
    // came would block every later renegotiation, and a mute may not have landed.
    m_resumeSnapshotPending = true;
#ifdef HAVE_LIGHTNING_WEBRTC
    if (!m_engine.isNull())
        m_engine->renegotiateAfterResume();
#endif
    syncMicMuteToSfu();
    // The server ICE-restarts only the subscriber; a publisher that is not
    // connected now gets the grace period and then the full rejoin.
    if (m_state == State::Connected
        && m_transportStates.value(0) != QLatin1String("connected")
        && !m_iceDisconnectedTimer.isActive()) {
        m_iceDisconnectedTimer.start();
    }
}

void SfuCallController::onSubscriberSignalResumed(int id)
{
    m_subscriberResumeSnapshotPending.insert(id);
#ifdef HAVE_LIGHTNING_WEBRTC
    if (auto *engine = m_subscriberEngines.value(id).data())
        engine->renegotiateAfterResume();
#endif
}

void SfuCallController::onEngineTransportState(int target,
                                               const QString &state)
{
    qCInfo(lcSfuCall) << "transport target=" << target << "state=" << state
                      << "callState=" << static_cast<int>(m_state);
    if (!active())
        return;
    m_transportStates.insert(target, state);
    if (state == QLatin1String("connected")) {
        const bool allConnected = std::all_of(
            m_transportStates.cbegin(), m_transportStates.cend(),
            [](const QString &s) { return s == QLatin1String("connected"); });
        if (allConnected)
            m_iceDisconnectedTimer.stop();
        m_transportEverConnected = true;
        if (m_state == State::Reconnecting
            && m_reconnectPhase == ReconnectPhase::Joined) {
            finishReconnect();
        }
        return;
    }
    if (state == QLatin1String("failed")) {
        if (m_state == State::Connected) {
            beginReconnect(QStringLiteral("ice_failed"));
        } else if (m_state == State::Reconnecting
                   && m_reconnectPhase == ReconnectPhase::Joined) {
            reconnectAttemptFailed(QStringLiteral("ice_failed"));
        }
        return;
    }
    if (state == QLatin1String("disconnected")) {
        if (m_state == State::Connected && !m_iceDisconnectedTimer.isActive())
            m_iceDisconnectedTimer.start();
        return;
    }
}

void SfuCallController::setReconnectTimingForTest(int firstBackoffMs,
                                                  int attemptTimeoutMs,
                                                  int budgetMs,
                                                  int iceDisconnectedGraceMs)
{
    m_reconnectFirstBackoffMs = qMax(1, firstBackoffMs);
    m_reconnectMaxBackoffMs = qMax(m_reconnectFirstBackoffMs,
                                   firstBackoffMs * 8);
    m_reconnectAttemptTimer.setInterval(qMax(1, attemptTimeoutMs));
    m_reconnectDeadlineTimer.setInterval(qMax(1, budgetMs));
    if (iceDisconnectedGraceMs >= 0)
        m_iceDisconnectedTimer.setInterval(qMax(1, iceDisconnectedGraceMs));
}

void SfuCallController::onSfuJoined(const QString &identity,
                                     const QVariantList &participants,
                                     const QVariantList &iceServers,
                                     const QByteArray &sifTrailer)
{
    qCInfo(lcSfuCall) << "sfu joined inCall=" << participants.size()
                      << "iceServers=" << iceServers.size()
                      << "identity=" << (identity.isEmpty()
                                         ? QStringLiteral("<empty>")
                                         : QStringLiteral("<set>"))
                      << "sifTrailerLen=" << sifTrailer.size()
                      << "active=" << active();
    if (!active())
        return;
    const bool rejoin = m_state == State::Reconnecting;
    if (rejoin && m_reconnectPhase != ReconnectPhase::Dialing
        && m_reconnectPhase != ReconnectPhase::Signalling) {
        qCInfo(lcSfuCall) << "stale sfu join ignored while reconnecting";
        return;
    }
    m_ownIdentity = identity;
    QVariantList previous;
    for (const QVariantMap &row : std::as_const(m_publisherParticipants))
        previous.append(row);
    retireRemovedCaptionTracks(0, previous, participants, true);
    noteRemoteTrackMutes(participants);
    m_participants = participants.mid(0, kMaxParticipants);
    m_publisherParticipants.clear();
    for (const QVariant &value : std::as_const(m_participants)) {
        const QVariantMap row = value.toMap();
        const QString identity = row.value(QStringLiteral("identity")).toString();
        if (!identity.isEmpty())
            m_publisherParticipants.insert(identity, row);
    }
    mergeParticipants({});
    noteParticipantIdentities();
    rebuildModels();
    if (rejoin) {
        m_reconnectPhase = ReconnectPhase::Joined;
        m_keyHolders.clear();
        qCInfo(lcSfuCall) << "reconnect attempt" << m_reconnectAttempts
                          << "joined inCall=" << m_participants.size()
                          << "elapsedMs=" << m_reconnectClock.elapsed();
    }
#ifdef HAVE_LIGHTNING_WEBRTC
    if (!m_engine.isNull()) {
        m_engine->start();
        m_engine->setServerInjectedTrailer(sifTrailer);
        m_engine->setIceServers(iceServers);
        applyAudioState();
        if (m_handoffFence == HandoffFence::Target) {
            // Receive only: a pending ready release applies below, once.
        } else if (handoffPauseActive()) {
            // A committed pause re-engages the engine fence silently: the
            // target must not see a second readiness acknowledgment.
            m_handoffQuiesced = m_handoffReadyMayHaveBeenSent;
            m_handoffEngineGeneration = m_engine->beginHandoffQuiesce();
        } else {
            publishTracks();
            if (rejoin && m_screenSharing && m_shareSourceReusable) {
                const bool wasPaused = m_screenSharePaused;
                m_screenSharing = false;
                if (!startScreenShareWithTarget(m_shareNodeId, -1,
                                                m_shareWindowHandle,
                                                m_shareCaptureRect,
                                                std::nullopt, false,
                                                wasPaused)) {
                    qCWarning(lcSfuCall)
                        << "screen share could not be resumed after the "
                           "reconnect";
                    clearScreenSharePaused();
                    Q_EMIT mediaStateChanged();
                }
            }
        }
    }
#else
    Q_UNUSED(iceServers); Q_UNUSED(sifTrailer);
#endif
    if (m_handoffFence == HandoffFence::Target) {
        m_targetTransportReady = true;
        if (m_targetReleasePending)
            applyHandoffTargetRelease(m_targetPendingIntent);
    }
    maybeConfirmHandoffPublishing();
    pumpHandoffCommands();
    if (!rejoin)
        setState(State::Connecting);
    else
        distributeKeyIfNeeded();
    applyParkedKeys();
    Q_EMIT participantsChanged();
}

void SfuCallController::publishTracks()
{
#ifdef HAVE_LIGHTNING_WEBRTC
    if (handoffPauseActive()) {
        qCInfo(lcSfuCall) << "publishTracks blocked by the handoff fence";
        return;
    }
    if (m_engine.isNull() || !m_client) {
        qCWarning(lcSfuCall) << "publishTracks skipped: engine or client gone";
        return;
    }
    qCInfo(lcSfuCall) << "publishTracks camera=" << m_cameraOn
                      << "encrypted=" << m_roomEncrypted;
    if (m_roomEncrypted)
        startKeyLane();
    const QString audioCid =
        QUuid::createUuid().toString(QUuid::WithoutBraces);
    m_audioCid = audioCid;
    m_publishedTrackIds.append(audioCid);
    m_client->sfuAddTrackFor(m_sfuGeneration, 0, audioCid, QStringLiteral("microphone"), 0,
0,0, false, m_roomEncrypted);
    m_engine->publishAudio(audioCid);
    QTimer::singleShot(8000, this, [this, audioCid] {
        if (!active() || m_audioCid != audioCid)
            return;
        if (m_publishedTrackSids.contains(audioCid))
            return;
        qCWarning(lcSfuCall)
            << "THE SFU NEVER CONFIRMED OUR MICROPHONE TRACK: it was declared"
            << "8s ago and no TrackPublished has come back, so nothing we"
            << "encode is being forwarded to anyone and every local counter"
            << "will still say the call is healthy.";
    });

    if (m_cameraOn)
        startCameraCapture();
#endif
}

void SfuCallController::onSfuParticipants(const QVariantList &updates)
{
    if (!sfuSessionLive())
        return;
    QVariantList previous;
    for (const QVariantMap &row : std::as_const(m_publisherParticipants))
        previous.append(row);
    QSet<QString> present;
    for (const QVariant &row : updates)
        present.insert(row.toMap().value(QStringLiteral("identity")).toString());
    // The resume snapshot lists everyone, us included; a one-participant
    // broadcast that lands first must not retire or drop the rest.
    const bool confirmedSnapshot =
        m_resumeSnapshotPending && present.contains(m_ownIdentity);
    retireRemovedCaptionTracks(0, previous, updates, confirmedSnapshot);
    noteRemoteTrackMutes(updates);
    if (confirmedSnapshot) {
        m_resumeSnapshotPending = false;
        for (auto it = m_publisherParticipants.begin(); it != m_publisherParticipants.end();) {
            if (present.contains(it.key()))
                ++it;
            else
                it = m_publisherParticipants.erase(it);
        }
    }
    mergeParticipants(updates);
    reconcileBlockedMediaStreams();
    distributeKeyIfNeeded();
    syncMicMuteToSfu();
    applyVideoState();
    if (m_rtc && !m_roomId.isEmpty())
        m_rtc->refresh(m_roomId);
}

void SfuCallController::noteRemoteTrackMutes(const QVariantList &updates,
                                              int connection)
{
    constexpr int kMaxTrackedTracks = kMaxParticipants * 8;
    for (const QVariant &value : updates) {
        const QVariantMap row = value.toMap();
        const QString identity =
            row.value(QStringLiteral("identity")).toString();
        if (identity.isEmpty() || identity == m_ownIdentity)
            continue;
        // A disconnected row can still carry the previous track list; that is
        // not a live publication and must not clear its retirement.
        if (row.value(QStringLiteral("state")).toString()
            == QLatin1String("disconnected"))
            continue;
        const QString stream = row.value(QStringLiteral("sid")).toString();
        const QVariantList tracks = row.value(QStringLiteral("tracks")).toList();
        for (const QVariant &trackValue : tracks) {
            const QVariantMap track = trackValue.toMap();
            const QString trackSid = track.value(QStringLiteral("sid")).toString();
            if (trackSid.isEmpty())
                continue;
            const bool muted = track.value(QStringLiteral("muted")).toBool();
            auto it = m_remoteTrackMuted.find(trackSid);
            if (it == m_remoteTrackMuted.end()) {
                if (m_remoteTrackMuted.size() >= kMaxTrackedTracks)
                    continue;
                it = m_remoteTrackMuted.insert(trackSid,
                                               RemoteTrackMute{ muted, 0, 0 });
            }
            const bool changed = it->muted != muted;
            if (changed) {
                it->muted = muted;
                ++it->changes;
            }
#ifdef HAVE_LIGHTNING_WEBRTC
            const QString kind =
                track.value(QStringLiteral("kind")).toString();
            const QString source =
                track.value(QStringLiteral("source")).toString();
            const bool audio = kind == QLatin1String("audio")
                || (kind.isEmpty()
                    && source == QLatin1String("microphone"));
            SfuMediaEngine *engine = connection == 0
                ? m_engine.data()
                : m_subscriberEngines.value(connection).data();
            if (engine && audio) {
                // Subscriber rows carry the connection prefix; the engine
                // keys a track by the SID inside its own SDP.
                const QString prefix =
                    QStringLiteral("c%1:").arg(connection);
                const QString engineKey = connection == 0
                    ? trackSid
                    : (trackSid.startsWith(prefix) ? trackSid.mid(prefix.size())
                                                   : trackSid);
                // Every authoritative row re-admits a live publication; a
                // retirement is cleared only by one of these.
                it->captionGeneration = engine->admitCaptionTrack(engineKey);
                engine->setRemoteTrackMuted(engineKey, muted);
            }
#endif
            if (!changed)
                continue;
            if (it->changes > 5 && it->changes % 50 != 0)
                continue;
            qCInfo(lcSfuCall)
                << "remote track mute stream=" << stream << "track="
                << trackSid << "kind="
                << track.value(QStringLiteral("kind")).toString()
                << "muted=" << muted << "change=" << it->changes;
        }
    }
}

void SfuCallController::retireRemoteCaptionTrack(int connection,
                                                 const QString &trackKey)
{
    if (trackKey.isEmpty())
        return;
    const QString key = connection == 0
        ? trackKey
        : QStringLiteral("c%1:").arg(connection) + trackKey;
    const auto muted = m_remoteTrackMuted.constFind(key);
    const quint64 generation =
        muted == m_remoteTrackMuted.cend() ? 0 : muted->captionGeneration;
    m_remoteTrackMuted.remove(key);
    if (!m_retiredCaptionTracks.contains(trackKey)) {
        m_retiredCaptionTracks.append(trackKey);
        if (m_retiredCaptionTracks.size() > 256)
            m_retiredCaptionTracks.removeFirst();
    }
#ifdef HAVE_LIGHTNING_WEBRTC
    SfuMediaEngine *engine = connection == 0
        ? m_engine.data()
        : m_subscriberEngines.value(connection).data();
    if (engine)
        engine->retireCaptionTrack(trackKey, generation);
#endif
}

void SfuCallController::retireRemovedCaptionTracks(int connection,
                                                   const QVariantList &previous,
                                                   const QVariantList &current,
                                                   bool snapshot)
{
    const QString prefix =
        connection == 0 ? QString()
                        : QStringLiteral("c%1:").arg(connection);
    const auto strip = [&prefix](const QString &sid) {
        return !prefix.isEmpty() && sid.startsWith(prefix)
            ? sid.mid(prefix.size())
            : sid;
    };
    const auto audioTracks = [&strip](const QVariantMap &row) {
        QSet<QString> keys;
        for (const QVariant &value :
             row.value(QStringLiteral("tracks")).toList()) {
            const QVariantMap track = value.toMap();
            const QString kind = track.value(QStringLiteral("kind")).toString();
            const QString source =
                track.value(QStringLiteral("source")).toString();
            if (kind != QLatin1String("audio")
                && !(kind.isEmpty()
                     && source == QLatin1String("microphone")))
                continue;
            const QString sid = strip(track.value(QStringLiteral("sid")).toString());
            if (!sid.isEmpty())
                keys.insert(sid);
        }
        return keys;
    };
    QHash<QString, QVariantMap> byIdentity;
    for (const QVariant &value : current) {
        const QVariantMap row = value.toMap();
        const QString identity =
            row.value(QStringLiteral("identity")).toString();
        if (!identity.isEmpty())
            byIdentity.insert(identity, row);
    }
    for (const QVariant &value : previous) {
        const QVariantMap before = value.toMap();
        const QString identity =
            before.value(QStringLiteral("identity")).toString();
        if (identity.isEmpty())
            continue;
        const QSet<QString> oldKeys = audioTracks(before);
        if (oldKeys.isEmpty())
            continue;
        const QVariantMap now = byIdentity.value(identity);
        if (now.isEmpty()) {
            if (snapshot) {
                for (const QString &key : oldKeys)
                    retireRemoteCaptionTrack(connection, key);
            }
            continue;
        }
        if (now.value(QStringLiteral("state")).toString()
            == QLatin1String("disconnected")) {
            for (const QString &key : oldKeys)
                retireRemoteCaptionTrack(connection, key);
            continue;
        }
        const QSet<QString> newKeys = audioTracks(now);
        for (const QString &key : oldKeys) {
            if (!newKeys.contains(key))
                retireRemoteCaptionTrack(connection, key);
        }
    }
}

bool SfuCallController::mergeParticipants(const QVariantList &updates)
{
    QSet<QString> before;
    for (const QVariant &row : std::as_const(m_participants)) {
        before.insert(
            row.toMap().value(QStringLiteral("identity")).toString());
    }
    for (const QVariant &value : updates) {
        const QVariantMap row = value.toMap();
        const QString identity =
            row.value(QStringLiteral("identity")).toString();
        if (identity.isEmpty())
            continue;
        const QString sid = row.value(QStringLiteral("sid")).toString();
        const QString knownSid = m_publisherParticipants.value(identity)
            .value(QStringLiteral("sid")).toString();
        if (row.value(QStringLiteral("state")).toString()
            == QLatin1String("disconnected")) {
            if (m_publisherParticipants.remove(identity) > 0)
                qCInfo(lcSfuCall) << "sfu participant left stream=" << sid;
            continue;
        }
        if (!knownSid.isEmpty() && !sid.isEmpty() && knownSid != sid) {
            qCWarning(lcSfuCall) << "sfu participant session replaced stream="
                                 << knownSid << "->" << sid;
        }
        if (m_publisherParticipants.size() < kMaxParticipants
            || m_publisherParticipants.contains(identity))
            m_publisherParticipants.insert(identity, row);
    }
    QMap<QString, QVariantMap> visible;
    for (auto it = m_publisherParticipants.cbegin();
         it != m_publisherParticipants.cend(); ++it)
        visible.insert(it.key(), it.value());
    QList<int> connections = m_subscriberParticipants.keys();
    std::sort(connections.begin(), connections.end());
    for (int id : connections) {
        const auto &rows = m_subscriberParticipants[id];
        for (auto it = rows.cbegin(); it != rows.cend(); ++it) {
            if (visible.size() >= kMaxParticipants && !visible.contains(it.key()))
                continue;
            const QVariantMap current = visible.value(it.key());
            const QString ownFocus = m_rtc
                ? m_rtc->participantForIdentity(m_roomId, it.key())
                    .value(QStringLiteral("focusServiceUrl")).toString()
                : QString();
            const bool preferred = !ownFocus.isEmpty()
                && RtcController::sameFocusUrl(m_connectionFocusUrls.value(id), ownFocus);
            const bool currentHasTracks = !current.value(QStringLiteral("tracks"))
                .toList().isEmpty();
            const bool candidateHasTracks = !it.value()
                .value(QStringLiteral("tracks")).toList().isEmpty();
            if (current.isEmpty() || (candidateHasTracks && !currentHasTracks)
                || (candidateHasTracks && currentHasTracks && preferred))
                visible.insert(it.key(), it.value());
        }
    }
    QVariantList merged;
    QSet<QString> added;
    for (const QVariant &previous : std::as_const(m_participants)) {
        const QString identity = previous.toMap()
            .value(QStringLiteral("identity")).toString();
        if (visible.contains(identity) && !added.contains(identity)) {
            merged.append(visible.value(identity));
            added.insert(identity);
        }
    }
    for (auto it = visible.cbegin(); it != visible.cend(); ++it) {
        if (!added.contains(it.key()))
            merged.append(it.value());
    }
    m_participants = merged;
    noteParticipantStreamOwners();
    noteParticipantIdentities();
    rebuildModels();
    Q_EMIT participantsChanged();

    QSet<QString> after;
    for (const QVariant &row : std::as_const(m_participants)) {
        after.insert(
            row.toMap().value(QStringLiteral("identity")).toString());
    }
    return after != before;
}

void SfuCallController::onSfuSpeakers(const QVariantList &speakers)
{
    if (!sfuSessionLive())
        return;
    mergeSpeakers(speakers);
}

void SfuCallController::mergeSpeakers(const QVariantList &speakers)
{
    for (const QVariant &value : speakers) {
        const QVariantMap entry = value.toMap();
        const QString sid = entry.value(QStringLiteral("sid")).toString();
        if (sid.isEmpty())
            continue;
        if (!entry.value(QStringLiteral("active")).toBool()) {
            m_speaking.remove(sid);
            m_speakingLevel.remove(sid);
            continue;
        }
        m_speaking.insert(sid, true);
        if (entry.contains(QStringLiteral("level"))) {
            m_speakingLevel.insert(
                sid, entry.value(QStringLiteral("level")).toDouble());
        } else {
            m_speakingLevel.remove(sid);
        }
    }
    if (m_participantModel)
        m_participantModel->applySpeakers(m_speaking, m_speakingLevel);
}

void SfuCallController::onSfuConnectionQuality(const QVariantList &updates)
{
    if (!sfuSessionLive())
        return;
    QHash<QString, QString> quality;
    for (const QVariant &value : updates) {
        const QVariantMap entry = value.toMap();
        const QString sid = entry.value(QStringLiteral("sid")).toString();
        const QString level =
            entry.value(QStringLiteral("quality")).toString();
        if (sid.isEmpty() || level.isEmpty()
            || level == QLatin1String("unknown")) {
            continue;
        }
        quality.insert(sid, level);
    }
    if (quality.isEmpty())
        return;
    for (auto it = quality.cbegin(); it != quality.cend(); ++it)
        m_connectionQuality.insert(it.key(), it.value());
    if (m_participantModel)
        m_participantModel->applyConnectionQuality(quality);
}

void SfuCallController::onSfuRemoteDescription(const QString &kind,
                                                const QString &target,
                                                const QString &sdp)
{
#ifdef HAVE_LIGHTNING_WEBRTC
    if (!sfuSessionLive() || m_engine.isNull())
        return;
    m_engine->applyRemoteDescription(
        target == QLatin1String("publisher")
            ? SfuMediaEngine::Target::Publisher
            : SfuMediaEngine::Target::Subscriber,
        kind, sdp);
    if (m_state == State::Connecting)
        setState(State::Connected);
#else
    Q_UNUSED(kind); Q_UNUSED(target); Q_UNUSED(sdp);
#endif
}

void SfuCallController::onSfuRemoteCandidate(const QString &target,
                                              const QString &candidateInit)
{
#ifdef HAVE_LIGHTNING_WEBRTC
    if (!sfuSessionLive() || m_engine.isNull())
        return;
    m_engine->applyRemoteCandidate(
        target == QLatin1String("publisher")
            ? SfuMediaEngine::Target::Publisher
            : SfuMediaEngine::Target::Subscriber,
        candidateInit);
#else
    Q_UNUSED(target); Q_UNUSED(candidateInit);
#endif
}

// Never log the SDP (it carries host IPs); only that one was produced and in
// which direction, which is the first question when LiveKit times out a join.
void SfuCallController::onEngineLocalDescription(int target,
                                                  const QString &kind,
                                                  const QString &sdp)
{
    qCInfo(lcSfuCall) << "local description kind=" << kind
                      << "target=" << target
                      << "bytes=" << sdp.size()
                      << "active=" << active();
    if (!active() || !m_client)
        return;
    m_client->sfuLocalDescriptionFor(
        m_sfuGeneration, 0, kind,
        target == 0 ? QStringLiteral("publisher")
                    : QStringLiteral("subscriber"),
        sdp);
}

void SfuCallController::onEngineLocalCandidate(int target,
                                                const QString &candidateInit)
{
    ++m_candidatesSent;
    if (m_candidatesSent <= 3 || m_candidatesSent % 10 == 0) {
        qCInfo(lcSfuCall) << "local candidate #" << m_candidatesSent
                          << "target=" << target
                          << "active=" << active();
    }
    if (!active() || !m_client)
        return;
    m_client->sfuLocalCandidateFor(
        m_sfuGeneration, 0,
        target == 0 ? QStringLiteral("publisher")
                    : QStringLiteral("subscriber"),
        candidateInit);
}

bool SfuCallController::categoryIsShareAudioOnly(const QString &category)
{
    return category == QLatin1String("share_audio_failed")
        || category == QLatin1String("share_audio_unavailable")
        || category == QLatin1String("share_audio_apps_unavailable");
}

void SfuCallController::onEngineFailed(const QString &category)
{
    qCWarning(lcSfuCall) << "engine failed category=" << category
                         << "active=" << active();
    if (!active())
        return;
    if (categoryIsShareAudioOnly(category)) {
        if (!m_shareAudioCid.isEmpty()) {
            unpublishTrack(m_shareAudioCid);
            m_shareAudioCid.clear();
        }
        resetShareAudioLevel();
        Q_EMIT mediaStateChanged();
        Q_EMIT shareAudioStatusChanged();
        Q_EMIT callFailed(userFacingError(category));
        return;
    }
    teardown(State::Failed, userFacingError(category));
    Q_EMIT callFailed(m_lastError);
}

void SfuCallController::onRemotePlaybackFailed(bool failed)
{
    if (!active())
        return;
    if (failed == m_playbackLostAnnounced)
        return;
    m_playbackLostAnnounced = failed;
    qCWarning(lcSfuCall) << "received audio output failed=" << failed;
    const QString notice = playbackLostNotice();
    if (failed)
        Q_EMIT callFailed(notice);
    else
        withdrawNotice(notice);
}

QString SfuCallController::playbackLostNotice()
{
    return tr("Call audio stopped: this computer's sound output disconnected. "
              "It resumes when an output is available again; if it does not, "
              "leave and rejoin the call.");
}

bool SfuCallController::withdrawNotice(const QString &notice)
{
    if (notice.isEmpty() || m_shownNotice != notice)
        return false;
    Q_EMIT callFailed(QString());
    return true;
}

void SfuCallController::announceCameraNotice(const QString &category,
                                             const QString &cid)
{
    const QString notice = userFacingError(category);
    Q_EMIT callFailed(notice);
    m_cameraNoticeCategory = category;
    m_cameraNoticeCid = cid;
}

void SfuCallController::onEnginePublishFailed(const QString &cid,
                                              const QString &category)
{
    qCWarning(lcSfuCall) << "publish failed category=" << category
                         << "camera=" << (cid == m_cameraCid)
                         << "screen=" << (cid == m_screenCid);
    if (!active() || cid.isEmpty())
        return;
    const quint64 targetToken = m_handoffTargetToken;
    if (targetToken != 0 && cid == m_audioCid && !m_micMuted) {
        failHandoffTargetJoin(targetToken);
        return;
    }
    const bool camera = cid == m_cameraCid;
    if (camera && m_cameraSwitchPending) {
        finishCameraSwitch(cameraSwitchFailure(category));
        return;
    }
    QString noticeCategory = category;
    if (camera) {
        const bool viaPortal = m_cameraViaPortal;
        const bool retryingDevice = m_cameraFellBack && !viaPortal;
        m_cameraOn = false;
        if (m_engine.isNull())
            unpublishTrack(m_cameraCid);
        else
            retireCameraCapture();
#ifdef HAVE_LIGHTNING_WEBRTC
        clearLocalVideoSurface(SfuMediaEngine::localCameraStreamId());
#endif
        if (retryingDevice && category == QLatin1String("camera_busy")) {
            const qint64 remaining = m_deviceFallbackDeadlineMs
                - QDateTime::currentMSecsSinceEpoch();
            if (remaining > 0) {
                ++m_deviceFallbackBusyRetries;
                const int delay = int(std::min<qint64>(
                    remaining, std::min(2000, 250 << std::min(3, m_deviceFallbackBusyRetries - 1))));
                qCWarning(lcSfuCall) << "direct camera busy; retry="
                                      << m_deviceFallbackBusyRetries
                                      << "delayMs=" << delay;
                m_cameraOn = true;
                const quint64 token = m_deviceFallbackToken;
                QTimer::singleShot(delay, this, [this, token] {
                    publishDeviceFallback(token);
                });
                return;
            }
            qCWarning(lcSfuCall) << "direct camera still busy after retries="
                                  << m_deviceFallbackBusyRetries
                                  << "outcome=camera_busy";
        }
        const bool hopped = m_cameraFellBack || m_cameraFellBackToPortal;
        if (cameraFailureStep(category, viaPortal, cameraDeviceNodeVisible(),
                              hopped)
            == CameraFailureStep::OpenDeviceNode) {
            fallBackToDeviceCamera(category,
                (m_engine.isNull() && !m_holdCameraPortalReleaseForTest)
                    ? QString() : cid);
            return;
        }
        if (!cameraChosen()
            && directCameraFallsBackToPortal(category, viaPortal,
                                             cameraPortalWired(),
                                             hopped)) {
            fallBackToPortalCamera(category);
            return;
        }
        noticeCategory = cameraNoticeCategory(category, viaPortal,
                                              m_cameraPortalReportedCamera);
    } else if (cid == m_screenCid) {
        unpublishTrack(m_screenCid);
        if (!m_shareAudioCid.isEmpty()) {
            unpublishTrack(m_shareAudioCid);
            m_shareAudioCid.clear();
        }
        m_screenSharing = false;
        m_screenShareSourceLabel.clear();
        clearScreenSharePaused();
        shareAudioShareEnded();
        if (m_portal)
            m_portal->cancel();
#ifdef HAVE_LIGHTNING_WEBRTC
        clearLocalVideoSurface(SfuMediaEngine::localScreenStreamId());
#endif
    } else if (cid == m_audioCid) {
        Q_EMIT callFailed(userFacingError(category));
        return;
    } else {
        return;
    }
    applyVideoState();
    Q_EMIT mediaStateChanged();
    if (camera) {
        const bool targetFail = targetToken != 0
            && m_handoffTargetToken == targetToken && !m_cameraOn;
        if (!targetFail)
            announceCameraNotice(noticeCategory, cid);
        if (targetFail)
            failHandoffTargetJoin(targetToken);
        return;
    }
    m_shareNotice = userFacingError(category);
    Q_EMIT callFailed(m_shareNotice);
}

void SfuCallController::expireParkedKeys()
{
    if (m_parkedKeys.isEmpty() || !m_parkClock.isValid())
        return;
    const qint64 now = m_parkClock.elapsed();
    const int before = m_parkedKeys.size();
    m_parkedKeys.removeIf([now](const ParkedKey &k) {
        return now - k.arrivedMs > kParkedKeyTtlMs;
    });
    if (m_parkedKeys.size() != before) {
        qCInfo(lcSfuCall) << "parked media keys expired count="
                          << (before - m_parkedKeys.size());
    }
}

void SfuCallController::parkMediaKey(const ParkedKey &key)
{
    if (!m_parkClock.isValid())
        m_parkClock.start();
    expireParkedKeys();
    const qint64 now = m_parkClock.elapsed();

    for (ParkedKey &k : m_parkedKeys) {
        if (k.sender == key.sender && k.deviceId == key.deviceId
            && k.protocol == key.protocol
            && k.memberInstance == key.memberInstance
            && k.index == key.index) {
            k.roomId = key.roomId;
            k.keyBase64 = key.keyBase64;
            k.arrivedMs = now;
            k.callGeneration = key.callGeneration;
            k.callGenerationArmed = key.callGenerationArmed;
            return;
        }
    }
    const auto countFor = [this](const QString &s, const QString &d) {
        int n = 0;
        for (const ParkedKey &k : m_parkedKeys) {
            if (k.sender == s && k.deviceId == d)
                ++n;
        }
        return n;
    };
    while (countFor(key.sender, key.deviceId) >= kMaxParkedKeysPerDevice) {
        for (int i = 0; i < m_parkedKeys.size(); ++i) {
            if (m_parkedKeys.at(i).sender == key.sender
                && m_parkedKeys.at(i).deviceId == key.deviceId) {
                m_parkedKeys.removeAt(i);
                break;
            }
        }
    }
    while (m_parkedKeys.size() >= kMaxParkedKeys) {
        int victim = 0;
        int worst = -1;
        for (int i = 0; i < m_parkedKeys.size(); ++i) {
            const int n = countFor(m_parkedKeys.at(i).sender,
                                   m_parkedKeys.at(i).deviceId);
            if (n > worst) {
                worst = n;
                victim = i;
            }
        }
        m_parkedKeys.removeAt(victim);
    }
    ParkedKey parked = key;
    parked.arrivedMs = now;
    m_parkedKeys.append(parked);
}

void SfuCallController::applyParkedKeys()
{
    expireParkedKeys();
    if (m_parkedKeys.isEmpty())
        return;
    const QList<ParkedKey> pending = m_parkedKeys;
    m_parkedKeys.clear();
    qCInfo(lcSfuCall) << "replaying media keys that arrived before the call"
                      << "was active count=" << pending.size();
    for (const ParkedKey &k : pending) {
        // A key parked during a call may only replay into that same call; one
        // parked before the first call belongs to whichever call starts next.
        if (k.callGenerationArmed
            && k.callGeneration != m_callGeneration)
            continue;
        onMediaKeyReceived(k.roomId.isEmpty() ? m_roomId : k.roomId, k.sender,
                           k.deviceId, k.index, k.keyBase64, k.protocol,
                           k.memberInstance);
    }
}

void SfuCallController::onMediaKeyReceived(const QString &roomId,
                                            const QString &sender,
                                            const QString &claimedDeviceId,
                                            int keyIndex,
                                            const QString &keyBase64)
{
    onMediaKeyReceived(roomId, sender, claimedDeviceId, keyIndex, keyBase64,
                       QStringLiteral("legacy3401"), QString());
}

void SfuCallController::onMediaKeyReceived(const QString &roomId,
                                            const QString &sender,
                                            const QString &senderDeviceId,
                                            int keyIndex,
                                            const QString &keyBase64,
                                            const QString &protocol,
                                            const QString &memberInstance)
{
    qCInfo(lcSfuCall) << "media key received index=" << keyIndex
                      << "forThisRoom=" << (roomId == m_roomId)
                      << "active=" << active();
    if (keyIndex < 0 || keyIndex >= CallFrameCryptor::kKeyRingSize)
        return;
    if (keyBase64.size() > 512)
        return;
    const QString wireProtocol = protocol.isEmpty()
        ? QStringLiteral("legacy3401") : protocol;
    const bool stable = wireProtocol == QLatin1String("stable4143");
    if (!stable && wireProtocol != QLatin1String("legacy3401")) {
        qCWarning(lcSfuCall) << "media key refused category=unsupported_protocol";
        return;
    }
    const QByteArray raw =
        QByteArray::fromBase64(keyBase64.toUtf8(),
                               QByteArray::AbortOnBase64DecodingErrors);
    // Mirrors CallFrameCryptor::isSupportedRawKeyLength for the protocol, which
    // this target does not link; Rust already applied the same gate.
    const bool lengthOk = stable
        ? raw.size() >= 32 && raw.size() <= 64
        : raw.size() == 16 || raw.size() == 32;
    if (!lengthOk) {
        qCWarning(lcSfuCall) << "media key refused: unsupported length";
        return;
    }
    if (roomId == m_roomId) {
        m_pendingTrustRefusals.remove(sender + QChar(0x1f) + senderDeviceId);
        const QString identity =
            mediaKeyPeerIdentity(sender, senderDeviceId);
        if (!identity.isEmpty() && m_trustRefusedPeers.remove(identity) > 0) {
            Q_EMIT remoteMediaBlockedChanged();
            Q_EMIT participantsChanged();
            rebuildModels();
        }
    }

    InboundRing identity;
    identity.protocol = wireProtocol;
    identity.slot = mediaKeySlotForProtocol(wireProtocol);
    identity.memberInstance = memberInstance;
    identity.userId = sender;
    identity.deviceId = senderDeviceId;

    if (!active() || roomId != m_roomId) {
        // After a call ended its generation is spent: a key that arrives while
        // no call is starting must not be replayed into the next one.
        if (!active() && m_callGenerationArmed && m_roomId.isEmpty()) {
            qCInfo(lcSfuCall) << "media key from a previous call generation "
                                 "refused";
            return;
        }
        ParkedKey parked;
        parked.roomId = roomId;
        parked.sender = sender;
        parked.deviceId = senderDeviceId;
        parked.protocol = wireProtocol;
        parked.slot = identity.slot;
        parked.memberInstance = memberInstance;
        parked.index = keyIndex;
        parked.keyBase64 = keyBase64;
        parked.callGeneration = m_callGeneration;
        parked.callGenerationArmed = m_callGenerationArmed;
        parkMediaKey(parked);
        return;
    }

    if (!currentMemberConfirmsKey(identity)) {
        qCWarning(lcSfuCall) << "media key refused category=stale_membership";
        return;
    }

    const QString ringName = inboundRingName(identity);
    if (ringName.isEmpty())
        return;
    // A stable rejoin with a new member instance is a new ring. Retire the
    // previous membership's ring so its keys cannot decrypt the replacement.
    if (stable && !memberInstance.isEmpty()) {
        for (auto it = m_inboundRingKeys.begin();
             it != m_inboundRingKeys.end();) {
            if (it->protocol == QLatin1String("stable4143")
                && it->userId == sender && it->deviceId == senderDeviceId
                && it->memberInstance != memberInstance) {
                it = m_inboundRingKeys.erase(it);
            } else {
                ++it;
            }
        }
    }
    if (!m_inboundRingKeys.contains(ringName)
        && m_inboundRingKeys.size() >= kMaxParticipants)
        pruneDepartedInboundRings();
    if (!m_inboundRingKeys.contains(ringName)
        && m_inboundRingKeys.size() >= kMaxParticipants) {
        qCWarning(lcSfuCall) << "media key refused category=ring_capacity"
                             << "rings=" << m_inboundRingKeys.size()
                             << "held by current or recent senders";
        return;
    }
    installInboundKey(identity, keyIndex, raw);
    noteParticipantIdentities();
}

bool SfuCallController::currentMemberConfirmsKey(const InboundRing &ring) const
{
    // The legacy lane keeps its existing behaviour: Rust validated the claimed
    // device against the Olm sender, and the key may name no member instance.
    if (ring.protocol != QLatin1String("stable4143"))
        return true;
    if (ring.memberInstance.isEmpty() || !m_rtc || m_roomId.isEmpty())
        return false;
    const QVariantMap person =
        m_rtc->participantForIdentity(m_roomId, ring.memberInstance);
    if (!person.isEmpty()) {
        if (person.value(QStringLiteral("userId")).toString() != ring.userId
            || person.value(QStringLiteral("deviceId")).toString()
                   != ring.deviceId
            || person.value(QStringLiteral("protocol")).toString()
                   != QLatin1String("stable4143")
            || person.value(QStringLiteral("memberInstance")).toString()
                   != ring.memberInstance)
            return false;
        return true;
    }
    // The same device now names another member instance: this key belongs to
    // the membership it replaced.
    if (!m_rtc->rtcIdentityFor(m_roomId, ring.userId, ring.deviceId).isEmpty())
        return false;
    // An authoritative read that omits the member proves it departed. A read
    // still in flight cannot prove absence, and Rust already authenticated
    // the key, so keep it until the next snapshot or the prune grace.
    return !m_rtc->membershipViewComplete(m_roomId);
}

bool SfuCallController::installInboundKey(const InboundRing &identity,
                                          int index, const QByteArray &raw)
{
    if (!m_ringClock.isValid())
        m_ringClock.start();
    const QString ringName = inboundRingName(identity);
    if (ringName.isEmpty())
        return false;
    InboundRing &ring = m_inboundRingKeys[ringName];
    ring.protocol = identity.protocol;
    ring.slot = identity.slot;
    ring.memberInstance = identity.memberInstance;
    ring.userId = identity.userId;
    ring.deviceId = identity.deviceId;
    ring.keys.insert(index, raw);
    ring.lastKeyMs = m_ringClock.elapsed();
    ++m_inboundKeyInstalls;
#ifdef HAVE_LIGHTNING_WEBRTC
    if (!m_engine)
        return true;
    // Raw keys stay in memory only: in m_inboundRingKeys, which replays them
    // into each new subscriber engine and is pruned and cleared at teardown,
    // and in the engines' cryptors. Never persisted, logged or given to QML.
    const auto protocol =
        identity.protocol == QLatin1String("stable4143")
            ? CallFrameCryptor::MediaKeyProtocol::Stable
            : CallFrameCryptor::MediaKeyProtocol::Legacy;
    m_engine->setInboundKeyForProtocol(ringName, index, raw, protocol);
    for (const auto &receiver : std::as_const(m_subscriberEngines)) {
        if (!receiver.isNull())
            receiver->setInboundKeyForProtocol(ringName, index, raw, protocol);
    }
    if (protocol == CallFrameCryptor::MediaKeyProtocol::Legacy) {
        m_engine->noteParticipantIdentity(
            identity.userId + QLatin1Char(':') + identity.deviceId, ringName);
        for (const auto &receiver : std::as_const(m_subscriberEngines)) {
            if (!receiver.isNull())
                receiver->noteParticipantIdentity(
                    identity.userId + QLatin1Char(':') + identity.deviceId,
                    ringName);
        }
    }
    if (m_rtc) {
        const QString rtcIdentity = m_rtc->rtcIdentityFor(
            m_roomId, identity.userId, identity.deviceId);
        if (!rtcIdentity.isEmpty()) {
            m_engine->noteParticipantIdentity(rtcIdentity, ringName);
            for (const auto &receiver : std::as_const(m_subscriberEngines)) {
                if (!receiver.isNull())
                    receiver->noteParticipantIdentity(rtcIdentity, ringName);
            }
        }
    }
#else
    Q_UNUSED(raw);
#endif
    return true;
}

void SfuCallController::onMediaKeyTrustRefused(const QString &roomId,
                                               quint64 callGeneration,
                                               const QString &sender,
                                               const QString &deviceId)
{
    const quint64 current = trustRefusalGeneration();
    // The producer captured the live SFU registration; a refusal for another
    // room or an older call/receive instance cannot touch this call's peers.
    if (!active() || m_roomId.isEmpty() || roomId != m_roomId
        || callGeneration == 0)
        return;
    if (current == 0) {
        // The live call's SFU generation may arrive after its first key.
        rememberPendingTrustRefusal(sender, deviceId, callGeneration);
        return;
    }
    if (callGeneration != current)
        return;
    const QString identity = mediaKeyPeerIdentity(sender, deviceId);
    if (identity.isEmpty()) {
        rememberPendingTrustRefusal(sender, deviceId, callGeneration);
        return;
    }
    if (!applyTrustRefusal(identity, current))
        return;
    Q_EMIT remoteMediaBlockedChanged();
    Q_EMIT participantsChanged();
    rebuildModels();
}

QString SfuCallController::mediaKeyPeerIdentity(const QString &sender,
                                                const QString &deviceId) const
{
    if (sender.isEmpty() || deviceId.isEmpty())
        return {};
    const QString plain = sender + QLatin1Char(':') + deviceId;
    for (const QVariant &row : m_participants) {
        const QString identity =
            row.toMap().value(QStringLiteral("identity")).toString();
        if (identity.isEmpty())
            continue;
        if (m_rtc && !m_roomId.isEmpty()) {
            // A stable membership row is keyed by the hashed member id, so a
            // plain sender:device comparison misses it.
            const QVariantMap person =
                m_rtc->participantForIdentity(m_roomId, identity);
            if (person.value(QStringLiteral("userId")).toString() == sender
                && person.value(QStringLiteral("deviceId")).toString()
                    == deviceId) {
                return identity;
            }
        }
        if (identity == plain)
            return identity;
    }
    return {};
}

bool SfuCallController::applyTrustRefusal(const QString &identity,
                                         quint64 generation)
{
    if (identity.isEmpty() || generation == 0)
        return false;
    if (m_trustRefusedPeers.value(identity) == generation)
        return false;
    m_trustRefusedPeers.insert(identity, generation);
    if (m_keyRepair.identity == identity
        && (m_keyRepair.state == KeyRepairStatus::Requested
            || m_keyRepair.state == KeyRepairStatus::Indeterminate)) {
        m_keyRepair.state = KeyRepairStatus::Failed;
        Q_EMIT callKeyRepairChanged();
    }
    return true;
}

void SfuCallController::rememberPendingTrustRefusal(const QString &sender,
                                                    const QString &deviceId,
                                                    quint64 generation)
{
    if (sender.isEmpty() || deviceId.isEmpty() || generation == 0)
        return;
    constexpr int kMaxPendingTrustRefusals = 64;
    const QString key = sender + QChar(0x1f) + deviceId;
    if (!m_pendingTrustRefusals.contains(key)
        && m_pendingTrustRefusals.size() >= kMaxPendingTrustRefusals) {
        auto oldest = m_pendingTrustRefusals.begin();
        for (auto it = m_pendingTrustRefusals.begin();
             it != m_pendingTrustRefusals.end(); ++it) {
            if (it->sequence < oldest->sequence)
                oldest = it;
        }
        m_pendingTrustRefusals.erase(oldest);
    }
    PendingTrustRefusal pending;
    pending.sender = sender;
    pending.deviceId = deviceId;
    pending.generation = generation;
    pending.sequence = ++m_pendingTrustRefusalSequence;
    m_pendingTrustRefusals.insert(key, pending);
}

void SfuCallController::applyPendingTrustRefusals(bool &trustChanged)
{
    const quint64 current = trustRefusalGeneration();
    for (auto it = m_pendingTrustRefusals.begin();
         it != m_pendingTrustRefusals.end();) {
        if (current == 0) {
            ++it;
            continue;
        }
        if (it->generation != current) {
            it = m_pendingTrustRefusals.erase(it);
            continue;
        }
        const QString identity =
            mediaKeyPeerIdentity(it->sender, it->deviceId);
        if (identity.isEmpty()) {
            ++it;
            continue;
        }
        if (applyTrustRefusal(identity, it->generation))
            trustChanged = true;
        it = m_pendingTrustRefusals.erase(it);
    }
}

void SfuCallController::learnSfuGeneration(quint64 generation)
{
    const bool first = m_sfuGeneration == 0;
    m_sfuGeneration = generation;
    if (first && generation != 0)
        drainPendingTrustRefusals();
}

void SfuCallController::drainPendingTrustRefusals()
{
    bool trustChanged = false;
    applyPendingTrustRefusals(trustChanged);
    if (!trustChanged)
        return;
    Q_EMIT remoteMediaBlockedChanged();
    Q_EMIT participantsChanged();
    rebuildModels();
}

void SfuCallController::pruneDepartedInboundRings()
{
    if (!m_rtc || !m_ringClock.isValid())
        return;
    reconcileMembershipGapRings();
    // Truncated or non-authoritative reads cannot show that a peer has left.
    const bool membershipKnown = m_rtc->membershipViewComplete(m_roomId);
    // The merged list is capped at kMaxParticipants and may omit a subscriber
    // connection's rows, so presence is built from the per-connection data.
    QSet<QString> directSfu;
    QSet<QString> boundSfu;
    const auto noteSfuIdentity =
        [this, &directSfu, &boundSfu](const QString &identity) {
            if (identity.isEmpty())
                return;
            directSfu.insert(identity);
            const QVariantMap person =
                m_rtc->participantForIdentity(m_roomId, identity);
            const QString userId =
                person.value(QStringLiteral("userId")).toString();
            const QString deviceId =
                person.value(QStringLiteral("deviceId")).toString();
            if (!userId.isEmpty() && !deviceId.isEmpty())
                boundSfu.insert(mediaKeyRingName(userId, deviceId));
            QString boundUser;
            QString boundDevice;
            if (bindingForIdentity(identity, boundUser, boundDevice))
                boundSfu.insert(mediaKeyRingName(boundUser, boundDevice));
        };
    for (auto it = m_publisherParticipants.cbegin();
         it != m_publisherParticipants.cend(); ++it)
        noteSfuIdentity(it.key());
    for (auto connection = m_subscriberParticipants.cbegin();
         connection != m_subscriberParticipants.cend(); ++connection) {
        for (auto row = connection.value().cbegin();
             row != connection.value().cend(); ++row)
            noteSfuIdentity(row.key());
    }
    const auto inSfu = [this, &directSfu, &boundSfu](const QString &userId,
                                                     const QString &deviceId) {
        return directSfu.contains(userId + QLatin1Char(':') + deviceId)
            || boundSfu.contains(mediaKeyRingName(userId, deviceId));
    };
    const qint64 now = m_ringClock.elapsed();
    qint64 nextDeadlineMs = -1;
    bool newGap = false;
    int pruned = 0;
    for (auto it = m_inboundRingKeys.begin(); it != m_inboundRingKeys.end();) {
        const QString gapRing = mediaKeyRingName(it->userId, it->deviceId);
        // A stable member's replacement instance means this ring's membership
        // is gone even though the same user and device are still present.
        const bool stableRing =
            it->protocol == QLatin1String("stable4143")
            && !it->memberInstance.isEmpty();
        const QVariantMap stablePerson = stableRing
            ? m_rtc->participantForIdentity(m_roomId, it->memberInstance)
            : QVariantMap();
        // A row for this device with missing identity metadata still proves
        // presence; its absence is not proof that the sender departed.
        const bool membershipPresent = stableRing
            ? !stablePerson.isEmpty()
                && stablePerson.value(QStringLiteral("userId")).toString()
                       == it->userId
                && stablePerson.value(QStringLiteral("deviceId")).toString()
                       == it->deviceId
            : !m_rtc->rtcIdentityFor(m_roomId, it->userId, it->deviceId)
                   .isEmpty()
                || m_rtc->hasMembershipDevice(m_roomId, it->userId,
                                              it->deviceId);
        // The grace covers a key that arrives before its sender's membership.
        if (now - it->lastKeyMs < m_inboundRingGraceMs) {
            if (!membershipPresent && membershipKnown
                && !inSfu(it->userId, it->deviceId)) {
                const qint64 deadline = it->lastKeyMs + m_inboundRingGraceMs;
                if (nextDeadlineMs < 0 || deadline < nextDeadlineMs)
                    nextDeadlineMs = deadline;
            }
            ++it;
            continue;
        }
        if (membershipPresent) {
            m_membershipGapRings.remove(gapRing);
            ++it;
            continue;
        }
        // A membership gap does not prove departure while the SFU still lists
        // the sender. Ask once per episode; a second call would make
        // refreshFromServer queue a poked duplicate after the read completes.
        if (inSfu(it->userId, it->deviceId)) {
            if (noteMembershipGap(it->userId, it->deviceId))
                newGap = true;
            ++it;
            continue;
        }
        // An unknown or incomplete membership view cannot show absence either.
        if (!membershipKnown) {
            ++it;
            continue;
        }
        m_membershipGapRings.remove(gapRing);
        it = m_inboundRingKeys.erase(it);
        ++pruned;
    }
    if (nextDeadlineMs >= 0) {
        if (!m_inboundRingGraceTimer.isActive()
            || nextDeadlineMs < m_inboundRingGraceDeadlineMs) {
            m_inboundRingGraceDeadlineMs = nextDeadlineMs;
            m_inboundRingGraceTimer.start(
                int(qMax<qint64>(nextDeadlineMs - now, 1)));
        }
    } else {
        m_inboundRingGraceTimer.stop();
        m_inboundRingGraceDeadlineMs = -1;
    }
    if (newGap)
        requestServerMembershipRead();
    else if (m_membershipGapRings.isEmpty())
        resetMembershipGapReread();
    if (pruned > 0)
        qCInfo(lcSfuCall) << "media key rings of departed senders retired count="
                          << pruned;
}

void SfuCallController::onInboundRingGraceTimer()
{
    m_inboundRingGraceDeadlineMs = -1;
    if (m_engine.isNull() || !m_rtc) {
        pruneDepartedInboundRings();
        return;
    }
    noteParticipantIdentities();
}

void SfuCallController::replayInboundKeys(SfuMediaEngine *engine) const
{
#ifdef HAVE_LIGHTNING_WEBRTC
    for (auto ring = m_inboundRingKeys.cbegin(); ring != m_inboundRingKeys.cend();
         ++ring) {
        const auto protocol =
            ring->protocol == QLatin1String("stable4143")
                ? CallFrameCryptor::MediaKeyProtocol::Stable
                : CallFrameCryptor::MediaKeyProtocol::Legacy;
        for (auto key = ring->keys.cbegin(); key != ring->keys.cend(); ++key)
            engine->setInboundKeyForProtocol(ring.key(), key.key(),
                                             key.value(), protocol);
    }
#else
    Q_UNUSED(engine);
#endif
}

void SfuCallController::attachSubscriberEngineForTest(int connectionId,
                                                      SfuMediaEngine *engine)
{
#ifdef HAVE_LIGHTNING_WEBRTC
    m_subscriberEngines.insert(connectionId, engine);
    engine->setReceiveNamespace(QStringLiteral("c%1:").arg(connectionId));
    applyCaptionTap(engine);
    replayInboundKeys(engine);
#else
    Q_UNUSED(connectionId);
    Q_UNUSED(engine);
#endif
}

void SfuCallController::attachVideoSink(const QString &identity,
                                        QObject *videoSink)
{
#ifdef HAVE_LIGHTNING_WEBRTC
    if (!m_videoRouter)
        return;
    auto *sink = qobject_cast<QVideoSink *>(videoSink);
    const QString cameraKey = trackKeyForSource(
        identity, QStringLiteral("camera"));
    const QString streamId = streamIdForIdentity(identity);
    if (!cameraKey.isEmpty())
        m_videoRouter->attachSink(cameraKey, sink);
    if (!streamId.isEmpty())
        m_videoRouter->attachSink(streamId, sink);
#else
    Q_UNUSED(identity); Q_UNUSED(videoSink);
#endif
}

void SfuCallController::attachScreenSink(const QString &identity,
                                         QObject *videoSink)
{
#ifdef LIGHTNING_ENABLE_SCREENSHOT_DEMO
    if (m_demoCall) {
        if (auto *sink = qobject_cast<QVideoSink *>(videoSink)) {
            const QImage still(QStringLiteral(
                ":/qt/qml/MatrixClient/resources/screenshot-demo/share-poster.jpg"));
            if (!still.isNull())
                sink->setVideoFrame(QVideoFrame(still));
        }
        return;
    }
#endif
#ifdef HAVE_LIGHTNING_WEBRTC
    if (!m_videoRouter)
        return;
    auto *sink = qobject_cast<QVideoSink *>(videoSink);
    const QString key = trackKeyForSource(identity,
                                          QStringLiteral("screen_share"));
    if (key.isEmpty())
        return;
    m_videoRouter->attachSink(key, sink);
#else
    Q_UNUSED(identity); Q_UNUSED(videoSink);
#endif
}

void SfuCallController::attachLocalCameraSink(QObject *videoSink)
{
#ifdef HAVE_LIGHTNING_WEBRTC
    if (!m_videoRouter)
        return;
    m_videoRouter->attachSink(SfuMediaEngine::localCameraStreamId(),
                              qobject_cast<QVideoSink *>(videoSink));
#else
    Q_UNUSED(videoSink);
#endif
}

void SfuCallController::attachLocalScreenSink(QObject *videoSink)
{
#ifdef HAVE_LIGHTNING_WEBRTC
    if (!m_videoRouter)
        return;
    m_videoRouter->attachSink(SfuMediaEngine::localScreenStreamId(),
                              qobject_cast<QVideoSink *>(videoSink));
#else
    Q_UNUSED(videoSink);
#endif
}

void SfuCallController::detachSink(QObject *videoSink)
{
#ifdef HAVE_LIGHTNING_WEBRTC
    if (!m_videoRouter)
        return;
    auto *sink = qobject_cast<QVideoSink *>(videoSink);
    if (!sink)
        return;
    m_videoRouter->releaseSink(sink);
#else
    Q_UNUSED(videoSink);
#endif
}

bool SfuCallController::isRoutingVideoTo(const QString &streamId) const
{
#ifdef HAVE_LIGHTNING_WEBRTC
    return m_videoRouter && m_videoRouter->watching(streamId);
#else
    Q_UNUSED(streamId);
    return false;
#endif
}

QString SfuCallController::trackKeyForSource(const QString &identity,
                                            const QString &source) const
{
    if (identity.isEmpty() || source.isEmpty())
        return {};
    QString fallback;
    for (const QVariant &row : m_participants) {
        const QVariantMap participant = row.toMap();
        if (participant.value(QStringLiteral("identity")).toString()
            != identity) {
            continue;
        }
        for (const QVariant &t :
             participant.value(QStringLiteral("tracks")).toList()) {
            const QVariantMap track = t.toMap();
            if (track.value(QStringLiteral("source")).toString() != source)
                continue;
            const QString sid = track.value(QStringLiteral("sid")).toString();
            if (sid.isEmpty())
                continue;
            if (!track.value(QStringLiteral("muted")).toBool())
                return sid;
            if (fallback.isEmpty())
                fallback = sid;
        }
        return fallback;
    }
    return {};
}

QStringList SfuCallController::offeredVideoCodecs(const QString &trackKey) const
{
    if (trackKey.isEmpty())
        return {};
    for (const QVariant &row : m_participants) {
        for (const QVariant &t :
             row.toMap().value(QStringLiteral("tracks")).toList()) {
            const QVariantMap track = t.toMap();
            if (track.value(QStringLiteral("sid")).toString() != trackKey)
                continue;
            if (track.value(QStringLiteral("kind")).toString()
                != QLatin1String("video"))
                return {};
            return track.value(QStringLiteral("codecs")).toStringList();
        }
    }
    return {};
}

QString SfuCallController::unsupportedVideoCodec(const QString &trackKey) const
{
#ifdef HAVE_LIGHTNING_WEBRTC
    const QStringList mimes = offeredVideoCodecs(trackKey);
    if (mimes.isEmpty())
        return {};
    QStringList receivable;
    for (const auto &codec :
         SfuMediaEngine::receivableVideoCodecs(m_roomEncrypted))
        receivable << codec.encoding;
    QStringList available;
    for (const auto &codec :
         SfuMediaEngine::receivableVideoCodecsForReason(m_roomEncrypted))
        available << codec.encoding;
    return lightning::calls::unsupportedVideo(mimes, receivable, available,
                                              m_roomEncrypted).codec;
#else
    Q_UNUSED(trackKey);
#endif
    return {};
}

QString SfuCallController::unsupportedVideoReason(const QString &trackKey) const
{
#ifdef HAVE_LIGHTNING_WEBRTC
    const QStringList mimes = offeredVideoCodecs(trackKey);
    if (mimes.isEmpty())
        return {};
    QStringList receivable;
    for (const auto &codec :
         SfuMediaEngine::receivableVideoCodecs(m_roomEncrypted))
        receivable << codec.encoding;
    QStringList available;
    for (const auto &codec :
         SfuMediaEngine::receivableVideoCodecsForReason(m_roomEncrypted))
        available << codec.encoding;
    return lightning::calls::unsupportedVideo(mimes, receivable, available,
                                              m_roomEncrypted).reason;
#else
    Q_UNUSED(trackKey);
#endif
    return {};
}

void SfuCallController::applyRemoteMediaBlock(const QString &streamId,
                                              const QString &trackId,
                                              const QString &reason,
                                              quint64 generation,
                                              quint64 probeId,
                                              bool authenticatedFrame)
{
    if (!sfuSessionLive() || streamId.isEmpty()
        || !mediaBlockGenerationIsCurrent(generation)) {
        return;
    }
    const auto retired = m_retiredProbeLimits.constFind(streamId);
    if (retired != m_retiredProbeLimits.cend()
        && (probeId == 0 || probeId <= retired.value())) {
        return;
    }
    const QString key = probeId != 0
        ? QStringLiteral("%1:%2").arg(generation).arg(probeId)
        : trackId.isEmpty() ? streamId
                            : streamId + QChar(0x1f) + trackId;
    bool stateChanged = false;
    QString clearedIdentity;
    if (reason.isEmpty()) {
        const auto existing = m_blockedMediaTracks.constFind(key);
        if (existing != m_blockedMediaTracks.cend()
            && !existing->identity.isEmpty())
            clearedIdentity = existing->identity;
        stateChanged = m_blockedMediaTracks.remove(key) > 0;
        if (stateChanged && clearedIdentity.isEmpty())
            clearedIdentity = identityForStreamId(streamId);
    } else {
        QString identity = identityForStreamId(streamId);
        const auto existing = m_blockedMediaTracks.constFind(key);
        if (existing != m_blockedMediaTracks.cend()) {
            if (!existing->identity.isEmpty()) {
                if (!identity.isEmpty() && identity != existing->identity)
                    return;
                identity = existing->identity;
            }
        }
        BlockedMediaTrack blocked;
        blocked.streamId = streamId;
        blocked.identity = identity;
        blocked.reason = finiteMediaBlockReason(reason);
        stateChanged = existing == m_blockedMediaTracks.cend()
            || existing->identity != blocked.identity
            || existing->reason != blocked.reason;
        if (stateChanged)
            m_blockedMediaTracks.insert(key, blocked);
    }
    if (!stateChanged)
        return;
    Q_EMIT remoteMediaBlockedChanged();
    Q_EMIT participantsChanged();
    rebuildModels();
    if (authenticatedFrame && !clearedIdentity.isEmpty())
        noteKeyRepairMediaResumed(clearedIdentity);
}

bool SfuCallController::mediaBlockGenerationIsCurrent(
    quint64 generation) const
{
    if (m_mediaBlockTestGeneration)
        return generation == m_mediaBlockGenerationForTest;
#ifdef HAVE_LIGHTNING_WEBRTC
    return !m_engine.isNull() && generation == m_engine->sessionGeneration();
#else
    return generation == m_mediaBlockGenerationForTest;
#endif
}

void SfuCallController::noteParticipantStreamOwners()
{
    QHash<QString, QString> current;
    QSet<QString> identities;
    for (const QVariant &row : std::as_const(m_participants)) {
        const QVariantMap participant = row.toMap();
        const QString sid = participant.value(QStringLiteral("sid")).toString();
        const QString identity =
            participant.value(QStringLiteral("identity")).toString();
        if (!identity.isEmpty())
            identities.insert(identity);
        if (!sid.isEmpty() && !identity.isEmpty())
            current.insert(sid, identity);
    }
    bool trustChanged = false;
    for (auto it = m_trustRefusedPeers.begin();
         it != m_trustRefusedPeers.end();) {
        if (!identities.contains(it.key())) {
            it = m_trustRefusedPeers.erase(it);
            trustChanged = true;
        } else {
            ++it;
        }
    }
    applyPendingTrustRefusals(trustChanged);
    if (!m_keyRepair.identity.isEmpty()
        && !identities.contains(m_keyRepair.identity))
        dropKeyRepairForIdentity(m_keyRepair.identity);
    if (trustChanged)
        Q_EMIT remoteMediaBlockedChanged();
    for (auto it = m_streamOwners.cbegin(); it != m_streamOwners.cend();
         ++it) {
        if (current.value(it.key()) != it.value())
            m_retiredProbeLimits.insert(it.key(), mediaProbeSequence());
    }
    m_streamOwners = current;
}

quint64 SfuCallController::mediaProbeSequence() const
{
#ifdef HAVE_LIGHTNING_WEBRTC
    return m_engine.isNull() ? 0 : m_engine->probeSequence();
#else
    return m_mediaProbeSequenceForTest;
#endif
}

void SfuCallController::reconcileBlockedMediaStreams()
{
    if (m_blockedMediaTracks.isEmpty())
        return;
    const bool had = remoteMediaBlocked();
    const int unidentifiedBefore = unidentifiedMediaBlockCount();
    const QString unidentifiedReasonBefore = unidentifiedMediaBlockReason();
    bool changed = false;
    for (auto it = m_blockedMediaTracks.begin();
         it != m_blockedMediaTracks.end();) {
        const QString identity = identityForStreamId(it->streamId);
        if (it->identity.isEmpty()) {
            if (!identity.isEmpty()) {
                it->identity = identity;
                changed = true;
            }
            ++it;
        } else if (identity != it->identity) {
            m_retiredProbeLimits.insert(it->streamId, mediaProbeSequence());
            it = m_blockedMediaTracks.erase(it);
            changed = true;
        } else {
            ++it;
        }
    }
    if (had != remoteMediaBlocked()
        || unidentifiedBefore != unidentifiedMediaBlockCount()
        || unidentifiedReasonBefore != unidentifiedMediaBlockReason()) {
        changed = true;
    }
    if (changed) {
        Q_EMIT remoteMediaBlockedChanged();
        Q_EMIT participantsChanged();
        rebuildModels();
    }
}

bool SfuCallController::mediaBlockedFor(const QString &identity) const
{
    return !mediaBlockReasonFor(identity).isEmpty();
}

QString SfuCallController::mediaBlockReasonFor(const QString &identity) const
{
    if (identity.isEmpty())
        return {};
    const quint64 generation = trustRefusalGeneration();
    if (generation != 0 && m_trustRefusedPeers.value(identity) == generation)
        return QStringLiteral("device_trust_refused");
    if (m_blockedMediaTracks.isEmpty())
        return {};
    QString best;
    int bestRank = 4;
    for (const BlockedMediaTrack &blocked : m_blockedMediaTracks) {
        if (blocked.identity != identity)
            continue;
        const int rank = mediaBlockReasonRank(blocked.reason);
        if (rank < bestRank) {
            bestRank = rank;
            best = blocked.reason;
        }
    }
    return best;
}

int SfuCallController::unidentifiedMediaBlockCount() const
{
    int count = 0;
    for (const BlockedMediaTrack &blocked : m_blockedMediaTracks) {
        if (blocked.identity.isEmpty())
            ++count;
    }
    return count;
}

QString SfuCallController::unidentifiedMediaBlockReason() const
{
    QString best;
    int bestRank = 4;
    for (const BlockedMediaTrack &blocked : m_blockedMediaTracks) {
        if (!blocked.identity.isEmpty())
            continue;
        const int rank = mediaBlockReasonRank(blocked.reason);
        if (rank < bestRank) {
            bestRank = rank;
            best = blocked.reason;
        }
    }
    return best;
}

QString SfuCallController::identityForStreamId(const QString &streamId) const
{
    if (streamId.isEmpty() || !m_rtc || m_roomId.isEmpty())
        return {};
    for (const QVariant &row : m_participants) {
        const QVariantMap participant = row.toMap();
        if (participant.value(QStringLiteral("sid")).toString() != streamId)
            continue;
        const QString identity =
            participant.value(QStringLiteral("identity")).toString();
        if (identity.isEmpty()
            || m_rtc->participantForIdentity(m_roomId, identity).isEmpty()) {
            continue;
        }
        return identity;
    }
    return {};
}

QString SfuCallController::streamIdForIdentity(const QString &identity) const
{
    if (identity.isEmpty())
        return {};
    for (const QVariant &row : m_participants) {
        const QVariantMap participant = row.toMap();
        if (participant.value(QStringLiteral("identity")).toString()
            != identity) {
            continue;
        }
        return participant.value(QStringLiteral("sid")).toString();
    }
    return {};
}

namespace {
/// The membership instance behind a resolved participant: stable member id,
/// else legacy join time. A refresh keeps both; a rejoin replaces them.
QString membershipInstanceFor(const QVariantMap &person,
                              const QString &identity)
{
    if (person.value(QStringLiteral("wireFormat")).toString()
        == QLatin1String("rtc")) {
        const QString hashed =
            person.value(QStringLiteral("hashedRtcIdentity")).toString();
        const QString memberId = hashed.isEmpty()
            ? person.value(QStringLiteral("rtcIdentity")).toString()
            : hashed;
        if (!memberId.isEmpty())
            return QStringLiteral("stable:") + memberId;
    }
    const qint64 joinedAt =
        person.value(QStringLiteral("joinedAtMs")).toLongLong();
    if (joinedAt > 0)
        return QStringLiteral("legacy:") + QString::number(joinedAt);
    return identity;
}
} // namespace

QList<SfuCallController::KeyTarget> SfuCallController::mediaKeyTargets() const
{
    QList<KeyTarget> out;
    if (!m_rtc || m_roomId.isEmpty())
        return out;
    QSet<QString> seen;
    for (const QVariant &row : std::as_const(m_participants)) {
        const QVariantMap participant = row.toMap();
        const QString identity =
            participant.value(QStringLiteral("identity")).toString();
        if (identity.isEmpty() || identity == m_ownIdentity)
            continue;
        const QVariantMap person =
            m_rtc->participantForIdentity(m_roomId, identity);
        if (person.value(QStringLiteral("ownDevice")).toBool())
            continue;
        KeyTarget target;
        target.userId = person.value(QStringLiteral("userId")).toString();
        target.deviceId = person.value(QStringLiteral("deviceId")).toString();
        target.session = participant.value(QStringLiteral("sid")).toString();
        if (target.userId.isEmpty() || target.deviceId.isEmpty())
            continue;
        // The SFU sid survives a rejoin; the membership instance does not.
        target.memberInstance = membershipInstanceFor(person, identity);
        const QString device = keyTargetDevice(target);
        if (seen.contains(device))
            continue;
        seen.insert(device);
        out.append(target);
    }
    return out;
}

QString SfuCallController::mediaKeyTargetsJson(const QList<KeyTarget> &targets)
{
    QJsonArray out;
    for (const KeyTarget &t : targets) {
        QJsonObject target;
        target.insert(QStringLiteral("user_id"), t.userId);
        target.insert(QStringLiteral("device_id"), t.deviceId);
        out.append(target);
    }
    return QString::fromUtf8(QJsonDocument(out).toJson(QJsonDocument::Compact));
}

QString SfuCallController::keyTargetDevice(const KeyTarget &target)
{
    return target.userId + QChar(0x1f) + target.deviceId;
}

QString SfuCallController::keyTargetSession(const KeyTarget &target)
{
    return target.session + QChar(0x1f) + target.memberInstance;
}

QString SfuCallController::mediaKeyRingName(const QString &userId,
                                            const QString &deviceId)
{
    if (userId.isEmpty() || deviceId.isEmpty())
        return {};
    return userId + QChar(0x1f) + deviceId;
}

QString SfuCallController::inboundRingName(const InboundRing &ring)
{
    if (ring.userId.isEmpty() || ring.deviceId.isEmpty())
        return {};
    const QString base = mediaKeyRingName(ring.userId, ring.deviceId);
    if (ring.protocol != QLatin1String("stable4143"))
        return base;
    return base + QChar(0x1f) + QStringLiteral("stable") + QChar(0x1f)
        + ring.slot + QChar(0x1f) + ring.memberInstance;
}

QString SfuCallController::mediaKeySlotForProtocol(const QString &protocol)
{
    if (protocol == QLatin1String("stable4143"))
        return QStringLiteral("m.call#room");
    if (protocol == QLatin1String("legacy3401"))
        return QStringLiteral("m.call#ROOM");
    return {};
}

bool SfuCallController::bindingForIdentity(const QString &identity,
                                           QString &userId,
                                           QString &deviceId) const
{
    const auto it = m_sfuIdentityBindings.constFind(identity);
    if (it == m_sfuIdentityBindings.cend() || it->conflicted)
        return false;
    userId = it->userId;
    deviceId = it->deviceId;
    return true;
}

void SfuCallController::rememberSfuIdentityBindings()
{
    if (!m_rtc)
        return;
    QSet<QString> present;
    const auto noteIdentity = [this, &present](const QString &identity) {
        if (identity.isEmpty() || present.contains(identity))
            return;
        present.insert(identity);
        const QVariantMap person =
            m_rtc->participantForIdentity(m_roomId, identity);
        const QString userId = person.value(QStringLiteral("userId")).toString();
        const QString deviceId =
            person.value(QStringLiteral("deviceId")).toString();
        if (!userId.isEmpty() && !deviceId.isEmpty()) {
            m_sfuIdentityBindings.insert(
                identity, SfuIdentityBinding{userId, deviceId, false});
            return;
        }
        const auto existing = m_sfuIdentityBindings.find(identity);
        if (existing == m_sfuIdentityBindings.end() || existing->conflicted)
            return;
        // The member device is still in the snapshot but no longer maps to
        // this identity uniquely: treat it as a conflict, not as absence.
        if (!m_rtc->rtcIdentityFor(m_roomId, existing->userId,
                                   existing->deviceId)
                 .isEmpty()) {
            existing->conflicted = true;
        }
    };
    // The merged list may omit a subscriber connection's rows under its cap.
    for (auto it = m_publisherParticipants.cbegin();
         it != m_publisherParticipants.cend(); ++it)
        noteIdentity(it.key());
    for (auto connection = m_subscriberParticipants.cbegin();
         connection != m_subscriberParticipants.cend(); ++connection) {
        for (auto row = connection.value().cbegin();
             row != connection.value().cend(); ++row)
            noteIdentity(row.key());
    }
    for (auto it = m_sfuIdentityBindings.begin();
         it != m_sfuIdentityBindings.end();) {
        if (present.contains(it.key()))
            ++it;
        else
            it = m_sfuIdentityBindings.erase(it);
    }
}

void SfuCallController::reconcileMembershipGapRings()
{
    if (!m_rtc)
        return;
    for (auto it = m_membershipGapRings.begin();
         it != m_membershipGapRings.end();) {
        const int separator = it->indexOf(QChar(0x1f));
        if (separator <= 0
            || !m_rtc->rtcIdentityFor(m_roomId, it->left(separator),
                                      it->mid(separator + 1)).isEmpty()) {
            it = m_membershipGapRings.erase(it);
        } else {
            ++it;
        }
    }
    if (m_membershipGapRings.isEmpty())
        resetMembershipGapReread();
}

bool SfuCallController::noteMembershipGap(const QString &userId,
                                          const QString &deviceId)
{
    if (!m_rtc)
        return false;
    const QString ring = mediaKeyRingName(userId, deviceId);
    if (ring.isEmpty() || m_membershipGapRings.contains(ring))
        return false;
    if (!m_rtc->rtcIdentityFor(m_roomId, userId, deviceId).isEmpty())
        return false;
    m_membershipGapRings.insert(ring);
    return true;
}

void SfuCallController::requestServerMembershipRead()
{
    if (!m_rtc || m_roomId.isEmpty())
        return;
    const bool hasGap = !m_membershipGapRings.isEmpty();
    if (hasGap && m_membershipGapRereadRequested)
        return;
    const qint64 remaining =
        m_rtc->serverReadCooldownRemainingMs(m_roomId);
    if (remaining > 0) {
        if (hasGap) {
            m_membershipGapRereadRequested = true;
            if (!m_membershipGapRereadTimer.isActive())
                m_membershipGapRereadTimer.start(int(remaining + 1));
        }
        return;
    }
    if (hasGap)
        m_membershipGapRereadRequested = true;
    m_rtc->refreshFromServer(m_roomId);
}

void SfuCallController::retryServerMembershipRead()
{
    if (m_membershipGapRings.isEmpty()) {
        resetMembershipGapReread();
        return;
    }
    m_membershipGapRereadRequested = false;
    requestServerMembershipRead();
}

void SfuCallController::resetMembershipGapReread()
{
    m_membershipGapRereadTimer.stop();
    m_membershipGapRereadRequested = false;
}

void SfuCallController::clearIdentityReconciliationState()
{
    m_sfuIdentityBindings.clear();
    m_membershipGapRings.clear();
    resetMembershipGapReread();
    m_inboundRingGraceTimer.stop();
    m_inboundRingGraceDeadlineMs = -1;
}

void SfuCallController::noteParticipantIdentities()
{
#ifdef HAVE_LIGHTNING_WEBRTC
    if (m_engine.isNull() || !m_rtc)
        return;
    rememberSfuIdentityBindings();
    pruneDepartedInboundRings();
    QVariantList allRows;
    for (const QVariantMap &row : std::as_const(m_publisherParticipants))
        allRows.append(row);
    for (auto it = m_subscriberParticipants.cbegin();
         it != m_subscriberParticipants.cend(); ++it) {
        for (const QVariantMap &row : it.value())
            allRows.append(row);
    }
    // Names every engine keeps: each keyed sender's ring and the aliases a key
    // arrival binds to it, since its stream may not be listed yet.
    QSet<QString> keyed;
    for (auto it = m_inboundRingKeys.cbegin(); it != m_inboundRingKeys.cend();
         ++it) {
        keyed.insert(it.key());
        keyed.insert(it->userId + QLatin1Char(':') + it->deviceId);
        if (!it->memberInstance.isEmpty())
            keyed.insert(it->memberInstance);
        const QString rtcIdentity =
            m_rtc->rtcIdentityFor(m_roomId, it->userId, it->deviceId);
        if (!rtcIdentity.isEmpty()) {
            const auto conflict =
                m_sfuIdentityBindings.constFind(rtcIdentity);
            if (conflict == m_sfuIdentityBindings.cend()
                || !conflict->conflicted) {
                keyed.insert(rtcIdentity);
            }
        }
        for (auto binding = m_sfuIdentityBindings.cbegin();
             binding != m_sfuIdentityBindings.cend(); ++binding) {
            if (!binding->conflicted && binding->userId == it->userId
                && binding->deviceId == it->deviceId) {
                keyed.insert(binding.key());
            }
        }
    }
    QHash<SfuMediaEngine *, QSet<QString>> live;
    bool rereadWanted = false;
    for (const QVariant &row : std::as_const(allRows)) {
        const QVariantMap participant = row.toMap();
        const QString identity =
            participant.value(QStringLiteral("identity")).toString();
        const QString sid = participant.value(QStringLiteral("sid")).toString();
        if (identity.isEmpty() || sid.isEmpty())
            continue;
        SfuMediaEngine *receiver = m_engine.data();
        QString rawSid = sid;
        for (auto it = m_subscriberEngines.cbegin();
             it != m_subscriberEngines.cend(); ++it) {
            const QString prefix = QStringLiteral("c%1:").arg(it.key());
            if (sid.startsWith(prefix)) {
                receiver = it.value().data();
                rawSid = sid.mid(prefix.size());
                break;
            }
        }
        if (!receiver)
            continue;
        const QVariantMap person =
            m_rtc->participantForIdentity(m_roomId, identity);
        bool conflicted = false;
        if (person.isEmpty()) {
            const auto binding = m_sfuIdentityBindings.constFind(identity);
            if (binding != m_sfuIdentityBindings.cend()) {
                conflicted = binding->conflicted;
            } else {
                for (auto ring = m_inboundRingKeys.cbegin();
                     ring != m_inboundRingKeys.cend(); ++ring) {
                    if (ring->userId + QLatin1Char(':') + ring->deviceId
                            == identity
                        && !m_rtc->rtcIdentityFor(m_roomId, ring->userId,
                                                  ring->deviceId)
                                .isEmpty()) {
                        conflicted = true;
                        break;
                    }
                }
            }
        }
        if (conflicted) {
            // A conflicting current identity must not use a cached ring or
            // leave an alias behind for a fresh stream id.
            keyed.remove(identity);
            continue;
        }
        receiver->noteParticipantIdentity(rawSid, identity);
        QSet<QString> &names = live[receiver];
        names.insert(rawSid);
        names.insert(identity);
        QString userId = person.value(QStringLiteral("userId")).toString();
        QString deviceId = person.value(QStringLiteral("deviceId")).toString();
        if (userId.isEmpty() || deviceId.isEmpty()) {
            if (!bindingForIdentity(identity, userId, deviceId)) {
                // A legacy SFU identity is exactly the keyed sender's
                // user:device, so its ring itself is the association.
                for (auto ring = m_inboundRingKeys.cbegin();
                     ring != m_inboundRingKeys.cend(); ++ring) {
                    if (ring->userId + QLatin1Char(':') + ring->deviceId
                        == identity) {
                        userId = ring->userId;
                        deviceId = ring->deviceId;
                        break;
                    }
                }
            }
        }
        const QString name = mediaKeyRingName(userId, deviceId);
        if (!name.isEmpty()) {
            receiver->noteParticipantIdentity(rawSid, name);
            names.insert(name);
            bool hasRing = m_inboundRingKeys.contains(name);
            const QString personIdentity =
                person.value(QStringLiteral("rtcIdentity")).toString();
            for (auto ring = m_inboundRingKeys.cbegin();
                 ring != m_inboundRingKeys.cend(); ++ring) {
                if (ring->userId != userId || ring->deviceId != deviceId)
                    continue;
                // A stable ring names one member instance; an SFU identity
                // for the replacement must not fall back to the old ring.
                if (ring->protocol == QLatin1String("stable4143")
                    && !ring->memberInstance.isEmpty()
                    && identity != ring->memberInstance
                    && personIdentity != ring->memberInstance)
                    continue;
                receiver->noteParticipantIdentity(rawSid, ring.key());
                names.insert(ring.key());
                hasRing = true;
            }
            if (person.isEmpty()) {
                if (hasRing) {
                    if (noteMembershipGap(userId, deviceId))
                        rereadWanted = true;
                } else {
                    rereadWanted = true;
                }
            }
            continue;
        }
        rereadWanted = true;
    }
    if (rereadWanted)
        requestServerMembershipRead();
    // Stream ids change on every reconnect; without this the aliases of
    // departed streams and senders accumulate for the whole call.
    m_engine->retainReceiveNames(QSet<QString>(keyed).unite(live.value(m_engine.data())));
    for (const auto &receiver : std::as_const(m_subscriberEngines)) {
        if (!receiver.isNull())
            receiver->retainReceiveNames(QSet<QString>(keyed).unite(live.value(receiver.data())));
    }
    if (!qEnvironmentVariableIsEmpty("LIGHTNING_CALL_TRACE"))
        qCInfo(lcSfuCall) << "media key rings keyed=" << m_inboundRingKeys.size()
                          << "parked=" << m_parkedKeys.size();
#endif
}

void SfuCallController::reconcileKeyLane()
{
    if (!active())
        return;
    ++m_keyLaneReconciles;
    noteParticipantIdentities();
    distributeKeyIfNeeded();
}

int SfuCallController::sfuPeerCount() const
{
    int peers = 0;
    for (const QVariant &row : std::as_const(m_participants)) {
        const QString identity =
            row.toMap().value(QStringLiteral("identity")).toString();
        if (!identity.isEmpty() && identity != m_ownIdentity)
            ++peers;
    }
    return peers;
}

bool SfuCallController::keyLaneReady() const
{
    if (!active() || !m_client || !m_rtc || !m_roomEncrypted)
        return false;
#ifdef HAVE_LIGHTNING_WEBRTC
    if (m_engine.isNull())
        return false;
#endif
    return true;
}

void SfuCallController::startKeyLane()
{
    if (!keyLaneReady())
        return;
    if (m_newestKey.serial != 0) {
        distributeKeyIfNeeded();
        return;
    }
    rotateMediaKey(mediaKeyTargets(), "first key");
}

void SfuCallController::distributeKeyIfNeeded()
{
    if (!keyLaneReady())
        return;
    if (m_newestKey.serial == 0)
        return;
    const QList<KeyTarget> targets = mediaKeyTargets();
    QSet<QString> present;
    for (const KeyTarget &t : targets)
        present.insert(keyTargetDevice(t));

    if (targets.isEmpty()) {
        const int sfuPeers = sfuPeerCount();
        const bool keyWithheld = m_deliveredKeyIndex >= 0
            && m_newestKey.index != m_deliveredKeyIndex;
        const int logged = sfuPeers * 2 + (keyWithheld ? 1 : 0);
        if (logged != m_unaddressableLogged) {
            m_unaddressableLogged = logged;
            qCInfo(lcSfuCall) << "media key: nobody addressable"
                              << "sfuPeers=" << sfuPeers
                              << "keyWithheld=" << keyWithheld;
        }
        if (sfuPeers > 0 || keyWithheld)
            requestServerMembershipRead();
    } else {
        m_unaddressableLogged = -1;
    }

    int left = 0;
    for (auto it = m_keyRecipients.cbegin(); it != m_keyRecipients.cend();
         ++it) {
        if (!present.contains(it.key()))
            ++left;
    }
    int joined = 0;
    QList<KeyTarget> needKey;
    for (const KeyTarget &t : targets) {
        const QString device = keyTargetDevice(t);
        const auto r = m_keyRecipients.constFind(device);
        const bool isNew =
            r == m_keyRecipients.cend() || r.value() != keyTargetSession(t);
        if (isNew) {
            ++joined;
            if (r != m_keyRecipients.cend())
                m_keyResendBackoff.remove(device);
            needKey.append(t);
            continue;
        }
        const auto holder = m_keyHolders.constFind(device);
        if (holder != m_keyHolders.cend()
            && holder.value() == keyTargetSession(t))
            continue;
        const auto backoff = m_keyResendBackoff.constFind(device);
        if (backoff != m_keyResendBackoff.cend()
            && m_keyClock.elapsed() < backoff->notBeforeMs) {
            ++m_keyResendsHeldBack;
            continue;
        }
        needKey.append(t);
    }

    const bool switchPending = keySwitchPending();
    if (left > 0 && !switchPending) {
        rotateMediaKey(targets, "a holder left");
        return;
    }
    if (left > 0) {
        qCInfo(lcSfuCall) << "media key: a holder left during a pending"
                          << "switch; rotating after it left=" << left;
    }
    const qint64 keyAgeMs = m_keyClock.elapsed() - m_newestKey.mintedMs;
    if (joined > 0 && !switchPending && keyAgeMs >= m_joinKeyGraceMs) {
        rotateMediaKey(targets, "a joiner; the key is older than the grace");
        return;
    }
    if (!needKey.isEmpty()) {
        qCInfo(lcSfuCall) << "media key shared index=" << m_newestKey.index
                          << "targets=" << needKey.size()
                          << "joined=" << joined << "(no rotation)";
        sendNewestKeyTo(needKey);
        return;
    }
    if (!targets.isEmpty())
        qCDebug(lcSfuCall) << "media key: no redistribution, set unchanged";
}

void SfuCallController::rotateMediaKey(const QList<KeyTarget> &targets,
                                       const char *reason)
{
    const bool first = (m_adoptedKeySerial == 0);
    const bool switchNow = first || !someonePresentHoldsAdoptedKey(targets);

    // From the system CSPRNG; never the generic PRNG for keys. A multiple of
    // 4, as generate() fills whole quint32s.
    const auto keyProtocol = stablePublicationLatched(m_publicationProtocol)
        ? CallFrameCryptor::MediaKeyProtocol::Stable
        : kMediaKeyProtocol;
    const int keyBytes = CallFrameCryptor::sendKeyBytes(keyProtocol);
    QByteArray key(keyBytes, Qt::Uninitialized);
    QRandomGenerator::system()->generate(
        reinterpret_cast<quint32 *>(key.data()),
        reinterpret_cast<quint32 *>(key.data() + key.size()));
    m_keyCursor = CallFrameCryptor::nextSendKeyIndex(keyProtocol,
                                                     m_keyCursor);
    if (m_adoptedKeySerial != 0 && m_keyCursor == m_adoptedKeyIndex)
        m_keyCursor = CallFrameCryptor::nextSendKeyIndex(keyProtocol,
                                                         m_keyCursor);

    m_useKeyTimer.stop();
    m_keySwitchFallbackTimer.stop();
    m_newestKey.raw.fill('\0');
    m_newestKey.index = m_keyCursor;
    m_newestKey.raw = std::move(key);
    m_newestKey.mintedMs = m_keyClock.elapsed();
    m_newestKey.serial = ++m_keySerialCounter;
    m_keyRecipients.clear();
    m_keyHolders.clear();
    m_answeredKeyRecipients.clear();
    m_keySwitchConfirming = false;
    m_keySwitchConfirmed = false;

    const int sfuPeers = sfuPeerCount();
    qCInfo(lcSfuCall) << "media key distributed index=" << m_newestKey.index
                      << "targets=" << targets.size()
                      << "sfuPeers=" << sfuPeers
                      << "unresolved=" << (sfuPeers - targets.size())
                      << "reason=" << reason;
    {
        QStringList named;
        named.reserve(targets.size());
        for (const KeyTarget &t : targets)
            named << (t.userId + QLatin1Char('/') + t.deviceId);
        qCInfo(lcSfuCall) << "media key targeted devices="
                          << (named.isEmpty() ? QStringLiteral("<none>")
                                              : named.join(QLatin1String(", ")));
    }

    sendNewestKeyTo(targets);
    if (switchNow) {
        installNewestKey();
        return;
    }
    const int fallbackMs = m_keySwitchFallbackTimer.isActive()
        ? m_keySwitchFallbackTimer.interval()
        : -1;
    qCInfo(lcSfuCall) << "media key switch pending index=" << m_newestKey.index
                      << "afterAnswerMs=" << m_useKeyTimer.interval()
                      << "fallbackMs=" << fallbackMs
                      << "stillUsing=" << m_adoptedKeyIndex;
}

bool SfuCallController::sendNewestKeyTo(const QList<KeyTarget> &targets)
{
    if (targets.isEmpty() || m_newestKey.serial == 0 || !m_client)
        return false;
    const quint64 op = m_client->rtcSendMediaKey(
        m_roomId, QString::fromLatin1(m_newestKey.raw.toBase64()),
        m_newestKey.index, mediaKeyTargetsJson(targets));
    if (op == 0) {
        qCWarning(lcSfuCall) << "media key send was not dispatched index="
                             << m_newestKey.index;
        return false;
    }
    const bool inUse = m_newestKey.serial == m_adoptedKeySerial;
    KeySend send;
    send.serial = m_newestKey.serial;
    for (const KeyTarget &t : targets) {
        const QString device = keyTargetDevice(t);
        const QString instance = keyTargetSession(t);
        send.devices.append(device);
        send.instances.insert(device, instance);
        m_keyRecipients.insert(device, instance);
        m_keyHolders.insert(device, instance);
        if (inUse)
            m_adoptedKeyRecipients.insert(device, instance);
    }
    m_keySendOps.insert(op, send);
    if (!inUse && !keySwitchPending())
        m_keySwitchFallbackTimer.start();
    return true;
}

void SfuCallController::onMediaKeySent(quint64 op, bool ok,
                                       const QString &category, int delivered,
                                       int keyIndex,
                                       const QVariantList &undelivered)
{
    const auto it = m_keySendOps.constFind(op);
    const bool thisCall = it != m_keySendOps.cend();
    const KeySend send = thisCall ? it.value() : KeySend{};
    if (thisCall)
        m_keySendOps.remove(op);
    QSet<QString> missed;
    for (const QVariant &row : undelivered) {
        const QVariantMap pair = row.toMap();
        KeyTarget t;
        t.userId = pair.value(QStringLiteral("user_id")).toString();
        t.deviceId = pair.value(QStringLiteral("device_id")).toString();
        if (!t.userId.isEmpty() && !t.deviceId.isEmpty())
            missed.insert(keyTargetDevice(t));
    }
    // The recipient map holds the last dispatched send; a refused replacement
    // leaves it on the old instance, so compare against the live one.
    QHash<QString, QString> liveInstances;
    if (thisCall) {
        for (const KeyTarget &t : mediaKeyTargets())
            liveInstances.insert(keyTargetDevice(t), keyTargetSession(t));
    }
    const auto currentInstance = [&liveInstances, &send](const QString &device) {
        const auto sent = send.instances.constFind(device);
        return sent != send.instances.cend()
            && liveInstances.value(device) == sent.value();
    };
    if (ok) {
        qCInfo(lcSfuCall) << "media key sent index=" << keyIndex
                          << "delivered=" << delivered
                          << "undelivered=" << missed.size()
                          << "thisCall=" << thisCall;
        if (!thisCall)
            return;
        for (const QString &device : send.devices) {
            if (!currentInstance(device))
                continue;
            if (missed.contains(device))
                noteKeyDeliveryFailed(device);
            else
                m_keyResendBackoff.remove(device);
        }
        if (send.serial == m_newestKey.serial) {
            for (const QString &device : std::as_const(missed)) {
                if (send.devices.contains(device) && currentInstance(device))
                    m_keyHolders.remove(device);
            }
        }
        if (delivered <= 0)
            return;
        // No per-device record: the delivered count is the only evidence.
        bool currentDelivery = send.devices.isEmpty();
        for (const QString &device : send.devices) {
            if (missed.contains(device) || !currentInstance(device))
                continue;
            currentDelivery = true;
            if (send.serial == m_newestKey.serial)
                m_answeredKeyRecipients.insert(
                    device, send.instances.value(device));
        }
        if (!currentDelivery)
            return;
        m_deliveredKeyIndex = keyIndex;
        startUseKeyDelay(send.serial);
        return;
    }
    qCWarning(lcSfuCall) << "media key NOT sent index=" << keyIndex
                         << "category=" << category
                         << "delivered=" << delivered
                         << "thisCall=" << thisCall;
    if (thisCall) {
        for (const QString &device : std::as_const(missed)) {
            if (send.devices.contains(device) && currentInstance(device))
                noteKeyDeliveryFailed(device);
        }
    }
    if (thisCall && send.serial == m_newestKey.serial) {
        for (const QString &device : send.devices) {
            if (currentInstance(device))
                m_keyHolders.remove(device);
        }
    }
}

bool SfuCallController::allPresentTargetsAnswered() const
{
    for (const KeyTarget &t : mediaKeyTargets()) {
        const auto answered =
            m_answeredKeyRecipients.constFind(keyTargetDevice(t));
        if (answered == m_answeredKeyRecipients.cend()
            || answered.value() != keyTargetSession(t))
            return false;
    }
    return true;
}

void SfuCallController::startUseKeyDelay(quint64 serial)
{
    if (serial == 0 || serial != m_newestKey.serial
        || m_newestKey.serial == m_adoptedKeySerial) {
        return;
    }
    if (m_useKeyTimer.isActive()) {
        m_keySwitchConfirmed = false;
        return;
    }
    if (!allPresentTargetsAnswered())
        return;
    m_keySwitchConfirmed = m_keySwitchConfirming;
    m_useKeyTimer.start();
    qCInfo(lcSfuCall) << "media key send answered; switching in"
                      << m_useKeyTimer.interval()
                      << "ms index=" << m_newestKey.index;
}

void SfuCallController::onUseKeyDelayExpired()
{
    if (!keyLaneReady() || m_newestKey.serial == 0
        || m_newestKey.serial == m_adoptedKeySerial) {
        return;
    }
    if (m_keySwitchConfirmed && allPresentTargetsAnswered()) {
        adoptNewestKey();
        return;
    }
    m_keySwitchConfirmed = false;
    // An answer is acceptance, not delivery: resend before switching.
    const QList<KeyTarget> targets = mediaKeyTargets();
    if (targets.isEmpty()) {
        adoptNewestKey();
        return;
    }
    m_keySwitchConfirming = true;
    m_answeredKeyRecipients.clear();
    if (!sendNewestKeyTo(targets))
        m_keySwitchConfirming = false;
}

bool SfuCallController::keySwitchPending() const
{
    return m_useKeyTimer.isActive() || m_keySwitchFallbackTimer.isActive()
        || m_keySwitchConfirming;
}

void SfuCallController::adoptNewestKey()
{
    if (!keyLaneReady() || m_newestKey.serial == 0
        || m_newestKey.serial == m_adoptedKeySerial) {
        return;
    }
    const QList<KeyTarget> targets = mediaKeyTargets();
    bool liveHolder = false;
    for (const KeyTarget &t : targets) {
        const auto holder = m_keyHolders.constFind(keyTargetDevice(t));
        if (holder != m_keyHolders.cend()
            && holder.value() == keyTargetSession(t)) {
            liveHolder = true;
            break;
        }
    }
    // Never adopt a key no live target holds while a peer still holds the
    // adopted one: later frames would be unreadable while looking healthy.
    if (!liveHolder && someonePresentHoldsAdoptedKey(targets)) {
        qCWarning(lcSfuCall)
            << "media key NOT adopted index=" << m_newestKey.index
            << "— it reached nobody; still encrypting under index="
            << m_adoptedKeyIndex
            << "which a peer holds. It is sent again when someone is"
            << "addressable.";
        m_useKeyTimer.stop();
        m_keySwitchFallbackTimer.stop();
        m_answeredKeyRecipients.clear();
        m_keySwitchConfirming = false;
        m_keySwitchConfirmed = false;
        return;
    }
    installNewestKey();
    qCInfo(lcSfuCall) << "media key switched to index=" << m_newestKey.index;
    distributeKeyIfNeeded();
}

void SfuCallController::installNewestKey()
{
    m_useKeyTimer.stop();
    m_keySwitchFallbackTimer.stop();
    m_adoptedKeySerial = m_newestKey.serial;
    m_adoptedKeyIndex = m_newestKey.index;
    m_adoptedKeyRecipients.clear();
    for (auto it = m_keyRecipients.cbegin(); it != m_keyRecipients.cend(); ++it)
        m_adoptedKeyRecipients.insert(it.key(), it.value());
    m_answeredKeyRecipients.clear();
    m_keySwitchConfirming = false;
    m_keySwitchConfirmed = false;
#ifdef HAVE_LIGHTNING_WEBRTC
    if (m_engine.isNull())
        return;
    m_engine->setOutboundKey(m_newestKey.index, m_newestKey.raw, true);
    const bool encrypted = m_engine->encryptionActive();
    if (encrypted != m_mediaEncrypted) {
        m_mediaEncrypted = encrypted;
        Q_EMIT mediaStateChanged();
    }
#endif
}

bool SfuCallController::someonePresentHoldsAdoptedKey(
    const QList<KeyTarget> &targets) const
{
    if (m_adoptedKeyRecipients.isEmpty())
        return false;
    for (const KeyTarget &t : targets) {
        const auto adopted =
            m_adoptedKeyRecipients.constFind(keyTargetDevice(t));
        if (adopted != m_adoptedKeyRecipients.cend()
            && adopted.value() == keyTargetSession(t))
            return true;
    }
    return sfuPeerCount() > targets.size();
}

void SfuCallController::refreshMembership()
{
    if (!active() || !m_client || m_roomId.isEmpty())
        return;
    if (!m_delayId.isEmpty()
        && !stablePublicationLatched(m_publicationProtocol)) {
        m_delayedRestartOp = m_client->rtcRestartDelayedLeave(m_delayId);
        return;
    }
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const qint64 elapsed = now - m_lastPublishMs;
    if (m_lastPublishMs != 0 && elapsed >= 0
        && elapsed < kMembershipRepublishIntervalMs) {
        return;
    }
    republishMembership();
}

void SfuCallController::republishMembership()
{
    if (!active() || !m_client || m_roomId.isEmpty() || m_keyRepair.opId != 0)
        return;
    m_lastPublishMs = QDateTime::currentMSecsSinceEpoch();
    m_refreshOp = m_client->rtcPublishMembership(
        m_roomId, m_focusUrl,
        m_withVideo ? QStringLiteral("video") : QStringLiteral("audio"),
        m_rtc && !m_rtc->ownFocusUrlFor().isEmpty()
            && RtcController::sameFocusUrl(m_focusUrl, m_rtc->ownFocusUrlFor())
            && (!m_rtc->usesLegacyFocusFor(m_roomId) || m_publishFallbackTried),
        false,
        m_publicationProtocol.isEmpty() ? QStringLiteral("legacy3401")
                                        : m_publicationProtocol);
    if (m_refreshOp == 0) {
        qCWarning(lcSfuCall)
            << "membership refresh could not be dispatched — this device may "
               "expire out of the call while still connected";
    } else {
        Q_EMIT callKeyRepairChanged();
    }
}

qint64 SfuCallController::keyRepairNowMs() const
{
    return (m_keyRepairClock.isValid() ? m_keyRepairClock.elapsed() : 0)
        + m_keyRepairClockOffsetForTest;
}

bool SfuCallController::keyRepairWouldMoveFocus() const
{
    return m_rtc && !m_rtc->legacyFocusAllowsFreshMembership(m_roomId);
}

QString SfuCallController::callKeyRepairBlockReason(
    const QString &identity) const
{
    if (!active() || !m_client || m_roomId.isEmpty() || identity.isEmpty())
        return QStringLiteral("unavailable");
    if (mediaBlockReasonFor(identity) != QLatin1String("missing_key"))
        return QStringLiteral("unavailable");
    if (m_keyRepair.opId != 0 || m_publishOp != 0 || m_refreshOp != 0)
        return QStringLiteral("pending");
    if (m_keyRepairAttempts >= kKeyRepairMaxAttempts)
        return QStringLiteral("limit");
    if (m_keyRepairLastAttemptMs >= 0
        && keyRepairNowMs() - m_keyRepairLastAttemptMs < kKeyRepairCooldownMs)
        return QStringLiteral("cooldown");
    if (keyRepairWouldMoveFocus())
        return QStringLiteral("focus");
    return {};
}

bool SfuCallController::callKeyRepairCanRequest(const QString &identity) const
{
    return callKeyRepairBlockReason(identity).isEmpty();
}

QString SfuCallController::callKeyRepairState(const QString &identity) const
{
    if (identity.isEmpty() || m_keyRepair.identity != identity)
        return {};
    switch (m_keyRepair.state) {
    case KeyRepairStatus::Requested:
        return QStringLiteral("requested");
    case KeyRepairStatus::Recovered:
        return QStringLiteral("recovered");
    case KeyRepairStatus::Failed:
        return QStringLiteral("failed");
    case KeyRepairStatus::Indeterminate:
        return QStringLiteral("indeterminate");
    case KeyRepairStatus::None:
        return {};
    }
    return {};
}

bool SfuCallController::requestCallKeyRepair(const QString &identity)
{
    if (!callKeyRepairCanRequest(identity)) {
        if (callKeyRepairBlockReason(identity) == QLatin1String("focus")) {
            m_keyRepair = {identity, m_callGeneration, 0, KeyRepairStatus::Failed};
            Q_EMIT callKeyRepairChanged();
        }
        return false;
    }
    const quint64 op = m_client->rtcPublishMembership(
        m_roomId, m_focusUrl,
        m_withVideo ? QStringLiteral("video") : QStringLiteral("audio"),
        m_rtc && !m_rtc->ownFocusUrlFor().isEmpty()
            && RtcController::sameFocusUrl(m_focusUrl, m_rtc->ownFocusUrlFor())
            && (!m_rtc->usesLegacyFocusFor(m_roomId) || m_publishFallbackTried),
        true,
        m_publicationProtocol.isEmpty() ? QStringLiteral("legacy3401")
                                        : m_publicationProtocol);
    if (op == 0) {
        m_keyRepair = {identity, m_callGeneration, 0, KeyRepairStatus::Failed};
        qCWarning(lcSfuCall) << "call key repair could not be dispatched";
        Q_EMIT callKeyRepairChanged();
        return false;
    }
    m_keyRepair = {identity, m_callGeneration, op, KeyRepairStatus::Requested};
    m_keyRepairStaleOp = 0;
    m_keyRepairTimeoutTimer.start();
    qCInfo(lcSfuCall) << "call key repair dispatched a fresh membership op=" << op;
    Q_EMIT callKeyRepairChanged();
    return true;
}

void SfuCallController::consumeKeyRepairAttempt()
{
    ++m_keyRepairAttempts;
    m_keyRepairLastAttemptMs = keyRepairNowMs();
    if (m_keyRepairClockOffsetForTest == 0) {
        m_keyRepairCooldownTimer.setInterval(kKeyRepairCooldownMs);
        m_keyRepairCooldownTimer.start();
    }
}

void SfuCallController::onMembershipPublishOutcome(quint64 opId,
                                                   quint64, bool,
                                                   bool indeterminate,
                                                   const QString &)
{
    if (opId != 0 && opId == m_keyRepair.opId
        && m_keyRepair.generation == m_callGeneration && active()) {
        m_keyRepair.indeterminate = indeterminate;
    }
}

void SfuCallController::onKeyRepairTimeout()
{
    if (m_keyRepair.opId == 0
        || m_keyRepair.generation != m_callGeneration || !active())
        return;
    m_keyRepairStaleOp = m_keyRepair.opId;
    m_keyRepair.opId = 0;
    consumeKeyRepairAttempt();
    if (m_keyRepair.state == KeyRepairStatus::Requested)
        m_keyRepair.state = KeyRepairStatus::Indeterminate;
    qCWarning(lcSfuCall)
        << "call key repair publish timed out; outcome is indeterminate and "
           "will not be retried automatically";
    Q_EMIT callKeyRepairChanged();
}

void SfuCallController::noteKeyRepairMediaResumed(const QString &identity)
{
    if (identity.isEmpty() || m_keyRepair.identity != identity
        || m_keyRepair.generation != m_callGeneration
        || (m_keyRepair.state != KeyRepairStatus::Requested
            && m_keyRepair.state != KeyRepairStatus::Indeterminate)
        || !mediaBlockReasonFor(identity).isEmpty())
        return;
    m_keyRepair.state = KeyRepairStatus::Recovered;
    Q_EMIT callKeyRepairChanged();
}

void SfuCallController::dropKeyRepairForIdentity(const QString &identity)
{
    if (identity.isEmpty() || m_keyRepair.identity != identity)
        return;
    m_keyRepair.identity.clear();
    m_keyRepair.state = KeyRepairStatus::None;
    Q_EMIT callKeyRepairChanged();
}

void SfuCallController::resetKeyRepair()
{
    const bool had = m_keyRepair.state != KeyRepairStatus::None
        || m_keyRepair.opId != 0 || !m_keyRepair.identity.isEmpty();
    m_keyRepairTimeoutTimer.stop();
    m_keyRepairCooldownTimer.stop();
    m_keyRepair = {};
    m_keyRepairStaleOp = 0;
    m_keyRepairAttempts = 0;
    m_keyRepairLastAttemptMs = -1;
    m_keyRepairClockOffsetForTest = 0;
    if (had)
        Q_EMIT callKeyRepairChanged();
}

void SfuCallController::abandonOutstandingMembershipWrites()
{
    // Op ids come from the client's own counter, and the app's one client
    // serves every account in turn: a retry still armed after a sign-out or
    // an account switch would dispatch the old account's retraction under
    // the new account's session, and a stale op id could match an unrelated
    // op of the new one. Warn only if a retry was already armed (an attempt
    // had failed); a retraction just dispatched will probably land.
    if (m_retractAttempts > 1 || m_retractRetryTimer.isActive()) {
        qCWarning(lcSfuCall)
            << "a FAILED call retraction is being abandoned because the "
               "account changed; that membership is now the server's to "
               "expire";
    }
    const bool wasPending = membershipWritesPending();
    clearOwedRetraction();
    m_supersededRetractOp = 0;
    m_supersededRetractRoomId.clear();
    m_abandonedPublishOp = 0;
    m_abandonedPublishRoomId.clear();
    if (wasPending)
        Q_EMIT membershipWritesSettled();
}

bool SfuCallController::membershipWritesPending() const
{
    return m_retractOp != 0 || !m_retractRoomId.isEmpty()
        || m_abandonedPublishOp != 0;
}

void SfuCallController::onMembershipRetracted(quint64 opId, bool ok,
                                              const QString &category)
{
    const MembershipSettleGuard settle(this);
    if (opId == 0)
        return;
    if (m_delayedRestartOp != 0 && opId == m_delayedRestartOp) {
        m_delayedRestartOp = 0;
        if (ok)
            return;
        qCWarning(lcSfuCall)
            << "delayed leave restart FAILED category=" << category;
        m_delayId.clear();
        republishMembership();
        return;
    }
    if (m_supersededRetractOp != 0 && opId == m_supersededRetractOp) {
        const QString room = m_supersededRetractRoomId;
        m_supersededRetractOp = 0;
        m_supersededRetractRoomId.clear();
        if (!ok || !active() || room != m_roomId)
            return;
        if (!m_delayId.isEmpty() || m_publishOp != 0 || m_refreshOp != 0) {
            qCWarning(lcSfuCall)
                << "a retraction from before the rejoin landed in this "
                   "room's call; not re-publishing now (delayed="
                << !m_delayId.isEmpty() << "publish_in_flight="
                << (m_publishOp != 0 || m_refreshOp != 0) << ")";
            return;
        }
        qCWarning(lcSfuCall)
            << "a retraction from before the rejoin landed in this room's "
               "call; re-publishing our membership";
        republishMembership();
        return;
    }
    if (m_retractOp == 0 || opId != m_retractOp)
        return;
    m_retractOp = 0;
    m_retractAnswerTimer.stop();
    if (ok) {
        qCInfo(lcSfuCall) << "membership retracted attempts="
                          << m_retractAttempts;
        clearOwedRetraction();
        return;
    }
    qCWarning(lcSfuCall) << "membership retraction FAILED category="
                         << category << "attempt=" << m_retractAttempts;
    const bool transient = category == QLatin1String("network")
        || category == QLatin1String("rate_limited");
    if (!transient || m_retractRoomId.isEmpty()) {
        qCWarning(lcSfuCall)
            << "giving up on the retraction. This device stays in the room's "
               "call membership until the server's delayed retraction fires, "
               "or until the membership expires. Nothing further is sent.";
        clearOwedRetraction();
        return;
    }
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const qint64 left = m_retractDeadlineMs - now;
    if (left <= 0) {
        qCWarning(lcSfuCall)
            << "giving up on the retraction: the membership has expired for "
               "every reader by now. Nothing further is sent.";
        clearOwedRetraction();
        return;
    }
    qint64 delay = kRetractRetryDelayMs;
    if (m_retractRetryPromptly) {
        m_retractRetryPromptly = false;
    } else {
        const int doublings = qBound(0, m_retractAttempts - 1, 10);
        delay = qMin<qint64>(qint64(kRetractRetryDelayMs) << doublings,
                             kRetractRetryMaxDelayMs);
    }
    delay = qMin(delay, left);
    qCInfo(lcSfuCall) << "call retraction still owed; next attempt in ms="
                      << delay << "or as soon as the homeserver answers";
    m_retractRetryTimer.start(static_cast<int>(delay));
}

void SfuCallController::onHomeserverReachable()
{
    const MembershipSettleGuard settle(this);
    if (m_retractRoomId.isEmpty())
        return;
    if (m_retractOp != 0) {
        m_retractRetryPromptly = true;
        return;
    }
    if (!owedRetractionStillDue())
        return;
    qCInfo(lcSfuCall)
        << "the homeserver is reachable again; sending the owed call "
           "retraction now";
    m_retractRetryTimer.stop();
    dispatchRetraction();
}

void SfuCallController::retryRetraction()
{
    const MembershipSettleGuard settle(this);
    if (m_retractRoomId.isEmpty() || m_retractOp != 0)
        return;
    if (!owedRetractionStillDue())
        return;
    dispatchRetraction();
}

bool SfuCallController::owedRetractionStillDue()
{
    const QString current = m_client ? m_client->currentUserId() : QString();
    const QString device = m_client ? m_client->currentDeviceId() : QString();
    if (current != m_retractUserId || device != m_retractDeviceId) {
        qCWarning(lcSfuCall)
            << "an owed call retraction belongs to an account that is no "
               "longer the client's; dropped, the membership is the server's "
               "to expire";
        clearOwedRetraction();
        return false;
    }
    if (QDateTime::currentMSecsSinceEpoch()
        > m_retractDeadlineMs + kRetractRetryDelayMs) {
        qCInfo(lcSfuCall)
            << "an owed call retraction is past the membership's expiry; "
               "nothing further is sent";
        clearOwedRetraction();
        return false;
    }
    return true;
}

void SfuCallController::startRetraction(const QString &roomId,
                                        const QString &delayId,
                                        qint64 acceptedAtMs, bool longExpiry)
{
    if (!m_client || roomId.isEmpty())
        return;
    if (!m_retractRoomId.isEmpty() && m_retractRoomId != roomId) {
        qCWarning(lcSfuCall)
            << "an owed call retraction for another room is superseded by "
               "this leave; that membership is now the server's to expire";
    }
    clearOwedRetraction();
    m_retractRoomId = roomId;
    m_retractDelayId = delayId;
    m_retractUserId = m_client->currentUserId();
    m_retractDeviceId = m_client->currentDeviceId();
    m_retractDeadlineMs = acceptedAtMs
        + (longExpiry ? m_retractOwedLongForMs : m_retractOwedForMs);
    dispatchRetraction();
}

void SfuCallController::dispatchRetraction()
{
    if (!m_client || m_retractRoomId.isEmpty())
        return;
    m_retractRetryTimer.stop();
    ++m_retractAttempts;
    m_retractOp =
        m_client->rtcRetractMembership(m_retractRoomId, m_retractDelayId);
    if (m_retractOp != 0) {
        m_retractAnswerTimer.start(m_retractAnswerTimeoutMs);
        return;
    }
    qCWarning(lcSfuCall)
        << "retraction could not be dispatched — this device will remain in "
           "the room's call membership until it expires";
    clearOwedRetraction();
}

void SfuCallController::supersedeOwedRetractionFor(const QString &roomId)
{
    if (roomId.isEmpty() || m_retractRoomId != roomId)
        return;
    if (m_retractOp != 0) {
        m_supersededRetractOp = m_retractOp;
        m_supersededRetractRoomId = roomId;
    }
    clearOwedRetraction();
}

void SfuCallController::clearOwedRetraction()
{
    m_retractRetryTimer.stop();
    m_retractAnswerTimer.stop();
    m_retractOp = 0;
    m_retractRoomId.clear();
    m_retractDelayId.clear();
    m_retractUserId.clear();
    m_retractDeviceId.clear();
    m_retractDeadlineMs = 0;
    m_retractAttempts = 0;
    m_retractRetryPromptly = false;
}

void SfuCallController::leave()
{
    // A pending target sends its cancel before the membership is retracted;
    // a paused source sends nothing (its teardown is the departure).
    if (m_handoffTarget && !m_handoffDraining) {
        using TargetState = lightning::calls::CallHandoffTarget::State;
        const TargetState state = m_handoffTarget->state();
        if (state == TargetState::JoiningMuted
            || state == TargetState::WaitingForReady
            || state == TargetState::Activating) {
            m_handoffTarget->userCancel();
            for (const auto &command : m_handoffTarget->takeCommands()) {
                if (command.type
                    == lightning::calls::HandoffCommandType::SendCancel)
                    sendHandoffCommand(command, true);
            }
        }
    }
    teardown(State::Ended);
}

void SfuCallController::teardown(State finalState, const QString &error)
{
    qCInfo(lcSfuCall) << "teardown state=" << static_cast<int>(finalState)
                      << "error=" << (error.isEmpty()
                                      ? QStringLiteral("<none>") : error);
    clearHandoffFence();
    resetHandoffStateMachines();
    ++m_generation;
    m_handsReadOp = 0;
    ++m_deviceFallbackToken;
    m_waitingPortalReleaseCid.clear();
    m_releasedPortalCid.clear();
    stopReconnect();
    m_shareSourceReusable = false;
    m_transportEverConnected = false;
    m_transportStates.clear();
    m_reconnectEpisodeStarts.clear();
    m_refreshTimer.stop();
    // Remember a publish still in flight: the server may apply it after our
    // retraction, recreating a membership for a device that left.
    // onMembershipPublished() retracts it when the answer lands. The join's
    // publish and a heartbeat re-publish write the same state key, so one
    // slot holding the newest op is enough.
    const quint64 latestPublish = qMax(qMax(m_publishOp, m_refreshOp),
                                      qMax(m_keyRepair.opId, m_keyRepairStaleOp));
    if (latestPublish != 0) {
        m_abandonedPublishOp = latestPublish;
        m_abandonedPublishRoomId = m_roomId;
    }
    m_publishOp = 0;
    m_refreshOp = 0;
    resetKeyRepair();
    m_delayedRestartOp = 0;
    m_publicationProtocol.clear();
    m_lastPublishMs = 0;
    m_announceOp = 0;
    m_announceEventId.clear();
    m_announcePeer.clear();
    m_pendingDeclineTarget.clear();
    resetKeyLane();
    if (m_playbackLostAnnounced)
        withdrawNotice(playbackLostNotice());
    m_playbackLostAnnounced = false;
    withdrawNotice(userFacingError(QStringLiteral("audio_source_failed")));
    if (!m_cameraNoticeCategory.isEmpty())
        withdrawNotice(userFacingError(m_cameraNoticeCategory));
    m_cameraNoticeCategory.clear();
    m_cameraNoticeCid.clear();

#ifdef HAVE_LIGHTNING_WEBRTC
    clearSubscriberEngines();
    if (!m_engine.isNull())
        m_engine->stop();
#endif
    endCameraSwitchForCall();
    ++m_callGeneration;
    m_sfuGeneration = 0;
    m_connectionFocusUrls.clear();
    m_inboundRingKeys.clear();
    m_inboundKeyInstalls = 0;
    clearIdentityReconciliationState();
    if (m_portal)
        m_portal->cancel();
    m_cameraAwaitingPortal = false;
    if (m_cameraPortal)
        m_cameraPortal->cancel();
    if (m_client) {
        m_client->sfuDisconnect();
        if (!m_roomId.isEmpty() && m_membershipPublished) {
            startRetraction(m_roomId, m_delayId,
                            m_membershipAcceptedMs > 0
                                ? m_membershipAcceptedMs
                                : QDateTime::currentMSecsSinceEpoch(),
                            m_membershipLongExpiryUnguarded);
        }
    }

    m_roomId.clear();
    m_focusUrl.clear();
    m_membershipEventId.clear();
    m_membershipPublished = false;
    m_membershipAcceptedMs = 0;
    m_membershipLongExpiryUnguarded = false;
    m_delayId.clear();
    m_delayedCategory.clear();
    m_ownIdentity.clear();
    m_participants.clear();
    m_publisherParticipants.clear();
    m_remoteTrackMuted.clear();
    m_unsupportedCodecLogged.clear();
    m_pendingTrustRefusals.clear();
    m_pendingTrustRefusalSequence = 0;
    if (!m_blockedMediaTracks.isEmpty() || !m_trustRefusedPeers.isEmpty()) {
        m_blockedMediaTracks.clear();
        m_trustRefusedPeers.clear();
        Q_EMIT remoteMediaBlockedChanged();
    }
    m_retiredProbeLimits.clear();
    m_streamOwners.clear();
    if (m_microphoneSilent) {
        m_microphoneSilent = false;
        Q_EMIT microphoneSilentChanged();
    }
    resetMicrophoneLevel();
    setNoiseSuppressionFailedMode(QString());
    // Key material never outlives the call.
    m_parkedKeys.clear();
    m_speaking.clear();
    m_speakingLevel.clear();
    m_connectionQuality.clear();
    if (m_participantModel)
        m_participantModel->clear();
    if (m_shareModel)
        m_shareModel->clear();
    if (m_stageState)
        m_stageState->clear();
    m_publishedTrackIds.clear();
    m_publishedTrackSids.clear();
    m_shareVolumes.clear();
    m_engineParticipantVolume.clear();
    m_engineShareVolume.clear();
    m_audioCid.clear();
    m_cameraCid.clear();
    m_screenCid.clear();
    m_shareAudioCid.clear();
    m_cameraOn = false;
    m_cameraFellBack = false;
    m_cameraFellBackToPortal = false;
    m_screenSharing = false;
    m_screenShareSourceLabel.clear();
    clearScreenSharePaused();
    shareAudioShareEnded();
    Q_EMIT shareAudioStatusChanged();
    m_handRaised = false;
    m_handReactionId.clear();
    m_handOp = 0;
    m_handReactions.clear();
    m_pendingAnnotations.clear();
    m_reactionOp = 0;
    m_lastReactionSentMs = 0;
    m_mediaEncrypted = false;
#ifdef HAVE_LIGHTNING_WEBRTC
    if (m_videoRouter)
        m_videoRouter->clear();
#endif
    setState(finalState, error);
    Q_EMIT mediaStateChanged();
    Q_EMIT participantsChanged();
}

void SfuCallController::noteMicrophoneLevelAt(double peakDb, qint64 nowMs)
{
    if (m_micMuted || !active())
        return;
    double shown = 0.0;
    if (!m_microphoneMeter.offer(peakDb, nowMs, &shown))
        return;
    const double fraction = lightning::calls::meterFraction(shown);
    if (qFuzzyCompare(1.0 + fraction, 1.0 + m_microphoneLevel))
        return;
    m_microphoneLevel = fraction;
    Q_EMIT microphoneLevelChanged();
}

void SfuCallController::resetMicrophoneLevel()
{
    m_microphoneMeter.reset();
    if (m_microphoneLevel == 0.0)
        return;
    m_microphoneLevel = 0.0;
    Q_EMIT microphoneLevelChanged();
}

void SfuCallController::setNoiseSuppressionFailedMode(const QString &mode,
                                                     bool fallbackToWebrtc)
{
    const bool fallback = !mode.isEmpty() && fallbackToWebrtc;
    if (m_noiseSuppressionFailedMode == mode
        && m_noiseSuppressionFallbackToWebrtc == fallback)
        return;
    m_noiseSuppressionFailedMode = mode;
    m_noiseSuppressionFallbackToWebrtc = fallback;
    Q_EMIT noiseSuppressionFailedModeChanged();
}

void SfuCallController::retryNoiseSuppression()
{
#ifdef HAVE_LIGHTNING_WEBRTC
    if (!m_engine.isNull() && !m_noiseSuppressionFailedMode.isEmpty())
        m_engine->retryNoiseSuppression();
#endif
}

QVariantList SfuCallController::noiseSuppressionChoices() const
{
    QVariantList out;
    for (const calls::noise::Mode mode :
         {calls::noise::Mode::Off, calls::noise::Mode::WebRtc,
          calls::noise::Mode::RNNoise, calls::noise::Mode::DeepFilterNet}) {
        QString reason;
#ifdef HAVE_LIGHTNING_WEBRTC
        reason = QLatin1String(calls::noise::unavailableKey(
            calls::noise::availability(mode, !m_engine.isNull())));
#else
        if (mode != calls::noise::Mode::Off)
            reason = QStringLiteral("no-call-engine");
#endif
        out.append(QVariantMap{
            {QStringLiteral("key"),
             QLatin1String(calls::noise::modeKey(mode))},
            {QStringLiteral("available"), reason.isEmpty()},
            {QStringLiteral("reason"), reason},
        });
    }
    return out;
}

void SfuCallController::applyAudioState()
{
    if (m_micMuted)
        resetMicrophoneLevel();
#ifdef HAVE_LIGHTNING_WEBRTC
    if (m_engine.isNull())
        return;
    m_engine->setMicrophoneMuted(m_micMuted || handoffPauseActive());
    m_engine->setOutputMuted(m_deafened);
    for (const auto &receiver : std::as_const(m_subscriberEngines)) {
        if (!receiver.isNull())
            receiver->setOutputMuted(m_deafened);
    }
    m_engine->setMicrophoneGain(m_settings ? m_settings->microphoneGain()
                                           : 100);
    m_engine->setVoiceProcessing(m_settings ? m_settings->echoCancellation()
                                            : false,
                                 m_settings ? m_settings->autoGainControl()
                                            : true);
    m_engine->setNoiseSuppressionMode(
        m_settings ? calls::noise::modeFromKey(
                         m_settings->noiseSuppressionMode().toStdString(),
                         calls::noise::kDefaultMode)
                   : calls::noise::kDefaultMode);
#endif
    syncMicMuteToSfu();
}

void SfuCallController::setMicrophoneMuted(bool muted)
{
    if (m_handoffFence != HandoffFence::None && !muted)
        return;
    if (m_micMuted == muted)
        return;
    m_micMuted = muted;
    if (!muted && m_deafened)
        m_deafened = false;
    applyAudioState();
    Q_EMIT mediaStateChanged();
}

void SfuCallController::toggleMicrophoneMuted()
{
    setMicrophoneMuted(!m_micMuted);
}

void SfuCallController::setDeafened(bool deafened)
{
    if (m_deafened == deafened)
        return;
    if (deafened) {
        m_micMutedBeforeDeafen = m_micMuted;
        m_deafened = true;
        m_micMuted = true;
    } else {
        m_deafened = false;
        m_micMuted = m_micMutedBeforeDeafen;
    }
    if (m_handoffFence != HandoffFence::None)
        m_micMuted = true;
    applyAudioState();
    Q_EMIT mediaStateChanged();
}

void SfuCallController::toggleDeafened() { setDeafened(!m_deafened); }

void SfuCallController::startCameraCapture()
{
    if (m_handoffFence == HandoffFence::Target)
        return;
    if (!cameraEngineReady() || !m_client)
        return;

    const bool sandboxed = cameraSandboxed();
    const bool deviceNode = cameraDeviceNodeVisible();
    const bool portalWired = cameraPortalWired();
    const bool portalUsable = cameraPortalUsable();
    LinuxCameraRoute route =
        linuxCameraRoute(sandboxed, portalUsable, deviceNode, cameraChosen());
    if (route == LinuxCameraRoute::Portal && m_cameraFellBack && deviceNode) {
        qCInfo(lcSfuCall) << "camera portal gave no picture earlier in this "
                             "call; using the device node";
        route = LinuxCameraRoute::Direct;
    }
    if (route == LinuxCameraRoute::Direct && m_cameraFellBackToPortal
        && portalWired && !cameraChosen()) {
        qCInfo(lcSfuCall) << "camera device node was busy earlier in this "
                             "call; using the portal";
        route = LinuxCameraRoute::Portal;
    }
    const bool nothingToOpen = sandboxed && !deviceNode;
    if (route == LinuxCameraRoute::Portal && !portalWired && !nothingToOpen) {
        qCWarning(lcSfuCall)
            << "camera route=portal but no camera portal is wired; falling "
               "back to the direct device";
        route = LinuxCameraRoute::Direct;
    }
    qCInfo(lcSfuCall) << "camera route="
                      << (route == LinuxCameraRoute::Portal ? "portal"
                                                            : "direct")
                      << "sandboxed=" << sandboxed
                      << "device_node=" << deviceNode
                      << "portal_wired=" << portalWired
                      << "portal_usable=" << portalUsable;

    m_cameraViaPortal = route == LinuxCameraRoute::Portal;
    m_cameraPortalReportedCamera = portalUsable;
    if (route == LinuxCameraRoute::Portal && !portalWired) {
        qCWarning(lcSfuCall) << "no camera portal and no device node in the "
                                "sandbox; no camera can be opened";
        if (m_cameraSwitchPending) {
            finishCameraSwitch(QStringLiteral("start_failed"));
            return;
        }
        abandonPendingCamera();
        announceCameraNotice(QStringLiteral("camera_portal_unavailable"),
                             QString());
        return;
    }
    if (route == LinuxCameraRoute::Direct) {
        publishCameraTrack(-1);
        return;
    }

    m_cameraAwaitingPortal = true;
    requestCameraAccess();
}

void SfuCallController::publishCameraTrack(int pipewireFd)
{
    if (m_handoffFence == HandoffFence::Target) {
        closePortalFd(pipewireFd);
        return;
    }
    if (m_cameraPublisherForTest && m_client) {
        bool engine = false;
#ifdef HAVE_LIGHTNING_WEBRTC
        engine = !m_engine.isNull();
#endif
        if (!engine) {
            m_cameraViaPortal = pipewireFd >= 0;
            ++m_cameraPublishesForTest;
            m_cameraPublisherForTest(pipewireFd);
            m_cameraCid = QUuid::createUuid().toString(QUuid::WithoutBraces);
            m_publishedTrackIds.append(m_cameraCid);
            return;
        }
    }
#ifdef HAVE_LIGHTNING_WEBRTC
    if (m_engine.isNull() || !m_client) {
        closePortalFd(pipewireFd);
        return;
    }
    const QString cid = QUuid::createUuid().toString(QUuid::WithoutBraces);
    m_engine->setCameraQuality(m_settings
                                   ? m_settings->effectiveCameraResolution()
                                   : SfuMediaEngine::kCameraHeight);
    const int cameraH = m_engine->cameraMaxHeight();
    m_cameraCid = cid;
    m_publishedTrackIds.append(cid);
    m_client->sfuAddTrackFor(m_sfuGeneration, 0, cid, QStringLiteral("camera"), 1,
                          (cameraH * 16) / 9, cameraH,
                          false, m_roomEncrypted);
    m_cameraViaPortal = pipewireFd >= 0;
    m_engine->publishVideo(cid,false,-1,
                           pipewireFd);
#else
    closePortalFd(pipewireFd);
#endif
}

QString SfuCallController::cameraSwitchFailure(const QString &category)
{
    if (category == QLatin1String("camera_busy"))
        return QStringLiteral("busy");
    if (category == QLatin1String("camera_unavailable"))
        return QStringLiteral("unplugged");
    if (category == QLatin1String("not_allowed")
        || category == QLatin1String("denied"))
        return QStringLiteral("denied");
    if (category == QLatin1String("timeout"))
        return QStringLiteral("timeout");
    return QStringLiteral("start_failed");
}

void SfuCallController::onCameraChoiceChanged()
{
    if (!active() || !m_cameraOn || !cameraEngineReady() || !m_client)
        return;
    QString requestedId = m_testCameraChoice;
    if (requestedId.isEmpty()) {
        if (m_settings && !m_settings->preferredCameraId().isEmpty())
            requestedId = m_settings->preferredCameraId();
#ifdef HAVE_LIGHTNING_WEBRTC
        else if (!m_engine.isNull())
            requestedId = m_engine->cameraChoice().id;
#endif
    }
    beginCameraSwitch(requestedId);
}

void SfuCallController::beginCameraSwitch(const QString &requestedId)
{
    if (m_handoffFence != HandoffFence::None || !active() || !m_cameraOn
        || !cameraEngineReady() || !m_client) {
        return;
    }
    const quint64 generation = m_callGeneration;
    const quint64 serial = m_cameraSwitchReporter.started
        ? m_cameraSwitchReporter.started(generation, requestedId)
        : ++m_cameraSwitchNextSerial;
    if (serial == 0)
        return;
    clearCameraReopenPending();
    m_cameraSwitchPending = true;
    m_cameraSwitchSerial = serial;
    m_cameraSwitchGeneration = generation;
    m_cameraSwitchRequestedId = requestedId;
    qCInfo(lcSfuCall) << "camera switch begin serial=" << serial
                      << "generation=" << generation
                      << "requested=" << !requestedId.isEmpty();

    // An explicit pick never reuses a remembered fallback or its timer.
    ++m_deviceFallbackToken;
    m_waitingPortalReleaseCid.clear();
    m_cameraFellBack = false;
    m_cameraFellBackToPortal = false;
    m_deviceFallbackBusyRetries = 0;
    m_deviceFallbackDeadlineMs = 0;

    // A portal grant for the previous pick must not become the new camera.
    // cancel() emits synchronously; that cancellation is ours, not a denial.
    if (m_cameraAwaitingPortal) {
        m_cameraAwaitingPortal = false;
        if (m_cameraPortal) {
            m_cameraSwitchCancellingPortal = true;
            m_cameraPortal->cancel();
            m_cameraSwitchCancellingPortal = false;
        }
    }

    retireCameraCapture();
    if (!m_cameraRetiringCid.isEmpty()) {
        const quint64 waitingSerial = serial;
        const QString waitingFor = m_cameraRetiringCid;
        QTimer::singleShot(m_cameraSwitchWindowMs, this,
                           [this, waitingSerial, generation, waitingFor] {
            if (!m_cameraSwitchPending
                || waitingSerial != m_cameraSwitchSerial
                || generation != m_cameraSwitchGeneration
                || waitingFor != m_cameraRetiringCid)
                return;
            qCWarning(lcSfuCall)
                << "the old camera's capture did not release; timing out the "
                   "switch";
            finishCameraSwitch(QStringLiteral("timeout"));
        });
    } else {
        startCameraSwitchCapture();
    }
    Q_EMIT mediaStateChanged();
}

void SfuCallController::retireCameraCapture()
{
    QString retired = std::exchange(m_cameraCid, {});
    if (retired.isEmpty())
        return;
    // A cid whose publish failed before the capture was registered has
    // nothing to release; waiting for it would stall the next open.
    if (m_cameraRetiringCid.isEmpty() && cameraCaptureRegistered(retired))
        m_cameraRetiringCid = retired;
    unpublishTrack(retired);
}

void SfuCallController::startCameraSwitchCapture()
{
    if (!m_cameraOn || !active() || !cameraEngineReady() || !m_client)
        return;
    if (!m_cameraSwitchPending && !m_cameraOpenAfterRelease)
        return;
    if (!m_cameraRetiringCid.isEmpty() || !m_cameraCid.isEmpty()
        || m_cameraAwaitingPortal)
        return;
    clearCameraReopenPending();
    startCameraCapture();
}

void SfuCallController::onCameraCaptureReleased(const QString &cid)
{
    if (cid.isEmpty() || cid != m_cameraRetiringCid)
        return;
    m_cameraRetiringCid.clear();
    ++m_cameraReopenToken;
    if (!m_cameraOn || !active()) {
        clearCameraReopenPending();
        return;
    }
    if (m_cameraSwitchPending || m_cameraOpenAfterRelease) {
        qCInfo(lcSfuCall) << "the old camera's capture stopped; opening the "
                             "replacement";
        startCameraSwitchCapture();
        return;
    }
    if (m_cameraFallbackPendingDevice) {
        m_cameraFallbackPendingDevice = false;
        m_waitingPortalReleaseCid.clear();
        publishDeviceFallback(m_deviceFallbackToken);
        return;
    }
    if (m_cameraFallbackPendingPortal) {
        m_cameraFallbackPendingPortal = false;
        requestCameraAccess();
    }
}

void SfuCallController::onCameraCaptureReady(const QString &cid)
{
    if (cid == m_cameraCid && m_cameraFellBack && !m_cameraViaPortal
        && m_deviceFallbackBusyRetries > 0)
        qCInfo(lcSfuCall) << "direct camera busy retry outcome=frames"
                          << "retries=" << m_deviceFallbackBusyRetries;
    if (!m_cameraSwitchPending || cid != m_cameraCid)
        return;
    const quint64 serial = m_cameraSwitchSerial;
    const quint64 generation = m_cameraSwitchGeneration;
    const QString requested = m_cameraSwitchRequestedId;
    m_cameraSwitchPending = false;
    if (m_cameraSwitchReporter.applied)
        m_cameraSwitchReporter.applied(serial, generation, requested);
    qCInfo(lcSfuCall) << "camera switch applied serial=" << serial;
    Q_EMIT mediaStateChanged();
}

void SfuCallController::finishCameraSwitch(const QString &category)
{
    if (!m_cameraSwitchPending)
        return;
    const quint64 serial = m_cameraSwitchSerial;
    const quint64 generation = m_cameraSwitchGeneration;
    m_cameraSwitchPending = false;
    clearCameraReopenPending();
    m_cameraOn = false;
    if (m_cameraAwaitingPortal) {
        m_cameraAwaitingPortal = false;
        if (m_cameraPortal)
            m_cameraPortal->cancel();
    }
    retireCameraCapture();
#ifdef HAVE_LIGHTNING_WEBRTC
    clearLocalVideoSurface(SfuMediaEngine::localCameraStreamId());
#endif
    applyVideoState();
    if (m_cameraSwitchReporter.failed)
        m_cameraSwitchReporter.failed(serial, generation, category);
    qCWarning(lcSfuCall) << "camera switch failed category=" << category;
    Q_EMIT mediaStateChanged();
}

void SfuCallController::cancelCameraRequest()
{
    m_cameraSwitchPending = false;
    clearCameraReopenPending();
    m_cameraSwitchRequestedId.clear();
    if (m_cameraSwitchReporter.ended)
        m_cameraSwitchReporter.ended(m_callGeneration);
}

void SfuCallController::endCameraSwitchForCall()
{
    cancelCameraRequest();
    m_cameraRetiringCid.clear();
}

void SfuCallController::abandonPendingCamera()
{
    clearCameraReopenPending();
    m_cameraAwaitingPortal = false;
    if (!m_cameraOn)
        return;
    m_cameraOn = false;
    applyVideoState();
    Q_EMIT mediaStateChanged();
}

void SfuCallController::clearCameraReopenPending()
{
    m_cameraOpenAfterRelease = false;
    m_cameraFallbackPendingDevice = false;
    m_cameraFallbackPendingPortal = false;
    ++m_cameraReopenToken;
}

void SfuCallController::armCameraReopenDeadline()
{
    if (m_cameraRetiringCid.isEmpty())
        return;
    const quint64 token = ++m_cameraReopenToken;
    const quint64 generation = m_callGeneration;
    const QString waitingFor = m_cameraRetiringCid;
    QTimer::singleShot(m_cameraReopenWindowMs, this,
                       [this, token, generation, waitingFor] {
        if (token != m_cameraReopenToken
            || generation != m_callGeneration
            || waitingFor != m_cameraRetiringCid)
            return;
        if (m_cameraSwitchPending)
            return;
        if (!m_cameraOpenAfterRelease && !m_cameraFallbackPendingDevice
            && !m_cameraFallbackPendingPortal)
            return;
        qCWarning(lcSfuCall)
            << "the retired camera's capture did not release; giving up on "
               "the request";
        m_cameraOpenAfterRelease = false;
        m_cameraFallbackPendingDevice = false;
        m_cameraFallbackPendingPortal = false;
        m_cameraOn = false;
        m_cameraAwaitingPortal = false;
        announceCameraNotice(QStringLiteral("camera_failed"), QString());
        applyVideoState();
        Q_EMIT mediaStateChanged();
    });
}

void SfuCallController::setCameraOn(bool on)
{
    if (m_handoffFence != HandoffFence::None)
        return;
    if (m_cameraOn == on || !active() || !cameraEngineReady() || !m_client)
        return;
    if (m_state == State::Reconnecting) {
        m_cameraOn = on;
        if (!on) {
            endCameraSwitchForCall();
            m_cameraAwaitingPortal = false;
            if (!m_cameraPortal.isNull())
                m_cameraPortal->cancel();
        }
#ifdef HAVE_LIGHTNING_WEBRTC
        if (!on)
            clearLocalVideoSurface(SfuMediaEngine::localCameraStreamId());
#endif
        Q_EMIT mediaStateChanged();
        return;
    }
    m_cameraOn = on;
    if (on) {
        ++m_deviceFallbackToken;
        m_waitingPortalReleaseCid.clear();
        m_cameraFellBack = false;
        m_cameraFellBackToPortal = false;
        clearCameraReopenPending();
        if (m_cameraRetiringCid.isEmpty()) {
            startCameraCapture();
        } else {
            m_cameraOpenAfterRelease = true;
            armCameraReopenDeadline();
        }
    } else {
        ++m_deviceFallbackToken;
        m_waitingPortalReleaseCid.clear();
        cancelCameraRequest();
        m_cameraAwaitingPortal = false;
        if (!m_cameraPortal.isNull())
            m_cameraPortal->cancel();
        retireCameraCapture();
#ifdef HAVE_LIGHTNING_WEBRTC
        clearLocalVideoSurface(SfuMediaEngine::localCameraStreamId());
#endif
    }
    applyVideoState();
    Q_EMIT mediaStateChanged();
}

bool SfuCallController::retryCameraSwitch(const QString &requestedId)
{
    if (m_handoffFence != HandoffFence::None || m_cameraSwitchPending
        || !active() || !cameraEngineReady() || !m_client) {
        return false;
    }
    const bool wasOn = m_cameraOn;
    if (!wasOn) {
        m_cameraOn = true;
        applyVideoState();
    }
    beginCameraSwitch(requestedId);
    if (!m_cameraSwitchPending && !wasOn) {
        m_cameraOn = false;
        applyVideoState();
        Q_EMIT mediaStateChanged();
        return false;
    }
    return m_cameraSwitchPending;
}

void SfuCallController::toggleCamera() { setCameraOn(!m_cameraOn); }

bool SfuCallController::startScreenShare(int pipewireNodeId, int pipewireFd,
                                         quint64 windowHandle,
                                         const QRect &captureRect)
{
    return startScreenShareWithTarget(pipewireNodeId, pipewireFd, windowHandle, captureRect,
                                      std::nullopt);
}

bool SfuCallController::startScreenShareWithTarget(int pipewireNodeId, int pipewireFd,
                                                   quint64 windowHandle, const QRect &captureRect,
                                                   std::optional<quint64> serial, bool viaPortal,
                                                   bool paused)
{
#ifdef HAVE_LIGHTNING_WEBRTC
    if (m_handoffFence != HandoffFence::None)
        return false;
    if (!active() || m_engine.isNull() || !m_client)
        return false;
    if (!sfuSessionLive())
        return false;
    if (pipewireNodeId < 0 && windowHandle == 0 && !captureRect.isValid())
        return false;
    if (m_screenSharing)
        stopScreenShare();
    withdrawNotice(std::exchange(m_shareNotice, {}));
#ifdef Q_OS_LINUX
    m_shareSourceReusable = pipewireFd < 0
        && (windowHandle != 0 || captureRect.isValid());
#else
    m_shareSourceReusable = pipewireFd < 0;
#endif
    m_shareNodeId = pipewireNodeId;
    m_shareWindowHandle = windowHandle;
    m_shareCaptureRect = captureRect;
    m_screenSharePaused = paused;
    m_shareBoundary.clear();
    m_sharePointerIncluded = false;
#if defined(Q_OS_WIN)
    m_shareBoundary = windowHandle != 0 ? QStringLiteral("window")
                                        : QStringLiteral("display");
    m_sharePointerIncluded = windowHandle == 0;
#elif defined(Q_OS_MACOS)
    // avfvideosrc draws the pointer into the screen capture.
    m_shareBoundary = QStringLiteral("display");
    m_sharePointerIncluded = true;
#else
    if (viaPortal && m_portal) {
        const uint type = m_portal->sourceType();
        if (type == static_cast<uint>(ScreenCastPortal::Monitor))
            m_shareBoundary = QStringLiteral("display");
        else if (type == static_cast<uint>(ScreenCastPortal::Window))
            m_shareBoundary = QStringLiteral("window");
        // Hidden and metadata cursor modes keep the pointer out of the picture.
        m_sharePointerIncluded =
            m_portal->cursorMode()
            == static_cast<uint>(ScreenCastPortal::EmbeddedCursor);
    } else if (windowHandle != 0) {
        m_shareBoundary = QStringLiteral("window");
    } else {
        // A display rectangle uses show-pointer=true; a bare PipeWire node does not.
        m_shareBoundary = captureRect.isValid() || pipewireNodeId >= 0
            ? QStringLiteral("display") : QString();
        m_sharePointerIncluded = captureRect.isValid();
    }
#endif
    const QString cid = QUuid::createUuid().toString(QUuid::WithoutBraces);
    qCInfo(lcSfuCall) << "screen share publishing node=" << pipewireNodeId
                      << "window=" << (windowHandle != 0)
                      << "x11rect=" << captureRect.isValid()
                      << "encrypted=" << m_roomEncrypted;
    m_engine->setShareQuality(m_settings ? m_settings->effectiveShareMaxHeight()
                                         : SfuMediaEngine::kScreenHeight,
                              m_settings ? m_settings->effectiveShareFps() : 30,
                              m_settings ? m_settings->shareBitrateCapKbps()
                                         : 0);
    const int shareH = m_engine->shareMaxHeight();
    const int shareW = (shareH * 16) / 9;
    m_screenCid = cid;
    m_publishedTrackIds.append(cid);
    m_screenSharing = true;
    Q_EMIT shareAudioStatusChanged();
    const auto declaration = connect(m_engine, &SfuMediaEngine::shareTrackReady,
        this, [this, cid, shareW, shareH](const QString &readyCid,
                                       const QString &backupCid) {
            if (readyCid != cid)
                return;
            if (backupCid.isEmpty())
                m_client->sfuAddTrackFor(m_sfuGeneration, 0, cid,
                    QStringLiteral("screen"), 1, shareW, shareH, true, m_roomEncrypted);
            else
                m_client->sfuAddShareWithBackupFor(m_sfuGeneration, cid,
                    backupCid, shareW, shareH, m_roomEncrypted);
        });
    m_engine->setScreenShareVideoPaused(m_screenSharePaused);
    m_engine->publishVideo(cid,true, pipewireNodeId,
                           pipewireFd, windowHandle, captureRect, serial);
    disconnect(declaration);

    publishShareAudioTrack();
    updateShareAudioAppsPolling();
    ++m_localShareEpoch;
    applyVideoState();
    Q_EMIT mediaStateChanged();
    return true;
#else
    Q_UNUSED(pipewireNodeId); Q_UNUSED(pipewireFd); Q_UNUSED(serial);
    Q_UNUSED(windowHandle); Q_UNUSED(captureRect);
    return false;
#endif
}

void SfuCallController::publishShareAudioTrack()
{
#ifdef HAVE_LIGHTNING_WEBRTC
    if (!m_screenSharing || !m_shareAudioCid.isEmpty() || m_engine.isNull()
        || !m_client || !sfuSessionLive())
        return;
    if (m_shareAudioMode == 0 || !shareAudioSupported())
        return;
    if (m_shareAudioMode == 2 && !shareAudioCanChooseApps())
        return;
    lightning::shareaudio::Selection selection;
    selection.mode = lightning::shareaudio::modeFromInt(m_shareAudioMode);
    selection.keys = m_shareAudioApps;
    if (!selection.capturesAnything()) {
        qCInfo(lcSfuCall) << "screen share audio not published: no "
                             "application chosen";
        return;
    }
    const QString audioCid = QUuid::createUuid().toString(QUuid::WithoutBraces);
    qCInfo(lcSfuCall) << "screen share audio publishing encrypted="
                      << m_roomEncrypted << "mode=" << m_shareAudioMode
                      << "chosen=" << m_shareAudioApps.size();
    m_shareAudioCid = audioCid;
    m_publishedTrackIds.append(audioCid);
    m_client->sfuAddTrackFor(m_sfuGeneration, 0, audioCid, QStringLiteral("screenaudio"),
0, 0, 0,
true, m_roomEncrypted);
    resetShareAudioLevel();
    applyShareAudioMuteState();
    m_engine->publishShareAudio(audioCid, selection);
    Q_EMIT shareAudioStatusChanged();
#endif
}

void SfuCallController::applyShareAudioToRunningShare()
{
#ifdef HAVE_LIGHTNING_WEBRTC
    if (!m_screenSharing || m_engine.isNull() || !m_client)
        return;
    if (!sfuSessionLive())
        return;
    lightning::shareaudio::Selection selection;
    selection.mode = lightning::shareaudio::modeFromInt(m_shareAudioMode);
    selection.keys = m_shareAudioApps;
    if (!selection.capturesAnything()
        || (m_shareAudioMode == 2 && !shareAudioCanChooseApps())
        || !shareAudioSupported()) {
        if (!m_shareAudioCid.isEmpty()) {
            qCInfo(lcSfuCall) << "screen share audio withdrawn mid-share";
            unpublishTrack(m_shareAudioCid);
            resetShareAudioLevel();
        }
        return;
    }
    if (m_shareAudioCid.isEmpty()) {
        publishShareAudioTrack();
        return;
    }
    if (m_engine->applyShareAudioSelection(selection))
        return;
    qCInfo(lcSfuCall) << "screen share audio republished for a new choice";
    unpublishTrack(m_shareAudioCid);
    publishShareAudioTrack();
#endif
}

void SfuCallController::resetShareAudioLevel()
{
    const bool changed = m_shareAudioLevelKnown || m_shareAudioHeard
        || !m_shareAudioCarried.isEmpty() || m_shareAudioReportLive;
    m_shareAudioLevelKnown = false;
    m_shareAudioHeard = false;
    m_shareAudioLastHeard.invalidate();
    m_shareAudioCarried.clear();
    m_shareAudioFailed.clear();
    m_shareAudioLimitReached = false;
    m_shareAudioReportLive = false;
    m_shareAudioReportPerApp = false;
    m_shareAudioReportExcludesUs = false;
    if (changed)
        Q_EMIT shareAudioStatusChanged();
}

void SfuCallController::applyShareAudioMuteState()
{
#ifdef HAVE_LIGHTNING_WEBRTC
    if (!m_engine.isNull())
        m_engine->setShareAudioMuted(m_shareAudioMuted || m_screenSharePaused);
#endif
}

void SfuCallController::setShareAudioMuted(bool muted)
{
    if (m_shareAudioMuted == muted)
        return;
    m_shareAudioMuted = muted;
    qCInfo(lcSfuCall) << "screen share audio muted=" << muted;
    applyShareAudioMuteState();
    Q_EMIT mediaStateChanged();
    Q_EMIT shareAudioStatusChanged();
}

void SfuCallController::toggleShareAudioMuted()
{
    setShareAudioMuted(!m_shareAudioMuted);
}

void SfuCallController::shareAudioShareEnded()
{
    resetShareAudioLevel();
    setShareAudioMuted(false);
    m_shareAudioRebuilds = 0;
    if (m_shareAudioRestorePending) {
        m_shareAudioRestorePending = false;
        restoreShareAudioChoice(m_shareAudioRestoreMode,
                                m_shareAudioRestoreApps);
    }
    updateShareAudioAppsPolling();
    Q_EMIT shareAudioStatusChanged();
}

void SfuCallController::restoreShareAudioChoiceAfterShare(
    int mode, const QStringList &keys)
{
    m_shareAudioRestorePending = true;
    m_shareAudioRestoreMode = mode;
    m_shareAudioRestoreApps = keys;
}

void SfuCallController::setShareAudioEnabled(bool on)
{
    setShareAudioMode(on ? (m_shareAudioLastOnMode != 0 ? m_shareAudioLastOnMode
                                                         : 1)
                         : 0);
}

void SfuCallController::setShareAudioMode(int mode)
{
    if (mode != 0 && mode != 1 && mode != 2)
        mode = 0;
    if (mode == 2 && !shareAudioCanChooseApps())
        return;
    if (m_shareAudioMode == mode)
        return;
    m_shareAudioMode = mode;
    if (mode != 0)
        m_shareAudioLastOnMode = mode;
    m_shareAudioRestorePending = false;
    persistShareAudioChoice();
    applyShareAudioToRunningShare();
    updateShareAudioAppsPolling();
    Q_EMIT mediaStateChanged();
    Q_EMIT shareAudioStatusChanged();
    rebuildShareAudioApplications();
}

void SfuCallController::setShareAudioAppChosen(const QString &key,
                                               const QString &label,
                                               bool chosen)
{
    const QString k = key.trimmed().toLower();
    if (k.isEmpty() || !shareAudioCanChooseApps())
        return;
    if (!label.trimmed().isEmpty())
        m_shareAudioAppLabels.insert(k, label.trimmed());
    const bool has = m_shareAudioApps.contains(k);
    if (chosen == has && (!chosen || m_shareAudioMode == 2))
        return;
    if (chosen && !has)
        m_shareAudioApps.append(k);
    else if (!chosen)
        m_shareAudioApps.removeAll(k);
    if (chosen && m_shareAudioMode != 2) {
        m_shareAudioMode = 2;
        m_shareAudioLastOnMode = 2;
    }
    m_shareAudioRestorePending = false;
    persistShareAudioChoice();
    applyShareAudioToRunningShare();
    updateShareAudioAppsPolling();
    Q_EMIT mediaStateChanged();
    Q_EMIT shareAudioStatusChanged();
    rebuildShareAudioApplications();
}

void SfuCallController::chooseOnlyShareAudioApp(const QString &key,
                                                const QString &label)
{
    const QString k = key.trimmed().toLower();
    if (k.isEmpty() || !shareAudioCanChooseApps())
        return;
    if (!label.trimmed().isEmpty())
        m_shareAudioAppLabels.insert(k, label.trimmed());
    restoreShareAudioChoice(2, QStringList{ k });
}

void SfuCallController::restoreShareAudioChoice(int mode,
                                                const QStringList &keys)
{
    if (mode != 0 && mode != 1 && mode != 2)
        mode = 0;
    QStringList normalised;
    for (const QString &key : keys) {
        const QString k = key.trimmed().toLower();
        if (!k.isEmpty() && !normalised.contains(k))
            normalised.append(k);
    }
    if (m_shareAudioMode == mode && m_shareAudioApps == normalised)
        return;
    m_shareAudioMode = mode;
    if (mode != 0)
        m_shareAudioLastOnMode = mode;
    m_shareAudioApps = normalised;
    applyShareAudioToRunningShare();
    updateShareAudioAppsPolling();
    Q_EMIT mediaStateChanged();
    Q_EMIT shareAudioStatusChanged();
    rebuildShareAudioApplications();
}

bool SfuCallController::shareAudioSupported() const
{
    if (m_shareAudioSupportedForTest >= 0)
        return m_shareAudioSupportedForTest == 1;
#ifdef HAVE_LIGHTNING_WEBRTC
    return SfuMediaEngine::shareAudioAvailable();
#else
    return false;
#endif
}

void SfuCallController::refreshShareAudioCapability()
{
#ifdef HAVE_LIGHTNING_WEBRTC
    if (m_shareAudioSupportedForTest < 0) {
        lightning::shareaudio::perApplicationCaptureAvailable(true);
    }
#endif
    const bool supported = shareAudioSupported();
    const bool canChoose = shareAudioCanChooseApps();
    if (supported == m_lastShareAudioSupported
        && canChoose == m_lastShareAudioCanChoose) {
        return;
    }
    m_lastShareAudioSupported = supported;
    m_lastShareAudioCanChoose = canChoose;
    Q_EMIT shareAudioCapabilityChanged();
    Q_EMIT shareAudioStatusChanged();
}

bool SfuCallController::shareAudioExcludesOwnPlayback() const
{
    if (m_shareAudioSupportedForTest == 0)
        return false;
#ifdef HAVE_LIGHTNING_WEBRTC
    return SfuMediaEngine::shareAudioSystemExcludesUs();
#else
    return false;
#endif
}

bool SfuCallController::shareAudioCanChooseApps() const
{
    if (m_shareAudioCanChooseForTest >= 0)
        return m_shareAudioCanChooseForTest == 1;
    if (m_shareAudioSupportedForTest == 0)
        return false;
#ifdef HAVE_LIGHTNING_WEBRTC
    return lightning::shareaudio::perApplicationCaptureAvailable();
#else
    return false;
#endif
}

void SfuCallController::watchShareAudioApplications(bool on)
{
    m_shareAudioAppsWatchers = qMax(0, m_shareAudioAppsWatchers + (on ? 1 : -1));
    updateShareAudioAppsPolling();
    if (on)
        refreshShareAudioApplications();
}

void SfuCallController::updateShareAudioAppsPolling()
{
    const bool wanted = m_shareAudioAppsWatchers > 0
        || (m_screenSharing && m_shareAudioMode == 2);
    if (wanted && shareAudioCanChooseApps()) {
        if (!m_shareAudioAppsTimer.isActive())
            m_shareAudioAppsTimer.start();
    } else {
        m_shareAudioAppsTimer.stop();
    }
}

void SfuCallController::refreshShareAudioApplications()
{
#ifdef HAVE_LIGHTNING_WEBRTC
    if (!shareAudioCanChooseApps()) {
        rebuildShareAudioApplications();
        return;
    }
    if (m_shareAudioListInFlight) {
        if (!m_shareAudioListHangLogged && m_shareAudioListStarted.isValid()
            && m_shareAudioListStarted.elapsed() > 10000) {
            m_shareAudioListHangLogged = true;
            qCWarning(lcSfuCall)
                << "share audio: listing the applications has not returned for"
                << m_shareAudioListStarted.elapsed() / 1000
                << "s (a stuck audio daemon?)";
        }
        return;
    }
    m_shareAudioListInFlight = true;
    m_shareAudioListStarted.start();
    lightning::shareaudio::enumerateAsync(
        this, QCoreApplication::applicationPid(),
        SfuMediaEngine::ownAudioClientNames(), {},
        [this](const lightning::shareaudio::Enumeration &e) {
            m_shareAudioListInFlight = false;
            m_shareAudioListHangLogged = false;
            QVariantList apps;
            for (const lightning::shareaudio::Application &a :
                 lightning::shareaudio::groupByApplication(e.streams)) {
                if (a.key.isEmpty())
                    continue;
                m_shareAudioAppLabels.insert(a.key, a.label);
                QVariantList pids;
                for (const qint64 pid : a.pids)
                    pids.append(pid);
                apps.append(QVariantMap{
                    { QStringLiteral("pids"), pids },
                    { QStringLiteral("key"), a.key },
                    { QStringLiteral("label"), a.label },
                    { QStringLiteral("iconName"), a.iconName },
                    { QStringLiteral("active"), a.active },
                    { QStringLiteral("containsUs"), a.containsUs },
                });
            }
            m_shareAudioLastApps = apps;
            rebuildShareAudioApplications();
        });
#else
    rebuildShareAudioApplications();
#endif
}

void SfuCallController::rebuildShareAudioApplications()
{
    QVariantList rows;
    QSet<QString> listed;
    for (const QVariant &v : std::as_const(m_shareAudioLastApps)) {
        const QVariantMap a = v.toMap();
        const QString key = a.value(QStringLiteral("key")).toString();
        if (key.isEmpty() || listed.contains(key))
            continue;
        listed.insert(key);
        rows.append(QVariantMap{
            { QStringLiteral("key"), key },
            { QStringLiteral("label"), a.value(QStringLiteral("label")) },
            { QStringLiteral("iconName"), a.value(QStringLiteral("iconName")) },
            { QStringLiteral("playing"), a.value(QStringLiteral("active")) },
            { QStringLiteral("session"), true },
            { QStringLiteral("chosen"), m_shareAudioApps.contains(key) },
            { QStringLiteral("carried"), m_shareAudioCarried.contains(key) },
            { QStringLiteral("failed"), m_shareAudioFailed.contains(key) },
            { QStringLiteral("containsUs"),
              a.value(QStringLiteral("containsUs")) },
            { QStringLiteral("pids"), a.value(QStringLiteral("pids")) },
        });
    }
    for (const QString &key : std::as_const(m_shareAudioApps)) {
        if (listed.contains(key))
            continue;
        listed.insert(key);
        rows.append(QVariantMap{
            { QStringLiteral("key"), key },
            { QStringLiteral("label"), m_shareAudioAppLabels.value(key, key) },
            { QStringLiteral("iconName"), QString() },
            { QStringLiteral("playing"), false },
            { QStringLiteral("session"), false },
            { QStringLiteral("chosen"), true },
            { QStringLiteral("carried"), false },
            { QStringLiteral("failed"), m_shareAudioFailed.contains(key) },
            { QStringLiteral("containsUs"), false },
            { QStringLiteral("pids"), QVariantList() },
        });
    }
    if (rows == m_shareAudioApplications)
        return;
    m_shareAudioApplications = rows;
    Q_EMIT shareAudioApplicationsChanged();
    Q_EMIT shareAudioStatusChanged();
}

QVariantList SfuCallController::shareAudioApplications() const
{
    return m_shareAudioApplications;
}

bool SfuCallController::shareAudioLive() const
{
    return m_screenSharing && !m_shareAudioCid.isEmpty()
        && m_shareAudioReportLive && !m_shareAudioMuted;
}

QString SfuCallController::shareAudioStatus() const
{
    ShareAudioStatusInput in;
    in.supported = shareAudioSupported();
    if (!in.supported) {
        if (m_shareAudioSupportedForTest == 0) {
            in.why = m_shareAudioWhyForTest;
        } else {
#ifdef HAVE_LIGHTNING_WEBRTC
            using lightning::shareaudio::Unavailability;
            switch (lightning::shareaudio::systemUnavailability()) {
            case Unavailability::MissingPlugin:
                in.why = ShareAudioUnavailable::MissingPlugin;
                break;
            case Unavailability::NoPipeWire:
                in.why = ShareAudioUnavailable::NoPipeWire;
                break;
            case Unavailability::OldWindows:
                in.why = ShareAudioUnavailable::OldWindows;
                break;
            default:
                in.why = ShareAudioUnavailable::NoCapture;
                break;
            }
#endif
        }
    }
    in.mode = m_shareAudioMode;
    for (const QString &key : m_shareAudioApps)
        in.chosenLabels.append(m_shareAudioAppLabels.value(key, key));
    in.trackLive = m_screenSharing && !m_shareAudioCid.isEmpty()
        && m_shareAudioReportLive;
    in.perApplication = in.trackLive && m_shareAudioReportPerApp;
    in.carriedAny = !m_shareAudioCarried.isEmpty();
    in.levelKnown = m_shareAudioLevelKnown;
    in.heard = m_shareAudioHeard;
    for (const QString &key : m_shareAudioFailed)
        in.failedLabels.append(m_shareAudioAppLabels.value(key, key));
    in.limitReached = m_shareAudioLimitReached;
    in.muted = m_shareAudioMuted;
    return shareAudioStatusText(in);
}

QString SfuCallController::shareAudioStatusText(const ShareAudioStatusInput &in)
{
    if (!in.supported) {
        switch (in.why) {
        case ShareAudioUnavailable::MissingPlugin:
            return tr("Screen-share sound is off: this package lacks the audio "
                      "capture plugins it needs.");
        case ShareAudioUnavailable::NoPipeWire:
            return tr("Screen-share sound needs PipeWire; this system has only "
                      "PulseAudio, or PipeWire isn't running.");
        case ShareAudioUnavailable::OldWindows:
            return tr("Screen-share sound needs Windows build 20348 or newer.");
        case ShareAudioUnavailable::NoCapture:
            break;
        }
        return tr("Screen-share sound isn't available on this system.");
    }
    QString what;
    switch (in.mode) {
    case 1:
        what = tr("Sound: everything this computer plays, except Lightning.");
        break;
    case 2:
        if (in.chosenLabels.isEmpty())
            return tr("No apps chosen, so the share has no sound.");
        what = tr("Sound: only %1.").arg(in.chosenLabels.join(
            QStringLiteral(", ")));
        break;
    default:
        return tr("The share has no sound.");
    }
    if (!in.trackLive)
        return what;
    QStringList notes;
    if (in.muted)
        notes << tr("Muted: nobody else hears it.");
    if (!in.failedLabels.isEmpty()) {
        notes << tr("%1 couldn't be captured.")
                     .arg(in.failedLabels.join(QStringLiteral(", ")));
    }
    if (in.limitReached)
        notes << tr("Too many apps to capture at once; some are left out.");
    if (in.perApplication && !in.carriedAny) {
        notes << (in.mode == 2 ? tr("None of them is playing right now.")
                               : tr("No app is playing right now."));
    } else if (in.levelKnown && !in.heard) {
        notes << tr("Nothing is being heard right now.");
    }
    if (notes.isEmpty())
        return what;
    return what + QLatin1Char(' ') + notes.join(QLatin1Char(' '));
}

bool SfuCallController::screenShareStarting() const
{
    return !m_screenSharing && m_portal && m_portal->busy();
}

bool SfuCallController::screenSharePointerVisible() const
{
    return m_screenSharing && m_sharePointerIncluded;
}

QString SfuCallController::screenShareBoundary() const
{
    return m_screenSharing ? m_shareBoundary : QString();
}

void SfuCallController::applyScreenSharePauseToTrack()
{
#ifdef HAVE_LIGHTNING_WEBRTC
    if (!m_client || m_screenCid.isEmpty())
        return;
    for (auto it = m_publishedTrackSids.cbegin();
         it != m_publishedTrackSids.cend(); ++it) {
        if (it.key() != m_screenCid
            && !it.key().startsWith(m_screenCid + QLatin1String("-vp8")))
            continue;
        m_client->sfuMuteTrackFor(m_sfuGeneration, 0, it.value(),
                                  m_screenSharePaused);
    }
#endif
}

void SfuCallController::clearScreenSharePaused()
{
    m_screenSharePaused = false;
#ifdef HAVE_LIGHTNING_WEBRTC
    if (!m_engine.isNull())
        m_engine->setScreenShareVideoPaused(false);
#endif
}

void SfuCallController::setScreenSharePaused(bool paused)
{
    if (!m_screenSharing) {
        clearScreenSharePaused();
        return;
    }
    if (m_screenSharePaused == paused)
        return;
    m_screenSharePaused = paused;
    qCInfo(lcSfuCall) << "screen share paused=" << paused;
#ifdef HAVE_LIGHTNING_WEBRTC
    if (!m_engine.isNull())
        m_engine->setScreenShareVideoPaused(paused);
#endif
    applyScreenSharePauseToTrack();
    applyShareAudioMuteState();
    Q_EMIT mediaStateChanged();
}

void SfuCallController::toggleScreenSharePaused()
{
    setScreenSharePaused(!m_screenSharePaused);
}

void SfuCallController::stopLocalPublishingForHandoff()
{
    endCameraSwitchForCall();
    m_cameraAwaitingPortal = false;
    if (!m_cameraPortal.isNull())
        m_cameraPortal->cancel();
    retireCameraCapture();
#ifdef HAVE_LIGHTNING_WEBRTC
    clearLocalVideoSurface(SfuMediaEngine::localCameraStreamId());
    clearLocalVideoSurface(SfuMediaEngine::localScreenStreamId());
#endif

    unpublishTrack(m_screenCid);
    if (!m_shareAudioCid.isEmpty()) {
        unpublishTrack(m_shareAudioCid);
        m_shareAudioCid.clear();
    }
    m_screenSharing = false;
    m_screenShareSourceLabel.clear();
    clearScreenSharePaused();
    shareAudioShareEnded();
    if (m_portal)
        m_portal->cancel();
    m_audioCid.clear();
    m_cameraCid.clear();
    m_screenCid.clear();
    m_publishedTrackIds.clear();

    applyAudioState();
    applyVideoState();
}

bool SfuCallController::pauseForHandoff()
{
    if (!active())
        return false;
    if (m_handoffFence == HandoffFence::Target)
        return false;
    if (m_handoffFence != HandoffFence::None)
        return true;
#ifdef HAVE_LIGHTNING_WEBRTC
    if (!m_handoffQuiesceHookForTest
        && (m_engine.isNull() || !m_engine->active()))
        return false;
#else
    if (!m_handoffQuiesceHookForTest)
        return false;
#endif
    m_handoffIntent.microphone = !m_micMuted;
    m_handoffIntent.camera = m_cameraOn;
    m_handoffIntent.screenShare = m_screenSharing;
    m_handoffReadyMayHaveBeenSent = false;
    m_handoffQuiesced = false;
    m_handoffFence = HandoffFence::Quiescing;

    m_micMuted = true;
    m_cameraOn = false;
    stopLocalPublishingForHandoff();
#ifdef HAVE_LIGHTNING_WEBRTC
    m_handoffEngineGeneration = m_handoffQuiesceHookForTest
        ? m_handoffQuiesceHookForTest()
        : m_engine->beginHandoffQuiesce();
#else
    m_handoffEngineGeneration = m_handoffQuiesceHookForTest();
#endif
    Q_EMIT mediaStateChanged();
    return true;
}

void SfuCallController::commitHandoffPause()
{
    if (m_handoffFence != HandoffFence::Quiescing)
        return;
    m_handoffFence = HandoffFence::Paused;
    m_handoffReadyMayHaveBeenSent = true;
    m_handoffIntent = {};
}

void SfuCallController::restoreHandoffPublishing()
{
    if (m_handoffFence != HandoffFence::Quiescing
        && m_handoffFence != HandoffFence::Paused) {
        return;
    }
    if (m_handoffReadyMayHaveBeenSent)
        return;
    const HandoffIntentState prior = m_handoffIntent;
    m_handoffFence = HandoffFence::None;
    m_handoffIntent = {};
    m_handoffQuiesced = false;
    m_handoffEngineGeneration = 0;
#ifdef HAVE_LIGHTNING_WEBRTC
    if (!m_engine.isNull())
        m_engine->cancelHandoffQuiesce();
#endif
    m_micMuted = !prior.microphone;
    m_cameraOn = prior.camera;
    // A screen share is never restarted automatically.
    applyAudioState();
#ifdef HAVE_LIGHTNING_WEBRTC
    if (!m_engine.isNull() && m_client && sfuSessionLive())
        publishTracks();
#endif
    applyVideoState();
    Q_EMIT mediaStateChanged();
}

bool SfuCallController::acceptHandoffQuiesced(quint64 generation)
{
    if (m_handoffFence != HandoffFence::Quiescing
        && m_handoffFence != HandoffFence::Paused) {
        return false;
    }
    if (m_handoffQuiesced || generation == 0
        || generation != m_handoffEngineGeneration) {
        return false;
    }
    m_handoffQuiesced = true;
    Q_EMIT sourceQuiesced();
    return true;
}

void SfuCallController::clearHandoffFence()
{
    m_handoffFence = HandoffFence::None;
    m_handoffIntent = {};
    m_handoffEngineGeneration = 0;
    m_handoffQuiesced = false;
    m_handoffReadyMayHaveBeenSent = false;
    clearHandoffTargetJoin();
}

void SfuCallController::clearHandoffTargetJoin()
{
    if (m_handoffFence == HandoffFence::Target)
        m_handoffFence = HandoffFence::None;
    m_handoffTargetToken = 0;
    m_targetLocalIntent = {};
    m_targetPendingIntent = {};
    m_targetPendingPriorMicrophone = false;
    m_targetPendingPriorCamera = false;
    m_targetPendingCameraPermitted = false;
    m_targetReleasePending = false;
    m_targetStopped = false;
    m_targetTransportReady = false;
}

SfuCallController::HandoffIntentState
SfuCallController::effectiveHandoffTargetIntent(bool priorMicrophone,
                                                bool priorCamera,
                                                bool cameraPermitted) const
{
    HandoffIntentState effective;
    effective.microphone = m_targetLocalIntent.microphone && priorMicrophone;
    effective.camera = m_targetLocalIntent.camera && priorCamera
        && cameraPermitted;
    return effective;
}

quint64 SfuCallController::beginHandoffTargetJoin(bool microphone, bool camera)
{
    if (m_handoffFence == HandoffFence::Paused
        && m_handoffReadyMayHaveBeenSent) {
        // Reverse handoff: publishing already stopped and the fence was
        // committed, so retargeting it cannot publish a frame.
        m_handoffTargetToken = ++m_handoffTargetSerial;
        if (m_handoffTargetToken == 0)
            m_handoffTargetToken = ++m_handoffTargetSerial;
        m_targetLocalIntent = {microphone, camera, false};
        m_targetPendingIntent = {};
        m_targetPendingPriorMicrophone = false;
        m_targetPendingPriorCamera = false;
        m_targetPendingCameraPermitted = false;
        m_targetReleasePending = false;
        m_targetTransportReady = sfuSessionLive();
        m_handoffFence = HandoffFence::Target;
        m_handoffIntent = {};
        m_handoffQuiesced = false;
        m_handoffEngineGeneration = 0;
        m_handoffReadyMayHaveBeenSent = false;
        m_micMuted = true;
        m_cameraOn = false;
        stopLocalPublishingForHandoff();
        Q_EMIT mediaStateChanged();
        return m_handoffTargetToken;
    }
    if (m_handoffFence == HandoffFence::Quiescing
        || m_handoffFence == HandoffFence::Paused) {
        return 0;
    }
    if (m_handoffFence == HandoffFence::Target) {
        m_targetLocalIntent = {microphone, camera, false};
        if (m_targetReleasePending) {
            m_targetPendingIntent = effectiveHandoffTargetIntent(
                m_targetPendingPriorMicrophone, m_targetPendingPriorCamera,
                m_targetPendingCameraPermitted);
        }
        return m_handoffTargetToken;
    }
    m_handoffTargetToken = ++m_handoffTargetSerial;
    if (m_handoffTargetToken == 0)
        m_handoffTargetToken = ++m_handoffTargetSerial;
    m_targetLocalIntent = {microphone, camera, false};
    m_targetPendingIntent = {};
    m_targetPendingPriorMicrophone = false;
    m_targetPendingPriorCamera = false;
    m_targetPendingCameraPermitted = false;
    m_targetReleasePending = false;
    m_targetStopped = false;
    m_targetTransportReady = false;
    m_handoffFence = HandoffFence::Target;
    m_handoffQuiesced = false;
    m_handoffEngineGeneration = 0;
    m_handoffReadyMayHaveBeenSent = false;
    m_micMuted = true;
    m_cameraOn = false;
    stopLocalPublishingForHandoff();
    Q_EMIT mediaStateChanged();
    return m_handoffTargetToken;
}

void SfuCallController::applyHandoffTargetRelease(
    const HandoffIntentState &intent)
{
    const HandoffIntentState effective = intent;
    m_handoffFence = HandoffFence::None;
    m_targetReleasePending = false;
    m_targetPendingIntent = {};
    m_targetPendingPriorMicrophone = false;
    m_targetPendingPriorCamera = false;
    m_targetPendingCameraPermitted = false;
    m_targetStopped = false;
    m_micMuted = !effective.microphone;
    m_cameraOn = effective.camera;
    applyAudioState();
#ifdef HAVE_LIGHTNING_WEBRTC
    if ((effective.microphone || effective.camera) && m_audioCid.isEmpty()
        && sfuSessionLive()) {
        publishTracks();
    } else if (effective.camera) {
        startCameraCapture();
    }
#else
    if (effective.camera)
        startCameraCapture();
#endif
    Q_EMIT mediaStateChanged();
}

bool SfuCallController::releaseHandoffTargetFence(quint64 token,
                                                   bool priorMicrophone,
                                                   bool priorCamera,
                                                   bool cameraPermitted)
{
    if (token == 0 || token != m_handoffTargetToken
        || m_handoffFence != HandoffFence::Target
        || m_targetReleasePending || m_targetStopped) {
        return false;
    }
    const HandoffIntentState effective = effectiveHandoffTargetIntent(
        priorMicrophone, priorCamera, cameraPermitted);
    if (!m_targetTransportReady || m_state == State::Reconnecting) {
        m_targetPendingIntent = effective;
        m_targetPendingPriorMicrophone = priorMicrophone;
        m_targetPendingPriorCamera = priorCamera;
        m_targetPendingCameraPermitted = cameraPermitted;
        m_targetReleasePending = true;
        return true;
    }
    applyHandoffTargetRelease(effective);
    return true;
}

bool SfuCallController::stopHandoffTargetPublishing(quint64 token)
{
    if (token == 0 || token != m_handoffTargetToken)
        return false;
    m_targetReleasePending = false;
    m_targetPendingIntent = {};
    m_targetPendingPriorMicrophone = false;
    m_targetPendingPriorCamera = false;
    m_targetPendingCameraPermitted = false;
    m_targetStopped = true;
    m_micMuted = true;
    m_cameraOn = false;
    stopLocalPublishingForHandoff();
    Q_EMIT mediaStateChanged();
    return true;
}

void SfuCallController::completeHandoffTargetJoin(quint64 token)
{
    if (token == 0 || token != m_handoffTargetToken
        || m_handoffFence == HandoffFence::Target) {
        return;
    }
    m_handoffTargetToken = 0;
    m_targetLocalIntent = {};
    m_targetPendingIntent = {};
    m_targetPendingPriorMicrophone = false;
    m_targetPendingPriorCamera = false;
    m_targetPendingCameraPermitted = false;
    m_targetReleasePending = false;
    m_targetStopped = false;
#ifdef HAVE_LIGHTNING_WEBRTC
    if (m_audioCid.isEmpty() && sfuSessionLive())
        publishTracks();
#endif
}

void SfuCallController::failHandoffTargetJoin(quint64 token)
{
    if (token == 0 || token != m_handoffTargetToken)
        return;
    const quint64 captured = token;
    // Invalidate without clearing the fence: signal handlers reached while
    // stopping must still be fenced until teardown clears it.
    m_handoffTargetToken = 0;
    m_targetLocalIntent = {};
    m_targetPendingIntent = {};
    m_targetPendingPriorMicrophone = false;
    m_targetPendingPriorCamera = false;
    m_targetPendingCameraPermitted = false;
    m_targetReleasePending = false;
    m_targetStopped = false;
    m_targetTransportReady = false;
    m_handoffFence = HandoffFence::Target;
    m_micMuted = true;
    m_cameraOn = false;
    stopLocalPublishingForHandoff();
    Q_EMIT mediaStateChanged();
    Q_EMIT handoffTargetCancelRequested(captured);
    teardown(State::Failed,
             tr("The move to this device couldn't finish."));
    Q_EMIT callFailed(m_lastError);
}

void SfuCallController::setHandoffTrustResolver(
    std::function<bool(const QString &deviceId)> resolver)
{
    m_handoffTrustResolver = std::move(resolver);
}

bool SfuCallController::handoffTrusted(const QString &deviceId) const
{
    return !deviceId.isEmpty() && m_handoffTrustResolver
        && m_handoffTrustResolver(deviceId);
}

void SfuCallController::resetHandoffStateMachines()
{
    if (m_handoffPreserveForJoin)
        return;
    if (!m_handoffBoundId.isEmpty() && m_client)
        m_client->callHandoffFinish(m_handoffBoundId);
    m_handoffBoundId.clear();
    m_handoffSends.clear();
    m_handoffSource.reset();
    m_handoffTarget.reset();
    m_handoffSourceDoneIds.clear();
    m_handoffUiFailed = false;
    m_handoffFailedReason.clear();
    m_handoffUiJoinAnyway = false;
    m_handoffJoinAnywayRoom.clear();
    m_handoffUiRole.clear();
    m_handoffReverseJoin = false;
    m_handoffReverseOperation = false;
    m_handoffTargetRoomId.clear();
    m_handoffTargetPeerDevice.clear();
    m_handoffSourcePeerDevice.clear();
    m_handoffTickTimer.stop();
    refreshHandoffUiState();
}

void SfuCallController::refreshHandoffUiState()
{
    using SourceState = lightning::calls::CallHandoffSource::State;
    using TargetState = lightning::calls::CallHandoffTarget::State;
    QString state = QStringLiteral("idle");
    QString role = m_handoffUiRole;
    bool timerWanted = false;
    if (m_handoffTarget) {
        role = QStringLiteral("target");
        switch (m_handoffTarget->state()) {
        case TargetState::Idle:
            break;
        case TargetState::JoiningMuted:
            state = QStringLiteral("joining");
            timerWanted = true;
            break;
        case TargetState::WaitingForReady:
            state = QStringLiteral("waiting");
            timerWanted = true;
            break;
        case TargetState::Activating:
            state = QStringLiteral("moving");
            timerWanted = true;
            break;
        case TargetState::Active:
            state = QStringLiteral("moved");
            break;
        case TargetState::Failed:
            state = QStringLiteral("failed");
            break;
        }
        if (m_handoffTarget->state() != TargetState::JoiningMuted)
            m_handoffReverseJoin = false;
    } else if (m_handoffSource) {
        role = QStringLiteral("source");
        switch (m_handoffSource->state()) {
        case SourceState::Idle:
            break;
        case SourceState::Quiescing:
            state = QStringLiteral("moving");
            timerWanted = true;
            break;
        case SourceState::Paused:
            state = QStringLiteral("paused");
            timerWanted = true;
            break;
        case SourceState::Closed:
            break;
        }
    }
    if (state == QLatin1String("idle") && m_handoffUiFailed)
        state = QStringLiteral("failed");
    const QString reason = state == QLatin1String("failed")
        ? (m_handoffFailedReason.isEmpty() ? QStringLiteral("failed")
                                           : m_handoffFailedReason)
        : QString();
    const bool joinAnyway = state == QLatin1String("failed")
        && !m_handoffJoinAnywayRoom.isEmpty() && !active()
        && (reason == QLatin1String("expired")
            || reason == QLatin1String("quiescence_timeout")
            || reason == QLatin1String("activation_timeout"));
    if (timerWanted && !m_handoffTickTimer.isActive())
        m_handoffTickTimer.start();
    if (!timerWanted && m_handoffTickTimer.isActive())
        m_handoffTickTimer.stop();
    if (state != m_handoffUiState || reason != m_handoffUiReason
        || role != m_handoffUiRole || joinAnyway != m_handoffUiJoinAnyway
        || m_handoffJoinAnywayRoom != m_handoffUiRoom) {
        m_handoffUiState = state;
        m_handoffUiReason = reason;
        m_handoffUiRole = role;
        m_handoffUiJoinAnyway = joinAnyway;
        m_handoffUiRoom = m_handoffJoinAnywayRoom;
        Q_EMIT handoffStateChanged();
    }
}

void SfuCallController::pumpHandoffCommands()
{
    if (m_handoffDraining)
        return;
    m_handoffDraining = true;
    for (int round = 0; round < 32; ++round) {
        bool any = false;
        if (m_handoffSource) {
            const auto commands = m_handoffSource->takeCommands();
            any = any || !commands.isEmpty();
            for (const auto &command : commands)
                executeHandoffCommand(command, false);
        }
        if (m_handoffTarget) {
            const auto commands = m_handoffTarget->takeCommands();
            any = any || !commands.isEmpty();
            for (const auto &command : commands)
                executeHandoffCommand(command, true);
        }
        if (!any)
            break;
    }
    m_handoffDraining = false;
    refreshHandoffUiState();
}

void SfuCallController::executeHandoffCommand(
    const lightning::calls::HandoffCommand &command, bool targetRole)
{
    using lightning::calls::HandoffCommandType;
    switch (command.type) {
    case HandoffCommandType::AcquirePublishingFence:
        if (targetRole) {
            if (!handoffTargetFenceHeld()) {
                const quint64 token = beginHandoffTargetJoin(
                    m_handoffLocalMicrophone, m_handoffLocalCamera);
                if (token == 0 && m_handoffTarget)
                    m_handoffTarget->membershipFailed();
            }
        } else if (!pauseForHandoff()) {
            qCInfo(lcSfuCall) << "handoff source fence could not be acquired";
        }
        break;
    case HandoffCommandType::StopPublishing:
        if (targetRole)
            stopHandoffTargetPublishing(handoffTargetToken());
        else
            pauseForHandoff();
        break;
    case HandoffCommandType::CommitPublishingFence:
        commitHandoffPause();
        break;
    case HandoffCommandType::SetPublishing:
        releaseHandoffTargetFence(handoffTargetToken(),
                                  command.intent.microphone,
                                  command.intent.camera,
                                  command.intent.camera);
        maybeConfirmHandoffPublishing();
        break;
    case HandoffCommandType::RestorePublishing:
        restoreHandoffPublishing();
        if (!targetRole && !command.key.handoffId.isEmpty()) {
            m_handoffSourceDoneIds.insert(command.key.handoffId);
            if (m_client && m_handoffBoundId == command.key.handoffId) {
                m_client->callHandoffFinish(m_handoffBoundId);
                m_handoffBoundId.clear();
            }
        }
        if (!m_handoffUiFailed) {
            m_handoffUiFailed = true;
            m_handoffFailedReason = QStringLiteral("failed");
        }
        break;
    case HandoffCommandType::JoinTemporaryMembership: {
        const QString room = command.key.roomId.isEmpty()
            ? m_handoffTargetRoomId
            : command.key.roomId;
        if (m_handoffReverseJoin) {
            feedHandoffMembershipJoined();
            break;
        }
        bool joined = false;
        if (m_handoffJoinForTest) {
            joined = m_handoffJoinForTest(room, m_handoffLocalMicrophone,
                                          m_handoffLocalCamera);
        } else {
            m_handoffPreserveForJoin = true;
            joined = joinForHandoff(room, m_handoffLocalMicrophone,
                                    m_handoffLocalCamera);
            m_handoffPreserveForJoin = false;
        }
        if (!joined) {
            if (m_handoffTarget)
                m_handoffTarget->membershipFailed();
            break;
        }
        feedHandoffMembershipJoined();
        break;
    }
    case HandoffCommandType::LeaveTemporaryMembership:
        if (handoffTargetToken() != 0)
            stopHandoffTargetPublishing(handoffTargetToken());
        // A failed reverse move never leaves: the paused source membership
        // is this device's call, and the Fail that follows restores it.
        if (!m_handoffReverseOperation && active())
            leave();
        break;
    case HandoffCommandType::TeardownLocalMedia:
        if (!targetRole && !command.key.handoffId.isEmpty())
            m_handoffSourceDoneIds.insert(command.key.handoffId);
        resetHandoffStateMachines();
        if (active())
            leave();
        break;
    case HandoffCommandType::SendRequest:
    case HandoffCommandType::SendReady:
    case HandoffCommandType::SendCancel:
        sendHandoffCommand(command, targetRole);
        break;
    case HandoffCommandType::SendReject:
        sendHandoffCommand(command, targetRole);
        if (!targetRole && m_client
            && m_handoffBoundId == command.key.handoffId
            && (!m_handoffSource
                || m_handoffSource->activeHandoffId()
                    != command.key.handoffId)) {
            m_handoffSourceDoneIds.insert(command.key.handoffId);
            m_client->callHandoffFinish(m_handoffBoundId);
            m_handoffBoundId.clear();
        }
        break;
    case HandoffCommandType::SendComplete:
        sendHandoffCommand(command, targetRole);
        completeHandoffTargetJoin(handoffTargetToken());
        if (m_handoffReverseOperation) {
            m_handoffReverseOperation = false;
            m_handoffSource.reset();
        }
        break;
    case HandoffCommandType::Fail:
        if (targetRole && m_handoffReverseOperation) {
            restoreHandoffPausedFence();
        } else if (targetRole) {
            m_handoffUiFailed = true;
            m_handoffFailedReason = handoffReasonCategory(command.reason);
            m_handoffJoinAnywayRoom = command.key.roomId.isEmpty()
                ? m_handoffTargetRoomId
                : command.key.roomId;
        }
        break;
    }
}

void SfuCallController::sendHandoffCommand(
    const lightning::calls::HandoffCommand &command, bool targetRole)
{
    if (!m_client)
        return;
    CallHandoffCommand out;
    out.role = targetRole ? QStringLiteral("target") : QStringLiteral("source");
    out.handoffId = command.key.handoffId;
    out.roomId = command.key.roomId;
    out.slotId = command.key.slotId;
    out.sourceDevice = command.key.sourceDevice;
    out.targetDevice = command.key.targetDevice;
    out.sourceMember = handleFromHandoffMember(command.key.sourceMember);
    out.targetMember = handleFromHandoffMember(command.key.targetMember);
    out.op = handoffClientOp(command.op);
    out.sourceEpoch = command.sourceEpoch;
    out.reason = handoffClientReason(command.reason);
    out.microphone = command.intent.microphone;
    out.camera = command.intent.camera;
    if (targetRole && out.op == CallHandoffOp::Request) {
        out.microphone = m_handoffLocalMicrophone;
        out.camera = m_handoffLocalCamera;
    }
    if (m_handoffBoundId != out.handoffId) {
        const QString activeId = targetRole
            ? (m_handoffTarget ? m_handoffTarget->activeHandoffId() : QString())
            : (m_handoffSource ? m_handoffSource->activeHandoffId() : QString());
        const bool competingReject =
            !targetRole
            && command.type == lightning::calls::HandoffCommandType::SendReject
            && m_handoffSourceDoneIds.contains(activeId);
        if (!activeId.isEmpty() && activeId != out.handoffId
            && !competingReject) {
            qCInfo(lcSfuCall) << "handoff send skipped for a competing operation";
            return;
        }
        if (!m_client->callHandoffBegin(out)) {
            qCWarning(lcSfuCall) << "call handoff binding refused";
            return;
        }
        m_handoffBoundId = out.handoffId;
    }
    const quint64 opId = m_client->callHandoffSend(out);
    if (opId == 0) {
        if (targetRole && out.op == CallHandoffOp::Complete && m_handoffTarget)
            m_handoffTarget->transportLost();
        return;
    }
    HandoffSendRecord record;
    record.handoffId = out.handoffId;
    record.op = static_cast<int>(out.op);
    record.targetRole = targetRole;
    m_handoffSends.insert(opId, record);
}

void SfuCallController::tickHandoff()
{
    if (m_handoffDraining)
        return;
    using SourceState = lightning::calls::CallHandoffSource::State;
    using TargetState = lightning::calls::CallHandoffTarget::State;
    bool pumped = false;
    if (m_handoffSource && !m_handoffReverseOperation
        && (m_handoffSource->state() == SourceState::Quiescing
            || m_handoffSource->state() == SourceState::Paused)) {
        if (!m_handoffSourcePeerDevice.isEmpty()
            && !handoffTrusted(m_handoffSourcePeerDevice))
            m_handoffSource->trustChanged();
        else
            m_handoffSource->tick();
        pumped = true;
    }
    if (m_handoffTarget
        && (m_handoffTarget->state() == TargetState::JoiningMuted
            || m_handoffTarget->state() == TargetState::WaitingForReady
            || m_handoffTarget->state() == TargetState::Activating)) {
        if (!m_handoffTargetPeerDevice.isEmpty()
            && !handoffTrusted(m_handoffTargetPeerDevice))
            m_handoffTarget->trustChanged();
        else
            m_handoffTarget->tick();
        pumped = true;
    }
    if (pumped)
        pumpHandoffCommands();
    else
        refreshHandoffUiState();
    if (m_handoffSource && m_handoffSource->tombstoned()
        && m_handoffSource->state() == SourceState::Paused && m_client
        && !m_handoffBoundId.isEmpty()
        && m_handoffBoundId == m_handoffSource->activeHandoffId()) {
        m_handoffSourceDoneIds.insert(m_handoffBoundId);
        m_client->callHandoffFinish(m_handoffBoundId);
        m_handoffBoundId.clear();
    }
}

void SfuCallController::restoreHandoffPausedFence()
{
    const QString reverseId = m_handoffTarget
        ? m_handoffTarget->activeHandoffId()
        : QString();
    m_handoffTarget.reset();
    m_handoffReverseOperation = false;
    m_handoffReverseJoin = false;
    clearHandoffTargetJoin();
    stopLocalPublishingForHandoff();
    if (m_handoffSource
        && m_handoffSource->state()
            == lightning::calls::CallHandoffSource::State::Paused) {
        m_handoffFence = HandoffFence::Paused;
        m_handoffReadyMayHaveBeenSent = true;
        m_handoffQuiesced = true;
        m_micMuted = true;
        m_cameraOn = false;
    }
    if (!reverseId.isEmpty() && m_handoffBoundId == reverseId && m_client) {
        m_client->callHandoffFinish(reverseId);
        m_handoffBoundId.clear();
    }
    m_handoffUiFailed = false;
    m_handoffFailedReason.clear();
    Q_EMIT mediaStateChanged();
}

void SfuCallController::maybeConfirmHandoffPublishing()
{
    if (m_handoffTarget
        && m_handoffTarget->state()
            == lightning::calls::CallHandoffTarget::State::Activating
        && !handoffTargetFenceHeld())
        m_handoffTarget->publishingConfirmed();
}

bool SfuCallController::feedHandoffMembershipJoined()
{
    if (!m_handoffTarget
        || m_handoffTarget->state()
            != lightning::calls::CallHandoffTarget::State::JoiningMuted)
        return false;
    lightning::calls::HandoffMember member;
    bool have = false;
    if (m_rtc) {
        const QVariantMap row = m_rtc->ownMembership(m_handoffTargetRoomId);
        if (!row.isEmpty()) {
            member = handoffMemberFromVariant(row);
            have = member.valid();
        }
    }
    if (!have && !m_handoffOwnMemberForTest.isEmpty()) {
        member = handoffMemberFromVariant(m_handoffOwnMemberForTest);
        have = member.valid();
    }
    if (!have && m_handoffReverseJoin && m_handoffOwnMember.valid()) {
        member = m_handoffOwnMember;
        have = true;
    }
    if (!have)
        return false;
    m_handoffTarget->membershipJoined(member);
    return true;
}

bool SfuCallController::ensureHandoffSource(const CallHandoffControl &control)
{
    if (m_handoffSource
        && m_handoffSource->state()
            != lightning::calls::CallHandoffSource::State::Idle)
        return true;
    if (m_handoffSource
        && m_handoffSourceDoneIds.contains(control.handoffId))
        return true;
    if (!active() || !m_client)
        return false;
    const QString localDevice = m_client->currentDeviceId();
    if (localDevice.isEmpty())
        return false;
    lightning::calls::HandoffMember localMember;
    bool have = false;
    if (m_rtc) {
        const QVariantMap row = m_rtc->ownMembership(m_roomId);
        if (!row.isEmpty()) {
            localMember = handoffMemberFromVariant(row);
            have = localMember.valid();
        }
    }
    if (!have) {
        localMember = handoffMemberFromHandle(control.sourceMember);
        have = localMember.valid();
    }
    if (!have)
        return false;
    lightning::calls::HandoffSourceConfig config;
    config.accountGeneration = m_client->sessionGeneration();
    config.callGeneration = m_callGeneration;
    config.roomId = m_roomId;
    config.slotId = handoffSlotForProtocol(localMember.protocol);
    config.localDevice = localDevice;
    config.localMember = localMember;
    config.localIntent.microphone = !m_micMuted;
    config.localIntent.camera = m_cameraOn;
    config.clock = m_handoffClockForTest;
    config.isTrusted = [this](const QString &deviceId) {
        return handoffTrusted(deviceId);
    };
    m_handoffSourceAccountGen = config.accountGeneration;
    m_handoffSourceCallGen = config.callGeneration;
    m_handoffOwnMember = localMember;
    m_handoffSourcePeerDevice = control.targetDevice;
    m_handoffSourcePeerMember = handoffMemberFromHandle(control.targetMember);
    m_handoffSource.emplace(config);
    if (m_handoffBoundId != control.handoffId) {
        CallHandoffCommand begin;
        begin.role = QStringLiteral("source");
        begin.handoffId = control.handoffId;
        begin.roomId = control.roomId;
        begin.slotId = control.slotId;
        begin.sourceDevice = control.sourceDevice;
        begin.targetDevice = control.targetDevice;
        begin.sourceMember = handleFromHandoffMember(localMember);
        begin.targetMember = handleFromHandoffMember(m_handoffSourcePeerMember);
        begin.op = CallHandoffOp::Request;
        if (!m_client->callHandoffBegin(begin))
            return false;
        m_handoffBoundId = control.handoffId;
    }
    if (m_handoffUiRole != QLatin1String("target"))
        m_handoffUiRole = QStringLiteral("source");
    if (!m_handoffTickTimer.isActive())
        m_handoffTickTimer.start();
    return true;
}

void SfuCallController::onHandoffControl(const CallHandoffControl &control)
{
    using lightning::calls::HandoffEnvelope;
    using lightning::calls::HandoffIntent;
    HandoffEnvelope envelope;
    envelope.version = lightning::calls::kHandoffWireVersion;
    envelope.op = handoffStateMachineOp(control.op);
    envelope.handoffId = control.handoffId;
    envelope.roomId = control.roomId;
    envelope.slotId = control.slotId;
    envelope.sourceDevice = control.sourceDevice;
    envelope.targetDevice = control.targetDevice;
    envelope.sourceMember = handoffMemberFromHandle(control.sourceMember);
    envelope.targetMember = handoffMemberFromHandle(control.targetMember);
    envelope.sourceEpoch = control.sourceEpoch;
    envelope.previousIntent = HandoffIntent{control.microphone,
                                            control.camera, false};
    envelope.reason = handoffStateMachineReason(control.reason);
    // Generations are per-device counters, so the local stamps are the fence
    // here; the operation tuple (ids, members, devices) binds the peer.
    envelope.authenticatedRecipient = m_client ? m_client->currentDeviceId()
                                               : QString();
    switch (control.op) {
    case CallHandoffOp::Request:
        envelope.authenticatedSender = control.targetDevice;
        if (ensureHandoffSource(control)) {
            envelope.accountGeneration = m_handoffSourceAccountGen;
            envelope.callGeneration = m_handoffSourceCallGen;
            m_handoffSource->receive(envelope);
            pumpHandoffCommands();
        }
        break;
    case CallHandoffOp::Complete:
        envelope.authenticatedSender = control.targetDevice;
        if (m_handoffSource) {
            envelope.accountGeneration = m_handoffSourceAccountGen;
            envelope.callGeneration = m_handoffSourceCallGen;
            m_handoffSource->receive(envelope);
            pumpHandoffCommands();
        }
        break;
    case CallHandoffOp::Ready:
    case CallHandoffOp::Reject:
        envelope.authenticatedSender = control.sourceDevice;
        if (m_handoffTarget) {
            envelope.accountGeneration = m_handoffTargetAccountGen;
            envelope.callGeneration = m_handoffTargetCallGen;
            m_handoffTarget->receive(envelope);
            pumpHandoffCommands();
        }
        break;
    case CallHandoffOp::Cancel: {
        envelope.authenticatedSender = control.sourceDevice;
        const bool pausedCancel =
            m_handoffSource
            && m_handoffSource->state()
                == lightning::calls::CallHandoffSource::State::Paused
            && m_handoffSource->activeHandoffId() == control.handoffId
            && control.roomId == m_roomId
            && m_handoffBoundId == control.handoffId && m_client;
        if (m_handoffTarget) {
            envelope.accountGeneration = m_handoffTargetAccountGen;
            envelope.callGeneration = m_handoffTargetCallGen;
            m_handoffTarget->receive(envelope);
        }
        if (m_handoffSource) {
            envelope.accountGeneration = m_handoffSourceAccountGen;
            envelope.callGeneration = m_handoffSourceCallGen;
            m_handoffSource->receive(envelope);
        }
        pumpHandoffCommands();
        if (pausedCancel) {
            m_handoffSourceDoneIds.insert(control.handoffId);
            m_client->callHandoffFinish(control.handoffId);
            m_handoffBoundId.clear();
        }
        break;
    }
    }
}

void SfuCallController::onHandoffOutcome(const CallHandoffOutcome &outcome)
{
    const auto it = m_handoffSends.find(outcome.opId);
    if (it == m_handoffSends.end())
        return;
    const HandoffSendRecord record = it.value();
    m_handoffSends.erase(it);
    if (record.targetRole
        && record.op == static_cast<int>(CallHandoffOp::Complete)
        && m_handoffTarget) {
        if (outcome.ok)
            m_handoffTarget->completeDelivered();
        else
            m_handoffTarget->transportLost();
        pumpHandoffCommands();
    }
}

bool SfuCallController::moveCallHere(const QString &roomId,
                                     const QString &sourceDevice,
                                     bool microphone, bool camera)
{
    if (roomId.isEmpty() || sourceDevice.isEmpty() || !m_client || !m_rtc
        || active())
        return false;
    using TargetState = lightning::calls::CallHandoffTarget::State;
    if (m_handoffTarget) {
        const TargetState state = m_handoffTarget->state();
        if (state == TargetState::JoiningMuted
            || state == TargetState::WaitingForReady
            || state == TargetState::Activating)
            return false;
    }
    const QString localDevice = m_client->currentDeviceId();
    if (localDevice.isEmpty())
        return false;
    lightning::calls::HandoffMember sourceMember;
    bool found = false;
    for (const QVariant &rowValue : m_rtc->ownOtherDeviceCandidates(roomId)) {
        const QVariantMap row = rowValue.toMap();
        if (row.value(QStringLiteral("deviceId")).toString() != sourceDevice)
            continue;
        const auto candidate = handoffMemberFromVariant(row);
        if (candidate.valid()
            && (!found || candidate.joinedAtMs > sourceMember.joinedAtMs)) {
            sourceMember = candidate;
            found = true;
        }
    }
    if (!found)
        return false;
    m_handoffLocalMicrophone = microphone;
    m_handoffLocalCamera = camera;
    m_handoffReverseJoin = false;
    m_handoffReverseOperation = false;
    m_handoffUiFailed = false;
    m_handoffFailedReason.clear();
    m_handoffUiJoinAnyway = false;
    m_handoffJoinAnywayRoom.clear();
    m_handoffSends.clear();
    lightning::calls::HandoffTargetConfig config;
    config.accountGeneration = m_client->sessionGeneration();
    config.callGeneration = m_callGeneration;
    config.roomId = roomId;
    config.slotId = handoffSlotForProtocol(sourceMember.protocol);
    config.localDevice = localDevice;
    config.allowedIntent.microphone = microphone;
    config.allowedIntent.camera = camera;
    config.clock = m_handoffClockForTest;
    config.isTrusted = [this](const QString &deviceId) {
        return handoffTrusted(deviceId);
    };
    m_handoffTargetAccountGen = config.accountGeneration;
    m_handoffTargetCallGen = config.callGeneration;
    m_handoffTargetRoomId = roomId;
    m_handoffTargetPeerDevice = sourceDevice;
    m_handoffUiRole = QStringLiteral("target");
    m_handoffTarget.emplace(config);
    m_handoffTarget->beginMove(sourceDevice, sourceMember);
    if (!m_handoffTickTimer.isActive())
        m_handoffTickTimer.start();
    pumpHandoffCommands();
    if (!m_handoffTarget)
        return false;
    const TargetState state = m_handoffTarget->state();
    return state == TargetState::JoiningMuted
        || state == TargetState::WaitingForReady
        || state == TargetState::Activating;
}

bool SfuCallController::moveCallBackHere(bool microphone, bool camera)
{
    using SourceState = lightning::calls::CallHandoffSource::State;
    using TargetState = lightning::calls::CallHandoffTarget::State;
    if (!m_handoffSource
        || m_handoffSource->state() != SourceState::Paused || !m_client)
        return false;
    if (m_handoffTarget) {
        const TargetState state = m_handoffTarget->state();
        if (state == TargetState::JoiningMuted
            || state == TargetState::WaitingForReady
            || state == TargetState::Activating)
            return false;
    }
    const QString peerDevice = m_handoffSourcePeerDevice;
    const lightning::calls::HandoffMember peerMember =
        m_handoffSourcePeerMember;
    const QString localDevice = m_client->currentDeviceId();
    if (peerDevice.isEmpty() || !peerMember.valid() || localDevice.isEmpty())
        return false;
    m_handoffLocalMicrophone = microphone;
    m_handoffLocalCamera = camera;
    m_handoffReverseJoin = true;
    m_handoffReverseOperation = true;
    m_handoffUiFailed = false;
    m_handoffFailedReason.clear();
    m_handoffSends.clear();
    lightning::calls::HandoffTargetConfig config;
    config.accountGeneration = m_client->sessionGeneration();
    config.callGeneration = m_callGeneration;
    config.roomId = m_roomId;
    config.slotId = handoffSlotForProtocol(peerMember.protocol);
    config.localDevice = localDevice;
    config.allowedIntent.microphone = microphone;
    config.allowedIntent.camera = camera;
    config.clock = m_handoffClockForTest;
    config.isTrusted = [this](const QString &deviceId) {
        return handoffTrusted(deviceId);
    };
    m_handoffTargetAccountGen = config.accountGeneration;
    m_handoffTargetCallGen = config.callGeneration;
    m_handoffTargetRoomId = m_roomId;
    m_handoffTargetPeerDevice = peerDevice;
    m_handoffUiRole = QStringLiteral("target");
    m_handoffTarget.emplace(config);
    m_handoffTarget->beginMove(peerDevice, peerMember);
    pumpHandoffCommands();
    if (!m_handoffTarget)
        return false;
    const TargetState state = m_handoffTarget->state();
    return state == TargetState::JoiningMuted
        || state == TargetState::WaitingForReady
        || state == TargetState::Activating;
}

void SfuCallController::cancelHandoff()
{
    if (!m_handoffTarget)
        return;
    using TargetState = lightning::calls::CallHandoffTarget::State;
    const TargetState state = m_handoffTarget->state();
    if (state == TargetState::JoiningMuted
        || state == TargetState::WaitingForReady
        || state == TargetState::Activating) {
        m_handoffTarget->userCancel();
        pumpHandoffCommands();
    }
}

void SfuCallController::joinHereAnyway()
{
    if (!m_handoffUiJoinAnyway || m_handoffJoinAnywayRoom.isEmpty())
        return;
    const QString room = m_handoffJoinAnywayRoom;
    resetHandoffStateMachines();
    const quint64 token = beginHandoffTargetJoin(false, false);
    if (token == 0)
        return;
    bool joined = false;
    if (m_handoffJoinForTest)
        joined = m_handoffJoinForTest(room, false, false);
    else
        joined = joinForHandoff(room, false, false);
    if (!joined) {
        failHandoffTargetJoin(token);
        return;
    }
    releaseHandoffTargetFence(token, false, false, false);
    completeHandoffTargetJoin(token);
    refreshHandoffUiState();
}

void SfuCallController::dismissHandoff()
{
    if (m_handoffTarget
        && m_handoffTarget->state()
            == lightning::calls::CallHandoffTarget::State::Failed)
        m_handoffTarget->resetForRestart();
    m_handoffUiFailed = false;
    m_handoffFailedReason.clear();
    m_handoffUiJoinAnyway = false;
    m_handoffJoinAnywayRoom.clear();
    refreshHandoffUiState();
}

void SfuCallController::stopScreenShare()
{
#ifdef HAVE_LIGHTNING_WEBRTC
    withdrawNotice(std::exchange(m_shareNotice, {}));
    if (screenShareStarting()) {
        qCInfo(lcSfuCall) << "screen share start cancelled";
        m_screenShareSourceLabel.clear();
        m_portal->cancel();
        Q_EMIT mediaStateChanged();
        return;
    }
    if (!m_screenSharing || m_engine.isNull()) {
        qCInfo(lcSfuCall) << "screen share stop: nothing is being shared";
        m_screenShareSourceLabel.clear();
        Q_EMIT mediaStateChanged();
        return;
    }
    unpublishTrack(m_screenCid);
    if (!m_shareAudioCid.isEmpty()) {
        unpublishTrack(m_shareAudioCid);
        m_shareAudioCid.clear();
    }
    m_screenSharing = false;
    m_screenShareSourceLabel.clear();
    clearScreenSharePaused();
    shareAudioShareEnded();
    if (m_portal)
        m_portal->cancel();
    clearLocalVideoSurface(SfuMediaEngine::localScreenStreamId());
    applyVideoState();
    Q_EMIT mediaStateChanged();
    Q_EMIT shareAudioStatusChanged();
#endif
}

void SfuCallController::clearLocalVideoSurface(const QString &streamId)
{
#ifdef HAVE_LIGHTNING_WEBRTC
    if (!m_videoRouter || streamId.isEmpty())
        return;
    m_videoRouter->deliverFrame(streamId, QVideoFrame());
#else
    Q_UNUSED(streamId);
#endif
}

QVariantMap SfuCallController::ownParticipantRow() const
{
    for (const QVariant &row : m_participants) {
        const QVariantMap participant = row.toMap();
        if (participant.value(QStringLiteral("identity")).toString()
            == m_ownIdentity) {
            return participant;
        }
    }
    return {};
}

void SfuCallController::syncMicMuteToSfu()
{
    if (!m_client || !active())
        return;
    const bool muted = m_micMuted || handoffPauseActive();
    const QVariantMap own = ownParticipantRow();
    if (own.isEmpty())
        return;
    for (const QVariant &t : own.value(QStringLiteral("tracks")).toList()) {
        const QVariantMap track = t.toMap();
        if (track.value(QStringLiteral("source")).toString()
            != QLatin1String("microphone")) {
            continue;
        }
        const QString sid = track.value(QStringLiteral("sid")).toString();
        if (sid.isEmpty())
            return;
        if (track.value(QStringLiteral("muted")).toBool() == muted)
            return;
        m_client->sfuMuteTrackFor(m_sfuGeneration, 0, sid, muted);
        return;
    }
}

void SfuCallController::muteOwnTrackIfLive(const QString &source)
{
    if (!m_client || !active() || source.isEmpty())
        return;
    const QVariantMap own = ownParticipantRow();
    if (own.isEmpty())
        return;
    for (const QVariant &t : own.value(QStringLiteral("tracks")).toList()) {
        const QVariantMap track = t.toMap();
        if (track.value(QStringLiteral("source")).toString() != source)
            continue;
        if (track.value(QStringLiteral("muted")).toBool())
            continue;
        const QString sid = track.value(QStringLiteral("sid")).toString();
        if (sid.isEmpty())
            continue;
        m_client->sfuMuteTrackFor(m_sfuGeneration, 0, sid, true);
    }
}

void SfuCallController::applyVideoState()
{
    if (!m_cameraOn)
        muteOwnTrackIfLive(QStringLiteral("camera"));
    if (!m_screenSharing)
        muteOwnTrackIfLive(QStringLiteral("screen_share"));
}

void SfuCallController::unpublishTrack(QString &cid)
{
    if (m_releaseCameraPortalOnUnpublishForTest && !cid.isEmpty()
        && m_engine.isNull()) {
        const QString released = cid;
        onCameraPortalReleased(released);
    }
#ifdef HAVE_LIGHTNING_WEBRTC
    if (cid.isEmpty() || m_engine.isNull())
        return;
    m_engine->unpublish(cid);
    m_publishedTrackIds.removeAll(cid);
    cid.clear();
#else
    Q_UNUSED(cid);
#endif
}

void SfuCallController::setHandRaised(bool raised)
{
    if (m_handRaised == raised)
        return;

    if (m_client && !m_roomId.isEmpty()) {
        QString membership;
        if (m_rtc)
            membership = m_rtc->ownMembershipEventId(m_roomId);
        if (membership.isEmpty())
            membership = m_membershipEventId;
        const quint64 op = m_client->rtcSetHandRaised(
            m_roomId, membership, m_handReactionId, raised);
        if (op != 0)
            m_handOp = op;
    }

    m_handRaised = raised;
    if (m_participantModel && !m_ownIdentity.isEmpty())
        m_participantModel->setHandRaised(m_ownIdentity, m_handRaised);
    if (!raised)
        m_handReactionId.clear();
    Q_EMIT mediaStateChanged();
}

void SfuCallController::onHandResult(quint64 opId, bool ok, bool raised,
                                     const QString &category,
                                     const QString &eventId)
{
    if (opId == 0 || opId != m_handOp)
        return;
    m_handOp = 0;
    if (ok) {
        if (raised)
            m_handReactionId = eventId;
        return;
    }
    qCWarning(lcSfuCall) << "raised hand not applied raised=" << raised
                         << "category=" << category;
    m_handRaised = !raised;
    if (m_participantModel && !m_ownIdentity.isEmpty())
        m_participantModel->setHandRaised(m_ownIdentity, m_handRaised);
    Q_EMIT mediaStateChanged();
}

void SfuCallController::onHandChanged(const QString &roomId,
                                      const QString &sender,
                                      const QString &membershipEventId,
                                      const QString &reactionEventId,
                                      bool raised)
{
    if (roomId != m_roomId || m_roomId.isEmpty() || !m_participantModel)
        return;

    if (!raised) {
        m_pendingAnnotations.remove(reactionEventId);
        const QString identity = m_handReactions.take(reactionEventId);
        if (identity.isEmpty())
            return;
        m_participantModel->setHandRaised(identity, false);
        if (identity == m_ownIdentity) {
            m_handReactionId.clear();
            if (m_handRaised) {
                m_handRaised = false;
                Q_EMIT mediaStateChanged();
            }
        }
        return;
    }

    if (!m_rtc)
        return;
    const QString identity =
        m_rtc->identityForMembership(roomId, membershipEventId, sender);
    if (identity.isEmpty()) {
        if (!m_rtc->knowsMembership(roomId, membershipEventId)
            && m_pendingAnnotations.size() < kMaxPendingAnnotations) {
            m_pendingAnnotations.insert(
                reactionEventId,
                PendingAnnotation{sender, membershipEventId, QString(),
                                  QDateTime::currentMSecsSinceEpoch()});
        }
        return;
    }
    applyRaisedHand(reactionEventId, identity);
}

void SfuCallController::applyRaisedHand(const QString &reactionEventId,
                                        const QString &identity)
{
    if (!m_participantModel || reactionEventId.isEmpty()
        || identity.isEmpty()) {
        return;
    }
    m_handReactions.insert(reactionEventId, identity);
    m_participantModel->setHandRaised(identity, true);
    if (identity != m_ownIdentity)
        return;
    m_handReactionId = reactionEventId;
    if (!m_handRaised) {
        m_handRaised = true;
        Q_EMIT mediaStateChanged();
    }
}

void SfuCallController::retryPendingAnnotations()
{
    if (m_pendingAnnotations.isEmpty() || !m_rtc || m_roomId.isEmpty())
        return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    for (auto it = m_pendingAnnotations.begin();
         it != m_pendingAnnotations.end();) {
        if (!it->emoji.isEmpty()
            && now - it->receivedAtMs > m_reactionWindowMs) {
            it = m_pendingAnnotations.erase(it);
            continue;
        }
        const QString identity = m_rtc->identityForMembership(
            m_roomId, it->membershipEventId, it->sender);
        if (identity.isEmpty()) {
            if (m_rtc->knowsMembership(m_roomId, it->membershipEventId))
                it = m_pendingAnnotations.erase(it);
            else
                ++it;
            continue;
        }
        if (it->emoji.isEmpty())
            applyRaisedHand(it.key(), identity);
        else
            applyCallReaction(identity, it->emoji);
        it = m_pendingAnnotations.erase(it);
    }
}

bool SfuCallController::finishHandsRead(quint64 opId, const QString &roomId)
{
    if (opId == 0 || opId != m_handsReadOp || roomId != m_roomId
        || m_roomId.isEmpty())
        return false;
    m_handsReadOp = 0;
    return true;
}

void SfuCallController::onHandsReadFailed(quint64 opId, const QString &roomId,
                                          const QString &category)
{
    if (finishHandsRead(opId, roomId))
        qCInfo(lcSfuCall) << "raised-hand read ended without a typed answer"
                         << "category=" << category;
}

void SfuCallController::onHandsReceived(quint64 opId, const QString &roomId,
                                        const QVariantList &hands)
{
    if (!finishHandsRead(opId, roomId) || !m_participantModel)
        return;
    for (const QVariant &value : hands) {
        const QVariantMap hand = value.toMap();
        const QString identity =
            hand.value(QStringLiteral("rtcIdentity")).toString();
        const QString reactionId =
            hand.value(QStringLiteral("reactionEventId")).toString();
        if (identity.isEmpty() || reactionId.isEmpty())
            continue;
        m_pendingAnnotations.remove(reactionId);
        applyRaisedHand(reactionId, identity);
    }
}

void SfuCallController::toggleHandRaised() { setHandRaised(!m_handRaised); }

void SfuCallController::sendCallReaction(const QString &emoji,
                                         const QString &name)
{
    if (emoji.isEmpty() || emoji.toUtf8().size() > 64
        || emoji.contains(QChar(0xFFFD))
        || (emoji.at(0).isLetter() && emoji.at(0).unicode() != 0x2139)
        || emoji.at(0).isSpace()
        || (emoji.at(0).isDigit() && !emoji.endsWith(QChar(0x20E3)))
        || (emoji.at(0).unicode() < 0x80
            && !emoji.endsWith(QChar(0x20E3))))
        return;
    QTextBoundaryFinder finder(QTextBoundaryFinder::Grapheme, emoji);
    if (finder.toNextBoundary() != emoji.size())
        return;
    if (!active() || m_roomId.isEmpty() || !m_client)
        return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (m_lastReactionSentMs != 0
        && now - m_lastReactionSentMs < m_reactionWindowMs) {
        return;
    }

    QString membership;
    if (m_rtc)
        membership = m_rtc->ownMembershipEventId(m_roomId);
    if (membership.isEmpty())
        membership = m_membershipEventId;
    if (membership.isEmpty()) {
        qCWarning(lcSfuCall)
            << "call reaction not sent: no membership event to reference";
        return;
    }

    const quint64 op =
        m_client->rtcSendCallReaction(m_roomId, membership, emoji, name);
    if (op == 0) {
        qCWarning(lcSfuCall) << "call reaction refused before sending";
        return;
    }
    m_reactionOp = op;
    m_lastReactionSentMs = now;
}

void SfuCallController::onRtcSendFinished(quint64 opId, bool ok,
                                          const QString &category,
                                          const QString &eventId)
{
    if (opId != 0 && opId == m_announceOp) {
        m_announceOp = 0;
        const QString pending = m_pendingDeclineTarget;
        m_pendingDeclineTarget.clear();
        if (ok)
            m_announceEventId = eventId;
        if (ok && !pending.isEmpty() && pending == eventId && active())
            endCallDeclinedIfAlone();
        return;
    }
    if (opId == 0 || opId != m_reactionOp)
        return;
    m_reactionOp = 0;
    if (ok)
        return;
    qCWarning(lcSfuCall) << "call reaction not sent category=" << category;
    m_lastReactionSentMs = 0;
}

void SfuCallController::onCallSignal(const CallSignal &signal)
{
    if (signal.kind != CallSignal::Kind::RtcDecline || signal.own
        || !active() || m_roomId.isEmpty() || signal.roomId != m_roomId
        || m_announcePeer.isEmpty() || signal.sender != m_announcePeer
        || signal.targetEventId.isEmpty())
        return;
    if (m_announceEventId.isEmpty()) {
        if (m_announceOp != 0)
            m_pendingDeclineTarget = signal.targetEventId;
        return;
    }
    if (signal.targetEventId != m_announceEventId)
        return;
    endCallDeclinedIfAlone();
}

void SfuCallController::endCallDeclinedIfAlone()
{
    if (m_participantModel) {
        for (int row = 0; row < m_participantModel->rowCount(); ++row) {
            if (!m_participantModel
                     ->data(m_participantModel->index(row),
                            CallParticipantModel::LocalRole)
                     .toBool())
                return;
        }
    }
    qCInfo(lcSfuCall) << "our ring was declined; leaving the call";
    teardown(State::Ended);
    Q_EMIT callFailed(tr("The call was declined."));
}

void SfuCallController::onCallReactionReceived(const QString &roomId,
                                               const QString &sender,
                                               const QString &membershipEventId,
                                               const QString &emoji)
{
    if (roomId != m_roomId || m_roomId.isEmpty() || !m_participantModel)
        return;
    if (emoji.isEmpty() || !m_rtc)
        return;

    const QString identity =
        m_rtc->identityForMembership(roomId, membershipEventId, sender);
    if (identity.isEmpty()) {
        if (!m_rtc->knowsMembership(roomId, membershipEventId)
            && m_pendingAnnotations.size() < kMaxPendingAnnotations) {
            m_pendingAnnotations.insert(
                membershipEventId + QStringLiteral("\x1f") + emoji,
                PendingAnnotation{sender, membershipEventId, emoji,
                                  QDateTime::currentMSecsSinceEpoch()});
        }
        return;
    }
    applyCallReaction(identity, emoji);
}

void SfuCallController::applyCallReaction(const QString &identity,
                                          const QString &emoji)
{
    if (!m_participantModel || identity.isEmpty() || emoji.isEmpty())
        return;
    m_participantModel->setReaction(identity, emoji,
                                    QDateTime::currentMSecsSinceEpoch(),
                                    m_reactionWindowMs);
}

QString SfuCallController::userIdForIdentity(const QString &identity) const
{
    if (identity.isEmpty() || !m_rtc)
        return {};
    return m_rtc->participantForIdentity(m_roomId, identity)
        .value(QStringLiteral("userId"))
        .toString();
}

int SfuCallController::participantVolume(const QString &identity) const
{
    if (!m_settings)
        return 100;
    const QString userId = userIdForIdentity(identity);
    if (userId.isEmpty())
        return 100;
    return m_settings->callParticipantVolume(userId);
}

void SfuCallController::setShareVolume(const QString &shareId, int percent)
{
    const int clamped = qBound(0, percent, 200);
    const QString identity = m_shareModel
        ? m_shareModel->ownerIdentityFor(shareId) : QString();
    if (identity.isEmpty())
        return;
    m_shareVolumes.insert(shareId, clamped);
    const QString ownerUserId = userIdForIdentity(identity);
    if (m_settings && !ownerUserId.isEmpty())
        m_settings->setCallShareVolume(ownerUserId, clamped);
    applyEngineShareVolume(shareId, identity, clamped);
    Q_EMIT shareVolumeChanged(shareId, clamped);
}

bool SfuCallController::shareHasAudio(const QString &shareId) const
{
    const QString identity = m_shareModel
        ? m_shareModel->ownerIdentityFor(shareId) : QString();
    if (identity.isEmpty())
        return false;
    return !trackKeyForSource(identity,
                              QStringLiteral("screen_share_audio")).isEmpty();
}

int SfuCallController::shareVolume(const QString &shareId) const
{
    const auto live = m_shareVolumes.constFind(shareId);
    if (live != m_shareVolumes.constEnd())
        return live.value();
    if (m_settings && m_shareModel) {
        const QString userId =
            userIdForIdentity(m_shareModel->ownerIdentityFor(shareId));
        if (!userId.isEmpty())
            return m_settings->callShareVolume(userId);
    }
    return 100;
}

bool SfuCallController::applyEngineParticipantVolume(const QString &identity,
                                                     int percent)
{
    const QString streamId = streamIdForIdentity(identity);
    if (streamId.isEmpty())
        return false;
    m_engineParticipantVolume.insert(identity, percent);
#ifdef HAVE_LIGHTNING_WEBRTC
    for (auto it = m_subscriberEngines.cbegin();
         it != m_subscriberEngines.cend(); ++it) {
        const QString prefix = QStringLiteral("c%1:").arg(it.key());
        if (streamId.startsWith(prefix) && !it.value().isNull()) {
            it.value()->setParticipantVolume(streamId.mid(prefix.size()), percent);
            return true;
        }
    }
    if (!m_engine.isNull()) {
        m_engine->setParticipantVolume(streamId, percent);
        return true;
    }
#endif
    return false;
}

void SfuCallController::applyEngineShareVolume(const QString &shareId,
                                               const QString &identity,
                                               int percent)
{
    const QString streamId = streamIdForIdentity(identity);
    const QString audioKey =
        trackKeyForSource(identity, QStringLiteral("screen_share_audio"));
    if (streamId.isEmpty() || audioKey.isEmpty())
        return;
    m_engineShareVolume.insert(shareId, percent);
#ifdef HAVE_LIGHTNING_WEBRTC
    for (auto it = m_subscriberEngines.cbegin();
         it != m_subscriberEngines.cend(); ++it) {
        const QString prefix = QStringLiteral("c%1:").arg(it.key());
        if (streamId.startsWith(prefix) && audioKey.startsWith(prefix)
            && !it.value().isNull()) {
            it.value()->setTrackVolume(streamId.mid(prefix.size()),
                                       audioKey.mid(prefix.size()), percent);
            return;
        }
    }
    if (!m_engine.isNull())
        m_engine->setTrackVolume(streamId, audioKey, percent);
#endif
}

void SfuCallController::applyStoredShareVolumes()
{
    if (!m_settings || !m_shareModel)
        return;
    const int count = m_shareModel->rowCount();
    for (int i = 0; i < count; ++i) {
        const QVariantMap share = m_shareModel->get(i);
        const QString shareId = share.value(QStringLiteral("shareId")).toString();
        if (shareId.isEmpty())
            continue;
        const QString identity = m_shareModel->ownerIdentityFor(shareId);
        const QString userId = userIdForIdentity(identity);
        if (userId.isEmpty())
            continue;
        const auto live = m_shareVolumes.constFind(shareId);
        const bool chosenThisCall = live != m_shareVolumes.constEnd();
        if (!chosenThisCall) {
            const int stored = m_settings->callShareVolume(userId);
            if (stored != 100)
                setShareVolume(shareId, stored);
            continue;
        }
        applyEngineShareVolume(shareId, identity, live.value());
    }
}

void SfuCallController::setParticipantVolume(const QString &identity,
                                              int percent)
{
    const int clamped = qBound(0, percent, 200);
    const bool reached = applyEngineParticipantVolume(identity, clamped);
#ifdef HAVE_LIGHTNING_WEBRTC
    if (!reached) {
        qCWarning(lcSfuCall)
            << "participant volume not applied: engine="
            << !m_engine.isNull() << "streamKnown="
            << !streamIdForIdentity(identity).isEmpty()
            << "participants=" << m_participants.size();
    }
#else
    Q_UNUSED(reached);
#endif
    if (m_participantModel)
        m_participantModel->setVolumePercent(identity, clamped);
    const QString userId = userIdForIdentity(identity);
    if (m_settings && !userId.isEmpty())
        m_settings->setCallParticipantVolume(userId, clamped);
}

void SfuCallController::applyStoredVolumes()
{
    if (!m_settings || !m_participantModel)
        return;
    const int count = m_participantModel->rowCount();
    for (int i = 0; i < count; ++i) {
        const QVariantMap person = m_participantModel->get(i);
        if (person.value(QStringLiteral("local")).toBool())
            continue;
        const QString identity =
            person.value(QStringLiteral("identity")).toString();
        const QString userId = userIdForIdentity(identity);
        if (identity.isEmpty() || userId.isEmpty())
            continue;
        const int stored = m_settings->callParticipantVolume(userId);
        if (person.value(QStringLiteral("volumePercent")).toInt() != stored)
            m_participantModel->setVolumePercent(identity, stored);
        applyEngineParticipantVolume(identity, stored);
    }
}

void SfuCallController::rebuildModels()
{
#ifdef LIGHTNING_ENABLE_SCREENSHOT_DEMO
    if (m_demoCall)
        return;
#endif
    if (!m_participantModel)
        return;
    QVector<CallParticipantRow> rows;
    rows.reserve(m_participants.size() + 1);
    bool sawLocal = false;

    for (const QVariant &value : std::as_const(m_participants)) {
        const QVariantMap entry = value.toMap();
        const QString identity =
            entry.value(QStringLiteral("identity")).toString();
        if (identity.isEmpty())
            continue;
        const QVariantMap person = m_rtc
            ? m_rtc->participantForIdentity(m_roomId, identity)
            : QVariantMap{};
        if (m_rtc && person.isEmpty() && identity != m_ownIdentity
            && entry.value(QStringLiteral("tracks")).toList().isEmpty())
            continue;
        CallParticipantRow row;
        row.identity = identity;
        row.sid = entry.value(QStringLiteral("sid")).toString();
        row.userId = person.value(QStringLiteral("userId")).toString();
        row.deviceId = person.value(QStringLiteral("deviceId")).toString();
        row.displayName =
            person.value(QStringLiteral("displayName")).toString();
        row.avatarMxc = person.value(QStringLiteral("avatarMxc")).toString();
        const bool ownDevice =
            person.value(QStringLiteral("ownDevice")).toBool();
        row.local = ownDevice
            || (!m_ownIdentity.isEmpty() && identity == m_ownIdentity);

        for (const QVariant &t :
             entry.value(QStringLiteral("tracks")).toList()) {
            const QVariantMap track = t.toMap();
            const QString source =
                track.value(QStringLiteral("source")).toString();
            const bool muted = track.value(QStringLiteral("muted")).toBool();
            if (source == QLatin1String("microphone")) {
                row.micKnown = true;
                row.micMuted = muted;
            } else if (source == QLatin1String("camera")) {
                row.cameraKnown = true;
                row.cameraOn = row.cameraOn || !muted;
            } else if (source == QLatin1String("screen_share")) {
                row.screenSharing = row.screenSharing || !muted;
            }
        }
        row.cameraTrackKey =
            trackKeyForSource(identity, QStringLiteral("camera"));
        row.screenTrackKey =
            trackKeyForSource(identity, QStringLiteral("screen_share"));
        row.mediaBlockReason = mediaBlockReasonFor(identity);
        if (!row.local) {
            for (const QString &key : {row.cameraTrackKey, row.screenTrackKey}) {
                const QString codec = unsupportedVideoCodec(key);
                if (codec.isEmpty() || m_unsupportedCodecLogged.contains(key))
                    continue;
                m_unsupportedCodecLogged.insert(key);
                qCWarning(lcSfuCall)
                    << "call diagnosis: a video track is published only in"
                    << diagnosticVideoCodec(codec)
                    << "which this build cannot decode; it will not"
                    << "be shown. track=" << matrix::e2ee::redactId(key)
                    << "reason=" << unsupportedVideoReason(key)
                    << "encrypted=" << m_roomEncrypted;
            }
        }

        if (row.local) {
            sawLocal = true;
            row.micKnown = true;
            row.micMuted = m_micMuted;
            row.cameraKnown = true;
            // Assignment, not `||`: after a stop the SFU may still report the
            // track unmuted, and OR-ing would keep a frozen local share tile.
            row.cameraOn = m_cameraOn;
            row.screenSharing = m_screenSharing;
        }
        rows.append(row);
    }

    if (!sawLocal && !m_ownIdentity.isEmpty()) {
        CallParticipantRow row;
        row.identity = m_ownIdentity;
        row.local = true;
        const QVariantMap person = m_rtc
            ? m_rtc->participantForIdentity(m_roomId, m_ownIdentity)
            : QVariantMap{};
        row.userId = person.value(QStringLiteral("userId")).toString();
        row.deviceId = person.value(QStringLiteral("deviceId")).toString();
        row.displayName =
            person.value(QStringLiteral("displayName")).toString();
        row.avatarMxc = person.value(QStringLiteral("avatarMxc")).toString();
        row.micKnown = true;
        row.micMuted = m_micMuted;
        row.cameraKnown = true;
        row.cameraOn = m_cameraOn;
        row.screenSharing = m_screenSharing;
        rows.append(row);
    }

    m_participantModel->applyParticipants(rows);
    QSet<QString> present;
    for (const CallParticipantRow &row : rows)
        present.insert(row.sid);
    for (auto it = m_speaking.begin(); it != m_speaking.end();) {
        if (present.contains(it.key())) {
            ++it;
        } else {
            m_speakingLevel.remove(it.key());
            it = m_speaking.erase(it);
        }
    }
    m_participantModel->applySpeakers(m_speaking, m_speakingLevel);
    m_participantModel->applyConnectionQuality(m_connectionQuality);
    applyStoredVolumes();
    if (!m_ownIdentity.isEmpty())
        m_participantModel->setHandRaised(m_ownIdentity, m_handRaised);
    rebuildShareModel();
    applyStoredShareVolumes();
}

void SfuCallController::rebuildShareModel()
{
    if (!m_shareModel || !m_participantModel)
        return;
    QVector<CallShareRow> shares;
    const int count = m_participantModel->rowCount();
    for (int i = 0; i < count; ++i) {
        const QVariantMap person = m_participantModel->get(i);
        if (!person.value(QStringLiteral("screenSharing")).toBool())
            continue;
        CallShareRow share;
        share.ownerIdentity =
            person.value(QStringLiteral("identity")).toString();
        share.ownerDisplayName =
            person.value(QStringLiteral("displayName")).toString();
        share.trackKey =
            person.value(QStringLiteral("screenTrackKey")).toString();
        share.local = person.value(QStringLiteral("local")).toBool();
        if (share.local) {
            share.shareId = QStringLiteral("local:%1").arg(m_localShareEpoch);
        } else {
            share.shareId = share.trackKey;
        }
        if (share.shareId.isEmpty()) {
            if (!qEnvironmentVariableIsEmpty("LIGHTNING_CALL_TRACE")) {
                qCInfo(lcSfuCall)
                    << "call diagnosis: a screen share is announced but no "
                       "track key was found, so no tile is built. identity="
                    << share.ownerIdentity;
            }
            continue;
        }
        shares.append(share);
    }
    m_shareModel->applyShares(shares);
}

int SfuCallController::participantCount() const
{
    return m_participantModel ? m_participantModel->rowCount() : 0;
}

QVariantList SfuCallController::participants() const
{
    return m_participantModel ? m_participantModel->toVariantList()
                              : QVariantList{};
}

void SfuCallController::ingestParticipantsForTest(const QVariantList &updates)
{
    mergeParticipants(updates);
}

void SfuCallController::ingestRemoteMediaBlockedForTest(
    const QString &streamId, const QString &reason, quint64 generation,
    const QString &trackId, quint64 probeId, bool authenticatedFrame)
{
    applyRemoteMediaBlock(streamId, trackId, reason, generation, probeId,
                          authenticatedFrame);
}

void SfuCallController::setMediaBlockGenerationForTest(quint64 generation)
{
    m_mediaBlockGenerationForTest = generation;
    m_mediaBlockTestGeneration = true;
}

void SfuCallController::setSfuGenerationForTest(quint64 generation)
{
    learnSfuGeneration(generation);
}

void SfuCallController::setMediaProbeSequenceForTest(quint64 sequence)
{
    m_mediaProbeSequenceForTest = sequence;
}

void SfuCallController::setMediaEncryptedForTest(bool encrypted)
{
    if (m_mediaEncrypted == encrypted)
        return;
    m_mediaEncrypted = encrypted;
    Q_EMIT mediaStateChanged();
}

void SfuCallController::setMembershipForTest(const QString &roomId,
                                             const QString &delayId)
{
    m_roomId = roomId;
    m_delayId = delayId;
    m_membershipPublished = true;
    m_lastPublishMs = 0;
    m_callGenerationArmed = true;
}

int SfuCallController::inboundKeyInstallsForTest() const
{
    return m_inboundKeyInstalls;
}

int SfuCallController::inboundRingCountForTest() const
{
    return m_inboundRingKeys.size();
}

QStringList SfuCallController::inboundRingNamesForTest() const
{
    return m_inboundRingKeys.keys();
}

QByteArray SfuCallController::inboundKeyForTest(const QString &ringName,
                                                int index) const
{
    const auto it = m_inboundRingKeys.constFind(ringName);
    if (it == m_inboundRingKeys.cend())
        return {};
    return it->keys.value(index);
}

QString SfuCallController::inboundRingSlotForTest(
    const QString &ringName) const
{
    const auto it = m_inboundRingKeys.constFind(ringName);
    if (it == m_inboundRingKeys.cend())
        return {};
    return it->slot;
}

void SfuCallController::applyParkedKeysForTest()
{
    applyParkedKeys();
}

quint64 SfuCallController::beginMembershipPublishForTest(
    const QString &roomId, const QString &focusUrl, bool announce)
{
    if (!m_client)
        return 0;
    supersedeOwedRetractionFor(roomId);
    m_roomId = roomId;
    m_focusUrl = focusUrl;
    m_announceOnPublish = announce;
    m_announceIntent = QStringLiteral("audio");
    setState(State::Preparing);
    m_publicationProtocol = publicationProtocolFor(m_rtc.data(), roomId, focusUrl);
    m_publishOp = m_client->rtcPublishMembership(roomId, focusUrl,
        QStringLiteral("audio"),
        m_rtc && !m_rtc->ownFocusUrlFor().isEmpty()
            && RtcController::sameFocusUrl(focusUrl, m_rtc->ownFocusUrlFor())
            && !m_rtc->usesLegacyFocusFor(roomId),
        false, m_publicationProtocol);
    return m_publishOp;
}

void SfuCallController::setCallStateForTest(State state)
{
    m_state = state;
}

void SfuCallController::setLocalMediaStateForTest(bool cameraOn,
                                                  bool screenSharing)
{
    if (screenSharing && !m_screenSharing)
        ++m_localShareEpoch;
    m_cameraOn = cameraOn;
    m_screenSharing = screenSharing;
    applyVideoState();
    rebuildModels();
    Q_EMIT mediaStateChanged();
}

void SfuCallController::ingestSpeakersForTest(const QVariantList &speakers)
{
    mergeSpeakers(speakers);
}

void SfuCallController::ingestConnectionQualityForTest(
    const QVariantList &updates)
{
    QHash<QString, QString> quality;
    for (const QVariant &value : updates) {
        const QVariantMap entry = value.toMap();
        const QString sid = entry.value(QStringLiteral("sid")).toString();
        const QString level =
            entry.value(QStringLiteral("quality")).toString();
        if (sid.isEmpty() || level.isEmpty()
            || level == QLatin1String("unknown")) {
            continue;
        }
        quality.insert(sid, level);
        m_connectionQuality.insert(sid, level);
    }
    if (m_participantModel)
        m_participantModel->applyConnectionQuality(quality);
}

void SfuCallController::setOwnIdentityForTest(const QString &identity)
{
    m_ownIdentity = identity;
    rebuildModels();
}

void SfuCallController::setStreamInfoVisible(bool visible)
{
    visible = visible && active();
    if (m_streamInfoVisible == visible) return;
    m_streamInfoVisible = visible;
    m_streamInfo.clear();
    Q_EMIT streamInfoVisibleChanged();
    Q_EMIT streamInfoChanged();
    refreshCallHealth();
}

void SfuCallController::resetStreamInfoRates()
{
#ifdef HAVE_LIGHTNING_WEBRTC
    if (m_engine) m_engine->resetStreamInfoBaselines();
    for (auto engine : m_subscriberEngines)
        if (engine) engine->resetStreamInfoBaselines();
#endif
}

void SfuCallController::refreshStreamInfo()
{
    if (!m_streamInfoVisible) return;
    QVariantList rows;
#ifdef HAVE_LIGHTNING_WEBRTC
    if (m_engine) {
        m_engine->requestStreamInfoRtpStats();
        rows = m_engine->streamInfoStats();
    }
    for (auto engine : m_subscriberEngines) {
        if (!engine) continue;
        engine->requestStreamInfoRtpStats();
        rows.append(engine->streamInfoStats());
    }
    for (QVariant &value : rows) {
        QVariantMap row = value.toMap();
        const QString stream = row.take(QStringLiteral("streamId")).toString();
        const QString track = row.take(QStringLiteral("trackKey")).toString();
        QString participant = row.value(QStringLiteral("outgoing")).toBool()
            ? tr("You") : tr("Participant");
        for (const QVariant &entry : std::as_const(m_participants)) {
            const QVariantMap peer = entry.toMap();
            if (peer.value(QStringLiteral("sid")).toString() != stream) continue;
            const QString identity = peer.value(QStringLiteral("identity")).toString();
            const int index = m_participantModel->indexOfIdentity(identity);
            if (index >= 0) {
                const auto person = m_participantModel->get(index);
                if (!row.value(QStringLiteral("outgoing")).toBool())
                    row.insert(QStringLiteral("screen"),
                        !track.isEmpty()
                        && person.value(QStringLiteral("screenTrackKey")).toString() == track);
                QString name = person.value(QStringLiteral("displayName")).toString();
                if (name.isEmpty()) name = person.value(QStringLiteral("userId")).toString();
                if (!name.isEmpty()) participant = name;
            }
            break;
        }
        row.insert(QStringLiteral("participant"), participant);
        value = row;
    }
#endif
    m_streamInfo = rows;
    Q_EMIT streamInfoChanged();
    refreshCallHealth();
}

namespace {

QString callHealthOutgoingState(const SfuCallController::CallHealthInput &in)
{
    if (in.microphoneMuted)
        return QStringLiteral("muted");
    if (in.microphoneSilent)
        return QStringLiteral("microphone_silent");
    if (!in.roomEncrypted)
        return QStringLiteral("not_encrypted");
    if (!in.mediaEncrypted)
        return QStringLiteral("encryption_pending");
    if (!in.microphonePublished)
        return QStringLiteral("not_published");
    return QStringLiteral("ok");
}

QString callHealthPeerState(const SfuCallController::CallHealthPeer &peer)
{
    if (peer.mediaBlocked) {
        if (peer.blockReason == QLatin1String("device_trust_refused"))
            return QStringLiteral("trust_refused");
        if (peer.blockReason == QLatin1String("authentication_failure")
            || peer.blockReason == QLatin1String("undecryptable")
            || peer.blockReason == QLatin1String("unknown")) {
            return QStringLiteral("undecryptable");
        }
        return QStringLiteral("no_key");
    }
    if (!peer.unsupportedVideoCodec.isEmpty())
        return QStringLiteral("decoder");
    if (peer.connectionQuality == QLatin1String("poor"))
        return QStringLiteral("network");
    if (peer.micKnown && peer.micMuted)
        return QStringLiteral("muted_remote");
    return QStringLiteral("ok");
}

QString callHealthQuality(const QString &quality)
{
    return quality == QLatin1String("excellent")
            || quality == QLatin1String("good")
            || quality == QLatin1String("poor")
        ? quality : QStringLiteral("unknown");
}

SfuCallController::CallHealthInput callHealthInputFromMap(const QVariantMap &in)
{
    SfuCallController::CallHealthInput out;
    out.active = in.value(QStringLiteral("active"), true).toBool();
    out.reconnecting = in.value(QStringLiteral("reconnecting")).toBool();
    out.microphoneMuted =
        in.value(QStringLiteral("microphoneMuted")).toBool();
    out.microphoneSilent =
        in.value(QStringLiteral("microphoneSilent")).toBool();
    out.mediaEncrypted =
        in.value(QStringLiteral("mediaEncrypted"), true).toBool();
    out.roomEncrypted =
        in.value(QStringLiteral("roomEncrypted"), true).toBool();
    out.microphonePublished =
        in.value(QStringLiteral("microphonePublished")).toBool();
    out.cameraOn = in.value(QStringLiteral("cameraOn")).toBool();
    out.screenSharing = in.value(QStringLiteral("screenSharing")).toBool();
    for (const QVariant &value : in.value(QStringLiteral("peers")).toList()) {
        const QVariantMap peer = value.toMap();
        SfuCallController::CallHealthPeer p;
        p.displayName = peer.value(QStringLiteral("displayName")).toString();
        p.identity = peer.value(QStringLiteral("identity")).toString();
        p.repairCanRequest =
            peer.value(QStringLiteral("repairCanRequest")).toBool();
        p.connectionQuality =
            peer.value(QStringLiteral("connectionQuality")).toString();
        p.micKnown = peer.value(QStringLiteral("micKnown")).toBool();
        p.micMuted = peer.value(QStringLiteral("micMuted")).toBool();
        p.cameraOn = peer.value(QStringLiteral("cameraOn")).toBool();
        p.unsupportedVideoCodec =
            peer.value(QStringLiteral("unsupportedVideoCodec")).toString();
        p.blockReason = peer.value(QStringLiteral("blockReason")).toString();
        p.mediaBlocked = peer.value(QStringLiteral("mediaBlocked")).toBool();
        p.lost = peer.value(QStringLiteral("lost")).toInt();
        p.nack = peer.value(QStringLiteral("nack")).toInt();
        out.peers.append(p);
    }
    return out;
}

}

QVariantList SfuCallController::explainCallHealth(const CallHealthInput &in)
{
    QVariantList rows;
    if (!in.active)
        return rows;
    const auto add = [&rows](const QString &direction,
                             const QString &participant,
                             const QString &state, const QString &label,
                             const QString &action, const QString &actionLabel,
                             const QString &detail,
                             const QString &identity = QString()) {
        QVariantMap row{
            {QStringLiteral("direction"), direction},
            {QStringLiteral("participant"), participant},
            {QStringLiteral("state"), state},
            {QStringLiteral("label"), label},
            {QStringLiteral("action"), action},
            {QStringLiteral("actionLabel"), actionLabel},
            {QStringLiteral("detail"), detail},
        };
        if (!identity.isEmpty())
            row.insert(QStringLiteral("identity"), identity);
        rows.append(row);
    };

    if (in.microphoneMuted) {
        add(QStringLiteral("outgoing"), tr("You"), QStringLiteral("muted"),
            tr("Your microphone is muted, so no one can hear you."),
            QStringLiteral("unmute"), tr("Unmute"),
            tr("Mute is on for this call."));
    } else if (in.microphoneSilent) {
        add(QStringLiteral("outgoing"), tr("You"),
            QStringLiteral("microphone_silent"),
            tr("Your microphone isn't picking up any sound."),
            QString(), QString(),
            tr("The level meter sees only silence. Check the selected "
               "microphone in call settings."));
    } else if (!in.roomEncrypted) {
        add(QStringLiteral("outgoing"), tr("You"),
            QStringLiteral("not_encrypted"),
            tr("Media in this call is not end-to-end encrypted."),
            QString(), QString(), tr("This room is not encrypted."));
    } else if (!in.mediaEncrypted) {
        add(QStringLiteral("outgoing"), tr("You"),
            QStringLiteral("encryption_pending"),
            tr("This call is encrypted, but the media key isn't ready yet, "
               "so your audio isn't being sent."),
            QString(), QString(),
            tr("Lightning holds the media until it can encrypt it; it never "
               "sends it in the clear."));
    } else if (!in.microphonePublished) {
        add(QStringLiteral("outgoing"), tr("You"),
            QStringLiteral("not_published"),
            tr("The call server hasn't accepted your microphone yet."),
            QString(), QString(),
            tr("Nobody can hear you until it does."));
    } else {
        add(QStringLiteral("outgoing"), tr("You"), QStringLiteral("ok"),
            tr("Your microphone is connected."), QString(), QString(),
            in.cameraOn ? tr("Your camera is on.") : QString());
    }

    if (in.reconnecting) {
        add(QStringLiteral("call"), tr("Call"),
            QStringLiteral("reconnecting"),
            tr("The call is reconnecting, so audio may pause until it "
               "finishes."),
            QString(), QString(), QString());
    }

    for (int i = 0; i < in.peers.size(); ++i) {
        const CallHealthPeer &peer = in.peers.at(i);
        QString name = peer.displayName.trimmed();
        if (name.isEmpty())
            name = tr("Participant %1").arg(i + 1);
        const QString state = callHealthPeerState(peer);
        if (state == QLatin1String("no_key")) {
            if (peer.repairCanRequest) {
                add(QStringLiteral("incoming"), name, state,
                    tr("Media from %1 can't be decrypted because this device "
                       "doesn't have the call key.").arg(name),
                    QStringLiteral("repair_call_audio"), tr("Fix call audio"),
                    tr("This is a key distribution problem, not a device or "
                       "network problem. A fix publishes a fresh call "
                       "membership, without reconnecting."),
                    peer.identity);
            } else {
                add(QStringLiteral("incoming"), name, state,
                    tr("Media from %1 can't be decrypted because this device "
                       "doesn't have the call key.").arg(name),
                    QStringLiteral("copy_diagnostics"), tr("Copy diagnostics"),
                    tr("This is a key distribution problem, not a device or "
                       "network problem."));
            }
        } else if (state == QLatin1String("undecryptable")) {
            add(QStringLiteral("incoming"), name, state,
                tr("Media from %1 can't be decrypted with the key this "
                   "device has.").arg(name),
                QStringLiteral("copy_diagnostics"), tr("Copy diagnostics"),
                QString());
        } else if (state == QLatin1String("trust_refused")) {
            add(QStringLiteral("incoming"), name, state,
                tr("%1's device isn't verified, so this device refused "
                   "their call media.").arg(name),
                QStringLiteral("copy_diagnostics"), tr("Copy diagnostics"),
                tr("Verify their device, or ask them to sign in on a "
                   "verified device."));
        } else if (state == QLatin1String("decoder")) {
            add(QStringLiteral("incoming"), name, state,
                tr("Video from %1 can't be played because this build can't "
                   "decode %2.").arg(name, peer.unsupportedVideoCodec),
                QStringLiteral("copy_diagnostics"), tr("Copy diagnostics"),
                tr("Audio from them is not affected."));
        } else if (state == QLatin1String("network")) {
            QString detail = tr("The call server reports a poor connection.");
            if (peer.lost > 0 || peer.nack > 0) {
                detail = tr("%1 packets lost · %2 resend requests")
                             .arg(peer.lost).arg(peer.nack);
            }
            add(QStringLiteral("incoming"), name, state,
                tr("Connection to %1 is poor, so their audio or video may "
                   "break up.").arg(name),
                QStringLiteral("copy_diagnostics"), tr("Copy diagnostics"),
                detail);
        } else if (state == QLatin1String("muted_remote")) {
            add(QStringLiteral("incoming"), name, state,
                tr("%1's microphone is muted.").arg(name),
                QString(), QString(),
                tr("Only they can unmute it."));
        } else {
            add(QStringLiteral("incoming"), name, state,
                tr("No problems detected for %1.").arg(name),
                QString(), QString(),
                peer.cameraOn ? tr("Their camera is on.") : QString());
        }
    }
    return rows;
}

QString SfuCallController::formatCallHealthReport(const CallHealthInput &in)
{
    const auto yesNo = [](bool value) {
        return value ? QStringLiteral("yes") : QStringLiteral("no");
    };
    QString microphone = QStringLiteral("on");
    if (in.microphoneMuted)
        microphone = QStringLiteral("muted");
    else if (in.microphoneSilent)
        microphone = QStringLiteral("silent");
    QString out;
    out += tr("Lightning call diagnostics") + QLatin1String("\n");
    out += QStringLiteral("active: %1\n").arg(yesNo(in.active));
    out += QStringLiteral("reconnecting: %1\n").arg(yesNo(in.reconnecting));
    out += QStringLiteral("media_encrypted: %1\n")
               .arg(yesNo(in.mediaEncrypted));
    out += QStringLiteral("room_encrypted: %1\n").arg(yesNo(in.roomEncrypted));
    out += QStringLiteral("microphone_published: %1\n")
               .arg(yesNo(in.microphonePublished));
    out += QStringLiteral("microphone: %1\n").arg(microphone);
    out += QStringLiteral("camera: %1\n").arg(yesNo(in.cameraOn));
    out += QStringLiteral("screen_share: %1\n").arg(yesNo(in.screenSharing));
    out += QStringLiteral("outgoing: %1\n").arg(callHealthOutgoingState(in));
    for (int i = 0; i < in.peers.size(); ++i) {
        const CallHealthPeer &peer = in.peers.at(i);
        out += QStringLiteral(
                   "peer_%1: state=%2 quality=%3 mic=%4 camera=%5\n")
                   .arg(i)
                   .arg(callHealthPeerState(peer))
                   .arg(callHealthQuality(peer.connectionQuality))
                   .arg(peer.micKnown
                            ? (peer.micMuted ? QStringLiteral("muted")
                                             : QStringLiteral("on"))
                            : QStringLiteral("unknown"))
                   .arg(yesNo(peer.cameraOn));
    }
    return out;
}

QVariantList SfuCallController::explainCallHealthForTest(
    const QVariantMap &fields) const
{
    return explainCallHealth(callHealthInputFromMap(fields));
}

QString SfuCallController::formatCallHealthReportForTest(
    const QVariantMap &fields) const
{
    return formatCallHealthReport(callHealthInputFromMap(fields));
}

SfuCallController::CallHealthInput SfuCallController::callHealthInput() const
{
    CallHealthInput out;
    out.active = active();
    out.reconnecting = m_state == State::Reconnecting;
    out.microphoneMuted = m_micMuted;
    out.microphoneSilent = m_microphoneSilent;
    out.mediaEncrypted = m_mediaEncrypted;
    out.roomEncrypted = m_roomEncrypted;
    out.microphonePublished = !m_audioCid.isEmpty()
        && m_publishedTrackSids.contains(m_audioCid);
    out.cameraOn = m_cameraOn;
    out.screenSharing = m_screenSharing;
    if (!m_participantModel)
        return out;
    for (int i = 0; i < m_participantModel->rowCount(); ++i) {
        const QVariantMap row = m_participantModel->get(i);
        if (row.value(QStringLiteral("local")).toBool())
            continue;
        CallHealthPeer peer;
        peer.displayName =
            row.value(QStringLiteral("displayName")).toString();
        peer.connectionQuality =
            row.value(QStringLiteral("connectionQuality")).toString();
        peer.micKnown = row.value(QStringLiteral("micKnown")).toBool();
        peer.micMuted = row.value(QStringLiteral("micMuted")).toBool();
        peer.cameraOn = row.value(QStringLiteral("cameraOn")).toBool();
        peer.unsupportedVideoCodec = unsupportedVideoCodec(
            row.value(QStringLiteral("cameraTrackKey")).toString());
        if (peer.unsupportedVideoCodec.isEmpty()) {
            peer.unsupportedVideoCodec = unsupportedVideoCodec(
                row.value(QStringLiteral("screenTrackKey")).toString());
        }
        const QString identity =
            row.value(QStringLiteral("identity")).toString();
        peer.mediaBlocked = mediaBlockedFor(identity);
        const QString streamId = streamIdForIdentity(identity);
        peer.blockReason = mediaBlockReasonFor(identity);
        peer.identity = identity;
        peer.repairCanRequest = callKeyRepairCanRequest(identity);
        for (const QVariant &value : m_streamInfo) {
            const QVariantMap stats = value.toMap();
            if (stats.value(QStringLiteral("outgoing")).toBool())
                continue;
            if (stats.value(QStringLiteral("streamId")).toString()
                != streamId)
                continue;
            peer.lost += stats.value(QStringLiteral("lost")).toInt();
            peer.nack += stats.value(QStringLiteral("nack")).toInt();
        }
        out.peers.append(peer);
    }
    return out;
}

void SfuCallController::refreshCallHealth()
{
    QVariantList rows;
    if (m_streamInfoVisible && active())
        rows = explainCallHealth(callHealthInput());
    if (rows == m_callHealth)
        return;
    m_callHealth = rows;
    Q_EMIT callHealthChanged();
}

QString SfuCallController::callHealthReport() const
{
    return formatCallHealthReport(callHealthInput());
}
