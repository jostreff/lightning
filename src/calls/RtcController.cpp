#include "calls/RtcController.h"

#include <QDateTime>
#include <QLoggingCategory>

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QVariantMap>
#include <algorithm>
#include <optional>

#include <QUrl>
#include <utility>

#include "matrix/MatrixClient.h"

namespace {
Q_LOGGING_CATEGORY(lcRtc, "lightning.calls.rtc", QtInfoMsg)
constexpr int kMaxPresentedParticipants = 64;
constexpr int kMaxRefusedRooms = 32;
/// The expiry re-read waits this long past the deadline, so the Rust read
/// (which drops a membership once `expires_at_ms <= now`) is sure to see it
/// expired.
constexpr qint64 kExpiryRereadGraceMs = 1000;
constexpr qint64 kExpiryRereadFloorMs = 100;
constexpr qint64 kMaxExpiryWatchMs = 24LL * 60 * 60 * 1000;

std::optional<RtcMembershipHandle>
membershipHandleFor(const RtcParticipant &participant)
{
    RtcMembershipHandle handle;
    if (participant.wireFormat == QLatin1String("session"))
        handle.protocol = QStringLiteral("legacy3401");
    else if (participant.wireFormat == QLatin1String("rtc"))
        handle.protocol = QStringLiteral("stable4143");
    else
        return std::nullopt;
    handle.memberId = participant.protocolMemberId;
    handle.joinedAtMs = participant.joinedAtMs;
    if (!handle.valid())
        return std::nullopt;
    return handle;
}
}

RtcController::RtcController(QObject *parent) : QObject(parent)
{
    m_pokeTimer.setSingleShot(true);
    connect(&m_pokeTimer, &QTimer::timeout, this, &RtcController::flushPokes);
    m_permissionRereadTimer.setSingleShot(true);
    connect(&m_permissionRereadTimer, &QTimer::timeout, this,
            &RtcController::rereadCurrentRoomPermission);
    m_expiryTimer.setSingleShot(true);
    connect(&m_expiryTimer, &QTimer::timeout, this,
            &RtcController::rereadExpiredSessions);
}

void RtcController::setClient(MatrixClient *client)
{
    if (m_client == client)
        return;
    if (m_client) {
        disconnect(m_client, nullptr, this, nullptr);
    }
    m_client = client;
    clearForNewSession();
    if (m_client) {
        connect(m_client, &MatrixClient::rtcSessionReceived, this,
                &RtcController::onSessionReceived);
        connect(m_client, &MatrixClient::rtcSessionReadFinished, this,
                &RtcController::onSessionReadFinished);
        connect(m_client, &MatrixClient::rtcSessionReadFailed, this,
                &RtcController::onSessionReadFailed);
        connect(m_client, &MatrixClient::rtcSessionChanged, this,
                &RtcController::onSessionPoked);
        connect(m_client, &MatrixClient::rtcTransportsReceived, this,
                &RtcController::onTransportsReceived);
        connect(m_client, &MatrixClient::roomMembersReceived, this,
                &RtcController::onRoomMembersReceived);
        connect(m_client, &MatrixClient::roomMemberEventSeen, this,
                &RtcController::onRoomMemberEventSeen);
    // Forget observed calls on sign-out: participant lists are other
    // people's presence in rooms this account may leave.
        connect(m_client, &MatrixClient::loggedOut, this,
                [this]() { clearForNewSession(); });
    }
    Q_EMIT availabilityChanged();
}

void RtcController::clearForNewSession()
{
    m_sessions.clear();
    m_unresolvedIdentitiesLogged.clear();
    m_resolvedIdentities.clear();
    m_unresolvedEpisodes.clear();
    m_membershipGenerations.clear();
    m_serverSnapshotCounts.clear();
    // Outstanding reads belonged to the previous account. An account switch
    // reuses the client and emits loggedOut, which lands here.
    m_pendingReads.clear();
    m_roomsBeingRead.clear();
    m_pokedRooms.clear();
    m_serverReadWanted.clear();
    m_lastServerReadMs.clear();
    m_serverReadStreak.clear();
    m_pokeTimer.stop();
    m_expiryTimer.stop();
    m_sessionReadAtMs.clear();
    m_discovered = false;
    m_serverAnswered = false;
    m_serviceUrls.clear();
    m_participantFocus.clear();
    m_availabilityCategory.clear();
    m_discoveryOp = 0;
    m_encryptedRooms.clear();
    m_canPublishMembership.clear();
    m_stableQualified = false;
    m_permissionStale.clear();
    m_membershipRefusedAtMs.clear();
    m_permissionReads.clear();
    m_permissionRoomsBeingRead.clear();
    m_currentRoom.clear();
    m_permissionRereadTimer.stop();
    Q_EMIT availabilityChanged();
}

void RtcController::setReadTimeoutMsForTest(int ms)
{
    m_readTimeoutMs = ms < 0 ? 0 : ms;
}

void RtcController::reapStaleReads()
{
    if (m_readTimeoutMs <= 0)
        return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    for (auto it = m_pendingReads.begin(); it != m_pendingReads.end();) {
        if (now - it->dispatchedAtMs > m_readTimeoutMs) {
            m_roomsBeingRead.remove(it->roomId);
            it = m_pendingReads.erase(it);
        } else {
            ++it;
        }
    }
}

bool RtcController::supported() const
{
    return m_client && m_client->supportsMatrixRtc();
}

bool RtcController::callingAvailable() const
{
    bool sessionNamesAFocus = false;
    for (auto it = m_sessions.cbegin(); it != m_sessions.cend(); ++it) {
        if (!sessionFocusFor(it.key()).isEmpty()) {
            sessionNamesAFocus = true;
            break;
        }
    }
    return supported()
        && (sessionNamesAFocus
            || (m_discovered && (!m_serviceUrls.isEmpty()
                                 || !m_participantFocus.isEmpty())));
}

bool RtcController::discoveryWorthRetrying() const
{
    if (m_discoveryOp != 0)
        return false;
    return !m_serverAnswered;
}

QString RtcController::sessionFocusFor(const QString &roomId) const
{
    const auto it = m_sessions.constFind(roomId);
    if (it == m_sessions.cend() || it->slotClosed)
        return {};
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const bool allExpired = !it->participants.isEmpty()
        && std::all_of(it->participants.cbegin(), it->participants.cend(),
                       [now](const RtcParticipant &member) {
                           return member.expiresAtMs > 0
                               && member.expiresAtMs <= now;
                       });
    return allExpired ? QString() : it->focusServiceUrl;
}

bool RtcController::transportReachableFor(const QString &roomId) const
{
    return !sessionFocusFor(roomId).isEmpty()
        || !m_serviceUrls.isEmpty()
        || !m_participantFocus.value(roomId).isEmpty();
}

void RtcController::setMediaEncryptionAvailable(bool available)
{
    if (m_mediaEncryption == available)
        return;
    m_mediaEncryption = available;
    Q_EMIT availabilityChanged();
}

void RtcController::setMediaAvailable(bool available)
{
    if (m_mediaAvailable == available)
        return;
    m_mediaAvailable = available;
    Q_EMIT availabilityChanged();
}

void RtcController::setEncryptionResolver(EncryptionResolver resolver)
{
    m_encryptionResolver = std::move(resolver);
}

void RtcController::setDeviceTrustResolver(DeviceTrustResolver resolver)
{
    m_deviceTrustResolver = std::move(resolver);
}

void RtcController::notifyDeviceTrustChanged()
{
    if (!m_currentRoom.isEmpty())
        Q_EMIT sessionChanged(m_currentRoom);
}

bool RtcController::roomEncrypted(const QString &roomId) const
{
    const RoomEncryption stored =
        m_encryptedRooms.value(roomId, RoomEncryption::Unknown);
    if (m_encryptionResolver) {
        switch (m_encryptionResolver(roomId)) {
        case RoomEncryption::Yes:
            m_encryptedRooms.insert(roomId, RoomEncryption::Yes);
            return true;
        case RoomEncryption::No:
            return stored == RoomEncryption::Yes;
        case RoomEncryption::Unknown:
            break;
        }
    }
    // Unknown fails closed.
    return stored != RoomEncryption::No;
}

void RtcController::setRoomEncrypted(const QString &roomId, bool encrypted)
{
    if (roomId.isEmpty())
        return;
    const auto it = m_encryptedRooms.constFind(roomId);
    const RoomEncryption wanted =
        encrypted ? RoomEncryption::Yes : RoomEncryption::No;
    if (it != m_encryptedRooms.cend() && it.value() == wanted)
        return;
    // Encryption is irreversible in Matrix, so this record only moves one
    // way. A read claiming a known-encrypted room is now plaintext is stale
    // or partial, and obeying it would make the next call join in the clear.
    // The worst case of refusing is a call that insists on encryption and
    // fails loudly. Only a known Yes blocks a downgrade; callers record only
    // known answers.
    if (!encrypted && it != m_encryptedRooms.cend()
        && it.value() == RoomEncryption::Yes) {
        qCWarning(lcRtc)
            << "refusing to downgrade a known-encrypted room to plaintext"
            << "room=" << roomId
            << "— encryption cannot be removed in Matrix, so this read is"
            << "stale or incomplete; the call stays encrypted";
        return;
    }
    const bool wasEncrypted = it != m_encryptedRooms.cend()
        && it.value() == RoomEncryption::Yes;
    m_encryptedRooms.insert(roomId, wanted);
    Q_EMIT sessionChanged(roomId);
    // A live lane's slot policy depends on the room's encryption state. Keep
    // the recheck owed across an in-flight read so a pre-upgrade reply cannot
    // clear it.
    if (encrypted && !wasEncrypted
        && (m_sessions.contains(roomId)
            || m_roomsBeingRead.contains(roomId))) {
        if (m_roomsBeingRead.contains(roomId)) {
            m_pokedRooms.insert(roomId);
            if (m_pokeCoalesceMs > 0)
                m_pokeTimer.start(m_pokeCoalesceMs);
            else
                flushPokes();
        } else {
            refresh(roomId);
        }
    }
}

void RtcController::setCanPublishMembership(const QString &roomId, bool can)
{
    if (roomId.isEmpty())
        return;
    m_permissionStale.remove(roomId);
    const auto it = m_canPublishMembership.constFind(roomId);
    if (it != m_canPublishMembership.cend() && it.value() == can)
        return;
    m_canPublishMembership.insert(roomId, can);
    Q_EMIT sessionChanged(roomId);
}

bool RtcController::publishRefused(const QString &roomId) const
{
    return m_membershipRefusedAtMs.contains(roomId)
        || !m_canPublishMembership.value(roomId, true);
}

void RtcController::setCurrentRoom(const QString &roomId,
                                   bool snapshotRequested)
{
    if (roomId != m_currentRoom) {
        m_currentRoom = roomId;
        m_permissionRereadTimer.stop();
        QStringList dropped;
        for (auto it = m_membershipRefusedAtMs.begin();
             it != m_membershipRefusedAtMs.end();) {
            if (it.key() != roomId) {
                dropped.append(it.key());
                it = m_membershipRefusedAtMs.erase(it);
            } else {
                ++it;
            }
        }
        for (const QString &room : std::as_const(dropped))
            Q_EMIT sessionChanged(room);
    }
    if (roomId.isEmpty() || !supported() || snapshotRequested)
        return;
    const bool fresh = m_canPublishMembership.contains(roomId)
        && !m_permissionStale.contains(roomId);
    if (!fresh)
        requestPermissionRead(roomId);
}

void RtcController::reapStalePermissionReads()
{
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    for (auto it = m_permissionReads.begin(); it != m_permissionReads.end();) {
        if (m_readTimeoutMs > 0 && now - it->dispatchedAtMs > m_readTimeoutMs) {
            m_permissionRoomsBeingRead.remove(it->roomId);
            it = m_permissionReads.erase(it);
        } else {
            ++it;
        }
    }
}

void RtcController::requestPermissionRead(const QString &roomId)
{
    if (!m_client || roomId.isEmpty())
        return;
    reapStalePermissionReads();
    if (m_permissionRoomsBeingRead.contains(roomId))
        return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const quint64 opId = m_client->requestRoomMembers(roomId);
    if (opId == 0)
        return;
    m_permissionReads.insert(opId, PendingRead{roomId, now});
    m_permissionRoomsBeingRead.insert(roomId);
}

void RtcController::rereadCurrentRoomPermission()
{
    if (m_currentRoom.isEmpty() || !supported())
        return;
    reapStalePermissionReads();
    if (m_permissionRoomsBeingRead.contains(m_currentRoom)) {
        m_permissionRereadTimer.start(m_permissionRereadMs);
        return;
    }
    requestPermissionRead(m_currentRoom);
}

void RtcController::onRoomMembersReceived(quint64 opId, const QString &roomId,
                                          const QVariantMap &snapshot)
{
    const bool ok = snapshot.value(QStringLiteral("ok")).toBool();
    const bool partial = snapshot.value(QStringLiteral("partial")).toBool();
    const auto pending = m_permissionReads.constFind(opId);
    if (pending != m_permissionReads.cend() && (!ok || !partial)) {
        m_permissionRoomsBeingRead.remove(pending->roomId);
        m_permissionReads.erase(pending);
    }
    if (!ok || roomId.isEmpty())
        return;
    const QString key = QStringLiteral("canPublishCallMembership");
    if (!snapshot.contains(key))
        return;
    setCanPublishMembership(roomId, snapshot.value(key).toBool());
}

void RtcController::onRoomMemberEventSeen(const QString &roomId)
{
    if (roomId.isEmpty())
        return;
    const bool hadEvidence = m_membershipRefusedAtMs.remove(roomId);
    const bool known = m_canPublishMembership.contains(roomId);
    if (known)
        m_permissionStale.insert(roomId);
    const bool refusedBySnapshot = known && !m_canPublishMembership.value(roomId);
    if (roomId == m_currentRoom && (hadEvidence || refusedBySnapshot)
        && !m_permissionRereadTimer.isActive()) {
        m_permissionRereadTimer.start(m_permissionRereadMs);
    }
    if (hadEvidence)
        Q_EMIT sessionChanged(roomId);
}

void RtcController::noteMembershipRefused(const QString &roomId,
                                          const QString &category)
{
    if (roomId.isEmpty() || category != QLatin1String("forbidden"))
        return;
    if (m_membershipRefusedAtMs.size() >= kMaxRefusedRooms
        && !m_membershipRefusedAtMs.contains(roomId)) {
        m_membershipRefusedAtMs.clear();
    }
    m_membershipRefusedAtMs.insert(roomId, QDateTime::currentMSecsSinceEpoch());
    qCInfo(lcRtc) << "call membership refused as forbidden; the MatrixRTC "
                     "lane is marked not permitted in this room until a "
                     "membership or power-level change arrives, another room "
                     "is opened, or the account changes";
    Q_EMIT sessionChanged(roomId);
    Q_EMIT membershipRefused(roomId);
}

void RtcController::setPermissionRereadMsForTest(int ms)
{
    m_permissionRereadMs = ms < 0 ? 0 : ms;
}

void RtcController::setPokeCoalesceMsForTest(int ms)
{
    m_pokeCoalesceMs = ms < 0 ? 0 : ms;
}

void RtcController::refresh(const QString &roomId)
{
    if (roomId.isEmpty() || !supported())
        return;
    reapStaleReads();
    if (m_roomsBeingRead.contains(roomId))
        return;
    const bool preferServer = m_serverReadWanted.contains(roomId);
    const quint64 opId = m_client->rtcSession(roomId, preferServer);
    if (opId == 0)
        return;
    m_serverReadWanted.remove(roomId);
    m_pendingReads.insert(
        opId, PendingRead{roomId, QDateTime::currentMSecsSinceEpoch()});
    m_roomsBeingRead.insert(roomId);
}

qint64 RtcController::serverReadCooldownFor(const QString &roomId) const
{
    const int streak = m_serverReadStreak.value(roomId);
    qint64 cooldown = m_serverReadCooldownMs;
    for (int i = 0; i < streak && cooldown < m_serverReadCooldownMaxMs; ++i)
        cooldown *= 2;
    return qMin<qint64>(cooldown, m_serverReadCooldownMaxMs);
}

void RtcController::refreshFromServer(const QString &roomId)
{
    if (roomId.isEmpty() || !supported())
        return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const int streak = m_serverReadStreak.value(roomId);
    const qint64 cooldown = serverReadCooldownFor(roomId);
    const auto last = m_lastServerReadMs.constFind(roomId);
    if (last != m_lastServerReadMs.cend() && now - *last < cooldown)
        return;
    if (m_lastServerReadMs.size() >= 64 && !m_lastServerReadMs.contains(roomId)) {
        m_lastServerReadMs.clear();
        m_serverReadStreak.clear();
    }
    m_lastServerReadMs.insert(roomId, now);
    m_serverReadStreak.insert(roomId, streak + 1);
    m_serverReadWanted.insert(roomId);
    if (m_roomsBeingRead.contains(roomId)) {
        m_pokedRooms.insert(roomId);
        if (m_pokeCoalesceMs > 0)
            m_pokeTimer.start(m_pokeCoalesceMs);
        else
            flushPokes();
        return;
    }
    refresh(roomId);
}

qint64 RtcController::serverReadCooldownRemainingMs(
    const QString &roomId) const
{
    const auto last = m_lastServerReadMs.constFind(roomId);
    if (last == m_lastServerReadMs.cend())
        return 0;
    const qint64 cooldown = serverReadCooldownFor(roomId);
    const qint64 elapsed =
        QDateTime::currentMSecsSinceEpoch() - *last;
    return elapsed < cooldown ? cooldown - elapsed : 0;
}

void RtcController::discover(const QString &roomId)
{
    if (!supported())
        return;
    const quint64 opId = m_client->rtcTransports(roomId);
    if (opId == 0)
        return;
    m_discoveryOp = opId;
    m_discoveryRoomId = roomId;
}

void RtcController::onSessionPoked(const QString &roomId)
{
    if (roomId.isEmpty() || !supported())
        return;
    m_pokedRooms.insert(roomId);
    if (m_pokeCoalesceMs <= 0) {
        flushPokes();
        return;
    }
    m_pokeTimer.start(m_pokeCoalesceMs);
}

void RtcController::flushPokes()
{
    const QSet<QString> rooms = std::move(m_pokedRooms);
    m_pokedRooms.clear();
    reapStaleReads();
    for (const QString &roomId : rooms) {
        if (m_roomsBeingRead.contains(roomId)) {
            m_pokedRooms.insert(roomId);
            continue;
        }
        refresh(roomId);
    }
    if (!m_pokedRooms.isEmpty() && m_pokeCoalesceMs > 0)
        m_pokeTimer.start(m_pokeCoalesceMs);
}

void RtcController::onSessionReadFailed(quint64 opId, const QString &roomId,
                                        const QString &category)
{
    Q_UNUSED(roomId)
    Q_UNUSED(category)
    const auto pending = m_pendingReads.find(opId);
    if (pending != m_pendingReads.end()) {
        const QString pendingRoom = pending->roomId;
        m_pendingReads.erase(pending);
        m_roomsBeingRead.remove(pendingRoom);
    }
}

void RtcController::onSessionReceived(quint64 opId,
                                      const RtcSessionData &session)
{
    const auto pending = m_pendingReads.constFind(opId);
    if (pending == m_pendingReads.cend())
        return;
    const PendingRead read = *pending;
    m_pendingReads.erase(pending);
    m_roomsBeingRead.remove(read.roomId);
    if (session.roomId != read.roomId)
        return;

    const RtcSessionData previous = m_sessions.value(session.roomId);
    m_sessions.insert(session.roomId, session);
    m_sessionReadAtMs.insert(session.roomId, read.dispatchedAtMs);
    if (session.source == QLatin1String("server")
        || session.source == QLatin1String("server-none")) {
        ++m_serverSnapshotCounts[session.roomId];
    }
    const auto logRead = [&session](QDebug log) {
        log << "session read room participants=" << session.participants.size()
            << "source=" << session.source
            << "rawEvents=" << session.rawMembershipEvents
            << "slotPresent=" << session.slotPresent
            << "slotClosed=" << session.slotClosed;
    };
    if (session.participants.isEmpty()
        && session.source == QLatin1String("store-no-session")) {
        if (lcRtc().isDebugEnabled())
            logRead(QMessageLogger(__FILE__, __LINE__, Q_FUNC_INFO).debug(lcRtc()));
    } else if (lcRtc().isInfoEnabled()) {
        logRead(QMessageLogger(__FILE__, __LINE__, Q_FUNC_INFO).info(lcRtc()));
    }

    const bool changed = previous.participants.size()
            != session.participants.size()
        || previous.slotClosed != session.slotClosed
        || previous.slotPresent != session.slotPresent
        || previous.focusServiceUrl != session.focusServiceUrl
        || previous.incompleteMembership != session.incompleteMembership
        || !std::equal(previous.participants.cbegin(),
                       previous.participants.cend(),
                       session.participants.cbegin(),
                       [](const RtcParticipant &a, const RtcParticipant &b) {
                           return a.userId == b.userId
                               && a.deviceId == b.deviceId
                               && a.rtcIdentity == b.rtcIdentity
                               && a.hashedRtcIdentity == b.hashedRtcIdentity
                               && a.protocolMemberId == b.protocolMemberId
                               && a.focusServiceUrl == b.focusServiceUrl
                               && a.focusSelection == b.focusSelection
                               && a.intent == b.intent
                               && a.displayName == b.displayName
                               && a.avatarMxc == b.avatarMxc
                               && a.protocol == b.protocol
                               && a.memberInstance == b.memberInstance
                               && a.authenticatedDevice == b.authenticatedDevice
                               && a.joinedAtMs == b.joinedAtMs
                               && a.authenticated == b.authenticated
                               && a.encrypted == b.encrypted;
                       });
    if (changed) {
        m_serverReadStreak.remove(session.roomId);
        ++m_membershipGenerations[session.roomId];
        Q_EMIT sessionChanged(session.roomId);
    }
    scheduleExpiryReread();
}

void RtcController::onSessionReadFinished(quint64 opId, bool ok,
                                          const QString &category)
{
    const auto pending = m_pendingReads.constFind(opId);
    if (pending == m_pendingReads.cend())
        return;
    const PendingRead read = *pending;
    m_pendingReads.erase(pending);
    m_roomsBeingRead.remove(read.roomId);
    qCInfo(lcRtc) << "session read ended without a payload"
                  << "ok=" << ok << "category=" << category;
}

bool RtcController::expiryReadDue(const QString &roomId, qint64 expiresAtMs,
                                  qint64 nowMs) const
{
    return expiresAtMs <= nowMs
        && expiresAtMs > m_sessionReadAtMs.value(roomId, 0);
}

void RtcController::scheduleExpiryReread()
{
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    qint64 next = 0;
    for (auto it = m_sessions.cbegin(); it != m_sessions.cend(); ++it) {
        const qint64 readAt = m_sessionReadAtMs.value(it.key(), 0);
        for (const RtcParticipant &p : it->participants) {
            if (p.expiresAtMs <= readAt
                || p.expiresAtMs - now > kMaxExpiryWatchMs)
                continue;
            if (next == 0 || p.expiresAtMs < next)
                next = p.expiresAtMs;
        }
    }
    if (next == 0) {
        m_expiryTimer.stop();
        return;
    }
    const qint64 delay =
        qMax(next + kExpiryRereadGraceMs - now, kExpiryRereadFloorMs);
    m_expiryTimer.start(static_cast<int>(delay));
}

void RtcController::rereadExpiredSessions()
{
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QStringList rooms;
    for (auto it = m_sessions.cbegin(); it != m_sessions.cend(); ++it) {
        for (const RtcParticipant &p : it->participants) {
            if (expiryReadDue(it.key(), p.expiresAtMs, now)) {
                rooms.append(it.key());
                break;
            }
        }
    }
    for (const QString &roomId : std::as_const(rooms))
        m_sessionReadAtMs.insert(roomId, now);
    for (const QString &roomId : std::as_const(rooms))
        onSessionPoked(roomId);
    scheduleExpiryReread();
}

void RtcController::onTransportsReceived(quint64 opId, bool serverAnswered,
                                          const QString &category,
                                          const QStringList &serverServiceUrls,
                                          const QString &participantFocusUrl)
{
    if (opId != m_discoveryOp)
        return;
    const QString discoveredRoom = m_discoveryRoomId;
    m_discoveryOp = 0;
    m_discovered = true;
    m_serverAnswered = serverAnswered;
    m_serviceUrls = serverServiceUrls;
    if (!discoveredRoom.isEmpty()) {
        if (participantFocusUrl.isEmpty())
            m_participantFocus.remove(discoveredRoom);
        else
            m_participantFocus.insert(discoveredRoom, participantFocusUrl);
    }
    m_availabilityCategory =
        (!serverServiceUrls.isEmpty() || !participantFocusUrl.isEmpty())
        ? QString()
        : category;
    Q_EMIT availabilityChanged();
}

int RtcController::participantCount(const QString &roomId) const
{
    const auto it = m_sessions.constFind(roomId);
    if (it == m_sessions.cend() || it->slotClosed)
        return 0;
    return it->participants.size();
}

int RtcController::authoritativeParticipantCount(const QString &roomId) const
{
    const auto it = m_sessions.constFind(roomId);
    if (it == m_sessions.cend())
        return -1;
    if (it->source != QLatin1String("store")
        && it->source != QLatin1String("server")
        && it->source != QLatin1String("server-none"))
        return -1;
    if (it->rawMembershipCapped || it->incompleteMembership)
        return -1;
    return it->slotClosed ? 0 : int(it->participants.size());
}

bool RtcController::membershipIncomplete(const QString &roomId) const
{
    const auto it = m_sessions.constFind(roomId);
    return it != m_sessions.cend()
        && (it->incompleteMembership || it->rawMembershipCapped);
}

bool RtcController::membershipViewComplete(const QString &roomId) const
{
    const auto it = m_sessions.constFind(roomId);
    if (it == m_sessions.cend())
        return false;
    if (it->source != QLatin1String("store")
        && it->source != QLatin1String("server")
        && it->source != QLatin1String("server-none"))
        return false;
    if (it->slotClosed)
        return true;
    // Rust truncates the read and the aggregated member list at these caps;
    // at either cap a missing member cannot be told apart from truncation.
    return !it->rawMembershipCapped
        && !it->incompleteMembership
        && it->rawMembershipEvents < kMembershipRawEventCap
        && it->participants.size() < kMembershipMemberCap;
}

bool RtcController::hasLiveSession(const QString &roomId) const
{
    const auto it = m_sessions.constFind(roomId);
    return it != m_sessions.cend() && it->live();
}

bool RtcController::hasStableParticipants(const QString &roomId) const
{
    const auto it = m_sessions.constFind(roomId);
    if (it == m_sessions.cend() || it->slotClosed)
        return false;
    return std::any_of(it->participants.cbegin(), it->participants.cend(),
                       [](const RtcParticipant &p) {
                           const qint64 expiry = p.expiresAtMs;
                           return (expiry == 0
                                   || expiry > QDateTime::currentMSecsSinceEpoch())
                               && !p.ownDevice
                               && p.protocol == QLatin1String("stable4143");
                       });
}

bool RtcController::hasEndedSession(const QString &roomId) const
{
    const auto it = m_sessions.constFind(roomId);
    return it != m_sessions.cend() && it->slotClosed
        && !it->participants.isEmpty();
}

bool RtcController::ownUserInSession(const QString &roomId) const
{
    const auto it = m_sessions.constFind(roomId);
    if (it == m_sessions.cend() || it->slotClosed)
        return false;
    return std::any_of(it->participants.cbegin(), it->participants.cend(),
                       [](const RtcParticipant &p) { return p.ownUser; });
}

bool RtcController::ownDeviceInSession(const QString &roomId) const
{
    const auto it = m_sessions.constFind(roomId);
    if (it == m_sessions.cend() || it->slotClosed)
        return false;
    return std::any_of(it->participants.cbegin(), it->participants.cend(),
                       [](const RtcParticipant &p) { return p.ownDevice; });
}

bool RtcController::hasVideoIntent(const QString &roomId) const
{
    const auto it = m_sessions.constFind(roomId);
    if (it == m_sessions.cend() || it->slotClosed)
        return false;
    return std::any_of(
        it->participants.cbegin(), it->participants.cend(),
        [](const RtcParticipant &p) {
            return p.intent == QLatin1String("video");
        });
}

QString RtcController::identityForMembership(
    const QString &roomId, const QString &membershipEventId,
    const QString &sender) const
{
    if (membershipEventId.isEmpty() || sender.isEmpty())
        return {};
    const auto it = m_sessions.constFind(roomId);
    if (it == m_sessions.cend())
        return {};
    for (const RtcParticipant &participant : it->participants) {
        if (participant.membershipEventId != membershipEventId)
            continue;
        if (participant.userId != sender)
            return {};
        return participant.rtcIdentity;
    }
    return {};
}

bool RtcController::knowsMembership(const QString &roomId,
                                    const QString &membershipEventId) const
{
    if (membershipEventId.isEmpty())
        return false;
    const auto it = m_sessions.constFind(roomId);
    if (it == m_sessions.cend())
        return false;
    for (const RtcParticipant &participant : it->participants) {
        if (participant.membershipEventId == membershipEventId)
            return true;
    }
    return false;
}

QString RtcController::ownMembershipEventId(const QString &roomId) const
{
    const auto it = m_sessions.constFind(roomId);
    if (it == m_sessions.cend())
        return {};
    for (const RtcParticipant &participant : it->participants) {
        if (participant.ownDevice)
            return participant.membershipEventId;
    }
    return {};
}

QVariantList RtcController::participants(const QString &roomId, int max) const
{
    QVariantList out;
    const auto it = m_sessions.constFind(roomId);
    if (it == m_sessions.cend() || it->slotClosed)
        return out;
    const int limit = max > 0 ? std::min(max, kMaxPresentedParticipants)
                              : kMaxPresentedParticipants;
    for (const RtcParticipant &participant : it->participants) {
        if (out.size() >= limit)
            break;
        QVariantMap row;
        row.insert(QStringLiteral("userId"), participant.userId);
        row.insert(QStringLiteral("intent"), participant.intent);
        row.insert(QStringLiteral("displayName"), participant.displayName);
        row.insert(QStringLiteral("avatarMxc"), participant.avatarMxc);
        row.insert(QStringLiteral("ownUser"), participant.ownUser);
        row.insert(QStringLiteral("ownDevice"), participant.ownDevice);
        row.insert(QStringLiteral("joinedAtMs"), participant.joinedAtMs);
        out.append(row);
    }
    return out;
}

QString RtcController::rtcIdentityFor(const QString &roomId,
                                      const QString &userId,
                                      const QString &deviceId) const
{
    const auto it = m_sessions.constFind(roomId);
    if (it == m_sessions.cend() || it->slotClosed)
        return {};
    if (userId.isEmpty() || deviceId.isEmpty())
        return {};
    for (const RtcParticipant &participant : it->participants) {
        if (participant.userId == userId
            && participant.deviceId == deviceId) {
            return participant.rtcIdentity;
        }
    }
    return {};
}

bool RtcController::hasMembershipDevice(const QString &roomId,
                                        const QString &userId,
                                        const QString &deviceId) const
{
    const auto it = m_sessions.constFind(roomId);
    if (it == m_sessions.cend() || it->slotClosed)
        return false;
    if (userId.isEmpty() || deviceId.isEmpty())
        return false;
    for (const RtcParticipant &participant : it->participants) {
        if (participant.userId != userId)
            continue;
        if (participant.deviceId == deviceId
            || participant.deviceId.isEmpty()) {
            return true;
        }
    }
    return false;
}

QVariantMap RtcController::participantForIdentity(
    const QString &roomId, const QString &identity) const
{
    QVariantMap out;
    if (identity.isEmpty())
        return out;
    const auto it = m_sessions.constFind(roomId);
    if (it == m_sessions.cend() || it->slotClosed) {
        noteUnresolvedIdentity(roomId, identity,
                               QStringLiteral("no live session"));
        return out;
    }
    int plainTried = 0;
    int sessionHashTried = 0;
    int stickyHashTried = 0;
    for (const RtcParticipant &participant : it->participants) {
        if (participant.wireFormat == QLatin1String("rtc"))
            ++stickyHashTried;
        else
            ++plainTried;
        if (!participant.hashedRtcIdentity.isEmpty())
            ++sessionHashTried;
    }

    // A salted hash is bound to the sender, so it outranks an event-content
    // rtcIdentity/memberInstance claim. Within the winning class a row with
    // SDK-proven device identity cannot be made ambiguous by an unproven one.
    const auto proven = [](const RtcParticipant &participant) {
        return !participant.authenticatedDevice.isEmpty();
    };
    const auto consider = [&proven](const RtcParticipant *&matched,
                                    const RtcParticipant &candidate) {
        if (!matched) {
            matched = &candidate;
            return true;
        }
        if (proven(*matched) != proven(candidate)) {
            if (!proven(*matched))
                matched = &candidate;
            return true;
        }
        // A duplicate member id under two devices can produce the same hash.
        // Do not bind a key ring to whichever membership happened to sort first.
        return matched->userId == candidate.userId
            && matched->deviceId == candidate.deviceId;
    };
    const auto ambiguous = [&]() {
        noteUnresolvedIdentity(roomId, identity,
                               QStringLiteral("ambiguous membership match"));
        return QVariantMap{};
    };

    const RtcParticipant *matched = nullptr;
    for (const RtcParticipant &participant : it->participants) {
        if (participant.hashedRtcIdentity != identity)
            continue;
        if (!consider(matched, participant))
            return ambiguous();
    }
    if (!matched) {
        for (const RtcParticipant &participant : it->participants) {
            if (participant.rtcIdentity != identity
                && (participant.memberInstance.isEmpty()
                    || participant.memberInstance != identity))
                continue;
            if (!consider(matched, participant))
                return ambiguous();
        }
    }
    if (matched) {
        if (m_resolvedIdentities.size() < 256)
            m_resolvedIdentities.insert(identity);
        m_unresolvedEpisodes.remove(identity);
        out.insert(QStringLiteral("userId"), matched->userId);
        out.insert(QStringLiteral("deviceId"), matched->deviceId);
        out.insert(QStringLiteral("displayName"), matched->displayName);
        out.insert(QStringLiteral("avatarMxc"), matched->avatarMxc);
        out.insert(QStringLiteral("ownUser"), matched->ownUser);
        out.insert(QStringLiteral("ownDevice"), matched->ownDevice);
        out.insert(QStringLiteral("focusServiceUrl"), matched->focusServiceUrl);
        out.insert(QStringLiteral("joinedAtMs"), matched->joinedAtMs);
        out.insert(QStringLiteral("wireFormat"), matched->wireFormat);
        out.insert(QStringLiteral("protocol"), matched->protocol);
        out.insert(QStringLiteral("memberInstance"), matched->memberInstance);
        out.insert(QStringLiteral("rtcIdentity"), matched->rtcIdentity);
        out.insert(QStringLiteral("hashedRtcIdentity"),
                   matched->hashedRtcIdentity);
        return out;
    }
    noteUnresolvedIdentity(roomId, identity,
                           QStringLiteral("no membership matched it; tried plain=%1 sessionHash=%2 stickyHash=%3")
                               .arg(plainTried).arg(sessionHashTried).arg(stickyHashTried));
    return out;
}

/// Logs once that an SFU identity could not be resolved to a Matrix device.
///
/// The identity is not opaque (by default `<user id>:<device id>`), so this
/// local log line carries a third-party Matrix id: a deliberate widening
/// recorded in docs/privacy.md, needed to correlate diagnostics. No key
/// material, tokens or room content; the support-diagnostics export is held
/// to a stricter bar.
void RtcController::noteUnresolvedIdentity(const QString &roomId,
                                           const QString &identity,
                                           const QString &reason) const
{
    // Keyed on the identity alone: the reason's participant counts change at
    // every join and leave, and must not spawn a fresh episode each time.
    if (m_resolvedIdentities.contains(identity)
        || m_unresolvedIdentitiesLogged.contains(identity)
        || m_unresolvedIdentitiesLogged.size() >= 256) {
        return;
    }
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const quint64 generation = m_membershipGenerations.value(roomId, 0);
    const quint64 serverSnapshots = m_serverSnapshotCounts.value(roomId, 0);
    const auto episode = m_unresolvedEpisodes.find(identity);
    if (episode == m_unresolvedEpisodes.end()) {
        if (m_unresolvedEpisodes.size() < 256)
            m_unresolvedEpisodes.insert(identity,
                                        {now, generation, serverSnapshots});
        return;
    }
    if (now - episode->firstSeenMs < m_unresolvedIdentityGraceMs)
        return;
    // Membership churn settles on a changed snapshot or a fresh server read,
    // which the key lane requests on exactly this gap; the snapshot this
    // episode started against alone cannot prove the identity is absent.
    const auto session = m_sessions.constFind(roomId);
    const bool settled = session == m_sessions.cend() || session->slotClosed
        || generation != episode->membershipGeneration
        || serverSnapshots != episode->serverSnapshots;
    if (!settled)
        return;
    m_unresolvedIdentitiesLogged.insert(identity);
    qCWarning(lcRtc) << "call diagnosis: the SFU participant" << identity
                     << "could NOT be resolved to a Matrix user and device ("
                     << reason
                     << ") — no media key can be addressed to them and their "
                        "media cannot be decrypted";
}

void RtcController::forgetUnresolvedIdentityDiagnostics()
{
    m_unresolvedIdentitiesLogged.clear();
    m_resolvedIdentities.clear();
    m_unresolvedEpisodes.clear();
}

QString RtcController::mediaKeyTargetsJson(const QString &roomId) const
{
    const auto it = m_sessions.constFind(roomId);
    if (it == m_sessions.cend() || it->slotClosed)
        return QStringLiteral("[]");
    QJsonArray targets;
    for (const RtcParticipant &participant : it->participants) {
        if (participant.ownDevice)
            continue;
        if (participant.userId.isEmpty() || participant.deviceId.isEmpty())
            continue;
        if (targets.size() >= kMaxPresentedParticipants)
            break;
        QJsonObject target;
        target.insert(QStringLiteral("user_id"), participant.userId);
        target.insert(QStringLiteral("device_id"), participant.deviceId);
        targets.append(target);
    }
    return QString::fromUtf8(
        QJsonDocument(targets).toJson(QJsonDocument::Compact));
}

QStringList RtcController::participantUserIds(const QString &roomId,
                                               int max) const
{
    QStringList out;
    const auto it = m_sessions.constFind(roomId);
    if (it == m_sessions.cend() || it->slotClosed)
        return out;
    const int limit = max > 0 ? std::min(max, kMaxPresentedParticipants)
                              : kMaxPresentedParticipants;
    for (const RtcParticipant &participant : it->participants) {
        if (out.size() >= limit)
            break;
        if (!out.contains(participant.userId))
            out.append(participant.userId);
    }
    return out;
}

QVariantList RtcController::participantFaces(const QString &roomId,
                                              int max) const
{
    QVariantList out;
    const auto it = m_sessions.constFind(roomId);
    if (it == m_sessions.cend() || it->slotClosed)
        return out;
    const int limit = max > 0 ? std::min(max, kMaxPresentedParticipants)
                              : kMaxPresentedParticipants;
    QStringList seen;
    for (const RtcParticipant &participant : it->participants) {
        if (out.size() >= limit)
            break;
        if (seen.contains(participant.userId))
            continue;
        seen.append(participant.userId);
        QVariantMap row;
        row.insert(QStringLiteral("userId"), participant.userId);
        row.insert(QStringLiteral("displayName"), participant.displayName);
        row.insert(QStringLiteral("avatarMxc"), participant.avatarMxc);
        out.append(row);
    }
    return out;
}

QVariantList RtcController::ownOtherDeviceCandidates(const QString &roomId) const
{
    QVariantList out;
    if (!m_client || roomId.isEmpty() || roomId != m_currentRoom)
        return out;
    const auto session = m_sessions.constFind(roomId);
    if (session == m_sessions.cend() || session->slotClosed)
        return out;
    const QString ownUser = m_client->currentUserId();
    const QString ownDevice = m_client->currentDeviceId();
    if (ownUser.isEmpty() || ownDevice.isEmpty())
        return out;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();

    struct Candidate {
        RtcMembershipHandle handle;
        QString userId;
        QString deviceId;
        QString displayName;
        bool trusted = false;
    };
    QHash<QString, Candidate> newest;
    for (const RtcParticipant &participant : session->participants) {
        if (participant.userId != ownUser || participant.deviceId.isEmpty())
            continue;
        if (participant.ownDevice || participant.deviceId == ownDevice)
            continue;
        if (participant.expiresAtMs <= now)
            continue;
        const auto handle = membershipHandleFor(participant);
        if (!handle)
            continue;
        QString key = handle->protocol + QChar(0x1f) + participant.deviceId;
        // Stable members on one device are separate instances; a legacy device
        // has one slot and a reused ID keeps only its newest join.
        if (handle->protocol == QLatin1String("stable4143"))
            key += QChar(0x1f) + handle->memberId;
        const auto existing = newest.constFind(key);
        if (existing != newest.cend()
            && existing->handle.joinedAtMs >= handle->joinedAtMs) {
            continue;
        }
        Candidate candidate;
        candidate.handle = *handle;
        candidate.userId = participant.userId;
        candidate.deviceId = participant.deviceId;
        candidate.displayName = participant.displayName;
        // Content-claimed device ids never authenticate; Rust rechecks the Olm sender and cross-signing on every handoff send/receive.
        candidate.trusted = m_deviceTrustResolver
            && m_deviceTrustResolver(participant.userId, participant.deviceId);
        newest.insert(key, candidate);
    }

    QVector<Candidate> candidates;
    candidates.reserve(newest.size());
    for (const Candidate &candidate : std::as_const(newest))
        candidates.append(candidate);
    std::sort(candidates.begin(), candidates.end(),
              [](const Candidate &left, const Candidate &right) {
                  if (left.handle.joinedAtMs != right.handle.joinedAtMs)
                      return left.handle.joinedAtMs < right.handle.joinedAtMs;
                  if (left.userId != right.userId)
                      return left.userId < right.userId;
                  if (left.deviceId != right.deviceId)
                      return left.deviceId < right.deviceId;
                  if (left.handle.protocol != right.handle.protocol)
                      return left.handle.protocol < right.handle.protocol;
                  return left.handle.memberId < right.handle.memberId;
              });
    for (const Candidate &candidate : std::as_const(candidates)) {
        if (out.size() >= kMaxPresentedParticipants)
            break;
        QVariantMap row;
        row.insert(QStringLiteral("protocol"), candidate.handle.protocol);
        row.insert(QStringLiteral("memberId"), candidate.handle.memberId);
        row.insert(QStringLiteral("joinedAtMs"), candidate.handle.joinedAtMs);
        row.insert(QStringLiteral("userId"), candidate.userId);
        row.insert(QStringLiteral("deviceId"), candidate.deviceId);
        row.insert(QStringLiteral("displayName"), candidate.displayName);
        row.insert(QStringLiteral("trusted"), candidate.trusted);
        out.append(row);
    }
    return out;
}

QVariantMap RtcController::ownMembership(const QString &roomId) const
{
    QVariantMap out;
    const auto it = m_sessions.constFind(roomId);
    if (it == m_sessions.cend() || it->slotClosed)
        return out;
    std::optional<RtcMembershipHandle> best;
    QString bestDevice;
    for (const RtcParticipant &participant : it->participants) {
        if (!participant.ownDevice)
            continue;
        const auto handle = membershipHandleFor(participant);
        if (!handle)
            continue;
        if (best && best->joinedAtMs >= handle->joinedAtMs)
            continue;
        best = handle;
        bestDevice = participant.deviceId;
    }
    if (!best)
        return out;
    out.insert(QStringLiteral("protocol"), best->protocol);
    out.insert(QStringLiteral("memberId"), best->memberId);
    out.insert(QStringLiteral("joinedAtMs"), best->joinedAtMs);
    out.insert(QStringLiteral("deviceId"), bestDevice);
    return out;
}

QString RtcController::focusUrlFor(const QString &roomId) const
{
    const QString oldest = sessionFocusFor(roomId);
    if (!usesLegacyFocusFor(roomId) && !ownFocusUrlFor().isEmpty())
        return ownFocusUrlFor();
    if (!oldest.isEmpty())
        return oldest;
    if (!ownFocusUrlFor().isEmpty())
        return ownFocusUrlFor();
    return m_participantFocus.value(roomId);
}

QString RtcController::ownFocusUrlFor() const
{
    return m_serviceUrls.isEmpty() ? QString() : m_serviceUrls.first();
}

bool RtcController::usesLegacyFocusFor(const QString &roomId) const
{
    const auto session = m_sessions.constFind(roomId);
    if (session == m_sessions.cend() || session->slotClosed)
        return false;
    for (const RtcParticipant &member : session->participants) {
        const qint64 expiry = member.expiresAtMs;
        if ((expiry == 0 || expiry > QDateTime::currentMSecsSinceEpoch())
            && !member.ownDevice
            && member.focusSelection != QLatin1String("multi_sfu"))
            return true;
    }
    return false;
}

bool RtcController::legacyFocusAllowsFreshMembership(const QString &roomId) const
{
    if (!usesLegacyFocusFor(roomId))
        return true;
    const auto session = m_sessions.constFind(roomId);
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const auto &members = session->participants;
    const auto isLive = [now](const RtcParticipant &member) {
        return member.expiresAtMs == 0 || member.expiresAtMs > now;
    };
    const auto oldest = std::find_if(members.cbegin(), members.cend(), isLive);
    return oldest != members.cend() && !oldest->ownDevice
        && std::any_of(std::next(oldest), members.cend(),
                       [&](const RtcParticipant &member) {
                           return member.ownDevice && isLive(member);
                       });
}

QStringList RtcController::subscriberFocusUrlsFor(const QString &roomId) const
{
    QStringList urls;
    const auto session = m_sessions.constFind(roomId);
    if (session == m_sessions.cend() || session->slotClosed)
        return urls;
    const QString oldest = sessionFocusFor(roomId);
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    for (const RtcParticipant &member : session->participants) {
        if (member.ownDevice
            || (member.expiresAtMs > 0 && member.expiresAtMs <= now))
            continue;
        const QString url = member.focusSelection == QLatin1String("multi_sfu")
            ? member.focusServiceUrl
            : member.focusSelection == QLatin1String("oldest_membership")
                ? oldest : QString();
        const auto sameFocus = [&url](const QString &existing) {
            return sameFocusUrl(existing, url);
        };
        if (!url.isEmpty() && std::none_of(urls.cbegin(), urls.cend(), sameFocus)
            && urls.size() < 8)
            urls.append(url);
    }
    return urls;
}

bool RtcController::sameFocusUrl(const QString &left, const QString &right)
{
    if (left == right)
        return true;
    QUrl a(left);
    QUrl b(right);
    if (!a.isValid() || !b.isValid() || a.isEmpty() || b.isEmpty())
        return false;
    a = a.adjusted(QUrl::NormalizePathSegments);
    b = b.adjusted(QUrl::NormalizePathSegments);
    if (a.scheme() == QLatin1String("https") && a.port() == 443)
        a.setPort(-1);
    if (b.scheme() == QLatin1String("https") && b.port() == 443)
        b.setPort(-1);
    if (a.path().isEmpty())
        a.setPath(QStringLiteral("/"));
    if (b.path().isEmpty())
        b.setPath(QStringLiteral("/"));
    return a == b;
}

RtcController::JoinBlock RtcController::joinBlock(const QString &roomId) const
{
    if (!supported())
        return JoinBlock::Unsupported;
    if (m_client->networkRouteActive())
        return JoinBlock::NetworkRoute;
    const auto it = m_sessions.constFind(roomId);
    if (it != m_sessions.cend() && it->slotClosed)
        return JoinBlock::SessionClosed;
    if (!transportReachableFor(roomId)) {
        if (!m_discovered)
            return JoinBlock::Undiscovered;
        return m_serverAnswered ? JoinBlock::NoTransport
                                : JoinBlock::DiscoveryFailed;
    }
    if (roomEncrypted(roomId) && !m_mediaEncryption)
        return JoinBlock::MediaEncryptionUnavailable;
    if (!m_mediaAvailable)
        return JoinBlock::NoMediaTransport;
    if (publishRefused(roomId))
        return JoinBlock::NoPermission;
    if (it != m_sessions.cend() && roomEncrypted(roomId)) {
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        for (const RtcParticipant &participant : it->participants) {
            if (participant.expiresAtMs > 0 && participant.expiresAtMs <= now)
                continue;
            const bool stableMember =
                participant.protocol == QLatin1String("stable4143")
                || participant.wireFormat == QLatin1String("rtc");
            if (stableMember && participant.authenticatedDevice.isEmpty())
                return JoinBlock::UnresolvedTrust;
        }
    }
    return JoinBlock::None;
}

QString RtcController::joinBlockReason(const QString &roomId) const
{
    switch (joinBlock(roomId)) {
    case JoinBlock::None:             return QString();
    case JoinBlock::Unsupported:      return QStringLiteral("unsupported");
    case JoinBlock::Undiscovered:     return QStringLiteral("undiscovered");
    case JoinBlock::NoTransport:      return QStringLiteral("no_transport");
    case JoinBlock::DiscoveryFailed:  return QStringLiteral("discovery_failed");
    case JoinBlock::SessionClosed:    return QStringLiteral("session_closed");
    case JoinBlock::NoMediaTransport: return QStringLiteral("no_media_transport");
    case JoinBlock::NetworkRoute:     return QStringLiteral("network_route");
    case JoinBlock::NoPermission:      return QStringLiteral("no_permission");
    case JoinBlock::MediaEncryptionUnavailable:
        return QStringLiteral("media_encryption_unavailable");
    case JoinBlock::UnresolvedTrust:
        return QStringLiteral("unresolved_trust");
    }
    return QStringLiteral("unsupported");
}

void RtcController::setStableQualified(bool qualified)
{
    if (m_stableQualified == qualified)
        return;
    m_stableQualified = qualified;
    Q_EMIT availabilityChanged();
}

RtcController::Capability RtcController::capabilityFor(const QString &roomId) const
{
    switch (joinBlock(roomId)) {
    case JoinBlock::Unsupported:      return Capability::Unsupported;
    case JoinBlock::Undiscovered:     return Capability::Undiscovered;
    case JoinBlock::NoTransport:      return Capability::NoTransport;
    case JoinBlock::DiscoveryFailed:  return Capability::DiscoveryFailed;
    case JoinBlock::SessionClosed:    return Capability::ClosedSlot;
    case JoinBlock::NoMediaTransport: return Capability::NoMediaTransport;
    case JoinBlock::NetworkRoute:     return Capability::NetworkRoute;
    case JoinBlock::NoPermission:     return Capability::NoPermission;
    case JoinBlock::MediaEncryptionUnavailable:
        return Capability::MediaEncryptionUnavailable;
    case JoinBlock::UnresolvedTrust:  return Capability::UnresolvedTrust;
    case JoinBlock::None:             break;
    }
    const auto it = m_sessions.constFind(roomId);
    if (it == m_sessions.cend())
        return Capability::LegacyAvailable;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    bool hasStable = false;
    for (const RtcParticipant &participant : it->participants) {
        if (participant.expiresAtMs > 0 && participant.expiresAtMs <= now)
            continue;
        const bool stableMember =
            participant.protocol == QLatin1String("stable4143")
            || participant.wireFormat == QLatin1String("rtc");
        if (!stableMember)
            continue;
        hasStable = true;
    }
    if (hasStable && m_stableQualified)
        return Capability::StableAvailable;
    return Capability::LegacyAvailable;
}

QString RtcController::capabilityReason(const QString &roomId) const
{
    switch (capabilityFor(roomId)) {
    case Capability::LegacyAvailable: return QStringLiteral("legacy_available");
    case Capability::StableAvailable: return QStringLiteral("stable_available");
    case Capability::DiscoveryFailed: return QStringLiteral("discovery_failed");
    case Capability::Unsupported:     return QStringLiteral("unsupported");
    case Capability::ClosedSlot:      return QStringLiteral("closed_slot");
    case Capability::UnresolvedTrust: return QStringLiteral("unresolved_trust");
    case Capability::Undiscovered:    return QStringLiteral("undiscovered");
    case Capability::NoTransport:     return QStringLiteral("no_transport");
    case Capability::NoMediaTransport: return QStringLiteral("no_media_transport");
    case Capability::NetworkRoute:    return QStringLiteral("network_route");
    case Capability::NoPermission:    return QStringLiteral("no_permission");
    case Capability::MediaEncryptionUnavailable:
        return QStringLiteral("media_encryption_unavailable");
    }
    return QStringLiteral("unsupported");
}
