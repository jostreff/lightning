#include <QtTest>

#include "app/WorkspaceState.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

using lightning::WorkspaceState;
using Tab = WorkspaceState::Tab;

namespace {
QString room(int n) { return QStringLiteral("!r%1:x").arg(n); }
QString evt(int n) { return QStringLiteral("$e%1:x").arg(n); }

bool hasRoom(const WorkspaceState &state, const QString &roomId)
{
    for (const Tab &tab : state.tabs()) {
        if (tab.room == roomId)
            return true;
    }
    return false;
}
}

class WorkspaceStateTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void invalidRoomIdsAreRefused()
    {
        WorkspaceState state;
        QCOMPARE(state.activateRoom({}), -1);
        QCOMPARE(state.activateRoom(QStringLiteral("general:x")), -1);
        QCOMPARE(state.activateRoom(QStringLiteral("!:x")), -1);
        QCOMPARE(state.openInNewTab(QStringLiteral("!a:")), -1);
        QVERIFY(state.isEmpty());
    }

    void aNormalOpenReplacesTheActiveRoomsTab()
    {
        WorkspaceState state;
        QCOMPARE(state.activateRoom(room(1)), 0);
        QCOMPARE(state.activateRoom(room(2)), 0);
        QCOMPARE(state.activateRoom(room(3)), 0);
        QCOMPARE(state.count(), 1);
        QCOMPARE(state.activeTab().room, room(3));
    }

    void openingARoomAlreadyInATabActivatesIt()
    {
        WorkspaceState state;
        state.activateRoom(room(1));
        state.openInNewTab(room(2));
        state.openInNewTab(room(3));
        QCOMPARE(state.count(), 3);
        QCOMPARE(state.activateRoom(room(1)), 0);
        QCOMPARE(state.count(), 3);
        QCOMPARE(state.activeTab().room, room(1));
    }

    void openInNewTabAppendsAndActivates()
    {
        WorkspaceState state;
        state.activateRoom(room(1));
        QCOMPARE(state.openInNewTab(room(2)), 1);
        QCOMPARE(state.count(), 2);
        QCOMPARE(state.activeTab().room, room(2));
        QCOMPARE(state.openInNewTab(room(2)), 1);
        QCOMPARE(state.count(), 2);
    }

    void domainlessRoomIdsOpenInNewTabsAndSurviveTheCap()
    {
        const QString opaque =
            QStringLiteral("!a1SQyfM9vxaAn7NfrAFvaSATegfpC6AU6do3zEm8dBU");
        const QString otherOpaque =
            QStringLiteral("!Nhcu5BS-UMnFX7hBVfVSoXiD7OgH6iRT-xyIuqDnpYQ");
        QVERIFY(WorkspaceState::validRoomId(opaque));
        QVERIFY(WorkspaceState::validRoomId(QStringLiteral("!a:x")));
        QVERIFY(!WorkspaceState::validRoomId(QStringLiteral("!")));
        QVERIFY(!WorkspaceState::validRoomId(QStringLiteral("!")
                                            + QString(42, QLatin1Char('a'))));
        QVERIFY(!WorkspaceState::validRoomId(QStringLiteral("!")
                                            + QString(44, QLatin1Char('a'))));
        QVERIFY(!WorkspaceState::validRoomId(opaque + QLatin1Char(' ')));
        QVERIFY(!WorkspaceState::validRoomId(QStringLiteral("!") + QChar(0x1f)
                                            + QString(42, QLatin1Char('a'))));

        WorkspaceState state;
        QCOMPARE(state.activateRoom(opaque), 0);
        QCOMPARE(state.openInNewTab(room(1)), 1);
        QCOMPARE(state.openInNewTab(otherOpaque), 2);
        QCOMPARE(state.count(), 3);
        QCOMPARE(state.activeTab().room, otherOpaque);
        QCOMPARE(state.openInNewTab(room(1)), 1);
        QCOMPARE(state.count(), 3);

        const WorkspaceState::LoadResult loaded =
            WorkspaceState::fromJson(state.toJson(), {});
        QVERIFY(loaded.usable);
        QVERIFY(loaded.state == state);

        const WorkspaceState::LoadResult restored =
            WorkspaceState::fromJson({}, opaque);
        QCOMPARE(restored.state.count(), 1);
        QCOMPARE(restored.state.activeTab().room, opaque);

        WorkspaceState full;
        for (int i = 1; i <= WorkspaceState::kMaxTabs; ++i)
            QVERIFY(full.openInNewTab(room(i)) >= 0);
        QCOMPARE(full.openInNewTab(opaque), -1);
        QCOMPARE(full.count(), WorkspaceState::kMaxTabs);
        QVERIFY(!hasRoom(full, opaque));
        QCOMPARE(full.openInNewTab(room(3)), 2);
    }

    void openInNewTabRefusesAtTheCapWithoutEvicting()
    {
        WorkspaceState state;
        for (int i = 1; i <= WorkspaceState::kMaxTabs; ++i)
            state.openInNewTab(room(i));
        QCOMPARE(state.count(), WorkspaceState::kMaxTabs);
        QCOMPARE(state.openInNewTab(room(99)), -1);
        QCOMPARE(state.count(), WorkspaceState::kMaxTabs);
        QVERIFY(!hasRoom(state, room(99)));
        QCOMPARE(state.tabAt(0).room, room(1));
        QCOMPARE(state.openInNewTab(room(3)), 2);
    }

    void aThreadAndAnchorBelongToTheRoomsOneTab()
    {
        WorkspaceState state;
        state.activateRoom(room(1));
        QVERIFY(state.setThread(room(1), evt(7), true));
        QVERIFY(state.setAnchor(room(1), evt(8)));
        QCOMPARE(state.count(), 1);
        QCOMPARE(state.tabAt(0).thread, evt(7));
        QCOMPARE(state.tabAt(0).anchor, evt(8));
        QVERIFY(state.tabAt(0).threadPanel);
        QVERIFY(state.setThread(room(1), {}, false));
        QVERIFY(state.tabAt(0).thread.isEmpty());
        QVERIFY(!state.tabAt(0).threadPanel);
        QVERIFY(state.tabAt(0).anchor == evt(8));
    }

    void invalidThreadsAndAnchorsAreRefused()
    {
        WorkspaceState state;
        state.activateRoom(room(1));
        const QString composite =
            room(1) + QChar(0x1f) + evt(7) + QChar(0x1f) + evt(8);
        QVERIFY(!state.setThread(room(1), composite, true));
        QVERIFY(!state.setThread(room(1), QStringLiteral("root"), true));
        QVERIFY(!state.setAnchor(room(1), composite));
        QVERIFY(!state.setAnchor(room(1), QStringLiteral("event")));
        QVERIFY(state.tabAt(0).thread.isEmpty());
        QVERIFY(state.tabAt(0).anchor.isEmpty());
    }

    void closingSelectsTheNeighbourAndEmptyingLeavesNoActiveTab()
    {
        WorkspaceState state;
        state.openInNewTab(room(1));
        state.openInNewTab(room(2));
        state.openInNewTab(room(3));
        state.select(1);
        QCOMPARE(state.close(1), 1);
        QCOMPARE(state.activeTab().room, room(3));
        QCOMPARE(state.close(0), 0);
        QCOMPARE(state.activeTab().room, room(3));
        QCOMPARE(state.close(0), -1);
        QVERIFY(state.isEmpty());
        QCOMPARE(state.activeIndex(), -1);
    }

    void movingATabPreservesOrderAndTheActiveRoom()
    {
        WorkspaceState state;
        state.openInNewTab(room(1));
        state.openInNewTab(room(2));
        state.openInNewTab(room(3));
        state.select(0);
        QVERIFY(state.move(2, 0));
        QCOMPARE(state.tabAt(0).room, room(3));
        QCOMPARE(state.tabAt(1).room, room(1));
        QCOMPARE(state.tabAt(2).room, room(2));
        QCOMPARE(state.activeIndex(), 1);
        QCOMPARE(state.activeTab().room, room(1));

        const WorkspaceState::LoadResult loaded =
            WorkspaceState::fromJson(state.toJson(), {});
        QVERIFY(loaded.usable);
        QVERIFY(loaded.state == state);

        WorkspaceState crossed;
        crossed.openInNewTab(room(1));
        crossed.openInNewTab(room(2));
        crossed.openInNewTab(room(3));
        QVERIFY(crossed.move(0, 2));
        QCOMPARE(crossed.tabAt(0).room, room(2));
        QCOMPARE(crossed.tabAt(1).room, room(3));
        QCOMPARE(crossed.tabAt(2).room, room(1));
        QCOMPARE(crossed.activeIndex(), 1);
        QCOMPARE(crossed.activeTab().room, room(3));

        WorkspaceState activeMoved;
        activeMoved.openInNewTab(room(1));
        activeMoved.openInNewTab(room(2));
        activeMoved.openInNewTab(room(3));
        activeMoved.select(1);
        QVERIFY(activeMoved.move(1, 0));
        QCOMPARE(activeMoved.activeIndex(), 0);
        QCOMPARE(activeMoved.activeTab().room, room(2));
        QVERIFY(activeMoved.move(0, 2));
        QCOMPARE(activeMoved.tabAt(0).room, room(1));
        QCOMPARE(activeMoved.tabAt(1).room, room(3));
        QCOMPARE(activeMoved.tabAt(2).room, room(2));
        QCOMPARE(activeMoved.activeIndex(), 2);
        QCOMPARE(activeMoved.activeTab().room, room(2));

        const WorkspaceState before = activeMoved;
        QVERIFY(!activeMoved.move(-1, 0));
        QVERIFY(!activeMoved.move(0, -1));
        QVERIFY(!activeMoved.move(0, 3));
        QVERIFY(!activeMoved.move(1, 1));
        QVERIFY(activeMoved == before);
    }

    void jsonRoundTripsRoomsThreadsAnchorsAndTheActiveTab()
    {
        WorkspaceState state;
        state.activateRoom(room(1));
        state.setAnchor(room(1), evt(1));
        state.openInNewTab(room(2));
        state.setThread(room(2), evt(2), true);
        state.select(0);
        const WorkspaceState::LoadResult loaded =
            WorkspaceState::fromJson(state.toJson(), {});
        QVERIFY(loaded.usable);
        QVERIFY(!loaded.newer);
        QVERIFY(loaded.state == state);
    }

    void invalidEntriesAreDroppedIndividually()
    {
        const QString json = QStringLiteral(
            "{\"v\":1,\"tabs\":["
            "{\"room\":\"!ok:x\",\"thread\":\"$root:x\",\"anchor\":\"$ev:x\","
            "\"threadPanel\":true},"
            "{\"room\":\"bad\",\"thread\":\"$t:x\"},"
            "{\"room\":\"!ok2:x\",\"thread\":\"composite\",\"anchor\":\"$a:x\"},"
            "{\"room\":\"!ok3:x\",\"thread\":\"\",\"anchor\":\"bad\"},"
            "{\"room\":\"!ok4:x\"},"
            "{\"room\":\"!ok:x\",\"thread\":\"$other:x\"}"
            "],\"active\":1}");
        const WorkspaceState::LoadResult loaded =
            WorkspaceState::fromJson(json.toUtf8(), {});
        QVERIFY(loaded.usable);
        QCOMPARE(loaded.state.count(), 2);
        QCOMPARE(loaded.state.tabAt(0).room, QStringLiteral("!ok:x"));
        QCOMPARE(loaded.state.tabAt(0).thread, QStringLiteral("$root:x"));
        QCOMPARE(loaded.state.tabAt(1).room, QStringLiteral("!ok4:x"));
        QCOMPARE(loaded.state.activeIndex(), 1);
    }

    void duplicateRoomsCollapseToTheFirst()
    {
        const QString json = QStringLiteral(
            "{\"v\":1,\"tabs\":["
            "{\"room\":\"!a:x\",\"thread\":\"$one:x\"},"
            "{\"room\":\"!a:x\",\"thread\":\"$two:x\"},"
            "{\"room\":\"!b:x\"}],\"active\":1}");
        const WorkspaceState::LoadResult loaded =
            WorkspaceState::fromJson(json.toUtf8(), {});
        QCOMPARE(loaded.state.count(), 2);
        QCOMPARE(loaded.state.tabAt(0).thread, QStringLiteral("$one:x"));
        QCOMPARE(loaded.state.activeIndex(), 1);
    }

    void theCapAndTheActiveIndexAreClamped()
    {
        QJsonArray tabs;
        for (int i = 0; i < 20; ++i) {
            tabs.append(QJsonObject{
                { QStringLiteral("room"), room(i) },
                { QStringLiteral("thread"), QStringLiteral("$e%1:x").arg(i) },
                { QStringLiteral("anchor"), QStringLiteral("") },
                { QStringLiteral("threadPanel"), i % 2 == 0 },
            });
        }
        const QByteArray json = QJsonDocument(QJsonObject{
            { QStringLiteral("v"), 1 },
            { QStringLiteral("tabs"), tabs },
            { QStringLiteral("active"), 99 },
        }).toJson(QJsonDocument::Compact);
        const WorkspaceState::LoadResult loaded =
            WorkspaceState::fromJson(json, {});
        QCOMPARE(loaded.state.count(), WorkspaceState::kMaxTabs);
        QCOMPARE(loaded.state.activeIndex(), WorkspaceState::kMaxTabs - 1);
        QVERIFY(loaded.state.tabAt(0).threadPanel);
        QVERIFY(!loaded.state.tabAt(1).threadPanel);
    }

    void aNegativeOrMissingActiveIndexClampsToTheFirstTab()
    {
        for (const QString &json : {
                 QStringLiteral("{\"v\":1,\"tabs\":[{\"room\":\"!a:x\"},"
                                "{\"room\":\"!b:x\"}],\"active\":-1}"),
                 QStringLiteral("{\"v\":1,\"tabs\":[{\"room\":\"!a:x\"},"
                                "{\"room\":\"!b:x\"}]}"),
             }) {
            const WorkspaceState::LoadResult loaded =
                WorkspaceState::fromJson(json.toUtf8(), {});
            QVERIFY(loaded.usable);
            QCOMPARE(loaded.state.count(), 2);
            QCOMPARE(loaded.state.activeIndex(), 0);
            QCOMPARE(loaded.state.activeTab().room, QStringLiteral("!a:x"));
        }
    }

    void unknownFieldsAreIgnored()
    {
        const QString json = QStringLiteral(
            "{\"v\":1,\"future\":true,\"tabs\":[{\"room\":\"!a:x\","
            "\"pinned\":true}],\"active\":0}");
        const WorkspaceState::LoadResult loaded =
            WorkspaceState::fromJson(json.toUtf8(), {});
        QVERIFY(loaded.usable);
        QCOMPARE(loaded.state.count(), 1);
    }

    void aNewerVersionFallsBackToLastRoomAndIsNotWritable()
    {
        const QString json = QStringLiteral(
            "{\"v\":2,\"tabs\":[{\"room\":\"!new:x\"}],\"active\":0}");
        const WorkspaceState::LoadResult loaded =
            WorkspaceState::fromJson(json.toUtf8(), room(5));
        QVERIFY(!loaded.usable);
        QVERIFY(loaded.newer);
        QCOMPARE(loaded.state.count(), 1);
        QCOMPARE(loaded.state.activeTab().room, room(5));
    }

    void invalidJsonFallsBackToLastRoom()
    {
        for (const QByteArray &bad : { QByteArray("{"), QByteArray("[]"),
                                       QByteArray("{\"v\":1}") }) {
            const WorkspaceState::LoadResult loaded =
                WorkspaceState::fromJson(bad, room(4));
            QVERIFY(!loaded.usable);
            QCOMPARE(loaded.state.count(), 1);
            QCOMPARE(loaded.state.activeTab().room, room(4));
        }
    }

    void oversizedJsonFallsBack()
    {
        const QByteArray huge(WorkspaceState::kMaxJsonBytes + 1, 'x');
        const WorkspaceState::LoadResult loaded =
            WorkspaceState::fromJson(huge, room(6));
        QVERIFY(!loaded.usable);
        QCOMPARE(loaded.state.count(), 1);
        QCOMPARE(loaded.state.activeTab().room, room(6));
    }

    void pruningRemovesUnjoinedTabsAndClamps()
    {
        WorkspaceState state;
        state.openInNewTab(room(1));
        state.openInNewTab(room(2));
        state.openInNewTab(room(3));
        state.select(2);
        state.prune([](const QString &id) { return id != room(3); });
        QCOMPARE(state.count(), 2);
        QCOMPARE(state.activeIndex(), 1);
        QCOMPARE(state.activeTab().room, room(2));
    }
};

QTEST_GUILESS_MAIN(WorkspaceStateTest)
#include "WorkspaceStateTest.moc"
