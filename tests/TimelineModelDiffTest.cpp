
#include "matrix/MatrixClient.h"
#include "matrix/RustTimelineIngest.h"
#include "models/TimelineModel.h"
#include "profile/UserProfileResolver.h"

#include <QJsonObject>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QTranslator>
#include <QtTest/QtTest>

namespace {

const QString kRoom = QStringLiteral("!room:example.org");

TimelineEvent makeEvent(const QString &eventId, const QString &body,
                        TimelineEvent::Status status = TimelineEvent::Sent)
{
    TimelineEvent e;
    e.eventId = eventId;
    e.itemId = QStringLiteral("uid-") + eventId;
    e.roomId = kRoom;
    e.sender = QStringLiteral("@alice:example.org");
    e.body = body;
    e.timestamp = QDateTime::fromMSecsSinceEpoch(1700000000000);
    e.status = status;
    return e;
}

TimelineEvent makeImage(const QString &eventId, const QString &sender,
                        int secondsAfterBase)
{
    TimelineEvent e = makeEvent(eventId, eventId.mid(1) + QStringLiteral(".jpg"));
    e.type = TimelineEvent::Image;
    e.sender = sender;
    e.mediaFilename = e.body;
    e.mediaMimetype = QStringLiteral("image/jpeg");
    e.mediaMxcUrl = QStringLiteral("mxc://example.org/") + eventId.mid(1);
    e.mediaKey = eventId;
    e.mediaSourceAvailable = true;
    e.mediaWidth = 800;
    e.mediaHeight = 600;
    e.timestamp = QDateTime::fromMSecsSinceEpoch(1700000000000)
                      .addSecs(secondsAfterBase);
    return e;
}

TimelineEvent makeMedia(const QString &eventId, TimelineEvent::Type type,
                        const QString &mimetype, qint64 durationMs = 9000)
{
    TimelineEvent e =
        makeEvent(eventId, eventId.mid(1) + QStringLiteral(".bin"));
    e.type = type;
    e.mediaFilename = eventId.mid(1) + QStringLiteral(".bin");
    e.mediaMimetype = mimetype;
    e.mediaMxcUrl = QStringLiteral("mxc://example.org/") + eventId.mid(1);
    e.mediaKey = eventId;
    e.mediaSourceAvailable = true;
    e.mediaSize = 4096;
    e.mediaDurationMs = durationMs;
    return e;
}

QVariantMap resolveSharedSource(
    TimelineModel *model, const QString &eventId, bool spoilerRevealed = false,
    const QString &account = QStringLiteral("@me:example.org"),
    const QString &room = kRoom)
{
    QVariantMap source;
    const bool invoked = QMetaObject::invokeMethod(
        model, "sharedPlaybackSource", Qt::DirectConnection,
        Q_RETURN_ARG(QVariantMap, source), Q_ARG(QString, account),
        Q_ARG(QString, room), Q_ARG(QString, eventId),
        Q_ARG(bool, spoilerRevealed));
    if (!invoked)
        source.insert(QStringLiteral("invoked"), false);
    return source;
}

QString resolvePlayableKey(TimelineModel *model, const QString &eventId,
                           bool spoilerRevealed = false)
{
    QString key;
    const bool invoked = QMetaObject::invokeMethod(
        model, "playableMediaKeyForEvent", Qt::DirectConnection,
        Q_RETURN_ARG(QString, key), Q_ARG(QString, eventId),
        Q_ARG(bool, spoilerRevealed));
    return invoked ? key : QStringLiteral("missing");
}

bool recordSeekability(TimelineModel *model, const QString &eventId,
                       const QString &operationId, bool seekable)
{
    bool accepted = false;
    const bool invoked = QMetaObject::invokeMethod(
        model, "recordSharedPlaybackSeekability", Qt::DirectConnection,
        Q_RETURN_ARG(bool, accepted), Q_ARG(QString, eventId),
        Q_ARG(QString, operationId), Q_ARG(bool, seekable));
    return invoked && accepted;
}

QVariantList repliesFor(TimelineModel *model, const QString &eventId)
{
    QVariantList rows;
    QMetaObject::invokeMethod(model, "repliesForEvent",
                              Q_RETURN_ARG(QVariantList, rows),
                              Q_ARG(QString, eventId));
    return rows;
}

class FakeClient : public MatrixClient
{
    Q_OBJECT
public:
    explicit FakeClient(QObject *parent = nullptr) : MatrixClient(parent) {}

    QList<TimelineEvent> mirror;
    QString userId = QStringLiteral("@me:example.org");
    QStringList retriedTransactions;
    QStringList cancelledTransactions;
    bool cancelSupported = true;
    QStringList typingUsers;
    QHash<QString, QString> displayNames;
    QHash<QString, QString> avatarMxc;
    mutable int displayNameLookups = 0;

    void login(const QString &, const QString &, const QString &) override {}
    void logout() override { Q_EMIT loggedOut(); }
    bool restoreSession() override { return false; }
    bool isLoggedIn() const override { return true; }
    QString currentUserId() const override { return userId; }
    QString homeserverUrl() const override { return {}; }
    void startSync() override {}
    void stopSync() override {}
    ConnectionState connectionState() const override { return Syncing; }
    QList<RoomInfo> rooms() const override { return {}; }
    QHash<QString, RoomInfo> roomInfos;
    RoomInfo roomInfo(const QString &roomId) const override
    {
        return roomInfos.value(roomId);
    }
    QList<TimelineEvent> timeline(const QString &roomId) const override
    {
        return (roomId == kRoom || (!mirrorAlias.isEmpty()
                                    && roomId == mirrorAlias))
            ? mirror : QList<TimelineEvent>{};
    }
    QString mirrorAlias;
    QHash<QString, QHash<QString, QString>> roomDisplayNames;
    QHash<QString, QHash<QString, QString>> roomAvatarMxc;
    mutable QStringList displayNameRoomsAsked;
    QString displayNameFor(const QString &roomId,
                           const QString &userId) const override
    {
        ++displayNameLookups;
        displayNameRoomsAsked.append(roomId);
        const auto scoped = roomDisplayNames.constFind(roomId);
        if (scoped != roomDisplayNames.constEnd()) {
            const auto name = scoped->constFind(userId);
            if (name != scoped->constEnd())
                return name.value();
        }
        if (!roomDisplayNames.isEmpty())
            return userId;
        return displayNames.value(userId, userId);
    }
    QString avatarMxcFor(const QString &roomId,
                         const QString &userId) const override
    {
        const auto scoped = roomAvatarMxc.constFind(roomId);
        if (scoped != roomAvatarMxc.constEnd())
            return scoped->value(userId);
        if (!roomAvatarMxc.isEmpty())
            return {};
        return avatarMxc.value(userId);
    }
    QStringList typingUsersFor(const QString &) const override { return typingUsers; }
    QUrl mediaDownloadUrl(const QString &) const override { return {}; }
    QUrl mediaThumbnailUrl(const QString &, int, int, bool) const override
    {
        return {};
    }
    void sendTextMessage(const QString &, const QString &) override {}
    void sendReply(const QString &, const QString &, const QString &) override {}
    void editMessage(const QString &, const QString &, const QString &) override {}
    QStringList redacted;
    void redactEvent(const QString &, const QString &eventId,
                     const QString &) override
    {
        redacted.append(eventId);
    }
    void toggleReaction(const QString &, const QString &, const QString &) override {}
    void sendTyping(const QString &, bool, int) override {}
    QStringList profileFetches;
    quint64 fetchUserProfile(const QString &userId) override
    {
        profileFetches.append(userId);
        return static_cast<quint64>(profileFetches.size());
    }
    QList<QPair<QString, QString>> readReceipts;
    void sendReadReceipt(const QString &roomId, const QString &eventId) override
    {
        readReceipts.append({ roomId, eventId });
    }
    void sendImage(const QString &, const QString &) override {}
    void sendFile(const QString &, const QString &) override {}
    void loadOlderMessages(const QString &) override {}
    bool canPaginate(const QString &) const override { return false; }
    bool paginating(const QString &) const override { return false; }
    void retryFailedSend(const QString &, const QString &txn) override
    {
        retriedTransactions.append(txn);
    }
    bool supportsCancelSend() const override { return cancelSupported; }
    // Does not remove the row: an abort can lose the race with the server,
    // and only the backend's own answer may drop the item.
    void cancelSend(const QString &, const QString &txn) override
    {
        cancelledTransactions.append(txn);
    }
};

}

class TimelineModelDiffTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void consecutiveDeletionsCollapseIntoOneRow();
    void consecutiveImagesFromOneSenderFormGridsOfAtMostFour();
    void anImageGridBreaksOnSenderTextCaptionTimeAndThread();
    void anImageGridLeavesOutAFilenameLessCaptionedImage();
    void anImageGridLeavesOutReactedRedactedEditedAndPendingImages();
    void anImageGridRegroupsWhenARowIsInsertedOrRemovedInTheMiddle();
    void anImageGridRowHostsItsMembersReceipts();
    void removedMessagesLeaveNoRowWithThePlaceholderOff();
    void aRootRedactedInPlaceStaysAThreadEntry();
    void isThreadRootEventAnswersForARootAndNotForAPlainEventOrAnUnknownOne();
    void init();
    void cleanup();

    void voiceReplyPreviewsKeepCopyTextAsTheFileName();
    void replyPreviewsOfASpoilerConcealIt();
    void aQuoteWithNoEmbeddedDetailsIsReadFromTheLoadedTarget();
    void aReplyToMyMessageIsFlaggedEvenWhenDetailsArriveLate();
    void anEnrichedReplyToMyMessageIsFlaggedWhenTheTargetArrives();
    void aQuoteFollowsItsTargetWhenTheTargetChanges();
    void aRedactedTargetDropsTheQuoteAndItsCachedExcerpt();
    void aQuoteOfASpoilerShowsNoThumbnail();
    void hiddenActivityKeepsSecurityChangesAndTheirDateVisible();
    void pollRelationRowsAreNotVisibleStateEntries();
    void realCountExcludesVirtualRows();
    void aGalleryRowListsEveryItemForTheDelegateAndTheViewer();
    void sharedPlaybackResolvesAudioVideoAndPlayableFiles();
    void sharedPlaybackResolvesARecognisedUndatedFile();
    void sharedPlaybackGeneralisesPlayableKeyLookup();
    void sharedPlaybackRefusesImagesUnknownFilesAndOtherRows();
    void sharedPlaybackRequiresMatchingAccountRoomAndEvent();
    void sharedPlaybackRefusesRedactedUndecryptableAndUnresolvedSources();
    void sharedPlaybackHonoursSpoilerReveal();
    void sharedPlaybackRevisionTracksSourceEditsAndRedaction();
    void sharedPlaybackRevisionsFollowEffectiveReplacementId();
    void sharedPlaybackRejectsALateProbeAfterReplacement();
    void sharedPlaybackRefusesUntrustedMediaKeys();
    void sharedPlaybackKeepsImageKeyAndVoiceRunBehavior();
    void appendAddsRow();
    void prependAddsRowsAtTop();
    void insertAtAddsRowInPlace();
    void changedAtUpdatesRowInPlace();
    void removedAtRemovesRow();
    void truncatedToShortens();
    void resetReloadsFromClient();
    void staleRoomSignalsIgnored();
    void invalidIndexSelfHeals();
    void undecryptableToDecryptedInPlace();
    void receiptsOnBodilessRowsLandOnTheRowAbove();
    void localEchoReconciliation();
    void retrySendRoutesTransaction();
    void retrySendIgnoresNonFailedRows();
    void sendRefusalCategoriesAreAllowListedWithoutResending();
    void cancelSendRoutesSendingAndFailedRowsOnly();
    void cancelSendNeverRemovesTheRowItself();
    void aCancelTooLateOffersDeleteForEveryoneAndRedactsNothing();
    void uploadProgressIsMinusOneUntilTheSdkReportsATotal();
    void loggedOutClearsModel();
    void stableRoleData();
    void roomMentionPresentationNeedsPushHighlight();
    void typingTextFormatsByCount();
    void senderIdentityRolesUseSdkProfileAndSafeAvatarMxc();
    void senderGroupingBoundariesAreDeterministic();
    void readMarkerDoesNotBreakSenderGroupButVisibleRowsDo();
    void senderGroupsBreakAtThreadContextAndFollowTheWindowPolicy();
    void anUndecryptableThreadReplyIsANoticeNotAMessage();
    void mediaAndPaginationPreserveSenderGrouping();
    void groupingRefreshCoalescesAcrossPrependBurst();
    void memberProfileUpdateEmitsIdentityRoles();
    void replyToSenderResolvesDisplayNameWithLocalpartFallback();
    void aReplyQuoteAsksTheGlobalProfileWhenTheMemberCacheHasNothing();
    void aLoadedReplyTargetsQuoteAsksTheGlobalProfileToo();
    void aThreadSummaryAsksTheGlobalProfileWhenTheMemberCacheHasNothing();
    void aMentionPillInACodeBlockMessageAsksTheGlobalProfile();
    void threadRoleIndexTracksEveryStructuralMutation();
    void replyIndexIsBuiltFromLoadedReplyTargets();
    void replyIndexUpdatesOnAppendAndRedaction();
    void replyIndexLeavesThreadRepliesOut();
    void aChangeThatTouchesNoReplyFieldEmitsNoReplyCount();
    void redactingATargetResignalsItsReplyCount();
    void anInsertedReplyKeepsTheRepliesInTimelineOrder();
    void repliesForEventRequiresItsTargetToBeLoaded();
    void clientSwitchDoesNotLeakSenderProfile();
    void messageActionsUseStableIdentityAndSafeMetadata();
    void messagePermalinkUsesTheRoomRosterServers();
    void staleAndInapplicableMessageActionsAreRejected();
    void messageDetailValuesGoThroughTheTranslator();
    void moderatorsMayRemoveOthersMessagesButNeverEditThem();
    void anUndecryptableOwnMessageCannotBeEdited();
    void theWaveformRoleCarriesTheRawBuckets();
    void aSenderNameEqualToTheMxidFallsThroughToARealName();
    void pollRolesExposeOutcomeAndEndPermission();
    void aPollCanBeRepliedToAndQuotedByItsQuestion();
    void readReceiptsRoleResolvesExcludesSelfAndSortsNewestFirst();
    void reactorsUseSeenNamesAndResolveProfilesWithRepaint();
    void aRowShowsItsSendersRosterNameNotTheOneItCarries();
    void aQuoteAndAThreadSummaryShowTheRosterNameToo();
    void aReaderMissingFromTheMemberCacheKeepsTheNameTheTimelineShows();
    void aSenderNameLosesItsDirectionOverridesFromEverySource();
    void theQuoteTypingLineAndPillsLoseDirectionOverridesToo();
    void aReaderKnownNowhereGetsTheirGlobalProfileAndTheChipRepaints();
    void theSentCheckFollowsTheNewestOwnMessageUntilSomeoneReadsIt();
    void theSentCheckGoesWhenTheOtherUserAnswersWithAReceiptOnTheirNewRow();
    void readReceiptsUpdateViaSetDiffAndMemberHydration();
    void memberHydrationRerendersOnlyRowsWhoseMentionsChanged();
    void aReaderShowsOnOneHostOnlyAndTheOldHostIsReannounced();
    void theSeenByListIsCumulativeFromTheClickedMessage();
    void removingTheNewestReceiptRowHandsTheReaderBackToTheOlderHost();
    void receiptOnlySetKeepsThreadIndexWithoutRebuild();
    void readMarkerRowsStayReceiptFreeWithoutIndexDrift();
    void twoReadersAdvanceIndependentlyWithoutLoss();
    void searchFindsMatchesAndNavigatesWithWrap();
    void searchUpdatesOnPaginationInsert();
    void searchClearsOnRoomSwitchAndEnd();
    void searchSurvivesEditAndExcludesRedacted();
    void messageSegmentsSplitCodeBlocksAndAreComputedOnce();
    void messageSegmentsStayEmptyAndFreeForOrdinaryBodies();
    void reactionRolesNameTheReactorsAndKeepTheUncappedTotal();
    // A thread model's roomId is the composite `room ␟ thread ␟ root`; no
    // room-keyed lookup may be made with it.
    void threadModelResolvesEveryIdentityAgainstTheRealRoom();
    void memberHydrationReachesAThreadModel();
    void anOrdinaryRoomModelStillAsksWithItsOwnRoomId();
    void markVisibleAsReadNeverSendsARoomReceiptForAThread();
    void copiedMessagesMaskCoveredSpoilersAndSkipUncaptionedMedia();
    void aQuoteIsABlockquoteWithALinkedAttribution();
    void aQuoteKeepsCodeFencedAndEscapesTheRest();
    void quotePartsCoverSelectionsSendersAndThreadPermalinks();
    void editHistorySanitizerKeepsSpoilersCovered();
    void inlineCodeInTheBodyRoleBecomesACopyLink();

private:
    QString openThreadModel();
    FakeClient *m_client = nullptr;
    TimelineModel *m_model = nullptr;
};

void TimelineModelDiffTest::init()
{
    m_client = new FakeClient(this);
    m_model = new TimelineModel(this);
    m_model->setClient(m_client);
    m_client->mirror = { makeEvent(QStringLiteral("$e0"), QStringLiteral("m0")),
                         makeEvent(QStringLiteral("$e1"), QStringLiteral("m1")) };
    m_model->setRoomId(kRoom);
    QCOMPARE(m_model->rowCount(), 2);
}

void TimelineModelDiffTest::roomMentionPresentationNeedsPushHighlight()
{
    const QString chip = m_model->markRoomMention(
        QStringLiteral("@room"), QStringLiteral("#e13239"),
        QStringLiteral("#ffffff"));
    QVERIFY(chip.contains(QStringLiteral("background-color:#e13239")));
    QVERIFY(chip.contains(QStringLiteral("color:#ffffff")));
    const QString escaped = m_model->markRoomMention(
        QStringLiteral("@room"), QStringLiteral("#e13239\" onclick=\"x"),
        QStringLiteral("#ffffff"));
    QVERIFY(!escaped.contains(QStringLiteral("onclick")));

    TimelineEvent room = makeEvent(QStringLiteral("$room-mention"),
                                   QStringLiteral("@room update"));
    room.mentionsRoom = true;
    room.pushVerdict = TimelineEvent::PushVerdict::Notify;
    m_client->mirror.append(room);
    Q_EMIT m_client->eventAppended(kRoom, room);
    const QModelIndex row = m_model->index(2);
    QCOMPARE(m_model->data(row, TimelineModel::MentionsRoomRole).toBool(), true);
    QCOMPARE(m_model->data(row, TimelineModel::RoomMentionHighlightedRole).toBool(), false);
    QCOMPARE(m_model->data(row, TimelineModel::PushHighlightedRole).toBool(), false);

    room.pushHighlight = true;
    room.roomMentionHighlighted = true;
    m_client->mirror[2] = room;
    Q_EMIT m_client->eventReplaced(kRoom, room.eventId, room);
    QCOMPARE(m_model->data(row, TimelineModel::RoomMentionHighlightedRole).toBool(), true);
    QCOMPARE(m_model->data(row, TimelineModel::PushHighlightedRole).toBool(), true);
}

void TimelineModelDiffTest::aGalleryRowListsEveryItemForTheDelegateAndTheViewer()
{
    TimelineEvent gallery = makeEvent(QStringLiteral("$g"), QString{});
    gallery.type = TimelineEvent::Image;
    gallery.mediaKey = QStringLiteral("$g");
    gallery.mediaFilename = QStringLiteral("before.png");
    gallery.mediaSourceAvailable = true;
    GalleryItem a;
    a.mediaKey = QStringLiteral("$g");
    a.kind = QStringLiteral("image");
    a.filename = QStringLiteral("before.png");
    a.width = 1280;
    GalleryItem b;
    b.mediaKey = QStringLiteral("$g#item1");
    b.kind = QStringLiteral("image");
    b.filename = QStringLiteral("after.png");
    b.thumbAvailable = true;
    gallery.galleryItems = { a, b };
    TimelineEvent reply = makeEvent(QStringLiteral("$r"), QStringLiteral("nice"));
    reply.replyToEventId = QStringLiteral("$g");
    reply.replyToKind = QStringLiteral("image");
    reply.replyToCount = 2;
    m_client->mirror = { gallery, reply };
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(m_model->rowCount(), 2);

    int galleryRow = -1;
    int replyRow = -1;
    for (int r = 0; r < m_model->rowCount(); ++r) {
        const QString id = m_model->data(m_model->index(r), TimelineModel::EventIdRole)
                               .toString();
        if (id == QLatin1String("$g")) galleryRow = r;
        if (id == QLatin1String("$r")) replyRow = r;
    }
    QVERIFY(galleryRow >= 0 && replyRow >= 0);

    const QVariantList items =
        m_model->data(m_model->index(galleryRow), TimelineModel::GalleryItemsRole)
            .toList();
    QCOMPARE(items.size(), 2);
    QCOMPARE(items.at(1).toMap().value(QStringLiteral("mediaKey")).toString(),
             QStringLiteral("$g#item1"));
    QCOMPARE(items.at(1).toMap().value(QStringLiteral("filename")).toString(),
             QStringLiteral("after.png"));
    QVERIFY(items.at(1).toMap().value(QStringLiteral("thumbAvailable")).toBool());
    QVERIFY(m_model->roleNames().value(TimelineModel::GalleryItemsRole)
            == QByteArrayLiteral("galleryItems"));

    const QVariantList images = m_model->imageEntries();
    QCOMPARE(images.size(), 2);
    QCOMPARE(images.at(0).toMap().value(QStringLiteral("mediaKey")).toString(),
             QStringLiteral("$g"));
    QCOMPARE(images.at(1).toMap().value(QStringLiteral("mediaKey")).toString(),
             QStringLiteral("$g#item1"));

    QCOMPARE(m_model->data(m_model->index(replyRow), TimelineModel::ReplyToKindRole)
                 .toString(), QStringLiteral("image"));
    QCOMPARE(m_model->data(m_model->index(replyRow), TimelineModel::ReplyToCountRole)
                 .toInt(), 2);
    QVERIFY(m_model->data(m_model->index(replyRow), TimelineModel::GalleryItemsRole)
                .toList().isEmpty());
}

void TimelineModelDiffTest::sharedPlaybackResolvesAudioVideoAndPlayableFiles()
{
    TimelineEvent voice =
        makeMedia(QStringLiteral("$voice"), TimelineEvent::Audio,
                  QStringLiteral("audio/ogg"), 6000);
    voice.mediaIsVoice = true;
    TimelineEvent audio =
        makeMedia(QStringLiteral("$audio"), TimelineEvent::Audio,
                  QStringLiteral("audio/mpeg"), 9000);
    TimelineEvent video =
        makeMedia(QStringLiteral("$video"), TimelineEvent::Video,
                  QStringLiteral("video/mp4"), 12000);
    TimelineEvent audioFile =
        makeMedia(QStringLiteral("$afile"), TimelineEvent::File,
                  QStringLiteral("audio/ogg"), 7000);
    TimelineEvent videoFile =
        makeMedia(QStringLiteral("$vfile"), TimelineEvent::File,
                  QStringLiteral("application/octet-stream"), 0);
    videoFile.mediaFilename = QStringLiteral("clip.webm");
    m_client->mirror = { voice, audio, video, audioFile, videoFile };
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(m_model->rowCount(), 5);

    const auto check = [this](const QString &id, const QString &kind,
                              bool isVoice) {
        const QVariantMap pending = resolveSharedSource(m_model, id);
        QVERIFY2(pending.contains(QStringLiteral("eligible")),
                 qPrintable(QStringLiteral("no descriptor for ") + id));
        QCOMPARE(pending.value(QStringLiteral("eligible")).toBool(), false);
        QCOMPARE(pending.value(QStringLiteral("category")).toString(),
                 QStringLiteral("not_ready"));
        QCOMPARE(pending.value(QStringLiteral("reason")).toString(),
                 QStringLiteral("seekability_pending"));
        QCOMPARE(pending.value(QStringLiteral("seekability")).toString(),
                 QStringLiteral("pending"));
        QCOMPARE(pending.value(QStringLiteral("eventId")).toString(), id);
        QCOMPARE(pending.value(QStringLiteral("roomId")).toString(), kRoom);
        QCOMPARE(pending.value(QStringLiteral("accountId")).toString(),
                 QStringLiteral("@me:example.org"));
        QCOMPARE(pending.value(QStringLiteral("mediaKey")).toString(), id);
        QCOMPARE(pending.value(QStringLiteral("kind")).toString(), kind);
        const QString revision =
            pending.value(QStringLiteral("revision")).toString();
        QVERIFY(QRegularExpression(QStringLiteral("^[0-9a-f]{64}$"))
                    .match(revision)
                    .hasMatch());
        const QString operation =
            pending.value(QStringLiteral("operationId")).toString();
        QVERIFY(QRegularExpression(QStringLiteral("^[0-9a-f]{64}$"))
                    .match(operation)
                    .hasMatch());
        QCOMPARE(resolvePlayableKey(m_model, id), id);

        QVERIFY(recordSeekability(m_model, id, operation, true));
        const QVariantMap source = resolveSharedSource(m_model, id);
        QCOMPARE(source.value(QStringLiteral("eligible")).toBool(), true);
        QCOMPARE(source.value(QStringLiteral("category")).toString(),
                 QStringLiteral("eligible"));
        QCOMPARE(source.value(QStringLiteral("seekability")).toString(),
                 QStringLiteral("verified"));
        QCOMPARE(source.value(QStringLiteral("eventId")).toString(), id);
        QCOMPARE(source.value(QStringLiteral("roomId")).toString(), kRoom);
        QCOMPARE(source.value(QStringLiteral("accountId")).toString(),
                 QStringLiteral("@me:example.org"));
        QCOMPARE(source.value(QStringLiteral("mediaKey")).toString(), id);
        QCOMPARE(source.value(QStringLiteral("kind")).toString(), kind);
        QCOMPARE(source.value(QStringLiteral("isVoice")).toBool(), isVoice);
    };
    check(QStringLiteral("$voice"), QStringLiteral("audio"), true);
    check(QStringLiteral("$audio"), QStringLiteral("audio"), false);
    check(QStringLiteral("$video"), QStringLiteral("video"), false);
    check(QStringLiteral("$afile"), QStringLiteral("audio"), false);
    check(QStringLiteral("$vfile"), QStringLiteral("video"), false);
}

void TimelineModelDiffTest::sharedPlaybackResolvesARecognisedUndatedFile()
{
    TimelineEvent file =
        makeMedia(QStringLiteral("$undated"), TimelineEvent::File,
                  QStringLiteral("application/octet-stream"), 0);
    file.mediaFilename = QStringLiteral("track.mp3");
    m_client->mirror = { file };
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(m_model->rowCount(), 1);

    const QVariantMap pending =
        resolveSharedSource(m_model, QStringLiteral("$undated"));
    QVERIFY(pending.contains(QStringLiteral("eligible")));
    QCOMPARE(pending.value(QStringLiteral("eligible")).toBool(), false);
    QCOMPARE(pending.value(QStringLiteral("category")).toString(),
             QStringLiteral("not_ready"));
    QCOMPARE(pending.value(QStringLiteral("reason")).toString(),
             QStringLiteral("seekability_pending"));
    QCOMPARE(pending.value(QStringLiteral("mediaKey")).toString(),
             QStringLiteral("$undated"));
    QCOMPARE(pending.value(QStringLiteral("kind")).toString(),
             QStringLiteral("audio"));
    QCOMPARE(pending.value(QStringLiteral("durationMs")).toLongLong(), 0);
    const QString revision =
        pending.value(QStringLiteral("revision")).toString();
    QCOMPARE(revision.size(), 64);
    const QString operation =
        pending.value(QStringLiteral("operationId")).toString();
    QCOMPARE(operation.size(), 64);
    QCOMPARE(resolvePlayableKey(m_model, QStringLiteral("$undated")),
             QStringLiteral("$undated"));

    QVERIFY(recordSeekability(m_model, QStringLiteral("$undated"), operation,
                              false));
    const QVariantMap nonseekable =
        resolveSharedSource(m_model, QStringLiteral("$undated"));
    QCOMPARE(nonseekable.value(QStringLiteral("eligible")).toBool(), false);
    QCOMPARE(nonseekable.value(QStringLiteral("category")).toString(),
             QStringLiteral("unsupported"));
    QCOMPARE(nonseekable.value(QStringLiteral("reason")).toString(),
             QStringLiteral("nonseekable"));

    QVERIFY(recordSeekability(m_model, QStringLiteral("$undated"), operation,
                              true));
    const QVariantMap source =
        resolveSharedSource(m_model, QStringLiteral("$undated"));
    QCOMPARE(source.value(QStringLiteral("eligible")).toBool(), true);
    QCOMPARE(source.value(QStringLiteral("category")).toString(),
             QStringLiteral("eligible"));
    QCOMPARE(source.value(QStringLiteral("seekability")).toString(),
             QStringLiteral("verified"));
    QCOMPARE(source.value(QStringLiteral("mediaKey")).toString(),
             QStringLiteral("$undated"));
    QCOMPARE(source.value(QStringLiteral("kind")).toString(),
             QStringLiteral("audio"));
}

void TimelineModelDiffTest::sharedPlaybackGeneralisesPlayableKeyLookup()
{
    const TimelineEvent image =
        makeImage(QStringLiteral("$img"), QStringLiteral("@alice:example.org"),
                  0);
    const TimelineEvent audio =
        makeMedia(QStringLiteral("$aud"), TimelineEvent::Audio,
                  QStringLiteral("audio/mpeg"), 0);
    const TimelineEvent video =
        makeMedia(QStringLiteral("$vid"), TimelineEvent::Video,
                  QStringLiteral("video/mp4"), 0);
    const TimelineEvent audioFile =
        makeMedia(QStringLiteral("$afile"), TimelineEvent::File,
                  QStringLiteral("audio/ogg"), 0);
    TimelineEvent videoFile =
        makeMedia(QStringLiteral("$vfile"), TimelineEvent::File,
                  QStringLiteral("application/octet-stream"), 0);
    videoFile.mediaFilename = QStringLiteral("clip.webm");
    TimelineEvent textFile =
        makeMedia(QStringLiteral("$txt"), TimelineEvent::File,
                  QStringLiteral("text/plain"), 0);
    textFile.mediaFilename = QStringLiteral("notes.txt");
    TimelineEvent remote =
        makeMedia(QStringLiteral("$remote"), TimelineEvent::Audio,
                  QStringLiteral("audio/ogg"), 0);
    remote.mediaKey = QStringLiteral("https://evil.example/track.mp3");
    m_client->mirror = { image, audio, video, audioFile, videoFile, textFile,
                         remote };
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(m_model->rowCount(), 7);

    QCOMPARE(resolvePlayableKey(m_model, QStringLiteral("$aud")),
             QStringLiteral("$aud"));
    QCOMPARE(resolvePlayableKey(m_model, QStringLiteral("$vid")),
             QStringLiteral("$vid"));
    QCOMPARE(resolvePlayableKey(m_model, QStringLiteral("$afile")),
             QStringLiteral("$afile"));
    QCOMPARE(resolvePlayableKey(m_model, QStringLiteral("$vfile")),
             QStringLiteral("$vfile"));
    QCOMPARE(resolvePlayableKey(m_model, QStringLiteral("$img")), QString());
    QCOMPARE(resolvePlayableKey(m_model, QStringLiteral("$txt")), QString());
    QCOMPARE(resolvePlayableKey(m_model, QStringLiteral("$remote")),
             QString());

    // Reply thumbnails stay image-only.
    QCOMPARE(m_model->mediaKeyForEvent(QStringLiteral("$img")),
             QStringLiteral("$img"));
    QCOMPARE(m_model->mediaKeyForEvent(QStringLiteral("$aud")), QString());
}

void TimelineModelDiffTest::sharedPlaybackRefusesImagesUnknownFilesAndOtherRows()
{
    const TimelineEvent image =
        makeImage(QStringLiteral("$image"), QStringLiteral("@alice:example.org"),
                  0);
    TimelineEvent pdf = makeMedia(QStringLiteral("$pdf"), TimelineEvent::File,
                                  QStringLiteral("application/pdf"), 5000);
    pdf.mediaFilename = QStringLiteral("doc.pdf");
    TimelineEvent textFile =
        makeMedia(QStringLiteral("$txt"), TimelineEvent::File,
                  QStringLiteral("text/plain"), 5000);
    textFile.mediaFilename = QStringLiteral("notes.txt");
    const TimelineEvent message =
        makeEvent(QStringLiteral("$msg"), QStringLiteral("hello"));
    TimelineEvent sticker =
        makeMedia(QStringLiteral("$sticker"), TimelineEvent::Sticker,
                  QStringLiteral("image/webp"), 0);
    sticker.mediaFilename = QStringLiteral("sticker.webp");
    m_client->mirror = { image, pdf, textFile, message, sticker };
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(m_model->rowCount(), 5);

    const auto check = [this](const QString &id, const QString &reason) {
        const QVariantMap source = resolveSharedSource(m_model, id);
        QVERIFY2(source.contains(QStringLiteral("eligible")),
                 qPrintable(QStringLiteral("no descriptor for ") + id));
        QCOMPARE(source.value(QStringLiteral("eligible")).toBool(), false);
        QCOMPARE(source.value(QStringLiteral("category")).toString(),
                 QStringLiteral("unsupported"));
        QCOMPARE(source.value(QStringLiteral("reason")).toString(), reason);
        QVERIFY(!source.contains(QStringLiteral("mediaKey")));
        QVERIFY(!source.contains(QStringLiteral("revision")));
    };
    check(QStringLiteral("$image"), QStringLiteral("image"));
    check(QStringLiteral("$pdf"), QStringLiteral("unknown_file"));
    check(QStringLiteral("$txt"), QStringLiteral("unknown_file"));
    check(QStringLiteral("$msg"), QStringLiteral("not_media"));
    check(QStringLiteral("$sticker"), QStringLiteral("sticker"));
}

void TimelineModelDiffTest::sharedPlaybackRequiresMatchingAccountRoomAndEvent()
{
    const TimelineEvent audio =
        makeMedia(QStringLiteral("$audio"), TimelineEvent::Audio,
                  QStringLiteral("audio/ogg"), 9000);
    TimelineEvent echo =
        makeMedia(QStringLiteral("$echo"), TimelineEvent::Audio,
                  QStringLiteral("audio/ogg"), 9000);
    echo.isLocalEcho = true;
    m_client->mirror = { audio, echo };
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(m_model->rowCount(), 2);

    const auto checkRefused = [this](const QVariantMap &source,
                                     const QString &reason) {
        QVERIFY2(source.contains(QStringLiteral("eligible")),
                 "no descriptor returned");
        QCOMPARE(source.value(QStringLiteral("eligible")).toBool(), false);
        QCOMPARE(source.value(QStringLiteral("category")).toString(),
                 QStringLiteral("refused"));
        QCOMPARE(source.value(QStringLiteral("reason")).toString(), reason);
    };

    checkRefused(resolveSharedSource(m_model, QStringLiteral("$audio"), false,
                                     QStringLiteral("@other:example.org")),
                 QStringLiteral("identity"));
    checkRefused(resolveSharedSource(m_model, QStringLiteral("$audio"), false,
                                     QStringLiteral("@me:example.org"),
                                     QStringLiteral("!other:example.org")),
                 QStringLiteral("identity"));
    checkRefused(resolveSharedSource(m_model, QStringLiteral("$missing")),
                 QStringLiteral("unknown_event"));

    const QVariantMap local = resolveSharedSource(m_model, QStringLiteral("$echo"));
    QVERIFY(local.contains(QStringLiteral("eligible")));
    QCOMPARE(local.value(QStringLiteral("eligible")).toBool(), false);
    QCOMPARE(local.value(QStringLiteral("category")).toString(),
             QStringLiteral("not_ready"));
    QCOMPARE(local.value(QStringLiteral("reason")).toString(),
             QStringLiteral("local_echo"));
}

void TimelineModelDiffTest::sharedPlaybackRefusesRedactedUndecryptableAndUnresolvedSources()
{
    TimelineEvent redacted =
        makeMedia(QStringLiteral("$redacted"), TimelineEvent::Video,
                  QStringLiteral("video/mp4"), 1000);
    redacted.redacted = true;
    TimelineEvent undecryptable =
        makeMedia(QStringLiteral("$utd"), TimelineEvent::Audio,
                  QStringLiteral("audio/ogg"), 1000);
    undecryptable.undecryptable = true;
    undecryptable.mediaSourceAvailable = false;
    undecryptable.mediaKey.clear();
    TimelineEvent unresolved =
        makeMedia(QStringLiteral("$unresolved"), TimelineEvent::Audio,
                  QStringLiteral("audio/ogg"), 1000);
    unresolved.mediaSourceAvailable = false;
    TimelineEvent emptyKey =
        makeMedia(QStringLiteral("$emptykey"), TimelineEvent::Audio,
                  QStringLiteral("audio/ogg"), 1000);
    emptyKey.mediaKey.clear();
    m_client->mirror = { redacted, undecryptable, unresolved, emptyKey };
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(m_model->rowCount(), 4);

    const auto check = [this](const QString &id, const QString &reason) {
        const QVariantMap source = resolveSharedSource(m_model, id);
        QVERIFY2(source.contains(QStringLiteral("eligible")),
                 qPrintable(QStringLiteral("no descriptor for ") + id));
        QCOMPARE(source.value(QStringLiteral("eligible")).toBool(), false);
        QCOMPARE(source.value(QStringLiteral("category")).toString(),
                 QStringLiteral("not_ready"));
        QCOMPARE(source.value(QStringLiteral("reason")).toString(), reason);
        QVERIFY(!source.contains(QStringLiteral("mediaKey")));
        QVERIFY(!source.contains(QStringLiteral("revision")));
    };
    check(QStringLiteral("$redacted"), QStringLiteral("redacted"));
    check(QStringLiteral("$utd"), QStringLiteral("undecryptable"));
    check(QStringLiteral("$unresolved"), QStringLiteral("source_unavailable"));
    check(QStringLiteral("$emptykey"), QStringLiteral("source_unavailable"));
}

void TimelineModelDiffTest::sharedPlaybackHonoursSpoilerReveal()
{
    TimelineEvent spoiler =
        makeMedia(QStringLiteral("$spoiler"), TimelineEvent::Audio,
                  QStringLiteral("audio/ogg"), 9000);
    spoiler.mediaSpoiler = true;
    spoiler.mediaSpoilerReason = QStringLiteral("ending");
    m_client->mirror = { spoiler };
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(m_model->rowCount(), 1);

    const QVariantMap hidden =
        resolveSharedSource(m_model, QStringLiteral("$spoiler"), false);
    QVERIFY(hidden.contains(QStringLiteral("eligible")));
    QCOMPARE(hidden.value(QStringLiteral("eligible")).toBool(), false);
    QCOMPARE(hidden.value(QStringLiteral("category")).toString(),
             QStringLiteral("not_ready"));
    QCOMPARE(hidden.value(QStringLiteral("reason")).toString(),
             QStringLiteral("spoiler"));
    QVERIFY(!hidden.contains(QStringLiteral("mediaKey")));

    int fetches = 0;
    const auto requestPlayable = [&fetches](const QString &key) {
        if (!key.isEmpty())
            ++fetches;
    };
    requestPlayable(resolvePlayableKey(m_model, QStringLiteral("$spoiler"),
                                       false));
    QCOMPARE(fetches, 0);
    requestPlayable(hidden.value(QStringLiteral("mediaKey")).toString());
    QCOMPARE(fetches, 0);

    const QVariantMap pending =
        resolveSharedSource(m_model, QStringLiteral("$spoiler"), true);
    QVERIFY(pending.contains(QStringLiteral("eligible")));
    QCOMPARE(pending.value(QStringLiteral("eligible")).toBool(), false);
    QCOMPARE(pending.value(QStringLiteral("category")).toString(),
             QStringLiteral("not_ready"));
    QCOMPARE(pending.value(QStringLiteral("reason")).toString(),
             QStringLiteral("seekability_pending"));
    QCOMPARE(pending.value(QStringLiteral("mediaKey")).toString(),
             QStringLiteral("$spoiler"));
    QCOMPARE(pending.value(QStringLiteral("spoiler")).toBool(), true);
    QCOMPARE(resolvePlayableKey(m_model, QStringLiteral("$spoiler"), true),
             QStringLiteral("$spoiler"));
    const QString operation =
        pending.value(QStringLiteral("operationId")).toString();
    QCOMPARE(operation.size(), 64);
    QVERIFY(recordSeekability(m_model, QStringLiteral("$spoiler"), operation,
                              true));
    const QVariantMap revealed =
        resolveSharedSource(m_model, QStringLiteral("$spoiler"), true);
    QCOMPARE(revealed.value(QStringLiteral("eligible")).toBool(), true);
    QCOMPARE(revealed.value(QStringLiteral("category")).toString(),
             QStringLiteral("eligible"));
    QCOMPARE(revealed.value(QStringLiteral("seekability")).toString(),
             QStringLiteral("verified"));
    QCOMPARE(revealed.value(QStringLiteral("mediaKey")).toString(),
             QStringLiteral("$spoiler"));
}

void TimelineModelDiffTest::sharedPlaybackRevisionTracksSourceEditsAndRedaction()
{
    const TimelineEvent audio =
        makeMedia(QStringLiteral("$edit"), TimelineEvent::Audio,
                  QStringLiteral("audio/mpeg"), 9000);
    m_client->mirror = { audio };
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(m_model->rowCount(), 1);

    const QVariantMap firstPending =
        resolveSharedSource(m_model, QStringLiteral("$edit"));
    QCOMPARE(firstPending.value(QStringLiteral("reason")).toString(),
             QStringLiteral("seekability_pending"));
    const QString first =
        firstPending.value(QStringLiteral("revision")).toString();
    QCOMPARE(first.size(), 64);
    const QString firstOperation =
        firstPending.value(QStringLiteral("operationId")).toString();
    QVERIFY(recordSeekability(m_model, QStringLiteral("$edit"),
                              firstOperation, true));
    QCOMPARE(resolveSharedSource(m_model, QStringLiteral("$edit"))
                 .value(QStringLiteral("eligible"))
                 .toBool(),
             true);

    TimelineEvent captionOnly = audio;
    captionOnly.edited = true;
    captionOnly.body = QStringLiteral("a new caption");
    Q_EMIT m_client->eventReplaced(kRoom, QStringLiteral("$edit"), captionOnly);
    const QVariantMap secondPending =
        resolveSharedSource(m_model, QStringLiteral("$edit"));
    QCOMPARE(secondPending.value(QStringLiteral("reason")).toString(),
             QStringLiteral("seekability_pending"));
    QCOMPARE(secondPending.value(QStringLiteral("seekability")).toString(),
             QStringLiteral("pending"));
    const QString second =
        secondPending.value(QStringLiteral("revision")).toString();
    QCOMPARE(second.size(), 64);
    QVERIFY(second != first);
    QVERIFY(secondPending.value(QStringLiteral("operationId")).toString()
            != firstOperation);
    QVERIFY(recordSeekability(
        m_model, QStringLiteral("$edit"),
        secondPending.value(QStringLiteral("operationId")).toString(), true));
    QCOMPARE(resolveSharedSource(m_model, QStringLiteral("$edit"))
                 .value(QStringLiteral("eligible"))
                 .toBool(),
             true);

    TimelineEvent swapped = captionOnly;
    swapped.mediaKey = QStringLiteral("$edit#edit:$replacement");
    swapped.mediaFilename = QStringLiteral("other.mp3");
    Q_EMIT m_client->eventReplaced(kRoom, QStringLiteral("$edit"), swapped);
    const QVariantMap thirdPending =
        resolveSharedSource(m_model, QStringLiteral("$edit"));
    QCOMPARE(thirdPending.value(QStringLiteral("reason")).toString(),
             QStringLiteral("seekability_pending"));
    QCOMPARE(thirdPending.value(QStringLiteral("mediaKey")).toString(),
             QStringLiteral("$edit#edit:$replacement"));
    const QString third =
        thirdPending.value(QStringLiteral("revision")).toString();
    QVERIFY(third != second);
    QVERIFY(recordSeekability(
        m_model, QStringLiteral("$edit"),
        thirdPending.value(QStringLiteral("operationId")).toString(), true));
    const QVariantMap source =
        resolveSharedSource(m_model, QStringLiteral("$edit"));
    QCOMPARE(source.value(QStringLiteral("eligible")).toBool(), true);
    QCOMPARE(source.value(QStringLiteral("mediaKey")).toString(),
             QStringLiteral("$edit#edit:$replacement"));

    Q_EMIT m_client->eventRedacted(kRoom, QStringLiteral("$edit"));
    const QVariantMap redactedMap =
        resolveSharedSource(m_model, QStringLiteral("$edit"));
    QVERIFY(redactedMap.contains(QStringLiteral("eligible")));
    QCOMPARE(redactedMap.value(QStringLiteral("eligible")).toBool(), false);
    QCOMPARE(redactedMap.value(QStringLiteral("category")).toString(),
             QStringLiteral("not_ready"));
    QCOMPARE(redactedMap.value(QStringLiteral("reason")).toString(),
             QStringLiteral("redacted"));
    QVERIFY(!redactedMap.contains(QStringLiteral("revision")));
}

void TimelineModelDiffTest::sharedPlaybackRevisionsFollowEffectiveReplacementId()
{
    QJsonObject row;
    row.insert(QStringLiteral("item_id"), QStringLiteral("uid-$media"));
    row.insert(QStringLiteral("kind"), QStringLiteral("event"));
    row.insert(QStringLiteral("event_id"), QStringLiteral("$media"));
    row.insert(QStringLiteral("sender"), QStringLiteral("@alice:example.org"));
    row.insert(QStringLiteral("msgtype"), QStringLiteral("audio"));
    row.insert(QStringLiteral("body"), QStringLiteral("same caption"));
    row.insert(QStringLiteral("timestamp_ms"), 1700000000000.0);
    row.insert(QStringLiteral("edited"), true);
    row.insert(QStringLiteral("media_filename"), QStringLiteral("track.ogg"));
    row.insert(QStringLiteral("media_mimetype"), QStringLiteral("audio/ogg"));
    row.insert(QStringLiteral("media_key"), QStringLiteral("$media"));
    row.insert(QStringLiteral("media_source_available"), true);
    row.insert(QStringLiteral("media_duration_ms"), 0.0);
    row.insert(QStringLiteral("replacement_event_id"), QStringLiteral("$edit1"));
    const TimelineEvent first =
        matrix::rust_timeline::eventFromItemJson(row, kRoom);
    QCOMPARE(first.replacementEventId, QStringLiteral("$edit1"));
    QCOMPARE(first.mediaKey, QStringLiteral("$media"));

    row.insert(QStringLiteral("replacement_event_id"), QStringLiteral("$edit2"));
    const TimelineEvent second =
        matrix::rust_timeline::eventFromItemJson(row, kRoom);
    QCOMPARE(second.replacementEventId, QStringLiteral("$edit2"));
    QCOMPARE(second.mediaKey, first.mediaKey);
    QCOMPARE(second.mediaFilename, first.mediaFilename);
    QCOMPARE(second.mediaMimetype, first.mediaMimetype);
    QCOMPARE(second.body, first.body);

    m_client->mirror = { first };
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(m_model->rowCount(), 1);
    const QVariantMap firstSource =
        resolveSharedSource(m_model, QStringLiteral("$media"));
    QCOMPARE(firstSource.value(QStringLiteral("reason")).toString(),
             QStringLiteral("seekability_pending"));
    const QString firstRevision =
        firstSource.value(QStringLiteral("revision")).toString();
    const QString firstOperation =
        firstSource.value(QStringLiteral("operationId")).toString();
    QCOMPARE(firstRevision.size(), 64);
    QCOMPARE(firstOperation.size(), 64);

    Q_EMIT m_client->eventReplaced(kRoom, QStringLiteral("$media"), second);
    const QVariantMap secondSource =
        resolveSharedSource(m_model, QStringLiteral("$media"));
    QCOMPARE(secondSource.value(QStringLiteral("reason")).toString(),
             QStringLiteral("seekability_pending"));
    const QString secondRevision =
        secondSource.value(QStringLiteral("revision")).toString();
    const QString secondOperation =
        secondSource.value(QStringLiteral("operationId")).toString();
    QVERIFY(secondRevision != firstRevision);
    QVERIFY(secondOperation != firstOperation);
    QVERIFY(!recordSeekability(m_model, QStringLiteral("$media"),
                              firstOperation, true));
    QCOMPARE(resolveSharedSource(m_model, QStringLiteral("$media"))
                 .value(QStringLiteral("eligible"))
                 .toBool(),
             false);
    QVERIFY(recordSeekability(m_model, QStringLiteral("$media"),
                              secondOperation, true));
    QCOMPARE(resolveSharedSource(m_model, QStringLiteral("$media"))
                 .value(QStringLiteral("eligible"))
                 .toBool(),
             true);
}

void TimelineModelDiffTest::sharedPlaybackRejectsALateProbeAfterReplacement()
{
    const TimelineEvent probe =
        makeMedia(QStringLiteral("$probe"), TimelineEvent::Audio,
                  QStringLiteral("audio/ogg"), 0);
    m_client->mirror = { probe };
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(m_model->rowCount(), 1);

    const QString oldOperation =
        resolveSharedSource(m_model, QStringLiteral("$probe"))
            .value(QStringLiteral("operationId"))
            .toString();
    QCOMPARE(oldOperation.size(), 64);

    auto *sameAccount = new FakeClient(this);
    sameAccount->mirror = { probe };
    m_model->setClient(sameAccount);
    QCOMPARE(m_model->rowCount(), 1);
    const QVariantMap afterBackend =
        resolveSharedSource(m_model, QStringLiteral("$probe"));
    QCOMPARE(afterBackend.value(QStringLiteral("reason")).toString(),
             QStringLiteral("seekability_pending"));
    const QString backendOperation =
        afterBackend.value(QStringLiteral("operationId")).toString();
    QVERIFY(backendOperation != oldOperation);
    QVERIFY(!recordSeekability(m_model, QStringLiteral("$probe"),
                              oldOperation, true));
    QCOMPARE(resolveSharedSource(m_model, QStringLiteral("$probe"))
                 .value(QStringLiteral("eligible"))
                 .toBool(),
             false);
    QVERIFY(recordSeekability(m_model, QStringLiteral("$probe"),
                              backendOperation, true));
    QCOMPARE(resolveSharedSource(m_model, QStringLiteral("$probe"))
                 .value(QStringLiteral("eligible"))
                 .toBool(),
             true);

    auto *otherAccount = new FakeClient(this);
    otherAccount->userId = QStringLiteral("@other:example.org");
    otherAccount->mirror = { probe };
    m_model->setClient(otherAccount);
    QCOMPARE(m_model->rowCount(), 1);
    const QVariantMap afterAccount = resolveSharedSource(
        m_model, QStringLiteral("$probe"), false,
        QStringLiteral("@other:example.org"));
    QCOMPARE(afterAccount.value(QStringLiteral("reason")).toString(),
             QStringLiteral("seekability_pending"));
    const QString accountOperation =
        afterAccount.value(QStringLiteral("operationId")).toString();
    QVERIFY(accountOperation != backendOperation);
    QVERIFY(!recordSeekability(m_model, QStringLiteral("$probe"),
                              backendOperation, true));
    QVERIFY(recordSeekability(m_model, QStringLiteral("$probe"),
                              accountOperation, true));
    QCOMPARE(resolveSharedSource(m_model, QStringLiteral("$probe"), false,
                                 QStringLiteral("@other:example.org"))
                 .value(QStringLiteral("eligible"))
                 .toBool(),
             true);

    m_model->setRoomId(QStringLiteral("!elsewhere:example.org"));
    QCOMPARE(m_model->rowCount(), 0);
    m_model->setRoomId(kRoom);
    QCOMPARE(m_model->rowCount(), 1);
    const QVariantMap afterView = resolveSharedSource(
        m_model, QStringLiteral("$probe"), false,
        QStringLiteral("@other:example.org"));
    QCOMPARE(afterView.value(QStringLiteral("reason")).toString(),
             QStringLiteral("seekability_pending"));
    const QString viewOperation =
        afterView.value(QStringLiteral("operationId")).toString();
    QVERIFY(viewOperation != accountOperation);
    QVERIFY(!recordSeekability(m_model, QStringLiteral("$probe"),
                              accountOperation, true));
    QVERIFY(recordSeekability(m_model, QStringLiteral("$probe"),
                              viewOperation, true));
    QCOMPARE(resolveSharedSource(m_model, QStringLiteral("$probe"), false,
                                 QStringLiteral("@other:example.org"))
                 .value(QStringLiteral("eligible"))
                 .toBool(),
             true);
}

void TimelineModelDiffTest::sharedPlaybackRefusesUntrustedMediaKeys()
{
    TimelineEvent urlKey =
        makeMedia(QStringLiteral("$url"), TimelineEvent::Audio,
                  QStringLiteral("audio/mpeg"), 1000);
    urlKey.mediaKey = QStringLiteral("https://evil.example/track.mp3");
    urlKey.mediaMxcUrl = QStringLiteral("https://evil.example/track.mp3");
    TimelineEvent pathKey =
        makeMedia(QStringLiteral("$path"), TimelineEvent::Video,
                  QStringLiteral("video/mp4"), 1000);
    pathKey.mediaKey = QStringLiteral("/etc/passwd");
    TimelineEvent foreignKey =
        makeMedia(QStringLiteral("$foreign"), TimelineEvent::Audio,
                  QStringLiteral("audio/ogg"), 1000);
    foreignKey.mediaKey = QStringLiteral("$other:example.org");
    m_client->mirror = { urlKey, pathKey, foreignKey };
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(m_model->rowCount(), 3);

    const auto check = [this](const QString &id) {
        const QVariantMap source = resolveSharedSource(m_model, id);
        QVERIFY2(source.contains(QStringLiteral("eligible")),
                 qPrintable(QStringLiteral("no descriptor for ") + id));
        QCOMPARE(source.value(QStringLiteral("eligible")).toBool(), false);
        QCOMPARE(source.value(QStringLiteral("category")).toString(),
                 QStringLiteral("not_ready"));
        QCOMPARE(source.value(QStringLiteral("reason")).toString(),
                 QStringLiteral("untrusted_source"));
        QVERIFY(!source.contains(QStringLiteral("mediaKey")));
    };
    check(QStringLiteral("$url"));
    check(QStringLiteral("$path"));
    check(QStringLiteral("$foreign"));
}

void TimelineModelDiffTest::sharedPlaybackKeepsImageKeyAndVoiceRunBehavior()
{
    const TimelineEvent before =
        makeEvent(QStringLiteral("$before"), QStringLiteral("hi"));
    const TimelineEvent image =
        makeImage(QStringLiteral("$img"), QStringLiteral("@alice:example.org"),
                  1);
    TimelineEvent voice =
        makeMedia(QStringLiteral("$voice"), TimelineEvent::Audio,
                  QStringLiteral("audio/ogg"), 4000);
    voice.mediaIsVoice = true;
    m_client->mirror = { before, voice, image };
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(m_model->rowCount(), 3);

    QCOMPARE(m_model->mediaKeyForEvent(QStringLiteral("$img")),
             QStringLiteral("$img"));
    const QVariantMap next =
        m_model->nextVoiceMessage(kRoom, QStringLiteral("$before"));
    QCOMPARE(next.value(QStringLiteral("eventId")).toString(),
             QStringLiteral("$voice"));
    QCOMPARE(next.value(QStringLiteral("mediaKey")).toString(),
             QStringLiteral("$voice"));
}

void TimelineModelDiffTest::cleanup()
{
    delete m_model;
    delete m_client;
    m_model = nullptr;
    m_client = nullptr;
}

void TimelineModelDiffTest::consecutiveDeletionsCollapseIntoOneRow()
{
    auto redacted = [](const QString &id) {
        auto e = makeEvent(id, QString());
        e.redacted = true;
        return e;
    };
    m_client->mirror = {
        makeEvent(QStringLiteral("$a"), QStringLiteral("m0")),
        redacted(QStringLiteral("$r1")),
        redacted(QStringLiteral("$r2")),
        redacted(QStringLiteral("$r3")),
        makeEvent(QStringLiteral("$b"), QStringLiteral("m1")),
        redacted(QStringLiteral("$r4")),
        makeEvent(QStringLiteral("$c"), QStringLiteral("m2")),
    };
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(m_model->rowCount(), 7);

    const auto leader = [this](int row) {
        return m_model->data(m_model->index(row),
                             TimelineModel::DeletedGroupLeaderRole).toBool();
    };
    const auto count = [this](int row) {
        return m_model->data(m_model->index(row),
                             TimelineModel::DeletedGroupCountRole).toInt();
    };

    QVERIFY(leader(1));
    QCOMPARE(count(1), 3);
    QVERIFY(!leader(2));
    QVERIFY(!leader(3));
    QCOMPARE(count(2), 0);
    QCOMPARE(count(3), 0);

    QVERIFY(leader(5));
    QCOMPARE(count(5), 1);

    QVERIFY(leader(0));
    QVERIFY(leader(4));
    QVERIFY(leader(6));
    QCOMPARE(count(0), 0);
}

void TimelineModelDiffTest::removedMessagesLeaveNoRowWithThePlaceholderOff()
{
    const QDateTime t0 = QDateTime::fromMSecsSinceEpoch(1700000000000);
    auto at = [&](TimelineEvent e, int secs) {
        e.timestamp = t0.addSecs(secs);
        return e;
    };
    auto removed = [&](const QString &id, int secs) {
        auto e = at(makeEvent(id, QString()), secs);
        e.sender = QStringLiteral("@bob:example.org");
        e.redacted = true;
        return e;
    };
    TimelineEvent divider;
    divider.type = TimelineEvent::DateDivider;
    divider.roomId = kRoom;
    auto firstDay = at(divider, -86400);
    firstDay.itemId = QStringLiteral("uid-day1");
    auto secondDay = at(divider, -1);
    secondDay.itemId = QStringLiteral("uid-day2");
    auto root = removed(QStringLiteral("$root"), 40);
    root.isThreadRoot = true;
    root.threadReplyCount = 3;
    auto read = removed(QStringLiteral("$r2"), 50);
    read.readBy = { ReadReceipt{ QStringLiteral("@carol:example.org"), 1 } };
    m_client->mirror = {
        firstDay,
        removed(QStringLiteral("$r0"), -86399),
        secondDay,
        at(makeEvent(QStringLiteral("$a"), QStringLiteral("m0")), 0),
        removed(QStringLiteral("$r1"), 10),
        at(makeEvent(QStringLiteral("$b"), QStringLiteral("m1")), 20),
        root,
        read,
        at(makeEvent(QStringLiteral("$c"), QStringLiteral("m2")), 60),
    };
    m_model->setShowRedactions(false);
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(m_model->rowCount(), 9);

    const auto role = [this](int row, int r) { return m_model->data(m_model->index(row), r); };
    const auto leader = [&](int row) {
        return role(row, TimelineModel::DeletedGroupLeaderRole).toBool();
    };
    QCOMPARE(QList<bool>({ leader(1), leader(4), leader(6), leader(7) }),
             QList<bool>({ false, false, true, false }));
    QCOMPARE(role(6, TimelineModel::DeletedGroupCountRole).toInt(), 1);
    QVERIFY2(role(5, TimelineModel::ContinuesSenderGroupRole).toBool(),
             "a removed message between two of Alice's still splits her group");
    QVERIFY2(!role(0, TimelineModel::DividerIntroducesVisibleContentRole).toBool(),
             "a day holding only removed messages keeps its divider");
    QVERIFY(role(2, TimelineModel::DividerIntroducesVisibleContentRole).toBool());
    QCOMPARE(role(7, TimelineModel::ReadReceiptsRole).toList().size(), 0);
    const QVariantList onRoot = role(6, TimelineModel::ReadReceiptsRole).toList();
    QCOMPARE(onRoot.size(), 1);
    QCOMPARE(onRoot.first().toMap().value(QStringLiteral("userId")).toString(),
             QStringLiteral("@carol:example.org"));

    m_model->setShowRedactions(true);
    QCOMPARE(QList<bool>({ leader(1), leader(4), leader(6), leader(7) }),
             QList<bool>({ true, true, true, false }));
    QCOMPARE(role(6, TimelineModel::DeletedGroupCountRole).toInt(), 2);
}

void TimelineModelDiffTest::isThreadRootEventAnswersForARootAndNotForAPlainEventOrAnUnknownOne()
{
    auto root = makeEvent(QStringLiteral("$root"), QStringLiteral("root"));
    root.isThreadRoot = true;
    root.threadReplyCount = 2;
    m_client->mirror = { root, makeEvent(QStringLiteral("$plain"), QStringLiteral("plain")) };
    Q_EMIT m_client->timelineReset(kRoom);
    QVERIFY(m_model->isThreadRootEvent(QStringLiteral("$root")));
    QVERIFY(!m_model->isThreadRootEvent(QStringLiteral("$plain")));
    QVERIFY(!m_model->isThreadRootEvent(QStringLiteral("$nowhere")));
    QVERIFY(!m_model->isThreadRootEvent(QString()));
}

void TimelineModelDiffTest::aRootRedactedInPlaceStaysAThreadEntry()
{
    auto root = makeEvent(QStringLiteral("$root"), QStringLiteral("root"));
    root.isThreadRoot = true;
    root.threadReplyCount = 4;
    root.threadLatestPreview = QStringLiteral("latest reply");
    m_client->mirror = { root, makeEvent(QStringLiteral("$after"), QStringLiteral("after")) };
    m_model->setShowRedactions(false);
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(m_model->rowCount(), 2);

    auto gone = makeEvent(QStringLiteral("$root"), QString());
    gone.redacted = true;
    Q_EMIT m_client->eventChangedAt(kRoom, 0, gone);
    const auto role = [this](int r) { return m_model->data(m_model->index(0), r); };
    QVERIFY(role(TimelineModel::RedactedRole).toBool());
    QVERIFY2(role(TimelineModel::IsThreadRootRole).toBool(),
             "the redaction took the thread's entry point with it");
    QCOMPARE(role(TimelineModel::ThreadReplyCountRole).toInt(), 4);
    QVERIFY(role(TimelineModel::DeletedGroupLeaderRole).toBool());
}

void TimelineModelDiffTest::realCountExcludesVirtualRows()
{
    TimelineEvent divider;
    divider.type = TimelineEvent::DateDivider;
    divider.itemId = QStringLiteral("uid-divider");
    divider.roomId = kRoom;
    divider.timestamp = QDateTime::fromMSecsSinceEpoch(1700000000000);
    QVERIFY2(divider.isVirtual(), "fixture assumption: a date divider is virtual");

    m_client->mirror = { makeEvent(QStringLiteral("$root"), QStringLiteral("root")),
                         divider,
                         makeEvent(QStringLiteral("$r1"), QStringLiteral("reply 1")),
                         makeEvent(QStringLiteral("$r2"), QStringLiteral("reply 2")) };
    m_model->setRoomId(QStringLiteral("!other:example.org"));
    m_model->setRoomId(kRoom);

    QCOMPARE(m_model->rowCount(), 4);
    QCOMPARE(m_model->property("count").toInt(), 4);
    QCOMPARE(m_model->property("realCount").toInt(), 3);
    QCOMPARE(m_model->property("realCount").toInt() - 1, 2);
}

void TimelineModelDiffTest::appendAddsRow()
{
    const auto e = makeEvent(QStringLiteral("$e2"), QStringLiteral("m2"));
    m_client->mirror.append(e);
    Q_EMIT m_client->eventAppended(kRoom, e);
    QCOMPARE(m_model->rowCount(), 3);
    QCOMPARE(m_model->data(m_model->index(2), TimelineModel::EventIdRole)
                 .toString(),
             QStringLiteral("$e2"));
}

void TimelineModelDiffTest::prependAddsRowsAtTop()
{
    const QList<TimelineEvent> older = {
        makeEvent(QStringLiteral("$old0"), QStringLiteral("o0")),
        makeEvent(QStringLiteral("$old1"), QStringLiteral("o1")),
    };
    for (int i = older.size() - 1; i >= 0; --i)
        m_client->mirror.prepend(older.at(i));
    Q_EMIT m_client->eventsPrepended(kRoom, older);
    QCOMPARE(m_model->rowCount(), 4);
    QCOMPARE(m_model->data(m_model->index(0), TimelineModel::EventIdRole)
                 .toString(),
             QStringLiteral("$old0"));
    QCOMPARE(m_model->data(m_model->index(2), TimelineModel::EventIdRole)
                 .toString(),
             QStringLiteral("$e0"));
}

void TimelineModelDiffTest::insertAtAddsRowInPlace()
{
    const auto e = makeEvent(QStringLiteral("$mid"), QStringLiteral("mid"));
    m_client->mirror.insert(1, e);
    Q_EMIT m_client->eventInsertedAt(kRoom, 1, e);
    QCOMPARE(m_model->rowCount(), 3);
    QCOMPARE(m_model->data(m_model->index(1), TimelineModel::EventIdRole)
                 .toString(),
             QStringLiteral("$mid"));
}

void TimelineModelDiffTest::changedAtUpdatesRowInPlace()
{
    auto e = makeEvent(QStringLiteral("$e1"), QStringLiteral("edited"));
    e.edited = true;
    m_client->mirror[1] = e;
    QSignalSpy spy(m_model, &QAbstractItemModel::dataChanged);
    Q_EMIT m_client->eventChangedAt(kRoom, 1, e);
    QCOMPARE(m_model->rowCount(), 2);
    QCOMPARE(spy.count(), 1);
    QCOMPARE(m_model->data(m_model->index(1), TimelineModel::BodyRole)
                 .toString(),
             QStringLiteral("edited"));
    QVERIFY(m_model->data(m_model->index(1), TimelineModel::EditedRole)
                .toBool());
}

void TimelineModelDiffTest::removedAtRemovesRow()
{
    m_client->mirror.removeAt(0);
    Q_EMIT m_client->eventRemovedAt(kRoom, 0);
    QCOMPARE(m_model->rowCount(), 1);
    QCOMPARE(m_model->data(m_model->index(0), TimelineModel::EventIdRole)
                 .toString(),
             QStringLiteral("$e1"));
}

void TimelineModelDiffTest::truncatedToShortens()
{
    m_client->mirror.append(makeEvent(QStringLiteral("$e2"), QStringLiteral("m2")));
    Q_EMIT m_client->eventAppended(kRoom, m_client->mirror.last());
    QCOMPARE(m_model->rowCount(), 3);
    while (m_client->mirror.size() > 1)
        m_client->mirror.removeLast();
    Q_EMIT m_client->eventsTruncatedTo(kRoom, 1);
    QCOMPARE(m_model->rowCount(), 1);
    QCOMPARE(m_model->data(m_model->index(0), TimelineModel::EventIdRole)
                 .toString(),
             QStringLiteral("$e0"));
}

void TimelineModelDiffTest::resetReloadsFromClient()
{
    m_client->mirror = { makeEvent(QStringLiteral("$fresh"),
                                   QStringLiteral("fresh")) };
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(m_model->rowCount(), 1);
    QCOMPARE(m_model->data(m_model->index(0), TimelineModel::EventIdRole)
                 .toString(),
             QStringLiteral("$fresh"));
}

void TimelineModelDiffTest::staleRoomSignalsIgnored()
{
    const QString other = QStringLiteral("!other:example.org");
    Q_EMIT m_client->eventAppended(other, makeEvent(QStringLiteral("$x"),
                                                    QStringLiteral("x")));
    Q_EMIT m_client->eventInsertedAt(other, 0,
                                     makeEvent(QStringLiteral("$y"),
                                               QStringLiteral("y")));
    Q_EMIT m_client->eventRemovedAt(other, 0);
    Q_EMIT m_client->eventsTruncatedTo(other, 0);
    QCOMPARE(m_model->rowCount(), 2);
}

void TimelineModelDiffTest::invalidIndexSelfHeals()
{
    m_client->mirror = { makeEvent(QStringLiteral("$only"),
                                   QStringLiteral("only")) };
    Q_EMIT m_client->eventChangedAt(kRoom, 99,
                                    makeEvent(QStringLiteral("$z"),
                                              QStringLiteral("z")));
    QCOMPARE(m_model->rowCount(), 1);
    QCOMPARE(m_model->data(m_model->index(0), TimelineModel::EventIdRole)
                 .toString(),
             QStringLiteral("$only"));

    Q_EMIT m_client->eventRemovedAt(kRoom, -2);
    QCOMPARE(m_model->rowCount(), 1);
    Q_EMIT m_client->eventsTruncatedTo(kRoom, 12);
    QCOMPARE(m_model->rowCount(), 1);
}

void TimelineModelDiffTest::undecryptableToDecryptedInPlace()
{
    TimelineEvent utd = makeEvent(QStringLiteral("$enc"), QStringLiteral(""));
    utd.isEncrypted = true;
    utd.undecryptable = true;
    utd.body = QStringLiteral("[unable to decrypt yet]");
    m_client->mirror.append(utd);
    Q_EMIT m_client->eventAppended(kRoom, utd);
    QCOMPARE(m_model->rowCount(), 3);
    QVERIFY(m_model->data(m_model->index(2), TimelineModel::UndecryptableRole)
                .toBool());

    TimelineEvent decrypted = makeEvent(QStringLiteral("$enc"),
                                        QStringLiteral("secret hello"));
    decrypted.itemId = utd.itemId;
    decrypted.isEncrypted = true;
    decrypted.isDecrypted = true;
    m_client->mirror[2] = decrypted;
    Q_EMIT m_client->eventChangedAt(kRoom, 2, decrypted);

    QCOMPARE(m_model->rowCount(), 3);
    QVERIFY(!m_model->data(m_model->index(2), TimelineModel::UndecryptableRole)
                 .toBool());
    QVERIFY(m_model->data(m_model->index(2), TimelineModel::IsDecryptedRole)
                .toBool());
    QCOMPARE(m_model->data(m_model->index(2), TimelineModel::BodyRole)
                 .toString(),
             QStringLiteral("secret hello"));
    QCOMPARE(m_model->data(m_model->index(2), TimelineModel::ItemIdRole)
                 .toString(),
             utd.itemId);
}

void TimelineModelDiffTest::localEchoReconciliation()
{
    TimelineEvent echo = makeEvent(QString(), QStringLiteral("outgoing"),
                                   TimelineEvent::Sending);
    echo.itemId = QStringLiteral("uid-echo");
    echo.transactionId = QStringLiteral("txn1");
    echo.isLocalEcho = true;
    m_client->mirror.append(echo);
    Q_EMIT m_client->eventAppended(kRoom, echo);
    QCOMPARE(m_model->rowCount(), 3);
    QCOMPARE(m_model->data(m_model->index(2), TimelineModel::StatusRole)
                 .toInt(),
             int(TimelineEvent::Sending));
    QVERIFY(m_model->data(m_model->index(2), TimelineModel::IsLocalEchoRole)
                .toBool());

    TimelineEvent sent = echo;
    sent.eventId = QStringLiteral("$server");
    sent.status = TimelineEvent::Sent;
    sent.isLocalEcho = false;
    m_client->mirror[2] = sent;
    Q_EMIT m_client->eventChangedAt(kRoom, 2, sent);
    QCOMPARE(m_model->rowCount(), 3);
    QCOMPARE(m_model->data(m_model->index(2), TimelineModel::EventIdRole)
                 .toString(),
             QStringLiteral("$server"));
    QCOMPARE(m_model->data(m_model->index(2), TimelineModel::StatusRole)
                 .toInt(),
             int(TimelineEvent::Sent));

    int occurrences = 0;
    for (int row = 0; row < m_model->rowCount(); ++row) {
        if (m_model->data(m_model->index(row), TimelineModel::EventIdRole)
                .toString()
            == QStringLiteral("$server"))
            ++occurrences;
    }
    QCOMPARE(occurrences, 1);
}

void TimelineModelDiffTest::retrySendRoutesTransaction()
{
    TimelineEvent failed = makeEvent(QString(), QStringLiteral("nope"),
                                     TimelineEvent::Failed);
    failed.transactionId = QStringLiteral("txn-failed");
    failed.sendErrorCategory = QStringLiteral("network");
    m_client->mirror.append(failed);
    Q_EMIT m_client->eventAppended(kRoom, failed);

    m_model->retrySend(2);
    QCOMPARE(m_client->retriedTransactions.size(), 1);
    QCOMPARE(m_client->retriedTransactions.first(),
             QStringLiteral("txn-failed"));
}

void TimelineModelDiffTest::retrySendIgnoresNonFailedRows()
{
    m_model->retrySend(0);
    m_model->retrySend(99);
    m_model->retrySend(-1);
    QVERIFY(m_client->retriedTransactions.isEmpty());
}

void TimelineModelDiffTest::sendRefusalCategoriesAreAllowListedWithoutResending()
{
    const QStringList fixed = {
        QStringLiteral("network"),
        QStringLiteral("rejected"),
        QStringLiteral("room_gone"),
        QStringLiteral("cross_signing_missing"),
        QStringLiteral("own_session_unverified"),
        QStringLiteral("verified_identity_changed"),
        QStringLiteral("verified_user_unsigned_device"),
        QStringLiteral("unsupported_encryption"),
    };
    for (const QString &category : fixed) {
        TimelineEvent failed = makeEvent(QString(), QStringLiteral("nope"),
                                         TimelineEvent::Failed);
        failed.sendErrorCategory = category;
        m_client->mirror = { failed };
        Q_EMIT m_client->timelineReset(kRoom);
        QCOMPARE(m_model->data(m_model->index(0),
                               TimelineModel::SendErrorRole).toString(),
                 category);
    }

    const QString sentinel =
        QStringLiteral("token=SECRET_SENTINEL https://matrix.example/rooms");
    TimelineEvent leaked = makeEvent(QString(), QStringLiteral("nope"),
                                     TimelineEvent::Failed);
    leaked.sendErrorCategory = sentinel;
    m_client->mirror = { leaked };
    Q_EMIT m_client->timelineReset(kRoom);
    const QString shown = m_model->data(m_model->index(0),
                                        TimelineModel::SendErrorRole).toString();
    QCOMPARE(shown, QStringLiteral("unknown"));
    QVERIFY(!shown.contains(QStringLiteral("SECRET_SENTINEL")));
    QVERIFY(!shown.contains(QStringLiteral("matrix.example")));
    QVERIFY(m_client->retriedTransactions.isEmpty());

    TimelineEvent changed = makeEvent(QString(), QStringLiteral("nope"),
                                      TimelineEvent::Failed);
    changed.sendErrorCategory = QStringLiteral("verified_identity_changed");
    changed.sendErrorUsers = { QStringLiteral("@alice:example.org"),
                               QStringLiteral("@bob:example.org") };
    m_client->mirror = { changed };
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(m_model->data(m_model->index(0), TimelineModel::SendErrorRole)
                 .toString(),
             QStringLiteral("verified_identity_changed"));
    QCOMPARE(m_model->data(m_model->index(0), TimelineModel::SendErrorUsersRole)
                 .toStringList(),
             (QStringList{ QStringLiteral("@alice:example.org"),
                           QStringLiteral("@bob:example.org") }));

    TimelineEvent ambiguous = makeEvent(QString(), QStringLiteral("nope"),
                                        TimelineEvent::Failed);
    ambiguous.sendErrorCategory = QStringLiteral("cross_verification_required");
    m_client->mirror = { ambiguous };
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(m_model->data(m_model->index(0), TimelineModel::SendErrorRole)
                 .toString(),
             QStringLiteral("cross_verification_required"));
    QVERIFY(m_model->data(m_model->index(0), TimelineModel::SendErrorUsersRole)
                .toStringList().isEmpty());
    QVERIFY(m_client->retriedTransactions.isEmpty());
}

void TimelineModelDiffTest::cancelSendRoutesSendingAndFailedRowsOnly()
{
    TimelineEvent sending = makeEvent(QString(), QStringLiteral("uploading"),
                                      TimelineEvent::Sending);
    sending.transactionId = QStringLiteral("txn-sending");
    m_client->mirror.append(sending);
    Q_EMIT m_client->eventAppended(kRoom, sending);
    TimelineEvent failed = makeEvent(QString(), QStringLiteral("nope"),
                                     TimelineEvent::Failed);
    failed.transactionId = QStringLiteral("txn-failed");
    m_client->mirror.append(failed);
    Q_EMIT m_client->eventAppended(kRoom, failed);

    QVERIFY(m_model->canCancelSend(2));
    QVERIFY(m_model->canCancelSend(3));
    QVERIFY(!m_model->canCancelSend(0));
    QVERIFY(!m_model->canCancelSend(99));
    QVERIFY(!m_model->canCancelSend(-1));

    m_model->cancelSend(2);
    m_model->cancelSend(3);
    m_model->cancelSend(0);
    m_model->cancelSend(99);
    m_model->cancelSend(-1);
    QCOMPARE(m_client->cancelledTransactions,
             (QStringList{ QStringLiteral("txn-sending"),
                           QStringLiteral("txn-failed") }));

    m_client->cancelSupported = false;
    QVERIFY(!m_model->canCancelSend(2));
    m_client->cancelledTransactions.clear();
    m_model->cancelSend(2);
    QVERIFY(m_client->cancelledTransactions.isEmpty());
}

void TimelineModelDiffTest::cancelSendNeverRemovesTheRowItself()
{
    TimelineEvent sending = makeEvent(QString(), QStringLiteral("uploading"),
                                      TimelineEvent::Sending);
    sending.transactionId = QStringLiteral("txn-sending");
    m_client->mirror.append(sending);
    Q_EMIT m_client->eventAppended(kRoom, sending);
    const int before = m_model->rowCount();

    m_model->cancelSend(before - 1);
    QCOMPARE(m_model->rowCount(), before);
    QCOMPARE(m_model->data(m_model->index(before - 1),
                           TimelineModel::StatusRole).toInt(),
             static_cast<int>(TimelineEvent::Sending));
}

void TimelineModelDiffTest::aCancelTooLateOffersDeleteForEveryoneAndRedactsNothing()
{
    TimelineEvent sending = makeEvent(QString(), QStringLiteral("oops"),
                                      TimelineEvent::Sending);
    sending.transactionId = QStringLiteral("txn-late");
    m_client->mirror.append(sending);
    Q_EMIT m_client->eventAppended(kRoom, sending);
    const int row = m_model->rowCount() - 1;
    m_model->cancelSend(row);

    Q_EMIT m_client->sendCancelTooLate(kRoom, QStringLiteral("txn-other"),
                                       QStringLiteral("$e1"));
    QVERIFY2(!m_model->data(m_model->index(1),
                            TimelineModel::TooLateToCancelRole).toBool(),
             "a too-late answer to a cancel this model never asked for marked a row");

    QSignalSpy changed(m_model, &QAbstractItemModel::dataChanged);
    TimelineEvent sent = makeEvent(QStringLiteral("$late"), QStringLiteral("oops"));
    m_client->mirror[row] = sent;
    Q_EMIT m_client->eventChangedAt(kRoom, row, sent);
    Q_EMIT m_client->sendCancelTooLate(kRoom, QStringLiteral("txn-late"),
                                       QStringLiteral("$late"));
    QVERIFY(m_model->data(m_model->index(row),
                          TimelineModel::TooLateToCancelRole).toBool());
    bool announced = false;
    for (const QList<QVariant> &args : changed) {
        const auto roles = args.at(2).value<QList<int>>();
        announced = announced
            || (args.at(0).toModelIndex().row() == row
                && roles.contains(TimelineModel::TooLateToCancelRole));
    }
    QVERIFY2(announced, "the row was marked without telling the view");
    QVERIFY2(m_client->redacted.isEmpty(),
             "a cancel that came too late deleted the message by itself");
    QVERIFY(m_model->roleNames().value(TimelineModel::TooLateToCancelRole)
            == QByteArrayLiteral("tooLateToCancel"));

    m_model->setRoomId(QStringLiteral("!elsewhere:example.org"));
    m_model->setRoomId(kRoom);
    QVERIFY2(!m_model->data(m_model->index(row),
                            TimelineModel::TooLateToCancelRole).toBool(),
             "the offer outlived leaving the room");
}

void TimelineModelDiffTest::uploadProgressIsMinusOneUntilTheSdkReportsATotal()
{
    TimelineEvent sending = makeEvent(QString(), QStringLiteral("uploading"),
                                      TimelineEvent::Sending);
    sending.transactionId = QStringLiteral("txn-sending");
    m_client->mirror.append(sending);
    Q_EMIT m_client->eventAppended(kRoom, sending);
    const int row = m_model->rowCount() - 1;
    const auto progress = [this, row] {
        return m_model->data(m_model->index(row),
                             TimelineModel::UploadProgressRole).toDouble();
    };
    QCOMPARE(progress(), -1.0);

    sending.uploadedBytes = 0;
    sending.uploadTotalBytes = 400;
    m_client->mirror[row] = sending;
    Q_EMIT m_client->eventChangedAt(kRoom, row, sending);
    QCOMPARE(progress(), 0.0);

    sending.uploadedBytes = 100;
    m_client->mirror[row] = sending;
    Q_EMIT m_client->eventChangedAt(kRoom, row, sending);
    QCOMPARE(progress(), 0.25);

    sending.uploadedBytes = 900;
    m_client->mirror[row] = sending;
    Q_EMIT m_client->eventChangedAt(kRoom, row, sending);
    QCOMPARE(progress(), 1.0);
}

void TimelineModelDiffTest::loggedOutClearsModel()
{
    m_client->logout();
    QCOMPARE(m_model->rowCount(), 0);
    QCOMPARE(m_model->roomId(), QString());
}

void TimelineModelDiffTest::stableRoleData()
{
    const auto names = m_model->roleNames();
    QVERIFY(names.contains(TimelineModel::ItemIdRole));
    QCOMPARE(names.value(TimelineModel::ItemIdRole),
             QByteArrayLiteral("itemId"));
    QCOMPARE(names.value(TimelineModel::IsLocalEchoRole),
             QByteArrayLiteral("isLocalEcho"));
    QCOMPARE(names.value(TimelineModel::SendErrorRole),
             QByteArrayLiteral("sendErrorCategory"));
    QCOMPARE(names.value(TimelineModel::SendErrorUsersRole),
             QByteArrayLiteral("sendErrorUsers"));
    QCOMPARE(names.value(TimelineModel::IsVirtualRole),
             QByteArrayLiteral("isVirtual"));
    QCOMPARE(names.value(TimelineModel::SenderAvatarMxcRole),
             QByteArrayLiteral("senderAvatarMxc"));
    QCOMPARE(names.value(TimelineModel::ShowSenderIdentityRole),
             QByteArrayLiteral("showSenderIdentity"));
    QCOMPARE(names.value(TimelineModel::StableEventIdRole),
             QByteArrayLiteral("stableEventId"));
    QCOMPARE(names.value(TimelineModel::EventIdRole),
             QByteArrayLiteral("eventId"));
    QCOMPARE(names.value(TimelineModel::UndecryptableRole),
             QByteArrayLiteral("undecryptable"));
}

void TimelineModelDiffTest::pollRolesExposeOutcomeAndEndPermission()
{
    TimelineEvent poll = makeEvent(QStringLiteral("$poll"),
                                   QStringLiteral("Favourite colour?"));
    poll.type = TimelineEvent::Poll;
    poll.pollQuestion = QStringLiteral("Favourite colour?");
    poll.pollKind = QStringLiteral("disclosed");
    poll.pollMaxSelections = 2;
    poll.pollTotalVoters = 3;
    PollAnswer blue;
    blue.id = QStringLiteral("a1");
    blue.text = QStringLiteral("Blue");
    blue.count = 2;
    blue.byMe = true;
    PollAnswer green;
    green.id = QStringLiteral("a2");
    green.text = QStringLiteral("Green");
    green.count = 1;
    poll.pollAnswers = { blue, green };
    m_client->mirror.append(poll);
    Q_EMIT m_client->eventAppended(kRoom, poll);

    const auto idx = m_model->index(2);
    QVERIFY(m_model->data(idx, TimelineModel::IsPollRole).toBool());
    QCOMPARE(m_model->data(idx, TimelineModel::PollQuestionRole).toString(),
             QStringLiteral("Favourite colour?"));
    QCOMPARE(m_model->data(idx, TimelineModel::PollKindRole).toString(),
             QStringLiteral("disclosed"));
    QCOMPARE(m_model->data(idx, TimelineModel::PollMaxSelectionsRole).toInt(),
             2);
    QCOMPARE(m_model->data(idx, TimelineModel::PollTotalVotersRole).toInt(),
             3);
    QVERIFY(!m_model->data(idx, TimelineModel::PollEndedRole).toBool());
    const QVariantList answers =
        m_model->data(idx, TimelineModel::PollAnswersRole).toList();
    QCOMPARE(answers.size(), 2);
    const QVariantMap first = answers.first().toMap();
    QCOMPARE(first.value(QStringLiteral("id")).toString(),
             QStringLiteral("a1"));
    QCOMPARE(first.value(QStringLiteral("count")).toInt(), 2);
    QVERIFY(first.value(QStringLiteral("byMe")).toBool());

    QVERIFY(!m_model->data(idx, TimelineModel::CanEndPollRole).toBool());

    TimelineEvent own = poll;
    own.eventId = QStringLiteral("$own-poll");
    own.itemId = QStringLiteral("uid-own-poll");
    own.sender = QStringLiteral("@me:example.org");
    m_client->mirror.append(own);
    Q_EMIT m_client->eventAppended(kRoom, own);
    const auto ownIdx = m_model->index(3);
    QVERIFY(m_model->data(ownIdx, TimelineModel::CanEndPollRole).toBool());

    TimelineEvent ended = own;
    ended.pollEnded = true;
    m_client->mirror[3] = ended;
    Q_EMIT m_client->eventChangedAt(kRoom, 3, ended);
    QVERIFY(m_model->data(ownIdx, TimelineModel::PollEndedRole).toBool());
    QVERIFY(!m_model->data(ownIdx, TimelineModel::CanEndPollRole).toBool());
    const auto names = m_model->roleNames();
    QCOMPARE(names.value(TimelineModel::IsPollRole),
             QByteArrayLiteral("isPoll"));
    QCOMPARE(names.value(TimelineModel::PollAnswersRole),
             QByteArrayLiteral("pollAnswers"));
    QCOMPARE(names.value(TimelineModel::CanEndPollRole),
             QByteArrayLiteral("canEndPoll"));
}

void TimelineModelDiffTest::aPollCanBeRepliedToAndQuotedByItsQuestion()
{
    TimelineEvent poll = makeEvent(QStringLiteral("$poll"),
                                   QStringLiteral("Favourite colour?\n0. Blue\n1. Green"));
    poll.type = TimelineEvent::Poll;
    poll.pollQuestion = QStringLiteral("Favourite colour?");
    auto quote = makeEvent(QStringLiteral("$quote"), QStringLiteral("I pick blue"));
    quote.replyToEventId = poll.eventId;
    m_client->mirror = { poll, quote };
    Q_EMIT m_client->timelineReset(kRoom);

    const QVariantMap details = m_model->messageDetails(poll.eventId);
    QCOMPARE(details.value(QStringLiteral("eventId")).toString(), poll.eventId);
    QCOMPARE(details.value(QStringLiteral("eventType")).toString(),
             QStringLiteral("m.poll.start"));
    QCOMPARE(m_model->replyPreviewForEvent(poll.eventId),
             QStringLiteral("Poll: Favourite colour?"));
    int row = -1;
    for (int i = 0; i < m_model->rowCount(); ++i) {
        if (m_model->eventIdAt(i) == quote.eventId)
            row = i;
    }
    QVERIFY(row >= 0);
    QCOMPARE(m_model->data(m_model->index(row),
                           TimelineModel::ReplyToPreviewRole).toString(),
             QStringLiteral("Poll: Favourite colour?"));

    poll.pollQuestion.clear();
    m_client->mirror = { poll, quote };
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(m_model->replyPreviewForEvent(poll.eventId),
             QStringLiteral("Poll: Favourite colour?"));
    row = -1;
    for (int i = 0; i < m_model->rowCount(); ++i) {
        if (m_model->eventIdAt(i) == quote.eventId)
            row = i;
    }
    QVERIFY(row >= 0);
    QCOMPARE(m_model->data(m_model->index(row),
                           TimelineModel::ReplyToPreviewRole).toString(),
             QStringLiteral("Poll: Favourite colour?"));
}

void TimelineModelDiffTest::readReceiptsRoleResolvesExcludesSelfAndSortsNewestFirst()
{
    m_client->displayNames.insert(QStringLiteral("@carol:example.org"),
                                  QStringLiteral("Carol"));
    m_client->avatarMxc.insert(QStringLiteral("@carol:example.org"),
                               QStringLiteral("mxc://example.org/carol"));

    TimelineEvent read = makeEvent(QStringLiteral("$read"),
                                   QStringLiteral("seen by others"));
    read.readBy = {
        { QStringLiteral("@me:example.org"),      Q_INT64_C(1700000005000) },
        { QStringLiteral("@alice:example.org"),   Q_INT64_C(1700000004000) },
        { QStringLiteral("@carol:example.org"),   Q_INT64_C(1700000001000) },
        { QStringLiteral("@unknown:example.org"), Q_INT64_C(1700000003000) },
    };
    m_client->mirror.append(read);
    Q_EMIT m_client->eventAppended(kRoom, read);

    const auto idx = m_model->index(2);
    const QVariantList receipts =
        m_model->data(idx, TimelineModel::ReadReceiptsRole).toList();
    QCOMPARE(receipts.size(), 3);
    QCOMPARE(receipts.at(0).toMap().value(QStringLiteral("userId")).toString(),
             QStringLiteral("@alice:example.org"));
    const QVariantMap unknown = receipts.at(1).toMap();
    QCOMPARE(unknown.value(QStringLiteral("userId")).toString(),
             QStringLiteral("@unknown:example.org"));
    QCOMPARE(unknown.value(QStringLiteral("tsMs")).toLongLong(),
             Q_INT64_C(1700000003000));
    QCOMPARE(unknown.value(QStringLiteral("displayName")).toString(),
             QStringLiteral("unknown"));
    QVERIFY(unknown.value(QStringLiteral("avatarMxc")).toString().isEmpty());
    const QVariantMap carol = receipts.at(2).toMap();
    QCOMPARE(carol.value(QStringLiteral("displayName")).toString(),
             QStringLiteral("Carol"));
    QCOMPARE(carol.value(QStringLiteral("avatarMxc")).toString(),
             QStringLiteral("mxc://example.org/carol"));

    QCOMPARE(m_model->data(idx, TimelineModel::ReadReceiptsTotalRole).toInt(),
             3);

    TimelineEvent bySender = makeEvent(QStringLiteral("$by-sender"),
                                       QStringLiteral("alice's message"));
    bySender.readBy = {
        { QStringLiteral("@carol:example.org"), Q_INT64_C(1700000006000) },
    };
    bySender.readByTotal = 30;
    m_client->mirror.append(bySender);
    Q_EMIT m_client->eventAppended(kRoom, bySender);
    const auto senderIdx = m_model->index(3);
    const QVariantList onOwn =
        m_model->data(senderIdx, TimelineModel::ReadReceiptsRole).toList();
    QCOMPARE(onOwn.size(), 1);
    QCOMPARE(onOwn.first().toMap().value(QStringLiteral("userId")).toString(),
             QStringLiteral("@carol:example.org"));
    QCOMPARE(m_model->data(senderIdx,
                           TimelineModel::ReadReceiptsTotalRole).toInt(),
             30);

    QVERIFY(m_model->data(m_model->index(0), TimelineModel::ReadReceiptsRole)
                .toList()
                .isEmpty());
    QCOMPARE(m_model->data(m_model->index(0),
                           TimelineModel::ReadReceiptsTotalRole).toInt(),
             0);
    QCOMPARE(m_model->roleNames().value(TimelineModel::ReadReceiptsRole),
             QByteArrayLiteral("readReceipts"));
    QCOMPARE(m_model->roleNames().value(TimelineModel::ReadReceiptsTotalRole),
             QByteArrayLiteral("readReceiptsTotal"));
}

void TimelineModelDiffTest::aRowShowsItsSendersRosterNameNotTheOneItCarries()
{
    const QString bo = QStringLiteral("@bo:example.org");
    auto said = makeEvent(QStringLiteral("$said"), QStringLiteral("hello"));
    said.sender = bo;
    said.senderDisplayName = QStringLiteral("Bo Helper");
    m_client->mirror = { said };
    Q_EMIT m_client->timelineReset(kRoom);
    const auto shown = [this] {
        return m_model->data(m_model->index(0),
                             TimelineModel::SenderDisplayNameRole).toString();
    };
    QCOMPARE(shown(), QStringLiteral("Bo Helper"));
    m_client->displayNames.insert(bo, QStringLiteral("Bo Renamed"));
    Q_EMIT m_client->membersChanged(kRoom);
    QCOMPARE(shown(), QStringLiteral("Bo Renamed"));
}

void TimelineModelDiffTest::aQuoteAndAThreadSummaryShowTheRosterNameToo()
{
    const QString bo = QStringLiteral("@bo:example.org");
    auto row = makeEvent(QStringLiteral("$row"), QStringLiteral("hello"));
    row.replyToEventId = QStringLiteral("$notLoaded");
    row.replyToSenderId = bo;
    row.replyToSender = QStringLiteral("Bo Helper");
    row.threadLatestSender = bo;
    row.threadLatestSenderDisplayName = QStringLiteral("Bo Helper");
    m_client->mirror = { row };
    Q_EMIT m_client->timelineReset(kRoom);
    const auto shown = [this](int role) {
        return m_model->data(m_model->index(0), role).toString();
    };
    QCOMPARE(shown(TimelineModel::ReplyToSenderRole), QStringLiteral("Bo Helper"));
    QCOMPARE(shown(TimelineModel::ThreadLatestSenderDisplayNameRole),
             QStringLiteral("Bo Helper"));
    m_client->displayNames.insert(bo, QStringLiteral("Bo Renamed"));
    Q_EMIT m_client->membersChanged(kRoom);
    QCOMPARE(shown(TimelineModel::ReplyToSenderRole), QStringLiteral("Bo Renamed"));
    QCOMPARE(shown(TimelineModel::ThreadLatestSenderDisplayNameRole),
             QStringLiteral("Bo Renamed"));
}

void TimelineModelDiffTest::reactorsUseSeenNamesAndResolveProfilesWithRepaint()
{
    auto *profiles = new UserProfileResolver(m_model);
    profiles->setClient(m_client);
    m_model->setProfileResolver(profiles);
    const QString seen = QStringLiteral("@seen:example.org");
    const QString unknown = QStringLiteral("@unknown:example.org");
    auto spoke = makeEvent(QStringLiteral("$spoke"), QStringLiteral("hello"));
    spoke.sender = seen;
    spoke.senderDisplayName = QStringLiteral("Seen Name");
    auto reacted = makeEvent(QStringLiteral("$reacted"), QStringLiteral("answer"));
    Reaction reaction;
    reaction.key = QStringLiteral("+");
    reaction.count = 2;
    reaction.senders = { seen, unknown };
    reacted.reactions = { reaction };
    m_client->mirror = { spoke, reacted, reacted };
    Q_EMIT m_client->timelineReset(kRoom);
    const auto names = [this](int row) {
        return m_model->data(m_model->index(row), TimelineModel::ReactionsRole)
            .toList().first().toMap().value(QStringLiteral("reactorNames")).toStringList();
    };
    for (int i = 0; i < 3; ++i)
        QCOMPARE(names(1), (QStringList{ QStringLiteral("Seen Name"), QStringLiteral("unknown") }));
    QCOMPARE(m_client->profileFetches, QStringList{ unknown });
    QSignalSpy changed(m_model, &QAbstractItemModel::dataChanged);
    Q_EMIT m_client->userProfileFinished(1, true, unknown, QStringLiteral("Global Name"),
                                         QString(), QString());
    for (int row : { 1, 2 }) {
        bool repainted = false;
        for (const auto &args : std::as_const(changed)) {
            if (args.at(0).value<QModelIndex>().row() <= row
                && args.at(1).value<QModelIndex>().row() >= row
                && args.at(2).value<QList<int>>().contains(TimelineModel::ReactionsRole))
                repainted = true;
        }
        QVERIFY(repainted);
        QCOMPARE(names(row), (QStringList{ QStringLiteral("Seen Name"), QStringLiteral("Global Name") }));
    }
    m_client->displayNames[seen] = QStringLiteral("Room Name");
    QCOMPARE(names(1).first(), QStringLiteral("Room Name"));
    QCOMPARE(m_client->profileFetches, QStringList{ unknown });
    m_model->setProfileResolver(nullptr);
}

void TimelineModelDiffTest::aSenderNameLosesItsDirectionOverridesFromEverySource()
{
    const QString rlo = QString(QChar(0x202E));
    const QString mallory = QStringLiteral("@mallory:example.org");
    TimelineEvent carried = makeEvent(QStringLiteral("$bidi-carried"),
                                      QStringLiteral("hi"));
    carried.sender = mallory;
    carried.senderDisplayName = QStringLiteral("Mal") + rlo
                                + QStringLiteral("gpj.exe");
    m_client->mirror.append(carried);
    Q_EMIT m_client->eventAppended(kRoom, carried);
    QCOMPARE(m_model->data(m_model->index(2),
                           TimelineModel::SenderDisplayNameRole).toString(),
             QStringLiteral("Malgpj.exe"));

    const QString eve = QStringLiteral("@eve:example.org");
    m_client->displayNames.insert(eve, QString(QChar(0x2067))
                                           + QStringLiteral("Eve")
                                           + QString(QChar(0x2069)));
    TimelineEvent bare = makeEvent(QStringLiteral("$bidi-bare"),
                                   QStringLiteral("yo"));
    bare.sender = eve;
    m_client->mirror.append(bare);
    Q_EMIT m_client->eventAppended(kRoom, bare);
    QCOMPARE(m_model->data(m_model->index(3),
                           TimelineModel::SenderDisplayNameRole).toString(),
             QStringLiteral("Eve"));
}

void TimelineModelDiffTest::theQuoteTypingLineAndPillsLoseDirectionOverridesToo()
{
    const QString rlo = QString(QChar(0x202E));
    const QString mallory = QStringLiteral("@mallory:example.org");
    const QString hostile = QStringLiteral("Mal") + rlo
                            + QStringLiteral("gpj.exe");
    const QString ghost = QStringLiteral("@ghost:example.org");
    m_client->displayNames.insert(mallory, hostile);
    m_client->displayNames.insert(ghost, rlo + QString(QChar(0x2066)));

    TimelineEvent carried = makeEvent(QStringLiteral("$q-carried"),
                                      QStringLiteral("re"));
    carried.replyToSenderId = mallory;
    carried.replyToSender = hostile;
    TimelineEvent looked = makeEvent(QStringLiteral("$q-looked"),
                                     QStringLiteral("re"));
    looked.replyToSenderId = mallory;
    TimelineEvent legacy = makeEvent(QStringLiteral("$q-legacy"),
                                     QStringLiteral("re"));
    legacy.replyToSender = mallory;
    TimelineEvent blank = makeEvent(QStringLiteral("$q-blank"),
                                    QStringLiteral("re"));
    blank.replyToSenderId = ghost;
    blank.replyToSender = rlo;
    blank.sender = ghost;
    blank.senderDisplayName = rlo;
    TimelineEvent pill = makeEvent(QStringLiteral("$q-pill"),
                                   QStringLiteral("hi m"));
    pill.formattedBody = QStringLiteral(
        "<a href=\"https://matrix.to/#/@mallory:example.org\">@m</a> hi");
    m_client->mirror = { carried, looked, legacy, blank, pill };
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(m_model->rowCount(), 5);

    const QString clean = QStringLiteral("Malgpj.exe");
    for (int row = 0; row < 3; ++row) {
        QCOMPARE(m_model->data(m_model->index(row),
                               TimelineModel::ReplyToSenderRole).toString(),
                 clean);
    }
    QCOMPARE(m_model->data(m_model->index(3),
                           TimelineModel::ReplyToSenderRole).toString(),
             QStringLiteral("ghost"));
    QCOMPARE(m_model->data(m_model->index(3),
                           TimelineModel::SenderDisplayNameRole).toString(),
             QStringLiteral("ghost"));
    QCOMPARE(m_model->data(m_model->index(4),
                           TimelineModel::FormattedBodyRole).toString(),
             QStringLiteral("<a href=\"mention:@mallory:example.org\">@")
                 + clean + QStringLiteral("</a> hi"));

    m_client->typingUsers = { mallory };
    Q_EMIT m_client->typingChanged(kRoom);
    QCOMPARE(m_model->typingText(), clean + QStringLiteral(" is typing…"));
    m_client->typingUsers = { ghost };
    Q_EMIT m_client->typingChanged(kRoom);
    QCOMPARE(m_model->typingText(), QStringLiteral("ghost is typing…"));
}

void TimelineModelDiffTest::aReaderMissingFromTheMemberCacheKeepsTheNameTheTimelineShows()
{
    const QString grok = QStringLiteral("@grok:example.org");
    TimelineEvent spoke = makeEvent(QStringLiteral("$grok-spoke"),
                                    QStringLiteral("hello"));
    spoke.sender = grok;
    spoke.senderDisplayName = QStringLiteral("Grok AI");
    spoke.senderAvatarUrl = QStringLiteral("mxc://example.org/grok");
    m_client->mirror.append(spoke);
    Q_EMIT m_client->eventAppended(kRoom, spoke);

    TimelineEvent read = makeEvent(QStringLiteral("$read-by-grok"),
                                   QStringLiteral("answer"));
    read.readBy = { { grok, Q_INT64_C(1700000009000) } };
    m_client->mirror.append(read);
    Q_EMIT m_client->eventAppended(kRoom, read);

    const QModelIndex idx = m_model->index(3);
    const QVariantList receipts =
        m_model->data(idx, TimelineModel::ReadReceiptsRole).toList();
    QCOMPARE(receipts.size(), 1);
    const QVariantMap reader = receipts.first().toMap();
    QCOMPARE(reader.value(QStringLiteral("userId")).toString(), grok);
    QCOMPARE(reader.value(QStringLiteral("displayName")).toString(),
             m_model->data(m_model->index(2),
                           TimelineModel::SenderDisplayNameRole).toString());
    QCOMPARE(reader.value(QStringLiteral("displayName")).toString(),
             QStringLiteral("Grok AI"));
    QCOMPARE(reader.value(QStringLiteral("avatarMxc")).toString(),
             QStringLiteral("mxc://example.org/grok"));

    m_client->displayNames.insert(grok, QStringLiteral("Grok (room)"));
    QCOMPARE(m_model->data(idx, TimelineModel::ReadReceiptsRole).toList()
                 .first().toMap().value(QStringLiteral("displayName"))
                 .toString(),
             QStringLiteral("Grok (room)"));
}

void TimelineModelDiffTest::aReaderKnownNowhereGetsTheirGlobalProfileAndTheChipRepaints()
{
    auto *profiles = new UserProfileResolver(m_model);
    profiles->setClient(m_client);
    m_model->setProfileResolver(profiles);

    const QString bob = QStringLiteral("@bob:example.org");
    TimelineEvent read = makeEvent(QStringLiteral("$read-by-bob"),
                                   QStringLiteral("seen"));
    read.readBy = { { bob, Q_INT64_C(1700000009000) } };
    m_client->mirror.append(read);
    Q_EMIT m_client->eventAppended(kRoom, read);
    const QModelIndex idx = m_model->index(2);

    for (int i = 0; i < 3; ++i) {
        QCOMPARE(m_model->data(idx, TimelineModel::ReadReceiptsRole).toList()
                     .first().toMap().value(QStringLiteral("displayName"))
                     .toString(),
                 QStringLiteral("bob"));
    }
    QCOMPARE(m_client->profileFetches, QStringList{ bob });

    QSignalSpy changed(m_model, &QAbstractItemModel::dataChanged);
    Q_EMIT m_client->userProfileFinished(1, true, bob, QStringLiteral("Bob B."),
                                         QStringLiteral("mxc://example.org/bob"),
                                         QString());
    bool repainted = false;
    for (const auto &args : std::as_const(changed)) {
        const auto roles = args.at(2).value<QList<int>>();
        if (args.at(0).value<QModelIndex>().row() <= idx.row()
            && args.at(1).value<QModelIndex>().row() >= idx.row()
            && roles.contains(TimelineModel::ReadReceiptsRole))
            repainted = true;
    }
    QVERIFY2(repainted, "the receipt row was not told its reader resolved");
    const QVariantMap reader =
        m_model->data(idx, TimelineModel::ReadReceiptsRole).toList()
            .first().toMap();
    QCOMPARE(reader.value(QStringLiteral("displayName")).toString(),
             QStringLiteral("Bob B."));
    QCOMPARE(reader.value(QStringLiteral("avatarMxc")).toString(),
             QStringLiteral("mxc://example.org/bob"));
    m_model->setProfileResolver(nullptr);
}

void TimelineModelDiffTest::theSeenByListIsCumulativeFromTheClickedMessage()
{
    auto a = makeEvent(QStringLiteral("$a"), QStringLiteral("one"));
    a.readBy = { { QStringLiteral("@bob:example.org"), Q_INT64_C(1700000001000) } };
    auto b = makeEvent(QStringLiteral("$b"), QStringLiteral("two"));
    b.readBy = { { QStringLiteral("@carol:example.org"), Q_INT64_C(1700000002000) },
                 { QStringLiteral("@me:example.org"),    Q_INT64_C(1700000002500) } };
    auto c = makeEvent(QStringLiteral("$c"), QStringLiteral("three"));
    c.readBy = { { QStringLiteral("@dave:example.org"), Q_INT64_C(1700000003000) } };
    m_client->mirror = { a, b, c };
    Q_EMIT m_client->timelineReset(kRoom);

    auto ids = [this](const QString &eventId) {
        QStringList out;
        const QVariantMap m = m_model->cumulativeReadersForEvent(eventId);
        for (const QVariant &v : m.value(QStringLiteral("readers")).toList())
            out << v.toMap().value(QStringLiteral("userId")).toString();
        return out;
    };
    QCOMPARE(ids(QStringLiteral("$c")),
             QStringList{ QStringLiteral("@dave:example.org") });
    QCOMPARE(ids(QStringLiteral("$b")),
             (QStringList{ QStringLiteral("@dave:example.org"),
                           QStringLiteral("@carol:example.org") }));
    QCOMPARE(ids(QStringLiteral("$a")),
             (QStringList{ QStringLiteral("@dave:example.org"),
                           QStringLiteral("@carol:example.org"),
                           QStringLiteral("@bob:example.org") }));
    const QVariantMap all = m_model->cumulativeReadersForEvent(QStringLiteral("$a"));
    QCOMPARE(all.value(QStringLiteral("total")).toInt(), 3);
    QCOMPARE(all.value(QStringLiteral("readers")).toList().at(2).toMap()
                 .value(QStringLiteral("tsMs")).toLongLong(),
             Q_INT64_C(1700000001000));
    QVERIFY(ids(QStringLiteral("$missing")).isEmpty());
}

void TimelineModelDiffTest::aReaderShowsOnOneHostOnlyAndTheOldHostIsReannounced()
{
    auto older = makeEvent(QStringLiteral("$older"), QStringLiteral("first"));
    older.readBy = { { QStringLiteral("@bob:example.org"), Q_INT64_C(1700000001000) } };
    auto newer = makeEvent(QStringLiteral("$newer"), QStringLiteral("second"));
    m_client->mirror = { older, newer };
    Q_EMIT m_client->timelineReset(kRoom);

    auto readers = [this](int row) {
        QStringList out;
        const QVariantList list =
            m_model->data(m_model->index(row), TimelineModel::ReadReceiptsRole).toList();
        for (const QVariant &v : list)
            out << v.toMap().value(QStringLiteral("userId")).toString();
        return out;
    };
    QCOMPARE(readers(0), QStringList{ QStringLiteral("@bob:example.org") });
    QCOMPARE(readers(1), QStringList{});

    newer.readBy = { { QStringLiteral("@bob:example.org"), Q_INT64_C(1700000002000) } };
    m_client->mirror[1] = newer;
    QSignalSpy changed(m_model, &QAbstractItemModel::dataChanged);
    Q_EMIT m_client->eventChangedAt(kRoom, 1, newer);

    QCOMPARE(readers(1), QStringList{ QStringLiteral("@bob:example.org") });
    QCOMPARE(readers(0), QStringList{});
    bool olderAnnounced = false;
    for (const auto &sig : changed) {
        if (sig.at(0).toModelIndex().row() == 0
            && sig.at(2).value<QList<int>>().contains(TimelineModel::ReadReceiptsRole))
            olderAnnounced = true;
    }
    QVERIFY2(olderAnnounced, "the host Bob left must be told to drop him");
}

void TimelineModelDiffTest::removingTheNewestReceiptRowHandsTheReaderBackToTheOlderHost()
{
    auto first = makeEvent(QStringLiteral("$first"), QStringLiteral("one"));
    first.readBy = { { QStringLiteral("@bob:example.org"), Q_INT64_C(1700000001000) } };
    auto middle = makeEvent(QStringLiteral("$middle"), QStringLiteral("two"));
    auto last = makeEvent(QStringLiteral("$last"), QStringLiteral("three"));
    last.readBy = { { QStringLiteral("@bob:example.org"), Q_INT64_C(1700000003000) } };
    m_client->mirror = { first, middle, last };
    Q_EMIT m_client->timelineReset(kRoom);

    auto readers = [this](int row) {
        QStringList out;
        const QVariantList list =
            m_model->data(m_model->index(row), TimelineModel::ReadReceiptsRole).toList();
        for (const QVariant &v : list)
            out << v.toMap().value(QStringLiteral("userId")).toString();
        return out;
    };
    QCOMPARE(readers(0), QStringList{});
    QCOMPARE(readers(2), QStringList{ QStringLiteral("@bob:example.org") });

    m_client->mirror.removeAt(2);
    QSignalSpy changed(m_model, &QAbstractItemModel::dataChanged);
    Q_EMIT m_client->eventRemovedAt(kRoom, 2);

    QCOMPARE(m_model->rowCount(), 2);
    QCOMPARE(readers(0), QStringList{ QStringLiteral("@bob:example.org") });
    bool firstAnnounced = false;
    for (const auto &sig : changed) {
        if (sig.at(0).toModelIndex().row() == 0
            && sig.at(2).value<QList<int>>().contains(TimelineModel::ReadReceiptsRole))
            firstAnnounced = true;
    }
    QVERIFY2(firstAnnounced, "the older host must be told Bob is back on it");
}

void TimelineModelDiffTest::memberHydrationRerendersOnlyRowsWhoseMentionsChanged()
{
    auto pill = makeEvent(QStringLiteral("$pill"), QStringLiteral("hi bob"));
    pill.formattedBody = QStringLiteral(
        "<a href=\"https://matrix.to/#/@bob:example.org\">@bob</a> hi");
    auto plain = makeEvent(QStringLiteral("$plain"), QStringLiteral("plain"));
    auto carol = makeEvent(QStringLiteral("$carol"), QStringLiteral("x"));
    carol.formattedBody = QStringLiteral(
        "<a href=\"https://matrix.to/#/@carol:example.org\">@Carol</a>");
    m_client->mirror = { pill, plain, carol };
    Q_EMIT m_client->timelineReset(kRoom);
    for (int row = 0; row < 3; ++row)
        m_model->data(m_model->index(row), TimelineModel::FormattedBodyRole);
    QCOMPARE(m_model->data(m_model->index(0), TimelineModel::FormattedBodyRole)
                 .toString(),
             QStringLiteral("<a href=\"mention:@bob:example.org\">@bob</a> hi"));

    m_client->displayNames.insert(QStringLiteral("@bob:example.org"),
                                  QStringLiteral("Bob Builder"));
    QSignalSpy changed(m_model, &QAbstractItemModel::dataChanged);
    Q_EMIT m_client->membersChanged(kRoom);

    int bodyAnnouncements = 0;
    QSet<int> bodyRows;
    bool identitySweep = false;
    for (const auto &sig : changed) {
        const QList<int> roles = sig.at(2).value<QList<int>>();
        const int first = sig.at(0).toModelIndex().row();
        const int last = sig.at(1).toModelIndex().row();
        if (roles.contains(TimelineModel::FormattedBodyRole)
            || roles.contains(TimelineModel::MessageSegmentsRole)) {
            ++bodyAnnouncements;
            for (int r = first; r <= last; ++r)
                bodyRows.insert(r);
        }
        if (roles.contains(TimelineModel::SenderDisplayNameRole)
            && first == 0 && last == 2)
            identitySweep = true;
    }
    QCOMPARE(bodyAnnouncements, 1);
    QCOMPARE(bodyRows, QSet<int>{ 0 });
    QVERIFY2(identitySweep, "sender identity is still refreshed on every row");
    QCOMPARE(m_model->data(m_model->index(0), TimelineModel::FormattedBodyRole)
                 .toString(),
             QStringLiteral(
                 "<a href=\"mention:@bob:example.org\">@Bob Builder</a> hi"));
    QCOMPARE(m_model->data(m_model->index(2), TimelineModel::FormattedBodyRole)
                 .toString(),
             QStringLiteral("<a href=\"mention:@carol:example.org\">@carol</a>"));

    changed.clear();
    Q_EMIT m_client->membersChanged(kRoom);
    for (const auto &sig : changed) {
        const QList<int> roles = sig.at(2).value<QList<int>>();
        QVERIFY(!roles.contains(TimelineModel::FormattedBodyRole));
        QVERIFY(!roles.contains(TimelineModel::MessageSegmentsRole));
    }
}

void TimelineModelDiffTest::readReceiptsUpdateViaSetDiffAndMemberHydration()
{
    TimelineEvent read = makeEvent(QStringLiteral("$e1"),
                                   QStringLiteral("m1"));
    read.readBy = {
        { QStringLiteral("@bob:example.org"), Q_INT64_C(1700000001000) },
    };
    m_client->mirror[1] = read;
    QSignalSpy spy(m_model, &QAbstractItemModel::dataChanged);
    Q_EMIT m_client->eventChangedAt(kRoom, 1, read);

    QCOMPARE(m_model->rowCount(), 2);
    QCOMPARE(spy.count(), 1);
    QVERIFY(spy.at(0).at(2).value<QVector<int>>().isEmpty());
    QVariantList receipts =
        m_model->data(m_model->index(1), TimelineModel::ReadReceiptsRole)
            .toList();
    QCOMPARE(receipts.size(), 1);
    QCOMPARE(receipts.first().toMap()
                 .value(QStringLiteral("displayName")).toString(),
             QStringLiteral("bob"));

    m_client->displayNames.insert(QStringLiteral("@bob:example.org"),
                                  QStringLiteral("Bob"));
    spy.clear();
    Q_EMIT m_client->membersChanged(kRoom);
    QVERIFY(spy.count() >= 1);
    const auto roles = spy.at(0).at(2).value<QVector<int>>();
    QVERIFY(roles.contains(TimelineModel::ReadReceiptsRole));
    receipts = m_model->data(m_model->index(1),
                             TimelineModel::ReadReceiptsRole).toList();
    QCOMPARE(receipts.first().toMap()
                 .value(QStringLiteral("displayName")).toString(),
             QStringLiteral("Bob"));

    TimelineEvent cleared = read;
    cleared.readBy.clear();
    m_client->mirror[1] = cleared;
    Q_EMIT m_client->eventChangedAt(kRoom, 1, cleared);
    QVERIFY(m_model->data(m_model->index(1), TimelineModel::ReadReceiptsRole)
                .toList()
                .isEmpty());
}

void TimelineModelDiffTest::receiptOnlySetKeepsThreadIndexWithoutRebuild()
{
    TimelineEvent reply = makeEvent(QStringLiteral("$reply"),
                                    QStringLiteral("in thread"));
    reply.threadRootId = QStringLiteral("$e0");
    m_client->mirror.append(reply);
    Q_EMIT m_client->eventAppended(kRoom, reply);
    const auto rootIdx = m_model->index(0);
    QVERIFY(m_model->data(rootIdx, TimelineModel::IsThreadRootRole).toBool());
    QCOMPARE(m_model->data(rootIdx,
                           TimelineModel::ThreadReplyCountRole).toInt(), 1);

    TimelineEvent withReceipt = reply;
    withReceipt.readBy = {
        { QStringLiteral("@bob:example.org"), Q_INT64_C(1700000002000) },
    };
    m_client->mirror[2] = withReceipt;
    Q_EMIT m_client->eventChangedAt(kRoom, 2, withReceipt);
    QVERIFY(m_model->data(rootIdx, TimelineModel::IsThreadRootRole).toBool());
    QCOMPARE(m_model->data(rootIdx,
                           TimelineModel::ThreadReplyCountRole).toInt(), 1);
    QCOMPARE(m_model->data(m_model->index(2),
                           TimelineModel::ReadReceiptsRole).toList().size(),
             1);

    TimelineEvent detached = withReceipt;
    detached.threadRootId.clear();
    m_client->mirror[2] = detached;
    Q_EMIT m_client->eventChangedAt(kRoom, 2, detached);
    QVERIFY(!m_model->data(rootIdx, TimelineModel::IsThreadRootRole).toBool());
    QCOMPARE(m_model->data(rootIdx,
                           TimelineModel::ThreadReplyCountRole).toInt(), 0);
}

void TimelineModelDiffTest::twoReadersAdvanceIndependentlyWithoutLoss()
{
    const auto readersOf = [this](int row) {
        QStringList ids;
        const QVariantList receipts =
            m_model->data(m_model->index(row),
                          TimelineModel::ReadReceiptsRole).toList();
        for (const QVariant &r : receipts)
            ids.append(r.toMap().value(QStringLiteral("userId")).toString());
        return ids;
    };
    const QString anna = QStringLiteral("@anna:example.org");
    const QString ben = QStringLiteral("@ben:example.org");

    TimelineEvent m1 = makeEvent(QStringLiteral("$e1"), QStringLiteral("m1"));
    m1.readBy = { { anna, Q_INT64_C(1700000001000) },
                  { ben, Q_INT64_C(1700000002000) } };
    m_client->mirror[1] = m1;
    Q_EMIT m_client->eventChangedAt(kRoom, 1, m1);
    QCOMPARE(readersOf(1), QStringList({ ben, anna }));

    TimelineEvent m2 = makeEvent(QStringLiteral("$e2"), QStringLiteral("m2"));
    m_client->mirror.append(m2);
    Q_EMIT m_client->eventAppended(kRoom, m2);
    TimelineEvent m1OnlyBen = m1;
    m1OnlyBen.readBy = { { ben, Q_INT64_C(1700000002000) } };
    m_client->mirror[1] = m1OnlyBen;
    Q_EMIT m_client->eventChangedAt(kRoom, 1, m1OnlyBen);
    TimelineEvent m2Anna = m2;
    m2Anna.readBy = { { anna, Q_INT64_C(1700000003000) } };
    m_client->mirror[2] = m2Anna;
    Q_EMIT m_client->eventChangedAt(kRoom, 2, m2Anna);
    QCOMPARE(readersOf(1), QStringList({ ben }));
    QCOMPARE(readersOf(2), QStringList({ anna }));

    TimelineEvent m1Empty = m1OnlyBen;
    m1Empty.readBy.clear();
    m_client->mirror[1] = m1Empty;
    Q_EMIT m_client->eventChangedAt(kRoom, 1, m1Empty);
    TimelineEvent m2Both = m2Anna;
    m2Both.readBy = { { anna, Q_INT64_C(1700000003000) },
                      { ben, Q_INT64_C(1700000004000) } };
    m_client->mirror[2] = m2Both;
    Q_EMIT m_client->eventChangedAt(kRoom, 2, m2Both);
    QVERIFY(readersOf(1).isEmpty());
    QCOMPARE(readersOf(2), QStringList({ ben, anna }));

    TimelineEvent older = makeEvent(QStringLiteral("$older"),
                                    QStringLiteral("history"));
    m_client->mirror.insert(0, older);
    Q_EMIT m_client->eventInsertedAt(kRoom, 0, older);
    QCOMPARE(m_model->data(m_model->index(3),
                           TimelineModel::EventIdRole).toString(),
             QStringLiteral("$e2"));
    QCOMPARE(readersOf(3), QStringList({ ben, anna }));
    QVERIFY(readersOf(0).isEmpty());

    m_client->displayNames.insert(anna, QStringLiteral("Anna"));
    m_client->displayNames.insert(ben, QStringLiteral("Ben"));
    Q_EMIT m_client->membersChanged(kRoom);
    QCOMPARE(readersOf(3), QStringList({ ben, anna }));
    const QVariantList hydrated =
        m_model->data(m_model->index(3),
                      TimelineModel::ReadReceiptsRole).toList();
    QCOMPARE(hydrated.at(0).toMap()
                 .value(QStringLiteral("displayName")).toString(),
             QStringLiteral("Ben"));
    QCOMPARE(hydrated.at(1).toMap()
                 .value(QStringLiteral("displayName")).toString(),
             QStringLiteral("Anna"));
}

void TimelineModelDiffTest::theSentCheckFollowsTheNewestOwnMessageUntilSomeoneReadsIt()
{
    const auto sent = [this](int row) {
        return m_model->data(m_model->index(row), TimelineModel::SentReceiptRole)
            .toBool();
    };
    QCOMPARE(m_model->roleNames().value(TimelineModel::SentReceiptRole),
             QByteArrayLiteral("sentReceipt"));
    QVERIFY(!sent(0));
    QVERIFY(!sent(1));

    TimelineEvent mine = makeEvent(QStringLiteral("$mine"), QStringLiteral("hi"));
    mine.sender = QStringLiteral("@me:example.org");
    m_client->mirror.append(mine);
    Q_EMIT m_client->eventAppended(kRoom, mine);
    QVERIFY2(sent(2), "the newest own message carries the sent check");

    TimelineEvent echo = makeEvent(QStringLiteral("local:1"), QStringLiteral("typing"),
                                   TimelineEvent::Sending);
    echo.sender = QStringLiteral("@me:example.org");
    echo.isLocalEcho = true;
    m_client->mirror.append(echo);
    Q_EMIT m_client->eventAppended(kRoom, echo);
    QVERIFY(sent(2));
    QVERIFY(!sent(3));

    QSignalSpy changed(m_model, &QAbstractItemModel::dataChanged);
    TimelineEvent second = makeEvent(QStringLiteral("$mine2"), QStringLiteral("again"));
    second.sender = QStringLiteral("@me:example.org");
    m_client->mirror.append(second);
    Q_EMIT m_client->eventAppended(kRoom, second);
    QVERIFY(!sent(2));
    QVERIFY(sent(4));
    bool oldRowTold = false;
    for (const auto &sig : changed) {
        if (sig.at(0).toModelIndex().row() == 2
            && sig.at(2).value<QList<int>>().contains(TimelineModel::SentReceiptRole))
            oldRowTold = true;
    }
    QVERIFY2(oldRowTold, "the row that lost the check was not announced");

    TimelineEvent theirs = makeEvent(QStringLiteral("$theirs"), QStringLiteral("yo"));
    theirs.readBy = { { QStringLiteral("@alice:example.org"), Q_INT64_C(1700000009000) } };
    m_client->mirror.append(theirs);
    Q_EMIT m_client->eventAppended(kRoom, theirs);
    QVERIFY2(!sent(4), "a read message kept its sent check");

    TimelineEvent unread = theirs;
    unread.readBy.clear();
    m_client->mirror[5] = unread;
    Q_EMIT m_client->eventChangedAt(kRoom, 5, unread);
    QVERIFY(sent(4));
    TimelineEvent readNow = mine;
    readNow.eventId = second.eventId;
    readNow.itemId = second.itemId;
    readNow.readBy = { { QStringLiteral("@alice:example.org"), Q_INT64_C(1700000010000) } };
    m_client->mirror[4] = readNow;
    Q_EMIT m_client->eventChangedAt(kRoom, 4, readNow);
    QVERIFY2(!sent(4), "a receipt delivered by a Set did not hide the check");
    readNow.readBy = { { QStringLiteral("@me:example.org"), Q_INT64_C(1700000011000) } };
    m_client->mirror[4] = readNow;
    Q_EMIT m_client->eventChangedAt(kRoom, 4, readNow);
    QVERIFY(sent(4));
}

void TimelineModelDiffTest::theSentCheckGoesWhenTheOtherUserAnswersWithAReceiptOnTheirNewRow()
{
    TimelineEvent mine = makeEvent(QStringLiteral("$mine"), QStringLiteral("hi"));
    mine.sender = QStringLiteral("@me:example.org");
    m_client->mirror.append(mine);
    Q_EMIT m_client->eventAppended(kRoom, mine);
    const int mineRow = static_cast<int>(m_model->rowCount()) - 1;
    const auto sent = [this](int row) {
        return m_model->data(m_model->index(row), TimelineModel::SentReceiptRole)
            .toBool();
    };
    QVERIFY(sent(mineRow));

    bool viewSawInsertion = false;
    QObject::connect(m_model, &QAbstractItemModel::rowsInserted, m_model,
                     [&] { viewSawInsertion = true; });
    bool announcedTooEarly = false;
    bool announced = false;
    QObject::connect(m_model, &QAbstractItemModel::dataChanged, m_model,
                     [&](const QModelIndex &top, const QModelIndex &,
                         const QList<int> &roles) {
        if (top.row() == mineRow && roles.contains(TimelineModel::SentReceiptRole)) {
            announced = true;
            if (!viewSawInsertion)
                announcedTooEarly = true;
        }
    });

    for (int i = 0; i < 4; ++i) {
        TimelineEvent theirs = makeEvent(QStringLiteral("$theirs%1").arg(i),
                                         QStringLiteral("reply %1").arg(i));
        if (i == 3) {
            theirs.readBy = { { QStringLiteral("@alice:example.org"),
                                Q_INT64_C(1700000020000) } };
        }
        m_client->mirror.append(theirs);
        viewSawInsertion = false;
        Q_EMIT m_client->eventAppended(kRoom, theirs);
    }
    QVERIFY2(!sent(mineRow), "the check stayed under an answered message");
    QVERIFY2(announced, "the row that lost the check was never announced");
    QVERIFY2(!announcedTooEarly,
             "the check's removal was announced before the view had seen the "
             "insertion, so a real view drops it");
}

void TimelineModelDiffTest::readMarkerRowsStayReceiptFreeWithoutIndexDrift()
{
    TimelineEvent marker;
    marker.roomId = kRoom;
    marker.itemId = QStringLiteral("read-marker-stable");
    marker.type = TimelineEvent::ReadMarker;
    TimelineEvent read = makeEvent(QStringLiteral("$after"),
                                   QStringLiteral("after the marker"));
    read.readBy = {
        { QStringLiteral("@bob:example.org"), Q_INT64_C(1700000002000) },
    };
    m_client->mirror.insert(1, marker);
    Q_EMIT m_client->eventInsertedAt(kRoom, 1, marker);
    m_client->mirror.append(read);
    Q_EMIT m_client->eventAppended(kRoom, read);

    QCOMPARE(m_model->rowCount(), 4);
    QVERIFY(m_model->data(m_model->index(1), TimelineModel::IsVirtualRole)
                .toBool());
    QVERIFY(m_model->data(m_model->index(1), TimelineModel::ReadReceiptsRole)
                .toList()
                .isEmpty());
    QCOMPARE(m_model->data(m_model->index(2), TimelineModel::EventIdRole)
                 .toString(),
             QStringLiteral("$e1"));
    QCOMPARE(m_model->data(m_model->index(3), TimelineModel::ReadReceiptsRole)
                 .toList()
                 .size(),
             1);
    QVERIFY(m_model->data(m_model->index(2),
                          TimelineModel::ContinuesSenderGroupRole).toBool());
}

void TimelineModelDiffTest::typingTextFormatsByCount()
{
    m_client->displayNames.insert(QStringLiteral("@a:example.org"),
                                  QStringLiteral("Alice"));
    m_client->displayNames.insert(QStringLiteral("@b:example.org"),
                                  QStringLiteral("Bob"));

    m_client->typingUsers = {};
    Q_EMIT m_client->typingChanged(kRoom);
    QCOMPARE(m_model->typingText(), QString{});

    m_client->typingUsers = { QStringLiteral("@me:example.org") };
    Q_EMIT m_client->typingChanged(kRoom);
    QCOMPARE(m_model->typingText(), QString{});

    m_client->typingUsers = { QStringLiteral("@a:example.org") };
    Q_EMIT m_client->typingChanged(kRoom);
    QCOMPARE(m_model->typingText(), QStringLiteral("Alice is typing…"));

    m_client->typingUsers = { QStringLiteral("@a:example.org"),
                              QStringLiteral("@b:example.org") };
    Q_EMIT m_client->typingChanged(kRoom);
    QCOMPARE(m_model->typingText(),
             QStringLiteral("Alice and Bob are typing…"));

    m_client->typingUsers = { QStringLiteral("@a:example.org"),
                              QStringLiteral("@b:example.org"),
                              QStringLiteral("@c:example.org") };
    Q_EMIT m_client->typingChanged(kRoom);
    QCOMPARE(m_model->typingText(),
             QStringLiteral("3 people are typing…"));
}

void TimelineModelDiffTest::senderIdentityRolesUseSdkProfileAndSafeAvatarMxc()
{
    auto profiled = makeEvent(QStringLiteral("$profiled"), QStringLiteral("hello"));
    profiled.senderDisplayName = QStringLiteral("Alice Smith");
    profiled.senderAvatarUrl = QStringLiteral("mxc://example.org/alice-avatar");
    m_client->mirror = { profiled };
    Q_EMIT m_client->timelineReset(kRoom);

    const QModelIndex row = m_model->index(0);
    QCOMPARE(m_model->data(row, TimelineModel::SenderRole).toString(),
             QStringLiteral("@alice:example.org"));
    QCOMPARE(m_model->data(row, TimelineModel::SenderDisplayNameRole).toString(),
             QStringLiteral("Alice Smith"));
    QCOMPARE(m_model->data(row, TimelineModel::SenderInitialsRole).toString(),
             QStringLiteral("AS"));
    QCOMPARE(m_model->data(row, TimelineModel::SenderAvatarMxcRole).toString(),
             QStringLiteral("mxc://example.org/alice-avatar"));
    QCOMPARE(m_model->data(row, TimelineModel::StableEventIdRole).toString(),
             QStringLiteral("uid-$profiled"));
    QVERIFY(m_model->data(row, TimelineModel::BeginsSenderGroupRole).toBool());
    QVERIFY(m_model->data(row, TimelineModel::ShowSenderIdentityRole).toBool());
    QVERIFY(m_model->data(row, TimelineModel::EndsSenderGroupRole).toBool());
}

void TimelineModelDiffTest::senderGroupingBoundariesAreDeterministic()
{
    const QDateTime base(QDate(2026, 7, 13), QTime(12, 0), QTimeZone::UTC);
    auto first = makeEvent(QStringLiteral("$first"), QStringLiteral("one"));
    first.timestamp = base;
    auto continuation = makeEvent(QStringLiteral("$second"), QStringLiteral("two"));
    continuation.timestamp = base.addSecs(60);
    auto senderChange = makeEvent(QStringLiteral("$third"), QStringLiteral("three"));
    senderChange.sender = QStringLiteral("@bob:example.org");
    senderChange.timestamp = base.addSecs(120);
    auto timeGap = makeEvent(QStringLiteral("$fourth"), QStringLiteral("four"));
    timeGap.sender = senderChange.sender;
    timeGap.timestamp = senderChange.timestamp.addSecs(5 * 60);
    auto beforeMidnight = makeEvent(QStringLiteral("$fifth"), QStringLiteral("five"));
    beforeMidnight.sender = QStringLiteral("@carol:example.org");
    beforeMidnight.timestamp = QDateTime(QDate(2026, 7, 13), QTime(23, 59), QTimeZone::UTC);
    auto afterMidnight = makeEvent(QStringLiteral("$sixth"), QStringLiteral("six"));
    afterMidnight.sender = beforeMidnight.sender;
    afterMidnight.timestamp = beforeMidnight.timestamp.addSecs(120);
    m_client->mirror = { first, continuation, senderChange, timeGap,
                         beforeMidnight, afterMidnight };
    Q_EMIT m_client->timelineReset(kRoom);

    QVERIFY(m_model->data(m_model->index(0), TimelineModel::BeginsSenderGroupRole).toBool());
    QVERIFY(m_model->data(m_model->index(1), TimelineModel::ContinuesSenderGroupRole).toBool());
    QVERIFY(m_model->data(m_model->index(1), TimelineModel::EndsSenderGroupRole).toBool());
    QVERIFY(m_model->data(m_model->index(2), TimelineModel::BeginsSenderGroupRole).toBool());
    QVERIFY(m_model->data(m_model->index(3), TimelineModel::BeginsSenderGroupRole).toBool());
    QVERIFY(m_model->data(m_model->index(5), TimelineModel::BeginsSenderGroupRole).toBool());

    first.sender = QStringLiteral("@me:example.org");
    continuation.sender = first.sender;
    m_client->mirror = { first, continuation };
    Q_EMIT m_client->timelineReset(kRoom);
    QVERIFY(m_model->data(m_model->index(0), TimelineModel::IsOwnRole).toBool());
    QVERIFY(m_model->data(m_model->index(0), TimelineModel::BeginsSenderGroupRole).toBool());
    QVERIFY(m_model->data(m_model->index(1), TimelineModel::ContinuesSenderGroupRole).toBool());
}

void TimelineModelDiffTest::senderGroupsBreakAtThreadContextAndFollowTheWindowPolicy()
{
    const QDateTime base(QDate(2026, 7, 13), QTime(12, 0), QTimeZone::UTC);
    auto room = makeEvent(QStringLiteral("$room"), QStringLiteral("in the room"));
    room.timestamp = base;
    auto inThread = makeEvent(QStringLiteral("$reply"), QStringLiteral("in a thread"));
    inThread.timestamp = base.addSecs(30);
    inThread.threadRootId = QStringLiteral("$root");
    auto inThreadToo = makeEvent(QStringLiteral("$reply2"), QStringLiteral("same thread"));
    inThreadToo.timestamp = base.addSecs(40);
    inThreadToo.threadRootId = QStringLiteral("$root");
    auto later = makeEvent(QStringLiteral("$later"), QStringLiteral("twenty minutes on"));
    later.timestamp = inThreadToo.timestamp.addSecs(20 * 60);
    later.threadRootId = QStringLiteral("$root");
    m_client->mirror = { room, inThread, inThreadToo, later };
    Q_EMIT m_client->timelineReset(kRoom);

    QVERIFY2(m_model->data(m_model->index(1), TimelineModel::BeginsSenderGroupRole).toBool(),
             "a thread reply after the same sender's room message must start a group");
    QVERIFY(m_model->data(m_model->index(2), TimelineModel::ContinuesSenderGroupRole).toBool());
    QVERIFY(m_model->data(m_model->index(3), TimelineModel::BeginsSenderGroupRole).toBool());

    QSignalSpy changed(m_model, &QAbstractItemModel::dataChanged);
    m_model->setSenderGroupWindowSeconds(60 * 60);
    QCOMPARE(changed.count(), 1);
    QVERIFY(m_model->data(m_model->index(3), TimelineModel::ContinuesSenderGroupRole).toBool());
    QVERIFY(m_model->data(m_model->index(1), TimelineModel::BeginsSenderGroupRole).toBool());
    m_model->setSenderGroupWindowSeconds(TimelineModel::kDefaultSenderGroupWindowSeconds);
    QVERIFY(m_model->data(m_model->index(3), TimelineModel::BeginsSenderGroupRole).toBool());
}

void TimelineModelDiffTest::readMarkerDoesNotBreakSenderGroupButVisibleRowsDo()
{
    const QDateTime base = QDateTime::fromMSecsSinceEpoch(1700000000000);
    auto first = makeEvent(QStringLiteral("$first"), QStringLiteral("one"));
    first.timestamp = base;
    TimelineEvent marker;
    marker.roomId = kRoom;
    marker.itemId = QStringLiteral("read-marker-stable");
    marker.type = TimelineEvent::ReadMarker;
    auto second = makeEvent(QStringLiteral("$second"), QStringLiteral("two"));
    second.timestamp = base.addSecs(30);
    TimelineEvent activity;
    activity.roomId = kRoom;
    activity.sender = first.sender;
    activity.type = TimelineEvent::StateChange;
    activity.timestamp = base.addSecs(40);
    auto third = makeEvent(QStringLiteral("$third"), QStringLiteral("three"));
    third.timestamp = base.addSecs(50);
    TimelineEvent divider;
    divider.roomId = kRoom;
    divider.type = TimelineEvent::DateDivider;
    auto fourth = makeEvent(QStringLiteral("$fourth"), QStringLiteral("four"));
    fourth.timestamp = base.addSecs(60);
    m_client->mirror = { first, marker, second, activity, third, divider, fourth };
    Q_EMIT m_client->timelineReset(kRoom);

    QVERIFY(m_model->data(m_model->index(2), TimelineModel::ContinuesSenderGroupRole).toBool());
    QCOMPARE(m_model->stableIdAt(1), QStringLiteral("read-marker-stable"));
    QVERIFY(m_model->data(m_model->index(4), TimelineModel::BeginsSenderGroupRole).toBool());
    QVERIFY(m_model->data(m_model->index(6), TimelineModel::BeginsSenderGroupRole).toBool());
    QVERIFY(!m_model->data(m_model->index(3), TimelineModel::ShowSenderIdentityRole).toBool());
}

void TimelineModelDiffTest::anUndecryptableThreadReplyIsANoticeNotAMessage()
{
    const QDateTime base = QDateTime::fromMSecsSinceEpoch(1700000000000);
    auto first = makeEvent(QStringLiteral("$first"), QStringLiteral("one"));
    first.timestamp = base;
    auto reply = makeEvent(QStringLiteral("$reply"), QString());
    reply.sender = QStringLiteral("@bob:example.org");
    reply.timestamp = base.addSecs(20);
    reply.undecryptable = true;
    reply.threadRootId = QStringLiteral("$root");
    ReadReceipt reader;
    reader.userId = QStringLiteral("@carol:example.org");
    reader.tsMs = 1700000030000;
    reply.readBy = { reader };
    auto second = makeEvent(QStringLiteral("$second"), QStringLiteral("two"));
    second.timestamp = base.addSecs(40);
    auto plainUtd = makeEvent(QStringLiteral("$plainutd"), QString());
    plainUtd.timestamp = base.addSecs(50);
    plainUtd.undecryptable = true;
    m_client->mirror = { first, reply, second, plainUtd };
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(m_model->rowCount(), 4);

    const auto awaiting = [this](int row) {
        return m_model->data(m_model->index(row),
                             TimelineModel::ThreadReplyAwaitingKeysRole).toBool();
    };
    QVERIFY(awaiting(1));
    QVERIFY(!awaiting(0));
    QVERIFY(!awaiting(3));
    QCOMPARE(m_model->data(m_model->index(1), TimelineModel::ThreadRootIdRole)
                 .toString(), QStringLiteral("$root"));
    QVERIFY(m_model->data(m_model->index(2),
                          TimelineModel::ContinuesSenderGroupRole).toBool());
    QVERIFY(m_model->data(m_model->index(1), TimelineModel::ReadReceiptsRole)
                .toList().isEmpty());
    QCOMPARE(m_model->data(m_model->index(0), TimelineModel::ReadReceiptsRole)
                 .toList().size(), 1);

    openThreadModel();
    Q_EMIT m_client->timelineReset(MatrixClient::threadTimelineId(
        kRoom, QStringLiteral("$root")));
    QCOMPARE(m_model->rowCount(), 4);
    QVERIFY(!awaiting(1));
}

void TimelineModelDiffTest::mediaAndPaginationPreserveSenderGrouping()
{
    const QDateTime base = QDateTime::fromMSecsSinceEpoch(1700000000000);
    auto image = makeEvent(QStringLiteral("$image"), QStringLiteral("cat.gif"));
    image.type = TimelineEvent::Image;
    image.timestamp = base.addSecs(30);
    m_client->mirror = { image };
    Q_EMIT m_client->timelineReset(kRoom);

    auto older = makeEvent(QStringLiteral("$older"), QStringLiteral("older"));
    older.timestamp = base;
    m_client->mirror.prepend(older);
    Q_EMIT m_client->eventsPrepended(kRoom, QList<TimelineEvent>{ older });
    QVERIFY(m_model->data(m_model->index(1), TimelineModel::ContinuesSenderGroupRole).toBool());
    QVERIFY(m_model->data(m_model->index(1), TimelineModel::EndsSenderGroupRole).toBool());

    auto remoteEcho = image;
    remoteEcho.eventId = QStringLiteral("$remote-image");
    remoteEcho.isLocalEcho = false;
    m_client->mirror[1] = remoteEcho;
    Q_EMIT m_client->eventReplaced(kRoom, QStringLiteral("$image"), remoteEcho);
    QVERIFY(m_model->data(m_model->index(1), TimelineModel::ContinuesSenderGroupRole).toBool());
}

void TimelineModelDiffTest::groupingRefreshCoalescesAcrossPrependBurst()
{
    const QDateTime base = QDateTime::fromMSecsSinceEpoch(1700000000000);
    auto isGroupingChange = [](const QList<QVariant> &args) {
        const auto roles = args.at(2).value<QList<int>>();
        return roles.contains(TimelineModel::BeginsSenderGroupRole);
    };
    QSignalSpy changed(m_model, &QAbstractItemModel::dataChanged);
    auto countGrouping = [&] {
        int n = 0;
        for (const auto &sig : changed)
            if (isGroupingChange(sig))
                ++n;
        return n;
    };

    const int kPage = 12;
    for (int i = kPage - 1; i >= 0; --i) {
        auto older = makeEvent(QStringLiteral("$old%1").arg(i),
                               QStringLiteral("o%1").arg(i));
        older.timestamp = base.addSecs(-60 * (kPage - i));
        m_client->mirror.prepend(older);
        Q_EMIT m_client->eventsPrepended(kRoom, QList<TimelineEvent>{ older });
    }
    QCOMPARE(m_model->rowCount(), 2 + kPage);

    QCOMPARE(m_model->data(m_model->index(0), TimelineModel::EventIdRole)
                 .toString(),
             QStringLiteral("$old0"));

    QVERIFY(countGrouping() > 0);
    const int rows = m_model->rowCount();
    for (const auto &sig : changed) {
        if (!isGroupingChange(sig))
            continue;
        const int first = sig.at(0).toModelIndex().row();
        const int last = sig.at(1).toModelIndex().row();
        QVERIFY(first >= 0);
        QVERIFY(last < rows);
        QVERIFY2(last - first + 1 <= 4,
                 "grouping refresh must stay local to its boundary");
    }

    changed.clear();
    auto live = makeEvent(QStringLiteral("$live"), QStringLiteral("live"));
    live.timestamp = base.addSecs(120);
    m_client->mirror.append(live);
    Q_EMIT m_client->eventAppended(kRoom, live);
    QVERIFY(countGrouping() > 0);
    for (const auto &sig : changed) {
        if (!isGroupingChange(sig))
            continue;
        const int first = sig.at(0).toModelIndex().row();
        const int last = sig.at(1).toModelIndex().row();
        QVERIFY2(last - first + 1 <= 4,
                 "grouping refresh must stay local to its boundary");
    }
}

void TimelineModelDiffTest::memberProfileUpdateEmitsIdentityRoles()
{
    m_client->mirror[0].senderDisplayName.clear();
    m_client->mirror[0].senderAvatarUrl.clear();
    Q_EMIT m_client->timelineReset(kRoom);
    m_client->displayNames.insert(QStringLiteral("@alice:example.org"),
                                  QStringLiteral("Alice Updated"));
    m_client->avatarMxc.insert(QStringLiteral("@alice:example.org"),
                               QStringLiteral("mxc://example.org/new-avatar"));
    QSignalSpy changed(m_model, &QAbstractItemModel::dataChanged);
    Q_EMIT m_client->membersChanged(kRoom);
    QCOMPARE(changed.count(), 1);
    const QList<int> roles = changed.first().at(2).value<QList<int>>();
    QVERIFY(roles.contains(TimelineModel::SenderDisplayNameRole));
    QVERIFY(roles.contains(TimelineModel::SenderInitialsRole));
    QVERIFY(roles.contains(TimelineModel::SenderAvatarMxcRole));
    QVERIFY(!roles.contains(TimelineModel::FormattedBodyRole));
    QVERIFY(!roles.contains(TimelineModel::MessageSegmentsRole));
    QVERIFY(roles.contains(TimelineModel::ReplyToSenderRole));
    QVERIFY(roles.contains(TimelineModel::ThreadLatestSenderDisplayNameRole));
    QCOMPARE(m_model->data(m_model->index(0), TimelineModel::SenderInitialsRole).toString(),
             QStringLiteral("AU"));
    QCOMPARE(m_model->data(m_model->index(0), TimelineModel::SenderAvatarMxcRole).toString(),
             QStringLiteral("mxc://example.org/new-avatar"));
}

void TimelineModelDiffTest::aQuoteWithNoEmbeddedDetailsIsReadFromTheLoadedTarget()
{
    auto target = makeEvent(QStringLiteral("$target"), QStringLiteral("the original"));
    target.sender = QStringLiteral("@bob:example.org");
    auto reply = makeEvent(QStringLiteral("$reply"), QStringLiteral("answer"));
    reply.replyToEventId = target.eventId;
    m_client->mirror = { reply };
    Q_EMIT m_client->timelineReset(kRoom);
    const auto role = [&](const QString &id, int r) {
        for (int i = 0; i < m_model->rowCount(); ++i) {
            if (m_model->eventIdAt(i) == id)
                return m_model->data(m_model->index(i), r);
        }
        return QVariant();
    };
    QVERIFY(role(reply.eventId, TimelineModel::ReplyToPreviewRole).toString().isEmpty());

    QSignalSpy changed(m_model, &QAbstractItemModel::dataChanged);
    m_client->mirror = { target, reply };
    Q_EMIT m_client->eventInsertedAt(kRoom, 0, target);
    bool quoteRefreshed = false;
    for (const auto &args : changed) {
        const QModelIndex first = args.at(0).value<QModelIndex>();
        if (m_model->eventIdAt(first.row()) == reply.eventId
            && args.at(2).value<QList<int>>().contains(
                TimelineModel::ReplyToPreviewRole))
            quoteRefreshed = true;
    }
    QVERIFY2(quoteRefreshed, "the quote was not re-read when its target arrived");
    QCOMPARE(role(reply.eventId, TimelineModel::ReplyToPreviewRole).toString(),
             QStringLiteral("the original"));
    QCOMPARE(role(reply.eventId, TimelineModel::ReplyToSenderIdRole).toString(),
             QStringLiteral("@bob:example.org"));

    auto own = makeEvent(QStringLiteral("$own"), QStringLiteral("x"));
    own.replyToEventId = target.eventId;
    own.replyToPreview = QStringLiteral("embedded wins");
    own.replyToSender = QStringLiteral("carol");
    m_client->mirror = { target, reply, own };
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(role(own.eventId, TimelineModel::ReplyToPreviewRole).toString(),
             QStringLiteral("embedded wins"));
}

void TimelineModelDiffTest::aReplyToMyMessageIsFlaggedEvenWhenDetailsArriveLate()
{
    const QString me = QStringLiteral("@me:example.org");
    auto reply = makeEvent(QStringLiteral("$reply"), QStringLiteral("answer"));
    reply.replyToEventId = QStringLiteral("$mine");
    m_client->mirror = { reply };
    Q_EMIT m_client->timelineReset(kRoom);
    const auto flagged = [this] {
        for (int i = 0; i < m_model->rowCount(); ++i) {
            if (m_model->eventIdAt(i) == QStringLiteral("$reply"))
                return m_model->data(m_model->index(i),
                                     TimelineModel::ReplyToMeRole).toBool();
        }
        return false;
    };
    QVERIFY2(!flagged(), "an unresolved reply target must not read as mine");

    auto target = makeEvent(QStringLiteral("$mine"), QStringLiteral("original"));
    target.sender = me;
    QSignalSpy changed(m_model, &QAbstractItemModel::dataChanged);
    m_client->mirror = { target, reply };
    Q_EMIT m_client->eventInsertedAt(kRoom, 0, target);
    bool repainted = false;
    for (const auto &args : std::as_const(changed)) {
        if (args.at(0).value<QModelIndex>().row() == 1
            && args.at(2).value<QList<int>>().contains(
                TimelineModel::ReplyToMeRole))
            repainted = true;
    }
    QVERIFY2(repainted, "the reply row was not told its target is mine");
    QVERIFY2(flagged(), "a loaded target from me must flag the reply");

    auto detailed = reply;
    detailed.replyToSenderId = me;
    detailed.replyToSender = me;
    m_client->mirror = { target, detailed };
    Q_EMIT m_client->eventChangedAt(kRoom, 1, detailed);
    QVERIFY(flagged());

    auto other = detailed;
    other.replyToSenderId = QStringLiteral("@bob:example.org");
    other.replyToSender = QStringLiteral("@bob:example.org");
    m_client->mirror = { target, other };
    Q_EMIT m_client->eventChangedAt(kRoom, 1, other);
    QVERIFY2(!flagged(), "a reply to another sender must not read as mine");
}

void TimelineModelDiffTest::anEnrichedReplyToMyMessageIsFlaggedWhenTheTargetArrives()
{
    const QString me = QStringLiteral("@me:example.org");
    auto reply = makeEvent(QStringLiteral("$reply"), QStringLiteral("answer"));
    reply.replyToEventId = QStringLiteral("$mine");
    // Enriched-style quote: sender and preview already populated, sender id not.
    reply.replyToSender = QStringLiteral("Me");
    reply.replyToPreview = QStringLiteral("original");
    m_client->mirror = { reply };
    Q_EMIT m_client->timelineReset(kRoom);
    const auto flagged = [this] {
        for (int i = 0; i < m_model->rowCount(); ++i) {
            if (m_model->eventIdAt(i) == QStringLiteral("$reply"))
                return m_model->data(m_model->index(i),
                                     TimelineModel::ReplyToMeRole).toBool();
        }
        return false;
    };
    QVERIFY2(!flagged(), "an unresolved reply target must not read as mine");

    auto target = makeEvent(QStringLiteral("$mine"), QStringLiteral("original"));
    target.sender = me;
    QSignalSpy changed(m_model, &QAbstractItemModel::dataChanged);
    m_client->mirror = { target, reply };
    Q_EMIT m_client->eventInsertedAt(kRoom, 0, target);
    bool repainted = false;
    for (const auto &args : std::as_const(changed)) {
        if (args.at(0).value<QModelIndex>().row() == 1
            && args.at(2).value<QList<int>>().contains(
                TimelineModel::ReplyToMeRole))
            repainted = true;
    }
    QVERIFY2(repainted, "the enriched reply row was not told its target is mine");
    QVERIFY2(flagged(), "a loaded target from me must flag the enriched reply");
}

void TimelineModelDiffTest::aQuoteFollowsItsTargetWhenTheTargetChanges()
{
    auto target = makeEvent(QStringLiteral("$t"), QStringLiteral("first text"));
    auto reply = makeEvent(QStringLiteral("$r"), QStringLiteral("answer"));
    reply.replyToEventId = target.eventId;
    auto own = makeEvent(QStringLiteral("$o"), QStringLiteral("x"));
    own.replyToEventId = target.eventId;
    own.replyToPreview = QStringLiteral("embedded");
    own.replyToMediaKey = QStringLiteral("$cached-image");
    own.replyToKind = QStringLiteral("image");
    m_client->mirror = { target, reply, own };
    Q_EMIT m_client->timelineReset(kRoom);
    const auto rowOf = [&](const QString &id) {
        for (int i = 0; i < m_model->rowCount(); ++i) {
            if (m_model->eventIdAt(i) == id)
                return i;
        }
        return -1;
    };
    const auto preview = [&](const QString &id) {
        return m_model->data(m_model->index(rowOf(id)),
                             TimelineModel::ReplyToPreviewRole).toString();
    };
    QCOMPARE(preview(reply.eventId), QStringLiteral("first text"));

    QSignalSpy changed(m_model, &QAbstractItemModel::dataChanged);
    auto edited = target;
    edited.body = QStringLiteral("edited text");
    m_client->mirror = { edited, reply, own };
    Q_EMIT m_client->eventChangedAt(kRoom, rowOf(target.eventId), edited);
    QCOMPARE(preview(reply.eventId), QStringLiteral("edited text"));
    bool replyReread = false, ownReread = false;
    for (const auto &args : changed) {
        const int row = args.at(0).value<QModelIndex>().row();
        const auto roles = args.at(2).value<QList<int>>();
        if (!roles.contains(TimelineModel::ReplyToPreviewRole))
            continue;
        replyReread |= m_model->eventIdAt(row) == reply.eventId;
        ownReread |= m_model->eventIdAt(row) == own.eventId;
    }
    QVERIFY2(replyReread, "the quote was not re-read when its target changed");
    QVERIFY2(!ownReread, "a reply with embedded details was re-read");
    QCOMPARE(preview(own.eventId), QStringLiteral("embedded"));

    auto gone = edited;
    gone.redacted = true;
    m_client->mirror = { gone, reply, own };
    Q_EMIT m_client->eventChangedAt(kRoom, rowOf(target.eventId), gone);
    QVERIFY(preview(reply.eventId).isEmpty());
    QVERIFY(preview(own.eventId).isEmpty());
    const QModelIndex ownIndex = m_model->index(rowOf(own.eventId));
    QVERIFY(m_model->data(ownIndex, TimelineModel::ReplyToRedactedRole).toBool());
    QVERIFY(m_model->data(ownIndex, TimelineModel::ReplyToMediaKeyRole)
                .toString().isEmpty());
    QVERIFY(m_model->data(ownIndex, TimelineModel::ReplyToKindRole)
                .toString().isEmpty());
}

void TimelineModelDiffTest::aRedactedTargetDropsTheQuoteAndItsCachedExcerpt()
{
    auto target = makeEvent(QStringLiteral("$t"), QStringLiteral("removed words"));
    auto reply = makeEvent(QStringLiteral("$r"), QStringLiteral("answer"));
    reply.replyToEventId = target.eventId;
    reply.replyToPreview = QStringLiteral("embedded copy");
    m_client->mirror = { target, reply };
    Q_EMIT m_client->timelineReset(kRoom);
    const auto rowOf = [&](const QString &id) {
        for (int i = 0; i < m_model->rowCount(); ++i) {
            if (m_model->eventIdAt(i) == id)
                return i;
        }
        return -1;
    };
    QVERIFY(rowOf(target.eventId) >= 0);
    const int replyRow = rowOf(reply.eventId);

    QSignalSpy changed(m_model, &QAbstractItemModel::dataChanged);
    Q_EMIT m_client->eventRedacted(kRoom, target.eventId);

    bool replyReread = false;
    for (const auto &args : changed) {
        if (args.at(0).value<QModelIndex>().row() != replyRow)
            continue;
        if (args.at(2).value<QList<int>>().contains(
                TimelineModel::ReplyToPreviewRole))
            replyReread = true;
    }
    QVERIFY2(replyReread, "the quote was not re-read when its target was "
                          "redacted");
    QVERIFY(m_model->data(m_model->index(replyRow),
                          TimelineModel::ReplyToPreviewRole).toString().isEmpty());
    QVERIFY(m_model->data(m_model->index(replyRow),
                          TimelineModel::ReplyToRedactedRole).toBool());
}

void TimelineModelDiffTest::aQuoteOfASpoilerShowsNoThumbnail()
{
    auto target = makeEvent(QStringLiteral("$pic"), QStringLiteral("pic.png"));
    target.type = TimelineEvent::Image;
    target.mediaKey = target.eventId;
    target.mediaSpoiler = true;
    target.mediaSpoilerReason = QStringLiteral("ending");
    auto reply = makeEvent(QStringLiteral("$re"), QStringLiteral("wow"));
    reply.replyToEventId = target.eventId;
    reply.replyToMediaKey = target.eventId;
    reply.replyToKind = QStringLiteral("image");
    m_client->mirror = { target, reply };
    Q_EMIT m_client->timelineReset(kRoom);
    const auto role = [&](const QString &id, int r) {
        for (int i = 0; i < m_model->rowCount(); ++i) {
            if (m_model->eventIdAt(i) == id)
                return m_model->data(m_model->index(i), r);
        }
        return QVariant();
    };
    QVERIFY(role(target.eventId, TimelineModel::MediaSpoilerRole).toBool());
    QCOMPARE(role(target.eventId, TimelineModel::MediaSpoilerReasonRole).toString(),
             QStringLiteral("ending"));
    QVERIFY(role(reply.eventId, TimelineModel::ReplyToMediaKeyRole).toString().isEmpty());

    auto plain = target;
    plain.mediaSpoiler = false;
    m_client->mirror = { plain, reply };
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(role(reply.eventId, TimelineModel::ReplyToMediaKeyRole).toString(),
             target.eventId);

    reply.replyToPreview = QStringLiteral("embedded");
    reply.replyToSender = QStringLiteral("bob");
    m_client->mirror = { reply };
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(role(reply.eventId, TimelineModel::ReplyToMediaKeyRole).toString(),
             target.eventId);
    QSignalSpy changed(m_model, &QAbstractItemModel::dataChanged);
    m_client->mirror = { target, reply };
    Q_EMIT m_client->eventInsertedAt(kRoom, 0, target);
    bool thumbReread = false;
    for (const auto &args : changed) {
        const QModelIndex first = args.at(0).value<QModelIndex>();
        if (m_model->eventIdAt(first.row()) == reply.eventId
            && args.at(2).value<QList<int>>().contains(
                TimelineModel::ReplyToMediaKeyRole))
            thumbReread = true;
    }
    QVERIFY2(thumbReread, "an embedded quote kept the thumbnail of a spoiler that arrived");
    QVERIFY(role(reply.eventId, TimelineModel::ReplyToMediaKeyRole).toString().isEmpty());
}

void TimelineModelDiffTest::hiddenActivityKeepsSecurityChangesAndTheirDateVisible()
{
    auto date = makeEvent(QStringLiteral("$date"), QString{});
    date.type = TimelineEvent::DateDivider;
    auto join = makeEvent(QStringLiteral("$join"), QStringLiteral("joined"));
    join.type = TimelineEvent::StateChange;
    join.stateKind = QStringLiteral("membership");
    auto grant = makeEvent(QStringLiteral("$grant"), QStringLiteral("Permissions changed"));
    grant.type = TimelineEvent::StateChange;
    grant.stateKind = QStringLiteral("m.room.power_levels");
    m_client->mirror = { date, join, grant };
    Q_EMIT m_client->timelineReset(kRoom);
    m_model->setShowRoomActivity(false);

    const QVariantList entries = m_model->data(m_model->index(1),
        TimelineModel::StateGroupEntriesRole).toList();
    QCOMPARE(entries.size(), 1);
    QCOMPARE(entries.first().toMap().value(QStringLiteral("eventId")).toString(),
             grant.eventId);
    QVERIFY(m_model->data(m_model->index(0),
        TimelineModel::DividerIntroducesVisibleContentRole).toBool());
    QVERIFY(m_model->activityKindVisible(grant.stateKind));
    QVERIFY(!m_model->activityKindVisible(join.stateKind));
}

void TimelineModelDiffTest::pollRelationRowsAreNotVisibleStateEntries()
{
    auto poll = makeEvent(QStringLiteral("$poll"), QStringLiteral("Lunch?"));
    poll.type = TimelineEvent::Poll;
    const auto relation = [](const QString &id, const QString &target) {
        TimelineEvent e = makeEvent(id, QStringLiteral("Unsupported event (%1)").arg(target));
        e.type = TimelineEvent::StateChange;
        e.stateKind = QStringLiteral("hidden_event");
        e.stateTarget = target;
        e.pollRelation = true;
        return e;
    };
    auto other = makeEvent(QStringLiteral("$hangup"),
                           QStringLiteral("Unsupported event (m.call.hangup)"));
    other.type = TimelineEvent::StateChange;
    other.stateKind = QStringLiteral("hidden_event");
    other.stateTarget = QStringLiteral("m.call.hangup");
    auto after = makeEvent(QStringLiteral("$after"), QStringLiteral("after"));
    m_client->mirror = { poll,
                         relation(QStringLiteral("$vote"), QStringLiteral("m.poll.response")),
                         relation(QStringLiteral("$end"),
                                  QStringLiteral("org.matrix.msc3381.poll.end")),
                         other, after };
    Q_EMIT m_client->timelineReset(kRoom);

    const QVariantList entries = m_model->data(m_model->index(1),
        TimelineModel::StateGroupEntriesRole).toList();
    QCOMPARE(entries.size(), 1);
    QCOMPARE(entries.first().toMap().value(QStringLiteral("eventId")).toString(),
             QStringLiteral("$hangup"));
}

void TimelineModelDiffTest::voiceReplyPreviewsKeepCopyTextAsTheFileName()
{
    auto voice = makeEvent(QStringLiteral("$voice"), QStringLiteral("voice-1.ogg"));
    voice.type = TimelineEvent::Audio;
    voice.mediaIsVoice = true;
    auto audio = makeEvent(QStringLiteral("$audio"), QStringLiteral("song.ogg"));
    audio.type = TimelineEvent::Audio;
    auto quote = makeEvent(QStringLiteral("$quote"), QStringLiteral("reply"));
    quote.replyToEventId = voice.eventId;
    quote.replyToPreview = voice.body;
    quote.replyToKind = QStringLiteral("audio");
    m_client->mirror = { voice, audio, quote };
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(m_model->replyPreviewForEvent(voice.eventId), QStringLiteral("Voice message"));
    QCOMPARE(m_model->visibleTextForEvent(voice.eventId), voice.body);
    QCOMPARE(m_model->replyPreviewForEvent(audio.eventId), audio.body);
    QCOMPARE(m_model->replyPreviewForEvent(QStringLiteral("$missing")), QString());
    int row = -1;
    for (int i = 0; i < m_model->rowCount(); ++i) {
        if (m_model->eventIdAt(i) == quote.eventId)
            row = i;
    }
    QVERIFY(row >= 0);
    QCOMPARE(m_model->data(m_model->index(row), TimelineModel::ReplyToPreviewRole).toString(),
             QStringLiteral("Voice message"));

    struct VoiceTranslator : QTranslator {
        QString translate(const char *context, const char *source, const char *,
                          int) const override
        {
            if (QByteArray(context) == "EventPreview"
                && QByteArray(source) == "Voice message")
                return QStringLiteral("Balso žinutė");
            return {};
        }
        bool isEmpty() const override { return false; }
    } translator;
    QVERIFY(QCoreApplication::installTranslator(&translator));
    const auto removeTranslator = qScopeGuard([&] {
        QCoreApplication::removeTranslator(&translator);
    });
    QCOMPARE(m_model->replyPreviewForEvent(voice.eventId), QStringLiteral("Balso žinutė"));
    QCOMPARE(m_model->data(m_model->index(row), TimelineModel::ReplyToPreviewRole).toString(),
             QStringLiteral("Balso žinutė"));
    QCOMPARE(m_model->visibleTextForEvent(voice.eventId), voice.body);
    QCOMPARE(m_model->replyPreviewForEvent(audio.eventId), audio.body);

    voice.redacted = true;
    m_client->mirror = { voice, audio, quote };
    Q_EMIT m_client->timelineReset(kRoom);
    QVERIFY(m_model->replyPreviewForEvent(voice.eventId).isEmpty());
}

void TimelineModelDiffTest::replyPreviewsOfASpoilerConcealIt()
{
    auto spoiler = makeEvent(QStringLiteral("$spoiler"), QStringLiteral("a hidden ending b"));
    spoiler.formattedBody = QStringLiteral("a <span data-mx-spoiler>hidden ending</span> b");
    auto loaded = makeEvent(QStringLiteral("$loaded"), QStringLiteral("reply"));
    loaded.replyToEventId = spoiler.eventId;
    auto embedded = makeEvent(QStringLiteral("$embedded"), QStringLiteral("reply"));
    embedded.replyToEventId = spoiler.eventId;
    embedded.replyToPreview = spoiler.body;
    m_client->mirror = { spoiler, loaded, embedded };
    Q_EMIT m_client->timelineReset(kRoom);

    const QString concealed = QStringLiteral("a \u2588\u2588\u2588\u2588\u2588 b");
    QCOMPARE(m_model->replyPreviewForEvent(spoiler.eventId), concealed);
    for (const QString &id : { loaded.eventId, embedded.eventId }) {
        int row = -1;
        for (int i = 0; i < m_model->rowCount(); ++i) {
            if (m_model->eventIdAt(i) == id)
                row = i;
        }
        QVERIFY(row >= 0);
        QCOMPARE(m_model->data(m_model->index(row), TimelineModel::ReplyToPreviewRole).toString(),
                 concealed);
    }
}

void TimelineModelDiffTest::replyToSenderResolvesDisplayNameWithLocalpartFallback()
{
    auto reply = makeEvent(QStringLiteral("$reply"), QStringLiteral("hi"));
    reply.replyToEventId = QStringLiteral("$orig");
    reply.replyToSender = QStringLiteral("@maya:example.org");
    m_client->mirror = { reply };
    Q_EMIT m_client->timelineReset(kRoom);

    QCOMPARE(m_model->data(m_model->index(0),
                           TimelineModel::ReplyToSenderRole).toString(),
             QStringLiteral("maya"));

    m_client->displayNames.insert(QStringLiteral("@maya:example.org"),
                                  QStringLiteral("Maya Chen"));
    Q_EMIT m_client->membersChanged(kRoom);
    QCOMPARE(m_model->data(m_model->index(0),
                           TimelineModel::ReplyToSenderRole).toString(),
             QStringLiteral("Maya Chen"));

    auto root = makeEvent(QStringLiteral("$root"), QStringLiteral("topic"));
    root.isThreadRoot = true;
    root.threadLatestSender = QStringLiteral("@maya:example.org");
    m_client->mirror = { root };
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(m_model->data(m_model->index(0),
                           TimelineModel::ThreadLatestSenderDisplayNameRole)
                 .toString(),
             QStringLiteral("Maya Chen"));
    m_client->mirror[0].threadLatestSenderDisplayName =
        QStringLiteral("Maya (SDK)");
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(m_model->data(m_model->index(0),
                           TimelineModel::ThreadLatestSenderDisplayNameRole)
                 .toString(),
             QStringLiteral("Maya Chen"));
    m_client->displayNames.remove(QStringLiteral("@maya:example.org"));
    QCOMPARE(m_model->data(m_model->index(0),
                           TimelineModel::ThreadLatestSenderDisplayNameRole)
                 .toString(),
             QStringLiteral("Maya (SDK)"));
}

void TimelineModelDiffTest::aReplyQuoteAsksTheGlobalProfileWhenTheMemberCacheHasNothing()
{
    auto *profiles = new UserProfileResolver(m_model);
    profiles->setClient(m_client);
    m_model->setProfileResolver(profiles);
    const QString dave = QStringLiteral("@dave:example.org");
    auto reply = makeEvent(QStringLiteral("$reply"), QStringLiteral("answer"));
    reply.replyToEventId = QStringLiteral("$orig");
    reply.replyToSenderId = dave;
    reply.replyToSender = dave;
    m_client->mirror = { reply };
    Q_EMIT m_client->timelineReset(kRoom);
    const QModelIndex idx = m_model->index(0);
    QCOMPARE(m_model->data(idx, TimelineModel::ReplyToSenderRole).toString(),
             QStringLiteral("dave"));
    QCOMPARE(m_client->profileFetches, QStringList{ dave });

    QSignalSpy changed(m_model, &QAbstractItemModel::dataChanged);
    Q_EMIT m_client->userProfileFinished(1, true, dave,
                                         QStringLiteral("Dave D."),
                                         QStringLiteral("mxc://example.org/dave"),
                                         QString());
    bool repainted = false;
    for (const auto &args : std::as_const(changed)) {
        if (args.at(0).toModelIndex().row() == idx.row()
            && args.at(2).value<QList<int>>().contains(
                TimelineModel::ReplyToSenderRole))
            repainted = true;
    }
    QVERIFY2(repainted, "the reply quote was not told its sender resolved");
    QCOMPARE(m_model->data(idx, TimelineModel::ReplyToSenderRole).toString(),
             QStringLiteral("Dave D."));
    m_model->setProfileResolver(nullptr);
}

void TimelineModelDiffTest::aLoadedReplyTargetsQuoteAsksTheGlobalProfileToo()
{
    auto *profiles = new UserProfileResolver(m_model);
    profiles->setClient(m_client);
    m_model->setProfileResolver(profiles);
    const QString dave = QStringLiteral("@dave:example.org");
    auto target = makeEvent(QStringLiteral("$target"),
                            QStringLiteral("the original"));
    target.sender = dave;
    auto reply = makeEvent(QStringLiteral("$reply"), QStringLiteral("answer"));
    reply.replyToEventId = target.eventId;
    m_client->mirror = { target, reply };
    Q_EMIT m_client->timelineReset(kRoom);
    const QModelIndex idx = m_model->index(1);
    QCOMPARE(m_model->data(idx, TimelineModel::ReplyToSenderRole).toString(),
             QStringLiteral("dave"));
    QCOMPARE(m_client->profileFetches, QStringList{ dave });

    QSignalSpy changed(m_model, &QAbstractItemModel::dataChanged);
    Q_EMIT m_client->userProfileFinished(1, true, dave,
                                         QStringLiteral("Dave D."), QString(),
                                         QString());
    bool repainted = false;
    for (const auto &args : std::as_const(changed)) {
        if (args.at(0).toModelIndex().row() == idx.row()
            && args.at(2).value<QList<int>>().contains(
                TimelineModel::ReplyToSenderRole))
            repainted = true;
    }
    QVERIFY2(repainted, "the reply quote was not told its target resolved");
    QCOMPARE(m_model->data(idx, TimelineModel::ReplyToSenderRole).toString(),
             QStringLiteral("Dave D."));
    m_model->setProfileResolver(nullptr);
}

void TimelineModelDiffTest::aThreadSummaryAsksTheGlobalProfileWhenTheMemberCacheHasNothing()
{
    auto *profiles = new UserProfileResolver(m_model);
    profiles->setClient(m_client);
    m_model->setProfileResolver(profiles);
    const QString dave = QStringLiteral("@dave:example.org");
    auto root = makeEvent(QStringLiteral("$root"), QStringLiteral("topic"));
    root.isThreadRoot = true;
    root.threadLatestSender = dave;
    root.threadLatestSenderDisplayName = dave;
    m_client->mirror = { root };
    Q_EMIT m_client->timelineReset(kRoom);
    const QModelIndex idx = m_model->index(0);
    QCOMPARE(m_model->data(idx, TimelineModel::ThreadLatestSenderDisplayNameRole)
                 .toString(),
             QStringLiteral("dave"));
    QCOMPARE(m_client->profileFetches, QStringList{ dave });

    QSignalSpy changed(m_model, &QAbstractItemModel::dataChanged);
    Q_EMIT m_client->userProfileFinished(1, true, dave,
                                         QStringLiteral("Dave D."), QString(),
                                         QString());
    bool repainted = false;
    for (const auto &args : std::as_const(changed)) {
        if (args.at(0).toModelIndex().row() == idx.row()
            && args.at(2).value<QList<int>>().contains(
                TimelineModel::ThreadLatestSenderDisplayNameRole))
            repainted = true;
    }
    QVERIFY2(repainted, "the thread summary was not told its sender resolved");
    QCOMPARE(m_model->data(idx, TimelineModel::ThreadLatestSenderDisplayNameRole)
                 .toString(),
             QStringLiteral("Dave D."));
    m_model->setProfileResolver(nullptr);
}

void TimelineModelDiffTest::aMentionPillInACodeBlockMessageAsksTheGlobalProfile()
{
    auto *profiles = new UserProfileResolver(m_model);
    profiles->setClient(m_client);
    m_model->setProfileResolver(profiles);
    const QString dave = QStringLiteral("@dave:example.org");
    auto message = makeEvent(QStringLiteral("$code"), QStringLiteral("hi"));
    message.formattedBody = QStringLiteral(
        "<p><a href=\"https://matrix.to/#/@dave:example.org\">@dave</a></p>"
        "<pre><code>fn main() {}</code></pre>");
    m_client->mirror = { message };
    Q_EMIT m_client->timelineReset(kRoom);
    const QModelIndex idx = m_model->index(0);
    const auto richText = [this, idx]() {
        return m_model->data(idx, TimelineModel::MessageSegmentsRole)
            .toList()
            .first()
            .toMap()
            .value(QStringLiteral("text"))
            .toString();
    };
    QVERIFY2(richText().contains(QStringLiteral("@dave")),
             qPrintable(richText()));
    QCOMPARE(m_client->profileFetches, QStringList{ dave });

    QSignalSpy changed(m_model, &QAbstractItemModel::dataChanged);
    Q_EMIT m_client->userProfileFinished(1, true, dave,
                                         QStringLiteral("Dave D."), QString(),
                                         QString());
    bool repainted = false;
    for (const auto &args : std::as_const(changed)) {
        if (args.at(0).toModelIndex().row() == idx.row()
            && args.at(2).value<QList<int>>().contains(
                TimelineModel::MessageSegmentsRole))
            repainted = true;
    }
    QVERIFY2(repainted, "the code-block pill row was not told it resolved");
    QVERIFY2(richText().contains(QStringLiteral("@Dave D.")),
             qPrintable(richText()));
    m_model->setProfileResolver(nullptr);
}

void TimelineModelDiffTest::clientSwitchDoesNotLeakSenderProfile()
{
    m_client->mirror[0].senderDisplayName = QStringLiteral("Alice Account A");
    m_client->mirror[0].senderAvatarUrl = QStringLiteral("mxc://a/avatar");
    Q_EMIT m_client->timelineReset(kRoom);

    FakeClient other;
    auto otherEvent = makeEvent(QStringLiteral("$other"), QStringLiteral("other"));
    otherEvent.sender = QStringLiteral("@mallory:other.org");
    otherEvent.senderDisplayName = QStringLiteral("Mallory Account B");
    otherEvent.senderAvatarUrl = QStringLiteral("mxc://b/avatar");
    other.mirror = { otherEvent };
    m_model->setClient(&other);
    QCOMPARE(m_model->data(m_model->index(0), TimelineModel::SenderDisplayNameRole).toString(),
             QStringLiteral("Mallory Account B"));
    QCOMPARE(m_model->data(m_model->index(0), TimelineModel::SenderAvatarMxcRole).toString(),
             QStringLiteral("mxc://b/avatar"));
    m_model->setClient(nullptr);
}

void TimelineModelDiffTest::messageActionsUseStableIdentityAndSafeMetadata()
{
    auto own = makeEvent(QStringLiteral("$own:example.org"),
                         QStringLiteral("visible text"));
    own.sender = QStringLiteral("@me:example.org");
    own.edited = true;
    own.isEncrypted = true;
    own.isDecrypted = true;
    own.replyToEventId = QStringLiteral("$target:example.org");
    m_client->mirror = { own };
    Q_EMIT m_client->loginSucceeded(QStringLiteral("@me:example.org"));
    Q_EMIT m_client->timelineReset(kRoom);

    QCOMPARE(m_model->visibleTextForEvent(own.eventId),
             QStringLiteral("visible text"));
    const QString link = m_model->messagePermalink(own.eventId);
    QCOMPARE(link, QStringLiteral(
        "https://matrix.to/#/!room:example.org/$own:example.org"
        "?via=example.org"));
    QVERIFY(!link.contains(QStringLiteral("token"), Qt::CaseInsensitive));
    QVERIFY(m_model->canEditEvent(own.eventId));
    QVERIFY(m_model->canRedactEvent(own.eventId));

    const QVariantMap details = m_model->messageDetails(own.eventId);
    QCOMPARE(details.value(QStringLiteral("eventId")).toString(), own.eventId);
    QCOMPARE(details.value(QStringLiteral("roomId")).toString(), kRoom);
    QCOMPARE(details.value(QStringLiteral("senderId")).toString(), own.sender);
    QCOMPARE(details.value(QStringLiteral("encryption")).toString(),
             QStringLiteral("Encrypted"));
    QCOMPARE(details.value(QStringLiteral("decryption")).toString(),
             QStringLiteral("Decrypted"));
    QCOMPARE(details.value(QStringLiteral("replyTargetId")).toString(),
             own.replyToEventId);
    QVERIFY(!details.contains(QStringLiteral("body")));
    QVERIFY(!details.contains(QStringLiteral("mediaUrl")));
    QVERIFY(!details.contains(QStringLiteral("rawJson")));
}

void TimelineModelDiffTest::messagePermalinkUsesTheRoomRosterServers()
{
    auto own = makeEvent(QStringLiteral("$own:example.org"),
                         QStringLiteral("visible text"));
    m_client->mirror = { own };
    Q_EMIT m_client->timelineReset(kRoom);
    RoomInfo roster;
    roster.id = kRoom;
    roster.viaServers = { QStringLiteral("example.org"),
                          QStringLiteral("chat.example"),
                          QStringLiteral("other.example") };
    roster.viaServersKnown = true;
    m_client->roomInfos.insert(kRoom, roster);
    QCOMPARE(m_model->messagePermalink(own.eventId),
             QStringLiteral("https://matrix.to/#/!room:example.org"
                            "/$own:example.org?via=example.org"
                            "&via=chat.example&via=other.example"));
}

void TimelineModelDiffTest::messageDetailValuesGoThroughTheTranslator()
{
    struct Stub : QTranslator {
        QString translate(const char *ctx, const char *src, const char *,
                          int) const override
        {
            if (QByteArray(ctx) != "TimelineModel")
                return {};
            return QStringLiteral("[xx]") + QString::fromUtf8(src);
        }
        bool isEmpty() const override { return false; }
    } stub;
    QCoreApplication::installTranslator(&stub);
    QScopeGuard removeStub([&] { QCoreApplication::removeTranslator(&stub); });

    auto own = makeEvent(QStringLiteral("$tr:example.org"),
                         QStringLiteral("translated"));
    own.sender = QStringLiteral("@me:example.org");
    own.isEncrypted = true;
    own.isDecrypted = true;
    m_client->mirror = { own };
    Q_EMIT m_client->loginSucceeded(QStringLiteral("@me:example.org"));
    Q_EMIT m_client->timelineReset(kRoom);

    const QVariantMap details = m_model->messageDetails(own.eventId);
    QCOMPARE(details.value(QStringLiteral("delivery")).toString(),
             QStringLiteral("[xx]Sent"));
    QCOMPARE(details.value(QStringLiteral("encryption")).toString(),
             QStringLiteral("[xx]Encrypted"));
    QCOMPARE(details.value(QStringLiteral("decryption")).toString(),
             QStringLiteral("[xx]Decrypted"));
    QVERIFY(!details.value(QStringLiteral("eventType")).toString()
                 .startsWith(QStringLiteral("[xx]")));
    QCOMPARE(details.value(QStringLiteral("eventId")).toString(), own.eventId);
}

void TimelineModelDiffTest::staleAndInapplicableMessageActionsAreRejected()
{
    auto remote = makeEvent(QStringLiteral("$remote:example.org"),
                            QStringLiteral("remote"));
    auto activity = makeEvent(QStringLiteral("$state:example.org"),
                              QStringLiteral("joined"));
    activity.type = TimelineEvent::StateChange;
    auto redacted = makeEvent(QStringLiteral("$redacted:example.org"),
                              QStringLiteral("must not copy"));
    redacted.sender = QStringLiteral("@me:example.org");
    redacted.redacted = true;
    m_client->mirror = { remote, activity, redacted };
    Q_EMIT m_client->loginSucceeded(QStringLiteral("@me:example.org"));
    Q_EMIT m_client->timelineReset(kRoom);

    QVERIFY(!m_model->canEditEvent(remote.eventId));
    QVERIFY(!m_model->canRedactEvent(remote.eventId));
    QVERIFY(m_model->messageDetails(activity.eventId).isEmpty());
    QVERIFY(m_model->visibleTextForEvent(activity.eventId).isEmpty());
    QVERIFY(m_model->visibleTextForEvent(redacted.eventId).isEmpty());
    QVERIFY(!m_model->canRedactEvent(redacted.eventId));
    QVERIFY(m_model->messageDetails(QStringLiteral("$stale")).isEmpty());
    QVERIFY(m_model->messagePermalink(QStringLiteral("$stale")).isEmpty());
}

void TimelineModelDiffTest::moderatorsMayRemoveOthersMessagesButNeverEditThem()
{
    auto remote = makeEvent(QStringLiteral("$remote:example.org"),
                            QStringLiteral("remote"));
    auto activity = makeEvent(QStringLiteral("$state:example.org"),
                              QStringLiteral("joined"));
    activity.type = TimelineEvent::StateChange;
    auto gone = makeEvent(QStringLiteral("$gone:example.org"),
                          QStringLiteral("already removed"));
    gone.redacted = true;
    m_client->mirror = { remote, activity, gone };
    Q_EMIT m_client->loginSucceeded(QStringLiteral("@me:example.org"));
    Q_EMIT m_client->timelineReset(kRoom);

    QVERIFY(!m_model->canRedactEvent(remote.eventId));
    QVERIFY(!m_model->canRedactEvent(remote.eventId, false));
    QVERIFY(m_model->canRedactEvent(remote.eventId, true));
    QVERIFY(!m_model->canRedactEvent(activity.eventId, true));
    QVERIFY(!m_model->canRedactEvent(gone.eventId, true));
    QVERIFY(!m_model->canRedactEvent(QStringLiteral("$stale"), true));
    QVERIFY(!m_model->canEditEvent(remote.eventId));
}

void TimelineModelDiffTest::anUndecryptableOwnMessageCannotBeEdited()
{
    auto own = makeEvent(QStringLiteral("$utd:example.org"),
                         QStringLiteral("[unable to decrypt yet]"));
    own.sender = QStringLiteral("@me:example.org");
    own.isEncrypted = true;
    own.undecryptable = true;
    auto readable = makeEvent(QStringLiteral("$ok:example.org"),
                              QStringLiteral("hello"));
    readable.sender = QStringLiteral("@me:example.org");
    m_client->mirror = { own, readable };
    Q_EMIT m_client->loginSucceeded(QStringLiteral("@me:example.org"));
    Q_EMIT m_client->timelineReset(kRoom);

    QVERIFY(m_model->canEditEvent(readable.eventId));
    QVERIFY(!m_model->canEditEvent(own.eventId));
    QVERIFY(m_model->canRedactEvent(own.eventId));
}

void TimelineModelDiffTest::theWaveformRoleCarriesTheRawBuckets()
{
    auto voice = makeEvent(QStringLiteral("$voice:example.org"),
                           QStringLiteral("voice.ogg"));
    voice.type = TimelineEvent::Audio;
    voice.mediaIsVoice = true;
    voice.mediaWaveform = { 0, 50, 100 };
    m_client->mirror = { voice };
    Q_EMIT m_client->timelineReset(kRoom);

    const QVariantList wf =
        m_model->data(m_model->index(0), TimelineModel::MediaWaveformRole)
            .toList();
    QCOMPARE(wf.size(), 3);
    QCOMPARE(wf.at(0).toDouble(), 0.0);
    QCOMPARE(wf.at(1).toDouble(), 50.0);
    QCOMPARE(wf.at(2).toDouble(), 100.0);
}

void TimelineModelDiffTest::aSenderNameEqualToTheMxidFallsThroughToARealName()
{
    auto early = makeEvent(QStringLiteral("$early"), QStringLiteral("H bk074 29"));
    early.sender = QStringLiteral("@bk074:localhs.test");
    early.senderDisplayName = early.sender;
    m_client->mirror = { early };
    Q_EMIT m_client->timelineReset(kRoom);

    QCOMPARE(m_model->data(m_model->index(0),
                           TimelineModel::SenderDisplayNameRole).toString(),
             QStringLiteral("bk074"));
    QCOMPARE(m_model->data(m_model->index(0),
                           TimelineModel::SenderInitialsRole).toString(),
             QStringLiteral("B"));

    auto named = makeEvent(QStringLiteral("$named"), QStringLiteral("H bk074 30"));
    named.sender = early.sender;
    named.senderDisplayName = QStringLiteral("Bee Seventy-Four");
    m_client->mirror = { early, named };
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(m_model->data(m_model->index(0),
                           TimelineModel::SenderDisplayNameRole).toString(),
             QStringLiteral("Bee Seventy-Four"));

    m_client->displayNames.insert(early.sender, QStringLiteral("bk074 (member)"));
    Q_EMIT m_client->membersChanged(kRoom);
    QCOMPARE(m_model->data(m_model->index(0),
                           TimelineModel::SenderDisplayNameRole).toString(),
             QStringLiteral("bk074 (member)"));
}

void TimelineModelDiffTest::searchFindsMatchesAndNavigatesWithWrap()
{
    for (const auto &pair : { std::pair<QString, QString>{ "$e2", "hello world" },
                              std::pair<QString, QString>{ "$e3", "m3" } }) {
        auto e = makeEvent(pair.first, pair.second);
        m_client->mirror.append(e);
        Q_EMIT m_client->eventAppended(kRoom, e);
    }
    QSignalSpy spy(m_model, &TimelineModel::searchChanged);

    m_model->beginSearch(QStringLiteral("M"));
    QVERIFY(m_model->searchActive());
    QCOMPARE(m_model->searchResultCount(), 3);
    QCOMPARE(m_model->searchCurrentEventId(), QStringLiteral("$e3"));
    QCOMPARE(m_model->searchCurrentPosition(), 3);

    m_model->searchPrev();
    QCOMPARE(m_model->searchCurrentEventId(), QStringLiteral("$e1"));
    QCOMPARE(m_model->searchCurrentPosition(), 2);

    m_model->searchNext();
    QCOMPARE(m_model->searchCurrentEventId(), QStringLiteral("$e3"));
    m_model->searchNext();
    QCOMPARE(m_model->searchCurrentEventId(), QStringLiteral("$e0"));
    QCOMPARE(m_model->searchCurrentPosition(), 1);

    m_model->updateSearch(QStringLiteral("hello"));
    QCOMPARE(m_model->searchResultCount(), 1);
    QCOMPARE(m_model->searchCurrentEventId(), QStringLiteral("$e2"));
    QVERIFY(spy.count() >= 1);
}

void TimelineModelDiffTest::searchUpdatesOnPaginationInsert()
{
    m_model->beginSearch(QStringLiteral("m1"));
    QCOMPARE(m_model->searchResultCount(), 1);
    const QString selected = m_model->searchCurrentEventId();
    QCOMPARE(selected, QStringLiteral("$e1"));

    auto older = makeEvent(QStringLiteral("$old"), QStringLiteral("m1 older"));
    m_client->mirror.prepend(older);
    Q_EMIT m_client->eventsPrepended(kRoom, { older });

    QCOMPARE(m_model->searchResultCount(), 2);
    QCOMPARE(m_model->searchCurrentEventId(), selected);
}

void TimelineModelDiffTest::searchClearsOnRoomSwitchAndEnd()
{
    m_model->beginSearch(QStringLiteral("m0"));
    QVERIFY(m_model->searchActive());
    QCOMPARE(m_model->searchResultCount(), 1);

    m_model->endSearch();
    QVERIFY(!m_model->searchActive());
    QCOMPARE(m_model->searchResultCount(), 0);
    QVERIFY(m_model->searchQuery().isEmpty());
    QVERIFY(m_model->searchCurrentEventId().isEmpty());

    m_model->beginSearch(QStringLiteral("m0"));
    QVERIFY(m_model->searchActive());
    const QString other = QStringLiteral("!other:example.org");
    m_client->mirror.clear();
    m_model->setRoomId(other);
    QVERIFY(!m_model->searchActive());
    QCOMPARE(m_model->searchResultCount(), 0);
}

void TimelineModelDiffTest::searchSurvivesEditAndExcludesRedacted()
{
    m_model->beginSearch(QStringLiteral("needle"));
    QCOMPARE(m_model->searchResultCount(), 0);

    auto edited = makeEvent(QStringLiteral("$e1"),
                            QStringLiteral("has needle now"));
    edited.edited = true;
    m_client->mirror[1] = edited;
    Q_EMIT m_client->eventChangedAt(kRoom, 1, edited);
    QCOMPARE(m_model->searchResultCount(), 1);
    QCOMPARE(m_model->searchCurrentEventId(), QStringLiteral("$e1"));

    auto redacted = makeEvent(QStringLiteral("$e1"), QString());
    redacted.redacted = true;
    m_client->mirror[1] = redacted;
    Q_EMIT m_client->eventChangedAt(kRoom, 1, redacted);
    QCOMPARE(m_model->searchResultCount(), 0);
}

void TimelineModelDiffTest::threadRoleIndexTracksEveryStructuralMutation()
{
    const QString rootId = QStringLiteral("$root");
    auto root = makeEvent(rootId, QStringLiteral("topic"));
    auto reply = makeEvent(QStringLiteral("$r1"), QStringLiteral("reply one"));
    reply.threadRootId = rootId;
    auto plain = makeEvent(QStringLiteral("$p1"), QStringLiteral("unrelated"));

    m_client->mirror = { root, reply, plain };
    Q_EMIT m_client->timelineReset(kRoom);
    auto isRoot = [this](int row) {
        return m_model->data(m_model->index(row),
                             TimelineModel::IsThreadRootRole).toBool();
    };
    auto replies = [this](int row) {
        return m_model->data(m_model->index(row),
                             TimelineModel::ThreadReplyCountRole).toInt();
    };
    QVERIFY(isRoot(0));
    QCOMPARE(replies(0), 1);
    QVERIFY(!isRoot(2));
    QCOMPARE(replies(2), 0);

    auto reply2 = makeEvent(QStringLiteral("$r2"), QStringLiteral("reply two"));
    reply2.threadRootId = rootId;
    m_client->mirror.append(reply2);
    Q_EMIT m_client->eventAppended(kRoom, reply2);
    QCOMPARE(replies(0), 2);

    auto older = makeEvent(QStringLiteral("$r0"), QStringLiteral("older reply"));
    older.threadRootId = rootId;
    m_client->mirror.prepend(older);
    Q_EMIT m_client->eventsPrepended(kRoom, { older });
    QCOMPARE(replies(1), 3);
    QVERIFY(isRoot(1));

    m_client->mirror.removeAt(0);
    Q_EMIT m_client->eventRemovedAt(kRoom, 0);
    QCOMPARE(replies(0), 2);

    const int plainRow = 2;
    QCOMPARE(m_model->data(m_model->index(plainRow),
                           TimelineModel::EventIdRole).toString(),
             QStringLiteral("$p1"));
    auto revealed = plain;
    revealed.threadRootId = rootId;
    m_client->mirror[plainRow] = revealed;
    Q_EMIT m_client->eventChangedAt(kRoom, plainRow, revealed);
    QCOMPARE(replies(0), 3);
}

void TimelineModelDiffTest::replyIndexIsBuiltFromLoadedReplyTargets()
{
    TimelineEvent target = makeEvent(QStringLiteral("$target"),
                                     QStringLiteral("a question"));
    target.sender = QStringLiteral("@me:example.org");
    TimelineEvent first = makeEvent(QStringLiteral("$r1"),
                                    QStringLiteral("first answer"));
    first.sender = QStringLiteral("@bob:example.org");
    first.replyToEventId = target.eventId;
    TimelineEvent second = makeEvent(QStringLiteral("$r2"),
                                     QStringLiteral("second answer"));
    second.sender = QStringLiteral("@carol:example.org");
    second.replyToEventId = target.eventId;
    TimelineEvent unrelated = makeEvent(QStringLiteral("$u"),
                                        QStringLiteral("not a reply"));
    m_client->mirror = { target, first, second, unrelated };
    m_client->displayNames.insert(QStringLiteral("@bob:example.org"),
                                  QStringLiteral("Bob B"));
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(m_model->rowCount(), 4);

    const int replyRole =
        m_model->roleNames().key(QByteArrayLiteral("repliesCount"), -1);
    QVERIFY2(replyRole >= 0, "the model does not expose repliesCount");
    QCOMPARE(m_model->data(m_model->index(0), replyRole).toInt(), 2);
    QCOMPARE(m_model->data(m_model->index(1), replyRole).toInt(), 0);
    QCOMPARE(m_model->data(m_model->index(3), replyRole).toInt(), 0);

    const QVariantList rows = repliesFor(m_model, target.eventId);
    QCOMPARE(rows.size(), 2);
    const QVariantMap firstRow = rows.at(0).toMap();
    const QVariantMap secondRow = rows.at(1).toMap();
    QCOMPARE(firstRow.value(QStringLiteral("eventId")).toString(),
             QStringLiteral("$r1"));
    QCOMPARE(firstRow.value(QStringLiteral("senderDisplayName")).toString(),
             QStringLiteral("Bob B"));
    QCOMPARE(firstRow.value(QStringLiteral("preview")).toString(),
             QStringLiteral("first answer"));
    QCOMPARE(secondRow.value(QStringLiteral("eventId")).toString(),
             QStringLiteral("$r2"));
    QCOMPARE(secondRow.value(QStringLiteral("preview")).toString(),
             QStringLiteral("second answer"));
    QVERIFY(repliesFor(m_model, QStringLiteral("$missing")).isEmpty());
    QVERIFY(repliesFor(m_model, QString()).isEmpty());
}

void TimelineModelDiffTest::replyIndexUpdatesOnAppendAndRedaction()
{
    TimelineEvent target = makeEvent(QStringLiteral("$target"),
                                     QStringLiteral("a question"));
    target.sender = QStringLiteral("@me:example.org");
    TimelineEvent first = makeEvent(QStringLiteral("$r1"),
                                    QStringLiteral("first answer"));
    first.sender = QStringLiteral("@bob:example.org");
    first.replyToEventId = target.eventId;
    m_client->mirror = { target, first };
    Q_EMIT m_client->timelineReset(kRoom);
    const int replyRole =
        m_model->roleNames().key(QByteArrayLiteral("repliesCount"), -1);
    QVERIFY2(replyRole >= 0, "the model does not expose repliesCount");
    QCOMPARE(m_model->data(m_model->index(0), replyRole).toInt(), 1);

    TimelineEvent second = makeEvent(QStringLiteral("$r2"),
                                     QStringLiteral("second answer"));
    second.sender = QStringLiteral("@carol:example.org");
    second.replyToEventId = target.eventId;
    QSignalSpy changed(m_model, &QAbstractItemModel::dataChanged);
    m_client->mirror.append(second);
    Q_EMIT m_client->eventAppended(kRoom, second);
    QCOMPARE(m_model->data(m_model->index(0), replyRole).toInt(), 2);
    QCOMPARE(repliesFor(m_model, target.eventId).size(), 2);
    bool counted = false;
    for (const auto &args : changed) {
        if (args.at(0).value<QModelIndex>().row() == 0
            && args.at(2).value<QList<int>>().contains(
                   replyRole))
            counted = true;
    }
    QVERIFY2(counted, "the target row must re-read its reply count");

    QSignalSpy redacted(m_model, &QAbstractItemModel::dataChanged);
    Q_EMIT m_client->eventRedacted(kRoom, QStringLiteral("$r1"));
    QCOMPARE(m_model->data(m_model->index(0), replyRole).toInt(), 1);
    const QVariantList rows = repliesFor(m_model, target.eventId);
    QCOMPARE(rows.size(), 1);
    QCOMPARE(rows.at(0).toMap().value(QStringLiteral("eventId")).toString(),
             QStringLiteral("$r2"));
    counted = false;
    for (const auto &args : redacted) {
        if (args.at(0).value<QModelIndex>().row() == 0
            && args.at(2).value<QList<int>>().contains(
                   replyRole))
            counted = true;
    }
    QVERIFY2(counted, "redacting a reply must refresh its target's count");

    Q_EMIT m_client->eventRedacted(kRoom, target.eventId);
    QCOMPARE(m_model->data(m_model->index(0), replyRole).toInt(), 0);
    QVERIFY(repliesFor(m_model, target.eventId).isEmpty());
}

void TimelineModelDiffTest::replyIndexLeavesThreadRepliesOut()
{
    TimelineEvent target = makeEvent(QStringLiteral("$target"),
                                     QStringLiteral("a question"));
    target.sender = QStringLiteral("@me:example.org");
    TimelineEvent threadReply = makeEvent(QStringLiteral("$t1"),
                                          QStringLiteral("thread answer"));
    threadReply.replyToEventId = target.eventId;
    threadReply.threadRootId = QStringLiteral("$root");
    TimelineEvent richReply = makeEvent(QStringLiteral("$r1"),
                                        QStringLiteral("rich answer"));
    richReply.replyToEventId = target.eventId;
    m_client->mirror = { target, threadReply, richReply };
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(m_model->rowCount(), 3);

    const int replyRole =
        m_model->roleNames().key(QByteArrayLiteral("repliesCount"), -1);
    QVERIFY2(replyRole >= 0, "the model does not expose repliesCount");
    QCOMPARE(m_model->data(m_model->index(0), replyRole).toInt(), 1);
    const QVariantList rows = repliesFor(m_model, target.eventId);
    QCOMPARE(rows.size(), 1);
    QCOMPARE(rows.at(0).toMap().value(QStringLiteral("eventId")).toString(),
             QStringLiteral("$r1"));
}

void TimelineModelDiffTest::aChangeThatTouchesNoReplyFieldEmitsNoReplyCount()
{
    TimelineEvent target = makeEvent(QStringLiteral("$a"),
                                     QStringLiteral("target A"));
    target.sender = QStringLiteral("@me:example.org");
    TimelineEvent reply = makeEvent(QStringLiteral("$r"),
                                    QStringLiteral("reply to A"));
    reply.sender = QStringLiteral("@bob:example.org");
    reply.replyToEventId = target.eventId;
    TimelineEvent other = makeEvent(QStringLiteral("$x"),
                                    QStringLiteral("unrelated"));
    TimelineEvent targetB = makeEvent(QStringLiteral("$b"),
                                      QStringLiteral("target B"));
    targetB.sender = QStringLiteral("@me:example.org");
    m_client->mirror = { target, reply, other, targetB };
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(m_model->rowCount(), 4);
    const int replyRole =
        m_model->roleNames().key(QByteArrayLiteral("repliesCount"), -1);
    QVERIFY2(replyRole >= 0, "the model does not expose repliesCount");
    QCOMPARE(m_model->data(m_model->index(0), replyRole).toInt(), 1);

    auto sawReplyCount = [replyRole](const QSignalSpy &spy, int row) {
        for (const auto &args : spy) {
            if (args.at(0).value<QModelIndex>().row() == row
                && args.at(2).value<QList<int>>().contains(replyRole))
                return true;
        }
        return false;
    };

    QSignalSpy untouched(m_model, &QAbstractItemModel::dataChanged);
    TimelineEvent editedOther = other;
    editedOther.body = QStringLiteral("edited body");
    m_client->mirror[2] = editedOther;
    Q_EMIT m_client->eventChangedAt(kRoom, 2, editedOther);
    QVERIFY(!untouched.isEmpty());
    QVERIFY2(!sawReplyCount(untouched, 0),
             "a non-reply edit must not re-emit the target's reply count");

    QSignalSpy moved(m_model, &QAbstractItemModel::dataChanged);
    TimelineEvent movedReply = reply;
    movedReply.replyToEventId = targetB.eventId;
    m_client->mirror[1] = movedReply;
    Q_EMIT m_client->eventChangedAt(kRoom, 1, movedReply);
    QCOMPARE(m_model->data(m_model->index(0), replyRole).toInt(), 0);
    QCOMPARE(m_model->data(m_model->index(3), replyRole).toInt(), 1);
    QVERIFY2(sawReplyCount(moved, 0),
             "target A must re-read its reply count");
    QVERIFY2(sawReplyCount(moved, 3),
             "target B must re-read its reply count");
}

void TimelineModelDiffTest::redactingATargetResignalsItsReplyCount()
{
    TimelineEvent target = makeEvent(QStringLiteral("$a"),
                                     QStringLiteral("target A"));
    target.sender = QStringLiteral("@me:example.org");
    TimelineEvent reply = makeEvent(QStringLiteral("$r"),
                                    QStringLiteral("reply to A"));
    reply.sender = QStringLiteral("@bob:example.org");
    reply.replyToEventId = target.eventId;
    m_client->mirror = { target, reply };
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(m_model->rowCount(), 2);
    const int replyRole =
        m_model->roleNames().key(QByteArrayLiteral("repliesCount"), -1);
    QVERIFY2(replyRole >= 0, "the model does not expose repliesCount");
    QCOMPARE(m_model->data(m_model->index(0), replyRole).toInt(), 1);

    QSignalSpy redacted(m_model, &QAbstractItemModel::dataChanged);
    Q_EMIT m_client->eventRedacted(kRoom, target.eventId);
    bool signalled = false;
    for (const auto &args : redacted) {
        if (args.at(0).value<QModelIndex>().row() == 0
            && args.at(2).value<QList<int>>().contains(replyRole))
            signalled = true;
    }
    QVERIFY2(signalled,
             "redacting a target must re-read its reply count");
    QCOMPARE(m_model->data(m_model->index(0), replyRole).toInt(), 0);
    QVERIFY(repliesFor(m_model, target.eventId).isEmpty());
}

void TimelineModelDiffTest::anInsertedReplyKeepsTheRepliesInTimelineOrder()
{
    TimelineEvent target = makeEvent(QStringLiteral("$a"),
                                     QStringLiteral("target A"));
    target.sender = QStringLiteral("@me:example.org");
    TimelineEvent filler = makeEvent(QStringLiteral("$f"),
                                     QStringLiteral("unrelated"));
    TimelineEvent first = makeEvent(QStringLiteral("$r1"),
                                    QStringLiteral("first reply"));
    first.replyToEventId = target.eventId;
    TimelineEvent last = makeEvent(QStringLiteral("$r2"),
                                   QStringLiteral("last reply"));
    last.replyToEventId = target.eventId;
    m_client->mirror = { target, filler, first, last };
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(m_model->rowCount(), 4);
    QCOMPARE(repliesFor(m_model, target.eventId).size(), 2);

    TimelineEvent middle = makeEvent(QStringLiteral("$rm"),
                                     QStringLiteral("middle reply"));
    middle.replyToEventId = target.eventId;
    m_client->mirror.insert(3, middle);
    Q_EMIT m_client->eventInsertedAt(kRoom, 3, middle);
    QCOMPARE(m_model->rowCount(), 5);
    const QVariantList rows = repliesFor(m_model, target.eventId);
    QCOMPARE(rows.size(), 3);
    QCOMPARE(rows.at(0).toMap().value(QStringLiteral("eventId")).toString(),
             QStringLiteral("$r1"));
    QCOMPARE(rows.at(1).toMap().value(QStringLiteral("eventId")).toString(),
             QStringLiteral("$rm"));
    QCOMPARE(rows.at(2).toMap().value(QStringLiteral("eventId")).toString(),
             QStringLiteral("$r2"));
}

void TimelineModelDiffTest::repliesForEventRequiresItsTargetToBeLoaded()
{
    TimelineEvent target = makeEvent(QStringLiteral("$a"),
                                     QStringLiteral("target A"));
    target.sender = QStringLiteral("@me:example.org");
    TimelineEvent reply = makeEvent(QStringLiteral("$r"),
                                    QStringLiteral("reply to A"));
    reply.replyToEventId = target.eventId;
    m_client->mirror = { target, reply };
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(repliesFor(m_model, target.eventId).size(), 1);

    m_client->mirror.removeAt(0);
    Q_EMIT m_client->eventRemovedAt(kRoom, 0);
    QCOMPARE(m_model->rowCount(), 1);
    QVERIFY(repliesFor(m_model, target.eventId).isEmpty());
}

void TimelineModelDiffTest::messageSegmentsSplitCodeBlocksAndAreComputedOnce()
{
    TimelineEvent e = makeEvent(QStringLiteral("$code"),
                                QStringLiteral("before\nfn main() {}\nafter"));
    e.formattedBody = QStringLiteral(
        "<p>before <a href=\"https://matrix.to/#/@bob:example.org\">Bob</a></p>"
        "<pre><code class=\"language-rust\">fn main() {\n"
        "    println!(\"&lt;hi&gt;\");\n"
        "}</code></pre>"
        "<p>after</p>");
    m_client->mirror = { e };
    m_client->displayNames.insert(QStringLiteral("@bob:example.org"),
                                  QStringLiteral("Bob B"));
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(m_model->rowCount(), 1);

    const QModelIndex idx = m_model->index(0);
    m_client->displayNameLookups = 0;
    const QVariantList segments =
        m_model->data(idx, TimelineModel::MessageSegmentsRole).toList();
    const int firstReadLookups = m_client->displayNameLookups;
    QVERIFY(firstReadLookups > 0);

    QCOMPARE(segments.size(), 3);
    QCOMPARE(segments.at(0).toMap().value(QStringLiteral("kind")).toInt(), 0);
    QCOMPARE(segments.at(1).toMap().value(QStringLiteral("kind")).toInt(), 1);
    QCOMPARE(segments.at(2).toMap().value(QStringLiteral("kind")).toInt(), 0);

    const QVariantMap code = segments.at(1).toMap();
    QCOMPARE(code.value(QStringLiteral("language")).toString(),
             QStringLiteral("rust"));
    QCOMPARE(code.value(QStringLiteral("text")).toString(),
             QStringLiteral("fn main() {\n    println!(\"<hi>\");\n}"));

    QVERIFY(segments.at(0).toMap().value(QStringLiteral("text")).toString()
                .contains(QStringLiteral("Bob B")));
    QVERIFY(segments.at(2).toMap().value(QStringLiteral("text")).toString()
                .contains(QStringLiteral("after")));

    m_client->displayNameLookups = 0;
    const QVariantList again =
        m_model->data(idx, TimelineModel::MessageSegmentsRole).toList();
    QCOMPARE(m_client->displayNameLookups, 0);
    QCOMPARE(again, segments);

    m_client->mirror[0].formattedBody =
        QStringLiteral("<pre><code>edited</code></pre>");
    Q_EMIT m_client->eventEdited(kRoom, e.eventId);
    const QVariantList edited =
        m_model->data(idx, TimelineModel::MessageSegmentsRole).toList();
    QCOMPARE(edited.size(), 1);
    QCOMPARE(edited.at(0).toMap().value(QStringLiteral("text")).toString(),
             QStringLiteral("edited"));
}

void TimelineModelDiffTest::messageSegmentsStayEmptyAndFreeForOrdinaryBodies()
{
    TimelineEvent plain = makeEvent(QStringLiteral("$plain"),
                                    QStringLiteral("hello Bob"));
    TimelineEvent rich = makeEvent(QStringLiteral("$rich"),
                                   QStringLiteral("hello Bob"));
    rich.formattedBody = QStringLiteral(
        "<em>hello</em> <a href=\"https://matrix.to/#/@bob:example.org\">Bob</a>"
        " and <code>inline</code>");
    TimelineEvent quoted = makeEvent(QStringLiteral("$quoted"),
                                     QStringLiteral("reply"));
    quoted.formattedBody =
        QStringLiteral("<mx-reply><pre>quoted</pre></mx-reply>reply");
    TimelineEvent gone = makeEvent(QStringLiteral("$gone"),
                                   QStringLiteral("removed"));
    gone.formattedBody = QStringLiteral("<pre><code>secret</code></pre>");
    gone.redacted = true;

    m_client->mirror = { plain, rich, quoted, gone };
    m_client->displayNames.insert(QStringLiteral("@bob:example.org"),
                                  QStringLiteral("Bob B"));
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(m_model->rowCount(), 4);

    for (int row = 0; row < 4; ++row) {
        QVERIFY2(m_model->data(m_model->index(row),
                               TimelineModel::MessageSegmentsRole)
                     .toList().isEmpty(),
                 qPrintable(QStringLiteral("row %1 must keep the ordinary "
                                           "single-TextEdit path").arg(row)));
    }

    m_client->displayNameLookups = 0;
    m_model->data(m_model->index(1), TimelineModel::MessageSegmentsRole);
    QCOMPARE(m_client->displayNameLookups, 0);
    QVERIFY(m_model->data(m_model->index(1), TimelineModel::FormattedBodyRole)
                .toString().contains(QStringLiteral("Bob B")));
}

void TimelineModelDiffTest::reactionRolesNameTheReactorsAndKeepTheUncappedTotal()
{
    TimelineEvent e = makeEvent(QStringLiteral("$m0"), QStringLiteral("hi"));
    Reaction thumbs;
    thumbs.key = QString::fromUtf8("\U0001F44D");
    thumbs.count = 7;
    thumbs.byMe = true;
    thumbs.myEventId = QStringLiteral("$react0");
    thumbs.senders = { QStringLiteral("@me:example.org"),
                       QStringLiteral("@bob:example.org"),
                       QStringLiteral("@carol:example.org") };
    e.reactions = { thumbs };
    m_client->mirror = { e };
    m_client->displayNames.insert(QStringLiteral("@bob:example.org"),
                                  QStringLiteral("Bob B"));
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(m_model->rowCount(), 1);

    auto bucketAt = [this](int row) {
        const QVariantList buckets =
            m_model->data(m_model->index(row), TimelineModel::ReactionsRole)
                .toList();
        return buckets.isEmpty() ? QVariantMap{} : buckets.at(0).toMap();
    };

    const QVariantMap bucket = bucketAt(0);
    QVERIFY(!bucket.isEmpty());
    QCOMPARE(bucket.value(QStringLiteral("key")).toString(), thumbs.key);
    QCOMPARE(bucket.value(QStringLiteral("count")).toInt(), 7);
    QCOMPARE(bucket.value(QStringLiteral("byMe")).toBool(), true);
    QCOMPARE(bucket.value(QStringLiteral("reactorTotal")).toInt(), 7);

    const QStringList names =
        bucket.value(QStringLiteral("reactorNames")).toStringList();
    QCOMPARE(names, QStringList({ QStringLiteral("me"),
                                  QStringLiteral("Bob B"),
                                  QStringLiteral("carol") }));
    for (const QString &name : names) {
        QVERIFY(!name.startsWith(QLatin1Char('@')));
        QVERIFY(!name.contains(QLatin1Char(':')));
    }

    QSignalSpy dataSpy(m_model, &QAbstractItemModel::dataChanged);
    m_client->displayNames.insert(QStringLiteral("@carol:example.org"),
                                  QStringLiteral("Carol C"));
    Q_EMIT m_client->membersChanged(kRoom);
    QVERIFY(!dataSpy.isEmpty());
    QVERIFY(dataSpy.first().at(2).value<QList<int>>().contains(
        TimelineModel::ReactionsRole));
    QCOMPARE(bucketAt(0).value(QStringLiteral("reactorNames")).toStringList(),
             QStringList({ QStringLiteral("me"), QStringLiteral("Bob B"),
                           QStringLiteral("Carol C") }));

    // Backends without reactor identities (mock/HTTP) carry an empty list,
    // never a fabricated name or guessed count.
    TimelineEvent bare = makeEvent(QStringLiteral("$m1"), QStringLiteral("yo"));
    Reaction anonymous;
    anonymous.key = QString::fromUtf8("\U0001F600");
    anonymous.count = 2;
    bare.reactions = { anonymous };
    m_client->mirror.append(bare);
    Q_EMIT m_client->eventAppended(kRoom, bare);
    const QVariantMap bareBucket = bucketAt(1);
    QVERIFY(!bareBucket.isEmpty());
    QVERIFY(bareBucket.value(QStringLiteral("reactorNames")).toStringList()
                .isEmpty());
    QCOMPARE(bareBucket.value(QStringLiteral("reactorTotal")).toInt(), 2);
}

void TimelineModelDiffTest::receiptsOnBodilessRowsLandOnTheRowAbove()
{
    const auto readers = [&](int row) {
        QStringList ids;
        const auto list = m_model->data(m_model->index(row),
                                        TimelineModel::ReadReceiptsRole).toList();
        for (const auto &v : list)
            ids << v.toMap().value(QStringLiteral("userId")).toString();
        return ids;
    };
    const auto total = [&](int row) {
        return m_model->data(m_model->index(row),
                             TimelineModel::ReadReceiptsTotalRole).toInt();
    };

    TimelineEvent msg = makeEvent(QStringLiteral("$m"), QStringLiteral("hello"));
    msg.readBy = { { QStringLiteral("@bob:example.org"), 1000 } };
    msg.readByTotal = 1;
    m_client->mirror.append(msg);
    Q_EMIT m_client->eventAppended(kRoom, msg);
    const int msgRow = m_model->rowCount() - 1;
    QCOMPARE(readers(msgRow), QStringList{ QStringLiteral("@bob:example.org") });

    TimelineEvent rtc = makeEvent(QStringLiteral("$rtc"), QString());
    rtc.type = TimelineEvent::StateChange;
    rtc.stateKind = QStringLiteral("org.matrix.msc3401.call.member");
    rtc.readBy = { { QStringLiteral("@carol:example.org"), 2000 } };
    rtc.readByTotal = 1;
    m_client->mirror.append(rtc);
    Q_EMIT m_client->eventAppended(kRoom, rtc);
    QCOMPARE(m_model->rowCount(), msgRow + 2);

    QVERIFY(readers(msgRow + 1).isEmpty());
    QCOMPARE(total(msgRow + 1), 0);
    QCOMPARE(readers(msgRow), (QStringList{ QStringLiteral("@carol:example.org"),
                                           QStringLiteral("@bob:example.org") }));
    QCOMPARE(total(msgRow), 2);

    TimelineEvent rtc2 = rtc;
    rtc2.readBy = { { QStringLiteral("@carol:example.org"), 2000 },
                    { QStringLiteral("@bob:example.org"), 3000 } };
    rtc2.readByTotal = 2;
    QSignalSpy changed(m_model, &TimelineModel::dataChanged);
    m_client->mirror[msgRow + 1] = rtc2;
    Q_EMIT m_client->eventChangedAt(kRoom, msgRow + 1, rtc2);
    bool hostAnnounced = false;
    for (const auto &args : changed) {
        if (args.at(0).toModelIndex().row() == msgRow)
            hostAnnounced = true;
    }
    QVERIFY2(hostAnnounced, "the row that shows the chips was not re-announced");
    QCOMPARE(readers(msgRow), (QStringList{ QStringLiteral("@bob:example.org"),
                                           QStringLiteral("@carol:example.org") }));
    QCOMPARE(total(msgRow), 2);

    TimelineEvent call = makeEvent(QStringLiteral("$call"), QString());
    call.type = TimelineEvent::CallEvent;
    call.readBy = { { QStringLiteral("@erin:example.org"), 4000 } };
    call.readByTotal = 1;
    m_client->mirror.append(call);
    Q_EMIT m_client->eventAppended(kRoom, call);
    const int callRow = m_model->rowCount() - 1;
    QCOMPARE(readers(callRow), QStringList{ QStringLiteral("@erin:example.org") });
    QCOMPARE(readers(msgRow), (QStringList{ QStringLiteral("@bob:example.org"),
                                           QStringLiteral("@carol:example.org") }));
}

QString TimelineModelDiffTest::openThreadModel()
{
    const QString threadId = MatrixClient::threadTimelineId(
        kRoom, QStringLiteral("$root"));
    m_client->mirrorAlias = threadId;
    for (auto &event : m_client->mirror)
        event.roomId = threadId;
    m_model->setRoomId(threadId);
    return threadId;
}

void TimelineModelDiffTest::threadModelResolvesEveryIdentityAgainstTheRealRoom()
{
    const QString alice = QStringLiteral("@alice:example.org");
    const QString bob = QStringLiteral("@bob:example.org");
    m_client->roomDisplayNames[kRoom] = { { alice, QStringLiteral("Alice A") },
                                          { bob, QStringLiteral("Bob B") } };
    m_client->roomAvatarMxc[kRoom] = { { alice, QStringLiteral("mxc://s/av") } };

    TimelineEvent reply = makeEvent(QStringLiteral("$r1"), QStringLiteral("hi"));
    reply.sender = alice;
    reply.senderDisplayName.clear();
    reply.replyToSenderId = bob;
    reply.readBy = { { bob, Q_INT64_C(1700000004000) } };
    reply.readByTotal = 1;
    Reaction reaction;
    reaction.key = QString::fromUtf8("\U0001F44D");
    reaction.count = 1;
    reaction.senders = { bob };
    reply.reactions = { reaction };
    m_client->mirror.append(reply);

    const QString threadId = openThreadModel();
    QCOMPARE(m_model->roomId(), threadId);
    const int row = m_model->rowCount() - 1;
    const QModelIndex idx = m_model->index(row);

    QCOMPARE(m_model->data(idx, TimelineModel::SenderDisplayNameRole).toString(),
             QStringLiteral("Alice A"));
    QCOMPARE(m_model->data(idx, TimelineModel::SenderAvatarMxcRole).toString(),
             QStringLiteral("mxc://s/av"));
    QCOMPARE(m_model->data(idx, TimelineModel::ReplyToSenderRole).toString(),
             QStringLiteral("Bob B"));

    const QVariantList receipts =
        m_model->data(idx, TimelineModel::ReadReceiptsRole).toList();
    QCOMPARE(receipts.size(), 1);
    QCOMPARE(receipts.first().toMap()
                 .value(QStringLiteral("displayName")).toString(),
             QStringLiteral("Bob B"));

    const QVariantList reactions =
        m_model->data(idx, TimelineModel::ReactionsRole).toList();
    QCOMPARE(reactions.size(), 1);
    QCOMPARE(reactions.first().toMap()
                 .value(QStringLiteral("reactorNames")).toStringList(),
             QStringList{ QStringLiteral("Bob B") });

    QVERIFY2(!m_client->displayNameRoomsAsked.contains(threadId),
             "a member lookup was made with the composite timeline id");
    QVERIFY(m_client->displayNameRoomsAsked.contains(kRoom));
}

void TimelineModelDiffTest::memberHydrationReachesAThreadModel()
{
    const QString alice = QStringLiteral("@alice:example.org");
    TimelineEvent reply = makeEvent(QStringLiteral("$r1"), QStringLiteral("hi"));
    reply.sender = alice;
    reply.senderDisplayName.clear();
    m_client->mirror.append(reply);
    openThreadModel();
    const int row = m_model->rowCount() - 1;
    const QModelIndex idx = m_model->index(row);
    QCOMPARE(m_model->data(idx, TimelineModel::SenderDisplayNameRole).toString(),
             QStringLiteral("alice"));

    m_client->roomDisplayNames[kRoom] = { { alice, QStringLiteral("Alice A") } };
    QSignalSpy changed(m_model, &TimelineModel::dataChanged);
    Q_EMIT m_client->membersChanged(kRoom);
    QVERIFY2(!changed.isEmpty(),
             "member hydration never reached the thread model");
    QCOMPARE(m_model->data(idx, TimelineModel::SenderDisplayNameRole).toString(),
             QStringLiteral("Alice A"));

    QSignalSpy other(m_model, &TimelineModel::dataChanged);
    Q_EMIT m_client->membersChanged(QStringLiteral("!elsewhere:example.org"));
    QVERIFY(other.isEmpty());
}

void TimelineModelDiffTest::anOrdinaryRoomModelStillAsksWithItsOwnRoomId()
{
    const QString alice = QStringLiteral("@alice:example.org");
    m_client->roomDisplayNames[kRoom] = { { alice, QStringLiteral("Alice A") } };
    TimelineEvent m = makeEvent(QStringLiteral("$r1"), QStringLiteral("hi"));
    m.sender = alice;
    m.senderDisplayName.clear();
    m_client->mirror.append(m);
    Q_EMIT m_client->eventAppended(kRoom, m);
    const QModelIndex idx = m_model->index(m_model->rowCount() - 1);
    QCOMPARE(m_model->data(idx, TimelineModel::SenderDisplayNameRole).toString(),
             QStringLiteral("Alice A"));
    for (const QString &asked : m_client->displayNameRoomsAsked)
        QCOMPARE(asked, kRoom);

    QSignalSpy changed(m_model, &TimelineModel::dataChanged);
    Q_EMIT m_client->membersChanged(kRoom);
    QVERIFY(!changed.isEmpty());
}

void TimelineModelDiffTest::markVisibleAsReadNeverSendsARoomReceiptForAThread()
{
    openThreadModel();
    m_model->markVisibleAsRead(0, m_model->rowCount() - 1);
    QCOMPARE(m_client->readReceipts.size(), 0);

    m_client->readReceipts.clear();
    m_client->mirrorAlias.clear();
    for (auto &event : m_client->mirror)
        event.roomId = kRoom;
    m_model->setRoomId(kRoom);
    m_model->markVisibleAsRead(0, m_model->rowCount() - 1);
    QCOMPARE(m_client->readReceipts.size(), 1);
    QCOMPARE(m_client->readReceipts.first().first, kRoom);
}

void TimelineModelDiffTest::copiedMessagesMaskCoveredSpoilersAndSkipUncaptionedMedia()
{
    auto text = makeEvent(QStringLiteral("$t"), QStringLiteral("hello\nagain"));
    auto spoiler = makeEvent(QStringLiteral("$s"),
                             QStringLiteral("a secret b"));
    spoiler.formattedBody =
        QStringLiteral("a <span data-mx-spoiler=\"why\">secret</span> b");
    auto bare = makeEvent(QStringLiteral("$m"), QStringLiteral("cat.png"));
    bare.type = TimelineEvent::Image;
    bare.mediaFilename = QStringLiteral("cat.png");
    auto captioned = makeEvent(QStringLiteral("$c"), QStringLiteral("look"));
    captioned.type = TimelineEvent::Image;
    captioned.mediaFilename = QStringLiteral("dog.png");
    auto last = makeEvent(QStringLiteral("$z"), QStringLiteral("bye"));
    m_client->mirror = { text, spoiler, bare, captioned, last };
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(m_model->rowCount(), 5);

    const QStringList ids = m_model->messageIdsInRows(0, 4);
    QVERIFY2(!ids.contains(QStringLiteral("$m")), qPrintable(ids.join(QLatin1Char(','))));
    QVERIFY(ids.contains(QStringLiteral("$s")));
    QVERIFY(ids.contains(QStringLiteral("$c")));

    const QStringList all = { text.eventId, spoiler.eventId, bare.eventId,
                              captioned.eventId, last.eventId };
    const QStringList reverse = m_model->messageIdsBetween(last.eventId, text.eventId);
    QCOMPARE(reverse, ids);
    QCOMPARE(m_model->bodyTextForMessages(reverse),
             QStringLiteral("hello\nagain\n\na \u2588\u2588\u2588\u2588\u2588 b\n\nlook\n\nbye"));
    QCOMPARE(m_model->bodyTextForMessages(all), m_model->bodyTextForMessages(reverse));
    QCOMPARE(m_model->bodyTextForMessages({last.eventId}), QStringLiteral("bye"));
    QCOMPARE(m_model->bodyTextForMessages({bare.eventId, QStringLiteral("$missing")}),
             QString());
    const QString copied =
        m_model->plainTextForMessages(all, QStringLiteral("HH:mm"));
    QVERIFY2(!copied.contains(QStringLiteral("secret")), qPrintable(copied));
    QVERIFY2(!copied.contains(QStringLiteral("cat.png")), qPrintable(copied));
    QVERIFY2(copied.contains(QStringLiteral("a \u2588\u2588\u2588\u2588\u2588 b")),
             qPrintable(copied));
    QVERIFY(copied.contains(QStringLiteral("look")));
    QVERIFY(copied.contains(QStringLiteral("hello")));
    QVERIFY(copied.contains(QStringLiteral("bye")));
    QVERIFY(!m_model->copyTextForEvent(spoiler.eventId).contains(
        QStringLiteral("secret")));
    QCOMPARE(m_model->copyTextForEvent(bare.eventId), QString());

    m_model->toggleSpoilers(spoiler.eventId);
    QCOMPARE(m_model->bodyTextForMessages({spoiler.eventId}), QStringLiteral("a secret b"));
    QVERIFY(m_model->plainTextForMessages(all, QStringLiteral("HH:mm"))
                .contains(QStringLiteral("a secret b")));
}

void TimelineModelDiffTest::aQuoteIsABlockquoteWithALinkedAttribution()
{
    auto text = makeEvent(QStringLiteral("$q1"),
                          QStringLiteral("hello\nwell-known again"));
    auto captioned = makeEvent(QStringLiteral("$q2"), QStringLiteral("look at this"));
    captioned.type = TimelineEvent::Image;
    captioned.mediaFilename = QStringLiteral("dog.png");
    auto bare = makeEvent(QStringLiteral("$q3"), QStringLiteral("cat.png"));
    bare.type = TimelineEvent::Image;
    bare.mediaFilename = QStringLiteral("cat.png");
    auto spoiler = makeEvent(QStringLiteral("$q4"), QStringLiteral("a secret b"));
    spoiler.formattedBody =
        QStringLiteral("a <span data-mx-spoiler=\"why\">secret</span> b");
    m_client->mirror = { text, captioned, bare, spoiler };
    Q_EMIT m_client->timelineReset(kRoom);

    QVERIFY(m_model->canQuoteEvent(text.eventId));
    const QString quote = m_model->quoteTextForEvent(text.eventId);
    QVERIFY2(quote.startsWith(QStringLiteral("> hello\n> well-known again\n")),
             qPrintable(quote));
    QVERIFY(quote.endsWith(QStringLiteral("\n\n")));
    QVERIFY2(quote.contains(QStringLiteral(", linked to the message](")
                           + m_model->messagePermalink(text.eventId)
                           + QLatin1Char(')')),
             qPrintable(quote));
    QVERIFY(m_model->quoteTextForEvent(captioned.eventId)
                .contains(QStringLiteral("> look at this")));
    QVERIFY(m_model->quoteTextForEvent(bare.eventId)
                .contains(QStringLiteral("> cat.png")));
    QVERIFY(!m_model->canQuoteEvent(QStringLiteral("$missing")));
    QCOMPARE(m_model->quoteTextForEvent(QStringLiteral("$missing")), QString());

    const QString covered = m_model->quoteTextForEvent(spoiler.eventId);
    QVERIFY2(!covered.contains(QStringLiteral("secret")), qPrintable(covered));
    QVERIFY2(covered.contains(QStringLiteral("\u2588")), qPrintable(covered));
    m_model->toggleSpoilers(spoiler.eventId);
    const QString revealed = m_model->quoteTextForEvent(spoiler.eventId);
    QVERIFY2(revealed.contains(QStringLiteral("> a secret b")),
             qPrintable(revealed));
}

void TimelineModelDiffTest::aQuoteKeepsCodeFencedAndEscapesTheRest()
{
    auto coded = makeEvent(QStringLiteral("$qc"),
                           QStringLiteral("try *this* [now]\nint a_b = 1;"));
    coded.formattedBody = QStringLiteral(
        "try *this* [now]<pre><code class=\"language-cpp\">int a_b = 1;</code></pre>after");
    m_client->mirror = { coded };
    Q_EMIT m_client->timelineReset(kRoom);

    const QString quote = m_model->quoteTextForEvent(coded.eventId);
    QVERIFY2(quote.contains(QStringLiteral("> try \\*this\\* \\[now\\]")),
             qPrintable(quote));
    QVERIFY2(quote.contains(QStringLiteral("> ```cpp\n> int a_b = 1;\n> ```")),
             qPrintable(quote));
    QVERIFY2(quote.contains(QStringLiteral("> after")), qPrintable(quote));
}

void TimelineModelDiffTest::quotePartsCoverSelectionsSendersAndThreadPermalinks()
{
    auto first = makeEvent(QStringLiteral("$p1"), QStringLiteral("first words"));
    auto second = makeEvent(QStringLiteral("$p2"), QStringLiteral("second *words* here"));
    second.sender = QStringLiteral("@bob:example.org");
    second.senderDisplayName = QStringLiteral("Bob");
    m_client->mirror = { first, second };
    Q_EMIT m_client->timelineReset(kRoom);

    const QVariantList parts = {
        QVariantMap{{QStringLiteral("eventId"), first.eventId},
                    {QStringLiteral("text"), QString()}},
        QVariantMap{{QStringLiteral("eventId"), second.eventId},
                    {QStringLiteral("text"), QStringLiteral("*words*")}},
    };
    const QString quote = m_model->quoteTextForParts(parts);
    QVERIFY2(quote.contains(QStringLiteral("> first words")), qPrintable(quote));
    QVERIFY2(quote.contains(QStringLiteral("> \\*words\\*")), qPrintable(quote));
    QVERIFY(!quote.contains(QStringLiteral("second")));
    QVERIFY2(quote.contains(m_model->messagePermalink(first.eventId)),
             qPrintable(quote));
    QVERIFY2(quote.contains(m_model->messagePermalink(second.eventId)),
             qPrintable(quote));
    QVERIFY(quote.endsWith(QStringLiteral("\n\n")));

    const QString threadId = openThreadModel();
    const QString threaded = m_model->quoteTextForEvent(first.eventId);
    QVERIFY2(threaded.contains(m_model->messagePermalink(first.eventId)),
             qPrintable(threaded));
    QVERIFY2(!threaded.contains(QChar(0x1f)) && !threaded.contains(QStringLiteral("%1F")),
             qPrintable(threaded));
    QVERIFY2(!threaded.contains(threadId), qPrintable(threaded));
}

void TimelineModelDiffTest::editHistorySanitizerKeepsSpoilersCovered()
{
    m_model->setMentionStyle(QString(), QString(), QStringLiteral("#22262e"),
                             QString(), false);
    const QString out = m_model->sanitizeHtml(
        QStringLiteral("a <span data-mx-spoiler>secret</span> b"));
    QVERIFY2(out.contains(QStringLiteral(
                 "background-color:#22262e;color:#22262e")),
             qPrintable(out));
}


namespace {
const QString kAlice = QStringLiteral("@alice:example.org");
const QString kBob = QStringLiteral("@bob:example.org");

int gridRole(TimelineModel *model, const QByteArray &name)
{
    return model->roleNames().key(name, -1);
}

QList<int> gridIndices(TimelineModel *model)
{
    const int role = gridRole(model, "imageGridIndex");
    QList<int> out;
    for (int r = 0; r < model->rowCount(); ++r) {
        const QVariant v = model->data(model->index(r), role);
        out << (v.isValid() ? v.toInt() : -99);
    }
    return out;
}

int gridLeaderRow(TimelineModel *model, int row)
{
    int leader = -99;
    QMetaObject::invokeMethod(model, "imageGridLeaderRow", Q_RETURN_ARG(int, leader),
                              Q_ARG(int, row));
    return leader;
}

QStringList gridMembers(TimelineModel *model, int row)
{
    QStringList out;
    const QVariantList items = model->data(model->index(row),
                                           gridRole(model, "imageGridItems")).toList();
    for (const QVariant &v : items)
        out << v.toMap().value(QStringLiteral("eventId")).toString();
    return out;
}
}

void TimelineModelDiffTest::consecutiveImagesFromOneSenderFormGridsOfAtMostFour()
{
    QList<TimelineEvent> rows;
    for (int i = 0; i < 6; ++i)
        rows << makeImage(QStringLiteral("$i%1").arg(i), kAlice, i * 10);
    m_client->mirror = rows;
    Q_EMIT m_client->timelineReset(kRoom);

    QCOMPARE(gridIndices(m_model), (QList<int>{ 0, 1, 2, 3, 0, 1 }));
    QCOMPARE(gridMembers(m_model, 0),
             (QStringList{ QStringLiteral("$i0"), QStringLiteral("$i1"),
                           QStringLiteral("$i2"), QStringLiteral("$i3") }));
    QCOMPARE(gridMembers(m_model, 4),
             (QStringList{ QStringLiteral("$i4"), QStringLiteral("$i5") }));
    QCOMPARE(gridMembers(m_model, 1), QStringList{});
    QCOMPARE(gridLeaderRow(m_model, 3), 0);
    QCOMPARE(gridLeaderRow(m_model, 5), 4);
    QCOMPARE(gridLeaderRow(m_model, 4), 4);
    const QVariantMap first = m_model->data(m_model->index(0),
        gridRole(m_model, "imageGridItems")).toList().value(0).toMap();
    QCOMPARE(first.value(QStringLiteral("stableId")).toString(), QStringLiteral("uid-$i0"));
    QCOMPARE(first.value(QStringLiteral("mediaKey")).toString(), QStringLiteral("$i0"));

    m_client->mirror = { makeImage(QStringLiteral("$solo"), kAlice, 0) };
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(gridIndices(m_model), QList<int>{ -1 });
}

void TimelineModelDiffTest::anImageGridBreaksOnSenderTextCaptionTimeAndThread()
{
    TimelineEvent captioned = makeImage(QStringLiteral("$c1"), kAlice, 60);
    captioned.body = QStringLiteral("look at this");
    TimelineEvent threaded1 = makeImage(QStringLiteral("$t1"), kAlice, 700);
    threaded1.threadRootId = QStringLiteral("$root");
    TimelineEvent threaded2 = makeImage(QStringLiteral("$t2"), kAlice, 710);
    threaded2.threadRootId = QStringLiteral("$root");
    TimelineEvent text = makeEvent(QStringLiteral("$text"), QStringLiteral("hi"));
    text.timestamp = QDateTime::fromMSecsSinceEpoch(1700000000000).addSecs(25);
    m_client->mirror = {
        makeImage(QStringLiteral("$a1"), kAlice, 0),
        makeImage(QStringLiteral("$a2"), kAlice, 10),
        makeImage(QStringLiteral("$b1"), kBob, 15),
        makeImage(QStringLiteral("$b2"), kBob, 20),
        text,
        makeImage(QStringLiteral("$a3"), kAlice, 30),
        captioned,
        makeImage(QStringLiteral("$a4"), kAlice, 70),
        makeImage(QStringLiteral("$late"), kAlice, 70 + 6 * 60),
        makeImage(QStringLiteral("$late2"), kAlice, 70 + 6 * 60 + 5),
        threaded1,
        threaded2,
    };
    Q_EMIT m_client->timelineReset(kRoom);

    QCOMPARE(gridIndices(m_model),
             (QList<int>{ 0, 1, 0, 1, -1, -1, -1, -1, 0, 1, 0, 1 }));
    QCOMPARE(gridMembers(m_model, 10),
             (QStringList{ QStringLiteral("$t1"), QStringLiteral("$t2") }));
}

void TimelineModelDiffTest::anImageGridLeavesOutAFilenameLessCaptionedImage()
{
    TimelineEvent captioned = makeImage(QStringLiteral("$n0"), kAlice, 0);
    captioned.body = QStringLiteral("t104 caption on image two");
    captioned.mediaFilename.clear();
    m_client->mirror = { captioned,
                         makeImage(QStringLiteral("$n1"), kAlice, 10),
                         makeImage(QStringLiteral("$n2"), kAlice, 20) };
    Q_EMIT m_client->timelineReset(kRoom);

    QCOMPARE(gridIndices(m_model), (QList<int>{ -1, 0, 1 }));
    QVERIFY2(m_model->layoutMetadataAt(0)
                 .value(QStringLiteral("hasCaption"))
                 .toBool(),
             "a filename-less body is not metadata as a caption");
    QCOMPARE(m_model->copyTextForEvent(QStringLiteral("$n0")),
             QStringLiteral("t104 caption on image two"));

    m_client->mirror = { makeImage(QStringLiteral("$s0"), kAlice, 0),
                         makeImage(QStringLiteral("$s1"), kAlice, 10) };
    Q_EMIT m_client->timelineReset(kRoom);

    QCOMPARE(gridIndices(m_model), (QList<int>{ 0, 1 }));
    QVERIFY(!m_model->layoutMetadataAt(0)
                 .value(QStringLiteral("hasCaption"))
                 .toBool());
    QCOMPARE(m_model->copyTextForEvent(QStringLiteral("$s0")), QString());
}

void TimelineModelDiffTest::anImageGridLeavesOutReactedRedactedEditedAndPendingImages()
{
    TimelineEvent reacted = makeImage(QStringLiteral("$r"), kAlice, 10);
    reacted.reactions = { { QStringLiteral("👍"), 1, false, QString() } };
    TimelineEvent edited = makeImage(QStringLiteral("$e"), kAlice, 30);
    edited.edited = true;
    TimelineEvent pending = makeImage(QStringLiteral("$p"), kAlice, 50);
    pending.status = TimelineEvent::Sending;
    TimelineEvent gif = makeImage(QStringLiteral("$g"), kAlice, 70);
    gif.mediaMimetype = QStringLiteral("image/gif");
    TimelineEvent spoiler = makeImage(QStringLiteral("$s"), kAlice, 90);
    spoiler.mediaSpoiler = true;
    TimelineEvent reply = makeImage(QStringLiteral("$q"), kAlice, 110);
    reply.replyToEventId = QStringLiteral("$elsewhere");
    m_client->mirror = {
        makeImage(QStringLiteral("$x0"), kAlice, 0), reacted,
        makeImage(QStringLiteral("$x1"), kAlice, 20), edited,
        makeImage(QStringLiteral("$x2"), kAlice, 40), pending,
        makeImage(QStringLiteral("$x3"), kAlice, 60), gif,
        makeImage(QStringLiteral("$x4"), kAlice, 80), spoiler,
        makeImage(QStringLiteral("$x5"), kAlice, 100), reply,
        makeImage(QStringLiteral("$x6"), kAlice, 120),
        makeImage(QStringLiteral("$x7"), kAlice, 130),
    };
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(gridIndices(m_model),
             (QList<int>{ -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, 0, 1 }));

    // A reaction arriving on a member takes it out of the grid.
    m_client->mirror[13].reactions = { { QStringLiteral("🎉"), 1, false, QString() } };
    QSignalSpy changed(m_model, &QAbstractItemModel::dataChanged);
    Q_EMIT m_client->reactionsChanged(kRoom, QStringLiteral("$x7"));
    QCOMPARE(gridIndices(m_model).mid(12), (QList<int>{ -1, -1 }));
    bool leaderAnnounced = false;
    for (const auto &sig : changed) {
        if (sig.at(0).toModelIndex().row() == 12
            && sig.at(2).value<QList<int>>().contains(
                gridRole(m_model, "imageGridItems")))
            leaderAnnounced = true;
    }
    QVERIFY2(leaderAnnounced, "the grid that lost a member must be told");

    // A redaction does too.
    m_client->mirror = { makeImage(QStringLiteral("$y0"), kAlice, 0),
                         makeImage(QStringLiteral("$y1"), kAlice, 5),
                         makeImage(QStringLiteral("$y2"), kAlice, 10) };
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(gridIndices(m_model), (QList<int>{ 0, 1, 2 }));
    Q_EMIT m_client->eventRedacted(kRoom, QStringLiteral("$y1"));
    QCOMPARE(gridIndices(m_model), (QList<int>{ -1, -1, -1 }));
}

void TimelineModelDiffTest::anImageGridRegroupsWhenARowIsInsertedOrRemovedInTheMiddle()
{
    m_client->mirror = { makeImage(QStringLiteral("$m0"), kAlice, 0),
                         makeImage(QStringLiteral("$m1"), kAlice, 10),
                         makeImage(QStringLiteral("$m2"), kAlice, 20) };
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(gridIndices(m_model), (QList<int>{ 0, 1, 2 }));

    TimelineEvent text = makeEvent(QStringLiteral("$between"), QStringLiteral("wait"));
    text.timestamp = QDateTime::fromMSecsSinceEpoch(1700000000000).addSecs(5);
    m_client->mirror.insert(1, text);
    QSignalSpy changed(m_model, &QAbstractItemModel::dataChanged);
    Q_EMIT m_client->eventInsertedAt(kRoom, 1, text);
    QCOMPARE(gridIndices(m_model), (QList<int>{ -1, -1, 0, 1 }));
    QCOMPARE(gridMembers(m_model, 2),
             (QStringList{ QStringLiteral("$m1"), QStringLiteral("$m2") }));
    QSet<int> announced;
    for (const auto &sig : changed) {
        if (sig.at(2).value<QList<int>>().contains(gridRole(m_model, "imageGridIndex")))
            announced.insert(sig.at(0).toModelIndex().row());
    }
    QVERIFY2(announced.contains(0) && announced.contains(2) && announced.contains(3),
             "every row whose place in a grid moved must be told");

    m_client->mirror.removeAt(1);
    Q_EMIT m_client->eventRemovedAt(kRoom, 1);
    QCOMPARE(gridIndices(m_model), (QList<int>{ 0, 1, 2 }));
    QCOMPARE(gridMembers(m_model, 0),
             (QStringList{ QStringLiteral("$m0"), QStringLiteral("$m1"),
                           QStringLiteral("$m2") }));

    TimelineEvent older = makeImage(QStringLiteral("$older"), kAlice, -5);
    m_client->mirror.prepend(older);
    Q_EMIT m_client->eventsPrepended(kRoom, { older });
    QCOMPARE(gridIndices(m_model), (QList<int>{ 0, 1, 2, 3 }));
    QCOMPARE(gridMembers(m_model, 0).value(0), QStringLiteral("$older"));
}

void TimelineModelDiffTest::anImageGridRowHostsItsMembersReceipts()
{
    TimelineEvent last = makeImage(QStringLiteral("$h2"), kAlice, 20);
    last.readBy = { { kBob, Q_INT64_C(1700000030000) } };
    m_client->mirror = { makeImage(QStringLiteral("$h0"), kAlice, 0),
                         makeImage(QStringLiteral("$h1"), kAlice, 10), last };
    Q_EMIT m_client->timelineReset(kRoom);
    auto readers = [this](int row) {
        QStringList out;
        const QVariantList list =
            m_model->data(m_model->index(row), TimelineModel::ReadReceiptsRole).toList();
        for (const QVariant &v : list)
            out << v.toMap().value(QStringLiteral("userId")).toString();
        return out;
    };
    QCOMPARE(readers(0), QStringList{ kBob });
    QCOMPARE(readers(2), QStringList{});

    m_client->mirror[1].reactions = { { QStringLiteral("👍"), 1, false, QString() } };
    Q_EMIT m_client->reactionsChanged(kRoom, QStringLiteral("$h1"));
    QCOMPARE(gridIndices(m_model), (QList<int>{ -1, -1, -1 }));
    QCOMPARE(readers(2), QStringList{ kBob });
    QCOMPARE(readers(0), QStringList{});
}

void TimelineModelDiffTest::inlineCodeInTheBodyRoleBecomesACopyLink()
{
    TimelineEvent inlineOnly = makeEvent(QStringLiteral("$inline"),
                                         QStringLiteral("run x & y now"));
    inlineOnly.formattedBody =
        QStringLiteral("run <code>x &amp; y</code> now");
    TimelineEvent mixed = makeEvent(QStringLiteral("$mixed"),
                                    QStringLiteral("see `a` and a block"));
    mixed.formattedBody = QStringLiteral(
        "see <code>a</code><pre><code>x = 1\ny = 2</code></pre>");
    m_client->mirror = { inlineOnly, mixed };
    Q_EMIT m_client->timelineReset(kRoom);
    QCOMPARE(m_model->rowCount(), 2);

    const QString wrapped = QStringLiteral(
        "run <a href=\"copycode:x%20%26%20y\" "
        "style=\"text-decoration:none\"><code>x &amp; y</code></a> now");
    QCOMPARE(m_model->data(m_model->index(0),
                           TimelineModel::FormattedBodyRole).toString(),
             wrapped);
    QCOMPARE(m_model->data(m_model->index(0),
                           TimelineModel::FormattedBodyRole).toString(),
             wrapped);

    const QVariantList segments =
        m_model->data(m_model->index(1),
                      TimelineModel::MessageSegmentsRole).toList();
    QCOMPARE(segments.size(), 2);
    QVERIFY(segments.at(0).toMap().value(QStringLiteral("text")).toString()
                .contains(QStringLiteral(
                    "<a href=\"copycode:a\" "
                    "style=\"text-decoration:none\"><code>a</code></a>")));
    QCOMPARE(segments.at(1).toMap().value(QStringLiteral("text")).toString(),
             QStringLiteral("x = 1\ny = 2"));

    QVERIFY(!m_model->sanitizedHtmlForEvent(QStringLiteral("$inline"))
                 .contains(QStringLiteral("copycode:")));
}

QTEST_GUILESS_MAIN(TimelineModelDiffTest)
#include "TimelineModelDiffTest.moc"
