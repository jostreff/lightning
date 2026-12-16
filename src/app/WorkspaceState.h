#pragma once

#include <QByteArray>
#include <QList>
#include <QString>

#include <functional>

namespace lightning {

// Persistent room-tab layout for one account. A tab is one room plus its
// thread panel and reading anchor; the list is bounded. Pure state, including
// the accounts/<slug>/workspace JSON, so it is testable without Qt GUI.
class WorkspaceState
{
public:
    static constexpr int kMaxTabs = 8;
    static constexpr int kMaxJsonBytes = 8 * 1024;

    struct Tab {
        QString room;
        QString thread;
        QString anchor;
        bool threadPanel = false;
        bool operator==(const Tab &) const = default;
    };

    struct LoadResult;

    int count() const { return int(m_tabs.size()); }
    bool isEmpty() const { return m_tabs.isEmpty(); }
    int activeIndex() const { return m_active; }
    Tab tabAt(int index) const { return m_tabs.value(index); }
    Tab activeTab() const { return m_tabs.value(m_active); }
    const QList<Tab> &tabs() const { return m_tabs; }

    // Existing room -> activate it; else replace the active tab's room.
    // Returns the active index, or -1 for an invalid room id.
    int activateRoom(const QString &room);
    // Existing room -> activate it; else append when there is room.
    // Returns -1 when the room is invalid or the list is full.
    int openInNewTab(const QString &room);
    void select(int index);
    bool move(int from, int to);
    int close(int index);
    void clear();

    bool setThread(const QString &room, const QString &thread, bool panel);
    bool setAnchor(const QString &room, const QString &anchor);
    void prune(const std::function<bool(const QString &room)> &keep);

    QByteArray toJson() const;
    static LoadResult fromJson(const QByteArray &json,
                               const QString &lastOpenedRoom);

    static bool validRoomId(const QString &room);
    static bool validEventId(const QString &eventId);

    bool operator==(const WorkspaceState &) const = default;

private:
    int indexOfRoom(const QString &room) const;

    QList<Tab> m_tabs;
    int m_active = -1;
};

struct WorkspaceState::LoadResult {
    WorkspaceState state;
    bool usable = false;
    bool newer = false;
};

}
