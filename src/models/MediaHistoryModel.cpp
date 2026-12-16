#include "models/MediaHistoryModel.h"

#include "matrix/PresentableName.h"
#include "models/UserLookup.h"

#include <algorithm>
#include <utility>

#include <QDate>
#include <QLocale>
#include <QSet>
#include <QUrl>

namespace {
constexpr int kPageSize = 60;

bool newerFirst(qint64 a, qint64 b) { return a > b; }
}

MediaHistoryModel::MediaHistoryModel(QObject *parent)
    : QAbstractListModel(parent)
{
    m_readDeadline.setSingleShot(true);
    m_readDeadline.setTimerType(Qt::PreciseTimer);
    connect(&m_readDeadline, &QTimer::timeout, this,
            &MediaHistoryModel::checkPageDeadline);
}

void MediaHistoryModel::setClient(MatrixClient *client)
{
    if (m_client == client)
        return;
    if (m_client)
        disconnect(m_client, nullptr, this, nullptr);
    m_client = client;
    retireReads(true);
    forgetRedacted();
    clearAll();
    if (m_client) {
        const quint64 bridge = m_reads.bridge();
        connect(m_client, &MatrixClient::mediaHistoryPage, this,
                [this, bridge](quint64 opId, const QString &roomId,
                               const QVariantList &entries, qint64 scanned,
                               qint64 scannedTotal, qint64 undecryptable,
                               bool complete, bool encryptedRoom) {
                    if (bridge == m_reads.bridge())
                        onPage(opId, roomId, entries, scanned, scannedTotal,
                               undecryptable, complete, encryptedRoom);
                });
        connect(m_client, &MatrixClient::mediaHistoryFailed, this,
                [this, bridge](quint64 opId, const QString &roomId,
                               const QString &message) {
                    if (bridge == m_reads.bridge())
                        onFailed(opId, roomId, message);
                });
        connect(m_client, &MatrixClient::eventRedacted, this,
                [this, bridge](const QString &roomId, const QString &eventId) {
                    if (bridge == m_reads.bridge())
                        onRedacted(roomId, eventId);
                });
        // A completed walk predates any event appended after it, so an
        // undecryptable arrival must join the count the strip shows.
        connect(m_client, &MatrixClient::eventAppended, this,
                [this, bridge](const QString &roomId, const TimelineEvent &event) {
                    if (bridge != m_reads.bridge() || roomId != m_roomId
                        || !m_complete || !event.undecryptable || event.redacted
                        || event.eventId.isEmpty()
                        || m_countedLateUtd.contains(event.eventId))
                        return;
                    m_countedLateUtd.insert(event.eventId);
                    ++m_undecryptable;
                    Q_EMIT countsChanged();
                });
        connect(m_client, &MatrixClient::eventDecrypted, this,
                [this, bridge](const QString &roomId, const TimelineEvent &event) {
                    if (bridge != m_reads.bridge() || roomId != m_roomId
                        || !m_countedLateUtd.remove(event.eventId))
                        return;
                    if (m_undecryptable > 0)
                        --m_undecryptable;
                    Q_EMIT countsChanged();
                });
        connect(m_client, &MatrixClient::loggedOut, this,
                [this, bridge] {
                    if (bridge != m_reads.bridge())
                        return;
                    m_roomId.clear();
                    retireReads(false);
                    forgetRedacted();
                    clearAll();
                    Q_EMIT roomIdChanged();
                    Q_EMIT availableChanged();
                });
        connect(m_client, &MatrixClient::loginSucceeded, this,
                [this, bridge] {
                    if (bridge == m_reads.bridge())
                        Q_EMIT availableChanged();
                });
        connect(m_client, &MatrixClient::membersChanged, this,
                [this, bridge](const QString &roomId) {
                    if (bridge != m_reads.bridge() || roomId != m_roomId)
                        return;
                    ++m_sendersRevision;
                    if (!m_shown.isEmpty())
                        Q_EMIT dataChanged(index(0), index(rowCount() - 1),
                                           {SenderRole});
                    Q_EMIT sendersChanged();
                });
    }
    Q_EMIT availableChanged();
}

bool MediaHistoryModel::available() const
{
    return m_client && m_client->supportsMediaHistory();
}

void MediaHistoryModel::retranslate()
{
    if (m_shown.isEmpty())
        return;
    Q_EMIT dataChanged(index(0), index(int(m_shown.size()) - 1), { DateGroupRole });
}

int MediaHistoryModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : int(m_shown.size());
}

QHash<int, QByteArray> MediaHistoryModel::roleNames() const
{
    return {
        { EventIdRole, "eventId" },
        { SenderRole, "sender" },
        { TimestampMsRole, "timestampMs" },
        { KindRole, "kind" },
        { BodyRole, "body" },
        { FilenameRole, "filename" },
        { MimetypeRole, "mimetype" },
        { SizeRole, "size" },
        // Not "width"/"height": a delegate's required property of that name
        // would be its own Item geometry, so the tile could never read them.
        { WidthRole, "mediaWidth" },
        { HeightRole, "mediaHeight" },
        { DurationMsRole, "durationMs" },
        { MxcRole, "mxc" },
        { ThumbnailMxcRole, "thumbnailMxc" },
        { MediaKeyRole, "mediaKey" },
        { EncryptedRole, "encrypted" },
        { UrlRole, "url" },
        { HostRole, "host" },
        { DateGroupRole, "dateGroup" },
        { SpoilerRole, "spoiler" },
    };
}

QVariant MediaHistoryModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_shown.size())
        return {};
    const Entry &e = m_all.at(m_shown.at(index.row()));
    switch (role) {
    case EventIdRole: return e.eventId;
    case SenderRole: return senderName(e.sender);
    case TimestampMsRole: return e.timestampMs;
    case KindRole: return e.kind;
    case BodyRole: return e.body;
    case FilenameRole: return e.filename;
    case MimetypeRole: return e.mimetype;
    case SizeRole: return e.size;
    case WidthRole: return e.width;
    case HeightRole: return e.height;
    case DurationMsRole: return e.durationMs;
    case MxcRole: return e.mxc;
    case ThumbnailMxcRole: return e.thumbnailMxc;
    case MediaKeyRole: return e.mediaKey;
    case EncryptedRole: return e.encrypted;
    case UrlRole: return e.url;
    case HostRole: return e.host;
    case SpoilerRole: return e.spoiler;
    case DateGroupRole: {
        const QDateTime when =
            QDateTime::fromMSecsSinceEpoch(e.timestampMs).toLocalTime();
        const QDate day = when.date();
        const QDate today = QDate::currentDate();
        if (day == today)
            return tr("Today");
        if (day == today.addDays(-1))
            return tr("Yesterday");
        if (day > today.addDays(-7))
            return tr("This week");
        if (day.year() == today.year() && day.month() == today.month())
            return tr("This month");
        return QLocale().toString(day, QStringLiteral("MMMM yyyy"));
    }
    default: return {};
    }
}

void MediaHistoryModel::setRoomId(const QString &roomId)
{
    if (m_roomId == roomId)
        return;
    m_roomId = roomId;
    retireReads(false);
    clearAll();
    Q_EMIT roomIdChanged();
}

void MediaHistoryModel::setCategory(const QString &category)
{
    if (m_category == category)
        return;
    m_category = category;
    m_fillPages = 0;
    rebuild();
    Q_EMIT filtersChanged();
}

void MediaHistoryModel::setSenderFilter(const QString &sender)
{
    if (m_sender == sender)
        return;
    m_sender = sender;
    m_fillPages = 0;
    rebuild();
    Q_EMIT filtersChanged();
}

void MediaHistoryModel::setQuery(const QString &query)
{
    if (m_query == query)
        return;
    m_query = query;
    m_fillPages = 0;
    rebuild();
    Q_EMIT filtersChanged();
}

void MediaHistoryModel::setFromDate(const QDateTime &from)
{
    if (m_from == from)
        return;
    m_from = from;
    m_fillPages = 0;
    rebuild();
    Q_EMIT filtersChanged();
}

void MediaHistoryModel::setToDate(const QDateTime &to)
{
    if (m_to == to)
        return;
    m_to = to;
    m_fillPages = 0;
    rebuild();
    Q_EMIT filtersChanged();
}

qint64 MediaHistoryModel::fromBoundMs() const
{
    if (!m_from.isValid())
        return -1;
    return m_from.toLocalTime().date().startOfDay().toMSecsSinceEpoch();
}

qint64 MediaHistoryModel::toBoundMs() const
{
    if (!m_to.isValid())
        return -1;
    return m_to.toLocalTime().date().endOfDay().toMSecsSinceEpoch();
}

bool MediaHistoryModel::setDateRange(const QString &from, const QString &to)
{
    const auto parse = [](const QString &text, QDateTime *out) {
        const QString trimmed = text.trimmed();
        if (trimmed.isEmpty()) {
            *out = QDateTime();
            return true;
        }
        const QDate date = QDate::fromString(trimmed, QStringLiteral("yyyy-MM-dd"));
        if (!date.isValid())
            return false;
        *out = date.startOfDay();
        return true;
    };
    QDateTime f;
    QDateTime t;
    if (!parse(from, &f) || !parse(to, &t))
        return false;
    if (f.isValid() && t.isValid() && f.date() > t.date())
        return false;
    if (m_from == f && m_to == t)
        return true;
    m_from = f;
    m_to = t;
    m_fillPages = 0;
    rebuild();
    Q_EMIT filtersChanged();
    return true;
}

void MediaHistoryModel::loadMore()
{
    if (!available() || m_roomId.isEmpty() || m_complete)
        return;
    if (m_pendingOp != 0) {
        const matrix::pending::State tracked = m_reads.stateOf(m_pendingOp);
        if (tracked == matrix::pending::State::Tentative
            || tracked == matrix::pending::State::Pending
            || tracked == matrix::pending::State::CancelRequested)
            return;
        // The replacement takes over only once the backend accepts it: a
        // refused retry keeps this ticket so another retry repeats the page.
        const quint64 replay = m_pendingOp;
        m_readDeadline.stop();
        if (!startPage(m_restartNext, replay))
            return;
        m_reads.supersedeRead(replay);
        return;
    }
    m_lastError.clear();
    startPage(m_restartNext);
}

bool MediaHistoryModel::startPage(bool restart, quint64 replayOp)
{
    const quint64 op = m_client->requestMediaHistoryPage(
        m_roomId, kPageSize, restart, replayOp);
    if (op == 0)
        return false;
    const matrix::pending::Timing timing{ matrix::pending::Timing::Mode::Read,
                                          m_readDeadlineMs };
    const matrix::operations::Context context{
        QStringLiteral("media_history"), m_roomId
    };
    const matrix::pending::Admission admission =
        m_reads.begin(op, m_lifecycle, timing, context);
    if (admission != matrix::pending::Admission::Accepted
        || !m_reads.accept(op)) {
        if (admission == matrix::pending::Admission::Accepted)
            m_reads.refuse(op);
        return false;
    }
    m_pendingOp = op;
    m_restartNext = false;
    m_noAnswer = false;
    m_lastError.clear();
    m_readDeadline.start(m_readDeadlineMs + 1);
    Q_EMIT stateChanged();
    return true;
}

void MediaHistoryModel::checkPageDeadline()
{
    const QList<matrix::pending::Expired> expired = m_reads.expire();
    for (const auto &entry : expired) {
        if (entry.opId != m_pendingOp)
            continue;
        m_noAnswer = true;
        m_walking = false;
        Q_EMIT stateChanged();
    }
}

void MediaHistoryModel::retireReads(bool newBridge)
{
    m_readDeadline.stop();
    if (newBridge) {
        m_reads.retireBridge();
        m_lifecycle = 1;
    } else {
        m_reads.retireLifecycle(m_lifecycle);
        ++m_lifecycle;
    }
    m_pendingOp = 0;
    m_noAnswer = false;
}

void MediaHistoryModel::setReadDeadlineMs(int ms)
{
    const int next = ms > 0 ? ms : int(matrix::pending::kReadDefaultMs);
    if (m_readDeadlineMs == next)
        return;
    m_readDeadlineMs = next;
    Q_EMIT stateChanged();
}

void MediaHistoryModel::loadAll()
{
    if (!available() || m_roomId.isEmpty() || m_complete)
        return;
    m_walking = true;
    m_walkPages = 0;
    m_fillPages = 0;
    if (!loading()) {
        loadMore();
        if (m_pendingOp == 0)
            m_walking = false;
    }
    Q_EMIT stateChanged();
}

void MediaHistoryModel::cancelWalk()
{
    if (!m_walking)
        return;
    m_walking = false;
    Q_EMIT stateChanged();
}

void MediaHistoryModel::fillViewport()
{
    if (m_fillPages >= kMaxFillPages || m_walking || m_pendingOp != 0
        || m_complete || !available() || m_roomId.isEmpty())
        return;
    ++m_fillPages;
    loadMore();
}

void MediaHistoryModel::reload()
{
    if (!available() || m_roomId.isEmpty())
        return;
    clearAll();
    startPage(true);
}

QVariantMap MediaHistoryModel::entryAt(int row) const
{
    if (row < 0 || row >= m_shown.size())
        return {};
    const Entry &e = m_all.at(m_shown.at(row));
    return QVariantMap{
        { QStringLiteral("eventId"), e.eventId },
        { QStringLiteral("sender"), e.sender },
        { QStringLiteral("timestampMs"), e.timestampMs },
        { QStringLiteral("kind"), e.kind },
        { QStringLiteral("body"), e.body },
        { QStringLiteral("filename"), e.filename },
        { QStringLiteral("mimetype"), e.mimetype },
        { QStringLiteral("size"), e.size },
        { QStringLiteral("mxc"), e.mxc },
        { QStringLiteral("thumbnailMxc"), e.thumbnailMxc },
        { QStringLiteral("mediaKey"), e.mediaKey },
        { QStringLiteral("encrypted"), e.encrypted },
        { QStringLiteral("url"), e.url },
        { QStringLiteral("host"), e.host },
        { QStringLiteral("spoiler"), e.spoiler },
    };
}

QString MediaHistoryModel::senderName(const QString &userId) const
{
    const QString name = m_client
        ? matrix::presentable_name::withoutDirectionalControls(
              m_client->displayNameFor(m_roomId, userId))
        : QString();
    return name.isEmpty() || name == userId
        ? matrix::user_lookup::localpartOrUserId(userId)
        : name;
}

QVariantList MediaHistoryModel::imageEntries() const
{
    QVariantList out;
    for (int row = 0; row < m_shown.size(); ++row) {
        const Entry &e = m_all.at(m_shown.at(row));
        if (e.kind != QLatin1String("image") || e.mediaKey.isEmpty())
            continue;
        QVariantMap entry;
        entry.insert(QStringLiteral("row"), row);
        entry.insert(QStringLiteral("mediaKey"), e.mediaKey);
        entry.insert(QStringLiteral("filename"),
                     e.filename.isEmpty() ? e.body : e.filename);
        entry.insert(QStringLiteral("eventId"), e.eventId);
        entry.insert(QStringLiteral("spoiler"), e.spoiler);
        entry.insert(QStringLiteral("sender"), senderName(e.sender));
        entry.insert(QStringLiteral("senderId"), e.sender);
        entry.insert(QStringLiteral("timestamp"),
                     QDateTime::fromMSecsSinceEpoch(e.timestampMs));
        entry.insert(QStringLiteral("mime"), e.mimetype);
        // No HTTP fallback: this walk exists only on the Rust backend, where
        // bytes go through the authenticated media bridge. Never synthesise an
        // unauthenticated URL here.
        entry.insert(QStringLiteral("httpUrl"), QUrl{});
        entry.insert(QStringLiteral("isImage"), true);
        entry.insert(QStringLiteral("isVideo"), false);
        entry.insert(QStringLiteral("isVisual"), true);
        entry.insert(QStringLiteral("thumbAvailable"), !e.thumbnailMxc.isEmpty());
        entry.insert(QStringLiteral("size"), e.size);
        out.append(entry);
    }
    return out;
}

int MediaHistoryModel::imageIndexForRow(int row) const
{
    if (row < 0 || row >= m_shown.size())
        return -1;
    int index = 0;
    for (int r = 0; r < m_shown.size(); ++r) {
        const Entry &e = m_all.at(m_shown.at(r));
        if (e.kind != QLatin1String("image") || e.mediaKey.isEmpty()) {
            if (r == row)
                return -1;
            continue;
        }
        if (r == row)
            return index;
        ++index;
    }
    return -1;
}

QStringList MediaHistoryModel::knownSenders() const
{
    QStringList out;
    QSet<QString> seen;
    for (const Entry &e : m_all) {
        if (e.sender.isEmpty() || seen.contains(e.sender))
            continue;
        seen.insert(e.sender);
        out.append(e.sender);
    }
    out.sort(Qt::CaseInsensitive);
    return out;
}

void MediaHistoryModel::onPage(quint64 opId, const QString &roomId,
                               const QVariantList &entries, qint64 scanned,
                               qint64 scannedTotal, qint64 undecryptable,
                               bool complete, bool encryptedRoom)
{
    Q_UNUSED(scanned);
    if (roomId != m_roomId)
        return;
    if (opId != 0 || m_pendingOp != 0) {
        const auto settled = m_reads.settle(
            m_reads.bridge(), opId, m_lifecycle, matrix::operations::Outcome::Succeeded);
        if (settled.verdict != matrix::pending::Settlement::Won
            && settled.verdict != matrix::pending::Settlement::Late)
            return;
        if (settled.context.roomId != m_roomId)
            return;
    }
    m_readDeadline.stop();
    if (opId == m_pendingOp)
        m_pendingOp = 0;
    m_noAnswer = false;
    m_scannedTotal = scannedTotal;
    m_undecryptable = undecryptable;
    if (complete)
        m_countedLateUtd.clear();
    m_complete = complete;
    m_encryptedRoom = encryptedRoom;

    QVector<Entry> added;
    added.reserve(entries.size());
    for (const QVariant &value : entries) {
        const QVariantMap row = value.toMap();
        Entry e;
        e.eventId = row.value(QStringLiteral("eventId")).toString();
        e.kind = row.value(QStringLiteral("kind")).toString();
        e.url = row.value(QStringLiteral("url")).toString();
        const QString identity = e.eventId + QChar(0x1F) + e.url;
        if (e.eventId.isEmpty() || m_redactedIds.contains(e.eventId)
            || m_seen.contains(identity))
            continue;
        m_seen.insert(identity);
        e.sender = row.value(QStringLiteral("sender")).toString();
        e.timestampMs = row.value(QStringLiteral("timestampMs")).toLongLong();
        e.body = row.value(QStringLiteral("body")).toString();
        e.filename = row.value(QStringLiteral("filename")).toString();
        e.mimetype = row.value(QStringLiteral("mimetype")).toString();
        e.size = row.value(QStringLiteral("size")).toLongLong();
        e.width = row.value(QStringLiteral("width")).toInt();
        e.height = row.value(QStringLiteral("height")).toInt();
        e.durationMs = row.value(QStringLiteral("durationMs")).toLongLong();
        e.mxc = row.value(QStringLiteral("mxc")).toString();
        e.thumbnailMxc = row.value(QStringLiteral("thumbnailMxc")).toString();
        e.mediaKey = row.value(QStringLiteral("mediaKey")).toString();
        e.encrypted = row.value(QStringLiteral("encrypted")).toBool();
        e.host = row.value(QStringLiteral("host")).toString();
        e.gif = row.value(QStringLiteral("gif")).toBool();
        e.spoiler = row.value(QStringLiteral("spoiler")).toBool();
        added.append(e);
    }

    const auto identityOf = [](const Entry &e) {
        return e.eventId + QChar(0x1F) + e.url;
    };
    QStringList oldIds;
    oldIds.reserve(m_shown.size());
    for (int idx : std::as_const(m_shown))
        oldIds.append(identityOf(m_all.at(idx)));

    if (!added.isEmpty()) {
        m_all.append(added);
        std::stable_sort(m_all.begin(), m_all.end(),
                         [](const Entry &a, const Entry &b) {
                             return newerFirst(a.timestampMs, b.timestampMs);
                         });
    }
    {
        QVector<int> next;
        next.reserve(m_all.size());
        for (int i = 0; i < m_all.size(); ++i) {
            if (matches(m_all.at(i)))
                next.append(i);
        }
        bool prefix = next.size() >= oldIds.size();
        for (int i = 0; prefix && i < oldIds.size(); ++i)
            prefix = identityOf(m_all.at(next.at(i))) == oldIds.at(i);
        if (prefix) {
            if (next.size() > oldIds.size()) {
                beginInsertRows(QModelIndex(), int(oldIds.size()),
                                int(next.size()) - 1);
                m_shown = next;
                endInsertRows();
            } else {
                m_shown = next;
            }
            Q_EMIT countsChanged();
        } else {
            beginResetModel();
            m_shown = next;
            endResetModel();
            Q_EMIT countsChanged();
        }
    }
    if (m_walking) {
        if (m_complete || ++m_walkPages >= kMaxWalkPages) {
            m_walking = false;
        } else {
            loadMore();
            if (m_pendingOp == 0)
                m_walking = false;
        }
    }
    Q_EMIT stateChanged();
    Q_EMIT countsChanged();
    pruneRedacted();
}

void MediaHistoryModel::onRedacted(const QString &roomId,
                                   const QString &eventId)
{
    if (eventId.isEmpty())
        return;
    rememberRedacted(eventId);
    if (roomId != m_roomId)
        return;

    const bool uncountedLate = m_countedLateUtd.remove(eventId) > 0;
    if (uncountedLate && m_undecryptable > 0)
        --m_undecryptable;
    bool changed = false;
    for (int row = int(m_shown.size()) - 1; row >= 0; --row) {
        if (m_all.at(m_shown.at(row)).eventId != eventId)
            continue;
        beginRemoveRows(QModelIndex(), row, row);
        m_shown.removeAt(row);
        endRemoveRows();
        changed = true;
    }

    QVector<int> remap(m_all.size(), -1);
    QVector<Entry> kept;
    kept.reserve(m_all.size());
    for (int i = 0; i < m_all.size(); ++i) {
        if (m_all.at(i).eventId == eventId) {
            m_seen.remove(eventId + QChar(0x1F) + m_all.at(i).url);
            continue;
        }
        remap[i] = int(kept.size());
        kept.append(m_all.at(i));
    }
    if (kept.size() != m_all.size())
        changed = true;
    m_all = std::move(kept);
    for (int i = 0; i < m_shown.size(); ++i)
        m_shown[i] = remap.at(m_shown.at(i));
    if (!changed) {
        if (uncountedLate)
            Q_EMIT countsChanged();
        return;
    }
    Q_EMIT countsChanged();
    Q_EMIT sendersChanged();
}

void MediaHistoryModel::rememberRedacted(const QString &eventId)
{
    if (eventId.isEmpty() || m_redactedIds.contains(eventId))
        return;
    m_redactedIds.insert(eventId);
    m_redactedOrder.append(eventId);
    if (m_pendingOp == 0)
        pruneRedacted();
}

void MediaHistoryModel::pruneRedacted()
{
    while (m_redactedOrder.size() > kMaxRedactedIds)
        m_redactedIds.remove(m_redactedOrder.takeFirst());
}

void MediaHistoryModel::forgetRedacted()
{
    m_redactedIds.clear();
    m_redactedOrder.clear();
}

void MediaHistoryModel::onFailed(quint64 opId, const QString &roomId,
                                 const QString &message)
{
    if (roomId != m_roomId)
        return;
    if (opId != 0 || m_pendingOp != 0) {
        const auto settled = m_reads.settle(
            m_reads.bridge(), opId, m_lifecycle, matrix::operations::Outcome::Failed);
        if (settled.verdict != matrix::pending::Settlement::Won
            && settled.verdict != matrix::pending::Settlement::Late)
            return;
        if (settled.context.roomId != m_roomId)
            return;
    }
    m_readDeadline.stop();
    if (opId == m_pendingOp)
        m_pendingOp = 0;
    m_noAnswer = false;
    m_lastError = message;
    m_walking = false;
    pruneRedacted();
    Q_EMIT stateChanged();
}

bool MediaHistoryModel::matches(const Entry &e) const
{
    if (!m_category.isEmpty()) {
        if (m_category == QLatin1String("media")) {
            if (e.kind != QLatin1String("image")
                && e.kind != QLatin1String("video"))
                return false;
        } else if (m_category == QLatin1String("audio")) {
            if (e.kind != QLatin1String("audio")
                && e.kind != QLatin1String("voice"))
                return false;
        } else if (m_category == QLatin1String("gif")) {
            if (!e.gif)
                return false;
        } else if (e.kind != m_category) {
            return false;
        }
    }
    if (!m_sender.isEmpty() && e.sender != m_sender)
        return false;
    if (m_from.isValid() && e.timestampMs < fromBoundMs())
        return false;
    if (m_to.isValid() && e.timestampMs > toBoundMs())
        return false;
    if (!m_query.isEmpty()) {
        const Qt::CaseSensitivity ci = Qt::CaseInsensitive;
        if (!e.filename.contains(m_query, ci) && !e.body.contains(m_query, ci)
            && !e.sender.contains(m_query, ci) && !e.url.contains(m_query, ci)
            && !e.host.contains(m_query, ci)
            && !e.mimetype.contains(m_query, ci))
            return false;
    }
    return true;
}

void MediaHistoryModel::rebuild()
{
    QVector<int> shown;
    shown.reserve(m_all.size());
    for (int i = 0; i < m_all.size(); ++i) {
        if (matches(m_all.at(i)))
            shown.append(i);
    }
    if (shown != m_shown) {
        beginResetModel();
        m_shown = shown;
        endResetModel();
    }
    Q_EMIT countsChanged();
}

void MediaHistoryModel::clearAll()
{
    m_readDeadline.stop();
    if (m_pendingOp != 0) {
        m_reads.supersedeRead(m_pendingOp);
        m_pendingOp = 0;
    }
    m_noAnswer = false;
    beginResetModel();
    m_all.clear();
    m_shown.clear();
    m_seen.clear();
    endResetModel();
    pruneRedacted();
    m_restartNext = true;
    m_complete = false;
    m_walking = false;
    m_walkPages = 0;
    m_fillPages = 0;
    m_encryptedRoom = false;
    m_scannedTotal = 0;
    m_undecryptable = 0;
    m_countedLateUtd.clear();
    m_lastError.clear();
    Q_EMIT stateChanged();
    Q_EMIT countsChanged();
}
