#include <QElapsedTimer>
#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QtTest>

#include <functional>
#include <memory>

#include "app/AppController.h"
#include "auth/AuthManager.h"
#include "calls/CallController.h"
#include "calls/CallParticipantModel.h"
#include "calls/CallShareModel.h"
#include "calls/CallStageState.h"
#include "calls/SfuCallController.h"
#include "matrix/CallSignal.h"
#include "matrix/MockMatrixClient.h"

// Latency sweep for the call UI (CLAUDE.md section 18: measure first).
// Boots the real AppController on the mock backend with a large call
// (48 participants, 4 shares), loads the real CallStage in a window and
// times every interaction from input to settled state. Wall-clock asserts
// carry hang-guard headroom only; the structural regression assert is
// that the participant model owns the camera count (no JS walk over get()
// per speaker update). Tile-tree rebuilds on collapse/pin are measured
// here and logged; they stay synchronous because the video sink handover
// on a layout change is synchronous by contract.
namespace {
constexpr int kParticipants = 48;
constexpr int kShares = 4;
constexpr int kSettleBudgetMs = 10000;

bool settle(const std::function<bool()> &ready, int budgetMs = kSettleBudgetMs)
{
    QElapsedTimer timer;
    timer.start();
    while (!ready() && timer.elapsed() < budgetMs) {
        QCoreApplication::processEvents();
        QTest::qWait(5);
    }
    return ready();
}

struct Timed {
    qint64 syncMs = -1;
    qint64 settleMs = -1;
};

Timed timeAction(const std::function<void()> &act,
                 const std::function<bool()> &settled)
{
    QElapsedTimer total;
    total.start();
    QElapsedTimer sync;
    sync.start();
    act();
    Timed out;
    out.syncMs = sync.elapsed();
    const bool done = settle(settled);
    out.settleMs = total.elapsed();
    if (!done)
        out.settleMs = -1;
    return out;
}

void noteTiming(const char *what, const Timed &t)
{
    qInfo("%s syncMs=%lld settleMs=%lld", what,
          static_cast<long long>(t.syncMs),
          static_cast<long long>(t.settleMs));
}

QVector<CallParticipantRow> participantFixture(int camerasEveryThirdFrom)
{
    QVector<CallParticipantRow> rows;
    rows.reserve(kParticipants);
    for (int i = 0; i < kParticipants; ++i) {
        CallParticipantRow row;
        row.identity = QStringLiteral("person%1").arg(i);
        row.sid = QStringLiteral("PA_%1").arg(i);
        row.userId = QStringLiteral("@user%1:mock.local").arg(i);
        row.deviceId = QStringLiteral("DEV%1").arg(i);
        row.displayName = QStringLiteral("Person %1").arg(i);
        row.local = i == 0;
        row.micKnown = true;
        row.micMuted = i % 5 == 0;
        row.cameraKnown = true;
        row.cameraOn = i >= camerasEveryThirdFrom && i % 3 == 0;
        if (row.cameraOn)
            row.cameraTrackKey = QStringLiteral("TR_cam_%1").arg(i);
        rows.append(row);
    }
    return rows;
}

QVector<CallShareRow> shareFixture()
{
    QVector<CallShareRow> rows;
    for (int i = 0; i < kShares; ++i) {
        CallShareRow row;
        row.shareId = QStringLiteral("share%1").arg(i);
        row.ownerIdentity = QStringLiteral("person%1").arg(i + 1);
        row.ownerDisplayName = QStringLiteral("Person %1").arg(i + 1);
        row.trackKey = QStringLiteral("TR_share_%1").arg(i);
        row.local = i == 0;
        rows.append(row);
    }
    return rows;
}
} // namespace

class CallStagePerfTest : public QObject
{
    Q_OBJECT

private:
    bool login(AppController &controller)
    {
        QSignalSpy spy(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                  QStringLiteral("alice"),
                                  QStringLiteral("unused"));
        return spy.wait(3000);
    }

    QQuickItem *loadStage(AppController &controller, QQmlApplicationEngine &engine,
                          QQuickWindow &window, QStringList &warnings)
    {
        connect(&engine, &QQmlEngine::warnings, this,
                [&warnings](const QList<QQmlError> &errors) {
                    for (const auto &e : errors) warnings << e.toString();
                });
        engine.rootContext()->setContextProperty("app", &controller);
        QSignalSpy created(&engine, &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"),
                              QStringLiteral("CallStage"));
        if (created.isEmpty())
            created.wait(5000);
        if (created.isEmpty())
            return nullptr;
        auto *root = qobject_cast<QQuickItem *>(
            created.at(0).at(0).value<QObject *>());
        if (!root)
            return nullptr;
        window.resize(1200, 800);
        root->setParentItem(window.contentItem());
        root->setSize(QSizeF(window.width(), window.height()));
        window.show();
        settle([root] { return root->width() > 0; });
        return root;
    }

    static bool noBindingLoops(const QStringList &warnings)
    {
        for (const QString &w : warnings)
            if (w.contains(QStringLiteral("Binding loop")))
                return false;
        return true;
    }

private Q_SLOTS:
    void stageInteractions()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        SfuCallController *call = controller.groupCall();
        QVERIFY(call);
        const QString roomId = QStringLiteral("!call:mock.local");
        call->setMembershipForTest(roomId, QString());
        call->setCallStateForTest(SfuCallController::State::Connected);

        QQmlApplicationEngine engine;
        QQuickWindow window;
        QStringList warnings;
        auto *stage = loadStage(controller, engine, window, warnings);
        QVERIFY2(stage != nullptr, "CallStage failed to load");
        CallParticipantModel *model = call->participantModel();
        QVERIFY(model);

        // A live share auto-spotlights, so the populated stage settles on
        // the spotlight surface; dismissing every share drops to the grid.
        const Timed populate = timeAction(
            [&] {
                model->applyParticipants(participantFixture(0));
                call->shareModel()->applyShares(shareFixture());
            },
            [&] { return stage->findChild<QQuickItem *>(QStringLiteral("callSpotlight")) != nullptr; });
        noteTiming("populate48+4shares", populate);
        QVERIFY(populate.settleMs >= 0);
        QCOMPARE(model->rowCount(), kParticipants);

        const Timed toGrid = timeAction(
            [&] {
                for (int i = 0; i < kShares; ++i)
                    call->stageState()->dismissShare(
                        QStringLiteral("share%1").arg(i));
            },
            [&] { return stage->findChild<QQuickItem *>(QStringLiteral("callGrid")) != nullptr; });
        noteTiming("dismissSharesToGrid", toGrid);
        QVERIFY(toGrid.settleMs >= 0);

        // The camera count is the model's, maintained in C++, not a JS walk
        // over get() re-run on every speaker-level dataChanged.
        const int camerasProperty =
            model->metaObject()->indexOfProperty("camerasOn");
        QVERIFY2(camerasProperty >= 0,
                 "participant model does not own a camerasOn count");
        QCOMPARE(model->property("camerasOn").toInt(), 16);
        QCOMPARE(stage->property("camerasOn").toInt(), 16);
        QVERIFY(stage->property("voiceOnly").toBool() == false);

        // Speaker storm: server-rate level updates crossing the deadband.
        // No camera state changes, so the count must not move and no single
        // update may stall the loop.
        qint64 worstSpeakerMs = 0;
        for (int round = 0; round < 10; ++round) {
            QHash<QString, bool> active;
            QHash<QString, qreal> level;
            for (int i = 0; i < kParticipants; ++i) {
                const QString sid = QStringLiteral("PA_%1").arg(i);
                active.insert(sid, true);
                level.insert(sid, (i + round) % 2 ? 0.9 : 0.1);
            }
            QElapsedTimer one;
            one.start();
            model->applySpeakers(active, level);
            QCoreApplication::processEvents();
            worstSpeakerMs = qMax(worstSpeakerMs, one.elapsed());
        }
        qInfo("speakerStorm rounds=10 worstSingleMs=%lld stageCamerasOn=%d",
              static_cast<long long>(worstSpeakerMs),
              stage->property("camerasOn").toInt());
        QCOMPARE(model->property("camerasOn").toInt(), 16);
        QCOMPARE(stage->property("camerasOn").toInt(), 16);

        // One camera toggle arrives through applyParticipants (not speakers).
        {
            auto rows = participantFixture(0);
            rows[1].cameraOn = true;
            rows[1].cameraTrackKey = QStringLiteral("TR_cam_1");
            model->applyParticipants(rows);
            QCoreApplication::processEvents();
        }
        QCOMPARE(model->property("camerasOn").toInt(), 17);
        QCOMPARE(stage->property("camerasOn").toInt(), 17);

        // Collapse stands the tile tree down; expanding rebuilds it. The
        // rebuild is synchronous by design (the video sink handover on a
        // layout change is synchronous), so this interaction is measured,
        // not restructured: syncMs is the input-turn cost.
        const Timed collapse = timeAction(
            [&] { stage->setProperty("collapsed", true); },
            [&] { return stage->findChild<QQuickItem *>(QStringLiteral("callGrid")) == nullptr; });
        noteTiming("collapse", collapse);
        QVERIFY(collapse.settleMs >= 0);

        const Timed expand = timeAction(
            [&] { stage->setProperty("collapsed", false); },
            [&] { return stage->findChild<QQuickItem *>(QStringLiteral("callGrid")) != nullptr; });
        noteTiming("expand", expand);
        QVERIFY(expand.settleMs >= 0);

        // Pinning drops to spotlight (own trash-and-rebuild of tiles).
        const Timed pin = timeAction(
            [&] { call->stageState()->pin(QStringLiteral("person3")); },
            [&] { return stage->findChild<QQuickItem *>(QStringLiteral("callSpotlight")) != nullptr; });
        noteTiming("pinToSpotlight", pin);
        QVERIFY(pin.settleMs >= 0);
        QVERIFY(stage->property("fullScreenActive").toBool() == false);

        const Timed unpin = timeAction(
            [&] { call->stageState()->clearPin(); },
            [&] { return stage->findChild<QQuickItem *>(QStringLiteral("callGrid")) != nullptr; });
        noteTiming("unpinToGrid", unpin);
        QVERIFY(unpin.settleMs >= 0);

        // One participant joins, then leaves (diff insert/remove, no reset).
        {
            auto rows = participantFixture(0);
            rows[1].cameraOn = true;
            rows[1].cameraTrackKey = QStringLiteral("TR_cam_1");
            CallParticipantRow late;
            late.identity = QStringLiteral("personLate");
            late.sid = QStringLiteral("PA_late");
            late.userId = QStringLiteral("@late:mock.local");
            late.displayName = QStringLiteral("Late");
            late.micKnown = true;
            rows.append(late);
            const Timed join = timeAction(
                [&] { model->applyParticipants(rows); },
                [&] { return model->rowCount() == kParticipants + 1; });
            noteTiming("participantJoins", join);
            QVERIFY(join.settleMs >= 0);
            rows.removeLast();
            const Timed part = timeAction(
                [&] { model->applyParticipants(rows); },
                [&] { return model->rowCount() == kParticipants; });
            noteTiming("participantLeaves", part);
            QVERIFY(part.settleMs >= 0);
        }

        // Mute toggles mutate no model rows.
        const Timed mute = timeAction(
            [&] { call->toggleMicrophoneMuted(); },
            [] { return true; });
        noteTiming("toggleMicrophoneMuted(no-engine mock)", mute);
        QVERIFY(call->microphoneMuted());
        const Timed unmute = timeAction(
            [&] { call->toggleMicrophoneMuted(); },
            [] { return true; });
        noteTiming("toggleMicrophoneMutedBack(no-engine mock)", unmute);
        QVERIFY(!call->microphoneMuted());

        // Leaving clears the stage; with no engine in the mock backend this
        // measures the controller+model+QML teardown cost only.
        const Timed leave = timeAction(
            [&] { call->leave(); },
            [&] { return model->rowCount() == 0; });
        noteTiming("leave(no-engine mock)", leave);
        QVERIFY(leave.settleMs >= 0);

        QVERIFY2(noBindingLoops(warnings),
                 qPrintable(warnings.join(QStringLiteral("\n"))));
    }

    void incomingPromptRing()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this,
                [&warnings](const QList<QQmlError> &errors) {
                    for (const auto &e : errors) warnings << e.toString();
                });
        QQuickWindow window;
        QSignalSpy created(&engine, &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"),
                              QStringLiteral("IncomingCallPrompt"));
        if (created.isEmpty())
            created.wait(5000);
        QVERIFY(!created.isEmpty());
        auto *root = qobject_cast<QQuickItem *>(
            created.at(0).at(0).value<QObject *>());
        QVERIFY(root != nullptr);
        window.resize(1000, 700);
        root->setParentItem(window.contentItem());
        root->setSize(QSizeF(window.width(), window.height()));
        window.show();
        QCOMPARE(root->property("shouldShow").toBool(), false);

        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock != nullptr);
        const QString roomId = QStringLiteral("!dm-bob:mock.local");
        {
            MemberInfo self;
            self.userId = controller.auth()->currentUserId();
            self.displayName = QStringLiteral("Alice");
            mock->setRoomMemberForTest(roomId, self);
        }
        CallSignal invite;
        invite.kind = CallSignal::Kind::Invite;
        invite.roomId = roomId;
        invite.eventId = QStringLiteral("$invite-perf");
        invite.sender = QStringLiteral("@bob:mock.local");
        invite.callId = QStringLiteral("perf-call");
        invite.partyId = QStringLiteral("peer-party");
        invite.lifetimeMs = 60000;
        invite.originServerTs = QDateTime::currentMSecsSinceEpoch();

        const Timed ring = timeAction(
            [&] { mock->emitCallSignalForTest(invite); },
            [&] { return root->property("shouldShow").toBool(); });
        noteTiming("incomingRingShows", ring);
        QVERIFY(ring.settleMs >= 0);
        QCOMPARE(controller.calls()->state(), CallController::State::Ringing);

        QVERIFY(controller.calls()->rejectIncoming());
        const Timed gone = timeAction(
            [] {},
            [&] { return !root->property("shouldShow").toBool(); });
        noteTiming("incomingDismissedSettles", gone);
        QVERIFY(gone.settleMs >= 0);
        QVERIFY2(noBindingLoops(warnings),
                 qPrintable(warnings.join(QStringLiteral("\n"))));
    }

    void sharePickerOpen()
    {
        AppController controller(AppController::MockBackend);
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this,
                [&warnings](const QList<QQmlError> &errors) {
                    for (const auto &e : errors) warnings << e.toString();
                });
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 1000
    height: 750
    visible: true
    property alias picker: pick
    ScreenSharePicker { id: pick; objectName: "sharePicker" }
}
)"), QUrl(QStringLiteral("qrc:/sharepickerperftest.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));

        QElapsedTimer createTimer;
        createTimer.start();
        std::unique_ptr<QObject> owner(component.create());
        const qint64 createMs = createTimer.elapsed();
        QVERIFY(owner != nullptr);
        QCoreApplication::processEvents();
        qInfo("sharePickerCreate ms=%lld", static_cast<long long>(createMs));

        auto *picker = owner->property("picker").value<QObject *>();
        QVERIFY(picker != nullptr);
        SfuCallController *call = controller.groupCall();
        QVERIFY(call);

        QVariantList rows;
        for (int i = 0; i < 56; ++i) {
            rows.append(QVariantMap{
                { QStringLiteral("index"), -1 },
                { QStringLiteral("windowHandle"), quint64(1000 + i) },
                { QStringLiteral("name"),
                  QStringLiteral("Window %1 — some document title").arg(i) },
                { QStringLiteral("application"),
                  QStringLiteral("App %1").arg(i % 7) },
                { QStringLiteral("geometry"), QStringLiteral("1600 x 900") },
                { QStringLiteral("primary"), false },
                { QStringLiteral("current"), false },
                { QStringLiteral("audioAppKey"), QString() },
                { QStringLiteral("audioPid"), qint64(0) },
                { QStringLiteral("audioAppContainsUs"), false },
            });
        }
        for (int i = 0; i < 4; ++i) {
            rows.append(QVariantMap{
                { QStringLiteral("index"), i },
                { QStringLiteral("windowHandle"), quint64(0) },
                { QStringLiteral("name"),
                  QStringLiteral("DISPLAY%1").arg(i + 1) },
                { QStringLiteral("application"), QString() },
                { QStringLiteral("geometry"), QStringLiteral("2560 x 1440") },
                { QStringLiteral("primary"), i == 0 },
                { QStringLiteral("current"), i == 0 },
                { QStringLiteral("nativeRect"),
                  QStringLiteral("%1,0,2560,1440").arg(i * 2560) },
            });
        }
        QVERIFY(QMetaObject::invokeMethod(
            call, "setScreenShareSourcesForTest", Q_ARG(QVariantList, rows)));
        QCoreApplication::processEvents();
        QCOMPARE(picker->property("windowCount").toInt(), 56);
        QCOMPARE(picker->property("screenCount").toInt(), 4);

        auto *grid = owner->findChild<QObject *>(QStringLiteral("sourceGrid"));
        QVERIFY(grid != nullptr);

        const Timed open = timeAction(
            [&] { QVERIFY(QMetaObject::invokeMethod(picker, "open")); },
            [&] { return picker->property("visible").toBool(); });
        noteTiming("sharePickerOpen", open);
        QVERIFY(open.settleMs >= 0);
        QVERIFY(settle([&] { return picker->property("visible").toBool(); }));

        // The picker's default tab is "screens"; start from "applications"
        // explicitly (normalize() may already have landed there).
        picker->setProperty("tab", QStringLiteral("applications"));
        QVERIFY(settle([&] { return grid->property("count").toInt() == 56; }));
        QCOMPARE(picker->property("tab").toString(),
                 QStringLiteral("applications"));

        // Tab switch rebuilds the JS-array grid model over the same fixture.
        const Timed tab = timeAction(
            [&] { picker->setProperty("tab", QStringLiteral("screens")); },
            [&] { return grid->property("count").toInt() == 4; });
        noteTiming("sharePickerTabSwitch", tab);
        QVERIFY(tab.settleMs >= 0);
        const Timed back = timeAction(
            [&] { picker->setProperty("tab", QStringLiteral("applications")); },
            [&] { return grid->property("count").toInt() == 56; });
        noteTiming("sharePickerTabBack", back);
        QVERIFY(back.settleMs >= 0);

        const Timed close = timeAction(
            [&] { QVERIFY(QMetaObject::invokeMethod(picker, "close")); },
            [&] { return !picker->property("visible").toBool(); });
        noteTiming("sharePickerClose", close);
        QVERIFY(close.settleMs >= 0);
        QVERIFY2(noBindingLoops(warnings),
                 qPrintable(warnings.join(QStringLiteral("\n"))));
    }
};

QTEST_MAIN(CallStagePerfTest)
#include "CallStagePerfTest.moc"
