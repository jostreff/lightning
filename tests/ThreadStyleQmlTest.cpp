#include <QtTest/QtTest>
#include <QClipboard>
#include <QGuiApplication>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlExpression>
#include <QQuickItem>
#include <QQuickWindow>
#include <QDateTime>
#include <QElapsedTimer>
#include <QFile>
#include <QFont>
#include <QScopeGuard>
#include <QTemporaryDir>

#include "app/AppController.h"
#include "app/SettingsManager.h"
#include "app/ShortcutRegistry.h"
#include "auth/AuthManager.h"
#include "matrix/MockMatrixClient.h"
#include "models/MessageComposer.h"
#include "models/RoomListModel.h"
#include "models/TimelineModel.h"
#include "threads/ThreadController.h"
#include "support/SettledClick.h"

// The Thread style setting (Settings > Appearance) in the real mock shell:
//  * Inline (Nheko-like): thread replies interleave in the room timeline with
//    a thread tag; a tag opens the thread's own session (main view by
//    default, or the side panel); the header switch hides every thread reply;
//    a timeline narrowed through the model sends into the thread through the
//    thread send path.
//  * Thread panel (Element-like, the default): the panel's composer gets the
//    room composer's `:shortcode` completion, double-click to reply, and the
//    message-selection / composer.focus shortcuts.
//
// Only properties and QML-visible API are used, never a C++ symbol this
// change adds, so the same file builds against the tree before it and fails
// there (the regression proof).
class ThreadStyleQmlTest : public QObject
{
    Q_OBJECT

    QTemporaryDir m_home;
    AppController *m_controller = nullptr;
    QQmlEngine *m_engine = nullptr;
    QQuickWindow *m_window = nullptr;

    static constexpr auto kDevRoom = "!dev:lightning.example";

    static void collectItems(QQuickItem *root, const QString &name,
                             QList<QQuickItem *> &out)
    {
        if (root->objectName() == name)
            out.append(root);
        for (QQuickItem *child : root->childItems())
            collectItems(child, name, out);
    }

    QList<QQuickItem *> itemsNamed(const QString &name,
                                   QQuickItem *under = nullptr) const
    {
        QList<QQuickItem *> out;
        collectItems(under ? under : m_window->contentItem(), name, out);
        return out;
    }

    QQuickItem *item(const char *name) const
    {
        const auto found = itemsNamed(QString::fromLatin1(name));
        return found.isEmpty() ? nullptr : found.first();
    }

    QObject *objectNamed(const QString &name) const
    {
        if (auto *panel = item("threadPanel")) {
            if (auto *object = panel->findChild<QObject *>(name))
                return object;
        }
        const auto objects = m_window->findChildren<QObject *>();
        for (QObject *o : objects)
            if (o->objectName() == name)
                return o;
        // Popups are parented to the overlay; search the engine's objects too.
        const auto all = m_engine->findChildren<QObject *>();
        for (QObject *o : all)
            if (o->objectName() == name)
                return o;
        return nullptr;
    }

    MockMatrixClient *mock() const
    {
        return m_controller->findChild<MockMatrixClient *>();
    }

    TimelineModel *timeline() const { return m_controller->timeline(); }

    void setThreadStyle(int style)
    {
        QVERIFY(m_controller->settings()->setProperty("threadStyle", style));
        QTRY_COMPARE(timeline()->property("threadRepliesInline").toBool(),
                     style == 1);
    }

    void openDevRoom()
    {
        m_controller->openRoom(QString::fromLatin1(kDevRoom));
        QTRY_COMPARE(m_controller->currentRoomId(), QString::fromLatin1(kDevRoom));
        QTRY_VERIFY(timeline()->realEventCount() > 2);
        QTest::qWait(200);
    }

    QString threadRoot() const
    {
        for (const TimelineEvent &e : timeline()->events())
            if (e.isThreadRoot)
                return e.eventId;
        return {};
    }

    QStringList repliesIn(const QString &root) const
    {
        QStringList out;
        for (const TimelineEvent &e : timeline()->events())
            if (e.threadRootId == root)
                out.append(e.eventId);
        return out;
    }

    QString plainMessage(const QString &bodyPrefix) const
    {
        for (const TimelineEvent &e : timeline()->events())
            if (e.body.startsWith(bodyPrefix))
                return e.eventId;
        return {};
    }

    QQuickItem *rowFor(const QString &eventId) const
    {
        auto *view = item("timelineListView");
        if (!view)
            return nullptr;
        QVariant row, value;
        QMetaObject::invokeMethod(view, "releasePendingRows");
        if (!QMetaObject::invokeMethod(view, "viewRowForStableId",
                Q_RETURN_ARG(QVariant, row), Q_ARG(QVariant, QVariant(eventId))))
            return nullptr;
        if (!QMetaObject::invokeMethod(view, "itemAtViewRow",
                Q_RETURN_ARG(QVariant, value), Q_ARG(QVariant, row)))
            return nullptr;
        return qobject_cast<QQuickItem *>(value.value<QObject *>());
    }

    qreal rowHeight(const QString &eventId) const
    {
        QQuickItem *row = rowFor(eventId);
        return row ? row->height() : -1;
    }

    QQuickItem *tagOn(const QString &eventId) const
    {
        QQuickItem *row = rowFor(eventId);
        if (!row)
            return nullptr;
        const auto tags = itemsNamed(QStringLiteral("threadTag"), row);
        return tags.isEmpty() ? nullptr : tags.first();
    }

    void click(QQuickItem *target)
    {
        QVERIFY(target);
        QVERIFY(target->isVisible());
        QVERIFY(target->isEnabled());
        const QPointF centre =
            target->mapToScene(QPointF(target->width() / 2, target->height() / 2));
        QVERIFY(QRectF(0, 0, m_window->width(), m_window->height()).contains(centre));
        QTest::mouseClick(m_window, Qt::LeftButton, {}, centre.toPoint());
    }

    void clickHeaderAction(const char *buttonName, const char *overflowName,
                           const char *menuName, const char *rowName)
    {
        QQuickItem *button = item(buttonName);
        QVERIFY(button);
        if (button->isVisible()) {
            click(button);
            return;
        }
        QQuickItem *overflow = item(overflowName);
        QVERIFY(overflow);
        QTRY_VERIFY(overflow->isVisible());
        QObject *menu = objectNamed(QString::fromLatin1(menuName));
        QVERIFY(menu);
        click(overflow);
        QTRY_VERIFY(menu->property("opened").toBool());
        auto *row = menu->findChild<QQuickItem *>(QString::fromLatin1(rowName));
        QVERIFY(row);
        QTRY_VERIFY(row->isVisible());
        click(row);
        QTRY_VERIFY(!menu->property("opened").toBool());
    }

    void clickThreadTag(const QString &eventId)
    {
        QQuickItem *view = item("timelineListView");
        QVERIFY(view);
        QTRY_VERIFY(view->property("presentationReady").toBool());
        QTRY_VERIFY(rowFor(eventId));
        QVariant row;
        QVERIFY(QMetaObject::invokeMethod(view, "viewRowForStableId",
                    Q_RETURN_ARG(QVariant, row), Q_ARG(QVariant, QVariant(eventId))));
        QVERIFY(row.toInt() >= 0);
        QVERIFY(QMetaObject::invokeMethod(view, "ensureMessageVisible",
                    Q_ARG(QVariant, row)));
        const auto tagInViewport = [&] {
            QQuickItem *tag = tagOn(eventId);
            return tag && tag->isVisible()
                && view->contains(view->mapFromItem(
                    tag, QPointF(tag->width() / 2, tag->height() / 2)));
        };
        QTRY_VERIFY(tagInViewport());
        click(tagOn(eventId));
    }

    void openThreadPanel(QString *rootOut)
    {
        openDevRoom();
        const QString root = threadRoot();
        QVERIFY(!root.isEmpty());
        m_controller->thread()->openThread(QString::fromLatin1(kDevRoom), root);
        QTRY_VERIFY(m_controller->thread()->active());
        QTRY_VERIFY(m_controller->thread()->model()->rowCount() > 2);
        QTest::qWait(300);
        *rootOut = root;
    }

    void type(const QString &text)
    {
        for (const QChar c : text)
            QTest::keyClick(m_window, c.toLatin1());
    }

    struct BigRoom {
        QString root;
        QStringList replies;
        QString anchor;
    };

    // Long enough to scroll, with one tagged thread; the anchor is a reply at
    // the top of the viewport, so the thread root is a different row.
    BigRoom openScrolledThreadRoom(int *anchorRowOut = nullptr)
    {
        BigRoom out;
        prepareScrolledThreadRoom(&out, anchorRowOut);
        return out;
    }

    void prepareScrolledThreadRoom(BigRoom *outPtr, int *anchorRowOut)
    {
        BigRoom &out = *outPtr;
        setThreadStyle(1);
        openDevRoom();
        const QString room = QString::fromLatin1(kDevRoom);
        const QDateTime base = QDateTime::currentDateTimeUtc().addSecs(-40000);
        QList<TimelineEvent> events;
        for (int i = 0; i < 120; ++i) {
            TimelineEvent e;
            e.eventId = QStringLiteral("$big%1").arg(i);
            e.itemId = QStringLiteral("uid-big%1").arg(i);
            e.roomId = room;
            e.sender = QStringLiteral("@alice:mock.local");
            e.senderDisplayName = QStringLiteral("Alice");
            e.body = QStringLiteral("big room row %1").arg(i);
            e.timestamp = base.addSecs(i * 20);
            events.append(e);
        }
        out.root = events.at(80).eventId;
        events[80].isThreadRoot = true;
        events[80].threadReplyCount = 3;
        events[80].threadLatestPreview = QStringLiteral("thread reply 3");
        for (int r = 1; r <= 3; ++r) {
            events[80 + r].threadRootId = out.root;
            events[80 + r].body = QStringLiteral("thread reply %1").arg(r);
            out.replies.append(events.at(80 + r).eventId);
        }
        out.anchor = out.replies.first();
        mock()->resetTimelineForTest(room, events, 0);
        QTRY_VERIFY(timeline()->realEventCount() > 100);
        auto *view = item("timelineListView");
        QVERIFY(view);
        QTRY_VERIFY(view->property("presentationReady").toBool());
        QTRY_VERIFY(rowFor(out.anchor) != nullptr);
        QVariant row;
        QVERIFY(QMetaObject::invokeMethod(
            view, "viewRowForStableId", Q_RETURN_ARG(QVariant, row),
            Q_ARG(QVariant, QVariant(out.anchor))));
        QVERIFY(row.toInt() > 0);
        QVERIFY(QMetaObject::invokeMethod(view, "noteReaderTookControl"));
        QVERIFY(view->setProperty("stickToBottom", false));
        QVERIFY(QMetaObject::invokeMethod(view, "positionViewAtViewRow",
                                          Q_ARG(QVariant, row),
                                          Q_ARG(QVariant, false)));
        QTest::qWait(50);
        QVERIFY(!view->property("stickToBottom").toBool());
        if (anchorRowOut)
            *anchorRowOut = row.toInt();
    }

    QVariantList roomAnchor() const
    {
        auto *view = item("timelineListView");
        if (!view)
            return {};
        QQmlExpression probe(
            qmlContext(view), view,
            QStringLiteral("(function(){ updateVisibleRowRange();"
                           " var r = viewRowAtPhysicalTop();"
                           " var it = itemAtViewRow(r);"
                           " return [eventIdAtViewRow(r),"
                           "         it ? contentY - anchorPositionForItem(it) : 0];"
                           " })()"));
        const QVariantList out = probe.evaluate().toList();
        return probe.hasError() ? QVariantList{} : out;
    }

    void openThreadForRoom(const QString &root)
    {
        QVERIFY(QMetaObject::invokeMethod(
            m_controller, "showThread",
            Q_ARG(QString, QString::fromLatin1(kDevRoom)),
            Q_ARG(QString, root)));
        QTRY_VERIFY(m_controller->thread()->active());
        QCOMPARE(m_controller->thread()->rootEventId(), root);
        QQuickItem *roomColumn = item("roomColumn");
        QVERIFY(roomColumn);
        QTRY_VERIFY(!roomColumn->isVisible());
        QTest::qWait(100);
    }

    void moveRoomToRow(const QString &eventId)
    {
        auto *view = item("timelineListView");
        QVERIFY(view);
        QQmlExpression move(
            qmlContext(view), view,
            QStringLiteral("(function(id){ var r = viewRowForStableId(id);"
                           " var it = itemAtViewRow(r);"
                           " if (!it) return false;"
                           " viewAnchorId = ''; viewAnchorOffset = 0;"
                           " var y = anchorPositionForItem(it) - height"
                           " + topMargin;"
                           " var lo = wheelMinY(); var hi = wheelMaxY();"
                           " setPositionY(y < lo ? lo : (y > hi ? hi : y),"
                           "              'test-move');"
                           " return true; })('%1')").arg(eventId));
        QVERIFY2(move.evaluate().toBool(), "the movement row is not loaded");
        QVERIFY(!move.hasError());
        QTest::qWait(50);
    }

    enum BackPath { BackShortcut, BackEscape, BackButton, BackHistory };

    void closeVia(BackPath path)
    {
        switch (path) {
        case BackShortcut:
            m_controller->thread()->close();
            break;
        case BackEscape:
            QTest::keyClick(m_window, Qt::Key_Escape);
            break;
        case BackButton:
            click(item("threadBackToRoomButton"));
            break;
        case BackHistory:
            QTest::keyClick(m_window, Qt::Key_Left, Qt::AltModifier);
            break;
        }
    }

    void verifyBackPathRestoresTheReadingPosition(BackPath path)
    {
        BigRoom room = openScrolledThreadRoom();
        const QVariantList before = roomAnchor();
        QVERIFY2(before.size() == 2, "no room anchor before the thread");
        QVERIFY(!before.at(0).toString().isEmpty());
        QVERIFY(before.at(0).toString() != room.root);
        const QString savedAnchor = before.at(0).toString();
        const qreal savedOffset = before.at(1).toReal();

        openThreadForRoom(room.root);
        // The covered room column is what the report found parked on the
        // thread root; the saved row must win over that.
        moveRoomToRow(room.root);
        QTRY_VERIFY(roomAnchor().value(0).toString() != savedAnchor);
        closeVia(path);

        QTRY_VERIFY_WITH_TIMEOUT(!m_controller->thread()->active(), 4000);
        QTRY_VERIFY_WITH_TIMEOUT(item("roomColumn")->isVisible(), 4000);
        QTRY_VERIFY_WITH_TIMEOUT(
            roomAnchor().value(0).toString() == savedAnchor, 4000);
        const QVariantList after = roomAnchor();
        QVERIFY2(qAbs(after.at(1).toReal() - savedOffset) <= 2.0,
                 qPrintable(QStringLiteral("reader moved %1 px (%2 -> %3), "
                                           "anchor %4")
                                .arg(after.at(1).toReal() - savedOffset)
                                .arg(savedOffset).arg(after.at(1).toReal())
                                .arg(after.at(0).toString())));
    }

private slots:
    void replyDividerUsesLiveKnownCount()
    {
        QString root;
        openThreadPanel(&root);
        const QString composite = MatrixClient::threadTimelineId(
            QString::fromLatin1(kDevRoom), root);
        const auto events = mock()->timeline(composite);
        int rootIndex = -1;
        for (int i = 0; i < events.size(); ++i)
            if (events.at(i).eventId == root) { rootIndex = i; break; }
        QVERIFY(rootIndex >= 0);
        TimelineEvent changed = events.at(rootIndex);
        changed.threadReplyCount = 1;
        mock()->changeEventAtForTest(composite, rootIndex, changed);
        auto *label = item("threadReplyCountLabel");
        QVERIFY(label);
        const int live = m_controller->thread()->replyCount();
        QVERIFY(live > 1);
        QTRY_COMPARE(label->property("replies").toInt(), live);
    }

    void aKeyboardRangeQuotesEveryMessageIntoTheThreadComposer()
    {
        QString root;
        openThreadPanel(&root);
        auto *list = item("threadReplyList");
        QVERIFY(list);
        auto *model = m_controller->thread()->model();
        const QString newest = model->eventIdAt(model->rowCount() - 1);
        QTest::keyClick(m_window, Qt::Key_Space,
                        Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(list->hasActiveFocus());
        QTRY_COMPARE(list->property("keyboardSelectedEventId").toString(),
                     newest);
        QTest::keyClick(m_window, Qt::Key_K);
        QTest::keyClick(m_window, Qt::Key_K, Qt::ShiftModifier);
        const QStringList ids = list->property("messageRangeIds")
                                    .toStringList();
        QVERIFY2(ids.size() >= 2, qPrintable(ids.join(QLatin1Char(','))));
        const QStringList bodies = { model->copyTextForEvent(ids.first()),
                                     model->copyTextForEvent(ids.last()) };
        const QString mainBefore = m_controller->composer()->text();
        QTest::keyClick(m_window, Qt::Key_Q);
        auto *input = item("threadComposerInput");
        QVERIFY(input);
        QTRY_VERIFY(input->property("text").toString()
                        .contains(QStringLiteral("linked to the message")));
        const QString quoted = input->property("text").toString();
        QCOMPARE(quoted.count(QStringLiteral("linked to the message")),
                 ids.size());
        for (const QString &body : bodies)
            QVERIFY2(quoted.contains(QStringLiteral("> ")
                                     + body.section(QLatin1Char('\n'), 0, 0)),
                     qPrintable(quoted));
        const int firstLink = quoted.indexOf(model->messagePermalink(ids.first()));
        const int lastLink = quoted.indexOf(model->messagePermalink(ids.last()));
        QVERIFY(firstLink >= 0 && lastLink > firstLink);
        QCOMPARE(m_controller->composer()->text(), mainBefore);
        m_controller->thread()->setText(QString());
        m_controller->thread()->close();
    }

    void quotingFromTheTimelineWhileAThreadIsOpenChangesNothing()
    {
        openDevRoom();
        m_controller->composer()->setText(QString());
        const QString id = plainMessage(QStringLiteral("Shipped: smooth"));
        QVERIFY(!id.isEmpty());
        auto *row = rowFor(id);
        QVERIFY(row);
        bool handled = false;
        QVERIFY(QMetaObject::invokeMethod(
            row, "runSelectionAction", Q_RETURN_ARG(bool, handled),
            Q_ARG(QString, QStringLiteral("timeline.quoteMessage"))));
        QVERIFY(handled);
        QTRY_VERIFY(!m_controller->composer()->text().isEmpty());
        m_controller->composer()->setText(QString());

        QString root;
        openThreadPanel(&root);
        row = rowFor(id);
        QVERIFY(row);
        const QString threadBefore = m_controller->thread()->text();
        handled = false;
        QVERIFY(QMetaObject::invokeMethod(
            row, "runSelectionAction", Q_RETURN_ARG(bool, handled),
            Q_ARG(QString, QStringLiteral("timeline.quoteMessage"))));
        QVERIFY(handled);
        QTest::qWait(150);
        QVERIFY(m_controller->composer()->text().isEmpty());
        QCOMPARE(m_controller->thread()->text(), threadBefore);
        QVERIFY(QMetaObject::invokeMethod(row, "ensureContextMenu"));
        auto *menu = row->findChild<QObject *>(
            QStringLiteral("messageContextMenu"));
        QVERIFY(menu);
        auto *quoteItem = menu->findChild<QObject *>(
            QStringLiteral("quoteMenuItem"));
        QVERIFY(quoteItem);
        QVERIFY(!quoteItem->property("enabled").toBool());
        m_controller->thread()->close();
    }

    void theSearchRowDoesNotRepeatTheRepliesHeading()
    {
        QString root;
        openThreadPanel(&root);
        auto *row = item("threadReplySearchRow");
        QVERIFY(row);
        QTRY_VERIFY(row->isVisible());
        QList<QQuickItem *> pending{row};
        QStringList texts;
        while (!pending.isEmpty()) {
            QQuickItem *next = pending.takeLast();
            if (next->isVisible())
                texts.append(next->property("text").toString());
            pending.append(next->childItems());
        }
        QVERIFY2(!texts.contains(QStringLiteral("Replies")),
                 "the search row repeats the divider's Replies heading");
    }

    void initTestCase()
    {
        QVERIFY(m_home.isValid());
        qputenv("XDG_CONFIG_HOME", (m_home.path() + "/config").toUtf8());
        qputenv("XDG_DATA_HOME", (m_home.path() + "/data").toUtf8());
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(QStringLiteral("thread-style-test"));
    }

    void init()
    {
        QSettings().clear();
        m_controller = new AppController(AppController::MockBackend, true);
        auto *client = mock();
        QVERIFY(client);
        client->setScreenshotDemoMode(true);
        QSignalSpy loggedIn(m_controller->auth(), &AuthManager::loginSucceeded);
        m_controller->auth()->login(QStringLiteral("https://lightning.example"),
                                    QStringLiteral("alex"),
                                    QStringLiteral("unused"));
        QVERIFY(loggedIn.wait(4000));
        QTRY_VERIFY(m_controller->roomList()->rowCount() > 0);
        m_engine = new QQmlEngine;
        m_engine->rootContext()->setContextProperty(QStringLiteral("app"), m_controller);
        QQmlComponent scene(m_engine);
        scene.setData(R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient
ApplicationWindow {
    width: 1500
    height: 900
    visible: true
    MainScreen { anchors.fill: parent }
}
)QML", QUrl(QStringLiteral("thread-style-scene.qml")));
        QObject *root = scene.create();
        QVERIFY2(root, qPrintable(scene.errorString()));
        m_window = qobject_cast<QQuickWindow *>(root);
        QVERIFY(m_window);
        m_window->requestActivate();
        QVERIFY(QTest::qWaitForWindowExposed(m_window));
    }

    void cleanup()
    {
        delete m_window;
        delete m_engine;
        delete m_controller;
        m_window = nullptr;
        m_engine = nullptr;
        m_controller = nullptr;
    }

    void foldingTheThreadHeaderDoesNotChangeItsRequiredWidth()
    {
        QVERIFY(m_controller->settings()->setProperty("threadPlacement", 0));
        QVERIFY(m_controller->settings()->setProperty("sidePanelWidth", 600));
        QString root;
        openThreadPanel(&root);
        auto *button = item("threadOpenInNewPaneButton");
        QVERIFY(button);
        QTRY_VERIFY(button->isVisible());
        auto *header = button->parentItem();
        while (header && header->metaObject()->indexOfProperty("inlineWidth") < 0)
            header = header->parentItem();
        QVERIFY(header);
        const qreal required = header->property("inlineWidth").toReal();
        QVERIFY(required > 260);
        QVERIFY(!header->property("foldActions").toBool());

        QVERIFY(m_controller->settings()->setProperty("sidePanelWidth", 260));
        QTRY_VERIFY(header->width() < required);
        QTRY_VERIFY(header->property("foldActions").toBool());
        QVERIFY(!button->isVisible());
        QCOMPARE(header->property("inlineWidth").toReal(), required);
        auto *overflow = item("threadHeaderOverflowButton");
        QVERIFY(overflow);
        QTRY_VERIFY(overflow->isVisible());

        QVERIFY(m_controller->settings()->setProperty("sidePanelWidth", 600));
        QTRY_VERIFY(!header->property("foldActions").toBool());
        QTRY_VERIFY(button->isVisible());
        QCOMPARE(header->property("inlineWidth").toReal(), required);
    }

    void showHiddenEventsReopensTheOpenThreadPanel()
    {
        QString root;
        openThreadPanel(&root);
        const QString composite = MatrixClient::threadTimelineId(
            QString::fromLatin1(kDevRoom), root);
        QSignalSpy resets(mock(), &MatrixClient::timelineReset);
        QVERIFY(m_controller->settings()->setProperty("showHiddenEvents", true));
        const auto panelReset = [&] {
            for (const auto &args : resets)
                if (args.at(0).toString() == composite)
                    return true;
            return false;
        };
        QTRY_VERIFY2(panelReset(), "the open thread panel kept its old filter");
        QCOMPARE(m_controller->thread()->rootEventId(), root);
        QTRY_VERIFY(m_controller->thread()->model()->rowCount() > 2);
    }

    void showRedactionsReopensTheOpenThreadPanel()
    {
        QString root;
        openThreadPanel(&root);
        const QString composite = MatrixClient::threadTimelineId(
            QString::fromLatin1(kDevRoom), root);
        QSignalSpy resets(mock(), &MatrixClient::timelineReset);
        QSignalSpy roomReloads(m_controller->timeline(), &QAbstractItemModel::modelReset);
        QVERIFY(m_controller->settings()->setProperty("showRedactions", false));
        const auto reset = [&](const QString &id) {
            for (const auto &args : resets)
                if (args.at(0).toString() == id)
                    return true;
            return false;
        };
        QTRY_VERIFY2(reset(composite), "the open thread panel kept its old filter");
        QVERIFY2(!roomReloads.isEmpty(), "the room timeline was not reopened");
        QVERIFY(!m_controller->thread()->model()->showRedactions());
        QVERIFY(!m_controller->timeline()->showRedactions());
        QCOMPARE(m_controller->thread()->rootEventId(), root);

        QVERIFY(m_controller->settings()->setProperty("showHiddenEvents", true));
        QTRY_VERIFY2(m_controller->timeline()->showRedactions(),
                     "Show hidden events must bring removed messages back");
        QVERIFY(m_controller->thread()->model()->showRedactions());
    }

    void threadStyleSettingPersistsAndSwitchesTheOpenTimeline()
    {
        QCOMPARE(m_controller->settings()->property("threadStyle").toInt(), 0);
        openDevRoom();
        const QString root = threadRoot();
        QVERIFY(!root.isEmpty());
        QCOMPARE(repliesIn(root).size(), 0);

        setThreadStyle(1);
        QTRY_COMPARE(repliesIn(root).size(), 4);
        {
            SettingsManager fresh;
            QCOMPARE(fresh.property("threadStyle").toInt(), 1);
        }
        QVERIFY(m_controller->settings()->setProperty("threadStyle", 0));
        QTRY_COMPARE(repliesIn(root).size(), 0);
        QVERIFY(!timeline()->property("threadRepliesInline").toBool());
        {
            SettingsManager fresh;
            QCOMPARE(fresh.property("threadStyle").toInt(), 0);
        }
    }

    void inlineRepliesInterleaveInTimeOrderWithTags()
    {
        setThreadStyle(1);
        openDevRoom();
        const QString root = threadRoot();
        const QStringList replies = repliesIn(root);
        QCOMPARE(replies.size(), 4);
        const QString later = plainMessage(QStringLiteral("Shipped: smooth"));
        QVERIFY(!later.isEmpty());
        const int rootRow = timeline()->rowForStableId(root);
        const int laterRow = timeline()->rowForStableId(later);
        for (const QString &id : replies) {
            const int row = timeline()->rowForStableId(id);
            QVERIFY2(row > rootRow && row < laterRow,
                     qPrintable(QStringLiteral("reply row %1 not between %2 and %3")
                                    .arg(row).arg(rootRow).arg(laterRow)));
            QTRY_VERIFY(rowHeight(id) > 0);
            QQuickItem *tag = tagOn(id);
            QVERIFY2(tag && tag->isVisible(), "a thread reply carries a thread tag");
        }
        QVERIFY2(tagOn(root) && tagOn(root)->isVisible(),
                 "the root carries its thread's tag");
        QVERIFY2(!tagOn(later) || !tagOn(later)->isVisible(),
                 "a room message is in no thread");
        QVERIFY(rowFor(replies.first())->property("replyEligible").toBool());
    }

    void threadPlacementFollowsTheStyleUntilChosen()
    {
        SettingsManager *settings = m_controller->settings();
        QCOMPARE(settings->property("threadPlacement").toInt(), 0);
        QVERIFY(settings->setProperty("threadStyle", 1));
        QCOMPARE(settings->property("threadPlacement").toInt(), 1);
        QVERIFY(settings->setProperty("threadPlacement", 0));
        QCOMPARE(settings->property("threadPlacement").toInt(), 0);
        QVERIFY(settings->setProperty("threadStyle", 0));
        QVERIFY(settings->setProperty("threadStyle", 1));
        QCOMPARE(settings->property("threadPlacement").toInt(), 0);
        {
            SettingsManager fresh;
            QCOMPARE(fresh.property("threadPlacement").toInt(), 0);
        }
        QVERIFY(settings->setProperty("threadPlacement", 7));
        QCOMPARE(settings->property("threadPlacement").toInt(), 0);
    }

    void tagOpensTheThreadSessionInTheMainView()
    {
        setThreadStyle(1);
        openDevRoom();
        const QString root = threadRoot();
        const QStringList replies = repliesIn(root);
        const QString later = plainMessage(QStringLiteral("Shipped: smooth"));
        QTRY_VERIFY(rowHeight(later) > 0);
        QObject *receipts =
            m_controller->property("readReceipts").value<QObject *>();
        QVERIFY(receipts);
        QTRY_VERIFY(receipts->property("timelineVisible").toBool());

        clickThreadTag(replies.at(1));
        QTRY_VERIFY2(m_controller->thread()->active(),
                     "a thread tag must open the thread session");
        QCOMPARE(m_controller->thread()->rootEventId(), root);
        QCOMPARE(timeline()->property("threadFilterRootId").toString(), QString());
        QTRY_VERIFY(m_controller->thread()->model()->rowCount() >= replies.size());
        QQuickItem *panel = item("threadPanel");
        QQuickItem *roomColumn = item("roomColumn");
        QVERIFY(panel && roomColumn);
        QTRY_VERIFY(panel->isVisible());
        QTRY_VERIFY2(!roomColumn->isVisible(),
                     "Main view: the thread takes the conversation column");
        QQuickItem *pane = panel->parentItem();
        QVERIFY(pane);
        QTRY_VERIFY2(panel->width() >= pane->width() - 2,
                     qPrintable(QStringLiteral("panel %1 in a %2 px pane")
                                    .arg(panel->width()).arg(pane->width())));
        QTRY_VERIFY(!receipts->property("timelineVisible").toBool());
        QCOMPARE(m_controller->composer()->property("threadTargetRootId").toString(),
                 QString());

        QSignalSpy states(m_controller->thread(), SIGNAL(stateChanged()));
        clickHeaderAction("threadPlacementButton", "threadHeaderOverflowButton",
                          "threadHeaderOverflowMenu", "threadPlacementButtonItem");
        QTRY_COMPARE(m_controller->settings()->property("threadPlacement").toInt(), 0);
        QTRY_VERIFY(roomColumn->isVisible());
        QVERIFY(panel->isVisible());
        QTRY_VERIFY2(panel->width() <= pane->width() - 320,
                     qPrintable(QStringLiteral("panel %1 in a %2 px pane")
                                    .arg(panel->width()).arg(pane->width())));
        QTRY_VERIFY(receipts->property("timelineVisible").toBool());
        clickHeaderAction("threadPlacementButton", "threadHeaderOverflowButton",
                          "threadHeaderOverflowMenu", "threadPlacementButtonItem");
        QTRY_COMPARE(m_controller->settings()->property("threadPlacement").toInt(), 1);
        QTRY_VERIFY(!roomColumn->isVisible());
        QVERIFY(m_controller->thread()->active());
        QCOMPARE(m_controller->thread()->rootEventId(), root);
        QCOMPARE(states.count(), 0);

        QQuickItem *back = item("threadBackToRoomButton");
        QVERIFY(back && back->isVisible());
        click(back);
        QTRY_VERIFY(!m_controller->thread()->active());
        QTRY_VERIFY(roomColumn->isVisible());
        QTRY_VERIFY(rowHeight(later) > 0);
    }

    void backShortcutFromAMainViewThreadReturnsToTheRoomsReadingPosition()
    {
        verifyBackPathRestoresTheReadingPosition(BackShortcut);
    }

    void escapeFromAMainViewThreadReturnsToTheRoomsReadingPosition()
    {
        verifyBackPathRestoresTheReadingPosition(BackEscape);
    }

    void backButtonFromAMainViewThreadReturnsToTheRoomsReadingPosition()
    {
        verifyBackPathRestoresTheReadingPosition(BackButton);
    }

    void historyBackFromAMainViewThreadReturnsToTheRoomsReadingPosition()
    {
        verifyBackPathRestoresTheReadingPosition(BackHistory);
    }

    void filterBarBackReturnsToTheRoomsReadingPosition()
    {
        BigRoom room = openScrolledThreadRoom();
        const QString savedAnchor = QStringLiteral("$big40");
        moveRoomToRow(savedAnchor);
        auto *view = item("timelineListView");
        QVERIFY(view);
        QVERIFY(QMetaObject::invokeMethod(view, "captureViewAnchor"));
        const QVariantList before = roomAnchor();
        QVERIFY2(before.size() == 2, "no room anchor before narrowing");
        QCOMPARE(before.at(0).toString(), savedAnchor);
        const qreal savedOffset = before.at(1).toReal();

        timeline()->setProperty("threadFilterRootId", room.root);
        QTRY_COMPARE(timeline()->property("threadFilterRootId").toString(),
                     room.root);
        QTRY_VERIFY(item("threadFilterBar")->isVisible());
        QTRY_COMPARE(rowHeight(savedAnchor), 0.0);
        QTRY_VERIFY(rowHeight(room.anchor) > 0);

        click(item("threadFilterClearButton"));
        QTRY_COMPARE(timeline()->property("threadFilterRootId").toString(),
                     QString());
        QTRY_VERIFY_WITH_TIMEOUT(
            roomAnchor().value(0).toString() == savedAnchor, 4000);
        QVERIFY(qAbs(roomAnchor().value(1).toReal() - savedOffset) <= 2.0);
    }

    void openRootInRoomStillJumpsToTheThreadRoot()
    {
        BigRoom room = openScrolledThreadRoom();
        moveRoomToRow(QStringLiteral("$big40"));
        const auto rootOnScreen = [this, &room](bool expected) {
            auto *view = item("timelineListView");
            if (!view)
                return false;
            QQmlExpression onScreen(
                qmlContext(view), view,
                QStringLiteral("(function(id){ return messageIntersectsViewport("
                               "viewRowForStableId(id)); })('%1')").arg(room.root));
            const bool visible = onScreen.evaluate().toBool();
            return !onScreen.hasError() && visible == expected;
        };
        QTRY_VERIFY(rootOnScreen(false));
        openThreadForRoom(room.root);
        QQuickItem *pane = item("timelinePane");
        QVERIFY(pane);
        QVERIFY(QMetaObject::invokeMethod(
            pane, "openThreadRootInRoom",
            Q_ARG(QVariant, QVariant(room.root))));
        QTRY_VERIFY_WITH_TIMEOUT(!m_controller->thread()->active(), 4000);
        QTRY_VERIFY_WITH_TIMEOUT(item("roomColumn")->isVisible(), 4000);
        QTRY_VERIFY(rootOnScreen(true));
    }

    void aNewReaderActionCancelsAQueuedThreadReturn()
    {
        BigRoom room = openScrolledThreadRoom();
        const QString destination = QStringLiteral("$big40");
        QVERIFY(roomAnchor().value(0).toString() != destination);
        openThreadForRoom(room.root);
        auto *view = item("timelineListView");
        QVERIFY(view);
        m_controller->thread()->close();
        QVERIFY(QMetaObject::invokeMethod(view, "noteReaderTookControl"));
        moveRoomToRow(destination);
        QTRY_VERIFY(item("roomColumn")->isVisible());
        QTRY_COMPARE(roomAnchor().value(0).toString(), destination);
        QTest::qWait(100);
        QCOMPARE(roomAnchor().value(0).toString(), destination);
    }

    void aMainViewThreadReturnFallsBackToTheNearestSurvivingRow()
    {
        BigRoom room = openScrolledThreadRoom();
        const QVariantList before = roomAnchor();
        QVERIFY2(before.size() == 2, "no room anchor before the thread");
        const QString savedAnchor = before.at(0).toString();
        QVERIFY(!savedAnchor.isEmpty() && savedAnchor != room.root);
        auto *view = item("timelineListView");
        QVERIFY(view);
        QVariant savedRowValue;
        QVERIFY(QMetaObject::invokeMethod(
            view, "viewRowForStableId", Q_RETURN_ARG(QVariant, savedRowValue),
            Q_ARG(QVariant, QVariant(savedAnchor))));
        const int savedRow = savedRowValue.toInt();
        QVERIFY(savedRow > 0);
        QVariant expected;
        QVERIFY(QMetaObject::invokeMethod(
            view, "eventIdAtViewRow", Q_RETURN_ARG(QVariant, expected),
            Q_ARG(QVariant, QVariant(savedRow + 1))));
        QVERIFY(!expected.toString().isEmpty());
        openThreadForRoom(room.root);

        const QString roomId = QString::fromLatin1(kDevRoom);
        QList<TimelineEvent> reduced;
        for (const TimelineEvent &e : mock()->timeline(roomId))
            if (e.eventId != savedAnchor)
                reduced.append(e);
        QCOMPARE(int(reduced.size()), 119);
        const QDateTime arrival = QDateTime::currentDateTimeUtc();
        for (int i = 0; i < 25; ++i) {
            TimelineEvent e;
            e.eventId = QStringLiteral("$arriving%1").arg(i);
            e.itemId = QStringLiteral("uid-arriving%1").arg(i);
            e.roomId = roomId;
            e.sender = QStringLiteral("@alice:mock.local");
            e.senderDisplayName = QStringLiteral("Alice");
            e.body = QStringLiteral("arriving row %1").arg(i);
            e.timestamp = arrival.addSecs(i);
            reduced.append(e);
        }
        mock()->resetTimelineForTest(roomId, reduced, 0);
        QTRY_VERIFY(item("timelineListView"));
        view = item("timelineListView");
        QTRY_VERIFY(view->property("presentationReady").toBool());
        QTRY_COMPARE(timeline()->rowCount(), int(reduced.size()));
        QVariant shifted;
        QVERIFY(QMetaObject::invokeMethod(
            view, "eventIdAtViewRow", Q_RETURN_ARG(QVariant, shifted),
            Q_ARG(QVariant, QVariant(savedRow))));
        QVERIFY(shifted.toString() != expected.toString());
        QVERIFY(expected.toString() != reduced.last().eventId);

        m_controller->thread()->close();
        QTRY_VERIFY_WITH_TIMEOUT(!m_controller->thread()->active(), 4000);
        QTRY_VERIFY_WITH_TIMEOUT(item("roomColumn")->isVisible(), 4000);
        QTRY_VERIFY_WITH_TIMEOUT(
            roomAnchor().value(0).toString() == expected.toString(), 4000);
        QVERIFY(qAbs(roomAnchor().value(1).toReal() - before.at(1).toReal()) <= 2.0);
        QVERIFY(roomAnchor().value(0).toString() != reduced.last().eventId);
    }

    void theThreadsListOpensBesideTheRoomInEveryPlacement()
    {
        openDevRoom();
        QVERIFY(m_controller->settings()->setProperty("threadPlacement", 1));
        m_controller->thread()->openList(QString::fromLatin1(kDevRoom));
        QTRY_VERIFY(m_controller->thread()->listOpen());
        QQuickItem *panel = item("threadPanel");
        QQuickItem *roomColumn = item("roomColumn");
        QVERIFY(panel && roomColumn);
        QTRY_VERIFY2(panel->isVisible(), "the Threads list must show");
        QVERIFY2(roomColumn->isVisible(),
                 "the Threads list stays beside the room in Main view");
        m_controller->thread()->openThread(QString::fromLatin1(kDevRoom),
                                           threadRoot());
        QTRY_VERIFY(m_controller->thread()->active());
        QTRY_VERIFY(!roomColumn->isVisible());
    }

    void theThreadsListFillsThePanelHeight()
    {
        openDevRoom();
        m_controller->thread()->openList(QString::fromLatin1(kDevRoom));
        QTRY_VERIFY(m_controller->thread()->listOpen());
        QVERIFY(!m_controller->thread()->active());
        QQuickItem *panel = item("threadPanel");
        QQuickItem *list = item("threadListView");
        QVERIFY(panel && list);
        QTRY_VERIFY(list->isVisible() && list->height() > 0);
        const auto bottom = [&] {
            return list->mapToItem(panel, QPointF(0, list->height())).y();
        };
        QTRY_VERIFY2(qAbs(panel->height() - bottom()) <= 2,
                     qPrintable(QStringLiteral("list ends at %1 of a %2 px panel")
                                    .arg(bottom()).arg(panel->height())));
    }

    void aResortedThreadListKeepsTheScrolledThreadAtTheTop()
    {
        openDevRoom();
        const QString room = QString::fromLatin1(kDevRoom);
        const QDateTime base = QDateTime::currentDateTimeUtc().addSecs(-40000);
        QList<TimelineEvent> events;
        for (int i = 0; i < 40; ++i) {
            TimelineEvent root;
            root.eventId = QStringLiteral("$forum%1").arg(i, 2, 10, QLatin1Char('0'));
            root.itemId = QStringLiteral("uid-forum%1").arg(i);
            root.roomId = room;
            root.sender = QStringLiteral("@alice:mock.local");
            root.senderDisplayName = QStringLiteral("Alice");
            root.body = QStringLiteral("Forum thread %1").arg(i);
            root.timestamp = base.addSecs(i * 100);
            root.isThreadRoot = true;
            root.threadReplyCount = 1;
            events.append(root);
            TimelineEvent reply;
            reply.eventId = QStringLiteral("$forumReply%1").arg(i, 2, 10, QLatin1Char('0'));
            reply.itemId = QStringLiteral("uid-forum-reply%1").arg(i);
            reply.roomId = room;
            reply.sender = QStringLiteral("@alice:mock.local");
            reply.senderDisplayName = QStringLiteral("Alice");
            reply.body = QStringLiteral("forum reply %1").arg(i);
            reply.timestamp = base.addSecs(i * 100 + 10);
            reply.threadRootId = root.eventId;
            events.append(reply);
        }
        mock()->resetTimelineForTest(room, events, 0);
        m_controller->thread()->openList(room);
        QTRY_VERIFY(m_controller->thread()->listOpen());
        auto *list = item("threadListView");
        QVERIFY(list);
        QTRY_VERIFY(list->isVisible());
        QTRY_COMPARE(list->property("count").toInt(), 40);
        QTRY_VERIFY(m_controller->thread()->threadList().size() == 40);
        QTRY_VERIFY(list->property("contentHeight").toReal() > list->height());

        const QString anchor = m_controller->thread()->threadList().at(15)
                                   .toMap().value(QStringLiteral("rootEventId")).toString();
        QVERIFY(!anchor.isEmpty());
        const qreal offset = 7;
        QQuickItem *firstItem = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT(([&] {
            QMetaObject::invokeMethod(list, "itemAtIndex",
                                      Q_RETURN_ARG(QQuickItem *, firstItem),
                                      Q_ARG(int, 0));
            return firstItem != nullptr;
        })(), 4000);
        QVERIFY(firstItem->height() > 0);
        QVERIFY(list->setProperty(
            "contentY", list->property("originY").toReal()
                            + 15 * (firstItem->height() + 1) + offset));
        QQuickItem *anchorItem = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT(([&] {
            QMetaObject::invokeMethod(list, "itemAtIndex",
                                      Q_RETURN_ARG(QQuickItem *, anchorItem),
                                      Q_ARG(int, 15));
            return anchorItem != nullptr;
        })(), 4000);
        QVERIFY(list->setProperty("contentY", anchorItem->y() + offset));
        QTest::qWait(50);

        const auto topRoot = [list] {
            int row = -1;
            if (!QMetaObject::invokeMethod(
                    list, "indexAt", Q_RETURN_ARG(int, row),
                    Q_ARG(qreal, list->width() / 2),
                    Q_ARG(qreal, list->property("contentY").toReal() + 1)))
                return QString();
            const QVariantList model = list->property("model").toList();
            if (row < 0 || row >= model.size())
                return QString();
            return model.at(row).toMap().value(QStringLiteral("rootEventId")).toString();
        };
        QTRY_COMPARE(topRoot(), anchor);

        QVariantList updated = m_controller->thread()->threadList();
        QVariantMap bumped = updated.at(30).toMap();
        const QString bumpedId = bumped.value(QStringLiteral("rootEventId")).toString();
        bumped.insert(QStringLiteral("latestTimestamp"), base.addSecs(100000));
        bumped.insert(QStringLiteral("replyCount"),
                      bumped.value(QStringLiteral("replyCount")).toInt() + 1);
        bumped.insert(QStringLiteral("latestPreview"), QStringLiteral("fresh activity"));
        updated[30] = bumped;
        Q_EMIT mock()->threadListUpdated(room, updated, true, false);
        QTRY_COMPARE(m_controller->thread()->threadList().first().toMap()
                         .value(QStringLiteral("rootEventId")).toString(), bumpedId);
        QTRY_VERIFY_WITH_TIMEOUT(topRoot() == anchor, 4000);

        int anchorRow = -1;
        const QVariantList model = list->property("model").toList();
        for (int i = 0; i < model.size(); ++i)
            if (model.at(i).toMap().value(QStringLiteral("rootEventId")).toString() == anchor)
                anchorRow = i;
        QVERIFY(anchorRow > 15);
        const auto keptOffsetNow = [&] {
            QQuickItem *keptItem = nullptr;
            if (!QMetaObject::invokeMethod(list, "itemAtIndex",
                                           Q_RETURN_ARG(QQuickItem *, keptItem),
                                           Q_ARG(int, anchorRow))
                || !keptItem)
                return -999.0;
            return list->property("contentY").toReal() - keptItem->y();
        };
        QTRY_VERIFY_WITH_TIMEOUT(qAbs(keptOffsetNow() - offset) <= 2.0, 4000);
    }

    void aSecondResortWhileRestoringKeepsTheScrolledThreadAtTheTop()
    {
        openDevRoom();
        const QString room = QString::fromLatin1(kDevRoom);
        const QDateTime base = QDateTime::currentDateTimeUtc().addSecs(-40000);
        QList<TimelineEvent> events;
        for (int i = 0; i < 40; ++i) {
            TimelineEvent root;
            root.eventId = QStringLiteral("$forum%1").arg(i, 2, 10, QLatin1Char('0'));
            root.itemId = QStringLiteral("uid-forum%1").arg(i);
            root.roomId = room;
            root.sender = QStringLiteral("@alice:mock.local");
            root.senderDisplayName = QStringLiteral("Alice");
            root.body = QStringLiteral("Forum thread %1").arg(i);
            root.timestamp = base.addSecs(i * 100);
            root.isThreadRoot = true;
            root.threadReplyCount = 1;
            events.append(root);
            TimelineEvent reply;
            reply.eventId = QStringLiteral("$forumReply%1").arg(i, 2, 10, QLatin1Char('0'));
            reply.itemId = QStringLiteral("uid-forum-reply%1").arg(i);
            reply.roomId = room;
            reply.sender = QStringLiteral("@alice:mock.local");
            reply.senderDisplayName = QStringLiteral("Alice");
            reply.body = QStringLiteral("forum reply %1").arg(i);
            reply.timestamp = base.addSecs(i * 100 + 10);
            reply.threadRootId = root.eventId;
            events.append(reply);
        }
        mock()->resetTimelineForTest(room, events, 0);
        m_controller->thread()->openList(room);
        QTRY_VERIFY(m_controller->thread()->listOpen());
        auto *list = item("threadListView");
        QVERIFY(list);
        QTRY_VERIFY(list->isVisible());
        QTRY_COMPARE(list->property("count").toInt(), 40);
        QTRY_VERIFY(m_controller->thread()->threadList().size() == 40);
        QTRY_VERIFY(list->property("contentHeight").toReal() > list->height());

        const QString anchor = m_controller->thread()->threadList().at(15)
                                   .toMap().value(QStringLiteral("rootEventId")).toString();
        QVERIFY(!anchor.isEmpty());
        const qreal offset = 7;
        QQuickItem *firstItem = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT(([&] {
            QMetaObject::invokeMethod(list, "itemAtIndex",
                                      Q_RETURN_ARG(QQuickItem *, firstItem),
                                      Q_ARG(int, 0));
            return firstItem != nullptr;
        })(), 4000);
        QVERIFY(firstItem->height() > 0);
        QVERIFY(list->setProperty(
            "contentY", list->property("originY").toReal()
                            + 15 * (firstItem->height() + 1) + offset));
        QQuickItem *anchorItem = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT(([&] {
            QMetaObject::invokeMethod(list, "itemAtIndex",
                                      Q_RETURN_ARG(QQuickItem *, anchorItem),
                                      Q_ARG(int, 15));
            return anchorItem != nullptr;
        })(), 4000);
        QVERIFY(list->setProperty("contentY", anchorItem->y() + offset));
        QTest::qWait(50);

        const auto topRoot = [list] {
            int row = -1;
            if (!QMetaObject::invokeMethod(
                    list, "indexAt", Q_RETURN_ARG(int, row),
                    Q_ARG(qreal, list->width() / 2),
                    Q_ARG(qreal, list->property("contentY").toReal() + 1)))
                return QString();
            const QVariantList model = list->property("model").toList();
            if (row < 0 || row >= model.size())
                return QString();
            return model.at(row).toMap().value(QStringLiteral("rootEventId")).toString();
        };
        const auto keptOffsetNow = [&] {
            const QVariantList model = list->property("model").toList();
            int row = -1;
            for (int i = 0; i < model.size(); ++i)
                if (model.at(i).toMap().value(QStringLiteral("rootEventId")).toString()
                        == anchor)
                    row = i;
            QQuickItem *keptItem = nullptr;
            if (row < 0
                || !QMetaObject::invokeMethod(list, "itemAtIndex",
                                              Q_RETURN_ARG(QQuickItem *, keptItem),
                                              Q_ARG(int, row))
                || !keptItem)
                return -999.0;
            return list->property("contentY").toReal() - keptItem->y();
        };
        QTRY_COMPARE(topRoot(), anchor);

        const auto bump = [&](int at, int latestSecs) {
            QVariantList updated = m_controller->thread()->threadList();
            QVariantMap bumped = updated.at(at).toMap();
            const QString bumpedId =
                bumped.value(QStringLiteral("rootEventId")).toString();
            bumped.insert(QStringLiteral("latestTimestamp"), base.addSecs(latestSecs));
            bumped.insert(QStringLiteral("replyCount"),
                          bumped.value(QStringLiteral("replyCount")).toInt() + 1);
            bumped.insert(QStringLiteral("latestPreview"), QStringLiteral("fresh activity"));
            updated[at] = bumped;
            Q_EMIT mock()->threadListUpdated(room, updated, true, false);
            QTRY_COMPARE(m_controller->thread()->threadList().first().toMap()
                             .value(QStringLiteral("rootEventId")).toString(), bumpedId);
        };
        bump(30, 100000);
        QTRY_VERIFY_WITH_TIMEOUT(topRoot() == anchor, 4000);
        QTRY_VERIFY_WITH_TIMEOUT(qAbs(keptOffsetNow() - offset) <= 2.0, 4000);

        bump(25, 200000);
        QTRY_VERIFY_WITH_TIMEOUT(topRoot() == anchor, 4000);
        QTRY_VERIFY_WITH_TIMEOUT(qAbs(keptOffsetNow() - offset) <= 2.0, 4000);
    }

    void closingAndReopeningTheListLosesThePendingAnchorRestore()
    {
        openDevRoom();
        const QString room = QString::fromLatin1(kDevRoom);
        const QDateTime base = QDateTime::currentDateTimeUtc().addSecs(-40000);
        QList<TimelineEvent> events;
        for (int i = 0; i < 40; ++i) {
            TimelineEvent root;
            root.eventId = QStringLiteral("$forum%1").arg(i, 2, 10, QLatin1Char('0'));
            root.itemId = QStringLiteral("uid-forum%1").arg(i);
            root.roomId = room;
            root.sender = QStringLiteral("@alice:mock.local");
            root.senderDisplayName = QStringLiteral("Alice");
            root.body = QStringLiteral("Forum thread %1").arg(i);
            root.timestamp = base.addSecs(i * 100);
            root.isThreadRoot = true;
            root.threadReplyCount = 1;
            events.append(root);
            TimelineEvent reply;
            reply.eventId = QStringLiteral("$forumReply%1").arg(i, 2, 10, QLatin1Char('0'));
            reply.itemId = QStringLiteral("uid-forum-reply%1").arg(i);
            reply.roomId = room;
            reply.sender = QStringLiteral("@alice:mock.local");
            reply.senderDisplayName = QStringLiteral("Alice");
            reply.body = QStringLiteral("forum reply %1").arg(i);
            reply.timestamp = base.addSecs(i * 100 + 10);
            reply.threadRootId = root.eventId;
            events.append(reply);
        }
        mock()->resetTimelineForTest(room, events, 0);
        m_controller->thread()->openList(room);
        QTRY_VERIFY(m_controller->thread()->listOpen());
        auto *list = item("threadListView");
        QVERIFY(list);
        QTRY_VERIFY(list->isVisible());
        QTRY_COMPARE(list->property("count").toInt(), 40);
        QTRY_VERIFY(m_controller->thread()->threadList().size() == 40);
        QTRY_VERIFY(list->property("contentHeight").toReal() > list->height());

        const QString anchor = m_controller->thread()->threadList().at(15)
                                   .toMap().value(QStringLiteral("rootEventId")).toString();
        QVERIFY(!anchor.isEmpty());
        const qreal offset = 7;
        QQuickItem *firstItem = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT(([&] {
            QMetaObject::invokeMethod(list, "itemAtIndex",
                                      Q_RETURN_ARG(QQuickItem *, firstItem),
                                      Q_ARG(int, 0));
            return firstItem != nullptr;
        })(), 4000);
        QVERIFY(firstItem->height() > 0);
        QVERIFY(list->setProperty(
            "contentY", list->property("originY").toReal()
                            + 15 * (firstItem->height() + 1) + offset));
        QQuickItem *anchorItem = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT(([&] {
            QMetaObject::invokeMethod(list, "itemAtIndex",
                                      Q_RETURN_ARG(QQuickItem *, anchorItem),
                                      Q_ARG(int, 15));
            return anchorItem != nullptr;
        })(), 4000);
        QVERIFY(list->setProperty("contentY", anchorItem->y() + offset));
        QTest::qWait(50);

        const auto topRoot = [list] {
            int row = -1;
            if (!QMetaObject::invokeMethod(
                    list, "indexAt", Q_RETURN_ARG(int, row),
                    Q_ARG(qreal, list->width() / 2),
                    Q_ARG(qreal, list->property("contentY").toReal() + 1)))
                return QString();
            const QVariantList model = list->property("model").toList();
            if (row < 0 || row >= model.size())
                return QString();
            return model.at(row).toMap().value(QStringLiteral("rootEventId")).toString();
        };
        QTRY_COMPARE(topRoot(), anchor);

        QVariantList updated = m_controller->thread()->threadList();
        QVariantMap bumped = updated.at(30).toMap();
        bumped.insert(QStringLiteral("latestTimestamp"), base.addSecs(100000));
        bumped.insert(QStringLiteral("latestPreview"), QStringLiteral("fresh activity"));
        updated[30] = bumped;
        Q_EMIT mock()->threadListUpdated(room, updated, true, false);
        QTRY_VERIFY_WITH_TIMEOUT(qAbs([&] {
                                      const QVariantList model =
                                          list->property("model").toList();
                                      int row = -1;
                                      for (int i = 0; i < model.size(); ++i)
                                          if (model.at(i).toMap().value(
                                                  QStringLiteral("rootEventId")).toString()
                                                  == anchor)
                                              row = i;
                                      QQuickItem *keptItem = nullptr;
                                      if (row < 0
                                          || !QMetaObject::invokeMethod(
                                                  list, "itemAtIndex",
                                                  Q_RETURN_ARG(QQuickItem *, keptItem),
                                                  Q_ARG(int, row))
                                          || !keptItem)
                                          return -999.0;
                                      return list->property("contentY").toReal()
                                          - keptItem->y();
                                  }() - offset) <= 2.0,
                                 4000);

        m_controller->thread()->closeList();
        QTRY_VERIFY(!m_controller->thread()->listOpen());
        m_controller->thread()->openList(room);
        QTRY_VERIFY(m_controller->thread()->listOpen());
        QTRY_COMPARE(list->property("count").toInt(), 40);
        QTest::qWait(400);
        QVERIFY2(list->property("contentY").toReal() <= 2,
                 qPrintable(QStringLiteral("reopened list left scrolled at %1")
                                .arg(list->property("contentY").toReal())));
        QVERIFY2(topRoot() != anchor,
                 "the reopened list must not be scrolled to the old anchor row");
    }

    void panelStyleCanOpenThreadsInTheMainView()
    {
        openDevRoom();
        QVERIFY(m_controller->settings()->setProperty("threadPlacement", 1));
        const QString root = threadRoot();
        QVERIFY(QMetaObject::invokeMethod(
            m_controller, "showThread",
            Q_ARG(QString, QString::fromLatin1(kDevRoom)),
            Q_ARG(QString, root)));
        QTRY_VERIFY(m_controller->thread()->active());
        QTRY_VERIFY(!item("roomColumn")->isVisible());
        QCOMPARE(repliesIn(root).size(), 0);
    }

    void nhekoCompactPresetRendersSmallAvatarRows()
    {
        openDevRoom();
        QQuickItem *header = item("roomHeaderBand");
        QVERIFY(header);
        QTRY_COMPARE(header->height(), 60.0);
        const QString later = plainMessage(QStringLiteral("Shipped: smooth"));
        QTRY_VERIFY(rowHeight(later) > 0);
        QQuickItem *row = rowFor(later);
        QVERIFY(row);
        const qreal bodyPixelSizeBefore = [&] {
            const auto bodies = itemsNamed(QStringLiteral("messageBody"), row);
            return bodies.isEmpty() ? -1.0
                                    : bodies.first()->property("font")
                                          .value<QFont>().pixelSize() * 1.0;
        }();

        QVERIFY(m_controller->settings()->setProperty("layoutPreset", 1));
        QTRY_COMPARE(m_controller->settings()->property("messageLayout").toInt(), 3);
        QTRY_COMPARE(header->height(), 48.0);
        int identityRows = 0;
        int continuationRows = 0;
        for (const TimelineEvent &e : timeline()->events()) {
            QQuickItem *r = rowFor(e.eventId);
            if (!r || r->height() <= 0 || e.isVirtual())
                continue;
            const bool identity = r->property("showsIdentity").toBool();
            const auto gutter = itemsNamed(QStringLiteral("senderAvatar"), r);
            for (QQuickItem *g : gutter)
                QVERIFY2(!g->isVisible(), "Small avatars draws no gutter avatar");
            if (identity) {
                const auto head = itemsNamed(QStringLiteral("senderHeaderAvatar"), r);
                if (head.isEmpty())
                    continue;
                QVERIFY(head.first()->isVisible());
                QCOMPARE(head.first()->width(), 20.0);
                ++identityRows;
            } else if (r->property("messageTopSpacing").isValid()
                       && !r->property("isVirtualRow").toBool()) {
                QCOMPARE(r->property("messageTopSpacing").toReal(), 2.0);
                ++continuationRows;
            }
        }
        QVERIFY2(identityRows >= 2, qPrintable(QString::number(identityRows)));
        QVERIFY2(continuationRows >= 1, qPrintable(QString::number(continuationRows)));
        row = rowFor(later);
        const auto bodies = itemsNamed(QStringLiteral("messageBody"), row);
        if (bodyPixelSizeBefore > 0 && !bodies.isEmpty())
            QCOMPARE(bodies.first()->property("font").value<QFont>().pixelSize() * 1.0,
                     bodyPixelSizeBefore);

        QVERIFY(m_controller->settings()->setProperty("layoutPreset", 0));
        QTRY_COMPARE(m_controller->settings()->property("messageLayout").toInt(), 0);
        QTRY_COMPARE(header->height(), 60.0);
        QTRY_VERIFY(itemsNamed(QStringLiteral("senderHeaderAvatar")).isEmpty());
        QObject *theme = m_engine->singletonInstance<QObject *>(
            QStringLiteral("MatrixClient"), QStringLiteral("AppTheme"));
        QVERIFY(theme);
        QCOMPARE(theme->property("menuItemHeight").toInt(), 32);
        QCOMPARE(theme->property("dialogInset").toInt(), 20);
        QCOMPARE(theme->property("channelRowMinHeight").toInt(), 32);
    }

    void headerSwitchHidesThreadRepliesAndPersists()
    {
        setThreadStyle(1);
        openDevRoom();
        const QString root = threadRoot();
        const QStringList replies = repliesIn(root);
        const QString later = plainMessage(QStringLiteral("Shipped: smooth"));
        for (const QString &id : replies)
            QTRY_VERIFY(rowHeight(id) > 0);

        QQuickItem *toggle = item("threadRepliesToggleButton");
        QVERIFY(toggle);
        QTRY_VERIFY(toggle->property("available").toBool());
        clickHeaderAction("threadRepliesToggleButton", "roomHeaderOverflowButton",
                          "roomHeaderOverflowMenu", "overflowThreadReplies");
        QTRY_VERIFY(m_controller->settings()->property("hideThreadReplies").toBool());
        for (const QString &id : replies)
            QTRY_COMPARE(rowHeight(id), 0.0);
        QVERIFY(rowHeight(root) > 0);
        QVERIFY(rowHeight(later) > 0);
        {
            SettingsManager fresh;
            QVERIFY(fresh.property("hideThreadReplies").toBool());
        }

        clickThreadTag(root);
        QTRY_VERIFY(m_controller->thread()->active());
        QTRY_VERIFY(m_controller->thread()->model()->rowCount() >= replies.size());
        click(item("threadBackToRoomButton"));
        QTRY_VERIFY(!m_controller->thread()->active());
        for (const QString &id : replies)
            QTRY_COMPARE(rowHeight(id), 0.0);
        QTRY_VERIFY(rowHeight(later) > 0);

        clickHeaderAction("threadRepliesToggleButton", "roomHeaderOverflowButton",
                          "roomHeaderOverflowMenu", "overflowThreadReplies");
        QTRY_VERIFY(!m_controller->settings()->property("hideThreadReplies").toBool());
        for (const QString &id : replies)
            QTRY_VERIFY(rowHeight(id) > 0);
    }

    void narrowedComposerSendsIntoTheThread()
    {
        setThreadStyle(1);
        openDevRoom();
        const QString root = threadRoot();
        const QStringList replies = repliesIn(root);
        timeline()->setProperty("threadFilterRootId", root);
        QTRY_COMPARE(timeline()->property("threadFilterRootId").toString(), root);
        auto *editor = item("composerInput");
        QVERIFY(editor);
        QTRY_VERIFY(editor->hasActiveFocus());

        const int before = timeline()->events().size();
        const int roomSendsBefore = mock()->property("roomTextSends").toInt();
        type(QStringLiteral("into the thread"));
        QTest::keyClick(m_window, Qt::Key_Return);
        QTRY_COMPARE(timeline()->events().size(), before + 1);
        const TimelineEvent sent = timeline()->events().last();
        QCOMPARE(sent.body, QStringLiteral("into the thread"));
        QCOMPARE(sent.threadRootId, root);
        QCOMPARE(sent.replyToEventId, QString());
        QTRY_VERIFY(rowHeight(sent.eventId) > 0);
        QCOMPARE(m_controller->composer()->property("threadTargetRootId").toString(),
                 root);

        QVERIFY(QMetaObject::invokeMethod(rowFor(replies.first()), "beginReply",
                                          Q_ARG(QVariant, QVariant(replies.first()))));
        QTRY_VERIFY(m_controller->composer()->isReplying());
        editor->forceActiveFocus();
        type(QStringLiteral("agreed"));
        QTest::keyClick(m_window, Qt::Key_Return);
        QTRY_COMPARE(timeline()->events().size(), before + 2);
        const TimelineEvent reply = timeline()->events().last();
        QCOMPARE(reply.threadRootId, root);
        QCOMPARE(reply.replyToEventId, replies.first());
        QCOMPARE(mock()->property("roomTextSends").toInt(), roomSendsBefore);

        timeline()->setProperty("threadFilterRootId", QString());
        QTRY_COMPARE(m_controller->composer()->property("threadTargetRootId").toString(),
                     QString());
        editor->forceActiveFocus();
        type(QStringLiteral("room again"));
        QTest::keyClick(m_window, Qt::Key_Return);
        QTRY_COMPARE(timeline()->events().size(), before + 3);
        QCOMPARE(timeline()->events().last().threadRootId, QString());
        QCOMPARE(mock()->property("roomTextSends").toInt(), roomSendsBefore + 1);
    }

    void narrowedComposerSendsAttachmentsAndVoiceIntoTheThread()
    {
        setThreadStyle(1);
        openDevRoom();
        const QString root = threadRoot();
        timeline()->setProperty("threadFilterRootId", root);
        QTRY_COMPARE(m_controller->composer()->property("threadTargetRootId").toString(),
                     root);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString notes = dir.filePath(QStringLiteral("notes.txt"));
        {
            QFile f(notes);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("thread notes");
        }
        const int threadBefore = mock()->threadAttachmentCallsForTest();
        const int roomBefore = mock()->property("roomAttachmentCalls").toInt();
        m_controller->composer()->addAttachment(QUrl::fromLocalFile(notes));
        QTRY_VERIFY(m_controller->composer()->hasAttachments());
        m_controller->composer()->send();
        QTRY_COMPARE(mock()->threadAttachmentCallsForTest(), threadBefore + 1);
        QCOMPARE(mock()->property("roomAttachmentCalls").toInt(), roomBefore);

        const QString voice = dir.filePath(QStringLiteral("voice.ogg"));
        {
            QFile f(voice);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(QByteArray(512, 'v'));
        }
        m_controller->composer()->sendVoiceMessage(
            voice, QStringLiteral("audio/ogg"), 1500,
            QVariantList{ 10, 40, 20 });
        QTRY_COMPARE(mock()->property("threadVoiceCalls").toInt(), 1);
        QCOMPARE(mock()->property("roomAttachmentCalls").toInt(), roomBefore);
        QCOMPARE(timeline()->events().last().threadRootId, root);
    }

    void inlineComposerTargetPickerKeepsRoomInterleaved()
    {
        setThreadStyle(1);
        openDevRoom();
        const QString root = threadRoot();
        QVERIFY(!root.isEmpty());
        const QStringList replies = repliesIn(root);
        QVERIFY(!replies.isEmpty());
        const QString later = plainMessage(QStringLiteral("Shipped: smooth"));
        QVERIFY(!later.isEmpty());
        auto *chip = item("composerThreadTargetChip");
        QVERIFY(chip);
        QTRY_VERIFY(chip->isVisible());
        QCOMPARE(chip->property("text").toString(), QStringLiteral("Room"));

        QVERIFY(testsupport::clickWhenSettled(m_window, chip));
        auto *paneRoot = item("timelinePane");
        QVERIFY(paneRoot);
        QObject *menu = nullptr;
        QTRY_VERIFY((menu = paneRoot->findChild<QObject *>(
                         QStringLiteral("composerThreadTargetMenu"))) != nullptr);
        QTRY_VERIFY(menu->property("opened").toBool());
        QTRY_VERIFY(item("composerThreadTargetRoom"));
        QTRY_VERIFY(item("composerThreadTargetEntry"));
        auto *entry = item("composerThreadTargetEntry");
        QCOMPARE(entry->property("targetRootId").toString(), root);
        QVERIFY(!m_controller->thread()->listOpen());
        QTRY_VERIFY(entry->isVisible() && entry->isEnabled()
                    && entry->width() > 0 && entry->height() > 0);
        QSignalSpy firstTriggered(entry, SIGNAL(triggered()));
        QVERIFY(firstTriggered.isValid());
        QVERIFY(testsupport::clickWhenSettled(m_window, entry));
        QTRY_COMPARE(firstTriggered.count(), 1);
        auto *composer = m_controller->composer();
        QTRY_COMPARE(composer->property("threadTargetRootId").toString(), root);
        QTRY_VERIFY(!menu->property("visible").toBool());
        QCOMPARE(composer->property("sendThreadRootId").toString(), root);
        QVERIFY(chip->property("text").toString().contains(QStringLiteral("Should we backport")));
        QVERIFY(!m_controller->thread()->active());
        QCOMPARE(timeline()->property("threadFilterRootId").toString(), QString());
        QTRY_VERIFY(rowHeight(replies.first()) > 0);
        QTRY_VERIFY(rowHeight(later) > 0);
        QCOMPARE(mock()->property("unthreadedReadReceipts"), QVariant(true));

        QVERIFY(m_controller->settings()->setProperty("hideThreadReplies", true));
        QTRY_COMPARE(composer->property("threadTargetRootId").toString(), root);
        QCOMPARE(mock()->property("unthreadedReadReceipts"), QVariant(false));
        QVERIFY(m_controller->settings()->setProperty("hideThreadReplies", false));
        QTRY_COMPARE(mock()->property("unthreadedReadReceipts"), QVariant(true));

        mock()->clearClientRequestLogForTest();
        QVERIFY(testsupport::clickWhenSettled(m_window, chip));
        QTRY_VERIFY(menu->property("opened").toBool());
        QTRY_VERIFY(item("composerThreadTargetRoom"));
        QVERIFY(testsupport::clickWhenSettled(m_window, item("composerThreadTargetRoom")));
        QTRY_COMPARE(composer->property("threadTargetRootId").toString(), QString());
        QTRY_VERIFY(!menu->property("visible").toBool());
        QCOMPARE(chip->property("text").toString(), QStringLiteral("Room"));
        QTRY_VERIFY(item("composerInput")->hasActiveFocus());
        // Returning to the room releases the picker's list subscription.
        QVERIFY2(mock()->clientRequestLogForTest().contains(
                     QStringLiteral("closeThreadList")),
                 qPrintable(mock()->clientRequestLogForTest().join(QLatin1Char(' '))));
        QVERIFY(testsupport::clickWhenSettled(m_window, chip));
        QTRY_VERIFY(menu->property("opened").toBool());
        QTRY_VERIFY(item("composerThreadTargetEntry"));
        QVERIFY(testsupport::clickWhenSettled(m_window, item("composerThreadTargetEntry")));
        QTRY_COMPARE(composer->property("threadTargetRootId").toString(), root);
        QTRY_VERIFY(!menu->property("visible").toBool());
        QTRY_VERIFY(item("composerInput")->hasActiveFocus());

        chip->forceActiveFocus();
        QTest::keyClick(m_window, Qt::Key_Escape);
        QTRY_COMPARE(composer->property("threadTargetRootId").toString(), QString());
        QCOMPARE(chip->property("text").toString(), QStringLiteral("Room"));
        QCOMPARE(m_controller->currentRoomId(), QString::fromLatin1(kDevRoom));

        setThreadStyle(0);
        QTRY_VERIFY(!chip->isVisible());
        setThreadStyle(1);
        QTRY_VERIFY(chip->isVisible());
        timeline()->setProperty("threadFilterRootId", root);
        QTRY_VERIFY(!chip->isVisible());
        QCOMPARE(composer->property("threadTargetRootId").toString(), root);
        timeline()->setProperty("threadFilterRootId", QString());
        QTRY_VERIFY(chip->isVisible());
        QCOMPARE(composer->property("threadTargetRootId").toString(), QString());
    }

    void keyboardSelectInlineReplyTargetsRootAndResetsOnRoomSwitch()
    {
        setThreadStyle(1);
        openDevRoom();
        const QString root = threadRoot();
        QVERIFY(!root.isEmpty());
        const QStringList replies = repliesIn(root);
        QVERIFY(!replies.isEmpty());
        auto *view = item("timelineListView");
        auto *pane = item("timelinePane");
        auto *editor = item("composerInput");
        QVERIFY(view && pane && editor);
        auto *composer = m_controller->composer();
        view->forceActiveFocus();
        QVERIFY(pane->setProperty("keyboardSelectedEventId", replies.first()));
        QTest::keyClick(m_window, Qt::Key_T, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_COMPARE(composer->property("threadTargetRootId").toString(), root);
        QTRY_VERIFY(editor->hasActiveFocus());
        QVERIFY(!m_controller->thread()->active());
        QCOMPARE(timeline()->threadFilterRootId(), QString());

        QTest::keyClick(m_window, Qt::Key_T,
                        Qt::ControlModifier | Qt::AltModifier | Qt::ShiftModifier);
        QTRY_COMPARE(composer->property("sendThreadRootId").toString(), QString());
        QCOMPARE(m_controller->shortcuts()->setBinding(
                     QStringLiteral("thread.targetSelectedMessage"),
                     QStringLiteral("Ctrl+Alt+Shift+F7")), QString());
        view->forceActiveFocus();
        QVERIFY(pane->setProperty("keyboardSelectedEventId", root));
        QTest::keyClick(m_window, Qt::Key_F7,
                        Qt::ControlModifier | Qt::AltModifier | Qt::ShiftModifier);
        QTRY_COMPARE(composer->property("threadTargetRootId").toString(), root);
        QTRY_VERIFY(editor->hasActiveFocus());

        const QString otherRoom = QStringLiteral("!design-lounge:lightning.example");
        m_controller->openRoom(otherRoom);
        QTRY_COMPARE(m_controller->currentRoomId(), otherRoom);
        QTRY_COMPARE(composer->property("threadTargetRootId").toString(), QString());
        QCOMPARE(composer->property("sendThreadRootId").toString(), QString());
        QVERIFY(m_controller->thread()->threadList().isEmpty());
        openDevRoom();
        QCOMPARE(composer->property("threadTargetRootId").toString(), QString());
        QCOMPARE(item("composerThreadTargetChip")->property("text").toString(),
                 QStringLiteral("Room"));
    }

    void inlineComposerTargetPreservesDraftsAndInlineReplyRouting()
    {
        auto *settings = m_controller->settings();
        const QString userId = m_controller->auth()->currentUserId();
        QVERIFY(settings->saveSession(QStringLiteral("https://lightning.example"),
                                      userId, QStringLiteral("MOCKDEV"),
                                      QStringLiteral("mock-token-fixture")));
        QCOMPARE(settings->activeAccountUserId(), userId);
        setThreadStyle(1);
        openDevRoom();
        const QString root = threadRoot();
        QVERIFY(!root.isEmpty());
        const QStringList replies = repliesIn(root);
        QVERIFY(!replies.isEmpty());
        auto *composer = m_controller->composer();
        auto *bar = item("messageComposer");
        auto *chip = item("composerThreadTargetChip");
        QVERIFY(bar && chip);
        const auto choose = [&](const QString &id, bool fromMessage) {
            QVariant result;
            return QMetaObject::invokeMethod(bar, "chooseThreadTarget",
                       Q_RETURN_ARG(QVariant, result), Q_ARG(QVariant, QVariant(id)),
                       Q_ARG(QVariant, QVariant(fromMessage))) && result.toBool();
        };

        const QString roomId = QString::fromLatin1(kDevRoom);
        const QString threadId = MatrixClient::threadTimelineId(roomId, root);
        const RoomInfo room = mock()->roomInfo(roomId);
        QVERIFY(room.encryptionKnown && !room.encrypted);
        composer->setText(QStringLiteral("room draft"));
        QVERIFY(choose(root, true));
        QCOMPARE(composer->text(), QString());
        QCOMPARE(settings->roomDraft(roomId).value(QStringLiteral("text")).toString(),
                 QStringLiteral("room draft"));
        composer->setText(QStringLiteral("thread draft"));
        QVERIFY(choose(QString(), false));
        QCOMPARE(settings->roomDraft(threadId).value(QStringLiteral("text")).toString(),
                 QStringLiteral("thread draft"));
        QCOMPARE(composer->text(), QStringLiteral("room draft"));
        QVERIFY(choose(root, true));
        QCOMPARE(composer->text(), QStringLiteral("thread draft"));
        composer->clear();
        QVERIFY(choose(QString(), false));
        QCOMPARE(composer->text(), QStringLiteral("room draft"));
        composer->clear();

        composer->beginReply(replies.first(), QStringLiteral("Sender"),
                             QStringLiteral("Preview"), QString(), root);
        QCOMPARE(composer->property("threadTargetRootId").toString(), QString());
        QCOMPARE(composer->property("sendThreadRootId").toString(), root);
        QVERIFY(chip->property("text").toString().startsWith(QStringLiteral("Thread:")));
        composer->setText(QStringLiteral("implicit reply"));
        const int before = mock()->threadTextSendsForTest();
        composer->send();
        QTRY_COMPARE(mock()->threadTextSendsForTest(), before + 1);
        QCOMPARE(timeline()->events().last().threadRootId, root);
        QCOMPARE(timeline()->events().last().replyToEventId, replies.first());
        QCOMPARE(chip->property("text").toString(), QStringLiteral("Room"));

        composer->beginReply(replies.first(), QStringLiteral("Sender"),
                             QStringLiteral("Preview"), QString(), root);
        composer->setText(QStringLiteral("room instead"));
        QVERIFY(choose(QString(), false));
        QVERIFY(!composer->isReplying());
        QCOMPARE(composer->text(), QStringLiteral("room instead"));
        QCOMPARE(composer->property("sendThreadRootId").toString(), QString());
        composer->clear();
        QVERIFY(choose(root, true));
        composer->setText(QStringLiteral("thread draft before focus"));
        m_controller->thread()->openThread(QString::fromLatin1(kDevRoom), root);
        QTRY_VERIFY(m_controller->thread()->active());
        QCOMPARE(m_controller->thread()->text(), QStringLiteral("thread draft before focus"));
        QCOMPARE(composer->property("threadTargetRootId").toString(), QString());
        m_controller->thread()->setText(QString());
        m_controller->thread()->close();
        QTRY_VERIFY(!m_controller->thread()->active());
        QVERIFY(choose(root, true));
        QCOMPARE(composer->text(), QString());
        setThreadStyle(0);
        QTRY_COMPARE(composer->property("threadTargetRootId").toString(), QString());
        QVERIFY(!chip->isVisible());
    }

    void inlineComposerTargetRoutesEverySendKind_data()
    {
        QTest::addColumn<bool>("targeted");
        QTest::newRow("room") << false;
        QTest::newRow("thread") << true;
    }

    void inlineComposerTargetRoutesEverySendKind()
    {
        QFETCH(bool, targeted);
        setThreadStyle(1);
        openDevRoom();
        const QString root = threadRoot();
        QVERIFY(!root.isEmpty());
        const QStringList replies = repliesIn(root);
        QVERIFY(!replies.isEmpty());
        auto *composer = m_controller->composer();
        auto *bar = item("messageComposer");
        QVERIFY(bar);
        const QString expectedRoot = targeted ? root : QString();
        if (targeted) {
            auto *view = item("timelineListView");
            auto *pane = item("timelinePane");
            QVERIFY(view && pane);
            view->forceActiveFocus();
            QVERIFY(pane->setProperty("keyboardSelectedEventId", root));
            QTest::keyClick(m_window, Qt::Key_T,
                            Qt::ControlModifier | Qt::ShiftModifier);
        }
        QTRY_COMPARE(composer->property("sendThreadRootId").toString(), expectedRoot);
        QCOMPARE(timeline()->threadFilterRootId(), QString());
        QVERIFY(!m_controller->thread()->active());
        const int roomTexts = mock()->property("roomTextSends").toInt();
        const int threadTexts = mock()->threadTextSendsForTest();
        const int roomFiles = mock()->property("roomAttachmentCalls").toInt();
        const int threadFiles = mock()->threadAttachmentCallsForTest();
        const int roomVoices = mock()->property("roomVoiceCalls").toInt();
        const int threadVoices = mock()->property("threadVoiceCalls").toInt();
        const int polls = mock()->pollCreatesForTest();
        int count = timeline()->realEventCount();

        composer->setText(QStringLiteral("target plain"));
        composer->send();
        ++count;
        QTRY_COMPARE(timeline()->realEventCount(), count);
        QCOMPARE(timeline()->events().last().body, QStringLiteral("target plain"));
        QCOMPARE(timeline()->events().last().threadRootId, expectedRoot);
        QCOMPARE(timeline()->events().last().replyToEventId, QString());

        composer->sendPrepared(QStringLiteral("target rich"),
                               QStringLiteral("<b>target rich</b>"), {});
        ++count;
        QTRY_COMPARE(timeline()->realEventCount(), count);
        QCOMPARE(timeline()->events().last().body, QStringLiteral("target rich"));
        QCOMPARE(timeline()->events().last().threadRootId, expectedRoot);
        if (targeted) {
            QCOMPARE(mock()->lastThreadSendSpecForTest().value(QStringLiteral("html")).toString(),
                     QStringLiteral("<b>target rich</b>"));
        }
        QCOMPARE(mock()->property("roomTextSends").toInt(), roomTexts + (targeted ? 0 : 2));
        QCOMPARE(mock()->threadTextSendsForTest(), threadTexts + (targeted ? 2 : 0));

        const QString replyTo = targeted ? replies.first()
            : plainMessage(QStringLiteral("Shipped: smooth"));
        QVERIFY(!replyTo.isEmpty());
        composer->beginReply(replyTo, QStringLiteral("Sender"), QStringLiteral("Preview"),
                             QString(), expectedRoot);
        composer->setText(QStringLiteral("target reply"));
        composer->send();
        ++count;
        QTRY_COMPARE(timeline()->realEventCount(), count);
        QCOMPARE(timeline()->events().last().threadRootId, expectedRoot);
        QCOMPARE(timeline()->events().last().replyToEventId, replyTo);
        QCOMPARE(mock()->threadTextSendsForTest(), threadTexts + (targeted ? 3 : 0));
        QCOMPARE(composer->property("sendThreadRootId").toString(), expectedRoot);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString notes = dir.filePath(QStringLiteral("notes.txt"));
        {
            QFile f(notes);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("target notes");
        }
        composer->addAttachment(QUrl::fromLocalFile(notes));
        QTRY_VERIFY(composer->hasAttachments());
        composer->send();
        ++count;
        QTRY_COMPARE(timeline()->realEventCount(), count);
        QCOMPARE(timeline()->events().last().threadRootId, expectedRoot);
        QTRY_COMPARE(mock()->threadAttachmentCallsForTest(), threadFiles + (targeted ? 1 : 0));
        QCOMPARE(mock()->property("roomAttachmentCalls").toInt(), roomFiles + (targeted ? 0 : 1));

        const QString voice = dir.filePath(QStringLiteral("voice.ogg"));
        {
            QFile f(voice);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(QByteArray(512, 'v'));
        }
        composer->sendVoiceMessage(voice, QStringLiteral("audio/ogg"), 1500,
                                   QVariantList{10, 40, 20});
        ++count;
        QTRY_COMPARE(timeline()->realEventCount(), count);
        QCOMPARE(timeline()->events().last().threadRootId, expectedRoot);
        QCOMPARE(mock()->property("threadVoiceCalls").toInt(), threadVoices + (targeted ? 1 : 0));
        QCOMPARE(mock()->property("roomVoiceCalls").toInt(), roomVoices + (targeted ? 0 : 1));

        QVERIFY(composer->createPoll(QStringLiteral("Target poll?"),
                                     {QStringLiteral("Yes"), QStringLiteral("No")}, false, 1));
        ++count;
        QTRY_COMPARE(timeline()->realEventCount(), count);
        QCOMPARE(timeline()->events().last().type, TimelineEvent::Poll);
        QCOMPARE(timeline()->events().last().threadRootId, expectedRoot);
        QCOMPARE(mock()->pollCreatesForTest(), polls + 1);
        QCOMPARE(mock()->lastPollThreadRootForTest(), expectedRoot);

        m_controller->gifSend()->setLocalGifReader([](const QString &) {
            return QByteArray("GIF89a\x10\x00\x10\x00", 10);
        });
        const QVariantMap gif{
            {QStringLiteral("provider"), QStringLiteral("local")},
            {QStringLiteral("gifId"), QString(64, QLatin1Char('a'))},
            {QStringLiteral("gifWidth"), 16}, {QStringLiteral("gifHeight"), 16},
        };
        QSignalSpy gifSent(m_controller->gifSend(), &GifSendController::sendSucceeded);
        QVERIFY(QMetaObject::invokeMethod(bar, "onGifPicked", Q_ARG(QVariant, QVariant(gif))));
        QTRY_COMPARE(gifSent.count(), 1);
        QCOMPARE(gifSent.first().first().toBool(), targeted);
        ++count;
        QTRY_COMPARE(timeline()->realEventCount(), count);
        QCOMPARE(timeline()->events().last().type, TimelineEvent::Image);
        QCOMPARE(timeline()->events().last().threadRootId, expectedRoot);
        QCOMPARE(mock()->threadAttachmentCallsForTest(), threadFiles + (targeted ? 3 : 0));

        const QVariantMap sticker{
            {QStringLiteral("url"), QStringLiteral("mxc://lightning.example/target-sticker")},
            {QStringLiteral("body"), QStringLiteral("target sticker")},
            {QStringLiteral("shortcode"), QStringLiteral("target")},
            {QStringLiteral("mimetype"), QStringLiteral("image/png")},
            {QStringLiteral("isSticker"), true},
        };
        QVERIFY(QMetaObject::invokeMethod(bar, "onStickerPicked", Q_ARG(QVariant, QVariant(sticker))));
        ++count;
        QTRY_COMPARE(timeline()->realEventCount(), count);
        QCOMPARE(timeline()->events().last().type, TimelineEvent::Sticker);
        QCOMPARE(timeline()->events().last().threadRootId, expectedRoot);
        QCOMPARE(composer->property("threadTargetRootId").toString(), expectedRoot);
        QCOMPARE(timeline()->threadFilterRootId(), QString());
        QCOMPARE(mock()->property("unthreadedReadReceipts"), QVariant(true));
        QTRY_VERIFY(rowHeight(timeline()->events().last().eventId) > 0);
    }

    void automaticReceiptNeverCoversHiddenThreadReplies()
    {
        setThreadStyle(1);
        openDevRoom();
        const QString root = threadRoot();
        const QString later = plainMessage(QStringLiteral("Shipped: smooth"));
        timeline()->setProperty("threadFilterRootId", root);
        QTRY_COMPARE(timeline()->property("threadFilterRootId").toString(), root);
        auto *editor = item("composerInput");
        QTRY_VERIFY(editor->hasActiveFocus());
        type(QStringLiteral("newest is a reply"));
        QTest::keyClick(m_window, Qt::Key_Return);
        QTRY_COMPARE(timeline()->events().last().body,
                     QStringLiteral("newest is a reply"));
        const QString newestReply = timeline()->events().last().eventId;
        QCOMPARE(timeline()->events().last().threadRootId, root);
        QTRY_VERIFY(!newestReply.startsWith(QLatin1String("local:")));

        QCOMPARE(timeline()->latestReadableEventId(), QString());
        QCOMPARE(mock()->property("unthreadedReadReceipts"), QVariant(false));

        timeline()->setProperty("threadFilterRootId", QString());
        QTRY_COMPARE(timeline()->latestReadableEventId(), newestReply);
        QCOMPARE(mock()->property("unthreadedReadReceipts"), QVariant(true));

        QVERIFY(m_controller->settings()->setProperty("hideThreadReplies", true));
        QTRY_COMPARE(timeline()->latestReadableEventId(), later);
        QCOMPARE(mock()->property("unthreadedReadReceipts"), QVariant(false));
        QVERIFY(m_controller->settings()->setProperty("hideThreadReplies", false));
        QTRY_COMPARE(mock()->property("unthreadedReadReceipts"), QVariant(true));

        setThreadStyle(0);
        QCOMPARE(mock()->property("unthreadedReadReceipts"), QVariant(false));
    }

    static bool atBottomEdge(QQuickItem *list)
    {
        QVariant r;
        QMetaObject::invokeMethod(list, "atBottomEdge", Q_RETURN_ARG(QVariant, r));
        return r.toBool();
    }

    void aFollowedThreadStaysOnItsNewestReplyWhenARowGrowsByViewports()
    {
        QString root;
        openThreadPanel(&root);
        auto *list = item("threadReplyList");
        QVERIFY(list);
        QTRY_VERIFY(list->property("followLatest").toBool());
        QTRY_VERIFY(atBottomEdge(list));
        const int count = list->property("count").toInt();
        QVERIFY(count >= 2);
        for (int index : { count - 2, count - 1 }) {
            QQuickItem *row = nullptr;
            QVERIFY(QMetaObject::invokeMethod(list, "itemAtIndex",
                                              Q_RETURN_ARG(QQuickItem *, row),
                                              Q_ARG(int, index)));
            QVERIFY(row);
            row->setProperty("heightSeed",
                             row->implicitHeight() + 3 * list->height());
            row->setProperty("heightSeedActive", true);
            QTRY_VERIFY2(atBottomEdge(list),
                         qPrintable(QStringLiteral("row %1 grew by 3 viewports "
                                                   "and the thread left its "
                                                   "newest reply").arg(index)));
            QTest::qWait(300);
            QVERIFY(atBottomEdge(list));
        }
        QVERIFY(list->property("followLatest").toBool());
    }

    void aFollowedThreadStaysOnItsNewestReplyWhileRowsGrow()
    {
        QString root;
        openThreadPanel(&root);
        auto *list = item("threadReplyList");
        QVERIFY(list);
        QTRY_VERIFY(list->property("followLatest").toBool());
        QTRY_VERIFY(list->property("atYEnd").toBool());
        const int count = list->property("count").toInt();
        QVERIFY(count >= 2);
        QQuickItem *row = nullptr;
        QVERIFY(QMetaObject::invokeMethod(list, "itemAtIndex",
                                          Q_RETURN_ARG(QQuickItem *, row),
                                          Q_ARG(int, count - 2)));
        QVERIFY(row);
        const qreal natural = row->implicitHeight();
        row->setProperty("heightSeed", natural + list->height());
        row->setProperty("heightSeedActive", true);
        QTRY_VERIFY(list->property("contentHeight").toReal() > list->height() + 100);
        QTRY_VERIFY2(atBottomEdge(list),
                     "a followed thread must stay on its newest reply");
        QVERIFY(list->property("followLatest").toBool());
    }

    void scrollingAFollowedThreadUpIsNotSnappedBack()
    {
        QString root;
        openThreadPanel(&root);
        auto *list = item("threadReplyList");
        QVERIFY(list);
        QTRY_VERIFY(list->property("followLatest").toBool());
        QTRY_VERIFY(list->property("atYEnd").toBool());
        // The mock thread fits in the view; make it taller than the view so
        // there is somewhere to scroll (the pin keeps the end in view).
        const int count = list->property("count").toInt();
        QVERIFY(count >= 2);
        QQuickItem *row = nullptr;
        QVERIFY(QMetaObject::invokeMethod(list, "itemAtIndex",
                                          Q_RETURN_ARG(QQuickItem *, row),
                                          Q_ARG(int, count - 2)));
        QVERIFY(row);
        row->setProperty("heightSeed", row->implicitHeight() + list->height());
        row->setProperty("heightSeedActive", true);
        QTRY_VERIFY(list->property("contentHeight").toReal() > list->height() + 100);
        QTRY_VERIFY(atBottomEdge(list));
        const QPointF top = list->mapToScene(QPointF(list->width() / 2, 40));
        const QPointF bottom =
            list->mapToScene(QPointF(list->width() / 2, list->height() - 40));
        QTest::mousePress(m_window, Qt::LeftButton, {}, top.toPoint());
        for (int i = 1; i <= 10; ++i) {
            const QPointF p = top + (bottom - top) * (i / 10.0);
            QTest::mouseMove(m_window, p.toPoint(), 16);
        }
        QTest::mouseRelease(m_window, Qt::LeftButton, {}, bottom.toPoint(), 16);
        QTRY_VERIFY(!list->property("moving").toBool());
        QTest::qWait(400);
        QVERIFY2(!list->property("atYEnd").toBool(),
                 "a thread scrolled up must stay where the reader left it");
        QVERIFY(!list->property("followLatest").toBool());
    }

    void aReplyArrivingWhileInHistoryIsCountedNotJumpedTo()
    {
        QString root;
        openThreadPanel(&root);
        auto *list = item("threadReplyList");
        QVERIFY(list);
        QTRY_VERIFY(list->property("atYEnd").toBool());
        // Make the thread taller than the view so the top is genuinely in
        // history (the mock thread fits, so its top would also be its end).
        const int count = list->property("count").toInt();
        QVERIFY(count >= 2);
        QQuickItem *row = nullptr;
        QVERIFY(QMetaObject::invokeMethod(list, "itemAtIndex",
                                          Q_RETURN_ARG(QQuickItem *, row),
                                          Q_ARG(int, count - 2)));
        QVERIFY(row);
        row->setProperty("heightSeed", row->implicitHeight() + 2 * list->height());
        row->setProperty("heightSeedActive", true);
        QTRY_VERIFY(list->property("contentHeight").toReal() > list->height() * 2);
        QTRY_VERIFY(atBottomEdge(list));
        QTest::qWait(100);
        list->setProperty("followLatest", false);
        QVERIFY(QMetaObject::invokeMethod(list, "positionViewAtBeginning"));
        QTRY_VERIFY(!list->property("atYEnd").toBool());
        const qreal parkedAt = list->property("contentY").toReal()
                               - list->property("originY").toReal();
        const int readsBefore = mock()->markThreadReadCallsForTest();
        QQuickItem *pill = item("threadJumpToLatestButton");
        QVERIFY(pill);
        QTRY_VERIFY(pill->isVisible());

        m_controller->thread()->sendText(QStringLiteral("arrived below"));
        QTRY_COMPARE(list->property("unseenReplies").toInt(), 1);
        QVERIFY(!list->property("followLatest").toBool());
        QTest::qWait(300);
        const qreal nowAt = list->property("contentY").toReal()
                            - list->property("originY").toReal();
        QVERIFY2(qAbs(nowAt - parkedAt) < 1.0,
                 qPrintable(QStringLiteral("the reader must keep their place "
                                           "in the history: parked %1, now %2")
                                .arg(parkedAt).arg(nowAt)));
        QCOMPARE(mock()->markThreadReadCallsForTest(), readsBefore);

        click(pill);
        QTRY_VERIFY(list->property("followLatest").toBool());
        QTRY_COMPARE(list->property("unseenReplies").toInt(), 0);
        QTRY_VERIFY(!pill->isVisible());
    }

    void threadPanelOffersShortcodeCompletion()
    {
        QString root;
        openThreadPanel(&root);
        if (QTest::currentTestFailed())
            return;
        auto *editor = item("threadComposerInput");
        QVERIFY(editor);
        editor->forceActiveFocus();
        QTRY_VERIFY(editor->hasActiveFocus());
        type(QStringLiteral("hi :smil"));
        QObject *popup = objectNamed(QStringLiteral("threadEmojiCompletionPopup"));
        QVERIFY2(popup, "the thread composer has no shortcode completion popup");
        QTRY_VERIFY(popup->property("visible").toBool());
        QVERIFY(popup->property("count").toInt() > 0);
        QTest::keyClick(m_window, Qt::Key_Return);
        QTRY_VERIFY(!popup->property("visible").toBool());
        const QString text = editor->property("text").toString();
        QVERIFY2(!text.contains(QLatin1String(":smil")), qPrintable(text));
        QVERIFY2(text.startsWith(QLatin1String("hi ")) && text.size() > 3,
                 qPrintable(text));
        QCOMPARE(m_controller->thread()->property("text").toString(), text);

        type(QStringLiteral(":thumbsup: "));
        QTRY_VERIFY(!editor->property("text").toString().contains(
            QLatin1String(":thumbsup:")));
    }

    void threadShortcodeCompletionUsesSharedKeys()
    {
        QString root;
        openThreadPanel(&root);
        if (QTest::currentTestFailed())
            return;
        auto *shortcuts = m_controller->shortcuts();
        const auto restore = qScopeGuard([&] {
            shortcuts->resetToDefault(QStringLiteral("dialog.activate"));
            shortcuts->resetToDefault(QStringLiteral("dialog.close"));
        });
        QCOMPARE(shortcuts->setBinding(QStringLiteral("dialog.activate"),
                                      QStringLiteral("Ctrl+Shift+Y")), QString());
        QCOMPARE(shortcuts->setBinding(QStringLiteral("dialog.close"),
                                      QStringLiteral("Ctrl+Return")), QString());
        auto *editor = item("threadComposerInput");
        QVERIFY(editor);
        editor->forceActiveFocus();
        QTRY_VERIFY(editor->hasActiveFocus());
        type(QStringLiteral("hi :sm"));
        auto *popup = objectNamed(QStringLiteral("threadEmojiCompletionPopup"));
        QVERIFY(popup);
        QTRY_VERIFY(popup->property("visible").toBool());
        QVERIFY(popup->property("count").toInt() > 1);
        QTest::keyClick(m_window, Qt::Key_J, Qt::ControlModifier);
        QCOMPARE(popup->property("currentIndex").toInt(), 1);
        QTest::keyPress(m_window, Qt::Key_Return, Qt::ControlModifier);
        QTRY_VERIFY(!popup->property("visible").toBool());
        QKeyEvent repeat(QEvent::KeyPress, Qt::Key_Return, Qt::ControlModifier,
                         QStringLiteral("\r"), true);
        QCoreApplication::sendEvent(m_window, &repeat);
        QTest::keyRelease(m_window, Qt::Key_Return, Qt::ControlModifier);
        QCOMPARE(editor->property("text").toString(), QStringLiteral("hi :sm"));
        QVERIFY(editor->hasActiveFocus());
        type(QStringLiteral("i"));
        QTRY_VERIFY(popup->property("visible").toBool());
        const auto glyph = popup->property("completions").toList().value(0).toMap()
                               .value(QStringLiteral("emoji")).toString();
        QVERIFY(!glyph.isEmpty());
        QTest::keyClick(m_window, Qt::Key_Y, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(!popup->property("visible").toBool());
        const QString expected = QStringLiteral("hi ") + glyph + QLatin1Char(' ');
        QCOMPARE(m_controller->thread()->text(), expected);
        QCOMPARE(editor->property("cursorPosition").toInt(), expected.size());
        QVERIFY(editor->hasActiveFocus());
    }

    void threadPanelDoubleClickStartsAReply()
    {
        QString root;
        openThreadPanel(&root);
        if (QTest::currentTestFailed())
            return;
        auto *list = item("threadReplyList");
        QVERIFY(list);
        QQuickItem *row = nullptr;
        QString id;
        auto *model = m_controller->thread()->model();
        for (int r = model->rowCount() - 1; r >= 0 && !row; --r) {
            const QString candidate = model->eventIdAt(r);
            if (candidate.isEmpty() || candidate == root)
                continue;
            QVariant value;
            QMetaObject::invokeMethod(list, "positionViewAtIndex",
                                      Q_ARG(int, r), Q_ARG(int, 3));
            QTest::qWait(50);
            QQuickItem *found = nullptr;
            QMetaObject::invokeMethod(list, "itemAtIndex",
                                      Q_RETURN_ARG(QQuickItem *, found),
                                      Q_ARG(int, r));
            if (found && found->height() > 0) {
                row = found;
                id = candidate;
            }
        }
        QVERIFY(row);
        const auto bodies = itemsNamed(QStringLiteral("messageBody"), row);
        QVERIFY(!bodies.isEmpty());
        QQuickItem *body = bodies.first();
        auto *bubble = itemsNamed(QStringLiteral("messageContentColumn"), row).value(0);
        QVERIFY(bubble);
        QPointF point = body->mapToScene(QPointF(body->width() + 24,
                                                 body->height() / 2));
        if (bubble->mapFromScene(point).x() >= bubble->width() - 2)
            point = bubble->mapToScene(QPointF(bubble->width() - 6,
                                               bubble->mapFromScene(point).y()));
        QTest::mouseDClick(m_window, Qt::LeftButton, {}, point.toPoint());
        QTRY_COMPARE(m_controller->thread()->property("replyToEventId").toString(),
                     id);
    }

    void theCloseThreadShortcutClosesInBothPlacements()
    {
        auto *registry = m_controller->shortcuts();
        QVERIFY(registry);
        QCOMPARE(registry->setBinding(QStringLiteral("thread.close"),
                                      QStringLiteral("Ctrl+Alt+W")), QString());
        for (int placement : {0, 1}) {
            QVERIFY(m_controller->settings()->setProperty("threadPlacement", placement));
            QString root;
            openThreadPanel(&root);
            if (QTest::currentTestFailed())
                return;
            QVERIFY(m_controller->thread()->active());
            QTest::keyClick(m_window, Qt::Key_W,
                            Qt::ControlModifier | Qt::AltModifier);
            QTRY_COMPARE_WITH_TIMEOUT(m_controller->thread()->state(),
                                      ThreadController::Closed, 4000);
            QTRY_VERIFY(!item("threadPanel")->isVisible());
        }
    }

    void theCloseThreadShortcutYieldsToComposerTyping()
    {
        auto *registry = m_controller->shortcuts();
        QVERIFY(registry);
        QCOMPARE(registry->setBinding(QStringLiteral("thread.close"),
                                      QStringLiteral("Q")), QString());
        QString root;
        openThreadPanel(&root);
        if (QTest::currentTestFailed())
            return;
        auto *editor = item("threadComposerInput");
        QVERIFY(editor);
        editor->forceActiveFocus();
        QTRY_VERIFY(editor->hasActiveFocus());
        QTest::keyClick(m_window, Qt::Key_Q);
        QCOMPARE(editor->property("text").toString(), QStringLiteral("q"));
        QVERIFY(m_controller->thread()->active());
    }

    void theCloseThreadShortcutLeavesCtrlCopyToAFocusedTextField()
    {
        auto *registry = m_controller->shortcuts();
        QVERIFY(registry);
        QCOMPARE(registry->setBinding(QStringLiteral("thread.close"),
                                      QStringLiteral("Ctrl+C")), QString());
        QString root;
        openThreadPanel(&root);
        if (QTest::currentTestFailed())
            return;
        auto *editor = item("threadComposerInput");
        QVERIFY(editor);
        editor->forceActiveFocus();
        QTRY_VERIFY(editor->hasActiveFocus());
        type(QStringLiteral("copy me"));
        QVERIFY(QMetaObject::invokeMethod(editor, "selectAll"));
        QCOMPARE(editor->property("selectedText").toString(),
                 QStringLiteral("copy me"));
        QGuiApplication::clipboard()->setText(QStringLiteral("untouched"));
        QTest::keyClick(m_window, Qt::Key_C, Qt::ControlModifier);
        QCOMPARE(QGuiApplication::clipboard()->text(), QStringLiteral("copy me"));
        QVERIFY(m_controller->thread()->active());
    }

    void theCloseThreadShortcutLeavesCtrlCopyToSelectedMessageText()
    {
        auto *registry = m_controller->shortcuts();
        QVERIFY(registry);
        QCOMPARE(registry->setBinding(QStringLiteral("thread.close"),
                                      QStringLiteral("Ctrl+C")), QString());
        QVERIFY(m_controller->settings()->setProperty("threadPlacement", 1));
        QString root;
        openThreadPanel(&root);
        if (QTest::currentTestFailed())
            return;
        QQuickItem *body = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT(([&] {
            for (QQuickItem *candidate : itemsNamed(QStringLiteral("messageBody"))) {
                if (candidate->isVisible() && candidate->width() > 0) {
                    body = candidate;
                    return true;
                }
            }
            return false;
        })(), 4000);
        QVERIFY(body);
        QVERIFY(QMetaObject::invokeMethod(body, "select", Q_ARG(int, 0),
                                          Q_ARG(int, 5)));
        const QString selected = body->property("selectedText").toString();
        QVERIFY(!selected.isEmpty());
        body->forceActiveFocus();
        QTRY_VERIFY(body->hasActiveFocus());
        QGuiApplication::clipboard()->setText(QStringLiteral("untouched"));
        QTest::keyClick(m_window, Qt::Key_C, Qt::ControlModifier);
        QCOMPARE(QGuiApplication::clipboard()->text(), selected);
        QVERIFY(m_controller->thread()->active());
    }

    void theCloseThreadShortcutClosesWithNothingSelected()
    {
        auto *registry = m_controller->shortcuts();
        QVERIFY(registry);
        QCOMPARE(registry->setBinding(QStringLiteral("thread.close"),
                                      QStringLiteral("Ctrl+C")), QString());
        QString root;
        openThreadPanel(&root);
        if (QTest::currentTestFailed())
            return;
        auto *list = item("threadReplyList");
        QVERIFY(list);
        list->forceActiveFocus();
        QTRY_VERIFY(list->hasActiveFocus());
        QCOMPARE(list->property("selectedEventId").toString(), QString());
        QTest::keyClick(m_window, Qt::Key_C, Qt::ControlModifier);
        QTRY_COMPARE_WITH_TIMEOUT(m_controller->thread()->state(),
                                  ThreadController::Closed, 4000);
    }

    void threadPanelTakesTheSelectionAndComposerShortcuts()
    {
        QString root;
        openThreadPanel(&root);
        if (QTest::currentTestFailed())
            return;
        auto *list = item("threadReplyList");
        QVERIFY(list);
        QTest::keyClick(m_window, Qt::Key_Space,
                        Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(list->hasActiveFocus());
        auto *model = m_controller->thread()->model();
        const QString newest = model->eventIdAt(model->rowCount() - 1);
        QTRY_COMPARE(list->property("keyboardSelectedEventId").toString(), newest);
        QTest::keyClick(m_window, Qt::Key_K);
        const QString older = list->property("keyboardSelectedEventId").toString();
        QVERIFY(!older.isEmpty() && older != newest && older != root);
        QTest::keyClick(m_window, Qt::Key_J);
        QCOMPARE(list->property("keyboardSelectedEventId").toString(), newest);
        QTest::keyClick(m_window, Qt::Key_K);
        QTest::keyClick(m_window, Qt::Key_R);
        QTRY_COMPARE(m_controller->thread()->property("replyToEventId").toString(),
                     older);
        auto *editor = item("threadComposerInput");
        QTRY_VERIFY(editor->hasActiveFocus());
        QTest::keyClick(m_window, Qt::Key_W, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(list->hasActiveFocus());
        QTest::keyClick(m_window, Qt::Key_L, Qt::ControlModifier);
        QTRY_VERIFY(editor->hasActiveFocus());
    }

    // Latency sweep (perf-threads): every thread-surface interaction against
    // a room with ~5400 loaded rows. PERF: lines carry sync and settle times;
    // the fallback-id harvest is asserted structurally (bounded neighbours,
    // not the whole timeline).
    void threadSurfacePerfMeasurements()
    {
        const QString room = QStringLiteral("!dev:lightning.example");
        setThreadStyle(0);
        openDevRoom();
        const QDateTime base = QDateTime::currentDateTimeUtc().addSecs(-200000);
        QList<TimelineEvent> events;
        const auto plain = [&base](const QString &id, qint64 secs) {
            TimelineEvent e;
            e.eventId = id;
            e.itemId = QStringLiteral("uid-%1").arg(id);
            e.roomId = QStringLiteral("!dev:lightning.example");
            e.sender = QStringLiteral("@alice:mock.local");
            e.senderDisplayName = QStringLiteral("Alice");
            e.body = QStringLiteral("row %1 with ordinary text").arg(id);
            e.timestamp = base.addSecs(secs);
            return e;
        };
        for (int i = 0; i < 2500; ++i)
            events.append(plain(QStringLiteral("$p%1").arg(i), i));
        TimelineEvent rootA = plain(QStringLiteral("$bigA"), 2500);
        rootA.isThreadRoot = true;
        rootA.threadReplyCount = 200;
        rootA.threadLatestPreview = QStringLiteral("thread A latest");
        events.append(rootA);
        for (int r = 0; r < 200; ++r) {
            TimelineEvent reply = plain(QStringLiteral("$a%1").arg(r), 2501 + r);
            reply.threadRootId = QStringLiteral("$bigA");
            reply.body = QStringLiteral("thread A reply %1").arg(r);
            events.append(reply);
        }
        for (int i = 0; i < 2300; ++i)
            events.append(plain(QStringLiteral("$q%1").arg(i), 3000 + i));
        TimelineEvent rootB = plain(QStringLiteral("$bigB"), 5400);
        rootB.isThreadRoot = true;
        rootB.threadReplyCount = 80;
        rootB.threadLatestPreview = QStringLiteral("thread B latest");
        events.append(rootB);
        for (int r = 0; r < 80; ++r) {
            TimelineEvent reply = plain(QStringLiteral("$b%1").arg(r), 5401 + r);
            reply.threadRootId = QStringLiteral("$bigB");
            reply.body = QStringLiteral("thread B reply %1").arg(r);
            events.append(reply);
        }
        for (int i = 0; i < 200; ++i)
            events.append(plain(QStringLiteral("$t%1").arg(i), 5500 + i));
        mock()->resetTimelineForTest(room, events, 0);
        QTRY_VERIFY(timeline()->realEventCount() > 5000);
        auto *view = item("timelineListView");
        QVERIFY(view);
        QTRY_VERIFY(view->property("presentationReady").toBool());
        QTest::qWait(100);

        const auto settle = [](QElapsedTimer &timer) {
            return static_cast<long long>(timer.elapsed());
        };

        // Open from the root's summary card, as a click does.
        {
            QVariant row;
            QVERIFY(QMetaObject::invokeMethod(
                view, "viewRowForStableId", Q_RETURN_ARG(QVariant, row),
                Q_ARG(QVariant, QVariant(QStringLiteral("$bigA")))));
            QVERIFY(QMetaObject::invokeMethod(view, "ensureMessageVisible",
                                              Q_ARG(QVariant, row)));
            QQuickItem *card = nullptr;
            QTRY_VERIFY_WITH_TIMEOUT(([&] {
                if (QQuickItem *rowItem = rowFor(QStringLiteral("$bigA"))) {
                    const auto cards = itemsNamed(
                        QStringLiteral("threadSummaryCard"), rowItem);
                    if (!cards.isEmpty() && cards.first()->isVisible()
                        && cards.first()->isEnabled()) {
                        card = cards.first();
                        const QPointF centre = card->mapToScene(QPointF(
                            card->width() / 2, card->height() / 2));
                        return view->contains(view->mapFromScene(centre));
                    }
                }
                return false;
            })(), 8000);
            QElapsedTimer timer;
            timer.start();
            click(card);
            const long long syncMs = settle(timer);
            QTRY_VERIFY(m_controller->thread()->active());
            QTRY_COMPARE(m_controller->thread()->rootEventId(),
                         QStringLiteral("$bigA"));
            QTRY_VERIFY(m_controller->thread()->model()->rowCount() > 150);
            qInfo("PERF openFromSummaryCard syncMs=%lld settleMs=%lld",
                  syncMs, settle(timer));
        }

        // Switch threads while one is open.
        {
            QElapsedTimer timer;
            timer.start();
            m_controller->thread()->openThread(room,
                                               QStringLiteral("$bigB"));
            const long long syncMs = settle(timer);
            QTRY_COMPARE(m_controller->thread()->rootEventId(),
                         QStringLiteral("$bigB"));
            QTRY_COMPARE(m_controller->thread()->state(),
                         ThreadController::Ready);
            qInfo("PERF switchThread syncMs=%lld settleMs=%lld", syncMs,
                  settle(timer));
        }

        // Close the side panel with a draft in the composer.
        {
            QVERIFY(m_controller->thread()->setProperty(
                "text", QStringLiteral("a draft that close must keep")));
            QElapsedTimer timer;
            timer.start();
            QMetaObject::invokeMethod(m_controller->thread(), "close");
            const long long syncMs = settle(timer);
            QTRY_COMPARE(m_controller->thread()->state(),
                         ThreadController::Closed);
            QTRY_VERIFY(!item("threadPanel")->isVisible());
            qInfo("PERF closeSideWithDraft syncMs=%lld settleMs=%lld",
                  syncMs, settle(timer));
        }

        // Main-view open from a scrolled-back position: the return snapshot
        // harvest must stay bounded to the nearest neighbours.
        {
            QVERIFY(m_controller->settings()->setProperty(
                "threadPlacement", 1));
            QVariant row;
            QVERIFY(QMetaObject::invokeMethod(
                view, "viewRowForStableId", Q_RETURN_ARG(QVariant, row),
                Q_ARG(QVariant, QVariant(QStringLiteral("$p2400")))));
            QVERIFY(QMetaObject::invokeMethod(view, "noteReaderTookControl"));
            QVERIFY(view->setProperty("stickToBottom", false));
            QVERIFY(QMetaObject::invokeMethod(
                view, "positionViewAtViewRow", Q_ARG(QVariant, row),
                Q_ARG(QVariant, false)));
            QTest::qWait(50);
            QVERIFY(!view->property("stickToBottom").toBool());
            QElapsedTimer timer;
            timer.start();
            m_controller->thread()->openThread(room,
                                               QStringLiteral("$bigA"));
            const long long syncMs = settle(timer);
            QTRY_COMPARE(m_controller->thread()->rootEventId(),
                         QStringLiteral("$bigA"));
            QTRY_COMPARE(m_controller->thread()->state(),
                         ThreadController::Ready);
            qInfo("PERF openMainView syncMs=%lld settleMs=%lld", syncMs,
                  settle(timer));

            QQuickItem *paneRoot = item("threadPanel");
            while (paneRoot
                   && paneRoot->metaObject()->indexOfProperty(
                          "threadReturnSnapshot")
                          < 0)
                paneRoot = paneRoot->parentItem();
            QVERIFY(paneRoot);
            const QVariantMap snapshot =
                paneRoot->property("threadReturnSnapshot").toMap();
            QVERIFY(!snapshot.value(QStringLiteral("eventId"))
                         .toString()
                         .isEmpty());
            const QVariantList fallback =
                snapshot.value(QStringLiteral("fallbackEventIds")).toList();
            qInfo("PERF threadReturnFallbackIds size=%lld",
                  static_cast<long long>(fallback.size()));
            QVERIFY2(fallback.size() <= 64,
                     qPrintable(QStringLiteral("fallbackEventIds=%1 for %2 "
                                               "loaded rows")
                                    .arg(fallback.size())
                                    .arg(timeline()->rowCount())));
            const int anchorRow = timeline()->rowForStableId(
                snapshot.value(QStringLiteral("eventId")).toString());
            QVERIFY(anchorRow > 0);
            QStringList expected;
            for (int distance = 1; distance <= 3; ++distance) {
                const QString older = timeline()->eventIdAt(anchorRow - distance);
                if (!older.isEmpty())
                    expected.append(older);
                const QString newer = timeline()->eventIdAt(anchorRow + distance);
                if (!newer.isEmpty())
                    expected.append(newer);
            }
            QStringList actual;
            for (int i = 0; i < qMin(6, fallback.size()); ++i)
                actual.append(fallback.at(i).toString());
            QCOMPARE(actual, expected);

            QElapsedTimer harvest;
            harvest.start();
            QVariant harvested;
            QVERIFY(QMetaObject::invokeMethod(
                view, "threadReturnFallbackIds",
                Q_RETURN_ARG(QVariant, harvested),
                Q_ARG(QVariant, snapshot)));
            qInfo("PERF threadReturnFallbackHarvest ms=%lld size=%lld",
                  static_cast<long long>(harvest.elapsed()),
                  static_cast<long long>(harvested.toList().size()));
            QVERIFY(harvested.toList().size() <= 64);

            QElapsedTimer closeTimer;
            closeTimer.start();
            QMetaObject::invokeMethod(m_controller->thread(), "close");
            const long long closeSyncMs = settle(closeTimer);
            QTRY_COMPARE(m_controller->thread()->state(),
                         ThreadController::Closed);
            QTRY_VERIFY(!item("threadPanel")->isVisible());
            qInfo("PERF closeMainView syncMs=%lld settleMs=%lld",
                  closeSyncMs, settle(closeTimer));
        }

        // Thread list open/close.
        {
            QElapsedTimer timer;
            timer.start();
            m_controller->thread()->openList(room);
            const long long syncMs = settle(timer);
            QTRY_VERIFY(m_controller->thread()->listOpen());
            QTRY_VERIFY(item("threadListView")->property("count").toInt() >= 2);
            qInfo("PERF openList syncMs=%lld settleMs=%lld", syncMs,
                  settle(timer));
            QElapsedTimer closeTimer;
            closeTimer.start();
            QMetaObject::invokeMethod(m_controller->thread(), "closeList");
            const long long closeSyncMs = settle(closeTimer);
            QTRY_VERIFY(!m_controller->thread()->listOpen());
            qInfo("PERF closeList syncMs=%lld settleMs=%lld", closeSyncMs,
                  settle(closeTimer));
        }

        // Inline thread style switch on the same loaded room.
        {
            QElapsedTimer timer;
            timer.start();
            QVERIFY(m_controller->settings()->setProperty("threadStyle", 1));
            QTRY_VERIFY(timeline()->property("threadRepliesInline").toBool());
            QTRY_VERIFY(view->property("presentationReady").toBool());
            qInfo("PERF inlineStyleSwitch settleMs=%lld",
                  static_cast<long long>(timer.elapsed()));
        }
    }
};

QTEST_MAIN(ThreadStyleQmlTest)
#include "ThreadStyleQmlTest.moc"
