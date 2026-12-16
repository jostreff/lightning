#include <QtTest/QtTest>

#include <QColor>
#include <QGuiApplication>
#include <QJSValue>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>

#include <cstdio>
#include <memory>

#include "app/AppController.h"
#include "app/ConversationPane.h"
#include "app/PaneManager.h"
#include "app/SettingsManager.h"
#include "app/WorkspaceController.h"
#include "app/WorkPermits.h"
#include "matrix/MockMatrixClient.h"
#include "models/AttachmentQueueModel.h"
#include "models/MediaHistoryModel.h"
#include "models/MessageComposer.h"
#include "storage/InMemorySecretStore.h"

namespace {

const QString kGeneral = QStringLiteral("!general:mock.local");
const QString kDevs = QStringLiteral("!devs:mock.local");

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

QList<QVariant> asList(const QVariant &value)
{
    if (value.metaType().id() == qMetaTypeId<QJSValue>())
        return value.value<QJSValue>().toVariant().toList();
    return value.toList();
}

bool hasAction(const QVariant &actions, const QString &id)
{
    const QList<QVariant> rows = asList(actions);
    for (const QVariant &row : rows) {
        if (row.toMap().value(QStringLiteral("id")).toString() == id)
            return true;
    }
    return false;
}

class MediaHistoryClient final : public MockMatrixClient
{
public:
    bool supportsMediaHistory() const override { return true; }
    quint64 requestMediaHistoryPage(const QString &roomId, int, bool,
                                    quint64) override
    {
        const quint64 op = ++nextOp;
        QTimer::singleShot(0, this, [this, op, roomId] {
            QVariantList rows;
            for (int i = 0; i < 12; ++i) {
                const QString id = QStringLiteral("$e%1").arg(i);
                rows.append(QVariantMap{
                    {QStringLiteral("eventId"), id},
                    {QStringLiteral("kind"), QStringLiteral("image")},
                    {QStringLiteral("sender"),
                     QStringLiteral("@alice:mock.local")},
                    {QStringLiteral("timestampMs"),
                     qint64(1700000000000LL + i * 1000)},
                    {QStringLiteral("body"), QStringLiteral("img") + id},
                    {QStringLiteral("filename"),
                     QStringLiteral("img") + id + QStringLiteral(".png")},
                    {QStringLiteral("mimetype"),
                     QStringLiteral("image/png")},
                    {QStringLiteral("size"), qint64(1000 + i)},
                    {QStringLiteral("mxc"),
                     QStringLiteral("mxc://mock.local/") + id.mid(1)},
                    {QStringLiteral("mediaKey"), id},
                    {QStringLiteral("width"), 100},
                    {QStringLiteral("height"), 100},
                });
            }
            Q_EMIT mediaHistoryPage(op, roomId, rows, rows.size(),
                                    rows.size(), 0, true, false);
        });
        return op;
    }
    quint64 nextOp = 700;
};

}

class WorkspacePanesQmlTest : public QObject
{
    Q_OBJECT

private:
    AppController *m_controller = nullptr;
    QQmlEngine *m_engine = nullptr;
    QObject *m_root = nullptr;
    QQuickWindow *m_window = nullptr;
    std::unique_ptr<MediaHistoryClient> m_mediaHistoryClient;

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

    static void collectItems(QQuickItem *parent, const QString &name,
                             QList<QQuickItem *> &out)
    {
        if (!parent)
            return;
        if (parent->objectName() == name)
            out.append(parent);
        for (QQuickItem *child : parent->childItems())
            collectItems(child, name, out);
    }

    static QString className(QObject *object)
    {
        return object ? QString::fromLatin1(object->metaObject()->className())
                      : QString();
    }

    static QQuickItem *findMessageDelegate(QQuickItem *parent)
    {
        if (!parent)
            return nullptr;
        if (className(parent).contains(QStringLiteral("MessageDelegate"))
                && parent->isVisible()
                && !parent->property("actionKey").toString().isEmpty())
            return parent;
        for (QQuickItem *child : parent->childItems()) {
            if (QQuickItem *hit = findMessageDelegate(child))
                return hit;
        }
        return nullptr;
    }

    static QQuickItem *findPinnedFlickable(QQuickItem *parent)
    {
        if (!parent)
            return nullptr;
        if (parent->metaObject()->indexOfProperty("pinnedActionsKey") >= 0)
            return parent;
        for (QQuickItem *child : parent->childItems()) {
            if (QQuickItem *hit = findPinnedFlickable(child))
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

    static QRectF sceneRect(QQuickItem *item)
    {
        if (!item)
            return {};
        return item->mapRectToScene(
            QRectF(0, 0, item->width(), item->height()));
    }

    QList<QQuickItem *> paneSlots() const
    {
        QList<QQuickItem *> out;
        QQuickItem *row = findItem(m_window->contentItem(),
                                   QStringLiteral("workspacePanes"));
        collectPaneSlots(row, out);
        return out;
    }

    QQuickItem *paneSlot(const QString &paneId) const
    {
        return findItem(m_window->contentItem(),
                        QStringLiteral("paneSlot_") + paneId);
    }

    QQuickItem *timelineForPane(const QString &paneId) const
    {
        QQuickItem *slot = paneSlot(paneId);
        return slot ? slot->property("timeline").value<QQuickItem *>()
                    : nullptr;
    }

    QObject *accountMenu()
    {
        return m_root->findChild<QObject *>(QStringLiteral("testAccountMenu"));
    }

    void openAccountMenu()
    {
        QObject *menu = accountMenu();
        QVERIFY(menu);
        QMetaObject::invokeMethod(menu, "open");
        QTRY_VERIFY(menu->property("opened").toBool());
        QTest::qWait(100);
    }

    void clickRow(const QString &name)
    {
        QObject *row = m_root->findChild<QObject *>(name);
        QVERIFY2(row, qPrintable(name));
        QMetaObject::invokeMethod(row, "click");
        QTest::qWait(120);
    }

    QObject *openPaneOverflowMenu(const QString &paneId)
    {
        QQuickItem *timeline = timelineForPane(paneId);
        if (!timeline)
            return nullptr;
        QObject *menu = timeline->findChild<QObject *>(
            QStringLiteral("roomHeaderOverflowMenu"));
        if (!menu)
            return nullptr;
        QMetaObject::invokeMethod(menu, "open");
        for (int i = 0; i < 40 && !menu->property("opened").toBool(); ++i)
            QTest::qWait(50);
        if (!menu->property("opened").toBool())
            return nullptr;
        QTest::qWait(80);
        return menu;
    }

    QString workspaceName(const QString &id) const
    {
        const QVariantList rows = m_controller->workspaces()->workspaces();
        for (const QVariant &row : rows) {
            const QVariantMap map = row.toMap();
            if (map.value(QStringLiteral("id")).toString() == id)
                return map.value(QStringLiteral("name")).toString();
        }
        return {};
    }

    void openTwoPanes()
    {
        m_controller->workspaces()->openInNewPane(kDevs, QString());
        QTRY_COMPARE(m_controller->panes()->rowCount(), 2);
        QTest::qWait(200);
    }

    static void typeText(QQuickWindow *window, const QString &text)
    {
        for (const QChar ch : text)
            QTest::keyClick(window, ch.unicode());
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        QCoreApplication::setOrganizationName(
            QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("workspace-panes-qml-test"));
    }

    void init()
    {
        QSettings settings;
        settings.clear();
        settings.sync();

        m_controller = new AppController(
            AppController::MockBackend, false, [](QObject *parent) {
                return std::make_unique<InMemorySecretStore>(parent);
            });
        const QString account = QStringLiteral("@alice:mock.local");
        QVERIFY(m_controller->settings()->saveSession(
            QStringLiteral("https://mock.local"), account,
            QStringLiteral("ALICEDEVICE"), QStringLiteral("alice-fixture-token")));
        m_controller->switchToAccount(account);
        QTRY_VERIFY(!m_controller->accountSwitching());
        QTRY_VERIFY(m_controller->loggedIn());
        QCOMPARE(m_controller->accounts()->activeUserId(), account);
        m_engine = new QQmlEngine(this);
        m_engine->rootContext()->setContextProperty(QStringLiteral("app"),
                                                    m_controller);
        QQmlComponent component(m_engine);
        component.setData(QByteArray(kScene),
                          QUrl(QStringLiteral("workspacepanes.qml")));
        m_root = component.create();
        QVERIFY2(m_root, qPrintable(component.errorString()));
        m_window = qobject_cast<QQuickWindow *>(m_root);
        QVERIFY(m_window);
        QVERIFY(QTest::qWaitForWindowExposed(m_window));
        m_controller->setCurrentRoomId(kGeneral);
        QTest::qWait(250);
    }

    void cleanup()
    {
        delete m_root;
        m_root = nullptr;
        m_window = nullptr;
        m_mediaHistoryClient.reset();
        delete m_engine;
        m_engine = nullptr;
        delete m_controller;
        m_controller = nullptr;
    }

    void onePaneLooksLikeToday()
    {
        QCOMPARE(m_controller->panes()->rowCount(), 1);
        QCOMPARE(paneSlots().size(), 1);
        QQuickItem *pane = findItem(m_window->contentItem(),
                                    QStringLiteral("timelinePane"));
        QVERIFY(pane);
        QCOMPARE(pane->parentItem()->objectName(),
                 QStringLiteral("paneSlot_p1"));

        auto *rail = findItem(m_window->contentItem(),
                              QStringLiteral("spacesRail"));
        auto *rooms = findItem(m_window->contentItem(),
                               QStringLiteral("roomsPanel"));
        QVERIFY(rail && rooms);
        const QRectF railRect = sceneRect(rail);
        const QRectF roomsRect = sceneRect(rooms);
        const QRectF paneRect = sceneRect(pane);
        QCOMPARE(qRound(railRect.width()),
                 qMax(m_controller->settings()->spacesRailWidth(),
                      rail->property("minRailWidth").toInt()));
        QCOMPARE(qRound(roomsRect.width()),
                 m_controller->settings()->roomListWidth());
        QCOMPARE(qRound(railRect.x()), 0);
        QCOMPARE(qRound(roomsRect.x()), qRound(railRect.right()) + 1);
        const qreal baseX = roomsRect.right() + 1;
        QCOMPARE(qRound(paneRect.x()), qRound(baseX));
        QCOMPARE(qRound(paneRect.width()), m_window->width() - qRound(baseX));
        qInfo() << "one-pane timeline x/width" << paneRect.x() << paneRect.width();

        QList<QQuickItem *> rings;
        collectItems(m_window->contentItem(), QStringLiteral("paneFocusRing"),
                     rings);
        QCOMPARE(rings.size(), 1);
        QVERIFY(!rings.first()->isVisible());

        QObject *menu = openPaneOverflowMenu(QStringLiteral("p1"));
        QVERIFY(menu);
        QObject *close = menu->findChild<QObject *>(
            QStringLiteral("overflowClosePane"));
        QObject *left = menu->findChild<QObject *>(
            QStringLiteral("overflowMovePaneLeft"));
        QObject *right = menu->findChild<QObject *>(
            QStringLiteral("overflowMovePaneRight"));
        QVERIFY(close && left && right);
        QVERIFY(!close->property("visible").toBool());
        QVERIFY(!left->property("visible").toBool());
        QVERIFY(!right->property("visible").toBool());
    }

    void openInNewPaneShowsTwoPanesWithTheirOwnRooms()
    {
        openTwoPanes();
        QCOMPARE(paneSlots().size(), 2);
        ConversationPane *p1 = m_controller->panes()->paneForId(
            QStringLiteral("p1"));
        ConversationPane *p2 = m_controller->panes()->paneForId(
            QStringLiteral("p2"));
        QVERIFY(p1 && p2);
        QCOMPARE(p1->roomId(), kGeneral);
        QCOMPARE(p2->roomId(), kDevs);
        QVERIFY(p1->roomId() != p2->roomId());
        QCOMPARE(m_controller->focusedPane(), p2);
        QQuickItem *focused = timelineForPane(p2->paneId());
        QVERIFY(focused);
        QCOMPARE(focused->objectName(), QStringLiteral("timelinePane"));
        QVERIFY(timelineForPane(p1->paneId())->objectName().isEmpty());
    }

    void clickingAMessageActionInAnUnfocusedPaneFocusesItAndStillRunsTheAction()
    {
        openTwoPanes();
        ConversationPane *p1 = m_controller->panes()->paneForId(
            QStringLiteral("p1"));
        ConversationPane *p2 = m_controller->panes()->paneForId(
            QStringLiteral("p2"));
        QVERIFY(p1 && p2);
        m_controller->panes()->focusPane(p1->paneId());
        QTRY_COMPARE(m_controller->focusedPane(), p1);

        QQuickItem *pane2 = timelineForPane(p2->paneId());
        QVERIFY(pane2);
        QQuickItem *flick = findPinnedFlickable(pane2);
        QVERIFY2(flick, "pane 2 timeline view not found");

        QQuickItem *reply = nullptr;
        QQuickItem *delegate = findMessageDelegate(pane2);
        QTRY_VERIFY_WITH_TIMEOUT((delegate = findMessageDelegate(pane2)),
                                 4000);
        QVERIFY(delegate);
        flick->setProperty("pinnedActionsKey",
                           delegate->property("actionKey").toString());
        QTRY_VERIFY_WITH_TIMEOUT(
            (reply = delegate->findChild<QQuickItem *>(
                 QStringLiteral("messageReplyButton"))) && reply->isVisible(),
            4000);
        QVERIFY(reply->isEnabled());

        const QPointF sceneCentre = reply->mapToScene(
            QPointF(reply->width() / 2, reply->height() / 2));
        QTest::mouseClick(m_window, Qt::LeftButton, Qt::NoModifier,
                          sceneCentre.toPoint());
        QTest::qWait(150);

        QCOMPARE(m_controller->focusedPane(), p2);
        QVERIFY2(!p2->composer()->replyingToEventId().isEmpty(),
                 "the reply action did not run in the unfocused pane");
        QVERIFY(p1->composer()->replyingToEventId().isEmpty());
    }

    void typingGoesToTheFocusedPane()
    {
        openTwoPanes();
        ConversationPane *p1 = m_controller->panes()->paneForId(
            QStringLiteral("p1"));
        ConversationPane *p2 = m_controller->panes()->paneForId(
            QStringLiteral("p2"));
        QVERIFY(p1 && p2);

        QQuickItem *pane2 = timelineForPane(p2->paneId());
        QVERIFY(pane2);
        QQuickItem *input = findItem(pane2, QStringLiteral("composerInput"));
        QVERIFY2(input, "pane 2 composer input not found");
        input->forceActiveFocus(Qt::MouseFocusReason);
        QTest::qWait(120);

        QCOMPARE(m_controller->focusedPane(), p2);
        QCOMPARE(m_controller->composer(), p2->composer());
        QVERIFY(m_controller->composer() != p1->composer());
    }

    void resizeIsSavedOnRelease()
    {
        openTwoPanes();
        QQuickItem *handle = findItem(m_window->contentItem(),
                                      QStringLiteral("paneSplitHandle"));
        QVERIFY(handle);

        QVariant sizesBefore;
        QMetaObject::invokeMethod(findItem(m_window->contentItem(),
                                           QStringLiteral("workspacePanes")),
                                  "paneSizes", Q_RETURN_ARG(QVariant, sizesBefore));
        const QList<QVariant> before = asList(sizesBefore);
        QCOMPARE(before.size(), 2);

        const QPointF centre = handle->mapToScene(
            QPointF(handle->width() / 2, handle->height() / 2));
        const QPoint start = centre.toPoint();
        QTest::mousePress(m_window, Qt::LeftButton, Qt::NoModifier, start);
        for (int step = 1; step <= 4; ++step) {
            QTest::mouseMove(m_window, start + QPoint(step * 30, 0));
            QTest::qWait(30);
        }
        QTest::mouseRelease(m_window, Qt::LeftButton, Qt::NoModifier,
                            start + QPoint(120, 0));
        QTest::qWait(250);

        QVariant sizesAfter;
        QMetaObject::invokeMethod(findItem(m_window->contentItem(),
                                           QStringLiteral("workspacePanes")),
                                  "paneSizes", Q_RETURN_ARG(QVariant, sizesAfter));
        const QList<QVariant> after = asList(sizesAfter);
        QCOMPARE(after.size(), 2);
        const double first = after.at(0).toDouble();
        const double second = after.at(1).toDouble();
        QVERIFY2(qAbs(first + second - 1.0) < 0.001,
                 qPrintable(QStringLiteral("sizes do not sum to 1: %1 + %2")
                                .arg(first).arg(second)));
        QVERIFY2(first > before.at(0).toDouble() + 0.02,
                 qPrintable(QStringLiteral("resize not saved: %1 -> %2")
                                .arg(before.at(0).toDouble()).arg(first)));
    }

    void moveLeftRightSwapsUnderRtl()
    {
        m_controller->localization()->setLanguage(QStringLiteral("ar"));
        QTRY_VERIFY(m_controller->localization()->rightToLeft());
        QTest::qWait(150);
        openTwoPanes();

        ConversationPane *p1 = m_controller->panes()->paneForId(
            QStringLiteral("p1"));
        QVERIFY(p1);
        m_controller->panes()->focusPane(p1->paneId());
        QTRY_COMPARE(m_controller->focusedPane(), p1);

        QQuickItem *pane1 = timelineForPane(p1->paneId());
        QQuickItem *pane2 = timelineForPane(QStringLiteral("p2"));
        QVERIFY(pane1 && pane2);
        const QRectF workspaceRect = sceneRect(findItem(
            m_window->contentItem(), QStringLiteral("workspacePanes")));
        QCOMPARE(qRound(workspaceRect.x()), 0);
        auto *rail = findItem(m_window->contentItem(),
                              QStringLiteral("spacesRail"));
        auto *rooms = findItem(m_window->contentItem(),
                               QStringLiteral("roomsPanel"));
        QVERIFY(rail && rooms);
        QCOMPARE(qRound(workspaceRect.right()), qRound(sceneRect(rooms).x()) - 1);
        QCOMPARE(qRound(sceneRect(rooms).right()), qRound(sceneRect(rail).x()) - 1);
        QCOMPARE(qRound(sceneRect(rail).right()), m_window->width());
        const QRectF before1 = sceneRect(pane1);
        const QRectF before2 = sceneRect(pane2);
        QVERIFY2(before1.x() > before2.x(),
                 "pane 1 is not on the right under RTL");
        QCOMPARE(qRound(before2.x()), 0);
        QCOMPARE(qRound(before1.right()), qRound(workspaceRect.right()));

        QObject *menu = openPaneOverflowMenu(p1->paneId());
        QVERIFY(menu);
        QObject *left = menu->findChild<QObject *>(
            QStringLiteral("overflowMovePaneLeft"));
        QVERIFY(left);
        QVERIFY2(left->property("enabled").toBool(),
                 "Move pane left is disabled at the visual end under RTL");
        QMetaObject::invokeMethod(left, "click");
        QTest::qWait(150);

        QCOMPARE(m_controller->panes()->paneIdAt(0), QStringLiteral("p2"));
        QCOMPARE(m_controller->panes()->paneIdAt(1), QStringLiteral("p1"));

        pane1 = timelineForPane(QStringLiteral("p1"));
        pane2 = timelineForPane(QStringLiteral("p2"));
        QVERIFY(pane1 && pane2);
        const QRectF after1 = sceneRect(pane1);
        const QRectF after2 = sceneRect(pane2);
        QVERIFY2(after1.x() < after2.x(),
                 "the moved pane did not take the left visual slot under RTL");
        QCOMPARE(qRound(after1.x()), 0);
        QCOMPARE(qRound(after2.right()), qRound(workspaceRect.right()));
    }

    void closePaneRemovesItAndFocusesTheNeighbour()
    {
        openTwoPanes();
        ConversationPane *p2 = m_controller->panes()->paneForId(
            QStringLiteral("p2"));
        QVERIFY(p2);
        QCOMPARE(m_controller->focusedPane(), p2);

        QObject *menu = openPaneOverflowMenu(p2->paneId());
        QVERIFY(menu);
        QObject *close = menu->findChild<QObject *>(
            QStringLiteral("overflowClosePane"));
        QVERIFY(close);
        QMetaObject::invokeMethod(close, "click");
        QTest::qWait(200);

        QCOMPARE(m_controller->panes()->rowCount(), 1);
        QCOMPARE(paneSlots().size(), 1);
        QCOMPARE(m_controller->panes()->focusedPaneId(), QStringLiteral("p1"));
        QCOMPARE(m_controller->focusedPane()->roomId(), kGeneral);
    }

    void f6CyclesThroughPanes()
    {
        openTwoPanes();
        ConversationPane *p1 = m_controller->panes()->paneForId(
            QStringLiteral("p1"));
        ConversationPane *p2 = m_controller->panes()->paneForId(
            QStringLiteral("p2"));
        QVERIFY(p1 && p2);

        QQuickItem *pane1 = timelineForPane(p1->paneId());
        QVERIFY(pane1);
        QQuickItem *input = findItem(pane1, QStringLiteral("composerInput"));
        QVERIFY(input);
        input->forceActiveFocus(Qt::MouseFocusReason);
        QTRY_COMPARE(m_controller->focusedPane(), p1);

        QTest::keyClick(m_window, Qt::Key_F6);
        QTRY_COMPARE(m_controller->focusedPane(), p2);
    }

    void typingGoesToThePaneSelectedByTheShortcut()
    {
        openTwoPanes();
        ConversationPane *p1 = m_controller->panes()->paneForId(
            QStringLiteral("p1"));
        ConversationPane *p2 = m_controller->panes()->paneForId(
            QStringLiteral("p2"));
        QVERIFY(p1 && p2);

        QQuickItem *pane1 = timelineForPane(p1->paneId());
        QVERIFY(pane1);
        QQuickItem *input1 = findItem(pane1, QStringLiteral("composerInput"));
        QVERIFY(input1);
        input1->forceActiveFocus(Qt::MouseFocusReason);
        QTRY_COMPARE(m_controller->focusedPane(), p1);

        typeText(m_window, QStringLiteral("a"));
        QTRY_COMPARE(p1->composer()->text(), QStringLiteral("a"));

        QQuickItem *pane2 = timelineForPane(p2->paneId());
        QVERIFY(pane2);
        QQuickItem *input2 = findItem(pane2, QStringLiteral("composerInput"));
        QVERIFY(input2);

        QTest::keyClick(m_window, Qt::Key_F6, Qt::ControlModifier);
        QTRY_COMPARE(m_controller->focusedPane(), p2);
        QTRY_VERIFY(input2->hasActiveFocus());
        typeText(m_window, QStringLiteral("b"));
        QTRY_COMPARE(p2->composer()->text(), QStringLiteral("b"));
        QCOMPARE(p1->composer()->text(), QStringLiteral("a"));

        QTest::keyClick(m_window, Qt::Key_F6,
                        Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_COMPARE(m_controller->focusedPane(), p1);
        QTRY_VERIFY(input1->hasActiveFocus());
        typeText(m_window, QStringLiteral("c"));
        QTRY_COMPARE(p1->composer()->text(), QStringLiteral("ac"));
        QCOMPARE(p2->composer()->text(), QStringLiteral("b"));
    }

    void narrowWidthRendersOnlyTheFocusedPaneAndRestoresOnWidening()
    {
        m_controller->workspaces()->openInNewPane(kDevs, QString());
        QTRY_COMPARE(m_controller->panes()->rowCount(), 2);
        QTest::qWait(150);
        m_controller->workspaces()->openInNewPane(
            QStringLiteral("!dm-bob:mock.local"), QString());
        QTRY_COMPARE(m_controller->panes()->rowCount(), 3);
        QTest::qWait(250);

        QQuickItem *row = findItem(m_window->contentItem(),
                                   QStringLiteral("workspacePanes"));
        QVERIFY(row);
        QVERIFY(row->property("narrowPanes").toBool());
        QStringList visiblePaneIds;
        for (QQuickItem *slot : paneSlots()) {
            if (slot->isVisible())
                visiblePaneIds.append(
                    slot->property("paneId").toString());
        }
        QCOMPARE(visiblePaneIds,
                 QStringList{m_controller->panes()->focusedPaneId()});
        QCOMPARE(visiblePaneIds.size(), 1);

        QVariant sizes;
        QMetaObject::invokeMethod(row, "paneSizes",
                                  Q_RETURN_ARG(QVariant, sizes));
        const QList<QVariant> before = asList(sizes);
        QCOMPARE(before.size(), 3);

        m_window->resize(1600, 800);
        QTest::qWait(300);
        QVERIFY(!row->property("narrowPanes").toBool());
        visiblePaneIds.clear();
        QRectF unionRect;
        for (QQuickItem *slot : paneSlots()) {
            if (!slot->isVisible())
                continue;
            visiblePaneIds.append(slot->property("paneId").toString());
            const QRectF r = sceneRect(slot);
            unionRect = unionRect.isNull() ? r : unionRect.united(r);
            QVERIFY(r.width() > 0);
        }
        QCOMPARE(visiblePaneIds.size(), 3);
        QVERIFY2(qAbs(unionRect.width()
                      - sceneRect(row).width()) < 2.0,
                 "the three restored panes do not fill the pane area");

        QMetaObject::invokeMethod(row, "paneSizes",
                                  Q_RETURN_ARG(QVariant, sizes));
        const QList<QVariant> after = asList(sizes);
        QCOMPARE(after.size(), before.size());
        for (int i = 0; i < after.size(); ++i)
            QVERIFY(qAbs(after.at(i).toDouble() - before.at(i).toDouble())
                    < 0.0001);

        m_window->resize(1280, 800);
        QTest::qWait(250);
        QVERIFY(row->property("narrowPanes").toBool());
    }

    void paneSlotStaysInsideItsSplitAt150PercentText()
    {
        auto *theme = m_engine->singletonInstance<QObject *>(
            QStringLiteral("MatrixClient"), QStringLiteral("AppTheme"));
        QVERIFY(theme);
        QVERIFY(theme->setProperty("textScale", 1.5));
        QTest::qWait(150);

        m_window->resize(640, 800);
        QTest::qWait(250);
        QQuickItem *delegate = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT(
            (delegate = findMessageDelegate(m_window->contentItem())), 4000);

        QQuickItem *row = findItem(m_window->contentItem(),
                                   QStringLiteral("workspacePanes"));
        QVERIFY(row);
        QCOMPARE(paneSlots().size(), 1);
        QQuickItem *slot = paneSlots().first();
        QVERIFY(slot->isVisible());
        const QRectF workspaceRect = sceneRect(row);
        const QRectF slotRect = sceneRect(slot);
        const qreal delegateWidth = delegate->width();
        theme->setProperty("textScale", 1.0);

        QVERIFY2(slotRect.width() > 0
                     && slotRect.width() <= workspaceRect.width() + 1,
                 qPrintable(QStringLiteral("pane slot %1 wider than its split %2")
                                .arg(slotRect.width()).arg(workspaceRect.width())));
        QVERIFY2(slotRect.left() >= workspaceRect.left() - 1
                     && slotRect.right() <= workspaceRect.right() + 1,
                 qPrintable(QStringLiteral("pane slot [%1,%2] outside its split [%3,%4]")
                                .arg(slotRect.left()).arg(slotRect.right())
                                .arg(workspaceRect.left()).arg(workspaceRect.right())));
        QVERIFY2(delegateWidth > 0 && delegateWidth <= workspaceRect.width() + 1,
                 qPrintable(QStringLiteral("delegate %1 wider than its pane %2")
                                .arg(delegateWidth).arg(workspaceRect.width())));
        QVERIFY2(slotRect.right() <= m_window->width() + 1,
                 qPrintable(QStringLiteral("pane slot right %1 past the %2px window")
                                .arg(slotRect.right()).arg(m_window->width())));
    }

    void accountMenuListsWorkspacesAndSwitches()
    {
        QCOMPARE(int(m_controller->workspaces()->workspaces().size()), 1);
        const QString second =
            m_controller->workspaces()->createWorkspace(QStringLiteral("Ops"));
        QVERIFY(!second.isEmpty());
        QTest::qWait(100);
        QCOMPARE(m_controller->workspaces()->activeWorkspaceId(), second);
        m_controller->setCurrentRoomId(kDevs);
        QTest::qWait(150);
        QCOMPARE(m_controller->panes()->paneForId(QStringLiteral("p1"))->roomId(),
                 kDevs);

        openAccountMenu();
        auto *list = m_root->findChild<QQuickItem *>(
            QStringLiteral("accountWorkspaceList"));
        QVERIFY(list);
        QQuickItem *row1 = findItem(list, QStringLiteral("accountWorkspaceRow_w1"));
        QQuickItem *row2 = findItem(list,
            QStringLiteral("accountWorkspaceRow_") + second);
        QVERIFY(row1 && row2);
        QVERIFY(!row1->property("checked").toBool());
        QVERIFY(row2->property("checked").toBool());

        QVERIFY(QMetaObject::invokeMethod(row1, "triggered"));
        QTest::qWait(200);
        QCOMPARE(m_controller->workspaces()->activeWorkspaceId(),
                 QStringLiteral("w1"));
        QCOMPARE(m_controller->panes()->paneForId(QStringLiteral("p1"))->roomId(),
                 kGeneral);
    }

    void workspaceCheckSitsInLeadingSlotAndLabelsAlign()
    {
        const QString opsId = m_controller->workspaces()->createWorkspace(
            QStringLiteral("Ops"));
        QVERIFY(!opsId.isEmpty());
        const QString longName(64, QLatin1Char('a'));
        const QString longId =
            m_controller->workspaces()->createWorkspace(longName);
        QVERIFY(!longId.isEmpty());
        QTest::qWait(150);
        QCOMPARE(m_controller->workspaces()->activeWorkspaceId(), longId);
        QCOMPARE(workspaceName(longId), longName);

        openAccountMenu();

        QQuickItem *list = m_root->findChild<QQuickItem *>(
            QStringLiteral("accountWorkspaceList"));
        QVERIFY(list);
        QQuickItem *rowDefault =
            findItem(list, QStringLiteral("accountWorkspaceRow_w1"));
        QQuickItem *rowOps = findItem(
            list, QStringLiteral("accountWorkspaceRow_") + opsId);
        QQuickItem *rowLong = findItem(
            list, QStringLiteral("accountWorkspaceRow_") + longId);
        QVERIFY(rowDefault && rowOps && rowLong);
        QQuickItem *actionNew = m_root->findChild<QQuickItem *>(
            QStringLiteral("accountWorkspaceNew"));
        QQuickItem *actionRename = m_root->findChild<QQuickItem *>(
            QStringLiteral("accountWorkspaceRename"));
        QVERIFY(actionNew && actionRename);

        const auto labelOf = [](QQuickItem *row) {
            return findItem(row, QStringLiteral("menuItemLabel"));
        };
        const auto iconOf = [](QQuickItem *row) {
            return findItem(row, QStringLiteral("menuItemIcon"));
        };
        QQuickItem *actionLabel = labelOf(actionNew);
        QQuickItem *actionIcon = iconOf(actionNew);
        QVERIFY(actionLabel && actionIcon);
        QTRY_VERIFY(labelOf(rowLong) && labelOf(rowLong)->width() > 0);
        QTRY_COMPARE(qRound(sceneRect(labelOf(rowLong)).x()),
                     qRound(sceneRect(actionLabel).x()));
        QTRY_VERIFY(iconOf(rowLong) && iconOf(rowLong)->width() > 0);
        QVERIFY(iconOf(rowLong) && iconOf(rowOps) && iconOf(rowDefault));
        QVERIFY(!rowLong->property("indicator").value<QObject *>());
        QVERIFY(rowLong->property("checked").toBool());
        QVERIFY(!rowOps->property("checked").toBool());
        QVERIFY(!rowDefault->property("checked").toBool());
        QCOMPARE(iconOf(rowLong)->property("name").toString(),
                 QStringLiteral("check"));
        QCOMPARE(iconOf(rowOps)->property("name").toString(), QString());
        QCOMPARE(iconOf(rowDefault)->property("name").toString(), QString());
        QVERIFY(!iconOf(rowLong)->property("text").toString().isEmpty());
        QVERIFY(iconOf(rowOps)->property("text").toString().isEmpty());
        QVERIFY(iconOf(rowDefault)->property("text").toString().isEmpty());

        QQuickItem *longLabel = labelOf(rowLong);
        QCOMPARE(longLabel->property("text").toString(), longName);
        QVERIFY(longLabel->property("truncated").toBool());
        QVERIFY2(sceneRect(longLabel).right()
                     <= sceneRect(rowLong).right() + 1,
                 "the long workspace name runs past its row");

        auto *theme = m_engine->singletonInstance<QObject *>(
            QStringLiteral("MatrixClient"), QStringLiteral("AppTheme"));
        QVERIFY2(theme, "no AppTheme singleton: themes cannot be checked");
        QList<QColor> canvases;
        for (const int mode : { 1, 11 }) {
            theme->setProperty("mode", mode);
            QCOMPARE(theme->property("effectiveTheme").toInt(), mode);
            QCOMPARE(theme->property("dark").toBool(), mode == 11);
            canvases.append(theme->property("stormCanvas").value<QColor>());
            QTest::qWait(150);

            QCOMPARE(qRound(sceneRect(labelOf(actionRename)).x()),
                     qRound(sceneRect(actionLabel).x()));
            for (QQuickItem *row : { rowDefault, rowOps, rowLong }) {
                QQuickItem *label = labelOf(row);
                QQuickItem *icon = iconOf(row);
                QVERIFY2(label && icon, qPrintable(row->objectName()));
                QCOMPARE(qRound(sceneRect(label).x()),
                         qRound(sceneRect(actionLabel).x()));
                QVERIFY(icon->isVisible());
                QCOMPARE(qRound(sceneRect(icon).x()), qRound(sceneRect(actionIcon).x()));
                QCOMPARE(qRound(icon->width()), qRound(actionIcon->width()));
                QVERIFY(icon->width() > 0 && label->width() > 0);
                const QRectF iconRect = sceneRect(icon);
                const QRectF labelRect = sceneRect(label);
                QVERIFY2(!iconRect.intersects(labelRect),
                         qPrintable(QStringLiteral("%1: leading slot %2 "
                                                   "overlaps label %3")
                                        .arg(row->objectName())
                                        .arg(iconRect.x())
                                        .arg(labelRect.x())));
                QVERIFY2(iconRect.right() < labelRect.left(),
                         "the leading slot is not left of the label");
            }
            QVERIFY(longLabel->property("truncated").toBool());
        }
        QCOMPARE(int(canvases.size()), 2);
        QVERIFY2(canvases.at(0) != canvases.at(1),
                 "both theme modes drew the same canvas colour");
    }

    void accountMenuKeepsTwelveWorkspacesReachableOnAShortWindow()
    {
        QString lastWorkspaceId;
        while (int(m_controller->workspaces()->workspaces().size()) < 12) {
            lastWorkspaceId =
                m_controller->workspaces()->createWorkspace(
                    QStringLiteral("Workspace"));
            QVERIFY(!lastWorkspaceId.isEmpty());
            QTest::qWait(20);
        }
        QCOMPARE(int(m_controller->workspaces()->workspaces().size()), 12);

        m_window->resize(1280, 650);
        QTest::qWait(200);
        openAccountMenu();

        QQuickItem *list = m_root->findChild<QQuickItem *>(
            QStringLiteral("accountWorkspaceList"));
        QVERIFY(list);
        QVERIFY(list->isVisible());
        QCOMPARE(list->property("count").toInt(), 12);
        const QString rowName = QStringLiteral("accountWorkspaceRow_") + lastWorkspaceId;
        QTRY_VERIFY(findItem(list, rowName));
        QQuickItem *lastRow = findItem(list, rowName);
        QVERIFY(lastRow);
        const int rowH = qRound(lastRow->height());
        QVERIFY(rowH > 0);
        QVERIFY2(list->height() <= 3 * rowH + 1,
                 "the workspace list is not capped to its viewport");
        QVERIFY2(list->height() < 12 * rowH,
                 "twelve workspace rows all claim layout height");

        QCOMPARE(list->property("currentIndex").toInt(), 11);
        list->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(list->hasActiveFocus());
        QTest::keyClick(m_window, Qt::Key_Home);
        QTRY_COMPARE(list->property("currentIndex").toInt(), 0);
        QTest::keyClick(m_window, Qt::Key_Down);
        QTRY_COMPARE(list->property("currentIndex").toInt(), 1);
        QTest::keyClick(m_window, Qt::Key_End);
        QTRY_COMPARE(list->property("currentIndex").toInt(), 11);

        QTRY_VERIFY(findItem(list, rowName) && findItem(list, rowName)->isVisible());
        lastRow = findItem(list, rowName);
        const QRectF rowRect = lastRow->mapRectToItem(
            list, QRectF(0, 0, lastRow->width(), lastRow->height()));
        const QRectF listRect(0, 0, list->width(), list->height());
        QVERIFY2(rowRect.top() >= -1 && rowRect.bottom() <= listRect.bottom() + 1,
                 "the selected last workspace row is outside the viewport");

        const QRectF windowRect(0, 0, m_window->width(), m_window->height());
        for (const char *name : { "accountWorkspaceNew",
                                  "accountWorkspaceRename",
                                  "accountWorkspaceDuplicate",
                                  "accountWorkspaceDelete",
                                  "accountFooterAdd", "accountFooterSettings",
                                  "accountFooterSignOut" }) {
            QQuickItem *item = m_root->findChild<QQuickItem *>(
                QLatin1String(name));
            QVERIFY2(item, name);
            QVERIFY2(item->isVisible(), name);
            const QRectF r = sceneRect(item);
            QVERIFY2(windowRect.adjusted(-1, -1, 1, 1).contains(r),
                     qPrintable(QStringLiteral("%1 is outside the window at %2")
                                    .arg(QLatin1String(name))
                                    .arg(r.y())));
        }
    }

    void renameDialogClampsTo64AndEscapeCancels()
    {
        openAccountMenu();
        clickRow(QStringLiteral("accountWorkspaceRename"));
        QObject *dialog = accountMenu()->findChild<QObject *>(
            QStringLiteral("workspaceNameDialog"));
        QVERIFY(dialog);
        QTRY_VERIFY(dialog->property("opened").toBool());
        QQuickItem *field = dialog->findChild<QQuickItem *>(
            QStringLiteral("workspaceNameField"));
        QVERIFY(field);
        QCOMPARE(field->property("maximumLength").toInt(), 64);

        field->setProperty("text", QString());
        field->forceActiveFocus(Qt::MouseFocusReason);
        typeText(m_window, QString(80, QLatin1Char('a')));
        QCOMPARE(int(field->property("text").toString().size()), 64);

        QTest::keyClick(m_window, Qt::Key_Escape);
        QTRY_VERIFY(!dialog->property("opened").toBool());
        QCOMPARE(workspaceName(QStringLiteral("w1")), QStringLiteral("Default"));

        QMetaObject::invokeMethod(dialog, "openFor",
                                  Q_ARG(QVariant, QStringLiteral("w1")),
                                  Q_ARG(QVariant, QStringLiteral("Default")));
        QTRY_VERIFY(dialog->property("opened").toBool());
        field->setProperty("text", QStringLiteral("Renamed"));
        field->forceActiveFocus(Qt::MouseFocusReason);
        QTest::keyClick(m_window, Qt::Key_Return);
        QTRY_VERIFY(!dialog->property("opened").toBool());
        QTRY_COMPARE(workspaceName(QStringLiteral("w1")),
                     QStringLiteral("Renamed"));
    }

    void deleteIsDisabledForTheLastWorkspace()
    {
        QCOMPARE(int(m_controller->workspaces()->workspaces().size()), 1);
        openAccountMenu();
        QObject *remove = m_root->findChild<QObject *>(
            QStringLiteral("accountWorkspaceDelete"));
        QVERIFY(remove);
        QVERIFY(!remove->property("enabled").toBool());
    }

    void paletteHasWorkspaceAndPaneActions()
    {
        QObject *switcher = m_root->findChild<QObject *>(
            QStringLiteral("quickSwitcher"));
        QVERIFY(switcher);
        QVariant actions = switcher->property("commandActions");
        for (const char *id : { "workspace-new", "workspace-rename",
                                "workspace-duplicate", "workspace-delete",
                                "pane-open" }) {
            QVERIFY2(hasAction(actions, QString::fromLatin1(id)), id);
        }
        QVERIFY(!hasAction(actions, QStringLiteral("pane-close")));
        QVERIFY(!hasAction(actions, QStringLiteral("pane-focus-next")));
        QVERIFY(!hasAction(actions, QStringLiteral("pane-focus-prev")));

        const QString second =
            m_controller->workspaces()->createWorkspace(QStringLiteral("Ops"));
        QVERIFY(!second.isEmpty());
        QTest::qWait(120);
        actions = switcher->property("commandActions");
        QVERIFY(hasAction(actions, QStringLiteral("switch-workspace-w1")));
        QVERIFY(m_controller->workspaces()->switchWorkspace(QStringLiteral("w1")));
        QTRY_VERIFY(hasAction(switcher->property("commandActions"),
                             QStringLiteral("switch-workspace-") + second));

        openTwoPanes();
        actions = switcher->property("commandActions");
        QVERIFY(hasAction(actions, QStringLiteral("pane-close")));
        QVERIFY(hasAction(actions, QStringLiteral("pane-focus-next")));
        QVERIFY(hasAction(actions, QStringLiteral("pane-focus-prev")));
    }

    void aSecondPaneAttachmentPreparationIsPermitGatedAfterCreation()
    {
        openTwoPanes();
        ConversationPane *second = nullptr;
        for (ConversationPane *pane : m_controller->panes()->panes()) {
            if (pane && pane != m_controller->primaryPane())
                second = pane;
        }
        QVERIFY(second != nullptr);

        const auto permits = m_controller->workPermitsForTest();
        QVERIFY(permits != nullptr);
        permits->setOptionalLimit(0);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("payload.bin"));
        {
            QFile file(path);
            QVERIFY(file.open(QIODevice::WriteOnly));
            const QByteArray payload(16 * 1024 * 1024 + 1, 'x');
            QCOMPARE(file.write(payload), qint64(payload.size()));
        }
        AttachmentQueueModel *queue = second->composer()->attachments();
        QVERIFY(queue != nullptr);
        QVERIFY(queue->addFile(QUrl::fromLocalFile(path)).isEmpty());
        QCOMPARE(queue->rowCount(), 1);
        QTest::qWait(500);
        QVERIFY(queue->entries().at(0).artifactPending);
        QVERIFY(queue->entries().at(0).mime.isEmpty());

        permits->setOptionalLimit(1);
        QTRY_VERIFY_WITH_TIMEOUT(!queue->entries().at(0).artifactPending, 10000);
    }

    void tabFromTheMediaSearchReachesTheGridInTheRealPane()
    {
        m_mediaHistoryClient = std::make_unique<MediaHistoryClient>();
        auto *history = qobject_cast<MediaHistoryModel *>(
            m_controller->mediaHistory());
        QVERIFY(history);
        history->setClient(m_mediaHistoryClient.get());

        QQuickItem *pane = findItem(m_window->contentItem(),
                                    QStringLiteral("timelinePane"));
        QVERIFY(pane);
        QVERIFY(pane->setProperty("infoOpen", true));
        QQuickItem *panel = findItem(m_window->contentItem(),
                                     QStringLiteral("roomInfoPanel"));
        QVERIFY(panel);
        QVERIFY(QMetaObject::invokeMethod(panel, "openForRoom",
                                          Q_ARG(QVariant, kGeneral)));
        QCoreApplication::processEvents();
        QVERIFY(panel->setProperty("section", QStringLiteral("media")));
        QTRY_VERIFY_WITH_TIMEOUT(
            history->property("shownCount").toInt() >= 12, 4000);

        auto *search = panel->findChild<QQuickItem *>(
            QStringLiteral("mediaBrowserSearch"));
        QVERIFY(search);
        QQuickItem *grid = nullptr;
        {
            QList<QQuickItem *> stack{panel};
            while (!stack.isEmpty() && !grid) {
                QQuickItem *item = stack.takeLast();
                for (QQuickItem *child : item->childItems()) {
                    if (child->metaObject()->indexOfProperty(
                            "cellWidth") >= 0 && child->isVisible())
                        grid = child;
                    stack.append(child);
                }
            }
        }
        QVERIFY(grid);

        const QPointF centre = search->mapToItem(
            m_window->contentItem(), search->boundingRect().center());
        QTest::mouseClick(m_window, Qt::LeftButton, Qt::NoModifier,
                          centre.toPoint());
        QVERIFY(QTest::qWaitFor(
            [&] { return search->hasActiveFocus(); }, 2000));

        int reachedAt = -1;
        QString chain;
        for (int tab = 1; tab <= 25; ++tab) {
            QTest::keyClick(m_window, Qt::Key_Tab);
            QCoreApplication::processEvents();
            QQuickItem *focused = m_window->activeFocusItem();
            chain += QStringLiteral(" %1:%2/%3")
                         .arg(tab)
                         .arg(focused ? focused->metaObject()->className()
                                      : QStringLiteral("null"),
                              focused ? focused->objectName()
                                      : QString());
            if (grid->hasActiveFocus()) {
                reachedAt = tab;
                break;
            }
        }
        std::fprintf(stderr, "TABCHAIN reachedAt=%d chain:%s\n", reachedAt,
                     qPrintable(chain));
        QVERIFY2(reachedAt > 0,
                 qPrintable(QStringLiteral(
                     "Tab from the media search field never reached the "
                     "grid; focus chain:%1")
                                .arg(chain)));

        QTRY_VERIFY_WITH_TIMEOUT(
            grid->property("currentItem").value<QQuickItem *>() != nullptr,
            4000);
        const int atStart = grid->property("currentIndex").toInt();
        QVERIFY(atStart >= 0);
        QTest::keyClick(m_window, Qt::Key_Right);
        QTRY_COMPARE(grid->property("currentIndex").toInt(), atStart + 1);
        const int beforeDown = grid->property("currentIndex").toInt();
        QTest::keyClick(m_window, Qt::Key_Down);
        QTRY_VERIFY(grid->property("currentIndex").toInt() > beforeDown);

        auto *current = grid->property("currentItem").value<QQuickItem *>();
        QVERIFY(current);
        QQuickItem *ring = nullptr;
        {
            QList<QQuickItem *> stack{current};
            while (!stack.isEmpty() && !ring) {
                QQuickItem *item = stack.takeLast();
                for (QQuickItem *child : item->childItems()) {
                    if (child->objectName() == QStringLiteral("focusRing"))
                        ring = child;
                    stack.append(child);
                }
            }
        }
        QVERIFY(ring);
        QTRY_VERIFY(ring->isVisible());

        QSignalSpy opened(panel,
                          SIGNAL(openImagesRequested(QVariant, int)));
        QVERIFY(opened.isValid());
        const int atKey = grid->property("currentIndex").toInt();
        QTest::keyClick(m_window, Qt::Key_Return);
        QTRY_VERIFY_WITH_TIMEOUT(opened.count() >= 1, 4000);
        QCOMPARE(opened.at(0).at(1).toInt(), atKey);
        // The viewer opened by Return takes focus; closing it returns
        // focus to the grid, where Space must activate the same tile.
        QTest::keyClick(m_window, Qt::Key_Escape);
        QTRY_VERIFY(grid->hasActiveFocus());
        QTest::keyClick(m_window, Qt::Key_Space);
        QTRY_VERIFY_WITH_TIMEOUT(opened.count() >= 2, 4000);
        QCOMPARE(opened.at(1).at(1).toInt(), atKey);
    }

private:
    QTemporaryDir m_configHome;
};

int main(int argc, char *argv[])
{
    QGuiApplication app(argc, argv);
    WorkspacePanesQmlTest test;
    return QTest::qExec(&test, argc, argv);
}

#include "WorkspacePanesQmlTest.moc"
