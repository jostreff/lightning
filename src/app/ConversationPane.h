#pragma once

#include "app/OpenRoomPermissions.h"
#include "app/PinnedMessagesController.h"
#include "app/RoomPollsController.h"
#include "app/RichComposerBridge.h"
#include "models/MentionSuggestionModel.h"
#include "models/MessageComposer.h"
#include "models/PaginationController.h"
#include "models/ReadReceiptCoordinator.h"
#include "models/ReverseListProxyModel.h"
#include "models/TimelineModel.h"
#include "models/TimelineScrollController.h"
#include "threads/ThreadController.h"

#include <QAbstractItemModel>
#include <QObject>
#include <QString>
#include <QtQmlIntegration/qqmlintegration.h>

#include <memory>

// One conversation shown in the UI: its room (or thread) plus the timeline,
// composer and controllers that belong to it. ws-1 has exactly one, exposed
// as app.focusedPane.
class ConversationPane : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("ConversationPane is exposed via app.focusedPane")
    Q_PROPERTY(QString paneId READ paneId CONSTANT)
    Q_PROPERTY(QString roomId READ roomId NOTIFY targetChanged)
    Q_PROPERTY(QString threadRootId READ threadRootId NOTIFY targetChanged)
    Q_PROPERTY(bool visible READ isVisible NOTIFY visibleChanged)
    Q_PROPERTY(int availability READ availability NOTIFY availabilityChanged)
    Q_PROPERTY(QString unavailableReason READ unavailableReason
                   NOTIFY availabilityChanged)
    Q_PROPERTY(TimelineModel* timeline READ timeline CONSTANT)
    Q_PROPERTY(QAbstractItemModel* timelineView READ timelineView CONSTANT)
    Q_PROPERTY(MessageComposer* composer READ composer CONSTANT)
    Q_PROPERTY(QString composerThreadPreview READ composerThreadPreview
                   NOTIFY composerThreadPreviewChanged)
    Q_PROPERTY(QObject* richComposer READ richComposer CONSTANT)
    Q_PROPERTY(MentionSuggestionModel* mentionSuggestions
                   READ mentionSuggestions CONSTANT)
    Q_PROPERTY(PaginationController* pagination READ pagination CONSTANT)
    Q_PROPERTY(ReadReceiptCoordinator* readReceipts READ readReceipts CONSTANT)
    Q_PROPERTY(TimelineScrollController* timelineScroll READ timelineScroll
                   CONSTANT)
    Q_PROPERTY(TimelineScrollController* threadScroll READ threadScroll CONSTANT)
    Q_PROPERTY(ThreadController* thread READ thread CONSTANT)
    Q_PROPERTY(PinnedMessagesController* pinned READ pinned CONSTANT)
    Q_PROPERTY(RoomPollsController* roomPolls READ roomPolls CONSTANT)
    Q_PROPERTY(OpenRoomPermissions* openRoomPermissions READ openRoomPermissions
                   CONSTANT)

public:
    enum Availability { Loading, Available, Unavailable };
    Q_ENUM(Availability)

    explicit ConversationPane(QObject *parent = nullptr);

    // Pane-local effects of opening a room; the focus-global ones stay in
    // AppController. AppController stages the effects itself (apply = false)
    // so a room switch keeps the pre-pane call interleaving.
    void setTarget(const QString &roomId, const QString &threadRootId = {},
                   bool applyLocalEffects = true);
    // Set by PaneManager before the pane is exposed; QML sees it as CONSTANT.
    void setPaneId(const QString &paneId) { m_paneId = paneId; }
    void setVisible(bool visible);
    void setAvailability(int availability, const QString &reason = {});
    void advanceComposerGeneration();
    void advanceThreadComposerGeneration();

    QString paneId() const { return m_paneId; }
    QString roomId() const { return m_roomId; }
    QString threadRootId() const { return m_threadRootId; }
    bool isVisible() const { return m_visible; }
    int availability() const { return m_availability; }
    QString unavailableReason() const { return m_unavailableReason; }
    // Never reused, so a captured value identifies this pane's current source.
    quint64 composerGeneration() const { return m_composerGeneration; }
    quint64 threadComposerGeneration() const
    { return m_threadComposerGeneration; }

    TimelineModel *timeline() const { return m_timeline.get(); }
    QAbstractItemModel *timelineView() const { return m_timelineView.get(); }
    MessageComposer *composer() const { return m_composer.get(); }
    QObject *richComposer() const { return m_richComposer.get(); }
    RichComposerBridge *richComposerBridge() const
    { return m_richComposer.get(); }
    MentionSuggestionModel *mentionSuggestions() const
    { return m_mentionSuggestions.get(); }
    PaginationController *pagination() const { return m_pagination.get(); }
    ReadReceiptCoordinator *readReceipts() const { return m_readReceipts.get(); }
    TimelineScrollController *timelineScroll() const
    { return m_timelineScroll.get(); }
    TimelineScrollController *threadScroll() const { return m_threadScroll.get(); }
    ThreadController *thread() const { return m_thread.get(); }
    PinnedMessagesController *pinned() const { return m_pinned.get(); }
    RoomPollsController *roomPolls() const { return m_roomPolls.get(); }
    OpenRoomPermissions *openRoomPermissions() const
    { return m_openRoomPermissions.get(); }

    QString composerThreadPreview() const;
    Q_INVOKABLE void requestComposerThreadList();
    Q_INVOKABLE bool selectComposerThread(const QString &rootEventId);
    Q_INVOKABLE bool selectComposerThreadForMessage(const QString &stableId);

Q_SIGNALS:
    void composerThreadPreviewChanged();
    void targetChanged();
    void visibleChanged();
    void availabilityChanged();

private:
    bool canChooseComposerThread() const;
    bool chooseComposerThread(const QString &rootEventId);
    QString m_paneId = QStringLiteral("p1");
    QString m_roomId;
    bool m_visible = true;
    int m_availability = Available;
    QString m_unavailableReason;
    QString m_threadRootId;
    quint64 m_composerGeneration = 0;
    quint64 m_threadComposerGeneration = 0;
    // Destruction runs newest first: the scroll controllers and thread close
    // before the models they point at, and the model before its proxy.
    std::unique_ptr<TimelineModel> m_timeline;
    std::unique_ptr<ReverseListProxyModel> m_timelineView;
    std::unique_ptr<MessageComposer> m_composer;
    std::unique_ptr<RichComposerBridge> m_richComposer;
    std::unique_ptr<MentionSuggestionModel> m_mentionSuggestions;
    std::unique_ptr<PinnedMessagesController> m_pinned;
    std::unique_ptr<RoomPollsController> m_roomPolls;
    std::unique_ptr<OpenRoomPermissions> m_openRoomPermissions;
    std::unique_ptr<ThreadController> m_thread;
    std::unique_ptr<PaginationController> m_pagination;
    std::unique_ptr<ReadReceiptCoordinator> m_readReceipts;
    std::unique_ptr<TimelineScrollController> m_timelineScroll;
    std::unique_ptr<TimelineScrollController> m_threadScroll;
};
