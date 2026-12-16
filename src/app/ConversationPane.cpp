#include "app/ConversationPane.h"

#include "matrix/MediaHelpers.h"

#include <atomic>

namespace {
quint64 nextComposerGeneration()
{
    static std::atomic<quint64> serial{0};
    return ++serial;
}
}

ConversationPane::ConversationPane(QObject *parent)
    : QObject(parent)
    , m_timeline(std::make_unique<TimelineModel>(this))
    , m_timelineView(std::make_unique<ReverseListProxyModel>(this))
    , m_composer(std::make_unique<MessageComposer>(this))
    , m_richComposer(std::make_unique<RichComposerBridge>(this))
    , m_mentionSuggestions(std::make_unique<MentionSuggestionModel>(this))
    , m_pinned(std::make_unique<PinnedMessagesController>(this))
    , m_roomPolls(std::make_unique<RoomPollsController>(this))
    , m_openRoomPermissions(std::make_unique<OpenRoomPermissions>(this))
    , m_thread(std::make_unique<ThreadController>(this))
    , m_pagination(std::make_unique<PaginationController>(this))
    , m_readReceipts(std::make_unique<ReadReceiptCoordinator>(this))
    , m_timelineScroll(std::make_unique<TimelineScrollController>(this))
    , m_threadScroll(std::make_unique<TimelineScrollController>(this))
{
    m_composerGeneration = nextComposerGeneration();
    m_threadComposerGeneration = nextComposerGeneration();
    m_timelineView->setSourceModel(m_timeline.get());
    m_richComposer->setComposer(m_composer.get());
    connect(m_timeline.get(), &TimelineModel::threadFilterRootIdChanged, this,
            [this] {
                m_composer->setThreadTargetRootId(m_timeline->threadFilterRootId());
                if (m_timeline->threadFilterRootId().isEmpty())
                    m_thread->closeComposerList();
            });
    connect(m_timeline.get(), &TimelineModel::threadPresentationChanged, this,
            [this] {
                if (!m_timeline->threadRepliesInline()) {
                    m_composer->setThreadTargetRootId({});
                    m_thread->closeComposerList();
                }
            });
    connect(m_composer.get(), &MessageComposer::roomIdChanged, this, [this] {
        if (m_composer->roomId().isEmpty())
            m_thread->closeComposerList();
    });
    connect(m_thread.get(), &ThreadController::aboutToOpenThread, this,
            [this](const QString &roomId, const QString &rootId) {
                // Save the shared thread draft before the focused composer loads it.
                if (roomId == m_composer->roomId()
                    && rootId == m_composer->threadTargetRootId()
                    && m_timeline->threadFilterRootId().isEmpty())
                    m_composer->setThreadTargetRootId({});
            });
    connect(m_composer.get(), &MessageComposer::threadStateChanged,
            this, &ConversationPane::composerThreadPreviewChanged);
    connect(m_thread.get(), &ThreadController::listStateChanged,
            this, &ConversationPane::composerThreadPreviewChanged);
    connect(m_timeline.get(), &TimelineModel::countChanged,
            this, &ConversationPane::composerThreadPreviewChanged);
    connect(m_timeline.get(), &TimelineModel::modelReset,
            this, &ConversationPane::composerThreadPreviewChanged);
    connect(m_timeline.get(), &TimelineModel::dataChanged, this,
            [this](const QModelIndex &first, const QModelIndex &last) {
                const QString rootId = m_composer->sendThreadRootId();
                if (rootId.isEmpty())
                    return;
                for (int row = first.row(); row <= last.row(); ++row) {
                    if (m_timeline->eventIdAt(row) == rootId) {
                        Q_EMIT composerThreadPreviewChanged();
                        break;
                    }
                }
            });
    const auto syncRoomMentionAllowed = [this] {
        const bool allowed = m_mentionSuggestions->roomMentionAllowed();
        m_composer->setRoomMentionAllowed(allowed);
        m_thread->setRoomMentionAllowed(allowed);
    };
    connect(m_mentionSuggestions.get(),
            &MentionSuggestionModel::roomMentionAllowedChanged, this,
            syncRoomMentionAllowed);
    syncRoomMentionAllowed();
}

void ConversationPane::advanceComposerGeneration()
{
    m_composerGeneration = nextComposerGeneration();
}

void ConversationPane::advanceThreadComposerGeneration()
{
    m_threadComposerGeneration = nextComposerGeneration();
}

void ConversationPane::setVisible(bool visible)
{
    if (m_visible == visible)
        return;
    m_visible = visible;
    if (!visible)
        m_thread->closeComposerList();
    Q_EMIT visibleChanged();
}

void ConversationPane::setAvailability(int availability,
                                      const QString &reason)
{
    if (m_availability == availability && m_unavailableReason == reason)
        return;
    m_availability = availability;
    m_unavailableReason = reason;
    Q_EMIT availabilityChanged();
}

void ConversationPane::setTarget(const QString &roomId,
                                 const QString &threadRootId,
                                 bool applyLocalEffects)
{
    const bool changed = roomId != m_roomId || threadRootId != m_threadRootId;
    m_roomId = roomId;
    m_threadRootId = threadRootId;
    if (changed) {
        advanceComposerGeneration();
        advanceThreadComposerGeneration();
        Q_EMIT targetChanged();
    }
    if (!applyLocalEffects)
        return;
    m_thread->handleCurrentRoomChanged(roomId);
    m_timeline->setRoomId(roomId);
    m_composer->setRoomId(roomId);
    m_pagination->setRoomId(roomId);
    m_pinned->setRoomId(roomId);
    m_roomPolls->setRoomId(roomId);
    m_openRoomPermissions->setRoomId(roomId);
    m_mentionSuggestions->setRoomId(QString());
}

bool ConversationPane::canChooseComposerThread() const
{
    return !m_roomId.isEmpty() && m_roomId == m_composer->roomId()
        && m_roomId == m_timeline->roomId() && m_thread->supported()
        && !m_thread->active() && m_timeline->threadRepliesInline()
        && m_timeline->threadFilterRootId().isEmpty();
}

void ConversationPane::requestComposerThreadList()
{
    if (canChooseComposerThread())
        m_thread->requestComposerList(m_roomId);
}

bool ConversationPane::chooseComposerThread(const QString &rootEventId)
{
    if (!canChooseComposerThread())
        return false;
    m_composer->setThreadTargetRootId(rootEventId);
    // A reply restored with a draft must not override an explicit destination choice.
    if (m_composer->sendThreadRootId() != rootEventId)
        m_composer->cancelReplyOrEdit();
    if (rootEventId.isEmpty())
        m_thread->closeComposerList();
    else
        requestComposerThreadList();
    return true;
}

bool ConversationPane::selectComposerThread(const QString &rootEventId)
{
    if (!canChooseComposerThread())
        return false;
    if (rootEventId.isEmpty())
        return chooseComposerThread({});
    if (!rootEventId.startsWith(QLatin1Char('$')))
        return false;
    for (const QVariant &entry : m_thread->threadList()) {
        if (entry.toMap().value(QStringLiteral("rootEventId")).toString() == rootEventId)
            return chooseComposerThread(rootEventId);
    }
    return false;
}

bool ConversationPane::selectComposerThreadForMessage(const QString &stableId)
{
    if (!canChooseComposerThread())
        return false;
    const int row = m_timeline->rowForStableId(stableId);
    if (row < 0)
        return false;
    const TimelineEvent &event = m_timeline->events().at(row);
    if (event.isVirtual() || event.redacted || event.isLocalEcho
        || event.type == TimelineEvent::StateChange || event.type == TimelineEvent::CallEvent)
        return false;
    const QString rootId = event.threadRootId.isEmpty() ? event.eventId : event.threadRootId;
    return rootId.startsWith(QLatin1Char('$')) && chooseComposerThread(rootId);
}

QString ConversationPane::composerThreadPreview() const
{
    const QString rootId = m_composer->sendThreadRootId();
    if (rootId.isEmpty() || m_composer->roomId() != m_roomId
        || m_timeline->roomId() != m_roomId)
        return {};
    const int row = m_timeline->rowForStableId(rootId);
    if (row >= 0) {
        const TimelineEvent &event = m_timeline->events().at(row);
        if (event.redacted || event.mediaSpoiler || event.undecryptable)
            return {};
        return matrix::media::previewSnippet(m_timeline->replyPreviewForEvent(rootId));
    }
    for (const QVariant &entry : m_thread->threadList()) {
        const QVariantMap thread = entry.toMap();
        if (thread.value(QStringLiteral("rootEventId")).toString() == rootId)
            return matrix::media::previewSnippet(thread.value(QStringLiteral("rootPreview")).toString());
    }
    return {};
}
