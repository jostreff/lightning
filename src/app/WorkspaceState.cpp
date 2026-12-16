#include "WorkspaceState.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QtGlobal>

namespace lightning {

namespace {
const QRegularExpression &roomPattern()
{
    // v12 room IDs are the create event ID: 43 unpadded base64url characters.
    static const QRegularExpression re(
        QStringLiteral("^(?:![^:\\s]+:\\S+|![A-Za-z0-9_-]{43})$"));
    return re;
}
const QRegularExpression &eventPattern()
{
    static const QRegularExpression re(QStringLiteral("^\\$.+"));
    return re;
}
}

bool WorkspaceState::validRoomId(const QString &room)
{
    return !room.contains(QChar(0x1f)) && roomPattern().match(room).hasMatch();
}

bool WorkspaceState::validEventId(const QString &eventId)
{
    return !eventId.contains(QChar(0x1f))
           && eventPattern().match(eventId).hasMatch();
}

int WorkspaceState::indexOfRoom(const QString &room) const
{
    for (int i = 0; i < m_tabs.size(); ++i) {
        if (m_tabs.at(i).room == room)
            return i;
    }
    return -1;
}

int WorkspaceState::activateRoom(const QString &room)
{
    if (!validRoomId(room))
        return -1;
    const int existing = indexOfRoom(room);
    if (existing >= 0) {
        m_active = existing;
        return m_active;
    }
    if (m_tabs.isEmpty()) {
        m_tabs.append({ room, {}, {}, false });
        m_active = 0;
        return m_active;
    }
    if (m_active < 0 || m_active >= m_tabs.size())
        m_active = 0;
    m_tabs[m_active] = { room, {}, {}, false };
    return m_active;
}

int WorkspaceState::openInNewTab(const QString &room)
{
    if (!validRoomId(room))
        return -1;
    const int existing = indexOfRoom(room);
    if (existing >= 0) {
        m_active = existing;
        return m_active;
    }
    if (m_tabs.size() >= kMaxTabs)
        return -1;
    m_tabs.append({ room, {}, {}, false });
    m_active = m_tabs.size() - 1;
    return m_active;
}

void WorkspaceState::select(int index)
{
    if (index >= 0 && index < m_tabs.size())
        m_active = index;
}

bool WorkspaceState::move(int from, int to)
{
    if (from < 0 || from >= m_tabs.size() || to < 0 || to >= m_tabs.size()
        || from == to)
        return false;
    const Tab tab = m_tabs.takeAt(from);
    m_tabs.insert(to, tab);
    if (m_active == from)
        m_active = to;
    else if (from < m_active && to >= m_active)
        --m_active;
    else if (from > m_active && to <= m_active)
        ++m_active;
    return true;
}

int WorkspaceState::close(int index)
{
    if (index < 0 || index >= m_tabs.size())
        return m_active;
    m_tabs.removeAt(index);
    if (m_active > index) {
        --m_active;
    } else if (m_active == index) {
        m_active = m_tabs.isEmpty() ? -1
                                    : qMin(index, int(m_tabs.size()) - 1);
    }
    return m_active;
}

void WorkspaceState::clear()
{
    m_tabs.clear();
    m_active = -1;
}

bool WorkspaceState::setThread(const QString &room, const QString &thread,
                               bool panel)
{
    const int index = indexOfRoom(room);
    if (index < 0)
        return false;
    if (!thread.isEmpty() && !validEventId(thread))
        return false;
    const Tab before = m_tabs.at(index);
    Tab tab = before;
    tab.thread = thread;
    tab.threadPanel = !thread.isEmpty() && panel;
    if (tab == before)
        return false;
    m_tabs[index] = tab;
    return true;
}

bool WorkspaceState::setAnchor(const QString &room, const QString &anchor)
{
    if (!anchor.isEmpty() && !validEventId(anchor))
        return false;
    const int index = indexOfRoom(room);
    if (index < 0 || m_tabs.at(index).anchor == anchor)
        return false;
    m_tabs[index].anchor = anchor;
    return true;
}

void WorkspaceState::prune(const std::function<bool(const QString &)> &keep)
{
    if (!keep)
        return;
    QList<Tab> kept;
    int keptUpToActive = 0;
    for (int i = 0; i < m_tabs.size(); ++i) {
        if (!keep(m_tabs.at(i).room))
            continue;
        kept.append(m_tabs.at(i));
        if (i <= m_active)
            ++keptUpToActive;
    }
    m_tabs = kept;
    if (m_tabs.isEmpty())
        m_active = -1;
    else
        m_active = qBound(0, keptUpToActive - 1, int(m_tabs.size()) - 1);
}

QByteArray WorkspaceState::toJson() const
{
    QJsonArray tabs;
    for (const Tab &tab : m_tabs) {
        QJsonObject obj{
            { QStringLiteral("room"), tab.room },
            { QStringLiteral("thread"), tab.thread },
            { QStringLiteral("anchor"), tab.anchor },
            { QStringLiteral("threadPanel"), tab.threadPanel },
        };
        tabs.append(obj);
    }
    const QJsonObject root{
        { QStringLiteral("v"), 1 },
        { QStringLiteral("tabs"), tabs },
        { QStringLiteral("active"), m_active },
    };
    const QByteArray json = QJsonDocument(root).toJson(QJsonDocument::Compact);
    return json.size() <= kMaxJsonBytes ? json : QByteArray();
}

WorkspaceState::LoadResult WorkspaceState::fromJson(
    const QByteArray &json, const QString &lastOpenedRoom)
{
    LoadResult result;
    const auto fallback = [&] {
        result.state.clear();
        if (validRoomId(lastOpenedRoom)) {
            result.state.m_tabs.append({ lastOpenedRoom, {}, {}, false });
            result.state.m_active = 0;
        }
        return result;
    };
    if (json.isEmpty() || json.size() > kMaxJsonBytes)
        return fallback();

    QJsonParseError error;
    const QJsonDocument doc = QJsonDocument::fromJson(json, &error);
    if (error.error != QJsonParseError::NoError || !doc.isObject())
        return fallback();
    const QJsonObject root = doc.object();
    const QJsonValue versionValue = root.value(QStringLiteral("v"));
    if (!versionValue.isDouble())
        return fallback();
    const int version = versionValue.toInt();
    if (version != 1) {
        result = fallback();
        result.newer = version > 1;
        return result;
    }

    if (!root.value(QStringLiteral("tabs")).isArray())
        return fallback();
    const QJsonArray tabs = root.value(QStringLiteral("tabs")).toArray();
    for (const QJsonValue &value : tabs) {
        if (!value.isObject())
            continue;
        const QJsonObject obj = value.toObject();
        const QString room = obj.value(QStringLiteral("room")).toString();
        if (!validRoomId(room) || result.state.indexOfRoom(room) >= 0)
            continue;
        const QString thread = obj.value(QStringLiteral("thread")).toString();
        const QString anchor = obj.value(QStringLiteral("anchor")).toString();
        if ((!thread.isEmpty() && !validEventId(thread))
            || (!anchor.isEmpty() && !validEventId(anchor))) {
            continue;
        }
        const bool panel = obj.value(QStringLiteral("threadPanel")).toBool();
        result.state.m_tabs.append({ room, thread, anchor,
                                     !thread.isEmpty() && panel });
        if (result.state.m_tabs.size() >= kMaxTabs)
            break;
    }
    if (!result.state.m_tabs.isEmpty()) {
        const int active = root.value(QStringLiteral("active")).toInt(-1);
        result.state.m_active =
            qBound(0, active, int(result.state.m_tabs.size()) - 1);
    }
    result.usable = true;
    return result;
}

}
