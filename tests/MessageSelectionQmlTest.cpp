#include <QtTest/QtTest>
#include <QClipboard>
#include <QDateTime>
#include <QDesktopServices>
#include <QGuiApplication>
#include <QJSValue>
#include <QLocale>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QScopeGuard>
#include <QFile>
#include <QTemporaryDir>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>

#include "app/AppController.h"
#include "app/ForwardController.h"
#include "app/BulkRedactionController.h"
#include "app/SettingsManager.h"
#include "app/ShortcutRegistry.h"
#include "auth/AuthManager.h"
#include "matrix/MockMatrixClient.h"
#include "matrix/TimelineEvent.h"
#include "models/QuickSwitcherModel.h"
#include "models/MessageComposer.h"
#include "models/PaginationController.h"
#include "models/RoomListModel.h"
#include "models/TimelineModel.h"
#include "models/ReverseListProxyModel.h"
#include "threads/ThreadController.h"

class SelectionUrlSink : public QObject
{
    Q_OBJECT
public:
    QList<QUrl> opened;
public Q_SLOTS:
    void open(const QUrl &url) { opened.append(url); }
};

class DeferredRedactionClient : public MockMatrixClient
{
public:
    using MockMatrixClient::MockMatrixClient;
    QStringList requestedIds;
    void redactEvent(const QString &, const QString &eventId,
                     const QString &) override
    {
        requestedIds.append(eventId);
    }
};

class MessageSelectionQmlTest : public QObject
{
    Q_OBJECT

    QTemporaryDir m_home;
    AppController *m_controller = nullptr;
    QQmlEngine *m_engine = nullptr;
    QQuickWindow *m_window = nullptr;

    QQuickItem *item(const char *name) const
    {
        const QString objectName = QString::fromLatin1(name);
        const auto matches = itemsNamed(objectName);
        if (!matches.isEmpty())
            return matches.first();
        return m_window->findChild<QQuickItem *>(objectName);
    }

    static void collectItems(QQuickItem *root, const QString &name,
                             QList<QQuickItem *> &out)
    {
        if (root->objectName() == name)
            out.append(root);
        for (QQuickItem *child : root->childItems())
            collectItems(child, name, out);
    }

    QList<QQuickItem *> itemsNamed(const QString &name) const
    {
        QList<QQuickItem *> out;
        collectItems(m_window->contentItem(), name, out);
        return out;
    }

    QObject *switcher() const
    {
        const auto objects = m_window->findChildren<QObject *>();
        for (QObject *object : objects) {
            if (QByteArray(object->metaObject()->className())
                    .startsWith("QuickSwitcher"))
                return object;
        }
        return nullptr;
    }

    void openSwitcher()
    {
        QTest::keyClick(m_window, Qt::Key_K, Qt::ControlModifier);
        QTRY_VERIFY(switcher()->property("opened").toBool());
        QTRY_VERIFY(item("quickSwitcherField")->hasActiveFocus());
    }

    int resultRow(bool invite = false, bool space = false) const
    {
        auto *model = m_controller->quickSwitcher();
        for (int row = 0; row < model->rowCount(); ++row) {
            const QVariantMap result = model->resultAt(row);
            if (result.value(QStringLiteral("isInvite")).toBool() == invite
                && result.value(QStringLiteral("isSpace")).toBool() == space)
                return row;
        }
        return -1;
    }

private:
    void openJoinedRoom()
    {
        openSwitcher();
        const int row = resultRow();
        QVERIFY(row >= 0);
        QVERIFY(item("quickSwitcherList")->setProperty("currentIndex", row));
        const QString roomId = m_controller->quickSwitcher()->resultAt(row)
                                   .value(QStringLiteral("roomId")).toString();
        QTest::keyClick(m_window, Qt::Key_Return);
        QTRY_COMPARE(m_controller->currentRoomId(), roomId);
        QTRY_VERIFY(item("composerInput")->hasActiveFocus());
        QTRY_VERIFY(m_controller->timeline()->realEventCount() > 2);
        QTest::qWait(300);
    }

    void switchToRoom(const QString &roomId)
    {
        openSwitcher();
        int row = -1;
        for (int i = 0; i < m_controller->quickSwitcher()->rowCount(); ++i) {
            if (m_controller->quickSwitcher()->resultAt(i)
                    .value(QStringLiteral("roomId")).toString() == roomId) {
                row = i;
                break;
            }
        }
        QVERIFY(row >= 0);
        QVERIFY(item("quickSwitcherList")->setProperty("currentIndex", row));
        QTest::keyClick(m_window, Qt::Key_Return);
        QTRY_COMPARE(m_controller->currentRoomId(), roomId);
    }

    static QStringList rangeIds(QObject *view)
    {
        QVariant value = view->property("messageRangeIds");
        if (value.userType() == qMetaTypeId<QJSValue>())
            value = value.value<QJSValue>().toVariant();
        return value.toStringList();
    }

    static QString expectedBlocks(TimelineModel *model, const QStringList &ids,
                                  const QString &timeFormat,
                                  const QString &tail = {}, const QString &head = {})
    {
        QString out;
        QString sender;
        QDate day;
        int lastRow = -1;
        for (int i = 0; i < ids.size(); ++i) {
            int row = -1;
            for (int r = 0; r < model->rowCount(); ++r)
                if (model->eventIdAt(r) == ids.at(i))
                    row = r;
            if (row < 0 || row <= lastRow)
                return {};
            lastRow = row;
            const QModelIndex idx = model->index(row, 0);
            QString text = model->visibleTextForEvent(ids.at(i));
            if (i == 0 && !tail.isEmpty())
                text = tail;
            if (i == ids.size() - 1 && !head.isEmpty())
                text = head;
            const QDateTime when =
                model->data(idx, TimelineModel::TimestampRole).toDateTime().toLocalTime();
            const QString from = model->data(idx, TimelineModel::SenderRole).toString();
            if (out.isEmpty() || from != sender || when.date() != day) {
                if (!out.isEmpty())
                    out += QLatin1Char('\n');
                out += model->data(idx, TimelineModel::SenderDisplayNameRole).toString()
                       + QStringLiteral(" \u2014 ")
                       + when.toString(when.date() == QDate::currentDate()
                                           ? timeFormat
                                           : QStringLiteral("yyyy-MM-dd ") + timeFormat)
                       + QLatin1Char('\n');
                sender = from;
                day = when.date();
            }
            out += text + QLatin1Char('\n');
        }
        out.chop(1);
        return out;
    }

    QList<QQuickItem *> bodiesOnScreen() const
    {
        QList<QQuickItem *> bodies;
        const QRectF view = item("timelineListView")->mapRectToScene(
            QRectF(0, 0, item("timelineListView")->width(),
                   item("timelineListView")->height()));
        for (QQuickItem *body : itemsNamed(QStringLiteral("messageBody"))) {
            const QRectF r = body->mapRectToScene(
                QRectF(0, 0, body->width(), body->height()));
            if (body->isVisible() && r.height() > 4 && view.contains(r)
                && body->property("selectByMouse").toBool())
                bodies.append(body);
        }
        std::sort(bodies.begin(), bodies.end(), [](QQuickItem *a, QQuickItem *b) {
            return a->mapToScene({}).y() < b->mapToScene({}).y();
        });
        return bodies;
    }

    static QPoint scenePoint(QQuickItem *body, qreal x, qreal y)
    {
        return body->mapToScene(QPointF(x, y)).toPoint();
    }

    // Beside a message's text, where a click lands on the view itself.
    QPoint besideText(QQuickItem *body) const
    {
        auto *list = item("timelineListView");
        const qreal right = list->mapToScene(QPointF(list->width() - 160, 0)).x();
        const QPointF p = body->mapToScene(QPointF(body->width() + 30, body->height() / 2));
        return QPoint(int(std::min(p.x(), right)), int(p.y()));
    }

    static QPoint leftOfText(QQuickItem *body)
    {
        return scenePoint(body, -3, 3);
    }

    static int posAt(QQuickItem *body, const QPointF &local)
    {
        int pos = -1;
        QMetaObject::invokeMethod(body, "positionAt", Q_RETURN_ARG(int, pos),
                                  Q_ARG(qreal, local.x()), Q_ARG(qreal, local.y()));
        return pos;
    }

    static QQuickItem *firstLongBody(const QList<QQuickItem *> &bodies)
    {
        for (QQuickItem *candidate : bodies) {
            if (candidate->property("length").toInt() >= 12)
                return candidate;
        }
        return nullptr;
    }

    QList<QQuickItem *> threadBodiesOnScreen(QQuickItem *list) const
    {
        QList<QQuickItem *> bodies;
        const QRectF view = list->mapRectToScene(QRectF(0, 0, list->width(), list->height()));
        for (QQuickItem *body : itemsNamed(QStringLiteral("messageBody"))) {
            bool inside = false;
            for (QQuickItem *p = body; p; p = p->parentItem()) {
                if (p == list) {
                    inside = true;
                    break;
                }
            }
            if (!inside || !body->isVisible() || body->height() <= 4
                || !body->property("selectByMouse").toBool())
                continue;
            const QRectF r = body->mapRectToScene(QRectF(0, 0, body->width(), body->height()));
            if (view.contains(r))
                bodies.append(body);
        }
        std::sort(bodies.begin(), bodies.end(), [](QQuickItem *a, QQuickItem *b) {
            return a->mapToScene({}).y() < b->mapToScene({}).y();
        });
        return bodies;
    }

    QString otherJoinedRoom(const QString &roomId) const
    {
        auto *rooms = m_controller->roomList();
        for (int row = 0; row < rooms->rowCount(); ++row) {
            const QString candidate = rooms->data(rooms->index(row),
                                               RoomListModel::RoomIdRole).toString();
            const auto result = rooms->findRoom(candidate);
            if (result.value(QStringLiteral("membership")).toString()
                    == QStringLiteral("joined")
                && !result.value(QStringLiteral("isSpace")).toBool()
                && candidate != roomId)
                return candidate;
        }
        return QString();
    }

    static QString topEventId(QQuickItem *view)
    {
        QVariant row;
        if (!QMetaObject::invokeMethod(view, "viewRowAtPhysicalTop",
                                       Q_RETURN_ARG(QVariant, row)))
            return QString();
        QVariant eventId;
        if (!QMetaObject::invokeMethod(view, "eventIdAtViewRow",
                                       Q_RETURN_ARG(QVariant, eventId),
                                       Q_ARG(QVariant, row)))
            return QString();
        return eventId.toString();
    }

    static bool rowIntersectsViewport(QQuickItem *view, const QString &eventId)
    {
        QVariant row;
        if (!QMetaObject::invokeMethod(view, "viewRowForStableId",
                                       Q_RETURN_ARG(QVariant, row),
                                       Q_ARG(QVariant, QVariant(eventId))))
            return false;
        QVariant visible;
        if (!QMetaObject::invokeMethod(view, "messageIntersectsViewport",
                                       Q_RETURN_ARG(QVariant, visible),
                                       Q_ARG(QVariant, row)))
            return false;
        return visible.toBool();
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_home.isValid());
        qputenv("XDG_CONFIG_HOME", (m_home.path() + "/config").toUtf8());
        qputenv("XDG_DATA_HOME", (m_home.path() + "/data").toUtf8());
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(QStringLiteral("composer-focus-test"));
    }

    void init()
    {
        QSettings().clear();
        m_controller = new AppController(AppController::MockBackend, true);
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        mock->setScreenshotDemoMode(true);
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
    width: 1100
    height: 800
    visible: true
    MainScreen { anchors.fill: parent }
}
)QML", QUrl(QStringLiteral("composer-focus-scene.qml")));
        QObject *root = scene.create();
        QVERIFY2(root, qPrintable(scene.errorString()));
        m_window = qobject_cast<QQuickWindow *>(root);
        QVERIFY(m_window);
        m_window->requestActivate();
        QVERIFY(QTest::qWaitForWindowExposed(m_window));
        QVERIFY(switcher());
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

    void resumeShortcutLeavesComposeWithoutLosingTheDraft_data()
    {
        QTest::addColumn<QString>("mode");
        QTest::newRow("markdown") << QStringLiteral("markdown");
        QTest::newRow("rich") << QStringLiteral("rich");
    }

    void resumeShortcutLeavesComposeWithoutLosingTheDraft()
    {
        QFETCH(QString, mode);
        openJoinedRoom();
        QVERIFY(m_controller->settings()->setProperty("composerMode", mode));
        m_controller->composer()->setText(QStringLiteral("keep this draft"));
        auto *editor = item(mode == QStringLiteral("rich")
                                ? "composerRichInput" : "composerInput");
        QVERIFY(editor);
        editor->forceActiveFocus();
        QTRY_VERIFY(editor->property("text").toString().contains("keep this draft"));
        const QString draft = m_controller->composer()->text();
        QTRY_VERIFY(editor->hasActiveFocus());
        QVERIFY(item("timelinePane")->property("timelineFocusable").toBool());
        QTest::keyClick(m_window, Qt::Key_W, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(item("timelineListView")->hasActiveFocus());
        QCOMPARE(m_controller->composer()->text(), draft);
        QVERIFY(!item("timelinePane")->property("keyboardSelectedEventId")
                     .toString().isEmpty());
        QTest::keyClick(m_window, Qt::Key_L, Qt::ControlModifier);
        QTRY_VERIFY(editor->hasActiveFocus());
        QTRY_COMPARE(item("timelinePane")->property("keyboardSelectedEventId")
                         .toString(), QString());
        QCOMPARE(m_controller->composer()->text(), draft);
        QTest::keyClick(m_window, Qt::Key_Space,
                       Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(item("timelineListView")->hasActiveFocus());
        QTRY_VERIFY(!item("timelinePane")->property("keyboardSelectedEventId")
                         .toString().isEmpty());
    }

    void invalidReplyTargetsAreSkipped_data()
    {
        QTest::addColumn<QString>("kind");
        for (const auto &kind : {"redacted", "local", "state", "call"})
            QTest::newRow(kind) << QString::fromLatin1(kind);
    }

    void invalidReplyTargetsAreSkipped()
    {
        QFETCH(QString, kind);
        openJoinedRoom();
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        TimelineEvent event;
        event.eventId = kind == "local" ? "local:review" : "$review-invalid";
        event.sender = "@peer:example.org";
        event.body = "Not a reply target";
        event.timestamp = QDateTime::currentDateTimeUtc();
        event.redacted = kind == "redacted";
        event.isLocalEcho = kind == "local";
        if (kind == "state") event.type = TimelineEvent::StateChange;
        if (kind == "call") event.type = TimelineEvent::CallEvent;
        mock->appendEventForTest(m_controller->currentRoomId(), event);
        QTest::qWait(100);
        QTest::keyClick(m_window, Qt::Key_Space,
                       Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(item("timelineListView")->hasActiveFocus());
        QTRY_VERIFY(!item("timelineListView")->property("enteringMessageNavigation").toBool());
        const auto selected = item("timelinePane")->property("keyboardSelectedEventId").toString();
        QVERIFY(!selected.isEmpty());
        QVERIFY(selected != event.eventId);
        QTest::keyClick(m_window, Qt::Key_J);
        QCOMPARE(item("timelinePane")->property("keyboardSelectedEventId").toString(), selected);
    }

    void selectionEscapesAnExcludedViewport_data()
    {
        QTest::addColumn<bool>("older");
        QTest::newRow("older") << true;
        QTest::newRow("newer") << false;
    }

    void selectionEscapesAnExcludedViewport()
    {
        QFETCH(bool, older);
        openJoinedRoom();
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QList<TimelineEvent> events;
        for (int i = 0; i < 3; ++i) {
            TimelineEvent event;
            event.eventId = QStringLiteral("$excluded-viewport-%1").arg(i);
            event.sender = "@peer:example.org";
            event.body = "Selection boundary";
            event.timestamp = QDateTime::currentDateTimeUtc().addSecs(i);
            if (i == 1)
                event.type = TimelineEvent::CallEvent;
            events.append(event);
        }
        Q_EMIT mock->eventsInsertedAt(m_controller->currentRoomId(),
                                      m_controller->timeline()->events().size(), events);
        QTest::keyClick(m_window, Qt::Key_Space,
                       Qt::ControlModifier | Qt::ShiftModifier);
        auto *view = item("timelineListView");
        auto *pane = item("timelinePane");
        QTRY_VERIFY(view->hasActiveFocus());
        QTRY_VERIFY(!item("timelineListView")->property("enteringMessageNavigation").toBool());
        QVariant row, value;
        QVERIFY(QMetaObject::invokeMethod(view, "viewRowForStableId",
            Q_RETURN_ARG(QVariant, row), Q_ARG(QVariant, QVariant(events.at(1).eventId))));
        QVERIFY(QMetaObject::invokeMethod(view, "itemAtViewRow",
            Q_RETURN_ARG(QVariant, value), Q_ARG(QVariant, row)));
        auto *card = qobject_cast<QQuickItem *>(value.value<QObject *>());
        QVERIFY(card);
        QVERIFY(!card->property("replyEligible").toBool());
        card->setHeight(view->height() * 3);
        QTest::qWait(100);
        QVERIFY(view->setProperty("contentY", card->y() + view->height() * 0.5));
        QTest::keyClick(m_window, Qt::Key_U);
        const qreal before = view->property("contentY").toReal();
        QVERIFY(before > card->y());
        QVERIFY(before + view->height() < card->y() + card->height());
        QVERIFY(view->property("selectionDetached").toBool());
        QTest::keyClick(m_window, older ? Qt::Key_K : Qt::Key_J);
        QCOMPARE(pane->property("keyboardSelectedEventId").toString(),
                 older ? events.first().eventId : events.last().eventId);
        QVERIFY(older ? view->property("contentY").toReal() > before
                      : view->property("contentY").toReal() < before);
    }

    void redactingSelectedMessagePreventsReply()
    {
        openJoinedRoom();
        QTest::keyClick(m_window, Qt::Key_Space,
                       Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(!item("timelineListView")->property("enteringMessageNavigation").toBool());
        const auto selected = item("timelinePane")->property("keyboardSelectedEventId").toString();
        const int row = m_controller->timeline()->rowForStableId(selected);
        QVERIFY(row >= 0);
        auto event = m_controller->timeline()->events().at(row);
        event.redacted = true;
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        Q_EMIT mock->eventChangedAt(m_controller->currentRoomId(), row, event);
        QTest::keyClick(m_window, Qt::Key_R);
        QVERIFY(!m_controller->composer()->isReplying());
    }

    void bulkDeletionUsesTheSelectedTimelineAndStopsBetweenRequests()
    {
        openJoinedRoom();
        auto *model = m_controller->timeline();
        auto *bulk = m_controller->bulkRedaction();
        QStringList ids;
        for (int row = 0; row < model->rowCount(); ++row) {
            const QString id = model->eventIdAt(row);
            if (model->canRedactEvent(id, true))
                ids.append(id);
            if (ids.size() == 2)
                break;
        }
        QCOMPARE(ids.size(), 2);
        bulk->begin(model);
        bulk->selectRange(ids.first(), ids.last(), true);
        QVERIFY(bulk->selectedCount() >= 2);
        bulk->start(QStringLiteral("test reason"));
        QCOMPARE(bulk->total(), bulk->selectedCount());
        // The mock acknowledges the first request synchronously. The next
        // request must wait for the pacing timer, leaving a cancellation gap.
        QCOMPARE(bulk->completed(), 1);
        bulk->cancel();
        QVERIFY(bulk->cancelled());
        QVERIFY(!bulk->running());
        QCOMPARE(bulk->completed(), 1);
        QVERIFY(bulk->total() >= 2);
        QTest::qWait(350);
        QCOMPARE(bulk->completed(), 1);
    }

    void bulkDeleteControlsUseBothTimelineHosts()
    {
        auto source = [](const QString &name) {
            QFile file(QStringLiteral(QML_DIR "/") + name);
            return file.open(QIODevice::ReadOnly)
                       ? QString::fromUtf8(file.readAll()) : QString{};
        };
        const QString room = source(QStringLiteral("TimelinePane.qml"));
        const QString thread = source(QStringLiteral("ThreadPanel.qml"));
        const QString row = source(QStringLiteral("MessageDelegate.qml"));
        const QString bar = source(QStringLiteral("BulkRedactionBar.qml"));
        QVERIFY(room.contains(QStringLiteral("timelineModel: pane.timeline")));
        QVERIFY(thread.contains(QStringLiteral("timelineModel: pane.thread.model")));
        QVERIFY(thread.contains(QStringLiteral("case \"timeline.deleteMessage\"")));
        QVERIFY(row.contains(QStringLiteral("root.timelineModel.canRedactEvent(")));
        QVERIFY(row.contains(QStringLiteral("toggleFromPointer(")));
        QVERIFY(bar.contains(QStringLiteral("app.bulkRedaction.start(reason.text.trim())")));
        QVERIFY(bar.contains(QStringLiteral("app.bulkRedaction.cancel()")));
    }

    void theBulkDeleteSummaryIsPluralAwareAndOmitsAZeroFailureCount()
    {
        QFile file(QStringLiteral(QML_DIR "/BulkRedactionBar.qml"));
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QString bar = QString::fromUtf8(file.readAll());
        QVERIFY(bar.contains(QStringLiteral("qsTr(\"Deleted %n message(s).\"")));
        QVERIFY(bar.contains(QStringLiteral("qsTr(\"Deleted %n message(s); %1 failed.\"")));
        QVERIFY(!bar.contains(QStringLiteral("messages; %3 failed")));
    }

    void oneSelectionModeOffersForwardAndDelete()
    {
        auto source = [](const QString &name) {
            QFile file(QStringLiteral(QML_DIR "/") + name);
            return file.open(QIODevice::ReadOnly)
                       ? QString::fromUtf8(file.readAll()) : QString{};
        };
        const QString row = source(QStringLiteral("MessageDelegate.qml"));
        const QString pane = source(QStringLiteral("TimelinePane.qml"));
        QVERIFY(row.contains(QStringLiteral("selectMessagesMenuItem")));
        QVERIFY(!row.contains(QStringLiteral("selectMessagesToDeleteMenuItem")));
        QVERIFY(pane.contains(QStringLiteral("deleteSelectedButton")));
        QVERIFY(pane.contains(QStringLiteral("forwardSelectedButton")));
        QVERIFY(pane.contains(QStringLiteral("app.bulkRedaction.adopt(")));
        QVERIFY(pane.contains(QStringLiteral("if (app.bulkRedaction.selecting)")));
        QVERIFY(pane.contains(QStringLiteral("function onChanged() {\n                if (!app.forward.selecting && !app.bulkRedaction.selecting")));
    }

    void adoptingASelectionRefusesWhatCannotBeDeleted()
    {
        openJoinedRoom();
        auto *model = m_controller->timeline();
        auto *bulk = m_controller->bulkRedaction();
        QStringList ids;
        for (int row = 0; row < model->rowCount() && ids.size() < 2; ++row) {
            const QString id = model->eventIdAt(row);
            if (model->canRedactEvent(id, true))
                ids.append(id);
        }
        QCOMPARE(ids.size(), 2);
        QVERIFY(bulk->adopt(model, ids, true));
        QVERIFY(bulk->selecting());
        QCOMPARE(bulk->selectedCount(), 2);
        QVERIFY(!bulk->adopt(model, ids + QStringList{QStringLiteral("$nope")}, true));
        QCOMPARE(bulk->selectedCount(), 2);
        QVERIFY(!bulk->error().isEmpty());
        bulk->cancel();
        QVERIFY(!bulk->adopt(model, QStringList{QStringLiteral("$nope")}, true));
        QVERIFY(!bulk->selecting());
        QVERIFY(!bulk->error().isEmpty());
        bulk->cancel();
        QVERIFY(bulk->error().isEmpty());
    }

    void selectedMessageMenuOperationsReuseDelegateHandlers()
    {
        QFile paneFile(QStringLiteral(QML_DIR "/TimelinePane.qml"));
        QFile rowFile(QStringLiteral(QML_DIR "/MessageDelegate.qml"));
        QVERIFY(paneFile.open(QIODevice::ReadOnly));
        QVERIFY(rowFile.open(QIODevice::ReadOnly));
        const QString pane = QString::fromUtf8(paneFile.readAll());
        const QString row = QString::fromUtf8(rowFile.readAll());
        for (const char *id : { "replyInThread", "editMessage", "reactToMessage",
                                "pinMessage", "viewMessageSource" }) {
            const QString action = QStringLiteral("case \"timeline.%1\"")
                                       .arg(QString::fromLatin1(id));
            QVERIFY2(pane.contains(action), id);
            QVERIFY2(row.contains(action), id);
        }
        QVERIFY(row.contains(QStringLiteral("replyInThread(root.menuEventId)")));
        QVERIFY(row.contains(QStringLiteral("openReactionPickerFor(root.menuEventId")));
        QVERIFY(row.contains(QStringLiteral("pane.pinned.canTogglePin(root.menuEventId")));
        QVERIFY(row.contains(QStringLiteral("root.timelineModel.canEditEvent(root.menuEventId)")));
        QVERIFY(row.contains(QStringLiteral("openEventSource(root.menuEventId)")));
    }

    void bulkDeletionWaitsForEachResultAndCountsFailures()
    {
        DeferredRedactionClient client;
        TimelineModel model;
        const QString room = QStringLiteral("!bulk:example.org");
        QList<TimelineEvent> events;
        for (int i = 0; i < 3; ++i) {
            TimelineEvent event;
            event.eventId = QStringLiteral("$bulk-%1:example.org").arg(i);
            event.roomId = room;
            event.sender = QStringLiteral("@peer:example.org");
            event.body = QStringLiteral("Fixture");
            event.type = TimelineEvent::TextMessage;
            events.append(event);
        }
        client.resetTimelineForTest(room, events, 0);
        model.setClient(&client);
        model.setRoomId(room);
        BulkRedactionController bulk;
        bulk.setClient(&client);
        bulk.begin(&model);
        bulk.selectRange(events.first().eventId, events.last().eventId, true);
        QCOMPARE(bulk.selectedCount(), 3);
        bulk.start({});
        QCOMPARE(client.requestedIds.size(), 1);
        QCOMPARE(bulk.completed(), 0);
        Q_EMIT client.redactionFinished(room, client.requestedIds.first(),
                                        false, QStringLiteral("forbidden"));
        QCOMPARE(bulk.completed(), 1);
        QCOMPARE(bulk.failed(), 1);
        QCOMPARE(bulk.error(), MatrixClient::redactionFailureText(
                                   QStringLiteral("forbidden")));
        QTRY_COMPARE(client.requestedIds.size(), 2);
        Q_EMIT client.redactionFinished(room, client.requestedIds.at(1), true, {});
        QTRY_COMPARE(client.requestedIds.size(), 3);
        Q_EMIT client.redactionFinished(room, client.requestedIds.at(2), true, {});
        QTRY_VERIFY(!bulk.running());
        QCOMPARE(bulk.completed(), 3);
        QCOMPARE(bulk.failed(), 1);

        bulk.cancel();
        client.requestedIds.clear();
        bulk.begin(&model);
        bulk.selectRange(events.first().eventId, events.last().eventId, true);
        bulk.start({});
        QCOMPARE(client.requestedIds.size(), 1);
        Q_EMIT client.redactionFinished(room, client.requestedIds.first(),
                                        false, QStringLiteral("rate_limited"));
        QTRY_VERIFY(!bulk.running());
        QVERIFY(bulk.cancelled());
        QCOMPARE(bulk.completed(), 1);
        QCOMPARE(client.requestedIds.size(), 1);

        bulk.cancel();
        client.requestedIds.clear();
        bulk.begin(&model);
        bulk.toggle(events.first().eventId, true);
        bulk.start({});
        QCOMPARE(client.requestedIds.size(), 1);
        bulk.cancel();
        client.requestedIds.clear();
        bulk.begin(&model);
        bulk.toggle(events.last().eventId, true);
        bulk.start({});
        QCOMPARE(client.requestedIds.size(), 1);
        Q_EMIT client.redactionFinished(room, events.first().eventId, true, {});
        QCOMPARE(bulk.completed(), 0);
        Q_EMIT client.redactionFinished(room, events.last().eventId, true, {});
        QTRY_VERIFY(!bulk.running());
        QCOMPARE(bulk.completed(), 1);
    }

    void bulkDeletionRecoversFromADroppedResult()
    {
        DeferredRedactionClient client;
        TimelineModel model;
        const QString room = QStringLiteral("!bulkdrop:example.org");
        QList<TimelineEvent> events;
        for (int i = 0; i < 2; ++i) {
            TimelineEvent event;
            event.eventId = QStringLiteral("$drop-%1:example.org").arg(i);
            event.roomId = room;
            event.sender = QStringLiteral("@peer:example.org");
            event.body = QStringLiteral("Fixture");
            event.type = TimelineEvent::TextMessage;
            events.append(event);
        }
        client.resetTimelineForTest(room, events, 0);
        model.setClient(&client);
        model.setRoomId(room);
        BulkRedactionController bulk;
        bulk.setRequestTimeoutForTest(200);
        bulk.setClient(&client);
        bulk.begin(&model);
        bulk.selectRange(events.first().eventId, events.last().eventId, true);
        QCOMPARE(bulk.selectedCount(), 2);
        bulk.start({});
        QCOMPARE(client.requestedIds.size(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(client.requestedIds.size(), 2, 3000);
        QVERIFY(bulk.running());
        QCOMPARE(bulk.completed(), 1);
        QCOMPARE(bulk.failed(), 1);
        QVERIFY(!bulk.error().isEmpty());
        Q_EMIT client.redactionFinished(room, client.requestedIds.at(1), true,
                                        {});
        QTRY_VERIFY(!bulk.running());
        QCOMPARE(bulk.completed(), 2);
        QCOMPARE(bulk.failed(), 1);
        Q_EMIT client.redactionFinished(room, client.requestedIds.first(), true,
                                        {});
        QCOMPARE(bulk.completed(), 2);
        QCOMPARE(bulk.failed(), 1);
    }

    void bulkDeletionShowsCategoryWordingAndStopsOnlyOnTheRateLimitCategory()
    {
        DeferredRedactionClient client;
        TimelineModel model;
        const QString room = QStringLiteral("!bulkcat:example.org");
        QList<TimelineEvent> events;
        for (int i = 0; i < 2; ++i) {
            TimelineEvent event;
            event.eventId = QStringLiteral("$cat-%1:example.org").arg(i);
            event.roomId = room;
            event.sender = QStringLiteral("@peer:example.org");
            event.body = QStringLiteral("Fixture");
            event.type = TimelineEvent::TextMessage;
            events.append(event);
        }
        client.resetTimelineForTest(room, events, 0);
        model.setClient(&client);
        model.setRoomId(room);
        BulkRedactionController bulk;
        bulk.setClient(&client);
        bulk.begin(&model);
        bulk.selectRange(events.first().eventId, events.last().eventId, true);
        bulk.start({});
        QCOMPARE(client.requestedIds.size(), 1);
        const QString rawText = QStringLiteral(
            "M_LIMIT_EXCEEDED 429 https://matrix.example.org/redact?secret");
        Q_EMIT client.redactionFinished(room, client.requestedIds.first(),
                                        false, rawText);
        QVERIFY2(!bulk.error().contains(QStringLiteral("secret"))
                     && !bulk.error().contains(QStringLiteral("example.org")),
                 qPrintable(bulk.error()));
        QCOMPARE(bulk.error(), MatrixClient::redactionFailureText(QString()));
        QVERIFY2(!bulk.cancelled(), "text that looks like a 429 stopped the run");
        QTRY_COMPARE(client.requestedIds.size(), 2);
        Q_EMIT client.redactionFinished(room, client.requestedIds.at(1), false,
                                        QStringLiteral("rate_limited"));
        QCOMPARE(bulk.error(), MatrixClient::redactionFailureText(
                                   QStringLiteral("rate_limited")));
        QTRY_VERIFY(!bulk.running());
    }

    void anAbandonedRequestStopsBlockingItsMessageAfterTheBound()
    {
        DeferredRedactionClient client;
        TimelineModel model;
        const QString room = QStringLiteral("!bulkexp:example.org");
        TimelineEvent event;
        event.eventId = QStringLiteral("$exp:example.org");
        event.roomId = room;
        event.sender = QStringLiteral("@peer:example.org");
        event.body = QStringLiteral("Fixture");
        event.type = TimelineEvent::TextMessage;
        client.resetTimelineForTest(room, {event}, 0);
        model.setClient(&client);
        model.setRoomId(room);
        BulkRedactionController bulk;
        bulk.setAbandonedExpiryForTest(150);
        bulk.setClient(&client);
        bulk.begin(&model);
        bulk.toggle(event.eventId, true);
        bulk.start({});
        QCOMPARE(client.requestedIds.size(), 1);
        bulk.cancel();
        bulk.cancel();
        bulk.begin(&model);
        bulk.toggle(event.eventId, true);
        QCOMPARE(bulk.selectedCount(), 0);
        QTest::qWait(250);
        bulk.toggle(event.eventId, true);
        QCOMPARE(bulk.selectedCount(), 1);
    }

    void rowFocusCannotReplyToKeyboardSelection()
    {
        openJoinedRoom();
        QTest::keyClick(m_window, Qt::Key_Space,
                       Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(!item("timelineListView")->property("enteringMessageNavigation").toBool());
        auto *view = item("timelineListView");
        QVariant value;
        QVERIFY(QMetaObject::invokeMethod(view, "itemAtViewRow",
            Q_RETURN_ARG(QVariant, value), Q_ARG(QVariant, QVariant(1))));
        auto *row = qobject_cast<QQuickItem *>(value.value<QObject *>());
        QVERIFY(row);
        row->forceActiveFocus(Qt::TabFocusReason);
        QVERIFY(row->hasActiveFocus());
        QVERIFY(!view->hasActiveFocus());
        QTest::keyClick(m_window, Qt::Key_R);
        QVERIFY(!m_controller->composer()->isReplying());
        QTest::keyClick(m_window, Qt::Key_W, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(view->hasActiveFocus());
        QTest::keyClick(m_window, Qt::Key_R);
        QVERIFY(m_controller->composer()->isReplying());
    }

    void latestEntryKeepsPresentationBounded()
    {
        openJoinedRoom();
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QList<TimelineEvent> events;
        for (int i = 0; i < 900; ++i) {
            TimelineEvent event;
            event.eventId = QStringLiteral("$bounded-%1").arg(i);
            event.sender = "@peer:example.org";
            event.body = "Window regression message";
            event.timestamp = QDateTime::currentDateTimeUtc().addSecs(i);
            events.append(event);
        }
        Q_EMIT mock->eventsInsertedAt(m_controller->currentRoomId(),
                                      m_controller->timeline()->events().size(), events);
        auto *proxy = qobject_cast<ReverseListProxyModel *>(m_controller->timelineView());
        QVERIFY(proxy);
        proxy->setWindow(600, 100);
        int peak = proxy->rowCount();
        QObject observer;
        auto sample = [&] { peak = qMax(peak, proxy->rowCount()); };
        connect(proxy, &QAbstractItemModel::rowsInserted, &observer, sample);
        connect(proxy, &QAbstractItemModel::modelReset, &observer, sample);
        QTest::keyClick(m_window, Qt::Key_Space,
                       Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(!item("timelineListView")->property("enteringMessageNavigation").toBool());
        QCOMPARE(proxy->windowSkip(), 0);
        QVERIFY2(peak <= 320, qPrintable(QStringLiteral("Peak exposed rows: %1").arg(peak)));
        QCOMPARE(item("timelinePane")->property("keyboardSelectedEventId").toString(),
                 events.last().eventId);
    }

    void halfPageDownCrossesWindowBoundaryWithoutSettling()
    {
        openJoinedRoom();
        auto *proxy = qobject_cast<ReverseListProxyModel *>(m_controller->timelineView());
        QVERIFY(proxy);
        QTest::keyClick(m_window, Qt::Key_Space,
                       Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(!item("timelineListView")->property("enteringMessageNavigation").toBool());
        auto *view = item("timelineListView");
        proxy->setWindow(5, 10);
        QTest::qWait(30);
        QVariant minimum;
        QVERIFY(QMetaObject::invokeMethod(view, "wheelMinY", Q_RETURN_ARG(QVariant, minimum)));
        QVERIFY(view->setProperty("contentY", minimum));
        QCOMPARE(proxy->windowSkip(), 5);
        auto *pane = item("timelinePane");
        const QString room = m_controller->currentRoomId();
        const QString selected = pane->property("keyboardSelectedEventId").toString();
        QVERIFY(!selected.isEmpty());
        QCOMPARE(m_controller->pagination()->savedSelection(room), selected);
        for (int i = 0; i < 8; ++i)
            QTest::keyClick(m_window, Qt::Key_D);
        QCOMPARE(proxy->windowSkip(), 0);
        QCOMPARE(pane->property("keyboardSelectedEventId").toString(), QString());
        QCOMPARE(pane->property("resumeSelectedEventId").toString(), QString());
        QCOMPARE(m_controller->pagination()->savedSelection(room), QString());
    }

    void halfPageDownFromSyntheticEdgeClearsSelectionEvenWithoutNetYChange()
    {
        openJoinedRoom();
        const QString room = m_controller->currentRoomId();
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        QList<TimelineEvent> events;
        const auto base = QDateTime::currentDateTimeUtc().addSecs(-3600);
        for (int i = 0; i < 60; ++i) {
            TimelineEvent event;
            event.eventId = QStringLiteral("$window-selection-%1").arg(i);
            event.sender = QStringLiteral("@peer:example.org");
            event.body = QStringLiteral("Message %1").arg(i);
            event.timestamp = base.addSecs(i);
            events.append(event);
        }
        mock->resetTimelineForTest(room, events, 0);
        auto *proxy = qobject_cast<ReverseListProxyModel *>(m_controller->timelineView());
        QVERIFY(proxy);
        auto *view = item("timelineListView");
        auto *pane = item("timelinePane");
        QTRY_VERIFY(view->property("presentationReady").toBool());
        QTRY_VERIFY(proxy->revealIdle());
        QTest::keyClick(m_window, Qt::Key_Space,
                       Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(view->hasActiveFocus());
        QTRY_VERIFY(!view->property("enteringMessageNavigation").toBool());
        proxy->setWindow(1, 40);
        QTest::qWait(30);
        QVariant minimum;
        QVERIFY(QMetaObject::invokeMethod(view, "wheelMinY", Q_RETURN_ARG(QVariant, minimum)));
        QVERIFY(view->setProperty("contentY", minimum));
        QCOMPARE(proxy->windowSkip(), 1);
        QVariant picked;
        QVERIFY(QMetaObject::invokeMethod(view, "selectVisibleMessage",
            Q_RETURN_ARG(QVariant, picked), Q_ARG(QVariant, QVariant(1))));
        QVERIFY(picked.toBool());
        const QString selected = pane->property("keyboardSelectedEventId").toString();
        QVERIFY(!selected.isEmpty());
        QVERIFY(rowIntersectsViewport(view, selected));
        QCOMPARE(m_controller->pagination()->savedSelection(room), selected);
        const qreal before = view->property("contentY").toReal();
        QTest::keyClick(m_window, Qt::Key_D);
        QCOMPARE(proxy->windowSkip(), 0);
        QVERIFY(view->property("stickToBottom").toBool());
        QVERIFY(rowIntersectsViewport(view, events.last().eventId));
        QVERIFY(qAbs(view->property("contentY").toReal() - before) <= 0.5);
        QVERIFY(rowIntersectsViewport(view, selected));
        QCOMPARE(pane->property("keyboardSelectedEventId").toString(), QString());
        QCOMPARE(pane->property("resumeSelectedEventId").toString(), QString());
        QCOMPARE(m_controller->pagination()->savedSelection(room), QString());
        QTRY_COMPARE(itemsNamed(QStringLiteral("keyboardMessageSelection")).size(), 0);
    }

    void newerMessageCrossesWindowBoundary()
    {
        openJoinedRoom();
        auto *proxy = qobject_cast<ReverseListProxyModel *>(m_controller->timelineView());
        QVERIFY(proxy);
        QTest::keyClick(m_window, Qt::Key_Space,
                       Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(!item("timelineListView")->property("enteringMessageNavigation").toBool());
        auto *view = item("timelineListView");
        proxy->setWindow(5, 10);
        QTest::qWait(30);
        QVariant minimum, selected;
        QVERIFY(QMetaObject::invokeMethod(view, "wheelMinY", Q_RETURN_ARG(QVariant, minimum)));
        QVERIFY(view->setProperty("contentY", minimum));
        QVERIFY(QMetaObject::invokeMethod(view, "eventIdAtViewRow",
            Q_RETURN_ARG(QVariant, selected), Q_ARG(QVariant, QVariant(0))));
        QVERIFY(!selected.toString().isEmpty());
        QVERIFY(item("timelinePane")->setProperty("keyboardSelectedEventId", selected));
        const int sourceRow = m_controller->timeline()->rowForStableId(selected.toString());
        QVERIFY(sourceRow >= 0);
        const auto expected = m_controller->timeline()->events().at(sourceRow + 1).eventId;
        QTest::keyClick(m_window, Qt::Key_J);
        QCOMPARE(proxy->windowSkip(), 0);
        QCOMPARE(item("timelinePane")->property("keyboardSelectedEventId").toString(), expected);
    }

    void removedSelectionCannotReplyToAnotherRow()
    {
        openJoinedRoom();
        QTest::keyClick(m_window, Qt::Key_Space,
                       Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(item("timelineListView")->hasActiveFocus());
        auto *pane = item("timelinePane");
        const QString selected = pane->property("keyboardSelectedEventId").toString();
        QVERIFY(!selected.isEmpty());
        const int row = m_controller->timeline()->rowForStableId(selected);
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        Q_EMIT mock->eventRemovedAt(m_controller->currentRoomId(), row);
        QTRY_COMPARE(pane->property("keyboardSelectedEventId").toString(), QString());
        QCOMPARE(m_controller->pagination()->savedSelection(m_controller->currentRoomId()),
                 QString());
        QTest::keyClick(m_window, Qt::Key_R);
        QVERIFY(!m_controller->composer()->isReplying());
    }

    void resumePreservesHistoricalSelectionAndDraft_data()
    {
        QTest::addColumn<QString>("mode");
        QTest::newRow("markdown") << QStringLiteral("markdown");
        QTest::newRow("rich") << QStringLiteral("rich");
    }

    void resumePreservesHistoricalSelectionAndDraft()
    {
        QFETCH(QString, mode);
        openJoinedRoom();
        QVERIFY(m_controller->settings()->setProperty("composerMode", mode));
        QTest::keyClick(m_window, Qt::Key_Space,
                       Qt::ControlModifier | Qt::ShiftModifier);
        auto *pane = item("timelinePane");
        auto *view = item("timelineListView");
        QTRY_VERIFY(view->hasActiveFocus());
        QTRY_VERIFY(!item("timelineListView")->property("enteringMessageNavigation").toBool());
        const QString latest = pane->property("keyboardSelectedEventId").toString();
        for (int step = 0; step < 5; ++step)
            QTest::keyClick(m_window, Qt::Key_K);
        const QString history = pane->property("keyboardSelectedEventId").toString();
        QVERIFY(!history.isEmpty());
        QVERIFY(history != latest);
        QTest::keyClick(m_window, Qt::Key_L, Qt::ControlModifier);
        auto *editor = item(mode == QStringLiteral("rich")
                                ? "composerRichInput" : "composerInput");
        QTRY_VERIFY(editor->hasActiveFocus());
        QCOMPARE(pane->property("keyboardSelectedEventId").toString(), QString());
        m_controller->composer()->setText(QStringLiteral("historical draft"));
        QTRY_VERIFY(editor->property("text").toString().contains("historical draft"));
        const QString draft = m_controller->composer()->text();
        const qreal y = view->property("contentY").toReal();
        QTest::keyClick(m_window, Qt::Key_W, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(view->hasActiveFocus());
        QCOMPARE(pane->property("keyboardSelectedEventId").toString(), history);
        QCOMPARE(view->property("contentY").toReal(), y);
        QCOMPARE(m_controller->composer()->text(), draft);
        QTest::keyClick(m_window, Qt::Key_Space,
                       Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_COMPARE(pane->property("keyboardSelectedEventId").toString(), latest);
    }

    void resumeShortcutPreservesReplyAndDoesNotStealSwitcherFocus()
    {
        openJoinedRoom();
        QCOMPARE(m_controller->shortcuts()->setBinding(
                     QStringLiteral("timeline.resumeMessageSelection"), QStringLiteral("Ctrl+Alt+N")),
                 QString());
        QTest::keyClick(m_window, Qt::Key_Space,
                       Qt::ControlModifier | Qt::ShiftModifier);
        auto *pane = item("timelinePane");
        auto *view = item("timelineListView");
        QTRY_VERIFY(view->hasActiveFocus());
        QTRY_VERIFY(!item("timelineListView")->property("enteringMessageNavigation").toBool());
        QTest::keyClick(m_window, Qt::Key_K);
        const QString history = pane->property("keyboardSelectedEventId").toString();
        QTest::keyClick(m_window, Qt::Key_R);
        QTRY_VERIFY(item("composerInput")->hasActiveFocus());
        QCOMPARE(m_controller->composer()->replyingToEventId(), history);
        QTest::keyClick(m_window, Qt::Key_N, Qt::ControlModifier | Qt::AltModifier);
        QTRY_VERIFY(view->hasActiveFocus());
        QCOMPARE(pane->property("keyboardSelectedEventId").toString(), history);
        QCOMPARE(m_controller->composer()->replyingToEventId(), history);
        QTest::keyClick(m_window, Qt::Key_K);
        const QString nextReply = pane->property("keyboardSelectedEventId").toString();
        QVERIFY(nextReply != history);
        QTest::keyClick(m_window, Qt::Key_R);
        QTRY_VERIFY(item("composerInput")->hasActiveFocus());
        QCOMPARE(m_controller->composer()->replyingToEventId(), nextReply);
        QTest::keyClick(m_window, Qt::Key_L, Qt::ControlModifier);
        QTRY_VERIFY(item("composerInput")->hasActiveFocus());
        openSwitcher();
        QTest::keyClick(m_window, Qt::Key_N, Qt::ControlModifier | Qt::AltModifier);
        QVERIFY(item("quickSwitcherField")->hasActiveFocus());
    }

    void resumeFromUnselectedHistoryDoesNotJumpToLatest()
    {
        openJoinedRoom();
        auto *pane = item("timelinePane");
        auto *view = item("timelineListView");
        QVERIFY(QMetaObject::invokeMethod(view, "moveKeyboardViewport",
            Q_ARG(QVariant, QVariant(view->property("contentY").toReal()
                                     + view->height() * 0.5))));
        QTest::qWait(100);
        const qreal y = view->property("contentY").toReal();
        QTest::keyClick(m_window, Qt::Key_W, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(view->hasActiveFocus());
        QCOMPARE(view->property("contentY").toReal(), y);
        QVERIFY(!pane->property("keyboardSelectedEventId").toString().isEmpty());
    }

    void removedHistoryIsNotRememberedForResume()
    {
        openJoinedRoom();
        QTest::keyClick(m_window, Qt::Key_Space,
                       Qt::ControlModifier | Qt::ShiftModifier);
        auto *pane = item("timelinePane");
        QTRY_VERIFY(item("timelineListView")->hasActiveFocus());
        QTRY_VERIFY(!item("timelineListView")->property("enteringMessageNavigation").toBool());
        const QString selected = pane->property("keyboardSelectedEventId").toString();
        QTest::keyClick(m_window, Qt::Key_L, Qt::ControlModifier);
        QCOMPARE(pane->property("resumeSelectedEventId").toString(), selected);
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        Q_EMIT mock->eventRemovedAt(m_controller->currentRoomId(),
                                    m_controller->timeline()->rowForStableId(selected));
        QTRY_COMPARE(pane->property("resumeSelectedEventId").toString(), QString());
        QTest::keyClick(m_window, Qt::Key_W, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(item("timelineListView")->hasActiveFocus());
        QVERIFY(pane->property("keyboardSelectedEventId").toString() != selected);
    }

    void keyboardStepsAndRepliesToTheSelectedMessage()
    {
        openJoinedRoom();
        QTest::keyClick(m_window, Qt::Key_Space,
                       Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(item("timelineListView")->hasActiveFocus());
        auto *pane = item("timelinePane");
        const QString initial = pane->property("keyboardSelectedEventId").toString();
        QVERIFY(!initial.isEmpty());
        QTest::keyClick(m_window, Qt::Key_K);
        QTRY_VERIFY(pane->property("keyboardSelectedEventId").toString() != initial);
        QVERIFY(!switcher()->property("visible").toBool());
        const QString older = pane->property("keyboardSelectedEventId").toString();
        QVERIFY(m_controller->timeline()->rowForStableId(older)
                < m_controller->timeline()->rowForStableId(initial));
        QTest::keyClick(m_window, Qt::Key_J);
        QTRY_COMPARE(pane->property("keyboardSelectedEventId").toString(), initial);
        QTest::keyClick(m_window, Qt::Key_R);
        QTRY_COMPARE(m_controller->composer()->replyingToEventId(), initial);
        QTRY_VERIFY(item("composerInput")->hasActiveFocus());
    }

    void entrySelectsLatestAndVisibleStepsDoNotPage()
    {
        openJoinedRoom();
        QTest::keyClick(m_window, Qt::Key_Space,
                       Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(item("timelineListView")->hasActiveFocus());
        auto *pane = item("timelinePane");
        auto *view = item("timelineListView");
        const QString selected = pane->property("keyboardSelectedEventId").toString();
        QVERIFY(!selected.isEmpty());
        const int selectedRow = m_controller->timeline()->rowForStableId(selected);
        for (int row = selectedRow + 1; row < m_controller->timeline()->rowCount(); ++row) {
            const QString id = m_controller->timeline()->eventIdAt(row);
            const QVariantMap details = m_controller->timeline()->messageDetails(id);
            QVERIFY(details.isEmpty() || details.value("redacted").toBool());
        }
        QTest::qWait(50);
        const qreal before = view->property("contentY").toReal();
        QTest::keyClick(m_window, Qt::Key_K);
        QVERIFY(pane->property("keyboardSelectedEventId").toString() != selected);
        QCOMPARE(view->property("contentY").toReal(), before);
        QTest::keyClick(m_window, Qt::Key_J);
        QCOMPARE(pane->property("keyboardSelectedEventId").toString(), selected);
        QCOMPARE(view->property("contentY").toReal(), before);
    }

    void halfPageClearsOffscreenSelectionAndNextKeyUsesVisibleEdge_data()
    {
        QTest::addColumn<bool>("older");
        QTest::newRow("older-from-newest-visible") << true;
        QTest::newRow("newer-from-oldest-visible") << false;
    }

    void halfPageClearsOffscreenSelectionAndNextKeyUsesVisibleEdge()
    {
        QFETCH(bool, older);
        openJoinedRoom();
        QTest::keyClick(m_window, Qt::Key_Space,
                       Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(item("timelineListView")->hasActiveFocus());
        QTRY_VERIFY(!item("timelineListView")->property("enteringMessageNavigation").toBool());
        auto *pane = item("timelinePane");
        auto *view = item("timelineListView");
        const QString before = pane->property("keyboardSelectedEventId").toString();
        QVERIFY(!before.isEmpty());
        for (int i = 0; i < 6 && rowIntersectsViewport(view, before); ++i) {
            QTest::keyClick(m_window, Qt::Key_U);
            QTest::qWait(60);
        }
        QTRY_VERIFY(!rowIntersectsViewport(view, before));
        QTest::qWait(300);
        QCOMPARE(pane->property("keyboardSelectedEventId").toString(), QString());
        QCOMPARE(m_controller->pagination()->savedSelection(m_controller->currentRoomId()),
                 QString());
        QCOMPARE(itemsNamed(QStringLiteral("keyboardMessageSelection")).size(), 0);
        const qreal pageY = view->property("contentY").toReal();
        QString edge;
        for (int index = 0; index < view->property("count").toInt(); ++index) {
            QVariant value;
            QVERIFY(QMetaObject::invokeMethod(view, "itemAtViewRow",
                Q_RETURN_ARG(QVariant, value), Q_ARG(QVariant, QVariant(index))));
            auto *message = qobject_cast<QQuickItem *>(value.value<QObject *>());
            if (!message || message->metaObject()->indexOfMethod(
                                "replyOnDoubleTap(QVariant,QVariant)") < 0
                || message->y() >= pageY + view->height()
                || message->y() + message->height() <= pageY)
                continue;
            QVariant id;
            QVERIFY(QMetaObject::invokeMethod(view, "eventIdAtViewRow",
                Q_RETURN_ARG(QVariant, id), Q_ARG(QVariant, QVariant(index))));
            edge = id.toString();
            if (older)
                break;
        }
        QVERIFY(!edge.isEmpty());
        QTest::keyClick(m_window, older ? Qt::Key_K : Qt::Key_J);
        const QString selected = pane->property("keyboardSelectedEventId").toString();
        QCOMPARE(selected, edge);
        QVERIFY(!selected.isEmpty());
        QVERIFY(selected != before);
        QVariant row;
        QVERIFY(QMetaObject::invokeMethod(view, "viewRowForStableId",
            Q_RETURN_ARG(QVariant, row), Q_ARG(QVariant, QVariant(selected))));
        QVariant value;
        QVERIFY(QMetaObject::invokeMethod(view, "itemAtViewRow",
            Q_RETURN_ARG(QVariant, value), Q_ARG(QVariant, row)));
        auto *message = qobject_cast<QQuickItem *>(value.value<QObject *>());
        QVERIFY(message);
        const qreal y = view->property("contentY").toReal();
        QVERIFY(message->y() < y + view->height());
        QVERIFY(message->y() + message->height() > y);
        QCOMPARE(y, pageY);
        QTest::qWait(300);
        QCOMPARE(pane->property("keyboardSelectedEventId").toString(), selected);
    }

    void halfPagingAdvancesThroughTallMessage_data()
    {
        QTest::addColumn<qreal>("heightInViewports");
        QTest::addColumn<int>("pagesWithinMessage");
        QTest::newRow("media-shorter-than-viewport") << qreal(0.75) << 1;
        QTest::newRow("viewport-sized") << qreal(1) << 1;
        QTest::newRow("several-pages") << qreal(3) << 3;
    }

    void halfPagingAdvancesThroughTallMessage()
    {
        QFETCH(qreal, heightInViewports);
        QFETCH(int, pagesWithinMessage);
        openJoinedRoom();
        QTest::keyClick(m_window, Qt::Key_Space,
                       Qt::ControlModifier | Qt::ShiftModifier);
        auto *view = item("timelineListView");
        auto *pane = item("timelinePane");
        QTRY_VERIFY(view->hasActiveFocus());
        QTRY_VERIFY(!item("timelineListView")->property("enteringMessageNavigation").toBool());
        const QString selected = pane->property("keyboardSelectedEventId").toString();
        QVariant row;
        QVERIFY(QMetaObject::invokeMethod(view, "viewRowForStableId",
            Q_RETURN_ARG(QVariant, row), Q_ARG(QVariant, QVariant(selected))));
        QVariant value;
        QVERIFY(QMetaObject::invokeMethod(view, "itemAtViewRow",
            Q_RETURN_ARG(QVariant, value), Q_ARG(QVariant, row)));
        auto *message = qobject_cast<QQuickItem *>(value.value<QObject *>());
        QVERIFY(message);
        message->setHeight(view->height() * heightInViewports);
        QTest::qWait(100);
        QVERIFY(QMetaObject::invokeMethod(view, "enterMessageNavigation"));
        QTRY_VERIFY(!item("timelineListView")->property("enteringMessageNavigation").toBool());
        for (int page = 0; page < pagesWithinMessage; ++page) {
            const qreal before = view->property("contentY").toReal();
            QTest::keyClick(m_window, Qt::Key_U);
            QVERIFY2(view->property("contentY").toReal() > before + 1,
                     "Selecting a tall row must not undo an upward half-page");
            QTest::qWait(100);
            QVERIFY(view->property("contentY").toReal() > before + 1);
            QCOMPARE(pane->property("keyboardSelectedEventId").toString(), selected);
        }
        const qreal before = view->property("contentY").toReal();
        QTest::keyClick(m_window, Qt::Key_D);
        QVERIFY(view->property("contentY").toReal() < before - 1);
        for (int page = 0; page < 6; ++page) {
            QTest::keyClick(m_window, Qt::Key_U);
            QTest::qWait(30);
        }
        QVERIFY(!rowIntersectsViewport(view, selected));
        QCOMPARE(pane->property("keyboardSelectedEventId").toString(), QString());
        QCOMPARE(m_controller->pagination()->savedSelection(m_controller->currentRoomId()),
                 QString());
        QTest::keyClick(m_window, Qt::Key_K);
        QVERIFY(!pane->property("keyboardSelectedEventId").toString().isEmpty());
        QVERIFY(pane->property("keyboardSelectedEventId").toString() != selected);
    }

    void olderMessageWithNoSelectionSelectsTheLatest()
    {
        openJoinedRoom();
        QTest::keyClick(m_window, Qt::Key_Space,
                       Qt::ControlModifier | Qt::ShiftModifier);
        auto *pane = item("timelinePane");
        auto *view = item("timelineListView");
        QTRY_VERIFY(view->hasActiveFocus());
        QTRY_VERIFY(!view->property("enteringMessageNavigation").toBool());
        const QString latest = pane->property("keyboardSelectedEventId").toString();
        QVERIFY(!latest.isEmpty());
        for (int step = 0; step < 5; ++step)
            QTest::keyClick(m_window, Qt::Key_K);
        QVERIFY(pane->property("keyboardSelectedEventId").toString() != latest);
        QVERIFY(QMetaObject::invokeMethod(view, "goToEarliestLoaded"));
        QTest::qWait(100);

        QVERIFY(pane->setProperty("keyboardSelectedEventId", QString()));
        QVERIFY(view->hasActiveFocus());
        QTest::keyClick(m_window, Qt::Key_K);
        QTRY_COMPARE(pane->property("keyboardSelectedEventId").toString(), latest);
        QTRY_VERIFY(!view->property("enteringMessageNavigation").toBool());
        QCOMPARE(pane->property("keyboardSelectedEventId").toString(), latest);
        QTest::keyClick(m_window, Qt::Key_K);
        QVERIFY(pane->property("keyboardSelectedEventId").toString() != latest);
    }

    void halfPagingDoesNotToggleThePeoplePanel()
    {
        openJoinedRoom();
        QTest::keyClick(m_window, Qt::Key_Space,
                       Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(item("timelineListView")->hasActiveFocus());
        const bool panel = m_controller->settings()->memberPanelOpen();
        const qreal before = item("timelineListView")->property("contentY").toReal();
        QTest::keyClick(m_window, Qt::Key_U);
        QTRY_VERIFY(item("timelineListView")->property("contentY").toReal() > before);
        QCOMPARE(m_controller->settings()->memberPanelOpen(), panel);
    }

    void reboundNavigationMatchesOnlyInsideTheTimeline()
    {
        openJoinedRoom();
        auto *registry = m_controller->shortcuts();
        QCOMPARE(registry->setBinding(QStringLiteral("timeline.olderMessage"),
                                      QStringLiteral("Ctrl+N")), QString());
        QCOMPARE(registry->messageSelectionActionForKey(Qt::Key_N, Qt::ControlModifier),
                 QStringLiteral("timeline.olderMessage"));
        QVERIFY(registry->messageSelectionActionForKey(
                    Qt::Key_K, Qt::NoModifier).isEmpty());
        QTest::keyClick(m_window, Qt::Key_Space,
                       Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(item("timelineListView")->hasActiveFocus());
        auto *pane = item("timelinePane");
        const QString initial = pane->property("keyboardSelectedEventId").toString();
        QTest::keyClick(m_window, Qt::Key_N, Qt::ControlModifier);
        QTRY_VERIFY(pane->property("keyboardSelectedEventId").toString() != initial);
        QTest::keyClick(m_window, Qt::Key_L, Qt::ControlModifier);
        QTRY_VERIFY(item("composerInput")->hasActiveFocus());
        const QString selected = pane->property("keyboardSelectedEventId").toString();
        QTest::keyClick(m_window, Qt::Key_N, Qt::ControlModifier);
        QCOMPARE(pane->property("keyboardSelectedEventId").toString(), selected);
    }

    void plainNavigationKeysLeaveComposerTypingAlone_data()
    {
        QTest::addColumn<QString>("mode");
        QTest::newRow("markdown") << QStringLiteral("markdown");
        QTest::newRow("rich") << QStringLiteral("rich");
    }

    void plainNavigationKeysLeaveComposerTypingAlone()
    {
        QFETCH(QString, mode);
        openJoinedRoom();
        QVERIFY(m_controller->settings()->setProperty("composerMode", mode));
        auto *registry = m_controller->shortcuts();
        QCOMPARE(registry->setBinding(QStringLiteral("timeline.olderMessage"),
                                      QStringLiteral("K")), QString());
        QCOMPARE(registry->setBinding(QStringLiteral("timeline.newerMessage"),
                                      QStringLiteral("J")), QString());
        QCOMPARE(registry->setBinding(QStringLiteral("timeline.reply"),
                                      QStringLiteral("R")), QString());
        QTest::keyClick(m_window, Qt::Key_Space,
                       Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(item("timelineListView")->hasActiveFocus());
        auto *pane = item("timelinePane");
        const QString newest = pane->property("keyboardSelectedEventId").toString();
        QVERIFY(!newest.isEmpty());
        QTest::keyClick(m_window, Qt::Key_K);
        QTRY_VERIFY(pane->property("keyboardSelectedEventId").toString() != newest);
        QTest::keyClick(m_window, Qt::Key_J);
        QTRY_COMPARE(pane->property("keyboardSelectedEventId").toString(), newest);
        QTest::keyClick(m_window, Qt::Key_R);
        QTRY_COMPARE(m_controller->composer()->replyingToEventId(), newest);
        QTest::keyClick(m_window, Qt::Key_L, Qt::ControlModifier);
        auto *editor = item(mode == QStringLiteral("rich")
                                ? "composerRichInput" : "composerInput");
        QTRY_VERIFY(editor->hasActiveFocus());
        QTest::keyClick(m_window, Qt::Key_J);
        QTest::keyClick(m_window, Qt::Key_K);
        QTest::keyClick(m_window, Qt::Key_R);
        QTRY_VERIFY(editor->property("text").toString().contains(QStringLiteral("jkr")));
        QVERIFY(pane->property("keyboardSelectedEventId").toString().isEmpty());
    }

    void aClickInTheTimelineThenTypingGoesToTheComposer()
    {
        openJoinedRoom();
        auto *pane = item("timelinePane");
        auto *list = item("timelineListView");
        auto *editor = item("composerInput");
        const QList<QQuickItem *> bodies = bodiesOnScreen();
        QVERIFY(bodies.size() >= 2);
        QTest::mouseClick(m_window, Qt::LeftButton, {}, besideText(bodies.at(1)));
        QTRY_VERIFY(list->hasActiveFocus());
        QVERIFY(pane->property("keyboardSelectedEventId").toString().isEmpty());
        for (const Qt::Key key : { Qt::Key_J, Qt::Key_U, Qt::Key_S, Qt::Key_T })
            QTest::keyClick(m_window, key);
        QTRY_VERIFY(editor->hasActiveFocus());
        QTRY_COMPARE(editor->property("text").toString(), QStringLiteral("just"));
        QVERIFY(pane->property("keyboardSelectedEventId").toString().isEmpty());
        QVERIFY(!m_controller->thread()->active());
    }

    void escapeWithTheInfoPanelOpenClosesItInsteadOfFocusingTheComposer()
    {
        openJoinedRoom();
        auto *pane = item("timelinePane");
        auto *list = item("timelineListView");
        auto *editor = item("composerInput");
        QVERIFY(pane && list && editor);
        QTest::keyClick(m_window, Qt::Key_Space, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(list->hasActiveFocus());
        QTRY_VERIFY(!pane->property("keyboardSelectedEventId").toString().isEmpty());
        const QString selected = pane->property("keyboardSelectedEventId").toString();

        QVERIFY(pane->setProperty("infoOpen", true));
        QTRY_VERIFY(pane->property("infoOpen").toBool());
        list->forceActiveFocus();
        QTRY_VERIFY(list->hasActiveFocus());
        QTest::keyClick(m_window, Qt::Key_Escape);
        QTRY_VERIFY(!pane->property("infoOpen").toBool());
        QCOMPARE(pane->property("keyboardSelectedEventId").toString(), selected);
        QVERIFY(!editor->hasActiveFocus());
    }

    void aClickOrEscapeLeavesAKeyboardSelection()
    {
        openJoinedRoom();
        auto *pane = item("timelinePane");
        auto *list = item("timelineListView");
        auto *editor = item("composerInput");
        QTest::keyClick(m_window, Qt::Key_Space, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(list->hasActiveFocus());
        QTRY_VERIFY(!pane->property("keyboardSelectedEventId").toString().isEmpty());
        const QString selected = pane->property("keyboardSelectedEventId").toString();

        QTest::keyClick(m_window, Qt::Key_Escape);
        QTRY_VERIFY(editor->hasActiveFocus());
        QVERIFY(pane->property("keyboardSelectedEventId").toString().isEmpty());
        QCOMPARE(pane->property("resumeSelectedEventId").toString(), selected);
        QCOMPARE(m_controller->pagination()->savedSelection(m_controller->currentRoomId()),
                 QString());

        QTest::keyClick(m_window, Qt::Key_Space, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(!pane->property("keyboardSelectedEventId").toString().isEmpty());
        const QList<QQuickItem *> bodies = bodiesOnScreen();
        QVERIFY(bodies.size() >= 2);
        QTest::mouseClick(m_window, Qt::LeftButton, {}, scenePoint(bodies.at(1), 4, 4));
        QTRY_VERIFY(pane->property("keyboardSelectedEventId").toString().isEmpty());
        QVERIFY(!pane->property("resumeSelectedEventId").toString().isEmpty());
        QTest::keyClick(m_window, Qt::Key_D);
        QTest::keyClick(m_window, Qt::Key_O);
        QTRY_COMPARE(editor->property("text").toString(), QStringLiteral("do"));

        // Deliberate entry from a click-focused view still navigates.
        QTest::mouseClick(m_window, Qt::LeftButton, {}, besideText(bodies.at(1)));
        QTRY_VERIFY(list->hasActiveFocus());
        QTest::keyClick(m_window, Qt::Key_Space, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(!pane->property("keyboardSelectedEventId").toString().isEmpty());
        const QString newest = pane->property("keyboardSelectedEventId").toString();
        QTest::keyClick(m_window, Qt::Key_K);
        QTRY_VERIFY(pane->property("keyboardSelectedEventId").toString() != newest);
        QVERIFY(!pane->property("keyboardSelectedEventId").toString().isEmpty());
        QCOMPARE(editor->property("text").toString(), QStringLiteral("do"));
    }

    void selectedMessageActionsRunFromTheKeyboard()
    {
        openJoinedRoom();
        QTest::keyClick(m_window, Qt::Key_Space,
                       Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(item("timelineListView")->hasActiveFocus());
        auto *pane = item("timelinePane");
        const QString selected =
            pane->property("keyboardSelectedEventId").toString();
        QVERIFY(!selected.isEmpty());
        auto *model = m_controller->timeline();
        const QString text = model->visibleTextForEvent(selected);
        const QString link = model->messagePermalink(selected);
        QVERIFY2(!text.isEmpty() && !link.isEmpty(),
                 "the selected row has nothing to copy, so the copies below "
                 "would pass vacuously");
        QGuiApplication::clipboard()->clear();

        QTest::keyClick(m_window, Qt::Key_C);
        QTRY_COMPARE(QGuiApplication::clipboard()->text(), link);
        QTest::keyClick(m_window, Qt::Key_C, Qt::ControlModifier);
        QTRY_COMPARE(QGuiApplication::clipboard()->text(), text);
        QCOMPARE(pane->property("keyboardSelectedEventId").toString(), selected);

        QVERIFY(!m_controller->forward()->active());
        QTest::keyClick(m_window, Qt::Key_F);
        QTRY_VERIFY(m_controller->forward()->active());
        QCOMPARE(m_controller->forward()->sourceEventId(), selected);
        m_controller->forward()->cancel();

        for (int i = 0; i < 40; ++i) {
            const QString cur =
                pane->property("keyboardSelectedEventId").toString();
            if (model->canRedactEvent(cur, false))
                break;
            QTest::keyClick(m_window, Qt::Key_K);
            QTRY_VERIFY(pane->property("keyboardSelectedEventId").toString()
                        != cur);
        }
        const bool redactable = model->canRedactEvent(
            pane->property("keyboardSelectedEventId").toString(), false);
        QTest::keyClick(m_window, Qt::Key_Delete);
        QVERIFY2(redactable,
                 "the selected message is not deletable, so the confirmation "
                 "path was not exercised");
        const auto findDialog = [&]() -> QObject * {
            QList<QQuickItem *> stack{ m_window->contentItem() };
            while (!stack.isEmpty()) {
                QQuickItem *it = stack.takeLast();
                if (auto *d = it->findChild<QObject *>(
                        QStringLiteral("messageDestructiveConfirmDialog")))
                    return d;
                stack.append(it->childItems());
            }
            return nullptr;
        };
        QTRY_VERIFY(findDialog() != nullptr);
        QTRY_VERIFY(findDialog()->property("visible").toBool());
    }

    void editRunsFromTheKeyboardAndSurvivesRebinding()
    {
        openJoinedRoom();
        auto *composer = m_controller->composer();
        auto *model = m_controller->timeline();
        auto *registry = m_controller->shortcuts();
        const int rows = model->rowCount();
        composer->setText(QStringLiteral("keyboard edit probe"));
        composer->send();
        QTRY_COMPARE(model->rowCount(), rows + 1);
        const QString sentId = model->eventIdAt(model->rowCount() - 1);
        QTRY_VERIFY(model->canEditEvent(sentId));
        QTest::keyClick(m_window, Qt::Key_Space,
                        Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_COMPARE(item("timelinePane")->property("keyboardSelectedEventId")
                         .toString(), sentId);
        QCOMPARE(registry->sequenceFor(QStringLiteral("timeline.editMessage")),
                 QStringLiteral("E"));
        QTest::keyClick(m_window, Qt::Key_E);
        QTRY_COMPARE(composer->editingEventId(), sentId);
        composer->cancelReplyOrEdit();
        QTRY_VERIFY(composer->editingEventId().isEmpty());

        QCOMPARE(registry->setBinding(QStringLiteral("timeline.editMessage"),
                                      QStringLiteral("Q")), QString());
        QTest::keyClick(m_window, Qt::Key_Space,
                        Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(item("timelineListView")->hasActiveFocus());
        QTest::keyClick(m_window, Qt::Key_Q);
        QTRY_COMPARE(composer->editingEventId(), sentId);
        composer->cancelReplyOrEdit();
        QTRY_VERIFY(composer->editingEventId().isEmpty());
        QTest::keyClick(m_window, Qt::Key_Space,
                        Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(item("timelineListView")->hasActiveFocus());
        QTest::keyClick(m_window, Qt::Key_E);
        QVERIFY(composer->editingEventId().isEmpty());
    }

    void pinTogglesFromTheKeyboard()
    {
        m_controller->findChild<MockMatrixClient *>()
            ->mockSupportsPinnedMessages = true;
        openJoinedRoom();
        auto *pane = item("timelinePane");
        auto *model = m_controller->timeline();
        auto *pinned = m_controller->pinned();
        QTest::keyClick(m_window, Qt::Key_Space,
                        Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(item("timelineListView")->hasActiveFocus());
        const QString selected =
            pane->property("keyboardSelectedEventId").toString();
        QVERIFY(!selected.isEmpty());
        const QVariantMap details = model->messageDetails(selected);
        QVERIFY2(!details.isEmpty()
                     && !details.value(QStringLiteral("redacted")).toBool(),
                 "the selected row is not pinnable, so the key was not exercised");
        QTRY_VERIFY(pinned->canPin());
        QTest::keyClick(m_window, Qt::Key_P);
        QTRY_VERIFY(pinned->isPinned(selected));
        QCOMPARE(pinned->ids().size(), 1);
        QTest::keyClick(m_window, Qt::Key_P);
        QTRY_VERIFY(!pinned->isPinned(selected));
    }

    void threadOpensFromTheKeyboard()
    {
        const QString room = QStringLiteral("!dev:lightning.example");
        m_controller->openRoom(room);
        QTRY_COMPARE(m_controller->currentRoomId(), room);
        QTRY_VERIFY(m_controller->timeline()->realEventCount() > 2);
        auto *pane = item("timelinePane");
        auto *model = m_controller->timeline();
        QStringList roots;
        for (const TimelineEvent &e : model->events())
            if (e.isThreadRoot)
                roots.append(e.eventId);
        QVERIFY(!roots.isEmpty());
        QTest::keyClick(m_window, Qt::Key_Space,
                        Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(item("timelineListView")->hasActiveFocus());
        for (int i = 0; i < 40; ++i) {
            const QString cur =
                pane->property("keyboardSelectedEventId").toString();
            if (roots.contains(cur))
                break;
            QTest::keyClick(m_window, Qt::Key_K);
            QTRY_VERIFY(pane->property("keyboardSelectedEventId").toString()
                        != cur);
        }
        const QString selected =
            pane->property("keyboardSelectedEventId").toString();
        QVERIFY2(roots.contains(selected), "no thread root was selected");
        QTest::keyClick(m_window, Qt::Key_T);
        QTRY_VERIFY(m_controller->thread()->active());
        QCOMPARE(m_controller->thread()->rootEventId(), selected);
        m_controller->thread()->close();
        QTRY_VERIFY(!m_controller->thread()->active());
    }

    void threadSelectionCopiesTextAndLinkFromTheKeyboard()
    {
        const QString room = QStringLiteral("!dev:lightning.example");
        m_controller->openRoom(room);
        QTRY_COMPARE(m_controller->currentRoomId(), room);
        QTRY_VERIFY(m_controller->timeline()->realEventCount() > 2);
        auto *model = m_controller->timeline();
        QString root;
        for (const TimelineEvent &e : model->events())
            if (e.isThreadRoot) {
                root = e.eventId;
                break;
            }
        QVERIFY(!root.isEmpty());
        m_controller->thread()->openThread(
            QStringLiteral("!dev:lightning.example"), root);
        QTRY_VERIFY(m_controller->thread()->model()->rowCount() > 2);
        QTest::qWait(300);
        auto *list = item("threadReplyList");
        QVERIFY(list);
        QVariant entered;
        QVERIFY(QMetaObject::invokeMethod(list, "enterMessageSelection",
                                          Q_RETURN_ARG(QVariant, entered),
                                          Q_ARG(QVariant, true)));
        QVERIFY(entered.toBool());
        QTRY_VERIFY(list->hasActiveFocus());
        const QString selected = list->property("selectedEventId").toString();
        QVERIFY(!selected.isEmpty());
        auto *threadModel = m_controller->thread()->model();
        const QString text = threadModel->copyTextForEvent(selected);
        const QString link = threadModel->messagePermalink(selected);
        QVERIFY2(!text.isEmpty() && !link.isEmpty(),
                 "the selected thread row has nothing to copy, so the copies "
                 "below would pass vacuously");
        QGuiApplication::clipboard()->clear();
        QTest::keyClick(m_window, Qt::Key_C, Qt::ControlModifier);
        QTRY_COMPARE(QGuiApplication::clipboard()->text(), text);
        QTest::keyClick(m_window, Qt::Key_C);
        QTRY_COMPARE(QGuiApplication::clipboard()->text(), link);
        QCOMPARE(list->property("selectedEventId").toString(), selected);
        m_controller->thread()->close();
    }

    void aRangeOfMessagesCopiesInDisplayOrderWithSenderAndTime()
    {
        openJoinedRoom();
        QTest::keyClick(m_window, Qt::Key_Space,
                       Qt::ControlModifier | Qt::ShiftModifier);
        auto *list = item("timelineListView");
        QTRY_VERIFY(list->hasActiveFocus());
        auto *pane = item("timelinePane");
        const QString newest = pane->property("keyboardSelectedEventId").toString();
        QVERIFY(!newest.isEmpty());
        QTest::keyClick(m_window, Qt::Key_K, Qt::ShiftModifier);
        QTest::keyClick(m_window, Qt::Key_K, Qt::ShiftModifier);
        const QString oldest = pane->property("keyboardSelectedEventId").toString();
        QVERIFY(oldest != newest);
        const QStringList ids = rangeIds(list);
        QVERIFY2(ids.size() >= 3, qPrintable(QString::number(ids.size())));
        QCOMPARE(ids.first(), oldest);
        QCOMPARE(ids.last(), newest);
        const QString expected = expectedBlocks(
            m_controller->timeline(), ids, m_controller->settings()->clockTimeFormat());
        QVERIFY(expected.contains(QStringLiteral(" \u2014 ")));

        QGuiApplication::clipboard()->clear();
        QTest::keyClick(m_window, Qt::Key_C, Qt::ShiftModifier);
        QTRY_COMPARE(QGuiApplication::clipboard()->text(), expected);

        QTest::keyClick(m_window, Qt::Key_J);
        QTRY_VERIFY(rangeIds(list).isEmpty());
    }

    void bodyCopyUsesTheWholeRangeInEitherDirection_data()
    {
        QTest::addColumn<bool>("older");
        QTest::newRow("newer to older") << true;
        QTest::newRow("older to newer") << false;
    }

    void bodyCopyUsesTheWholeRangeInEitherDirection()
    {
        QFETCH(bool, older);
        openJoinedRoom();
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString room = m_controller->currentRoomId();
        TimelineEvent a;
        a.eventId = QStringLiteral("$copy-a:lightning.example");
        a.sender = QStringLiteral("@peer:example.org");
        a.timestamp = QDateTime::currentDateTimeUtc().addSecs(-1);
        a.body = QStringLiteral("A\nsecond line");
        TimelineEvent b = a;
        b.eventId = QStringLiteral("$copy-b:lightning.example");
        b.timestamp = a.timestamp.addSecs(1);
        b.body = QStringLiteral("B");
        mock->resetTimelineForTest(room, {a, b}, 0);
        auto *model = m_controller->timeline();
        auto *pane = item("timelinePane");
        auto *view = item("timelineListView");
        QVERIFY(pane && view);
        QTRY_VERIFY(view->property("presentationReady").toBool());
        auto *clipboard = QGuiApplication::clipboard();
        const auto selected = [&] {
            return pane->property("keyboardSelectedEventId").toString();
        };
        const auto copy = [&](Qt::Key key, Qt::KeyboardModifiers modifiers) {
            clipboard->setText(QStringLiteral("untouched"));
            QTest::keyClick(m_window, key, modifiers);
        };
        const QString timeFormat = m_controller->settings()->clockTimeFormat();
        const QString singleWithContext = expectedBlocks(model, {b.eventId}, timeFormat);
        QVERIFY(singleWithContext.endsWith(QStringLiteral("\nB")));
        QTest::keyClick(m_window, Qt::Key_Space,
                        Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_COMPARE(selected(), b.eventId);
        copy(Qt::Key_C, Qt::ControlModifier);
        QTRY_COMPARE(clipboard->text(), QStringLiteral("B"));
        copy(Qt::Key_C, Qt::ShiftModifier);
        QTRY_COMPARE(clipboard->text(), singleWithContext);
        if (!older) {
            QTest::keyClick(m_window, Qt::Key_K);
            QTRY_COMPARE(selected(), a.eventId);
        }

        QTest::keyClick(m_window, older ? Qt::Key_K : Qt::Key_J, Qt::ShiftModifier);
        QTRY_COMPARE(rangeIds(view), (QStringList{a.eventId, b.eventId}));
        copy(Qt::Key_C, Qt::ControlModifier);
        QTRY_COMPARE(clipboard->text(), QStringLiteral("A\nsecond line\n\nB"));
        const QString withContext = expectedBlocks(model, {a.eventId, b.eventId}, timeFormat);
        QVERIFY(!withContext.isEmpty());
        copy(Qt::Key_C, Qt::ShiftModifier);
        QTRY_COMPARE(clipboard->text(), withContext);

        auto *registry = m_controller->shortcuts();
        QCOMPARE(registry->setBinding(QStringLiteral("timeline.copyMessageText"),
                                      QStringLiteral("Y")), QString());
        copy(Qt::Key_Y, Qt::NoModifier);
        QTRY_COMPARE(clipboard->text(), QStringLiteral("A\nsecond line\n\nB"));
        QTest::keyClick(m_window, older ? Qt::Key_J : Qt::Key_K, Qt::ShiftModifier);
        const TimelineEvent &anchor = older ? b : a;
        QTRY_COMPARE(selected(), anchor.eventId);
        QTRY_COMPARE(rangeIds(view), QStringList{anchor.eventId});
        copy(Qt::Key_Y, Qt::NoModifier);
        QTRY_COMPARE(clipboard->text(), anchor.body);

        QTest::keyClick(m_window, Qt::Key_Escape);
        QTRY_VERIFY(selected().isEmpty());
        auto *editor = item("composerInput");
        QTRY_VERIFY(editor && editor->hasActiveFocus());
        clipboard->setText(QStringLiteral("untouched"));
        QTest::keyClick(m_window, Qt::Key_Y);
        QTRY_COMPARE(m_controller->composer()->text(), QStringLiteral("y"));
        QCOMPARE(clipboard->text(), QStringLiteral("untouched"));
        QVERIFY(QMetaObject::invokeMethod(editor, "selectAll"));
        copy(Qt::Key_C, Qt::ControlModifier);
        QTRY_COMPARE(clipboard->text(), QStringLiteral("y"));
    }

    void aRangeEndingOnAnUncaptionedFileStillCopiesTheOtherMessages()
    {
        openJoinedRoom();
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString room = m_controller->currentRoomId();
        TimelineEvent a;
        a.eventId = QStringLiteral("$edge-a:lightning.example");
        a.sender = QStringLiteral("@peer:example.org");
        a.timestamp = QDateTime::currentDateTimeUtc().addSecs(-2);
        a.body = QStringLiteral("A");
        TimelineEvent b = a;
        b.eventId = QStringLiteral("$edge-b:lightning.example");
        b.timestamp = a.timestamp.addSecs(1);
        b.body = QStringLiteral("B");
        TimelineEvent file = a;
        file.eventId = QStringLiteral("$edge-file:lightning.example");
        file.timestamp = b.timestamp.addSecs(1);
        file.type = TimelineEvent::File;
        file.body = QStringLiteral("notes.pdf");
        file.mediaFilename = QStringLiteral("notes.pdf");
        mock->resetTimelineForTest(room, {a, b, file}, 0);
        auto *model = m_controller->timeline();
        auto *pane = item("timelinePane");
        auto *view = item("timelineListView");
        QVERIFY(pane && view);
        QTRY_VERIFY(view->property("presentationReady").toBool());
        QCOMPARE(model->copyTextForEvent(file.eventId), QString());
        const auto selected = [&] {
            return pane->property("keyboardSelectedEventId").toString();
        };
        auto *clipboard = QGuiApplication::clipboard();
        const auto copy = [&](Qt::KeyboardModifiers modifiers) {
            clipboard->setText(QStringLiteral("untouched"));
            QTest::keyClick(m_window, Qt::Key_C, modifiers);
        };

        QTest::keyClick(m_window, Qt::Key_Space,
                        Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_COMPARE(selected(), file.eventId);
        QTest::keyClick(m_window, Qt::Key_K);
        QTest::keyClick(m_window, Qt::Key_K);
        QTRY_COMPARE(selected(), a.eventId);
        QTest::keyClick(m_window, Qt::Key_J, Qt::ShiftModifier);
        QTest::keyClick(m_window, Qt::Key_J, Qt::ShiftModifier);
        QTRY_COMPARE(selected(), file.eventId);
        QTRY_COMPARE(rangeIds(view), (QStringList{a.eventId, b.eventId}));

        copy(Qt::ControlModifier);
        QTRY_COMPARE(clipboard->text(), QStringLiteral("A\n\nB"));
        const QString withContext = expectedBlocks(
            model, {a.eventId, b.eventId}, m_controller->settings()->clockTimeFormat());
        QVERIFY(!withContext.isEmpty());
        copy(Qt::ShiftModifier);
        QTRY_COMPARE(clipboard->text(), withContext);
    }

    void aForwardSelectionCarriesEachRowsTimeAndGoesOutInTimelineOrder()
    {
        openJoinedRoom();
        auto *model = m_controller->timeline();
        auto *forward = m_controller->forward();
        const QString roomId = m_controller->currentRoomId();
        forward->beginSelecting(roomId);
        struct Row { QQuickItem *delegate = nullptr; QString body; QDateTime when; };
        QHash<QString, Row> rows;
        QList<QQuickItem *> stack{ m_window->contentItem() };
        while (!stack.isEmpty()) {
            QQuickItem *it = stack.takeLast();
            stack.append(it->childItems());
            if (!it->property("rowSelectable").toBool()
                || it->property("timelineModel").value<QObject *>() != model)
                continue;
            QVariant id;
            if (!QMetaObject::invokeMethod(it, "eventIdForActions",
                                           Q_RETURN_ARG(QVariant, id)))
                continue;
            for (int r = 0; r < model->rowCount(); ++r) {
                if (model->eventIdAt(r) != id.toString())
                    continue;
                const QModelIndex idx = model->index(r, 0);
                const QString body =
                    model->data(idx, TimelineModel::BodyRole).toString();
                const QDateTime when =
                    model->data(idx, TimelineModel::TimestampRole).toDateTime();
                if (model->data(idx, TimelineModel::TypeRole).toInt()
                        == TimelineEvent::TextMessage
                    && !body.isEmpty() && when.isValid())
                    rows.insert(id.toString(), { it, body, when });
            }
        }
        QList<Row> ordered = rows.values();
        std::sort(ordered.begin(), ordered.end(),
                  [](const Row &a, const Row &b) { return a.when > b.when; });
        const Row newer = ordered.value(0);
        Row older;
        for (const Row &row : ordered) {
            if (row.when < newer.when && row.body != newer.body) {
                older = row;
                break;
            }
        }
        QVERIFY2(newer.delegate && older.delegate,
                 "no two text rows with different times to forward");

        QVERIFY(QMetaObject::invokeMethod(newer.delegate,
                                          "toggleSelectionForThisRow"));
        QVERIFY(QMetaObject::invokeMethod(older.delegate,
                                          "toggleSelectionForThisRow"));
        QCOMPARE(forward->selectedCount(), 2);

        auto *shortcuts = m_controller->shortcuts();
        const auto restore = qScopeGuard([&] { shortcuts->resetToDefault(QStringLiteral("dialog.submit")); });
        QCOMPARE(shortcuts->setBinding(QStringLiteral("dialog.submit"),
                                      QStringLiteral("Ctrl+Return")), QString());
        auto *pane = item("timelinePane");
        auto *view = item("timelineListView");
        QVERIFY(pane && view);
        auto *picker = pane->findChild<QObject *>(QStringLiteral("forwardSelectionDialog"));
        QVERIFY(picker);
        auto *editor = item("composerInput");
        QVERIFY(editor);
        editor->forceActiveFocus();
        QVERIFY(editor->hasActiveFocus());
        QTest::keyClick(m_window, Qt::Key_Return, Qt::ControlModifier);
        QVERIFY(!picker->property("visible").toBool());
        QCOMPARE(shortcuts->setBinding(QStringLiteral("dialog.submit"),
                                      QStringLiteral("Ctrl+Shift+Y")), QString());
        openSwitcher();
        QTest::keyClick(m_window, Qt::Key_Y, Qt::ControlModifier | Qt::ShiftModifier);
        QVERIFY(!picker->property("visible").toBool());
        QVERIFY(switcher()->property("opened").toBool());
        QTest::keyClick(m_window, Qt::Key_Escape);
        QTRY_VERIFY(!switcher()->property("visible").toBool());
        QCOMPARE(shortcuts->sequenceFor(QStringLiteral("app.openSettings")), QStringLiteral("Ctrl+,"));
        QCOMPARE(shortcuts->setBinding(QStringLiteral("dialog.submit"),
                                      QStringLiteral("Ctrl+,")), QString());
        view->forceActiveFocus();
        QVERIFY(view->hasActiveFocus());
        QTest::keyClick(m_window, Qt::Key_Comma, Qt::ControlModifier);
        QTRY_VERIFY(picker->property("opened").toBool());
        QCOMPARE(m_controller->currentScreen(), AppController::MainScreen);
        QCOMPARE(forward->selectedCount(), 2);
        QVERIFY(!forward->busy());
        QCOMPARE(forward->progressTotal(), 0);
        QTest::keyClick(m_window, Qt::Key_Escape);
        QTRY_VERIFY(!picker->property("visible").toBool());

        QStringList sent;
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        const auto capture = connect(mock, &MatrixClient::eventAppended, this,
            [&sent, &roomId](const QString &room, const TimelineEvent &event) {
                if (room == roomId)
                    sent << event.body;
            });
        forward->setForwardMode(QStringLiteral("context"));
        forward->sendSelection({ QVariantMap{
            { QStringLiteral("roomId"), roomId } } });
        disconnect(capture);
        QCOMPARE(sent.size(), 2);
        const QString roomName = m_controller->roomList()->findRoom(roomId)
                                     .value(QStringLiteral("name")).toString();
        QVERIFY(!roomName.isEmpty());
        for (const QString &copy : std::as_const(sent))
            QVERIFY2(copy.section(QLatin1Char('\n'), 0, 0)
                         .contains(QStringLiteral(" · in %1 · ").arg(roomName)),
                     qPrintable(QStringLiteral("no source room in: %1").arg(copy)));
        const Row expected[] = { older, newer };
        for (int i = 0; i < 2; ++i) {
            const QString stamp = QLocale().toString(
                expected[i].when.toLocalTime(), QStringLiteral("d MMM yyyy hh:mm"));
            QVERIFY2(sent.at(i).startsWith(QStringLiteral("Forwarded from"))
                         && sent.at(i).contains(stamp)
                         && sent.at(i).endsWith(expected[i].body),
                     qPrintable(QStringLiteral("copy %1: %2 (expected time %3)")
                                    .arg(i).arg(sent.at(i), stamp)));
        }
        forward->cancelSelecting();
    }

    void aMouseDragSelectsAcrossMessagesAndCopiesFromTheModel()
    {
        openJoinedRoom();
        QList<QQuickItem *> bodies = bodiesOnScreen();
        QVERIFY2(bodies.size() >= 3, qPrintable(QString::number(bodies.size())));
        QQuickItem *first = bodies.first();
        QQuickItem *last = bodies.last();
        QVERIFY(first->property("length").toInt() > 4);
        const QPoint press = scenePoint(first, 12, 4);
        const QPoint end = scenePoint(last, 12, last->height() - 4);
        QTest::mousePress(m_window, Qt::LeftButton, {}, press);
        for (int step = 1; step <= 8; ++step)
            QTest::mouseMove(m_window, press + (end - press) * step / 8);
        QTest::mouseRelease(m_window, Qt::LeftButton, {}, end);
        for (QQuickItem *body : bodies)
            QVERIFY2(!body->property("selectedText").toString().isEmpty(),
                     "every message between the ends is highlighted");

        auto *selection = item("timelineDragSelection");
        QVERIFY(selection);
        QVariant idsValue = selection->property("ids");
        if (idsValue.userType() == qMetaTypeId<QJSValue>())
            idsValue = idsValue.value<QJSValue>().toVariant();
        const QStringList ids = idsValue.toStringList();
        QVERIFY2(ids.size() >= 3, qPrintable(ids.join(u',')));

        auto *model = m_controller->timeline();
        const QString tail = first->property("selectedText").toString()
                                 .replace(QChar::ParagraphSeparator, u'\n');
        const QString head = last->property("selectedText").toString()
                                 .replace(QChar::ParagraphSeparator, u'\n');
        QVERIFY2(tail.size() < model->visibleTextForEvent(ids.first()).size(),
                 "the first message is selected from the press, not whole");
        QVERIFY(model->visibleTextForEvent(ids.first()).endsWith(tail));
        QVERIFY(model->visibleTextForEvent(ids.last()).startsWith(head));
        const QString expected = expectedBlocks(
            model, ids, m_controller->settings()->clockTimeFormat(), tail, head);
        QVERIFY(!expected.isEmpty());

        QGuiApplication::clipboard()->clear();
        QTest::keyClick(m_window, Qt::Key_C, Qt::ControlModifier);
        QTRY_COMPARE(QGuiApplication::clipboard()->text(), expected);

        QTest::mouseClick(m_window, Qt::LeftButton, {}, scenePoint(bodies.at(1), 4, 4));
        QTRY_VERIFY(!selection->property("active").toBool());
        QVERIFY(last->property("selectedText").toString().isEmpty());
        QVERIFY(first->property("selectedText").toString().isEmpty());
    }

    void aDragThatEndsInsideACodeBlockCopiesTheCode()
    {
        openJoinedRoom();
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString room = m_controller->currentRoomId();
        TimelineEvent prose;
        prose.eventId = QStringLiteral("$drag-code-prose:lightning.example");
        prose.sender = QStringLiteral("@peer:example.org");
        prose.timestamp = QDateTime::currentDateTimeUtc().addSecs(-2);
        prose.body = QStringLiteral("Selection starts here");
        TimelineEvent code = prose;
        code.eventId = QStringLiteral("$drag-code:lightning.example");
        code.timestamp = prose.timestamp.addSecs(1);
        code.body = QStringLiteral(
            "```rust\nfn main() {\n    println!(\"hi\");\n}\n```");
        code.formattedBody = QStringLiteral(
            "<pre><code class=\"language-rust\">fn main() {\n"
            "    println!(&quot;hi&quot;);\n}</code></pre>");
        mock->resetTimelineForTest(room, {prose, code}, 0);
        auto *view = item("timelineListView");
        QVERIFY(view);
        QTRY_VERIFY(view->property("presentationReady").toBool());

        QQuickItem *body = nullptr;
        QQuickItem *codeText = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT(([&] {
            codeText = item("codeBlockText");
            if (!codeText || !codeText->isVisible() || codeText->height() <= 4)
                return false;
            const qreal codeY = codeText->mapToScene(QPointF(0, 0)).y();
            body = nullptr;
            for (QQuickItem *candidate : itemsNamed(QStringLiteral("messageBody"))) {
                if (!candidate->isVisible() || candidate->height() <= 4
                        || candidate->property("length").toInt() <= 0)
                    continue;
                if (candidate->mapToScene(QPointF(0, 0)).y() < codeY) {
                    body = candidate;
                    break;
                }
            }
            return body != nullptr;
        })(), 5000);

        const QPoint press = scenePoint(body, 20, body->height() / 2);
        const QPoint end = codeText->mapToScene(
            QPointF(40, codeText->height() / 2)).toPoint();
        QTest::mousePress(m_window, Qt::LeftButton, {}, press);
        for (int step = 1; step <= 8; ++step)
            QTest::mouseMove(m_window, press + (end - press) * step / 8);
        QTest::mouseRelease(m_window, Qt::LeftButton, {}, end);

        auto *selection = item("timelineDragSelection");
        QVERIFY(selection);
        QStringList ids;
        QTRY_VERIFY_WITH_TIMEOUT(([&] {
            QVariant value = selection->property("ids");
            if (value.userType() == qMetaTypeId<QJSValue>())
                value = value.value<QJSValue>().toVariant();
            ids = value.toStringList();
            return ids.size() == 2;
        })(), 3000);
        QCOMPARE(ids.size(), 2);
        QVERIFY(ids.contains(prose.eventId));
        QVERIFY(ids.contains(code.eventId));
        QVERIFY2(!codeText->property("selectedText").toString().isEmpty(),
                 "the code block was not highlighted as part of the selection");

        QGuiApplication::clipboard()->clear();
        QTest::keyClick(m_window, Qt::Key_C, Qt::ControlModifier);
        QTRY_VERIFY(!QGuiApplication::clipboard()->text().isEmpty());
        const QString copied = QGuiApplication::clipboard()->text();
        const int proseAt = copied.indexOf(QStringLiteral("here"));
        const int codeAt = copied.indexOf(QStringLiteral("fn main()"));
        QVERIFY2(proseAt >= 0, qPrintable(copied));
        QVERIFY2(codeAt >= 0, qPrintable(copied));
        QVERIFY2(proseAt < codeAt, qPrintable(copied));
        QTest::keyClick(m_window, Qt::Key_Escape);
    }

    void aDragAcrossACodeBlockInsideOneMessageCopiesTheCode()
    {
        openJoinedRoom();
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString room = m_controller->currentRoomId();
        TimelineEvent message;
        message.eventId = QStringLiteral("$drag-one-code:lightning.example");
        message.sender = QStringLiteral("@peer:example.org");
        message.timestamp = QDateTime::currentDateTimeUtc().addSecs(-1);
        message.body = QStringLiteral("Before the code\n    return x;\nAfter");
        message.formattedBody = QStringLiteral(
            "<p>Before the code</p>"
            "<pre><code class=\"language-cpp\">int x = 1;\n"
            "    return x;</code></pre><p>After</p>");
        mock->resetTimelineForTest(room, {message}, 0);
        auto *view = item("timelineListView");
        QVERIFY(view);
        QTRY_VERIFY(view->property("presentationReady").toBool());

        QQuickItem *codeText = nullptr;
        QList<QQuickItem *> prose;
        QTRY_VERIFY_WITH_TIMEOUT(([&] {
            codeText = item("codeBlockText");
            prose = itemsNamed(QStringLiteral("messageSegmentText"));
            if (!codeText || !codeText->isVisible() || codeText->height() <= 4
                    || prose.size() != 2)
                return false;
            std::sort(prose.begin(), prose.end(),
                      [](QQuickItem *a, QQuickItem *b) {
                          return a->mapToScene(QPointF(0, 0)).y()
                                 < b->mapToScene(QPointF(0, 0)).y();
                      });
            return prose.first()->height() > 4 && prose.last()->height() > 4;
        })(), 5000);

        QQuickItem *before = prose.first();
        const QPoint press = scenePoint(before, 10, before->height() / 2);
        const QPoint end = codeText->mapToScene(
            QPointF(30, std::min<qreal>(30, codeText->height() / 2))).toPoint();
        QTest::mousePress(m_window, Qt::LeftButton, {}, press);
        for (int step = 1; step <= 8; ++step)
            QTest::mouseMove(m_window, press + (end - press) * step / 8);
        QTest::mouseRelease(m_window, Qt::LeftButton, {}, end);

        QTRY_VERIFY_WITH_TIMEOUT(
            !codeText->property("selectedText").toString().isEmpty(), 3000);
        auto *selection = item("timelineDragSelection");
        QVERIFY(selection);
        QTRY_VERIFY(selection->property("active").toBool());

        QGuiApplication::clipboard()->clear();
        QTest::keyClick(m_window, Qt::Key_C, Qt::ControlModifier);
        QTRY_VERIFY(!QGuiApplication::clipboard()->text().isEmpty());
        const QString copied = QGuiApplication::clipboard()->text();
        const int proseAt = copied.indexOf(QStringLiteral("the code"));
        const int codeAt = copied.indexOf(QStringLiteral("int x = 1"));
        QVERIFY2(proseAt >= 0, qPrintable(copied));
        QVERIFY2(codeAt >= 0, qPrintable(copied));
        QVERIFY2(proseAt < codeAt, qPrintable(copied));
        QTest::keyClick(m_window, Qt::Key_Escape);
    }

    void aDragPastTheEndOfACodeBlockCopiesTheCode_data()
    {
        QTest::addColumn<QString>("endAt");
        QTest::newRow("header") << QStringLiteral("header");
        QTest::newRow("belowLastLine") << QStringLiteral("belowLastLine");
    }

    void aDragPastTheEndOfACodeBlockCopiesTheCode()
    {
        QFETCH(QString, endAt);
        openJoinedRoom();
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString room = m_controller->currentRoomId();
        TimelineEvent message;
        message.eventId = QStringLiteral("$drag-one-code-end:lightning.example");
        message.sender = QStringLiteral("@peer:example.org");
        message.timestamp = QDateTime::currentDateTimeUtc().addSecs(-1);
        message.body = QStringLiteral("Before the code\nint x = 1;");
        message.formattedBody = QStringLiteral(
            "<p>Before the code</p>"
            "<pre><code class=\"language-cpp\">int x = 1;</code></pre>");
        mock->resetTimelineForTest(room, {message}, 0);
        auto *view = item("timelineListView");
        QVERIFY(view);
        QTRY_VERIFY(view->property("presentationReady").toBool());

        QQuickItem *codeText = nullptr;
        QQuickItem *block = nullptr;
        QQuickItem *before = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT(([&] {
            codeText = item("codeBlockText");
            const QList<QQuickItem *> prose = itemsNamed(
                QStringLiteral("messageSegmentText"));
            if (!codeText || !codeText->isVisible() || codeText->height() <= 4
                    || prose.size() != 1 || prose.first()->height() <= 4)
                return false;
            before = prose.first();
            block = codeText->parentItem();
            while (block && !block->property("horizontalOverflow").isValid())
                block = block->parentItem();
            return block != nullptr;
        })(), 5000);

        const QPoint press = scenePoint(before, 10, before->height() / 2);
        QPoint end;
        if (endAt == QStringLiteral("header")) {
            const qreal padding = block->property("framePadding").toReal();
            end = block->mapToScene(
                QPointF(block->width() / 2, padding + 12)).toPoint();
        } else {
            end = codeText->mapToScene(
                QPointF(20, codeText->height() + 2)).toPoint();
        }
        QTest::mousePress(m_window, Qt::LeftButton, {}, press);
        for (int step = 1; step <= 8; ++step)
            QTest::mouseMove(m_window, press + (end - press) * step / 8);
        QTest::mouseRelease(m_window, Qt::LeftButton, {}, end);

        auto *selection = item("timelineDragSelection");
        QVERIFY(selection);
        QTRY_VERIFY_WITH_TIMEOUT(selection->property("active").toBool(), 3000);
        QVERIFY2(!codeText->property("selectedText").toString().isEmpty(),
                 "the code block was not highlighted as part of the selection");

        QGuiApplication::clipboard()->clear();
        QTest::keyClick(m_window, Qt::Key_C, Qt::ControlModifier);
        QTRY_VERIFY(!QGuiApplication::clipboard()->text().isEmpty());
        const QString copied = QGuiApplication::clipboard()->text();
        const int proseAt = copied.indexOf(QStringLiteral("the code"));
        const int codeAt = copied.indexOf(QStringLiteral("int x = 1;"));
        QVERIFY2(proseAt >= 0, qPrintable(copied));
        QVERIFY2(codeAt >= 0, qPrintable(copied));
        QVERIFY2(proseAt < codeAt, qPrintable(copied));
        QVERIFY2(copied.contains(QStringLiteral("```cpp\nint x = 1;\n```")),
                 qPrintable(copied));
        QTest::keyClick(m_window, Qt::Key_Escape);
    }

    void aSelectedCodeBlockCopiesVerbatimAndFenced()
    {
        openJoinedRoom();
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString room = m_controller->currentRoomId();
        const QString longLine = QStringLiteral("let v = ")
                                 + QString(200, QLatin1Char('x'))
                                 + QStringLiteral(";");
        const QString code = QStringLiteral("int x = 1;\n    return x;\n")
                             + longLine;
        TimelineEvent message;
        message.eventId = QStringLiteral("$one-code-selection:lightning.example");
        message.sender = QStringLiteral("@peer:example.org");
        message.timestamp = QDateTime::currentDateTimeUtc().addSecs(-1);
        message.body = QStringLiteral("Before the code\n") + code
                       + QStringLiteral("\nAfter");
        message.formattedBody = QStringLiteral(
            "<p>Before the code</p><pre><code class=\"language-cpp\">")
            + code.toHtmlEscaped() + QStringLiteral("</code></pre><p>After</p>");
        mock->resetTimelineForTest(room, {message}, 0);
        auto *view = item("timelineListView");
        QVERIFY(view);
        QTRY_VERIFY(view->property("presentationReady").toBool());

        QQuickItem *codeText = nullptr;
        QQuickItem *scroll = nullptr;
        QList<QQuickItem *> prose;
        QTRY_VERIFY_WITH_TIMEOUT(([&] {
            codeText = item("codeBlockText");
            scroll = item("codeBlockScroll");
            prose = itemsNamed(QStringLiteral("messageSegmentText"));
            if (!codeText || !scroll || !codeText->isVisible()
                    || codeText->height() <= 4 || prose.size() != 2)
                return false;
            std::sort(prose.begin(), prose.end(),
                      [](QQuickItem *a, QQuickItem *b) {
                          return a->mapToScene(QPointF(0, 0)).y()
                                 < b->mapToScene(QPointF(0, 0)).y();
                      });
            return prose.first()->height() > 4 && prose.last()->height() > 4;
        })(), 5000);

        QQuickItem *row = codeText->parentItem();
        while (row && row->objectName() != QLatin1String("messageDelegateRoot"))
            row = row->parentItem();
        QVERIFY(row);
        QQuickItem *block = codeText->parentItem();
        while (block && !block->property("horizontalOverflow").isValid())
            block = block->parentItem();
        QVERIFY(block);
        QTRY_VERIFY(block->property("horizontalOverflow").toBool());

        for (QQuickItem *text : prose)
            QVERIFY(QMetaObject::invokeMethod(text, "selectAll"));
        QVERIFY(QMetaObject::invokeMethod(codeText, "selectAll"));
        scroll->setProperty("contentX",
                            scroll->property("contentWidth").toReal());
        QVERIFY(scroll->property("contentX").toReal() > 0);

        QVariant selectedValue;
        QVERIFY(QMetaObject::invokeMethod(row, "dragSelectedText",
                                          Q_RETURN_ARG(QVariant, selectedValue)));
        QString selected = selectedValue.toString();
        const QString fenced = QStringLiteral("```cpp\n") + code
                               + QStringLiteral("\n```");
        QVERIFY2(selected.contains(fenced), qPrintable(selected));
        const int before = selected.indexOf(QStringLiteral("Before the code"));
        const int fence = selected.indexOf(fenced);
        const int after = selected.indexOf(QStringLiteral("After"));
        QVERIFY(before >= 0 && before < fence && fence < after);

        for (QQuickItem *text : prose)
            QVERIFY(QMetaObject::invokeMethod(text, "deselect"));
        QVERIFY(QMetaObject::invokeMethod(codeText, "select", Q_ARG(int, 4),
                                          Q_ARG(int, int(code.size()))));
        QVERIFY(QMetaObject::invokeMethod(row, "dragSelectedText",
                                          Q_RETURN_ARG(QVariant, selectedValue)));
        QCOMPARE(selectedValue.toString(),
                 QStringLiteral("```cpp\n") + code.mid(4)
                 + QStringLiteral("\n```"));
    }

    void aModelResetAfterTheTouchedRowsAreDestroyedClearsTheSelection()
    {
        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData(R"QML(
import QtQuick
import MatrixClient
Item {
    id: top
    QtObject {
        id: stub
        signal modelReset()
        function stableIdAt(row) { return ["a", "b"][row] || "" }
        function rowForStableId(id) { return ["a", "b"].indexOf(id) }
        function messageIdsInRows(lo, hi) { return ["a", "b"].slice(lo, hi + 1) }
    }
    Component {
        id: row
        Item { function applyDragSelection(mode, point, keep) {} }
    }
    property alias selection: selection
    property alias stubModel: stub
    MessageDragSelection { id: selection; model: stub }
    function touchTwoRows() {
        var a = row.createObject(top), b = row.createObject(top)
        selection.originStable = "a"
        selection.currentStable = "b"
        selection.touched = [a, b]
        selection.ids = ["a", "b"]
        a.destroy()
        b.destroy()
    }
}
)QML", QUrl());
        QScopedPointer<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        QTest::failOnWarning(QRegularExpression(QStringLiteral("MessageDragSelection")));
        QVERIFY(QMetaObject::invokeMethod(root.get(), "touchTwoRows"));
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        auto *stub = root->property("stubModel").value<QObject *>();
        QVERIFY(QMetaObject::invokeMethod(stub, "modelReset"));
        auto *selection = root->property("selection").value<QObject *>();
        QVERIFY(!selection->property("active").toBool());
        QCOMPARE(selection->property("originStable").toString(), QString());
        QVariant touched = selection->property("touched");
        if (touched.userType() == qMetaTypeId<QJSValue>())
            touched = touched.value<QJSValue>().toVariant();
        QVERIFY(touched.toList().isEmpty());
    }

    void aDragThatAutoScrollsKeepsItsStartMessage_data()
    {
        QTest::addColumn<bool>("upward");
        QTest::newRow("up") << true;
        QTest::newRow("down") << false;
    }

    void aDragThatAutoScrollsKeepsItsStartMessage()
    {
        QFETCH(bool, upward);
        openJoinedRoom();
        auto *list = item("timelineListView");
        if (!upward) {
            QVariant maximum;
            QVERIFY(QMetaObject::invokeMethod(list, "wheelMaxY", Q_RETURN_ARG(QVariant, maximum)));
            const qreal y = std::min(maximum.toReal(), list->property("contentY").toReal() + 1500);
            QVERIFY(list->setProperty("contentY", y));
            QTest::qWait(300);
        }
        const QList<QQuickItem *> bodies = bodiesOnScreen();
        QVERIFY2(bodies.size() >= 2, qPrintable(QString::number(bodies.size())));
        QQuickItem *start = upward ? bodies.last() : bodies.first();
        QVERIFY(start->property("length").toInt() > 4);
        const QPoint press = scenePoint(start, 30, start->height() / 2);
        const QRectF view = list->mapRectToScene(QRectF(0, 0, list->width(), list->height()));
        const QPoint edge(press.x(), int(upward ? view.top() + 10 : view.bottom() - 10));
        const qreal before = list->property("contentY").toReal();
        QTest::mousePress(m_window, Qt::LeftButton, {}, press);
        for (int step = 1; step <= 8; ++step)
            QTest::mouseMove(m_window, press + (edge - press) * step / 8);
        QTest::qWait(500);
        QTest::mouseRelease(m_window, Qt::LeftButton, {}, edge);
        QVERIFY2(std::abs(list->property("contentY").toReal() - before) > start->height() + 48,
                 "the drag auto-scrolled past the start row's height");

        auto *selection = item("timelineDragSelection");
        QVERIFY(selection->property("active").toBool());
        QVariant idsValue = selection->property("ids");
        if (idsValue.userType() == qMetaTypeId<QJSValue>())
            idsValue = idsValue.value<QJSValue>().toVariant();
        const QStringList ids = idsValue.toStringList();
        QVERIFY(ids.size() >= 2);
        const QString full = m_controller->timeline()->visibleTextForEvent(
            upward ? ids.last() : ids.first());
        const QString part = start->property("selectedText").toString()
                                 .replace(QChar::ParagraphSeparator, u'\n');
        QVERIFY2(!part.isEmpty(), "the start message keeps its selection");
        QVERIFY2(part.size() < full.size(), "the start message is selected from the press");
        QVERIFY(upward ? full.startsWith(part) : full.endsWith(part));

        QGuiApplication::clipboard()->clear();
        QTest::keyClick(m_window, Qt::Key_C, Qt::ControlModifier);
        QTRY_VERIFY(!QGuiApplication::clipboard()->text().isEmpty());
        QVERIFY(upward ? QGuiApplication::clipboard()->text().endsWith(part)
                       : QGuiApplication::clipboard()->text().contains(part));
        QTest::keyClick(m_window, Qt::Key_Escape);
    }

    void aDragThatStaysInOneMessageSelectsOnlyItsText()
    {
        openJoinedRoom();
        const QList<QQuickItem *> bodies = bodiesOnScreen();
        QVERIFY(!bodies.isEmpty());
        QQuickItem *body = bodies.first();
        QVERIFY(body->property("length").toInt() > 4);
        const QPoint press = scenePoint(body, 2, 4);
        QTest::mousePress(m_window, Qt::LeftButton, {}, press);
        QTest::mouseMove(m_window, press + QPoint(10, 0));
        QTest::mouseMove(m_window, press + QPoint(30, 0));
        QTest::mouseRelease(m_window, Qt::LeftButton, {}, press + QPoint(30, 0));
        QVERIFY(!body->property("selectedText").toString().isEmpty());
        QVERIFY(item("timelineDragSelection"));
        QVERIFY(!item("timelineDragSelection")->property("active").toBool());
        QTest::keyClick(m_window, Qt::Key_Escape);
    }

    void holdInThePaddingSelectsFromTheFirstCharacter_data()
    {
        QTest::addColumn<int>("layout");
        QTest::addColumn<int>("bubbleScope");
        QTest::newRow("modern") << 0 << 0;
        QTest::newRow("bubbles") << 1 << 2;
        QTest::newRow("irc") << 2 << 0;
    }

    void holdInThePaddingSelectsFromTheFirstCharacter()
    {
        QFETCH(int, layout);
        QFETCH(int, bubbleScope);
        QVERIFY(m_controller->settings()->setProperty("messageLayout", layout));
        QVERIFY(m_controller->settings()->setProperty("bubbleScope", bubbleScope));
        openJoinedRoom();
        QQuickItem *body = firstLongBody(bodiesOnScreen());
        QVERIFY(body);
        const QPoint press = leftOfText(body);
        QVERIFY(!body->mapRectToScene(QRectF(0, 0, body->width(), body->height()))
                     .contains(QPointF(press)));
        const qreal endX = qMin(48.0, body->width() * 0.6);
        const int expectedEnd = posAt(body, QPointF(endX, 4));
        QVERIFY(expectedEnd > 0);
        const QPoint end = scenePoint(body, endX, 4);
        auto *selection = item("timelineDragSelection");
        auto *list = item("timelineListView");
        QVERIFY(selection && list);
        auto *cursor = selection->findChild<QObject *>(
            QStringLiteral("holdSelectCursor"));
        QVERIFY(cursor);
        QTest::mousePress(m_window, Qt::LeftButton, {}, press);
        QVERIFY(!selection->property("holdArmed").toBool());
        QTRY_VERIFY_WITH_TIMEOUT(selection->property("holdArmed").toBool(), 3000);
        QCOMPARE(cursor->property("cursorShape").toInt(), int(Qt::IBeamCursor));
        QVERIFY(!list->property("interactive").toBool());
        QTest::mouseMove(m_window, end);
        QTest::mouseRelease(m_window, Qt::LeftButton, {}, end);
        QTRY_VERIFY(list->property("interactive").toBool());
        QVERIFY(!selection->property("holdArmed").toBool());
        QCOMPARE(body->property("selectionStart").toInt(), 0);
        QCOMPARE(body->property("selectionEnd").toInt(), expectedEnd);
        const QString selected = body->property("selectedText").toString()
                                     .replace(QChar::ParagraphSeparator, u'\n');
        QVERIFY(!selected.isEmpty());
        QGuiApplication::clipboard()->clear();
        QTest::keyClick(m_window, Qt::Key_C, Qt::ControlModifier);
        QTRY_COMPARE(QGuiApplication::clipboard()->text(), selected);
        QTest::keyClick(m_window, Qt::Key_Escape);
    }

    void aHoldInThePaddingDragsAcrossMessages()
    {
        openJoinedRoom();
        const QList<QQuickItem *> bodies = bodiesOnScreen();
        QVERIFY(bodies.size() >= 2);
        QQuickItem *first = nullptr;
        QQuickItem *second = nullptr;
        for (int i = 0; i + 1 < bodies.size(); ++i) {
            if (bodies.at(i)->property("length").toInt() >= 8
                && bodies.at(i + 1)->property("length").toInt() >= 8) {
                first = bodies.at(i);
                second = bodies.at(i + 1);
                break;
            }
        }
        QVERIFY(first && second);
        const qreal endX = qMin(40.0, second->width() * 0.6);
        const int expectedEnd = posAt(second, QPointF(endX, 4));
        QVERIFY(expectedEnd > 0);
        const QPoint press = leftOfText(first);
        const QPoint end = scenePoint(second, endX, 4);
        auto *selection = item("timelineDragSelection");
        QVERIFY(selection);
        QTest::mousePress(m_window, Qt::LeftButton, {}, press);
        QTRY_VERIFY_WITH_TIMEOUT(selection->property("holdArmed").toBool(), 3000);
        QTest::mouseMove(m_window, press + (end - press) * 1 / 2);
        QTest::mouseMove(m_window, end);
        QTest::mouseRelease(m_window, Qt::LeftButton, {}, end);
        QCOMPARE(first->property("selectionStart").toInt(), 0);
        QCOMPARE(first->property("selectionEnd").toInt(),
                 first->property("length").toInt());
        QCOMPARE(second->property("selectionStart").toInt(), 0);
        QCOMPARE(second->property("selectionEnd").toInt(), expectedEnd);
        QVariant idsValue = selection->property("ids");
        if (idsValue.userType() == qMetaTypeId<QJSValue>())
            idsValue = idsValue.value<QJSValue>().toVariant();
        QCOMPARE(idsValue.toStringList().size(), 2);
        QTest::keyClick(m_window, Qt::Key_Escape);
    }

    void aHoldOnTextAcrossAGroupedBlockPaintsFromThePressPoint()
    {
        openJoinedRoom();
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString room = m_controller->currentRoomId();
        QList<TimelineEvent> events;
        const QStringList texts = {
            QStringLiteral("t301 alpha hello one from bob"),
            QStringLiteral("t301 alpha hello two from bob"),
            QStringLiteral("t301 alpha hello three from bob"),
        };
        for (int i = 0; i < texts.size(); ++i) {
            TimelineEvent event;
            event.eventId = QStringLiteral("$hold-group-%1:lightning.example").arg(i);
            event.sender = QStringLiteral("@bob:example.org");
            event.timestamp = QDateTime::currentDateTimeUtc().addSecs(i - 2);
            event.body = texts.at(i);
            events.append(event);
        }
        mock->resetTimelineForTest(room, events, 0);
        auto *view = item("timelineListView");
        QVERIFY(view);
        QTRY_VERIFY(view->property("presentationReady").toBool());

        QList<QQuickItem *> bodies;
        QTRY_VERIFY_WITH_TIMEOUT(([&] {
            bodies = bodiesOnScreen();
            if (bodies.size() != 3)
                return false;
            for (int i = 0; i < 3; ++i) {
                if (bodies.at(i)->property("length").toInt() < 8)
                    return false;
            }
            return true;
        })(), 5000);
        QQuickItem *first = bodies.at(0);
        QQuickItem *second = bodies.at(1);
        QQuickItem *third = bodies.at(2);
        const int anchor = posAt(first, QPointF(12, 4));
        QVERIFY(anchor > 0);
        QVERIFY(anchor < first->property("length").toInt() / 2);
        const QPoint press = scenePoint(first, 12, 4);
        const QPoint end = scenePoint(third, third->width() - 6,
                                       third->height() - 4);
        auto *selection = item("timelineDragSelection");
        QVERIFY(selection);
        QTest::mousePress(m_window, Qt::LeftButton, {}, press);
        QTest::qWait(1200);
        for (int step = 1; step <= 8; ++step)
            QTest::mouseMove(m_window, press + (end - press) * step / 8);
        QTest::mouseRelease(m_window, Qt::LeftButton, {}, end);

        QCOMPARE(first->property("selectionStart").toInt(), anchor);
        QCOMPARE(first->property("selectionEnd").toInt(),
                 first->property("length").toInt());
        QCOMPARE(second->property("selectionStart").toInt(), 0);
        QCOMPARE(second->property("selectionEnd").toInt(),
                 second->property("length").toInt());
        QCOMPARE(third->property("selectionStart").toInt(), 0);
        QVariant idsValue = selection->property("ids");
        if (idsValue.userType() == qMetaTypeId<QJSValue>())
            idsValue = idsValue.value<QJSValue>().toVariant();
        QCOMPARE(idsValue.toStringList().size(), 3);

        QGuiApplication::clipboard()->clear();
        QTest::keyClick(m_window, Qt::Key_C, Qt::ControlModifier);
        QTRY_VERIFY(!QGuiApplication::clipboard()->text().isEmpty());
        const QString copied = QGuiApplication::clipboard()->text();
        for (const QString &text : texts)
            QVERIFY2(copied.contains(text), qPrintable(copied));
        QTest::keyClick(m_window, Qt::Key_Escape);
    }

    void aQuickClickOrDragInThePaddingDoesNotSelect()
    {
        openJoinedRoom();
        QQuickItem *body = firstLongBody(bodiesOnScreen());
        QVERIFY(body);
        auto *selection = item("timelineDragSelection");
        auto *list = item("timelineListView");
        auto *pane = item("timelinePane");
        auto *editor = item("composerInput");
        QVERIFY(selection && list && pane && editor);
        const QPoint press = leftOfText(body);
        QTest::mousePress(m_window, Qt::LeftButton, {}, press);
        QTest::mouseMove(m_window, press + QPoint(40, 0));
        QTest::qWait(500);
        QVERIFY(!selection->property("holdArmed").toBool());
        QTest::mouseRelease(m_window, Qt::LeftButton, {}, press + QPoint(40, 0));
        QVERIFY(body->property("selectedText").toString().isEmpty());
        QVERIFY(!selection->property("active").toBool());

        const QList<QQuickItem *> bodies = bodiesOnScreen();
        QVERIFY(bodies.size() >= 2);
        QTest::mouseClick(m_window, Qt::LeftButton, {}, besideText(bodies.at(1)));
        QVERIFY(body->property("selectedText").toString().isEmpty());
        QVERIFY(!selection->property("active").toBool());
        QTRY_VERIFY(list->hasActiveFocus());
        QVERIFY(pane->property("keyboardSelectedEventId").toString().isEmpty());
        for (const Qt::Key key : { Qt::Key_J, Qt::Key_U, Qt::Key_S, Qt::Key_T })
            QTest::keyClick(m_window, key);
        QTRY_VERIFY(editor->hasActiveFocus());
        QTRY_COMPARE(editor->property("text").toString(), QStringLiteral("just"));
        QVERIFY(pane->property("keyboardSelectedEventId").toString().isEmpty());
    }

    void aLinkClickStillReachesTheOpener_data()
    {
        QTest::addColumn<bool>("safe");
        QTest::newRow("web-link") << true;
        QTest::newRow("blocked-media") << false;
    }

    void aLinkClickStillReachesTheOpener()
    {
        QFETCH(bool, safe);
        openJoinedRoom();
        SelectionUrlSink browser;
        QDesktopServices::setUrlHandler(QStringLiteral("https"), &browser, "open");
        const auto restore = qScopeGuard([] {
            QDesktopServices::unsetUrlHandler(QStringLiteral("https"));
        });
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString room = m_controller->currentRoomId();
        TimelineEvent linkMessage;
        linkMessage.eventId = QStringLiteral("$hold-link:lightning.example");
        linkMessage.sender = QStringLiteral("@peer:example.org");
        linkMessage.timestamp = QDateTime::currentDateTimeUtc().addSecs(-1);
        linkMessage.body = QStringLiteral("shortcut now");
        linkMessage.formattedBody = QStringLiteral(
            "<a href=\"https://example.org/shortcut?access_token=xyz\">shortcut</a> now");
        if (safe)
            linkMessage.formattedBody = QStringLiteral(
                "<a href=\"https://example.org/shortcut\">shortcut</a> now");
        mock->resetTimelineForTest(room, {linkMessage}, 0);
        auto *view = item("timelineListView");
        QVERIFY(view);
        QTRY_VERIFY(view->property("presentationReady").toBool());
        QQuickItem *body = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT(([&] {
            for (QQuickItem *candidate : itemsNamed(QStringLiteral("messageBody"))) {
                if (candidate->isVisible() && candidate->height() > 4
                    && candidate->property("text").toString().contains(
                           QStringLiteral("shortcut"))) {
                    body = candidate;
                    return true;
                }
            }
            return false;
        })(), 5000);
        QRectF rect;
        QVERIFY(QMetaObject::invokeMethod(body, "positionToRectangle",
                                          Q_RETURN_ARG(QRectF, rect), Q_ARG(int, 4)));
        QVERIFY(rect.width() > 0);
        QSignalSpy notices(m_controller->media(), &MediaManager::noticeReported);
        const QPoint click = body->mapToScene(rect.center()).toPoint();
        QTest::mouseClick(m_window, Qt::LeftButton, {}, click);
        if (safe) {
            QTRY_COMPARE(browser.opened.size(), 1);
            QCOMPARE(browser.opened.first(), QUrl(QStringLiteral("https://example.org/shortcut")));
        } else {
            QTRY_VERIFY_WITH_TIMEOUT(notices.count() >= 1, 3000);
            QVERIFY(notices.at(0).at(0).toString()
                        .contains(QStringLiteral("Matrix media")));
            QVERIFY(browser.opened.isEmpty());
        }
        QVERIFY(!item("timelineDragSelection")->property("holdArmed").toBool());
        QVERIFY(!item("timelineDragSelection")->property("active").toBool());
    }

    void aHoldInThePaddingSelectsInThreadReplies()
    {
        const QString room = QStringLiteral("!dev:lightning.example");
        m_controller->openRoom(room);
        QTRY_COMPARE(m_controller->currentRoomId(), room);
        QTRY_VERIFY(m_controller->timeline()->realEventCount() > 2);
        QString root;
        for (const TimelineEvent &e : m_controller->timeline()->events()) {
            if (e.isThreadRoot) {
                root = e.eventId;
                break;
            }
        }
        QVERIFY(!root.isEmpty());
        m_controller->thread()->openThread(room, root);
        auto *model = m_controller->thread()->model();
        QTRY_VERIFY(model->rowCount() > 2);
        QTest::qWait(300);
        auto *list = item("threadReplyList");
        QVERIFY(list);
        QVERIFY(list->setProperty("currentIndex", model->rowCount() - 1));
        QQuickItem *body = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT(([&] {
            body = firstLongBody(threadBodiesOnScreen(list));
            return body != nullptr;
        })(), 5000);
        const qreal endX = qMin(48.0, body->width() * 0.6);
        const int expectedEnd = posAt(body, QPointF(endX, 4));
        QVERIFY(expectedEnd > 0);
        const QPoint press = leftOfText(body);
        QVERIFY(!body->mapRectToScene(QRectF(0, 0, body->width(), body->height()))
                     .contains(QPointF(press)));
        const QPoint end = scenePoint(body, endX, 4);
        auto *selection = item("threadDragSelection");
        QVERIFY(selection);
        QTest::mousePress(m_window, Qt::LeftButton, {}, press);
        QVERIFY(!selection->property("holdArmed").toBool());
        QTRY_VERIFY_WITH_TIMEOUT(selection->property("holdArmed").toBool(), 3000);
        QVERIFY(!list->property("interactive").toBool());
        QTest::mouseMove(m_window, end);
        QTest::mouseRelease(m_window, Qt::LeftButton, {}, end);
        QTRY_VERIFY(list->property("interactive").toBool());
        QCOMPARE(body->property("selectionStart").toInt(), 0);
        QCOMPARE(body->property("selectionEnd").toInt(), expectedEnd);
        QVariant idsValue = selection->property("ids");
        if (idsValue.userType() == qMetaTypeId<QJSValue>())
            idsValue = idsValue.value<QJSValue>().toVariant();
        QCOMPARE(idsValue.toStringList().size(), 1);
    }

    void escapeClearsAFocusedTextSelectionAndReturnsToTheComposer()
    {
        openJoinedRoom();
        const QList<QQuickItem *> bodies = bodiesOnScreen();
        QVERIFY(!bodies.isEmpty());
        QQuickItem *body = bodies.first();
        QVERIFY(body->property("length").toInt() >= 5);
        body->forceActiveFocus();
        QTRY_VERIFY(body->hasActiveFocus());
        QVERIFY(QMetaObject::invokeMethod(body, "select", Q_ARG(int, 0),
                                          Q_ARG(int, 5)));
        QTRY_VERIFY(!body->property("selectedText").toString().isEmpty());
        QTest::keyClick(m_window, Qt::Key_Escape);
        QTRY_VERIFY(item("composerInput")->hasActiveFocus());
        QTRY_VERIFY(body->property("selectedText").toString().isEmpty());
    }

    void shiftClickOnSelectedTextExtendsTheSelection()
    {
        openJoinedRoom();
        const QList<QQuickItem *> bodies = bodiesOnScreen();
        QQuickItem *body = nullptr;
        for (QQuickItem *candidate : bodies) {
            if (candidate->property("length").toInt() > 17) {
                body = candidate;
                break;
            }
        }
        QVERIFY2(body, "no on-screen message has enough text for the click");
        body->forceActiveFocus();
        QTRY_VERIFY(body->hasActiveFocus());
        QVERIFY(QMetaObject::invokeMethod(body, "select", Q_ARG(int, 0),
                                          Q_ARG(int, 5)));
        QCOMPARE(body->property("selectedText").toString().size(), 5);

        QRectF targetRect;
        QVERIFY(QMetaObject::invokeMethod(body, "positionToRectangle",
                                          Q_RETURN_ARG(QRectF, targetRect),
                                          Q_ARG(int, 16)));
        const QPointF scenePoint = body->mapToScene(targetRect.center());
        const QPointF local = body->mapFromScene(scenePoint);
        int expected = 0;
        QVERIFY(QMetaObject::invokeMethod(body, "positionAt",
                                          Q_RETURN_ARG(int, expected),
                                          Q_ARG(qreal, local.x()),
                                          Q_ARG(qreal, local.y())));
        QVERIFY(expected > 5);
        QTest::mouseClick(m_window, Qt::LeftButton, Qt::ShiftModifier,
                          scenePoint.toPoint());
        QTRY_COMPARE(body->property("selectionStart").toInt(), 0);
        QTRY_COMPARE(body->property("selectionEnd").toInt(), expected);
    }

    void pageDownStillPagesWithAFocusedTextSelection()
    {
        openJoinedRoom();
        auto *view = item("timelineListView");
        const QList<QQuickItem *> bodies = bodiesOnScreen();
        QVERIFY(!bodies.isEmpty());
        QQuickItem *body = bodies.first();
        QVERIFY(body->property("length").toInt() >= 5);
        body->forceActiveFocus();
        QTRY_VERIFY(body->hasActiveFocus());
        QVERIFY(QMetaObject::invokeMethod(body, "select", Q_ARG(int, 0),
                                          Q_ARG(int, 5)));
        QTRY_VERIFY(!body->property("selectedText").toString().isEmpty());

        const qreal atLatest = view->property("contentY").toReal();
        QTest::keyClick(m_window, Qt::Key_PageUp);
        QTRY_VERIFY(view->property("contentY").toReal() > atLatest + 1);
        const qreal older = view->property("contentY").toReal();
        QTest::keyClick(m_window, Qt::Key_PageDown);
        QTRY_VERIFY(view->property("contentY").toReal() < older - 1);
        QVERIFY(!body->property("selectedText").toString().isEmpty());
    }

    void aRangeOfThreadRepliesCopiesTheSameWay()
    {
        const QString room = QStringLiteral("!dev:lightning.example");
        m_controller->openRoom(room);
        QTRY_COMPARE(m_controller->currentRoomId(), room);
        QTRY_VERIFY(m_controller->timeline()->realEventCount() > 2);
        QString root;
        for (const TimelineEvent &e : m_controller->timeline()->events()) {
            if (e.isThreadRoot) {
                root = e.eventId;
                break;
            }
        }
        QVERIFY(!root.isEmpty());
        m_controller->thread()->openThread(room, root);
        auto *model = m_controller->thread()->model();
        QTRY_VERIFY(model->rowCount() > 2);
        QTest::qWait(300);
        auto *list = item("threadReplyList");
        QVERIFY(list);
        // The view gives its focus to its current row, as it does to the
        // newest reply once older ones load above it.
        QVERIFY(list->setProperty("currentIndex", model->rowCount() - 1));
        auto *current = list->property("currentItem").value<QQuickItem *>();
        QVERIFY(current && current->hasFocus());
        QVariant entered;
        QVERIFY(QMetaObject::invokeMethod(list, "enterMessageSelection",
                                          Q_RETURN_ARG(QVariant, entered),
                                          Q_ARG(QVariant, true)));
        QVERIFY(entered.toBool());
        QTRY_VERIFY(list->hasActiveFocus());
        const QString newest = list->property("selectedEventId").toString();
        QCOMPARE(m_window->activeFocusItem(), list);
        for (QQuickItem *ring : itemsNamed(QStringLiteral("messageRowFocusRing")))
            QVERIFY2(!ring->isVisible(),
                     "a row draws its focus ring beside the selection outline");
        QVERIFY(!model->visibleTextForEvent(newest).isEmpty());
        QGuiApplication::clipboard()->clear();
        QTest::keyClick(m_window, Qt::Key_C, Qt::ControlModifier);
        QTRY_COMPARE(QGuiApplication::clipboard()->text(),
                     model->visibleTextForEvent(newest));
        const QString singleWithContext = expectedBlocks(
            model, {newest}, m_controller->settings()->clockTimeFormat());
        QVERIFY(!singleWithContext.isEmpty());
        QGuiApplication::clipboard()->clear();
        QTest::keyClick(m_window, Qt::Key_C, Qt::ShiftModifier);
        QTRY_COMPARE(QGuiApplication::clipboard()->text(), singleWithContext);
        QTest::keyClick(m_window, Qt::Key_K, Qt::ShiftModifier);
        QTest::keyClick(m_window, Qt::Key_K, Qt::ShiftModifier);
        const QStringList ids = rangeIds(list);
        QVERIFY2(ids.size() >= 3, qPrintable(QString::number(ids.size())));
        QCOMPARE(ids.last(), newest);
        const QString expected = expectedBlocks(
            model, ids, m_controller->settings()->clockTimeFormat());
        QVERIFY(!expected.isEmpty());

        QGuiApplication::clipboard()->clear();
        QTest::keyClick(m_window, Qt::Key_C, Qt::ShiftModifier);
        QTRY_COMPARE(QGuiApplication::clipboard()->text(), expected);
        QStringList bodies;
        for (const auto &id : ids) {
            const QString body = model->visibleTextForEvent(id);
            QVERIFY(!body.isEmpty());
            bodies.append(body);
        }
        QGuiApplication::clipboard()->clear();
        QTest::keyClick(m_window, Qt::Key_C, Qt::ControlModifier);
        QTRY_COMPARE(QGuiApplication::clipboard()->text(),
                     bodies.join(QStringLiteral("\n\n")));
        QTest::keyClick(m_window, Qt::Key_J);
        QTRY_VERIFY(rangeIds(list).isEmpty());
        const QString selected = list->property("selectedEventId").toString();
        QVERIFY(ids.contains(selected));
        QGuiApplication::clipboard()->clear();
        QTest::keyClick(m_window, Qt::Key_C, Qt::ControlModifier);
        QTRY_COMPARE(QGuiApplication::clipboard()->text(), model->visibleTextForEvent(selected));
        m_controller->thread()->close();
    }

    void selectedMessageSourceOpensFromTheKeyboard()
    {
        openJoinedRoom();
        QTest::keyClick(m_window, Qt::Key_Space,
                        Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(item("timelineListView")->hasActiveFocus());
        QVERIFY(!item("timelinePane")
                     ->property("keyboardSelectedEventId").toString().isEmpty());
        QTest::keyClick(m_window, Qt::Key_V);
        const auto findSourceDialog = [&]() -> QObject * {
            QList<QQuickItem *> stack{ m_window->contentItem() };
            while (!stack.isEmpty()) {
                QQuickItem *it = stack.takeLast();
                if (auto *dialog = it->findChild<QObject *>(
                        QStringLiteral("eventSourceDialog")))
                    return dialog;
                stack.append(it->childItems());
            }
            return nullptr;
        };
        QTRY_VERIFY(findSourceDialog() != nullptr);
        QTRY_VERIFY(findSourceDialog()->property("visible").toBool());
    }

    void reactionPickerRunsFromTheKeyboardAndReturnsToTheSelection()
    {
        openJoinedRoom();
        QTest::keyClick(m_window, Qt::Key_Space,
                        Qt::ControlModifier | Qt::ShiftModifier);
        auto *list = item("timelineListView");
        QTRY_VERIFY(list->hasActiveFocus());
        auto *pane = item("timelinePane");
        const QString selected =
            pane->property("keyboardSelectedEventId").toString();
        QVERIFY(!selected.isEmpty());
        QObject *picker = nullptr;
        {
            QList<QQuickItem *> stack{ m_window->contentItem() };
            while (!stack.isEmpty() && !picker) {
                QQuickItem *it = stack.takeLast();
                picker = it->findChild<QObject *>(
                    QStringLiteral("sharedReactionPicker"));
                stack.append(it->childItems());
            }
        }
        QVERIFY(picker);
        auto *catalog = m_controller->emojiCatalog();

        QTest::keyClick(m_window, Qt::Key_A);
        QTRY_VERIFY(picker->property("opened").toBool());
        QVERIFY(picker->property("expanded").toBool());
        for (const char c : { 'h', 'e', 'a', 'r', 't' })
            QTest::keyClick(m_window, c);
        QTRY_COMPARE(catalog->searchText(), QStringLiteral("heart"));
        QVERIFY(catalog->rowCount() > 1);
        const QString second =
            catalog->data(catalog->index(1, 0), Qt::UserRole + 1).toString();
        QTest::keyClick(m_window, Qt::Key_Down);
        QTest::keyClick(m_window, Qt::Key_Right);
        QTest::keyClick(m_window, Qt::Key_Return);
        QTRY_VERIFY(!picker->property("visible").toBool());
        auto *model = m_controller->timeline();
        const QVariantList reactions =
            model->data(model->index(model->rowForStableId(selected), 0),
                        TimelineModel::ReactionsRole).toList();
        QVERIFY(std::any_of(reactions.cbegin(), reactions.cend(),
                            [&](const QVariant &r) {
            const QVariantMap m = r.toMap();
            return m.value(QStringLiteral("key")).toString() == second
                && m.value(QStringLiteral("byMe")).toBool();
        }));
        QTRY_VERIFY(list->hasActiveFocus());
        QCOMPARE(pane->property("keyboardSelectedEventId").toString(), selected);

        QTest::keyClick(m_window, Qt::Key_A);
        QTRY_VERIFY(picker->property("opened").toBool());
        QTest::keyClick(m_window, Qt::Key_Escape);
        QTRY_VERIFY(!picker->property("visible").toBool());
        QTRY_VERIFY(list->hasActiveFocus());
        QCOMPARE(pane->property("keyboardSelectedEventId").toString(), selected);
        QTest::keyClick(m_window, Qt::Key_K);
        QTRY_VERIFY(pane->property("keyboardSelectedEventId").toString()
                    != selected);
    }

    void threadReactionPickerRunsFromTheKeyboard()
    {
        const QString room = QStringLiteral("!dev:lightning.example");
        m_controller->openRoom(room);
        QTRY_COMPARE(m_controller->currentRoomId(), room);
        QTRY_VERIFY(m_controller->timeline()->realEventCount() > 2);
        QString root;
        for (const TimelineEvent &e : m_controller->timeline()->events()) {
            if (e.isThreadRoot) {
                root = e.eventId;
                break;
            }
        }
        QVERIFY(!root.isEmpty());
        m_controller->thread()->openThread(room, root);
        QTRY_VERIFY(m_controller->thread()->model()->rowCount() > 2);
        QTest::qWait(300);
        auto *list = item("threadReplyList");
        QVERIFY(list);
        QVariant entered;
        QVERIFY(QMetaObject::invokeMethod(list, "enterMessageSelection",
                                          Q_RETURN_ARG(QVariant, entered),
                                          Q_ARG(QVariant, true)));
        QVERIFY(entered.toBool());
        QTRY_VERIFY(list->hasActiveFocus());
        const QString selected = list->property("selectedEventId").toString();
        QVERIFY(!selected.isEmpty());
        QObject *picker = nullptr;
        {
            QList<QQuickItem *> stack{ m_window->contentItem() };
            while (!stack.isEmpty() && !picker) {
                QQuickItem *it = stack.takeLast();
                picker = it->findChild<QObject *>(
                    QStringLiteral("threadReactionPicker"));
                stack.append(it->childItems());
            }
        }
        QVERIFY(picker);

        QTest::keyClick(m_window, Qt::Key_A);
        QTRY_VERIFY(picker->property("opened").toBool());
        QVERIFY(picker->property("expanded").toBool());
        QTest::keyClick(m_window, Qt::Key_Escape);
        QTRY_VERIFY(!picker->property("visible").toBool());
        QTRY_VERIFY(list->hasActiveFocus());
        QCOMPARE(list->property("selectedEventId").toString(), selected);

        QTest::keyClick(m_window, Qt::Key_A);
        QTRY_VERIFY(picker->property("opened").toBool());
        auto *catalog = m_controller->emojiCatalog();
        for (const char c : { 'h', 'e', 'a', 'r', 't' })
            QTest::keyClick(m_window, c);
        QTRY_COMPARE(catalog->searchText(), QStringLiteral("heart"));
        QVERIFY(catalog->rowCount() > 1);
        const QString second =
            catalog->data(catalog->index(1, 0), Qt::UserRole + 1).toString();
        QTest::keyClick(m_window, Qt::Key_Down);
        QTest::keyClick(m_window, Qt::Key_Right);
        QTest::keyClick(m_window, Qt::Key_Return);
        QTRY_VERIFY(!picker->property("visible").toBool());
        auto *model = m_controller->thread()->model();
        int row = -1;
        for (int r = 0; r < model->rowCount(); ++r)
            if (model->eventIdAt(r) == selected)
                row = r;
        QVERIFY(row >= 0);
        QTRY_VERIFY([&] {
            const QVariantList reactions = model->data(
                model->index(row, 0), TimelineModel::ReactionsRole).toList();
            return std::any_of(reactions.cbegin(), reactions.cend(),
                               [&](const QVariant &r) {
                return r.toMap().value(QStringLiteral("key")).toString() == second;
            });
        }());
        QTRY_VERIFY(list->hasActiveFocus());
        m_controller->thread()->close();
    }

    void enteringSelectionCancelsQueuedAndDelayedComposerFocus()
    {
        openJoinedRoom();
        m_controller->requestComposerFocus(m_controller->currentRoomId());
        QTest::keyClick(m_window, Qt::Key_Space,
                       Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(item("timelineListView")->hasActiveFocus());
        QTest::qWait(350);
        QVERIFY(item("timelineListView")->hasActiveFocus());
        QVERIFY(!item("timelinePane")->property("keyboardSelectedEventId").toString().isEmpty());

        QTest::keyClick(m_window, Qt::Key_L, Qt::ControlModifier);
        QTRY_VERIFY(item("composerInput")->hasActiveFocus());
        m_controller->requestComposerFocus(m_controller->currentRoomId());
        QTest::keyClick(m_window, Qt::Key_W, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(item("timelineListView")->hasActiveFocus());
        QTest::qWait(350);
        QVERIFY(item("timelineListView")->hasActiveFocus());
    }

    void roomPickerRestoresLatestIntent_data()
    {
        QTest::addColumn<QString>("entry");
        QTest::newRow("select-latest") << QStringLiteral("selection");
        QTest::newRow("upstream-latest") << QStringLiteral("upstream");
        QTest::newRow("preserve-history") << QStringLiteral("history");
    }

    void roomPickerRestoresLatestIntent()
    {
        QFETCH(QString, entry);
        openJoinedRoom();
        const QString roomA = m_controller->currentRoomId();
        auto *view = item("timelineListView");
        auto *pagination = m_controller->pagination();
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(view);
        QVERIFY(mock);

        QTest::keyClick(m_window, Qt::Key_Space,
                       Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(view->hasActiveFocus());
        QTRY_VERIFY(!item("timelineListView")->property("enteringMessageNavigation").toBool());
        QTest::keyClick(m_window, Qt::Key_U);
        QTRY_VERIFY(!view->property("stickToBottom").toBool());
        QTest::qWait(350);
        if (entry == QStringLiteral("selection")) {
            QTest::keyClick(m_window, Qt::Key_Space,
                           Qt::ControlModifier | Qt::ShiftModifier);
            QTRY_VERIFY(view->property("stickToBottom").toBool());
        } else if (entry == QStringLiteral("upstream")) {
            QVERIFY(QMetaObject::invokeMethod(view, "goToLatest"));
            QTRY_VERIFY(view->property("stickToBottom").toBool());
        }
        QTest::keyClick(m_window, Qt::Key_L, Qt::ControlModifier);
        QTRY_VERIFY(item("composerInput")->hasActiveFocus());
        QTest::qWait(350);

        openSwitcher();
        int otherRow = -1;
        for (int row = 0; row < m_controller->quickSwitcher()->rowCount(); ++row) {
            const auto result = m_controller->quickSwitcher()->resultAt(row);
            if (result.value(QStringLiteral("roomId")).toString() != roomA
                    && !result.value(QStringLiteral("isSpace")).toBool()
                    && !result.value(QStringLiteral("isInvite")).toBool()) {
                otherRow = row;
                break;
            }
        }
        QVERIFY(otherRow >= 0);
        const QString roomB = m_controller->quickSwitcher()->resultAt(otherRow)
                                  .value(QStringLiteral("roomId")).toString();
        QVERIFY(item("quickSwitcherList")->setProperty("currentIndex", otherRow));
        QTest::keyClick(m_window, Qt::Key_Return);
        QTRY_COMPARE(m_controller->currentRoomId(), roomB);
        QTRY_VERIFY(item("composerInput")->hasActiveFocus());
        QTest::qWait(350);

        TimelineEvent incoming;
        incoming.eventId = QStringLiteral("$arrived-while-away");
        incoming.sender = QStringLiteral("@peer:example.org");
        incoming.body = QStringLiteral("New message while viewing another room");
        incoming.timestamp = QDateTime::currentDateTimeUtc();
        mock->appendEventForTest(roomA, incoming);
        QSignalSpy latest(pagination, &PaginationController::restoreLatestRequested);
        QSignalSpy historical(pagination, &PaginationController::targetLocated);
        openSwitcher();
        int returnRow = -1;
        for (int row = 0; row < m_controller->quickSwitcher()->rowCount(); ++row) {
            if (m_controller->quickSwitcher()->resultAt(row)
                    .value(QStringLiteral("roomId")).toString() == roomA) {
                returnRow = row;
                break;
            }
        }
        QVERIFY(returnRow >= 0);
        QVERIFY(item("quickSwitcherList")->setProperty("currentIndex", returnRow));
        QTest::keyClick(m_window, Qt::Key_Return);
        QTRY_COMPARE(m_controller->currentRoomId(), roomA);
        QTRY_VERIFY(m_controller->timeline()->rowForStableId(incoming.eventId) >= 0);
        if (entry == QStringLiteral("history")) {
            QTRY_VERIFY(!historical.isEmpty());
            QCOMPARE(latest.count(), 0);
            QTRY_VERIFY(!view->property("stickToBottom").toBool());
        } else {
            QTRY_VERIFY(!latest.isEmpty());
            QCOMPARE(historical.count(), 0);
            QTRY_VERIFY(view->property("stickToBottom").toBool());
        }
    }

    void historicalReturnNeverPresentsTheLatestRows()
    {
        openJoinedRoom();
        const QString roomA = m_controller->currentRoomId();
        auto *view = item("timelineListView");
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(view);
        QVERIFY(mock);
        const QString target = QStringLiteral("$older-target");
        openSwitcher();
        int otherRow = -1;
        for (int row = 0; row < m_controller->quickSwitcher()->rowCount(); ++row) {
            const auto result = m_controller->quickSwitcher()->resultAt(row);
            if (result.value(QStringLiteral("roomId")).toString() != roomA
                    && !result.value(QStringLiteral("isSpace")).toBool()
                    && !result.value(QStringLiteral("isInvite")).toBool()) {
                otherRow = row;
                break;
            }
        }
        QVERIFY(otherRow >= 0);
        const QString roomB = m_controller->quickSwitcher()->resultAt(otherRow)
                                  .value(QStringLiteral("roomId")).toString();
        QVERIFY(item("quickSwitcherList")->setProperty("currentIndex", otherRow));
        QTest::keyClick(m_window, Qt::Key_Return);
        QTRY_COMPARE(m_controller->currentRoomId(), roomB);
        QTRY_VERIFY(item("composerInput")->hasActiveFocus());
        QTest::qWait(350);
        QList<TimelineEvent> tall;
        for (int i = 0; i < 80; ++i) {
            TimelineEvent e;
            e.eventId = QStringLiteral("$tall-%1").arg(i);
            e.sender = QStringLiteral("@peer:example.org");
            e.body = QStringLiteral("Filler message number %1").arg(i);
            e.timestamp = QDateTime::currentDateTimeUtc().addSecs(i);
            tall.append(e);
        }
        mock->resetTimelineForTest(roomA, tall, 3);
        TimelineEvent older;
        older.eventId = target;
        older.sender = QStringLiteral("@peer:example.org");
        older.body = QStringLiteral("The message the reader was looking at");
        older.timestamp = QDateTime::currentDateTimeUtc().addSecs(-7200);
        mock->setPaginationChunkForTest({older});
        mock->setPaginationDelayForTest(400);
        m_controller->pagination()->saveScrollAnchor(roomA, target, 0, false);
        QVERIFY(m_controller->pagination()->hasHistoricalScrollAnchor(roomA));

        int presentations = 0;
        int presentedAtLatest = 0;
        int presentedFollowing = 0;
        QTimer probe;
        probe.setInterval(0);
        QObject::connect(&probe, &QTimer::timeout, view, [&]() {
            if (m_controller->currentRoomId() != roomA
                    || !view->property("presentationReady").toBool())
                return;
            ++presentations;
            bool atLatest = false;
            QMetaObject::invokeMethod(view, "atBottomEdge",
                                      Q_RETURN_ARG(bool, atLatest));
            if (atLatest)
                ++presentedAtLatest;
            if (view->property("stickToBottom").toBool())
                ++presentedFollowing;
            probe.stop();
        });
        openSwitcher();
        int returnRow = -1;
        for (int row = 0; row < m_controller->quickSwitcher()->rowCount(); ++row) {
            if (m_controller->quickSwitcher()->resultAt(row)
                    .value(QStringLiteral("roomId")).toString() == roomA) {
                returnRow = row;
                break;
            }
        }
        QVERIFY(returnRow >= 0);
        QVERIFY(item("quickSwitcherList")->setProperty("currentIndex", returnRow));
        QTest::keyClick(m_window, Qt::Key_Return);
        probe.start();
        QTRY_COMPARE(m_controller->currentRoomId(), roomA);
        QTRY_VERIFY_WITH_TIMEOUT(presentations >= 1, 10000);
        QTRY_VERIFY(!view->property("stickToBottom").toBool());
        QVERIFY(m_controller->timeline()->rowForStableId(target) >= 0);
        QCOMPARE(presentedAtLatest, 0);
        QCOMPARE(presentedFollowing, 0);
        QVERIFY(!view->property("restoreHoldsGate").toBool());
    }

    void roomChangesClearRememberedSelection()
    {
        openJoinedRoom();
        QTest::keyClick(m_window, Qt::Key_Space,
                       Qt::ControlModifier | Qt::ShiftModifier);
        auto *pane = item("timelinePane");
        QTRY_VERIFY(item("timelineListView")->hasActiveFocus());
        QTRY_VERIFY(!pane->property("keyboardSelectedEventId").toString().isEmpty());
        const QString previous = pane->property("keyboardSelectedEventId").toString();
        QTest::keyClick(m_window, Qt::Key_L, Qt::ControlModifier);
        QCOMPARE(pane->property("resumeSelectedEventId").toString(), previous);
        QString otherRoom;
        auto *rooms = m_controller->roomList();
        for (int row = 0; row < rooms->rowCount(); ++row) {
            const QString roomId = rooms->data(rooms->index(row),
                                               RoomListModel::RoomIdRole).toString();
            const auto result = rooms->findRoom(roomId);
            if (result.value(QStringLiteral("membership")).toString()
                    == QStringLiteral("joined")
                && !result.value(QStringLiteral("isSpace")).toBool()
                && roomId != m_controller->currentRoomId()) {
                otherRoom = roomId;
                break;
            }
        }
        QVERIFY(!otherRoom.isEmpty());
        m_controller->openRoom(otherRoom);
        QTRY_COMPARE(m_controller->currentRoomId(), otherRoom);
        QCOMPARE(pane->property("keyboardSelectedEventId").toString(), QString());
        QCOMPARE(pane->property("resumeSelectedEventId").toString(), QString());
    }

    void returningToARoomRestoresItsSelectionWithoutTakingFocus_data()
    {
        QTest::addColumn<bool>("outline");
        QTest::addColumn<QString>("mode");
        QTest::newRow("outline-hidden") << false << QStringLiteral("markdown");
        QTest::newRow("outline-shown") << true << QStringLiteral("markdown");
        QTest::newRow("rich-outline-hidden") << false << QStringLiteral("rich");
        QTest::newRow("rich-outline-shown") << true << QStringLiteral("rich");
    }

    void returningToARoomRestoresItsSelectionWithoutTakingFocus()
    {
        QFETCH(bool, outline);
        QFETCH(QString, mode);
        m_controller->settings()->setConversationReturnMode(2);
        m_controller->settings()->setThreadStyle(SettingsManager::kThreadStyleInline);
        m_controller->settings()->setShowSelectionOnReturn(outline);
        openJoinedRoom();
        m_controller->settings()->setComposerMode(mode);
        auto *editor = item(mode == QStringLiteral("rich") ? "composerRichInput" : "composerInput");
        QVERIFY(editor);
        QTRY_VERIFY(editor->hasActiveFocus());
        const QString roomA = m_controller->currentRoomId();
        const QString roomB = otherJoinedRoom(roomA);
        QVERIFY(!roomB.isEmpty());
        auto *pane = item("timelinePane");
        auto *view = item("timelineListView");
        auto *pagination = m_controller->pagination();
        QTest::keyClick(m_window, Qt::Key_Space,
                       Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(view->hasActiveFocus());
        QTRY_VERIFY(!view->property("enteringMessageNavigation").toBool());
        QTest::keyClick(m_window, Qt::Key_K);
        const QString selected = pane->property("keyboardSelectedEventId").toString();
        QVERIFY(!selected.isEmpty());
        QTRY_VERIFY(rowIntersectsViewport(view, selected));
        QCOMPARE(pagination->savedSelection(roomA), selected);

        switchToRoom(roomB);
        QTRY_VERIFY(editor->hasActiveFocus());
        QCOMPARE(pane->property("keyboardSelectedEventId").toString(), QString());
        QCOMPARE(pane->property("resumeSelectedEventId").toString(), QString());
        QTest::qWait(350);
        QSignalSpy located(pagination, &PaginationController::targetLocated);
        QSignalSpy latest(pagination, &PaginationController::restoreLatestRequested);
        switchToRoom(roomA);
        QTRY_VERIFY(!located.isEmpty());
        QCOMPARE(latest.count(), 0);
        QCOMPARE(located.last().at(0).toInt(),
                 m_controller->timeline()->rowForStableId(selected));
        QTRY_VERIFY(rowIntersectsViewport(view, selected));
        QTRY_VERIFY(editor->hasActiveFocus());
        QTest::qWait(350);
        QCOMPARE(pagination->savedSelection(roomA), selected);
        QCOMPARE(pane->property("keyboardSelectedEventId").toString(),
                 outline ? selected : QString());
        QTRY_COMPARE(itemsNamed(QStringLiteral("keyboardMessageSelection")).size(),
                     outline ? 1 : 0);
        QCOMPARE(pane->property("activeSelectionId").toString(), selected);
        QCOMPARE(pane->property("selectionRoomId").toString(), roomA);
        QVERIFY(editor->hasActiveFocus());
        QVERIFY(editor->isVisible() && editor->isEnabled());
        auto *flick = item(mode == QStringLiteral("rich")
                          ? "composerRichInputFlick" : "composerInputFlick");
        QVERIFY(flick);
        // The text area's boundingRect is its text, which is empty for an empty composer.
        const QRectF hitRect = editor->mapRectToScene(
                    QRectF(0, 0, editor->width(), editor->height()))
                .intersected(flick->mapRectToScene(
                    QRectF(0, 0, flick->width(), flick->height())));
        QVERIFY(!hitRect.isEmpty());
        QSignalSpy engaged(item("messageComposer"), SIGNAL(editorEngaged()));
        QVERIFY(engaged.isValid());
        QTest::mouseClick(m_window, Qt::LeftButton, {}, hitRect.center().toPoint());
        QTRY_VERIFY(!engaged.isEmpty());
        QTRY_COMPARE(pagination->savedSelection(roomA), QString());
        QVERIFY(editor->hasActiveFocus());
        QCOMPARE(pane->property("activeSelectionId").toString(), QString());
        QCOMPARE(pane->property("resumeSelectedEventId").toString(), selected);
        QTRY_COMPARE(itemsNamed(QStringLiteral("keyboardMessageSelection")).size(), 0);
        QTest::keyClick(m_window, Qt::Key_W, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(view->hasActiveFocus());
        QTRY_COMPARE(pane->property("keyboardSelectedEventId").toString(), selected);
        QCOMPARE(pagination->savedSelection(roomA), selected);
    }

    void endingSelectionReturnsToFollowingLatest_data()
    {
        QTest::addColumn<QString>("action");
        QTest::addColumn<QString>("mode");
        QTest::newRow("composer-shortcut") << QStringLiteral("shortcut") << QStringLiteral("markdown");
        QTest::newRow("composer-shortcut-rich") << QStringLiteral("shortcut") << QStringLiteral("rich");
        QTest::newRow("composer-click") << QStringLiteral("click") << QStringLiteral("markdown");
        QTest::newRow("composer-click-rich") << QStringLiteral("click") << QStringLiteral("rich");
        QTest::newRow("end") << QStringLiteral("end") << QStringLiteral("markdown");
        QTest::newRow("jump-button") << QStringLiteral("jump") << QStringLiteral("markdown");
        QTest::newRow("scroll-back-to-live") << QStringLiteral("follow") << QStringLiteral("markdown");
        QTest::newRow("send-without-jump") << QStringLiteral("send") << QStringLiteral("markdown");
        QTest::newRow("escape") << QStringLiteral("escape") << QStringLiteral("markdown");
    }

    void endingSelectionReturnsToFollowingLatest()
    {
        QFETCH(QString, action);
        QFETCH(QString, mode);
        m_controller->settings()->setConversationReturnMode(2);
        m_controller->settings()->setShowSelectionOnReturn(true);
        m_controller->settings()->setThreadStyle(SettingsManager::kThreadStyleInline);
        m_controller->settings()->setJumpToNewestOnSend(false);
        openJoinedRoom();
        m_controller->settings()->setComposerMode(mode);
        const QString roomA = m_controller->currentRoomId();
        const QString roomB = otherJoinedRoom(roomA);
        QVERIFY(!roomB.isEmpty());
        auto *pane = item("timelinePane");
        auto *view = item("timelineListView");
        auto *editor = item(mode == QStringLiteral("rich") ? "composerRichInput" : "composerInput");
        auto *pagination = m_controller->pagination();
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        QList<TimelineEvent> events;
        const QDateTime base = QDateTime::currentDateTimeUtc().addSecs(-3600);
        for (int i = 0; i < 60; ++i) {
            TimelineEvent event;
            event.eventId = QStringLiteral("$selection-return-%1").arg(i);
            event.sender = QStringLiteral("@peer:example.org");
            event.body = QStringLiteral("Message %1").arg(i);
            event.timestamp = base.addSecs(i);
            events.append(event);
        }
        mock->resetTimelineForTest(roomA, events, 0);
        QTRY_VERIFY(view->property("presentationReady").toBool());
        auto *proxy = qobject_cast<ReverseListProxyModel *>(m_controller->timelineView());
        QVERIFY(proxy);
        QTRY_VERIFY(proxy->revealIdle());
        QTRY_VERIFY(editor->hasActiveFocus());
        QTest::keyClick(m_window, Qt::Key_Space,
                       Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(view->hasActiveFocus());
        QTRY_VERIFY(!view->property("enteringMessageNavigation").toBool());
        const QString newest = pane->property("keyboardSelectedEventId").toString();
        QVERIFY(!newest.isEmpty());
        QTest::keyClick(m_window, Qt::Key_K);
        QString selected = pane->property("keyboardSelectedEventId").toString();
        QVERIFY(!selected.isEmpty());
        QVERIFY(selected != newest);
        QTRY_VERIFY(rowIntersectsViewport(view, selected));
        QTRY_VERIFY(view->property("stickToBottom").toBool());
        if (action == QStringLiteral("jump")) {
            for (int i = 0; i < 50 && view->property("stickToBottom").toBool(); ++i)
                QTest::keyClick(m_window, Qt::Key_K);
            QTRY_VERIFY(!view->property("stickToBottom").toBool());
            selected = pane->property("keyboardSelectedEventId").toString();
            QTRY_VERIFY(rowIntersectsViewport(view, selected));
        }
        QCOMPARE(pagination->savedSelection(roomA), selected);
        QTRY_COMPARE(itemsNamed(QStringLiteral("keyboardMessageSelection")).size(), 1);
        if (action == QStringLiteral("shortcut")) {
            QTest::keyClick(m_window, Qt::Key_L, Qt::ControlModifier);
            QTRY_VERIFY(editor->hasActiveFocus());
        } else if (action == QStringLiteral("click")) {
            QTest::mouseClick(m_window, Qt::LeftButton, {},
                              scenePoint(editor, editor->width() / 2, editor->height() / 2));
            QTRY_VERIFY(editor->hasActiveFocus());
        } else if (action == QStringLiteral("end")) {
            QTest::keyClick(m_window, Qt::Key_End);
        } else if (action == QStringLiteral("jump")) {
            auto *button = item("jumpToLatestButton");
            QTRY_VERIFY(button->isVisible());
            QTest::mouseClick(m_window, Qt::LeftButton, {},
                              scenePoint(button, button->width() / 2, button->height() / 2));
        } else if (action == QStringLiteral("follow")) {
            const QPointF pos = view->mapToScene(QPointF(view->width() / 2,
                                                        view->height() / 2));
            const auto wheel = [&](int pixels) {
                QWheelEvent ev(pos, m_window->mapToGlobal(pos), QPoint(0, pixels),
                               QPoint(0, pixels), Qt::NoButton, Qt::NoModifier,
                               Qt::ScrollUpdate, false);
                QCoreApplication::sendEvent(m_window, &ev);
            };
            wheel(16);
            QTRY_VERIFY(!view->property("stickToBottom").toBool());
            QVERIFY(rowIntersectsViewport(view, selected));
            QCOMPARE(pagination->savedSelection(roomA), selected);
            wheel(-32);
        } else if (action == QStringLiteral("send")) {
            auto *composer = m_controller->composer();
            composer->setText(QStringLiteral("Message sent without a jump"));
            QTRY_VERIFY(composer->canSend());
            QSignalSpy sent(composer, &MessageComposer::ownMessageSent);
            composer->send();
            QTRY_VERIFY(!sent.isEmpty());
        } else {
            QCOMPARE(action, QStringLiteral("escape"));
            QTest::keyClick(m_window, Qt::Key_Escape);
            QTRY_VERIFY(editor->hasActiveFocus());
        }
        QTRY_COMPARE(pane->property("keyboardSelectedEventId").toString(), QString());
        QCOMPARE(pagination->savedSelection(roomA), QString());
        QTRY_COMPARE(itemsNamed(QStringLiteral("keyboardMessageSelection")).size(), 0);
        QTRY_VERIFY(view->property("stickToBottom").toBool());
        QTest::qWait(350);
        switchToRoom(roomB);
        QTest::qWait(350);
        TimelineEvent incoming;
        incoming.eventId = QStringLiteral("$arrived-after-deselection");
        incoming.sender = QStringLiteral("@peer:example.org");
        incoming.body = QStringLiteral("New message while viewing another room");
        incoming.timestamp = QDateTime::currentDateTimeUtc();
        mock->appendEventForTest(roomA, incoming);
        QSignalSpy latest(pagination, &PaginationController::restoreLatestRequested);
        QSignalSpy historical(pagination, &PaginationController::targetLocated);
        switchToRoom(roomA);
        QTRY_VERIFY(!latest.isEmpty());
        QCOMPARE(historical.count(), 0);
        QTRY_VERIFY(view->property("stickToBottom").toBool());
        QTRY_VERIFY(rowIntersectsViewport(view, incoming.eventId));
        QCOMPARE(pagination->savedSelection(roomA), QString());
        QCOMPARE(pane->property("keyboardSelectedEventId").toString(), QString());
        QCOMPARE(pane->property("resumeSelectedEventId").toString(), QString());
        QTRY_COMPARE(itemsNamed(QStringLiteral("keyboardMessageSelection")).size(), 0);
    }

    void aSelectionScrolledAwayFromRestoresThePreviousViewport()
    {
        m_controller->settings()->setConversationReturnMode(2);
        openJoinedRoom();
        const QString roomA = m_controller->currentRoomId();
        auto *pane = item("timelinePane");
        auto *view = item("timelineListView");
        QVERIFY(pane);
        QVERIFY(view);
        QTest::keyClick(m_window, Qt::Key_Space,
                        Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(view->hasActiveFocus());
        QTRY_VERIFY(!view->property("enteringMessageNavigation").toBool());
        const QString selected =
                pane->property("keyboardSelectedEventId").toString();
        QTRY_VERIFY(!selected.isEmpty());
        const qreal liveY = view->property("contentY").toReal();
        // Three half pages put the resting place well apart from the selection.
        for (int i = 0; i < 3; ++i) {
            QTest::keyClick(m_window, Qt::Key_U);
            QTest::qWait(60);
        }
        QTRY_VERIFY(!view->property("stickToBottom").toBool());
        QTest::qWait(400);
        const qreal leftY = view->property("contentY").toReal();
        const QString anchor = topEventId(view);
        QVERIFY2(leftY > liveY + view->height() * 0.25,
                 qPrintable(QStringLiteral("fixture: the reader only moved "
                                          "%1 px of %2 px per half page")
                                .arg(leftY - liveY)
                                .arg(view->height() * 0.5)));
        QVERIFY2(anchor != selected,
                 "fixture: the page move did not leave the selection behind");
        QVERIFY(!rowIntersectsViewport(view, selected));
        QCOMPARE(pane->property("keyboardSelectedEventId").toString(), QString());
        QCOMPARE(m_controller->pagination()->savedSelection(roomA), QString());
        QVERIFY2(m_controller->pagination()->hasHistoricalScrollAnchor(roomA),
                 "fixture: the settle never saved a viewport anchor");

        const QString roomB = otherJoinedRoom(roomA);
        QVERIFY(!roomB.isEmpty());
        m_controller->openRoom(roomB);
        QTRY_COMPARE(m_controller->currentRoomId(), roomB);
        QTest::qWait(300);
        QSignalSpy located(m_controller->pagination(),
                           &PaginationController::targetLocated);
        QSignalSpy latest(m_controller->pagination(),
                          &PaginationController::restoreLatestRequested);
        m_controller->openRoom(roomA);
        QTRY_COMPARE(m_controller->currentRoomId(), roomA);
        qreal settledY = view->property("contentY").toReal();
        for (int i = 0; i < 100 && qAbs(settledY - leftY) >= 10; ++i) {
            QTest::qWait(100);
            settledY = view->property("contentY").toReal();
        }
        QVERIFY2(qAbs(settledY - leftY) < 10,
                 qPrintable(QStringLiteral("the reader returned to y=%1 "
                                          "instead of the saved y=%2 "
                                          "(live y=%3, anchor row=%4, "
                                          "selection=%5, stick=%6, "
                                          "located=%7, latest=%8)")
                                .arg(settledY).arg(leftY).arg(liveY)
                                .arg(anchor, selected)
                                .arg(view->property("stickToBottom")
                                         .toBool())
                                .arg(located.count()).arg(latest.count())));
        QCOMPARE(latest.count(), 0);
        QTRY_COMPARE(pane->property("resumeSelectedEventId").toString(), QString());
        QCOMPARE(m_controller->pagination()->savedSelection(roomA), QString());
    }

    void leavingBeforeScrollSettleRestoresTheScrolledAwayViewport()
    {
        m_controller->settings()->setConversationReturnMode(2);
        m_controller->settings()->setShowSelectionOnReturn(true);
        openJoinedRoom();
        const QString roomA = m_controller->currentRoomId();
        auto *pane = item("timelinePane");
        auto *view = item("timelineListView");
        QVERIFY(pane);
        QVERIFY(view);
        QTest::keyClick(m_window, Qt::Key_Space,
                        Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(view->hasActiveFocus());
        QTRY_VERIFY(!view->property("enteringMessageNavigation").toBool());
        const QString selected =
                pane->property("keyboardSelectedEventId").toString();
        QTRY_VERIFY(!selected.isEmpty());
        const qreal liveY = view->property("contentY").toReal();
        for (int i = 0; i < 3; ++i) {
            QTest::keyClick(m_window, Qt::Key_U);
            QTest::qWait(60);
        }
        QTRY_VERIFY(!view->property("stickToBottom").toBool());
        const qreal leftY = view->property("contentY").toReal();
        const QString anchor = topEventId(view);
        QVERIFY2(leftY > liveY + view->height() * 0.25,
                 "fixture: the reader only moved a little");
        QVERIFY2(anchor != selected,
                 "fixture: the page move did not leave the selection behind");
        QVERIFY(!rowIntersectsViewport(view, selected));
        QCOMPARE(pane->property("keyboardSelectedEventId").toString(), QString());
        QCOMPARE(m_controller->pagination()->savedSelection(roomA), QString());

        const QString roomB = otherJoinedRoom(roomA);
        QVERIFY(!roomB.isEmpty());
        m_controller->openRoom(roomB);
        QTRY_COMPARE(m_controller->currentRoomId(), roomB);
        QTest::qWait(300);
        QVERIFY2(m_controller->pagination()->hasHistoricalScrollAnchor(roomA),
                 "the outgoing room kept its following-latest anchor instead "
                 "of the scrolled-away viewport");
        QSignalSpy located(m_controller->pagination(),
                           &PaginationController::targetLocated);
        QSignalSpy latest(m_controller->pagination(),
                          &PaginationController::restoreLatestRequested);
        m_controller->openRoom(roomA);
        QTRY_COMPARE(m_controller->currentRoomId(), roomA);
        qreal settledY = view->property("contentY").toReal();
        for (int i = 0; i < 100 && qAbs(settledY - leftY) >= 10; ++i) {
            QTest::qWait(100);
            settledY = view->property("contentY").toReal();
        }
        QVERIFY2(qAbs(settledY - leftY) < 10,
                 qPrintable(QStringLiteral("the reader returned to y=%1 "
                                          "instead of the saved y=%2 "
                                          "(live y=%3, anchor row=%4, "
                                          "selection=%5, stick=%6, "
                                          "located=%7, latest=%8)")
                                .arg(settledY).arg(leftY).arg(liveY)
                                .arg(anchor, selected)
                                .arg(view->property("stickToBottom")
                                         .toBool())
                                .arg(located.count()).arg(latest.count())));
        QCOMPARE(latest.count(), 0);
        QCOMPARE(m_controller->pagination()->savedSelection(roomA), QString());
        QCOMPARE(pane->property("keyboardSelectedEventId").toString(), QString());
        QCOMPARE(pane->property("resumeSelectedEventId").toString(), QString());
        QTRY_COMPARE(itemsNamed(QStringLiteral("keyboardMessageSelection")).size(), 0);
    }

    void leavingDuringRestoreGateKeepsTheHistoricalAnchor()
    {
        m_controller->settings()->setConversationReturnMode(2);
        openJoinedRoom();
        const QString roomA = m_controller->currentRoomId();
        auto *pane = item("timelinePane");
        auto *view = item("timelineListView");
        QVERIFY(pane);
        QVERIFY(view);
        QTest::keyClick(m_window, Qt::Key_Space,
                        Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(view->hasActiveFocus());
        QTRY_VERIFY(!view->property("enteringMessageNavigation").toBool());
        const QString selected =
                pane->property("keyboardSelectedEventId").toString();
        QTRY_VERIFY(!selected.isEmpty());
        const qreal liveY = view->property("contentY").toReal();
        for (int i = 0; i < 3; ++i) {
            QTest::keyClick(m_window, Qt::Key_U);
            QTest::qWait(60);
        }
        QTRY_VERIFY(!view->property("stickToBottom").toBool());
        QTest::qWait(400);
        const qreal leftY = view->property("contentY").toReal();
        const QString anchor = topEventId(view);
        QVERIFY2(leftY > liveY + view->height() * 0.25,
                 "fixture: the reader only moved a little");
        QCOMPARE(m_controller->pagination()->savedSelection(roomA), QString());
        QVERIFY2(m_controller->pagination()->hasHistoricalScrollAnchor(roomA),
                 "fixture: the settle never saved a viewport anchor");

        const QString roomB = otherJoinedRoom(roomA);
        QVERIFY(!roomB.isEmpty());
        m_controller->openRoom(roomB);
        QTRY_COMPARE(m_controller->currentRoomId(), roomB);
        QTest::qWait(300);
        QVERIFY(m_controller->pagination()->hasHistoricalScrollAnchor(roomA));

        m_controller->openRoom(roomA);
        QTRY_COMPARE(m_controller->currentRoomId(), roomA);
        QTRY_VERIFY_WITH_TIMEOUT(view->property("restoreHoldsGate").toBool(), 5000);
        m_controller->openRoom(roomB);
        QTRY_COMPARE(m_controller->currentRoomId(), roomB);
        QTest::qWait(300);
        QVERIFY2(m_controller->pagination()->hasHistoricalScrollAnchor(roomA),
                 "leaving during the restore gate overwrote the historical "
                 "anchor with the transient latest position");

        QSignalSpy located(m_controller->pagination(),
                           &PaginationController::targetLocated);
        QSignalSpy latest(m_controller->pagination(),
                          &PaginationController::restoreLatestRequested);
        m_controller->openRoom(roomA);
        QTRY_COMPARE(m_controller->currentRoomId(), roomA);
        qreal settledY = view->property("contentY").toReal();
        for (int i = 0; i < 100 && qAbs(settledY - leftY) >= 10; ++i) {
            QTest::qWait(100);
            settledY = view->property("contentY").toReal();
        }
        QVERIFY2(qAbs(settledY - leftY) < 10,
                 qPrintable(QStringLiteral("the reader returned to y=%1 "
                                          "instead of the saved y=%2 "
                                          "(live y=%3, anchor row=%4, "
                                          "selection=%5, stick=%6, "
                                          "located=%7, latest=%8)")
                                .arg(settledY).arg(leftY).arg(liveY)
                                .arg(anchor, selected)
                                .arg(view->property("stickToBottom")
                                         .toBool())
                                .arg(located.count()).arg(latest.count())));
        QCOMPARE(latest.count(), 0);
        QVERIFY(!located.isEmpty());
    }

    void aSelectionStillOnScreenIsRestoredOnReturn()
    {
        m_controller->settings()->setConversationReturnMode(2);
        m_controller->settings()->setThreadStyle(SettingsManager::kThreadStyleInline);
        m_controller->settings()->setShowSelectionOnReturn(true);
        openJoinedRoom();
        const QString roomA = m_controller->currentRoomId();
        auto *pane = item("timelinePane");
        auto *view = item("timelineListView");
        QVERIFY(pane);
        QVERIFY(view);
        QTest::keyClick(m_window, Qt::Key_Space,
                        Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(view->hasActiveFocus());
        QTRY_VERIFY(!view->property("enteringMessageNavigation").toBool());
        QTRY_VERIFY(!pane->property("keyboardSelectedEventId").toString().isEmpty());
        QTest::keyClick(m_window, Qt::Key_K);
        const QString selected =
                pane->property("keyboardSelectedEventId").toString();
        QVERIFY(!selected.isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(rowIntersectsViewport(view, selected), 5000);

        const QString roomB = otherJoinedRoom(roomA);
        QVERIFY(!roomB.isEmpty());
        QSignalSpy located(m_controller->pagination(),
                           &PaginationController::targetLocated);
        m_controller->openRoom(roomB);
        QTRY_COMPARE(m_controller->currentRoomId(), roomB);
        QTest::qWait(300);
        m_controller->openRoom(roomA);
        QTRY_COMPARE(m_controller->currentRoomId(), roomA);
        // Mode 2 lands on the selection itself, with no offset of its own
        // (centred), never on the viewport anchor or at latest.
        QTRY_VERIFY(!located.isEmpty());
        QCOMPARE(located.last().at(0).toInt(),
                 m_controller->timeline()->rowForStableId(selected));
        QVERIFY(qIsNaN(located.last().at(1).toReal()));
        QTRY_COMPARE_WITH_TIMEOUT(
                    pane->property("keyboardSelectedEventId").toString(),
                    selected, 10000);
        QTRY_VERIFY_WITH_TIMEOUT(rowIntersectsViewport(view, selected), 10000);
    }

    void onlyTheSelectedRowInstantiatesTheSelectionOutline()
    {
        openJoinedRoom();
        QTest::keyClick(m_window, Qt::Key_Space,
                       Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(item("timelineListView")->hasActiveFocus());
        QTRY_VERIFY(!item("timelineListView")->property("enteringMessageNavigation").toBool());
        const auto loaders = itemsNamed(QStringLiteral("keyboardMessageSelectionLoader"));
        QVERIFY2(loaders.size() > 2, "too few rows to tell one outline from many");
        int active = 0;
        for (QQuickItem *loader : loaders)
            active += loader->property("active").toBool() ? 1 : 0;
        QCOMPARE(active, 1);
        QCOMPARE(itemsNamed(QStringLiteral("keyboardMessageSelection")).size(), 1);
        QTest::keyClick(m_window, Qt::Key_K);
        QTRY_COMPARE(itemsNamed(QStringLiteral("keyboardMessageSelection")).size(), 1);
    }

    // M4: keyboard entry is the timeline's own jump to latest, not a copy of
    // part of it. A copy skipped the busy/ready guards and the read-receipt
    // re-evaluation; nothing observable distinguishes them in the mock, so
    // the shape of the code is asserted.
    void enteringSelectionRoutesThroughSettleAtLatest()
    {
        QFile file(QStringLiteral(QML_DIR "/TimelinePane.qml"));
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QString qml = QString::fromUtf8(file.readAll());
        auto body = [&](const QString &signature) {
            const int start = qml.indexOf(signature);
            if (start < 0)
                return QString();
            const int brace = qml.indexOf(QLatin1Char('{'), start);
            int depth = 0;
            for (int i = brace; i < qml.size(); ++i) {
                if (qml.at(i) == QLatin1Char('{'))
                    ++depth;
                else if (qml.at(i) == QLatin1Char('}') && --depth == 0)
                    return qml.mid(brace, i - brace);
            }
            return QString();
        };
        const QString enter = body(QStringLiteral("function enterMessageNavigation()"));
        QVERIFY(!enter.isEmpty());
        QVERIFY(enter.contains(QStringLiteral("settleAtLatest(true)")));
        QVERIFY2(!enter.contains(QStringLiteral("showLatestWindow")),
                 "entry sets the row window itself again");
        QVERIFY2(!enter.contains(QStringLiteral("saveFollowingLatest")),
                 "entry duplicates the follow-latest bookkeeping");
        const QString settle = body(QStringLiteral("function settleAtLatest(bounded)"));
        QVERIFY(!settle.isEmpty());
        QVERIFY(settle.contains(QStringLiteral("readReceipts.reevaluate()")));
        const int window = settle.indexOf(QStringLiteral("showLatestWindow"));
        QVERIFY(window >= 0);
        const QString guard = settle.left(window);
        QVERIFY(guard.contains(QStringLiteral("presentationReady")));
        QVERIFY(guard.contains(QStringLiteral("pagination.busy")));
        QVERIFY(settle.contains(QStringLiteral("releasePendingRows()")));
    }

    void shortcutCaptureAcceptsPlainTimelineKeysWithoutWarning()
    {
        QQmlComponent component(m_engine);
        component.setData(R"QML(
import QtQuick
import MatrixClient
ShortcutRow {
    width: 600
    actionId: "composer.bold"
    description: "Test shortcut capture"
}
)QML", QUrl(QStringLiteral("timeline-shortcut-capture.qml")));
        auto *row = qobject_cast<QQuickItem *>(component.create());
        QVERIFY2(row, qPrintable(component.errorString()));
        row->setParent(m_window);
        row->setParentItem(m_window->contentItem());
        row->setZ(100);
        QVERIFY(QMetaObject::invokeMethod(row, "beginCapture"));
        QTest::keyClick(m_window, Qt::Key_K);
        QTRY_VERIFY(!row->property("captureError").toString().isEmpty());
        QTRY_VERIFY(row->findChild<QQuickItem *>(
            QStringLiteral("shortcutCaptureError_composer.bold")));
        QVERIFY(row->setProperty("actionId", QStringLiteral("timeline.olderMessage")));
        QVERIFY(QMetaObject::invokeMethod(row, "beginCapture"));
        QTest::keyClick(m_window, Qt::Key_H);
        QTRY_VERIFY(!row->property("capturing").toBool());
        QVERIFY(row->property("captureError").toString().isEmpty());
        QTRY_VERIFY(!row->findChild<QQuickItem *>(
            QStringLiteral("shortcutCaptureError_timeline.olderMessage")));
        QCOMPARE(m_controller->shortcuts()->sequenceFor(
                     QStringLiteral("timeline.olderMessage")), QStringLiteral("H"));
    }

};

int main(int argc, char *argv[])
{
    QGuiApplication app(argc, argv);
    MessageSelectionQmlTest test;
    return QTest::qExec(&test, argc, argv);
}

#include "MessageSelectionQmlTest.moc"
