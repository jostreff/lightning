// Room-info latency sweep: the real RoomInfoPanel under large fixtures.
// Every interaction is timed input-to-settled and reported as
// "PERF roominfo <interaction> <ms> ms"; structural assertions (cache reuse,
// signal pinning, delegate identity, skip-reset) discriminate regressions,
// and wall-clock bounds sit at >=10x the measured medians on the final code.

#include <QtTest/QtTest>

#include <QElapsedTimer>
#include <QFile>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickWindow>
#include <QTemporaryDir>

#include <functional>
#include <memory>

#include "app/AppController.h"
#include "app/RoomInfoController.h"
#include "auth/AuthManager.h"
#include "matrix/MockMatrixClient.h"
#include "models/MediaHistoryModel.h"

namespace {

class RosterClient final : public MockMatrixClient
{
public:
    bool supportsRoomManagement() const override { return true; }
    quint64 requestRoomMembers(const QString &) override
    {
        ++memberCalls;
        return ++lastOp;
    }
    QList<RoomInfo> rooms() const override
    {
        if (!roomsOverride.isEmpty()) {
            ++roomsCalls;
            return roomsOverride;
        }
        return MockMatrixClient::rooms();
    }
    QList<RoomInfo> roomsOverride;
    mutable int roomsCalls = 0;
    int memberCalls = 0;
    quint64 lastOp = 0;
};

class DeferredMediaClient final : public MockMatrixClient
{
public:
    bool supportsMediaHistory() const override { return true; }
    quint64 requestMediaHistoryPage(const QString &roomId, int, bool,
                                    quint64) override
    {
        lastRoom = roomId;
        return ++lastOp;
    }
    void answer(const QVariantList &rows, bool complete)
    {
        Q_EMIT mediaHistoryPage(lastOp, lastRoom, rows, rows.size(),
                                rows.size(), 0, complete, false);
    }
    QString lastRoom;
    quint64 lastOp = 0;
};

const char *kRoom = "!general:mock.local";

QVariantMap makeSnapshot(int n, bool withPower, const QString &suffix)
{
    QVariantList members;
    members.reserve(n);
    int joined = 0;
    int invited = 0;
    for (int i = 0; i < n; ++i) {
        const bool isInvited = i % 20 == 19;
        const bool isBanned = i % 20 == 18;
        if (isInvited)
            ++invited;
        else if (!isBanned)
            ++joined;
        QVariantMap row{
            { QStringLiteral("userId"),
              QStringLiteral("@user%1:example.org").arg(i) },
            { QStringLiteral("displayName"),
              QStringLiteral("Member %1%2")
                  .arg(n - 1 - i, 5, 10, QLatin1Char('0'))
                  .arg(suffix) },
            { QStringLiteral("avatarUrl"),
              QStringLiteral("mxc://example.org/a%1").arg(i) },
            { QStringLiteral("membership"),
              isInvited ? QStringLiteral("invited")
                        : isBanned ? QStringLiteral("banned")
                                   : QStringLiteral("joined") },
            { QStringLiteral("isOwn"), i == 0 },
        };
        if (withPower) {
            const qlonglong level = i == 0 ? 100 : (i % 10 == 0 ? 50 : 0);
            row.insert(QStringLiteral("powerLevel"), level);
        }
        members.append(row);
    }
    return QVariantMap{
        { QStringLiteral("ok"), true },
        { QStringLiteral("partial"), false },
        { QStringLiteral("members"), members },
        { QStringLiteral("joinedCount"), joined },
        { QStringLiteral("invitedCount"), invited },
        { QStringLiteral("truncated"), n > 500 },
        { QStringLiteral("ownMembership"), QStringLiteral("joined") },
        { QStringLiteral("ownPowerLevel"), qlonglong(100) },
        { QStringLiteral("usersDefaultPowerLevel"), qlonglong(0) },
    };
}

QVariantList makeMediaPage(int n)
{
    QVariantList rows;
    rows.reserve(n);
    for (int i = 0; i < n; ++i) {
        const QString eventId = QStringLiteral("$m%1").arg(i);
        rows.append(QVariantMap{
            { QStringLiteral("eventId"), eventId },
            { QStringLiteral("sender"),
              QStringLiteral("@user%1:example.org").arg(i % 100) },
            { QStringLiteral("timestampMs"),
              qint64(1700000000000LL + qint64(i) * 1000) },
            { QStringLiteral("kind"),
              i % 4 == 0 ? QStringLiteral("video") : QStringLiteral("image") },
            { QStringLiteral("body"), QStringLiteral("caption ") + eventId },
            { QStringLiteral("filename"), eventId + QStringLiteral(".bin") },
            { QStringLiteral("mimetype"), QStringLiteral("image/png") },
            { QStringLiteral("size"), qint64(10) },
            { QStringLiteral("mxc"), QStringLiteral("mxc://example.org/") + eventId },
        });
    }
    return rows;
}

const char *kScene = R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 420
    height: 800
    visible: true
    property alias panel: p
    RoomInfoPanel {
        id: p
        width: 360
        height: 800
    }
    ExportRoomDialog {
        objectName: "exportDialogUnderTest"
        parent: Overlay.overlay
    }
}
)QML";

}

class RoomInfoPerfQmlTest : public QObject
{
    Q_OBJECT

    QTemporaryDir m_configHome;
    std::unique_ptr<AppController> m_controller;
    std::unique_ptr<QQmlApplicationEngine> m_engine;
    std::unique_ptr<QObject> m_window;
    std::unique_ptr<RosterClient> m_roster;
    std::unique_ptr<DeferredMediaClient> m_mediaClient;
    MediaHistoryModel *m_mediaModel = nullptr;
    QQuickItem *m_panel = nullptr;
    QStringList m_perfLines;

    static void walk(QQuickItem *parent, QList<QQuickItem *> &out)
    {
        if (!parent)
            return;
        for (QQuickItem *child : parent->childItems()) {
            out.append(child);
            walk(child, out);
        }
    }
    QQuickItem *itemNamed(const QString &name) const
    {
        QList<QQuickItem *> all;
        walk(m_panel, all);
        for (QQuickItem *it : all)
            if (it->objectName() == name)
                return it;
        return nullptr;
    }
    QQuickItem *itemInheriting(const QString &klass) const
    {
        QList<QQuickItem *> all;
        walk(m_panel, all);
        for (QQuickItem *it : all)
            if (it->inherits(qPrintable(klass)))
                return it;
        return nullptr;
    }
    int memberCount()
    {
        QQuickItem *list = itemNamed(QStringLiteral("memberRoleList"));
        return list ? list->property("count").toInt() : -1;
    }
    QQuickItem *firstMemberDelegate()
    {
        QQuickItem *list = itemNamed(QStringLiteral("memberRoleList"));
        if (!list)
            return nullptr;
        auto *content = list->property("contentItem").value<QQuickItem *>();
        if (!content)
            return nullptr;
        for (QQuickItem *child : content->childItems())
            if (child->inherits("QQuickLoader"))
                return child;
        return nullptr;
    }
    void settle(int rounds = 12)
    {
        for (int i = 0; i < rounds; ++i)
            QCoreApplication::processEvents();
    }
    void reportPerf(const char *name, qint64 ms)
    {
        const QString line = QStringLiteral("PERF roominfo %1 %2 ms")
                                 .arg(QString::fromLatin1(name),
                                      QString::number(ms));
        m_perfLines.append(line);
        qInfo("%s", qPrintable(line));
        // Passing-test stdout is suppressed in CI logs; when the test is
        // registered with ROOM_INFO_PERF_DUMP set, leave the table there.
        const QString dumpPath = qEnvironmentVariable("ROOM_INFO_PERF_DUMP");
        if (!dumpPath.isEmpty()) {
            QFile out(dumpPath);
            if (out.open(QIODevice::WriteOnly | QIODevice::Truncate))
                out.write((m_perfLines.join(QLatin1Char('\n')) + QLatin1Char('\n'))
                              .toUtf8());
        }
    }
    // Runs act(), drains the event loop until done() (bounded), reports ms.
    qint64 timed(const char *name, const std::function<void()> &act,
                 const std::function<bool()> &done = {})
    {
        QElapsedTimer timer;
        timer.start();
        act();
        while (timer.elapsed() < 3000) {
            QCoreApplication::processEvents();
            if (done && done())
                break;
            if (!done)
                break;
            QTest::qWait(2);
        }
        settle(4);
        const qint64 ms = timer.elapsed();
        reportPerf(name, ms);
        return ms;
    }
    void answerMembers(const QVariantMap &snapshot)
    {
        m_controller->roomInfo()->refreshMembers();
        Q_EMIT m_roster->roomMembersReceived(m_roster->lastOp,
                                             QString::fromLatin1(kRoom), snapshot);
        settle();
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        QCoreApplication::setOrganizationName(
            QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("room-info-perf-qml-test"));

        m_controller = std::make_unique<AppController>(
            AppController::MockBackend);
        QSignalSpy spy(m_controller->auth(), &AuthManager::loginSucceeded);
        m_controller->auth()->login(QStringLiteral("https://mock.local"),
                                    QStringLiteral("alice"),
                                    QStringLiteral("unused"));
        QVERIFY(spy.wait(3000));

        m_engine = std::make_unique<QQmlApplicationEngine>();
        m_engine->rootContext()->setContextProperty("app", m_controller.get());
        QQmlComponent component(m_engine.get());
        component.setData(QByteArray(kScene),
                          QUrl(QStringLiteral("roominfo-perf.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        m_window.reset(component.create());
        QVERIFY(m_window);
        m_panel = m_window->property("panel").value<QQuickItem *>();
        QVERIFY(m_panel);
        QMetaObject::invokeMethod(m_panel, "openForRoom",
                                  Q_ARG(QVariant, QString::fromLatin1(kRoom)));
        settle();

        m_roster = std::make_unique<RosterClient>();
        m_controller->roomInfo()->setClient(m_roster.get());
        m_controller->roomInfo()->setRoomId(QString::fromLatin1(kRoom));
        settle();

        m_mediaClient = std::make_unique<DeferredMediaClient>();
        m_mediaModel = qobject_cast<MediaHistoryModel *>(
            m_controller->mediaHistory());
        QVERIFY(m_mediaModel);
        m_mediaModel->setClient(m_mediaClient.get());
    }

    void cleanupTestCase()
    {
        m_window.reset();
        m_engine.reset();
        m_controller.reset();
        m_roster.reset();
        m_mediaClient.reset();
    }

    // joinedSpaces() feeds two panel bindings and is re-evaluated on every
    // membersChanged; it must not re-scan the client room list per read.
    void spacesCacheIsReused()
    {
        QList<RoomInfo> rooms;
        rooms.reserve(2000);
        for (int i = 0; i < 2000; ++i) {
            RoomInfo room;
            room.id = QStringLiteral("!room%1:example.org").arg(i);
            room.name = QStringLiteral("Room %1").arg(i);
            room.isSpace = i % 10 == 0;
            room.membership = RoomInfo::Joined;
            rooms.append(room);
        }
        m_roster->roomsOverride = rooms;
        Q_EMIT m_roster->roomsChanged();
        auto *info = m_controller->roomInfo();
        const QVariantList first = info->joinedSpaces();
        QCOMPARE(first.size(), 200);
        m_roster->roomsCalls = 0;
        info->joinedSpaces();
        info->joinedSpaces();
        info->joinedSpaces();
        QVERIFY2(m_roster->roomsCalls <= 1,
                 qPrintable(QStringLiteral("joinedSpaces re-scanned rooms %1 times for 3 reads")
                                .arg(m_roster->roomsCalls)));
        m_roster->roomsOverride.clear();
        Q_EMIT m_roster->roomsChanged();
    }

    // Rows without a powerLevel key (the mock backend's shape) must not make
    // grouping quadratic: 4000 rows, alphabetical, through memberRoleRows.
    void memberGroupingWithoutPowerLevelsIsLinear()
    {
        auto *info = m_controller->roomInfo();
        const QVariantMap snapshot = makeSnapshot(4000, false, QString());
        const int joined = snapshot.value(QStringLiteral("joinedCount")).toInt();
        answerMembers(snapshot);

        QElapsedTimer timer;
        timer.start();
        const QVariantList rows =
            info->memberRoleRows(QString(), QStringLiteral("joined"), true);
        const qint64 withoutLevel = timer.elapsed();
        reportPerf("role-rows-4000-nolevel-alpha", withoutLevel);
        QVERIFY2(withoutLevel < 500,
                 qPrintable(QStringLiteral("4000 rows without powerLevel took %1 ms")
                                .arg(withoutLevel)));
        QVERIFY(!rows.isEmpty());
        const QVariantMap header = rows.first().toMap();
        QCOMPARE(header.value(QStringLiteral("kind")).toString(),
                 QStringLiteral("header"));
        QCOMPARE(header.value(QStringLiteral("level")).toLongLong(), 0LL);
        QCOMPARE(header.value(QStringLiteral("count")).toInt(), joined);
        QCOMPARE(info->powerLevelFor(QStringLiteral("@user17:example.org")), 0LL);

        answerMembers(makeSnapshot(4000, true, QString()));
        timer.restart();
        info->memberRoleRows(QString(), QStringLiteral("joined"), true);
        const qint64 withLevel = timer.elapsed();
        reportPerf("role-rows-4000-withlevel-alpha", withLevel);
        QVERIFY2(withLevel < 500,
                 qPrintable(QStringLiteral("4000 rows with powerLevel took %1 ms")
                                .arg(withLevel)));
    }

    // Key-less rows take the live users-default, before and after a
    // not-joined snapshot clears permissions (and with it the default).
    void powerLevelForTracksTheCurrentDefault()
    {
        auto *info = m_controller->roomInfo();
        QVariantMap keyless = makeSnapshot(20, false, QString());
        keyless.insert(QStringLiteral("usersDefaultPowerLevel"), qlonglong(50));
        answerMembers(keyless);
        QCOMPARE(info->powerLevelFor(QStringLiteral("@user3:example.org")), 50LL);
        const QVariantList groups =
            info->memberRoleGroups(QString(), QStringLiteral("joined"), false);
        QVERIFY(!groups.isEmpty());
        QCOMPARE(groups.first().toMap().value(QStringLiteral("level")).toLongLong(),
                 50LL);

        // Show the list at level 50 first, so a stale delegate is observable.
        m_panel->setProperty("section", QStringLiteral("people"));
        settle();
        auto delegateLevel = [this] {
            QQuickItem *delegate = firstMemberDelegate();
            return delegate ? delegate->property("modelData").toMap()
                                  .value(QStringLiteral("level")).toLongLong()
                            : -1LL;
        };
        QVERIFY(QTest::qWaitFor([&] { return delegateLevel() == 50; }, 3000));

        QSignalSpy rowsReplaced(info, &RoomInfoController::memberRowsReplaced);
        answerMembers(QVariantMap{
            { QStringLiteral("ok"), false },
            { QStringLiteral("ownMembership"), QStringLiteral("left") },
        });
        QCOMPARE(rowsReplaced.count(), 1);
        QCOMPARE(info->powerLevelFor(QStringLiteral("@user3:example.org")), 0LL);
        QVERIFY2(QTest::qWaitFor([&] { return delegateLevel() == 0; }, 3000),
                 "the shown member delegate kept the stale level");
        const QVariantList cleared =
            info->memberRoleGroups(QString(), QStringLiteral("joined"), false);
        QVERIFY(!cleared.isEmpty());
        QCOMPARE(cleared.first().toMap().value(QStringLiteral("level")).toLongLong(),
                 0LL);
    }

    void panelMemberInteractions()
    {
        auto *info = m_controller->roomInfo();

        qint64 ms = timed("open+snapshot-500", [this] {
            QMetaObject::invokeMethod(m_panel, "openForRoom",
                                      Q_ARG(QVariant, QString::fromLatin1(kRoom)));
            answerMembers(makeSnapshot(500, true, QString()));
        }, [info] { return !info->loading(); });
        QVERIFY2(ms < 250, qPrintable(QStringLiteral("open took %1 ms").arg(ms)));
        settle();
        const QVariantList expectedFull =
            info->memberRoleRows(QString(), QStringLiteral("joined"), false);

        ms = timed("tab-people", [this] {
            m_panel->setProperty("section", QStringLiteral("people"));
        }, [this, expectedFull] {
            return firstMemberDelegate() != nullptr
                   && memberCount() == expectedFull.size();
        });
        QVERIFY2(ms < 750, qPrintable(QStringLiteral("people tab took %1 ms").arg(ms)));
        QCOMPARE(memberCount(), expectedFull.size());

        QQuickItem *delegate = firstMemberDelegate();
        QVERIFY(delegate);
        QSignalSpy rowsReplaced(info, &RoomInfoController::memberRowsReplaced);
        ms = timed("refresh-start-only", [info] { info->refreshMembers(); });
        settle();
        QCOMPARE(rowsReplaced.count(), 0);
        QVERIFY2(firstMemberDelegate() == delegate,
                 "a loading-only refresh rebuilt the member delegates");
        qInfo("PERF roominfo %-30s %lld ms", "(delegate kept across loading emit)",
              static_cast<long long>(ms));
        answerMembers(makeSnapshot(500, true, QString()));
        QCOMPARE(rowsReplaced.count(), 1);

        const QVariantList filtered =
            info->memberRoleRows(QStringLiteral("user234"),
                                 QStringLiteral("joined"), false);
        ms = timed("member-filter-type", [this] {
            m_panel->setProperty("memberFilter", QStringLiteral("user234"));
        }, [this, filtered] { return memberCount() == filtered.size(); });
        QVERIFY2(ms < 200, qPrintable(QStringLiteral("filter took %1 ms").arg(ms)));

        ms = timed("member-filter-clear", [this] {
            m_panel->setProperty("memberFilter", QString());
        }, [this, expectedFull] { return memberCount() == expectedFull.size(); });
        QVERIFY2(ms < 700, qPrintable(QStringLiteral("filter clear took %1 ms").arg(ms)));

        // The member model stays live behind other tabs (the empty-state
        // loader reads its count); a snapshot there costs one rebuild.
        ms = timed("snapshot-while-hidden", [this] {
            m_panel->setProperty("section", QStringLiteral("overview"));
            settle();
            answerMembers(makeSnapshot(500, true, QStringLiteral("v2")));
        });
        QVERIFY2(ms < 700, qPrintable(QStringLiteral("hidden snapshot took %1 ms").arg(ms)));
        QCOMPARE(memberCount(), expectedFull.size());

        ms = timed("tab-people-again", [this] {
            m_panel->setProperty("section", QStringLiteral("people"));
        }, [this] { return memberCount() > 0; });
        QVERIFY2(ms < 600, qPrintable(QStringLiteral("people again took %1 ms").arg(ms)));
        QCOMPARE(memberCount(), expectedFull.size());

        const int callsBefore = m_roster->memberCalls;
        ms = timed("reopen-same-room", [this] {
            QMetaObject::invokeMethod(m_panel, "openForRoom",
                                      Q_ARG(QVariant, QString::fromLatin1(kRoom)));
            answerMembers(makeSnapshot(500, true, QStringLiteral("v2")));
        }, [info] { return !info->loading(); });
        QVERIFY2(ms < 200, qPrintable(QStringLiteral("reopen took %1 ms").arg(ms)));
        QVERIFY(m_roster->memberCalls > callsBefore);
    }

    void panelTabInteractions()
    {
        qint64 ms = timed("tab-overview", [this] {
            m_panel->setProperty("section", QStringLiteral("overview"));
        });
        QVERIFY2(ms < 200, qPrintable(QStringLiteral("overview tab took %1 ms").arg(ms)));

        ms = timed("tab-pinned", [this] {
            m_panel->setProperty("section", QStringLiteral("pinned"));
        });
        QVERIFY2(ms < 200, qPrintable(QStringLiteral("pinned tab took %1 ms").arg(ms)));
        QCOMPARE(m_panel->property("section").toString(), QStringLiteral("pinned"));

        ms = timed("tab-widgets", [this] {
            m_panel->setProperty("section", QStringLiteral("widgets"));
        });
        QVERIFY2(ms < 200, qPrintable(QStringLiteral("widgets tab took %1 ms").arg(ms)));

        const quint64 opBefore = m_mediaClient->lastOp;
        ms = timed("tab-media-show", [this] {
            m_panel->setProperty("section", QStringLiteral("media"));
        }, [this, opBefore] { return m_mediaClient->lastOp > opBefore; });
        QVERIFY2(ms < 200, qPrintable(QStringLiteral("media show took %1 ms").arg(ms)));

        QQuickItem *grid = itemInheriting(QStringLiteral("QQuickGridView"));
        QVERIFY(grid);
        ms = timed("media-page-3000-arrival", [this] {
            m_mediaClient->answer(makeMediaPage(3000), true);
        }, [this, grid] {
            return m_mediaModel->rowCount() == 3000
                   && grid->property("count").toInt() > 0;
        });
        QVERIFY2(ms < 1500, qPrintable(QStringLiteral("media page took %1 ms").arg(ms)));

        // A filter that keeps the same shown set must not reset the model.
        QSignalSpy resets(m_mediaModel, &QAbstractItemModel::modelAboutToBeReset);
        m_mediaModel->setQuery(QStringLiteral("caption"));
        settle();
        QCOMPARE(resets.count(), 0);
        QCOMPARE(m_mediaModel->rowCount(), 3000);

        ms = timed("media-query-nomatch", [this] {
            m_mediaModel->setQuery(QStringLiteral("no-such-caption-zzz"));
        }, [this] { return m_mediaModel->rowCount() == 0; });
        QVERIFY2(ms < 300, qPrintable(QStringLiteral("media query took %1 ms").arg(ms)));
        QCOMPARE(resets.count(), 1);
        m_mediaModel->setQuery(QString());
        settle();
        QCOMPARE(m_mediaModel->rowCount(), 3000);

        QElapsedTimer timer;
        timer.start();
        const QStringList senders = m_mediaModel->knownSenders();
        reportPerf("media-knownsenders-3000", timer.elapsed());
        QVERIFY(!senders.isEmpty());

        QObject *dialog =
            m_window->findChild<QObject *>(QStringLiteral("exportDialogUnderTest"));
        QVERIFY(dialog);
        ms = timed("export-dialog-open", [dialog] {
            QMetaObject::invokeMethod(dialog, "openDialog");
        }, [dialog] { return dialog->property("opened").toBool(); });
        QVERIFY2(ms < 200, qPrintable(QStringLiteral("export open took %1 ms").arg(ms)));
        QVERIFY(dialog->property("opened").toBool());
    }
};

int main(int argc, char *argv[])
{
    QGuiApplication app(argc, argv);
    if (QFontDatabase::addApplicationFont(
            QStringLiteral(QML_DIR "/../data/fonts/Manrope[wght].ttf")) < 0)
        qFatal("Manrope did not load");
    RoomInfoPerfQmlTest test;
    return QTest::qExec(&test, argc, argv);
}
#include "RoomInfoPerfQmlTest.moc"
