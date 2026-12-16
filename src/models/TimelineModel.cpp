#include "models/TimelineModel.h"

#include "matrix/EventPreview.h"
#include "matrix/StateRowText.h"
#include "matrix/MatrixClient.h"
#include "matrix/Permalink.h"
#include "matrix/PresentableName.h"
#include "models/MessageHtml.h"
#include "models/TextDiff.h"
#include "models/UserLookup.h"
#include "profile/UserProfileResolver.h"

#include <QCoreApplication>
#include <QColor>
#include <QCryptographicHash>
#include <QQuickWindow>
#include <QRegularExpression>
#include <QSet>
#include <QTimer>
#include <QUrl>
#include <QVariantMap>

#include <algorithm>

namespace {

// Room id for member lookups. Thread-timeline events carry the composite
// timeline id in `roomId`, which no member cache, receipt or typing set is
// keyed by, so lookups must use the real room. Identity for an ordinary room.
inline QString memberLookupRoomId(const QString &id)
{
    return MatrixClient::threadTimelineRoomId(id);
}

inline QString shownName(const QString &raw, const QString &userId)
{
    const QString name =
        matrix::presentable_name::withoutDirectionalControls(raw);
    return name == userId ? QString() : name;
}

// Only the fixed failure categories may reach QML: a bridge change must not
// turn an SDK error string into visible copy.
QString sendErrorCategory(const QString &raw)
{
    static const QSet<QString> kFixed = {
        QStringLiteral("network"),
        QStringLiteral("rejected"),
        QStringLiteral("room_gone"),
        QStringLiteral("cross_signing_missing"),
        QStringLiteral("own_session_unverified"),
        QStringLiteral("verified_identity_changed"),
        QStringLiteral("verified_user_unsigned_device"),
        QStringLiteral("cross_verification_required"),
        QStringLiteral("unsupported_encryption"),
        QStringLiteral("unknown"),
    };
    if (raw.isEmpty() || kFixed.contains(raw))
        return raw;
    return QStringLiteral("unknown");
}

const QLatin1String kSharedPlaybackEligible("eligible");
const QLatin1String kSharedPlaybackUnsupported("unsupported");
const QLatin1String kSharedPlaybackNotReady("not_ready");
const QLatin1String kSharedPlaybackRefused("refused");

QString sharedPlaybackKindFromSuffix(const QString &filename)
{
    static const QStringList audio = {
        QStringLiteral("aac"), QStringLiteral("aif"), QStringLiteral("aiff"),
        QStringLiteral("amr"), QStringLiteral("caf"), QStringLiteral("flac"),
        QStringLiteral("m4a"), QStringLiteral("mka"), QStringLiteral("mp3"),
        QStringLiteral("oga"), QStringLiteral("ogg"), QStringLiteral("opus"),
        QStringLiteral("wav"), QStringLiteral("weba"), QStringLiteral("wma"),
    };
    static const QStringList video = {
        QStringLiteral("3gp"), QStringLiteral("avi"), QStringLiteral("m2ts"),
        QStringLiteral("m4v"), QStringLiteral("mkv"), QStringLiteral("mov"),
        QStringLiteral("mp4"), QStringLiteral("mpeg"), QStringLiteral("mpg"),
        QStringLiteral("ogv"), QStringLiteral("ts"), QStringLiteral("webm"),
        QStringLiteral("wmv"),
    };
    const QString suffix =
        filename.section(QLatin1Char('.'), -1).trimmed().toLower();
    if (audio.contains(suffix))
        return QStringLiteral("audio");
    if (video.contains(suffix))
        return QStringLiteral("video");
    return {};
}

// A media key is a local registry handle, never a path or an external URL:
// only the SDK-resolved key for this event may reach MediaBridge. Plain
// tokens stay supported for the mock backend; event-shaped keys must match.
bool safeSharedPlaybackKey(const QString &key, const QString &eventId)
{
    if (key.isEmpty() || key.size() > 1024)
        return false;
    if (key.contains(QLatin1String("://"))
        || key.startsWith(QLatin1String("data:"), Qt::CaseInsensitive)
        || key.startsWith(QLatin1String("file:"), Qt::CaseInsensitive)
        || key.contains(QLatin1String("send-queue.localhost"),
                        Qt::CaseInsensitive)
        || key.contains(QLatin1Char('/')) || key.contains(QLatin1Char('\\')))
        return false;
    for (const QChar c : key) {
        if (c.isSpace() || c.category() == QChar::Other_Control)
            return false;
    }
    const bool eventShaped = key.startsWith(QLatin1Char('$'))
        || key.startsWith(QLatin1String("local:"), Qt::CaseInsensitive);
    return !eventShaped || key == eventId
        || key.startsWith(eventId + QLatin1Char('#'));
}

QString sharedPlaybackKindForEvent(const TimelineEvent &event, QString *reason)
{
    switch (event.type) {
    case TimelineEvent::Audio:
        return QStringLiteral("audio");
    case TimelineEvent::Video:
        return QStringLiteral("video");
    case TimelineEvent::File: {
        const QString mimetype = event.mediaMimetype
                                     .section(QLatin1Char(';'), 0, 0)
                                     .trimmed()
                                     .toLower();
        if (mimetype.startsWith(QLatin1String("audio/")))
            return QStringLiteral("audio");
        if (mimetype.startsWith(QLatin1String("video/")))
            return QStringLiteral("video");
        const QString bySuffix = sharedPlaybackKindFromSuffix(
            event.mediaFilename.isEmpty() ? event.body : event.mediaFilename);
        if (!bySuffix.isEmpty())
            return bySuffix;
        if (reason)
            *reason = QStringLiteral("unknown_file");
        return {};
    }
    case TimelineEvent::Image:
        if (reason)
            *reason = QStringLiteral("image");
        return {};
    case TimelineEvent::Sticker:
        if (reason)
            *reason = QStringLiteral("sticker");
        return {};
    default:
        if (reason)
            *reason = QStringLiteral("not_media");
        return {};
    }
}

QString sharedPlaybackRevision(const TimelineEvent &event)
{
    QByteArray material;
    const auto add = [&material](const QString &value) {
        const QByteArray bytes = value.toUtf8();
        material += QByteArray::number(bytes.size());
        material += ':';
        material += bytes;
    };
    add(event.eventId);
    add(event.replacementEventId);
    add(event.mediaKey);
    add(event.mediaMimetype);
    add(event.mediaFilename);
    add(event.mediaMxcUrl);
    add(event.body);
    add(event.formattedBody);
    add(event.edited ? QStringLiteral("1") : QStringLiteral("0"));
    material += QByteArray::number(event.mediaSize);
    material += ':';
    material += QByteArray::number(event.mediaWidth);
    material += ':';
    material += QByteArray::number(event.mediaHeight);
    material += ':';
    material += QByteArray::number(event.mediaDurationMs);
    return QString::fromLatin1(
        QCryptographicHash::hash(material, QCryptographicHash::Sha256).toHex());
}

QLatin1String sharedPlaybackCategoryForReason(const QString &reason)
{
    if (reason == QLatin1String("identity")
        || reason == QLatin1String("unknown_event"))
        return kSharedPlaybackRefused;
    if (reason == QLatin1String("image")
        || reason == QLatin1String("sticker")
        || reason == QLatin1String("not_media")
        || reason == QLatin1String("unknown_file")
        || reason == QLatin1String("nonseekable"))
        return kSharedPlaybackUnsupported;
    return kSharedPlaybackNotReady;
}

bool replyIndexEligible(const TimelineEvent &e, const QString &timelineId)
{
    return !e.replyToEventId.isEmpty() && !e.eventId.isEmpty()
        && !e.redacted && !e.isVirtual()
        && e.type != TimelineEvent::StateChange
        && (e.threadRootId.isEmpty()
            || MatrixClient::threadTimelineRootId(timelineId) == e.threadRootId);
}
}

TimelineModel::TimelineModel(QObject *parent)
    : QAbstractListModel(parent)
{
    connect(this, &TimelineModel::countChanged,
            this, &TimelineModel::refreshLatestCallEvent);
    connect(this, &TimelineModel::countChanged,
            this, &TimelineModel::firstUnreadShownChanged);
    connect(this, &QAbstractItemModel::modelReset,
            this, &TimelineModel::firstUnreadShownChanged);
    connect(this, &TimelineModel::modelReset,
            this, &TimelineModel::refreshLatestCallEvent);
    const auto resync = [this] {
        if (!m_searchActive)
            return;
        const QString before = searchCurrentEventId();
        const int beforeCount = m_searchResults.size();
        recomputeSearch();
        if (searchCurrentEventId() != before
            || m_searchResults.size() != beforeCount)
            Q_EMIT searchChanged();
    };
    connect(this, &QAbstractItemModel::rowsInserted, this, resync);
    connect(this, &QAbstractItemModel::rowsRemoved, this, resync);
    connect(this, &QAbstractItemModel::modelReset, this, resync);
    connect(this, &QAbstractItemModel::dataChanged, this, resync);
    connect(this, &TimelineModel::countChanged, this,
            [this] { refreshSentReceipt(); });
    connect(this, &QAbstractItemModel::modelReset, this,
            [this] { refreshSentReceipt(); });
    connect(this, &QAbstractItemModel::dataChanged, this,
            [this](const QModelIndex &, const QModelIndex &,
                   const QList<int> &roles) {
        if (!roles.isEmpty()) {
            bool relevant = false;
            for (int role : roles) {
                if (role == ReadReceiptsRole || role == ReadReceiptsTotalRole
                    || role == StatusRole || role == IsLocalEchoRole
                    || role == RedactedRole || role == EventIdRole
                    || role == EditedRole) {
                    relevant = true;
                    break;
                }
            }
            if (!relevant)
                return;
        }
        refreshSentReceipt();
    });

}

QString TimelineModel::senderDisplayName(const TimelineEvent &event) const
{
    // The roster first: the name a row carries is the one its sender had
    // when the row was built, and the SDK does not rebuild it on a rename.
    if (m_client) {
        const QString display = shownName(
            m_client->displayNameFor(memberLookupRoomId(event.roomId),
                                     event.sender),
            event.sender);
        if (!display.isEmpty())
            return display;
    }
    const QString carried = shownName(event.senderDisplayName, event.sender);
    if (!carried.isEmpty())
        return carried;
    const QString seen = shownName(m_senderNameIndex.value(event.sender),
                                   event.sender);
    if (!seen.isEmpty())
        return seen;
    if (m_profiles) {
        const UserProfileResolver::Profile p = m_profiles->profile(event.sender);
        const QString profiled = shownName(p.displayName, event.sender);
        if (p.known && !profiled.isEmpty())
            return profiled;
    }
    return matrix::user_lookup::localpartOrUserId(event.sender);
}

QString TimelineModel::senderInitials(const TimelineEvent &event) const
{
    QString name = senderDisplayName(event).trimmed();
    if (name.startsWith(QLatin1Char('@')))
        name = name.mid(1).section(QLatin1Char(':'), 0, 0);
    const QStringList words = name.split(
        QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
    if (words.isEmpty())
        return QStringLiteral("?");
    QString initials = words.first().left(1);
    if (words.size() > 1)
        initials += words.last().left(1);
    return initials.toUpper();
}

namespace {
/// Whether a call row states video intent. The typed field is authoritative;
/// older rows carry only the legacy "m.call.video" state kind. False means
/// "not known to be video", not "audio only".
bool callRowIsVideo(const TimelineEvent &e)
{
    return e.callIsVideo || e.stateKind == QLatin1String("m.call.video");
}

QVariantMap galleryItemVariant(const GalleryItem &g)
{
    QVariantMap item;
    item.insert(QStringLiteral("mediaKey"), g.mediaKey);
    item.insert(QStringLiteral("kind"), g.kind);
    item.insert(QStringLiteral("filename"), g.filename);
    item.insert(QStringLiteral("mimetype"), g.mimetype);
    item.insert(QStringLiteral("size"), g.size);
    item.insert(QStringLiteral("width"), g.width);
    item.insert(QStringLiteral("height"), g.height);
    item.insert(QStringLiteral("durationMs"), g.durationMs);
    item.insert(QStringLiteral("thumbAvailable"), g.thumbAvailable);
    return item;
}
}

// A call row in either shape: the Rust bridge's `msgtype: "call"`
// (TimelineEvent::CallEvent), or a legacy state event with kind "m.call",
// which the mock/HTTP backends and cached timelines still produce. Both must
// render as calls rather than join a "N room updates" group.
bool TimelineModel::isCallEventRow(const TimelineEvent &e)
{
    if (e.type == TimelineEvent::CallEvent)
        return true;
    return e.type == TimelineEvent::StateChange
        && (e.stateKind == QLatin1String("m.call")
            || e.stateKind == QLatin1String("m.call.video"));
}

bool TimelineModel::isIgnoredCallRow(const TimelineEvent &e) const
{
    return isCallEventRow(e) && m_ignoredUsers.contains(e.sender);
}

void TimelineModel::setIgnoredUsers(const QStringList &users)
{
    QSet<QString> next(users.cbegin(), users.cend());
    if (next == m_ignoredUsers)
        return;
    QSet<QString> flipped;
    for (const QString &user : std::as_const(m_ignoredUsers))
        if (!next.contains(user))
            flipped.insert(user);
    for (const QString &user : std::as_const(next))
        if (!m_ignoredUsers.contains(user))
            flipped.insert(user);
    const bool unreadBefore = firstUnreadShown();
    const QHash<QString, QString> receiptsBefore = receiptPositionsByEvent();
    QList<int> flippedRows;
    QList<bool> hostedBefore;
    for (int row = 0; row < m_events.size(); ++row) {
        const auto &e = m_events.at(row);
        if (isCallEventRow(e) && flipped.contains(e.sender)) {
            flippedRows.append(row);
            hostedBefore.append(rowHostsReceipts(row));
        }
    }
    m_ignoredUsers = next;
    for (int i = 0; i < flippedRows.size(); ++i) {
        const int row = flippedRows.at(i);
        const auto idx = index(row);
        Q_EMIT dataChanged(idx, idx, { IgnoredCallRole });
        emitPresentationGroupingChanged(row - 1, row + 1);
        announceReceiptHost(row, receiptsBefore,
                            hostedBefore.at(i) != rowHostsReceipts(row), false);
    }
    if (firstUnreadShown() != unreadBefore)
        Q_EMIT firstUnreadShownChanged();
    refreshLatestCallEvent();
}

void TimelineModel::askIgnoredUsers()
{
    if (!m_client || !m_client->supportsIgnoredUsers())
        return;
    const quint64 op = m_client->requestIgnoredUsers();
    if (op != 0) {
        m_ignoredAskOp = op;
        m_ignoredFloorOp = op;
    }
}

void TimelineModel::refreshLatestCallEvent()
{
    QString found;
    for (auto it = m_events.crbegin(); it != m_events.crend(); ++it) {
        if (!isCallEventRow(*it) || isIgnoredCallRow(*it))
            continue;
        found = it->eventId;
        break;
    }
    if (found == m_latestCallEventId)
        return;
    m_latestCallEventId = found;
    Q_EMIT latestCallEventIdChanged();
}

bool TimelineModel::isThreadReplyAwaitingKeys(const TimelineEvent &e) const
{
    return e.undecryptable && !e.threadRootId.isEmpty()
        && !m_threadRepliesInline
        && !MatrixClient::isThreadTimelineId(m_roomId);
}

bool TimelineModel::isVisualMessage(const TimelineEvent &event) const
{
    return !event.isVirtual() && event.type != TimelineEvent::StateChange
        && !isCallEventRow(event);
}

int TimelineModel::previousMessageRowForGrouping(int row) const
{
    for (int probe = row - 1; probe >= 0; --probe) {
        const auto &candidate = m_events.at(probe);
        if (candidate.type == TimelineEvent::ReadMarker
            || isThreadReplyAwaitingKeys(candidate)
            || isOmittedRedaction(candidate) || isIgnoredCallRow(candidate))
            continue;
        if (!isVisualMessage(candidate))
            return -1;
        return probe;
    }
    return -1;
}

int TimelineModel::nextMessageRowForGrouping(int row) const
{
    for (int probe = row + 1; probe < m_events.size(); ++probe) {
        const auto &candidate = m_events.at(probe);
        if (candidate.type == TimelineEvent::ReadMarker
            || isThreadReplyAwaitingKeys(candidate)
            || isOmittedRedaction(candidate) || isIgnoredCallRow(candidate))
            continue;
        if (!isVisualMessage(candidate))
            return -1;
        return probe;
    }
    return -1;
}

bool TimelineModel::groupingInputsDiffer(const TimelineEvent &before,
                                         const TimelineEvent &after) const
{
    return before.sender != after.sender
        || before.timestamp != after.timestamp
        || before.type != after.type
        || before.redacted != after.redacted
        || before.stateKind != after.stateKind
        || before.stateSentence != after.stateSentence
        || before.undecryptable != after.undecryptable
        || before.threadRootId != after.threadRootId;
}

bool TimelineModel::continuesSenderGroup(int row) const
{
    if (row < 0 || row >= m_events.size())
        return false;
    const auto &event = m_events.at(row);
    if (!isVisualMessage(event) || event.redacted
        || isThreadReplyAwaitingKeys(event))
        return false;
    const int previousRow = previousMessageRowForGrouping(row);
    if (previousRow < 0)
        return false;
    const auto &previous = m_events.at(previousRow);
    if (previous.redacted || previous.sender != event.sender
        || previous.roomId != event.roomId
        || previous.threadRootId != event.threadRootId
        || !previous.timestamp.isValid() || !event.timestamp.isValid()
        || previous.timestamp.date() != event.timestamp.date())
        return false;
    const qint64 gap = previous.timestamp.secsTo(event.timestamp);
    return gap >= 0 && gap < m_senderGroupWindowSeconds;
}

bool TimelineModel::imageGridEligible(const TimelineEvent &e) const
{
    if (e.type != TimelineEvent::Image || e.isVirtual() || e.redacted
        || e.undecryptable || e.isLocalEcho || e.status != TimelineEvent::Sent
        || e.eventId.isEmpty() || e.eventId.startsWith(QLatin1String("local:")))
        return false;
    if (e.mediaKey.isEmpty() && e.mediaMxcUrl.isEmpty())
        return false;
    const QString mime = e.mediaMimetype.toLower();
    if (mime == QLatin1String("image/gif") || mime.startsWith(QLatin1String("image/svg")))
        return false;
    if (e.edited || e.mediaSpoiler || !e.galleryItems.isEmpty()
        || !e.reactions.isEmpty() || !e.replyToEventId.isEmpty()
        || e.isThreadRoot || e.threadReplyCount > 0
        || m_threadReplyCounts.contains(e.eventId)
        || !e.formattedBody.isEmpty())
        return false;
    const QString body = e.body.trimmed();
    const QString name = e.mediaFilename.trimmed();
    return body.isEmpty()
        || (!name.isEmpty()
            && body.compare(name, Qt::CaseInsensitive) == 0);
}

bool TimelineModel::imageGridJoins(const TimelineEvent &previous,
                                   const TimelineEvent &e) const
{
    if (previous.sender != e.sender || previous.roomId != e.roomId
        || previous.threadRootId != e.threadRootId
        || !previous.timestamp.isValid() || !e.timestamp.isValid()
        || previous.timestamp.date() != e.timestamp.date())
        return false;
    const qint64 gap = previous.timestamp.secsTo(e.timestamp);
    return gap >= 0 && gap < m_senderGroupWindowSeconds;
}

// Consecutive captionless images from one sender, chunked from the oldest
// into groups of at most kImageGridMaxTiles; a group of one is no grid.
const QList<TimelineModel::ImageGridSlot> &TimelineModel::imageGridSlots() const
{
    if (!m_imageGridDirty && m_imageGridSlots.size() == m_events.size())
        return m_imageGridSlots;
    const int n = static_cast<int>(m_events.size());
    m_imageGridSlots = QList<ImageGridSlot>(n);
    QList<int> group;
    const auto flush = [this, &group]() {
        if (group.size() >= 2) {
            for (int i = 0; i < group.size(); ++i)
                m_imageGridSlots[group.at(i)] = { group.first(), i,
                                                  static_cast<int>(group.size()) };
        }
        group.clear();
    };
    int previous = -1;
    for (int row = 0; row < n; ++row) {
        const auto &e = m_events.at(row);
        if (isThreadReplyAwaitingKeys(e) || isOmittedRedaction(e)
            || isIgnoredCallRow(e))
            continue;
        if (!imageGridEligible(e)) {
            flush();
            previous = -1;
            continue;
        }
        if (previous < 0 || !imageGridJoins(m_events.at(previous), e)
            || group.size() >= kImageGridMaxTiles)
            flush();
        group.append(row);
        previous = row;
    }
    flush();
    m_imageGridDirty = false;
    return m_imageGridSlots;
}

bool TimelineModel::isImageGridFollower(int row) const
{
    const auto &grid = imageGridSlots();
    return row >= 0 && row < grid.size() && grid.at(row).index > 0;
}

int TimelineModel::imageGridLeaderRow(int row) const
{
    const auto &grid = imageGridSlots();
    if (row < 0 || row >= grid.size() || grid.at(row).leaderRow < 0)
        return row;
    return grid.at(row).leaderRow;
}

QVariantList TimelineModel::imageGridItemsFrom(int leaderRow) const
{
    const auto &grid = imageGridSlots();
    QVariantList out;
    if (leaderRow < 0 || leaderRow >= grid.size()
        || grid.at(leaderRow).index != 0)
        return out;
    const int size = grid.at(leaderRow).size;
    for (int row = leaderRow; row < grid.size() && out.size() < size; ++row) {
        if (grid.at(row).leaderRow != leaderRow)
            continue;
        const auto &e = m_events.at(row);
        const QString mxcThumb = e.mediaThumbnailMxcUrl.isEmpty()
            ? e.mediaMxcUrl : e.mediaThumbnailMxcUrl;
        QVariantMap item;
        item.insert(QStringLiteral("stableId"),
                    e.itemId.isEmpty() ? e.eventId : e.itemId);
        item.insert(QStringLiteral("eventId"), e.eventId);
        item.insert(QStringLiteral("mediaKey"), e.mediaKey);
        item.insert(QStringLiteral("mediaUrl"), mediaHttp(e.mediaMxcUrl));
        item.insert(QStringLiteral("mediaThumbUrl"), mediaThumbHttp(mxcThumb, 800, 600));
        item.insert(QStringLiteral("mimetype"), e.mediaMimetype);
        item.insert(QStringLiteral("filename"),
                    e.mediaFilename.isEmpty() ? e.body : e.mediaFilename);
        item.insert(QStringLiteral("width"), e.mediaWidth);
        item.insert(QStringLiteral("height"), e.mediaHeight);
        item.insert(QStringLiteral("sourceAvailable"), e.mediaSourceAvailable);
        item.insert(QStringLiteral("thumbAvailable"), e.mediaThumbAvailable);
        item.insert(QStringLiteral("timestamp"), e.timestamp);
        out.append(item);
    }
    return out;
}

QString TimelineModel::imageGridSignature(int row) const
{
    const auto &grid = imageGridSlots();
    if (row < 0 || row >= grid.size() || grid.at(row).leaderRow < 0)
        return {};
    const ImageGridSlot &slot = grid.at(row);
    QString sig = QString::number(slot.index) + QLatin1Char('/')
        + stableIdAt(slot.leaderRow);
    if (slot.index != 0)
        return sig;
    for (int r = row, seen = 0; r < grid.size() && seen < slot.size; ++r) {
        if (grid.at(r).leaderRow != row)
            continue;
        ++seen;
        const auto &e = m_events.at(r);
        sig += QLatin1Char('|') + stableIdAt(r) + QLatin1Char(' ') + e.mediaKey
            + QLatin1Char(' ') + e.mediaMxcUrl
            + (e.mediaThumbAvailable ? QLatin1Char('t') : QLatin1Char('-'))
            + (e.mediaSourceAvailable ? QLatin1Char('s') : QLatin1Char('-'))
            + QString::number(e.mediaWidth) + QLatin1Char('x')
            + QString::number(e.mediaHeight);
    }
    return sig;
}

void TimelineModel::refreshImageGrid()
{
    m_imageGridDirty = true;
    const int n = static_cast<int>(m_events.size());
    QHash<QString, QString> now;
    for (int row = 0; row < n; ++row) {
        const QString key = stableIdAt(row);
        const QString sig = imageGridSignature(row);
        if (!sig.isEmpty())
            now.insert(key, sig);
        if (m_imageGridAnnounced.value(key) == sig)
            continue;
        const auto idx = index(row);
        Q_EMIT dataChanged(idx, idx,
                           { ImageGridIndexRole, ImageGridItemsRole,
                             ReadReceiptsRole, ReadReceiptsTotalRole,
                             SentReceiptRole });
    }
    m_imageGridAnnounced = now;
}

void TimelineModel::forgetImageGridAnnouncements()
{
    m_imageGridDirty = true;
    m_imageGridAnnounced.clear();
    for (int row = 0; row < m_events.size(); ++row) {
        const QString sig = imageGridSignature(row);
        if (!sig.isEmpty())
            m_imageGridAnnounced.insert(stableIdAt(row), sig);
    }
}

void TimelineModel::setSenderGroupWindowSeconds(int seconds)
{
    seconds = qBound(60, seconds, 24 * 60 * 60);
    if (m_senderGroupWindowSeconds == seconds)
        return;
    m_senderGroupWindowSeconds = seconds;
    refreshImageGrid();
    const int rows = rowCount();
    if (rows <= 0)
        return;
    Q_EMIT dataChanged(index(0), index(rows - 1),
                       { SameSenderAsPreviousRole, BeginsSenderGroupRole,
                         ContinuesSenderGroupRole, EndsSenderGroupRole,
                         ShowSenderIdentityRole });
}

void TimelineModel::setClient(MatrixClient *client)
{
    if (m_client == client)
        return;
    if (m_client)
        m_client->disconnect(this);
    m_client = client;
    m_ignoredUsers.clear();
    m_ignoredAskOp = 0;
    m_ignoredFloorOp = 0;
    m_ignoredStaleOp = 0;
    ++m_viewGeneration;
    m_sharedSeekability.clear();
    m_selfUserId = m_client ? m_client->currentUserId() : QString{};
    if (m_client) {
        connect(m_client, &MatrixClient::eventAppended,
                this, &TimelineModel::onEventAppended);
        connect(m_client, &MatrixClient::editHistoryReceived, this,
                [this](const QString &roomId, const QString &eventId, bool ok,
                       bool partial, const QVariantList &revisions) {
            if (roomId != m_realRoomId)
                return;
            Q_EMIT editHistoryReceived(eventId, ok, partial, revisions);
        });
        connect(m_client, &MatrixClient::eventSourceReceived, this,
                [this](const QString &roomId, const QString &eventId, bool ok,
                       const QString &json, const QVariantMap &encryption) {
            if (roomId != m_realRoomId)
                return;
            Q_EMIT eventSourceReceived(eventId, ok, json, encryption);
        });
        connect(m_client, &MatrixClient::eventReplaced,
                this, &TimelineModel::onEventReplaced);
        connect(m_client, &MatrixClient::eventStatusChanged,
                this, &TimelineModel::onEventStatusChanged);
        connect(m_client, &MatrixClient::eventEdited,
                this, &TimelineModel::onEventEdited);
        connect(m_client, &MatrixClient::eventRedacted,
                this, &TimelineModel::onEventRedacted);
        connect(m_client, &MatrixClient::reactionsChanged,
                this, &TimelineModel::onReactionsChanged);
        connect(m_client, &MatrixClient::eventsPrepended,
                this, &TimelineModel::onEventsPrepended);
        connect(m_client, &MatrixClient::eventInsertedAt,
                this, &TimelineModel::onEventInsertedAt);
        connect(m_client, &MatrixClient::eventsInsertedAt,
                this, &TimelineModel::onEventsInsertedAt);
        connect(m_client, &MatrixClient::eventChangedAt,
                this, &TimelineModel::onEventChangedAt);
        connect(m_client, &MatrixClient::eventRemovedAt,
                this, &TimelineModel::onEventRemovedAt);
        connect(m_client, &MatrixClient::eventsTruncatedTo,
                this, &TimelineModel::onEventsTruncatedTo);
        connect(m_client, &MatrixClient::timelineReset,
                this, &TimelineModel::onTimelineReset);
        connect(m_client, &MatrixClient::loggedOut,
                this, &TimelineModel::onLoggedOut);
        connect(m_client, &MatrixClient::sendCancelTooLate,
                this, &TimelineModel::onSendCancelTooLate);
        connect(m_client, &MatrixClient::typingChanged,
                this, &TimelineModel::onTypingChanged);
        connect(m_client, &MatrixClient::membersChanged,
                this, &TimelineModel::onMembersChanged);
        connect(m_client, &MatrixClient::paginationStateChanged,
                this, &TimelineModel::onPaginationStateChanged);
        connect(m_client, &MatrixClient::loginSucceeded, this,
                [this](const QString &userId) {
                    m_selfUserId = userId;
                    refreshSentReceipt();
                    askIgnoredUsers();
                });
        connect(m_client, &MatrixClient::ignoredUsersChanged, this,
                [this](const QStringList &users) {
                    if (m_ignoredAskOp != 0) {
                        m_ignoredStaleOp = m_ignoredAskOp;
                        m_ignoredAskOp = 0;
                    }
                    setIgnoredUsers(users);
                });
        connect(m_client, &MatrixClient::ignoredUsersReceived, this,
                [this](quint64 opId, bool ok, const QStringList &users) {
                    if (opId != 0 && m_ignoredFloorOp != 0
                        && opId < m_ignoredFloorOp)
                        return;
                    if (opId != 0 && m_ignoredStaleOp != 0
                        && opId == m_ignoredStaleOp) {
                        m_ignoredStaleOp = 0;
                        return;
                    }
                    if (opId != 0 && m_ignoredAskOp != 0
                        && opId == m_ignoredAskOp)
                        m_ignoredAskOp = 0;
                    if (ok)
                        setIgnoredUsers(users);
                });
        if (m_client->isLoggedIn())
            askIgnoredUsers();
    }
    reload();
    refreshTypingText();
    Q_EMIT paginationChanged();
}

void TimelineModel::setProfileResolver(UserProfileResolver *resolver)
{
    if (m_profiles == resolver)
        return;
    if (m_profiles)
        m_profiles->disconnect(this);
    m_profiles = resolver;
    if (m_profiles) {
        connect(m_profiles, &UserProfileResolver::resolved, this,
                [this](const QString &userId, const QString &,
                       const QString &) {
                    refreshStaleMentionRows();
                    refreshReceiptReader(userId);
                    for (int row = 0; row < m_events.size(); ++row) {
                        const auto &event = m_events.at(row);
                        QList<int> roles;
                        if (event.sender == userId)
                            roles << SenderDisplayNameRole
                                  << SenderInitialsRole;
                        if (event.threadLatestSender == userId)
                            roles << ThreadLatestSenderDisplayNameRole;
                        if (replySenderUserId(event) == userId)
                            roles << ReplyToSenderRole;
                        for (const auto &reaction : event.reactions) {
                            if (reaction.senders.contains(userId)) {
                                roles << ReactionsRole;
                                break;
                            }
                        }
                        if (roles.isEmpty())
                            continue;
                        const QModelIndex idx = index(row);
                        Q_EMIT dataChanged(idx, idx, roles);
                    }
                });
    }
}

QString TimelineModel::mentionNameFor(const QString &userId, bool ask) const
{
    // m_realRoomId, never m_roomId: a lookup against a thread's composite id
    // always misses.
    // Backends return the raw user id when nothing is known: unresolved, not a
    // display name. Direction overrides go, as in senderDisplayName(); the
    // sanitizer escapes the name, which does not neutralise an RLO.
    QString name = m_client
                       ? shownName(m_client->displayNameFor(m_realRoomId, userId),
                                   userId)
                       : QString();
    if (name.isEmpty() && m_profiles) {
        const UserProfileResolver::Profile p = m_profiles->profile(userId);
        const QString profiled = shownName(p.displayName, userId);
        if (p.known && !profiled.isEmpty())
            name = profiled;
        else if (ask && !p.known)
            m_profiles->request(userId);
    }
    return name;
}

void TimelineModel::setRoomId(const QString &roomId)
{
    if (m_roomId == roomId)
        return;
    m_roomId = roomId;
    m_realRoomId = MatrixClient::threadTimelineRoomId(roomId);
    Q_EMIT roomIdChanged();
    endSearch();
    m_spoilersRevealed.clear();
    m_sharedSeekability.clear();
    ++m_viewGeneration;
    m_cancelRequested.clear();
    m_tooLateToCancel.clear();
    if (!m_threadFilterRootId.isEmpty()) {
        m_threadFilterRootId.clear();
        Q_EMIT threadFilterRootIdChanged();
        Q_EMIT threadPresentationChanged();
    }
    if (m_deferReloads && !roomId.isEmpty()) {
        cancelPendingReload();
        const quint64 serial = ++m_nextReloadSerial;
        m_pendingReloadSerial = serial;
        Q_EMIT pendingReloadChanged();
        if (!m_events.isEmpty())
            resetEvents({});
        schedulePendingReload(serial);
    } else {
        reload();
    }
    refreshTypingText();
    Q_EMIT paginationChanged();
}

void TimelineModel::setDeferReloads(bool on)
{
    m_deferReloads = on;
    if (!on && pendingReload())
        applyPendingReload();
}

void TimelineModel::setReloadWindow(QQuickWindow *window)
{
    m_reloadWindow = window;
}

void TimelineModel::schedulePendingReload(quint64 serial)
{
    const auto apply = [this, serial] {
        if (m_pendingReloadSerial == serial)
            applyPendingReload();
    };
    if (QQuickWindow *window = m_reloadWindow) {
        if (window->isVisible()) {
            QObject::disconnect(m_reloadFrameConnection);
            m_reloadFrameConnection = connect(window, &QQuickWindow::frameSwapped,
                                              this, apply);
            QTimer::singleShot(250, this, apply);
            return;
        }
    }
    QTimer::singleShot(0, this, apply);
}

void TimelineModel::applyPendingReload()
{
    const QString roomId = m_roomId;
    reload();
    Q_EMIT deferredReloadApplied(roomId);
}

void TimelineModel::cancelPendingReload()
{
    QObject::disconnect(m_reloadFrameConnection);
    m_reloadFrameConnection = {};
    if (m_pendingReloadSerial == 0)
        return;
    m_pendingReloadSerial = 0;
    Q_EMIT pendingReloadChanged();
}

void TimelineModel::setThreadRepliesInline(bool on)
{
    if (m_threadRepliesInline == on)
        return;
    m_threadRepliesInline = on;
    if (!on && !m_threadFilterRootId.isEmpty()) {
        m_threadFilterRootId.clear();
        Q_EMIT threadFilterRootIdChanged();
    }
    Q_EMIT threadPresentationChanged();
    refreshImageGrid();
    if (!m_events.isEmpty())
        Q_EMIT dataChanged(index(0), index(rowCount() - 1));
}

void TimelineModel::setThreadFilterRootId(const QString &rootEventId)
{
    const QString next = m_threadRepliesInline ? rootEventId : QString();
    if (m_threadFilterRootId == next)
        return;
    m_threadFilterRootId = next;
    Q_EMIT threadFilterRootIdChanged();
    Q_EMIT threadPresentationChanged();
}

void TimelineModel::setHideThreadReplies(bool hide)
{
    if (m_hideThreadReplies == hide)
        return;
    m_hideThreadReplies = hide;
    Q_EMIT threadPresentationChanged();
}

void TimelineModel::clearThreadFilters()
{
    setThreadFilterRootId(QString());
}

void TimelineModel::beginSearch(const QString &query)
{
    m_searchActive = true;
    m_searchQuery = query;
    recomputeSearch();
    m_searchIndex = m_searchResults.isEmpty()
                        ? -1
                        : static_cast<int>(m_searchResults.size()) - 1;
    Q_EMIT searchChanged();
}

void TimelineModel::updateSearch(const QString &query)
{
    if (!m_searchActive) {
        beginSearch(query);
        return;
    }
    if (query == m_searchQuery)
        return;
    m_searchQuery = query;
    recomputeSearch();
    m_searchIndex = m_searchResults.isEmpty()
                        ? -1
                        : static_cast<int>(m_searchResults.size()) - 1;
    Q_EMIT searchChanged();
}

void TimelineModel::searchNext()
{
    if (m_searchResults.isEmpty())
        return;
    m_searchIndex = (m_searchIndex + 1) % m_searchResults.size();
    Q_EMIT searchChanged();
}

void TimelineModel::searchPrev()
{
    if (m_searchResults.isEmpty())
        return;
    const int n = static_cast<int>(m_searchResults.size());
    m_searchIndex = (m_searchIndex - 1 + n) % n;
    Q_EMIT searchChanged();
}

void TimelineModel::endSearch()
{
    if (!m_searchActive && m_searchQuery.isEmpty() && m_searchResults.isEmpty()
        && m_searchIndex < 0)
        return;
    m_searchActive = false;
    m_searchQuery.clear();
    m_searchResults.clear();
    m_searchIndex = -1;
    Q_EMIT searchChanged();
}

void TimelineModel::recomputeSearch()
{
    const QString wasSelected = (m_searchIndex >= 0
                                 && m_searchIndex < m_searchResults.size())
                                    ? m_searchResults.at(m_searchIndex)
                                    : QString{};
    m_searchResults.clear();
    const QString needle = m_searchQuery.trimmed();
    if (m_searchActive && !needle.isEmpty()) {
        for (int raw = 0; raw < m_events.size(); ++raw) {
            const auto &event = m_events.at(raw);
            if (event.isVirtual() || event.eventId.isEmpty())
                continue;
            if (event.type == TimelineEvent::StateChange || event.redacted)
                continue;
            if (event.body.contains(needle, Qt::CaseInsensitive))
                m_searchResults.append(event.eventId);
        }
    }
    if (m_searchResults.isEmpty()) {
        m_searchIndex = -1;
        return;
    }
    const int keep = m_searchResults.indexOf(wasSelected);
    m_searchIndex = keep >= 0 ? keep
                              : static_cast<int>(m_searchResults.size()) - 1;
}

void TimelineModel::retranslate()
{
    if (m_events.isEmpty())
        return;
    Q_EMIT dataChanged(index(0), index(int(m_events.size()) - 1),
                       { BodyRole, StateGroupEntriesRole, CallEventTextRole });
}

int TimelineModel::rowCount(const QModelIndex &parent) const
{
    if (parent.isValid())
        return 0;
    return static_cast<int>(m_events.size());
}

QUrl TimelineModel::mediaHttp(const QString &mxc) const
{
    if (!m_client || mxc.isEmpty()) return {};
    return m_client->mediaDownloadUrl(mxc);
}

QUrl TimelineModel::mediaThumbHttp(const QString &mxc, int w, int h) const
{
    if (!m_client || mxc.isEmpty()) return {};
    return m_client->mediaThumbnailUrl(mxc, w, h, false);
}

QString TimelineModel::memberDisplayName(const QString &roomId,
                                        const QString &userId) const
{
    if (userId.isEmpty())
        return {};
    if (m_client) {
        const QString resolved =
            shownName(m_client->displayNameFor(roomId, userId), userId);
        if (!resolved.isEmpty())
            return resolved;
    }
    return matrix::user_lookup::localpartOrUserId(userId);
}

QString TimelineModel::readerDisplayName(const QString &roomId,
                                        const QString &userId) const
{
    if (userId.isEmpty())
        return {};
    if (m_client) {
        const QString resolved =
            shownName(m_client->displayNameFor(roomId, userId), userId);
        if (!resolved.isEmpty())
            return resolved;
    }
    const QString seen = shownName(m_senderNameIndex.value(userId), userId);
    if (!seen.isEmpty())
        return seen;
    if (m_profiles) {
        const UserProfileResolver::Profile p = m_profiles->profile(userId);
        const QString profiled = shownName(p.displayName, userId);
        if (p.known && !profiled.isEmpty())
            return profiled;
        if (!p.known)
            m_profiles->request(userId);
    }
    return matrix::user_lookup::localpartOrUserId(userId);
}

QString TimelineModel::readerAvatarMxc(const QString &roomId,
                                       const QString &userId) const
{
    QString avatar =
        m_client ? m_client->avatarMxcFor(roomId, userId) : QString{};
    if (avatar.isEmpty())
        avatar = m_senderAvatarIndex.value(userId);
    if (avatar.isEmpty() && m_profiles)
        avatar = m_profiles->profile(userId).avatarUrl;
    return avatar;
}

void TimelineModel::refreshReceiptReader(const QString &userId)
{
    const int row = latestReceiptRows().value(userId, -1);
    if (row < 0)
        return;
    const int host = receiptHostRow(row);
    if (host < 0 || host >= rowCount())
        return;
    const QModelIndex idx = index(host);
    Q_EMIT dataChanged(idx, idx, { ReadReceiptsRole });
}

QVariantList TimelineModel::reactionsVariant(const TimelineEvent &e) const
{
    const QString lookupRoom = memberLookupRoomId(e.roomId);
    QVariantList out;
    out.reserve(e.reactions.size());
    for (const auto &r : e.reactions) {
        QVariantMap m;
        m.insert(QStringLiteral("key"),   r.key);
        m.insert(QStringLiteral("count"), r.count);
        m.insert(QStringLiteral("byMe"),  r.byMe);
        QStringList names;
        names.reserve(r.senders.size());
        for (const QString &userId : r.senders) {
            const QString name = readerDisplayName(lookupRoom, userId);
            if (!name.isEmpty())
                names.append(name);
        }
        m.insert(QStringLiteral("reactorNames"),  names);
        m.insert(QStringLiteral("reactorTotal"),  r.count);
        out.append(m);
    }
    return out;
}

QVariantList TimelineModel::pollAnswersVariant(const TimelineEvent &e) const
{
    QVariantList out;
    out.reserve(e.pollAnswers.size());
    for (const auto &a : e.pollAnswers) {
        QVariantMap m;
        m.insert(QStringLiteral("id"),    a.id);
        m.insert(QStringLiteral("text"),  a.text);
        m.insert(QStringLiteral("count"), a.count);
        m.insert(QStringLiteral("byMe"),  a.byMe);
        out.append(m);
    }
    return out;
}

QVariantList TimelineModel::readReceiptsVariant(const TimelineEvent &e) const
{
    QList<ReadReceipt> receipts;
    receipts.reserve(e.readBy.size());
    for (const auto &r : e.readBy) {
        if (r.userId != m_selfUserId)
            receipts.append(r);
    }
    std::stable_sort(receipts.begin(), receipts.end(),
                     [](const ReadReceipt &a, const ReadReceipt &b) {
                         return a.tsMs > b.tsMs;
                     });
    const QString lookupRoom = memberLookupRoomId(e.roomId);
    QVariantList out;
    out.reserve(receipts.size());
    for (const auto &r : receipts) {
        const QString display = readerDisplayName(lookupRoom, r.userId);
        const QString avatar = readerAvatarMxc(lookupRoom, r.userId);
        QVariantMap m;
        m.insert(QStringLiteral("userId"),      r.userId);
        m.insert(QStringLiteral("displayName"), display);
        m.insert(QStringLiteral("avatarMxc"),   avatar);
        m.insert(QStringLiteral("tsMs"),        r.tsMs);
        out.append(m);
    }
    return out;
}

namespace {
bool isRtcMembershipKind(const QString &kind)
{
    return kind == QLatin1String("org.matrix.msc3401.call.member")
        || kind == QLatin1String("org.matrix.msc4143.rtc.member")
        || kind == QLatin1String("m.call.member")
        || kind == QLatin1String("m.rtc.member");
}

// The SDK cannot tell an unknown-type thread reply from a main-timeline event,
// so a hidden event that names a thread never shows in the main timeline.
bool isOmittedStateRow(const TimelineEvent &e)
{
    return e.pollRelation || isRtcMembershipKind(e.stateKind)
        || (e.stateKind == QLatin1String("hidden_event")
            && (!e.threadRootId.isEmpty()
                || e.stateTarget == QLatin1String("m.reaction")));
}
}

int TimelineModel::stateGroupLeaderRow(int row) const
{
    if (row < 0 || row >= m_events.size()
        || m_events.at(row).type != TimelineEvent::StateChange
        || isCallEventRow(m_events.at(row)))
        return -1;

    int leader = row;
    int probe = row - 1;
    while (probe >= 0) {
        const auto &e = m_events.at(probe);
        if (e.type == TimelineEvent::StateChange && !isCallEventRow(e)) {
            leader = probe;
            --probe;
            continue;
        }
        if (e.type == TimelineEvent::DateDivider && !dividerJoinsStateRun(probe))
            break;
        if (e.isVirtual() || isOmittedRedaction(e) || isIgnoredCallRow(e)) {
            --probe;
            continue;
        }
        break;
    }
    return leader;
}

bool TimelineModel::isVisibleStateEntry(const TimelineEvent &e) const
{
    return e.type == TimelineEvent::StateChange && !isCallEventRow(e)
        && !isOmittedStateRow(e) && activityKindVisible(e.stateKind);
}

// A divider sits inside a merged multi-day run when both neighbouring days hold
// visible activity and the later day is not followed by a message, which needs
// its day's divider to stay truthful.
bool TimelineModel::dividerJoinsStateRun(int dividerRow) const
{
    const auto daySide = [this](int row, int step, bool needDivider) {
        bool visible = false;
        for (; row >= 0 && row < m_events.size(); row += step) {
            const auto &e = m_events.at(row);
            if (e.type == TimelineEvent::DateDivider)
                return visible;
            if (isVisibleStateEntry(e))
                visible = true;
            else if (!e.isVirtual() && !isOmittedRedaction(e)
                     && !isIgnoredCallRow(e)
                     && (e.type != TimelineEvent::StateChange || isCallEventRow(e)))
                return visible && !needDivider;
        }
        return visible;
    };
    return daySide(dividerRow - 1, -1, false) && daySide(dividerRow + 1, 1, true);
}

// A redacted thread root keeps its row with the setting off, or its thread
// would have no entry point in the timeline (§8).
bool TimelineModel::isOmittedRedaction(const TimelineEvent &e) const
{
    return !m_showRedactions && e.redacted && !e.isThreadRoot
        && !m_threadReplyCounts.contains(e.eventId);
}

int TimelineModel::deletedGroupLeaderRow(int row) const
{
    if (row < 0 || row >= m_events.size() || !m_events.at(row).redacted)
        return -1;
    if (!m_showRedactions)
        return row;

    int leader = row;
    int probe = row - 1;
    while (probe >= 0) {
        const auto &e = m_events.at(probe);
        if (e.redacted) {
            leader = probe;
            --probe;
            continue;
        }
        if (e.type == TimelineEvent::DateDivider)
            break;
        if (e.isVirtual()) {
            --probe;
            continue;
        }
        break;
    }
    return leader;
}

int TimelineModel::deletedGroupLengthFrom(int leaderRow) const
{
    if (leaderRow < 0 || leaderRow >= m_events.size())
        return 0;
    if (!m_showRedactions)
        return m_events.at(leaderRow).redacted ? 1 : 0;
    int count = 0;
    for (int row = leaderRow; row < m_events.size(); ++row) {
        const auto &e = m_events.at(row);
        if (e.redacted) {
            ++count;
            continue;
        }
        if (e.type == TimelineEvent::DateDivider)
            break;
        if (e.isVirtual())
            continue;
        break;
    }
    return count;
}

int TimelineModel::readMarkerRow() const
{
    for (int row = 0; row < m_events.size(); ++row) {
        if (m_events.at(row).type == TimelineEvent::ReadMarker)
            return row;
    }
    return -1;
}

bool TimelineModel::firstUnreadShown() const
{
    const int row = readMarkerRow();
    return row >= 0 && dividerIntroducesVisibleContent(row);
}

int TimelineModel::stateActivityRowCount() const
{
    int count = 0;
    for (const auto &event : m_events) {
        if (event.type == TimelineEvent::StateChange && !isCallEventRow(event))
            ++count;
    }
    return count;
}

int TimelineModel::stateGroupCount() const
{
    int groups = 0;
    for (int row = 0; row < m_events.size(); ++row) {
        if (m_events.at(row).type != TimelineEvent::StateChange)
            continue;
        if (isCallEventRow(m_events.at(row)))
            continue;
        if (stateGroupLeaderRow(row) == row)
            ++groups;
    }
    return groups;
}

QVariantList TimelineModel::stateGroupEntriesFrom(int leaderRow) const
{
    QVariantList entries;
    // The last row a repeated custom state event may merge into, and the
    // event it was built from rather than the counted sentence it now shows.
    int collapseAt = -1;
    QString collapseKind;
    QString collapseSender;
    QString collapseDescription;
    for (int i = leaderRow; i < m_events.size();) {
        const auto &e = m_events.at(i);
        if (isCallEventRow(e)) {
            if (isIgnoredCallRow(e)) {
                ++i;
                continue;
            }
            break;
        }
        if (e.type == TimelineEvent::StateChange) {
            if (isOmittedStateRow(e)) {
                ++i;
                continue;
            }
            if (!activityKindVisible(e.stateKind)) {
                ++i;
                continue;
            }
            const bool pack =
                e.stateKind == QLatin1String("im.ponies.room_emotes")
                || e.stateKind == QLatin1String("m.room.image_pack");
            const bool collapsible =
                !e.redacted
                && (e.stateKind == QLatin1String("org.lightning_matrix.room.background")
                    || (pack && !e.stateTarget.isEmpty()));
            const QString description = visibleBodyFor(e);
            if (collapsible && collapseAt >= 0
                && collapseKind == e.stateKind
                && collapseSender == e.sender
                && collapseDescription == description) {
                QVariantMap last = entries.at(collapseAt).toMap();
                const int count =
                    last.value(QStringLiteral("count"), 1).toInt() + 1;
                last.insert(QStringLiteral("count"), count);
                last.insert(QStringLiteral("description"),
                            matrix::preview::stateRowTextCounted(
                                e, senderDisplayName(e), count));
                entries.replace(collapseAt, last);
                ++i;
                continue;
            }
            QVariantMap entry;
            entry.insert(QStringLiteral("stableEventId"),
                         e.itemId.isEmpty() ? e.eventId : e.itemId);
            entry.insert(QStringLiteral("eventId"), e.eventId);
            entry.insert(QStringLiteral("eventKind"), e.stateKind);
            entry.insert(QStringLiteral("membershipChange"),
                         e.membershipChange);
            entry.insert(QStringLiteral("actorUserId"), e.sender);
            entry.insert(QStringLiteral("actorDisplayName"),
                         senderDisplayName(e));
            entry.insert(QStringLiteral("affectedMemberDisplayName"), e.stateTarget);
            entry.insert(QStringLiteral("description"), description);
            entry.insert(QStringLiteral("timestamp"), e.timestamp);
            entry.insert(QStringLiteral("count"), 1);
            entries.append(entry);
            collapseAt = collapsible ? entries.size() - 1 : -1;
            collapseKind = collapsible ? e.stateKind : QString();
            collapseSender = collapsible ? e.sender : QString();
            collapseDescription = collapsible ? description : QString();
            ++i;
            continue;
        }
        if (e.type == TimelineEvent::DateDivider && !dividerJoinsStateRun(i))
            break;
        if (e.isVirtual() || isOmittedRedaction(e)) {
            ++i;
            continue;
        }
        break;
    }
    return entries;
}

bool TimelineModel::rowHostsReceipts(int row) const
{
    if (row < 0 || row >= m_events.size())
        return false;
    const auto &e = m_events.at(row);
    if (e.isVirtual() || e.type == TimelineEvent::DateDivider)
        return false;
    if (isThreadReplyAwaitingKeys(e) || isOmittedRedaction(e)
        || isIgnoredCallRow(e))
        return false;
    if (isImageGridFollower(row))
        return false;
    if (isCallEventRow(e))
        return true;
    if (e.type != TimelineEvent::StateChange)
        return true;
    if (isOmittedStateRow(e))
        return false;
    if (stateGroupLeaderRow(row) != row)
        return false;
    const QVariantList entries = stateGroupEntriesFrom(row);
    for (const auto &entry : entries) {
        const QString kind =
            entry.toMap().value(QStringLiteral("eventKind")).toString();
        if (activityKindVisible(kind))
            return true;
    }
    return false;
}

int TimelineModel::sentReceiptRow() const
{
    if (m_selfUserId.isEmpty() || m_roomId != m_realRoomId)
        return -1;
    int own = -1;
    for (int r = static_cast<int>(m_events.size()) - 1; r >= 0; --r) {
        const auto &e = m_events.at(r);
        if (e.sender != m_selfUserId)
            continue;
        if (e.isVirtual() || e.type == TimelineEvent::DateDivider
            || e.type == TimelineEvent::StateChange || isCallEventRow(e)
            || e.redacted)
            continue;
        if (e.isLocalEcho || e.status != TimelineEvent::Sent
            || e.eventId.isEmpty())
            continue;
        own = r;
        break;
    }
    if (own < 0)
        return -1;
    for (int r = own; r < m_events.size(); ++r) {
        const auto &e = m_events.at(r);
        if (e.readByTotal > static_cast<int>(e.readBy.size()))
            return -1;
        for (const auto &receipt : e.readBy) {
            if (receipt.userId != m_selfUserId)
                return -1;
        }
    }
    return own;
}

void TimelineModel::refreshSentReceipt()
{
    if (m_refreshingSentReceipt)
        return;
    m_refreshingSentReceipt = true;
    const int row = sentReceiptRow();
    const QString now = row >= 0 ? m_events.at(row).eventId : QString();
    if (now != m_sentReceiptEventId) {
        const QString before = m_sentReceiptEventId;
        m_sentReceiptEventId = now;
        for (const QString &id : {before, now}) {
            if (id.isEmpty())
                continue;
            for (int r = static_cast<int>(m_events.size()) - 1; r >= 0; --r) {
                if (m_events.at(r).eventId != id)
                    continue;
                Q_EMIT dataChanged(index(r), index(r), { SentReceiptRole });
                const int host = imageGridLeaderRow(r);
                if (host != r)
                    Q_EMIT dataChanged(index(host), index(host), { SentReceiptRole });
                break;
            }
        }
    }
    m_refreshingSentReceipt = false;
}

int TimelineModel::receiptHostRow(int row) const
{
    if (row < 0 || row >= m_events.size())
        return -1;
    for (int r = row; r >= 0; --r) {
        if (rowHostsReceipts(r))
            return r;
    }
    return -1;
}

const QHash<QString, int> &TimelineModel::latestReceiptRows() const
{
    if (m_latestReceiptRowDirty) {
        m_latestReceiptRow.clear();
        for (int r = 0; r < m_events.size(); ++r) {
            for (const auto &receipt : m_events.at(r).readBy)
                m_latestReceiptRow.insert(receipt.userId, r);
        }
        m_latestReceiptRowDirty = false;
    }
    return m_latestReceiptRow;
}

QList<ReadReceipt> TimelineModel::hostedReceipts(int row,
                                                 int *reportedTotal) const
{
    QHash<QString, ReadReceipt> byUser;
    int spanEnd = row;
    int undelivered = 0;
    for (int r = row; r < m_events.size(); ++r) {
        if (r != row && rowHostsReceipts(r))
            break;
        spanEnd = r;
        const auto &e = m_events.at(r);
        undelivered += qMax(0, e.readByTotal - static_cast<int>(e.readBy.size()));
        for (const auto &receipt : e.readBy) {
            const auto it = byUser.constFind(receipt.userId);
            if (it == byUser.constEnd() || it->tsMs < receipt.tsMs)
                byUser.insert(receipt.userId, receipt);
        }
    }
    const QHash<QString, int> &latest = latestReceiptRows();
    for (auto it = byUser.begin(); it != byUser.end();) {
        if (latest.value(it.key(), -1) > spanEnd)
            it = byUser.erase(it);
        else
            ++it;
    }
    if (reportedTotal)
        *reportedTotal = static_cast<int>(byUser.size()) + undelivered;
    QList<ReadReceipt> out = byUser.values();
    std::stable_sort(out.begin(), out.end(),
                     [](const ReadReceipt &a, const ReadReceipt &b) {
                         return a.tsMs > b.tsMs;
                     });
    return out;
}

QVariantMap TimelineModel::cumulativeReadersForEvent(const QString &eventId) const
{
    constexpr int kMaxCumulativeReaders = 100;
    QVariantMap result;
    result.insert(QStringLiteral("readers"), QVariantList{});
    result.insert(QStringLiteral("total"), 0);
    const int row = rowForEventId(eventId);
    if (row < 0 || row >= m_events.size())
        return result;

    QList<ReadReceipt> readers;
    const QHash<QString, int> &latest = latestReceiptRows();
    for (auto it = latest.constBegin(); it != latest.constEnd(); ++it) {
        if (it.value() < row || it.value() >= m_events.size()
            || it.key() == m_selfUserId)
            continue;
        ReadReceipt entry;
        entry.userId = it.key();
        for (const auto &r : m_events.at(it.value()).readBy) {
            if (r.userId == it.key()) {
                entry.tsMs = r.tsMs;
                break;
            }
        }
        readers.append(entry);
    }
    int undelivered = 0;
    for (int r = row; r < m_events.size(); ++r) {
        const auto &e = m_events.at(r);
        undelivered += qMax(0, e.readByTotal - static_cast<int>(e.readBy.size()));
    }
    std::stable_sort(readers.begin(), readers.end(),
                     [](const ReadReceipt &a, const ReadReceipt &b) {
                         if (a.tsMs != b.tsMs)
                             return a.tsMs > b.tsMs;
                         return a.userId < b.userId;
                     });
    const int total = static_cast<int>(readers.size()) + undelivered;
    if (readers.size() > kMaxCumulativeReaders)
        readers.erase(readers.begin() + kMaxCumulativeReaders, readers.end());

    const QString lookupRoom = memberLookupRoomId(m_events.at(row).roomId);
    QVariantList out;
    out.reserve(readers.size());
    for (const auto &r : std::as_const(readers)) {
        QVariantMap m;
        m.insert(QStringLiteral("userId"),      r.userId);
        m.insert(QStringLiteral("displayName"), readerDisplayName(lookupRoom, r.userId));
        m.insert(QStringLiteral("avatarMxc"),   readerAvatarMxc(lookupRoom, r.userId));
        m.insert(QStringLiteral("tsMs"),        r.tsMs);
        out.append(m);
    }
    result.insert(QStringLiteral("readers"), out);
    result.insert(QStringLiteral("total"), total);
    return result;
}

QHash<QString, QString> TimelineModel::receiptPositionsByEvent() const
{
    QHash<QString, QString> out;
    const QHash<QString, int> &latest = latestReceiptRows();
    for (auto it = latest.constBegin(); it != latest.constEnd(); ++it) {
        if (it.value() >= 0 && it.value() < m_events.size())
            out.insert(it.key(), m_events.at(it.value()).eventId);
    }
    return out;
}

void TimelineModel::announceReceiptHost(int row, const QHash<QString, QString> &before,
                                        bool hostingChanged, bool announceRow)
{
    // A moved receipt leaves one host and reaches another; both must be told or
    // the old host keeps drawing the reader. The caller captures `before` by
    // event id ahead of its mutation, since the cached index is invalidated and
    // rows may have shifted.
    //
    // Announce only what changed: `row` itself only when asked, and the
    // neighbour above only when a self-hosting row appeared, vanished or
    // flipped.
    invalidateReceiptIndex();
    const QHash<QString, int> &after = latestReceiptRows();
    QSet<int> hosts;
    for (auto it = before.constBegin(); it != before.constEnd(); ++it) {
        const int oldRow = rowForEventId(it.value());
        const int newRow = after.value(it.key(), -1);
        if (oldRow >= 0 && oldRow == newRow)
            continue;
        if (oldRow >= 0)
            hosts.insert(receiptHostRow(oldRow));
        if (newRow >= 0)
            hosts.insert(receiptHostRow(newRow));
    }
    for (auto it = after.constBegin(); it != after.constEnd(); ++it) {
        if (!before.contains(it.key()))
            hosts.insert(receiptHostRow(it.value()));
    }
    if (hostingChanged && row > 0)
        hosts.insert(receiptHostRow(row - 1));
    if (announceRow)
        hosts.insert(row);
    else
        hosts.remove(row);
    for (int h : std::as_const(hosts)) {
        if (h < 0 || h >= m_events.size())
            continue;
        const auto idx = index(h);
        Q_EMIT dataChanged(idx, idx, { ReadReceiptsRole, ReadReceiptsTotalRole });
    }
}

QString TimelineModel::profileChangeDescription(const TimelineEvent &e,
                                                const QString &actorDisplayName)
{
    const QString actor = actorDisplayName.isEmpty()
        ? matrix::user_lookup::localpartOrUserId(e.sender)
        : actorDisplayName;
    const QString oldName = e.profileNameOld.trimmed();
    const QString newName = e.profileNameNew.trimmed();
    const bool avatar = e.profileAvatarChanged;

    if (e.profileNameChange == QLatin1String("changed")
        && !oldName.isEmpty() && !newName.isEmpty()) {
        return avatar
            ? tr("%1 changed their display name from \u201C%2\u201D to "
                 "\u201C%3\u201D and changed their avatar.")
                  .arg(actor, oldName, newName)
            : tr("%1 changed their display name from \u201C%2\u201D to "
                 "\u201C%3\u201D.")
                  .arg(actor, oldName, newName);
    }
    if (e.profileNameChange == QLatin1String("set") && !newName.isEmpty()) {
        return avatar
            ? tr("%1 set their display name to \u201C%2\u201D and changed "
                 "their avatar.").arg(actor, newName)
            : tr("%1 set their display name to \u201C%2\u201D.")
                  .arg(actor, newName);
    }
    if (e.profileNameChange == QLatin1String("cleared")) {
        return avatar
            ? tr("%1 cleared their display name and changed their avatar.")
                  .arg(actor)
            : tr("%1 cleared their display name.").arg(actor);
    }
    if (e.profileNameChange.isEmpty() && avatar)
        return tr("%1 changed their avatar.").arg(actor);
    return tr("%1 updated their profile.").arg(actor);
}

QString TimelineModel::callEventDescription(const TimelineEvent &e,
                                           const QString &actorDisplayName)
{
    const QString actor = actorDisplayName.isEmpty()
        ? matrix::user_lookup::localpartOrUserId(e.sender)
        : actorDisplayName;
    return callRowIsVideo(e) ? tr("%1 started a video call.").arg(actor)
                             : tr("%1 started a call.").arg(actor);
}

QString TimelineModel::visibleBodyFor(const TimelineEvent &e) const
{
    if (e.redacted)
        return QStringLiteral("[message deleted]");
    // The Rust bridge sends an empty body for typed profile changes, so every
    // reader of `body` must come through here. Backends that phrase the row
    // themselves (mock, HTTP, older cache) keep their own sentence.
    if (e.type == TimelineEvent::StateChange
        && e.stateKind == QLatin1String("member_profile")
        && (!e.profileNameChange.isEmpty() || e.profileAvatarChanged
            || e.body.isEmpty()))
        return profileChangeDescription(e, senderDisplayName(e));
    if (isCallEventRow(e) && e.body.isEmpty())
        return callEventDescription(e, senderDisplayName(e));
    if (e.type == TimelineEvent::StateChange)
        return matrix::preview::stateRowText(e, senderDisplayName(e));
    return e.body;
}

bool TimelineModel::dividerIntroducesVisibleContentIgnoringChronology(
    int dividerRow) const
{
    // The SDK keeps its read marker when the row after it is removed (a UTD
    // that decrypts to a thread reply), so it can end up introducing nothing.
    const bool readMarker =
        m_events.at(dividerRow).type == TimelineEvent::ReadMarker;
    if (!readMarker && dividerJoinsStateRun(dividerRow))
        return false;
    bool stateRunChecked = false;
    for (int row = dividerRow + 1; row < m_events.size(); ++row) {
        const auto &e = m_events.at(row);
        if (e.type == TimelineEvent::DateDivider && !readMarker)
            return false;
        if (e.isVirtual() || isOmittedRedaction(e) || isIgnoredCallRow(e))
            continue;
        if (isCallEventRow(e))
            return true;
        if (e.type != TimelineEvent::StateChange)
            return true;
        if (!stateRunChecked) {
            stateRunChecked = true;
            if (!stateGroupEntriesFrom(row).isEmpty())
                return true;
        }
    }
    return false;
}

// The SDK's divider carries its day, but the content it introduces is the
// truth when a test or a stale page hands over a mismatched timestamp.
QDate TimelineModel::dividerDay(int dividerRow) const
{
    QDate day = m_events.at(dividerRow).timestamp.toLocalTime().date();
    bool stateRunChecked = false;
    for (int row = dividerRow + 1; row < m_events.size(); ++row) {
        const auto &e = m_events.at(row);
        if (e.type == TimelineEvent::DateDivider)
            break;
        if (e.isVirtual() || isOmittedRedaction(e) || isIgnoredCallRow(e))
            continue;
        if (isCallEventRow(e) || e.type != TimelineEvent::StateChange) {
            const QDate contentDay = e.timestamp.toLocalTime().date();
            if (contentDay.isValid()
                && (!day.isValid() || contentDay > day))
                day = contentDay;
            break;
        }
        if (!stateRunChecked) {
            stateRunChecked = true;
            if (!stateGroupEntriesFrom(row).isEmpty()) {
                const QDate contentDay = e.timestamp.toLocalTime().date();
                if (contentDay.isValid()
                    && (!day.isValid() || contentDay > day))
                    day = contentDay;
                break;
            }
        }
    }
    return day;
}

void TimelineModel::ensureDividerChronology() const
{
    if (!m_dividerChronologyDirty)
        return;
    m_dividerChronologyDirty = false;
    m_latestShownDividerDates.clear();
    m_latestShownDividerDates.reserve(m_events.size());
    QDate latest;
    for (int row = 0; row < m_events.size(); ++row) {
        m_latestShownDividerDates.append(latest);
        const auto &e = m_events.at(row);
        if (e.type != TimelineEvent::DateDivider
            || !dividerIntroducesVisibleContentIgnoringChronology(row))
            continue;
        const QDate day = dividerDay(row);
        if (day.isValid() && (!latest.isValid() || day > latest))
            latest = day;
    }
}

QDate TimelineModel::latestShownDividerDateBefore(int row) const
{
    ensureDividerChronology();
    if (row < 0 || row >= m_latestShownDividerDates.size())
        return {};
    return m_latestShownDividerDates.at(row);
}

bool TimelineModel::dividerIntroducesVisibleContent(int dividerRow) const
{
    if (dividerRow < 0 || dividerRow >= m_events.size()
        || !dividerIntroducesVisibleContentIgnoringChronology(dividerRow))
        return false;
    const auto &e = m_events.at(dividerRow);
    if (e.type != TimelineEvent::DateDivider || m_roomId != m_realRoomId)
        return true;
    const QDate latest = latestShownDividerDateBefore(dividerRow);
    const QDate day = dividerDay(dividerRow);
    return day.isValid() && (!latest.isValid() || day > latest);
}

bool TimelineModel::activityKindVisible(const QString &stateKind) const
{
    if (stateKind.isEmpty())
        return true;
    if (stateKind == QLatin1String("m.room.power_levels")
        || stateKind == QLatin1String("m.room.encryption")
        || stateKind == QLatin1String("m.room.join_rules")
        || stateKind == QLatin1String("m.room.history_visibility")
        || stateKind == QLatin1String("m.room.server_acl")
        || stateKind == QLatin1String("hidden_event"))
        return true;
    if (!m_showRoomActivity)
        return false;
    if (stateKind == QLatin1String("membership"))
        return m_showMembershipEvents;
    if (stateKind == QLatin1String("member_profile"))
        return m_showProfileChangeEvents;
    return true;
}

void TimelineModel::setShowRoomActivity(bool show)
{
    if (m_showRoomActivity == show)
        return;
    m_showRoomActivity = show;
    Q_EMIT showRoomActivityChanged();
    refreshActivityPresentation();
}

void TimelineModel::setShowMembershipEvents(bool show)
{
    if (m_showMembershipEvents == show)
        return;
    m_showMembershipEvents = show;
    Q_EMIT showMembershipEventsChanged();
    refreshActivityPresentation();
}

void TimelineModel::setShowProfileChangeEvents(bool show)
{
    if (m_showProfileChangeEvents == show)
        return;
    m_showProfileChangeEvents = show;
    Q_EMIT showProfileChangeEventsChanged();
    refreshActivityPresentation();
}

void TimelineModel::setShowRedactions(bool show)
{
    if (m_showRedactions == show)
        return;
    m_showRedactions = show;
    m_dividerChronologyDirty = true;
    refreshImageGrid();
    if (rowCount() > 0)
        Q_EMIT dataChanged(index(0), index(rowCount() - 1));
    Q_EMIT firstUnreadShownChanged();
}

void TimelineModel::refreshActivityPresentation()
{
    const int exposed = rowCount();
    if (exposed > 0)
        emitPresentationGroupingChanged(0, exposed - 1);
    Q_EMIT firstUnreadShownChanged();
}

void TimelineModel::emitPresentationGroupingChanged(int first, int last)
{
    m_dividerChronologyDirty = true;
    refreshImageGrid();
    const int exposed = rowCount();
    if (exposed == 0)
        return;
    first = qBound(0, first, exposed - 1);
    last = qBound(first, last, exposed - 1);

    const auto groupingRunRow = [this](int row) {
        const auto &event = m_events.at(row);
        return event.type == TimelineEvent::StateChange || event.isVirtual()
            || event.redacted;
    };
    while (first > 0 && groupingRunRow(first))
        --first;
    while (last + 1 < exposed && groupingRunRow(last))
        ++last;

    Q_EMIT dataChanged(index(first), index(last),
                       { StateGroupIdRole, StateGroupLeaderRole,
                         StateGroupEntriesRole,
                         DeletedGroupLeaderRole, DeletedGroupCountRole,
                         SameSenderAsPreviousRole,
                         BeginsSenderGroupRole, ContinuesSenderGroupRole,
                         EndsSenderGroupRole, ShowSenderIdentityRole,
                         DividerIntroducesVisibleContentRole,
                         TimestampRole,
                         TimestampIncludesDateRole });
    if (last + 1 < exposed && m_roomId == m_realRoomId)
        Q_EMIT dataChanged(index(last + 1), index(exposed - 1),
                           { DividerIntroducesVisibleContentRole,
                             TimestampIncludesDateRole });
}

void TimelineModel::rebuildThreadReplyIndex()
{
    m_threadReplyCounts.clear();
    for (const auto &e : m_events) {
        if (!e.threadRootId.isEmpty())
            ++m_threadReplyCounts[e.threadRootId];
    }
}

void TimelineModel::rebuildReplyIndex()
{
    m_repliesByTarget.clear();
    for (const auto &e : m_events) {
        if (!replyIndexEligible(e, m_roomId))
            continue;
        m_repliesByTarget[e.replyToEventId].append(e.eventId);
    }
}

void TimelineModel::updateReplyIndexForRowChange(const TimelineEvent &before,
                                                 const TimelineEvent &after)
{
    const bool beforeEligible = replyIndexEligible(before, m_roomId);
    const bool afterEligible = replyIndexEligible(after, m_roomId);
    const bool idMoved = before.eventId != after.eventId
        && (m_repliesByTarget.contains(before.eventId)
            || m_repliesByTarget.contains(after.eventId));
    if (beforeEligible == afterEligible
        && !(beforeEligible
             && (before.replyToEventId != after.replyToEventId
                 || before.eventId != after.eventId))
        && !idMoved)
        return;

    rebuildReplyIndex();
    if (before.eventId != after.eventId && !before.eventId.isEmpty()
        && !after.eventId.isEmpty()
        && m_repliesByTarget.contains(before.eventId)) {
        QStringList moved = m_repliesByTarget.take(before.eventId);
        QStringList &destination = m_repliesByTarget[after.eventId];
        for (const QString &id : std::as_const(moved)) {
            if (!destination.contains(id))
                destination.append(id);
        }
        std::stable_sort(destination.begin(), destination.end(),
                         [this](const QString &a, const QString &b) {
                             return rowForEventId(a) < rowForEventId(b);
                         });
    }
    refreshReplyCountFor(before.replyToEventId);
    refreshReplyCountFor(after.replyToEventId);
    refreshReplyCountFor(before.eventId);
    refreshReplyCountFor(after.eventId);
}

void TimelineModel::refreshReplyCountFor(const QString &targetEventId)
{
    if (targetEventId.isEmpty())
        return;
    const int row = rowForEventId(targetEventId);
    if (row < 0)
        return;
    const auto idx = index(row);
    Q_EMIT dataChanged(idx, idx, { RepliesCountRole });
}

void TimelineModel::notifyReplyCountsChanged()
{
    for (int row = 0; row < m_events.size(); ++row) {
        if (m_repliesByTarget.contains(m_events.at(row).eventId))
            Q_EMIT dataChanged(index(row), index(row), { RepliesCountRole });
    }
}

QVariant TimelineModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0)
        return {};
    const int raw = index.row();
    if (raw >= m_events.size())
        return {};
    const auto &e = m_events.at(raw);
    switch (role) {
    case EventIdRole:            return e.eventId;
    case SenderRole:             return e.sender;
    case SenderDisplayNameRole: return senderDisplayName(e);
    case BodyRole:               return visibleBodyFor(e);
    case FormattedBodyRole: {
        // Untrusted sender HTML: never expose it to QML raw. Sanitize to the
        // safe RichText subset and rewrite mentions to resolved display names.
        if (e.redacted || e.formattedBody.isEmpty())
            return QString();
        const auto memo = m_sanitizedHtmlCache.constFind(e.eventId);
        if (memo != m_sanitizedHtmlCache.constEnd()) {
            // Resolved on every read, never stored resolved: the edit path
            // reads the memo back, and a local image:// source baked in would
            // be sent to the room. The copy links are display-only too.
            return MessageHtml::resolveInlineImages(
                MessageHtml::markInlineCodeCopies(memo.value()),
                m_inlineImageResolver,
                [this](const QString &source) { return inlineImageAspect(source); });
        }
        QList<QPair<QString, QString>> deps;
        QString sanitized = MessageHtml::sanitize(
            e.formattedBody,
            [this, &deps](const QString &userId) {
                const QString name = mentionNameFor(userId,true);
                deps.append({userId, name});
                return name;
            },
            m_selfUserId,
            MessageHtml::MentionStyle{m_mentionAccentColor,
                                      m_mentionLinkColor,
                                      m_codeBackgroundColor, m_underlineMentions,
                                  m_quoteBarColor, m_quoteInkColor,
                                  m_spoilerCoverColor},
            m_spoilersRevealed.contains(e.eventId));
        if (!e.eventId.isEmpty()) {
            m_sanitizedHtmlCache.insert(e.eventId, sanitized);
            if (deps.isEmpty())
                m_htmlMemberDeps.remove(e.eventId);
            else
                m_htmlMemberDeps.insert(e.eventId, deps);
        }
        if (sanitized.contains(QLatin1String("data-mx-emoticon")))
            m_hasInlineEmoji = true;
        return MessageHtml::resolveInlineImages(
            MessageHtml::markInlineCodeCopies(sanitized),
            m_inlineImageResolver,
            [this](const QString &source) { return inlineImageAspect(source); });
    }
    case MessageSegmentsRole: {
        if (e.redacted || e.formattedBody.isEmpty())
            return QVariantList{};
        if (!e.formattedBody.contains(QLatin1String("<pre"),
                                      Qt::CaseInsensitive))
            return QVariantList{};
        const auto memo = m_messageSegmentsCache.constFind(e.eventId);
        if (memo != m_messageSegmentsCache.constEnd())
            return memo.value();
        QList<QPair<QString, QString>> deps;
        const QList<MessageHtml::Segment> parsed = MessageHtml::segments(
            e.formattedBody,
            [this, &deps](const QString &userId) {
                const QString name = mentionNameFor(userId, true);
                deps.append({userId, name});
                return name;
            },
            m_selfUserId,
            MessageHtml::MentionStyle{m_mentionAccentColor,
                                      m_mentionLinkColor,
                                      m_codeBackgroundColor, m_underlineMentions,
                                  m_quoteBarColor, m_quoteInkColor,
                                  m_spoilerCoverColor},
            m_spoilersRevealed.contains(e.eventId));
        QVariantList out;
        bool hasCodeBlock = false;
        for (const auto &segment : parsed) {
            if (segment.kind == MessageHtml::SegmentKind::CodeBlock) {
                hasCodeBlock = true;
                break;
            }
        }
        if (hasCodeBlock) {
            out.reserve(parsed.size());
            for (const auto &segment : parsed) {
                QVariantMap m;
                m.insert(QStringLiteral("kind"),
                         static_cast<int>(segment.kind));
                m.insert(QStringLiteral("text"),
                         segment.kind == MessageHtml::SegmentKind::RichText
                             ? MessageHtml::markInlineCodeCopies(segment.text)
                             : segment.text);
                m.insert(QStringLiteral("language"), segment.language);
                out.append(m);
            }
        }
        if (!e.eventId.isEmpty()) {
            m_messageSegmentsCache.insert(e.eventId, out);
            if (!deps.isEmpty())
                m_htmlMemberDeps.insert(e.eventId, deps);
        }
        return out;
    }
    case TimestampRole: {
        if (e.type == TimelineEvent::DateDivider && m_roomId == m_realRoomId) {
            const QDate day = dividerDay(raw);
            if (day.isValid() && day != e.timestamp.toLocalTime().date())
                return day.startOfDay();
        }
        return e.timestamp;
    }
    case TimestampIncludesDateRole: {
        if (m_roomId != m_realRoomId || e.isVirtual() || !e.timestamp.isValid())
            return false;
        const QDate latest = latestShownDividerDateBefore(raw);
        return latest.isValid()
            && e.timestamp.toLocalTime().date() < latest;
    }
    case TypeRole:               return static_cast<int>(e.type);
    case StatusRole:             return static_cast<int>(e.status);
    case IsOwnRole:              return e.sender == m_selfUserId;
    case EditedRole:             return e.edited;
    case RedactedRole:           return e.redacted;
    case ReplyToEventIdRole:     return e.replyToEventId;
    case ReplyToSenderRole: {
        if (const auto *target = loadedReplyTarget(e)) {
            const QString name =
                data(this->index(rowForEventId(target->eventId)),
                     SenderDisplayNameRole)
                    .toString();
            if (m_profiles && !m_profiles->profile(target->sender).known
                && name == matrix::user_lookup::localpartOrUserId(
                               target->sender))
                m_profiles->request(target->sender);
            return name;
        }
        const QString userId = replySenderUserId(e);
        if (!userId.isEmpty()) {
            if (m_client) {
                const QString display = shownName(
                    m_client->displayNameFor(memberLookupRoomId(e.roomId),
                                             userId),
                    userId);
                if (!display.isEmpty())
                    return display;
            }
            const QString carried = shownName(e.replyToSender, userId);
            if (!carried.isEmpty())
                return carried;
            if (m_profiles) {
                const UserProfileResolver::Profile p =
                    m_profiles->profile(userId);
                const QString profiled = shownName(p.displayName, userId);
                if (p.known && !profiled.isEmpty())
                    return profiled;
                if (!p.known)
                    m_profiles->request(userId);
            }
            return matrix::user_lookup::localpartOrUserId(userId);
        }
        if (e.replyToSender.isEmpty())
            return QString();
        if (m_client) {
            const QString display = shownName(
                m_client->displayNameFor(memberLookupRoomId(e.roomId),
                                         e.replyToSender),
                e.replyToSender);
            if (!display.isEmpty())
                return display;
        }
        return matrix::user_lookup::localpartOrUserId(e.replyToSender);
    }
    case ReplyToSenderIdRole:
        return replySenderUserId(e);
    case ReplyToPreviewRole: {
        const auto *target = eventForId(e.replyToEventId);
        if (target && target->redacted)
            return QString{};
        if (target && !target->redacted && target->type == TimelineEvent::Audio
            && target->mediaIsVoice)
            return replyPreviewForEvent(e.replyToEventId);
        if (target && !target->redacted && target->type == TimelineEvent::Poll)
            return replyPreviewForEvent(e.replyToEventId);
        if (target && target->formattedBody.contains(QLatin1String("data-mx-spoiler"),
                                                     Qt::CaseInsensitive))
            return replyPreviewForEvent(e.replyToEventId);
        if (e.replyToPreview.isEmpty() && loadedReplyTarget(e))
            return replyPreviewForEvent(e.replyToEventId);
        return e.replyToPreview;
    }
    case ReplyToMediaKeyRole:
        if (const auto *target = eventForId(e.replyToEventId);
            target && (target->redacted || target->mediaSpoiler))
            return QString{};
        return e.replyToMediaKey;
    case ReplyToRedactedRole: {
        const auto *target = eventForId(e.replyToEventId);
        return target && target->redacted;
    }
    case ReplyToMeRole: {
        if (m_selfUserId.isEmpty())
            return false;
        if (replySenderUserId(e) == m_selfUserId)
            return true;
        if (!e.replyToSenderId.isEmpty())
            return false;
        const auto *target = eventForId(e.replyToEventId);
        return target && target->sender == m_selfUserId;
    }
    case MediaMxcUrlRole:        return e.mediaMxcUrl;
    case MediaHttpUrlRole:       return mediaHttp(e.mediaMxcUrl);
    case MediaThumbnailHttpUrlRole: {
        const QString mxc = e.mediaThumbnailMxcUrl.isEmpty()
            ? e.mediaMxcUrl : e.mediaThumbnailMxcUrl;
        return mediaThumbHttp(mxc, 800, 600);
    }
    case MediaMimetypeRole:      return e.mediaMimetype;
    case MediaFilenameRole:      return e.mediaFilename;
    case MediaSizeRole:          return static_cast<qint64>(e.mediaSize);
    case MediaWidthRole:         return e.mediaWidth;
    case MediaHeightRole:        return e.mediaHeight;
    case IsImageRole:            return e.type == TimelineEvent::Image;
    case IsFileRole:             return e.type == TimelineEvent::File;
    case IsVideoRole:            return e.type == TimelineEvent::Video;
    case IsAudioRole:            return e.type == TimelineEvent::Audio;
    case IsStickerRole:          return e.type == TimelineEvent::Sticker;
    case MediaDurationMsRole:    return static_cast<qint64>(e.mediaDurationMs);
    case MediaIsVoiceRole:       return e.mediaIsVoice;
    case MediaWaveformRole: {
        QVariantList out;
        out.reserve(e.mediaWaveform.size());
        // The raw 0..100 buckets, as the role is documented. The one
        // consumer (AudioPlayerCard) scales by 100 itself; scaling here too
        // drew every bar at the floor (break-it B028).
        for (int amp : e.mediaWaveform)
            out.append(amp);
        return out;
    }
    case ReactionsRole:          return reactionsVariant(e);
    case ReadReceiptsRole: {
        if (!rowHostsReceipts(index.row()))
            return QVariantList{};
        TimelineEvent merged = e;
        merged.readBy = hostedReceipts(index.row(), nullptr);
        return readReceiptsVariant(merged);
    }
    case ReadReceiptsTotalRole: {
        if (!rowHostsReceipts(index.row()))
            return 0;
        int reported = 0;
        const QList<ReadReceipt> all = hostedReceipts(index.row(), &reported);
        int excluded = 0;
        for (const auto &r : all) {
            if (r.userId == m_selfUserId)
                ++excluded;
        }
        return qMax(0, qMax(reported, static_cast<int>(all.size())) - excluded);
    }
    case IsPollRole:             return e.type == TimelineEvent::Poll;
    case PollQuestionRole:       return e.pollQuestion;
    case PollKindRole:           return e.pollKind;
    case PollMaxSelectionsRole:  return e.pollMaxSelections;
    case PollAnswersRole:        return pollAnswersVariant(e);
    case PollTotalVotersRole:    return e.pollTotalVoters;
    case PollEndedRole:          return e.pollEnded;
    case IsLocationRole:         return e.type == TimelineEvent::Location;
    case LocationHasPointRole:   return e.locationHasPoint;
    case LocationLatRole:        return e.locationLat;
    case LocationLonRole:        return e.locationLon;
    case LocationUncertaintyRole: return e.locationUncertaintyM;
    case LocationDescriptionRole: return e.locationDescription;
    case LocationAssetRole:      return e.locationAsset;
    case LocationLiveRole:       return e.locationLive;
    case LocationLiveActiveRole: return e.locationLiveActive;
    case LocationTsRole:         return e.locationTs;
    case LocationLiveUntilRole:  return e.locationLiveUntil;
    case CardKindRole:           return e.cardKind;
    case TooLateToCancelRole:
        return !e.redacted && !e.eventId.isEmpty()
            && m_tooLateToCancel.contains(e.eventId);
    case CanEndPollRole:
        return e.type == TimelineEvent::Poll && !e.pollEnded
            && e.sender == m_selfUserId;
    case ThreadRootIdRole:       return e.threadRootId;
    case ThreadReplyAwaitingKeysRole:
        return isThreadReplyAwaitingKeys(e);
    case IsThreadRootRole: {
        // The SDK's bundled thread summary is authoritative when present;
        // otherwise use the loaded-reply index (mock/HTTP, or an SDK row
        // without a summary yet). O(1).
        if (e.isThreadRoot)
            return true;
        return m_threadReplyCounts.contains(e.eventId);
    }
    case ThreadReplyCountRole: {
        if (e.threadReplyCount >= 0)
            return e.threadReplyCount;
        return m_threadReplyCounts.value(e.eventId, 0);
    }
    case ThreadLatestPreviewRole:   return e.threadLatestPreview;
    case ThreadLatestKindRole:      return e.threadLatestKind;
    case ThreadLatestSenderRole:    return e.threadLatestSender;
    case ThreadLatestSenderDisplayNameRole: {
        const QString userId = e.threadLatestSender;
        if (userId.isEmpty())
            return QString();
        if (m_client) {
            const QString display = shownName(
                m_client->displayNameFor(memberLookupRoomId(e.roomId), userId),
                userId);
            if (!display.isEmpty())
                return display;
        }
        const QString carried = shownName(e.threadLatestSenderDisplayName,
                                          userId);
        if (!carried.isEmpty())
            return carried;
        if (m_profiles) {
            const UserProfileResolver::Profile p = m_profiles->profile(userId);
            const QString profiled = shownName(p.displayName, userId);
            if (p.known && !profiled.isEmpty())
                return profiled;
            if (!p.known)
                m_profiles->request(userId);
        }
        return matrix::user_lookup::localpartOrUserId(userId);
    }
    case ThreadLatestSenderAvatarMxcRole:
        return e.threadLatestSenderAvatarUrl;
    case ThreadLatestTimestampRole: return e.threadLatestTimestamp;
    case ThreadUnreadRole:          return e.threadUnread;
    case MentionsMeRole:            return e.mentionsMe;
    case MentionsRoomRole:          return e.mentionsRoom;
    case RoomMentionHighlightedRole: return e.roomMentionHighlighted;
    case PushHighlightedRole:        return e.pushHighlight;
    case PushVerdictKnownRole:       return e.pushVerdict != TimelineEvent::PushVerdict::Unknown;
    case IsEncryptedRole:        return e.isEncrypted;
    case IsDecryptedRole:        return e.isDecrypted;
    case UndecryptableRole:      return e.undecryptable;
    case ErrorKindRole:          return e.errorKind;
    case ItemIdRole:             return e.itemId;
    case IsLocalEchoRole:        return e.isLocalEcho;
    case SendErrorRole:          return sendErrorCategory(e.sendErrorCategory);
    case SendErrorUsersRole:     return e.sendErrorUsers;
    case UploadProgressRole:
        return e.uploadTotalBytes > 0
            ? qBound(0.0, static_cast<double>(e.uploadedBytes)
                              / static_cast<double>(e.uploadTotalBytes), 1.0)
            : -1.0;
    case IsVirtualRole:          return e.isVirtual();
    case DividerIntroducesVisibleContentRole:
        return (e.type != TimelineEvent::DateDivider
                && e.type != TimelineEvent::ReadMarker)
            || dividerIntroducesVisibleContent(raw);
    case MediaKeyRole:           return e.mediaKey;
    case MediaSourceAvailableRole: return e.mediaSourceAvailable;
    case MediaThumbAvailableRole:  return e.mediaThumbAvailable;
    case MediaSpoilerRole:         return e.mediaSpoiler;
    case MediaSpoilerReasonRole:   return e.mediaSpoilerReason;
    case SenderNameAmbiguousRole:  return e.senderNameAmbiguous;
    case SameSenderAsPreviousRole:
    case ContinuesSenderGroupRole: return continuesSenderGroup(raw);
    case BeginsSenderGroupRole:
    case ShowSenderIdentityRole:
        return isVisualMessage(e) && !continuesSenderGroup(raw);
    case EndsSenderGroupRole: {
        if (!isVisualMessage(e))
            return false;
        const int next = nextMessageRowForGrouping(raw);
        return next < 0 || !continuesSenderGroup(next);
    }
    case SenderAvatarMxcRole: {
        if (!e.senderAvatarUrl.isEmpty())
            return e.senderAvatarUrl;
        return m_client ? m_client->avatarMxcFor(memberLookupRoomId(e.roomId),
                                                 e.sender)
                        : QString{};
    }
    case SenderInitialsRole: return senderInitials(e);
    case StableEventIdRole: return e.itemId.isEmpty() ? e.eventId : e.itemId;
    case IsStateActivityRole:
        return e.type == TimelineEvent::StateChange && !isCallEventRow(e);
    case IsRoutineActivityRole:
        return e.type == TimelineEvent::StateChange && !e.stateKind.isEmpty()
            && !isCallEventRow(e);
    case IsCallEventRole: return isCallEventRow(e);
    case CallEventTextRole:
        return isCallEventRow(e) ? visibleBodyFor(e) : QString{};
    case CallIsVideoRole: return isCallEventRow(e) && callRowIsVideo(e);
    case CallDeclinedCountRole:
        return isCallEventRow(e) ? e.callDeclinedCount : 0;
    case IgnoredCallRole: return isIgnoredCallRow(e);
    case GalleryItemsRole: {
        QVariantList out;
        if (e.redacted)
            return out;
        out.reserve(e.galleryItems.size());
        for (const GalleryItem &g : e.galleryItems)
            out.append(galleryItemVariant(g));
        return out;
    }
    case ReplyToKindRole: {
        if (e.redacted)
            return QString{};
        if (const auto *target = eventForId(e.replyToEventId);
            target && target->redacted)
            return QString{};
        if (const auto *target = loadedReplyTarget(e)) {
            switch (target->type) {
            case TimelineEvent::Image:   return QStringLiteral("image");
            case TimelineEvent::Video:   return QStringLiteral("video");
            case TimelineEvent::Audio:   return QStringLiteral("audio");
            case TimelineEvent::File:    return QStringLiteral("file");
            case TimelineEvent::Sticker: return QStringLiteral("sticker");
            default: break;
            }
        }
        return e.replyToKind;
    }
    case ReplyToCountRole: {
        const auto *target = eventForId(e.replyToEventId);
        return e.redacted || (target && target->redacted) ? 0 : e.replyToCount;
    }
    case RepliesCountRole:
        return e.redacted ? 0 : m_repliesByTarget.value(e.eventId).size();
    case SentReceiptRole: {
        if (m_sentReceiptEventId.isEmpty() || isImageGridFollower(raw))
            return false;
        const auto &grid = imageGridSlots();
        const int members = grid.at(raw).index == 0 ? grid.at(raw).size : 1;
        for (int r = raw, seen = 0; r < m_events.size() && seen < members; ++r) {
            if (r != raw && grid.at(r).leaderRow != raw)
                continue;
            ++seen;
            const auto &member = m_events.at(r);
            if (member.eventId == m_sentReceiptEventId
                && member.sender == m_selfUserId)
                return true;
        }
        return false;
    }
    case ImageGridIndexRole: {
        const auto &grid = imageGridSlots();
        return raw < grid.size() ? grid.at(raw).index : -1;
    }
    case ImageGridItemsRole: return imageGridItemsFrom(raw);
    case StateKindRole: return e.stateKind;
    case StateGroupIdRole: {
        const int leader = stateGroupLeaderRow(raw);
        if (leader < 0) return QString{};
        const auto &first = m_events.at(leader);
        return first.itemId.isEmpty() ? first.eventId : first.itemId;
    }
    case StateGroupLeaderRole: {
        const int leader = stateGroupLeaderRow(raw);
        return leader == raw;
    }
    case StateGroupEntriesRole: {
        const int leader = stateGroupLeaderRow(raw);
        if (leader != raw) return QVariantList{};
        return stateGroupEntriesFrom(leader);
    }
    case DeletedGroupLeaderRole: {
        if (isOmittedRedaction(e))
            return false;
        const int leader = deletedGroupLeaderRow(raw);
        return leader < 0 || leader == raw;
    }
    case DeletedGroupCountRole: {
        const int leader = deletedGroupLeaderRow(raw);
        if (leader != raw) return 0;
        return deletedGroupLengthFrom(leader);
    }
    default:                     return {};
    }
}

QHash<int, QByteArray> TimelineModel::roleNames() const
{
    return {
        { EventIdRole,             "eventId" },
        { SenderRole,              "sender" },
        { SenderDisplayNameRole,   "senderDisplayName" },
        { BodyRole,                "body" },
        { FormattedBodyRole,       "formattedBody" },
        { TimestampRole,           "timestamp" },
        { TypeRole,                "eventType" },
        { StatusRole,              "status" },
        { IsOwnRole,               "isOwn" },
        { EditedRole,              "edited" },
        { RedactedRole,            "redacted" },
        { ReplyToEventIdRole,      "replyToEventId" },
        { ReplyToSenderRole,       "replyToSender" },
        { ReplyToSenderIdRole,     "replyToSenderId" },
        { ReplyToPreviewRole,      "replyToPreview" },
        { ReplyToMediaKeyRole,      "replyToMediaKey" },
        { ReplyToRedactedRole,      "replyToRedacted" },
        { ReplyToMeRole,            "replyToMe" },
        { MediaMxcUrlRole,         "mediaMxc" },
        { MediaHttpUrlRole,        "mediaUrl" },
        { MediaThumbnailHttpUrlRole,"mediaThumbUrl" },
        { MediaMimetypeRole,       "mediaMimetype" },
        { MediaFilenameRole,       "mediaFilename" },
        { MediaSizeRole,           "mediaSize" },
        { MediaWidthRole,          "mediaWidth" },
        { MediaHeightRole,         "mediaHeight" },
        { IsImageRole,             "isImage" },
        { IsFileRole,              "isFile" },
        { ReactionsRole,           "reactions" },
        { ThreadRootIdRole,        "threadRootId" },
        { IsThreadRootRole,        "isThreadRoot" },
        { ThreadReplyCountRole,    "threadReplyCount" },
        { ThreadReplyAwaitingKeysRole, "threadReplyAwaitingKeys" },
        { ThreadLatestPreviewRole,   "threadLatestPreview" },
        { ThreadLatestKindRole,      "threadLatestKind" },
        { ThreadLatestSenderRole,    "threadLatestSender" },
        { ThreadLatestSenderDisplayNameRole, "threadLatestSenderDisplayName" },
        { ThreadLatestSenderAvatarMxcRole,   "threadLatestSenderAvatarMxc" },
        { ThreadLatestTimestampRole, "threadLatestTimestamp" },
        { ThreadUnreadRole,          "threadUnread" },
        { MentionsMeRole,            "mentionsMe" },
        { MentionsRoomRole,          "mentionsRoom" },
        { RoomMentionHighlightedRole, "roomMentionHighlighted" },
        { PushHighlightedRole,        "pushHighlighted" },
        { PushVerdictKnownRole,       "pushVerdictKnown" },
        { IsEncryptedRole,         "isEncrypted" },
        { IsDecryptedRole,         "isDecrypted" },
        { UndecryptableRole,       "undecryptable" },
        { ErrorKindRole,           "errorKind" },
        { ItemIdRole,              "itemId" },
        { IsLocalEchoRole,         "isLocalEcho" },
        { SendErrorRole,           "sendErrorCategory" },
        { SendErrorUsersRole,      "sendErrorUsers" },
        { UploadProgressRole,      "uploadProgress" },
        { IsVirtualRole,           "isVirtual" },
        { MediaKeyRole,            "mediaKey" },
        { MediaSourceAvailableRole, "mediaSourceAvailable" },
        { MediaThumbAvailableRole, "mediaThumbAvailable" },
        { MediaSpoilerRole,        "mediaSpoiler" },
        { MediaSpoilerReasonRole,  "mediaSpoilerReason" },
        { SenderNameAmbiguousRole, "senderNameAmbiguous" },
        { SameSenderAsPreviousRole, "sameSenderAsPrevious" },
        { IsStateActivityRole,      "isStateActivity" },
        { IsRoutineActivityRole,    "isRoutineActivity" },
        { IsCallEventRole,          "isCallEvent" },
        { CallEventTextRole,        "callEventText" },
        { CallIsVideoRole,          "callIsVideo" },
        { CallDeclinedCountRole,    "callDeclinedCount" },
        { StateKindRole,            "stateKind" },
        { StateGroupIdRole,         "stateGroupId" },
        { StateGroupLeaderRole,     "stateGroupLeader" },
        { StateGroupEntriesRole,    "stateGroupEntries" },
        { DeletedGroupLeaderRole,   "deletedGroupLeader" },
        { DeletedGroupCountRole,    "deletedGroupCount" },
        { SenderAvatarMxcRole,      "senderAvatarMxc" },
        { SenderInitialsRole,       "senderInitials" },
        { BeginsSenderGroupRole,    "beginsSenderGroup" },
        { ContinuesSenderGroupRole, "continuesSenderGroup" },
        { EndsSenderGroupRole,      "endsSenderGroup" },
        { ShowSenderIdentityRole,   "showSenderIdentity" },
        { StableEventIdRole,        "stableEventId" },
        { IsVideoRole,              "isVideo" },
        { IsAudioRole,              "isAudio" },
        { IsStickerRole,            "isSticker" },
        { MediaDurationMsRole,      "mediaDurationMs" },
        { MediaIsVoiceRole,         "mediaIsVoice" },
        { MediaWaveformRole,        "mediaWaveform" },
        { IsPollRole,               "isPoll" },
        { PollQuestionRole,         "pollQuestion" },
        { PollKindRole,             "pollKind" },
        { PollMaxSelectionsRole,    "pollMaxSelections" },
        { PollAnswersRole,          "pollAnswers" },
        { PollTotalVotersRole,      "pollTotalVoters" },
        { PollEndedRole,            "pollEnded" },
        { IsLocationRole,           "isLocation" },
        { LocationHasPointRole,     "locationHasPoint" },
        { LocationLatRole,          "locationLat" },
        { LocationLonRole,          "locationLon" },
        { LocationUncertaintyRole,  "locationUncertaintyM" },
        { LocationDescriptionRole,  "locationDescription" },
        { LocationAssetRole,        "locationAsset" },
        { LocationLiveRole,         "locationLive" },
        { LocationLiveActiveRole,   "locationLiveActive" },
        { LocationTsRole,           "locationTs" },
        { LocationLiveUntilRole,    "locationLiveUntil" },
        { CardKindRole,             "cardKind" },
        { TooLateToCancelRole,      "tooLateToCancel" },
        { CanEndPollRole,           "canEndPoll" },
        { ReadReceiptsRole,         "readReceipts" },
        { ReadReceiptsTotalRole,    "readReceiptsTotal" },
        { MessageSegmentsRole,      "messageSegments" },
        { DividerIntroducesVisibleContentRole,
                                    "dividerIntroducesVisibleContent" },
        { GalleryItemsRole,         "galleryItems" },
        { ReplyToKindRole,          "replyToKind" },
        { ReplyToCountRole,         "replyToCount" },
        { SentReceiptRole,          "sentReceipt" },
        { ImageGridIndexRole,       "imageGridIndex" },
        { ImageGridItemsRole,       "imageGridItems" },
        { RepliesCountRole,         "repliesCount" },
        { TimestampIncludesDateRole, "timestampIncludesDate" },
        { IgnoredCallRole,           "ignoredCall" },
    };
}

namespace {
bool eventIsMedia(const TimelineEvent &e)
{
    return e.type == TimelineEvent::Image
        || e.type == TimelineEvent::File
        || e.type == TimelineEvent::Video
        || e.type == TimelineEvent::Audio
        || e.type == TimelineEvent::Sticker;
}

bool imageEntryMatches(const QString &mediaKey, const QString &httpUrl,
                       const QString &key, const QUrl &url)
{
    if (!mediaKey.isEmpty())
        return key == mediaKey;
    return !httpUrl.isEmpty() && url.toString() == httpUrl;
}
}

void TimelineModel::appendMediaEntryMaps(const TimelineEvent &e, int raw,
                                         bool imagesOnly,
                                         QVariantList &out) const
{
    if (!eventIsMedia(e) || e.redacted)
        return;
    const QUrl httpUrl = mediaHttp(e.mediaMxcUrl);
    if (!e.mediaSourceAvailable && httpUrl.isEmpty())
        return;
    if (!e.galleryItems.isEmpty()) {
        for (const GalleryItem &g : e.galleryItems) {
            const bool image = g.kind == QLatin1String("image");
            const bool video = g.kind == QLatin1String("video");
            if (imagesOnly && !image)
                continue;
            QVariantMap entry;
            entry.insert(QStringLiteral("row"), raw);
            entry.insert(QStringLiteral("eventId"), e.eventId);
            entry.insert(QStringLiteral("roomId"), e.roomId);
            entry.insert(QStringLiteral("mediaKey"), g.mediaKey);
            entry.insert(QStringLiteral("filename"), g.filename);
            entry.insert(QStringLiteral("kind"), g.kind);
            entry.insert(QStringLiteral("sender"), senderDisplayName(e));
            entry.insert(QStringLiteral("timestamp"), e.timestamp);
            entry.insert(QStringLiteral("mime"), g.mimetype);
            entry.insert(QStringLiteral("httpUrl"), QUrl{});
            entry.insert(QStringLiteral("isImage"), image);
            entry.insert(QStringLiteral("isVideo"), video);
            entry.insert(QStringLiteral("isVisual"), image || video);
            entry.insert(QStringLiteral("thumbAvailable"), g.thumbAvailable);
            entry.insert(QStringLiteral("size"), g.size);
            out.append(entry);
        }
        return;
    }
    const bool image = e.type == TimelineEvent::Image
        || e.type == TimelineEvent::Sticker;
    if (imagesOnly && !image)
        return;
    QVariantMap entry;
    entry.insert(QStringLiteral("row"), raw);
    entry.insert(QStringLiteral("roomId"), e.roomId);
    entry.insert(QStringLiteral("mediaKey"), e.mediaKey);
    entry.insert(QStringLiteral("filename"), e.mediaFilename);
    entry.insert(QStringLiteral("kind"),
                 image ? QStringLiteral("image")
                     : e.type == TimelineEvent::Video ? QStringLiteral("video")
                     : e.type == TimelineEvent::Audio ? QStringLiteral("audio")
                                                      : QStringLiteral("file"));
    entry.insert(QStringLiteral("sender"), senderDisplayName(e));
    entry.insert(QStringLiteral("timestamp"), e.timestamp);
    entry.insert(QStringLiteral("mime"), e.mediaMimetype);
    entry.insert(QStringLiteral("httpUrl"), httpUrl);
    entry.insert(QStringLiteral("isImage"), image);
    entry.insert(QStringLiteral("isVideo"), e.type == TimelineEvent::Video);
    entry.insert(QStringLiteral("isVisual"),
                 image || e.type == TimelineEvent::Video);
    entry.insert(QStringLiteral("thumbAvailable"), e.mediaThumbAvailable);
    entry.insert(QStringLiteral("spoiler"), e.mediaSpoiler);
    entry.insert(QStringLiteral("eventId"), e.eventId);
    entry.insert(QStringLiteral("size"), static_cast<qint64>(e.mediaSize));
    out.append(entry);
}

QVariantList TimelineModel::imageEntries() const
{
    QVariantList out;
    for (int raw = 0; raw < m_events.size(); ++raw)
        appendMediaEntryMaps(m_events.at(raw), raw, true, out);
    return out;
}

QVariantList TimelineModel::mediaEntries() const
{
    QVariantList out;
    for (int raw = 0; raw < m_events.size(); ++raw)
        appendMediaEntryMaps(m_events.at(raw), raw, false, out);
    return out;
}

int TimelineModel::imageIndexFor(const QString &mediaKey,
                                 const QString &httpUrl) const
{
    int ordinal = 0;
    for (const TimelineEvent &e : m_events) {
        if (!eventIsMedia(e) || e.redacted)
            continue;
        const QUrl http = mediaHttp(e.mediaMxcUrl);
        if (!e.mediaSourceAvailable && http.isEmpty())
            continue;
        if (!e.galleryItems.isEmpty()) {
            for (const GalleryItem &g : e.galleryItems) {
                if (g.kind != QLatin1String("image"))
                    continue;
                if (imageEntryMatches(mediaKey, httpUrl, g.mediaKey, QUrl{}))
                    return ordinal;
                ++ordinal;
            }
            continue;
        }
        if (e.type != TimelineEvent::Image && e.type != TimelineEvent::Sticker)
            continue;
        if (imageEntryMatches(mediaKey, httpUrl, e.mediaKey, http))
            return ordinal;
        ++ordinal;
    }
    return -1;
}

QList<QPair<int, int>> TimelineModel::imageRefs(const QString &mediaKey,
                                                const QString &httpUrl,
                                                int *found) const
{
    QList<QPair<int, int>> refs;
    refs.reserve(m_events.size());
    if (found)
        *found = -1;
    for (int raw = 0; raw < m_events.size(); ++raw) {
        const TimelineEvent &e = m_events.at(raw);
        if (!eventIsMedia(e) || e.redacted)
            continue;
        const QUrl http = mediaHttp(e.mediaMxcUrl);
        if (!e.mediaSourceAvailable && http.isEmpty())
            continue;
        if (!e.galleryItems.isEmpty()) {
            int local = 0;
            for (const GalleryItem &g : e.galleryItems) {
                if (g.kind != QLatin1String("image"))
                    continue;
                if (found && *found < 0
                    && imageEntryMatches(mediaKey, httpUrl, g.mediaKey, QUrl{}))
                    *found = refs.size();
                refs.append(qMakePair(raw, local));
                ++local;
            }
            continue;
        }
        if (e.type != TimelineEvent::Image && e.type != TimelineEvent::Sticker)
            continue;
        if (found && *found < 0
            && imageEntryMatches(mediaKey, httpUrl, e.mediaKey, http))
            *found = refs.size();
        refs.append(qMakePair(raw, 0));
    }
    return refs;
}

QVariantMap TimelineModel::buildImageWindow(const QList<QPair<int, int>> &refs,
                                            int index, int radius) const
{
    radius = qMax(0, radius);
    const int total = refs.size();
    QVariantList entries;
    if (index >= 0 && total > 0) {
        const int start = qBound(0, index - radius, qMax(0, total - 1));
        const int end = qMin(total - 1, start + 2 * radius);
        int mapsRaw = -1;
        QVariantList maps;
        for (int i = start; i <= end; ++i) {
            const int raw = refs.at(i).first;
            if (raw != mapsRaw) {
                maps.clear();
                appendMediaEntryMaps(m_events.at(raw), raw, true, maps);
                mapsRaw = raw;
            }
            QVariantMap entry = maps.at(refs.at(i).second).toMap();
            entry.insert(QStringLiteral("imageIndex"), i);
            entries.append(entry);
        }
    }
    return QVariantMap{
        { QStringLiteral("entries"), entries },
        { QStringLiteral("first"), entries.isEmpty() ? 0
                                                     : entries.first().toMap()
                                                           .value(QStringLiteral("imageIndex")).toInt() },
        { QStringLiteral("last"), entries.isEmpty() ? -1
                                                    : entries.last().toMap()
                                                          .value(QStringLiteral("imageIndex")).toInt() },
        { QStringLiteral("total"), total },
        { QStringLiteral("index"), index },
    };
}

QVariantMap TimelineModel::imageWindow(int index, int radius) const
{
    return buildImageWindow(imageRefs(QString(), QString(), nullptr), index,
                            radius);
}

QVariantMap TimelineModel::imageWindowFor(const QString &mediaKey,
                                          const QString &httpUrl,
                                          int radius) const
{
    int found = -1;
    const QList<QPair<int, int>> refs = imageRefs(mediaKey, httpUrl, &found);
    return buildImageWindow(refs, found, radius);
}

QString TimelineModel::markRoomMention(const QString &safeHtml,
                                       const QString &fill,
                                       const QString &ink) const
{
    static const QRegularExpression hexColor(QStringLiteral("^#[0-9a-fA-F]{6}$"));
    if (!hexColor.match(fill).hasMatch() || !hexColor.match(ink).hasMatch())
        return MessageHtml::markRoomMention(safeHtml, m_mentionAccentColor);
    return MessageHtml::markRoomMention(safeHtml, ink, fill);
}

QString TimelineModel::markDateTimeChips(const QString &safeHtml,
                                         const QString &clockFormat,
                                         const QString &fill,
                                         const QString &ink) const
{
    static const auto cssColor = [](const QString &value) {
        const QColor color = QColor::fromString(value);
        if (!color.isValid())
            return QString();
        return color.alpha() == 255
                   ? color.name()
                   : QStringLiteral("rgba(%1,%2,%3,%4)")
                         .arg(color.red())
                         .arg(color.green())
                         .arg(color.blue())
                         .arg(color.alphaF(), 0, 'f', 3);
    };
    const QString inkCss = cssColor(ink);
    const QString fillCss = cssColor(fill);
    if (inkCss.isEmpty() || fillCss.isEmpty())
        return safeHtml;
    return MessageHtml::markDateTimeChips(safeHtml, clockFormat, inkCss,
                                          fillCss);
}

void TimelineModel::setSpoilerStyle(const QString &cover)
{
    static const QRegularExpression hexColor(
        QStringLiteral("^#[0-9a-fA-F]{6}$"));
    const QString next = hexColor.match(cover).hasMatch() ? cover.toLower() : QString();
    if (next == m_spoilerCoverColor)
        return;
    m_spoilerCoverColor = next;
    clearRenderedHtml();
    const int exposed = rowCount();
    if (exposed > 0)
        Q_EMIT dataChanged(index(0), index(exposed - 1),
                           {FormattedBodyRole, MessageSegmentsRole});
}

void TimelineModel::setQuoteStyle(const QString &bar, const QString &ink)
{
    static const QRegularExpression hexColor(
        QStringLiteral("^#[0-9a-fA-F]{6}$"));
    const QString nextBar = hexColor.match(bar).hasMatch() ? bar.toLower() : QString();
    const QString nextInk = hexColor.match(ink).hasMatch() ? ink.toLower() : QString();
    if (nextBar == m_quoteBarColor && nextInk == m_quoteInkColor)
        return;
    m_quoteBarColor = nextBar;
    m_quoteInkColor = nextInk;
    clearRenderedHtml();
    const int exposed = rowCount();
    if (exposed > 0)
        Q_EMIT dataChanged(index(0), index(exposed - 1),
                           {FormattedBodyRole, MessageSegmentsRole});
}

void TimelineModel::setMentionStyle(const QString &accentColor,
                                    const QString &softColor,
                                    const QString &codeBackground,
                                    const QString &linkColor,
                                    bool underlineLinks)
{
    // Only opaque hex colour literals may enter the sanitizer's style
    // attribute:
    //   * defence in depth against style break-out; Qt paints an unparseable
    //     value as solid black rather than dropping it;
    //   * Qt reads eight digits as #aarrggbb (not CSS #rrggbbaa), and a
    //     translucent ink composites against a backdrop the sanitizer cannot
    //     know, so the rendered colour is unpredictable. Reject and fall back.
    static const QRegularExpression hexColor(
        QStringLiteral("^#[0-9a-fA-F]{6}$"));
    Q_UNUSED(softColor);
    QString nextAccent, nextLink, nextCode;
    if (hexColor.match(accentColor).hasMatch())
        nextAccent = accentColor.toLower();
    if (hexColor.match(linkColor).hasMatch())
        nextLink = linkColor.toLower();
    if (hexColor.match(codeBackground).hasMatch())
        nextCode = codeBackground.toLower();
    if (nextAccent == m_mentionAccentColor && nextLink == m_mentionLinkColor
        && nextCode == m_codeBackgroundColor
        && underlineLinks == m_underlineMentions)
        return;
    m_underlineMentions = underlineLinks;
    m_mentionAccentColor = nextAccent;
    m_mentionLinkColor = nextLink;
    m_codeBackgroundColor = nextCode;
    clearRenderedHtml();
    const int exposed = rowCount();
    if (exposed > 0)
        Q_EMIT dataChanged(index(0), index(exposed - 1),
                           {FormattedBodyRole, MessageSegmentsRole});
}

const QHash<QString, int> &TimelineModel::rowIndex() const
{
    if (m_rowIndexDirty) {
        m_rowIndex.clear();
        m_rowIndex.reserve(m_events.size());
        for (int i = 0; i < m_events.size(); ++i) {
            const QString &id = m_events.at(i).eventId;
            if (!id.isEmpty() && !m_rowIndex.contains(id))
                m_rowIndex.insert(id, i);
        }
        m_rowIndexDirty = false;
    }
    return m_rowIndex;
}

int TimelineModel::rowForEventId(const QString &eventId) const
{
    if (eventId.isEmpty())
        return -1;
    return rowIndex().value(eventId, -1);
}

void TimelineModel::onEventAppended(const QString &roomId, const TimelineEvent &event)
{
    if (roomId != m_roomId)
        return;
    const QHash<QString, QString> receiptsBefore = receiptPositionsByEvent();
    const int publicRow = static_cast<int>(m_events.size());
    beginInsertRows({}, publicRow, publicRow);
    m_events.append(event);
    noteSenderProfile(event);
    invalidateRowIndex();
    invalidateReceiptIndex();
    if (!event.threadRootId.isEmpty())
        ++m_threadReplyCounts[event.threadRootId];
    if (replyIndexEligible(event, m_roomId))
        m_repliesByTarget[event.replyToEventId].append(event.eventId);
    endInsertRows();
    announceReceiptHost(publicRow, receiptsBefore,false,
false);
    Q_EMIT countChanged();
    emitPresentationGroupingChanged(publicRow - 1, publicRow);
    refreshReplyCountFor(event.replyToEventId);
}

void TimelineModel::onEventReplaced(const QString &roomId,
                                     const QString &oldEventId,
                                     const TimelineEvent &newEvent)
{
    if (roomId != m_roomId)
        return;
    const int row = rowForEventId(oldEventId);
    if (row < 0)
        return;
    const QHash<QString, QString> receiptsBefore = receiptPositionsByEvent();
    const TimelineEvent replyBefore = m_events.at(row);
    const bool groupingChanged = groupingInputsDiffer(replyBefore, newEvent);
    const bool hostedBefore = rowHostsReceipts(row);
    m_events[row] = newEvent;
    noteSenderProfile(newEvent);
    invalidateRowIndex();
    forgetRenderedHtml(oldEventId);
    forgetRenderedHtml(newEvent.eventId);
    rebuildThreadReplyIndex();
    updateReplyIndexForRowChange(replyBefore, m_events.at(row));
    const auto idx = index(row);
    Q_EMIT dataChanged(idx, idx);
    announceReceiptHost(row, receiptsBefore, hostedBefore != rowHostsReceipts(row),
false);
    if (groupingChanged)
        emitPresentationGroupingChanged(row - 1, row + 1);
    else
        refreshImageGrid();
}

void TimelineModel::onEventStatusChanged(const QString &roomId,
                                          const QString &eventId,
                                          TimelineEvent::Status status)
{
    if (roomId != m_roomId)
        return;
    const int row = rowForEventId(eventId);
    if (row < 0)
        return;
    m_events[row].status = status;
    m_imageGridDirty = true;
    const auto idx = index(row);
    Q_EMIT dataChanged(idx, idx, { StatusRole });
    refreshImageGrid();
}

void TimelineModel::onEventEdited(const QString &roomId, const QString &eventId)
{
    if (roomId != m_roomId) return;
    if (!m_client) return;
    const int row = rowForEventId(eventId);
    if (row < 0) return;
    const auto latest = m_client->timeline(m_roomId);
    const TimelineEvent *fresh = nullptr;
    if (row < latest.size() && latest.at(row).eventId == eventId) {
        fresh = &latest.at(row);
    } else {
        for (const auto &e : latest) {
            if (e.eventId == eventId) {
                fresh = &e;
                break;
            }
        }
    }
    if (!fresh)
        return;
    m_events[row] = *fresh;
    invalidateRowIndex();
    invalidateReceiptIndex();
    forgetRenderedHtml(eventId);
    rebuildThreadReplyIndex();
    const auto idx = index(row);
    Q_EMIT dataChanged(idx, idx, { BodyRole, FormattedBodyRole,
                                   MessageSegmentsRole, EditedRole });
    refreshImageGrid();
}

bool TimelineModel::isEventRedacted(const QString &roomId,
                                    const QString &eventId) const
{
    if (roomId.isEmpty() || eventId.isEmpty() || roomId != m_realRoomId)
        return false;
    const TimelineEvent *event = eventForId(eventId);
    return event && event->redacted;
}

QVariantMap TimelineModel::nextVoiceMessage(const QString &roomId,
                                            const QString &afterEventId) const
{
    const QVariantList run = voiceRunAfter(roomId, afterEventId, QString(), 1);
    return run.isEmpty() ? QVariantMap() : run.constFirst().toMap();
}

QVariantList TimelineModel::voiceRunAfter(const QString &roomId,
                                          const QString &afterEventId,
                                          const QString &threadRootId,
                                          int max) const
{
    if (roomId.isEmpty() || roomId != m_realRoomId || max <= 0)
        return {};
    const bool threadModel = MatrixClient::isThreadTimelineId(m_roomId);
    if (threadRootId.isEmpty() == threadModel)
        return {};
    if (threadModel
        && MatrixClient::threadTimelineRootId(m_roomId) != threadRootId)
        return {};
    const int start = rowForEventId(afterEventId);
    if (start < 0)
        return {};
    QVariantList run;
    for (int row = start + 1; row < m_events.size(); ++row) {
        const TimelineEvent &e = m_events.at(row);
        const bool foreign = threadModel
            ? (!e.threadRootId.isEmpty() && e.threadRootId != threadRootId
               && e.eventId != threadRootId)
            : (!e.threadRootId.isEmpty() && e.threadRootId != e.eventId);
        if (e.isVirtual() || e.type == TimelineEvent::StateChange
            || e.redacted || foreign)
            continue;
        if (e.type != TimelineEvent::Audio || !e.mediaIsVoice
            || e.eventId.isEmpty() || e.isLocalEcho || e.mediaKey.isEmpty()
            || !e.mediaSourceAvailable)
            break;
        const QModelIndex idx = index(row, 0);
        QVariantList waveform;
        waveform.reserve(e.mediaWaveform.size());
        for (int amp : e.mediaWaveform)
            waveform.append(amp);
        run.append(QVariantMap{
            { QStringLiteral("waveform"), waveform },
            { QStringLiteral("eventId"), e.eventId },
            { QStringLiteral("roomId"), roomId },
            { QStringLiteral("mediaKey"), e.mediaKey },
            { QStringLiteral("senderName"),
              data(idx, SenderDisplayNameRole).toString() },
            { QStringLiteral("senderId"), e.sender },
            { QStringLiteral("senderAvatarMxc"),
              data(idx, SenderAvatarMxcRole).toString() },
            { QStringLiteral("filename"),
              e.mediaFilename.isEmpty() ? e.body : e.mediaFilename },
            { QStringLiteral("isVoice"), true },
            { QStringLiteral("durationMs"), e.mediaDurationMs },
            { QStringLiteral("fileSize"), static_cast<qint64>(e.mediaSize) },
            { QStringLiteral("threadRootId"), threadRootId },
        });
        if (run.size() >= max)
            break;
    }
    return run;
}

void TimelineModel::onEventRedacted(const QString &roomId, const QString &eventId)
{
    if (roomId != m_roomId
        && !(MatrixClient::isContextTimelineId(m_roomId) && roomId == m_realRoomId))
        return;
    const int row = rowForEventId(eventId);
    if (row < 0) return;
    const TimelineEvent replyBefore = m_events[row];
    m_events[row].redacted = true;
    m_events[row].body.clear();
    m_imageGridDirty = true;
    forgetRenderedHtml(eventId);
    updateReplyIndexForRowChange(replyBefore, m_events[row]);
    const auto idx = index(row);
    Q_EMIT dataChanged(idx, idx,
                       { BodyRole, RedactedRole, ReactionsRole,
                         RepliesCountRole });
    emitPresentationGroupingChanged(row - 1, row + 1);
    // A row quoting the removed event must drop the excerpt it cached and
    // re-read its reply roles; otherwise the quoted text outlives the removal.
    refreshQuotesOfRepliesTo({eventId});
}

void TimelineModel::onReactionsChanged(const QString &roomId, const QString &eventId)
{
    if (roomId != m_roomId) return;
    if (!m_client) return;
    const int row = rowForEventId(eventId);
    if (row < 0) return;
    const auto latest = m_client->timeline(m_roomId);
    const TimelineEvent *fresh = nullptr;
    if (row < latest.size() && latest.at(row).eventId == eventId) {
        fresh = &latest.at(row);
    } else {
        for (const auto &e : latest) {
            if (e.eventId == eventId) {
                fresh = &e;
                break;
            }
        }
    }
    if (fresh) {
        m_events[row].reactions = fresh->reactions;
        m_imageGridDirty = true;
        const auto idx = index(row);
        Q_EMIT dataChanged(idx, idx, { ReactionsRole });
        refreshImageGrid();
        return;
    }
}

void TimelineModel::onEventsPrepended(const QString &roomId,
                                       const QList<TimelineEvent> &events)
{
    if (roomId != m_roomId) return;
    if (events.isEmpty()) return;
    beginInsertRows({}, 0, events.size() - 1);
    for (int i = events.size() - 1; i >= 0; --i) {
        m_events.prepend(events.at(i));
        noteSenderProfile(events.at(i));
    }
    invalidateRowIndex();
    invalidateReceiptIndex();
    rebuildThreadReplyIndex();
    rebuildReplyIndex();
    endInsertRows();
    Q_EMIT countChanged();
    emitPresentationGroupingChanged(0, events.size());
    Q_EMIT olderPrepended(static_cast<int>(events.size()));
    notifyReplyCountsChanged();
}

void TimelineModel::onTimelineReset(const QString &roomId)
{
    if (roomId != m_roomId)
        return;
    reload();
}

void TimelineModel::onEventInsertedAt(const QString &roomId, int index,
                                      const TimelineEvent &event)
{
    if (roomId != m_roomId)
        return;
    if (index < 0 || index > m_events.size()) {
        reload();
        return;
    }
    const QHash<QString, QString> receiptsBefore = receiptPositionsByEvent();
    beginInsertRows({}, index, index);
    m_events.insert(index, event);
    noteSenderProfile(event);
    invalidateRowIndex();
    invalidateReceiptIndex();
    if (!event.threadRootId.isEmpty())
        ++m_threadReplyCounts[event.threadRootId];
    if (replyIndexEligible(event, m_roomId)) {
        QStringList &replies = m_repliesByTarget[event.replyToEventId];
        int at = 0;
        while (at < replies.size()
               && rowForEventId(replies.at(at)) < index)
            ++at;
        replies.insert(at, event.eventId);
    }
    endInsertRows();
    announceReceiptHost(index, receiptsBefore, rowHostsReceipts(index),
false);
    Q_EMIT countChanged();
    emitPresentationGroupingChanged(index - 1, index + 1);
    if (!event.eventId.isEmpty())
        refreshQuotesOfRepliesTo({event.eventId});
    refreshReplyCountFor(event.replyToEventId);
}

void TimelineModel::onEventsInsertedAt(
    const QString &roomId, int index, const QList<TimelineEvent> &events)
{
    if (roomId != m_roomId || events.isEmpty())
        return;
    if (index < 0 || index > m_events.size()) {
        reload();
        return;
    }
    const QHash<QString, QString> receiptsBefore = receiptPositionsByEvent();
    beginInsertRows({}, index, index + events.size() - 1);
    for (int offset = 0; offset < events.size(); ++offset) {
        m_events.insert(index + offset, events.at(offset));
        noteSenderProfile(events.at(offset));
    }
    invalidateRowIndex();
    invalidateReceiptIndex();
    rebuildThreadReplyIndex();
    rebuildReplyIndex();
    endInsertRows();
    bool anyHosting = false;
    for (int r = index; r < index + events.size() && !anyHosting; ++r)
        anyHosting = rowHostsReceipts(r);
    announceReceiptHost(index, receiptsBefore, anyHosting,false);
    Q_EMIT countChanged();
    emitPresentationGroupingChanged(index - 1,
                                    index + events.size());
    QSet<QString> arrived;
    for (const TimelineEvent &inserted : events) {
        if (!inserted.eventId.isEmpty())
            arrived.insert(inserted.eventId);
    }
    refreshQuotesOfRepliesTo(arrived);
    notifyReplyCountsChanged();
}

void TimelineModel::onEventChangedAt(const QString &roomId, int index,
                                     const TimelineEvent &event)
{
    if (roomId != m_roomId)
        return;
    if (index < 0 || index >= m_events.size()) {
        reload();
        return;
    }
    const QHash<QString, QString> receiptsBefore = receiptPositionsByEvent();
    const bool groupingChanged = groupingInputsDiffer(m_events.at(index), event);
    const bool threadIndexChanged =
        m_events.at(index).threadRootId != event.threadRootId;
    const bool virtualnessChanged =
        m_events.at(index).isVirtual() != event.isVirtual();
    const bool callnessChanged =
        isCallEventRow(m_events.at(index)) != isCallEventRow(event);
    const TimelineEvent replyBefore = m_events.at(index);
    forgetRenderedHtml(replyBefore.eventId);
    forgetRenderedHtml(event.eventId);
    const bool hostedBefore = rowHostsReceipts(index);
    // matrix-sdk drops the thread summary when it redacts a root in place.
    const bool keepThread = event.redacted && !event.isThreadRoot
        && m_events.at(index).isThreadRoot
        && m_events.at(index).eventId == event.eventId;
    m_events[index] = event;
    if (keepThread) {
        auto &kept = m_events[index];
        kept.isThreadRoot = true;
        kept.threadReplyCount = replyBefore.threadReplyCount;
        kept.threadLatestPreview = replyBefore.threadLatestPreview;
        kept.threadLatestKind = replyBefore.threadLatestKind;
        kept.threadLatestSender = replyBefore.threadLatestSender;
        kept.threadLatestSenderDisplayName = replyBefore.threadLatestSenderDisplayName;
        kept.threadLatestSenderAvatarUrl = replyBefore.threadLatestSenderAvatarUrl;
        kept.threadLatestTimestamp = replyBefore.threadLatestTimestamp;
        kept.threadUnread = replyBefore.threadUnread;
    }
    noteSenderProfile(event);
    invalidateRowIndex();
    invalidateReceiptIndex();
    if (threadIndexChanged)
        rebuildThreadReplyIndex();
    updateReplyIndexForRowChange(replyBefore, m_events.at(index));
    const auto idx = this->index(index);
    Q_EMIT dataChanged(idx, idx);
    announceReceiptHost(index, receiptsBefore, hostedBefore != rowHostsReceipts(index),
false);
    if (groupingChanged)
        emitPresentationGroupingChanged(index - 1, index + 1);
    else
        refreshImageGrid();
    if (virtualnessChanged)
        Q_EMIT countChanged();
    if (callnessChanged)
        refreshLatestCallEvent();
    if (!event.eventId.isEmpty())
        refreshQuotesOfRepliesTo({event.eventId});
}

void TimelineModel::onEventRemovedAt(const QString &roomId, int index)
{
    if (roomId != m_roomId)
        return;
    if (index < 0 || index >= m_events.size()) {
        reload();
        return;
    }
    const QHash<QString, QString> receiptsBefore = receiptPositionsByEvent();
    const bool removedHosted = rowHostsReceipts(index);
    beginRemoveRows({}, index, index);
    const QString removedRoot = m_events.at(index).threadRootId;
    const QString removedReplyTarget = m_events.at(index).replyToEventId;
    forgetRenderedHtml(m_events.at(index).eventId);
    m_events.removeAt(index);
    invalidateRowIndex();
    invalidateReceiptIndex();
    if (!removedRoot.isEmpty()) {
        const auto it = m_threadReplyCounts.find(removedRoot);
        if (it != m_threadReplyCounts.end() && --it.value() <= 0)
            m_threadReplyCounts.erase(it);
    }
    rebuildReplyIndex();
    endRemoveRows();
    Q_EMIT countChanged();
    announceReceiptHost(qMin(index, static_cast<int>(m_events.size()) - 1),
                        receiptsBefore, removedHosted,true);
    emitPresentationGroupingChanged(index - 1, index);
    notifyReplyCountsChanged();
    refreshReplyCountFor(removedReplyTarget);
}

void TimelineModel::onEventsTruncatedTo(const QString &roomId, int length)
{
    if (roomId != m_roomId)
        return;
    if (length < 0 || length > m_events.size()) {
        reload();
        return;
    }
    if (length == m_events.size())
        return;
    const int publicSize = static_cast<int>(m_events.size());
    beginRemoveRows({}, length, publicSize - 1);
    QSet<QString> removedReplyTargets;
    while (m_events.size() > length) {
        if (!m_events.last().replyToEventId.isEmpty())
            removedReplyTargets.insert(m_events.last().replyToEventId);
        forgetRenderedHtml(m_events.last().eventId);
        m_events.removeLast();
    }
    invalidateRowIndex();
    invalidateReceiptIndex();
    rebuildThreadReplyIndex();
    rebuildReplyIndex();
    endRemoveRows();
    Q_EMIT countChanged();
    emitPresentationGroupingChanged(length - 1, length);
    notifyReplyCountsChanged();
    for (const QString &target : std::as_const(removedReplyTargets))
        refreshReplyCountFor(target);
}

void TimelineModel::onLoggedOut()
{
    beginResetModel();
    m_events.clear();
    invalidateRowIndex();
    invalidateReceiptIndex();
    // Rendered message HTML is decrypted plaintext in encrypted rooms; it must
    // not outlive the session.
    clearRenderedHtml();
    m_threadReplyCounts.clear();
    m_repliesByTarget.clear();
    // Session-scoped like every cache here: avatar pairs from account A must
    // not leak into account B's session.
    m_senderAvatarIndex.clear();
    m_senderNameIndex.clear();
    m_cancelRequested.clear();
    m_tooLateToCancel.clear();
    m_ignoredUsers.clear();
    m_ignoredAskOp = 0;
    m_ignoredFloorOp = 0;
    m_ignoredStaleOp = 0;
    m_sharedSeekability.clear();
    ++m_viewGeneration;
    m_imageGridAnnounced.clear();
    m_roomId.clear();
    m_realRoomId.clear();
    endResetModel();
    Q_EMIT roomIdChanged();
    Q_EMIT countChanged();
    m_typingText.clear();
    Q_EMIT typingTextChanged();
    Q_EMIT paginationChanged();
}

void TimelineModel::onTypingChanged(const QString &roomId)
{
    if (roomId != m_roomId) return;
    refreshTypingText();
}

void TimelineModel::onMembersChanged(const QString &roomId)
{
    if (roomId != m_realRoomId) return;
    refreshStaleMentionRows();
    const int exposed = rowCount();
    if (exposed > 0) {
        Q_EMIT dataChanged(index(0), index(exposed - 1),
                           { SenderDisplayNameRole, SenderInitialsRole,
                             SenderAvatarMxcRole,
                             ReplyToSenderRole,
                             BodyRole, StateGroupEntriesRole,
                             ThreadLatestSenderDisplayNameRole,
                             ReadReceiptsRole, ReactionsRole });
    }
    refreshTypingText();
}

int TimelineModel::refreshStaleMentionRows()
{
    QStringList stale;
    for (auto it = m_htmlMemberDeps.constBegin();
         it != m_htmlMemberDeps.constEnd(); ++it) {
        for (const auto &dep : it.value()) {
            if (mentionNameFor(dep.first,false) != dep.second) {
                stale.append(it.key());
                break;
            }
        }
    }
    if (stale.isEmpty())
        return 0;
    const QHash<QString, int> &rows = rowIndex();
    int announced = 0;
    for (const QString &eventId : std::as_const(stale)) {
        forgetRenderedHtml(eventId);
        const auto row = rows.constFind(eventId);
        if (row == rows.constEnd() || row.value() < 0
            || row.value() >= rowCount())
            continue;
        const QModelIndex idx = index(row.value());
        Q_EMIT dataChanged(idx, idx,
                           { FormattedBodyRole, MessageSegmentsRole });
        ++announced;
    }
    return announced;
}

void TimelineModel::onPaginationStateChanged(const QString &roomId)
{
    if (roomId != m_roomId) return;
    Q_EMIT paginationChanged();
}

void TimelineModel::refreshTypingText()
{
    QString next;
    if (m_client && !m_roomId.isEmpty()) {
        const auto users = m_client->typingUsersFor(m_roomId);
        QStringList names;
        for (const auto &u : users) {
            if (u == m_selfUserId) continue;
            const QString raw = m_client->displayNameFor(m_realRoomId, u);
            QString name =
                matrix::presentable_name::withoutDirectionalControls(raw);
            if (name.isEmpty())
                name = matrix::user_lookup::localpartOrUserId(u);
            names.append(name);
            if (names.size() >= 2) break;
        }
        if (users.size() == 1 && names.size() == 1)
            next = tr("%1 is typing…").arg(names.first());
        else if (users.size() == 2 && names.size() == 2)
            next = tr("%1 and %2 are typing…").arg(names.at(0), names.at(1));
        else if (users.size() >= 3)
            next = tr("%1 people are typing…").arg(users.size());
    }
    if (next != m_typingText) {
        m_typingText = next;
        Q_EMIT typingTextChanged();
    }
}

void TimelineModel::requestOlder()
{
    if (!m_client || m_roomId.isEmpty()) return;
    m_client->loadOlderMessages(m_roomId);
}

void TimelineModel::markVisibleAsRead(int firstVisibleRow, int lastVisibleRow)
{
    Q_UNUSED(firstVisibleRow);
    Q_UNUSED(lastVisibleRow);
    if (!m_client || m_roomId.isEmpty()) return;
    // Room timelines only. Reducing a thread's composite id would send an
    // unthreaded m.read naming a thread reply, which is the wrong receipt (a
    // thread needs an MSC3771 threaded receipt via a different SDK call). No
    // caller today; the guard keeps a future one from sending it.
    if (m_roomId.contains(QChar(0x1f))) return;
    const QString eventId = latestReadableEventId();
    if (!eventId.isEmpty())
        m_client->sendReadReceipt(m_realRoomId, eventId);
}

QString TimelineModel::latestReadableEventId(qint64 *timestampMs) const
{
    if (timestampMs)
        *timestampMs = 0;
    if (m_threadRepliesInline && !m_threadFilterRootId.isEmpty())
        return {};
    const bool skipThreadReplies = m_threadRepliesInline && m_hideThreadReplies;
    for (int i = static_cast<int>(m_events.size()) - 1; i >= 0; --i) {
        const auto &e = m_events.at(i);
        if (e.isVirtual()) continue;
        if (skipThreadReplies && !e.threadRootId.isEmpty()) continue;
        if (e.eventId.isEmpty()) continue;
        if (e.eventId.startsWith(QLatin1String("local:"))) continue;
        if (e.status == TimelineEvent::Failed) continue;
        if (timestampMs && e.timestamp.isValid())
            *timestampMs = e.timestamp.toMSecsSinceEpoch();
        return e.eventId;
    }
    return {};
}

QString TimelineModel::stableIdAt(int row) const
{
    if (row < 0 || row >= m_events.size())
        return {};
    const auto &e = m_events.at(row);
    return e.itemId.isEmpty() ? e.eventId : e.itemId;
}

QString TimelineModel::eventIdAt(int row) const
{
    if (row < 0 || row >= m_events.size())
        return {};
    return m_events.at(row).eventId;
}

int TimelineModel::rowForStableId(const QString &stableId) const
{
    if (stableId.isEmpty())
        return -1;
    for (int i = 0; i < m_events.size(); ++i) {
        const auto &e = m_events.at(i);
        if (e.itemId == stableId || e.eventId == stableId)
            return i;
    }
    return -1;
}

QVariantMap TimelineModel::layoutMetadataAt(int row) const
{
    if (row < 0 || row >= m_events.size())
        return {};

    const auto &e = m_events.at(row);
    QString mediaKind;
    QString rowKind = QStringLiteral("text");
    switch (e.type) {
    case TimelineEvent::Image:
        mediaKind = rowKind = QStringLiteral("image");
        break;
    case TimelineEvent::Video:
        mediaKind = rowKind = QStringLiteral("video");
        break;
    case TimelineEvent::Sticker:
        mediaKind = rowKind = QStringLiteral("sticker");
        break;
    case TimelineEvent::File: rowKind = QStringLiteral("file"); break;
    case TimelineEvent::Audio: rowKind = QStringLiteral("audio"); break;
    case TimelineEvent::Poll: rowKind = QStringLiteral("poll"); break;
    case TimelineEvent::StateChange:
        rowKind = isCallEventRow(e) ? QStringLiteral("call")
                                    : QStringLiteral("state");
        break;
    case TimelineEvent::CallEvent: rowKind = QStringLiteral("call"); break;
    case TimelineEvent::DateDivider:
    case TimelineEvent::ReadMarker:
    case TimelineEvent::TimelineStart:
        rowKind = QStringLiteral("virtual");
        break;
    default: break;
    }

    const QString body = e.body.trimmed();
    const QString filename = e.mediaFilename.trimmed();
    const bool isMediaRow = e.type == TimelineEvent::Image
        || e.type == TimelineEvent::File
        || e.type == TimelineEvent::Video
        || e.type == TimelineEvent::Audio
        || e.type == TimelineEvent::Sticker;
    const bool hasCaption = !e.redacted && isMediaRow
        && e.type != TimelineEvent::Sticker && !body.isEmpty()
        && (filename.isEmpty()
            || body.compare(filename, Qt::CaseInsensitive) != 0);

    QVariantMap metadata;
    metadata.insert(QStringLiteral("rowKind"), rowKind);
    metadata.insert(QStringLiteral("mediaKind"), mediaKind);
    metadata.insert(QStringLiteral("mediaWidth"), e.mediaWidth);
    metadata.insert(QStringLiteral("mediaHeight"), e.mediaHeight);
    const QString visibleBody = visibleBodyFor(e);
    metadata.insert(QStringLiteral("bodyLength"), visibleBody.size());
    metadata.insert(QStringLiteral("bodyLineCount"), visibleBody.isEmpty()
                    ? 0 : visibleBody.count(QLatin1Char('\n')) + 1);
    metadata.insert(QStringLiteral("showSenderIdentity"),
                    data(index(row), ShowSenderIdentityRole).toBool());
    metadata.insert(QStringLiteral("isOwn"), e.sender == m_selfUserId);
    metadata.insert(QStringLiteral("hasReply"),
                    !e.redacted && !e.replyToEventId.isEmpty());
    metadata.insert(QStringLiteral("hasCaption"), hasCaption);
    metadata.insert(QStringLiteral("hasMeta"),
                    e.edited || (e.sender == m_selfUserId
                                 && e.status != TimelineEvent::Sent));
    metadata.insert(QStringLiteral("hasThreadSummary"), e.isThreadRoot);
    metadata.insert(QStringLiteral("hasReactions"),
                    !e.redacted && !e.reactions.isEmpty());
    metadata.insert(QStringLiteral("isRoutineActivity"),
                    e.type == TimelineEvent::StateChange
                    && !e.stateKind.isEmpty() && !isCallEventRow(e));
    metadata.insert(QStringLiteral("stateGroupLeader"),
                    e.type == TimelineEvent::StateChange
                    && !isCallEventRow(e)
                    && stateGroupLeaderRow(row) == row);
    metadata.insert(QStringLiteral("pollAnswerCount"), e.pollAnswers.size());
    return metadata;
}

const TimelineEvent *TimelineModel::loadedReplyTarget(
    const TimelineEvent &reply) const
{
    if (reply.replyToEventId.isEmpty() || !reply.replyToPreview.isEmpty()
        || !reply.replyToSender.isEmpty() || !reply.replyToSenderId.isEmpty()
        || !reply.replyToKind.isEmpty())
        return nullptr;
    const auto *target = eventForId(reply.replyToEventId);
    if (!target || target->isVirtual() || target->redacted
        || target->type == TimelineEvent::StateChange)
        return nullptr;
    return target;
}

QString TimelineModel::replySenderUserId(const TimelineEvent &reply) const
{
    if (const auto *target = loadedReplyTarget(reply))
        return target->sender;
    if (!reply.replyToSenderId.isEmpty())
        return reply.replyToSenderId;
    return reply.replyToSender.contains(QLatin1Char(':')) ? reply.replyToSender
                                                          : QString();
}

void TimelineModel::refreshQuotesOfRepliesTo(const QSet<QString> &inserted)
{
    if (inserted.isEmpty())
        return;
    const QList<int> roles = { ReplyToSenderRole, ReplyToSenderIdRole,
                               ReplyToPreviewRole, ReplyToMediaKeyRole,
                               ReplyToRedactedRole, ReplyToMeRole,
                               ReplyToKindRole, ReplyToCountRole };
    for (int row = 0; row < m_events.size(); ++row) {
        TimelineEvent &e = m_events[row];
        if (e.replyToEventId.isEmpty() || !inserted.contains(e.replyToEventId))
            continue;
        const auto *target = eventForId(e.replyToEventId);
        if (target && target->redacted) {
            // The removed text must not outlive the redaction in memory.
            e.replyToPreview.clear();
            e.replyToMediaKey.clear();
            e.replyToKind.clear();
        }
        if (target && !target->redacted
            && (!e.replyToPreview.isEmpty() || !e.replyToSender.isEmpty()
                || !e.replyToSenderId.isEmpty() || !e.replyToKind.isEmpty())) {
            QList<int> roles;
            if (target->mediaSpoiler && !e.replyToMediaKey.isEmpty())
                roles.append(ReplyToMediaKeyRole);
            if (!m_selfUserId.isEmpty() && target->sender == m_selfUserId)
                roles.append(ReplyToMeRole);
            if (!roles.isEmpty())
                Q_EMIT dataChanged(index(row), index(row), roles);
            continue;
        }
        Q_EMIT dataChanged(index(row), index(row), roles);
    }
}

const TimelineEvent *TimelineModel::eventForId(const QString &eventId) const
{
    const int row = rowForEventId(eventId);
    return row >= 0 ? &m_events.at(row) : nullptr;
}

bool TimelineModel::isThreadRootEvent(const QString &eventId) const
{
    const auto *event = eventForId(eventId);
    return event && (event->isThreadRoot || m_threadReplyCounts.contains(event->eventId));
}

QString TimelineModel::visibleTextForEvent(const QString &eventId) const
{
    const auto *event = eventForId(eventId);
    if (!event || event->isVirtual() || event->type == TimelineEvent::StateChange
        || event->redacted)
        return {};
    return event->body;
}

QString TimelineModel::copyTextForEvent(const QString &eventId) const
{
    const QString text = visibleTextForEvent(eventId);
    if (text.isEmpty())
        return {};
    const TimelineEvent *event = eventForId(eventId);
    const bool isMedia = event->type == TimelineEvent::Image
        || event->type == TimelineEvent::File
        || event->type == TimelineEvent::Video
        || event->type == TimelineEvent::Audio
        || event->type == TimelineEvent::Sticker;
    if (isMedia) {
        const QString body = event->body.trimmed();
        const QString filename = event->mediaFilename.trimmed();
        if (body.isEmpty()
            || (!filename.isEmpty()
                && body.compare(filename, Qt::CaseInsensitive) == 0))
            return {};
    }
    if (!m_spoilersRevealed.contains(eventId)
        && event->formattedBody.contains(QLatin1String("data-mx-spoiler"),
                                         Qt::CaseInsensitive)) {
        return MessageHtml::plainTextConcealingSpoilers(
            event->formattedBody, QStringLiteral("\u2588\u2588\u2588\u2588\u2588"),
            [this](const QString &userId) { return mentionNameFor(userId, false); });
    }
    return text;
}

QString TimelineModel::accessibleTextForEvent(const QString &eventId) const
{
    const QString text = visibleTextForEvent(eventId);
    if (text.isEmpty())
        return {};
    const TimelineEvent *event = eventForId(eventId);
    if (!m_spoilersRevealed.contains(eventId)
        && event->formattedBody.contains(QLatin1String("data-mx-spoiler"),
                                         Qt::CaseInsensitive)) {
        return MessageHtml::plainTextConcealingSpoilers(
            event->formattedBody, tr("hidden spoiler"),
            [this](const QString &userId) { return mentionNameFor(userId, false); });
    }
    return text;
}

QVariantMap TimelineModel::forwardSnapshotForEvent(const QString &eventId) const
{
    const int row = rowForEventId(eventId);
    if (row < 0)
        return {};
    const auto &event = m_events.at(row);
    if (event.redacted || event.isLocalEcho || event.undecryptable
        || event.isVirtual())
        return {};

    if (event.type != TimelineEvent::TextMessage && event.type != TimelineEvent::Emote
        && event.type != TimelineEvent::Notice)
        return {};
    const QString body = visibleBodyFor(event);
    if (body.trimmed().isEmpty())
        return {};

    return {
        {QStringLiteral("eventId"), eventId},
        {QStringLiteral("senderName"), senderDisplayName(event)},
        {QStringLiteral("timestampMs"), event.timestamp.toMSecsSinceEpoch()},
        {QStringLiteral("body"), body},
        {QStringLiteral("formattedBody"), data(index(row), FormattedBodyRole)},
    };
}

QStringList TimelineModel::messageIdsBetween(const QString &firstId,
                                             const QString &secondId) const
{
    const int from = rowForEventId(firstId);
    const int to = rowForEventId(secondId);
    if (from < 0 || to < 0)
        return {};
    return messageIdsInRows(from, to);
}

QStringList TimelineModel::messageIdsInRows(int from, int to) const
{
    if (from > to)
        std::swap(from, to);
    from = std::max(from, 0);
    to = std::min(to, static_cast<int>(m_events.size()) - 1);
    QStringList ids;
    for (int row = from; row <= to; ++row) {
        const TimelineEvent &event = m_events.at(row);
        if (!event.undecryptable && !copyTextForEvent(event.eventId).isEmpty())
            ids.append(event.eventId);
    }
    return ids;
}

QString TimelineModel::bodyTextForMessages(const QStringList &eventIds) const
{
    QStringList bodies;
    bodies.reserve(eventIds.size());
    for (const auto &id : eventIds) {
        const auto *event = eventForId(id);
        if (!event || event->undecryptable)
            continue;
        const QString text = copyTextForEvent(id);
        if (!text.isEmpty())
            bodies.append(text);
    }
    return bodies.join(QStringLiteral("\n\n"));
}

static QString normalizedCopyText(QString text)
{
    text.replace(QChar::ParagraphSeparator, QLatin1Char('\n'));
    text.replace(QChar::LineSeparator, QLatin1Char('\n'));
    text.replace(QChar::Nbsp, QLatin1Char(' '));
    return text;
}

QString TimelineModel::plainTextForMessages(const QStringList &eventIds,
                                            const QString &timeFormat,
                                            const QString &firstTail,
                                            const QString &lastHead) const
{
    QString out;
    QString lastSender;
    QDate lastDay;
    const QDate today = QDate::currentDate();
    for (int i = 0; i < eventIds.size(); ++i) {
        QString text = normalizedCopyText(copyTextForEvent(eventIds.at(i)));
        if (text.isEmpty())
            continue;
        // A painted fragment the model text cannot account for (a pill, an
        // inline emoji image) copies the whole message rather than a guess.
        const QString tail = normalizedCopyText(firstTail);
        if (i == 0 && !tail.isEmpty() && text.endsWith(tail))
            text = tail;
        const QString head = normalizedCopyText(lastHead);
        if (i == eventIds.size() - 1 && !head.isEmpty() && text.startsWith(head))
            text = head;
        const TimelineEvent *event = eventForId(eventIds.at(i));
        const QDateTime when = event->timestamp.toLocalTime();
        if (out.isEmpty() || event->sender != lastSender || when.date() != lastDay) {
            const QString format = when.date() == today
                ? timeFormat : QStringLiteral("yyyy-MM-dd ") + timeFormat;
            if (!out.isEmpty())
                out += QLatin1Char('\n');
            out += senderDisplayName(*event) + QStringLiteral(" \u2014 ")
                   + when.toString(format) + QLatin1Char('\n');
            lastSender = event->sender;
            lastDay = when.date();
        }
        out += text + QLatin1Char('\n');
    }
    out.chop(1);
    return out;
}

namespace {

QString escapedQuoteLiteral(const QString &line)
{
    static const QString reserved = QStringLiteral("\\`*[]");
    QString out;
    out.reserve(line.size() + line.size() / 4);
    int first = 0;
    while (first < line.size() && line[first] == QLatin1Char(' ') && first < 3)
        ++first;
    int ordered = first;
    while (ordered < line.size() && line[ordered].isDigit())
        ++ordered;
    const bool orderedList = ordered > first && ordered < line.size()
        && (line[ordered] == QLatin1Char('.') || line[ordered] == QLatin1Char(')'))
        && (ordered + 1 == line.size() || line[ordered + 1] == QLatin1Char(' '));
    for (int pos = 0; pos < line.size(); ++pos) {
        const QChar c = line[pos];
        bool escape = reserved.contains(c);
        if (!escape && c == QLatin1Char('<') && pos + 1 < line.size()) {
            const QChar next = line[pos + 1];
            escape = next.isLetter() || next == QLatin1Char('/')
                || next == QLatin1Char('!') || next == QLatin1Char('?');
        }
        if (!escape && c == QLatin1Char('~') && pos + 1 < line.size()
            && line[pos + 1] == QLatin1Char('~'))
            escape = true;
        if (!escape && c == QLatin1Char('_')) {
            const bool intraword = pos > 0 && line[pos - 1].isLetterOrNumber()
                && pos + 1 < line.size() && line[pos + 1].isLetterOrNumber();
            escape = !intraword;
        }
        if (!escape && pos == first
            && (c == QLatin1Char('#') || c == QLatin1Char('>')
                || c == QLatin1Char('-') || c == QLatin1Char('+')))
            escape = true;
        if (!escape && orderedList && pos == ordered)
            escape = true;
        if (escape)
            out += QLatin1Char('\\');
        out += c;
    }
    return out;
}

QString escapedQuoteText(const QString &text)
{
    const QStringList lines = text.split(QLatin1Char('\n'));
    QStringList escaped;
    escaped.reserve(lines.size());
    for (const QString &line : lines)
        escaped.append(escapedQuoteLiteral(line));
    return escaped.join(QLatin1Char('\n'));
}

QString escapedQuoteSelection(const QString &text)
{
    const QStringList lines = text.split(QLatin1Char('\n'));
    QStringList escaped;
    escaped.reserve(lines.size());
    bool fenced = false;
    for (const QString &line : lines) {
        const QString trimmed = line.trimmed();
        if (trimmed.startsWith(QLatin1String("```"))
            || trimmed.startsWith(QLatin1String("~~~"))) {
            fenced = !fenced;
            escaped.append(line);
        } else {
            escaped.append(fenced ? line : escapedQuoteLiteral(line));
        }
    }
    return escaped.join(QLatin1Char('\n'));
}

QString fencedQuoteCode(const QString &text, const QString &language)
{
    QString fence = QStringLiteral("```");
    while (text.contains(fence))
        fence += QLatin1Char('`');
    QString out = fence + language + QLatin1Char('\n') + text;
    if (!out.endsWith(QLatin1Char('\n')))
        out += QLatin1Char('\n');
    return out + fence;
}

QString blockquotedQuote(const QString &body)
{
    const QStringList lines = body.split(QLatin1Char('\n'));
    QString out;
    for (const QString &line : lines) {
        if (line.isEmpty())
            out += QLatin1Char('>');
        else
            out += QLatin1String("> ") + line;
        out += QLatin1Char('\n');
    }
    return out;
}

QString escapedQuoteAttributionName(QString name)
{
    name.replace(QLatin1Char('\\'), QLatin1String("\\\\"));
    name.replace(QLatin1Char('['), QLatin1String("\\["));
    name.replace(QLatin1Char(']'), QLatin1String("\\]"));
    return name;
}

} // namespace

QString TimelineModel::quoteBodyForEvent(const TimelineEvent &event) const
{
    const bool media = event.type == TimelineEvent::Image
        || event.type == TimelineEvent::File || event.type == TimelineEvent::Video
        || event.type == TimelineEvent::Audio || event.type == TimelineEvent::Sticker;
    if (media) {
        QString text = event.body.trimmed();
        if (text.isEmpty())
            text = event.mediaFilename.trimmed();
        return escapedQuoteText(normalizedCopyText(text));
    }

    const bool hasSpoiler = event.formattedBody.contains(
        QLatin1String("data-mx-spoiler"), Qt::CaseInsensitive);
    if (!event.formattedBody.isEmpty() && !hasSpoiler) {
        const auto resolve = [this](const QString &userId) {
            return mentionNameFor(userId, false);
        };
        const auto segments = MessageHtml::segments(
            event.formattedBody, resolve, m_selfUserId, {}, true);
        if (segments.size() > 1
            || (!segments.isEmpty() && segments.first().kind == MessageHtml::SegmentKind::CodeBlock)) {
            QString out;
            for (const auto &segment : segments) {
                if (!out.isEmpty())
                    out += QLatin1Char('\n');
                const QString text = segment.kind == MessageHtml::SegmentKind::CodeBlock
                    ? fencedQuoteCode(segment.text, segment.language)
                    : escapedQuoteText(normalizedCopyText(
                          MessageHtml::plainTextConcealingSpoilers(
                              segment.text,
                              QStringLiteral("\u2588\u2588\u2588\u2588\u2588"), resolve)));
                out += text;
            }
            if (!out.trimmed().isEmpty())
                return out;
        } else {
            const QString text = normalizedCopyText(
                MessageHtml::plainTextConcealingSpoilers(
                    event.formattedBody, QStringLiteral("\u2588\u2588\u2588\u2588\u2588"),
                    resolve));
            if (!text.trimmed().isEmpty())
                return escapedQuoteText(text);
        }
    }
    return escapedQuoteText(normalizedCopyText(copyTextForEvent(event.eventId)));
}

QString TimelineModel::quoteAttributionForEvent(const TimelineEvent &event) const
{
    const QString name = escapedQuoteAttributionName(senderDisplayName(event));
    const QString link = messagePermalink(event.eventId);
    if (link.isEmpty())
        return QStringLiteral("\u2014 ") + name;
    return QStringLiteral("\u2014 [")
        + tr("%1, linked to the message").arg(name) + QStringLiteral("](") + link
        + QLatin1Char(')');
}

QString TimelineModel::quotePieceForEvent(const QString &eventId,
                                          const QString &selectedText) const
{
    const auto *event = eventForId(eventId);
    if (!event || event->undecryptable || event->redacted || event->isVirtual())
        return {};
    QString body = selectedText.isEmpty()
        ? quoteBodyForEvent(*event)
        : escapedQuoteSelection(normalizedCopyText(selectedText));
    while (body.endsWith(QLatin1Char('\n')))
        body.chop(1);
    if (body.trimmed().isEmpty())
        return {};
    return blockquotedQuote(body) + quoteAttributionForEvent(*event);
}

bool TimelineModel::canQuoteEvent(const QString &eventId) const
{
    return !quotePieceForEvent(eventId, {}).isEmpty();
}

QString TimelineModel::quoteTextForEvent(const QString &eventId) const
{
    const QString piece = quotePieceForEvent(eventId, {});
    return piece.isEmpty() ? QString{} : piece + QStringLiteral("\n\n");
}

QString TimelineModel::quoteTextForParts(const QVariantList &parts) const
{
    QStringList pieces;
    pieces.reserve(parts.size());
    for (const QVariant &part : parts) {
        const QVariantMap map = part.toMap();
        const QString piece = quotePieceForEvent(map.value(QStringLiteral("eventId")).toString(),
                                                 map.value(QStringLiteral("text")).toString());
        if (!piece.isEmpty())
            pieces.append(piece);
    }
    return pieces.isEmpty() ? QString{}
                            : pieces.join(QStringLiteral("\n\n")) + QStringLiteral("\n\n");
}

QString TimelineModel::replyPreviewForEvent(const QString &eventId) const
{
    const auto *event = eventForId(eventId);
    if (event && !event->redacted && event->type == TimelineEvent::Audio
        && event->mediaIsVoice)
        return QCoreApplication::translate("EventPreview", "Voice message");
    if (event && !event->redacted && event->type == TimelineEvent::Poll) {
        QString question = event->pollQuestion.trimmed();
        if (question.isEmpty())
            question = event->body.section(QLatin1Char('\n'), 0, 0).trimmed();
        return question.isEmpty()
            ? QCoreApplication::translate("EventPreview", "Poll")
            : QCoreApplication::translate("EventPreview", "Poll: %1")
                  .arg(question);
    }
    if (event && !event->redacted
        && event->formattedBody.contains(QLatin1String("data-mx-spoiler"),
                                         Qt::CaseInsensitive)) {
        return MessageHtml::plainTextConcealingSpoilers(
            event->formattedBody, QStringLiteral("\u2588\u2588\u2588\u2588\u2588"),
            [this](const QString &userId) { return mentionNameFor(userId, false); });
    }
    return visibleTextForEvent(eventId);
}

QVariantList TimelineModel::repliesForEvent(const QString &eventId) const
{
    QVariantList out;
    if (eventId.isEmpty())
        return out;
    const auto *target = eventForId(eventId);
    if (!target || target->redacted)
        return out;
    const auto ids = m_repliesByTarget.constFind(eventId);
    if (ids == m_repliesByTarget.constEnd())
        return out;
    out.reserve(ids->size());
    for (const QString &id : *ids) {
        const auto *event = eventForId(id);
        if (!event || !replyIndexEligible(*event, m_roomId))
            continue;
        out.append(QVariantMap{
            { QStringLiteral("eventId"), event->eventId },
            { QStringLiteral("sender"), event->sender },
            { QStringLiteral("senderDisplayName"), senderDisplayName(*event) },
            { QStringLiteral("preview"), replyPreviewForEvent(event->eventId) },
            { QStringLiteral("timestamp"), event->timestamp },
        });
    }
    return out;
}

QString TimelineModel::mediaKeyForEvent(const QString &eventId) const
{
    const auto *event = eventForId(eventId);
    if (!event || event->type != TimelineEvent::Image)
        return {};
    return event->mediaKey;
}

QVariantMap TimelineModel::SharedPlaybackSource::toVariantMap() const
{
    QVariantMap map{
        { QStringLiteral("eligible"), eligible },
        { QStringLiteral("category"), category },
        { QStringLiteral("reason"), reason },
    };
    if (revision.isEmpty())
        return map;
    map.insert(QStringLiteral("accountId"), accountId);
    map.insert(QStringLiteral("roomId"), roomId);
    map.insert(QStringLiteral("eventId"), eventId);
    map.insert(QStringLiteral("mediaKey"), mediaKey);
    map.insert(QStringLiteral("kind"), kind);
    map.insert(QStringLiteral("revision"), revision);
    map.insert(QStringLiteral("operationId"), operationId);
    map.insert(QStringLiteral("seekability"), seekability);
    map.insert(QStringLiteral("filename"), filename);
    map.insert(QStringLiteral("mimetype"), mimetype);
    map.insert(QStringLiteral("durationMs"), durationMs);
    map.insert(QStringLiteral("sizeBytes"), sizeBytes);
    map.insert(QStringLiteral("isVoice"), isVoice);
    map.insert(QStringLiteral("spoiler"), spoiler);
    return map;
}

QString TimelineModel::sharedPlaybackKeyForEvent(const QString &eventId,
                                                 QString *reason) const
{
    const auto fail = [reason](const QString &token) {
        if (reason)
            *reason = token;
        return QString{};
    };
    const TimelineEvent *event = eventForId(eventId);
    if (!event || event->isVirtual())
        return fail(QStringLiteral("unknown_event"));
    if (m_selfUserId.isEmpty() || event->eventId != eventId
        || event->roomId.isEmpty()
        || realRoomIdForEvent(eventId) != m_realRoomId)
        return fail(QStringLiteral("identity"));
    if (event->isLocalEcho || eventId.startsWith(QLatin1String("local:")))
        return fail(QStringLiteral("local_echo"));
    if (event->redacted)
        return fail(QStringLiteral("redacted"));
    if (event->undecryptable)
        return fail(QStringLiteral("undecryptable"));
    QString kindReason;
    if (sharedPlaybackKindForEvent(*event, &kindReason).isEmpty())
        return fail(kindReason);
    if (!event->mediaSourceAvailable || event->mediaKey.isEmpty())
        return fail(QStringLiteral("source_unavailable"));
    if (!safeSharedPlaybackKey(event->mediaKey, eventId))
        return fail(QStringLiteral("untrusted_source"));
    return event->mediaKey;
}

QString TimelineModel::playableMediaKeyForEvent(const QString &eventId,
                                                 bool spoilerRevealed) const
{
    const TimelineEvent *event = eventForId(eventId);
    if (!event || (event->mediaSpoiler && !spoilerRevealed))
        return {};
    return sharedPlaybackKeyForEvent(eventId, nullptr);
}

QString TimelineModel::sharedPlaybackProbeId(const TimelineEvent &event,
                                             const QString &revision) const
{
    QByteArray material;
    const auto add = [&material](const QString &value) {
        const QByteArray bytes = value.toUtf8();
        material += QByteArray::number(bytes.size());
        material += ':';
        material += bytes;
    };
    add(QString::number(m_viewGeneration));
    add(m_selfUserId);
    add(m_realRoomId);
    add(event.eventId);
    add(revision);
    return QString::fromLatin1(
        QCryptographicHash::hash(material, QCryptographicHash::Sha256).toHex());
}

bool TimelineModel::recordSharedPlaybackSeekability(const QString &eventId,
                                                    const QString &operationId,
                                                    bool seekable)
{
    if (eventId.isEmpty() || operationId.isEmpty())
        return false;
    const TimelineEvent *event = eventForId(eventId);
    if (!event)
        return false;
    const QString revision = sharedPlaybackRevision(*event);
    if (sharedPlaybackKeyForEvent(eventId, nullptr).isEmpty())
        return false;
    if (operationId != sharedPlaybackProbeId(*event, revision))
        return false;
    if (m_sharedSeekability.size() >= 64
        && !m_sharedSeekability.contains(eventId))
        m_sharedSeekability.clear();
    m_sharedSeekability.insert(eventId,
                               QPair<QString, bool>(revision, seekable));
    Q_EMIT sharedPlaybackSeekabilityRecorded(eventId);
    return true;
}

QVariantMap TimelineModel::sharedPlaybackSource(const QString &accountId,
                                                const QString &roomId,
                                                const QString &eventId,
                                                bool spoilerRevealed) const
{
    const auto refuse = [](const QLatin1String &category,
                           const QString &reason) {
        SharedPlaybackSource source;
        source.category = category;
        source.reason = reason;
        return source.toVariantMap();
    };

    const TimelineEvent *event = eventForId(eventId);
    if (!event || event->isVirtual())
        return refuse(kSharedPlaybackRefused, QStringLiteral("unknown_event"));
    if (m_selfUserId.isEmpty() || accountId != m_selfUserId
        || event->eventId != eventId || event->roomId.isEmpty()
        || roomId != m_realRoomId
        || realRoomIdForEvent(eventId) != m_realRoomId)
        return refuse(kSharedPlaybackRefused, QStringLiteral("identity"));

    if (event->isLocalEcho || eventId.startsWith(QLatin1String("local:")))
        return refuse(kSharedPlaybackNotReady, QStringLiteral("local_echo"));
    if (event->redacted)
        return refuse(kSharedPlaybackNotReady, QStringLiteral("redacted"));
    if (event->undecryptable)
        return refuse(kSharedPlaybackNotReady,
                      QStringLiteral("undecryptable"));

    QString kindReason;
    const QString kind = sharedPlaybackKindForEvent(*event, &kindReason);
    if (kind.isEmpty())
        return refuse(kSharedPlaybackUnsupported, kindReason);

    if (event->mediaSpoiler && !spoilerRevealed)
        return refuse(kSharedPlaybackNotReady, QStringLiteral("spoiler"));

    QString keyReason;
    const QString key = sharedPlaybackKeyForEvent(eventId, &keyReason);
    if (key.isEmpty())
        return refuse(sharedPlaybackCategoryForReason(keyReason), keyReason);

    const QString revision = sharedPlaybackRevision(*event);

    SharedPlaybackSource source;
    source.accountId = m_selfUserId;
    source.roomId = m_realRoomId;
    source.eventId = event->eventId;
    source.mediaKey = key;
    source.kind = kind;
    source.revision = revision;
    source.operationId = sharedPlaybackProbeId(*event, revision);
    source.seekability = QStringLiteral("pending");
    source.filename = event->mediaFilename;
    source.mimetype = event->mediaMimetype;
    source.durationMs = event->mediaDurationMs;
    source.sizeBytes = event->mediaSize;
    source.isVoice =
        event->type == TimelineEvent::Audio && event->mediaIsVoice;
    source.spoiler = event->mediaSpoiler;

    const auto recorded = m_sharedSeekability.constFind(eventId);
    if (recorded != m_sharedSeekability.constEnd()
        && recorded->first == revision) {
        if (!recorded->second)
            return refuse(kSharedPlaybackUnsupported,
                          QStringLiteral("nonseekable"));
        source.seekability = QStringLiteral("verified");
    }

    source.eligible = source.seekability == QLatin1String("verified");
    if (source.eligible) {
        source.category = kSharedPlaybackEligible;
    } else {
        source.category = kSharedPlaybackNotReady;
        source.reason = QStringLiteral("seekability_pending");
    }
    return source.toVariantMap();
}

double TimelineModel::inlineImageAspect(const QString &source) const
{
    return m_inlineImageAspect ? m_inlineImageAspect(source) : 0.0;
}

void TimelineModel::setInlineImageAspect(std::function<double(const QString &)> aspect)
{
    m_inlineImageAspect = std::move(aspect);
    notifyInlineImagesChanged();
}

void TimelineModel::setInlineImageResolver(
    std::function<QString(const QString &)> resolve)
{
    m_inlineImageResolver = std::move(resolve);
    notifyInlineImagesChanged();
}

void TimelineModel::notifyInlineImagesChanged()
{
    if (!m_hasInlineEmoji || m_events.isEmpty())
        return;
    Q_EMIT dataChanged(index(0), index(int(m_events.size()) - 1),
                       { FormattedBodyRole });
}

QString TimelineModel::sanitizedHtmlForEvent(const QString &eventId) const
{
    const auto *event = eventForId(eventId);
    if (!event || event->isVirtual() || event->redacted
        || event->formattedBody.isEmpty())
        return {};
    const QString roomId = m_realRoomId;
    MatrixClient *client = m_client;
    return MessageHtml::sanitize(
        event->formattedBody,
        [client, roomId](const QString &userId) {
            return client ? shownName(client->displayNameFor(roomId, userId),
                                      userId)
                          : QString();
        },
        m_selfUserId,
        MessageHtml::MentionStyle{m_mentionAccentColor, m_mentionLinkColor,
                                  m_codeBackgroundColor, m_underlineMentions,
                                  m_quoteBarColor, m_quoteInkColor,
                                  m_spoilerCoverColor},
true);
}

QString TimelineModel::realRoomIdForEvent(const QString &eventId) const
{
    const auto *event = eventForId(eventId);
    if (!event || event->roomId.isEmpty())
        return {};
    return event->roomId.contains(QChar(0x1f))
               ? MatrixClient::threadTimelineRoomId(event->roomId)
               : event->roomId;
}

QString TimelineModel::messagePermalink(const QString &eventId) const
{
    const auto *event = eventForId(eventId);
    if (!event || event->roomId.isEmpty() || event->eventId.isEmpty()
        || event->eventId.startsWith(QLatin1String("local:")))
        return {};
    const QString realRoomId =
        event->roomId.contains(QChar(0x1f))
            ? MatrixClient::threadTimelineRoomId(event->roomId)
            : event->roomId;
    const RoomInfo info =
        m_client ? m_client->roomInfo(realRoomId) : RoomInfo{};
    return matrix::permalink::eventLink(
        realRoomId, event->eventId,
        matrix::permalink::serversFor(info, realRoomId));
}

bool TimelineModel::canRedactEvent(const QString &eventId,
                                   bool canRedactOthers) const
{
    const auto *event = eventForId(eventId);
    if (!event || event->redacted || !isVisualMessage(*event)
        || isThreadReplyAwaitingKeys(*event)
        || event->eventId.startsWith(QLatin1String("local:")))
        return false;
    return event->sender == m_selfUserId || canRedactOthers;
}

void TimelineModel::redactEvent(const QString &eventId, const QString &reason)
{
    if (!m_client || m_roomId.isEmpty() || eventId.isEmpty())
        return;
    // m_roomId, not the real room: in a thread this is the composite, which the
    // client decomposes to reach the thread timeline holding the event.
    m_client->redactEvent(MatrixClient::isContextTimelineId(m_roomId)
                              ? m_realRoomId : m_roomId,
                          eventId, reason);
}

void TimelineModel::toggleReaction(const QString &eventId, const QString &key)
{
    if (!m_client || m_roomId.isEmpty() || eventId.isEmpty() || key.isEmpty())
        return;
    m_client->toggleReaction(MatrixClient::isContextTimelineId(m_roomId)
                                 ? m_realRoomId : m_roomId,
                             eventId, key);
}

bool TimelineModel::canEditEvent(const QString &eventId) const
{
    const auto *event = eventForId(eventId);
    // Own messages only (canRedactEvent without the moderator grant), and
    // never one we cannot read: its body is the "unable to decrypt"
    // placeholder, and an edit would send that text as the new content.
    return canRedactEvent(eventId) && event
        && event->type == TimelineEvent::TextMessage
        && event->status == TimelineEvent::Sent
        && !event->undecryptable;
}

QVariantList TimelineModel::readerRows() const
{
    QVariantList out;
    for (int row = 0; row < m_events.size(); ++row) {
        const TimelineEvent &event = m_events.at(row);
        if (event.isVirtual())
            continue;
        switch (event.type) {
        case TimelineEvent::DateDivider:
        case TimelineEvent::ReadMarker:
        case TimelineEvent::TimelineStart:
        case TimelineEvent::StateChange:
        case TimelineEvent::CallEvent:
            continue;
        default:
            break;
        }
        const QModelIndex idx = index(row);
        const QString body = data(idx, BodyRole).toString();
        const QString formatted = data(idx, FormattedBodyRole).toString();
        if (body.isEmpty() && formatted.isEmpty())
            continue;
        out.append(QVariantMap{
            { QStringLiteral("eventId"), event.eventId },
            { QStringLiteral("sender"),
              data(idx, SenderDisplayNameRole).toString() },
            { QStringLiteral("timestampMs"),
              event.timestamp.toMSecsSinceEpoch() },
            { QStringLiteral("body"), body },
            { QStringLiteral("formattedBody"), formatted },
            { QStringLiteral("edited"), event.edited },
            { QStringLiteral("redacted"), event.redacted },
            { QStringLiteral("type"), static_cast<int>(event.type) },
            { QStringLiteral("permalink"), messagePermalink(event.eventId) },
        });
    }
    return out;
}

QVariantMap TimelineModel::messageDetails(const QString &eventId) const
{
    const auto *event = eventForId(eventId);
    if (!event || event->isVirtual() || event->type == TimelineEvent::StateChange)
        return {};

    QString type;
    switch (event->type) {
    case TimelineEvent::TextMessage: type = QStringLiteral("m.room.message (text)"); break;
    case TimelineEvent::Emote:       type = QStringLiteral("m.room.message (emote)"); break;
    case TimelineEvent::Notice:      type = QStringLiteral("m.room.message (notice)"); break;
    case TimelineEvent::Image:       type = QStringLiteral("m.room.message (image)"); break;
    case TimelineEvent::File:        type = QStringLiteral("m.room.message (file)"); break;
    case TimelineEvent::Video:       type = QStringLiteral("m.room.message (video)"); break;
    case TimelineEvent::Audio:       type = QStringLiteral("m.room.message (audio)"); break;
    case TimelineEvent::Sticker:     type = QStringLiteral("m.sticker"); break;
    case TimelineEvent::Poll:        type = QStringLiteral("m.poll.start"); break;
    case TimelineEvent::Unknown:     type = tr("Unknown message"); break;
    default:                         return {};
    }

    QString delivery;
    if (event->isLocalEcho)
        delivery = tr("Local echo");
    else if (event->status == TimelineEvent::Sending)
        delivery = tr("Sending");
    else if (event->status == TimelineEvent::Failed)
        delivery = tr("Failed");
    else
        delivery = tr("Sent");

    QString encryption = tr("Not encrypted");
    QString decryption = tr("Not applicable");
    if (event->isEncrypted) {
        encryption = tr("Encrypted");
        if (event->undecryptable)
            decryption = tr("Unable to decrypt");
        else if (event->isDecrypted)
            decryption = tr("Decrypted");
        else
            decryption = tr("Pending");
    }

    QVariantMap details;
    details.insert(QStringLiteral("senderName"), senderDisplayName(*event));
    details.insert(QStringLiteral("senderId"), event->sender);
    details.insert(QStringLiteral("timestamp"), event->timestamp.toString(Qt::ISODate));
    details.insert(QStringLiteral("roomId"),
                   event->roomId.contains(QChar(0x1f))
                       ? MatrixClient::threadTimelineRoomId(event->roomId)
                       : event->roomId);
    details.insert(QStringLiteral("eventId"), event->eventId);
    details.insert(QStringLiteral("eventType"), type);
    details.insert(QStringLiteral("edited"), event->edited);
    details.insert(QStringLiteral("delivery"), delivery);
    details.insert(QStringLiteral("encryption"), encryption);
    details.insert(QStringLiteral("decryption"), decryption);
    // Untranslated facts: translated display strings must not drive logic.
    details.insert(QStringLiteral("sent"),
                   !event->isLocalEcho
                       && event->status == TimelineEvent::Sent);
    details.insert(QStringLiteral("isEncrypted"), event->isEncrypted);
    details.insert(QStringLiteral("undecryptable"), event->undecryptable);
    details.insert(QStringLiteral("redacted"), event->redacted);
    details.insert(QStringLiteral("replyTargetId"), event->replyToEventId);
    details.insert(QStringLiteral("threadRootId"), event->threadRootId);
    details.insert(QStringLiteral("isThreadRoot"), event->isThreadRoot);
    details.insert(QStringLiteral("threadReplyCount"), event->threadReplyCount);
    return details;
}

bool TimelineModel::canPaginate() const
{
    if (!m_client || m_roomId.isEmpty()) return false;
    return m_client->canPaginate(m_roomId);
}

bool TimelineModel::paginating() const
{
    if (!m_client || m_roomId.isEmpty()) return false;
    return m_client->paginating(m_roomId);
}

bool TimelineModel::paginationFailed() const
{
    if (!m_client || m_roomId.isEmpty()) return false;
    return m_client->paginationFailed(m_roomId);
}

void TimelineModel::retrySend(int row)
{
    if (!m_client || m_roomId.isEmpty()) return;
    if (row < 0 || row >= m_events.size()) return;
    const auto &e = m_events.at(row);
    if (e.status != TimelineEvent::Failed || e.transactionId.isEmpty())
        return;
    m_client->retryFailedSend(m_roomId, e.transactionId);
}

bool TimelineModel::canCancelSend(int row) const
{
    if (!m_client || m_roomId.isEmpty())
        return false;
    if (row < 0 || row >= m_events.size())
        return false;
    const auto &e = m_events.at(row);
    return m_client->supportsCancelSend() && !e.transactionId.isEmpty()
        && (e.status == TimelineEvent::Sending
            || e.status == TimelineEvent::Failed);
}

void TimelineModel::cancelSend(int row)
{
    if (!canCancelSend(row))
        return;
    m_cancelRequested.insert(m_events.at(row).transactionId);
    m_client->cancelSend(m_roomId, m_events.at(row).transactionId);
}

void TimelineModel::onSendCancelTooLate(const QString &roomId,
                                        const QString &transactionId,
                                        const QString &eventId)
{
    if (roomId != m_realRoomId || !m_cancelRequested.remove(transactionId)
        || eventId.isEmpty())
        return;
    m_tooLateToCancel.insert(eventId);
    const int row = rowForEventId(eventId);
    if (row >= 0)
        Q_EMIT dataChanged(index(row), index(row), { TooLateToCancelRole });
}

void TimelineModel::retryDecryption()
{
    if (!m_client || m_roomId.isEmpty())
        return;
    m_client->retryDecryption(MatrixClient::isContextTimelineId(m_roomId)
                                  ? m_realRoomId : m_roomId);
}

void TimelineModel::forgetRenderedHtml(const QString &eventId)
{
    if (eventId.isEmpty())
        return;
    m_sanitizedHtmlCache.remove(eventId);
    m_messageSegmentsCache.remove(eventId);
    m_htmlMemberDeps.remove(eventId);
}

void TimelineModel::toggleSpoilers(const QString &eventId)
{
    if (eventId.isEmpty())
        return;
    if (!m_spoilersRevealed.remove(eventId))
        m_spoilersRevealed.insert(eventId);
    forgetRenderedHtml(eventId);
    for (int row = 0; row < m_events.size(); ++row) {
        if (m_events.at(row).eventId == eventId) {
            const QModelIndex idx = index(row);
            Q_EMIT dataChanged(idx, idx,
                               { FormattedBodyRole, MessageSegmentsRole });
            break;
        }
    }
}

void TimelineModel::clearRenderedHtml()
{
    m_sanitizedHtmlCache.clear();
    m_messageSegmentsCache.clear();
    m_htmlMemberDeps.clear();
}

void TimelineModel::resetEvents(QList<TimelineEvent> events)
{
    beginResetModel();
    m_events = std::move(events);
    invalidateRowIndex();
    invalidateReceiptIndex();
    clearRenderedHtml();
    rebuildThreadReplyIndex();
    rebuildReplyIndex();
    rebuildSenderProfileIndex();
    forgetImageGridAnnouncements();
    endResetModel();
    Q_EMIT countChanged();
}

void TimelineModel::reload()
{
    cancelPendingReload();
    resetEvents((m_client && !m_roomId.isEmpty())
                    ? m_client->timeline(m_roomId)
                    : QList<TimelineEvent>{});
}

void TimelineModel::noteSenderProfile(const TimelineEvent &event)
{
    if (event.sender.isEmpty())
        return;
    if (!event.senderAvatarUrl.isEmpty())
        m_senderAvatarIndex.insert(event.sender, event.senderAvatarUrl);
    // A carried name equal to the MXID is a backend's "unresolved"
    // (RustSdkMatrixClient::displayNameFor returns the id for an unhydrated
    // member), not a name to remember.
    if (!event.senderDisplayName.isEmpty()
        && event.senderDisplayName != event.sender)
        m_senderNameIndex.insert(event.sender, event.senderDisplayName);
}

void TimelineModel::rebuildSenderProfileIndex()
{
    m_senderAvatarIndex.clear();
    m_senderNameIndex.clear();
    for (const auto &event : std::as_const(m_events))
        noteSenderProfile(event);
}

void TimelineModel::requestEditHistory(const QString &eventId)
{
    if (!m_client || eventId.isEmpty())
        return;
    const QString roomId = realRoomIdForEvent(eventId);
    if (roomId.isEmpty())
        return;
    m_client->requestEditHistory(roomId, eventId);
}

void TimelineModel::requestEventSource(const QString &eventId)
{
    if (!m_client || eventId.isEmpty())
        return;
    const QString roomId = realRoomIdForEvent(eventId);
    if (roomId.isEmpty())
        return;
    m_client->requestEventSource(roomId, eventId);
}

QString TimelineModel::editDiffHtml(const QString &before, const QString &after,
                                    const QString &added, const QString &removed) const
{
    return textdiff::html(before, after, added, removed);
}

QString TimelineModel::renderHtml(const QString &html) const
{
    if (html.isEmpty())
        return {};
    const QString sanitized = MessageHtml::sanitize(
        html,
        [this](const QString &userId) { return mentionNameFor(userId, false); },
        m_selfUserId,
        MessageHtml::MentionStyle{m_mentionAccentColor, m_mentionLinkColor,
                                  m_codeBackgroundColor, m_underlineMentions,
                                  m_quoteBarColor, m_quoteInkColor,
                                  m_spoilerCoverColor},
        false);
    return MessageHtml::resolveInlineImages(
        MessageHtml::markInlineCodeCopies(sanitized),
        m_inlineImageResolver,
        [this](const QString &source) { return inlineImageAspect(source); });
}

QString TimelineModel::sanitizeHtml(const QString &html) const
{
    if (html.isEmpty())
        return {};
    return MessageHtml::sanitize(
        html,
        [this](const QString &userId) { return mentionNameFor(userId, false); },
        m_selfUserId,
        MessageHtml::MentionStyle{m_mentionAccentColor, m_mentionLinkColor,
                                  m_codeBackgroundColor, m_underlineMentions,
                                  m_quoteBarColor, m_quoteInkColor,
                                  m_spoilerCoverColor});
}
