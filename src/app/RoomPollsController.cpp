#include "app/RoomPollsController.h"

#include "matrix/MatrixClient.h"

#include <QCoreApplication>
#include <algorithm>

namespace {
QString messageForCategory(const QString &category)
{
    if (category == QLatin1String("rate_limited")) {
        return QCoreApplication::translate(
            "PinnedMessagesController",
            "The server is rate limiting this action. Try again shortly.");
    }
    return QCoreApplication::translate(
        "PinnedMessagesController",
        "Could not reach the server. Try again.");
}

bool byTimestampDesc(const QVariantMap &a, const QVariantMap &b)
{
    const qlonglong ta = a.value(QStringLiteral("timestampMs")).toLongLong();
    const qlonglong tb = b.value(QStringLiteral("timestampMs")).toLongLong();
    if (ta != tb)
        return ta > tb;
    return a.value(QStringLiteral("eventId")).toString()
        > b.value(QStringLiteral("eventId")).toString();
}
}

RoomPollsController::RoomPollsController(QObject *parent)
    : QObject(parent)
{
    m_liveRefetch.setSingleShot(true);
    m_liveRefetch.setInterval(400);
    connect(&m_liveRefetch, &QTimer::timeout, this, [this] {
        if (!m_roomId.isEmpty())
            fetch();
    });
    m_endRefetch.setSingleShot(true);
    m_endRefetch.setInterval(1200);
    connect(&m_endRefetch, &QTimer::timeout, this, [this] {
        m_pending = false;
        emitStateChanged();
        fetch();
    });
}

void RoomPollsController::setClient(MatrixClient *client)
{
    if (m_client == client)
        return;
    if (m_client)
        disconnect(m_client, nullptr, this, nullptr);
    m_client = client;
    clearSnapshot();
    if (!m_client) {
        Q_EMIT supportedChanged();
        return;
    }

    connect(m_client, &MatrixClient::roomPollsReceived, this,
            [this](quint64 opId, const QString &roomId,
                   const QVariantMap &snapshot) {
        if (opId == 0 || opId != m_fetchOp || roomId != m_roomId)
            return;
        m_fetchOp = 0;
        if (!snapshot.value(QStringLiteral("ok")).toBool()) {
            m_error = messageForCategory(
                snapshot.value(QStringLiteral("category")).toString());
            emitStateChanged();
            settleOwedRefresh();
            return;
        }
        m_loaded = true;
        m_active.clear();
        m_past.clear();
        const QVariantList entries =
            snapshot.value(QStringLiteral("entries")).toList();
        for (const QVariant &entry : entries) {
            const QVariantMap map = entry.toMap();
            if (map.value(QStringLiteral("eventId")).toString().isEmpty())
                continue;
            if (map.value(QStringLiteral("ended")).toBool())
                m_past.append(map);
            else
                m_active.append(map);
        }
        const auto sortList = [](QVariantList &list) {
            QVector<QVariantMap> rows;
            rows.reserve(list.size());
            for (const QVariant &e : list)
                rows.append(e.toMap());
            std::sort(rows.begin(), rows.end(), byTimestampDesc);
            list.clear();
            for (const QVariantMap &row : rows)
                list.append(row);
        };
        sortList(m_active);
        sortList(m_past);
        m_hasMore = snapshot.value(QStringLiteral("hasMore")).toBool();
        m_error.clear();
        emitStateChanged();
        settleOwedRefresh();
    });

    connect(m_client, &MatrixClient::roomPollsChanged, this,
            [this](const QString &roomId) {
        if (m_loaded && roomId == m_roomId && !m_roomId.isEmpty())
            m_liveRefetch.start();
    });

    connect(m_client, &MatrixClient::loggedOut, this, [this] {
        clearSnapshot();
    });

    Q_EMIT supportedChanged();
}

void RoomPollsController::emitStateChanged()
{
    ++m_revision;
    Q_EMIT stateChanged();
}

void RoomPollsController::settleOwedRefresh()
{
    if (!m_refreshOwed)
        return;
    m_refreshOwed = false;
    fetch();
}

bool RoomPollsController::supported() const
{
    return m_client && m_client->supportsRoomPolls();
}

void RoomPollsController::setRoomId(const QString &roomId)
{
    if (m_roomId == roomId)
        return;
    m_roomId = roomId;
    m_windowDays = 30;
    clearSnapshot();
    Q_EMIT roomIdChanged();
}

void RoomPollsController::ensureLoaded()
{
    if (!supported() || m_roomId.isEmpty() || m_loaded || loading())
        return;
    fetch();
}

void RoomPollsController::clearSnapshot()
{
    m_liveRefetch.stop();
    m_endRefetch.stop();
    m_fetchOp = 0;
    m_refreshOwed = false;
    m_loaded = false;
    m_pending = false;
    m_active.clear();
    m_past.clear();
    m_hasMore = false;
    m_error.clear();
    emitStateChanged();
}

void RoomPollsController::refresh()
{
    fetch();
}

void RoomPollsController::loadFurtherBack()
{
    if (!supported() || m_roomId.isEmpty())
        return;
    m_windowDays += 30;
    emitStateChanged();
    fetch();
}

void RoomPollsController::fetch()
{
    if (!m_client || m_roomId.isEmpty() || !supported())
        return;
    if (m_fetchOp != 0) {
        m_refreshOwed = true;
        return;
    }
    const quint64 opId = m_client->requestRoomPolls(m_roomId, m_windowDays);
    if (opId == 0) {
        m_error = messageForCategory(QStringLiteral("network"));
        emitStateChanged();
        return;
    }
    m_fetchOp = opId;
    emitStateChanged();
}

bool RoomPollsController::canEndPoll(const QString &eventId) const
{
    if (!supported() || m_roomId.isEmpty() || m_pending)
        return false;
    for (const QVariant &e : m_active) {
        const QVariantMap map = e.toMap();
        if (map.value(QStringLiteral("eventId")).toString() != eventId)
            continue;
        return !map.value(QStringLiteral("ended")).toBool()
            && map.value(QStringLiteral("canEndPoll")).toBool();
    }
    return false;
}

void RoomPollsController::endPoll(const QString &eventId)
{
    if (!canEndPoll(eventId))
        return;
    QString threadRootId;
    for (const QVariant &e : m_active) {
        const QVariantMap map = e.toMap();
        if (map.value(QStringLiteral("eventId")).toString() == eventId)
            threadRootId =
                map.value(QStringLiteral("threadRootId")).toString();
    }
    m_pending = true;
    m_error.clear();
    emitStateChanged();
    m_client->endPoll(m_roomId, threadRootId, eventId);
    fetch();
    m_endRefetch.start();
}
