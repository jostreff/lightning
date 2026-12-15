#include "app/SettingsManager.h"
#include "matrix/CppHttpMatrixClient.h"
#include "matrix/MockMatrixClient.h"
#include "matrix/RustTimelineIngest.h"
#include "matrix/RustTimelineMirror.h"

#ifdef ENABLE_RUST_SDK_BACKEND
#include "matrix/RustSdkMatrixClient.h"
#endif

#include <QFile>
#include <QHash>
#include <QJsonObject>
#include <QSignalSpy>
#include <QStringList>
#include <QTest>

class MultiViewClientTest : public QObject
{
    Q_OBJECT

private slots:
    void perViewTrackersAcceptOnlyTheirOwnGeneration();
    void openRoomTimelineStillResetsEveryView();
    void reloadRetiresOnlyTheOtherViews();
    void reloadAndReuseReachTheIdentityRegistry();
    void mockReportsFourAndRecordsViews();
    void mockThreadViewsArePerRoot();
    void nonRustDefaultBackendKeepsOneView();
    void staleLifecycleEventsDoNotHitAReopenedView();
    void closeThenReopenThroughThePublicApiIgnoresTheOldView();
    void deferredRecoveryIsScopedToTheSameViewRequest();
    void warmSubscriptionFollowsSuccessfulViewAdmission();
    void openingATimelineErasesItsTrackerBeforeRetiringTheMirror();
#ifdef ENABLE_RUST_SDK_BACKEND
    void failedIdentityOperationOutcomeReachesIdentityHandling();
    void closingTheTimelineTrimsTheRoomMirror();
    void aClosedViewEventTrimsTheRoomMirror();
#endif

private:
    static QString sourceFile(const QString &path)
    {
        QFile file(QStringLiteral(LIGHTNING_SOURCE_DIR "/src/matrix/") + path);
        if (!file.open(QIODevice::ReadOnly))
            return {};
        return QString::fromUtf8(file.readAll());
    }
};

void MultiViewClientTest::perViewTrackersAcceptOnlyTheirOwnGeneration()
{
    QHash<QString, matrix::rust_timeline::TimelineGenerationTracker> trackers;
    trackers[QStringLiteral("!a:x")].request(QStringLiteral("!a:x"));
    trackers[QStringLiteral("!b:x")].request(QStringLiteral("!b:x"));

    QVERIFY(trackers[QStringLiteral("!a:x")]
                .adoptReset(QStringLiteral("!a:x"), 7));
    QVERIFY(trackers[QStringLiteral("!b:x")]
                .adoptReset(QStringLiteral("!b:x"), 9));

    QVERIFY(trackers[QStringLiteral("!a:x")]
                .accepts(QStringLiteral("!a:x"), 7));
    QVERIFY(!trackers[QStringLiteral("!a:x")]
                 .accepts(QStringLiteral("!a:x"), 9));
    QVERIFY(!trackers[QStringLiteral("!a:x")]
                 .accepts(QStringLiteral("!b:x"), 9));
    QVERIFY(trackers[QStringLiteral("!b:x")]
                .accepts(QStringLiteral("!b:x"), 9));
    QVERIFY(!trackers[QStringLiteral("!b:x")]
                 .accepts(QStringLiteral("!b:x"), 7));

    trackers[QStringLiteral("!a:x")].request(QStringLiteral("!a:x"));
    QVERIFY(!trackers[QStringLiteral("!a:x")]
                 .accepts(QStringLiteral("!a:x"), 7));
    QVERIFY2(!trackers[QStringLiteral("!a:x")]
                  .adoptReset(QStringLiteral("!a:x"), 7),
             "a reset at or below the last seen generation is stale");
    QVERIFY(trackers[QStringLiteral("!a:x")]
                .adoptReset(QStringLiteral("!a:x"), 8));
}

void MultiViewClientTest::openRoomTimelineStillResetsEveryView()
{
    const QString source = sourceFile(QStringLiteral("RustSdkMatrixClient.cpp"));
    QVERIFY2(!source.isEmpty(), "RustSdkMatrixClient.cpp not readable");

    const qsizetype start = source.indexOf(
        QStringLiteral("void RustSdkMatrixClient::openRoomTimeline("));
    QVERIFY(start >= 0);
    const qsizetype end = source.indexOf(
        QStringLiteral("bool RustSdkMatrixClient::openRoomView("), start);
    QVERIFY(end > start);
    const QString body = source.mid(start, end - start);
    QVERIFY2(body.contains(QStringLiteral("m_timelineTrackers.clear()")),
             qPrintable(body));
    QVERIFY2(body.contains(QStringLiteral("clearThreadTimelineState()")),
             qPrintable(body));
    QVERIFY2(body.contains(QStringLiteral("mx_rust_timeline_open(")),
             qPrintable(body));

    const qsizetype viewStart = end;
    const qsizetype viewEnd = source.indexOf(
        QStringLiteral("void RustSdkMatrixClient::closeRoomView("), viewStart);
    QVERIFY(viewEnd > viewStart);
    const QString view = source.mid(viewStart, viewEnd - viewStart);
    QVERIFY2(view.contains(QStringLiteral("mx_rust_timeline_view_open(")),
             qPrintable(view));
    const qsizetype dupStart = view.indexOf(
        QStringLiteral("if (m_timelineTrackers.contains(roomId))"));
    const qsizetype dupEnd = view.indexOf(
        QStringLiteral("if (m_timelineTrackers.size() >= maxRoomViews())"),
        dupStart);
    QVERIFY(dupStart >= 0);
    QVERIFY(dupEnd > dupStart);
    const QString duplicate = view.mid(dupStart, dupEnd - dupStart);
    QVERIFY2(duplicate.contains(QStringLiteral("++m_roomViewRefs[roomId]")),
             "a duplicate view only adds a C++ owner");
    QVERIFY2(!duplicate.contains(QStringLiteral("mx_rust_timeline_view_open(")),
             "one Rust view_open per room lifetime, not one per pane");
    QVERIFY2(!view.contains(QStringLiteral("retireRoomTimelineMirror(")),
             "opening a view must not retire another room's mirror");

    const qsizetype closeStart = viewEnd;
    const qsizetype closeEnd = source.indexOf(
        QStringLiteral("void RustSdkMatrixClient::openThread("), closeStart);
    QVERIFY(closeEnd > closeStart);
    const QString close = source.mid(closeStart, closeEnd - closeStart);
    QVERIFY2(close.contains(QStringLiteral("m_roomViewRefs")),
             "closing one of several views must not close the subscription");
    QVERIFY2(close.contains(QStringLiteral("mx_rust_timeline_view_close(")),
             qPrintable(close));
}

void MultiViewClientTest::reloadRetiresOnlyTheOtherViews()
{
    const QString source = sourceFile(QStringLiteral("RustSdkMatrixClient.cpp"));
    QVERIFY2(!source.isEmpty(), "RustSdkMatrixClient.cpp not readable");

    const qsizetype start = source.indexOf(
        QStringLiteral("bool RustSdkMatrixClient::reloadRoomTimelineAtLive("));
    QVERIFY(start >= 0);
    const qsizetype end = source.indexOf(
        QStringLiteral("void RustSdkMatrixClient::refuseSend("), start);
    QVERIFY(end > start);
    const QString reload = source.mid(start, end - start);
    QVERIFY2(reload.contains(QStringLiteral("if (oldRoom != roomId)")),
             "the reloaded room stays owned; the other views retire");
    QVERIFY2(reload.contains(QStringLiteral("Q_EMIT roomViewClosed(oldRoom)")),
             "every retired view must clear its warning state");
    QVERIFY2(reload.contains(
                 QStringLiteral("m_roomViewRefs.insert(roomId, qMax(1, openRefs))")),
             "the retained view keeps its owner count");
    QVERIFY2(reload.contains(
                 QStringLiteral("m_identityWarningsBindings.insert(roomId, binding)")),
             "the retained view keeps its subscription binding");
    QVERIFY2(reload.contains(QStringLiteral("Q_EMIT roomViewClosed(roomId)")),
             "a failed reload also retires the reloaded view");
    const qsizetype eraseAt = reload.indexOf(
        QStringLiteral("m_timelineTrackers.remove(oldRoom)"));
    const qsizetype retireAt = reload.indexOf(
        QStringLiteral("retireRoomTimelineMirror(oldRoom)"));
    QVERIFY2(eraseAt >= 0 && retireAt > eraseAt,
             "the other views' mirrors retire after their trackers go");
}

void MultiViewClientTest::reloadAndReuseReachTheIdentityRegistry()
{
    QFile lib(QStringLiteral(LIGHTNING_SOURCE_DIR "/rust/src/lib.rs"));
    QVERIFY2(lib.open(QIODevice::ReadOnly), "rust/src/lib.rs not readable");
    const QString libSource = QString::fromUtf8(lib.readAll());
    const qsizetype reloadStart = libSource.indexOf(
        QStringLiteral("mx_rust_timeline_reload_at_live"));
    QVERIFY(reloadStart >= 0);
    const qsizetype reloadEnd = libSource.indexOf(
        QStringLiteral("#[no_mangle]"), reloadStart + 1);
    QVERIFY(reloadEnd > reloadStart);
    const QString reload = libSource.mid(reloadStart, reloadEnd - reloadStart);
    QVERIFY2(reload.contains(QStringLiteral("retain_only(&bridge.events, &room_id)")),
             "reload must retire the identity subscriptions of other views");
    QVERIFY2(reload.contains(
                 QStringLiteral("open_identity_view(bridge, &client, &room_id)")),
             "reload must reconcile identity subscriptions with the visible rooms");

    QFile identities(
        QStringLiteral(LIGHTNING_SOURCE_DIR "/rust/src/identities.rs"));
    QVERIFY2(identities.open(QIODevice::ReadOnly),
             "rust/src/identities.rs not readable");
    const QString identitiesSource =
        QString::fromUtf8(identities.readAll());
    QVERIFY2(identitiesSource.contains(QStringLiteral("pub fn sync_visible")),
             "reload needs a registry operation that retires other rooms");
    QVERIFY2(identitiesSource.contains(QStringLiteral("pub fn replay_snapshot")),
             "a reused subscription must still deliver a ready snapshot");
}

void MultiViewClientTest::mockReportsFourAndRecordsViews()
{
    MockMatrixClient mock;
    QCOMPARE(mock.maxRoomViews(), 4);

    QVERIFY(mock.openRoomView(QStringLiteral("!general:mock.local")));
    QVERIFY(mock.openRoomView(QStringLiteral("!devs:mock.local")));
    QVERIFY(mock.openRoomView(QStringLiteral("!general:mock.local")));
    QCOMPARE(mock.openRoomViews().size(), 2);
    QVERIFY(mock.openRoomViews().contains(QStringLiteral("!general:mock.local")));
    QVERIFY(mock.openRoomViews().contains(QStringLiteral("!devs:mock.local")));

    mock.closeRoomView(QStringLiteral("!general:mock.local"));
    QCOMPARE(mock.openRoomViews(),
             (QStringList{QStringLiteral("!general:mock.local"),
                          QStringLiteral("!devs:mock.local")}));

    mock.closeRoomView(QStringLiteral("!general:mock.local"));
    QCOMPARE(mock.openRoomViews(),
             QStringList{QStringLiteral("!devs:mock.local")});

    QVERIFY(!mock.openRoomView(QStringLiteral("!missing:mock.local")));
}

void MultiViewClientTest::mockThreadViewsArePerRoot()
{
    MockMatrixClient mock;
    const auto timeline = mock.timeline(QStringLiteral("!general:mock.local"));
    QVERIFY(!timeline.isEmpty());
    const QString rootA = timeline.first().eventId;
    const QString rootB = timeline.last().eventId;
    QVERIFY(rootA != rootB);

    QVERIFY(mock.openThreadView(QStringLiteral("!general:mock.local"), rootA));
    QVERIFY(mock.openThreadView(QStringLiteral("!general:mock.local"), rootB));
    QCOMPARE(mock.openThreadViewsForTest().size(), 2);

    mock.closeThreadView(QStringLiteral("!general:mock.local"), rootA);
    QCOMPARE(mock.openThreadViewsForTest().size(), 1);

    QVERIFY(mock.openThreadView(QStringLiteral("!general:mock.local"), rootA));
    mock.openThread(QStringLiteral("!general:mock.local"), rootB);
    QVERIFY2(mock.openThreadViewsForTest().size() == 1,
             "openThread keeps closing every thread view before opening one");
}


void MultiViewClientTest::nonRustDefaultBackendKeepsOneView()
{
    SettingsManager settings;
    CppHttpMatrixClient client(&settings);
    QCOMPARE(client.maxRoomViews(), 1);
    QVERIFY(client.openRoomView(QStringLiteral("!a:x")));
    QCOMPARE(client.openRoomViews(), QStringList{QStringLiteral("!a:x")});
    QVERIFY(client.openRoomView(QStringLiteral("!a:x")));
    QVERIFY(!client.openRoomView(QStringLiteral("!b:x")));
    QCOMPARE(client.openRoomViews().size(), 1);
    client.closeRoomView(QStringLiteral("!a:x"));
    QVERIFY(client.openRoomViews().isEmpty());
    QVERIFY(client.openThreadView(QStringLiteral("!a:x"), QStringLiteral("$r")));
    client.closeThreadView(QStringLiteral("!a:x"), QStringLiteral("$r"));
}

void MultiViewClientTest::staleLifecycleEventsDoNotHitAReopenedView()
{
#ifndef ENABLE_RUST_SDK_BACKEND
    QSKIP("needs the Rust backend");
#else
    SettingsManager settings;
    RustSdkMatrixClient client(&settings);
    const QString room = QStringLiteral("!r:example.org");
    const QString root = QStringLiteral("$root:example.org");

    auto item = [](const QString &id, const QString &body) {
        return QJsonObject{{QStringLiteral("item_id"), id},
                           {QStringLiteral("kind"), QStringLiteral("event")},
                           {QStringLiteral("event_id"), id},
                           {QStringLiteral("sender"), QStringLiteral("@a:b")},
                           {QStringLiteral("msgtype"), QStringLiteral("text")},
                           {QStringLiteral("body"), body},
                           {QStringLiteral("timestamp_ms"), 1700000000000.0}};
    };
    auto reset = [&](const char *type, const QString &genField, quint64 generation,
                     const QJsonArray &items) {
        return QJsonObject{{QStringLiteral("type"), QString::fromLatin1(type)},
                           {QStringLiteral("room_id"), room},
                           {QString(genField), static_cast<double>(generation)},
                           {QStringLiteral("items"), items}};
    };

    auto &roomView = client.m_timelineTrackers[room];
    roomView.request(room);
    client.handleRustEventForTest(reset("timeline_reset", "room_generation", 5,
                                        QJsonArray{item(QStringLiteral("$old"),
                                                        QStringLiteral("old"))}));
    QCOMPARE(roomView.generation(), quint64(5));

    roomView.request(room);
    QSignalSpy errors(&client, &MatrixClient::errorOccurred);
    client.handleRustEventForTest(
        QJsonObject{{QStringLiteral("type"), QStringLiteral("timeline_closed")},
                    {QStringLiteral("room_id"), room},
                    {QStringLiteral("room_generation"), 5.0}});
    QVERIFY2(client.roomTimelineStillOpen(room),
             "a stale close removed the reopened room view");
    client.handleRustEventForTest(
        QJsonObject{{QStringLiteral("type"), QStringLiteral("timeline_error")},
                    {QStringLiteral("room_id"), room},
                    {QStringLiteral("room_generation"), 5.0},
                    {QStringLiteral("category"), QStringLiteral("ignored")}});
    QCOMPARE(errors.count(), 0);
    client.handleRustEventForTest(reset("timeline_reset", "room_generation", 5,
                                        QJsonArray{item(QStringLiteral("$old"),
                                                        QStringLiteral("old"))}));
    QCOMPARE(roomView.generation(), quint64(0));
    client.handleRustEventForTest(reset("timeline_reset", "room_generation", 6,
                                        QJsonArray{item(QStringLiteral("$new"),
                                                        QStringLiteral("new"))}));
    QCOMPARE(roomView.generation(), quint64(6));
    QCOMPARE(client.timeline(room).first().body, QStringLiteral("new"));
    client.handleRustEventForTest(
        QJsonObject{{QStringLiteral("type"), QStringLiteral("timeline_error")},
                    {QStringLiteral("room_id"), room},
                    {QStringLiteral("room_generation"), 6.0},
                    {QStringLiteral("category"), QStringLiteral("build_failed")}});
    QVERIFY2(!client.m_timelineTrackers.contains(room),
             "a failed view must free its slot for reuse");

    const QString timelineId = MatrixClient::threadTimelineId(room, root);
    auto &threadView = client.m_threadTrackers[timelineId];
    threadView.request(timelineId);
    auto threadReset = [&](quint64 generation) {
        return QJsonObject{
            {QStringLiteral("type"), QStringLiteral("thread_reset")},
            {QStringLiteral("room_id"), room},
            {QStringLiteral("thread_root_id"), root},
            {QStringLiteral("thread_generation"), static_cast<double>(generation)},
            {QStringLiteral("items"), QJsonArray{}}};
    };
    client.handleRustEventForTest(threadReset(5));
    QCOMPARE(threadView.generation(), quint64(5));

    threadView.request(timelineId);
    QSignalSpy threadErrors(&client, &MatrixClient::threadTimelineFailed);
    client.handleRustEventForTest(
        QJsonObject{{QStringLiteral("type"), QStringLiteral("thread_closed")},
                    {QStringLiteral("room_id"), room},
                    {QStringLiteral("thread_root_id"), root},
                    {QStringLiteral("thread_generation"), 5.0}});
    QVERIFY2(client.threadTimelineStillOpen(timelineId),
             "a stale thread close removed the reopened thread view");
    client.handleRustEventForTest(
        QJsonObject{{QStringLiteral("type"), QStringLiteral("thread_error")},
                    {QStringLiteral("room_id"), room},
                    {QStringLiteral("thread_root_id"), root},
                    {QStringLiteral("thread_generation"), 5.0},
                    {QStringLiteral("category"), QStringLiteral("build_failed")}});
    QCOMPARE(threadErrors.count(), 0);
    client.handleRustEventForTest(threadReset(5));
    QCOMPARE(threadView.generation(), quint64(0));
    client.handleRustEventForTest(threadReset(6));
    QCOMPARE(threadView.generation(), quint64(6));
#endif
}

void MultiViewClientTest::deferredRecoveryIsScopedToTheSameViewRequest()
{
#ifndef ENABLE_RUST_SDK_BACKEND
    QSKIP("needs the Rust backend");
#else
    SettingsManager settings;
    RustSdkMatrixClient client(&settings);
    const QString room = QStringLiteral("!r:example.org");
    auto &view = client.m_timelineTrackers[room];
    view.request(room);

    const quint64 account = client.m_handleGeneration;
    const quint64 request = view.requestSerial();
    int reopened = 0;
    const auto stillOpen = [&client, room, account, request] {
        if (client.m_handleGeneration != account)
            return false;
        const auto it = client.m_timelineTrackers.constFind(room);
        return it != client.m_timelineTrackers.cend()
            && it->requestSerial() == request;
    };
    const auto reopen = [&reopened] { ++reopened; };

    client.m_recoveryReopens.setWindowMsForTest(150);
    for (int i = 0; i < matrix::RecoveryReopenBudget::kMaxReopens; ++i)
        QVERIFY(client.admitRecoveryReopen(room, "test", stillOpen, reopen));
    QVERIFY(!client.admitRecoveryReopen(room, "test", stillOpen, reopen));

    view.request(room);
    QTest::qWait(400);
    QCOMPARE(reopened, 0);

    client.m_recoveryReopens.clear();
    const quint64 newAccount = client.m_handleGeneration;
    const quint64 newRequest = view.requestSerial();
    const auto stillOpenAgain = [&client, room, newAccount, newRequest] {
        if (client.m_handleGeneration != newAccount)
            return false;
        const auto it = client.m_timelineTrackers.constFind(room);
        return it != client.m_timelineTrackers.cend()
            && it->requestSerial() == newRequest;
    };
    for (int i = 0; i < matrix::RecoveryReopenBudget::kMaxReopens; ++i)
        QVERIFY(client.admitRecoveryReopen(room, "test", stillOpenAgain, reopen));
    QVERIFY(!client.admitRecoveryReopen(room, "test", stillOpenAgain, reopen));
    ++client.m_handleGeneration;
    QTest::qWait(400);
    QCOMPARE(reopened, 0);
#endif
}


void MultiViewClientTest::warmSubscriptionFollowsSuccessfulViewAdmission()
{
    QFile file(QStringLiteral(LIGHTNING_SOURCE_DIR "/rust/src/lib.rs"));
    QVERIFY(file.open(QIODevice::ReadOnly));
    const QString source = QString::fromUtf8(file.readAll());
    const qsizetype start = source.indexOf(
        QStringLiteral("fn mx_rust_timeline_view_open("));
    QVERIFY(start >= 0);
    const qsizetype end = source.indexOf(
        QStringLiteral("fn mx_rust_timeline_view_close("), start);
    QVERIFY(end > start);
    const QString body = source.mid(start, end - start);
    const qsizetype admitted = body.indexOf(QStringLiteral("open_room_view("));
    const qsizetype subscribed = body.indexOf(QStringLiteral("guard.open(parsed)"));
    QVERIFY(admitted >= 0);
    QVERIFY(subscribed >= 0);
    QVERIFY2(admitted < subscribed,
             "a refused view must not warm-subscribe before admission");
}


void MultiViewClientTest::closeThenReopenThroughThePublicApiIgnoresTheOldView()
{
#ifndef ENABLE_RUST_SDK_BACKEND
    QSKIP("needs the Rust backend");
#else
    SettingsManager settings;
    RustSdkMatrixClient client(&settings);
    const QString room = QStringLiteral("!r:example.org");
    const QString root = QStringLiteral("$root:example.org");
    auto item = [](const QString &id, const QString &body) {
        return QJsonObject{{QStringLiteral("item_id"), id},
                           {QStringLiteral("kind"), QStringLiteral("event")},
                           {QStringLiteral("event_id"), id},
                           {QStringLiteral("sender"), QStringLiteral("@a:b")},
                           {QStringLiteral("msgtype"), QStringLiteral("text")},
                           {QStringLiteral("body"), body},
                           {QStringLiteral("timestamp_ms"), 1700000000000.0}};
    };

    QVERIFY(client.openRoomViewForTest(room));
    client.handleRustEventForTest(
        QJsonObject{{QStringLiteral("type"), QStringLiteral("timeline_reset")},
                    {QStringLiteral("room_id"), room},
                    {QStringLiteral("room_generation"), 5.0},
                    {QStringLiteral("items"),
                     QJsonArray{item(QStringLiteral("$old"),
                                     QStringLiteral("old"))}}});
    QCOMPARE(client.m_timelineTrackers.value(room).generation(), quint64(5));

    client.closeRoomViewForTest(room);
    QVERIFY(client.m_timelineTrackers.isEmpty());
    QVERIFY(client.openRoomViewForTest(room));

    QSignalSpy errors(&client, &MatrixClient::errorOccurred);
    client.handleRustEventForTest(
        QJsonObject{{QStringLiteral("type"), QStringLiteral("timeline_closed")},
                    {QStringLiteral("room_id"), room},
                    {QStringLiteral("room_generation"), 5.0}});
    client.handleRustEventForTest(
        QJsonObject{{QStringLiteral("type"), QStringLiteral("timeline_error")},
                    {QStringLiteral("room_id"), room},
                    {QStringLiteral("room_generation"), 5.0},
                    {QStringLiteral("category"), QStringLiteral("build_failed")}});
    client.handleRustEventForTest(
        QJsonObject{{QStringLiteral("type"), QStringLiteral("timeline_reset")},
                    {QStringLiteral("room_id"), room},
                    {QStringLiteral("room_generation"), 5.0},
                    {QStringLiteral("items"),
                     QJsonArray{item(QStringLiteral("$old"),
                                     QStringLiteral("old"))}}});
    QVERIFY2(client.m_timelineTrackers.contains(room),
             "the old room close/error removed the reopened view");
    QCOMPARE(errors.count(), 0);
    QCOMPARE(client.m_timelineTrackers.value(room).generation(), quint64(0));

    client.handleRustEventForTest(
        QJsonObject{{QStringLiteral("type"), QStringLiteral("timeline_reset")},
                    {QStringLiteral("room_id"), room},
                    {QStringLiteral("room_generation"), 6.0},
                    {QStringLiteral("items"),
                     QJsonArray{item(QStringLiteral("$new"),
                                     QStringLiteral("new"))}}});
    QCOMPARE(client.m_timelineTrackers.value(room).generation(), quint64(6));
    QCOMPARE(client.timeline(room).first().body, QStringLiteral("new"));

    const QString timelineId = MatrixClient::threadTimelineId(room, root);
    QVERIFY(client.openThreadViewForTest(room, root));
    client.handleRustEventForTest(
        QJsonObject{{QStringLiteral("type"), QStringLiteral("thread_reset")},
                    {QStringLiteral("room_id"), room},
                    {QStringLiteral("thread_root_id"), root},
                    {QStringLiteral("thread_generation"), 5.0},
                    {QStringLiteral("items"),
                     QJsonArray{item(QStringLiteral("$old"),
                                     QStringLiteral("old"))}}});
    QCOMPARE(client.m_threadTrackers.value(timelineId).generation(), quint64(5));

    client.closeThreadViewForTest(room, root);
    QVERIFY(!client.m_threadTrackers.contains(timelineId));
    QVERIFY(client.openThreadViewForTest(room, root));

    QSignalSpy threadErrors(&client, &MatrixClient::threadTimelineFailed);
    client.handleRustEventForTest(
        QJsonObject{{QStringLiteral("type"), QStringLiteral("thread_closed")},
                    {QStringLiteral("room_id"), room},
                    {QStringLiteral("thread_root_id"), root},
                    {QStringLiteral("thread_generation"), 5.0}});
    client.handleRustEventForTest(
        QJsonObject{{QStringLiteral("type"), QStringLiteral("thread_error")},
                    {QStringLiteral("room_id"), room},
                    {QStringLiteral("thread_root_id"), root},
                    {QStringLiteral("thread_generation"), 5.0},
                    {QStringLiteral("category"), QStringLiteral("build_failed")}});
    client.handleRustEventForTest(
        QJsonObject{{QStringLiteral("type"), QStringLiteral("thread_reset")},
                    {QStringLiteral("room_id"), room},
                    {QStringLiteral("thread_root_id"), root},
                    {QStringLiteral("thread_generation"), 5.0},
                    {QStringLiteral("items"),
                     QJsonArray{item(QStringLiteral("$old"),
                                     QStringLiteral("old"))}}});
    QVERIFY2(client.m_threadTrackers.contains(timelineId),
             "the old thread close/error removed the reopened view");
    QCOMPARE(threadErrors.count(), 0);
    QCOMPARE(client.m_threadTrackers.value(timelineId).generation(), quint64(0));

    client.handleRustEventForTest(
        QJsonObject{{QStringLiteral("type"), QStringLiteral("thread_reset")},
                    {QStringLiteral("room_id"), room},
                    {QStringLiteral("thread_root_id"), root},
                    {QStringLiteral("thread_generation"), 6.0},
                    {QStringLiteral("items"),
                     QJsonArray{item(QStringLiteral("$new"),
                                     QStringLiteral("new"))}}});
    QCOMPARE(client.m_threadTrackers.value(timelineId).generation(), quint64(6));
    QCOMPARE(client.timeline(timelineId).first().body, QStringLiteral("new"));
#endif
}

#ifdef ENABLE_RUST_SDK_BACKEND
void MultiViewClientTest::failedIdentityOperationOutcomeReachesIdentityHandling()
{
    SettingsManager settings;
    RustSdkMatrixClient client(&settings);
    const quint64 opId = 4242;
    client.markPendingIdentityActionForTest(opId);

    QSignalSpy finished(&client, &MatrixClient::identityActionFinished);
    QJsonObject event;
    event.insert(QStringLiteral("type"), QStringLiteral("op_outcome"));
    event.insert(QStringLiteral("op_id"), qint64(opId));
    event.insert(QStringLiteral("family"), QStringLiteral("identity"));
    event.insert(QStringLiteral("outcome"), QStringLiteral("failed"));
    event.insert(QStringLiteral("category"), QStringLiteral("network"));
    client.handleRustEventForTest(event);

    QCOMPARE(finished.count(), 1);
    QCOMPARE(finished.at(0).at(0).toULongLong(), opId);
    QCOMPARE(finished.at(0).at(3).toBool(), false);
    QCOMPARE(finished.at(0).at(4).toString(), QStringLiteral("network"));

    client.handleRustEventForTest(event);
    QCOMPARE(finished.count(), 1);
}
#endif

void MultiViewClientTest::openingATimelineErasesItsTrackerBeforeRetiringTheMirror()
{
    const QString source = sourceFile(QStringLiteral("RustSdkMatrixClient.cpp"));
    QVERIFY2(!source.isEmpty(), "RustSdkMatrixClient.cpp not readable");

    const qsizetype start = source.indexOf(
        QStringLiteral("void RustSdkMatrixClient::openRoomTimeline("));
    QVERIFY(start >= 0);
    const qsizetype end = source.indexOf(
        QStringLiteral("bool RustSdkMatrixClient::openRoomView("), start);
    QVERIFY(end > start);
    const QString body = source.mid(start, end - start);
    const qsizetype eraseAt = body.indexOf(
        QStringLiteral("m_timelineTrackers.remove(oldRoom)"));
    const qsizetype retireAt = body.indexOf(
        QStringLiteral("retireRoomTimelineMirror(oldRoom)"));
    QVERIFY2(eraseAt >= 0 && retireAt > eraseAt, qPrintable(body));
}

#ifdef ENABLE_RUST_SDK_BACKEND
namespace {
QList<TimelineEvent> bigMirror(int rows)
{
    QList<TimelineEvent> events;
    events.reserve(rows);
    for (int i = 0; i < rows; ++i) {
        TimelineEvent event;
        event.eventId = QStringLiteral("$ev%1:localhost").arg(i);
        events.append(event);
    }
    return events;
}
} // namespace

void MultiViewClientTest::closingTheTimelineTrimsTheRoomMirror()
{
    SettingsManager settings;
    RustSdkMatrixClient client(&settings);
    const QString room = QStringLiteral("!big:localhost");
    client.m_timelineTrackers[room].request(room);
    client.m_timelines.insert(room, bigMirror(5000));

    client.closeRoomTimeline();

    QCOMPARE(client.m_timelines.value(room).size(),
             matrix::rust_timeline::kBackgroundMirrorCap);
    QVERIFY(!client.m_timelineTrackers.contains(room));
}

void MultiViewClientTest::aClosedViewEventTrimsTheRoomMirror()
{
    SettingsManager settings;
    RustSdkMatrixClient client(&settings);
    const QString room = QStringLiteral("!big:localhost");
    auto &tracker = client.m_timelineTrackers[room];
    tracker.request(room);
    QVERIFY(tracker.adoptReset(room, 5));
    client.m_timelines.insert(room, bigMirror(5000));

    QJsonObject event;
    event.insert(QStringLiteral("type"), QStringLiteral("timeline_closed"));
    event.insert(QStringLiteral("room_id"), room);
    event.insert(QStringLiteral("room_generation"), 5);
    client.handleRustEventForTest(event);

    QCOMPARE(client.m_timelines.value(room).size(),
             matrix::rust_timeline::kBackgroundMirrorCap);
}
#endif

QTEST_MAIN(MultiViewClientTest)
#include "MultiViewClientTest.moc"
