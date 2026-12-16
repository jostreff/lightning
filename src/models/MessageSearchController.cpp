#include "models/MessageSearchController.h"

#include "app/SettingsManager.h"
#include "matrix/MatrixClient.h"
#include "profile/UserProfileResolver.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLoggingCategory>
#include <QRegularExpression>
#include <QSaveFile>
#include <QUrl>

#include <algorithm>
#include <utility>

Q_LOGGING_CATEGORY(lcIndexAll, "lightning.search.indexall")

namespace {
constexpr int kDebounceMs = 400;
constexpr int kPageSize = 25;
constexpr int kMaxFilteredPagesPerAction = 4;
constexpr int kMaxSavedViews = 50;
constexpr int kMaxSavedViewQuery = 1000;
constexpr int kMaxBacklinkRows = 500;
// After sync is up, so the start-up sweep and room opens go first.
constexpr int kBackgroundIndexDelayMs = 60 * 1000;

QSet<QString> stringSet(const QVariant &value)
{
    QSet<QString> out;
    const QVariantList values = value.toList();
    for (const QVariant &entry : values) {
        const QString text = entry.toString().trimmed();
        if (!text.isEmpty())
            out.insert(text);
    }
    return out;
}

// Mirrors rust/src/search.rs: only an explicit http(s) target counts as a link.
// The local index keeps the body alone, so formatted_body hrefs are not
// available here.
bool bodyHasLink(const QString &body)
{
    const QStringList words = body.split(
        QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
    for (const QString &word : words) {
        if (word.startsWith(QLatin1String("https://"))
            || word.startsWith(QLatin1String("http://")))
            return true;
    }
    return false;
}

bool validMatrixId(const QString &id, QChar sigil)
{
    return id.size() > 1 && id.size() <= 255 && id.at(0) == sigil
        && !id.contains(QChar(0x1f));
}

// The body text only (the local index does not keep formatted_body).
bool bodyLinksToEvent(const QString &body, const QString &roomId,
                      const QString &eventId)
{
    static const QRegularExpression link(
        QStringLiteral("(?:https?://)?matrix\\.to/#/?([^\\s<>\"'?#]+)"));
    auto it = link.globalMatch(body);
    while (it.hasNext()) {
        const QString fragment = it.next().captured(1);
        const QStringList parts = fragment.split(QLatin1Char('/'));
        if (parts.size() < 2)
            continue;
        for (int split = 1; split < parts.size(); ++split) {
            const QString linkedRoom = QUrl::fromPercentEncoding(
                parts.mid(0, split).join(QLatin1Char('/')).toUtf8());
            // Joined prefixes only grow, so a longer room cannot match later.
            if (linkedRoom.size() > roomId.size())
                break;
            if (linkedRoom != roomId)
                continue;
            QString linkedEvent = QUrl::fromPercentEncoding(
                parts.mid(split).join(QLatin1Char('/')).toUtf8());
            while (!linkedEvent.isEmpty()) {
                if (linkedEvent == eventId)
                    return true;
                const QChar last = linkedEvent.at(linkedEvent.size() - 1);
                if (!QStringLiteral(".,;:!?)]}").contains(last))
                    break;
                linkedEvent.chop(1);
            }
        }
    }
    return false;
}

bool validSavedFilterValue(const QVariant &value)
{
    const int type = value.typeId();
    return type == QMetaType::QString || type == QMetaType::QStringList
        || type == QMetaType::QVariantList || type == QMetaType::Int
        || type == QMetaType::LongLong || type == QMetaType::Double
        || type == QMetaType::Bool;
}

QVariantMap sanitizedSavedFilters(const QVariantMap &filters)
{
    static const QStringList known = {
        QStringLiteral("fromUserIds"), QStringLiteral("mentionUserIds"),
        QStringLiteral("contentTypes"), QStringLiteral("afterDate"),
        QStringLiteral("beforeDate"), QStringLiteral("afterMs"),
        QStringLiteral("beforeMs"), QStringLiteral("pinnedMode"),
        QStringLiteral("pinnedEventIds"),
    };
    QVariantMap out;
    for (auto it = filters.constBegin(); it != filters.constEnd(); ++it) {
        if (!known.contains(it.key()) || !validSavedFilterValue(it.value()))
            continue;
        out.insert(it.key(), it.value());
    }
    return out;
}

QString withoutReplyFallback(const QString &body)
{
    if (!body.startsWith(QLatin1String("> <@"))
        && !body.startsWith(QLatin1String("> * <@")))
        return body;
    QString rest = body;
    for (;;) {
        const int newline = rest.indexOf(u'\n');
        if (newline < 0)
            return body;
        QString line = rest.left(newline);
        if (line.endsWith(u'\r'))
            line.chop(1);
        if (line.isEmpty())
            return rest.mid(newline + 1);
        if (line != QLatin1String(">") && !line.startsWith(QLatin1String("> ")))
            return body;
        rest = rest.mid(newline + 1);
    }
}
}

MessageSearchController::MessageSearchController(QObject *parent)
    : QAbstractListModel(parent)
{
    m_debounce.setSingleShot(true);
    m_debounce.setInterval(kDebounceMs);
    connect(&m_debounce, &QTimer::timeout, this,
            [this] { dispatch(false); });
    m_backgroundIndex.setSingleShot(true);
    m_backgroundIndex.setInterval(kBackgroundIndexDelayMs);
    connect(&m_backgroundIndex, &QTimer::timeout, this,
            &MessageSearchController::startBackgroundIndex);
}

void MessageSearchController::setSettings(SettingsManager *settings)
{
    if (m_settings == settings)
        return;
    if (m_settings)
        disconnect(m_settings, nullptr, this, nullptr);
    m_settings = settings;
    if (!m_settings)
        return;
    connect(m_settings, &SettingsManager::backgroundIndexingChanged, this,
            [this] {
        if (m_settings->backgroundIndexing())
            return;
        m_backgroundIndex.stop();
        // Otherwise the resume on the next sync would carry it on.
        if (indexAllActive())
            pauseIndexAll();
    });
}

bool MessageSearchController::backgroundIndexWanted() const
{
    if (!m_settings || !m_settings->backgroundIndexing() || !m_client)
        return false;
    // The one-time offer answered "no" is this account's explicit refusal.
    const QString userId = m_client->currentUserId();
    return userId.isEmpty()
        || m_settings->indexAllOfferAnswer(userId) != QLatin1String("no");
}

void MessageSearchController::onSyncing()
{
    if (!m_client || !m_client->supportsLocalSearch())
        return;
    trackIndexAllStart(m_client->indexAllRooms(true), true);
    if (!m_backgroundIndexSpent && backgroundIndexWanted()
        && !m_backgroundIndex.isActive())
        m_backgroundIndex.start();
}

void MessageSearchController::startBackgroundIndex()
{
    if (m_backgroundIndexSpent || !m_client || !backgroundIndexWanted()
        || !m_client->supportsLocalSearch())
        return;
    m_backgroundIndexSpent = true;
    if (!indexAllActive())
        trackIndexAllStart(m_client->indexAllRoomsInBackground(), true);
}

namespace {
constexpr const char *kIgnoredUsersProperty = "lightningIgnoredUsers";
constexpr const char *kIgnoredAskOpProperty = "lightningIgnoredAskOp";
constexpr const char *kIgnoredStaleOpProperty = "lightningIgnoredStaleOp";
constexpr const char *kIgnoredFloorProperty = "lightningIgnoredFloorOp";

bool hasIgnoredUsers(const QObject *o)
{
    return !o->property(kIgnoredUsersProperty).toStringList().isEmpty();
}

bool isIgnoredSender(const QObject *o, const QString &sender)
{
    return !sender.isEmpty()
        && o->property(kIgnoredUsersProperty).toStringList().contains(sender);
}
}

void MessageSearchController::setClient(MatrixClient *client)
{
    if (m_client == client)
        return;
    if (m_client)
        disconnect(m_client, nullptr, this, nullptr);
    m_client = client;
    m_deepRoom.clear();
    m_coverageOp = 0;
    m_roomCoverage.clear();
    m_sweepOp = 0;
    m_deepOp = 0;
    m_failedRoom.clear();
    m_indexAllJobOp = 0;
    m_indexAllStartOp = 0;
    m_indexAllStatusOp = 0;
    resetIndexStatus();
    Q_EMIT roomCoverageChanged();
    Q_EMIT indexingChanged();
    m_backgroundIndex.stop();
    m_backgroundIndexSpent = false;
    m_backlinkOps.clear();
    m_backlinkPending = 0;
    m_backlinkAnyOk = false;
    m_backlinkRaw.clear();
    m_backlinkRoomId.clear();
    m_backlinkEventId.clear();
    m_backlinkState = QStringLiteral("idle");
    m_backlinks.clear();
    m_backlinksTruncated = false;
    Q_EMIT backlinksChanged();
    forgetRedacted();
    clear();
    if (!m_client) {
        Q_EMIT stateChanged();
        return;
    }
    connect(m_client, &MatrixClient::messageSearchFinished, this,
            &MessageSearchController::onSearchFinished);
    connect(m_client, &MatrixClient::eventRedacted, this,
            [this](const QString &, const QString &eventId) {
                onRedacted(eventId);
            });
    connect(m_client, &MatrixClient::membersChanged, this, [this] {
        if (!m_rows.isEmpty())
            Q_EMIT dataChanged(index(0), index(m_rows.size() - 1),
                               { SenderDisplayNameRole });
    });
    connect(m_client, &MatrixClient::roomsChanged, this,
            [this] { pruneDepartedRows(); });
    connect(m_client, &MatrixClient::initialSyncDoneChanged, this,
            [this] { pruneDepartedRows(); });
    connect(m_client, &MatrixClient::roomMembershipLost, this,
            [this](const QString &, const QString &, const QString &) {
                pruneDepartedRows();
            });
    connect(m_client, &MatrixClient::localSearchFinished, this,
            &MessageSearchController::onLocalSearchFinished);
    connect(m_client, &MatrixClient::eventRedacted, this,
            [this](const QString &roomId, const QString &eventId) {
        if (m_backlinkRoomId == roomId && m_backlinkEventId == eventId) {
            clearBacklinks();
            return;
        }
        bool removed = false;
        for (int i = m_backlinks.size() - 1; i >= 0; --i) {
            const QVariantMap row = m_backlinks.at(i).toMap();
            if (row.value(QStringLiteral("roomId")).toString() != roomId
                || row.value(QStringLiteral("eventId")).toString() != eventId)
                continue;
            m_backlinks.removeAt(i);
            removed = true;
        }
        if (removed) {
            if (m_backlinks.isEmpty())
                m_backlinkState = QStringLiteral("empty");
            Q_EMIT backlinksChanged();
        }
    });
    connect(m_client, &MatrixClient::searchIndexStatsReceived, this,
            [this](quint64 opId, qint64 messages, qint64 rooms) {
        if (opId == 0 || opId != m_statsOp || opId != m_indexStatusOp)
            return;
        if (m_indexedMessages == messages && m_indexedRooms == rooms)
            return;
        m_indexedMessages = messages;
        m_indexedRooms = rooms;
        Q_EMIT indexStatsChanged();
    });
    connect(m_client, &MatrixClient::searchIndexStatusReceived, this,
            [this](quint64 opId, bool ok, qint64 messages, qint64 rooms,
                   const QString &rebuild, const QString &category) {
        if (opId == 0 || (opId != m_statsOp && opId != m_sweepOp))
            return;
        const bool rebuilding = rebuild == QLatin1String("rebuilding");
        const bool stats = opId == m_statsOp;
        if (!rebuilding) {
            if (stats)
                m_statsOp = 0;
            if (opId == m_sweepOp)
                m_sweepFailed = !ok;
        }
        if (opId != m_indexStatusOp)
            return;
        Q_UNUSED(category);
        // A successful sweep updates counts in searchIndexSwept, where growth
        // also triggers a refresh of an active local search.
        if (!rebuilding && (stats || !ok)
            && (m_indexedMessages != messages || m_indexedRooms != rooms)) {
            m_indexedMessages = messages;
            m_indexedRooms = rooms;
            Q_EMIT indexStatsChanged();
        }
        const QString next =
            !rebuild.isEmpty()
                ? rebuild
                : (ok ? QStringLiteral("ready") : QStringLiteral("failed"));
        if (m_indexRebuildState != next) {
            const bool wasUnavailable = m_state == QLatin1String("error")
                || m_indexRebuildState == QLatin1String("rebuilding")
                || m_indexRebuildState == QLatin1String("pending_source")
                || m_indexRebuildState == QLatin1String("failed")
                || m_indexRebuildState == QLatin1String("locked");
            m_indexRebuildState = next;
            Q_EMIT indexRebuildStateChanged();
            if (ok && wasUnavailable && !m_query.trimmed().isEmpty()
                && effectiveSource() == QLatin1String("local"))
                dispatch(false);
        }
    });
    connect(m_client, &MatrixClient::searchIndexSwept, this,
            [this](quint64 op, int, int, qint64 messages, qint64 rooms) {
        if (op != 0 && op == m_sweepOp) {
            m_sweepOp = 0;
            const bool failed = m_sweepFailed;
            m_sweepFailed = false;
            Q_EMIT indexingChanged();
            if (failed)
                return;
        }
        const bool grew = messages > m_indexedMessages;
        m_indexedMessages = messages;
        m_indexedRooms = rooms;
        Q_EMIT indexStatsChanged();
        if (grew && !m_query.trimmed().isEmpty()
            && effectiveSource() == QLatin1String("local")) {
            dispatch(false);
        }
    });
    connect(m_client, &MatrixClient::roomSearchCoverageReceived, this,
            [this](quint64 op, const QString &room, const QVariantMap &coverage) {
        if (!op || op != m_coverageOp || room != m_roomId)
            return;
        m_coverageOp = 0;
        if (coverage != m_roomCoverage) {
            m_roomCoverage = coverage;
            Q_EMIT roomCoverageChanged();
        }
    });
    connect(m_client, &MatrixClient::searchIndexDeepened, this,
            [this](quint64 opId, bool ok, const QString &roomId, int,
                   bool reachedStart, int written, qint64 messages,
                   const QString &category) {
        if (!opId || opId != m_deepOp || roomId != m_deepRoom)
            return;
        m_deepOp = 0;
        m_deepRoom.clear();
        if (roomId == m_roomId)
            refreshRoomCoverage();
        m_failedRoom = !ok && category == QLatin1String("local_storage") ? roomId : QString();
        // A failed walk reports no count, not an empty index.
        if (ok)
            m_indexedMessages = messages;
        Q_EMIT indexingChanged();
        Q_EMIT indexStatsChanged();
        Q_EMIT roomHistoryIndexed(roomId, ok, reachedStart, written);
        if (ok && !m_query.trimmed().isEmpty()
            && effectiveSource() == QLatin1String("local")) {
            dispatch(false);
        }
    });
    connect(m_client, &MatrixClient::searchIndexAllProgress, this,
            &MessageSearchController::onIndexAllProgress);
    connect(m_client, &MatrixClient::connectionStateChanged, this,
            [this](MatrixClient::ConnectionState state) {
        if (state == MatrixClient::Syncing)
            onSyncing();
    });
    setProperty(kIgnoredUsersProperty, QStringList());
    setProperty(kIgnoredAskOpProperty, QVariant());
    setProperty(kIgnoredStaleOpProperty, QVariant());
    connect(m_client, &MatrixClient::ignoredUsersChanged, this,
            [this](const QStringList &users) {
        setProperty(kIgnoredUsersProperty, users);
        const QVariant ask = property(kIgnoredAskOpProperty);
        if (ask.isValid())
            setProperty(kIgnoredStaleOpProperty, ask);
        setProperty(kIgnoredAskOpProperty, QVariant());
    });
    connect(m_client, &MatrixClient::ignoredUsersReceived, this,
            [this](quint64 opId, bool ok, const QStringList &users) {
        const QVariant floor = property(kIgnoredFloorProperty);
        if (opId != 0 && floor.isValid() && opId < floor.toULongLong())
            return;
        const QVariant stale = property(kIgnoredStaleOpProperty);
        if (opId != 0 && stale.isValid() && stale.toULongLong() == opId) {
            setProperty(kIgnoredStaleOpProperty, QVariant());
            return;
        }
        const QVariant ask = property(kIgnoredAskOpProperty);
        if (opId != 0 && ask.isValid() && ask.toULongLong() == opId)
            setProperty(kIgnoredAskOpProperty, QVariant());
        if (ok)
            setProperty(kIgnoredUsersProperty, users);
    });
    // Asked, not only pushed: the SDK's ignore-list subscriber yields on a
    // CHANGE, so a session that resumes with an unchanged list may never push
    // one, and the filter would stay empty until the next change
    // (MASTER-2 L2).
    const auto askIgnoredUsers = [this] {
        if (m_client && m_client->supportsIgnoredUsers()) {
            const quint64 op = m_client->requestIgnoredUsers();
            setProperty(kIgnoredAskOpProperty,
                        op != 0 ? QVariant::fromValue<qulonglong>(op) : QVariant());
            if (op != 0)
                setProperty(kIgnoredFloorProperty, QVariant::fromValue<qulonglong>(op));
        }
    };
    connect(m_client, &MatrixClient::loginSucceeded, this,
            [askIgnoredUsers](const QString &) { askIgnoredUsers(); });
    if (m_client->isLoggedIn())
        askIgnoredUsers();
    // One account's search results must never surface under another's, and
    // neither may its index-all progress or a pending offer.
    connect(m_client, &MatrixClient::loggedOut, this, [this] {
        clear();
        closeSavedSearches();
        clearBacklinks();
        forgetRedacted();
        resetIndexAll();
        resetIndexStatus();
        m_deepRoom.clear();
        m_roomCoverage.clear();
        m_coverageOp = 0;
        Q_EMIT roomCoverageChanged();
        m_backgroundIndex.stop();
        m_backgroundIndexSpent = false;
        if (m_sweepOp != 0 || m_deepOp != 0 || !m_failedRoom.isEmpty()) {
            m_sweepOp = 0;
            m_deepOp = 0;
            m_failedRoom.clear();
            Q_EMIT indexingChanged();
        }
        setProperty(kIgnoredUsersProperty, QStringList());
        setProperty(kIgnoredAskOpProperty, QVariant());
        setProperty(kIgnoredStaleOpProperty, QVariant());
    });
    if (m_indexAllHold != 0)
        m_client->setIndexAllHold(m_indexAllHold);
    Q_EMIT stateChanged();
}

QString MessageSearchController::effectiveSource() const
{
    if (m_source == QLatin1String("local") && m_client
        && m_client->supportsLocalSearch()) {
        return QStringLiteral("local");
    }
    return QStringLiteral("server");
}

bool MessageSearchController::supported() const
{
    if (!m_client)
        return false;
    if (effectiveSource() == QLatin1String("local"))
        return true;
    return m_client->supportsMessageSearch();
}

bool MessageSearchController::localAvailable() const
{
    return m_client && m_client->supportsLocalSearch();
}

bool MessageSearchController::serverAvailable() const
{
    return m_client && m_client->supportsMessageSearch();
}

void MessageSearchController::setSource(const QString &source)
{
    const QString next = source == QLatin1String("server")
        ? QStringLiteral("server") : QStringLiteral("local");
    if (next == m_source)
        return;
    m_source = next;
    invalidatePending();
    clear();
    Q_EMIT sourceChanged();
    Q_EMIT stateChanged();
    if (!m_query.trimmed().isEmpty())
        dispatch(false);
}

void MessageSearchController::resetIndexStatus()
{
    m_statsOp = 0;
    m_indexStatusOp = 0;
    m_sweepFailed = false;
    if (m_indexedMessages != 0 || m_indexedRooms != 0) {
        m_indexedMessages = 0;
        m_indexedRooms = 0;
        Q_EMIT indexStatsChanged();
    }
    if (m_indexRebuildState != QStringLiteral("unknown")) {
        m_indexRebuildState = QStringLiteral("unknown");
        Q_EMIT indexRebuildStateChanged();
    }
}

void MessageSearchController::refreshIndexStats()
{
    if (m_client) {
        const quint64 op = m_client->searchIndexStats();
        if (op != 0) {
            m_statsOp = op;
            m_indexStatusOp = op;
        }
    }
}

void MessageSearchController::refreshRoomCoverage()
{
    if (m_client && !m_roomId.isEmpty() && localAvailable())
        m_coverageOp = m_client->requestRoomSearchCoverage(m_roomId);
}

void MessageSearchController::cancelRoomIndex()
{
    if (m_client && m_deepOp)
        m_client->cancelRoomSearchIndex(m_deepOp);
}

void MessageSearchController::sweepIndex()
{
    if (!m_client || m_sweepOp != 0)
        return;
    const bool was = sweeping();
    m_sweepOp = m_client->sweepSearchIndex();
    m_sweepFailed = false;
    if (m_sweepOp != 0)
        m_indexStatusOp = m_sweepOp;
    if (sweeping() != was)
        Q_EMIT indexingChanged();
}

void MessageSearchController::indexRoomHistory(const QString &roomId)
{
    if (!m_client || roomId.isEmpty() || m_deepOp != 0)
        return;
    m_deepOp = m_client->deepenSearchIndex(roomId);
    if (m_deepOp != 0) {
        m_deepRoom = roomId;
        m_failedRoom.clear();
        Q_EMIT indexingChanged();
    }
    else
        Q_EMIT roomHistoryIndexed(roomId, false, false, 0);
}

bool MessageSearchController::clearIndex()
{
    if (!m_client || !m_client->clearSearchIndex())
        return false;
    m_roomCoverage.clear();
    m_deepRoom.clear();
    m_deepOp = 0;
    m_failedRoom.clear();
    m_coverageOp = 0;
    Q_EMIT roomCoverageChanged();
    Q_EMIT indexingChanged();
    refreshRoomCoverage();
    m_indexedMessages = 0;
    m_indexedRooms = 0;
    Q_EMIT indexStatsChanged();
    m_backgroundIndex.stop();
    m_backgroundIndexSpent = true;
    m_indexAllJobOp = 0;
    m_indexAllStartOp = 0;
    refreshIndexAllStatus();
    if (effectiveSource() == QLatin1String("local"))
        clear();
    return true;
}

bool MessageSearchController::indexAllActive() const
{
    return m_indexAllState == QLatin1String("running")
        || m_indexAllState == QLatin1String("held")
        || m_indexAllState == QLatin1String("backoff");
}

bool MessageSearchController::indexAllResumable() const
{
    return (m_indexAllState == QLatin1String("paused")
            || m_indexAllState == QLatin1String("stopped"))
        && m_indexAllPosition < m_indexAllTotal;
}

void MessageSearchController::indexAllRooms()
{
    if (!m_client || !m_client->supportsLocalSearch())
        return;
    trackIndexAllStart(m_client->indexAllRooms(false), false);
}

void MessageSearchController::pauseIndexAll()
{
    if (m_client)
        m_client->pauseIndexAll();
}

void MessageSearchController::cancelIndexAll()
{
    if (m_client)
        m_client->cancelIndexAll();
}

void MessageSearchController::refreshIndexAllStatus()
{
    if (m_client && m_client->supportsLocalSearch())
        m_indexAllStatusOp = m_client->requestIndexAllStatus();
}

void MessageSearchController::resumeIndexAllIfPending()
{
    if (m_client && m_client->supportsLocalSearch())
        trackIndexAllStart(m_client->indexAllRooms(true), true);
}

void MessageSearchController::trackIndexAllStart(quint64 op, bool mayResume)
{
    if (op == 0)
        return;
    m_indexAllStartOp = op;
    m_indexAllStatusOp = 0;
    if (m_indexAllJobOp == 0 && !indexAllActive()
        && !indexAllResumable() && !mayResume)
        m_indexAllJobOp = op;
}

bool MessageSearchController::acceptsIndexAllEvent(quint64 opId) const
{
    // Zero addresses no job (a control that found nothing to act on).
    if (opId == 0)
        return m_indexAllJobOp == 0;
    return opId == m_indexAllJobOp || opId == m_indexAllStartOp
        || opId == m_indexAllStatusOp;
}

void MessageSearchController::setIndexAllHold(unsigned reason, bool held)
{
    setIndexAllHolds(held ? (m_indexAllHold | reason)
                          : (m_indexAllHold & ~reason));
}

void MessageSearchController::setIndexAllHolds(unsigned bits)
{
    if (bits == m_indexAllHold)
        return;
    m_indexAllHold = bits;
    if (m_client)
        m_client->setIndexAllHold(m_indexAllHold);
}

void MessageSearchController::onIndexAllProgress(quint64 opId,
                                                 const QVariantMap &status)
{
    if (!acceptsIndexAllEvent(opId))
        return;
    const QString state = status.value(QStringLiteral("state")).toString();
    if (state.isEmpty())
        return;
    // A resume reaches us on the job's identity, not on the control it started.
    if (opId != 0 && opId == m_indexAllStartOp) {
        m_indexAllJobOp = opId;
        m_indexAllStartOp = 0;
    }
    if (opId == m_indexAllStatusOp
        || (opId != 0 && opId == m_indexAllJobOp))
        m_indexAllStatusOp = 0;
    const bool wasActive = indexAllActive();
    if (state != m_indexAllState)
        qCInfo(lcIndexAll) << "index-all state=" << state
                           << "position=" << status.value(QStringLiteral("position")).toInt()
                           << "total=" << status.value(QStringLiteral("total")).toInt()
                           << "complete_rooms="
                           << status.value(QStringLiteral("completeRooms")).toInt()
                           << "undecryptable_rooms="
                           << status.value(QStringLiteral("undecryptableRooms")).toInt()
                           << "failed_rooms="
                           << status.value(QStringLiteral("failedRooms")).toInt();
    m_indexAllState = state;
    m_indexAllTotal = status.value(QStringLiteral("total")).toInt();
    m_indexAllPosition = status.value(QStringLiteral("position")).toInt();
    const QString roomId =
        status.value(QStringLiteral("currentRoomId")).toString();
    m_indexAllRoomName = (roomId.isEmpty() || !m_client)
        ? QString() : m_client->roomInfo(roomId).name;
    m_indexAllWritten = status.value(QStringLiteral("written")).toLongLong();
    m_indexAllUndecryptable =
        status.value(QStringLiteral("undecryptable")).toLongLong();
    m_indexAllSkipped = status.value(QStringLiteral("skipped")).toInt();
    m_indexAllFailedRooms = status.value(QStringLiteral("failedRooms")).toInt();
    m_indexAllRetryInMs =
        status.value(QStringLiteral("retryInMs")).toLongLong();
    if (status.contains(QStringLiteral("finishedMs")))
        m_indexAllFinishedMs =
            status.value(QStringLiteral("finishedMs")).toLongLong();
    const qint64 elapsed = status.value(QStringLiteral("elapsedMs")).toLongLong();
    const int left = m_indexAllTotal - m_indexAllPosition;
    m_indexAllEtaMs = (indexAllActive() && m_indexAllPosition > 0 && left > 0
                       && elapsed > 0)
        ? elapsed / m_indexAllPosition * left : -1;

    // Retire this job before observers can start its successor.
    if (!indexAllActive() && !indexAllResumable())
        m_indexAllJobOp = 0;
    if (status.contains(QStringLiteral("messages"))) {
        const qint64 messages =
            status.value(QStringLiteral("messages")).toLongLong();
        const qint64 rooms =
            status.value(QStringLiteral("indexedRooms")).toLongLong();
        if (messages != m_indexedMessages || rooms != m_indexedRooms) {
            m_indexedMessages = messages;
            m_indexedRooms = rooms;
            Q_EMIT indexStatsChanged();
        }
    }
    Q_EMIT indexAllChanged();

    if (wasActive && !indexAllActive())
        refreshIndexStats();

    if (wasActive && !indexAllActive() && !m_query.trimmed().isEmpty()
        && effectiveSource() == QLatin1String("local")) {
        dispatch(false);
    }
}

void MessageSearchController::resetIndexAll()
{
    m_indexAllState = QStringLiteral("idle");
    m_indexAllTotal = 0;
    m_indexAllPosition = 0;
    m_indexAllRoomName.clear();
    m_indexAllWritten = 0;
    m_indexAllUndecryptable = 0;
    m_indexAllSkipped = 0;
    m_indexAllFailedRooms = 0;
    m_indexAllEtaMs = -1;
    m_indexAllRetryInMs = 0;
    m_indexAllFinishedMs = 0;
    m_indexAllJobOp = 0;
    m_indexAllStartOp = 0;
    m_indexAllStatusOp = 0;
    Q_EMIT indexAllChanged();
    m_indexAllOfferUserId.clear();
    setIndexAllOffered(false);
}

void MessageSearchController::setIndexAllOffered(bool offered)
{
    if (m_indexAllOffered == offered)
        return;
    m_indexAllOffered = offered;
    Q_EMIT indexAllOfferChanged();
}

void MessageSearchController::offerIndexAllAfterSignIn(const QString &userId,
                                                       bool interactiveSignIn)
{
    const bool offer = interactiveSignIn && !userId.isEmpty() && m_settings
        && !m_settings->backgroundIndexing()
        && localAvailable() && m_settings->hasSavedAccount(userId)
        && m_settings->indexAllOfferAnswer(userId).isEmpty();
    m_indexAllOfferUserId = offer ? userId : QString();
    setIndexAllOffered(offer);
}

void MessageSearchController::answerIndexAllOffer(const QString &answer)
{
    if (!m_indexAllOffered)
        return;
    const QString recorded = answer == QLatin1String("yes")
        ? QStringLiteral("yes")
        : answer == QLatin1String("no") ? QStringLiteral("no")
                                        : QStringLiteral("later");
    if (m_settings && !m_indexAllOfferUserId.isEmpty())
        m_settings->setIndexAllOfferAnswer(m_indexAllOfferUserId, recorded);
    m_indexAllOfferUserId.clear();
    setIndexAllOffered(false);
    if (recorded == QLatin1String("yes"))
        indexAllRooms();
}

void MessageSearchController::setProfileResolver(UserProfileResolver *resolver)
{
    if (m_profiles == resolver)
        return;
    if (m_profiles)
        disconnect(m_profiles, nullptr, this, nullptr);
    m_profiles = resolver;
    if (!m_profiles)
        return;
    connect(m_profiles, &UserProfileResolver::resolved, this,
            [this](const QString &userId, const QString &, const QString &) {
                for (int i = 0; i < m_rows.size(); ++i) {
                    if (m_rows.at(i).value(QStringLiteral("sender")).toString()
                        != userId)
                        continue;
                    const QModelIndex idx = index(i);
                    Q_EMIT dataChanged(idx, idx,
                                       { SenderDisplayNameRole,
                                         SenderAvatarUrlRole });
                }
            });
}

void MessageSearchController::openSavedSearches(const QString &path)
{
    if (m_savedSearchesPath == path && m_savedViewsLoaded)
        return;
    m_savedSearchesPath = path;
    m_savedViews.clear();
    m_savedSearchesUser.clear();
    m_savedViewsError.clear();
    m_savedViewsLoaded = false;
    loadSavedViews();
    Q_EMIT savedViewsChanged();
}

void MessageSearchController::closeSavedSearches()
{
    if (m_savedSearchesPath.isEmpty() && m_savedViews.isEmpty()
        && !m_savedViewsLoaded)
        return;
    m_savedSearchesPath.clear();
    m_savedViews.clear();
    m_savedSearchesUser.clear();
    m_savedViewsError.clear();
    m_savedViewsLoaded = false;
    Q_EMIT savedViewsChanged();
}

void MessageSearchController::setSavedViewsError(const QString &message)
{
    if (m_savedViewsError == message)
        return;
    m_savedViewsError = message;
    Q_EMIT savedViewsChanged();
}

const MessageSearchController::SavedView *
MessageSearchController::savedView(const QString &name) const
{
    for (const SavedView &view : m_savedViews) {
        if (view.name == name)
            return &view;
    }
    return nullptr;
}

void MessageSearchController::loadSavedViews()
{
    m_savedViewsLoaded = true;
    if (m_savedSearchesPath.isEmpty())
        return;
    QFile file(m_savedSearchesPath);
    if (!file.exists())
        return;
    if (!file.open(QIODevice::ReadOnly)) {
        m_savedViewsLoaded = false;
        m_savedViewsError =
            tr("Saved searches could not be read. The file was left untouched.");
        return;
    }
    const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
    if (root.value(QStringLiteral("version")).toInt() != 1
        || !root.value(QStringLiteral("views")).isArray()) {
        m_savedViewsLoaded = false;
        m_savedViewsError =
            tr("Saved searches could not be read. The file was left untouched.");
        return;
    }
    const QString storedUser = root.value(QStringLiteral("user")).toString();
    const QString current = m_client ? m_client->currentUserId() : QString();
    if (!storedUser.isEmpty() && !current.isEmpty() && storedUser != current) {
        m_savedViewsLoaded = false;
        m_savedViewsError =
            tr("Saved searches belong to another account.");
        return;
    }
    m_savedSearchesUser = storedUser.isEmpty() ? current : storedUser;
    for (const QJsonValue &value : root.value(QStringLiteral("views")).toArray()) {
        const QJsonObject obj = value.toObject();
        SavedView view;
        view.name = obj.value(QStringLiteral("name")).toString();
        view.query = obj.value(QStringLiteral("query")).toString();
        view.roomId = obj.value(QStringLiteral("room_id")).toString();
        view.source = obj.value(QStringLiteral("source")).toString();
        view.filters = sanitizedSavedFilters(
            obj.value(QStringLiteral("filters")).toObject().toVariantMap());
        view.createdMs = qint64(obj.value(QStringLiteral("created_ms")).toDouble());
        if (view.name.isEmpty() || view.name.size() > 80
            || view.query.trimmed().isEmpty()
            || view.query.size() > kMaxSavedViewQuery
            || (!view.roomId.isEmpty() && !validMatrixId(view.roomId, QLatin1Char('!')))
            || (view.source != QLatin1String("local")
                && view.source != QLatin1String("server"))
            || savedView(view.name) || m_savedViews.size() >= kMaxSavedViews)
            continue;
        m_savedViews.append(view);
    }
    std::sort(m_savedViews.begin(), m_savedViews.end(),
              [](const SavedView &a, const SavedView &b) {
                  return a.name.compare(b.name, Qt::CaseInsensitive) < 0;
              });
}

bool MessageSearchController::writeSavedViews()
{
    if (m_savedSearchesPath.isEmpty())
        return true;
    QJsonArray views;
    for (const SavedView &view : std::as_const(m_savedViews)) {
        views.append(QJsonObject{
            { QStringLiteral("name"), view.name },
            { QStringLiteral("query"), view.query },
            { QStringLiteral("room_id"), view.roomId },
            { QStringLiteral("source"), view.source },
            { QStringLiteral("filters"),
              QJsonObject::fromVariantMap(view.filters) },
            { QStringLiteral("created_ms"), double(view.createdMs) },
        });
    }
    const QJsonObject root{
        { QStringLiteral("version"), 1 },
        { QStringLiteral("user"), m_savedSearchesUser },
        { QStringLiteral("views"), views },
    };
    const QByteArray payload = QJsonDocument(root).toJson(QJsonDocument::Compact);
    if (payload.size() > 64 * 1024) {
        setSavedViewsError(tr("Saved searches are full."));
        return false;
    }
    const QFileInfo info(m_savedSearchesPath);
    if (!QDir().mkpath(info.absolutePath())) {
        setSavedViewsError(tr("Saved searches could not be saved."));
        return false;
    }
    QSaveFile file(m_savedSearchesPath);
    if (!file.open(QIODevice::WriteOnly)
        || !file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner)
        || file.write(payload) != payload.size() || !file.commit()) {
        setSavedViewsError(tr("Saved searches could not be saved."));
        return false;
    }
    QFile stored(m_savedSearchesPath);
    if (!stored.setPermissions(QFileDevice::ReadOwner
                               | QFileDevice::WriteOwner)) {
        setSavedViewsError(tr("Saved searches could not be saved."));
        return false;
    }
    return true;
}

QVariantList MessageSearchController::savedViews() const
{
    QVariantList out;
    for (const SavedView &view : m_savedViews) {
        out.append(QVariantMap{
            { QStringLiteral("name"), view.name },
            { QStringLiteral("query"), view.query },
            { QStringLiteral("roomId"), view.roomId },
            { QStringLiteral("source"), view.source },
            { QStringLiteral("filters"), view.filters },
            { QStringLiteral("createdMs"), view.createdMs },
        });
    }
    return out;
}

bool MessageSearchController::saveSearchView(const QString &name)
{
    const QString trimmed = name.trimmed();
    const QString query = m_query.trimmed();
    if (trimmed.isEmpty() || trimmed.size() > 80) {
        setSavedViewsError(tr("A saved search needs a name of up to 80 characters."));
        return false;
    }
    if (query.isEmpty() || query.size() > kMaxSavedViewQuery) {
        setSavedViewsError(tr("Type a search before saving it."));
        return false;
    }
    if (!m_roomId.isEmpty() && !validMatrixId(m_roomId, QLatin1Char('!'))) {
        setSavedViewsError(tr("This search's room scope is not valid."));
        return false;
    }
    if (!m_savedViewsLoaded && !m_savedSearchesPath.isEmpty()) {
        setSavedViewsError(tr("Saved searches could not be read. Nothing was written."));
        return false;
    }
    const QString current = m_client ? m_client->currentUserId() : QString();
    if (!m_savedSearchesUser.isEmpty() && !current.isEmpty()
        && m_savedSearchesUser != current) {
        setSavedViewsError(tr("Saved searches belong to another account."));
        return false;
    }
    SavedView view;
    view.name = trimmed;
    view.query = query;
    view.roomId = m_roomId;
    view.source = effectiveSource();
    view.filters = sanitizedSavedFilters(m_filters);
    view.createdMs = QDateTime::currentMSecsSinceEpoch();
    bool replaced = false;
    for (SavedView &existing : m_savedViews) {
        if (existing.name == view.name) {
            view.createdMs = existing.createdMs;
            existing = view;
            replaced = true;
            break;
        }
    }
    if (!replaced) {
        if (m_savedViews.size() >= kMaxSavedViews) {
            setSavedViewsError(tr("Saved searches are full."));
            return false;
        }
        m_savedViews.append(view);
    }
    m_savedSearchesUser = current;
    m_savedViewsLoaded = true;
    std::sort(m_savedViews.begin(), m_savedViews.end(),
              [](const SavedView &a, const SavedView &b) {
                  return a.name.compare(b.name, Qt::CaseInsensitive) < 0;
              });
    m_savedViewsError.clear();
    if (!writeSavedViews())
        return false;
    Q_EMIT savedViewsChanged();
    return true;
}

bool MessageSearchController::applySearchView(const QString &name)
{
    const SavedView *view = savedView(name);
    if (!view) {
        setSavedViewsError(tr("That saved search no longer exists."));
        return false;
    }
    const QString current = m_client ? m_client->currentUserId() : QString();
    if (!m_savedSearchesUser.isEmpty() && !current.isEmpty()
        && m_savedSearchesUser != current) {
        setSavedViewsError(tr("Saved searches belong to another account."));
        return false;
    }
    if (!m_client || view->query.trimmed().isEmpty()) {
        setSavedViewsError(tr("This search is unavailable."));
        return false;
    }
    // Never widen a view whose room is gone: the exact stored scope is kept,
    // so an empty answer cannot turn into a global one.
    setQuery(QString());
    setRoomId(view->roomId);
    setSource(view->source);
    setFilters(view->filters);
    setQuery(view->query);
    m_savedViewsError.clear();
    Q_EMIT savedViewsChanged();
    search();
    return true;
}

bool MessageSearchController::deleteSearchView(const QString &name)
{
    for (int i = 0; i < m_savedViews.size(); ++i) {
        if (m_savedViews.at(i).name != name)
            continue;
        m_savedViews.removeAt(i);
        if (!writeSavedViews())
            return false;
        m_savedViewsError.clear();
        Q_EMIT savedViewsChanged();
        return true;
    }
    return false;
}

void MessageSearchController::findBacklinks(const QString &roomId,
                                            const QString &eventId)
{
    if (!validMatrixId(roomId, QLatin1Char('!'))
        || !validMatrixId(eventId, QLatin1Char('$'))) {
        m_backlinkState = QStringLiteral("unavailable");
        m_backlinkRoomId = roomId;
        m_backlinkEventId = eventId;
        m_backlinks.clear();
        m_backlinksTruncated = false;
        Q_EMIT backlinksChanged();
        return;
    }
    m_backlinkRoomId = roomId;
    m_backlinkEventId = eventId;
    m_backlinks.clear();
    m_backlinksTruncated = false;
    m_backlinkOps.clear();
    m_backlinkPending = 0;
    m_backlinkAnyOk = false;
    m_backlinkRaw.clear();
    if (!m_client || !localAvailable() || eventId.size() < m_minLocalChars) {
        m_backlinkState = QStringLiteral("unavailable");
        Q_EMIT backlinksChanged();
        return;
    }
    // Raw permalinks and links whose ids are percent-encoded do not share a
    // token, so both forms are asked for and merged.
    QStringList queries{ eventId };
    const QString encoded =
        QString::fromLatin1(QUrl::toPercentEncoding(eventId));
    if (encoded != eventId)
        queries.append(encoded);
    m_backlinkState = QStringLiteral("loading");
    Q_EMIT backlinksChanged();
    for (const QString &query : std::as_const(queries)) {
        const quint64 op = m_client->localSearch(query, QString(),
                                                 kMaxBacklinkRows, 0);
        if (op == 0)
            continue;
        m_backlinkOps.insert(op);
        ++m_backlinkPending;
    }
    if (m_backlinkPending == 0) {
        m_backlinkState = QStringLiteral("error");
        Q_EMIT backlinksChanged();
    }
}

void MessageSearchController::onBacklinkSearchFinished(
    quint64 opId, bool ok, const QString &category, int minChars,
    const QVariantList &results)
{
    if (opId == 0)
        return;
    Q_UNUSED(category);
    if (minChars > 0 && minChars != m_minLocalChars) {
        m_minLocalChars = minChars;
        Q_EMIT stateChanged();
    }
    m_backlinkPending = qMax(0, m_backlinkPending - 1);
    if (ok) {
        m_backlinkAnyOk = true;
        m_backlinksTruncated = m_backlinksTruncated
            || results.size() >= kMaxBacklinkRows;
        m_backlinkRaw.append(results);
    }
    if (m_backlinkPending > 0)
        return;
    if (!m_backlinkAnyOk) {
        m_backlinkState = QStringLiteral("error");
        Q_EMIT backlinksChanged();
        return;
    }
    QVariantList out;
    QSet<QString> seen;
    for (const QVariant &value : std::as_const(m_backlinkRaw)) {
        QVariantMap row = value.toMap();
        const QString roomId = row.value(QStringLiteral("roomId")).toString();
        const QString eventId = row.value(QStringLiteral("eventId")).toString();
        if (eventId == m_backlinkEventId
            || !joinedRoom(roomId)
            || !bodyLinksToEvent(
                row.value(QStringLiteral("body")).toString(),
                m_backlinkRoomId, m_backlinkEventId))
            continue;
        const QString id = roomId + QChar(0x1f) + eventId;
        if (seen.contains(id))
            continue;
        seen.insert(id);
        const QString roomName = m_client->roomInfo(roomId).name;
        row.insert(QStringLiteral("roomName"),
                   roomName.isEmpty() ? roomId : roomName);
        out.append(row);
    }
    std::sort(out.begin(), out.end(), [](const QVariant &a, const QVariant &b) {
        return a.toMap().value(QStringLiteral("timestampMs")).toLongLong()
             > b.toMap().value(QStringLiteral("timestampMs")).toLongLong();
    });
    m_backlinks = std::move(out);
    m_backlinkState = m_backlinks.isEmpty() ? QStringLiteral("empty")
                                            : QStringLiteral("results");
    Q_EMIT backlinksChanged();
}

void MessageSearchController::clearBacklinks()
{
    m_backlinkOps.clear();
    m_backlinkPending = 0;
    m_backlinkAnyOk = false;
    m_backlinkRaw.clear();
    m_backlinkRoomId.clear();
    m_backlinkEventId.clear();
    m_backlinkState = QStringLiteral("idle");
    m_backlinks.clear();
    m_backlinksTruncated = false;
    Q_EMIT backlinksChanged();
}

void MessageSearchController::onLocalSearchFinished(
    quint64 opId, bool ok, const QString &category, int minChars,
    const QVariantList &results)
{
    if (opId != 0 && m_backlinkOps.remove(opId)) {
        onBacklinkSearchFinished(opId, ok, category, minChars, results);
        return;
    }
    if (opId != m_pendingOp)
        return;
    m_pendingOp = 0;
    const int requested = m_pendingLocalLimit > 0 ? m_pendingLocalLimit
                                                  : kLocalPage;
    m_pendingLocalLimit = 0;
    m_lastLocalRawCount = static_cast<int>(results.size());
    if (minChars > 0 && minChars != m_minLocalChars)
        m_minLocalChars = minChars;

    if (!ok) {
        beginResetModel();
        m_rows.clear();
        endResetModel();
        m_totalCount = 0;
        m_nextBatch.clear();
        setState(category == QLatin1String("too_short")
                     ? QStringLiteral("too_short") : QStringLiteral("error"));
        pruneRedacted();
        return;
    }

    QList<QVariantMap> rows;
    rows.reserve(results.size());
    for (const QVariant &value : results) {
        QVariantMap row = value.toMap();
        if (rowDropsForRedaction(row)) {
            markRemovedResult(row);
            continue;
        }
        if (replyTargetRedacted(row))
            row.insert(QStringLiteral("body"), redactedReplyBody(row));
        if (!row.contains(QStringLiteral("hasLink")))
            row.insert(QStringLiteral("hasLink"),
                       bodyHasLink(row.value(QStringLiteral("body")).toString()));
        if (!matchesFilters(row,true))
            continue;
        const QString roomId = row.value(QStringLiteral("roomId")).toString();
        if (!joinedRoom(roomId))
            continue;
        const QString roomName =
            m_client ? m_client->roomInfo(roomId).name : QString();
        row.insert(QStringLiteral("roomName"),
                   roomName.isEmpty() ? roomId : roomName);
        rows.append(row);
    }
    pruneRedacted();

    // A grown local page is a superset of the last one, re-asked with a
    // bigger limit: when the prefix still matches, only the tail is new.
    const bool appends = m_pendingIsNextPage && !m_rows.isEmpty()
        && rows.size() >= m_rows.size()
        && std::equal(m_rows.cbegin(), m_rows.cend(), rows.cbegin(),
                      [](const QVariantMap &a, const QVariantMap &b) {
                          return a.value(QStringLiteral("eventId"))
                              == b.value(QStringLiteral("eventId"));
                      });
    if (appends) {
        for (int i = 0; i < m_rows.size(); ++i) {
            if (m_rows.at(i) != rows.at(i)) {
                m_rows[i] = rows.at(i);
                Q_EMIT dataChanged(index(i), index(i));
            }
        }
        if (rows.size() > m_rows.size()) {
            const int first = m_rows.size();
            beginInsertRows({}, first, int(rows.size()) - 1);
            m_rows.append(rows.mid(first));
            endInsertRows();
        }
    } else {
        beginResetModel();
        m_rows = std::move(rows);
        endResetModel();
    }
    m_totalCount = static_cast<quint64>(m_rows.size());
    // No cursor: more exists only if the page came back full, where full means
    // the limit this request asked for (not kLocalPage), otherwise canLoadMore
    // never clears and loadMore spins. Counted in raw results, before
    // matchesFilters().
    m_nextBatch = results.size() >= requested
        ? QStringLiteral("local") : QString();
    setState(m_rows.isEmpty() ? QStringLiteral("no_results")
                              : QStringLiteral("results"));
}

void MessageSearchController::setQuery(const QString &query)
{
    if (m_query == query)
        return;
    m_query = query;
    Q_EMIT queryChanged();
    invalidatePending();
    if (m_query.trimmed().isEmpty()) {
        m_debounce.stop();
        clear();
        return;
    }
    m_debounce.start();
}

void MessageSearchController::setRoomId(const QString &roomId)
{
    if (m_roomId == roomId)
        return;
    m_roomId = roomId;
    m_roomCoverage.clear();
    m_coverageOp = 0;
    Q_EMIT roomCoverageChanged();
    Q_EMIT roomIdChanged();
    Q_EMIT indexingChanged();
    clear();
}

void MessageSearchController::setFilters(const QVariantMap &filters)
{
    if (m_filters == filters)
        return;
    m_filters = filters;
    rebuildFilterSets();
    Q_EMIT filtersChanged();
    clear();
}

int MessageSearchController::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : m_rows.size();
}

QVariant MessageSearchController::data(const QModelIndex &index,
                                       int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_rows.size())
        return {};
    const QVariantMap &row = m_rows.at(index.row());
    switch (role) {
    case RoomIdRole: return row.value(QStringLiteral("roomId"));
    case RoomNameRole: return row.value(QStringLiteral("roomName"));
    case EventIdRole: return row.value(QStringLiteral("eventId"));
    case SenderRole: return row.value(QStringLiteral("sender"));
    case SenderDisplayNameRole: {
        // A row carries the name its sender had when it was indexed.
        const QString sender = row.value(QStringLiteral("sender")).toString();
        const QString current = m_client
            ? m_client->displayNameFor(
                  row.value(QStringLiteral("roomId")).toString(), sender)
            : QString();
        if (!current.isEmpty() && current != sender)
            return current;
        const QVariant own = row.value(QStringLiteral("senderDisplayName"));
        if (!own.toString().isEmpty() || !m_profiles)
            return own;
        return m_profiles->profile(
            row.value(QStringLiteral("sender")).toString()).displayName;
    }
    case SenderAvatarUrlRole: {
        const QVariant own = row.value(QStringLiteral("senderAvatarUrl"));
        if (!own.toString().isEmpty() || !m_profiles)
            return own;
        const QString sender = row.value(QStringLiteral("sender")).toString();
        const auto cached = m_profiles->profile(sender);
        if (!cached.known && !sender.isEmpty())
            m_profiles->request(sender);
        return cached.avatarUrl;
    }
    case TimestampMsRole: return row.value(QStringLiteral("timestampMs"));
    case MsgtypeRole: return row.value(QStringLiteral("msgtype"));
    case BodyRole: return row.value(QStringLiteral("body"));
    case FilenameRole: return row.value(QStringLiteral("filename")).toString();
    }
    return {};
}

QHash<int, QByteArray> MessageSearchController::roleNames() const
{
    return {
        { RoomIdRole, QByteArrayLiteral("roomId") },
        { RoomNameRole, QByteArrayLiteral("roomName") },
        { EventIdRole, QByteArrayLiteral("eventId") },
        { SenderRole, QByteArrayLiteral("sender") },
        { SenderDisplayNameRole, QByteArrayLiteral("senderDisplayName") },
        { SenderAvatarUrlRole, QByteArrayLiteral("senderAvatarUrl") },
        { TimestampMsRole, QByteArrayLiteral("timestampMs") },
        { MsgtypeRole, QByteArrayLiteral("msgtype") },
        { BodyRole, QByteArrayLiteral("body") },
        { FilenameRole, QByteArrayLiteral("filename") },
    };
}

void MessageSearchController::search()
{
    m_debounce.stop();
    if (m_query.trimmed().isEmpty())
        return;
    dispatch(false);
}

void MessageSearchController::loadMore()
{
    if (m_pendingOp != 0 || m_nextBatch.isEmpty())
        return;
    dispatch(true);
}

void MessageSearchController::clear()
{
    m_debounce.stop();
    invalidatePending();
    beginResetModel();
    m_rows.clear();
    endResetModel();
    m_nextBatch.clear();
    m_totalCount = 0;
    setState(QStringLiteral("idle"));
}

QVariantMap MessageSearchController::rowAt(int row) const
{
    if (row < 0 || row >= m_rows.size())
        return {};
    return m_rows.at(row);
}

void MessageSearchController::dispatch(bool nextPage)
{
    if (!supported() || m_query.trimmed().isEmpty())
        return;
    m_scanPages = 0;
    m_scanTarget = (nextPage ? m_rows.size() : 0) + kPageSize;
    requestPage(nextPage);
}

void MessageSearchController::requestPage(bool append)
{
    if (!append)
        m_removedResultIds.clear();
    if (effectiveSource() == QLatin1String("local")) {
        // No cursor: request a bigger page and replace. Offset paging against
        // an index being written would drop or repeat rows. Grown from the last
        // raw page, not from filtered m_rows, or a fully filtered page would
        // freeze the limit.
        const int limit = append ? m_lastLocalRawCount + kLocalPage : kLocalPage;
        const quint64 opId = m_client->localSearch(m_query.trimmed(), m_roomId,
                                                   limit, 0);
        if (opId == 0) {
            setState(QStringLiteral("error"));
            return;
        }
        m_pendingLocalLimit = limit;
        m_pendingOp = opId;
        m_pendingIsNextPage = append;
        setState(append ? QStringLiteral("loading_more")
                        : QStringLiteral("loading"));
        return;
    }
    const QString since = append ? m_nextBatch : QString();
    const quint64 opId = m_client->searchMessages(m_query.trimmed(), m_roomId,
                                                  since, kPageSize,
                                                  m_filters);
    if (opId == 0) {
        setState(QStringLiteral("error"));
        return;
    }
    m_pendingLocalLimit = 0;
    m_pendingOp = opId;
    m_pendingIsNextPage = append;
    ++m_scanPages;
    setState(append ? QStringLiteral("loading_more")
                    : QStringLiteral("loading"));
}

void MessageSearchController::onSearchFinished(quint64 opId, bool ok,
                                               const QVariantList &results,
                                               const QString &nextBatch,
                                               quint64 count,
                                               const QString &category)
{
    Q_UNUSED(category);
    if (opId == 0 || opId != m_pendingOp)
        return;
    m_pendingOp = 0;
    if (!ok) {
        if (!m_pendingIsNextPage) {
            beginResetModel();
            m_rows.clear();
            endResetModel();
            m_nextBatch.clear();
        }
        setState(QStringLiteral("error"));
        pruneRedacted();
        return;
    }
    QList<QVariantMap> rows;
    rows.reserve(results.size());
    int newlyRemoved = 0;
    for (const QVariant &value : results) {
        QVariantMap row = value.toMap();
        if (rowDropsForRedaction(row)) {
            if (markRemovedResult(row))
                ++newlyRemoved;
            continue;
        }
        if (replyTargetRedacted(row))
            row.insert(QStringLiteral("body"), redactedReplyBody(row));
        if (!matchesFilters(row,false))
            continue;
        const QString roomId = row.value(QStringLiteral("roomId")).toString();
        QString roomName;
        if (m_client)
            roomName = m_client->roomInfo(roomId).name;
        row.insert(QStringLiteral("roomName"),
                   roomName.isEmpty() ? roomId : roomName);
        rows.append(row);
    }
    pruneRedacted();
    if (!m_pendingIsNextPage) {
        beginResetModel();
        m_rows = rows;
        endResetModel();
    } else if (!rows.isEmpty()) {
        beginInsertRows({}, m_rows.size(), m_rows.size() + rows.size() - 1);
        m_rows.append(rows);
        endInsertRows();
    }
    m_nextBatch = nextBatch;
    if (m_pendingIsNextPage) {
        const quint64 carried = m_totalCount >= static_cast<quint64>(newlyRemoved)
            ? m_totalCount - static_cast<quint64>(newlyRemoved) : 0;
        m_totalCount = qMax(qMin(count, carried), quint64(m_rows.size()));
    } else {
        const quint64 adjusted = count >= static_cast<quint64>(m_removedResultIds.size())
            ? count - static_cast<quint64>(m_removedResultIds.size()) : 0;
        m_totalCount = qMax(adjusted, quint64(m_rows.size()));
    }
    const bool hasClientFilters = hasIgnoredUsers(this)
        || !m_mentionUsers.isEmpty()
        || !m_contentTypes.isEmpty()
        || m_pinnedMode == QLatin1String("pinned")
        || m_pinnedMode == QLatin1String("not_pinned")
        || m_afterMs > 0 || m_beforeMs > 0;
    if (hasClientFilters && m_rows.size() < m_scanTarget
        && !m_nextBatch.isEmpty()
        && m_scanPages < kMaxFilteredPagesPerAction) {
        requestPage(true);
        return;
    }
    m_scanLimited = hasClientFilters && m_rows.size() < m_scanTarget
        && !m_nextBatch.isEmpty();
    setState(m_rows.isEmpty() ? QStringLiteral("no_results")
                              : QStringLiteral("results"));
}

void MessageSearchController::setState(const QString &state)
{
    if (m_state == state) {
        Q_EMIT stateChanged();
        return;
    }
    m_state = state;
    Q_EMIT stateChanged();
}

void MessageSearchController::onRedacted(const QString &eventId)
{
    if (eventId.isEmpty())
        return;
    rememberRedacted(eventId);

    int removed = 0;
    int newlyRemoved = 0;
    for (int row = m_rows.size() - 1; row >= 0; --row) {
        QVariantMap &entry = m_rows[row];
        if (rowDropsForRedaction(entry)) {
            if (markRemovedResult(entry))
                ++newlyRemoved;
            beginRemoveRows(QModelIndex(), row, row);
            m_rows.removeAt(row);
            endRemoveRows();
            ++removed;
            continue;
        }
        if (!replyTargetRedacted(entry))
            continue;
        const QString body = redactedReplyBody(entry);
        if (body == entry.value(QStringLiteral("body")).toString())
            continue;
        entry.insert(QStringLiteral("body"), body);
        Q_EMIT dataChanged(index(row), index(row), { BodyRole });
    }
    if (removed == 0)
        return;
    const quint64 by = static_cast<quint64>(newlyRemoved);
    m_totalCount = m_totalCount >= by ? m_totalCount - by : 0;
    m_totalCount = qMax<quint64>(m_totalCount, quint64(m_rows.size()));
    if (m_pendingOp == 0)
        setState(m_rows.isEmpty() ? QStringLiteral("no_results")
                                  : QStringLiteral("results"));
    else
        Q_EMIT stateChanged();
}

void MessageSearchController::rememberRedacted(const QString &eventId)
{
    if (eventId.isEmpty() || m_redactedIds.contains(eventId))
        return;
    m_redactedIds.insert(eventId);
    m_redactedOrder.append(eventId);
    if (m_pendingOp == 0)
        pruneRedacted();
}

void MessageSearchController::pruneRedacted()
{
    while (m_redactedOrder.size() > kMaxRedactedIds)
        m_redactedIds.remove(m_redactedOrder.takeFirst());
}

void MessageSearchController::forgetRedacted()
{
    m_redactedIds.clear();
    m_redactedOrder.clear();
    m_removedResultIds.clear();
}

bool MessageSearchController::isRedactedRow(const QVariantMap &row) const
{
    const auto redacted = [this, &row](const char *key) {
        const QString id = row.value(QLatin1String(key)).toString();
        return !id.isEmpty() && m_redactedIds.contains(id);
    };
    return redacted("eventId") || redacted("editId")
        || redacted("replacesEventId");
}

bool MessageSearchController::replyTargetRedacted(const QVariantMap &row) const
{
    const QString id = row.value(QStringLiteral("replyToEventId")).toString();
    return !id.isEmpty() && m_redactedIds.contains(id);
}

QString MessageSearchController::redactedReplyBody(const QVariantMap &row) const
{
    if (!replyTargetRedacted(row))
        return row.value(QStringLiteral("body")).toString();
    return withoutReplyFallback(
        row.value(QStringLiteral("body")).toString());
}

bool MessageSearchController::rowDropsForRedaction(const QVariantMap &row) const
{
    if (isRedactedRow(row))
        return true;
    return replyTargetRedacted(row)
        && redactedReplyBody(row).trimmed().isEmpty();
}

bool MessageSearchController::markRemovedResult(const QVariantMap &row)
{
    const QString id = row.value(QStringLiteral("eventId")).toString();
    if (id.isEmpty() || m_removedResultIds.contains(id))
        return false;
    m_removedResultIds.insert(id);
    return true;
}

void MessageSearchController::invalidatePending()
{
    m_pendingOp = 0;
    m_pendingIsNextPage = false;
    m_pendingLocalLimit = 0;
    m_lastLocalRawCount = 0;
    m_scanLimited = false;
    m_nextBatch.clear();
    pruneRedacted();
}

void MessageSearchController::rebuildFilterSets()
{
    m_fromUsers = stringSet(m_filters.value(QStringLiteral("fromUserIds")));
    m_mentionUsers =
        stringSet(m_filters.value(QStringLiteral("mentionUserIds")));
    m_contentTypes =
        stringSet(m_filters.value(QStringLiteral("contentTypes")));
    m_pinnedEventIds =
        stringSet(m_filters.value(QStringLiteral("pinnedEventIds")));
    m_afterMs = m_filters.value(QStringLiteral("afterMs")).toLongLong();
    m_beforeMs = m_filters.value(QStringLiteral("beforeMs")).toLongLong();
    m_pinnedMode = m_filters.value(QStringLiteral("pinnedMode")).toString();
}

QStringList MessageSearchController::unsupportedFilters() const
{
    if (effectiveSource() == QLatin1String("local"))
        return { QStringLiteral("sticker"), QStringLiteral("mentions") };
    return {};
}

QStringList MessageSearchController::ignoredFilters() const
{
    QStringList out;
    const QStringList unsupported = unsupportedFilters();
    if (unsupported.contains(QStringLiteral("sticker"))
        && m_contentTypes.contains(QStringLiteral("sticker")))
        out.append(QStringLiteral("sticker"));
    if (unsupported.contains(QStringLiteral("mentions"))
        && !m_mentionUsers.isEmpty())
        out.append(QStringLiteral("mentions"));
    return out;
}

// The index keeps a left room's rows: hits show only for joined rooms, and an unknown room is gone only once the room list has settled.
bool MessageSearchController::joinedRoom(const QString &roomId) const
{
    if (!m_client || roomId.isEmpty())
        return false;
    const RoomInfo info = m_client->roomInfo(roomId);
    if (info.id.isEmpty())
        return !m_client->initialSyncDone();
    return info.membership == RoomInfo::Joined;
}

void MessageSearchController::pruneDepartedRows()
{
    if (!m_client || m_rows.isEmpty())
        return;
    int removed = 0;
    for (int row = m_rows.size() - 1; row >= 0; --row) {
        if (joinedRoom(m_rows.at(row).value(QStringLiteral("roomId")).toString()))
            continue;
        beginRemoveRows(QModelIndex(), row, row);
        m_rows.removeAt(row);
        endRemoveRows();
        ++removed;
    }
    if (removed == 0)
        return;
    const quint64 by = static_cast<quint64>(removed);
    m_totalCount = m_totalCount >= by ? m_totalCount - by : 0;
    m_totalCount = qMax<quint64>(m_totalCount, quint64(m_rows.size()));
    if (m_pendingOp == 0)
        setState(m_rows.isEmpty() ? QStringLiteral("no_results")
                                  : QStringLiteral("results"));
    else
        Q_EMIT stateChanged();
}

bool MessageSearchController::matchesFilters(const QVariantMap &row,
                                             bool local) const
{
    if (isIgnoredSender(this, row.value(QStringLiteral("sender")).toString()))
        return false;
    if (!m_fromUsers.isEmpty()
        && !m_fromUsers.contains(row.value(QStringLiteral("sender")).toString()))
        return false;

    if (!local && !m_mentionUsers.isEmpty()) {
        bool mentioned = false;
        const QVariantList mentions =
            row.value(QStringLiteral("mentionUserIds")).toList();
        for (const QVariant &mention : mentions) {
            if (m_mentionUsers.contains(mention.toString())) {
                mentioned = true;
                break;
            }
        }
        if (!mentioned)
            return false;
    }

    const qint64 timestamp =
        row.value(QStringLiteral("timestampMs")).toLongLong();
    if (m_afterMs > 0 && timestamp < m_afterMs)
        return false;
    if (m_beforeMs > 0 && timestamp >= m_beforeMs)
        return false;

    QSet<QString> types = m_contentTypes;
    if (local)
        types.remove(QStringLiteral("sticker"));
    if (!types.isEmpty()) {
        const QString msgtype =
            row.value(QStringLiteral("msgtype")).toString();
        bool kindMatch = false;
        if (types.contains(QStringLiteral("image"))
            && msgtype == QLatin1String("m.image"))
            kindMatch = true;
        if (types.contains(QStringLiteral("video"))
            && msgtype == QLatin1String("m.video"))
            kindMatch = true;
        if (types.contains(QStringLiteral("audio"))
            && msgtype == QLatin1String("m.audio"))
            kindMatch = true;
        if (types.contains(QStringLiteral("file"))
            && msgtype == QLatin1String("m.file"))
            kindMatch = true;
        if (types.contains(QStringLiteral("sticker"))
            && row.value(QStringLiteral("isSticker")).toBool())
            kindMatch = true;
        if (types.contains(QStringLiteral("link"))
            && row.value(QStringLiteral("hasLink")).toBool())
            kindMatch = true;
        if (!kindMatch)
            return false;
    }

    if (m_pinnedMode == QLatin1String("pinned")
        && !m_pinnedEventIds.contains(
            row.value(QStringLiteral("eventId")).toString()))
        return false;
    if (m_pinnedMode == QLatin1String("not_pinned")
        && m_pinnedEventIds.contains(
            row.value(QStringLiteral("eventId")).toString()))
        return false;
    return true;
}
