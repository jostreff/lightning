#include "models/MentionSuggestionModel.h"

#include "matrix/MatrixClient.h"
#include "models/UserLookup.h"

#include <QSet>

#include <algorithm>

namespace {

QString localpartOf(const QString &userId)
{
    QString lp = userId;
    if (lp.startsWith(QLatin1Char('@')))
        lp = lp.mid(1);
    const int colon = lp.indexOf(QLatin1Char(':'));
    if (colon >= 0)
        lp = lp.left(colon);
    return lp;
}

}

MentionSuggestionModel::MentionSuggestionModel(QObject *parent)
    : QAbstractListModel(parent)
{
}

void MentionSuggestionModel::setClient(MatrixClient *client)
{
    if (m_client == client)
        return;
    if (m_client)
        m_client->disconnect(this);
    m_client = client;
    if (m_client) {
        connect(m_client, &MatrixClient::roomMembersReceived, this,
                &MentionSuggestionModel::onRoomMembersReceived);
        connect(m_client, &MatrixClient::roomMemberEventSeen, this,
                &MentionSuggestionModel::onMembersChanged);
        connect(m_client, &MatrixClient::loggedOut, this,
                &MentionSuggestionModel::onLoggedOut);
    }
}

void MentionSuggestionModel::setRoomId(const QString &roomId)
{
    if (m_roomId == roomId)
        return;
    m_roomId = roomId;
    m_membersOp = 0;
    m_membersRequestOwed = false;
    m_all.clear();
    setMembersLoaded(false);
    setRoomMentionAllowed(true);
    clearResults();
    Q_EMIT roomIdChanged();
    if (!m_roomId.isEmpty())
        requestMembers();
}

void MentionSuggestionModel::setQuery(const QString &query)
{
    if (m_query == query)
        return;
    m_query = query;
    Q_EMIT queryChanged();
    rebuild();
}

void MentionSuggestionModel::setMembersLoaded(bool loaded)
{
    if (m_membersLoaded == loaded)
        return;
    m_membersLoaded = loaded;
    Q_EMIT membersLoadedChanged();
}

void MentionSuggestionModel::requestMembers()
{
    if (!m_client || m_roomId.isEmpty())
        return;
    const quint64 op = m_client->requestRoomMembers(m_roomId);
    if (op != 0)
        m_membersOp = op;
}

void MentionSuggestionModel::onRoomMembersReceived(quint64 opId,
                                                   const QString &roomId,
                                                   const QVariantMap &snapshot)
{
    if (opId != m_membersOp || roomId != m_roomId)
        return; // stale (old room / superseded request)
    if (!snapshot.value(QStringLiteral("partial")).toBool())
        m_membersOp = 0;
    if (!snapshot.value(QStringLiteral("partial")).toBool()
        && m_membersRequestOwed) {
        m_membersRequestOwed = false;
        QMetaObject::invokeMethod(
            this,
            [this, roomId]() {
                if (roomId == m_roomId && m_membersOp == 0)
                    requestMembers();
            },
            Qt::QueuedConnection);
    }
    if (!snapshot.value(QStringLiteral("ok")).toBool())
        return;

    if (snapshot.contains(QStringLiteral("canNotifyRoom")))
        setRoomMentionAllowed(
            snapshot.value(QStringLiteral("canNotifyRoom")).toBool());

    const QString ownId = m_client ? m_client->currentUserId() : QString();
    QList<Member> members;
    QSet<QString> seen;
    const QVariantList rows =
        snapshot.value(QStringLiteral("members")).toList();
    for (const QVariant &value : rows) {
        const QVariantMap row = value.toMap();
        const QString uid = row.value(QStringLiteral("userId")).toString();
        if (uid.isEmpty())
            continue;
        if (row.value(QStringLiteral("isOwn")).toBool() || uid == ownId)
            continue;
        const QString membership =
            row.value(QStringLiteral("membership")).toString();
        // Allow-list: only joined or invited members are suggestable, and any
        // other label fails closed (the snapshot also carries banned members).
        // Rust says "joined"/"invited"; the mock uses raw "join"/"invite".
        if (membership != QLatin1String("joined")
            && membership != QLatin1String("join")
            && membership != QLatin1String("invited")
            && membership != QLatin1String("invite"))
            continue;
        if (seen.contains(uid))
            continue;
        seen.insert(uid);

        Member mem;
        mem.userId = uid;
        mem.rawDisplayName = row.value(QStringLiteral("displayName")).toString();
        mem.displayName = mem.rawDisplayName.isEmpty()
            ? matrix::user_lookup::localpartOrUserId(uid)
            : mem.rawDisplayName;
        mem.avatarMxc = row.value(QStringLiteral("avatarUrl")).toString();
        mem.role = row.value(QStringLiteral("role")).toString();
        mem.ambiguous = row.value(QStringLiteral("ambiguous")).toBool();
        mem.foldedName = mem.displayName.toCaseFolded();
        mem.foldedLocalpart = localpartOf(uid).toCaseFolded();
        mem.foldedUserId = uid.toCaseFolded();
        members.append(mem);
    }
    m_all = members;
    rebuild();
    setMembersLoaded(true);
}

void MentionSuggestionModel::onMembersChanged(const QString &roomId)
{
    if (roomId != m_roomId || m_roomId.isEmpty())
        return;
    if (m_membersOp == 0)
        requestMembers();
    else
        m_membersRequestOwed = true;
}

void MentionSuggestionModel::onLoggedOut()
{
    m_roomId.clear();
    m_query.clear();
    m_all.clear();
    m_membersOp = 0;
    m_membersRequestOwed = false;
    setMembersLoaded(false);
    clearResults();
}

namespace {

int scoreFoldedHaystack(const QString &q, const QString &hay,
                        int prefixScore, int subScore)
{
    if (hay.isEmpty())
        return -1;
    if (hay.startsWith(q))
        return prefixScore;
    // Word-start scan over space-separated segments, no allocations.
    const QStringView sv(hay);
    const QStringView qv(q);
    int at = 0;
    while (at < hay.size()) {
        const int space = hay.indexOf(QLatin1Char(' '), at);
        const int end = space < 0 ? hay.size() : space;
        if (end - at >= q.size() && sv.mid(at, q.size()) == qv)
            return prefixScore - 10;
        if (space < 0)
            break;
        at = space + 1;
    }
    return hay.contains(q) ? subScore : -1;
}

int scoreMemberFolded(const QString &q, const QString &foldedName,
                      const QString &foldedLocalpart,
                      const QString &foldedUserId)
{
    int best = -1;
    best = qMax(best, scoreFoldedHaystack(q, foldedName, 100, 40));
    best = qMax(best, scoreFoldedHaystack(q, foldedLocalpart, 90, 30));
    best = qMax(best, scoreFoldedHaystack(q, foldedUserId, 80, 20));
    return best;
}

} // namespace

int MentionSuggestionModel::matchScore(const QString &query,
                                       const QString &displayName,
                                       const QString &userId)
{
    const QString q = query.trimmed().toCaseFolded();
    if (q.isEmpty())
        return 1;
    return scoreMemberFolded(q, displayName.toCaseFolded(),
                             localpartOf(userId).toCaseFolded(),
                             userId.toCaseFolded());
}

static bool matchesRoomMention(const QString &query)
{
    const QString q = query.trimmed().toLower();
    if (q.isEmpty())
        return true;
    return QStringLiteral("room").startsWith(q);
}

void MentionSuggestionModel::setRoomMentionAllowed(bool allowed)
{
    if (m_roomMentionAllowed == allowed)
        return;
    m_roomMentionAllowed = allowed;
    Q_EMIT roomMentionAllowedChanged();
    rebuild();
}

void MentionSuggestionModel::rebuild()
{
    const QString q = m_query.trimmed().toCaseFolded();
    struct Scored {
        const Member *member;
        int score;
    };
    QList<Scored> scored;
    scored.reserve(m_all.size());
    for (const Member &m : m_all) {
        const int s = q.isEmpty() ? 1 : scoreMemberFolded(
            q, m.foldedName, m.foldedLocalpart, m.foldedUserId);
        if (s >= 0)
            scored.append({&m, s});
    }
    std::stable_sort(scored.begin(), scored.end(),
                     [](const Scored &a, const Scored &b) {
                         if (a.score != b.score)
                             return a.score > b.score;
                         return a.member->displayName.localeAwareCompare(
                                    b.member->displayName)
                             < 0;
                     });

    QList<Member> next;
    next.reserve(qMin(int(scored.size()), kMaxResults) + 1);
    if (m_roomMentionAllowed && matchesRoomMention(m_query)) {
        Member room;
        room.userId = QStringLiteral("@room");
        room.displayName = QStringLiteral("room");
        room.rawDisplayName = room.displayName;
        room.isRoom = true;
        next.append(room);
    }
    for (int i = 0; i < scored.size() && i < kMaxResults; ++i)
        next.append(*scored.at(i).member);

    bool unchanged = next.size() == m_results.size();
    for (int i = 0; unchanged && i < next.size(); ++i) {
        const Member &a = next.at(i);
        const Member &b = m_results.at(i);
        unchanged = a.userId == b.userId
            && a.displayName == b.displayName
            && a.avatarMxc == b.avatarMxc && a.role == b.role
            && a.ambiguous == b.ambiguous && a.isRoom == b.isRoom;
    }
    if (unchanged)
        return;
    beginResetModel();
    m_results = next;
    endResetModel();
    Q_EMIT countChanged();
}

void MentionSuggestionModel::clearResults()
{
    if (m_results.isEmpty())
        return;
    beginResetModel();
    m_results.clear();
    endResetModel();
    Q_EMIT countChanged();
}

int MentionSuggestionModel::rowCount(const QModelIndex &parent) const
{
    if (parent.isValid())
        return 0;
    return int(m_results.size());
}

QVariant MentionSuggestionModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_results.size())
        return {};
    const Member &m = m_results.at(index.row());
    switch (role) {
    case UserIdRole:
        return m.userId;
    case DisplayNameRole:
        return m.displayName;
    case AvatarMxcRole:
        return m.avatarMxc;
    case AmbiguousRole:
        return m.ambiguous;
    case RoleRole:
        return m.role;
    case IsRoomRole:
        return m.isRoom;
    default:
        return {};
    }
}

QHash<int, QByteArray> MentionSuggestionModel::roleNames() const
{
    return {
        { UserIdRole, "userId" },
        { DisplayNameRole, "displayName" },
        { AvatarMxcRole, "avatarMxc" },
        { AmbiguousRole, "ambiguous" },
        { RoleRole, "role" },
        { IsRoomRole, "isRoom" },
    };
}

QVariantMap MentionSuggestionModel::get(int row) const
{
    QVariantMap out;
    if (row < 0 || row >= m_results.size())
        return out;
    const Member &m = m_results.at(row);
    out.insert(QStringLiteral("userId"), m.userId);
    out.insert(QStringLiteral("displayName"), m.displayName);
    out.insert(QStringLiteral("avatarMxc"), m.avatarMxc);
    out.insert(QStringLiteral("ambiguous"), m.ambiguous);
    out.insert(QStringLiteral("role"), m.role);
    out.insert(QStringLiteral("isRoom"), m.isRoom);
    return out;
}
