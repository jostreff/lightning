// Thread lifecycle through the deterministic mock backend, which serves thread
// timelines under the same composite timeline-id contract as the Rust backend
// (root first, replies in room order, live reply propagation): open/close,
// root/reply identity, thread and room switches, failure states, and the
// thread-only send path.

#include "app/GuiStallTracer.h"
#include "matrix/MockMatrixClient.h"
#include "media/AttachmentArtifact.h"
#include "models/AttachmentQueueModel.h"
#include "media/StagedImageStore.h"
#include "models/PaginationController.h"
#include "models/TimelineModel.h"
#include "threads/ThreadController.h"
#include "threads/ThreadManager.h"
#include "crypto/E2eeDiagnostics.h"

#include <QBuffer>
#include <QClipboard>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QGuiApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFile>
#include <QImage>
#include <QScopeGuard>
#include <QSemaphore>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTemporaryFile>
#include <QTimeZone>
#include <QTimer>
#include <QUrl>
#include <QtTest/QtTest>

namespace {
constexpr int kSignalTimeoutMs = 2000;

const QString kGeneral = QStringLiteral("!general:mock.local");
const QString kDevs = QStringLiteral("!devs:mock.local");
const QString kDm = QStringLiteral("!dm-bob:mock.local");
QStringList *threadTraceLines = nullptr;
QtMessageHandler priorThreadMessageHandler = nullptr;
void captureThreadTrace(QtMsgType type, const QMessageLogContext &context,
                        const QString &message)
{
    if (threadTraceLines && type == QtInfoMsg
        && qstrcmp(context.category, "matrix.thread") == 0)
        threadTraceLines->append(message);
    else if (priorThreadMessageHandler)
        priorThreadMessageHandler(type, context, message);
}
}

/// A mock that accepts a thread voice message and reports how it ended only
/// when the test says so.
class VoiceHoldingClient final : public MockMatrixClient
{
    Q_OBJECT
public:
    quint64 sendThreadVoiceMessage(const QString &, const QString &,
                                   const QString &, const QString &, qint64,
                                   const QList<int> &, const QString &) override
    {
        return 777;
    }
};

/// A mock whose thread timeline arrives on the next event-loop turn, as the
/// Rust backend's does, so "before Ready" is observable.
class DeferredThreadClient final : public MockMatrixClient
{
    Q_OBJECT
public:
    void openThread(const QString &roomId, const QString &rootEventId) override
    {
        QTimer::singleShot(0, this, [this, roomId, rootEventId] {
            MockMatrixClient::openThread(roomId, rootEventId);
        });
    }
    bool openThreadView(const QString &roomId,
                        const QString &rootEventId) override
    {
        QTimer::singleShot(0, this, [this, roomId, rootEventId] {
            MockMatrixClient::openThreadView(roomId, rootEventId);
        });
        return true;
    }
};

class SpoilerClient final : public MockMatrixClient
{
    Q_OBJECT
public:
    int spoilerSends = 0;
    QString spoilerRoot;
    bool supportsSpoilerMedia() const override { return true; }
    quint64 sendSpoilerMedia(const QString &, const QString &threadRootId,
                             const QString &, const QByteArray &,
                             const QString &, const QString &, const QString &,
                             int, int, qint64, bool, const QByteArray &, int, int,
                             const QString &) override
    {
        ++spoilerSends;
        spoilerRoot = threadRootId;
        return 991;
    }
};

class OrderedThreadClient final : public MockMatrixClient
{
    Q_OBJECT
public:
    QStringList sends;
    quint64 next = 600;
    quint64 sendThreadAttachment(const QString &, const QString &, const QString &,
                                 const QString &, const QString &mime, const QString &, int, int, bool,
                                 qint64, const QString &) override
    {
        sends << mime;
        return ++next;
    }
    quint64 sendThreadVideo(const QString &, const QString &, const QString &,
                            const QString &, const QString &mime, const QString &, int, int, qint64,
                            const QByteArray &, int, int, const QString &) override
    {
        sends << mime;
        return ++next;
    }
};

class JoinOpClient final : public MockMatrixClient
{
    Q_OBJECT
public:
    quint64 nextJoinOp = 55;
    quint64 joinRoomByIdOrAlias(const QString &, const QStringList &) override
    {
        return nextJoinOp;
    }
};

/// Holds a thread attachment's source open until the test reads it, across UI
/// detachment and the backend generation's retirement.
class DeferredArtifactClient final : public MockMatrixClient
{
    Q_OBJECT
public:
    quint64 generation = 21;
    quint64 next = 700;
    quint64 lastOp = 0;
    int calls = 0;
    QString path;
    QString room;
    QString root;

    quint64 sessionGeneration() const override { return generation; }

    quint64 sendThreadAttachment(const QString &roomId, const QString &rootId,
                                 const QString &localPath,
                                 const QString &, const QString &, const QString &,
                                 int, int, bool, qint64,
                                 const QString &) override
    {
        ++calls;
        path = localPath;
        room = roomId;
        root = rootId;
        lastOp = ++next;
        return lastOp;
    }

    quint64 sendThreadVideo(const QString &roomId, const QString &rootId,
                            const QString &localPath, const QString &filename,
                            const QString &mime, const QString &caption,
                            int width, int height, qint64 durationMs,
                            const QByteArray &, int, int,
                            const QString &replyTo) override
    {
        return sendThreadAttachment(roomId, rootId, localPath, filename, mime,
                                    caption, width, height, false, durationMs,
                                    replyTo);
    }

    bool readCaptured(QByteArray *bytes)
    {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly))
            return false;
        *bytes = file.readAll();
        return true;
    }
};

/// Counts timeline() fetches so a handler's room scans are structural facts.
class CountingClient final : public MockMatrixClient
{
public:
    mutable int timelineCalls = 0;
    mutable int timelineEventsReturned = 0;

    QList<TimelineEvent> timeline(const QString &roomId) const override
    {
        ++timelineCalls;
        QList<TimelineEvent> events = MockMatrixClient::timeline(roomId);
        timelineEventsReturned += events.size();
        return events;
    }
};

class ThreadControllerTest : public QObject
{
    Q_OBJECT

private:
    // Logged-in mock client; returns false on login failure.
    static bool login(MockMatrixClient &client)
    {
        QSignalSpy spy(&client, &MatrixClient::loginSucceeded);
        client.login(QStringLiteral("https://mock.local"),
                     QStringLiteral("alice"), QStringLiteral("unused"));
        if (!spy.wait(kSignalTimeoutMs))
            return false;
        client.startSync();
        return true;
    }

    static QString firstThreadRootId(MockMatrixClient &client,
                                     const QString &roomId)
    {
        const auto events = client.timeline(roomId);
        for (const auto &e : events) {
            if (!e.threadRootId.isEmpty())
                return e.threadRootId;
        }
        return {};
    }

    static QStringList bodies(const TimelineModel &model)
    {
        QStringList out;
        for (int row = 0; row < model.rowCount(); ++row)
            out << model.data(model.index(row, 0), TimelineModel::BodyRole)
                       .toString();
        return out;
    }

    static bool openFixtureThread(MockMatrixClient &client,
                                  ThreadController &controller,
                                  const QString &roomId, QString *rootOut)
    {
        const QString rootId = firstThreadRootId(client, roomId);
        if (rootId.isEmpty())
            return false;
        controller.openThread(roomId, rootId);
        if (rootOut)
            *rootOut = rootId;
        return true;
    }

private Q_SLOTS:
    void completedUploadInParkedThreadReleasesItsStagedImage()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        StagedImageStore staged;
        controller.setClient(&client);
        controller.attachments()->setStagedImages(&staged);
        const QString firstRoot = firstThreadRootId(client, kGeneral);
        const QString secondRoot = firstThreadRootId(client, kDevs);
        QVERIFY(!firstRoot.isEmpty());
        QVERIFY(!secondRoot.isEmpty());
        controller.openThread(kGeneral, firstRoot);
        QVERIFY(controller.attachments()->addImageData("image-bytes", QStringLiteral("image/png"),
                                                        1, 1).isEmpty());
        QCOMPARE(staged.count(), 1);
        auto &entry = controller.attachments()->entries()[0];
        entry.committed = true;
        entry.opId = 991;
        entry.state = QStringLiteral("dispatching");
        entry.threadRootId = firstRoot;
        controller.openThread(kDevs, secondRoot);
        QCOMPARE(controller.attachments()->rowCount(), 0);
        Q_EMIT client.attachmentQueueFinished(991, kGeneral, true, {},
            true, QStringLiteral("txn-%1").arg(991));
        QCOMPARE(staged.count(), 0);
        controller.openThread(kGeneral, firstRoot);
        QCOMPARE(controller.attachments()->rowCount(), 0);
    }

    void largeClipboardImagePasteStagesOffTheGuiThread()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        StagedImageStore staged;
        controller.setClient(&client);
        controller.attachments()->setStagedImages(&staged);
        const QString firstRoot = firstThreadRootId(client, kGeneral);
        QVERIFY(!firstRoot.isEmpty());
        controller.openThread(kGeneral, firstRoot);
        QVERIFY(controller.attachmentsSupported());

        QImage image(2560, 2560, QImage::Format_RGB32);
        quint32 state = 0x1234567u;
        uchar *bits = image.bits();
        for (int y = 0; y < image.height(); ++y) {
            uchar *row = bits + y * image.bytesPerLine();
            for (int x = 0; x < image.width(); ++x) {
                state ^= state << 13;
                state ^= state >> 17;
                state ^= state << 5;
                row[x * 4 + 0] = uchar(state);
                row[x * 4 + 1] = uchar(state >> 8);
                row[x * 4 + 2] = uchar(state >> 16);
                row[x * 4 + 3] = 0xff;
            }
        }
        QGuiApplication::clipboard()->setImage(image);
        QVERIFY(controller.pasteFromClipboard());
        // The scale and PNG encode run on a worker: nothing staged yet.
        QCOMPARE(controller.attachments()->rowCount(), 0);
        QTRY_COMPARE_WITH_TIMEOUT(controller.attachments()->rowCount(), 1,
                                  15000);
        controller.attachments()->removeAt(0);

        // Send pressed while a second paste encodes: the text send cancels
        // the live reply, so the landed image must carry the snapshot.
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(),
                                  ThreadController::Ready, kSignalTimeoutMs);
        auto *model = controller.model();
        QVERIFY(model->rowCount(QModelIndex()) > 1);
        const QString replyId = model
            ->data(model->index(1, 0), TimelineModel::EventIdRole).toString();
        QVERIFY(!replyId.isEmpty());
        controller.beginReply(replyId);
        QVERIFY(controller.inReply());
        QVERIFY(controller.pasteFromClipboard());
        QCOMPARE(controller.attachments()->rowCount(), 0);
        controller.sendText(QStringLiteral("thread caption"));
        QTRY_COMPARE_WITH_TIMEOUT(client.lastAttachmentReplyToForTest(),
                                  replyId, 15000);
        QTRY_COMPARE_WITH_TIMEOUT(controller.attachments()->rowCount(), 0,
                                  15000);
        QGuiApplication::clipboard()->setText(QStringLiteral(""));
    }

    void aQueuedPictureStaysWithItsThreadUntilSignOut()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        StagedImageStore staged;
        controller.setClient(&client);
        controller.attachments()->setStagedImages(&staged);
        const QString firstRoot = firstThreadRootId(client, kGeneral);
        const QString secondRoot = firstThreadRootId(client, kDevs);
        controller.openThread(kGeneral, firstRoot);
        QVERIFY(controller.attachments()->addImageData("image-bytes", QStringLiteral("image/png"),
                                                        1, 1).isEmpty());
        controller.attachments()->setSpoilerAt(0, true);

        controller.openThread(kDevs, secondRoot);
        QCOMPARE(controller.attachments()->rowCount(), 0);
        controller.close();
        controller.openThread(kGeneral, firstRoot);
        QCOMPARE(controller.attachments()->rowCount(), 1);
        QCOMPARE(controller.attachments()->entries().first().spoiler,
                 client.supportsSpoilerMedia());
        QCOMPARE(staged.count(), 1);

        controller.close();
        Q_EMIT client.loggedOut();
        QCOMPARE(staged.count(), 0);
    }

    void optInTraceDistinguishesFailureAndStaleResultsWithoutContent()
    {
        QStringList lines;
        threadTraceLines = &lines;
        priorThreadMessageHandler = qInstallMessageHandler(captureThreadTrace);
        const auto restore = qScopeGuard([&] {
            qInstallMessageHandler(priorThreadMessageHandler);
            priorThreadMessageHandler = nullptr;
            threadTraceLines = nullptr;
            qunsetenv("LIGHTNING_THREAD_TRACE");
        });

        MockMatrixClient client;
        QVERIFY(login(client));
        const QString root = firstThreadRootId(client, kGeneral);
        QVERIFY(!root.isEmpty());
        ThreadController ordinary;
        ordinary.setClient(&client);
        ordinary.openThread(kGeneral, root);
        QVERIFY(lines.isEmpty());

        qputenv("LIGHTNING_THREAD_TRACE", "1");
        ThreadController traced;
        traced.setClient(&client);
        traced.openThread(kGeneral, root);
        traced.tracePresentation(1, true, false, 420, 620, 137);
        Q_EMIT client.threadTimelineFailed(kDevs, root,
                                           QStringLiteral("private error /tmp/secret"));
        Q_EMIT client.threadTimelineFailed(kGeneral, root,
                                           QStringLiteral("network"));
        const QString log = lines.join(QLatin1Char('\n'));
        QVERIFY(log.contains(QStringLiteral("reason=stale_failure")));
        QVERIFY(log.contains(QStringLiteral("reason=session_failed")));
        QVERIFY(log.contains(QStringLiteral("generation=1")));
        QVERIFY(log.contains(QStringLiteral("receipt_scope=thread")));
        QVERIFY(log.contains(QStringLiteral(
            "thread_layout generation=1 preset=1 placement=main visible=false viewport=420x620 content_y=137")));
        QVERIFY(log.contains(matrix::e2ee::redactId(kGeneral)));
        QVERIFY(log.contains(matrix::e2ee::redactId(root)));
        QVERIFY(!log.contains(kGeneral));
        QVERIFY(!log.contains(root));
        QVERIFY(!log.contains(QStringLiteral("private error")));
        QVERIFY(!log.contains(QStringLiteral("/tmp/secret")));
    }
    void theRoomThreadUnreadHintFollowsTheOpenRoomAndClearsOnThreadRead()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        QCOMPARE(controller.roomThreadUnread(), 0);
        QSignalSpy changed(&controller, &ThreadController::roomThreadUnreadChanged);

        controller.handleCurrentRoomChanged(kGeneral);
        client.setRoomThreadUnreadForTest(kDevs, 2);
        QCOMPARE(controller.roomThreadUnread(), 0);

        client.setRoomThreadUnreadForTest(kGeneral, 1);
        QCOMPARE(controller.roomThreadUnread(), 1);
        client.setRoomThreadUnreadForTest(kGeneral, 2);
        QCOMPARE(controller.roomThreadUnread(), 2);
        QCOMPARE(changed.count(), 2);

        controller.handleCurrentRoomChanged(kDevs);
        QCOMPARE(controller.roomThreadUnread(), 2);
        controller.handleCurrentRoomChanged(kGeneral);
        QCOMPARE(controller.roomThreadUnread(), 2);

        QString root;
        QVERIFY(openFixtureThread(client, controller, kGeneral, &root));
        QTRY_COMPARE(controller.state(), ThreadController::Ready);
        controller.setViewerAtLatest(true);
        controller.markRead();
        QTRY_COMPARE(controller.roomThreadUnread(), 0);
    }

    // An edit addressed to the open thread lands in the thread's own list: the
    // mock keeps a separate copy under the composite thread id, which is what
    // TimelineModel::onEventEdited re-reads for a thread model. Editing only
    // the room copy would be overwritten by the stale thread copy.
    void anEditThroughTheOpenThreadLandsInTheThreadsOwnList()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        QString rootId;
        QVERIFY(openFixtureThread(client, controller, kGeneral, &rootId));

        const QString composite =
            MatrixClient::threadTimelineId(kGeneral, rootId);
        const auto before = client.timeline(composite);
        QVERIFY2(before.size() > 1,
                 "fixture assumption: the thread holds the root and a reply");
        const QString replyId = before.at(1).eventId;
        QVERIFY(!replyId.isEmpty());

        const QString edited = QStringLiteral("edited through the thread");
        client.editMessage(composite, replyId, edited);

        const auto after = client.timeline(composite);
        QCOMPARE(after.size(), before.size());
        const auto row = std::find_if(
            after.cbegin(), after.cend(),
            [&](const TimelineEvent &e) { return e.eventId == replyId; });
        QVERIFY2(row != after.cend(),
                 "the edited reply left the thread timeline entirely");
        QCOMPARE(row->body, edited);
    }

    void replyCountIsRepliesNotRows()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        QString rootId;
        QVERIFY(openFixtureThread(client, controller, kGeneral, &rootId));

        int repliesInRoom = 0;
        for (const auto &e : client.timeline(kGeneral))
            if (e.threadRootId == rootId)
                ++repliesInRoom;
        QVERIFY2(repliesInRoom > 0, "fixture assumption: the thread has replies");
        QCOMPARE(controller.replyCount(), repliesInRoom);

        const int rowsBefore = controller.model()->property("count").toInt();
        const int realBefore = controller.model()->property("realCount").toInt();
        QCOMPARE(controller.replyCount(), realBefore - 1);

        TimelineEvent divider;
        divider.type = TimelineEvent::DateDivider;
        divider.itemId = QStringLiteral("uid-divider");
        divider.roomId = MatrixClient::threadTimelineId(kGeneral, rootId);
        divider.timestamp = QDateTime::currentDateTimeUtc();
        QVERIFY(divider.isVirtual());
        client.appendEventForTest(divider.roomId, divider);

        QCOMPARE(controller.model()->property("count").toInt(), rowsBefore + 1);
        QCOMPARE(controller.model()->property("realCount").toInt(), realBefore);
        QCOMPARE(controller.replyCount(), repliesInRoom);
    }

    void theSdkSummaryWinsAndItsArrivalIsAnnounced()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        QString rootId;
        QVERIFY(openFixtureThread(client, controller, kGeneral, &rootId));

        const int loaded = controller.replyCount();
        QVERIFY2(loaded > 0, "fixture assumption: the thread has loaded replies");

        const int serverSays = loaded + 40;
        QSignalSpy spy(&controller, &ThreadController::replyCountChanged);
        const QString composite =
            MatrixClient::threadTimelineId(kGeneral, rootId);
        const auto thread = client.timeline(composite);
        const int rootIndex = static_cast<int>(std::distance(
            thread.cbegin(),
            std::find_if(thread.cbegin(), thread.cend(),
                         [&](const TimelineEvent &e) {
                             return e.eventId == rootId;
                         })));
        QVERIFY2(rootIndex < thread.size(),
                 "fixture assumption: the root is a row of the thread");
        TimelineEvent updated = thread.at(rootIndex);
        QCOMPARE(updated.threadReplyCount, -1);
        updated.threadReplyCount = serverSays;
        client.changeEventAtForTest(composite, rootIndex, updated);

        QCOMPARE(controller.replyCount(), serverSays);
        QCOMPARE(spy.count(), 1);

        client.changeEventAtForTest(composite, rootIndex, updated);
        QCOMPARE(spy.count(), 1);
    }

    void theRoomSummaryAnnouncesItselfWhenTheRootRowIsNotLoaded()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        QString rootId;
        QVERIFY(openFixtureThread(client, controller, kGeneral, &rootId));

        const QString composite =
            MatrixClient::threadTimelineId(kGeneral, rootId);
        QList<TimelineEvent> repliesOnly = client.timeline(composite);
        repliesOnly.removeIf(
            [&](const TimelineEvent &e) { return e.eventId == rootId; });
        client.resetTimelineForTest(composite, repliesOnly, 0);
        const int loaded = controller.replyCount();

        const auto room = client.timeline(kGeneral);
        const int rootIndex = static_cast<int>(std::distance(
            room.cbegin(),
            std::find_if(room.cbegin(), room.cend(), [&](const TimelineEvent &e) {
                return e.eventId == rootId;
            })));
        QVERIFY(rootIndex < room.size());
        QSignalSpy spy(&controller, &ThreadController::replyCountChanged);
        TimelineEvent updated = room.at(rootIndex);
        updated.threadReplyCount = loaded + 40;
        client.changeEventAtForTest(kGeneral, rootIndex, updated);

        QCOMPARE(spy.count(), 1);
        QCOMPARE(controller.replyCount(), loaded + 40);
    }

    void aStaleSummaryNeverUndercutsTheRepliesOnScreen()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        QString rootId;
        QVERIFY(openFixtureThread(client, controller, kGeneral, &rootId));

        const QString composite =
            MatrixClient::threadTimelineId(kGeneral, rootId);
        const auto thread = client.timeline(composite);
        const int rootIndex = static_cast<int>(std::distance(
            thread.cbegin(),
            std::find_if(thread.cbegin(), thread.cend(),
                         [&](const TimelineEvent &e) {
                             return e.eventId == rootId;
                         })));
        QVERIFY2(rootIndex < thread.size(), "fixture assumption: the root is a row");

        const int loaded = controller.replyCount();
        QVERIFY2(loaded >= 2, "fixture assumption: at least two replies");

        TimelineEvent stale = thread.at(rootIndex);
        stale.threadReplyCount = loaded - 1;
        client.changeEventAtForTest(composite, rootIndex, stale);

        QCOMPARE(controller.replyCount(), loaded);

        TimelineEvent ahead = stale;
        ahead.threadReplyCount = loaded + 40;
        client.changeEventAtForTest(composite, rootIndex, ahead);
        QCOMPARE(controller.replyCount(), loaded + 40);
    }

    void aRootRowChangedInPlaceAnnouncesItself()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        QString rootId;
        QVERIFY(openFixtureThread(client, controller, kGeneral, &rootId));

        const QString composite =
            MatrixClient::threadTimelineId(kGeneral, rootId);
        const auto thread = client.timeline(composite);
        const int rootIndex = static_cast<int>(std::distance(
            thread.cbegin(),
            std::find_if(thread.cbegin(), thread.cend(),
                         [&](const TimelineEvent &e) {
                             return e.eventId == rootId;
                         })));
        QVERIFY2(rootIndex < thread.size(), "fixture assumption: the root is a row");

        QSignalSpy rootSpy(&controller, &ThreadController::rootInfoChanged);
        QSignalSpy countSpy(controller.model(), &TimelineModel::countChanged);

        TimelineEvent decrypted = thread.at(rootIndex);
        decrypted.body = QStringLiteral("the key finally arrived");
        client.changeEventAtForTest(composite, rootIndex, decrypted);

        QCOMPARE(rootSpy.count(), 1);
        QCOMPARE(controller.rootInfo().value(QStringLiteral("body")).toString(),
                 decrypted.body);
        QCOMPARE(countSpy.count(), 0);

        const int replyIndex = rootIndex == 0 ? 1 : 0;
        TimelineEvent reply = thread.at(replyIndex);
        QVERIFY(reply.eventId != rootId);
        reply.body = QStringLiteral("a reply changed, not the root");
        client.changeEventAtForTest(composite, replyIndex, reply);
        QCOMPARE(rootSpy.count(), 1);
    }

    void anEditedRootAnnouncesItself()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        QString rootId;
        QVERIFY(openFixtureThread(client, controller, kGeneral, &rootId));
        const QString composite =
            MatrixClient::threadTimelineId(kGeneral, rootId);
        QVERIFY2(controller.model()->rowForStableId(rootId) >= 0,
                 "fixture assumption: the root is a row");

        QSignalSpy rootSpy(&controller, &ThreadController::rootInfoChanged);
        client.editMessage(composite, rootId,
                           QStringLiteral("closed: the root"));
        QVERIFY(rootSpy.count() >= 1);
        QCOMPARE(controller.rootInfo().value(QStringLiteral("body")).toString(),
                 QStringLiteral("closed: the root"));
    }

    void aRootReadFromTheRoomTimelineKeepsItsSpoilersHidden()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        controller.model()->setMentionStyle(
            QStringLiteral("#111111"), QStringLiteral("#222222"),
            QStringLiteral("#333333"), QStringLiteral("#444444"), false);
        QString rootId;
        QVERIFY(openFixtureThread(client, controller, kGeneral, &rootId));
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        const QString threadId = MatrixClient::threadTimelineId(kGeneral, rootId);
        QList<TimelineEvent> replies = client.timeline(threadId);
        replies.removeIf([&](const TimelineEvent &e) { return e.eventId == rootId; });
        client.resetTimelineForTest(threadId, replies, 0);
        QVERIFY(controller.model()->rowForStableId(rootId) < 0);

        const auto room = client.timeline(kGeneral);
        int rootIndex = -1;
        for (int i = 0; i < room.size(); ++i) {
            if (room.at(i).eventId == rootId)
                rootIndex = i;
        }
        QVERIFY2(rootIndex >= 0, "fixture assumption: the root is a room row");
        TimelineEvent root = room.at(rootIndex);
        root.formattedBody = QStringLiteral(
            "visible <span data-mx-spoiler>secret</span>");
        client.changeEventAtForTest(kGeneral, rootIndex, root);

        const QString html =
            controller.rootInfo().value(QStringLiteral("formattedBody")).toString();
        QVERIFY2(html.contains(QStringLiteral(";color:#333333")), qPrintable(html));
    }

    void mockBackendSupportsThreadTimelines()
    {
        MockMatrixClient client;
        ThreadController controller;
        QVERIFY(!controller.supported());
        controller.setClient(&client);
        QVERIFY(controller.supported());
    }

    void aFailedSlashJoinInAThreadIsReportedNotSwallowed()
    {
        JoinOpClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        QString rootId;
        QVERIFY(openFixtureThread(client, controller, kGeneral, &rootId));
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);

        controller.sendText(QStringLiteral("/join #gone:example.org"));
        QVERIFY(controller.commandError().isEmpty());

        Q_EMIT client.roomJoinFinished(99, false, QString(),
                                       QStringLiteral("not_found"));
        QVERIFY(controller.commandError().isEmpty());

        Q_EMIT client.roomJoinFinished(55, false, QString(),
                                       QStringLiteral("not_found"));
        QVERIFY(controller.commandError().contains(
            QStringLiteral("No room with that address")));

        controller.setText(QString());
        client.nextJoinOp = 0;
        controller.sendText(QStringLiteral("/join #gone:example.org"));
        QVERIFY(controller.commandError().contains(
            QStringLiteral("Could not reach the server")));
    }

    void reopenResubscribesTheOpenThreadInPlace()
    {
        VoiceHoldingClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        controller.reopen();
        QCOMPARE(controller.state(), ThreadController::Closed);

        QString rootId;
        QVERIFY(openFixtureThread(client, controller, kGeneral, &rootId));
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        controller.setText(QStringLiteral("half a reply"));
        QTemporaryFile voice;
        voice.setAutoRemove(false);
        QVERIFY(voice.open());
        voice.write("x");
        voice.close();
        controller.sendVoiceMessage(voice.fileName(),
                                    QStringLiteral("audio/ogg"), 1500, {});
        QVERIFY(QFileInfo::exists(voice.fileName()));

        QSignalSpy stateSpy(&controller, &ThreadController::stateChanged);
        controller.reopen();
        QVERIFY(stateSpy.count() >= 1);
        QCOMPARE(controller.rootEventId(), rootId);
        QCOMPARE(controller.text(), QStringLiteral("half a reply"));
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        QVERIFY(QFileInfo::exists(voice.fileName()));
        Q_EMIT client.attachmentQueueFinished(777, kGeneral, true, QString(),
            true, QStringLiteral("txn-%1").arg(777));
        QVERIFY(!QFileInfo::exists(voice.fileName()));
    }

    void openThreadLoadsRootFirstAndRepliesOnly()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);

        const QString rootId = firstThreadRootId(client, kGeneral);
        QVERIFY(!rootId.isEmpty());

        QSignalSpy stateSpy(&controller, &ThreadController::stateChanged);
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        QVERIFY(stateSpy.count() >= 2);

        auto *model = controller.model();
        QCOMPARE(model->roomId(),
                 MatrixClient::threadTimelineId(kGeneral, rootId));
        QVERIFY(model->rowCount() >= 3);

        int rootRows = 0;
        for (int row = 0; row < model->rowCount(); ++row) {
            const QModelIndex idx = model->index(row, 0);
            const QString eventId =
                model->data(idx, TimelineModel::EventIdRole).toString();
            const QString threadRootId =
                model->data(idx, TimelineModel::ThreadRootIdRole).toString();
            if (eventId == rootId) {
                ++rootRows;
                QCOMPARE(row, 0);
            } else {
                QCOMPARE(threadRootId, rootId);
            }
        }
        QCOMPARE(rootRows, 1);
    }

    void closingAThreadKeepsItsRowsUntilTheNextTurn()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        const QString rootId = firstThreadRootId(client, kGeneral);
        QVERIFY(!rootId.isEmpty());
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        auto *model = controller.model();
        const int rows = model->rowCount();
        QVERIFY(rows >= 3);

        controller.close();
        QCOMPARE(controller.state(), ThreadController::Closed);
        QCOMPARE(model->rowCount(), rows);
        QTRY_COMPARE_WITH_TIMEOUT(model->rowCount(), 0, kSignalTimeoutMs);

        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        QCOMPARE(model->rowCount(), rows);
        controller.close();
        QCOMPARE(model->rowCount(), rows);
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        QCOMPARE(model->rowCount(), rows);

        // Reopening a different thread before the deferred clear drains
        // must not let that clear wipe the new thread.
        const QString otherRoot = firstThreadRootId(client, kDevs);
        QVERIFY(!otherRoot.isEmpty());
        controller.close();
        controller.openThread(kDevs, otherRoot);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        QCOMPARE(controller.rootEventId(), otherRoot);
        QCOMPARE(model->roomId(),
                 MatrixClient::threadTimelineId(kDevs, otherRoot));
        QCOMPARE(model->rowCount(),
                 int(client.timeline(
                         MatrixClient::threadTimelineId(kDevs, otherRoot))
                         .size()));
        QVERIFY(model->rowCount() > 0);
    }

    void roomModelReportsThreadRoles()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        const QString rootId = firstThreadRootId(client, kGeneral);
        QVERIFY(!rootId.isEmpty());

        TimelineModel room;
        room.setClient(&client);
        room.setRoomId(kGeneral);

        bool sawRoot = false;
        for (int row = 0; row < room.rowCount(); ++row) {
            const QModelIndex idx = room.index(row, 0);
            if (room.data(idx, TimelineModel::EventIdRole).toString() != rootId)
                continue;
            sawRoot = true;
            QVERIFY(room.data(idx, TimelineModel::IsThreadRootRole).toBool());
            QCOMPARE(room.data(idx, TimelineModel::ThreadReplyCountRole).toInt(),
                     2);
        }
        QVERIFY(sawRoot);
    }

    void unknownRootFails()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);

        controller.openThread(kGeneral, QStringLiteral("$missing:mock.local"));
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Failed,
                                  kSignalTimeoutMs);
        QCOMPARE(controller.failureCategory(), QStringLiteral("unknown_root"));
        QCOMPARE(controller.model()->rowCount(), 0);
    }

    void threadSwitchReplacesContent()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);

        const QString firstRoot = firstThreadRootId(client, kGeneral);
        QVERIFY(!firstRoot.isEmpty());
        controller.openThread(kGeneral, firstRoot);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);

        const QString secondRoot = client.timeline(kGeneral).first().eventId;
        QVERIFY(secondRoot != firstRoot);
        client.sendThreadReply(kGeneral, secondRoot,
                               QStringLiteral("new thread reply"));

        controller.openThread(kGeneral, secondRoot);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        QCOMPARE(controller.rootEventId(), secondRoot);
        QCOMPARE(controller.model()->roomId(),
                 MatrixClient::threadTimelineId(kGeneral, secondRoot));
        const QStringList loaded = bodies(*controller.model());
        QVERIFY(loaded.contains(QStringLiteral("new thread reply")));
        for (int row = 0; row < controller.model()->rowCount(); ++row) {
            const QString threadRootId = controller.model()
                ->data(controller.model()->index(row, 0),
                       TimelineModel::ThreadRootIdRole)
                .toString();
            QVERIFY(threadRootId.isEmpty() || threadRootId == secondRoot);
        }
    }

    void roomSwitchClosesThread()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);

        const QString rootId = firstThreadRootId(client, kGeneral);
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);

        controller.handleCurrentRoomChanged(kGeneral);
        QCOMPARE(controller.state(), ThreadController::Ready);

        controller.handleCurrentRoomChanged(kDm);
        QCOMPARE(controller.state(), ThreadController::Closed);
        QCOMPARE(controller.model()->rowCount(), 0);
        QVERIFY(controller.roomId().isEmpty());
    }

    void sendTextCreatesThreadReplyOnly()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);

        const QString rootId = firstThreadRootId(client, kGeneral);
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        const int threadRowsBefore = controller.model()->rowCount();

        controller.sendText(QStringLiteral("  sent from panel  "));

        QTRY_COMPARE_WITH_TIMEOUT(controller.model()->rowCount(),
                                  threadRowsBefore + 1, kSignalTimeoutMs);
        const QModelIndex last =
            controller.model()->index(controller.model()->rowCount() - 1, 0);
        QCOMPARE(controller.model()
                     ->data(last, TimelineModel::BodyRole).toString(),
                 QStringLiteral("sent from panel"));
        QCOMPARE(controller.model()
                     ->data(last, TimelineModel::ThreadRootIdRole).toString(),
                 rootId);

        int roomOccurrences = 0;
        for (const auto &e : client.timeline(kGeneral)) {
            if (e.body == QLatin1String("sent from panel")) {
                ++roomOccurrences;
                QCOMPARE(e.threadRootId, rootId);
            }
        }
        QCOMPARE(roomOccurrences, 1);

        const int rows = controller.model()->rowCount();
        controller.sendText(QStringLiteral("   "));
        QCOMPARE(controller.model()->rowCount(), rows);
    }

    void encryptedThreadLoadsWithUndecryptableReply()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);

        const QString rootId = firstThreadRootId(client, kDevs);
        QVERIFY(!rootId.isEmpty());
        controller.openThread(kDevs, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);

        auto *model = controller.model();
        QCOMPARE(model->rowCount(), 3);
        QVERIFY(model->data(model->index(0, 0),
                            TimelineModel::IsEncryptedRole).toBool());
        bool sawUndecryptable = false;
        for (int row = 0; row < model->rowCount(); ++row) {
            const QModelIndex idx = model->index(row, 0);
            if (model->data(idx, TimelineModel::UndecryptableRole).toBool()) {
                sawUndecryptable = true;
                QCOMPARE(model->data(idx, TimelineModel::ErrorKindRole)
                             .toString(),
                         QStringLiteral("session_missing"));
            }
        }
        QVERIFY(sawUndecryptable);
    }

    void participantsAreDeduplicated()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);

        const QString rootId = firstThreadRootId(client, kGeneral);
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        controller.sendText(QStringLiteral("one"));
        controller.sendText(QStringLiteral("two"));

        const QStringList participants = controller.participants();
        QCOMPARE(participants.count(QStringLiteral("@alice:mock.local")), 1);
        QVERIFY(participants.contains(QStringLiteral("@carol:mock.local")));
        for (const auto &p : participants)
            QCOMPARE(participants.count(p), 1);
    }

    void replyStateTargetsLoadedThreadEventsOnly()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);

        const QString rootId = firstThreadRootId(client, kGeneral);
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        QVERIFY(!controller.inReply());

        controller.beginReply(QStringLiteral("$not-in-thread:mock.local"));
        QVERIFY(!controller.inReply());

        controller.beginReply(rootId);
        QVERIFY(!controller.inReply());

        auto *model = controller.model();
        const QString replyId = model
            ->data(model->index(1, 0), TimelineModel::EventIdRole).toString();
        QSignalSpy replySpy(&controller, &ThreadController::replyStateChanged);
        controller.beginReply(replyId);
        QVERIFY(controller.inReply());
        QCOMPARE(controller.replyToEventId(), replyId);
        QVERIFY(!controller.replyToSender().isEmpty());
        QVERIFY(!controller.replyToPreview().isEmpty());
        QCOMPARE(replySpy.count(), 1);

        controller.cancelReply();
        QVERIFY(!controller.inReply());
        QCOMPARE(replySpy.count(), 2);
    }

    void aRedactedReplyTargetIsCleared()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);

        const QString rootId = firstThreadRootId(client, kGeneral);
        QVERIFY(!rootId.isEmpty());
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);

        auto *model = controller.model();
        const QString replyId = model
            ->data(model->index(1, 0), TimelineModel::EventIdRole).toString();
        controller.beginReply(replyId);
        QVERIFY(controller.inReply());
        QVERIFY(!controller.replyToPreview().isEmpty());

        QSignalSpy replySpy(&controller, &ThreadController::replyStateChanged);
        Q_EMIT client.eventRedacted(kGeneral, replyId);
        QVERIFY2(!controller.inReply(),
                 "a reply target removed by redaction stayed armed");
        QVERIFY(controller.replyToPreview().isEmpty());
        QVERIFY(replySpy.count() >= 1);
    }

    void replyComposerShowsTextAndVoicePreviewsAndConcealsSpoilers()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        QString rootId;
        QVERIFY(openFixtureThread(client, controller, kGeneral, &rootId));
        QTRY_COMPARE(controller.state(), ThreadController::Ready);
        const QString thread = MatrixClient::threadTimelineId(kGeneral, rootId);

        TimelineEvent event;
        event.type = TimelineEvent::TextMessage;
        event.threadRootId = rootId;
        event.eventId = QStringLiteral("$plain");
        event.body = QStringLiteral("ordinary reply");
        client.appendEventForTest(thread, event);
        controller.beginReply(event.eventId);
        QCOMPARE(controller.replyToPreview(), event.body);

        event.eventId = QStringLiteral("$spoiler");
        event.body = QStringLiteral("a hidden ending b");
        event.formattedBody = QStringLiteral("a <span data-mx-spoiler>hidden ending</span> b");
        client.appendEventForTest(thread, event);
        controller.beginReply(event.eventId);
        QCOMPARE(controller.replyToPreview(), QStringLiteral("a \u2588\u2588\u2588\u2588\u2588 b"));

        event.eventId = QStringLiteral("$voice");
        event.type = TimelineEvent::Audio;
        event.mediaIsVoice = true;
        event.body = QStringLiteral("voice.ogg");
        event.formattedBody.clear();
        client.appendEventForTest(thread, event);
        controller.beginReply(event.eventId);
        QCOMPARE(controller.replyToPreview(),
                 QCoreApplication::translate("EventPreview", "Voice message"));
    }

    void sendWithReplyTargetCreatesRichThreadReply()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);

        const QString rootId = firstThreadRootId(client, kGeneral);
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        auto *model = controller.model();
        const QString replyId = model
            ->data(model->index(1, 0), TimelineModel::EventIdRole).toString();
        const int rowsBefore = model->rowCount();

        controller.beginReply(replyId);
        controller.sendText(QStringLiteral("rich reply body"));
        QVERIFY(!controller.inReply());

        QTRY_COMPARE_WITH_TIMEOUT(model->rowCount(), rowsBefore + 1,
                                  kSignalTimeoutMs);
        const QModelIndex last = model->index(model->rowCount() - 1, 0);
        QCOMPARE(model->data(last, TimelineModel::ThreadRootIdRole).toString(),
                 rootId);
        QCOMPARE(model->data(last, TimelineModel::ReplyToEventIdRole).toString(),
                 replyId);
        QVERIFY(!model->data(last, TimelineModel::ReplyToPreviewRole)
                     .toString().isEmpty());

        controller.sendText(QStringLiteral("plain follow-up"));
        QTRY_COMPARE_WITH_TIMEOUT(model->rowCount(), rowsBefore + 2,
                                  kSignalTimeoutMs);
        const QModelIndex plain = model->index(model->rowCount() - 1, 0);
        QCOMPARE(model->data(plain, TimelineModel::ReplyToEventIdRole)
                     .toString(), QString{});
        QCOMPARE(model->data(plain, TimelineModel::ThreadRootIdRole).toString(),
                 rootId);
    }

    void lifecycleTransitionsClearReplyState()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);

        const QString rootId = firstThreadRootId(client, kGeneral);
        auto arm = [&] {
            controller.openThread(kGeneral, rootId);
            QTRY_COMPARE_WITH_TIMEOUT(controller.state(),
                                      ThreadController::Ready,
                                      kSignalTimeoutMs);
            auto *model = controller.model();
            controller.beginReply(model
                ->data(model->index(1, 0), TimelineModel::EventIdRole)
                .toString());
            QVERIFY(controller.inReply());
        };

        arm();
        controller.close();
        QVERIFY(!controller.inReply());

        arm();
        controller.handleCurrentRoomChanged(kDm);
        QVERIFY(!controller.inReply());

        arm();
        const QString secondRoot = client.timeline(kGeneral).first().eventId;
        client.sendThreadReply(kGeneral, secondRoot, QStringLiteral("seed"));
        controller.openThread(kGeneral, secondRoot);
        QVERIFY(!controller.inReply());
    }

    void followStateTracksSubscription()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);

        const QString rootId = firstThreadRootId(client, kGeneral);
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        // The mock answers synchronously: supported, not subscribed.
        QVERIFY(controller.followSupported());
        QVERIFY(!controller.followed());
        QVERIFY(!controller.followBusy());

        controller.setFollowed(true);
        QTRY_COMPARE_WITH_TIMEOUT(controller.followed(), true,
                                  kSignalTimeoutMs);
        QVERIFY(!controller.followBusy());

        Q_EMIT client.threadSubscriptionState(
            kGeneral, QStringLiteral("$other:mock.local"), true, false, false);
        QVERIFY(controller.followed());

        controller.setFollowed(false);
        QTRY_COMPARE_WITH_TIMEOUT(controller.followed(), false,
                                  kSignalTimeoutMs);

        // Persists across reopen (the mock's map stands in for MSC4306 server
        // state).
        controller.setFollowed(true);
        QTRY_COMPARE_WITH_TIMEOUT(controller.followed(), true,
                                  kSignalTimeoutMs);
        controller.close();
        QVERIFY(!controller.followSupported());
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.followed(), true,
                                  kSignalTimeoutMs);
    }

    void threadListListsAndFollowsActivity()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);

        controller.openList(kGeneral);
        QTRY_COMPARE_WITH_TIMEOUT(controller.listLoading(), false,
                                  kSignalTimeoutMs);
        QVERIFY(controller.listOpen());
        QVERIFY(controller.listEndReached());
        QVERIFY(!controller.listFailed());
        QCOMPARE(controller.threadList().size(), 1);
        const QVariantMap entry = controller.threadList().first().toMap();
        QCOMPARE(entry.value(QStringLiteral("rootEventId")).toString(),
                 firstThreadRootId(client, kGeneral));
        QCOMPARE(entry.value(QStringLiteral("replyCount")).toInt(), 2);
        QVERIFY(!entry.value(QStringLiteral("latestPreview"))
                     .toString().isEmpty());

        const QString secondRoot = client.timeline(kGeneral).first().eventId;
        client.sendThreadReply(kGeneral, secondRoot,
                               QStringLiteral("fresh thread"));
        QTRY_COMPARE_WITH_TIMEOUT(controller.threadList().size(), 2,
                                  kSignalTimeoutMs);
        QCOMPARE(controller.threadList().first().toMap()
                     .value(QStringLiteral("rootEventId")).toString(),
                 secondRoot);

        controller.handleCurrentRoomChanged(kDm);
        QVERIFY(!controller.listOpen());
        QVERIFY(controller.threadList().isEmpty());
    }

    void composerThreadListSharesSubscriptionWithoutOpeningPanel()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        controller.handleCurrentRoomChanged(kGeneral);
        controller.requestComposerList(kGeneral);
        QTRY_VERIFY(!controller.listLoading());
        QVERIFY(!controller.listOpen());
        QCOMPARE(controller.threadList().size(), 1);
        QVERIFY(!controller.active());

        controller.openList(kGeneral);
        QVERIFY(controller.listOpen());
        controller.closeList();
        QVERIFY(!controller.listOpen());
        QCOMPARE(controller.threadList().size(), 1);
        const QString secondRoot = client.timeline(kGeneral).first().eventId;
        client.sendThreadReply(kGeneral, secondRoot, QStringLiteral("fresh thread"));
        QTRY_COMPARE(controller.threadList().size(), 2);
        QCOMPARE(controller.threadList().first().toMap()
                     .value(QStringLiteral("rootEventId")).toString(), secondRoot);

        const QVariantList stale = controller.threadList();
        controller.handleCurrentRoomChanged(kDm);
        QVERIFY(!controller.listOpen());
        QVERIFY(controller.threadList().isEmpty());
        Q_EMIT client.threadListUpdated(kGeneral, stale, true, false);
        QVERIFY(controller.threadList().isEmpty());

        controller.handleCurrentRoomChanged(kGeneral);
        controller.requestComposerList(kGeneral);
        QTRY_COMPARE(controller.threadList().size(), 2);
        controller.openList(kGeneral);
        controller.closeComposerList();
        QVERIFY(controller.listOpen());
        QCOMPARE(controller.threadList().size(), 2);
        controller.closeList();
        QVERIFY(controller.threadList().isEmpty());
    }

    void composerListReopensAfterTheClientServesAnotherRoom()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        controller.handleCurrentRoomChanged(kGeneral);
        controller.requestComposerList(kGeneral);
        QTRY_VERIFY_WITH_TIMEOUT(!controller.listLoading(), kSignalTimeoutMs);
        QCOMPARE(controller.threadList().size(), 1);

        // Another pane moves the client's single list to its own room.
        client.openThreadList(kDm);
        QTRY_VERIFY_WITH_TIMEOUT(controller.listFailed(), kSignalTimeoutMs);
        QVERIFY(controller.threadList().isEmpty());

        // The local room alone must not short-circuit the re-request: with the
        // client back on this room, a new reply reaches the list again.
        controller.requestComposerList(kGeneral);
        QTRY_VERIFY_WITH_TIMEOUT(!controller.listFailed(), kSignalTimeoutMs);
        const QString root = client.timeline(kGeneral).first().eventId;
        client.sendThreadReply(kGeneral, root, QStringLiteral("fresh thread"));
        QTRY_COMPARE_WITH_TIMEOUT(controller.threadList().size(), 2,
                                  kSignalTimeoutMs);

        // A client-side close displaces the controller just the same.
        client.closeThreadList();
        QTRY_VERIFY_WITH_TIMEOUT(controller.listFailed(), kSignalTimeoutMs);
        controller.requestComposerList(kGeneral);
        QTRY_VERIFY_WITH_TIMEOUT(!controller.listFailed(), kSignalTimeoutMs);
        client.sendThreadReply(kGeneral, root, QStringLiteral("after close"));
        QTRY_COMPARE_WITH_TIMEOUT(controller.threadList().size(), 2,
                                  kSignalTimeoutMs);
    }

    void composerListsReopenAcrossPanesWithoutClosingAnotherRoomsList()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController general;
        ThreadController dm;
        general.setClient(&client);
        dm.setClient(&client);
        general.handleCurrentRoomChanged(kGeneral);
        dm.handleCurrentRoomChanged(kDm);

        general.requestComposerList(kGeneral);
        QTRY_VERIFY_WITH_TIMEOUT(!general.listLoading(), kSignalTimeoutMs);
        QCOMPARE(general.threadList().size(), 1);

        dm.requestComposerList(kDm);
        QTRY_VERIFY_WITH_TIMEOUT(!dm.listLoading(), kSignalTimeoutMs);
        QTRY_VERIFY_WITH_TIMEOUT(general.listFailed(), kSignalTimeoutMs);
        QVERIFY(general.threadList().isEmpty());

        general.requestComposerList(kGeneral);
        QTRY_VERIFY_WITH_TIMEOUT(!general.listFailed(), kSignalTimeoutMs);
        QTRY_VERIFY_WITH_TIMEOUT(dm.listFailed(), kSignalTimeoutMs);
        const QString generalRoot = client.timeline(kGeneral).first().eventId;
        client.sendThreadReply(kGeneral, generalRoot,
                               QStringLiteral("fresh general thread"));
        QTRY_COMPARE_WITH_TIMEOUT(general.threadList().size(), 2,
                                  kSignalTimeoutMs);

        dm.requestComposerList(kDm);
        QTRY_VERIFY_WITH_TIMEOUT(!dm.listFailed(), kSignalTimeoutMs);
        QStringList dmRoots;
        for (const auto &event : client.timeline(kDm))
            dmRoots.append(event.eventId);
        QVERIFY(dmRoots.size() >= 2);
        client.sendThreadReply(kDm, dmRoots.first(), QStringLiteral("dm one"));
        QTRY_COMPARE_WITH_TIMEOUT(dm.threadList().size(), 1, kSignalTimeoutMs);

        // The first pane holds a stale room record, not the live client one:
        // closing it must leave the second pane's list alone.
        general.closeComposerList();
        QVERIFY(!dm.listFailed());
        client.sendThreadReply(kDm, dmRoots.last(), QStringLiteral("dm two"));
        QTRY_COMPARE_WITH_TIMEOUT(dm.threadList().size(), 2, kSignalTimeoutMs);
    }

    void readingAThreadClearsItsDotWithoutThePanelOpen()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        controller.handleCurrentRoomChanged(kGeneral);
        controller.requestComposerList(kGeneral);
        QTRY_VERIFY_WITH_TIMEOUT(!controller.listLoading(), kSignalTimeoutMs);
        QVERIFY(!controller.listOpen());

        const QString rootId = firstThreadRootId(client, kGeneral);
        QVERIFY(!rootId.isEmpty());
        const auto events = client.timeline(kGeneral);
        int rootRow = -1;
        for (int i = 0; i < events.size(); ++i) {
            if (events.at(i).eventId == rootId)
                rootRow = i;
        }
        QVERIFY(rootRow >= 0);
        TimelineEvent root = events.at(rootRow);
        root.isThreadRoot = true;
        root.threadUnread = true;
        root.threadLatestTimestamp = QDateTime::currentDateTimeUtc().addSecs(-3600);
        client.changeEventAtForTest(kGeneral, rootRow, root);
        QVariantMap entry;
        entry.insert(QStringLiteral("rootEventId"), rootId);
        entry.insert(QStringLiteral("rootTimestamp"), root.timestamp);
        entry.insert(QStringLiteral("latestTimestamp"), root.threadLatestTimestamp);
        Q_EMIT client.threadListUpdated(kGeneral, {entry}, true, false);
        const auto unread = [&controller, &rootId] {
            for (const QVariant &e : controller.threadList()) {
                const QVariantMap map = e.toMap();
                if (map.value(QStringLiteral("rootEventId")).toString() == rootId)
                    return map.value(QStringLiteral("unread")).toBool();
            }
            return false;
        };
        QVERIFY(unread());

        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        controller.setViewerAtLatest(true);
        controller.markRead();
        QTRY_VERIFY_WITH_TIMEOUT(client.markThreadReadCallsForTest() >= 1,
                                 kSignalTimeoutMs);
        // No Threads panel is open; the composer's shared list still refreshes.
        QTRY_VERIFY_WITH_TIMEOUT(!unread(), kSignalTimeoutMs);
        QVERIFY(!controller.listOpen());
    }

    void markReadDeduplicatesPerLatestReply()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);

        const QString rootId = firstThreadRootId(client, kGeneral);
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);

        controller.setViewerAtLatest(true);
        controller.markRead();
        controller.markRead();
        controller.markRead();
        QCOMPARE(client.markThreadReadCallsForTest(), 1);

        controller.sendText(QStringLiteral("advance latest"));
        QTRY_VERIFY_WITH_TIMEOUT(
            controller.model()->rowCount() >= 4, kSignalTimeoutMs);
        controller.markRead();
        controller.markRead();
        QCOMPARE(client.markThreadReadCallsForTest(), 2);
        QCOMPARE(controller.state(), ThreadController::Ready);
    }

    void openingAThreadClearsItsUnreadDotInTheListWithoutANewRootSummary()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        controller.openList(kGeneral);
        QTRY_COMPARE_WITH_TIMEOUT(controller.listLoading(), false,
                                  kSignalTimeoutMs);

        const QString rootId = firstThreadRootId(client, kGeneral);
        QVERIFY(!rootId.isEmpty());
        const auto events = client.timeline(kGeneral);
        int rootRow = -1;
        for (int i = 0; i < events.size(); ++i) {
            if (events.at(i).eventId == rootId)
                rootRow = i;
        }
        QVERIFY(rootRow >= 0);
        TimelineEvent root = events.at(rootRow);
        root.isThreadRoot = true;
        root.threadUnread = true;
        root.threadLatestTimestamp = QDateTime::currentDateTimeUtc().addSecs(-3600);
        client.changeEventAtForTest(kGeneral, rootRow, root);
        QVariantMap entry;
        entry.insert(QStringLiteral("rootEventId"), rootId);
        entry.insert(QStringLiteral("rootTimestamp"), root.timestamp);
        entry.insert(QStringLiteral("latestTimestamp"), root.threadLatestTimestamp);
        Q_EMIT client.threadListUpdated(kGeneral, {entry}, true, false);
        const auto unread = [&controller, &rootId] {
            for (const QVariant &e : controller.threadList()) {
                const QVariantMap map = e.toMap();
                if (map.value(QStringLiteral("rootEventId")).toString() == rootId)
                    return map.value(QStringLiteral("unread")).toBool();
            }
            return false;
        };
        QVERIFY(unread());

        // The backend acknowledges the thread receipt but does not re-emit the root
        // with a fresh summary: the dot must still go.
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        controller.setViewerAtLatest(true);
        controller.markRead();
        QTRY_VERIFY_WITH_TIMEOUT(client.markThreadReadCallsForTest() >= 1,
                                 kSignalTimeoutMs);
        QTRY_VERIFY_WITH_TIMEOUT(!unread(), kSignalTimeoutMs);
    }

    void markReadNowSendsTheThreadReceiptOnRequest()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        const QString rootId = firstThreadRootId(client, kGeneral);
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        controller.setViewerAtLatest(false);
        controller.markRead();
        QCOMPARE(client.markThreadReadCallsForTest(), 0);
        QVERIFY(QMetaObject::invokeMethod(&controller, "markReadNow"));
        QCOMPARE(client.markThreadReadCallsForTest(), 1);
        QVERIFY(QMetaObject::invokeMethod(&controller, "markReadNow"));
        QCOMPARE(client.markThreadReadCallsForTest(), 1);
    }

    void threadReadReachesTheBellOnlyWhenTheServerAccepts()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        client.setAutoAcceptThreadReadsForTest(false);
        ThreadController controller;
        controller.setClient(&client);
        const QString rootId = firstThreadRootId(client, kGeneral);
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        QSignalSpy sent(&controller, &ThreadController::threadReadSent);

        controller.setViewerAtLatest(true);
        controller.markRead();
        QCOMPARE(client.markThreadReadCallsForTest(), 1);
        QCOMPARE(sent.count(), 0);
        const quint64 first = client.threadReadOpIdsForTest().at(0);

        Q_EMIT client.threadMarkReadFailed(kGeneral, rootId, first);
        Q_EMIT client.threadReadMarkerAdvanced(kGeneral, rootId, first);
        QCOMPARE(sent.count(), 0);

        controller.sendText(QStringLiteral("advance latest"));
        QTRY_VERIFY_WITH_TIMEOUT(
            controller.model()->rowCount() >= 4, kSignalTimeoutMs);
        controller.markRead();
        QCOMPARE(sent.count(), 0);
        const quint64 second = client.threadReadOpIdsForTest().at(1);
        Q_EMIT client.threadReadMarkerAdvanced(kGeneral, rootId, second + 100);
        QCOMPARE(sent.count(), 0);
        Q_EMIT client.threadReadMarkerAdvanced(kGeneral, rootId, second);
        QCOMPARE(sent.count(), 1);
        QCOMPARE(sent.first().at(0).toString(), kGeneral);
        QCOMPARE(sent.first().at(1).toString(), rootId);
    }

    void threadReadAcksAreMatchedToTheirOwnRequestInAnyOrder()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        client.setAutoAcceptThreadReadsForTest(false);
        ThreadController controller;
        controller.setClient(&client);
        const QString rootId = firstThreadRootId(client, kGeneral);
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        QSignalSpy sent(&controller, &ThreadController::threadReadSent);

        qint64 ms1 = 0;
        controller.model()->latestReadableEventId(&ms1);
        controller.setViewerAtLatest(true);
        controller.markRead();
        controller.sendText(QStringLiteral("second"));
        QTRY_VERIFY_WITH_TIMEOUT(
            controller.model()->rowCount() >= 4, kSignalTimeoutMs);
        qint64 ms2 = 0;
        controller.model()->latestReadableEventId(&ms2);
        QVERIFY2(ms2 > ms1, "the fixture's second reply is newer");
        controller.markRead();
        const QList<quint64> ops = client.threadReadOpIdsForTest();
        QCOMPARE(ops.size(), 2);
        QVERIFY(ops.at(0) != ops.at(1));

        Q_EMIT client.threadReadMarkerAdvanced(kGeneral, rootId, ops.at(1));
        QCOMPARE(sent.count(), 1);
        QCOMPARE(sent.at(0).at(2).toLongLong(), ms2);
        Q_EMIT client.threadReadMarkerAdvanced(kGeneral, rootId, ops.at(0));
        QCOMPARE(sent.count(), 2);
        QCOMPARE(sent.at(1).at(2).toLongLong(), ms1);
    }

    void aFailedThreadReadKeepsTheOtherAndIsRetried()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        client.setAutoAcceptThreadReadsForTest(false);
        ThreadController controller;
        controller.setClient(&client);
        const QString rootId = firstThreadRootId(client, kGeneral);
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        QSignalSpy sent(&controller, &ThreadController::threadReadSent);

        controller.setViewerAtLatest(true);
        controller.markRead();
        controller.sendText(QStringLiteral("second"));
        QTRY_VERIFY_WITH_TIMEOUT(
            controller.model()->rowCount() >= 4, kSignalTimeoutMs);
        qint64 ms2 = 0;
        controller.model()->latestReadableEventId(&ms2);
        controller.markRead();
        const QList<quint64> ops = client.threadReadOpIdsForTest();
        Q_EMIT client.threadReadMarkerAdvanced(kGeneral, rootId, ops.at(1));
        QCOMPARE(sent.count(), 1);
        QCOMPARE(sent.at(0).at(2).toLongLong(), ms2);
        Q_EMIT client.threadMarkReadFailed(kGeneral, rootId, ops.at(0));
        QCOMPARE(sent.count(), 1);

        const int callsBefore = client.markThreadReadCallsForTest();
        controller.markRead();
        QCOMPARE(client.markThreadReadCallsForTest(), callsBefore);
        controller.sendText(QStringLiteral("third"));
        QTRY_VERIFY_WITH_TIMEOUT(
            controller.model()->rowCount() >= 5, kSignalTimeoutMs);
        controller.markRead();
        QCOMPARE(client.markThreadReadCallsForTest(), callsBefore + 1);
        Q_EMIT client.threadMarkReadFailed(
            kGeneral, rootId, client.threadReadOpIdsForTest().last());
        controller.markRead();
        QCOMPARE(client.markThreadReadCallsForTest(), callsBefore + 2);
    }

    void aBackendWithoutThreadReceiptsAcceptsImmediately()
    {
        MockMatrixClient client;   // auto-accept is the mock's default
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        const QString rootId = firstThreadRootId(client, kGeneral);
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        QSignalSpy sent(&controller, &ThreadController::threadReadSent);
        controller.setViewerAtLatest(true);
        controller.markRead();
        QCOMPARE(sent.count(), 1);
    }

    void markReadIsANoOpWhileTheViewerIsNotAtTheLatestReply()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        const QString rootId = firstThreadRootId(client, kGeneral);
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        QVERIFY(!controller.viewerAtLatest());
        controller.markRead();
        QCOMPARE(client.markThreadReadCallsForTest(), 0);

        controller.setViewerAtLatest(true);
        QCOMPARE(client.markThreadReadCallsForTest(), 1);

        controller.setViewerAtLatest(false);
        controller.sendText(QStringLiteral("while away"));
        QTRY_VERIFY_WITH_TIMEOUT(
            controller.model()->rowCount() >= 4, kSignalTimeoutMs);
        controller.markRead();
        QCOMPARE(client.markThreadReadCallsForTest(), 1);

        controller.setViewerAtLatest(true);
        QCOMPARE(client.markThreadReadCallsForTest(), 2);
        controller.markRead();
        QCOMPARE(client.markThreadReadCallsForTest(), 2);
    }

    void viewerAtLatestHoldsOnlyWhileTheThreadIsReady()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        QSignalSpy changed(&controller, &ThreadController::viewerAtLatestChanged);
        controller.setViewerAtLatest(true);
        QVERIFY(!controller.viewerAtLatest());
        QCOMPARE(changed.count(), 0);

        const QString rootId = firstThreadRootId(client, kGeneral);
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        QVERIFY(controller.viewerAtLatest());
        QCOMPARE(changed.count(), 1);
        QCOMPARE(client.markThreadReadCallsForTest(), 1);

        controller.close();
        QVERIFY(!controller.viewerAtLatest());
        QCOMPARE(changed.count(), 2);
    }

    void openThreadAtLocatesTheReplyOnceReady()
    {
        DeferredThreadClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        const QString rootId = firstThreadRootId(client, kGeneral);
        QString replyId;
        for (const auto &e : client.timeline(kGeneral)) {
            if (e.threadRootId == rootId && e.eventId != rootId) {
                replyId = e.eventId;
                break;
            }
        }
        QVERIFY2(!replyId.isEmpty(), "the fixture thread has a reply");
        QSignalSpy located(&controller,
                           &ThreadController::navigationTargetLocated);

        controller.openThreadAt(kGeneral, rootId, replyId);
        QCOMPARE(located.count(), 0);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        QCOMPARE(located.count(), 1);
        QCOMPARE(located.at(0).at(0).toInt(),
                 controller.model()->rowForStableId(replyId));
        QCOMPARE(controller.navigationHighlightEventId(), replyId);

        controller.openThreadAt(kGeneral, rootId, replyId);
        QCOMPARE(located.count(), 2);
    }

    void openThreadAtLandsWhenTheBackendOpensSynchronously()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        const QString rootId = firstThreadRootId(client, kGeneral);
        QString replyId;
        for (const auto &e : client.timeline(kGeneral)) {
            if (e.threadRootId == rootId && e.eventId != rootId) {
                replyId = e.eventId;
                break;
            }
        }
        QVERIFY(!replyId.isEmpty());
        QSignalSpy located(&controller,
                           &ThreadController::navigationTargetLocated);
        controller.openThreadAt(kGeneral, rootId, replyId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        QTRY_COMPARE(located.count(), 1);
        QCOMPARE(controller.navigationHighlightEventId(), replyId);
    }

    void openThreadAtDropsTheLandingWhenTheThreadIsReplaced()
    {
        DeferredThreadClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        const QString rootId = firstThreadRootId(client, kGeneral);
        QString replyId;
        for (const auto &e : client.timeline(kGeneral)) {
            if (e.threadRootId == rootId && e.eventId != rootId) {
                replyId = e.eventId;
                break;
            }
        }
        QVERIFY(!replyId.isEmpty());
        QSignalSpy located(&controller,
                           &ThreadController::navigationTargetLocated);
        controller.openThreadAt(kGeneral, rootId, replyId);
        controller.close();
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        QTest::qWait(20);
        QCOMPARE(located.count(), 0);
        QVERIFY(controller.navigationHighlightEventId().isEmpty());
    }

    void retryDecryptionDispatchesFromBothModels()
    {
        MockMatrixClient client;
        QVERIFY(login(client));

        TimelineModel room;
        room.setClient(&client);
        room.setRoomId(kDevs);
        room.retryDecryption();
        QCOMPARE(client.decryptionRetryRoomsForTest(),
                 QStringList{ kDevs });

        ThreadController controller;
        controller.setClient(&client);
        const QString rootId = firstThreadRootId(client, kDevs);
        controller.openThread(kDevs, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        controller.model()->retryDecryption();
        QCOMPARE(client.decryptionRetryRoomsForTest().size(), 2);
        QCOMPARE(client.decryptionRetryRoomsForTest().at(1),
                 MatrixClient::threadTimelineId(kDevs, rootId));

        TimelineModel unbound;
        unbound.setClient(&client);
        unbound.retryDecryption();
        QCOMPARE(client.decryptionRetryRoomsForTest().size(), 2);
    }

    void threadReplyPermalinkUsesRealRoomId()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);

        const QString rootId = firstThreadRootId(client, kGeneral);
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        auto *model = controller.model();
        QVERIFY(MatrixClient::isThreadTimelineId(model->roomId()));

        const QString replyId =
            model->data(model->index(1, 0), TimelineModel::EventIdRole)
                .toString();
        QVERIFY(!replyId.isEmpty());

        const QString link = model->messagePermalink(replyId);
        QVERIFY(link.startsWith(QStringLiteral("https://matrix.to/#/")));
        QVERIFY(!link.contains(QStringLiteral("thread")));
        QVERIFY(!link.contains(QChar(0x1f)));
        QVERIFY(!link.contains(QStringLiteral("%1F")));
        QVERIFY(link.contains(QStringLiteral("general")));

        const QVariantMap details = model->messageDetails(replyId);
        QCOMPARE(details.value(QStringLiteral("roomId")).toString(), kGeneral);
    }

    void aThreadSendWaitsForItsArtifact_data()
    {
        QTest::addColumn<bool>("parked");
        QTest::addColumn<bool>("video");
        QTest::newRow("active-file") << false << false;
        QTest::newRow("parked-file") << true << false;
        QTest::newRow("active-video") << false << true;
        QTest::newRow("parked-video") << true << true;
    }

    void aThreadSendWaitsForItsArtifact()
    {
        QFETCH(bool, parked);
        QFETCH(bool, video);
        QSemaphore entered;
        QSemaphore release;
        bool held = false;
        DeferredArtifactClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        QString posterTag;
        QString posterPath;
        controller.attachments()->setPosterRequestHook(
            [&](const QString &tag, const QString &path) {
                posterTag = tag;
                posterPath = path;
            });
        const QString rootId = firstThreadRootId(client, kGeneral);
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        QTemporaryFile source(QDir::tempPath()
            + (video ? QStringLiteral("/lightning-XXXXXX.mp4")
                     : QStringLiteral("/lightning-XXXXXX.bin")));
        QVERIFY(source.open());
        const QByteArray reviewed = (video ? QByteArray::fromHex(
            "000000206674797069736f6d0000020069736f6d69736f32617663316d703431")
            : QByteArray()) + QByteArray(17 * 1024 * 1024, 'a');
        QCOMPARE(source.write(reviewed), qint64(reviewed.size()));
        QVERIFY(source.flush());
        const QString sourcePath = source.fileName();
        source.close();
        auto *queue = controller.attachments();
        auto *store = queue->artifactStoreForTest();
        store->setChunkHookForTest([&](qint64) {
            if (held)
                return;
            held = true;
            entered.release();
            release.acquire();
        });
        const auto unblock = qScopeGuard([&] {
            release.release();
            store->setChunkHookForTest({});
        });
        controller.addAttachment(QUrl::fromLocalFile(sourcePath));
        QVERIFY(entered.tryAcquire(1, 10000));
        QCOMPARE(queue->rowCount(), 1);
        QVERIFY(queue->entries().at(0).artifactPending);
        controller.sendText(QString{});
        QCOMPARE(client.calls, 0);
        if (parked) {
            controller.close();
            QCOMPARE(queue->rowCount(), 0);
            QCOMPARE(client.calls, 0);
        }
        release.release();
        if (video) {
            QTRY_VERIFY_WITH_TIMEOUT(!posterTag.isEmpty(), 20000);
            QCOMPARE(client.calls, 0);
            QVERIFY(posterPath != sourcePath);
            queue->applyPoster(posterTag, {}, {}, {}, 1000);
        }
        QTRY_COMPARE_WITH_TIMEOUT(client.calls, 1, 20000);
        QCOMPARE(client.room, kGeneral);
        QCOMPARE(client.root, rootId);
        QVERIFY(client.path != sourcePath);
        QVERIFY(QFile::remove(sourcePath));
        QByteArray sent;
        QVERIFY(client.readCaptured(&sent));
        QCOMPARE(sent, reviewed);
        Q_EMIT client.attachmentQueueFinished(client.lastOp, kGeneral, true, {},
                                               true, QStringLiteral("txn-copy-ready"));
        QVERIFY(!QFileInfo::exists(client.path));
    }

    void aThreadSendKeepsItsArtifactUntilBackendRetirement()
    {
        DeferredArtifactClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        const QString rootId = firstThreadRootId(client, kGeneral);
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);

        QTemporaryFile first(QDir::tempPath()
                             + QStringLiteral("/lightning-XXXXXX.bin"));
        QVERIFY(first.open());
        const QByteArray reviewed = QByteArrayLiteral("thread reviewed\n")
            + QByteArray(16, 'a');
        QCOMPARE(first.write(reviewed), qint64(reviewed.size()));
        first.flush();
        controller.addAttachment(QUrl::fromLocalFile(first.fileName()));
        auto *model = controller.attachments();
        const QString oldArtifact = model->entries().at(0).artifactPath;
        QVERIFY(!oldArtifact.isEmpty());
        controller.sendText(QString{});
        QCOMPARE(client.calls, 1);

        Q_EMIT client.sendsAbandoned();
        QCOMPARE(model->entries().at(0).state, QStringLiteral("unresolved"));
        QVERIFY(QFileInfo::exists(oldArtifact));
        QByteArray read;
        QVERIFY(client.readCaptured(&read));
        QCOMPARE(read, reviewed);

        client.generation = 22;
        QTemporaryFile second(QDir::tempPath()
                              + QStringLiteral("/lightning-XXXXXX.bin"));
        QVERIFY(second.open());
        const QByteArray fresh = QByteArrayLiteral("new thread session\n");
        QCOMPARE(second.write(fresh), qint64(fresh.size()));
        second.flush();
        controller.addAttachment(QUrl::fromLocalFile(second.fileName()));
        controller.sendText(QString{});
        QCOMPARE(client.calls, 2);
        const QString newArtifact = model->entries().at(1).artifactPath;
        QVERIFY(!newArtifact.isEmpty());
        QVERIFY(newArtifact != oldArtifact);

        Q_EMIT client.sendsAbandoned();
        QCOMPARE(model->entries().at(1).state, QStringLiteral("unresolved"));
        Q_EMIT client.backendRetired(21);
        QVERIFY2(!QFileInfo::exists(oldArtifact),
                 "thread retirement kept the old artifact");
        QVERIFY2(QFileInfo::exists(newArtifact),
                 "thread retirement released a newer session's artifact");
        Q_EMIT client.attachmentQueueFinished(
            client.lastOp, kGeneral, true, {}, true,
            QStringLiteral("txn-thread"));
        QVERIFY(!QFileInfo::exists(newArtifact));
    }

    void aThreadSendSurvivesControllerDestruction()
    {
        DeferredArtifactClient client;
        QVERIFY(login(client));
        QTemporaryFile source(QDir::tempPath() + QStringLiteral("/lightning-XXXXXX.bin"));
        QVERIFY(source.open());
        const QByteArray reviewed("thread reviewed bytes");
        QCOMPARE(source.write(reviewed), qint64(reviewed.size()));
        QVERIFY(source.flush());
        {
            ThreadController controller;
            controller.setClient(&client);
            controller.openThread(kGeneral, firstThreadRootId(client, kGeneral));
            QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                      kSignalTimeoutMs);
            controller.addAttachment(QUrl::fromLocalFile(source.fileName()));
            controller.sendText(QString{});
            QCOMPARE(client.calls, 1);
        }
        QByteArray read;
        QVERIFY(client.readCaptured(&read));
        QCOMPARE(read, reviewed);
        Q_EMIT client.attachmentQueueFinished(client.lastOp, kGeneral, true, {},
                                               true, QStringLiteral("txn-thread-destroyed"));
        QVERIFY(!QFileInfo::exists(client.path));
    }

    void aThreadSpoilerTakesTheSpoilerPathWithItsRoot()
    {
        SpoilerClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        const QString rootId = firstThreadRootId(client, kGeneral);
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        QTemporaryFile img(QDir::tempPath()
                           + QStringLiteral("/lightning-XXXXXX.png"));
        QVERIFY(img.open());
        QImage(4, 4, QImage::Format_RGB32).save(img.fileName(), "PNG");
        controller.addAttachment(QUrl::fromLocalFile(img.fileName()));
        controller.attachments()->setSpoilerAt(0, true);
        QVERIFY(controller.attachments()->data(controller.attachments()->index(0),
                    AttachmentQueueModel::SpoilerRole).toBool());
        controller.sendText(QString{});
        QCOMPARE(client.spoilerSends, 1);
        QCOMPARE(client.spoilerRoot, rootId);
        QCOMPARE(client.threadAttachmentCallsForTest(), 0);
    }

    // MSC2530: with text-as-caption on, the image and its text are one event
    // sent through the SDK thread path, not an image plus a separate reply.
    void aThreadAttachmentTakesTheTextAsItsCaption()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        controller.setProperty("sendTextAsCaption", true);
        const QString rootId = firstThreadRootId(client, kGeneral);
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        QTemporaryFile img(QDir::tempPath()
                           + QStringLiteral("/lightning-XXXXXX.png"));
        QVERIFY(img.open());
        QImage(4, 4, QImage::Format_RGB32).save(img.fileName(), "PNG");
        controller.addAttachment(QUrl::fromLocalFile(img.fileName()));
        const int textSends = client.threadTextSendsForTest();
        controller.setText(QStringLiteral("look at this"));
        controller.sendText(QStringLiteral("look at this"));
        QCOMPARE(client.threadAttachmentCallsForTest(), 1);
        QCOMPARE(client.lastAttachmentCaptionForTest(),
                 QStringLiteral("look at this"));
        QCOMPARE(client.threadTextSendsForTest(), textSends);
        QCOMPARE(controller.text(), QString());
    }

    void aPastedThreadImageTakesTheTextAsItsCaption()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        controller.setProperty("sendTextAsCaption", true);
        const QString rootId = firstThreadRootId(client, kGeneral);
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        QImage image(4, 4, QImage::Format_RGB32);
        image.fill(Qt::red);
        QByteArray png;
        QBuffer buffer(&png);
        QVERIFY(buffer.open(QIODevice::WriteOnly) && image.save(&buffer, "PNG"));
        QVERIFY(controller.attachments()->addImageData(
                    png, QStringLiteral("image/png"), 4, 4).isEmpty());
        const int textSends = client.threadTextSendsForTest();
        controller.setText(QStringLiteral("pasted"));
        controller.sendText(QStringLiteral("pasted"));
        QCOMPARE(client.threadAttachmentCallsForTest(), 1);
        QCOMPARE(client.lastAttachmentCaptionForTest(), QStringLiteral("pasted"));
        QCOMPARE(client.threadTextSendsForTest(), textSends);
    }

    // A file replaced after the tray admitted it must not be uploaded under
    // the preview the user reviewed.
    void aThreadAttachmentChangedSinceAttachUploadsTheReviewedBytes()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        const QString rootId = firstThreadRootId(client, kGeneral);
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("shot.png"));
        {
            QFile file(path);
            QVERIFY(file.open(QIODevice::WriteOnly));
            QVERIFY(QImage(8, 8, QImage::Format_RGB32).save(&file, "PNG"));
        }
        controller.addAttachment(QUrl::fromLocalFile(path));
        QCOMPARE(controller.attachments()->rowCount(), 1);
        QByteArray reviewedBytes;
        {
            QFile file(path);
            QVERIFY(file.open(QIODevice::ReadOnly));
            reviewedBytes = file.readAll();
        }
        QVERIFY(!reviewedBytes.isEmpty());

        {
            QFile file(path);
            QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
            QVERIFY(QImage(32, 32, QImage::Format_RGB32).save(&file, "PNG"));
        }

        // The snapshot taken at admission uploads; the replacement does not.
        controller.sendText(QString{});
        QCOMPARE(client.threadAttachmentCallsForTest(), 1);
        QCOMPARE(client.lastThreadAttachmentBytesForTest(), reviewedBytes);
    }

    void anUnchangedThreadAttachmentStillUploads()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        const QString rootId = firstThreadRootId(client, kGeneral);
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("shot.png"));
        {
            QFile file(path);
            QVERIFY(file.open(QIODevice::WriteOnly));
            QVERIFY(QImage(8, 8, QImage::Format_RGB32).save(&file, "PNG"));
        }
        controller.addAttachment(QUrl::fromLocalFile(path));
        controller.sendText(QString{});
        QCOMPARE(client.threadAttachmentCallsForTest(), 1);
    }

    void threadAttachmentSendsIntoThread()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        QVERIFY(controller.attachmentsSupported() == false);

        const QString rootId = firstThreadRootId(client, kGeneral);
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        QVERIFY(controller.attachmentsSupported());

        QTemporaryFile img(QDir::tempPath()
                           + QStringLiteral("/lightning-XXXXXX.png"));
        QVERIFY(img.open());
        QImage(4, 4, QImage::Format_RGB32).save(img.fileName(), "PNG");
        controller.addAttachment(QUrl::fromLocalFile(img.fileName()));
        QCOMPARE(controller.attachments()->rowCount(), 1);
        QVERIFY(controller.hasAttachments());

        const int threadRowsBefore = controller.model()->rowCount();
        controller.sendText(QString{});
        QCOMPARE(client.threadAttachmentCallsForTest(), 1);

        QTRY_COMPARE_WITH_TIMEOUT(controller.model()->rowCount(),
                                  threadRowsBefore + 1, kSignalTimeoutMs);
        const QModelIndex last =
            controller.model()->index(controller.model()->rowCount() - 1, 0);
        QCOMPARE(controller.model()
                     ->data(last, TimelineModel::ThreadRootIdRole).toString(),
                 rootId);
        QVERIFY(controller.model()->data(last, TimelineModel::IsImageRole)
                    .toBool());

        int roomImages = 0;
        for (const auto &e : client.timeline(kGeneral)) {
            if (e.type == TimelineEvent::Image
                && e.body == QFileInfo(img.fileName()).fileName()) {
                ++roomImages;
                QCOMPARE(e.threadRootId, rootId);
            }
        }
        QCOMPARE(roomImages, 1);

        QTRY_COMPARE_WITH_TIMEOUT(controller.attachments()->rowCount(), 0,
                                  kSignalTimeoutMs);
        QVERIFY(!controller.hasAttachments());
    }

    void threadAttachmentsGoOutOneAtATimeInTrayOrder()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        const QString rootId = firstThreadRootId(client, kGeneral);
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);

        QTemporaryFile a(QDir::tempPath() + QStringLiteral("/lightning-XXXXXX.png"));
        QTemporaryFile b(QDir::tempPath() + QStringLiteral("/lightning-XXXXXX.png"));
        QTemporaryFile c(QDir::tempPath() + QStringLiteral("/lightning-XXXXXX.png"));
        for (QTemporaryFile *f : {&a, &b, &c}) {
            QVERIFY(f->open());
            QImage(4, 4, QImage::Format_RGB32).save(f->fileName(), "PNG");
            controller.addAttachment(QUrl::fromLocalFile(f->fileName()));
        }
        QCOMPARE(controller.attachments()->rowCount(), 3);

        controller.sendText(QString{});
        QCOMPARE(client.threadAttachmentCallsForTest(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(client.threadAttachmentCallsForTest(), 3,
                                  kSignalTimeoutMs);

        QStringList sent;
        for (const auto &e : client.timeline(kGeneral))
            if (e.type == TimelineEvent::Image && e.threadRootId == rootId)
                sent << e.body;
        const QStringList expected{QFileInfo(a.fileName()).fileName(),
                                   QFileInfo(b.fileName()).fileName(),
                                   QFileInfo(c.fileName()).fileName()};
        QCOMPARE(sent.mid(sent.size() - 3), expected);
    }

    void threadAttachmentsSentBeforeClosingStillAllGoOut()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        const QString rootId = firstThreadRootId(client, kGeneral);
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        QTemporaryFile f[3] = {
            QTemporaryFile(QDir::tempPath() + QStringLiteral("/lightning-XXXXXX.png")),
            QTemporaryFile(QDir::tempPath() + QStringLiteral("/lightning-XXXXXX.png")),
            QTemporaryFile(QDir::tempPath() + QStringLiteral("/lightning-XXXXXX.png"))};
        for (auto &file : f) {
            QVERIFY(file.open());
            QImage(4, 4, QImage::Format_RGB32).save(file.fileName(), "PNG");
            controller.addAttachment(QUrl::fromLocalFile(file.fileName()));
        }
        controller.sendText(QString{});
        QCOMPARE(client.threadAttachmentCallsForTest(), 1);
        controller.close();
        QTRY_COMPARE_WITH_TIMEOUT(client.threadAttachmentCallsForTest(), 3,
                                  kSignalTimeoutMs);
        int inThread = 0;
        for (const auto &e : client.timeline(kGeneral))
            if (e.type == TimelineEvent::Image && e.threadRootId == rootId)
                ++inThread;
        QVERIFY(inThread >= 3);
    }

    void aClosedThreadKeepsItsTrayOrderBehindAVideoAwaitingItsPoster()
    {
        OrderedThreadClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        QString tag;
        controller.attachments()->setPosterRequestHook(
            [&tag](const QString &t, const QString &) { tag = t; });
        const QString rootId = firstThreadRootId(client, kGeneral);
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        QTemporaryDir dir;
        QFile video(dir.filePath(QStringLiteral("clip.mp4")));
        QVERIFY(video.open(QIODevice::WriteOnly));
        video.write(QByteArray::fromHex(
            "000000206674797069736f6d0000020069736f6d69736f32617663316d703431"));
        video.close();
        const QString still = dir.filePath(QStringLiteral("still.png"));
        QVERIFY(QImage(4, 4, QImage::Format_RGB32).save(still, "PNG"));
        controller.addAttachment(QUrl::fromLocalFile(video.fileName()));
        controller.addAttachment(QUrl::fromLocalFile(still));
        QCOMPARE(controller.attachments()->rowCount(), 2);
        QVERIFY(!tag.isEmpty());

        controller.sendText(QString{});
        QVERIFY(client.sends.isEmpty());
        controller.close();
        QVERIFY2(client.sends.isEmpty(), "a later file overtook the video awaiting its poster");
        controller.attachments()->applyPoster(tag, {}, {}, {}, 1000);
        QCOMPARE(client.sends, QStringList{QStringLiteral("video/mp4")});
        Q_EMIT client.attachmentQueueFinished(client.next, kGeneral, true, {},
            true, QStringLiteral("txn-%1").arg(client.next));
        QCOMPARE(client.sends,
                 (QStringList{QStringLiteral("video/mp4"), QStringLiteral("image/png")}));
    }

    void aThreadPhotoLeavesWithoutItsLocation()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        const QString rootId = firstThreadRootId(client, kGeneral);
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);

        QImage image(8, 8, QImage::Format_RGB32);
        image.fill(Qt::blue);
        QByteArray jpeg;
        {
            QBuffer buffer(&jpeg);
            buffer.open(QIODevice::WriteOnly);
            image.save(&buffer, "JPG", 80);
        }
        const QByteArray marker(24, '\xAB');
        QByteArray t("MM\0*\0\0\0\x08", 8);
        t.append("\0\1", 2);
        t.append(QByteArray("\x88\x25\0\4\0\0\0\1\0\0\0\x1A", 12));
        t.append("\0\0\0\0", 4);
        t.append("\0\1", 2);
        t.append(QByteArray("\0\2\0\5\0\0\0\3\0\0\0\x2C", 12));
        t.append("\0\0\0\0", 4);
        t.append(marker);
        const QByteArray payload = QByteArray("Exif\0\0", 6) + t;
        QByteArray segment("\xFF\xE1", 2);
        segment.append(char((payload.size() + 2) >> 8));
        segment.append(char((payload.size() + 2) & 0xFF));
        segment.append(payload);
        jpeg.insert(2, segment);
        QVERIFY(jpeg.contains(marker));

        QTemporaryFile file(QDir::tempPath()
                            + QStringLiteral("/lightning-XXXXXX.jpg"));
        QVERIFY(file.open());
        file.write(jpeg);
        file.flush();
        controller.addAttachment(QUrl::fromLocalFile(file.fileName()));
        QCOMPARE(controller.attachments()->rowCount(), 1);
        controller.sendText(QString{});
        QCOMPARE(client.threadAttachmentCallsForTest(), 1);
        const QByteArray sent = client.lastThreadAttachmentBytesForTest();
        QVERIFY(!sent.isEmpty());
        QVERIFY(!sent.contains(marker));
        QImage decoded;
        QVERIFY(decoded.loadFromData(sent));

        QTRY_COMPARE_WITH_TIMEOUT(controller.attachments()->rowCount(), 0,
                                  kSignalTimeoutMs);
        controller.setImageMetadataMode(QStringLiteral("keep"));
        controller.addAttachment(QUrl::fromLocalFile(file.fileName()));
        controller.sendText(QString{});
        QCOMPARE(client.threadAttachmentCallsForTest(), 2);
        QVERIFY(client.lastThreadAttachmentBytesForTest().contains(marker));
    }

    void aLargeThreadPhotoIsStrippedOffTheGuiThreadEvenAfterTheThreadCloses()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        const QString rootId = firstThreadRootId(client, kGeneral);
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);

        QImage image(8, 8, QImage::Format_RGB32);
        image.fill(Qt::blue);
        QByteArray jpeg;
        {
            QBuffer buffer(&jpeg);
            buffer.open(QIODevice::WriteOnly);
            image.save(&buffer, "JPG", 80);
        }
        const QByteArray marker(24, '\xAB');
        QByteArray t("MM\0*\0\0\0\x08", 8);
        t.append("\0\1", 2);
        t.append(QByteArray("\x88\x25\0\4\0\0\0\1\0\0\0\x1A", 12));
        t.append("\0\0\0\0", 4);
        t.append("\0\1", 2);
        t.append(QByteArray("\0\2\0\5\0\0\0\3\0\0\0\x2C", 12));
        t.append("\0\0\0\0", 4);
        t.append(marker);
        const QByteArray payload = QByteArray("Exif\0\0", 6) + t;
        QByteArray inserted("\xFF\xE1", 2);
        inserted.append(char((payload.size() + 2) >> 8));
        inserted.append(char((payload.size() + 2) & 0xFF));
        inserted.append(payload);
        // Comment segments make it camera-sized (~2 MiB).
        for (int i = 0; i < 32; ++i)
            inserted += QByteArray("\xFF\xFE\xFF\xFF", 4) + QByteArray(65533, 'x');
        jpeg.insert(2, inserted);

        QTemporaryFile file(QDir::tempPath()
                            + QStringLiteral("/lightning-XXXXXX.jpg"));
        QVERIFY(file.open());
        file.write(jpeg);
        file.flush();
        controller.addAttachment(QUrl::fromLocalFile(file.fileName()));
        stalltrace::resetGuiWork();
        controller.sendText(QString{});
        qInfo("gui-thread work image-send-prep: calls=%d bytes=%lld",
              stalltrace::guiWorkCalls("image-send-prep"),
              static_cast<long long>(stalltrace::guiWorkBytes("image-send-prep")));
        QCOMPARE(stalltrace::guiWorkCalls("image-send-prep"), 0);
        QCOMPARE(client.threadAttachmentCallsForTest(), 0);
        // Closing parks the row; the strip still lands and it is sent to the
        // thread it was sent from.
        controller.close();
        QTRY_COMPARE_WITH_TIMEOUT(client.threadAttachmentCallsForTest(), 1, 30000);
        QCOMPARE(stalltrace::guiWorkCalls("image-send-prep"), 0);
        const QByteArray sent = client.lastThreadAttachmentBytesForTest();
        QVERIFY(sent.size() > 2 * 1024 * 1024);
        QVERIFY(!sent.contains(marker));
    }

    void threadAttachmentWithReplyTargetKeepsTheReplyAndTheThread()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);

        const QString rootId = firstThreadRootId(client, kGeneral);
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        auto *model = controller.model();
        const QString replyId = model
            ->data(model->index(1, 0), TimelineModel::EventIdRole).toString();

        QTemporaryFile img(QDir::tempPath()
                           + QStringLiteral("/lightning-XXXXXX.png"));
        QVERIFY(img.open());
        QImage(4, 4, QImage::Format_RGB32).save(img.fileName(), "PNG");
        controller.addAttachment(QUrl::fromLocalFile(img.fileName()));
        controller.beginReply(replyId);
        QVERIFY(controller.inReply());

        const int rowsBefore = model->rowCount();
        controller.sendText(QString{});
        QCOMPARE(client.threadAttachmentCallsForTest(), 1);
        QCOMPARE(client.lastAttachmentReplyToForTest(), replyId);
        QVERIFY(!controller.inReply());

        QTRY_COMPARE_WITH_TIMEOUT(model->rowCount(), rowsBefore + 1,
                                  kSignalTimeoutMs);
        const QModelIndex last = model->index(model->rowCount() - 1, 0);
        QCOMPARE(model->data(last, TimelineModel::ThreadRootIdRole).toString(),
                 rootId);
        QCOMPARE(model->data(last, TimelineModel::ReplyToEventIdRole).toString(),
                 replyId);
    }

    void threadAttachmentFailureIsRetryable()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        const QString rootId = firstThreadRootId(client, kGeneral);
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);

        QTemporaryFile file(QDir::tempPath()
                            + QStringLiteral("/lightning-XXXXXX.bin"));
        QVERIFY(file.open());
        file.write("payload");
        file.flush();
        controller.addAttachment(QUrl::fromLocalFile(file.fileName()));

        client.failNextThreadAttachmentForTest();
        const int roomRowsBefore = client.timeline(kGeneral).size();
        controller.sendText(QString{});
        QCOMPARE(client.timeline(kGeneral).size(), roomRowsBefore);
        QCOMPARE(controller.attachments()->rowCount(), 1);
        const QModelIndex idx = controller.attachments()->index(0, 0);
        QCOMPARE(controller.attachments()
                     ->data(idx, AttachmentQueueModel::StateRole).toString(),
                 QStringLiteral("failed"));
    }

    void threadSwitchDiscardsQueuedAttachments()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        const QString rootId = firstThreadRootId(client, kGeneral);
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);

        QTemporaryFile file(QDir::tempPath()
                            + QStringLiteral("/lightning-XXXXXX.bin"));
        QVERIFY(file.open());
        file.write("payload");
        file.flush();
        controller.addAttachment(QUrl::fromLocalFile(file.fileName()));
        QCOMPARE(controller.attachments()->rowCount(), 1);

        const QString secondRoot = client.timeline(kGeneral).first().eventId;
        client.sendThreadReply(kGeneral, secondRoot, QStringLiteral("seed"));
        controller.openThread(kGeneral, secondRoot);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        QCOMPARE(controller.attachments()->rowCount(), 0);
        QCOMPARE(client.threadAttachmentCallsForTest(), 0);

        controller.addAttachment(QUrl::fromLocalFile(file.fileName()));
        QCOMPARE(controller.attachments()->rowCount(), 1);
        controller.close();
        QCOMPARE(controller.attachments()->rowCount(), 0);
    }

    void threadUndecryptableReplyRecoversInPlace()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);

        const QString rootId = firstThreadRootId(client, kDevs);
        controller.openThread(kDevs, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        auto *model = controller.model();
        const QString timelineId = MatrixClient::threadTimelineId(kDevs, rootId);

        int utdRow = -1;
        for (int row = 0; row < model->rowCount(); ++row) {
            if (model->data(model->index(row, 0),
                            TimelineModel::UndecryptableRole).toBool()) {
                utdRow = row;
                break;
            }
        }
        QVERIFY(utdRow >= 0);
        const int rowsBefore = model->rowCount();
        const QString stableId =
            model->data(model->index(utdRow, 0),
                        TimelineModel::EventIdRole).toString();

        const auto threadEvents = client.timeline(timelineId);
        TimelineEvent decrypted;
        for (const auto &e : threadEvents) {
            if (e.eventId == stableId) { decrypted = e; break; }
        }
        QCOMPARE(decrypted.eventId, stableId);
        decrypted.undecryptable = false;
        decrypted.isDecrypted = true;
        decrypted.body = QStringLiteral("now readable");
        decrypted.type = TimelineEvent::TextMessage;
        Q_EMIT client.eventChangedAt(timelineId, utdRow, decrypted);

        QCOMPARE(model->rowCount(), rowsBefore);
        const QModelIndex idx = model->index(utdRow, 0);
        QVERIFY(!model->data(idx, TimelineModel::UndecryptableRole).toBool());
        QVERIFY(model->data(idx, TimelineModel::IsDecryptedRole).toBool());
        QCOMPARE(model->data(idx, TimelineModel::EventIdRole).toString(),
                 stableId);
        QCOMPARE(model->data(idx, TimelineModel::ThreadRootIdRole).toString(),
                 rootId);
        QCOMPARE(model->data(idx, TimelineModel::BodyRole).toString(),
                 QStringLiteral("now readable"));
    }

    void logoutClosesThread()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);

        const QString rootId = firstThreadRootId(client, kGeneral);
        controller.openThread(kGeneral, rootId);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);

        client.logout();
        QCOMPARE(controller.state(), ThreadController::Closed);
        QCOMPARE(controller.model()->rowCount(), 0);
    }

    void threadParticipantsAreCachedDedupedAndAccountScoped()
    {
        MockMatrixClient client;
        ThreadManager threads;
        threads.setClient(&client);

        const QString root = QStringLiteral("$root:example.org");

        QVERIFY(threads.participants(kGeneral, root).isEmpty());

        QSignalSpy changed(&threads, &ThreadManager::participantsChanged);
        const QVariantList people{
            QVariantMap{ { QStringLiteral("userId"),
                           QStringLiteral("@alice:example.org") },
                         { QStringLiteral("displayName"),
                           QStringLiteral("Alice") },
                         { QStringLiteral("avatarUrl"), QString{} } },
            QVariantMap{ { QStringLiteral("userId"),
                           QStringLiteral("@bob:example.org") },
                         { QStringLiteral("displayName"),
                           QStringLiteral("Bob") },
                         { QStringLiteral("avatarUrl"), QString{} } },
        };
        Q_EMIT client.threadParticipantsReceived(kGeneral, root, people, 2,
                                                 false);
        QCOMPARE(changed.count(), 1);
        QCOMPARE(threads.participants(kGeneral, root).size(), 2);

        QVERIFY(threads.participants(
                    kGeneral, QStringLiteral("$other:example.org")).isEmpty());

        const QString root2 = QStringLiteral("$second:example.org");
        Q_EMIT client.threadParticipantsReceived(kGeneral, root2, {}, 0, false);
        QCOMPARE(changed.count(), 1);
        QVERIFY(threads.participants(kGeneral, root2).isEmpty());

        client.logout();
        QVERIFY(threads.participants(kGeneral, root).isEmpty());
    }

    void navigateToLoadedThreadReplyLocatesItsRowAndPulses()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        controller.setNavigationPolicyForTest(3, 150, 500);

        QString rootId;
        QVERIFY(openFixtureThread(client, controller, kGeneral, &rootId));
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        auto *model = controller.model();
        QVERIFY(model->rowCount() >= 3);

        const int targetRow = model->rowCount() - 1;
        const QString targetId =
            model->data(model->index(targetRow, 0),
                        TimelineModel::EventIdRole).toString();
        QVERIFY(!targetId.isEmpty());
        QVERIFY(targetId != rootId);

        QSignalSpy located(&controller,
                           &ThreadController::navigationTargetLocated);
        controller.navigateToEvent(targetId);

        QCOMPARE(located.count(), 1);
        QCOMPARE(located.at(0).at(0).toInt(), targetRow);
        QCOMPARE(controller.navigationHighlightEventId(), targetId);
        QVERIFY(controller.navigationMessage().isEmpty());
        QVERIFY(!controller.navigating());
        QTRY_VERIFY_WITH_TIMEOUT(
            controller.navigationHighlightEventId().isEmpty(), kSignalTimeoutMs);
    }

    void theReplyHighlightIsVisibleBeforeItExpires()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        controller.setNavigationPolicyForTest(3, 400, 500);

        QString rootId;
        QVERIFY(openFixtureThread(client, controller, kGeneral, &rootId));
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        auto *model = controller.model();
        const QString targetId =
            model->data(model->index(model->rowCount() - 1, 0),
                        TimelineModel::EventIdRole).toString();

        QSignalSpy navChanged(&controller, &ThreadController::navigationChanged);
        controller.navigateToEvent(targetId);
        QVERIFY(navChanged.count() >= 1);
        QCOMPARE(controller.navigationHighlightEventId(), targetId);
        QTest::qWait(80);
        QCOMPARE(controller.navigationHighlightEventId(), targetId);
        QTRY_VERIFY_WITH_TIMEOUT(
            controller.navigationHighlightEventId().isEmpty(), kSignalTimeoutMs);
    }

    void navigateToThreadRootPulsesTheCardWithoutLeavingTheThread()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        controller.setNavigationPolicyForTest(3, 300, 500);

        QString rootId;
        QVERIFY(openFixtureThread(client, controller, kGeneral, &rootId));
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);

        const int roomRowsBefore = client.timeline(kGeneral).size();
        QSignalSpy located(&controller,
                           &ThreadController::navigationTargetLocated);
        QSignalSpy stateSpy(&controller, &ThreadController::stateChanged);

        controller.navigateToEvent(rootId);

        QCOMPARE(controller.navigationHighlightEventId(), rootId);
        QCOMPARE(located.count(), 0);
        QCOMPARE(stateSpy.count(), 0);
        QCOMPARE(controller.state(), ThreadController::Ready);
        QCOMPARE(controller.roomId(), kGeneral);
        QCOMPARE(controller.rootEventId(), rootId);
        QVERIFY(controller.navigationMessage().isEmpty());
        QCOMPARE(client.timeline(kGeneral).size(), roomRowsBefore);
        QVERIFY(!client.paginating(kGeneral));
    }

    void navigateToAnUnloadedReplyPaginatesTheThreadTimeline()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        client.setPaginationDelayForTest(10);
        ThreadController controller;
        controller.setClient(&client);
        controller.setNavigationPolicyForTest(4, 1500, 3000);

        QString rootId;
        QVERIFY(openFixtureThread(client, controller, kGeneral, &rootId));
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);

        // Give the open thread timeline paginable history: the mock keys
        // pagination by timeline id, so seed it with its current rows plus a
        // page budget, and stage the page carrying the target.
        const QString threadId = MatrixClient::threadTimelineId(kGeneral,
                                                               rootId);
        TimelineEvent older;
        older.eventId = QStringLiteral("$older-thread-reply:mock.local");
        older.sender = QStringLiteral("@bob:mock.local");
        older.senderDisplayName = QStringLiteral("Bob");
        older.body = QStringLiteral("An older reply in this thread.");
        older.timestamp = QDateTime::currentDateTimeUtc().addSecs(-7200);
        older.type = TimelineEvent::TextMessage;
        older.status = TimelineEvent::Sent;
        older.threadRootId = rootId;
        client.setPaginationChunkForTest({ older });
        client.resetTimelineForTest(threadId, client.timeline(threadId), 2);

        auto *model = controller.model();
        QTRY_VERIFY_WITH_TIMEOUT(model->rowCount() > 0, kSignalTimeoutMs);
        QCOMPARE(model->rowForStableId(older.eventId), -1);

        QSignalSpy located(&controller,
                           &ThreadController::navigationTargetLocated);
        controller.navigateToEvent(older.eventId);
        QVERIFY(controller.navigating());

        QTRY_COMPARE_WITH_TIMEOUT(located.count(), 1, kSignalTimeoutMs);
        QCOMPARE(located.at(0).at(0).toInt(), 0);
        QCOMPARE(model->rowForStableId(older.eventId), 0);
        QCOMPARE(controller.navigationHighlightEventId(), older.eventId);
        QVERIFY(controller.navigationMessage().isEmpty());
        QVERIFY(!controller.navigating());
    }

    void navigationForAnUnreachableTargetFailsHonestlyAndNeverJumpsToTheRoom()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        controller.setNavigationPolicyForTest(3, 200, 500);

        QString rootId;
        QVERIFY(openFixtureThread(client, controller, kGeneral, &rootId));
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);

        const int roomRowsBefore = client.timeline(kGeneral).size();
        QSignalSpy located(&controller,
                           &ThreadController::navigationTargetLocated);
        controller.navigateToEvent(QStringLiteral("$nowhere:mock.local"));

        QTRY_VERIFY_WITH_TIMEOUT(!controller.navigationMessage().isEmpty(),
                                 kSignalTimeoutMs);
        QCOMPARE(controller.navigationMessage(),
                 PaginationController::unavailableTargetMessage());
        QCOMPARE(located.count(), 0);
        QVERIFY(controller.navigationHighlightEventId().isEmpty());
        QVERIFY(!controller.navigating());
        QCOMPARE(client.timeline(kGeneral).size(), roomRowsBefore);
        QVERIFY(!client.paginating(kGeneral));
    }

    void navigationStopsAtItsBoundedBudgetAndReportsHonestly()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        client.setPaginationDelayForTest(5);
        ThreadController controller;
        controller.setClient(&client);
        controller.setNavigationPolicyForTest(3, 200, 3000);

        QString rootId;
        QVERIFY(openFixtureThread(client, controller, kGeneral, &rootId));
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);

        const QString threadId = MatrixClient::threadTimelineId(kGeneral,
                                                               rootId);
        client.resetTimelineForTest(threadId, client.timeline(threadId), 20);

        auto *model = controller.model();
        const int rowsBefore = model->rowCount();
        QSignalSpy located(&controller,
                           &ThreadController::navigationTargetLocated);
        controller.navigateToEvent(QStringLiteral("$never-here:mock.local"));

        QTRY_VERIFY_WITH_TIMEOUT(!controller.navigationMessage().isEmpty(),
                                 kSignalTimeoutMs);
        QCOMPARE(controller.navigationMessage(),
                 PaginationController::unavailableTargetMessage());
        QCOMPARE(located.count(), 0);
        QCOMPARE(model->rowCount(), rowsBefore + 9);
        QVERIFY(client.canPaginate(threadId));
        QVERIFY(!controller.navigating());
    }

    void anOpenThreadMissingItsRootFillsHistoryAndStops()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        client.setPaginationDelayForTest(5);
        ThreadController controller;
        controller.setClient(&client);

        QString rootId;
        QVERIFY(openFixtureThread(client, controller, kGeneral, &rootId));
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        const QString threadId = MatrixClient::threadTimelineId(kGeneral,
                                                               rootId);
        QList<TimelineEvent> replies = client.timeline(threadId);
        QVERIFY(!replies.isEmpty());
        QCOMPARE(replies.first().eventId, rootId);
        replies.removeFirst();
        auto *model = controller.model();

        client.resetTimelineForTest(threadId, replies, 3);
        const int before = model->rowCount();
        QTRY_VERIFY_WITH_TIMEOUT(!client.canPaginate(threadId)
                                     && !client.paginating(threadId),
                                 kSignalTimeoutMs);
        QCOMPARE(model->rowCount(), before + 9);

        client.resetTimelineForTest(threadId, replies, 40);
        const int again = model->rowCount();
        QTRY_VERIFY_WITH_TIMEOUT(model->rowCount() >= again + 24,
                                 kSignalTimeoutMs);
        QTest::qWait(150);
        QCOMPARE(model->rowCount(), again + 24);
        QVERIFY(client.canPaginate(threadId));
    }

    void aMissingRootIsPendingWhileTheFillRunsThenUnavailable()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        client.setPaginationDelayForTest(5);
        ThreadController controller;
        controller.setClient(&client);
        QString rootId;
        QVERIFY(openFixtureThread(client, controller, kGeneral, &rootId));
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        client.resetTimelineForTest(kGeneral, {}, 0);
        const QString threadId = MatrixClient::threadTimelineId(kGeneral,
                                                               rootId);
        QList<TimelineEvent> replies = client.timeline(threadId);
        replies.removeFirst();

        client.resetTimelineForTest(threadId, replies, 40);
        QVERIFY(controller.rootInfo().value(QStringLiteral("pending")).toBool());
        QVERIFY(!controller.rootInfo().value(QStringLiteral("loaded")).toBool());

        QSignalSpy rootSpy(&controller, &ThreadController::rootInfoChanged);
        QTRY_VERIFY_WITH_TIMEOUT(
            !controller.rootInfo().value(QStringLiteral("pending")).toBool(),
            kSignalTimeoutMs);
        QVERIFY(rootSpy.count() >= 1);
        QVERIFY(!controller.rootInfo().value(QStringLiteral("loaded")).toBool());
    }

    void theThreadListKeepsNewestActivityFirstAcrossPages()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        controller.openList(kGeneral);
        QTRY_COMPARE_WITH_TIMEOUT(controller.listLoading(), false,
                                  kSignalTimeoutMs);

        const QDateTime base = QDateTime::fromMSecsSinceEpoch(
            1'700'000'000'000, QTimeZone::UTC);
        const auto thread = [&base](const QString &id, int rootSecs,
                                    int latestSecs = -1) {
            QVariantMap entry;
            entry.insert(QStringLiteral("rootEventId"), id);
            entry.insert(QStringLiteral("rootTimestamp"),
                         base.addSecs(rootSecs));
            entry.insert(QStringLiteral("latestTimestamp"),
                         latestSecs < 0 ? QDateTime()
                                        : base.addSecs(latestSecs));
            return QVariant(entry);
        };
        // Two pages from a server that bundles no latest reply, newest root
        // first; one old thread has a known newer reply and two roots tie.
        QVariantList threads;
        QStringList expected;
        for (int i = 40; i > 2; --i) {
            const QString id = QStringLiteral("$root%1").arg(i, 2, 10, QLatin1Char('0'));
            threads.append(thread(id, i * 10));
            expected.append(id);
        }
        threads.append(thread(QStringLiteral("$tieB"), 20));
        threads.append(thread(QStringLiteral("$tieA"), 20));
        threads.append(thread(QStringLiteral("$active"), 5, 1000));
        expected.prepend(QStringLiteral("$active"));
        expected.append(QStringLiteral("$tieA"));
        expected.append(QStringLiteral("$tieB"));

        Q_EMIT client.threadListUpdated(kGeneral, threads, true, false);
        QStringList shown;
        for (const QVariant &entry : controller.threadList())
            shown.append(entry.toMap().value(QStringLiteral("rootEventId")).toString());
        QCOMPARE(shown, expected);
    }

    void readingAThreadClearsItsUnreadDotInTheOpenList()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        controller.openList(kGeneral);
        QTRY_COMPARE_WITH_TIMEOUT(controller.listLoading(), false,
                                  kSignalTimeoutMs);

        const auto events = client.timeline(kGeneral);
        QVERIFY(events.size() >= 2);
        QVariantList threads;
        for (int i = 0; i < 2; ++i) {
            TimelineEvent root = events.at(i);
            root.isThreadRoot = true;
            root.threadUnread = true;
            client.changeEventAtForTest(kGeneral, i, root);
            QVariantMap entry;
            entry.insert(QStringLiteral("rootEventId"), root.eventId);
            entry.insert(QStringLiteral("rootTimestamp"), root.timestamp);
            threads.append(entry);
        }
        Q_EMIT client.threadListUpdated(kGeneral, threads, true, false);
        const auto unreadOf = [&controller](const QString &id) {
            for (const QVariant &entry : controller.threadList()) {
                const QVariantMap map = entry.toMap();
                if (map.value(QStringLiteral("rootEventId")).toString() == id)
                    return map.value(QStringLiteral("unread")).toBool();
            }
            return false;
        };
        const QString readRoot = events.at(0).eventId;
        const QString unreadRoot = events.at(1).eventId;
        QVERIFY(unreadOf(readRoot));
        QVERIFY(unreadOf(unreadRoot));

        TimelineEvent read = client.timeline(kGeneral).at(0);
        read.threadUnread = false;
        client.changeEventAtForTest(kGeneral, 0, read);
        QVERIFY(!unreadOf(readRoot));
        QVERIFY(unreadOf(unreadRoot));
        QCOMPARE(controller.threadList().size(), 2);
    }

    void anUnchangedThreadListDoesNotResetTheView()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        controller.openList(kGeneral);
        QTRY_COMPARE_WITH_TIMEOUT(controller.listLoading(), false,
                                  kSignalTimeoutMs);
        QVariantMap entry;
        entry.insert(QStringLiteral("rootEventId"), QStringLiteral("$a"));
        entry.insert(QStringLiteral("rootTimestamp"),
                     QDateTime::fromMSecsSinceEpoch(1'700'000'000'000, QTimeZone::UTC));
        const QVariantList threads{ entry };
        Q_EMIT client.threadListUpdated(kGeneral, threads, true, false);
        QSignalSpy changed(&controller, &ThreadController::listStateChanged);
        Q_EMIT client.threadListUpdated(kGeneral, threads, true, false);
        QCOMPARE(changed.count(), 0);
        entry.insert(QStringLiteral("rootEventId"), QStringLiteral("$b"));
        Q_EMIT client.threadListUpdated(kGeneral, threads + QVariantList{ entry },
                                        true, false);
        QCOMPARE(changed.count(), 1);
    }

    void theThreadListNamesARootTheTimelinesHaveNotReached()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        QString rootId;
        QVERIFY(openFixtureThread(client, controller, kGeneral, &rootId));
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        controller.openList(kGeneral);
        QTRY_VERIFY_WITH_TIMEOUT(!controller.threadList().isEmpty(),
                                 kSignalTimeoutMs);
        const QVariantMap entry = controller.threadList().first().toMap();
        const QString listed =
            entry.value(QStringLiteral("rootEventId")).toString();
        controller.openThread(kGeneral, listed);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        client.setPaginationDelayForTest(5);
        client.resetTimelineForTest(kGeneral, {}, 0);
        const QString threadId = MatrixClient::threadTimelineId(kGeneral, listed);
        QList<TimelineEvent> replies = client.timeline(threadId);
        replies.removeFirst();
        client.resetTimelineForTest(threadId, replies, 40);

        const QVariantMap info = controller.rootInfo();
        QVERIFY(info.value(QStringLiteral("loaded")).toBool());
        QCOMPARE(info.value(QStringLiteral("body")).toString(),
                 entry.value(QStringLiteral("rootPreview")).toString());
    }

    void anOpenThreadWithItsRootIsNotFilled()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        QString rootId;
        QVERIFY(openFixtureThread(client, controller, kGeneral, &rootId));
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        const QString threadId = MatrixClient::threadTimelineId(kGeneral,
                                                               rootId);
        client.resetTimelineForTest(threadId, client.timeline(threadId), 5);
        const int rows = controller.model()->rowCount();
        QTest::qWait(150);
        QCOMPARE(controller.model()->rowCount(), rows);
        QVERIFY(!client.paginating(threadId));
        QVERIFY(client.canPaginate(threadId));
    }

    void aThreadOrRoomChangeAbandonsAnInFlightReplySearch()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        client.setPaginationDelayForTest(120);
        ThreadController controller;
        controller.setClient(&client);
        controller.setNavigationPolicyForTest(3, 200, 3000);

        QString generalRoot;
        QVERIFY(openFixtureThread(client, controller, kGeneral, &generalRoot));
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        const QString generalThreadId =
            MatrixClient::threadTimelineId(kGeneral, generalRoot);
        client.resetTimelineForTest(generalThreadId,
                                    client.timeline(generalThreadId), 20);

        QSignalSpy located(&controller,
                           &ThreadController::navigationTargetLocated);

        controller.navigateToEvent(QStringLiteral("$gone-a:mock.local"));
        QVERIFY(controller.navigating());
        const QString devsRoot = firstThreadRootId(client, kDevs);
        QVERIFY(!devsRoot.isEmpty());
        controller.openThread(kDevs, devsRoot);
        QVERIFY(!controller.navigating());
        QVERIFY(controller.navigationHighlightEventId().isEmpty());
        QVERIFY(controller.navigationMessage().isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        QTest::qWait(250);
        QCOMPARE(located.count(), 0);
        QVERIFY(controller.navigationMessage().isEmpty());

        const QString devsThreadId =
            MatrixClient::threadTimelineId(kDevs, devsRoot);
        client.resetTimelineForTest(devsThreadId,
                                    client.timeline(devsThreadId), 20);
        controller.navigateToEvent(QStringLiteral("$gone-b:mock.local"));
        QVERIFY(controller.navigating());
        controller.handleCurrentRoomChanged(kGeneral);
        QCOMPARE(controller.state(), ThreadController::Closed);
        QVERIFY(!controller.navigating());
        QVERIFY(controller.navigationMessage().isEmpty());
        QTest::qWait(250);
        QCOMPARE(located.count(), 0);
        QVERIFY(controller.navigationMessage().isEmpty());
    }

    void aThreadDropResolvesAndAStaleAnswerIsDropped()
    {
        const auto reset = qScopeGuard([] {
            AttachmentQueueModel::setPortalRetrieveHook({});
        });
        std::function<void(bool, const QStringList &)> pending;
        AttachmentQueueModel::setPortalRetrieveHook(
            [&](const QString &,
                std::function<void(bool, const QStringList &)> done) {
                pending = std::move(done);
            });
        QTemporaryDir dir;
        const QString exported = dir.filePath(QStringLiteral("drop.bin"));
        {
            QFile f(exported);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(QByteArray(16, 'd'));
        }
        const QUrl hostPath = QUrl::fromLocalFile(
            dir.filePath(QStringLiteral("host/drop.bin")));

        MockMatrixClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);
        const QString firstRoot = firstThreadRootId(client, kGeneral);
        controller.openThread(kGeneral, firstRoot);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);

        controller.addDroppedAttachments({hostPath}, QStringLiteral("k1"));
        QVERIFY(pending);
        pending(true, {exported});
        QCOMPARE(controller.attachments()->rowCount(), 1);
        controller.attachments()->clearAll();

        pending = nullptr;
        controller.addDroppedAttachments({hostPath}, QStringLiteral("k2"));
        QVERIFY(pending);
        const QString secondRoot = client.timeline(kGeneral).first().eventId;
        QVERIFY(secondRoot != firstRoot);
        client.sendThreadReply(kGeneral, secondRoot, QStringLiteral("x"));
        controller.openThread(kGeneral, secondRoot);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        pending(true, {exported});
        QCOMPARE(controller.attachments()->rowCount(), 0);

        pending = nullptr;
        controller.addDroppedAttachments({hostPath}, QStringLiteral("k3"));
        QVERIFY(pending);
        client.logout();
        pending(true, {exported});
        QCOMPARE(controller.attachments()->rowCount(), 0);
    }

    // Latency sweep (perf-threads): a large room + thread list must not turn
    // one list update into a per-thread room scan, and open/switch/close
    // timings are logged per interaction. PERF: lines carry the numbers.
    void aLargeThreadListUpdateReadsTheRoomTimelineOnce()
    {
        CountingClient client;
        QVERIFY(login(client));
        ThreadController controller;
        controller.setClient(&client);

        const QDateTime base = QDateTime::fromMSecsSinceEpoch(
            1'700'000'000'000, QTimeZone::UTC);
        QList<TimelineEvent> events;
        const auto plain = [&base](const QString &id, int secs) {
            TimelineEvent e;
            e.eventId = id;
            e.itemId = QStringLiteral("uid-%1").arg(id);
            e.sender = QStringLiteral("@alice:mock.local");
            e.senderDisplayName = QStringLiteral("Alice");
            e.body = QStringLiteral("row %1 with some ordinary text").arg(id);
            e.timestamp = base.addSecs(secs);
            return e;
        };
        // Thread A: root at 100, 300 replies. Thread B: root at 4500, 300 replies.
        for (int i = 0; i < 6000; ++i) {
            TimelineEvent e = plain(QStringLiteral("$e%1").arg(i), i);
            if (i == 100) {
                e.eventId = QStringLiteral("$bigA");
                e.isThreadRoot = true;
                e.threadReplyCount = 300;
            } else if (i == 4500) {
                e.eventId = QStringLiteral("$bigB");
                e.isThreadRoot = true;
                e.threadReplyCount = 300;
            } else if (i > 100 && i <= 400) {
                e.threadRootId = QStringLiteral("$bigA");
                e.body = QStringLiteral("thread A reply %1").arg(i);
            } else if (i > 4500 && i <= 4800) {
                e.threadRootId = QStringLiteral("$bigB");
                e.body = QStringLiteral("thread B reply %1").arg(i);
            }
            events.append(e);
        }
        // 600 list roots at the very end, half unread: the worst scan shape.
        const int kRoots = 600;
        for (int i = 0; i < kRoots; ++i) {
            TimelineEvent e = plain(QStringLiteral("$root%1").arg(i), 10000 + i);
            e.isThreadRoot = true;
            e.threadReplyCount = 3;
            e.threadUnread = i % 2 == 0;
            e.timestamp = base.addSecs(10000 + i);
            e.threadLatestTimestamp = e.timestamp.addSecs(30);
            events.append(e);
        }
        client.resetTimelineForTest(kGeneral, events, 0);

        const auto measure = [](const char *label, auto &&call) {
            QElapsedTimer timer;
            timer.start();
            call();
            const qint64 ms = timer.elapsed();
            qInfo("PERF %s syncMs=%lld", label, static_cast<long long>(ms));
            return ms;
        };

        measure("openThread", [&] {
            controller.openThread(kGeneral, QStringLiteral("$bigA"));
        });
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        QVERIFY(controller.model()->rowCount() > 250);
        measure("switchThread", [&] {
            controller.openThread(kGeneral, QStringLiteral("$bigB"));
        });
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), ThreadController::Ready,
                                  kSignalTimeoutMs);
        measure("rootInfo", [&] { (void)controller.rootInfo(); });
        measure("replyCount", [&] { (void)controller.replyCount(); });
        controller.setText(QStringLiteral("a draft that close must keep"));
        measure("close", [&] { controller.close(); });
        QCOMPARE(controller.state(), ThreadController::Closed);

        controller.openList(kGeneral);
        QTRY_COMPARE_WITH_TIMEOUT(controller.listLoading(), false,
                                  kSignalTimeoutMs);

        QVariantList entries;
        entries.reserve(kRoots);
        for (int i = 0; i < kRoots; ++i) {
            QVariantMap entry;
            entry.insert(QStringLiteral("rootEventId"),
                         QStringLiteral("$root%1").arg(i));
            entry.insert(QStringLiteral("rootTimestamp"),
                         base.addSecs(10000 + i));
            entry.insert(QStringLiteral("latestTimestamp"),
                         base.addSecs(10000 + i + 30));
            entry.insert(QStringLiteral("replyCount"), 3);
            entry.insert(QStringLiteral("rootSender"),
                         QStringLiteral("@alice:mock.local"));
            entry.insert(QStringLiteral("rootSenderName"),
                         QStringLiteral("Alice"));
            entry.insert(QStringLiteral("rootPreview"),
                         QStringLiteral("thread %1 #topic%2\nsecond line of the "
                                        "root preview with enough words to make "
                                        "tag scanning do real work here")
                             .arg(i)
                             .arg(i % 17));
            entries.append(entry);
        }
        client.timelineCalls = 0;
        client.timelineEventsReturned = 0;
        const qint64 listMs = measure("threadListUpdated600", [&] {
            Q_EMIT client.threadListUpdated(kGeneral, entries, true, false);
        });
        QCOMPARE(controller.threadList().size(), kRoots);
        qInfo("PERF threadListUpdated600 timelineCalls=%d eventsScanned=%d",
              client.timelineCalls, client.timelineEventsReturned);
        // One room fetch per update, however many threads it carries. The old
        // handler fetched and rescanned per thread (2 passes).
        QVERIFY2(client.timelineCalls <= 2,
                 qPrintable(QStringLiteral("timelineCalls=%1")
                                .arg(client.timelineCalls)));
        QVERIFY(listMs < 2000);
        // Unread flags survive the batching unchanged.
        const auto unreadOf = [&controller](const QString &id) {
            for (const QVariant &entry : controller.threadList()) {
                const QVariantMap map = entry.toMap();
                if (map.value(QStringLiteral("rootEventId")).toString() == id)
                    return map.value(QStringLiteral("unread")).toBool();
            }
            return false;
        };
        QVERIFY(unreadOf(QStringLiteral("$root0")));
        QVERIFY(!unreadOf(QStringLiteral("$root1")));
        QVERIFY(unreadOf(QStringLiteral("$root598")));
        QVERIFY(!unreadOf(QStringLiteral("$root599")));

        const QVariantList listed = controller.threadList();
        measure("forumList600", [&] {
            (void)controller.forumList(listed, QStringLiteral("activity"),
                                       QStringLiteral("all"), QString{});
        });
        measure("forumTags600", [&] {
            (void)controller.forumTags(listed);
        });
        QCOMPARE(controller.forumList(listed, QStringLiteral("activity"),
                                      QStringLiteral("all"), QString{})
                     .size(),
                 kRoots);
        QVERIFY(controller.forumTags(listed).contains(
            QStringLiteral("topic3")));
    }
};

QTEST_MAIN(ThreadControllerTest)
#include "ThreadControllerTest.moc"
