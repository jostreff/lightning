
#include <QFile>
#include <QJSValue>
#include <QRegularExpression>
#include <QtTest>

namespace {
QString readQml(const char *name)
{
    QFile f(QStringLiteral(LIGHTNING_SOURCE_DIR "/qml/") + QLatin1String(name));
    return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll())
                                       : QString();
}
}

class AppShellContractTest : public QObject
{
    Q_OBJECT
private slots:
    void cornerPromptsSitBelowEveryPopupButTheRing()
    {
        const QString s = readQml("Main.qml");
        const int pa = s.indexOf(QStringLiteral("objectName: \"cornerPassiveHost\""));
        QVERIFY(pa > 0);
        const int next = s.indexOf(QStringLiteral("CallPipWindow {"), pa);
        QVERIFY(next > pa);
        const QString host = s.mid(pa, next - pa);
        QVERIFY(!host.contains(QStringLiteral("z: 900")));
        QVERIFY(host.contains(QRegularExpression(QStringLiteral("\\bz: -1\\b"))));
        QVERIFY(!host.contains(QStringLiteral("IncomingCallPrompt {")));
        const int ring = s.indexOf(QStringLiteral("objectName: \"incomingCallHost\""));
        QVERIFY(ring > 0 && ring < pa);
        const QString ringHost = s.mid(ring, pa - ring);
        QVERIFY(ringHost.contains(QStringLiteral("z: 900")));
        QVERIFY(ringHost.contains(QStringLiteral("IncomingCallPrompt {")));
    }
    void theAvoidHostSpansTheRingToo()
    {
        const QString s = readQml("Main.qml");
        QCOMPARE(s.count(QStringLiteral("objectName: \"cornerPromptHost\"")), 1);
        const int at = s.indexOf(QStringLiteral("objectName: \"cornerPromptHost\""));
        const QString proxy = s.mid(at, 900);
        QVERIFY(proxy.contains(QStringLiteral("incomingCallHost.height")));
        QVERIFY(proxy.contains(QStringLiteral("cornerPassiveHost.height")));
        QVERIFY(proxy.contains(QStringLiteral("enabled: false")));
        QVERIFY(readQml("VoiceMiniPlayer.qml")
                    .contains(QStringLiteral("\"cornerPromptHost\"")));
    }
    void theComposerProbeIsBounded()
    {
        const QString s = readQml("Main.qml");
        QVERIFY(s.contains(QStringLiteral("findByObjectName(pageLoader.item,")));
        QVERIFY(!s.contains(QStringLiteral("findByObjectName(window.contentItem")));
        QVERIFY(s.contains(QStringLiteral("composerMissKey !== key")));
        QVERIFY(s.contains(QStringLiteral("c.visible !== undefined")));
        QVERIFY(s.contains(QStringLiteral("c.parent !== null")));
    }
    void cornerPromptsClearTheMeasuredComposer()
    {
        const QString s = readQml("Main.qml");
        QVERIFY(s.contains(QStringLiteral("\"composerCard\"")));
        QVERIFY(s.contains(QStringLiteral("c.mapToItem(window.contentItem, 0, 0).y")));
        QVERIFY(s.contains(QStringLiteral(
            "anchors.bottomMargin: AppTheme.spacing16 + window.composerClearance")));
        QVERIFY(!s.contains(QStringLiteral("AppTheme.scaled(88)")));
    }
    void roomListMinimumFitsInviteButtons()
    {
        const QString s = readQml("MainScreen.qml");
        const int at = s.indexOf(QStringLiteral("objectName: \"roomsPanel\""));
        QVERIFY(at > 0);
        QVERIFY(s.mid(at, 800).contains(
            QStringLiteral("SplitView.minimumWidth:   app.settings.roomListMinWidth")));
        QFile header(QStringLiteral(LIGHTNING_SOURCE_DIR "/src/app/SettingsManager.h"));
        QVERIFY(header.open(QIODevice::ReadOnly));
        QRegularExpression re(QStringLiteral(
            "kRoomListExpandedMinWidth\\s*=\\s*(\\d+)"));
        const auto m = re.match(QString::fromUtf8(header.readAll()));
        QVERIFY(m.hasMatch());
        QVERIFY2(m.captured(1).toInt() >= 208, qPrintable(m.captured(1)));
    }
    void roomTabsAreAnOptInLabWithAPersistentWorkspace()
    {
        const QString bar = readQml("RoomTabBar.qml");
        QVERIFY2(!bar.isEmpty(), "RoomTabBar.qml is missing");
        QVERIFY(bar.contains(QStringLiteral("objectName: \"roomTabList\"")));
        QVERIFY(bar.contains(QStringLiteral("app.settings.roomTabsEnabled")));
        QVERIFY(bar.contains(QStringLiteral("app.roomTabs.tabs")));
        QVERIFY(bar.contains(QStringLiteral("app.roomTabs.activateTab")));
        QVERIFY(bar.contains(QStringLiteral("app.roomTabs.moveTab")));
        QVERIFY(bar.contains(QStringLiteral("DragHandler {")));
        QVERIFY(bar.contains(QStringLiteral("app.roomTabs.closeTab")));
        QVERIFY(bar.contains(QStringLiteral("Keys.onLeftPressed")));
        QVERIFY(bar.contains(QStringLiteral("Keys.onRightPressed")));
        QVERIFY(bar.contains(QStringLiteral("Accessible.role: Accessible.PageTab")));
        QVERIFY(bar.contains(QStringLiteral("roomTabAvatar_")));
        QVERIFY(bar.contains(QStringLiteral("roomTabUnread_")));
        QVERIFY2(!bar.contains(QStringLiteral("findRoom")),
                 "the tab strip must not resolve rooms through the room "
                 "list in a binding; names go stale on rename");
        QVERIFY(bar.contains(QStringLiteral("modelData.name")));
        QVERIFY(bar.contains(QStringLiteral("modelData.avatarUrl")));
        QVERIFY(bar.contains(QStringLiteral("modelData.unreadCount")));
        QVERIFY(bar.contains(QStringLiteral("modelData.highlightCount")));
        QVERIFY(readQml("MainScreen.qml").contains(QStringLiteral("RoomTabBar {")));
        const QString settings = readQml("SettingsScreen.qml");
        QVERIFY2(settings.contains(
                     QStringLiteral("objectName: \"roomTabsLabSwitch\"")),
                 "the Labs switch for room tabs is missing");
        QVERIFY(settings.contains(
            QStringLiteral("app.settings.roomTabsEnabled =")));
        const QString switcher = readQml("QuickSwitcher.qml");
        QVERIFY(switcher.contains(QStringLiteral("openRoomInNewTab")));
        QVERIFY(switcher.contains(QStringLiteral("Qt.Key_Return")));
        const QString menu = readQml("RoomActionsMenu.qml");
        QVERIFY(menu.contains(QStringLiteral("roomOpenInNewTabItem")));
        QFile header(QStringLiteral(LIGHTNING_SOURCE_DIR
                                    "/src/app/WorkspaceState.h"));
        QVERIFY(header.open(QIODevice::ReadOnly));
        const QString state = QString::fromUtf8(header.readAll());
        QVERIFY(state.contains(QStringLiteral("kMaxTabs")));
        QVERIFY(state.contains(QStringLiteral("kMaxJsonBytes")));
        QFile store(QStringLiteral(LIGHTNING_SOURCE_DIR
                                   "/src/app/SettingsManager.cpp"));
        QVERIFY(store.open(QIODevice::ReadOnly));
        QVERIFY(QString::fromUtf8(store.readAll())
                    .contains(QStringLiteral("kAccountWorkspace")));
        QFile registry(QStringLiteral(LIGHTNING_SOURCE_DIR
                                      "/src/app/ShortcutRegistry.cpp"));
        QVERIFY(registry.open(QIODevice::ReadOnly));
        const QString shortcuts = QString::fromUtf8(registry.readAll());
        for (const char *id : { "tabs.next", "tabs.prev", "tabs.close",
                                "tabs.openInNew" }) {
            QVERIFY2(shortcuts.contains(QLatin1String(id)), id);
        }
    }

    void statusDialogBehaviours()
    {
        const QString s = readQml("StatusDialog.qml");
        QVERIFY(!s.contains(QStringLiteral("customDate.text = Qt.formatDate(new Date()")));
        QCOMPARE(s.count(QStringLiteral("onAccepted: if (setButton.enabled)")), 3);
        QVERIFY(s.contains(QStringLiteral("customMalformed()")));
    }
};

QTEST_GUILESS_MAIN(AppShellContractTest)
#include "AppShellContractTest.moc"
