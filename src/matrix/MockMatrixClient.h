#pragma once

#include "matrix/MatrixClient.h"

#include <functional>
#include <tuple>
#include <utility>
#include <QHash>
#include <QList>
#include <QPair>
#include <QSet>

class SettingsManager;

// Deterministic in-memory backend for `--mock`. Emits via
// QTimer::singleShot where async matters. No network activity.
class MockMatrixClient : public MatrixClient
{
    Q_OBJECT
    Q_PROPERTY(bool unthreadedReadReceipts MEMBER m_unthreadedReadReceipts)
    Q_PROPERTY(bool simulatedNetworkRoute MEMBER m_simulatedNetworkRoute)
    Q_PROPERTY(int roomTextSends MEMBER m_roomTextSends)
    Q_PROPERTY(int roomAttachmentCalls MEMBER m_roomAttachmentCalls)
    Q_PROPERTY(int threadVoiceCalls MEMBER m_threadVoiceCalls)
    Q_PROPERTY(int roomVoiceCalls MEMBER m_roomVoiceCalls)
public:
    explicit MockMatrixClient(QObject *parent = nullptr);

    void login(const QString &homeserver,
               const QString &user,
               const QString &password) override;
    void logout() override;
    bool restoreSession() override;
    bool detachSession() override;
    bool networkRouteActive() const override { return m_simulatedNetworkRoute; }

    // Lets the mock restore/switch sessions from the persisted account registry
    // so account-switch tests run offline.
    void setSettings(SettingsManager *settings) { m_settings = settings; }

    void setScreenshotDemoMode(bool on);
    bool screenshotDemoMode() const { return m_screenshotDemoMode; }

    QStringList demoAccountUserIds() const { return m_demoAccountOrder; }
    QString demoDefaultRoom(const QString &userId) const;
    void activateDemoAccount(const QString &userId);
    QString activeDemoAccount() const { return m_activeDemoUser; }
    void resetDemoData();
    void resetDemoAccount(const QString &userId);
    QString demoThreadRoot(const QString &roomId) const;
    void setDemoTypingSuppressed(bool suppressed);
    void setDemoUnreadHidden(bool hidden);
    bool demoTypingSuppressed() const { return m_demoTypingSuppressed; }
    bool demoUnreadHidden() const { return m_demoHideUnread; }

    enum class PollCloseState { Unknown, Open, Closed };

    bool supportsPolls() const override { return m_screenshotDemoMode; }
    bool supportsJoinByAddress() const override { return true; }
    quint64 sendPollResponse(const QString &roomId, const QString &threadRootId,
                             const QString &pollStartEventId,
                             const QStringList &answerIds) override;
    quint64 createPoll(const QString &roomId, const QString &threadRootId,
                       const QString &question, const QStringList &answers,
                       const QStringList &answerIds, bool undisclosed,
                       int maxSelections) override;
    QVariantMap pollVoters(const QString &roomId, const QString &threadRootId,
                           const QString &pollStartEventId) override;
    // Stands in for the room/thread state when the timeline is not open.
    void emitPollCreateSettledForTest(const QString &transactionId,
                                      const QString &roomId,
                                      const QString &eventId)
    { Q_EMIT pollCreateSettled(transactionId, roomId, eventId); }
    void emitPollCreateRecoveredForTest(const QString &transactionId,
                                        const QString &roomId,
                                        const QString &eventId,
                                        const QString &userId)
    { Q_EMIT pollCreateRecovered(transactionId, roomId, eventId, userId); }
    void setPollCloseStateForTest(const QString &roomId,
                                  const QString &threadRootId,
                                  const QString &pollStartEventId,
                                  PollCloseState state);
    void setPollVotersForTest(const QString &roomId, const QString &threadRootId,
                              const QString &pollStartEventId,
                              const QVariantMap &voters);
    void acceptInvite(const QString &roomId) override;
    void rejectInvite(const QString &roomId) override;
    void setRoomMarkedUnread(const QString &roomId, bool unread) override;
    // Unlike the HTTP backend the mock offers favourites (the fixture's own
    // state), which makes the Favourites section reachable in QML/demo runs.
    bool supportsRoomFavourites() const override { return true; }
    void setRoomFavourite(const QString &roomId, bool favourite) override;
    void setRoomLowPriority(const QString &roomId, bool lowPriority) override;
    void setRoomArchived(const QString &roomId, bool archived) override;
    bool isLoggedIn() const override { return m_loggedIn; }
    QString currentUserId() const override { return m_userId; }
    QString homeserverUrl() const override { return m_homeserver; }

    void startSync() override;
    void stopSync() override;
    ConnectionState connectionState() const override { return m_state; }

    QList<RoomInfo> rooms() const override;
    QList<TimelineEvent> timeline(const QString &roomId) const override;

    QString displayNameFor(const QString &roomId, const QString &userId) const override;
    QString avatarMxcFor(const QString &roomId, const QString &userId) const override;
    QStringList typingUsersFor(const QString &roomId) const override;

    QUrl mediaDownloadUrl(const QString &mxcUrl) const override;
    QUrl mediaThumbnailUrl(const QString &mxcUrl,
                           int width, int height, bool crop) const override;

    bool supportsMediaBridge() const override
    { return m_screenshotDemoMode || m_mediaBridgeSupportedForTest; }
    quint64 fetchMedia(const QString &mediaKey, int kind,
                       int timeoutClass = 0) override;
    quint64 fetchMxcThumbnail(const QString &mxc, int width, int height) override;

    void sendTextMessage(const QString &roomId, const QString &body) override;
    void sendReply(const QString &roomId,
                   const QString &replyToEventId,
                   const QString &body) override;
    void sendThreadReply(const QString &roomId,
                         const QString &threadRootEventId,
                         const QString &body) override;
    void sendTextMessage(const QString &roomId, const QString &body,
                         const QStringList &mentionUserIds) override;
    void sendReply(const QString &roomId, const QString &replyToEventId,
                   const QString &body,
                   const QStringList &mentionUserIds) override;
    void editMessage(const QString &roomId, const QString &targetEventId,
                     const QString &newBody,
                     const QStringList &mentionUserIds) override;
    quint64 requestRoomMembers(const QString &roomId) override;
    quint64 requestRoomOwnPermissions(const QString &roomId) override;
    quint64 requestPinnedMessages(const QString &roomId,
                                  bool allowRemote) override;
    quint64 setEventPinned(const QString &roomId, const QString &eventId,
                           bool pin) override;
    quint64 requestRoomPolls(const QString &roomId,
                             int windowDays) override;
    void setOwnPermissionsForTest(const QString &roomId,
                                  const QVariantMap &facts);
    int ownPermissionRequestsForTest() const { return m_ownPermissionRequests; }
    void setRoomSuccessorForTest(const QString &roomId,
                                 const QString &successorRoomId);
    QString lastSentBodyForTest() const { return m_lastSentBody; }
    int roomTextSendsForTest() const { return m_roomTextSends; }
    QStringList lastMentionIdsForTest() const { return m_lastMentionIds; }
    bool supportsThreadTimelines() const override { return true; }
    void openThread(const QString &roomId, const QString &rootEventId) override;
    void closeThread() override;
    int maxRoomViews() const override { return m_maxRoomViewsForTest; }
    void setMaxRoomViewsForTest(int count) { m_maxRoomViewsForTest = count; }
    bool initialSyncDone() const override { return m_initialSyncDone; }
    void setInitialSyncDoneForTest(bool done)
    {
        if (m_initialSyncDone == done)
            return;
        m_initialSyncDone = done;
        Q_EMIT initialSyncDoneChanged();
    }
    bool openRoomView(const QString &roomId) override;
    void closeRoomView(const QString &roomId) override;
    void closeRoomTimeline() override;
    bool openThreadView(const QString &roomId, const QString &rootEventId) override;
    void closeThreadView(const QString &roomId, const QString &rootEventId) override;
    QStringList openRoomViews() const override { return m_openRoomViews; }
    void clearViewCallLogForTest()
    {
        m_roomViewOpens = m_roomViewCloses = 0;
        m_threadViewOpens = m_threadViewCloses = 0;
        m_roomTimelineCloses = 0;
    }
    int roomViewOpensForTest() const { return m_roomViewOpens; }
    int roomViewClosesForTest() const { return m_roomViewCloses; }
    int roomTimelineClosesForTest() const { return m_roomTimelineCloses; }
    int threadViewOpensForTest() const { return m_threadViewOpens; }
    int threadViewClosesForTest() const { return m_threadViewCloses; }
    QStringList openThreadViewsForTest() const
    {
        QStringList out;
        for (const QString &timelineId : m_openThreadTimelineIds)
            out.append(timelineId);
        return out;
    }
    bool pinIdentity(const QString &userId, const QString &fingerprint,
                     quint64 lifecycle, quint64 opId) override;
    bool withdrawIdentityVerification(const QString &userId,
                                      const QString &fingerprint,
                                      quint64 lifecycle, quint64 opId) override;
    void publishIdentityWarningsForTest(const QVariantMap &event)
    { Q_EMIT identityWarningsChanged(event); }
    Q_INVOKABLE void completeIdentityActionForTest(bool ok, const QString &category = {});
    Q_INVOKABLE void setIdentityActionsCompleteForTest(bool complete)
    { m_identityActionsComplete = complete; }
    Q_INVOKABLE void resetIdentityActionsForTest()
    {
        m_identityPinCalls = 0;
        m_identityWithdrawCalls = 0;
        m_lastIdentityActionOk = true;
        m_lastIdentityCategory.clear();
        m_lastIdentityFingerprint.clear();
        m_lastIdentityAction.clear();
        m_lastIdentityUserId.clear();
        m_lastIdentityOpId = 0;
        m_identityActionsComplete = true;
    }
    Q_INVOKABLE int identityPinCallsForTest() const { return m_identityPinCalls; }
    Q_INVOKABLE int identityWithdrawCallsForTest() const { return m_identityWithdrawCalls; }
    Q_INVOKABLE QString lastIdentityFingerprintForTest() const { return m_lastIdentityFingerprint; }
    Q_INVOKABLE quint64 lastIdentityOpIdForTest() const { return m_lastIdentityOpId; }
    void setThreadRepliesInLiveTimeline(bool inLive) override
    { m_threadRepliesInLive = inLive; }
    void setUnthreadedReadReceipts(bool on) override
    { m_unthreadedReadReceipts = on; }
    quint64 sendVoiceMessage(const QString &roomId, const QString &localPath,
                             const QString &mime, qint64 durationMs,
                             const QList<int> &waveform,
                             const QString &replyToEventId) override;
    void sendSticker(const QString &roomId, const QString &rootId,
                     const QString &url, const QString &body,
                     const QString &mimetype, quint64 width,
                     quint64 height, quint64 size,
                     const QString &replyToEventId) override;
    quint64 sendThreadVoiceMessage(const QString &roomId,
                                   const QString &rootEventId,
                                   const QString &localPath,
                                   const QString &mime, qint64 durationMs,
                                   const QList<int> &waveform,
                                   const QString &replyToEventId) override;

    bool threadRepliesInLiveTimeline() const { return m_threadRepliesInLive; }
    int threadTextSendsForTest() const { return m_threadTextSends; }
    QString lastThreadSendRootForTest() const { return m_lastThreadSendRoot; }
    int pollCreatesForTest() const { return m_pollCreates; }
    QString lastPollThreadRootForTest() const { return m_lastPollThreadRoot; }
    QString lastThreadSendBodyForTest() const { return m_lastThreadSendBody; }
    QString lastThreadSendReplyToForTest() const
    { return m_lastThreadSendReplyTo; }
    QVariantMap lastThreadSendSpecForTest() const { return m_lastThreadSendSpec; }
    // Event context view: opt-in so suites written against the history walk
    // keep their behaviour. The window is a slice of the room's own mock
    // timeline around the event (kContextRadius each side by default).
    bool supportsEventContext() const override { return m_eventContextEnabled; }
    void setEventContextEnabled(bool enabled) { m_eventContextEnabled = enabled; }
    void openEventContext(const QString &roomId, const QString &eventId) override;
    void closeEventContext() override;
    void paginateEventContext(const QString &roomId, const QString &eventId,
                              bool forward) override;
    int eventContextOpenCount() const { return m_eventContextOpens; }
    int eventContextCloseCount() const { return m_eventContextCloses; }
    int eventContextPaginateCount() const { return m_eventContextPaginates; }
    QString openEventContextTimelineId() const { return m_openContextTimelineId; }
    void setHoldEventContext(bool hold) { m_holdEventContext = hold; }
    void deliverHeldEventContext();

    // Ordered log of the room-scoped requests a test made the app issue.
    void clearClientRequestLogForTest() { m_clientRequestLog.clear(); }
    QStringList clientRequestLogForTest() const { return m_clientRequestLog; }
    static constexpr int kContextRadius = 2;
    void setEventContextRadius(int radius) { m_contextRadius = radius; }
    void sendThreadReplyTo(const QString &roomId,
                           const QString &threadRootEventId,
                           const QString &inReplyToEventId,
                           const QString &body) override;
    void sendThreadReplyTo(const QString &roomId,
                           const QString &threadRootEventId,
                           const QString &inReplyToEventId,
                           const QString &body,
                           const QStringList &mentionUserIds) override;
    void sendThreadReplyTo(const QString &roomId,
                           const QString &threadRootEventId,
                           const QString &inReplyToEventId,
                           const QString &body,
                           const QStringList &mentionUserIds,
                           const QVariantMap &bodySpec) override
    {
        m_lastThreadSendSpec = bodySpec;
        sendThreadReplyTo(roomId, threadRootEventId, inReplyToEventId, body,
                          mentionUserIds);
    }
    bool supportsAttachmentSend() const override { return true; }
    quint64 sendThreadAttachment(const QString &roomId,
                                 const QString &rootEventId,
                                 const QString &localPath,
                                 const QString &filename, const QString &mime,
                                 const QString &caption, int width, int height,
                                 bool animated, qint64 durationMs,
                                 const QString &replyToEventId) override;
    bool supportsCaptionedAttachmentBytes() const override { return true; }
    quint64 sendCaptionedAttachmentBytes(const QString &roomId,
                                         const QString &threadRootId,
                                         const QByteArray &bytes,
                                         const QString &filename,
                                         const QString &mime,
                                         const QString &caption,
                                         int width, int height,
                                         const QString &replyToEventId) override;
    quint64 sendThreadAttachmentBytes(const QString &roomId,
                                      const QString &rootEventId,
                                      const QByteArray &bytes,
                                      const QString &filename,
                                      const QString &mime, int width,
                                      int height,
                                      const QString &replyToEventId) override;
    quint64 sendAttachment(const QString &roomId, const QString &localPath,
                           const QString &filename, const QString &mime,
                           const QString &caption, int width, int height,
                           bool animated, qint64 durationMs,
                           const QString &replyToEventId) override;
    quint64 sendAttachmentBytes(const QString &roomId, const QByteArray &bytes,
                                const QString &filename, const QString &mime,
                                int width, int height,
                                const QString &replyToEventId) override;
    quint64 prepareScheduledMedia(const QString &roomId,
                                  const QString &threadRootId,
                                  const QString &localPath,
                                  const QByteArray &bytes,
                                  const QString &filename, const QString &mime,
                                  const QString &caption, int width, int height,
                                  qint64 durationMs, bool animated, bool spoiler,
                                  const QByteArray &thumbnail,
                                  int thumbnailWidth, int thumbnailHeight,
                                  const QString &replyToEventId) override;
    QString lastAttachmentReplyToForTest() const { return m_lastAttachmentReplyTo; }
    QString lastAttachmentCaptionForTest() const { return m_lastAttachmentCaption; }
    int threadAttachmentCallsForTest() const { return m_threadAttachmentCalls; }
    QByteArray lastThreadAttachmentBytesForTest() const { return m_lastThreadAttachmentBytes; }
    void failNextThreadAttachmentForTest() { m_failNextThreadAttachment = true; }
    bool supportsThreadList() const override { return true; }
    void openThreadList(const QString &roomId) override;
    void closeThreadList() override;
    QString threadListRoom() const override { return m_openThreadListRoom; }
    void paginateThreadList(const QString &roomId) override;
    void markThreadRead(const QString &roomId, const QString &rootEventId,
                        quint64 opId) override
    {
        ++m_markThreadReadCalls;
        m_threadReadOpIds.append(opId);
        if (m_autoAcceptThreadReads) {
            setRoomThreadUnreadForTest(roomId, 0);
            Q_EMIT threadReadMarkerAdvanced(roomId, rootEventId, opId);
        }
    }
    void setRoomMembershipForTest(const QString &roomId,
                                  RoomInfo::Membership membership)
    {
        for (auto &r : m_rooms) {
            if (r.id == roomId)
                r.membership = membership;
        }
        Q_EMIT roomsChanged();
    }
    void removeRoomForTest(const QString &roomId)
    {
        m_rooms.removeIf([&roomId](const RoomInfo &room) { return room.id == roomId; });
        Q_EMIT roomsChanged();
    }
    void setRoomNameForTest(const QString &roomId, const QString &name)
    {
        for (auto &r : m_rooms) {
            if (r.id == roomId)
                r.name = name;
        }
        Q_EMIT roomsChanged();
    }
    void addRoomForTest(const QString &roomId,
                        RoomInfo::Membership membership = RoomInfo::Joined)
    {
        RoomInfo room;
        room.id = roomId;
        room.name = roomId;
        room.membership = membership;
        m_rooms.append(room);
        Q_EMIT roomsChanged();
    }
    void setRoomEncryptedForTest(const QString &roomId, bool encrypted,
                                 bool known = true)
    {
        for (auto &r : m_rooms) {
            if (r.id == roomId) {
                r.encrypted = encrypted;
                r.encryptionKnown = known;
            }
        }
        Q_EMIT roomsChanged();
    }
    void setRoomAvatarForTest(const QString &roomId, const QString &mxc)
    {
        for (auto &r : m_rooms) {
            if (r.id == roomId)
                r.avatarUrl = mxc;
        }
        Q_EMIT roomsChanged();
    }
    void setRoomThreadUnreadForTest(const QString &roomId, int kind)
    {
        for (auto &r : m_rooms) {
            if (r.id != roomId
                || (r.unreadThreadsOnly == (kind > 0)
                    && r.mentionInThreads == (kind == 2)))
                continue;
            r.unreadThreadsOnly = kind > 0;
            r.mentionInThreads = kind == 2;
            if (kind > 0 && r.unreadCount == 0)
                r.unreadCount = 1;
            Q_EMIT roomUpdated(roomId);
        }
    }
    void setRoomUnreadCountsForTest(const QString &roomId, int unreadCount,
                                    int highlightCount = 0);
    void setAutoAcceptThreadReadsForTest(bool on) { m_autoAcceptThreadReads = on; }
    int markThreadReadCallsForTest() const { return m_markThreadReadCalls; }
    int readReceiptCallsForTest() const { return m_readReceiptCalls; }
    QList<quint64> threadReadOpIdsForTest() const { return m_threadReadOpIds; }
    void retryDecryption(const QString &roomId) override
    {
        m_decryptionRetryRooms.append(roomId);
    }
    QStringList decryptionRetryRoomsForTest() const
    { return m_decryptionRetryRooms; }
    void queryThreadSubscription(const QString &roomId,
                                 const QString &rootEventId) override;
    void setThreadSubscribed(const QString &roomId, const QString &rootEventId,
                             bool subscribed) override;
    void editMessage(const QString &roomId,
                     const QString &targetEventId,
                     const QString &newBody) override;
    void redactEvent(const QString &roomId,
                     const QString &eventId,
                     const QString &reason) override;
    void redactOthersEvent(const QString &roomId, const QString &eventId,
                           const QString &reason) override;
    quint64 requestUserRecentEvents(const QString &roomId,
                                    const QString &userId,
                                    const QString &from,
                                    int maxRequests) override;
    void failRedactionForTest(const QString &eventId, const QString &category)
    { m_failRedactionsForTest.insert(eventId, category); }
    void setUserWalkPageSizeForTest(int size) { m_userWalkPageSize = size; }
    QString lastUserWalkFromForTest() const { return m_lastUserWalkFrom; }
    int userWalksForTest() const { return m_userWalks; }
    void setHoldRedactionsForTest(bool on) { m_holdRedactionsForTest = on; }
    bool supportsScheduledRedaction() const override
    { return m_scheduledRedactionSupported; }
    void setScheduledRedactionSupportedForTest(bool on)
    { m_scheduledRedactionSupported = on; }
    quint64 requestScheduledOwnRedaction(const QString &roomId,
                                         const QString &eventId) override;
    void deliverScheduledRedactionForTest(quint64 opId, bool ok,
                                          const QString &category,
                                          qint64 retryAfterMs = 0);
    int scheduledRedactionCallsForTest() const
    { return m_scheduledRedactionCalls; }
    quint64 lastScheduledRedactionOpForTest() const
    { return m_scheduledOpCounter; }
    void setConnectionStateForTest(ConnectionState s) { setState(s); }
    void releaseHeldRedactionForTest();
    int redactionCallsForTest() const { return m_redactionCallsForTest; }
    QString lastRedactionReasonForTest() const { return m_lastRedactionReason; }
    void toggleReaction(const QString &roomId,
                        const QString &targetEventId,
                        const QString &key) override;
    void sendTyping(const QString &roomId, bool isTyping, int timeoutMs) override;
    void sendReadReceipt(const QString &roomId, const QString &eventId) override;
    void setFullyReadMarker(const QString &roomId,
                            const QString &eventId) override;
    int readReceiptsSentForTest() const { return m_readReceiptsSent; }
    int fullyReadMarkersForTest() const { return m_fullyReadMarkers; }
    void resetReceiptCountersForTest()
    {
        m_readReceiptsSent = 0;
        m_fullyReadMarkers = 0;
    }
    void sendImage(const QString &roomId, const QString &localPath) override;
    void sendFile(const QString &roomId, const QString &localPath) override;

    void loadOlderMessages(const QString &roomId) override;
    bool canPaginate(const QString &roomId) const override;
    bool paginationReady(const QString &roomId) const override
    { return m_paginationRemaining.contains(roomId); }
    bool paginating(const QString &roomId) const override;
    bool lastPaginationFullyFiltered(const QString &roomId) const override
    { return m_lastPaginationFiltered.contains(roomId); }
    bool paginationFailed(const QString &roomId) const override
    { return m_paginationFailed.contains(roomId); }
    bool paginationFailureTransient(const QString &roomId) const override
    { return m_transientPaginationFailures.contains(roomId); }

    void failNextPaginationForTest(bool transient = false)
    { m_failNextPagination = true; m_nextPaginationFailureTransient = transient; }

    void resetTimelineForTest(const QString &roomId,
                              const QList<TimelineEvent> &events,
                              int paginationPages);
    void emitCallSignalForTest(const CallSignal &signal)
    {
        Q_EMIT callSignalReceived(signal);
    }
    void changeEventAtForTest(const QString &roomId, int index,
                              const TimelineEvent &event);
    void appendEventForTest(const QString &roomId, const TimelineEvent &event);
    void appendEventPreservingIdForTest(const QString &roomId,
                                        const TimelineEvent &event);
    void addRoomForTest(const RoomInfo &room) { m_rooms.append(room); Q_EMIT roomsChanged(); }
    void setCurrentUserIdForTest(const QString &userId) { m_userId = userId; }
    int pollEndsForTest() const { return m_pollEnds; }
    int pollBackgroundEndsForTest() const { return m_pollBackgroundEnds; }
    void setEndPollInBackgroundResultForTest(bool ok) { m_backgroundPollEndFails = !ok; }
    void deferPollEndInBackgroundForTest(bool defer) { m_deferPollEndInBackground = defer; }
    QString lastPollEndTransactionForTest() const { return m_lastPollEndTxn; }
    quint64 lastPollEndOpForTest() const { return m_lastPollEndOp; }
    quint64 endPollInBackground(const QString &roomId,
                                const QString &threadRootId,
                                const QString &pollStartEventId,
                                const QString &transactionId) override;
    QString lastPollEndThreadForTest() const { return m_lastPollEndThread; }
    void finishPollEndInBackgroundForTest(quint64 opId, bool ok);
    void endPoll(const QString &roomId, const QString &threadRootId,
                 const QString &pollStartEventId) override;
    void replaceEventForTest(const QString &roomId, const QString &oldEventId,
                             const TimelineEvent &newEvent);
    void setPaginationPagesForTest(const QString &roomId, int pages)
    { m_paginationRemaining[roomId] = pages; }
    void setPaginationDelayForTest(int ms) { m_paginationDelayMs = ms; }
    void setPaginationChunkForTest(const QList<TimelineEvent> &chunk)
    { m_paginationChunkOverride = chunk; }
    /// Serve the next `pages` back-paginations as fully filtered pages: the
    /// cursor advances, the timeline gets nothing, and the start is not
    /// reached. This is the shape of a room whose recent history is MatrixRTC
    /// membership churn, which `lightning_event_filter` drops; without it the
    /// mock could only produce pages that add rows.
    void setFilteredPaginationPagesForTest(int pages)
    { m_filteredPaginationPages = pages; }
    void setRestoreDelayForTest(int ms) { m_restoreDelayMs = ms; }
    void failNextRestoreForTest() { m_failRestoresLeft = 1; }
    void failRestoresForTest(int count) { m_failRestoresLeft = count; }
    int restoreCallsForTest() const { return m_restoreCalls; }

    // Read-receipt avatar hooks: serve avatar bytes through the real
    // MediaBridge -> MediaImageProvider path without the demo scene, and
    // hydrate one member the way the Rust room_members merge does.
    // Warm account adoption, scripted for app-level tests: when enabled, the
    // mock claims the capability and "adopts" by remembering the ticket's
    // handle and activating the account as restoreSession() would. It never
    // touches the handle (the scripted bridge owns it).
    void setLiveAdoptionForTest(bool on) { m_liveAdoptionForTest = on; }
    bool supportsLiveAdoption() const override { return m_liveAdoptionForTest; }
    bool adoptLiveSession(const lightning::accounts::LiveSessionTicket &ticket) override
    {
        if (!m_liveAdoptionForTest || !ticket.valid())
            return false;
        m_adoptedHandleForTest = ticket.handle;
        m_adoptedUserForTest = ticket.userId;
        return restoreSession();
    }
    void *adoptedHandleForTest() const { return m_adoptedHandleForTest; }
    QString adoptedUserForTest() const { return m_adoptedUserForTest; }
    void setLoggedInForTest(bool loggedIn) { m_loggedIn = loggedIn; }
    void setRefuseMediaWhileSignedOutForTest(bool on) { m_refuseMediaSignedOut = on; }
    void setSupportsMediaBridgeForTest(bool on)
    { m_mediaBridgeSupportedForTest = on; }
    void setMediaBytesForTest(const QString &mediaKey, const QByteArray &bytes,
                              const QString &mime)
    { m_mediaBytesForTest.insert(mediaKey, { bytes, mime }); }
    void setMediaDelayForTest(int ms) { m_mediaDelayForTest = ms; }
    void setAvatarBytesForTest(const QString &mxc, const QByteArray &bytes,
                               const QString &mime)
    { m_avatarBytesForTest.insert(mxc, { bytes, mime }); }
    void setRoomMemberForTest(const QString &roomId, const MemberInfo &member);

private:
    bool m_liveAdoptionForTest = false;
    void *m_adoptedHandleForTest = nullptr;
    QString m_adoptedUserForTest;
    void seedMockData();
    void seedScreenshotDemoData();
    void deliverUserClients(quint64 op, const QString &userId);
    bool m_screenshotDemoMode = false;
    bool m_threadRepliesInLive = false;
    bool m_unthreadedReadReceipts = false;
    bool m_simulatedNetworkRoute = false;
    int m_roomTextSends = 0;
    int m_roomAttachmentCalls = 0;
    int m_threadVoiceCalls = 0;
    int m_roomVoiceCalls = 0;
    int m_threadTextSends = 0;
    QString m_lastThreadSendRoot;
    int m_pollCreates = 0;
    int m_pollEnds = 0;
    int m_pollBackgroundEnds = 0;
    bool m_backgroundPollEndFails = false;
    bool m_deferPollEndInBackground = false;
    QString m_lastPollEndTxn;
    QString m_lastPollEndThread;
    quint64 m_lastPollEndOp = 0;
    struct PendingPollEnd {
        quint64 opId = 0;
        QString roomId;
        QString eventId;
        bool ok = true;
        bool send = true;
    };
    QList<PendingPollEnd> m_pendingPollEnds;
    QHash<QString, QVariantMap> m_pollVotersForTest;
    QHash<QString, QList<TimelineEvent>> m_roomPollsForTest;
    QHash<QString, PollCloseState> m_pollCloseStatesForTest;
    QString m_lastPollThreadRoot;
    QString m_lastThreadSendBody;
    QString m_lastThreadSendReplyTo;
    QVariantMap m_lastThreadSendSpec;

    struct DemoAccount {
        QString userId;
        QString homeserver;
        QString displayName;
        QString avatarMxc;
        QString defaultRoomId;
        QList<RoomInfo> rooms;
        QHash<QString, QList<TimelineEvent>> timelines;
        QHash<QString, int> paginationRemaining;
    };
    QHash<QString, DemoAccount> m_demoAccounts;
    QStringList m_demoAccountOrder;
    QString m_activeDemoUser;
    bool m_demoTypingSuppressed = false;
    bool m_demoHideUnread = false;
    DemoAccount buildDemoAccountAlex();
    DemoAccount buildDemoAccountTaylor();
    DemoAccount buildDemoAccountNova();
    void loadDemoAccountIntoWorkingSet(const DemoAccount &acct);
    void snapshotWorkingSetToActiveDemoAccount();
    static void finalizeDemoMedia(DemoAccount &acct);
    static bool loadDemoFixture(const QString &key, QByteArray *bytes,
                                QString *mime);
    quint64 m_mediaOpCounter = 0;
    void setState(ConnectionState s);
    QString nextEventId();
    QString nextTxnId();
    TimelineEvent *findEvent(const QString &roomId, const QString &eventId);
    void ackAfter(int ms, const QString &roomId, const QString &eventId);
    QVariantMap pinnedSnapshotFor(const QString &roomId) const;

    SettingsManager *m_settings = nullptr;
    QString m_lastSentBody;
    QStringList m_lastMentionIds;
    bool m_loggedIn = false;
    ConnectionState m_state = Disconnected;
    QString m_userId;
    QString m_homeserver;

    QList<RoomInfo> m_rooms;
    QHash<QString, QList<TimelineEvent>> m_timelines;
    QHash<QString, QString> m_failRedactionsForTest;
    QList<QPair<QString, QString>> m_heldRedactions;
    int m_userWalkPageSize = 100;
    int m_userWalks = 0;
    QString m_lastUserWalkFrom;
    bool m_holdRedactionsForTest = false;
    int m_redactionCallsForTest = 0;
    bool m_scheduledRedactionSupported = false;
    quint64 m_scheduledOpCounter = 0;
    int m_scheduledRedactionCalls = 0;
    QHash<quint64, QPair<QString, QString>> m_scheduledTargets;
    QString m_lastRedactionReason;
    QHash<QString, int> m_paginationRemaining; // roomId → mock pages left
    QSet<QString> m_paginating;
    QSet<QString> m_paginationFailed;
    QSet<QString> m_transientPaginationFailures;
    bool m_failNextPagination = false;
    bool m_nextPaginationFailureTransient = false;
    int m_paginationDelayMs = 300;
    QList<TimelineEvent> m_paginationChunkOverride;
    int m_filteredPaginationPages = 0;
    QSet<QString> m_lastPaginationFiltered;
    int m_restoreDelayMs = 0;
    int m_failRestoresLeft = 0;
    int m_restoreCalls = 0;

    bool m_mediaBridgeSupportedForTest = false;
    bool m_refuseMediaSignedOut = false;
    struct AvatarBytesFixture {
        QByteArray bytes;
        QString mime;
    };
    QHash<QString, AvatarBytesFixture> m_avatarBytesForTest;
    QHash<QString, AvatarBytesFixture> m_mediaBytesForTest;
    int m_mediaDelayForTest = 0;

    quint64 m_eventCounter = 0;
    quint64 m_txnCounter = 0;

    // Open mock thread timelines (composite ids), rebuilt from the room
    // timeline on open and kept in sync by sendThreadReply.
    QSet<QString> m_openThreadTimelineIds;
    QStringList m_openRoomViews;
    QHash<QString, quint64> m_openRoomViewGenerations;
    QHash<QString, int> m_openRoomViewRefs;
    int m_maxRoomViewsForTest = 4;
    bool m_initialSyncDone = true;
    int m_readReceiptsSent = 0;
    int m_fullyReadMarkers = 0;
    int m_roomViewOpens = 0;
    int m_roomViewCloses = 0;
    int m_roomTimelineCloses = 0;
    int m_threadViewOpens = 0;
    int m_threadViewCloses = 0;
    bool m_eventContextEnabled = false;
    bool m_holdEventContext = false;
    int m_contextRadius = kContextRadius;
    QString m_openContextTimelineId;
    QString m_heldContextRoom;
    QString m_heldContextEvent;
    int m_eventContextOpens = 0;
    int m_eventContextCloses = 0;
    int m_eventContextPaginates = 0;
    void rebuildOpenThreadTimelines();
    QString m_openThreadListRoom;
    QHash<QString, bool> m_threadSubscriptions;
    int m_markThreadReadCalls = 0;
    int m_readReceiptCalls = 0;
    QList<quint64> m_threadReadOpIds;
    bool m_autoAcceptThreadReads = true;
    QStringList m_decryptionRetryRooms;
    void emitThreadList(const QString &roomId);
    quint64 m_opCounter = 0;
    QVariantList m_outboxRows;
    QString m_outboxHealth = QStringLiteral("unavailable");
    QString m_outboxRetryCategory = QStringLiteral("retried");
    QString m_outboxCancelCategory = QStringLiteral("removed");
    QList<QPair<QString, QString>> m_outboxRetries;
    QList<QPair<QString, QString>> m_outboxCancels;
    int m_outboxSnapshotRequests = 0;
    quint64 m_outboxRevision = 0;
    QHash<QString, QVariantMap> m_ownPermissionsForTest;
    int m_ownPermissionRequests = 0;
    QHash<QString, QStringList> m_pinnedEventsForRoom;
    int m_threadAttachmentCalls = 0;
    QByteArray m_lastThreadAttachmentBytes;
    bool m_failNextThreadAttachment = false;
    QString m_lastAttachmentReplyTo;
    QString m_lastAttachmentCaption;
    quint64 appendThreadAttachment(const QString &roomId,
                                   const QString &rootEventId,
                                   const QString &fileName,
                                   const QString &mime,
                                   const QString &replyToEventId);
    quint64 appendRoomAttachment(const QString &roomId,
                                 const QString &fileName,
                                 const QString &mime,
                                 const QString &replyToEventId);

public:
    bool supportsRoomDiscovery() const override { return true; }
    quint64 resolveRoomTarget(const QString &input) override;
    quint64 searchPublicRooms(const QString &query, const QString &server,
                              const QString &since, int limit) override;
    quint64 joinRoomByIdOrAlias(const QString &target,
                                const QStringList &via) override;
    quint64 knockRoom(const QString &target, const QStringList &via,
                      const QString &reason) override;
    quint64 cancelKnock(const QString &roomId) override;
    quint64 requestSpaceChildren(const QString &spaceId) override;
    bool supportsMessageSearch() const override { return true; }

    // ── Local search over the mock's own timelines ──────────────────────
    //
    // Not the real SQLite FTS5 index: a substring scan that matches its
    // observable contract (newest first, room-scoped or account-wide, a
    // three-character minimum reported as "too_short", redactions and unsent
    // echoes excluded), so the find-bar surfaces are testable without a
    // homeserver.
    bool supportsLocalSearch() const override { return true; }

    // Widgets. Serves whatever `mockWidgets` holds, so the list, consent sheet
    // and refusal rows are reachable without a homeserver.
    bool supportsWidgets() const override { return true; }
    // No SDK send path here, so typed product events stay unavailable
    // unless a test opts in and records subscriptions instead of sending.
    bool mockSupportsProductEvents = false;
    struct MockProductSubscription {
        QString roomId;
        QString documentId;
        QString sessionId;
        quint64 generation = 0;
    };
    QList<MockProductSubscription> mockProductSubscriptions;
    QList<quint64> mockProductUnsubscribes;
    bool supportsProductEvents() const override
    {
        return mockSupportsProductEvents;
    }
    quint64 subscribeProductEvents(const QString &roomId,
                                   const QString &documentEventId,
                                   const QString &sessionEventId) override
    {
        if (!mockSupportsProductEvents)
            return 0;
        const quint64 generation = ++m_mockProductGeneration;
        mockProductSubscriptions.append(
            { roomId, documentEventId, sessionEventId, generation });
        return generation;
    }
    void unsubscribeProductEvents(quint64 viewGeneration) override
    {
        mockProductUnsubscribes.append(viewGeneration);
    }
    bool supportsNameColors() const override { return true; }
    void fetchNameColor(const QString &userId, quint64 opId) override;
    void setNameColor(const QString &value, quint64 opId) override;
    QHash<QString, QString> mockNameColors;
    int nameColorFetches = 0;
    bool nameColorsSupportedOnServer = true;
    bool nameColorFetchFails = false;
    quint64 roomWidgets(const QString &roomId, const QString &theme,
                        const QString &language) override;
    QVariantList mockWidgets;
    bool mockSupportsPinnedMessages = false;
    bool supportsPinnedMessages() const override
    { return mockSupportsPinnedMessages; }
    bool mockSupportsRoomPolls = false;
    bool supportsRoomPolls() const override { return mockSupportsRoomPolls; }
    QString mockMediaKeepState;
    QString mediaKeepState() const override { return mockMediaKeepState; }
    bool mockWidgetsCanManage = true;
    QList<std::tuple<QString, QString, QString>> widgetWrites;
    quint64 writeRoomWidget(const QString &roomId, const QString &widgetId,
                            const QString &contentJson) override;
    quint64 m_mockWidgetWriteOp = 0;
    quint64 m_mockProductGeneration = 0;
    QString lastWidgetTheme;
    QString lastWidgetLanguage;

    bool mockSupportsRoomBridges = true;
    bool supportsRoomBridges() const override { return mockSupportsRoomBridges; }
    QHash<QString, QVariantList> mockRoomBridges;
    QList<std::pair<QString, bool>> bridgeReads;
    quint64 roomBridges(const QString &roomId, bool allowNetwork) override;
    quint64 localSearch(const QString &query, const QString &roomId,
                        int limit, int offset) override;
    quint64 searchIndexStats() override;
    quint64 sweepSearchIndex() override;
    // Test-only minimal outbox fixture; it makes no protocol claims.
    quint64 requestOutboxSnapshot() override;
    quint64 retryOutboxItem(const QString &roomId,
                            const QString &transactionId) override;
    quint64 cancelOutboxItem(const QString &roomId,
                             const QString &transactionId) override;
    void setOutboxRowsForTest(const QVariantList &rows,
                              const QString &health = QStringLiteral("healthy"));
    void setOutboxHealthForTest(const QString &health);
    void setOutboxRetryCategoryForTest(const QString &category);
    void setOutboxCancelCategoryForTest(const QString &category);
    QList<QPair<QString, QString>> outboxRetriesForTest() const
    { return m_outboxRetries; }
    QList<QPair<QString, QString>> outboxCancelsForTest() const
    { return m_outboxCancels; }
    int outboxSnapshotRequestsForTest() const
    { return m_outboxSnapshotRequests; }
    quint64 deepenSearchIndex(const QString &roomId) override;
    void forgetIndexedEvent(const QString &eventId) override;
    void forgetIndexedRoom(const QString &roomId) override;
    bool clearSearchIndex() override;
    quint64 clearStoredMedia() override;
    int mediaClears = 0;
    // When set, the clear returns its op id but leaves the completion to the test.
    bool deferMediaClear = false;
    quint64 mediaClearOp = 0;
    quint64 clearEventCache() override;
    quint64 requestHomeserverInfo() override;
    quint64 requestAccountDataListing(const QString &roomId) override;
    quint64 requestUserClients(const QString &userId) override;
    void setUserClientsResultForTest(const QString &userId,
                                     const QVariantMap &result)
    { mockUserClients.insert(userId, result); }
    void holdUserClientsForTest(const QString &userId)
    { if (!mockHeldUserClients.contains(userId)) mockHeldUserClients.append(userId); }
    void releaseUserClientsForTest(const QString &userId);
    QStringList userClientRequests;
    QHash<QString, QVariantMap> mockUserClients;
    QStringList mockHeldUserClients;
    QHash<QString, quint64> mockHeldUserClientOps;
    int eventCacheClears = 0;
    int homeserverInfoRequests = 0;
    QStringList accountDataRequests;
    quint64 m_aboutOp = 9000;
    quint64 indexAllRooms(bool resumeOnly) override;
    quint64 indexAllRoomsInBackground() override;
    int indexAllBackgroundStarts = 0;
    quint64 pauseIndexAll() override;
    quint64 cancelIndexAll() override;
    quint64 requestIndexAllStatus() override;
    void setIndexAllHold(unsigned bits) override
    {
        indexAllHold = bits;
        ++indexAllHoldCalls;
    }
    QList<bool> indexAllStarts;
    int indexAllPauses = 0;
    int indexAllCancels = 0;
    unsigned indexAllHold = 0;
    int indexAllHoldCalls = 0;
    /// The job a progress or control snapshot belongs to; 0 means no job.
    quint64 indexAllJobOp = 0;
    /// A run the mock considers interrupted and resumable.
    bool mockIndexAllPending = false;
    static constexpr int kMockMinQueryChars = 3;
    QSet<QString> forgottenIndexEvents;
    QStringList forgottenIndexRooms;
    int indexSweeps = 0;
    QStringList deepIndexedRooms;
    // The next walk ends as the Rust bridge reports a refused index write.
    QString deepIndexFailureForTest;
    bool indexCleared = false;
    quint64 searchMessages(const QString &term, const QString &roomId,
                           const QString &nextBatch, int limit,
                           const QVariantMap &filters = {}) override;
    bool supportsDeviceDeletion() const override { return true; }
    quint64 deleteDevices(const QStringList &deviceIds) override;
    bool uiaSubmitPassword(quint64 uiaId, const QString &password) override;
    void uiaCancel(quint64 uiaId) override;
    quint64 requestOAuthManagementUrl(const QString &deviceId) override;
    bool supportsAccountManagement() const override { return true; }
    quint64 probeAccountManagement() override;
    quint64 listAccountEmails() override;
    quint64 requestEmailToken(const QString &email, const QString &clientSecret,
                              quint64 sendAttempt) override;
    quint64 addEmail(const QString &clientSecret, const QString &sid) override;
    quint64 deleteEmail(const QString &email) override;
    quint64 deactivateAccount(bool erase) override;
    bool supportsIgnoredUsers() const override { return true; }
    quint64 setUserIgnored(const QString &userId, bool ignored) override;
    quint64 requestIgnoredUsers() override;
    bool supportsPushRules() const override { return true; }
    quint64 requestPushRules() override;
    quint64 writePushRule(const QString &kind, const QString &key,
                          const QString &value) override;
    bool supportsEventReporting() const override { return true; }
    quint64 reportMessage(const QString &roomId, const QString &eventId,
                          const QString &reason) override;
    bool supportsRoomReporting() const override { return mockRoomReportSupported; }
    quint64 reportRoom(const QString &roomId, const QString &reason) override;
    bool supportsUserReporting() const override { return mockUserReportSupported; }
    quint64 reportUser(const QString &userId, const QString &reason) override;
    void mockEmitReportSupportChanged() { Q_EMIT reportSupportChanged(); }
    void releaseHeldReportResultForTest();

    // ── Own profile. The mock answers both the write and the read-back the
    // account registry caches, so the surface is testable offline.
    //
    // Lookup answers "not_found" for anyone but the own account and seeded
    // rows: confirming arbitrary user ids would change what other mock-backed
    // surfaces believe about strangers.
    bool supportsOwnProfileEditing() const override { return true; }
    quint64 fetchUserProfile(const QString &userId) override;
    void setOwnDisplayName(const QString &name, quint64 opId) override;

    QVariantMap mockResolveResult;
    QVariantList mockPublicRooms;
    QString mockPublicRoomsNextBatch;
    QString mockJoinFailCategory;
    QString mockKnockFailCategory;
    QVariantList mockSpaceChildren;
    QVariantList mockSearchResults;
    QString mockSearchNextBatch;
    QVariantMap lastSearchFilters;
    bool mockUiaRequired = false;
    QString mockUiaPassword;
    bool mockCanChange3pid = true;
    bool mockAccountProbeOAuth = false;
    QString mockAccountManagementUrl;
    QVariantList mockAccountEmails;
    QString mockAccountEmailsFailCategory;
    QString mockEmailTokenFailCategory;
    QString mockEmailAddFailCategory;
    QString mockEmailDeleteFailCategory;
    QString mockDeactivateFailCategory;
    QString mockEmailSid = QStringLiteral("mock-sid");
    int emailTokenCalls = 0;
    int addEmailCalls = 0;
    int deleteEmailCalls = 0;
    int deactivateCalls = 0;
    QString lastRequestedEmail;
    QString lastEmailClientSecret;
    quint64 lastEmailSendAttempt = 0;
    QString lastAddedSid;
    QString lastAddedClientSecret;
    QString lastDeletedEmail;
    bool lastDeactivateErase = false;
    quint64 lastAddEmailOp = 0;
    quint64 lastDeactivateOp = 0;
    QString mockDeleteFailCategory;
    QString mockManagementUrl;
    QString mockReportFailCategory;
    int mockReportCallCount = 0;
    int mockIgnoreCallCount = 0;
    QStringList mockReportReasons;
    bool mockRoomReportSupported = true;
    bool mockUserReportSupported = true;
    bool mockHoldReportResultsForTest = false;
    QList<std::function<void()>> m_heldReportResults;
    QStringList mockIgnoredUsers;
    // The mock account's push rules, in PushRulesSnapshot's shape; writes
    // follow the same command grammar as rust/src/pushrules.rs. A non-empty
    // mockPushRuleFailCategory fails every write with that category.
    QVariantMap mockPushRules;
    QString mockPushRuleFailCategory;
    quint64 lastDeleteOp = 0;
    QStringList lastDeletedDevices;
    QStringList joinedTargets;

    void recordClientRequest(const char *name)
    { m_clientRequestLog.append(QString::fromLatin1(name)); }
    QStringList m_clientRequestLog;

    QHash<QString, QString> mockDisplayNames;
    QHash<QString, QString> mockAvatarUrls;
    QString mockDisplayNameFailReason;
    bool mockDisplayNameFailSilently = false;
    int displayNameWrites = 0;
    int m_identityPinCalls = 0;
    int m_identityWithdrawCalls = 0;
    bool m_identityActionsComplete = true;
    bool m_lastIdentityActionOk = true;
    QString m_lastIdentityCategory;
    QString m_lastIdentityFingerprint;
    QString m_lastIdentityAction;
    QString m_lastIdentityUserId;
    quint64 m_lastIdentityOpId = 0;
};
