// Dialog open/close latency sweep: the creation, invite, join-by-address,
// leave-confirm and member-profile surfaces plus the Settings shortcut
// rows, timed offscreen against the mock backend, and the room-roster
// lookups those surfaces drive per row/open, timed against a large
// synthetic roster. Timings are reported (qInfo "PERF ...") and bounded
// generously; structural cases pin the per-row lookup pattern itself.

#include <QtTest/QtTest>

#include <QElapsedTimer>
#include <QGuiApplication>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSettings>
#include <QTemporaryDir>

#include "app/AppController.h"
#include "app/RoomInfoController.h"
#include "auth/AuthManager.h"
#include "matrix/MatrixClient.h"

namespace {

constexpr int kSignalTimeoutMs = 5000;

class FakeClient final : public MatrixClient
{
    Q_OBJECT
public:
    using MatrixClient::MatrixClient;

    quint64 nextOp = 1;
    quint64 lastOpId = 0;

    void login(const QString &, const QString &, const QString &) override {}
    void logout() override { Q_EMIT loggedOut(); }
    bool restoreSession() override { return false; }
    bool isLoggedIn() const override { return true; }
    QString currentUserId() const override { return QStringLiteral("@me:example.org"); }
    QString homeserverUrl() const override { return {}; }
    void startSync() override {}
    void stopSync() override {}
    ConnectionState connectionState() const override { return Syncing; }
    QList<RoomInfo> rooms() const override { return {}; }
    QList<TimelineEvent> timeline(const QString &) const override { return {}; }
    QString displayNameFor(const QString &, const QString &id) const override { return id; }
    QString avatarMxcFor(const QString &, const QString &) const override { return {}; }
    QStringList typingUsersFor(const QString &) const override { return {}; }
    QUrl mediaDownloadUrl(const QString &) const override { return {}; }
    QUrl mediaThumbnailUrl(const QString &, int, int, bool) const override { return {}; }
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

    bool supportsRoomManagement() const override { return true; }
    quint64 requestRoomMembers(const QString &) override
    {
        lastOpId = nextOp++;
        return lastOpId;
    }
};

QVariantMap memberRow(const QString &userId, qlonglong powerLevel, bool isOwn)
{
    QVariantMap member;
    member.insert(QStringLiteral("userId"), userId);
    member.insert(QStringLiteral("displayName"),
                  userId.mid(1, userId.indexOf(QLatin1Char(':')) - 1));
    member.insert(QStringLiteral("membership"), QStringLiteral("joined"));
    member.insert(QStringLiteral("role"), QStringLiteral("user"));
    member.insert(QStringLiteral("powerLevel"), powerLevel);
    member.insert(QStringLiteral("isOwn"), isOwn);
    return member;
}

struct LargeRoster {
    FakeClient client;
    RoomInfoController controller;
    static constexpr int kCount = 6000;
    static QString userId(int i)
    {
        return QStringLiteral("@user%1:example.org").arg(i);
    }
    static qlonglong levelFor(int i) { return i % 150; }

    LargeRoster()
    {
        controller.setClient(&client);
        controller.setRoomId(QStringLiteral("!room:example.org"));
        QVariantList members;
        members.reserve(kCount);
        for (int i = 0; i < kCount; ++i)
            members.append(memberRow(userId(i), levelFor(i), i == 0));
        QVariantMap snapshot;
        snapshot.insert(QStringLiteral("ok"), true);
        snapshot.insert(QStringLiteral("joinedCount"), kCount);
        snapshot.insert(QStringLiteral("invitedCount"), 0);
        snapshot.insert(QStringLiteral("truncated"), false);
        snapshot.insert(QStringLiteral("canKick"), true);
        snapshot.insert(QStringLiteral("canBan"), true);
        snapshot.insert(QStringLiteral("canUnban"), true);
        snapshot.insert(QStringLiteral("ownPowerLevel"), 100);
        snapshot.insert(QStringLiteral("canChangePowerLevels"), true);
        snapshot.insert(QStringLiteral("usersDefaultPowerLevel"), 0);
        snapshot.insert(QStringLiteral("members"), members);
        Q_EMIT client.roomMembersReceived(client.lastOpId,
                                          QStringLiteral("!room:example.org"),
                                          snapshot);
    }
};

const char *kDialogsScene = R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    id: win
    width: 1000
    height: 800
    visible: true
    color: AppTheme.background

    NewConversationDialog {
        objectName: "creationDialog"
        parent: Overlay.overlay
    }
    InvitePeopleDialog {
        objectName: "inviteDialog"
        parent: Overlay.overlay
    }
    DiscoverJoinDialog {
        objectName: "discoverDialog"
        parent: Overlay.overlay
    }
    LeaveRoomConfirmDialog {
        objectName: "leaveDialog"
    }
    MemberProfilePopover {
        objectName: "profilePopover"
        parent: Overlay.overlay
    }
    Item {
        objectName: "anchorItem"
        x: 100
        y: 100
        width: 40
        height: 40
    }
}
)QML";

const char *kSettingsScene = R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 1200
    height: 900
    visible: true
    color: AppTheme.background
    SettingsScreen { anchors.fill: parent; section: "appearance" }
}
)QML";

QQuickItem *findItem(QQuickItem *parent, const QString &name)
{
    if (!parent)
        return nullptr;
    if (parent->objectName() == name)
        return parent;
    const auto children = parent->childItems();
    for (QQuickItem *child : children) {
        if (auto *hit = findItem(child, name))
            return hit;
    }
    return nullptr;
}

void collectItems(QQuickItem *parent, QList<QQuickItem *> *out)
{
    if (!parent)
        return;
    const auto children = parent->childItems();
    for (QQuickItem *child : children) {
        out->append(child);
        collectItems(child, out);
    }
}

// Timed from before the (possibly synchronous, GUI-thread-blocking) invoke
// until ready() holds or the cap expires; returns elapsed ms.
template <typename Invoke, typename Ready>
qint64 timeInvokeAndUntil(Invoke invoke, Ready ready, int capMs = kSignalTimeoutMs)
{
    QElapsedTimer timer;
    timer.start();
    invoke();
    while (!ready()) {
        if (timer.elapsed() > capMs)
            break;
        QCoreApplication::processEvents();
        QTest::qWait(1);
    }
    return timer.elapsed();
}

} // namespace

class DialogLatencyQmlTest : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_configHome;
    AppController *m_controller = nullptr;
    QQmlEngine *m_engine = nullptr;
    QObject *m_root = nullptr;
    QQuickWindow *m_window = nullptr;
    QStringList m_warnings;

    QQuickItem *item(const char *name) const
    {
        if (auto *hit = m_window->findChild<QQuickItem *>(QLatin1String(name)))
            return hit;
        return findItem(m_window->contentItem(), QLatin1String(name));
    }

    QObject *dialog(const char *name) const
    {
        return m_root->findChild<QObject *>(QLatin1String(name));
    }

    void loadScene(const char *scene, const char *url)
    {
        delete m_root;
        m_root = nullptr;
        QQmlComponent component(m_engine);
        component.setData(QByteArray(scene), QUrl(QString::fromLatin1(url)));
        m_root = component.create();
        QVERIFY2(m_root, qPrintable(component.errorString()));
        component.setParent(m_root);
        m_window = qobject_cast<QQuickWindow *>(m_root);
        QVERIFY(m_window);
        QVERIFY(QTest::qWaitForWindowExposed(m_window));
        QCoreApplication::processEvents();
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        QCoreApplication::setOrganizationName(
            QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("dialog-latency-qml-test"));
        QSettings().clear();

        m_controller = new AppController(AppController::MockBackend);
        m_engine = new QQmlEngine(this);
        connect(m_engine, &QQmlEngine::warnings, this,
                [this](const QList<QQmlError> &warnings) {
                    for (const auto &w : warnings)
                        m_warnings.append(w.toString());
                });
        m_engine->rootContext()->setContextProperty(QStringLiteral("app"),
                                                    m_controller);
        QSignalSpy loginSpy(m_controller->auth(), &AuthManager::loginSucceeded);
        m_controller->auth()->login(QStringLiteral("https://mock.local"),
                                    QStringLiteral("alice"),
                                    QStringLiteral("mock-password-fixture"));
        QVERIFY(loginSpy.wait(kSignalTimeoutMs));
        QTRY_VERIFY(m_controller->loggedIn());
    }

    void cleanupTestCase()
    {
        delete m_root;
        delete m_controller;
    }

    void dialogOpenCloseTimings()
    {
        loadScene(kDialogsScene, "dialoglatencyscene.qml");
        QVERIFY(dialog("creationDialog"));
        QVERIFY(dialog("inviteDialog"));
        QVERIFY(dialog("discoverDialog"));
        QVERIFY(dialog("leaveDialog"));
        QVERIFY(dialog("profilePopover"));

        // New conversation: first open, close, reopen, tab switches.
        auto *creation = dialog("creationDialog");
        qint64 ms = timeInvokeAndUntil(
            [&] {
                QMetaObject::invokeMethod(creation, "openDialog",
                                          Q_ARG(QVariant, QVariant(QStringLiteral("dm"))),
                                          Q_ARG(QVariant, QVariant()));
            },
            [&] { return item("dmUserPicker") != nullptr; });
        qInfo("PERF newConversation firstOpenDmTabMs=%lld", static_cast<long long>(ms));
        QVERIFY2(item("dmUserPicker"), "dm tab never appeared");
        QTRY_VERIFY(creation->property("visible").toBool());

        ms = timeInvokeAndUntil(
            [&] { QMetaObject::invokeMethod(creation, "close"); },
            [&] { return !creation->property("visible").toBool(); });
        qInfo("PERF newConversation closeMs=%lld", static_cast<long long>(ms));

        ms = timeInvokeAndUntil(
            [&] {
                QMetaObject::invokeMethod(creation, "openDialog",
                                          Q_ARG(QVariant, QVariant(QStringLiteral("dm"))),
                                          Q_ARG(QVariant, QVariant()));
            },
            [&] { return item("dmUserPicker") != nullptr; });
        qInfo("PERF newConversation reopenDmTabMs=%lld", static_cast<long long>(ms));
        QVERIFY(item("dmUserPicker"));

        for (const char *mode : { "room", "space", "dm" }) {
            const char *tabItem = qstrcmp(mode, "room") == 0 ? "roomTab"
                : qstrcmp(mode, "space") == 0 ? "spaceTab"
                                              : "dmTab";
            ms = timeInvokeAndUntil(
                [&] {
                    QMetaObject::invokeMethod(creation, "switchMode",
                                              Q_ARG(QVariant, QVariant(QString::fromLatin1(mode))));
                },
                [&] { return item(tabItem) != nullptr; });
            qInfo("PERF newConversation switchTo%sMs=%lld", mode, static_cast<long long>(ms));
            QVERIFY2(item(tabItem), mode);
        }
        QMetaObject::invokeMethod(creation, "close");
        QTRY_VERIFY(!creation->property("visible").toBool());

        // Invite people.
        auto *invite = dialog("inviteDialog");
        ms = timeInvokeAndUntil(
            [&] {
                QMetaObject::invokeMethod(invite, "openFor",
                                          Q_ARG(QVariant, QVariant(QStringLiteral("!general:mock.local"))));
            },
            [&] { return invite->property("visible").toBool() && item("invitePeoplePicker"); });
        qInfo("PERF invitePeople openMs=%lld", static_cast<long long>(ms));
        QVERIFY(invite->property("visible").toBool());
        QMetaObject::invokeMethod(invite, "close");
        QTRY_VERIFY(!invite->property("visible").toBool());

        // Join by address (discover dialog, address mode).
        auto *discover = dialog("discoverDialog");
        ms = timeInvokeAndUntil(
            [&] {
                QMetaObject::invokeMethod(discover, "openDialog",
                                          Q_ARG(QVariant, QVariant(QStringLiteral("address"))));
            },
            [&] { return discover->property("visible").toBool() && item("roomAddressField"); });
        qInfo("PERF discoverJoin addressOpenMs=%lld", static_cast<long long>(ms));
        QVERIFY(discover->property("visible").toBool());
        QMetaObject::invokeMethod(discover, "close");
        QTRY_VERIFY(!discover->property("visible").toBool());

        // Leave confirm.
        auto *leave = dialog("leaveDialog");
        ms = timeInvokeAndUntil(
            [&] {
                QMetaObject::invokeMethod(leave, "openFor",
                                          Q_ARG(QVariant, QVariant(QStringLiteral("!general:mock.local"))),
                                          Q_ARG(QVariant, QVariant(QStringLiteral("General"))),
                                          Q_ARG(QVariant, QVariant(1)),
                                          Q_ARG(QVariant, QVariant(QStringLiteral("invite"))),
                                          Q_ARG(QVariant, QVariant(0)),
                                          Q_ARG(QVariant, QVariant(false)));
            },
            [&] { return leave->property("visible").toBool(); });
        qInfo("PERF leaveConfirm openMs=%lld", static_cast<long long>(ms));
        QVERIFY(leave->property("visible").toBool());
        auto *body = item("leaveRoomConfirmBody");
        QVERIFY(body);
        QTRY_VERIFY(body->property("text").toString().contains(QStringLiteral("only member")));
        QMetaObject::invokeMethod(leave, "close");
        QTRY_VERIFY(!leave->property("visible").toBool());

        // Member profile popover.
        auto *popover = dialog("profilePopover");
        auto *anchor = item("anchorItem");
        QVERIFY(anchor);
        QVariantMap member;
        member.insert(QStringLiteral("userId"), QStringLiteral("@carol:mock.local"));
        member.insert(QStringLiteral("displayName"), QStringLiteral("Carol"));
        member.insert(QStringLiteral("membership"), QStringLiteral("joined"));
        member.insert(QStringLiteral("role"), QStringLiteral("member"));
        member.insert(QStringLiteral("avatarUrl"), QString());
        member.insert(QStringLiteral("isOwn"), false);
        const QVariantMap rect{{QStringLiteral("x"), 100.0},
                               {QStringLiteral("y"), 100.0},
                               {QStringLiteral("width"), 40.0},
                               {QStringLiteral("height"), 40.0}};
        ms = timeInvokeAndUntil(
            [&] {
                QMetaObject::invokeMethod(popover, "openFor",
                                          Q_ARG(QVariant, member),
                                          Q_ARG(QVariant, rect));
            },
            [&] { return popover->property("visible").toBool(); });
        qInfo("PERF memberProfile openMs=%lld", static_cast<long long>(ms));
        QVERIFY(popover->property("visible").toBool());
        QMetaObject::invokeMethod(popover, "close");
        QTRY_VERIFY(!popover->property("visible").toBool());

        QCoreApplication::processEvents();
        const QStringList bindingLoops = m_warnings.filter(QStringLiteral("Binding loop"));
        QVERIFY2(bindingLoops.isEmpty(),
                 qPrintable(bindingLoops.join(QStringLiteral("\n"))));
    }

    void largeRosterRowLookupsStayFast()
    {
        LargeRoster roster;
        const auto &controller = roster.controller;
        QCOMPARE(controller.members().size(), LargeRoster::kCount);
        QCOMPARE(controller.powerLevelFor(LargeRoster::userId(LargeRoster::kCount - 1)),
                 LargeRoster::levelFor(LargeRoster::kCount - 1));

        // The per-row pattern a roster delegate performs (role label plus
        // the power-level buttons), over the last third of a 6000-member
        // roster where a scan-to-row is longest.
        QElapsedTimer timer;
        timer.start();
        qlonglong levelSum = 0;
        int settable = 0;
        for (int i = LargeRoster::kCount - 2000; i < LargeRoster::kCount; ++i) {
            const QString uid = LargeRoster::userId(i);
            levelSum += controller.powerLevelFor(uid);
            if (controller.canSetPowerLevel(uid, 100))
                ++settable;
            if (controller.canSetPowerLevel(uid, 50))
                ++settable;
            if (controller.canSetPowerLevel(uid, controller.usersDefaultPowerLevel()))
                ++settable;
            if (controller.canModerate(uid, QStringLiteral("kick")))
                ++settable;
        }
        const qint64 elapsed = timer.elapsed();
        qInfo("PERF rosterRowLookups n=2000 calls=10000 ms=%lld levelSum=%lld settable=%d",
              static_cast<long long>(elapsed), static_cast<long long>(levelSum), settable);
        QVERIFY(levelSum > 0);
        QVERIFY2(elapsed < 500,
                 qPrintable(QStringLiteral("roster row lookups took %1 ms").arg(elapsed)));
    }

    void profilePopoverOpenSequenceStaysFast()
    {
        LargeRoster roster;
        const auto &controller = roster.controller;
        const QString last = LargeRoster::userId(LargeRoster::kCount - 1);
        QElapsedTimer timer;
        timer.start();
        for (int iter = 0; iter < 50; ++iter) {
            // MemberProfilePopover openFor: roster fill, moderation gates,
            // role refresh.
            QVERIFY(!controller.memberFor(last, QStringLiteral("!room:example.org")).isEmpty());
            controller.canModerate(last, QStringLiteral("kick"));
            controller.canModerate(last, QStringLiteral("ban"));
            controller.canModerate(last, QStringLiteral("unban"));
            controller.powerLevelFor(last);
            controller.canSetPowerLevel(last, 100);
            controller.canSetPowerLevel(last, 50);
            controller.canSetPowerLevel(last, controller.usersDefaultPowerLevel());
        }
        const qint64 elapsed = timer.elapsed();
        qInfo("PERF profileOpenSequence iters=50 ms=%lld", static_cast<long long>(elapsed));
        QVERIFY2(elapsed < 500,
                 qPrintable(QStringLiteral("profile open sequence took %1 ms").arg(elapsed)));
    }

    void joinedMembersBuildForLeaveCheckStaysFast()
    {
        LargeRoster roster;
        QElapsedTimer timer;
        timer.start();
        const QVariantList joined = roster.controller.joinedMembers();
        const qint64 elapsed = timer.elapsed();
        qInfo("PERF joinedMembersBuild n=%lld ms=%lld",
              static_cast<long long>(joined.size()), static_cast<long long>(elapsed));
        QCOMPARE(joined.size(), LargeRoster::kCount);
        QVERIFY2(elapsed < 500,
                 qPrintable(QStringLiteral("joinedMembers build took %1 ms").arg(elapsed)));
    }

    void shortcutsSectionTimings()
    {
        loadScene(kSettingsScene, "dialoglatencysettings.qml");
        auto *screen = m_window->findChild<QQuickItem *>(QStringLiteral("settingsScreenRoot"));
        QVERIFY(screen);
        QTRY_VERIFY(item("shortcutsHeading") == nullptr);

        const qint64 ms = timeInvokeAndUntil(
            [&] { screen->setProperty("section", QStringLiteral("shortcuts")); },
            [&] { return item("shortcutsHeading") != nullptr; });
        qInfo("PERF settingsShortcuts openMs=%lld rowsAtHeading=%d",
              static_cast<long long>(ms), countShortcutRows());
        QVERIFY(item("shortcutsHeading"));

        const qint64 rowsMs = timeInvokeAndUntil([] {}, [&] { return countShortcutRows() > 100; });
        qInfo("PERF settingsShortcuts rowsBuiltMs=%lld rows=%d",
              static_cast<long long>(rowsMs), countShortcutRows());
        QVERIFY2(countShortcutRows() > 100, "shortcut rows never built");
        QVERIFY2(ms < 5000, "shortcuts heading took too long");
    }

private:
    int countShortcutRows() const
    {
        QList<QQuickItem *> all;
        collectItems(m_window->contentItem(), &all);
        int count = 0;
        for (auto *it : all) {
            if (it->objectName().startsWith(QStringLiteral("shortcutRow_")))
                ++count;
        }
        return count;
    }
};

QTEST_MAIN(DialogLatencyQmlTest)
#include "DialogLatencyQmlTest.moc"
