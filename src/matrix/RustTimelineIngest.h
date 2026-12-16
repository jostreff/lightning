#pragma once

#include "matrix/RoomInfo.h"
#include "matrix/TimelineEvent.h"

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QPair>
#include <QString>

namespace matrix::rust_timeline {

struct DiffOutcome {
    enum Kind {
        Invalid,
        Appended,
        Prepended,
        Inserted,
        Changed,
        Removed,
        Cleared,
        Truncated,
        Reset,
    };

    Kind kind = Invalid;
    int index = -1;
    int length = -1;
    QList<TimelineEvent> items;
    // Folded row updates not already reported by kind/index/items.
    QList<QPair<int, TimelineEvent>> foldedChanges;

    bool liveRemoteInsert = false;
    bool becameDecrypted = false;
    bool becameRedacted = false;
    // Set op changed message content (body/formatted/media/type), not merely
    // receipts or reactions.
    bool sourceEdit = false;
};

TimelineEvent::Type rowTypeForMsgtype(const QString &msgtype);

void readPushVerdict(const QJsonObject &payload, TimelineEvent &event);

TimelineEvent syncEventFromPayload(const QJsonObject &obj, const QString &roomId);

enum class SyncRoute {
    MirrorAndAppend,
    // A room with no open timeline, but a row the mirror must not hold: a
    // thread reply (CLAUDE.md section 8: never a main-timeline row), an edit
    // (its "* " fallback), or a poll start (no answers until the SDK timeline
    // aggregates it). Still announced through eventAppended, de-duplicated by
    // id because the mirror cannot see it again.
    AppendUnmirrored,
    // The open room's thread reply. The live timeline hides threaded events,
    // so no diff will ever announce it; it goes out on liveEventObserved for
    // notifications and the Activity Center only, never to TimelineModel and
    // never into the mirror.
    ObserveOnly,
    PreviewOnly,
};
SyncRoute syncRouteFor(bool roomHasLiveTimeline, const TimelineEvent &event);

enum class SyncAppendResult {
    Appended,
    Inserted,
    ReplacedEcho,
    Duplicate,
    SkippedOld,
};

// Sync-routed events mirror exactly once: duplicate, echo replacement, or insert before trailing virtuals.
SyncAppendResult appendSyncEvent(QList<TimelineEvent> &mirror,
                                 const TimelineEvent &event, int *index);

// Open-room sync route: duplicate/echo resolve first; new rows land only at the tail.
SyncAppendResult appendSyncEventAtTail(QList<TimelineEvent> &mirror,
                                       const TimelineEvent &event, int *index);

TimelineEvent eventFromItemJson(const QJsonObject &item, const QString &roomId);

QList<TimelineEvent> eventsFromItemArray(const QJsonArray &items,
                                         const QString &roomId);

// The bridge's single decision for emitting eventEdited.
bool shouldEmitEventEdited(const DiffOutcome &outcome);

// Poll rows in a mirror, keyed by event id (item id when unset): the
// before-state the room-polls live poke is judged against.
struct PollFlags {
    bool ended = false;
    bool redacted = false;
};
QHash<QString, PollFlags> pollFlagsOf(const QList<TimelineEvent> &events);
// True when a diff item is a poll the mirror did not hold, or one whose
// ended/redacted flag turned true: tally-only updates do not count.
bool pollDiffChangesRoomPolls(const QHash<QString, PollFlags> &before,
                              const QList<TimelineEvent> &items);
DiffOutcome applyTimelineDiff(QList<TimelineEvent> &mirror,
                              const QJsonObject &diff,
                              const QString &roomId);

QHash<QString, MemberInfo> membersFromPayload(const QJsonArray &rows);

// Tracks which (room, room_generation) the C++ side accepts. Rust mints the
// generation; C++ adopts it from the timeline_reset of the most recently
// requested room and rejects everything else, so stale diffs (previous room,
// previous open, signed-out lifecycle) never mutate visible state.
class TimelineGenerationTracker
{
public:
    void seedLastGeneration(quint64 generation)
    {
        if (generation > m_lastGeneration)
            m_lastGeneration = generation;
    }

    void request(const QString &roomId)
    {
        m_requestedRoom = roomId;
        m_activeRoom.clear();
        m_generation = 0;
        m_reopening = m_lastGeneration != 0;
        ++m_requestSerial;
    }

    bool adoptReset(const QString &roomId, quint64 generation)
    {
        if (roomId.isEmpty() || roomId != m_requestedRoom || generation == 0)
            return false;
        // Rust mints a fresh generation for every request, so anything at or
        // below the last seen generation predates this request.
        if (generation <= m_lastGeneration)
            return false;
        m_activeRoom = roomId;
        m_generation = generation;
        m_lastGeneration = generation;
        m_reopening = false;
        return true;
    }

    bool accepts(const QString &roomId, quint64 generation) const
    {
        return !m_activeRoom.isEmpty() && roomId == m_activeRoom
            && generation == m_generation;
    }

    void reset()
    {
        m_requestedRoom.clear();
        m_activeRoom.clear();
        m_generation = 0;
        m_lastGeneration = 0;
        m_reopening = false;
        m_requestSerial = 0;
    }

    QString activeRoom() const { return m_activeRoom; }
    QString requestedRoom() const { return m_requestedRoom; }
    quint64 generation() const { return m_generation; }
    quint64 lastGeneration() const { return m_lastGeneration; }
    bool isReopening() const { return m_reopening; }
    quint64 requestSerial() const { return m_requestSerial; }
    bool hasActiveTimeline() const { return !m_activeRoom.isEmpty(); }
    bool readyForPagination(const QString &roomId) const
    {
        return !roomId.isEmpty() && roomId == m_activeRoom
            && m_generation != 0;
    }

private:
    QString m_requestedRoom;
    QString m_activeRoom;
    quint64 m_generation = 0;
    quint64 m_lastGeneration = 0;
    bool m_reopening = false;
    quint64 m_requestSerial = 0;
};

}
