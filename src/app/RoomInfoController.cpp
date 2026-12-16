#include "app/RoomInfoController.h"

#include <QLoggingCategory>

Q_LOGGING_CATEGORY(lcRoomInfo, "lightning.roominfo")

#include "matrix/MatrixClient.h"
#include "matrix/PresentableName.h"
#include "matrix/RoomAliasRules.h"

#include <QHash>
#include <QUrl>

#include <algorithm>
#include <functional>
#include <utility>

namespace {

// The level rooms::CREATOR_POWER_LEVEL reports for a room creator (MSC4289,
// room version 12): 2^53, above every finite level (at most 2^53 - 1). A
// creator's power is not in m.room.power_levels, so no power-level event can
// lower it.
constexpr qlonglong kCreatorPowerLevel = qlonglong(1) << 53;

}

RoomInfoController::RoomInfoController(QObject *parent)
    : QObject(parent)
{
    // Bounded sweep: a result the client never delivers must not hold the
    // room-info spinner for ever.
    m_pendingSweep.setInterval(1000);
    connect(&m_pendingSweep, &QTimer::timeout, this,
            &RoomInfoController::expireRoomOps);
    m_mutualSummaryClock.start();
    // Coalesces member-event bursts into one rescan per recently shown hint;
    // hints nobody asked for within the window are dropped instead.
    m_mutualSummaryRefresh.setSingleShot(true);
    m_mutualSummaryRefresh.setInterval(2000);
    connect(&m_mutualSummaryRefresh, &QTimer::timeout, this, [this] {
        const qint64 now = m_mutualSummaryClock.elapsed();
        const bool aged = m_mutualSummaryAsked.removeIf([&](const auto &asked) {
            return now - asked.value() > m_mutualHintWindowMs;
        }) > 0;
        if (aged) {
            // A hint still on screen asks again from this signal; only the
            // ones that do not are dropped.
            ++m_mutualSummaryRevision;
            Q_EMIT mutualSummariesChanged();
        }
        m_mutualSummaries.removeIf([this](const auto &summary) {
            return !m_mutualSummaryAsked.contains(summary.key());
        });
        const QStringList users = m_mutualSummaryAsked.keys();
        for (const QString &user : users)
            startMutualSummaryScan(user);
    });
}

void RoomInfoController::setClient(MatrixClient *client)
{
    if (m_client == client)
        return;
    const quint64 clientGeneration = ++m_clientGeneration;
    retireRoomOps();
    if (m_client)
        m_client->disconnect(this);
    m_client = client;
    clearMutualSummaries();
    m_joinedSpacesCache.clear();
    m_joinedSpacesDirty = true;
    if (m_client) {
        connect(m_client, &MatrixClient::roomsChanged, this,
                [this] { m_joinedSpacesDirty = true; });
        connect(m_client, &MatrixClient::roomProfileResult, this,
                [this, clientGeneration](quint64 opId, const QString &roomId, const QString &,
                       bool ok, const QString &error) {
                    if (clientGeneration != m_clientGeneration)
                        return;
                    // Another room's answer must not clear this panel's
                    // pending state; the user may have moved on.
                    const matrix::pending::Settled settled =
                        settleRoomOp(opId, ok);
                    if (settled.context.kind
                        != QLatin1String("room_profile")) {
                        return;
                    }
                    if (settled.verdict
                        == matrix::pending::Settlement::Late) {
                        // The deadline already reported no answer; a late
                        // success is shown by refreshed facts, not a second
                        // completion.
                        if (ok && m_profileErrorOps.remove(opId)
                            && m_profileErrorOps.isEmpty())
                            m_profileError.clear();
                        Q_EMIT roomProfileChanged();
                        if (roomId == m_roomId)
                            refreshMembers();
                        return;
                    }
                    if (settled.verdict
                        != matrix::pending::Settlement::Won)
                        return;
                    if (roomId != m_roomId)
                        return;
                    if (m_profileOps > 0)
                        --m_profileOps;
                    if (!ok) {
                        m_profileErrorOps.insert(opId);
                        m_profileError = error.isEmpty()
                            ? tr("The server did not accept the change.")
                            : error;
                    }
                    Q_EMIT roomProfileChanged();
                });
        connect(m_client, &MatrixClient::roomMembersReceived,
                this, &RoomInfoController::onRoomMembersReceived);
        connect(m_client, &MatrixClient::roomEditFinished,
                this, &RoomInfoController::onRoomEditFinished);
        connect(m_client, &MatrixClient::roomDirectoryVisibilityReceived, this,
                [this](const QString &roomId, bool ok, bool published) {
                    if (roomId != m_roomId)
                        return;
                    const int next = ok ? (published ? 1 : 0) : -1;
                    if (next == m_directoryPublished)
                        return;
                    m_directoryPublished = next;
                    Q_EMIT directoryVisibilityChanged();
                });
        connect(m_client, &MatrixClient::roomLeaveFinished,
                this, &RoomInfoController::onRoomLeaveFinished);
        connect(m_client, &MatrixClient::moderationFinished,
                this, [this, clientGeneration](quint64 opId,
                                               const QString &roomId,
                                               const QString &userId,
                                               const QString &op, bool ok,
                                               const QString &category) {
            if (clientGeneration == m_clientGeneration)
                onModerationFinished(opId, roomId, userId, op, ok, category);
        });
        connect(m_client, &MatrixClient::powerLevelChangeFinished,
                this, &RoomInfoController::onPowerLevelChangeFinished);
        connect(m_client, &MatrixClient::roomPowerMatrixFinished,
                this, &RoomInfoController::onPowerMatrixFinished);
        connect(m_client, &MatrixClient::inviteUserFinished,
                this, &RoomInfoController::onInviteUserFinished);
        connect(m_client, &MatrixClient::inviteBatchFinished,
                this, &RoomInfoController::onInviteBatchFinished);
        connect(m_client, &MatrixClient::mutualRoomsReceived, this,
                [this](quint64 opId, const QString &userId,
                       const QVariantList &rooms, bool complete) {
            const QString summaryUser = m_mutualSummaryOps.take(opId);
            if (!m_mutualSummaryStarting.isEmpty()
                && userId == m_mutualSummaryStarting) {
                m_mutualSummaryStartAnswered = true;
                storeMutualSummary(userId, rooms, complete);
            } else if (opId != 0 && summaryUser == userId) {
                storeMutualSummary(userId, rooms, complete);
            }
            // Match op and user, so a late answer for a closed card never
            // populates the next one.
            if (opId == 0 || opId != m_mutualRoomsOp
                || userId != m_mutualRoomsUser)
                return;
            m_mutualRoomsOp = 0;
            m_mutualRooms = rooms;
            Q_EMIT mutualRoomsChanged();
        });
        connect(m_client, &MatrixClient::memberJoinDateReceived, this,
                [this](quint64 opId, const QString &roomId,
                       const QString &userId, qint64 joinedAtMs) {
            if (opId == 0 || opId != m_memberJoinedOp
                || roomId != m_roomId || userId != m_memberJoinedUser)
                return;
            m_memberJoinedOp = 0;
            m_memberJoinedAtMs = joinedAtMs > 0 ? double(joinedAtMs) : 0;
            Q_EMIT memberJoinDateChanged();
        });
        connect(m_client, &MatrixClient::roomMemberEventSeen,
                this, &RoomInfoController::onMembersChanged);
        const auto refreshMutualHints = [this] {
            if (!m_mutualSummaryAsked.isEmpty()
                && !m_mutualSummaryRefresh.isActive())
                m_mutualSummaryRefresh.start();
        };
        connect(m_client, &MatrixClient::roomMemberEventSeen, this,
                refreshMutualHints);
        // A member list that finishes loading can reveal shared rooms too.
        connect(m_client, &MatrixClient::roomMembersReceived, this,
                refreshMutualHints);
        connect(m_client, &MatrixClient::loggedOut,
                this, [this, clientGeneration] {
            if (clientGeneration == m_clientGeneration)
                onLoggedOut();
        });
    }
}

bool RoomInfoController::trackRoomOp(quint64 opId,
                                     matrix::pending::Timing::Mode mode,
                                     const QString &kind)
{
    if (opId == 0 || m_client == nullptr)
        return false;
    matrix::pending::Timing timing;
    timing.mode = mode;
    if (m_pending.begin(opId, m_generation, timing,
                        matrix::operations::Context{kind, m_roomId})
        != matrix::pending::Admission::Accepted) {
        return false;
    }
    if (!m_pending.accept(opId)) {
        m_pending.refuse(opId);
        return false;
    }
    if (!m_pendingSweep.isActive())
        m_pendingSweep.start();
    return true;
}

matrix::pending::Settled RoomInfoController::settleRoomOp(quint64 opId,
                                                          bool ok)
{
    const matrix::pending::Settled settled = m_pending.settle(
        m_pending.bridge(), opId, m_generation,
        ok ? matrix::operations::Outcome::Succeeded
           : matrix::operations::Outcome::Failed);
    if (m_pending.pending() == 0)
        m_pendingSweep.stop();
    return settled;
}

void RoomInfoController::retireRoomOps()
{
    const bool hadProfile = m_profileOps > 0 || !m_profileError.isEmpty();
    const bool hadModeration = m_moderationOp != 0;
    m_pending.retireLifecycle(m_generation);
    ++m_generation;
    m_pendingSweep.stop();
    m_profileOps = 0;
    m_profileError.clear();
    m_profileErrorOps.clear();
    m_moderationOp = 0;
    m_moderationUser.clear();
    m_moderationKind.clear();
    m_inviteBackUserId.clear();
    m_inviteBackOp = 0;
    if (hadProfile)
        Q_EMIT roomProfileChanged();
    if (hadModeration)
        Q_EMIT moderationStateChanged();
}

void RoomInfoController::expireRoomOps()
{
    const QList<matrix::pending::Expired> expired = m_pending.expire();
    if (expired.isEmpty()) {
        if (m_pending.pending() == 0)
            m_pendingSweep.stop();
        return;
    }
    bool profileExpired = false;
    bool reconciled = false;
    for (const matrix::pending::Expired &entry : expired) {
        if (entry.context.kind == QLatin1String("room_profile")) {
            if (m_profileOps > 0)
                --m_profileOps;
            m_profileErrorOps.insert(entry.opId);
            m_profileError = tr("The server has not answered. Your room "
                                "profile may or may not have changed; reload "
                                "the room info to check before trying again.");
            profileExpired = true;
        } else if (entry.context.kind == QLatin1String("moderation")) {
            if (entry.opId == m_moderationOp) {
                const QString user = m_moderationUser;
                const QString kind = m_moderationKind;
                m_moderationOp = 0;
                m_moderationUser.clear();
                m_moderationKind.clear();
                m_inviteBackUserId.clear();
                Q_EMIT moderationStateChanged();
                Q_EMIT moderationActionFinished(
                    entry.context.roomId, user, kind, false,
                    tr("The server has not answered. The action may or may "
                       "not have happened; check the member list before "
                       "trying again."));
            }
            reconciled = true;
        }
    }
    if (profileExpired)
        Q_EMIT roomProfileChanged();
    if (reconciled)
        refreshMembers();
    if (m_pending.pending() == 0)
        m_pendingSweep.stop();
}

void RoomInfoController::setPendingClockForTest(std::function<qint64()> clock)
{
    m_pending.setClock(std::move(clock));
}

void RoomInfoController::expirePendingForTest()
{
    expireRoomOps();
}

bool RoomInfoController::supported() const
{
    return m_client && m_client->supportsRoomManagement();
}

void RoomInfoController::setRoomId(const QString &roomId)
{
    if (m_roomId == roomId) {
        if (!m_roomId.isEmpty() && m_membersOp == 0)
            refreshMembers();
        return;
    }
    retireRoomOps();
    m_roomId = roomId;
    if (m_directoryPublished != -1) {
        m_directoryPublished = -1;
        Q_EMIT directoryVisibilityChanged();
    }
    m_membersOp = 0;
    m_membersRefetchOwed = false;
    m_editOp = 0;
    m_leaveOp = 0;
    m_moderationOp = 0;
    m_powerLevelOp = 0;
    m_powerLevelUserId.clear();
    m_powerMatrixOp = 0;
    m_powerMatrixError.clear();
    m_inviteBackUserId.clear();
    m_inviteBackOp = 0;
    m_editError.clear();
    m_leaveError.clear();
    clearSnapshot();
    Q_EMIT roomIdChanged();
    Q_EMIT editStateChanged();
    Q_EMIT leaveStateChanged();
    Q_EMIT moderationStateChanged();
    Q_EMIT powerLevelStateChanged();
    Q_EMIT powerMatrixStateChanged();
    if (!m_roomId.isEmpty())
        refreshMembers();
}

void RoomInfoController::clearSnapshot()
{
    m_members.clear();
    m_memberIndex.clear();
    m_memberJoinedOp = 0;
    m_memberJoinedUser.clear();
    m_memberJoinedAtMs = 0;
    m_joinedCount = 0;
    m_invitedCount = 0;
    m_truncated = false;
    m_ownMembership.clear();
    clearPermissions();
    m_joinRule.clear();
    m_canonicalAlias.clear();
    m_canonicalSpaceParent.clear();
    m_powerLevels.clear();
    m_roomVersion.clear();
    m_rowByUser.clear();
    m_levelByUser.clear();
    m_userIds.clear();
    m_nameLower.clear();
    m_userLower.clear();
    m_sortKeys.clear();
    m_memberships.clear();
    Q_EMIT membersChanged();
    Q_EMIT memberRowsReplaced();
}

void RoomInfoController::clearPermissions()
{
    m_canInvite = false;
    m_canEditName = false;
    m_canEditTopic = false;
    m_canEditAvatar = false;
    m_canKick = false;
    m_canBan = false;
    m_canNotifyRoom = false;
    m_canUnban = false;
    m_ownPowerLevel = 0;
    m_canChangePowerLevels = false;
    m_canPinMessages = false;
    m_canChangeJoinRule = false;
    m_canChangeAlias = false;
    m_canManageSpaceChildren = false;
    m_usersDefaultPowerLevel = 0;
    m_canUpgradeRoom = false;
    m_canChangeHistoryVisibility = false;
    m_canChangeGuestAccess = false;
    m_canPublishCallMembership = true;
    m_canSendMessages = true;
    m_canRedactOthers = false;
}

namespace {
bool knownNotJoined(const QString &ownMembership)
{
    return !ownMembership.isEmpty()
        && ownMembership != QLatin1String("joined");
}
}

bool RoomInfoController::canSendMessages() const
{
    return !knownNotJoined(m_ownMembership) && m_canSendMessages;
}

QString RoomInfoController::sendBlockedReason() const
{
    if (knownNotJoined(m_ownMembership))
        return tr("You are not in this room.");
    if (!m_canSendMessages)
        return tr("You do not have permission to post in this room.");
    return {};
}

void RoomInfoController::refreshMembers()
{
    if (!m_client || m_roomId.isEmpty() || !supported())
        return;
    const quint64 opId = m_client->requestRoomMembers(m_roomId);
    if (opId != 0) {
        m_membersOp = opId;
        Q_EMIT membersChanged();
    }
}

void RoomInfoController::onRoomMembersReceived(quint64 opId,
                                               const QString &roomId,
                                               const QVariantMap &snapshot)
{
    if (opId != m_membersOp || roomId != m_roomId)
        return;
    const bool partial = snapshot.value(QStringLiteral("partial")).toBool();
    if (!partial)
        m_membersOp = 0;
    if (!partial && m_membersRefetchOwed) {
        m_membersRefetchOwed = false;
        QMetaObject::invokeMethod(
            this,
            [this, roomId]() {
                if (roomId == m_roomId && m_membersOp == 0)
                    refreshMembers();
            },
            Qt::QueuedConnection);
    }
    if (!snapshot.value(QStringLiteral("ok")).toBool()) {
        const QString own =
            snapshot.value(QStringLiteral("ownMembership")).toString();
        if (!own.isEmpty() && own != QLatin1String("joined")) {
            m_ownMembership = own;
            clearPermissions();
            m_canPublishCallMembership = false;
            Q_EMIT memberRowsReplaced();
        }
        Q_EMIT membersChanged();
        return;
    }
    m_members = snapshot.value(QStringLiteral("members")).toList();
    m_memberIndex.clear();
    m_memberIndex.reserve(m_members.size());
    for (int i = 0; i < m_members.size(); ++i) {
        QVariant &value = m_members[i];
        QVariantMap row = value.toMap();
        const QString name = row.value(QStringLiteral("displayName")).toString();
        const QString shown =
            matrix::presentable_name::withoutDirectionalControls(name);
        if (shown.size() != name.size()) {
            row.insert(QStringLiteral("displayName"), shown);
            value = row;
        }
        const QString uid = row.value(QStringLiteral("userId")).toString();
        if (!uid.isEmpty() && !m_memberIndex.contains(uid))
            m_memberIndex.insert(uid, i);
    }
    if (!partial) {
        m_joinedCount = snapshot.value(QStringLiteral("joinedCount")).toInt();
        m_invitedCount =
            snapshot.value(QStringLiteral("invitedCount")).toInt();
        m_truncated = snapshot.value(QStringLiteral("truncated")).toBool();
    }
    m_canInvite = snapshot.value(QStringLiteral("canInvite")).toBool();
    m_canEditName = snapshot.value(QStringLiteral("canEditName")).toBool();
    m_canEditTopic = snapshot.value(QStringLiteral("canEditTopic")).toBool();
    m_canEditAvatar = snapshot.value(QStringLiteral("canEditAvatar")).toBool();
    m_canKick = snapshot.value(QStringLiteral("canKick")).toBool();
    m_canBan = snapshot.value(QStringLiteral("canBan")).toBool();
    m_canNotifyRoom =
        snapshot.value(QStringLiteral("canNotifyRoom")).toBool();
    m_canUnban = snapshot.value(QStringLiteral("canUnban")).toBool();
    m_canSendMessages =
        !snapshot.contains(QStringLiteral("canSendMessages"))
        || snapshot.value(QStringLiteral("canSendMessages")).toBool();
    m_canRedactOthers =
        snapshot.value(QStringLiteral("canRedactOthers")).toBool();
    m_ownMembership = snapshot.value(QStringLiteral("ownMembership")).toString();
    m_ownPowerLevel =
        snapshot.value(QStringLiteral("ownPowerLevel")).toLongLong();
    m_canChangePowerLevels =
        snapshot.value(QStringLiteral("canChangePowerLevels")).toBool();
    m_canPinMessages =
        snapshot.value(QStringLiteral("canPinMessages")).toBool();
    m_canChangeJoinRule =
        snapshot.value(QStringLiteral("canChangeJoinRule")).toBool();
    m_canChangeAlias =
        snapshot.value(QStringLiteral("canChangeAlias")).toBool();
    m_canManageSpaceChildren =
        snapshot.value(QStringLiteral("canManageSpaceChildren")).toBool();
    m_usersDefaultPowerLevel =
        snapshot.value(QStringLiteral("usersDefaultPowerLevel")).toLongLong();
    qCDebug(lcRoomInfo)
        << "member snapshot power gates ownLevel=" << m_ownPowerLevel
        << "canInvite=" << m_canInvite
        << "canManageSpaceChildren=" << m_canManageSpaceChildren
        << "canChangePowerLevels=" << m_canChangePowerLevels
        << "joined=" << m_joinedCount;
    m_joinRule = snapshot.value(QStringLiteral("joinRule")).toString();
    m_canonicalAlias =
        snapshot.value(QStringLiteral("canonicalAlias")).toString();
    {
        // Rust names the field space_id; the QML-facing key is spaceId.
        QVariantMap parent =
            snapshot.value(QStringLiteral("canonicalSpaceParent")).toMap();
        if (parent.contains(QStringLiteral("space_id"))) {
            parent.insert(QStringLiteral("spaceId"),
                          parent.take(QStringLiteral("space_id")));
        }
        m_canonicalSpaceParent = parent;
    }
    m_historyVisibility =
        snapshot.value(QStringLiteral("historyVisibility")).toString();
    m_guestAccess = snapshot.value(QStringLiteral("guestAccess")).toString();
    m_altAliases = snapshot.value(QStringLiteral("altAliases")).toStringList();
    m_restrictedAllowedRooms =
        snapshot.value(QStringLiteral("restrictedAllowedRooms")).toStringList();
    m_restrictedHasUnknownRules =
        snapshot.value(QStringLiteral("restrictedHasUnknownRules")).toBool();
    m_canChangeHistoryVisibility =
        snapshot.value(QStringLiteral("canChangeHistoryVisibility")).toBool();
    m_canChangeGuestAccess =
        snapshot.value(QStringLiteral("canChangeGuestAccess")).toBool();
    m_powerLevels = snapshot.value(QStringLiteral("powerLevels")).toMap();
    m_roomVersion = snapshot.value(QStringLiteral("roomVersion")).toString();
    m_canUpgradeRoom =
        snapshot.value(QStringLiteral("canUpgradeRoom")).toBool();
    m_canPublishCallMembership =
        !snapshot.contains(QStringLiteral("canPublishCallMembership"))
        || snapshot.value(QStringLiteral("canPublishCallMembership")).toBool();
    rebuildMemberIndexes();
    Q_EMIT memberRowsReplaced();
    Q_EMIT membersChanged();
}

void RoomInfoController::rebuildMemberIndexes()
{
    const int n = m_members.size();
    m_rowByUser.clear();
    m_levelByUser.clear();
    m_userIds.clear();
    m_nameLower.clear();
    m_userLower.clear();
    m_sortKeys.clear();
    m_memberships.clear();
    m_userIds.reserve(n);
    m_nameLower.reserve(n);
    m_userLower.reserve(n);
    m_sortKeys.reserve(n);
    m_memberships.reserve(n);
    m_rowByUser.reserve(n);
    m_levelByUser.reserve(n);
    for (int i = 0; i < n; ++i) {
        const QVariantMap row = m_members.at(i).toMap();
        const QString userId = row.value(QStringLiteral("userId")).toString();
        const QString displayName =
            row.value(QStringLiteral("displayName")).toString();
        m_userIds.append(userId);
        m_nameLower.append(displayName.toLower());
        m_userLower.append(userId.toLower());
        m_sortKeys.append(displayName.isEmpty() ? userId : displayName);
        m_memberships.append(row.value(QStringLiteral("membership")).toString());
        if (!m_rowByUser.contains(userId)) {
            m_rowByUser.insert(userId, i);
            // Only explicit levels are cached; a missing key falls back to
            // the live users-default at lookup, never a snapshot-time one.
            if (row.contains(QStringLiteral("powerLevel")))
                m_levelByUser.insert(
                    userId, row.value(QStringLiteral("powerLevel")).toLongLong());
        }
    }
}

int RoomInfoController::memberRowIndex(const QString &userId) const
{
    if (memberIndexesReady())
        return m_rowByUser.value(userId, -1);
    for (int i = 0; i < m_members.size(); ++i) {
        if (m_members.at(i).toMap().value(QStringLiteral("userId")).toString()
            == userId)
            return i;
    }
    return -1;
}

void RoomInfoController::onMembersChanged(const QString &roomId)
{
    if (roomId != m_roomId || m_roomId.isEmpty())
        return;
    if (m_membersOp == 0)
        refreshMembers();
    else
        m_membersRefetchOwed = true;
}

void RoomInfoController::setRoomName(const QString &name)
{
    if (!m_client || m_roomId.isEmpty() || editPending() || !m_canEditName)
        return;
    m_editError.clear();
    m_editOp = m_client->setRoomName(m_roomId, name);
    Q_EMIT editStateChanged();
}

void RoomInfoController::setRoomTopic(const QString &topic)
{
    if (!m_client || m_roomId.isEmpty() || editPending() || !m_canEditTopic)
        return;
    m_editError.clear();
    m_editOp = m_client->setRoomTopic(m_roomId, topic);
    Q_EMIT editStateChanged();
}

void RoomInfoController::setRoomAvatar(const QUrl &fileUrl)
{
    if (!m_client || m_roomId.isEmpty() || editPending() || !m_canEditAvatar)
        return;
    const QString path = fileUrl.isLocalFile() ? fileUrl.toLocalFile()
                                               : fileUrl.toString();
    if (path.isEmpty())
        return;
    m_editError.clear();
    m_editOp = m_client->setRoomAvatar(m_roomId, path);
    Q_EMIT editStateChanged();
}

bool RoomInfoController::roomProfilesSupported() const
{
    return m_client && m_client->supportsRoomProfiles();
}

void RoomInfoController::setMyRoomDisplayName(const QString &name)
{
    if (!roomProfilesSupported() || m_roomId.isEmpty())
        return;
    m_profileError.clear();
    m_profileErrorOps.clear();
    const quint64 opId = m_client->setRoomDisplayName(m_roomId, name);
    if (trackRoomOp(opId, matrix::pending::Timing::Mode::Mutation,
                    QStringLiteral("room_profile"))) {
        ++m_profileOps;
    }
    Q_EMIT roomProfileChanged();
}

void RoomInfoController::setMyRoomAvatar(const QUrl &fileUrl)
{
    if (!roomProfilesSupported() || m_roomId.isEmpty())
        return;
    const QString path = fileUrl.isLocalFile() ? fileUrl.toLocalFile()
                                               : fileUrl.toString();
    if (path.isEmpty())
        return;
    m_profileError.clear();
    m_profileErrorOps.clear();
    const quint64 opId = m_client->setRoomMemberAvatar(m_roomId, path);
    if (trackRoomOp(opId, matrix::pending::Timing::Mode::Mutation,
                    QStringLiteral("room_profile"))) {
        ++m_profileOps;
    }
    Q_EMIT roomProfileChanged();
}

void RoomInfoController::clearMyRoomAvatar()
{
    if (!roomProfilesSupported() || m_roomId.isEmpty())
        return;
    m_profileError.clear();
    m_profileErrorOps.clear();
    const quint64 opId = m_client->setRoomMemberAvatar(m_roomId, QString());
    if (trackRoomOp(opId, matrix::pending::Timing::Mode::Mutation,
                    QStringLiteral("room_profile"))) {
        ++m_profileOps;
    }
    Q_EMIT roomProfileChanged();
}

void RoomInfoController::removeRoomAvatar()
{
    if (!m_client || m_roomId.isEmpty() || editPending() || !m_canEditAvatar)
        return;
    m_editError.clear();
    m_editOp = m_client->removeRoomAvatar(m_roomId);
    Q_EMIT editStateChanged();
}

void RoomInfoController::onRoomEditFinished(quint64 opId, const QString &roomId,
                                            const QString &field, bool ok,
                                            const QString &category)
{
    if (opId != m_editOp || roomId != m_roomId)
        return;
    m_editOp = 0;
    if (!ok) {
        m_editError = category == QLatin1String("forbidden")
            ? tr("You do not have permission to change that.")
            : tr("The change could not be saved.");
    }
    Q_EMIT editStateChanged();
    if (ok
        && (field == QLatin1String("join_rule")
            || field == QLatin1String("canonical_alias")
            || field == QLatin1String("history_visibility")
            || field == QLatin1String("guest_access")
            || field == QLatin1String("alt_aliases"))) {
        refreshMembers();
    }
    if (ok && field == QLatin1String("directory_visibility"))
        requestDirectoryVisibility();
}

void RoomInfoController::leaveRoom()
{
    if (!m_client || m_roomId.isEmpty() || leavePending())
        return;
    m_leaveError.clear();
    m_leaveOp = m_client->leaveRoom(m_roomId);
    if (m_leaveOp == 0)
        m_leaveError = tr("Leaving the room failed. Check your connection and retry.");
    Q_EMIT leaveStateChanged();
}

void RoomInfoController::leaveRoom(const QString &roomId)
{
    if (!m_client || roomId.isEmpty())
        return;
    const quint64 opId = m_client->leaveRoom(roomId);
    if (opId != 0) {
        m_adhocLeaveOps.insert(opId);
        return;
    }
    Q_EMIT roomLeaveFailed(
        roomId, tr("Leaving the room failed. Check your connection and retry."));
}

void RoomInfoController::onRoomLeaveFinished(quint64 opId, const QString &roomId,
                                             bool ok, const QString &category)
{
    if (m_adhocLeaveOps.remove(opId)) {
        if (ok) {
            Q_EMIT roomLeft(roomId);
        } else {
            const QString message = category == QLatin1String("forbidden")
                ? tr("The server refused to leave this room.")
                : tr("Leaving the room failed. Check your connection and retry.");
            Q_EMIT roomLeaveFailed(roomId, message);
        }
        return;
    }
    if (opId != m_leaveOp)
        return;
    m_leaveOp = 0;
    if (!ok) {
        m_leaveError = category == QLatin1String("forbidden")
            ? tr("The server refused to leave this room.")
            : tr("Leaving the room failed. Check your connection and retry.");
        Q_EMIT leaveStateChanged();
        return;
    }
    Q_EMIT leaveStateChanged();
    Q_EMIT roomLeft(roomId);
}

int RoomInfoController::memberIndexFor(const QString &userId) const
{
    const auto it = m_memberIndex.constFind(userId);
    return it == m_memberIndex.constEnd() ? -1 : it.value();
}

bool RoomInfoController::canModerate(const QString &userId,
                                     const QString &op) const
{
    const bool isKick = op == QLatin1String("kick");
    const bool isBan = op == QLatin1String("ban");
    const bool isUnban = op == QLatin1String("unban");
    if (!isKick && !isBan && !isUnban)
        return false;
    if (!m_client || m_roomId.isEmpty() || userId.isEmpty() || !supported())
        return false;
    const bool allowed = isKick ? m_canKick : isBan ? m_canBan : m_canUnban;
    if (!allowed)
        return false;
    // The target must be a loaded snapshot row; absence is "unknown" and
    // fails closed. Levels may be negative (Element's "Restricted" is -1), so
    // no sentinel can mean unknown.
    const int index = memberIndexFor(userId);
    if (index < 0)
        return false;
    const QVariantMap row = m_members.at(index).toMap();
    if (row.value(QStringLiteral("isOwn")).toBool())
        return false;
    if (!row.contains(QStringLiteral("powerLevel")))
        return false;
    const bool banned = row.value(QStringLiteral("membership"))
                            .toString() == QLatin1String("banned");
    if (isUnban != banned)
        return false;
    // Strictly below the viewer's own level (Element semantics; the
    // server enforces regardless).
    return row.value(QStringLiteral("powerLevel")).toLongLong()
           < m_ownPowerLevel;
}

void RoomInfoController::kickMember(const QString &userId,
                                    const QString &reason)
{
    moderate(userId, reason, QStringLiteral("kick"));
}

void RoomInfoController::banMember(const QString &userId,
                                   const QString &reason)
{
    moderate(userId, reason, QStringLiteral("ban"));
}

void RoomInfoController::unbanMember(const QString &userId,
                                     const QString &reason, bool inviteBack)
{
    if (moderationPending())
        return;
    m_inviteBackUserId = inviteBack ? userId : QString();
    moderate(userId, reason, QStringLiteral("unban"));
    if (m_moderationOp == 0)
        m_inviteBackUserId.clear();
}

void RoomInfoController::moderate(const QString &userId,
                                  const QString &reason, const QString &op)
{
    if (m_moderationOp != 0)
        return;
    if (!canModerate(userId, op))
        return;
    quint64 opId = 0;
    if (op == QLatin1String("kick"))
        opId = m_client->kickUser(m_roomId, userId, reason);
    else if (op == QLatin1String("ban"))
        opId = m_client->banUser(m_roomId, userId, reason);
    else if (op == QLatin1String("unban"))
        opId = m_client->unbanUser(m_roomId, userId, reason);
    else
        return;
    if (opId == 0) {
        Q_EMIT moderationActionFinished(
            m_roomId, userId, op, false,
            tr("The action could not be sent."));
        return;
    }
    if (!trackRoomOp(opId, matrix::pending::Timing::Mode::Mutation,
                     QStringLiteral("moderation"))) {
        Q_EMIT moderationActionFinished(
            m_roomId, userId, op, false,
            tr("The action could not be tracked. Check the member list "
               "before trying again."));
        return;
    }
    m_moderationOp = opId;
    m_moderationUser = userId;
    m_moderationKind = op;
    Q_EMIT moderationStateChanged();
}

void RoomInfoController::onModerationFinished(quint64 opId,
                                              const QString &roomId,
                                              const QString &userId,
                                              const QString &op, bool ok,
                                              const QString &category)
{
    const matrix::pending::Settled settled = settleRoomOp(opId, ok);
    if (settled.verdict == matrix::pending::Settlement::Late) {
        // The deadline already said the result was unknown; the actual
        // outcome is reflected by a refreshed roster, without a second
        // completion for the same action.
        if (roomId == m_roomId)
            refreshMembers();
        return;
    }
    if (settled.verdict != matrix::pending::Settlement::Won
        || opId != m_moderationOp) {
        return;
    }
    m_moderationOp = 0;
    m_moderationUser.clear();
    m_moderationKind.clear();
    Q_EMIT moderationStateChanged();
    const QString message = ok
        ? QString()
        : (category == QLatin1String("forbidden")
               ? tr("You do not have permission to do that.")
               : tr("The action failed. Check your connection and retry."));
    Q_EMIT moderationActionFinished(roomId, userId, op, ok, message);
    bool inviteBackPending = false;
    if (ok && op == QLatin1String("unban") && roomId == m_roomId
        && !m_inviteBackUserId.isEmpty() && userId == m_inviteBackUserId
        && m_client) {
        m_inviteBackOp = m_client->inviteUsers(m_roomId, { userId });
        if (m_inviteBackOp == 0) {
            Q_EMIT moderationActionFinished(
                roomId, userId, QStringLiteral("invite_back"), false,
                tr("The invite could not be sent."));
        } else {
            inviteBackPending = true;
        }
    }
    if (!inviteBackPending)
        m_inviteBackUserId.clear();
    if (ok && roomId == m_roomId)
        refreshMembers();
}

qlonglong RoomInfoController::powerLevelFor(const QString &userId) const
{
    if (memberIndexesReady())
        return m_levelByUser.value(userId, m_usersDefaultPowerLevel);
    for (const QVariant &value : m_members) {
        const QVariantMap row = value.toMap();
        if (row.value(QStringLiteral("userId")).toString() != userId)
            continue;
        if (!row.contains(QStringLiteral("powerLevel")))
            break;
        return row.value(QStringLiteral("powerLevel")).toLongLong();
    }
    return m_usersDefaultPowerLevel;
}

QString RoomInfoController::roleLabelForLevel(qlonglong level) const
{
    // Only the conventional Matrix presets get names; any other level renders
    // as its number, and nothing is rounded on save. The room's own
    // users_default is checked first, so a room whose default is 50 does not
    // call its ordinary members "Moderator".
    if (level >= kCreatorPowerLevel)
        return tr("Creator");
    if (level == m_usersDefaultPowerLevel)
        return tr("Member");
    if (level == 100)
        return tr("Administrator");
    if (level == 50)
        return tr("Moderator");
    if (level == 0)
        return tr("Member");
    return tr("Custom (%1)").arg(level);
}

bool RoomInfoController::canSetPowerLevel(const QString &userId,
                                          qlonglong level) const
{
    if (!m_client || m_roomId.isEmpty() || userId.isEmpty() || !supported())
        return false;
    if (!m_canChangePowerLevels || m_powerLevelOp != 0)
        return false;
    if (level > m_ownPowerLevel)
        return false;
    const int index = memberIndexFor(userId);
    if (index < 0)
        return false;
    const QVariantMap row = m_members.at(index).toMap();
    if (!row.contains(QStringLiteral("powerLevel")))
        return false;
    const qlonglong current =
        row.value(QStringLiteral("powerLevel")).toLongLong();
    if (current == level)
        return false;
    if (row.value(QStringLiteral("isOwn")).toBool()) {
        return level < current && current < kCreatorPowerLevel;
    }
    return current < m_ownPowerLevel;
}

void RoomInfoController::setMemberPowerLevel(const QString &userId,
                                             qlonglong level)
{
    if (!canSetPowerLevel(userId, level))
        return;
    const quint64 opId = m_client->setMemberPowerLevel(m_roomId, userId, level);
    if (opId == 0) {
        Q_EMIT powerLevelActionFinished(
            m_roomId, userId, level, false,
            tr("The change could not be sent. Check your connection and "
               "retry."));
        return;
    }
    m_powerLevelOp = opId;
    m_powerLevelUserId = userId;
    Q_EMIT powerLevelStateChanged();
}

void RoomInfoController::onPowerLevelChangeFinished(quint64 opId,
                                                    const QString &roomId,
                                                    const QString &userId,
                                                    qlonglong level, bool ok,
                                                    const QString &category)
{
    if (opId == 0 || opId != m_powerLevelOp)
        return;
    m_powerLevelOp = 0;
    m_powerLevelUserId.clear();
    Q_EMIT powerLevelStateChanged();
    const QString message = ok
        ? QString()
        : (category == QLatin1String("forbidden")
               ? tr("The server refused that change. Your permissions may "
                    "have changed.")
               : category == QLatin1String("rate_limited")
                     ? tr("The server is rate limiting this action. Try "
                          "again shortly.")
                     : tr("The change failed. Check your connection and "
                          "retry."));
    Q_EMIT powerLevelActionFinished(roomId, userId, level, ok, message);
    if (roomId == m_roomId)
        refreshMembers();
}

void RoomInfoController::dispatchEdit(quint64 opId)
{
    if (opId == 0) {
        m_editError = tr("The change could not be sent.");
        Q_EMIT editStateChanged();
        return;
    }
    m_editOp = opId;
    m_editError.clear();
    Q_EMIT editStateChanged();
}

void RoomInfoController::setJoinRule(const QString &rule)
{
    if (!m_client || m_roomId.isEmpty() || !supported())
        return;
    if (!m_canChangeJoinRule || m_editOp != 0)
        return;
    if (rule != QLatin1String("invite") && rule != QLatin1String("public")
        && rule != QLatin1String("knock")) {
        return;
    }
    if (rule == m_joinRule)
        return;
    dispatchEdit(m_client->setRoomJoinRule(m_roomId, rule));
}

void RoomInfoController::setRestrictedJoinRule(const QString &rule,
                                               const QStringList &allowedRoomIds)
{
    if (!m_client || m_roomId.isEmpty() || !supported())
        return;
    if (!m_canChangeJoinRule || m_editOp != 0)
        return;
    if (rule != QLatin1String("restricted")
        && rule != QLatin1String("knock_restricted"))
        return;
    QStringList ids;
    for (const QString &id : allowedRoomIds) {
        const QString trimmed = id.trimmed();
        if (trimmed.startsWith(QLatin1Char('!')) && !ids.contains(trimmed))
            ids.append(trimmed);
    }
    if (ids.isEmpty() && !m_restrictedHasUnknownRules) {
        m_editError = tr("Choose at least one space whose members may join.");
        Q_EMIT editStateChanged();
        return;
    }
    if (rule == m_joinRule && ids == m_restrictedAllowedRooms)
        return;
    dispatchEdit(m_client->setRoomJoinRule(m_roomId, rule, ids));
}

void RoomInfoController::setHistoryVisibility(const QString &visibility)
{
    if (!m_client || m_roomId.isEmpty() || !supported())
        return;
    if (!m_canChangeHistoryVisibility || m_editOp != 0)
        return;
    if (visibility != QLatin1String("invited")
        && visibility != QLatin1String("joined")
        && visibility != QLatin1String("shared")
        && visibility != QLatin1String("world_readable"))
        return;
    if (visibility == m_historyVisibility)
        return;
    dispatchEdit(m_client->setRoomHistoryVisibility(m_roomId, visibility));
}

void RoomInfoController::setGuestAccess(const QString &access)
{
    if (!m_client || m_roomId.isEmpty() || !supported())
        return;
    if (!m_canChangeGuestAccess || m_editOp != 0)
        return;
    if (access != QLatin1String("can_join") && access != QLatin1String("forbidden"))
        return;
    if (access == m_guestAccess)
        return;
    dispatchEdit(m_client->setRoomGuestAccess(m_roomId, access));
}

void RoomInfoController::setDirectoryPublished(bool published)
{
    if (!m_client || m_roomId.isEmpty() || !supported())
        return;
    if (!m_canChangeAlias || m_editOp != 0)
        return;
    if (m_directoryPublished == (published ? 1 : 0))
        return;
    dispatchEdit(m_client->setRoomDirectoryVisibility(m_roomId, published));
}

void RoomInfoController::requestDirectoryVisibility()
{
    if (!m_client || m_roomId.isEmpty() || !supported())
        return;
    m_client->requestRoomDirectoryVisibility(m_roomId);
}

QString RoomInfoController::completeAlias(const QString &alias,
                                          QString *error) const
{
    QString value = alias.trimmed();
    if (value.isEmpty())
        return value;
    if (!value.startsWith(QLatin1Char('#')))
        value.prepend(QLatin1Char('#'));
    if (!value.contains(QLatin1Char(':'))) {
        const QString own = m_client ? m_client->currentUserId() : QString();
        const int colon = own.indexOf(QLatin1Char(':'));
        if (colon < 0 || colon + 1 >= own.size()) {
            if (error)
                *error = tr("The alias needs a server name.");
            return QString();
        }
        value += own.mid(colon);
    }
    const QString problem = matrix::room_alias::describe(
        matrix::room_alias::aliasProblem(value));
    if (!problem.isEmpty()) {
        if (error)
            *error = problem;
        return QString();
    }
    return value;
}

QString RoomInfoController::aliasProblem(const QString &alias) const
{
    QString error;
    completeAlias(alias, &error);
    return error;
}

void RoomInfoController::setAltAliases(const QStringList &aliases)
{
    if (!m_client || m_roomId.isEmpty() || !supported())
        return;
    if (!m_canChangeAlias || m_editOp != 0)
        return;
    QStringList completed;
    for (const QString &alias : aliases) {
        if (m_altAliases.contains(alias)) {
            if (!completed.contains(alias) && alias != m_canonicalAlias)
                completed.append(alias);
            continue;
        }
        QString error;
        const QString value = completeAlias(alias, &error);
        if (!error.isEmpty()) {
            m_editError = error;
            Q_EMIT editStateChanged();
            return;
        }
        if (!value.isEmpty() && !completed.contains(value)
            && value != m_canonicalAlias)
            completed.append(value);
    }
    if (completed == m_altAliases)
        return;
    dispatchEdit(m_client->setRoomAltAliases(m_roomId, completed));
}

QVariantList RoomInfoController::joinedSpaces() const
{
    if (!m_joinedSpacesDirty)
        return m_joinedSpacesCache;
    QVariantList out;
    if (m_client) {
        const QList<RoomInfo> rooms = m_client->rooms();
        for (const RoomInfo &room : rooms) {
            if (!room.isSpace || room.membership != RoomInfo::Joined)
                continue;
            out.append(QVariantMap{
                { QStringLiteral("roomId"), room.id },
                { QStringLiteral("name"),
                  room.name.isEmpty() ? room.id : room.name },
            });
        }
    }
    m_joinedSpacesCache = out;
    m_joinedSpacesDirty = false;
    return out;
}

void RoomInfoController::setCanonicalAlias(const QString &alias)
{
    if (!m_client || m_roomId.isEmpty() || !supported())
        return;
    if (!m_canChangeAlias || m_editOp != 0)
        return;
    QString error;
    const QString value = completeAlias(alias, &error);
    if (!error.isEmpty()) {
        m_editError = error;
        Q_EMIT editStateChanged();
        return;
    }
    if (value == m_canonicalAlias)
        return;
    dispatchEdit(m_client->setRoomCanonicalAlias(m_roomId, value));
}

QStringList RoomInfoController::powerLevelKeys()
{
    static const QStringList keys{
        QStringLiteral("users_default"),
        QStringLiteral("notifications.room"),
        QStringLiteral("events_default"),
        QStringLiteral("state_default"),
        QStringLiteral("invite"),
        QStringLiteral("kick"),
        QStringLiteral("ban"),
        QStringLiteral("redact"),
        QStringLiteral("m.space.child"),
        QStringLiteral("m.room.name"),
        QStringLiteral("m.room.avatar"),
        QStringLiteral("m.room.topic"),
        QStringLiteral("m.room.join_rules"),
        QStringLiteral("m.room.canonical_alias"),
        QStringLiteral("m.room.power_levels"),
        QStringLiteral("m.room.tombstone"),
        QStringLiteral("m.room.history_visibility"),
        QStringLiteral("m.room.guest_access"),
    };
    return keys;
}

bool RoomInfoController::powerLevelKnown(const QString &key) const
{
    return powerLevelKeys().contains(key) && m_powerLevels.contains(key);
}

qlonglong RoomInfoController::powerLevelForKey(const QString &key) const
{
    if (!powerLevelKnown(key))
        return -1;
    return m_powerLevels.value(key).toLongLong();
}

bool RoomInfoController::canSetPowerLevelKey(const QString &key,
                                             qlonglong level) const
{
    if (!m_client || m_roomId.isEmpty() || !supported())
        return false;
    if (!m_canChangePowerLevels || m_powerMatrixOp != 0)
        return false;
    if (!powerLevelKnown(key))
        return false;
    if (level < kMinSettableLevel || level > kMaxSettableLevel)
        return false;
    if (level > m_ownPowerLevel)
        return false;
    return m_powerLevels.value(key).toLongLong() != level;
}

void RoomInfoController::setPowerLevelKey(const QString &key, qlonglong level)
{
    if (!canSetPowerLevelKey(key, level))
        return;
    const quint64 opId = m_client->setRoomPowerLevelKey(m_roomId, key, level);
    if (opId == 0) {
        m_powerMatrixError =
            tr("The change could not be sent. Check your connection and "
               "retry.");
        Q_EMIT powerMatrixStateChanged();
        Q_EMIT powerMatrixActionFinished(m_roomId, key, level, false,
                                         m_powerMatrixError);
        return;
    }
    m_powerMatrixOp = opId;
    m_powerMatrixError.clear();
    Q_EMIT powerMatrixStateChanged();
}

void RoomInfoController::onPowerMatrixFinished(quint64 opId,
                                               const QString &roomId,
                                               const QString &key,
                                               qlonglong level, bool ok,
                                               const QString &category)
{
    if (opId == 0 || opId != m_powerMatrixOp)
        return;
    m_powerMatrixOp = 0;
    const QString message = ok
        ? QString()
        : (category == QLatin1String("forbidden")
               ? tr("The server refused that change. Your permissions may "
                    "have changed.")
               : category == QLatin1String("rate_limited")
                     ? tr("The server is rate limiting this action. Try "
                          "again shortly.")
                     : tr("The change failed. Check your connection and "
                          "retry."));
    m_powerMatrixError = message;
    Q_EMIT powerMatrixStateChanged();
    Q_EMIT powerMatrixActionFinished(roomId, key, level, ok, message);
    if (roomId == m_roomId)
        refreshMembers();
}

void RoomInfoController::onInviteUserFinished(quint64 opId,
                                              const QString &roomId,
                                              const QString &userId, bool ok,
                                              const QString &category)
{
    if (opId == 0 || opId != m_inviteBackOp)
        return;
    m_inviteBackOp = 0;
    m_inviteBackUserId.clear();
    const QString message = ok
        ? QString()
        : (category == QLatin1String("forbidden")
               ? tr("You do not have permission to invite them.")
               : tr("The invite could not be sent."));
    Q_EMIT moderationActionFinished(roomId, userId,
                                    QStringLiteral("invite_back"), ok,
                                    message);
    if (ok && roomId == m_roomId)
        refreshMembers();
}

void RoomInfoController::onInviteBatchFinished(quint64 opId,
                                               const QString &roomId,
                                               int okCount, int failCount)
{
    Q_UNUSED(okCount);
    Q_UNUSED(failCount);
    if (opId == 0 || opId != m_inviteBackOp)
        return;
    m_inviteBackOp = 0;
    const QString userId = m_inviteBackUserId;
    m_inviteBackUserId.clear();
    Q_EMIT moderationActionFinished(
        roomId, userId, QStringLiteral("invite_back"), false,
        tr("The invite could not be confirmed."));
}

QVariantList RoomInfoController::filterMembers(const QString &needle) const
{
    return visibleMembers(needle, QString(), false);
}

QString RoomInfoController::mutualRoomHint(const QString &userId)
{
    if (userId.isEmpty() || !m_client)
        return {};
    m_mutualSummaryAsked.insert(userId, m_mutualSummaryClock.elapsed());
    if (!m_mutualSummaries.contains(userId))
        startMutualSummaryScan(userId);
    const auto it = m_mutualSummaries.constFind(userId);
    if (it == m_mutualSummaries.cend())
        return {};
    const int count = it->value(QStringLiteral("count")).toInt();
    // Incomplete: some member lists are not loaded, so there may be more.
    if (it->value(QStringLiteral("complete")).toBool())
        return count == 0 ? tr("No rooms in common")
                          : tr("%n room(s) in common", "", count);
    return count == 0 ? tr("No known rooms in common")
                      : tr("At least %n room(s) in common", "", count);
}

void RoomInfoController::startMutualSummaryScan(const QString &userId)
{
    if (!m_client
        || std::find(m_mutualSummaryOps.cbegin(), m_mutualSummaryOps.cend(),
                     userId) != m_mutualSummaryOps.cend())
        return;
    // The op id is only known once the call returns, so a reply delivered
    // inside the call is matched by user instead.
    m_mutualSummaryStarting = userId;
    m_mutualSummaryStartAnswered = false;
    const quint64 op = m_client->fetchMutualRooms(userId);
    m_mutualSummaryStarting.clear();
    if (op && !m_mutualSummaryStartAnswered)
        m_mutualSummaryOps.insert(op, userId);
}

void RoomInfoController::storeMutualSummary(const QString &userId,
                                            const QVariantList &rooms,
                                            bool complete)
{
    const QVariantMap summary{
        {QStringLiteral("count"), int(rooms.size())},
        {QStringLiteral("complete"), complete},
    };
    if (m_mutualSummaries.value(userId) == summary)
        return;
    m_mutualSummaries.insert(userId, summary);
    ++m_mutualSummaryRevision;
    Q_EMIT mutualSummariesChanged();
}

void RoomInfoController::clearMutualSummaries()
{
    m_mutualSummaryRefresh.stop();
    m_mutualSummaryOps.clear();
    m_mutualSummaryAsked.clear();
    if (m_mutualSummaries.isEmpty())
        return;
    m_mutualSummaries.clear();
    ++m_mutualSummaryRevision;
    Q_EMIT mutualSummariesChanged();
}

void RoomInfoController::requestMutualRooms(const QString &userId)
{
    if (!m_mutualRooms.isEmpty()) {
        m_mutualRooms.clear();
        Q_EMIT mutualRoomsChanged();
    }
    m_mutualRoomsUser = userId;
    m_mutualRoomsOp = 0;
    if (!m_client || userId.isEmpty())
        return;
    m_mutualRoomsOp = m_client->fetchMutualRooms(userId);
}

void RoomInfoController::requestMemberJoinDate(const QString &userId)
{
    m_memberJoinedOp = 0;
    m_memberJoinedUser = userId;
    m_memberJoinedAtMs = 0;
    Q_EMIT memberJoinDateChanged();
    if (!m_client || userId.isEmpty() || m_roomId.isEmpty())
        return;
    m_memberJoinedOp = m_client->fetchMemberJoinDate(m_roomId, userId);
}

QVariantMap RoomInfoController::memberFor(const QString &userId) const
{
    return memberFor(userId, m_roomId);
}

QVariantMap RoomInfoController::memberFor(const QString &userId,
                                          const QString &roomId) const
{
    if (userId.isEmpty())
        return {};

    if (!roomId.isEmpty() && roomId == m_roomId) {
        const int index = memberIndexFor(userId);
        if (index >= 0)
            return m_members.at(index).toMap();
    }

    if (!m_client || roomId.isEmpty())
        return {};
    const QString name = m_client->displayNameFor(roomId, userId);
    const QString avatar = m_client->avatarMxcFor(roomId, userId);
    const QString resolved = name == userId
        ? QString()
        : matrix::presentable_name::withoutDirectionalControls(name);
    if (resolved.isEmpty() && avatar.isEmpty())
        return {};
    return QVariantMap{
        { QStringLiteral("userId"), userId },
        { QStringLiteral("displayName"), resolved },
        { QStringLiteral("avatarUrl"), avatar },
    };
}

QVariantList RoomInfoController::joinedMembers() const
{
    return visibleMembers(QString(), QStringLiteral("joined"), false);
}

QVariantList RoomInfoController::filterMembers(const QString &needle,
                                               const QString &membership,
                                               bool alphabetical) const
{
    return visibleMembers(needle, membership, alphabetical);
}

QVariantList RoomInfoController::visibleMembers(const QString &needle,
                                                const QString &membership,
                                                bool alphabetical) const
{
    const QString lc = needle.trimmed().toLower();
    const QString facet = membership.trimmed();
    const bool ready = memberIndexesReady();
    const int n = m_members.size();
    auto fieldOf = [this, ready](int i, const QStringList &cache,
                                 const char *key) -> QString {
        return ready ? cache.at(i)
                     : m_members.at(i).toMap().value(QLatin1String(key)).toString();
    };
    QList<int> kept;
    kept.reserve(n);
    for (int i = 0; i < n; ++i) {
        if (!facet.isEmpty()
            && fieldOf(i, m_memberships, "membership") != facet)
            continue;
        if (!lc.isEmpty()) {
            const QString nameKey =
                ready ? m_nameLower.at(i)
                      : fieldOf(i, m_nameLower, "displayName").toLower();
            const QString userKey =
                ready ? m_userLower.at(i)
                      : fieldOf(i, m_userLower, "userId").toLower();
            if (!nameKey.contains(lc) && !userKey.contains(lc))
                continue;
        }
        kept.append(i);
    }
    if (alphabetical) {
        std::sort(kept.begin(), kept.end(), [&](int lhs, int rhs) {
            const QString an =
                ready ? m_sortKeys.at(lhs) : fieldOf(lhs, m_sortKeys, "displayName").isEmpty()
                            ? fieldOf(lhs, m_sortKeys, "userId")
                            : fieldOf(lhs, m_sortKeys, "displayName");
            const QString bn =
                ready ? m_sortKeys.at(rhs) : fieldOf(rhs, m_sortKeys, "displayName").isEmpty()
                            ? fieldOf(rhs, m_sortKeys, "userId")
                            : fieldOf(rhs, m_sortKeys, "displayName");
            const int cmp = an.compare(bn, Qt::CaseInsensitive);
            if (cmp != 0)
                return cmp < 0;
            return fieldOf(lhs, m_userIds, "userId")
                   < fieldOf(rhs, m_userIds, "userId");
        });
    }
    QVariantList out;
    out.reserve(kept.size());
    for (const int i : kept)
        out.append(m_members.at(i));
    return out;
}

QVariantList RoomInfoController::memberRoleGroups(const QString &needle,
                                                  const QString &membership,
                                                  bool alphabetical) const
{
    const QVariantList rows = visibleMembers(needle, membership, alphabetical);
    QList<qlonglong> order;
    QHash<qlonglong, QVariantList> buckets;
    for (const QVariant &value : rows) {
        const QVariantMap row = value.toMap();
        const qlonglong level =
            row.contains(QStringLiteral("powerLevel"))
                ? row.value(QStringLiteral("powerLevel")).toLongLong()
                : m_usersDefaultPowerLevel;
        if (!buckets.contains(level))
            order.append(level);
        buckets[level].append(row);
    }
    std::sort(order.begin(), order.end(), std::greater<qlonglong>());
    QVariantList groups;
    groups.reserve(order.size());
    for (const qlonglong level : std::as_const(order)) {
        QVariantMap group;
        group.insert(QStringLiteral("level"), level);
        group.insert(QStringLiteral("label"), roleLabelForLevel(level));
        group.insert(QStringLiteral("members"), buckets.value(level));
        groups.append(group);
    }
    return groups;
}

QVariantList RoomInfoController::memberRoleRows(const QString &needle,
                                                const QString &membership,
                                                bool alphabetical) const
{
    const QVariantList groups = memberRoleGroups(needle, membership,
                                                 alphabetical);
    QVariantList out;
    for (const QVariant &value : groups) {
        const QVariantMap group = value.toMap();
        const QVariantList members =
            group.value(QStringLiteral("members")).toList();
        const QString label = group.value(QStringLiteral("label")).toString();
        const qlonglong level =
            group.value(QStringLiteral("level")).toLongLong();
        QVariantMap header;
        header.insert(QStringLiteral("kind"), QStringLiteral("header"));
        header.insert(QStringLiteral("label"), label);
        header.insert(QStringLiteral("level"), level);
        header.insert(QStringLiteral("count"), members.size());
        header.insert(QStringLiteral("userId"),
                      QStringLiteral("role:%1").arg(level));
        out.append(header);
        for (const QVariant &memberValue : members) {
            QVariantMap row = memberValue.toMap();
            row.insert(QStringLiteral("kind"), QStringLiteral("member"));
            row.insert(QStringLiteral("roleLabel"), label);
            row.insert(QStringLiteral("powerLevel"), level);
            out.append(row);
        }
    }
    return out;
}

void RoomInfoController::onLoggedOut()
{
    clearMutualSummaries();
    retireRoomOps();
    m_membersOp = 0;
    m_membersRefetchOwed = false;
    m_editOp = 0;
    m_leaveOp = 0;
    m_moderationOp = 0;
    m_powerLevelOp = 0;
    m_powerLevelUserId.clear();
    m_powerMatrixOp = 0;
    m_powerMatrixError.clear();
    m_inviteBackUserId.clear();
    m_inviteBackOp = 0;
    m_adhocLeaveOps.clear();
    m_roomId.clear();
    m_editError.clear();
    m_leaveError.clear();
    clearSnapshot();
    Q_EMIT roomIdChanged();
    Q_EMIT editStateChanged();
    Q_EMIT leaveStateChanged();
    Q_EMIT moderationStateChanged();
    Q_EMIT powerLevelStateChanged();
    Q_EMIT powerMatrixStateChanged();
}
