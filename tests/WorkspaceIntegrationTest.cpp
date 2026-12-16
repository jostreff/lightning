#include "support/LabsAppHarness.h"
#include "support/SettledClick.h"

#include "app/AppController.h"
#include "app/ConversationPane.h"
#include "app/PaneManager.h"
#include "app/SettingsManager.h"
#include "app/WorkspaceController.h"
#include "auth/AuthManager.h"
#include "i18n/LocalizationManager.h"
#include "matrix/MockMatrixClient.h"
#include "models/MessageComposer.h"
#include "models/PaginationController.h"
#include "models/QuickSwitcherModel.h"
#include "models/ReadReceiptCoordinator.h"
#include "models/TimelineModel.h"
#include "threads/ThreadController.h"

#include <QAccessible>
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJSValue>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlExpression>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include <memory>

using namespace labstest;

namespace {

const QString kGeneral = QStringLiteral("!general:mock.local");
const QString kDevs = QStringLiteral("!devs:mock.local");
const QString kDm = QStringLiteral("!dm-bob:mock.local");
const QString kMockUser = QStringLiteral("@alice:mock.local");

const char *kScene = R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    id: win
    width: 1280
    height: 800
    visible: true
    color: AppTheme.background
    LayoutMirroring.enabled: app.localization.rightToLeft
    LayoutMirroring.childrenInherit: true

    MainScreen {
        objectName: "mainScreen"
        anchors.fill: parent
    }
    AccountMenu {
        id: testAccountMenu
        objectName: "testAccountMenu"
    }
}
)QML";

QString firstThreadRoot(MockMatrixClient *mock, const QString &roomId)
{
    for (const TimelineEvent &event : mock->timeline(roomId)) {
        if (!event.threadRootId.isEmpty())
            return event.threadRootId;
    }
    return {};
}

QStringList modelBodies(TimelineModel *model)
{
    QStringList out;
    if (!model)
        return out;
    for (int row = 0; row < model->rowCount(); ++row)
        out << model->index(row, 0).data(TimelineModel::BodyRole).toString();
    return out;
}

QStringList paneBodies(ConversationPane *pane)
{
    return modelBodies(pane ? pane->timeline() : nullptr);
}

QByteArray workspaceJson(const QString &focus,
                         const QList<QPair<QString, QString>> &panes,
                         int threadPanelIndex = -1)
{
    QJsonArray rows;
    double size = 1.0 / panes.size();
    for (int i = 0; i < panes.size(); ++i) {
        QJsonObject pane{
            { QStringLiteral("id"), QStringLiteral("p%1").arg(i + 1) },
            { QStringLiteral("room"), panes.at(i).first },
            { QStringLiteral("thread"), panes.at(i).second },
            { QStringLiteral("threadPanel"), i == threadPanelIndex },
            { QStringLiteral("size"), size },
        };
        rows.append(pane);
    }
    QJsonObject workspace{
        { QStringLiteral("id"), QStringLiteral("w1") },
        { QStringLiteral("name"), QStringLiteral("Default") },
        { QStringLiteral("focus"), focus },
        { QStringLiteral("panes"), rows },
    };
    QJsonObject root{
        { QStringLiteral("v"), 1 },
        { QStringLiteral("active"), QStringLiteral("w1") },
        { QStringLiteral("workspaces"), QJsonArray{ workspace } },
    };
    return QJsonDocument(root).toJson(QJsonDocument::Compact);
}

}

class WorkspaceIntegrationTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        QVERIFY(m_dataHome.isValid());
        isolateSettings(m_configHome.path(), m_dataHome.path(),
                        "workspace-integration-test");
    }

    void init()
    {
        clearSettings();
        QDir(m_dataHome.path()).removeRecursively();
        QDir().mkpath(m_dataHome.path());
        QSettings settings;
        settings.clear();
        settings.sync();
    }

    void cleanup()
    {
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QCoreApplication::processEvents();
        if (m_root) {
            QQmlExpression reset(qmlContext(m_root), nullptr,
                                 QStringLiteral("AppTheme.textScale = 1.0"));
            reset.evaluate();
        }
        if (m_window) {
            m_window->close();
            QTest::qWait(150);
        }
        delete m_root;
        m_root = nullptr;
        m_window = nullptr;
        delete m_engine;
        m_engine = nullptr;
        for (int i = 0; i < 4; ++i) {
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            QCoreApplication::processEvents();
            QTest::qWait(50);
        }
        delete m_app;
        m_app = nullptr;
    }

    void independentSendingAndDraftsAcrossThreePanes()
    {
        QVERIFY(startMock());
        auto *mock = this->mock();
        QVERIFY(mock);
        m_window->resize(1920, 800);
        QTest::qWait(200);
        const QString root = mock->timeline(kDm).first().eventId;
        QVERIFY(!root.isEmpty());

        m_app->setCurrentRoomId(kGeneral);
        QTRY_COMPARE(m_app->panes()->rowCount(), 1);
        m_app->workspaces()->openInNewPane(kDevs);
        QTRY_COMPARE_WITH_TIMEOUT(m_app->panes()->rowCount(), 2, 3000);
        m_app->workspaces()->openInNewPane(kDm, root);
        QTRY_COMPARE_WITH_TIMEOUT(m_app->panes()->rowCount(), 3, 3000);

        ConversationPane *a = m_app->panes()->paneForRoom(kGeneral);
        ConversationPane *b = m_app->panes()->paneForRoom(kDevs);
        ConversationPane *t = nullptr;
        for (ConversationPane *pane : m_app->panes()->panes()) {
            if (pane != a && pane->roomId() == kDm
                && pane->threadRootId() == root)
                t = pane;
        }
        QVERIFY(a && b && t);
        QCOMPARE(a->paneId(), QStringLiteral("p1"));
        QCOMPARE(b->paneId(), QStringLiteral("p2"));
        QCOMPARE(t->paneId(), QStringLiteral("p3"));
        QCOMPARE(t->thread()->state(), ThreadController::Ready);

        QVERIFY(m_app->panes()->focusPane(a->paneId()));
        a->composer()->setText(QStringLiteral("draft for A"));
        QVERIFY(m_app->panes()->focusPane(b->paneId()));
        b->composer()->setText(QStringLiteral("draft for B"));
        QVERIFY(m_app->panes()->focusPane(t->paneId()));
        t->thread()->setText(QStringLiteral("draft for T"));

        QTRY_VERIFY_WITH_TIMEOUT(
            !m_app->settings()->roomDraft(kGeneral).isEmpty(), 2500);
        QCOMPARE(b->composer()->text(), QStringLiteral("draft for B"));
        QTest::qWait(1200);
        QVERIFY(m_app->settings()->roomDraft(kDevs).isEmpty());

        QVERIFY(m_app->panes()->focusPane(b->paneId()));
        const int sendsBefore = mock->roomTextSendsForTest();
        b->composer()->setText(QStringLiteral("sent from B"));
        b->composer()->send();
        QTRY_VERIFY_WITH_TIMEOUT(
            paneBodies(b).contains(QStringLiteral("sent from B")), 3000);
        QCOMPARE(mock->roomTextSendsForTest() - sendsBefore, 1);
        QCOMPARE(mock->lastSentBodyForTest(), QStringLiteral("sent from B"));
        QCOMPARE(paneBodies(b).count(QStringLiteral("sent from B")), 1);
        QVERIFY(!paneBodies(a).contains(QStringLiteral("sent from B")));
        QVERIFY(!modelBodies(t->thread()->model())
                     .contains(QStringLiteral("sent from B")));
        QCOMPARE(a->composer()->text(), QStringLiteral("draft for A"));
        QCOMPARE(t->thread()->text(), QStringLiteral("draft for T"));
    }

    void restartRestoresOrderTargetsSizesFocusAndAnchorsWithoutReceipts()
    {
        QString eventA;
        QString eventB;
        QString threadRoot;
        QString focusedId;
        double firstSize = 0;
        double secondSize = 0;
        double thirdSize = 0;
        {
            QVERIFY(startMock({}, true, true, false));
            auto *mock = this->mock();
            QVERIFY(mock);
            QTest::qWait(200);
            m_app->setCurrentRoomId(kGeneral);
            QTRY_COMPARE(m_app->panes()->rowCount(), 1);
            m_app->workspaces()->openInNewPane(kDevs);
            QTRY_COMPARE_WITH_TIMEOUT(m_app->panes()->rowCount(), 2, 3000);
            threadRoot = mock->timeline(kDm).first().eventId;
            QVERIFY(!threadRoot.isEmpty());
            m_app->workspaces()->openInNewPane(kDm, threadRoot);
            QTRY_COMPARE_WITH_TIMEOUT(m_app->panes()->rowCount(), 3, 3000);
            ConversationPane *a = m_app->panes()->paneForRoom(kGeneral);
            ConversationPane *b = m_app->panes()->paneForRoom(kDevs);
            QVERIFY(a && b);

            eventA = mock->timeline(kGeneral).last().eventId;
            eventB = mock->timeline(kDevs).last().eventId;
            QVERIFY(eventA != eventB);
            a->pagination()->saveScrollAnchor(kGeneral, eventA, 20, false);
            b->pagination()->saveScrollAnchor(kDevs, eventB, 40, false);
            a->pagination()->saveSelection(kGeneral, eventA);
            b->pagination()->saveSelection(kDevs, eventB);
            for (ConversationPane *pane : m_app->panes()->panes())
                pane->pagination()->flushAnchors();

            m_app->workspaces()->setPaneSizes({ 0.5, 0.3, 0.2 });
            QVERIFY(m_app->panes()->focusPane(a->paneId()));
            focusedId = m_app->panes()->focusedPaneId();
            m_app->workspaces()->flushNow();
            firstSize = m_app->panes()->index(0, 0)
                            .data(PaneManager::SizeRole).toDouble();
            secondSize = m_app->panes()->index(1, 0)
                             .data(PaneManager::SizeRole).toDouble();
            thirdSize = m_app->panes()->index(2, 0)
                            .data(PaneManager::SizeRole).toDouble();

            delete m_root;
            m_root = nullptr;
            delete m_engine;
            m_engine = nullptr;
            delete m_app;
            m_app = nullptr;
            m_window = nullptr;
        }

        QVERIFY(startMock({}, true, false));
        auto *mock = this->mock();
        QVERIFY(mock);
        mock->resetReceiptCountersForTest();
        QObject restoreObserver;
        QString locatedA;
        QString locatedB;
        QSignalSpy restoreA(m_app->focusedPane()->pagination(),
                            &PaginationController::targetLocated);
        QVERIFY(restoreA.isValid());
        connect(m_app->focusedPane()->pagination(),
                &PaginationController::targetLocated, &restoreObserver,
                [&](int row, qreal offset, bool) {
            ConversationPane *pane = m_app->panes()->paneForRoom(kGeneral);
            if (!pane || !locatedA.isEmpty() || qAbs(offset - 20) > 0.001)
                return;
            locatedA = pane->timeline()->stableIdAt(row);
        });
        std::unique_ptr<QSignalSpy> restoreB;
        connect(m_app->panes(), &PaneManager::countChanged, &restoreObserver,
                [&] {
            ConversationPane *pane = m_app->panes()->paneForRoom(kDevs);
            if (pane && !restoreB) {
                restoreB = std::make_unique<QSignalSpy>(
                    pane->pagination(), &PaginationController::targetLocated);
                connect(pane->pagination(),
                        &PaginationController::targetLocated, &restoreObserver,
                        [&](int row, qreal offset, bool) {
                    ConversationPane *room =
                        m_app->panes()->paneForRoom(kDevs);
                    if (!room || !locatedB.isEmpty()
                        || qAbs(offset - 40) > 0.001)
                        return;
                    locatedB = room->timeline()->stableIdAt(row);
                });
            }
        });
        QVERIFY(signInMock(1920, false));
        QTRY_COMPARE_WITH_TIMEOUT(m_app->panes()->rowCount(), 3, 5000);
        QCOMPARE(mock->readReceiptsSentForTest(), 0);
        QCOMPARE(mock->fullyReadMarkersForTest(), 0);
        QCOMPARE(m_app->panes()->focusedPaneId(), focusedId);
        QCOMPARE(m_app->currentRoomId(), kGeneral);
        QVERIFY(buildScene(1920));
        QCOMPARE(mock->readReceiptsSentForTest(), 0);
        QCOMPARE(mock->fullyReadMarkersForTest(), 0);
        QCOMPARE(m_app->panes()->focusedPaneId(), focusedId);
        QCOMPARE(m_app->currentRoomId(), kGeneral);
        QQuickItem *focusedSlot = findItem(m_window->contentItem(),
                                           QStringLiteral("paneSlot_")
                                               + focusedId);
        QVERIFY(focusedSlot);
        QTRY_VERIFY_WITH_TIMEOUT(focusedSlot->hasActiveFocus(), 3000);
        QQuickItem *focusedComposer =
            findItem(focusedSlot, QStringLiteral("composerInput"));
        QVERIFY(focusedComposer);
        QTRY_VERIFY_WITH_TIMEOUT(focusedComposer->hasActiveFocus(), 3000);
        QTest::keyClick(m_window, Qt::Key_X);
        ConversationPane *typed =
            m_app->panes()->paneForRoom(kGeneral);
        QVERIFY(typed);
        QTRY_COMPARE_WITH_TIMEOUT(typed->composer()->text(),
                                  QStringLiteral("x"), 3000);
        mock->resetReceiptCountersForTest();
        QTest::qWait(250);
        QCOMPARE(mock->readReceiptsSentForTest(), 0);
        QCOMPARE(mock->fullyReadMarkersForTest(), 0);
        QCOMPARE(m_app->panes()->paneIdAt(0), QStringLiteral("p1"));
        QCOMPARE(m_app->panes()->paneIdAt(1), QStringLiteral("p2"));
        QCOMPARE(m_app->panes()->paneIdAt(2), QStringLiteral("p3"));
        QCOMPARE(m_app->panes()->panes().at(0)->roomId(), kGeneral);
        QCOMPARE(m_app->panes()->panes().at(1)->roomId(), kDevs);
        QCOMPARE(m_app->panes()->panes().at(2)->roomId(), kDm);
        QCOMPARE(m_app->panes()->panes().at(2)->threadRootId(), threadRoot);
        QVERIFY(qAbs(m_app->panes()->index(0, 0)
                         .data(PaneManager::SizeRole).toDouble()
                     - firstSize) < 0.02);
        QVERIFY(qAbs(m_app->panes()->index(1, 0)
                         .data(PaneManager::SizeRole).toDouble()
                     - secondSize) < 0.02);
        QVERIFY(qAbs(m_app->panes()->index(2, 0)
                         .data(PaneManager::SizeRole).toDouble()
                     - thirdSize) < 0.02);

        ConversationPane *a = m_app->panes()->paneForRoom(kGeneral);
        ConversationPane *b = m_app->panes()->paneForRoom(kDevs);
        QVERIFY(a && b);
        QTRY_VERIFY_WITH_TIMEOUT(
            a->pagination()->hasHistoricalScrollAnchor(kGeneral), 3000);
        QTRY_VERIFY_WITH_TIMEOUT(
            b->pagination()->hasHistoricalScrollAnchor(kDevs), 3000);
        QVERIFY(restoreB && restoreB->isValid());
        QTRY_COMPARE_WITH_TIMEOUT(locatedA, eventA, 3000);
        QTRY_COMPARE_WITH_TIMEOUT(locatedB, eventB, 3000);
    }

    void accountSwitchShowsOnlyTheIncomingAccountsPanes()
    {
        m_app = new AppController(AppController::MockBackend, false,
                                  inMemoryKeyring());
        auto *settings = m_app->settings();
        settings->saveSession(kHsOne, kAlice, QStringLiteral("ALICEDEV"),
                              QStringLiteral("alice-token"));
        settings->saveSession(kHsTwo, kBob, QStringLiteral("BOBDEV"),
                              QStringLiteral("bob-token"));
        QVERIFY(signInAccount(kAlice));
        QVERIFY(buildScene());
        m_app->setCurrentRoomId(kGeneral);
        QTRY_COMPARE(m_app->panes()->rowCount(), 1);
        m_app->workspaces()->openInNewPane(kDevs);
        QTRY_COMPARE_WITH_TIMEOUT(m_app->panes()->rowCount(), 2, 3000);
        ConversationPane *a = m_app->panes()->paneForRoom(kGeneral);
        ConversationPane *b = m_app->panes()->paneForRoom(kDevs);
        QVERIFY(a && b);
        a->composer()->setText(QStringLiteral("alice draft"));
        b->composer()->setText(QStringLiteral("alice second draft"));
        QTRY_VERIFY_WITH_TIMEOUT(
            !m_app->settings()->roomDraft(kGeneral).isEmpty(), 2500);
        const PaneSourceRef aliceSource =
            m_app->panes()->captureSource(a->paneId());
        QVERIFY(m_app->panes()->isCurrent(aliceSource));
        QObject *switcher = m_root->findChild<QObject *>(
            QStringLiteral("quickSwitcher"));
        QVERIFY(switcher);
        QVERIFY(switcher->setProperty("replacePaneId", a->paneId()));
        QVERIFY(QMetaObject::invokeMethod(switcher, "open"));
        QTRY_VERIFY(switcher->property("opened").toBool());
        const QString aliceFocusedId = m_app->panes()->focusedPaneId();

        m_app->switchToAccount(kBob);
        QTRY_VERIFY(!switcher->property("opened").toBool());
        QTRY_VERIFY(switcher->property("replacePaneId").toString().isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(!m_app->accountSwitching(), 5000);
        QTRY_COMPARE_WITH_TIMEOUT(m_app->auth()->currentUserId(), kBob, 5000);
        QTest::qWait(100);
        QCOMPARE(m_app->panes()->rowCount(), 1);
        QVERIFY(!m_app->panes()->paneForRoom(kGeneral));
        QVERIFY(!m_app->panes()->paneForRoom(kDevs));
        QVERIFY(m_app->focusedPane()->roomId() != kGeneral);
        QVERIFY(m_app->focusedPane()->roomId() != kDevs);
        QCOMPARE(m_app->currentRoomId(), m_app->focusedPane()->roomId());
        QVERIFY(m_app->focusedPane()->composer()->text().isEmpty());
        QVERIFY(!m_app->panes()->isCurrent(aliceSource));
        QVERIFY(m_app->settings()->roomDraft(kGeneral).isEmpty());
        QVERIFY(m_app->settings()->roomDraft(kDevs).isEmpty());

        m_app->switchToAccount(kAlice);
        QTRY_VERIFY_WITH_TIMEOUT(!m_app->accountSwitching(), 5000);
        QTRY_COMPARE_WITH_TIMEOUT(m_app->auth()->currentUserId(), kAlice, 5000);
        QTRY_COMPARE_WITH_TIMEOUT(m_app->panes()->rowCount(), 2, 5000);
        ConversationPane *restoredA =
            m_app->panes()->paneForRoom(kGeneral);
        QVERIFY(restoredA);
        QVERIFY(m_app->panes()->paneForRoom(kDevs));
        QVERIFY(!m_app->panes()->isCurrent(aliceSource));
        QTRY_COMPARE_WITH_TIMEOUT(restoredA->composer()->text(),
                                  QStringLiteral("alice draft"), 3000);
        QCOMPARE(m_app->panes()->focusedPaneId(), aliceFocusedId);
        QQuickItem *restoredSlot = findItem(m_window->contentItem(),
                                            QStringLiteral("paneSlot_")
                                                + aliceFocusedId);
        QVERIFY(restoredSlot);
        QTRY_VERIFY_WITH_TIMEOUT(restoredSlot->hasActiveFocus(), 3000);
    }

    void responsiveNarrowModeKeepsTheFocusAndTheSavedSizes()
    {
        QVERIFY(startMock());
        m_app->setCurrentRoomId(kGeneral);
        QTRY_COMPARE(m_app->panes()->rowCount(), 1);
        m_app->workspaces()->openInNewPane(kDevs);
        QTRY_COMPARE_WITH_TIMEOUT(m_app->panes()->rowCount(), 2, 3000);
        m_app->workspaces()->openInNewPane(kDm);
        QTRY_COMPARE_WITH_TIMEOUT(m_app->panes()->rowCount(), 3, 3000);
        auto *mock = this->mock();
        QVERIFY(mock);
        QVERIFY(m_app->panes()->focusPane(QStringLiteral("p1")));
        QTRY_COMPARE(m_app->focusedPane()->paneId(), QStringLiteral("p1"));

        m_window->resize(1920, 800);
        QTest::qWait(300);
        QCOMPARE(visiblePaneCount(), 3);
        QCOMPARE(mock->openRoomViews().size(), 3);
        QVERIFY(!visibleItem(QStringLiteral("paneSwitcherButton")));

        const QVariantList sizesBefore = paneSizes();
        QCOMPARE(sizesBefore.size(), 3);
        m_window->resize(640, 360);
        QTest::qWait(350);
        QCOMPARE(visiblePaneCount(), 1);
        QCOMPARE(m_app->panes()->focusedPaneId(), QStringLiteral("p1"));
        QCOMPARE(mock->openRoomViews().size(), 1);
        QVERIFY(mock->openRoomViews().contains(kGeneral));
        QQuickItem *switcher = visibleItem(QStringLiteral("paneSwitcherButton"));
        QVERIFY(switcher);
        QCOMPARE(switcher->property("text").toString(),
                 QStringLiteral("Pane 1 of 3"));
        QAccessibleInterface *iface =
            QAccessible::queryAccessibleInterface(switcher);
        QVERIFY(iface);
        QCOMPARE(iface->role(), QAccessible::Button);
        QVERIFY(iface->text(QAccessible::Name).contains(
            QStringLiteral("General")));

        m_window->resize(1920, 800);
        QTest::qWait(350);
        QCOMPARE(visiblePaneCount(), 3);
        QCOMPARE(mock->openRoomViews().size(), 3);
        compareSizes(paneSizes(), sizesBefore);

        QQmlExpression scale(qmlContext(m_root), nullptr,
                             QStringLiteral("AppTheme.textScale = 1.5"));
        QVERIFY(scale.evaluate().toBool());
        m_app->localization()->setLanguage(QStringLiteral("ar"));
        QTRY_VERIFY(m_app->localization()->rightToLeft());
        m_window->resize(2400, 800);
        QTest::qWait(400);
        QCOMPARE(visiblePaneCount(), 3);
        m_window->resize(640, 360);
        QTest::qWait(400);
        QCOMPARE(visiblePaneCount(), 1);
        QCOMPARE(mock->openRoomViews().size(), 1);
        switcher = visibleItem(QStringLiteral("paneSwitcherButton"));
        QVERIFY(switcher);
        QCOMPARE(switcher->property("text").toString(),
                 QStringLiteral("Pane 1 of 3"));
        compareSizes(paneSizes(), sizesBefore);
        m_window->resize(2400, 800);
        QTest::qWait(400);
        QCOMPARE(visiblePaneCount(), 3);
        compareSizes(paneSizes(), sizesBefore);
    }

    void narrowPaneSwitcherClickSwitchesTheVisiblePane()
    {
        QVERIFY(startMock());
        m_app->setCurrentRoomId(kGeneral);
        QTRY_COMPARE(m_app->panes()->rowCount(), 1);
        m_app->workspaces()->openInNewPane(kDevs);
        QTRY_COMPARE_WITH_TIMEOUT(m_app->panes()->rowCount(), 2, 3000);
        m_app->workspaces()->openInNewPane(kDm);
        QTRY_COMPARE_WITH_TIMEOUT(m_app->panes()->rowCount(), 3, 3000);
        QVERIFY(m_app->panes()->focusPane(QStringLiteral("p1")));

        m_window->resize(640, 360);
        QTest::qWait(350);
        QCOMPARE(visiblePaneCount(), 1);
        QCOMPARE(m_app->panes()->focusedPaneId(), QStringLiteral("p1"));
        QQuickItem *switcher = visibleItem(QStringLiteral("paneSwitcherButton"));
        QVERIFY(switcher);
        QCOMPARE(switcher->property("text").toString(),
                 QStringLiteral("Pane 1 of 3"));

        QVERIFY(switchViaPaneSwitcher(QStringLiteral("p3")));
        QTRY_COMPARE_WITH_TIMEOUT(m_app->panes()->focusedPaneId(),
                                  QStringLiteral("p3"), 3000);
        QCOMPARE(visiblePaneCount(), 1);
        QQuickItem *p3Slot = findItem(m_window->contentItem(),
                                      QStringLiteral("paneSlot_p3"));
        QQuickItem *p1Slot = findItem(m_window->contentItem(),
                                      QStringLiteral("paneSlot_p1"));
        QVERIFY(p3Slot && p1Slot);
        QVERIFY(p3Slot->isVisible());
        QVERIFY(!p1Slot->isVisible());
        switcher = visibleItem(QStringLiteral("paneSwitcherButton"));
        QVERIFY(switcher);
        QCOMPARE(switcher->property("text").toString(),
                 QStringLiteral("Pane 3 of 3"));
        QQuickItem *composer = findItem(p3Slot,
                                        QStringLiteral("composerInput"));
        QVERIFY(composer);
        QTRY_VERIFY_WITH_TIMEOUT(composer->hasActiveFocus(), 3000);

        QVERIFY(switchViaPaneSwitcher(QStringLiteral("p2")));
        QTRY_COMPARE_WITH_TIMEOUT(m_app->panes()->focusedPaneId(),
                                  QStringLiteral("p2"), 3000);
        QCOMPARE(visiblePaneCount(), 1);
        switcher = visibleItem(QStringLiteral("paneSwitcherButton"));
        QVERIFY(switcher);
        QCOMPARE(switcher->property("text").toString(),
                 QStringLiteral("Pane 2 of 3"));
    }

    void threadPaneUsesTheMainPlacementEvenWhenThreadsAreSide()
    {
        QVERIFY(startMock());
        auto *mock = this->mock();
        QVERIFY(mock);
        const QString root = firstThreadRoot(mock, kGeneral);
        QVERIFY(!root.isEmpty());
        m_app->setCurrentRoomId(kGeneral);
        QTRY_COMPARE(m_app->panes()->rowCount(), 1);
        m_app->settings()->setThreadPlacement(
            SettingsManager::kThreadPlacementSide);
        m_app->workspaces()->openInNewPane(kGeneral, root);
        QTRY_COMPARE_WITH_TIMEOUT(m_app->panes()->rowCount(), 2, 3000);
        ConversationPane *threadPane = nullptr;
        for (ConversationPane *pane : m_app->panes()->panes()) {
            if (pane->threadRootId() == root)
                threadPane = pane;
        }
        QVERIFY(threadPane);
        QTRY_COMPARE_WITH_TIMEOUT(threadPane->thread()->state(),
                                  ThreadController::Ready, 3000);
        QCOMPARE(m_app->settings()->threadPlacement(),
                 SettingsManager::kThreadPlacementSide);

        QQuickItem *paneItem = timelineItem(threadPane->paneId());
        QVERIFY(paneItem);
        QTRY_VERIFY_WITH_TIMEOUT(paneItem->property("threadInMainView").toBool(),
                                 3000);
        QQuickItem *panel = findItem(paneItem, QStringLiteral("threadPanel"));
        QVERIFY(panel);
        QTRY_VERIFY_WITH_TIMEOUT(panel->isVisible(), 3000);
        QVERIFY(panel->width() > paneItem->width() * 0.7);
        QTRY_VERIFY_WITH_TIMEOUT(
            !threadPane->readReceipts()->timelineVisible(), 3000);
    }

    void restoresTheSavedThreadPanelInItsRoomPane()
    {
        QVERIFY(startMock({}, true, false));
        const QString root = firstThreadRoot(mock(), kGeneral);
        QVERIFY(!root.isEmpty());
        QVERIFY(m_app->settings()->setWorkspacesJson(
            kMockUser, workspaceJson(QStringLiteral("p1"),
                                     {{ kGeneral, root }, { kDevs, QString() }}, 0)));
        QVERIFY(signInMock());

        ConversationPane *general = m_app->panes()->paneForId(QStringLiteral("p1"));
        ConversationPane *devs = m_app->panes()->paneForId(QStringLiteral("p2"));
        QVERIFY(general && devs);
        QCOMPARE(general->roomId(), kGeneral);
        QVERIFY(general->threadRootId().isEmpty());
        QTRY_COMPARE(general->thread()->state(), ThreadController::Ready);
        QCOMPARE(general->thread()->rootEventId(), root);
        QVERIFY(!devs->thread()->active());
    }

    void aLiveBanKeepsItsReasonAndFocusesThePlaceholder()
    {
        QVERIFY(startMock(workspaceJson(QStringLiteral("p2"),
                                        {{ kGeneral, QString() }, { kDevs, QString() }})));
        auto *client = mock();
        ConversationPane *pane = m_app->panes()->paneForId(QStringLiteral("p2"));
        QVERIFY(client && pane);
        QCOMPARE(m_app->focusedPane(), pane);
        QQuickItem *view = timelineItem(pane->paneId());
        QVERIFY(view);
        QVERIFY(QMetaObject::invokeMethod(view, "focusComposer"));

        client->removeRoomForTest(kDevs);
        Q_EMIT client->roomMembershipLost(kDevs, QStringLiteral("banned"), QString());
        QTRY_COMPARE(pane->unavailableReason(), QStringLiteral("banned"));
        QCOMPARE(m_app->focusedPane(), pane);
        QQuickItem *choose = findItem(view, QStringLiteral("paneUnavailableChoose"));
        QVERIFY(choose);
        QTRY_VERIFY(choose->hasActiveFocus());

        m_app->panes()->refreshAvailability();
        QCOMPARE(pane->unavailableReason(), QStringLiteral("banned"));
        client->addRoomForTest(kDevs);
        QTRY_COMPARE(pane->availability(), int(ConversationPane::Available));
        QVERIFY(pane->unavailableReason().isEmpty());
    }

    void choosingAnotherConversationRetargetsAnUnavailablePane()
    {
        QVERIFY(startMock(workspaceJson(QStringLiteral("p2"),
                                        { { kGeneral, QString() },
                                          { kDevs, QString() } })));
        auto *mock = this->mock();
        QVERIFY(mock);
        mock->setRoomMembershipForTest(kDevs, RoomInfo::Left);
        ConversationPane *left = m_app->panes()->paneForRoom(kDevs);
        QVERIFY(left);
        QTRY_COMPARE_WITH_TIMEOUT(left->availability(),
                                  int(ConversationPane::Unavailable), 3000);
        QQuickItem *choose = visibleItem(QStringLiteral("paneUnavailableChoose"));
        QVERIFY(choose);
        QMetaObject::invokeMethod(choose, "click");
        QObject *switcher = m_root->findChild<QObject *>(
            QStringLiteral("quickSwitcher"));
        QVERIFY(switcher);
        QTRY_VERIFY(switcher->property("opened").toBool());
        QCOMPARE(switcher->property("replacePaneId").toString(),
                 left->paneId());
        QVERIFY(m_app->quickSwitcher()->indexOfRoom(kDm) >= 0);
        const int row = m_app->quickSwitcher()->indexOfRoom(kDm);
        QVERIFY(QMetaObject::invokeMethod(switcher, "selectRow",
                                          Q_ARG(QVariant, row)));
        QTest::keyClick(m_window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(left->roomId(), kDm, 3000);
        QTRY_COMPARE_WITH_TIMEOUT(left->availability(),
                                  int(ConversationPane::Available), 3000);
        QTRY_VERIFY_WITH_TIMEOUT(mock->openRoomViews().contains(kDm), 3000);
    }

    void unavailableRoomShowsAPlaceholderAndRejoinOrRetargetRecovers()
    {
        // The saved workspace names one joined room and one left room.
        QVERIFY(startMock(workspaceJson(QStringLiteral("p1"),
                                        { { kGeneral, QString() },
                                          { kDevs, QString() } }),
                          false, false));
        auto *mock = this->mock();
        QVERIFY(mock);
        QVERIFY(mock->rooms().size() > 0);
        mock->setRoomMembershipForTest(kDevs, RoomInfo::Left);
        mock->setRoomNameForTest(kDevs, kDevs);
        QVERIFY(signInMock());

        ConversationPane *p1 = m_app->panes()->paneForId(QStringLiteral("p1"));
        ConversationPane *p2 = m_app->panes()->paneForId(QStringLiteral("p2"));
        QVERIFY(p1 && p2);
        QCOMPARE(p2->availability(), int(ConversationPane::Loading));
        QCOMPARE(p1->availability(), int(ConversationPane::Loading));
        QCOMPARE(mock->openRoomViews().count(kDevs), 0);
        QCOMPARE(findChildren<QQmlEngine *>(QString(), Qt::FindDirectChildrenOnly)
                     .size(), 1);

        mock->setInitialSyncDoneForTest(true);
        QTRY_COMPARE_WITH_TIMEOUT(p2->availability(),
                                  int(ConversationPane::Unavailable), 3000);
        QCOMPARE(p2->unavailableReason(), QStringLiteral("left"));
        QTRY_COMPARE_WITH_TIMEOUT(p1->availability(),
                                  int(ConversationPane::Available), 3000);
        QCOMPARE(mock->openRoomViews().count(kDevs), 0);
        QTRY_VERIFY_WITH_TIMEOUT(visibleItem(QStringLiteral("paneUnavailable")),
                                 3000);
        QQuickItem *title = visibleItem(QStringLiteral("paneUnavailableTitle"));
        QQuickItem *reason = visibleItem(QStringLiteral("paneUnavailableReason"));
        QVERIFY(title && reason);
        QCOMPARE(title->property("text").toString(),
                 QStringLiteral("This conversation is not available"));
        QCOMPARE(reason->property("text").toString(),
                 QStringLiteral("You left this room."));
        QVERIFY(visibleItem(QStringLiteral("paneUnavailableChoose")));
        QVERIFY(visibleItem(QStringLiteral("paneUnavailableRemove")));
        QQuickItem *placeholder = visibleItem(QStringLiteral("paneUnavailable"));
        QVERIFY(placeholder);
        QVERIFY(placeholder->property("roomName").toString().isEmpty());
        QQuickItem *paneItem = timelineItem(p2->paneId());
        QVERIFY(paneItem);
        QQuickItem *timeline = findItem(paneItem, QStringLiteral("timelineListView"));
        QVERIFY(timeline);
        QVERIFY(!timeline->isVisible());
        QVERIFY(timeline->setProperty("presentationReady", true));
        QCoreApplication::processEvents();
        QVERIFY(!p2->readReceipts()->timelineVisible());

        mock->setRoomMembershipForTest(kDevs, RoomInfo::Joined);
        QTRY_COMPARE_WITH_TIMEOUT(p2->availability(),
                                  int(ConversationPane::Available), 3000);
        QTRY_VERIFY_WITH_TIMEOUT(mock->openRoomViews().contains(kDevs), 3000);
        QTRY_VERIFY_WITH_TIMEOUT(!visibleItem(QStringLiteral("paneUnavailable")),
                                 3000);

        mock->setRoomMembershipForTest(kDevs, RoomInfo::Left);
        QTRY_COMPARE_WITH_TIMEOUT(p2->availability(),
                                  int(ConversationPane::Unavailable), 3000);
        QQuickItem *remove = visibleItem(QStringLiteral("paneUnavailableRemove"));
        QVERIFY(remove);
        QMetaObject::invokeMethod(remove, "click");
        QTRY_COMPARE_WITH_TIMEOUT(m_app->panes()->rowCount(), 1, 3000);
        QVERIFY(!m_app->panes()->paneForRoom(kDevs));
        QTRY_COMPARE_WITH_TIMEOUT(mock->openRoomViews().count(kDevs), 0, 3000);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QCoreApplication::processEvents();
    }

    void roomSwitchDefersTimelineReloadUntilAfterTheFrame()
    {
        QVERIFY(startMock());
        m_app->registerMainWindow(m_window);
        const QString target =
            m_app->currentRoomId() == kGeneral ? kDevs : kGeneral;
        m_app->setCurrentRoomId(target);
        ConversationPane *pane = m_app->focusedPane();
        QVERIFY(pane);
        QCOMPARE(pane->roomId(), target);
        QCOMPARE(pane->timeline()->roomId(), target);
        QVERIFY(pane->timeline()->pendingReload());
        QCOMPARE(pane->timeline()->rowCount(), 0);
        QTRY_VERIFY_WITH_TIMEOUT(pane->timeline()->rowCount() > 0
                                     && !pane->timeline()->pendingReload(),
                                 3000);
    }

    void settingsCloseDefersTimelineReloadUntilAfterTheFrame()
    {
        QVERIFY(startMock());
        const QString target =
            m_app->currentRoomId() == kGeneral ? kDevs : kGeneral;
        m_app->setCurrentRoomId(target);
        ConversationPane *pane = m_app->focusedPane();
        QVERIFY(pane);
        QTRY_VERIFY_WITH_TIMEOUT(pane->timeline()->rowCount() > 0, 3000);
        m_app->registerMainWindow(m_window);
        m_app->showSettings();
        QVERIFY(!pane->isVisible());
        QTRY_COMPARE(pane->timeline()->rowCount(), 0);
        QVERIFY(m_app->showMain());
        QVERIFY(pane->isVisible());
        QCOMPARE(pane->timeline()->roomId(), target);
        QVERIFY(pane->timeline()->pendingReload());
        QCOMPARE(pane->timeline()->rowCount(), 0);
        QTRY_VERIFY_WITH_TIMEOUT(pane->timeline()->rowCount() > 0
                                     && !pane->timeline()->pendingReload(),
                                 3000);
    }

private:
    MockMatrixClient *mock() const
    {
        return m_app ? m_app->findChild<MockMatrixClient *>() : nullptr;
    }

    bool buildScene(int width = 1280)
    {
        if (m_engine || m_root || m_window)
            return false;
        m_engine = new QQmlEngine(this);
        m_engine->rootContext()->setContextProperty(QStringLiteral("app"),
                                                    m_app);
        QQmlComponent component(m_engine);
        component.setData(QByteArray(kScene),
                          QUrl(QStringLiteral("workspaceintegration.qml")));
        m_root = component.createWithInitialProperties({
            {QStringLiteral("width"), width}
        });
        if (!m_root) {
            qWarning() << component.errorString();
            return false;
        }
        m_window = qobject_cast<QQuickWindow *>(m_root);
        if (!m_window || !QTest::qWaitForWindowExposed(m_window))
            return false;
        QTest::qWait(150);
        return true;
    }

    bool startMock(const QByteArray &workspace = {}, bool initialSyncDone = true,
                   bool autoSignIn = true, bool buildSceneAfter = true)
    {
        m_app = new AppController(AppController::MockBackend, false,
                                  inMemoryKeyring());
        m_app->setAnchorPersistenceForTest(true);
        auto *client = mock();
        if (!client)
            return false;
        client->setInitialSyncDoneForTest(initialSyncDone);
        if (!m_app->settings()->hasSavedAccount(kMockUser)) {
            m_app->settings()->saveSession(QStringLiteral("https://mock.local"),
                                           kMockUser,
                                           QStringLiteral("MOCKDEV"),
                                           QStringLiteral("test-token"));
        }
        if (!workspace.isEmpty()
            && !m_app->settings()->setWorkspacesJson(kMockUser, workspace))
            return false;
        return autoSignIn ? signInMock(1280, buildSceneAfter) : true;
    }

    bool signInMock(int width = 1280, bool buildAfter = true)
    {
        QSignalSpy spy(m_app->auth(), &AuthManager::loginSucceeded);
        m_app->auth()->login(QStringLiteral("https://mock.local"),
                             QStringLiteral("alice"),
                             QStringLiteral("unused"));
        if (!spy.wait(5000))
            return false;
        if (buildAfter && !m_engine && !buildScene(width))
            return false;
        return true;
    }

    bool signInAccount(const QString &userId)
    {
        m_app->switchToAccount(userId);
        return QTest::qWaitFor([this, userId] {
            return !m_app->accountSwitching()
                && m_app->auth()->currentUserId() == userId;
        }, 5000);
    }

    QObject *openedPaneSwitcherMenu() const
    {
        auto menus = m_root->findChildren<QObject *>(
            QStringLiteral("paneSwitcherMenu"));
        menus += m_window->findChildren<QObject *>(
            QStringLiteral("paneSwitcherMenu"));
        qInfo() << "pane switcher menus found:" << menus.size();
        for (QObject *menu : menus) {
            qInfo() << "menu opened=" << menu->property("opened").toBool()
                    << "visible=" << menu->property("visible").toBool()
                    << "count=" << menu->property("count").toInt();
            if (menu->property("opened").toBool())
                return menu;
        }
        return nullptr;
    }

    QQuickItem *visibleSwitcherRow(const QString &paneId) const
    {
        return visibleItem(QStringLiteral("paneSwitcherItem_") + paneId);
    }

    bool switchViaPaneSwitcher(const QString &paneId)
    {
        QQuickItem *switcher = visibleItem(QStringLiteral("paneSwitcherButton"));
        if (!switcher) {
            qInfo() << "switcher button not found";
            return false;
        }
        qInfo() << "switcher button" << switcher->width() << switcher->height()
                << switcher->mapToScene(QPointF(0, 0));
        if (!testsupport::clickWhenSettled(m_window, switcher)) {
            qInfo() << "switcher button click never settled";
            return false;
        }
        QQuickItem *row = nullptr;
        for (int i = 0; i < 60 && !row; ++i) {
            QTest::qWait(50);
            row = visibleSwitcherRow(paneId);
        }
        if (!row) {
            qInfo() << "no visible switcher row after mouse click on the button,"
                       " invoking click()";
            QMetaObject::invokeMethod(switcher, "click");
            for (int i = 0; i < 60 && !row; ++i) {
                QTest::qWait(50);
                row = visibleSwitcherRow(paneId);
            }
        }
        if (!row) {
            qInfo() << "switcher row never became visible; opened menu:"
                    << openedPaneSwitcherMenu();
            return false;
        }
        QObject *menu = row->property("menu").value<QObject *>();
        qInfo() << "switcher row" << row->objectName() << row->width()
                << row->height() << row->mapToScene(QPointF(0, 0))
                << "menu=" << menu;
        if (!testsupport::clickWhenSettled(m_window, row)) {
            qInfo() << "switcher row click never settled";
            return false;
        }
        if (menu
            && !QTest::qWaitFor(
                   [menu] { return !menu->property("opened").toBool(); },
                   1500)) {
            qInfo() << "switcher menu still opened after row click, clicking again";
            if (!testsupport::clickWhenSettled(m_window, row))
                return false;
        }
        if (!menu)
            return m_app->panes()->focusedPaneId() == paneId;
        const bool closed = QTest::qWaitFor(
            [menu] { return !menu->property("opened").toBool(); }, 3000);
        if (!closed)
            qInfo() << "switcher menu never closed";
        return closed;
    }

    static QQuickItem *findItem(QQuickItem *parent, const QString &name)
    {
        if (!parent)
            return nullptr;
        if (parent->objectName() == name)
            return parent;
        for (QQuickItem *child : parent->childItems()) {
            if (QQuickItem *hit = findItem(child, name))
                return hit;
        }
        return nullptr;
    }

    QQuickItem *visibleItem(const QString &name) const
    {
        return m_window ? findVisible(m_window->contentItem(), name) : nullptr;
    }

    static QQuickItem *findVisible(QQuickItem *parent, const QString &name)
    {
        if (!parent || !parent->isVisible())
            return nullptr;
        if (parent->objectName() == name)
            return parent;
        for (QQuickItem *child : parent->childItems()) {
            if (QQuickItem *hit = findVisible(child, name))
                return hit;
        }
        return nullptr;
    }

    static void collectPaneSlots(QQuickItem *parent, QList<QQuickItem *> &out)
    {
        if (!parent)
            return;
        if (parent->objectName().startsWith(QStringLiteral("paneSlot_")))
            out.append(parent);
        for (QQuickItem *child : parent->childItems())
            collectPaneSlots(child, out);
    }

    int visiblePaneCount() const
    {
        QList<QQuickItem *> paneSlots;
        QQuickItem *row = m_window->contentItem();
        collectPaneSlots(row, paneSlots);
        int count = 0;
        for (QQuickItem *slot : paneSlots) {
            if (slot->isVisible() && slot->width() > 0)
                ++count;
        }
        return count;
    }

    QQuickItem *timelineItem(const QString &paneId) const
    {
        QQuickItem *slot = findItem(m_window->contentItem(),
                                    QStringLiteral("paneSlot_") + paneId);
        return slot ? slot->property("timeline").value<QQuickItem *>() : nullptr;
    }

    QVariantList paneSizes()
    {
        QVariant sizes;
        QMetaObject::invokeMethod(findItem(m_window->contentItem(),
                                           QStringLiteral("workspacePanes")),
                                  "paneSizes", Q_RETURN_ARG(QVariant, sizes));
        if (sizes.metaType().id() == qMetaTypeId<QJSValue>())
            return sizes.value<QJSValue>().toVariant().toList();
        return sizes.toList();
    }

    static void compareSizes(const QVariantList &a, const QVariantList &e)
    {
        QCOMPARE(a.size(), e.size());
        for (int i = 0; i < a.size(); ++i)
            QVERIFY(qAbs(a.at(i).toDouble() - e.at(i).toDouble()) < 0.001);
    }

    QTemporaryDir m_configHome;
    QTemporaryDir m_dataHome;
    AppController *m_app = nullptr;
    QQmlEngine *m_engine = nullptr;
    QObject *m_root = nullptr;
    QQuickWindow *m_window = nullptr;
};

int main(int argc, char *argv[])
{
    QGuiApplication app(argc, argv);
    WorkspaceIntegrationTest test;
    return QTest::qExec(&test, argc, argv);
}

#include "WorkspaceIntegrationTest.moc"
