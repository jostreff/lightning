#pragma once

#include <algorithm>
#include <functional>

#include "matrix/TimelineEvent.h"

#include <QAbstractListModel>
#include <QDate>
#include <QHash>
#include <QList>
#include <QPair>
#include <QSet>
#include <QStringList>
#include <QPointer>
#include <QVariantList>
#include <QVariantMap>

class MatrixClient;
class QQuickWindow;
class UserProfileResolver;

class TimelineModel : public QAbstractListModel
{
    Q_OBJECT

    Q_PROPERTY(QString roomId READ roomId WRITE setRoomId NOTIFY roomIdChanged)
    Q_PROPERTY(int count READ eventCount NOTIFY countChanged)
    Q_PROPERTY(QString latestCallEventId READ latestCallEventId
               NOTIFY latestCallEventIdChanged)
    Q_PROPERTY(int realCount READ realEventCount NOTIFY countChanged)
    Q_PROPERTY(int firstUnreadRow READ readMarkerRow NOTIFY countChanged)
    Q_PROPERTY(bool firstUnreadShown READ firstUnreadShown
               NOTIFY firstUnreadShownChanged)
    Q_PROPERTY(QString typingText READ typingText NOTIFY typingTextChanged)
    Q_PROPERTY(bool canPaginate READ canPaginate NOTIFY paginationChanged)
    Q_PROPERTY(bool paginating READ paginating NOTIFY paginationChanged)
    Q_PROPERTY(bool paginationFailed READ paginationFailed NOTIFY paginationChanged)
    Q_PROPERTY(bool searchActive READ searchActive NOTIFY searchChanged)
    Q_PROPERTY(QString searchQuery READ searchQuery NOTIFY searchChanged)
    Q_PROPERTY(int searchResultCount READ searchResultCount NOTIFY searchChanged)
    Q_PROPERTY(int searchCurrentPosition READ searchCurrentPosition
                   NOTIFY searchChanged)
    Q_PROPERTY(QString searchCurrentEventId READ searchCurrentEventId
                   NOTIFY searchChanged)
    Q_PROPERTY(bool showRoomActivity READ showRoomActivity
                   WRITE setShowRoomActivity NOTIFY showRoomActivityChanged)
    Q_PROPERTY(bool showMembershipEvents READ showMembershipEvents
                   WRITE setShowMembershipEvents
                   NOTIFY showMembershipEventsChanged)
    Q_PROPERTY(bool showProfileChangeEvents READ showProfileChangeEvents
                   WRITE setShowProfileChangeEvents
                   NOTIFY showProfileChangeEventsChanged)
    Q_PROPERTY(bool threadRepliesInline READ threadRepliesInline
                   WRITE setThreadRepliesInline
                   NOTIFY threadPresentationChanged)
    Q_PROPERTY(QString threadFilterRootId READ threadFilterRootId
                   WRITE setThreadFilterRootId
                   NOTIFY threadFilterRootIdChanged)
    Q_PROPERTY(bool hideThreadReplies READ hideThreadReplies
               WRITE setHideThreadReplies
               NOTIFY threadPresentationChanged)
    Q_PROPERTY(bool pendingReload READ pendingReload
               NOTIFY pendingReloadChanged)

public:
    enum Roles {
        EventIdRole = Qt::UserRole + 1,
        SenderRole,
        SenderDisplayNameRole,
        BodyRole,
        FormattedBodyRole,
        TimestampRole,
        TypeRole,
        StatusRole,
        IsOwnRole,
        EditedRole,
        RedactedRole,
        ReplyToEventIdRole,
        ReplyToSenderRole,
        ReplyToSenderIdRole,
        ReplyToPreviewRole,
        ReplyToMediaKeyRole,
        ReplyToRedactedRole,
        ReplyToMeRole,
        MediaMxcUrlRole,
        MediaHttpUrlRole,
        MediaThumbnailHttpUrlRole,
        MediaMimetypeRole,
        MediaFilenameRole,
        MediaSizeRole,
        MediaWidthRole,
        MediaHeightRole,
        IsImageRole,
        IsFileRole,
        ReactionsRole,
        ThreadRootIdRole,
        IsThreadRootRole,
        ThreadReplyCountRole,
        ThreadReplyAwaitingKeysRole,
        ThreadLatestPreviewRole,
        ThreadLatestKindRole,
        ThreadLatestSenderRole,
        ThreadLatestSenderDisplayNameRole,
        ThreadLatestSenderAvatarMxcRole,
        ThreadLatestTimestampRole,
        ThreadUnreadRole,
        MentionsMeRole,
        MentionsRoomRole,
        RoomMentionHighlightedRole,
        PushHighlightedRole,
        PushVerdictKnownRole,
        IsEncryptedRole,
        IsDecryptedRole,
        UndecryptableRole,
        ErrorKindRole,
        ItemIdRole,
        IsLocalEchoRole,
        SendErrorRole,
        SendErrorUsersRole,
        UploadProgressRole,
        IsVirtualRole,
        MediaKeyRole,
        MediaSourceAvailableRole,
        MediaThumbAvailableRole,
        MediaSpoilerRole,
        MediaSpoilerReasonRole,
        SenderNameAmbiguousRole,
        SameSenderAsPreviousRole,
        IsStateActivityRole,
        IsRoutineActivityRole,
        StateKindRole,
        StateGroupIdRole,
        StateGroupLeaderRole,
        StateGroupEntriesRole,
        DeletedGroupLeaderRole,
        DeletedGroupCountRole,
        SenderAvatarMxcRole,
        SenderInitialsRole,
        BeginsSenderGroupRole,
        ContinuesSenderGroupRole,
        EndsSenderGroupRole,
        ShowSenderIdentityRole,
        StableEventIdRole,
        IsVideoRole,
        IsAudioRole,
        IsStickerRole,
        MediaDurationMsRole,
        MediaIsVoiceRole,
        MediaWaveformRole,
        IsPollRole,
        PollQuestionRole,
        PollKindRole,
        PollMaxSelectionsRole,
        PollAnswersRole,
        PollTotalVotersRole,
        PollEndedRole,
        CanEndPollRole,
        IsLocationRole,
        LocationHasPointRole,
        LocationLatRole,
        LocationLonRole,
        LocationUncertaintyRole,
        LocationDescriptionRole,
        LocationAssetRole,
        LocationLiveRole,
        LocationLiveActiveRole,
        ReadReceiptsRole,
        ReadReceiptsTotalRole,
        MessageSegmentsRole,
        DividerIntroducesVisibleContentRole,
        IsCallEventRole,
        CallEventTextRole,
        CallIsVideoRole,
        CallDeclinedCountRole,
        GalleryItemsRole,
        ReplyToKindRole,
        ReplyToCountRole,
        SentReceiptRole,
        LocationTsRole,
        LocationLiveUntilRole,
        CardKindRole,
        TooLateToCancelRole,
        ImageGridIndexRole,
        ImageGridItemsRole,
        RepliesCountRole,
        TimestampIncludesDateRole,
        IgnoredCallRole,
    };

    explicit TimelineModel(QObject *parent = nullptr);

    void setClient(MatrixClient *client);
    void setProfileResolver(UserProfileResolver *resolver);

    QString roomId() const { return m_roomId; }
    void setRoomId(const QString &roomId);
    // With a window registered, setRoomId clears now and reloads after the
    // next frame, so the room chrome paints before the rows are built.
    void setDeferReloads(bool on);
    void setReloadWindow(QQuickWindow *window);
    bool pendingReload() const { return m_pendingReloadSerial != 0; }
    int eventCount() const { return static_cast<int>(m_events.size()); }

    QString latestCallEventId() const { return m_latestCallEventId; }
    int realEventCount() const
    {
        return static_cast<int>(std::count_if(
            m_events.begin(), m_events.end(),
            [](const TimelineEvent &e) { return !e.isVirtual(); }));
    }
    /// The loaded rows, virtual ones included, by reference (the export
    /// renderer walks them). Do not hold across a model change.
    const QList<TimelineEvent> &events() const { return m_events; }

    QString typingText() const { return m_typingText; }
    bool canPaginate() const;
    bool paginating() const;
    bool paginationFailed() const;

    bool showRoomActivity() const { return m_showRoomActivity; }
    void setShowRoomActivity(bool show);
    bool showMembershipEvents() const { return m_showMembershipEvents; }
    void setShowMembershipEvents(bool show);
    bool showProfileChangeEvents() const { return m_showProfileChangeEvents; }
    void setShowProfileChangeEvents(bool show);
    bool showRedactions() const { return m_showRedactions; }
    void setShowRedactions(bool show);
    bool threadRepliesInline() const { return m_threadRepliesInline; }
    void setThreadRepliesInline(bool on);
    QString threadFilterRootId() const { return m_threadFilterRootId; }
    void setThreadFilterRootId(const QString &rootEventId);
    bool hideThreadReplies() const { return m_hideThreadReplies; }
    static constexpr int kDefaultSenderGroupWindowSeconds = 5 * 60;
    int senderGroupWindowSeconds() const { return m_senderGroupWindowSeconds; }
    void setSenderGroupWindowSeconds(int seconds);
    void setHideThreadReplies(bool hide);
    Q_INVOKABLE void clearThreadFilters();
    // Re-read the room from a backend that answers timeline() anew (the mock
    // and HTTP backends) after it changed what that answer contains.
    void reloadFromBackend() { reload(); }

    bool activityKindVisible(const QString &stateKind) const;

    static QString profileChangeDescription(const TimelineEvent &e,
                                            const QString &actorDisplayName);

    // Whether a row is a call somebody started, in either shape: the Rust
    // `call` row or the legacy "state event with kind m.call" (older bridges,
    // mock/HTTP). Static and stateless so every reader asks one question.
    static bool isCallEventRow(const TimelineEvent &e);
    bool isIgnoredCallRow(const TimelineEvent &e) const;
    bool isThreadReplyAwaitingKeys(const TimelineEvent &e) const;
    void refreshLatestCallEvent();
    static QString callEventDescription(const TimelineEvent &e,
                                        const QString &actorDisplayName);

    void retranslate();

    int rowCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    Q_INVOKABLE void requestOlder();
    Q_INVOKABLE void markVisibleAsRead(int firstVisibleRow, int lastVisibleRow);
    Q_INVOKABLE QString ownUserId() const { return m_selfUserId; }

    QString latestReadableEventId(qint64 *timestampMs = nullptr) const;

    Q_INVOKABLE QString stableIdAt(int row) const;
    Q_INVOKABLE QString eventIdAt(int row) const;
    Q_INVOKABLE int rowForStableId(const QString &stableId) const;
    Q_INVOKABLE int rowForEventId(const QString &eventId) const;
    static constexpr int kImageGridMaxTiles = 4;
    // The row whose grid draws this row's image, or `row` itself.
    Q_INVOKABLE int imageGridLeaderRow(int row) const;
    Q_INVOKABLE QVariantMap layoutMetadataAt(int row) const;

    // Whether the loaded event has thread replies (the same rule as the isThreadRoot role).
    Q_INVOKABLE bool isThreadRootEvent(const QString &eventId) const;
    Q_INVOKABLE QString visibleTextForEvent(const QString &eventId) const;
    // What a copy of the row carries: covered spoilers masked, and nothing for
    // media without a caption.
    Q_INVOKABLE QString copyTextForEvent(const QString &eventId) const;
    // What a screen reader may read: the visible text, with a covered
    // spoiler replaced by a spoken placeholder rather than block glyphs.
    Q_INVOKABLE QString accessibleTextForEvent(const QString &eventId) const;
    Q_INVOKABLE QVariantMap forwardSnapshotForEvent(const QString &eventId) const;
    Q_INVOKABLE QStringList messageIdsBetween(const QString &firstId,
                                              const QString &secondId) const;
    Q_INVOKABLE QStringList messageIdsInRows(int from, int to) const;
    Q_INVOKABLE QString bodyTextForMessages(const QStringList &eventIds) const;
    Q_INVOKABLE QString plainTextForMessages(const QStringList &eventIds,
                                             const QString &timeFormat,
                                             const QString &firstTail = {},
                                             const QString &lastHead = {}) const;
    // A blockquote with an attribution link for eventId, or for each
    // {eventId, text} part in order, ready to insert at the composer caret.
    Q_INVOKABLE bool canQuoteEvent(const QString &eventId) const;
    Q_INVOKABLE QString quoteTextForEvent(const QString &eventId) const;
    Q_INVOKABLE QString quoteTextForParts(const QVariantList &parts) const;
    Q_INVOKABLE QString replyPreviewForEvent(const QString &eventId) const;
    // Loaded rich replies to eventId, not m.thread replies, in timeline order.
    Q_INVOKABLE QVariantList repliesForEvent(const QString &eventId) const;
    Q_INVOKABLE QString mediaKeyForEvent(const QString &eventId) const;

    // A resolved source for one shared-playback session, or a fixed refusal.
    // Only an eligible source carries identity and media fields; `reason` is
    // a stable token, never remote content.
    struct SharedPlaybackSource {
        bool eligible = false;
        QString category;
        QString reason;
        QString accountId;
        QString roomId;
        QString eventId;
        QString mediaKey;
        QString kind;
        QString revision;
        QString operationId;
        QString seekability;
        QString filename;
        QString mimetype;
        qint64 durationMs = 0;
        qint64 sizeBytes = 0;
        bool isVoice = false;
        bool spoiler = false;
        QVariantMap toVariantMap() const;
    };
    Q_INVOKABLE QVariantMap sharedPlaybackSource(const QString &accountId,
                                                 const QString &roomId,
                                                 const QString &eventId,
                                                 bool spoilerRevealed) const;
    // The validated local media key for an audio, video or playable file row.
    // Seekability is not implied; callers verify it through MediaBridge. A
    // covered spoiler yields no key until the reader passes spoilerRevealed.
    Q_INVOKABLE QString playableMediaKeyForEvent(const QString &eventId,
                                                 bool spoilerRevealed) const;
    // Records the player's actual seekability verdict for the operation the
    // descriptor issued. Stale account/backend/view generations are rejected.
    Q_INVOKABLE bool recordSharedPlaybackSeekability(
        const QString &eventId, const QString &operationId, bool seekable);

    void setInlineImageAspect(std::function<double(const QString &source)> aspect);
    void setInlineImageResolver(
        std::function<QString(const QString &mxcUri)> resolve);
    void notifyInlineImagesChanged();

    Q_INVOKABLE QString sanitizedHtmlForEvent(const QString &eventId) const;

    bool searchActive() const { return m_searchActive; }
    QString searchQuery() const { return m_searchQuery; }
    int searchResultCount() const { return m_searchResults.size(); }
    int searchCurrentPosition() const
    { return m_searchIndex < 0 ? 0 : m_searchIndex + 1; }
    QString searchCurrentEventId() const
    { return m_searchIndex < 0 ? QString{} : m_searchResults.at(m_searchIndex); }
    Q_INVOKABLE void beginSearch(const QString &query);
    Q_INVOKABLE void updateSearch(const QString &query);
    Q_INVOKABLE void searchNext();
    Q_INVOKABLE void searchPrev();
    Q_INVOKABLE void endSearch();
    Q_INVOKABLE QString messagePermalink(const QString &eventId) const;
    Q_INVOKABLE QString realRoomIdForEvent(const QString &eventId) const;
    bool isEventRedacted(const QString &roomId, const QString &eventId) const;
    QVariantMap nextVoiceMessage(const QString &roomId,
                                 const QString &afterEventId) const;
    QVariantList voiceRunAfter(const QString &roomId,
                               const QString &afterEventId,
                               const QString &threadRootId = {},
                               int max = 50) const;
    Q_INVOKABLE int readMarkerRow() const;
    bool firstUnreadShown() const;
    Q_INVOKABLE int stateActivityRowCount() const;
    Q_INVOKABLE int stateGroupCount() const;
    Q_INVOKABLE QVariantMap messageDetails(const QString &eventId) const;
    // A plain reading view over the loaded rows: message order, current edit
    // text, redaction state and a stable source link per row.
    Q_INVOKABLE QVariantList readerRows() const;
    Q_INVOKABLE QVariantMap cumulativeReadersForEvent(const QString &eventId) const;
    Q_INVOKABLE void requestEditHistory(const QString &eventId);
    Q_INVOKABLE void requestEventSource(const QString &eventId);
    Q_INVOKABLE QString sanitizeHtml(const QString &html) const;
    Q_INVOKABLE QString editDiffHtml(const QString &before, const QString &after,
                                     const QString &added, const QString &removed) const;
    // As a live row renders it: spoilers hidden, inline images resolved.
    QString renderHtml(const QString &html) const;
    Q_INVOKABLE bool canEditEvent(const QString &eventId) const;
    Q_INVOKABLE bool canRedactEvent(const QString &eventId,
                                    bool canRedactOthers = false) const;
    Q_INVOKABLE void redactEvent(const QString &eventId,
                                 const QString &reason = QString());
    Q_INVOKABLE void toggleReaction(const QString &eventId, const QString &key);

    Q_INVOKABLE void retrySend(int row);
    Q_INVOKABLE bool canCancelSend(int row) const;
    Q_INVOKABLE void cancelSend(int row);

    Q_INVOKABLE void retryDecryption();

    Q_INVOKABLE QVariantList imageEntries() const;
    Q_INVOKABLE QVariantList mediaEntries() const;
    // The viewer opens around one item, not over every image in the room.
    Q_INVOKABLE int imageIndexFor(const QString &mediaKey,
                                  const QString &httpUrl) const;
    Q_INVOKABLE QVariantMap imageWindow(int index, int radius) const;
    // Opening: find the clicked image and build only its window in one walk.
    Q_INVOKABLE QVariantMap imageWindowFor(const QString &mediaKey,
                                           const QString &httpUrl,
                                           int radius) const;

    Q_INVOKABLE void setMentionStyle(const QString &accentColor,
                                     const QString &softColor,
                                     const QString &codeBackground = QString(),
                                     const QString &linkColor = QString(),
                                     bool underlineLinks = false);

    Q_INVOKABLE void setQuoteStyle(const QString &bar, const QString &ink);
    Q_INVOKABLE void setSpoilerStyle(const QString &cover);

    Q_INVOKABLE QString markRoomMention(const QString &safeHtml,
                                        const QString &fill,
                                        const QString &ink) const;

    Q_INVOKABLE QString markDateTimeChips(const QString &safeHtml,
                                          const QString &clockFormat,
                                          const QString &fill,
                                          const QString &ink) const;

Q_SIGNALS:
    // SENSITIVE in encrypted rooms (plaintext bodies, decrypted JSON): display
    // and drop, never log or store. `partial` means not the whole history; see
    // MatrixClient::editHistoryReceived.
    void editHistoryReceived(const QString &eventId, bool ok, bool partial,
                             const QVariantList &revisions);
    void eventSourceReceived(const QString &eventId, bool ok,
                             const QString &json, const QVariantMap &encryption);
    void roomIdChanged();
    void sharedPlaybackSeekabilityRecorded(const QString &eventId);
    void countChanged();
    void firstUnreadShownChanged();
    void latestCallEventIdChanged();
    void typingTextChanged();
    void paginationChanged();
    void olderPrepended(int count);
    void searchChanged();
    void showRoomActivityChanged();
    void showMembershipEventsChanged();
    void showProfileChangeEventsChanged();
    void threadPresentationChanged();
    void threadFilterRootIdChanged();
    void pendingReloadChanged();
    void deferredReloadApplied(const QString &roomId);

private Q_SLOTS:
    void onEventAppended(const QString &roomId, const TimelineEvent &event);
    void onEventReplaced(const QString &roomId,
                         const QString &oldEventId,
                         const TimelineEvent &newEvent);
    void onEventStatusChanged(const QString &roomId,
                              const QString &eventId,
                              TimelineEvent::Status status);
    void onEventEdited(const QString &roomId, const QString &eventId);
    void onEventRedacted(const QString &roomId, const QString &eventId);
    void onReactionsChanged(const QString &roomId, const QString &eventId);
    void onEventsPrepended(const QString &roomId, const QList<TimelineEvent> &events);
    void onTimelineReset(const QString &roomId);
    void onEventInsertedAt(const QString &roomId, int index,
                           const TimelineEvent &event);
    void onEventsInsertedAt(const QString &roomId, int index,
                            const QList<TimelineEvent> &events);
    void onEventChangedAt(const QString &roomId, int index,
                          const TimelineEvent &event);
    void onEventRemovedAt(const QString &roomId, int index);
    void onEventsTruncatedTo(const QString &roomId, int length);
    void onLoggedOut();
    void onSendCancelTooLate(const QString &roomId, const QString &transactionId,
                             const QString &eventId);
    void onTypingChanged(const QString &roomId);
    void onMembersChanged(const QString &roomId);
    int refreshStaleMentionRows();
    void onPaginationStateChanged(const QString &roomId);

private:
    const TimelineEvent *eventForId(const QString &eventId) const;
    const TimelineEvent *loadedReplyTarget(const TimelineEvent &reply) const;
    QString replySenderUserId(const TimelineEvent &reply) const;
    void refreshQuotesOfRepliesTo(const QSet<QString> &inserted);
    void recomputeSearch();
    void reload();
    void resetEvents(QList<TimelineEvent> events);
    void cancelPendingReload();
    void applyPendingReload();
    void schedulePendingReload(quint64 serial);
    QString sharedPlaybackKeyForEvent(const QString &eventId,
                                      QString *reason) const;
    QString sharedPlaybackProbeId(const TimelineEvent &event,
                                  const QString &revision) const;
    // Lazily rebuilt eventId -> row map behind rowForEventId/eventForId. Every
    // structural mutation (and whole-event replacement, which can rename local:
    // -> remote) calls invalidateRowIndex(); the next lookup rebuilds in O(n).
    void invalidateRowIndex() const
    {
        m_rowIndexDirty = true;
        m_imageGridDirty = true;
        m_dividerChronologyDirty = true;
    }
    const QHash<QString, int> &latestReceiptRows() const;
    mutable QHash<QString, int> m_latestReceiptRow;
    mutable bool m_latestReceiptRowDirty = true;
    void invalidateReceiptIndex() const { m_latestReceiptRowDirty = true; }
    QHash<QString, QString> receiptPositionsByEvent() const;
    const QHash<QString, int> &rowIndex() const;
    void refreshTypingText();
    QVariantList reactionsVariant(const TimelineEvent &e) const;
    QString memberDisplayName(const QString &roomId,
                              const QString &userId) const;
    QString readerDisplayName(const QString &roomId,
                              const QString &userId) const;
    QString readerAvatarMxc(const QString &roomId,
                            const QString &userId) const;
    void refreshReceiptReader(const QString &userId);
    QString visibleBodyFor(const TimelineEvent &e) const;
    bool dividerIntroducesVisibleContent(int dividerRow) const;
    bool dividerIntroducesVisibleContentIgnoringChronology(int dividerRow) const;
    QDate dividerDay(int dividerRow) const;
    void ensureDividerChronology() const;
    QDate latestShownDividerDateBefore(int row) const;
    mutable bool m_dividerChronologyDirty = true;
    mutable QList<QDate> m_latestShownDividerDates;
    QVariantList pollAnswersVariant(const TimelineEvent &e) const;
    QVariantList readReceiptsVariant(const TimelineEvent &e) const;
    QList<ReadReceipt> hostedReceipts(int row, int *reportedTotal) const;
    void announceReceiptHost(int row, const QHash<QString, QString> &before,
                             bool hostingChanged, bool announceRow);
    int stateGroupLeaderRow(int row) const;
    bool isVisibleStateEntry(const TimelineEvent &e) const;
    bool dividerJoinsStateRun(int dividerRow) const;
    bool isOmittedRedaction(const TimelineEvent &e) const;
    int deletedGroupLeaderRow(int row) const;
    int deletedGroupLengthFrom(int leaderRow) const;
    QVariantList stateGroupEntriesFrom(int leaderRow) const;

    struct ImageGridSlot {
        int leaderRow = -1;
        int index = -1;
        int size = 0;
    };
    bool imageGridEligible(const TimelineEvent &e) const;
    bool imageGridJoins(const TimelineEvent &previous,
                        const TimelineEvent &e) const;
    const QList<ImageGridSlot> &imageGridSlots() const;
    bool isImageGridFollower(int row) const;
    QVariantList imageGridItemsFrom(int leaderRow) const;
    QString imageGridSignature(int row) const;
    void refreshImageGrid();
    void forgetImageGridAnnouncements();
    mutable QList<ImageGridSlot> m_imageGridSlots;
    mutable bool m_imageGridDirty = true;
    QHash<QString, QString> m_imageGridAnnounced;

    bool rowHostsReceipts(int row) const;
    int receiptHostRow(int row) const;
    int sentReceiptRow() const;
    void refreshSentReceipt();
    QString m_sentReceiptEventId;
    bool m_refreshingSentReceipt = false;
    void emitPresentationGroupingChanged(int first, int last);
    void refreshActivityPresentation();
    QString senderDisplayName(const TimelineEvent &event) const;
    QString quoteBodyForEvent(const TimelineEvent &event) const;
    QString quoteAttributionForEvent(const TimelineEvent &event) const;
    QString quotePieceForEvent(const QString &eventId,
                               const QString &selectedText) const;
    QString senderInitials(const TimelineEvent &event) const;
    bool isVisualMessage(const TimelineEvent &event) const;
    int previousMessageRowForGrouping(int row) const;
    int nextMessageRowForGrouping(int row) const;
    bool continuesSenderGroup(int row) const;
    bool groupingInputsDiffer(const TimelineEvent &before,
                              const TimelineEvent &after) const;
    QUrl mediaHttp(const QString &mxc) const;
    QUrl mediaThumbHttp(const QString &mxc, int w, int h) const;
    void appendMediaEntryMaps(const TimelineEvent &event, int raw,
                              bool imagesOnly, QVariantList &out) const;
    QList<QPair<int, int>> imageRefs(const QString &mediaKey,
                                     const QString &httpUrl,
                                     int *found) const;
    QVariantMap buildImageWindow(const QList<QPair<int, int>> &refs,
                                 int index, int radius) const;

    MatrixClient *m_client = nullptr;
    bool m_deferReloads = false;
    QPointer<QQuickWindow> m_reloadWindow;
    quint64 m_pendingReloadSerial = 0;
    quint64 m_nextReloadSerial = 0;
    QMetaObject::Connection m_reloadFrameConnection;
    QString m_roomId;
    // The room id every room-keyed lookup must use. A thread model's m_roomId
    // is the composite `room ␟ thread ␟ root` (what addresses its diff stream),
    // and nothing room-keyed (member cache, membersChanged) matches it. Equal
    // to m_roomId for an ordinary room. Written only beside m_roomId.
    QString m_realRoomId;
    mutable QHash<QString, int> m_rowIndex;
    mutable bool m_rowIndexDirty = true;
    mutable QHash<QString, QString> m_sanitizedHtmlCache;
    mutable QHash<QString, QList<QPair<QString, QString>>> m_htmlMemberDeps;
    UserProfileResolver *m_profiles = nullptr;
    QString mentionNameFor(const QString &userId, bool ask) const;
    std::function<QString(const QString &)> m_inlineImageResolver;
    double inlineImageAspect(const QString &source) const;
    std::function<double(const QString &)> m_inlineImageAspect;
    mutable bool m_hasInlineEmoji = false;
    mutable QHash<QString, QVariantList> m_messageSegmentsCache;
    void forgetRenderedHtml(const QString &eventId);
    void clearRenderedHtml();

public:
    Q_INVOKABLE void toggleSpoilers(const QString &eventId);

private:
    QSet<QString> m_spoilersRevealed;
    QHash<QString, QPair<QString, bool>> m_sharedSeekability;
    quint64 m_viewGeneration = 0;
    QSet<QString> m_cancelRequested;
    QSet<QString> m_tooLateToCancel;
    QString m_selfUserId;
    QList<TimelineEvent> m_events;
    QSet<QString> m_ignoredUsers;
    void setIgnoredUsers(const QStringList &users);
    void askIgnoredUsers();
    quint64 m_ignoredAskOp = 0;
    quint64 m_ignoredFloorOp = 0;
    quint64 m_ignoredStaleOp = 0;
    QString m_latestCallEventId;
    QHash<QString, int> m_threadReplyCounts;
    void rebuildThreadReplyIndex();
    // Target event id -> loaded rich-reply event ids, excluding thread replies.
    QHash<QString, QStringList> m_repliesByTarget;
    void rebuildReplyIndex();
    void updateReplyIndexForRowChange(const TimelineEvent &before,
                                      const TimelineEvent &after);
    void refreshReplyCountFor(const QString &targetEventId);
    void notifyReplyCountsChanged();
    QHash<QString, QString> m_senderAvatarIndex;
    QHash<QString, QString> m_senderNameIndex;
    void noteSenderProfile(const TimelineEvent &event);
    void rebuildSenderProfileIndex();
    QString m_typingText;

    bool m_searchActive = false;
    QString m_searchQuery;
    QStringList m_searchResults;
    int m_searchIndex = -1;

    QString m_mentionAccentColor;
    QString m_mentionLinkColor;
    QString m_codeBackgroundColor;
    bool m_underlineMentions = false;
    QString m_quoteBarColor;
    QString m_quoteInkColor;
    QString m_spoilerCoverColor;

    bool m_showRoomActivity = true;
    bool m_showMembershipEvents = true;
    bool m_showProfileChangeEvents = true;
    bool m_showRedactions = true;
    bool m_threadRepliesInline = false;
    QString m_threadFilterRootId;
    bool m_hideThreadReplies = false;
    int m_senderGroupWindowSeconds = kDefaultSenderGroupWindowSeconds;
};
