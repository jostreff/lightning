#include "RoomTabsController.h"

#include "SettingsManager.h"

namespace {
constexpr int kSaveDebounceMs = 1000;
}

RoomTabsController::RoomTabsController(QObject *parent)
    : QObject(parent)
{
    m_saveTimer.setSingleShot(true);
    m_saveTimer.setInterval(kSaveDebounceMs);
    connect(&m_saveTimer, &QTimer::timeout, this, &RoomTabsController::saveNow);
}

void RoomTabsController::setEnabled(bool on)
{
    if (m_enabled == on)
        return;
    if (!on) {
        m_saveTimer.stop();
        m_dirty = false;
        m_state.clear();
        m_account.clear();
        m_anchorCandidate.clear();
    m_anchorCandidateRoom.clear();
        emitTabsChanged();
    }
    m_enabled = on;
    Q_EMIT enabledChanged();
}

QVariantList RoomTabsController::tabs() const
{
    QVariantList out;
    if (!m_enabled)
        return out;
    out.reserve(m_state.count());
    for (int i = 0; i < m_state.count(); ++i) {
        const lightning::WorkspaceState::Tab tab = m_state.tabAt(i);
        QVariantMap entry{
            { QStringLiteral("roomId"), tab.room },
            { QStringLiteral("thread"), tab.thread },
            { QStringLiteral("anchor"), tab.anchor },
            { QStringLiteral("threadPanel"), tab.threadPanel },
            { QStringLiteral("active"), i == m_state.activeIndex() },
        };
        if (m_summary) {
            const QVariantMap room = m_summary(tab.room);
            entry.insert(QStringLiteral("name"),
                         room.value(QStringLiteral("name")));
            entry.insert(QStringLiteral("avatarUrl"),
                         room.value(QStringLiteral("avatarUrl")));
            entry.insert(QStringLiteral("unreadCount"),
                         room.value(QStringLiteral("unreadCount")));
            entry.insert(QStringLiteral("highlightCount"),
                         room.value(QStringLiteral("highlightCount")));
            entry.insert(QStringLiteral("hasUnread"),
                         room.value(QStringLiteral("hasUnread")));
            entry.insert(QStringLiteral("isDirect"),
                         room.value(QStringLiteral("isDirect")));
        }
        out.append(entry);
    }
    return out;
}

void RoomTabsController::startAccount(const QString &userId,
                                       const QString &lastOpenedRoom)
{
    m_saveTimer.stop();
    m_dirty = false;
    m_account = userId;
    m_anchorCandidate.clear();
    m_anchorCandidateRoom.clear();
    if (!m_enabled || userId.isEmpty() || !m_settings) {
        m_state.clear();
        m_writeAllowed = false;
        emitTabsChanged();
        return;
    }
    const lightning::WorkspaceState::LoadResult loaded =
        lightning::WorkspaceState::fromJson(
            m_settings->workspaceJson(userId).toUtf8(), lastOpenedRoom);
    m_state = loaded.state;
    m_writeAllowed = loaded.usable;
    emitTabsChanged();
}

void RoomTabsController::endAccount()
{
    saveNow();
    m_saveTimer.stop();
    m_dirty = false;
    m_state.clear();
    m_account.clear();
    m_anchorCandidate.clear();
    m_anchorCandidateRoom.clear();
    m_writeAllowed = false;
    emitTabsChanged();
}

void RoomTabsController::saveNow()
{
    m_saveTimer.stop();
    if (!m_dirty || !m_writeAllowed || !m_enabled || !m_settings
        || m_account.isEmpty()) {
        return;
    }
    const QByteArray json = m_state.toJson();
    if (json.isEmpty())
        return;
    m_settings->setWorkspaceJson(m_account, QString::fromUtf8(json));
    m_dirty = false;
}

void RoomTabsController::scheduleSave()
{
    if (!m_writeAllowed || !m_enabled || m_account.isEmpty())
        return;
    m_dirty = true;
    m_saveTimer.start();
}

void RoomTabsController::refreshSummaries()
{
    if (m_enabled && tabs() != m_emittedTabs)
        emitTabsChanged();
}

void RoomTabsController::emitTabsChanged()
{
    m_emittedTabs = tabs();
    Q_EMIT tabsChanged();
}

bool RoomTabsController::noteRoomOpened(const QString &roomId, bool newTab,
                                         bool userAction)
{
    if (!m_enabled || roomId.isEmpty())
        return false;
    const lightning::WorkspaceState before = m_state;
    int index = -1;
    if (newTab) {
        index = m_state.openInNewTab(roomId);
        if (index < 0) {
            if (!m_state.tabs().isEmpty()
                && m_state.count() >= lightning::WorkspaceState::kMaxTabs)
                Q_EMIT tabLimitReached();
            return false;
        }
    } else {
        index = m_state.activateRoom(roomId);
        if (index < 0)
            return false;
    }
    const bool changed = m_state != before;
    if (userAction)
        m_writeAllowed = true;
    if (changed)
        scheduleSave();
    if (changed || index != before.activeIndex())
        emitTabsChanged();
    return true;
}

bool RoomTabsController::canOpenInNewTab(const QString &roomId) const
{
    if (!m_enabled
        || !lightning::WorkspaceState::validRoomId(roomId))
        return false;
    for (int i = 0; i < m_state.count(); ++i) {
        if (m_state.tabAt(i).room == roomId)
            return true;
    }
    return m_state.count() < lightning::WorkspaceState::kMaxTabs;
}

bool RoomTabsController::setThread(const QString &roomId,
                                    const QString &thread,
                                    bool threadPanel)
{
    if (!m_enabled || roomId.isEmpty())
        return false;
    const bool changed = m_state.setThread(roomId, thread, threadPanel);
    if (changed) {
        m_writeAllowed = true;
        scheduleSave();
        emitTabsChanged();
    }
    return changed;
}

void RoomTabsController::captureAnchor(const QString &roomId)
{
    if (!m_enabled || roomId.isEmpty())
        return;
    if (!m_anchorCandidateRoom.isEmpty()
        && m_anchorCandidateRoom != roomId) {
        return;
    }
    if (m_state.setAnchor(roomId, m_anchorCandidate)) {
        scheduleSave();
        emitTabsChanged();
    }
}

void RoomTabsController::noteAnchorCandidate(const QString &eventId,
                                             const QString &roomId)
{
    m_anchorCandidate =
        eventId.isEmpty() || lightning::WorkspaceState::validEventId(eventId)
            ? eventId : QString();
    m_anchorCandidateRoom = roomId;
}

void RoomTabsController::pruneUnjoined(
    const std::function<bool(const QString &)> &joined)
{
    if (!m_enabled || !joined)
        return;
    const lightning::WorkspaceState before = m_state;
    m_state.prune(joined);
    if (m_state != before) {
        scheduleSave();
        emitTabsChanged();
    }
}

void RoomTabsController::activateTab(int index)
{
    if (!m_enabled || index < 0 || index >= m_state.count())
        return;
    m_writeAllowed = true;
    m_state.select(index);
    scheduleSave();
    emitTabsChanged();
    emitActivation(index);
}

void RoomTabsController::moveTab(int from, int to)
{
    if (!m_enabled || !m_state.move(from, to))
        return;
    m_writeAllowed = true;
    scheduleSave();
    emitTabsChanged();
}

void RoomTabsController::closeTab(int index)
{
    if (!m_enabled || index < 0 || index >= m_state.count())
        return;
    const bool wasActive = index == m_state.activeIndex();
    m_writeAllowed = true;
    m_state.close(index);
    scheduleSave();
    emitTabsChanged();
    if (wasActive && m_state.activeIndex() >= 0)
        emitActivation(m_state.activeIndex());
}

void RoomTabsController::activateNext()
{
    if (!m_enabled || m_state.count() < 2)
        return;
    activateTab((m_state.activeIndex() + 1) % m_state.count());
}

void RoomTabsController::activatePrevious()
{
    if (!m_enabled || m_state.count() < 2)
        return;
    activateTab((m_state.activeIndex() - 1 + m_state.count())
                % m_state.count());
}

void RoomTabsController::closeActiveTab()
{
    if (m_enabled && m_state.activeIndex() >= 0)
        closeTab(m_state.activeIndex());
}

void RoomTabsController::emitActivation(int index)
{
    const lightning::WorkspaceState::Tab tab = m_state.tabAt(index);
    if (tab.room.isEmpty())
        return;
    Q_EMIT activationRequested(index, tab.room, tab.thread, tab.anchor,
                               tab.threadPanel);
}
