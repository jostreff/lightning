
#include "app/RoomPollsController.h"
#include "matrix/MatrixClient.h"

#include <QSignalSpy>
#include <QtTest/QtTest>

namespace {

class FakeClient final : public MatrixClient
{
    Q_OBJECT
public:
    using MatrixClient::MatrixClient;

    quint64 nextOp = 1;
    bool pollsSupported = true;
    bool refuseFetches = false;
    int fetchCalls = 0;
    int endCalls = 0;
    QList<int> fetchWindows;
    QString lastEndRoom;
    QString lastEndThread;
    QString lastEndEvent;
    quint64 lastFetchOp = 0;

    void login(const QString &, const QString &, const QString &) override {}
    void logout() override { Q_EMIT loggedOut(); }
    bool restoreSession() override { return false; }
    bool isLoggedIn() const override { return true; }
    QString currentUserId() const override
    { return QStringLiteral("@me:example.org"); }
    QString homeserverUrl() const override { return {}; }
    void startSync() override {}
    void stopSync() override {}
    ConnectionState connectionState() const override { return Syncing; }
    QList<RoomInfo> rooms() const override { return {}; }
    QList<TimelineEvent> timeline(const QString &) const override { return {}; }
    QString displayNameFor(const QString &, const QString &id) const override
    { return id; }
    QString avatarMxcFor(const QString &, const QString &) const override
    { return {}; }
    QStringList typingUsersFor(const QString &) const override { return {}; }
    QUrl mediaDownloadUrl(const QString &) const override { return {}; }
    QUrl mediaThumbnailUrl(const QString &, int, int, bool) const override
    { return {}; }
    void sendTextMessage(const QString &, const QString &) override {}
    void sendReply(const QString &, const QString &, const QString &) override {}
    void editMessage(const QString &, const QString &, const QString &) override {}
    void redactEvent(const QString &, const QString &, const QString &) override {}
    void toggleReaction(const QString &, const QString &, const QString &) override {}
    void sendTyping(const QString &, bool, int) override {}
    void sendReadReceipt(const QString &, const QString &) override {}
    void sendImage(const QString &, const QString &) override {}
    void sendFile(const QString &, const QString &) override {}
    void loadOlderMessages(const QString &) override {}
    bool canPaginate(const QString &) const override { return false; }
    bool paginating(const QString &) const override { return false; }

    bool supportsRoomPolls() const override { return pollsSupported; }
    quint64 requestRoomPolls(const QString &, int windowDays) override
    {
        if (!pollsSupported || refuseFetches)
            return 0;
        ++fetchCalls;
        fetchWindows.append(windowDays);
        lastFetchOp = nextOp++;
        return lastFetchOp;
    }
    void endPoll(const QString &roomId, const QString &threadRootId,
                 const QString &pollStartEventId) override
    {
        ++endCalls;
        lastEndRoom = roomId;
        lastEndThread = threadRootId;
        lastEndEvent = pollStartEventId;
    }
};

QVariantMap pollEntry(const QString &eventId, qlonglong ts, bool ended,
                      bool canEnd, bool inThread = false,
                      const QString &threadRootId = QString())
{
    QVariantMap e;
    e.insert(QStringLiteral("eventId"), eventId);
    e.insert(QStringLiteral("question"), QStringLiteral("Question ") + eventId);
    e.insert(QStringLiteral("sender"), QStringLiteral("@me:example.org"));
    e.insert(QStringLiteral("senderDisplayName"), QStringLiteral("Me"));
    e.insert(QStringLiteral("senderAvatarUrl"), QString());
    e.insert(QStringLiteral("timestampMs"), ts);
    e.insert(QStringLiteral("ended"), ended);
    e.insert(QStringLiteral("totalVoters"), 3);
    e.insert(QStringLiteral("youVoted"), true);
    e.insert(QStringLiteral("canEndPoll"), canEnd);
    e.insert(QStringLiteral("inThread"), inThread);
    e.insert(QStringLiteral("threadRootId"), threadRootId);
    return e;
}

QVariantMap snapshot(const QVariantList &entries, int windowDays = 30,
                     bool hasMore = false, bool ok = true)
{
    QVariantMap s;
    s.insert(QStringLiteral("ok"), ok);
    s.insert(QStringLiteral("windowDays"), windowDays);
    s.insert(QStringLiteral("hasMore"), hasMore);
    s.insert(QStringLiteral("category"), QString());
    s.insert(QStringLiteral("entries"), entries);
    return s;
}

QStringList idsOf(const QVariantList &entries)
{
    QStringList ids;
    for (const QVariant &e : entries)
        ids.append(e.toMap().value(QStringLiteral("eventId")).toString());
    return ids;
}

const QString kRoom = QStringLiteral("!room:example.org");
const QString kOther = QStringLiteral("!other:example.org");
const QString kPollA = QStringLiteral("$a:example.org");
const QString kPollB = QStringLiteral("$b:example.org");
const QString kPollC = QStringLiteral("$c:example.org");

}

class RoomPollsTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void activeAndPastSplitNewestFirst()
    {
        FakeClient client;
        RoomPollsController ctl;
        ctl.setClient(&client);
        ctl.setRoomId(kRoom);
        ctl.ensureLoaded();

        Q_EMIT client.roomPollsReceived(
            client.lastFetchOp, kRoom,
            snapshot({
                pollEntry(kPollA, 1000, false, true),
                pollEntry(kPollB, 3000, true, false),
                pollEntry(kPollC, 2000, false, false, true,
                          QStringLiteral("$root:example.org")),
            }));

        QCOMPARE(idsOf(ctl.activePolls()),
                 QStringList({ kPollC, kPollA }));
        QCOMPARE(idsOf(ctl.pastPolls()), QStringList({ kPollB }));
        QVERIFY(ctl.activePolls().at(0).toMap()
                    .value(QStringLiteral("inThread")).toBool());
        QCOMPARE(ctl.activePolls().at(0).toMap()
                     .value(QStringLiteral("threadRootId")).toString(),
                 QStringLiteral("$root:example.org"));
        QVERIFY(!ctl.loading());
    }

    void endEventMovesPollToPast()
    {
        FakeClient client;
        RoomPollsController ctl;
        ctl.setClient(&client);
        ctl.setRoomId(kRoom);
        ctl.ensureLoaded();
        Q_EMIT client.roomPollsReceived(
            client.lastFetchOp, kRoom,
            snapshot({ pollEntry(kPollA, 1000, false, true) }));
        QCOMPARE(ctl.activePolls().size(), 1);

        const int fetches = client.fetchCalls;
        Q_EMIT client.roomPollsChanged(kRoom);
        QTRY_COMPARE_WITH_TIMEOUT(client.fetchCalls, fetches + 1, 3000);

        Q_EMIT client.roomPollsReceived(
            client.lastFetchOp, kRoom,
            snapshot({ pollEntry(kPollA, 1000, true, false) }));
        QCOMPARE(ctl.activePolls().size(), 0);
        QCOMPARE(idsOf(ctl.pastPolls()), QStringList({ kPollA }));
        QVERIFY(!ctl.canEndPoll(kPollA));
    }

    void endPollGateUsesTheEntryPermissionAndThreadTarget()
    {
        FakeClient client;
        RoomPollsController ctl;
        ctl.setClient(&client);
        ctl.setRoomId(kRoom);
        ctl.ensureLoaded();
        Q_EMIT client.roomPollsReceived(
            client.lastFetchOp, kRoom,
            snapshot({
                pollEntry(kPollA, 1000, false, true, true,
                          QStringLiteral("$root:example.org")),
                pollEntry(kPollB, 2000, false, false),
                pollEntry(kPollC, 3000, true, true),
            }));

        QVERIFY(ctl.canEndPoll(kPollA));
        QVERIFY(!ctl.canEndPoll(kPollB));
        QVERIFY(!ctl.canEndPoll(kPollC));
        QVERIFY(!ctl.canEndPoll(QString()));

        ctl.endPoll(kPollB);
        ctl.endPoll(kPollC);
        QCOMPARE(client.endCalls, 0);

        ctl.endPoll(kPollA);
        QCOMPARE(client.endCalls, 1);
        QCOMPARE(client.lastEndRoom, kRoom);
        QCOMPARE(client.lastEndThread, QStringLiteral("$root:example.org"));
        QCOMPARE(client.lastEndEvent, kPollA);
        QVERIFY(ctl.pending());
        QVERIFY(!ctl.canEndPoll(kPollA));
    }

    void loadFurtherBackWidensTheWindow()
    {
        FakeClient client;
        RoomPollsController ctl;
        ctl.setClient(&client);
        ctl.setRoomId(kRoom);
        ctl.ensureLoaded();
        Q_EMIT client.roomPollsReceived(
            client.lastFetchOp, kRoom,
            snapshot({ pollEntry(kPollA, 1000, false, true) }, 30, true));
        QVERIFY(ctl.hasMore());
        QCOMPARE(ctl.windowDays(), 30);

        ctl.loadFurtherBack();
        QCOMPARE(ctl.windowDays(), 60);
        QCOMPARE(client.fetchWindows.last(), 60);

        Q_EMIT client.roomPollsReceived(
            client.lastFetchOp, kRoom,
            snapshot({ pollEntry(kPollA, 1000, false, true) }, 60, false));
        QVERIFY(!ctl.hasMore());
    }

    void roomSwitchDropsTheListAndRejectsTheOldRoomsAnswer()
    {
        FakeClient client;
        RoomPollsController ctl;
        ctl.setClient(&client);
        ctl.setRoomId(kRoom);
        ctl.ensureLoaded();
        const quint64 staleOp = client.lastFetchOp;

        ctl.setRoomId(kOther);
        QCOMPARE(ctl.activePolls().size(), 0);
        QCOMPARE(ctl.windowDays(), 30);
        QVERIFY(!ctl.hasMore());

        Q_EMIT client.roomPollsReceived(
            staleOp, kRoom,
            snapshot({ pollEntry(kPollA, 1000, false, true) }));
        QCOMPARE(ctl.activePolls().size(), 0);
        QVERIFY(!ctl.canEndPoll(kPollA));
    }

    void staleRoomPokeIsIgnored()
    {
        FakeClient client;
        RoomPollsController ctl;
        ctl.setClient(&client);
        ctl.setRoomId(kRoom);
        const int fetches = client.fetchCalls;
        Q_EMIT client.roomPollsChanged(kOther);
        QTest::qWait(700);
        QCOMPARE(client.fetchCalls, fetches);
    }

    void signOutClearsEverything()
    {
        FakeClient client;
        RoomPollsController ctl;
        ctl.setClient(&client);
        ctl.setRoomId(kRoom);
        ctl.ensureLoaded();
        Q_EMIT client.roomPollsReceived(
            client.lastFetchOp, kRoom,
            snapshot({ pollEntry(kPollA, 1000, false, true) }, 60, true));
        QCOMPARE(ctl.activePolls().size(), 1);

        Q_EMIT client.loggedOut();
        QCOMPARE(ctl.activePolls().size(), 0);
        QCOMPARE(ctl.pastPolls().size(), 0);
        QVERIFY(!ctl.hasMore());
        QVERIFY(!ctl.canEndPoll(kPollA));
    }

    void firstLoadIsLazyAndEnsureLoadedFetchesOnce()
    {
        FakeClient client;
        RoomPollsController ctl;
        ctl.setClient(&client);
        ctl.setRoomId(kRoom);
        QCOMPARE(client.fetchCalls, 0);

        Q_EMIT client.roomPollsChanged(kRoom);
        QTest::qWait(700);
        QCOMPARE(client.fetchCalls, 0);

        ctl.ensureLoaded();
        QCOMPARE(client.fetchCalls, 1);
        ctl.ensureLoaded();
        QCOMPARE(client.fetchCalls, 1);

        Q_EMIT client.roomPollsReceived(
            client.lastFetchOp, kRoom,
            snapshot({ pollEntry(kPollA, 1000, false, true) }));
        ctl.ensureLoaded();
        QCOMPARE(client.fetchCalls, 1);
        QCOMPARE(ctl.activePolls().size(), 1);
    }

    void failedSnapshotReportsErrorAndKeepsTheLists()
    {
        FakeClient client;
        RoomPollsController ctl;
        ctl.setClient(&client);
        ctl.setRoomId(kRoom);
        ctl.ensureLoaded();
        Q_EMIT client.roomPollsReceived(
            client.lastFetchOp, kRoom,
            snapshot({ pollEntry(kPollA, 1000, false, true) }));
        QCOMPARE(ctl.activePolls().size(), 1);

        ctl.refresh();
        QVariantMap failed = snapshot({}, 30, false, false);
        failed.insert(QStringLiteral("category"),
                      QStringLiteral("rate_limited"));
        Q_EMIT client.roomPollsReceived(client.lastFetchOp, kRoom, failed);

        QVERIFY(!ctl.error().isEmpty());
        QVERIFY(!ctl.loading());
        QCOMPARE(idsOf(ctl.activePolls()), QStringList({ kPollA }));
    }

    void synchronousRefusalReportsError()
    {
        FakeClient client;
        client.refuseFetches = true;
        RoomPollsController ctl;
        ctl.setClient(&client);
        ctl.setRoomId(kRoom);
        ctl.ensureLoaded();

        QVERIFY(!ctl.error().isEmpty());
        QVERIFY(!ctl.loading());
        QCOMPARE(client.fetchCalls, 0);
    }

    void unsupportedBackendOffersNothing()
    {
        FakeClient client;
        client.pollsSupported = false;
        RoomPollsController ctl;
        ctl.setClient(&client);
        ctl.setRoomId(kRoom);

        QVERIFY(!ctl.supported());
        QCOMPARE(client.fetchCalls, 0);
        QVERIFY(!ctl.canEndPoll(kPollA));
        ctl.endPoll(kPollA);
        ctl.loadFurtherBack();
        QCOMPARE(client.endCalls, 0);
        QCOMPARE(ctl.windowDays(), 30);
    }
};

QTEST_MAIN(RoomPollsTest)
#include "RoomPollsTest.moc"
