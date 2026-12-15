
// Room-info Polls tab against the mock backend.

#include <QtTest/QtTest>

#include <QKeyEvent>
#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QTemporaryDir>

#include <memory>

#include "app/AppController.h"
#include "app/RoomPollsController.h"
#include "auth/AuthManager.h"
#include "matrix/MockMatrixClient.h"

namespace {

const char *kScene = R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 420
    height: 600
    visible: true
    property alias panel: p
    RoomInfoPanel {
        id: p
        width: 360
        height: 600
    }
}
)QML";

const QString kRoom = QStringLiteral("!general:mock.local");

}

class RoomPollsQmlTest : public QObject
{
    Q_OBJECT

    QTemporaryDir m_configHome;
    std::unique_ptr<AppController> m_controller;
    std::unique_ptr<QQmlApplicationEngine> m_engine;
    std::unique_ptr<QObject> m_window;
    QQuickItem *m_panel = nullptr;
    QQuickWindow *m_quick = nullptr;

    static void walk(QQuickItem *parent, QList<QQuickItem *> &out)
    {
        if (!parent)
            return;
        const auto children = parent->childItems();
        for (QQuickItem *child : children) {
            out.append(child);
            walk(child, out);
        }
    }
    QList<QQuickItem *> all() const
    {
        QList<QQuickItem *> out;
        walk(m_panel, out);
        return out;
    }
    QList<QQuickItem *> itemsNamed(const QString &name) const
    {
        QList<QQuickItem *> out;
        for (QQuickItem *it : all())
            if (it->objectName() == name)
                out.append(it);
        return out;
    }
    QQuickItem *itemNamed(const QString &name) const
    {
        const auto items = itemsNamed(name);
        return items.isEmpty() ? nullptr : items.first();
    }
    static void settle()
    {
        for (int i = 0; i < 8; ++i)
            QCoreApplication::processEvents();
    }
    static bool subtreeHasText(QQuickItem *root, const QString &text)
    {
        if (!root)
            return false;
        if (root->property("text").toString() == text)
            return true;
        for (QQuickItem *child : root->childItems())
            if (subtreeHasText(child, text))
                return true;
        return false;
    }
    QQuickItem *rowWithQuestion(const QString &question) const
    {
        for (QQuickItem *row : itemsNamed(QStringLiteral("roomPollRow")))
            if (subtreeHasText(row, question))
                return row;
        return nullptr;
    }
    QQuickItem *endButtonIn(QQuickItem *row) const
    {
        if (!row)
            return nullptr;
        QList<QQuickItem *> out;
        walk(row, out);
        for (QQuickItem *it : out)
            if (it->objectName() == QStringLiteral("roomPollEndButton"))
                return it;
        return nullptr;
    }
    void showPolls()
    {
        m_panel->setProperty("section", QStringLiteral("polls"));
        m_panel->setProperty("pollsSegment", QStringLiteral("active"));
        settle();
    }
    void reopen()
    {
        QMetaObject::invokeMethod(m_panel, "openForRoom",
                                  Q_ARG(QVariant, kRoom));
        settle();
    }
    bool focusOn(QQuickItem *item)
    {
        item->forceActiveFocus();
        return QTest::qWaitFor([&] { return item->hasActiveFocus(); }, 2000);
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("room-polls-qml-test"));

        m_controller = std::make_unique<AppController>(AppController::MockBackend);
        QSignalSpy spy(m_controller->auth(), &AuthManager::loginSucceeded);
        m_controller->auth()->login(QStringLiteral("https://mock.local"),
                                    QStringLiteral("alice"),
                                    QStringLiteral("unused"));
        QVERIFY(spy.wait(3000));
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        mock->mockSupportsRoomPolls = true;
        Q_EMIT m_controller->roomPolls()->supportedChanged();
        m_controller->roomPolls()->setRoomId(QString());
        m_controller->roomPolls()->setRoomId(kRoom);

        m_engine = std::make_unique<QQmlApplicationEngine>();
        m_engine->rootContext()->setContextProperty("app", m_controller.get());
        QQmlComponent component(m_engine.get());
        component.setData(QByteArray(kScene),
                          QUrl(QStringLiteral("room-polls.qml")));
        QVERIFY2(component.errors().isEmpty(), qPrintable(component.errorString()));
        m_window.reset(component.create());
        QVERIFY(m_window);
        m_quick = qobject_cast<QQuickWindow *>(m_window.get());
        QVERIFY(m_quick);
        m_panel = m_window->property("panel").value<QQuickItem *>();
        QVERIFY(m_panel);
        m_quick->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(m_quick));
        reopen();
        showPolls();
        QTRY_COMPARE(m_controller->roomPolls()->activePolls().size(), 2);
    }

    void cleanupTestCase()
    {
        m_window.reset();
        m_engine.reset();
        m_controller.reset();
    }

    void pollsTabIsInTheStripBetweenPinnedAndPeople()
    {
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        mock->mockSupportsPinnedMessages = true;
        Q_EMIT m_controller->pinned()->supportedChanged();
        m_controller->roomInfo()->setRoomId(kRoom);
        m_controller->pinned()->setRoomId(kRoom);
        reopen();

        const auto values = [&]() {
            QStringList values;
            for (const QVariant &tab :
                 m_panel->property("tabModel").toList())
                values.append(
                    tab.toMap().value(QStringLiteral("value")).toString());
            return values;
        };
        QTRY_VERIFY(values().indexOf(QStringLiteral("polls")) >= 0);
        const QStringList inStrip = values();
        const int pinned = inStrip.indexOf(QStringLiteral("pinned"));
        const int polls = inStrip.indexOf(QStringLiteral("polls"));
        const int people = inStrip.indexOf(QStringLiteral("people"));
        QVERIFY2(pinned >= 0 && polls > pinned && polls < people,
                 qPrintable(inStrip.join(QLatin1Char(','))));

        mock->mockSupportsPinnedMessages = false;
        Q_EMIT m_controller->pinned()->supportedChanged();
        m_controller->pinned()->setRoomId(QString());
    }

    void activeSegmentShowsSeededPollsAndTheWindowLabel()
    {
        reopen();
        showPolls();
        QTRY_VERIFY(rowWithQuestion(QStringLiteral("Deploy tomorrow morning?")));
        QTRY_VERIFY(rowWithQuestion(QStringLiteral("Lunch in the thread?")));
        QCOMPARE(itemsNamed(QStringLiteral("roomPollRow")).size(), 2);

        QQuickItem *label = itemNamed(QStringLiteral("roomPollsWindowLabel"));
        QVERIFY(label);
        QCOMPARE(label->property("text").toString(),
                 QStringLiteral("Showing polls from the last 30 days"));

        QQuickItem *threadRow =
            rowWithQuestion(QStringLiteral("Lunch in the thread?"));
        QVERIFY2(subtreeHasText(threadRow, QStringLiteral("In thread")),
                 "a thread poll must be labelled");
        QVERIFY(subtreeHasText(
            rowWithQuestion(QStringLiteral("Deploy tomorrow morning?")),
            QStringLiteral("You voted")));
    }

    void pastSegmentShowsTheEndedPoll()
    {
        reopen();
        showPolls();
        m_panel->setProperty("pollsSegment", QStringLiteral("past"));
        settle();
        QTRY_VERIFY(rowWithQuestion(QStringLiteral("Favourite theme?")));
        QVERIFY(subtreeHasText(
            rowWithQuestion(QStringLiteral("Favourite theme?")),
            QStringLiteral("Ended")));
    }

    void endPollIsOfferedOnlyForTheOwnActivePoll()
    {
        reopen();
        showPolls();
        QTRY_VERIFY(rowWithQuestion(QStringLiteral("Deploy tomorrow morning?")));
        QQuickItem *own =
            endButtonIn(rowWithQuestion(
                QStringLiteral("Deploy tomorrow morning?")));
        QVERIFY(own);
        QTRY_VERIFY(own->isVisible());
        QQuickItem *thread =
            endButtonIn(rowWithQuestion(
                QStringLiteral("Lunch in the thread?")));
        QVERIFY(thread);
        QVERIFY2(!thread->isVisible(),
                 "another member's poll must not offer End poll");
    }

    void confirmingEndPollMovesItToPast()
    {
        reopen();
        showPolls();
        QTRY_VERIFY(rowWithQuestion(QStringLiteral("Deploy tomorrow morning?")));
        QQuickItem *own =
            endButtonIn(rowWithQuestion(
                QStringLiteral("Deploy tomorrow morning?")));
        QVERIFY(own);
        QVERIFY(QMetaObject::invokeMethod(own, "clicked"));
        settle();

        auto *dialog = m_panel->findChild<QObject *>(
            QStringLiteral("roomPollEndConfirmDialog"));
        QVERIFY(dialog);
        QTRY_VERIFY(dialog->property("visible").toBool());
        auto *accept = m_panel->findChild<QObject *>(
            QStringLiteral("roomPollEndConfirmAccept"));
        QVERIFY(accept);
        QVERIFY(QMetaObject::invokeMethod(accept, "clicked"));

        QTRY_COMPARE_WITH_TIMEOUT(
            m_controller->roomPolls()->activePolls().size(), 1, 5000);
        QCOMPARE(m_controller->roomPolls()->pastPolls().size(), 2);

        m_panel->setProperty("pollsSegment", QStringLiteral("past"));
        settle();
        QTRY_VERIFY(rowWithQuestion(
            QStringLiteral("Deploy tomorrow morning?")));
    }

    void aRowJumpsToItsEventFromTheKeyboard()
    {
        reopen();
        showPolls();
        QTRY_VERIFY(rowWithQuestion(QStringLiteral("Lunch in the thread?")));
        QQuickItem *row =
            rowWithQuestion(QStringLiteral("Lunch in the thread?"));
        QVERIFY(row);
        const QString eventId = row->property("modelData")
                                    .toMap()
                                    .value(QStringLiteral("eventId"))
                                    .toString();
        QVERIFY(!eventId.isEmpty());
        QSignalSpy jump(m_panel, SIGNAL(jumpToEventRequested(QString)));
        QVERIFY(focusOn(row));
        QTest::keyClick(m_quick, Qt::Key_Return);
        QCOMPARE(jump.count(), 1);
        QCOMPARE(jump.last().at(0).toString(), eventId);
    }
};

QTEST_MAIN(RoomPollsQmlTest)
#include "RoomPollsQmlTest.moc"
