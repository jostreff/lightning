#include "app/PaneManager.h"

#include "app/ConversationPane.h"
#include "app/SettingsManager.h"
#include "matrix/MatrixClient.h"

#include <QCoreApplication>
#include <QLoggingCategory>
#include <QQuickWindow>
#include <QSet>

#include <algorithm>
#include <utility>

Q_LOGGING_CATEGORY(lcPanes, "lightning.panes")

PaneManager::PaneManager(QObject *parent)
    : QAbstractListModel(parent)
{
}

PaneManager::~PaneManager() = default;

void PaneManager::setRenderWindow(QQuickWindow *window)
{
    m_renderWindow = window;
    for (Entry &entry : m_entries) {
        if (entry.pane)
            applyRenderWindow(entry.pane);
    }
}

void PaneManager::applyRenderWindow(ConversationPane *pane)
{
    pane->timeline()->setReloadWindow(m_renderWindow);
    pane->timeline()->setDeferReloads(m_renderWindow != nullptr);
}

void PaneManager::restoreWhenTimelineLoaded(Entry &entry)
{
    if (!entry.pane || !entry.pane->pagination())
        return;
    const QString roomId = entry.pane->roomId();
    const int mode = m_returnMode ? m_returnMode() : 0;
    TimelineModel *timeline = entry.pane->timeline();
    if (!timeline->pendingReload()) {
        entry.pane->pagination()->restoreConversation(roomId, mode);
        return;
    }
    ConversationPane *pane = entry.pane;
    connect(timeline, &TimelineModel::deferredReloadApplied, this,
            [pane, roomId, mode](const QString &loadedRoom) {
                if (loadedRoom == roomId && pane->roomId() == roomId
                    && pane->timeline()->roomId() == roomId)
                    pane->pagination()->restoreConversation(roomId, mode);
            },
            Qt::SingleShotConnection);
}

void PaneManager::setPrimaryPane(ConversationPane *pane)
{
    m_primary = pane;
    if (!pane)
        return;
    beginResetModel();
    m_entries.clear();
    Entry entry;
    entry.pane = pane;
    entry.id = pane->paneId().isEmpty() ? QStringLiteral("p1") : pane->paneId();
    attachPane(pane);
    m_entries.append(entry);
    m_focusedId = entry.id;
    endResetModel();
}

void PaneManager::setPaneFactory(PaneFactory factory)
{
    m_factory = std::move(factory);
}

void PaneManager::setClient(MatrixClient *client)
{
    if (m_client == client)
        return;
    if (m_client)
        m_client->disconnect(this);
    m_client = client;
    m_offlineCachedRooms.clear();
    if (m_client) {
        connect(m_client, &MatrixClient::roomsChanged,
                this, &PaneManager::refreshAvailability);
        connect(m_client, &MatrixClient::initialSyncDoneChanged,
                this, &PaneManager::refreshAvailability);
        connect(m_client, &MatrixClient::connectionStateChanged,
                this, &PaneManager::refreshAvailability);
        connect(m_client, &MatrixClient::roomUpdated,
                this, &PaneManager::refreshAvailability);
    }
    refreshAvailability();
}

void PaneManager::setSettings(SettingsManager *settings)
{
    m_settings = settings;
}

void PaneManager::setReturnModeProvider(std::function<int()> provider)
{
    m_returnMode = std::move(provider);
}

void PaneManager::setAccountContextProvider(std::function<QString()> userId,
                                            std::function<quint64()> generation)
{
    m_accountUserId = std::move(userId);
    m_accountGeneration = std::move(generation);
}

int PaneManager::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : int(m_entries.size());
}

QVariant PaneManager::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_entries.size())
        return {};
    const Entry &entry = m_entries.at(index.row());
    switch (role) {
    case PaneRole:
        return QVariant::fromValue(entry.pane);
    case PaneIdRole:
        return entry.id;
    case SizeRole:
        return entry.size;
    case FocusedRole:
        return entry.id == m_focusedId;
    case RenderedRole:
        return entry.rendered;
    default:
        return {};
    }
}

QHash<int, QByteArray> PaneManager::roleNames() const
{
    return { { PaneRole, "pane" },
             { PaneIdRole, "paneId" },
             { SizeRole, "size" },
             { FocusedRole, "focused" },
             { RenderedRole, "rendered" } };
}

int PaneManager::indexOfEntry(const QString &paneId) const
{
    for (int i = 0; i < m_entries.size(); ++i) {
        if (m_entries.at(i).id == paneId)
            return i;
    }
    return -1;
}

ConversationPane *PaneManager::focusedPane() const
{
    const int index = indexOfEntry(m_focusedId);
    return index >= 0 ? m_entries.at(index).pane : nullptr;
}

QString PaneManager::focusedPaneId() const
{
    return m_focusedId;
}

ConversationPane *PaneManager::paneForId(const QString &paneId) const
{
    const int index = indexOfEntry(paneId);
    return index >= 0 ? m_entries.at(index).pane : nullptr;
}

ConversationPane *PaneManager::paneForRoom(const QString &roomId) const
{
    if (roomId.isEmpty())
        return nullptr;
    for (const Entry &entry : m_entries) {
        if (entry.pane && entry.pane->roomId() == roomId)
            return entry.pane;
    }
    return nullptr;
}

QString PaneManager::paneIdForRoom(const QString &roomId) const
{
    if (roomId.isEmpty())
        return {};
    for (const Entry &entry : m_entries) {
        if (entry.pane && entry.pane->roomId() == roomId)
            return entry.id;
    }
    return {};
}

int PaneManager::paneIndex(const QString &paneId) const
{
    return indexOfEntry(paneId);
}

QString PaneManager::paneIdAt(int index) const
{
    if (index < 0 || index >= m_entries.size())
        return {};
    return m_entries.at(index).id;
}

QList<ConversationPane *> PaneManager::panes() const
{
    QList<ConversationPane *> out;
    out.reserve(m_entries.size());
    for (const Entry &entry : m_entries)
        out.append(entry.pane);
    return out;
}

bool PaneManager::isPaneVisible(const QString &paneId) const
{
    const int index = indexOfEntry(paneId);
    return index >= 0 && m_entries.at(index).visible && !m_settingsCovered;
}

bool PaneManager::isRendered(const QString &paneId) const
{
    const int index = indexOfEntry(paneId);
    return index >= 0 && m_entries.at(index).rendered;
}

bool PaneManager::paneAtLatest(const QString &paneId) const
{
    const int index = indexOfEntry(paneId);
    return index >= 0 && m_entries.at(index).atLatest;
}

bool PaneManager::paneHydrating(const QString &paneId) const
{
    const int index = indexOfEntry(paneId);
    return index >= 0 && m_entries.at(index).hydrating;
}

QStringList PaneManager::openRoomViewsForTest() const
{
    QStringList out;
    for (const QString &room : m_openRooms)
        out.append(room);
    out.sort();
    return out;
}

int PaneManager::visiblePaneCount() const
{
    int count = 0;
    for (const Entry &entry : m_entries) {
        if (entry.visible)
            ++count;
    }
    return count;
}

QStringList PaneManager::targetRoomIds() const
{
    QStringList out;
    for (const Entry &entry : m_entries) {
        const QString room = entry.pane ? entry.pane->roomId() : QString();
        if (!room.isEmpty() && !out.contains(room))
            out.append(room);
    }
    return out;
}

QStringList PaneManager::visibleRoomsAtLatest() const
{
    QStringList out;
    for (const Entry &entry : m_entries) {
        if (m_settingsCovered || !entry.visible || !entry.atLatest || !entry.pane)
            continue;
        const QString room = entry.pane->roomId();
        if (!room.isEmpty() && !out.contains(room))
            out.append(room);
    }
    return out;
}

QString PaneManager::focusedRoom() const
{
    ConversationPane *pane = focusedPane();
    return pane ? pane->roomId() : QString();
}

void PaneManager::syncThread(Entry &entry)
{
    if (!entry.pane)
        return;
    ThreadController *thread = entry.pane->thread();
    const RoomInfo info = m_client ? m_client->roomInfo(entry.pane->roomId())
                                   : RoomInfo{};
    if (!thread || !entry.visible || m_settingsCovered
        || entry.pane->availability() != ConversationPane::Available
        || info.id.isEmpty() || info.membership != RoomInfo::Joined) {
        if (thread && thread->active()) {
            thread->close();
            entry.pane->advanceThreadComposerGeneration();
        }
        return;
    }
    if (entry.threadRoot.isEmpty()) {
        if (entry.panelOwned && thread->active())
            thread->close();
        return;
    }
    if (thread->active() && thread->roomId() == entry.pane->roomId()
        && thread->rootEventId() == entry.threadRoot)
        return;
    thread->openThread(entry.pane->roomId(), entry.threadRoot);
    entry.pane->advanceThreadComposerGeneration();
}

void PaneManager::hideEntry(Entry &entry, bool keepTimeline)
{
    if (!entry.pane)
        return;
    entry.visible = false;
    entry.retained = false;
    entry.pane->setVisible(false);
    if (entry.pane->readReceipts()) {
        if (entry.atLatest && !entry.pane->roomId().isEmpty())
            entry.pane->pagination()->saveFollowingLatest(entry.pane->roomId());
        entry.pane->readReceipts()->flushFullyReadMarker();
        entry.pane->readReceipts()->setTimelineVisible(false);
    }
    if (entry.pane->thread() && entry.pane->thread()->active()) {
        entry.pane->thread()->close();
        entry.pane->advanceThreadComposerGeneration();
    }
    if (keepTimeline) {
        // Settings cover must not rehydrate the room on return.
        entry.timelineHeld = true;
        return;
    }
    entry.timelineHeld = false;
    entry.pane->timeline()->setRoomId(QString());
}

void PaneManager::showEntry(Entry &entry)
{
    if (!entry.pane || entry.pane->roomId().isEmpty()
        || entry.pane->availability() != ConversationPane::Available)
        return;
    entry.visible = true;
    const bool held = (entry.retained || entry.timelineHeld)
        && entry.pane->timeline()->roomId() == entry.pane->roomId();
    entry.retained = false;
    entry.pane->timeline()->setRoomId(entry.pane->roomId());
    entry.timelineHeld = true;
    entry.pane->setVisible(true);
    // Only the timeline's presentation gate can make it read-visible.
    if (!held)
        restoreWhenTimelineLoaded(entry);
}

// Settings covers panes without unloading model, scroll or backend views.
void PaneManager::coverEntry(Entry &entry)
{
    if (!entry.pane)
        return;
    entry.timelineHeld = true;
    entry.pane->setVisible(false);
    if (entry.pane->readReceipts()) {
        if (entry.atLatest && !entry.pane->roomId().isEmpty())
            entry.pane->pagination()->saveFollowingLatest(entry.pane->roomId());
        entry.pane->readReceipts()->flushFullyReadMarker();
        entry.pane->readReceipts()->setTimelineVisible(false);
    }
    if (entry.pane->thread() && entry.pane->thread()->active()) {
        entry.pane->thread()->close();
        entry.pane->advanceThreadComposerGeneration();
    }
}

void PaneManager::uncoverEntry(Entry &entry)
{
    if (entry.pane)
        entry.pane->setVisible(true);
}

void PaneManager::attachPane(ConversationPane *pane)
{
    if (!pane || m_attached.contains(pane))
        return;
    m_attached.insert(pane);
    applyRenderWindow(pane);
    if (ThreadController *thread = pane->thread()) {
        connect(thread, &ThreadController::stateChanged, this,
                [this, pane, thread] {
            // A room pane's side thread is owned by the panel, not the pane.
            if (pane->threadRootId().isEmpty())
                return;
            for (Entry &entry : m_entries) {
                if (entry.pane != pane)
                    continue;
                if (thread->state() == ThreadController::Failed
                    && !pane->threadRootId().isEmpty())
                    entry.threadFailed = true;
                else if (thread->state() == ThreadController::Ready)
                    entry.threadFailed = false;
                break;
            }
            refreshAvailability();
        });
    }
}

void PaneManager::noteMembershipLoss(const QString &roomId, const QString &loss)
{
    if (roomId.isEmpty())
        return;
    const QString reason = loss == QLatin1String("banned")
        ? QStringLiteral("banned") : QStringLiteral("left");
    for (Entry &entry : m_entries) {
        if (entry.pane && entry.pane->roomId() == roomId)
            entry.membershipLoss = reason;
    }
    refreshAvailability();
}

void PaneManager::evaluateAvailability(Entry &entry)
{
    if (!entry.pane)
        return;
    const QString room = entry.pane->roomId();
    if (room.isEmpty()) {
        entry.pane->setAvailability(ConversationPane::Available);
        return;
    }
    const RoomInfo info = m_client ? m_client->roomInfo(room) : RoomInfo{};
    if (m_client && m_client->initialSyncDone())
        m_offlineCachedRooms.clear();
    // A session restored offline reads its cached rooms until the first sync completes.
    const bool offlineCached = m_client && !info.id.isEmpty()
        && info.membership == RoomInfo::Joined
        && (m_client->connectionState() == MatrixClient::Offline
            || m_offlineCachedRooms.contains(room));
    if (offlineCached && !m_client->initialSyncDone())
        m_offlineCachedRooms.insert(room);
    if (!m_client || (!m_client->initialSyncDone() && !offlineCached)) {
        entry.pane->setAvailability(ConversationPane::Loading);
        return;
    }
    if (!info.id.isEmpty() && info.membership == RoomInfo::Joined)
        entry.membershipLoss.clear();
    if (!entry.membershipLoss.isEmpty()) {
        entry.pane->setAvailability(ConversationPane::Unavailable, entry.membershipLoss);
        return;
    }
    if (info.id.isEmpty()) {
        entry.pane->setAvailability(ConversationPane::Unavailable,
                                    QStringLiteral("unknown"));
        return;
    }
    switch (info.membership) {
    case RoomInfo::Joined:
        if (!entry.pane->threadRootId().isEmpty() && entry.threadFailed)
            entry.pane->setAvailability(ConversationPane::Unavailable,
                                        QStringLiteral("thread_failed"));
        else
            entry.pane->setAvailability(ConversationPane::Available);
        return;
    case RoomInfo::Invited:
    case RoomInfo::Knocked:
        entry.pane->setAvailability(ConversationPane::Unavailable,
                                    QStringLiteral("invited"));
        return;
    case RoomInfo::Banned:
        entry.pane->setAvailability(ConversationPane::Unavailable,
                                    QStringLiteral("banned"));
        return;
    case RoomInfo::Left:
        break;
    }
    entry.pane->setAvailability(ConversationPane::Unavailable,
                                QStringLiteral("left"));
}

void PaneManager::refreshAvailability()
{
    if (m_suppressRefresh)
        return;
    if (m_refreshing) {
        m_refreshAgain = true;
        return;
    }
    m_refreshing = true;
    do {
        m_refreshAgain = false;
        for (Entry &entry : m_entries)
            evaluateAvailability(entry);
        rebuildVisibility();
    } while (m_refreshAgain);
    m_refreshing = false;
}

void PaneManager::rebuildVisibility()
{
    for (Entry &entry : m_entries) {
        const bool wanted = m_mainScreenShown && entry.rendered && entry.pane
            && !entry.pane->roomId().isEmpty()
            && entry.pane->availability() == ConversationPane::Available;
        const bool retainable = entry.rendered && entry.pane
            && !entry.pane->roomId().isEmpty()
            && entry.pane->availability() == ConversationPane::Available;
        if (wanted && !entry.visible)
            showEntry(entry);
        else if (entry.retained && !retainable)
            hideEntry(entry);
        else if (!wanted && entry.visible) {
            if (!m_mainScreenShown && entry.rendered && entry.pane
                && !entry.pane->roomId().isEmpty()
                && entry.pane->availability() == ConversationPane::Available) {
                // Screen hidden only: presentation stops, timeline and
                // backend view stay open until the main screen returns.
                entry.visible = false;
                entry.retained = true;
                entry.timelineHeld = true;
                entry.pane->setVisible(false);
                if (entry.pane->readReceipts()) {
                    entry.pane->readReceipts()->flushFullyReadMarker();
                    entry.pane->readReceipts()->setTimelineVisible(false);
                }
                if (entry.pane->thread() && entry.pane->thread()->active()) {
                    entry.pane->thread()->close();
                    entry.pane->advanceThreadComposerGeneration();
                }
            } else
                hideEntry(entry);
        }
        else if (!wanted && !entry.retained && entry.pane
                 && !entry.pane->roomId().isEmpty()) {
            entry.pane->setVisible(false);
            entry.pane->readReceipts()->setTimelineVisible(false);
            if (!m_settingsCovered) {
                entry.timelineHeld = false;
                entry.pane->timeline()->setRoomId(QString());
            } else {
                entry.timelineHeld = true;
            }
        }
        if (entry.visible && entry.pane) {
            if (m_settingsCovered && entry.pane->isVisible())
                coverEntry(entry);
            else if (!m_settingsCovered && !entry.pane->isVisible())
                uncoverEntry(entry);
        }
    }
    rebuildBackendViews();
    for (Entry &entry : m_entries) {
        if (entry.visible)
            syncThread(entry);
    }
}

void PaneManager::rebuildBackendViews()
{
    QHash<QString, int> desired;
    QString soleRoom;
    for (const Entry &entry : m_entries) {
        const bool open = entry.visible || entry.retained
            || (m_settingsCovered && entry.timelineHeld
                && entry.pane && entry.pane->timeline()
                && entry.pane->timeline()->roomId() == entry.pane->roomId());
        if (!open || !entry.pane || entry.pane->roomId().isEmpty())
            continue;
        ++desired[entry.pane->roomId()];
        soleRoom = entry.pane->roomId();
    }

    const QSet<QString> openSnapshot = m_openRooms;
    for (const QString &room : openSnapshot) {
        if (desired.contains(room))
            continue;
        if (m_client)
            m_client->closeRoomView(room);
        m_openRooms.remove(room);
    }

    const int visiblePanes = visiblePaneCount();
    if (visiblePanes >= 2) {
        m_pendingSingleOpen.clear();
        for (auto it = desired.cbegin(); it != desired.cend(); ++it) {
            if (m_openRooms.contains(it.key()))
                continue;
            if (m_client && m_client->openRoomView(it.key()))
                m_openRooms.insert(it.key());
        }
    } else if (visiblePanes == 1) {
        const bool enteringSingle = m_lastVisibleCount != 1;
        if (!m_openRooms.contains(soleRoom)
            && (m_pendingSingleOpen == soleRoom
                || (enteringSingle && m_everVisible)
                || m_entries.size() > 1)) {
            if (m_client && m_client->openRoomView(soleRoom)) {
                m_openRooms.insert(soleRoom);
                m_pendingSingleOpen.clear();
            } else {
                m_pendingSingleOpen = soleRoom;
            }
        } else if (m_openRooms.contains(soleRoom)) {
            m_pendingSingleOpen.clear();
        }
    } else {
        m_pendingSingleOpen.clear();
    }

    const bool soleUnavailable = m_entries.size() == 1 && desired.isEmpty()
        && m_entries.first().pane
        && !m_entries.first().pane->roomId().isEmpty()
        && m_entries.first().pane->availability()
               == ConversationPane::Unavailable;
    if (soleUnavailable) {
        if (m_client && !m_singleTimelineReleased)
            m_client->closeRoomTimeline();
        m_singleTimelineReleased = true;
    } else {
        m_singleTimelineReleased = false;
    }

    m_roomRefs = desired;
    m_lastVisibleCount = visiblePanes;
    if (visiblePanes > 0)
        m_everVisible = true;
}

void PaneManager::releaseAllViews()
{
    if (m_client) {
        for (const QString &room : std::as_const(m_openRooms))
            m_client->closeRoomView(room);
    }
    m_openRooms.clear();
    m_roomRefs.clear();
    m_pendingSingleOpen.clear();
    m_lastVisibleCount = 0;
    m_everVisible = false;
}

void PaneManager::applyWorkspace(const WorkspaceSet::Workspace &workspace)
{
    if (workspace.panes.isEmpty() || !m_primary)
        return;

    const QList<WorkspaceSet::PaneRecord> records = workspace.panes;
    QHash<QString, ConversationPane *> reusable;
    QHash<ConversationPane *, Entry> previous;
    for (const Entry &entry : std::as_const(m_entries)) {
        previous.insert(entry.pane, entry);
        if (entry.pane)
            reusable.insert(entry.id, entry.pane);
    }

    QList<Entry> next;
    next.reserve(records.size());
    const bool primarySurvives = std::any_of(records.cbegin(), records.cend(),
        [&reusable, this](const WorkspaceSet::PaneRecord &record) {
            return reusable.value(record.id) == m_primary;
        });
    bool primaryUsed = false;
    for (const WorkspaceSet::PaneRecord &record : records) {
        Entry entry;
        if (reusable.contains(record.id))
            entry.pane = reusable.take(record.id);
        if (!entry.pane && !primaryUsed && !primarySurvives) {
            entry.pane = m_primary;
            primaryUsed = true;
        } else if (!entry.pane && m_factory) {
            entry.pane = m_factory(record.id);
        }
        if (!entry.pane)
            continue;
        if (entry.pane == m_primary)
            primaryUsed = true;
        else
            entry.pane->setParent(this);
        entry.id = record.id;
        entry.size = record.size;
        entry.threadRoot = record.thread;
        entry.panelOwned = record.threadPanel;
        if (previous.contains(entry.pane)) {
            const Entry old = previous.value(entry.pane);
            entry.visible = old.visible;
            entry.retained = old.retained;
            entry.rendered = old.rendered;
            entry.atLatest = old.atLatest;
            entry.hydrating = old.hydrating;
            entry.threadFailed = old.threadFailed;
        }
        attachPane(entry.pane);
        next.append(entry);
    }
    if (next.isEmpty())
        return;
    if (!primaryUsed)
        next.first().pane = m_primary;

    // Thread closes below emit stateChanged; rebuilding now would show a pane
    // that is being removed.
    m_suppressRefresh = true;
    QSet<ConversationPane *> kept;
    for (const Entry &entry : std::as_const(next))
        kept.insert(entry.pane);
    QList<ConversationPane *> leftovers;
    for (const Entry &entry : std::as_const(m_entries)) {
        if (entry.pane && entry.pane != m_primary
            && !kept.contains(entry.pane))
            leftovers.append(entry.pane);
    }
    for (ConversationPane *pane : std::as_const(reusable)) {
        if (pane != m_primary && !kept.contains(pane)
            && !leftovers.contains(pane))
            leftovers.append(pane);
    }

    QHash<ConversationPane *, QString> oldRooms;
    QHash<ConversationPane *, QString> oldThreads;
    for (const Entry &entry : std::as_const(m_entries)) {
        oldRooms.insert(entry.pane, entry.pane ? entry.pane->roomId() : QString());
        oldThreads.insert(entry.pane,
                          entry.pane ? entry.pane->threadRootId() : QString());
    }
    for (ConversationPane *pane : std::as_const(leftovers)) {
        if (pane) {
            pane->advanceComposerGeneration();
            pane->advanceThreadComposerGeneration();
        }
        for (Entry &entry : m_entries) {
            if (entry.pane == pane)
                hideEntry(entry);
        }
    }

    ConversationPane *oldFocusedPane = focusedPane();
    const QString oldFocus = m_focusedId;
    const QString oldFocusedRoom = focusedRoom();

    // Closing a pane only removes rows; a reset would recreate every
    // surviving pane's delegate.
    bool pureRemoval = next.size() < m_entries.size()
        && next.size() == records.size();
    int adoptedIndex = -1;
    if (pureRemoval) {
        QSet<QString> nextIds;
        for (const Entry &entry : std::as_const(next))
            nextIds.insert(entry.id);
        bool primaryRowRemoved = false;
        for (const Entry &entry : std::as_const(m_entries)) {
            if (entry.pane == m_primary && !nextIds.contains(entry.id))
                primaryRowRemoved = true;
        }
        int cursor = 0;
        for (int i = 0; i < next.size() && pureRemoval; ++i) {
            const Entry &wanted = next.at(i);
            const WorkspaceSet::PaneRecord &record = records.at(i);
            const QString nextThread =
                (!record.threadPanel && !record.thread.isEmpty())
                    ? record.thread : QString();
            bool found = false;
            for (int j = cursor; j < m_entries.size(); ++j) {
                const Entry &old = m_entries.at(j);
                if (old.id != wanted.id)
                    continue;
                found = true;
                cursor = j + 1;
                if (old.pane == wanted.pane) {
                    pureRemoval = wanted.pane
                        && wanted.pane->paneId() == wanted.id
                        && oldRooms.value(wanted.pane) == record.room
                        && oldThreads.value(wanted.pane) == nextThread
                        && previous.value(wanted.pane).threadRoot
                            == record.thread
                        && previous.value(wanted.pane).panelOwned
                            == record.threadPanel;
                } else if (wanted.pane == m_primary && primaryRowRemoved
                           && adoptedIndex < 0) {
                    // Closing the primary's own row: it adopts this row.
                    adoptedIndex = i;
                } else {
                    pureRemoval = false;
                }
                break;
            }
            pureRemoval = pureRemoval && found;
        }
    }
    if (pureRemoval) {
        QSet<QString> keptIds;
        for (const Entry &entry : std::as_const(next))
            keptIds.insert(entry.id);
        for (int row = int(m_entries.size()) - 1; row >= 0; --row) {
            if (keptIds.contains(m_entries.at(row).id))
                continue;
            beginRemoveRows({}, row, row);
            m_entries.removeAt(row);
            endRemoveRows();
        }
        for (int i = 0; i < m_entries.size(); ++i) {
            if (i != adoptedIndex) {
                m_entries[i].size = records.at(i).size;
                continue;
            }
            m_entries[i] = next.at(i);
            Entry &entry = m_entries[i];
            ConversationPane *pane = entry.pane;
            if (pane->paneId() != entry.id)
                pane->setPaneId(entry.id);
            const WorkspaceSet::PaneRecord &record = records.at(i);
            const QString nextThread =
                (!record.threadPanel && !record.thread.isEmpty())
                    ? record.thread : QString();
            if (oldRooms.value(pane, QString()) != record.room
                || oldThreads.value(pane, QString()) != nextThread
                || previous.value(pane).threadRoot != record.thread) {
                entry.atLatest = false;
                entry.hydrating = false;
                entry.threadFailed = false;
            }
            if (oldRooms.value(pane) != record.room)
                entry.membershipLoss.clear();
            pane->setTarget(record.room, nextThread);
            if (!entry.visible && !entry.retained) {
                pane->timeline()->setRoomId(QString());
            } else if (entry.visible) {
                const bool changed =
                    oldRooms.value(pane, QString()) != record.room
                    || oldThreads.value(pane, QString())
                        != pane->threadRootId();
                if (changed) {
                    if (pane->roomId().isEmpty()) {
                        hideEntry(entry);
                    } else {
                        pane->timeline()->setRoomId(pane->roomId());
                        syncThread(entry);
                        if (pane->pagination()) {
                            const int mode = m_returnMode ? m_returnMode() : 0;
                            pane->pagination()->restoreConversation(
                                pane->roomId(), mode);
                        }
                    }
                }
            }
            evaluateAvailability(entry);
        }
        m_focusedId = indexOfEntry(workspace.focus) >= 0
            ? workspace.focus : m_entries.first().id;
        Q_EMIT dataChanged(index(0, 0), index(int(m_entries.size()) - 1, 0),
                           { PaneRole, SizeRole, FocusedRole });
        for (ConversationPane *pane : std::as_const(leftovers)) {
            m_attached.remove(pane);
            pane->deleteLater();
        }
        Q_EMIT countChanged();
        m_suppressRefresh = false;
        refreshAvailability();
        if (oldFocusedPane != focusedPane() || oldFocus != m_focusedId
            || oldFocusedRoom != focusedRoom())
            Q_EMIT focusedPaneChanged();
        return;
    }

    beginResetModel();
    m_entries = next;
    for (int i = 0; i < m_entries.size(); ++i) {
        Entry &entry = m_entries[i];
        if (!entry.pane)
            continue;
        if (entry.pane->paneId() != entry.id)
            entry.pane->setPaneId(entry.id);
        const WorkspaceSet::PaneRecord &record = records.at(i);
        const bool threadTarget = !record.threadPanel && !record.thread.isEmpty();
        const QString nextThread = threadTarget ? record.thread : QString();
        if (oldRooms.value(entry.pane, QString()) != record.room
            || oldThreads.value(entry.pane, QString()) != nextThread
            || previous.value(entry.pane).threadRoot != record.thread) {
            entry.atLatest = false;
            entry.hydrating = false;
            entry.threadFailed = false;
        }
        if (oldRooms.value(entry.pane) != record.room)
            entry.membershipLoss.clear();
        entry.pane->setTarget(record.room, nextThread);
        if (!entry.visible && !entry.retained) {
            entry.timelineHeld = false;
            entry.pane->timeline()->setRoomId(QString());
        } else if (entry.visible) {
            const bool changed =
                oldRooms.value(entry.pane, QString()) != record.room
                || oldThreads.value(entry.pane, QString())
                    != entry.pane->threadRootId();
            if (changed) {
                if (entry.pane->roomId().isEmpty()) {
                    hideEntry(entry);
                } else {
                    entry.timelineHeld = true;
                    entry.pane->timeline()->setRoomId(entry.pane->roomId());
                    syncThread(entry);
                    restoreWhenTimelineLoaded(entry);
                }
            }
        }
        evaluateAvailability(entry);
    }
    m_focusedId = indexOfEntry(workspace.focus) >= 0
        ? workspace.focus : m_entries.first().id;
    endResetModel();

    for (ConversationPane *pane : std::as_const(leftovers)) {
        m_attached.remove(pane);
        pane->deleteLater();
    }

    Q_EMIT countChanged();
    m_suppressRefresh = false;
    refreshAvailability();
    if (oldFocusedPane != focusedPane() || oldFocus != m_focusedId
        || oldFocusedRoom != focusedRoom())
        Q_EMIT focusedPaneChanged();
}

void PaneManager::setPaneSizes(const QList<WorkspaceSet::PaneRecord> &panes)
{
    for (const WorkspaceSet::PaneRecord &pane : panes) {
        const int row = indexOfEntry(pane.id);
        if (row < 0 || qFuzzyCompare(m_entries.at(row).size, pane.size))
            continue;
        m_entries[row].size = pane.size;
        Q_EMIT dataChanged(index(row), index(row), {SizeRole});
    }
}

bool PaneManager::focusPane(const QString &paneId)
{
    const int index = indexOfEntry(paneId);
    if (m_suppressRefresh || index < 0 || paneId == m_focusedId)
        return false;
    const QString previous = std::exchange(m_focusedId, paneId);
    const int oldIndex = indexOfEntry(previous);
    if (oldIndex >= 0) {
        const QModelIndex idx = this->index(oldIndex, 0);
        Q_EMIT dataChanged(idx, idx, { FocusedRole });
    }
    const QModelIndex idx = this->index(index, 0);
    Q_EMIT dataChanged(idx, idx, { FocusedRole });
    Q_EMIT focusedPaneChanged();
    return true;
}

bool PaneManager::focusNextPane()
{
    if (m_entries.size() < 2)
        return false;
    const int index = indexOfEntry(m_focusedId);
    if (index < 0)
        return false;
    return focusPane(m_entries.at((index + 1) % m_entries.size()).id);
}

bool PaneManager::focusPreviousPane()
{
    if (m_entries.size() < 2)
        return false;
    const int index = indexOfEntry(m_focusedId);
    if (index < 0)
        return false;
    return focusPane(
        m_entries.at((index - 1 + m_entries.size()) % m_entries.size()).id);
}

void PaneManager::setPaneTarget(const QString &paneId, const QString &room,
                                const QString &threadRoot)
{
    const int index = indexOfEntry(paneId);
    if (index < 0)
        return;
    Entry &entry = m_entries[index];
    if (!entry.pane)
        return;
    if (entry.pane->roomId() == room && entry.pane->threadRootId() == threadRoot)
        return;
    entry.hydrating = false;
    m_suppressRefresh = true;
    entry.threadRoot = threadRoot;
    entry.threadFailed = false;
    entry.atLatest = false;
    entry.panelOwned = false;
    if (entry.pane->roomId() != room)
        entry.membershipLoss.clear();
    // Let the outgoing timeline persist its selection before the new target
    // resets the model.
    entry.pane->setTarget(room, threadRoot);
    m_suppressRefresh = false;
    refreshAvailability();
    const QModelIndex idx = this->index(index, 0);
    Q_EMIT dataChanged(idx, idx,
                       { PaneRole, PaneIdRole, FocusedRole, RenderedRole });
}

void PaneManager::setThreadPanel(const QString &paneId, const QString &root,
                                 bool open)
{
    const int index = indexOfEntry(paneId);
    if (index < 0)
        return;
    Entry &entry = m_entries[index];
    entry.threadRoot = open ? root : QString();
    entry.panelOwned = open;
    if (entry.visible) {
        if (!open && entry.pane && entry.pane->thread()->active())
            entry.pane->thread()->close();
        else
            syncThread(entry);
    }
    const QModelIndex idx = this->index(index, 0);
    Q_EMIT dataChanged(idx, idx, { PaneRole });
}

void PaneManager::setRenderedPanes(const QStringList &paneIds)
{
    bool changed = false;
    for (Entry &entry : m_entries) {
        const bool rendered = paneIds.contains(entry.id);
        if (entry.rendered != rendered) {
            entry.rendered = rendered;
            changed = true;
        }
    }
    if (!changed)
        return;
    refreshAvailability();
    if (!m_entries.isEmpty())
        Q_EMIT dataChanged(index(0, 0), index(int(m_entries.size()) - 1, 0),
                           { RenderedRole });
}

void PaneManager::setScreenVisibility(bool mainShown, bool settingsCovered)
{
    if (m_mainScreenShown == mainShown && m_settingsCovered == settingsCovered)
        return;
    m_mainScreenShown = mainShown;
    m_settingsCovered = settingsCovered;
    refreshAvailability();
}

void PaneManager::setPaneAtLatest(const QString &paneId, bool atLatest)
{
    const int index = indexOfEntry(paneId);
    if (index < 0)
        return;
    m_entries[index].atLatest = atLatest;
}

void PaneManager::setPaneHydrating(const QString &paneId, bool hydrating)
{
    const int index = indexOfEntry(paneId);
    if (index < 0)
        return;
    m_entries[index].hydrating = hydrating;
}

PaneSourceRef PaneManager::captureSource(const QString &paneId) const
{
    PaneSourceRef source;
    const int index = indexOfEntry(paneId);
    if (index < 0 || !m_entries.at(index).pane)
        return source;
    const Entry &entry = m_entries.at(index);
    source.accountUserId = m_accountUserId ? m_accountUserId() : QString();
    source.generation = m_accountGeneration ? m_accountGeneration() : 0;
    source.paneId = entry.id;
    source.roomId = entry.pane->roomId();
    if (entry.pane->threadRootId().isEmpty()) {
        source.composerGeneration = entry.pane->composerGeneration();
    } else {
        source.threadSource = true;
        source.threadRootId = entry.pane->threadRootId();
        source.composerGeneration = entry.pane->threadComposerGeneration();
    }
    return source;
}

PaneSourceRef PaneManager::captureThreadSource(const QString &paneId) const
{
    const int index = indexOfEntry(paneId);
    if (index < 0 || !m_entries.at(index).pane)
        return {};
    ConversationPane *pane = m_entries.at(index).pane;
    if (!pane->threadRootId().isEmpty())
        return captureSource(paneId);
    ThreadController *thread = pane->thread();
    if (!thread || !thread->active() || thread->roomId() != pane->roomId()
        || thread->rootEventId().isEmpty())
        return {};
    PaneSourceRef source;
    source.accountUserId = m_accountUserId ? m_accountUserId() : QString();
    source.generation = m_accountGeneration ? m_accountGeneration() : 0;
    source.paneId = m_entries.at(index).id;
    source.roomId = pane->roomId();
    source.threadRootId = thread->rootEventId();
    source.composerGeneration = pane->threadComposerGeneration();
    source.threadSource = true;
    return source;
}

ConversationPane *PaneManager::paneForSource(const PaneSourceRef &source) const
{
    if (source.paneId.isEmpty())
        return nullptr;
    const int index = indexOfEntry(source.paneId);
    if (index < 0 || !m_entries.at(index).pane)
        return nullptr;
    ConversationPane *pane = m_entries.at(index).pane;
    const QString account = m_accountUserId ? m_accountUserId() : QString();
    const quint64 generation = m_accountGeneration ? m_accountGeneration() : 0;
    if (source.accountUserId != account || source.generation != generation
        || source.paneId != pane->paneId()
        || source.roomId != pane->roomId())
        return nullptr;
    if (source.threadSource) {
        if (pane->threadRootId().isEmpty()) {
            ThreadController *thread = pane->thread();
            if (!thread || !thread->active()
                || thread->roomId() != pane->roomId()
                || thread->rootEventId() != source.threadRootId)
                return nullptr;
        } else if (pane->threadRootId() != source.threadRootId) {
            return nullptr;
        }
        if (source.composerGeneration != pane->threadComposerGeneration())
            return nullptr;
    } else {
        if (!pane->threadRootId().isEmpty()
            || source.composerGeneration != pane->composerGeneration())
            return nullptr;
    }
    return pane;
}

bool PaneManager::isCurrent(const PaneSourceRef &source) const
{
    return paneForSource(source) != nullptr;
}

PaneManager::OpenLimit PaneManager::openLimit() const
{
    if (!m_client || m_client->maxRoomViews() < 2)
        return OpenLimit::Backend;
    if (m_entries.size() >= WorkspaceSet::kMaxPanes)
        return OpenLimit::Count;
    return OpenLimit::None;
}

bool PaneManager::canOpenPane() const
{
    return openLimit() == OpenLimit::None;
}

QString PaneManager::paneLimitReason() const
{
    switch (openLimit()) {
    case OpenLimit::Backend:
        return tr("Side-by-side panes need the Matrix SDK backend.");
    case OpenLimit::Count:
        return tr("A workspace can show up to %n panes.", nullptr,
                  WorkspaceSet::kMaxPanes);
    case OpenLimit::None:
        break;
    }
    return {};
}

void PaneManager::clearForAccountSwitch()
{
    m_offlineCachedRooms.clear();
    m_settingsCovered = false;
    m_suppressRefresh = true;
    ConversationPane *oldFocused = focusedPane();
    for (Entry &entry : m_entries) {
        if (entry.pane && entry.pane->readReceipts()) {
            entry.pane->readReceipts()->flushFullyReadMarker();
            entry.pane->readReceipts()->setTimelineVisible(false);
        }
    }
    releaseAllViews();
    for (Entry &entry : m_entries) {
        if (entry.pane && entry.pane->thread())
            entry.pane->thread()->closeNow();
        if (entry.pane) {
            entry.pane->advanceComposerGeneration();
            entry.pane->advanceThreadComposerGeneration();
            entry.pane->setVisible(false);
        }
    }
    beginResetModel();
    QList<ConversationPane *> extras;
    for (const Entry &entry : std::as_const(m_entries)) {
        if (entry.pane && entry.pane != m_primary) {
            extras.append(entry.pane);
            entry.pane->setTarget(QString());
            entry.pane->timeline()->setRoomId(QString());
            entry.pane->composer()->clear();
            entry.pane->composer()->setClient(nullptr);
        }
    }
    m_entries.clear();
    m_focusedId.clear();
    if (m_primary) {
        m_primary->setTarget(QString());
        m_primary->timeline()->setRoomId(QString());
        m_primary->setAvailability(ConversationPane::Available);
        m_primary->composer()->clear();
        m_primary->setPaneId(QStringLiteral("p1"));
        Entry entry;
        entry.pane = m_primary;
        entry.id = QStringLiteral("p1");
        m_entries.append(entry);
        m_focusedId = entry.id;
    }
    endResetModel();
    for (ConversationPane *pane : std::as_const(extras)) {
        m_attached.remove(pane);
        pane->deleteLater();
    }
    m_suppressRefresh = false;
    Q_EMIT countChanged();
    if (oldFocused != m_primary)
        Q_EMIT focusedPaneChanged();
}
