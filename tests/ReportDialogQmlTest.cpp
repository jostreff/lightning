#include <QtTest/QtTest>
#include <QtTest/qtest_gui.h>

#include <QDateTime>
#include <QElapsedTimer>
#include <QMap>
#include <QQuickItem>
#include <QQuickWindow>
#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlExpression>
#include <QTemporaryDir>

#include <memory>

#include "app/AppController.h"
#include "app/ModerationController.h"
#include "auth/AuthManager.h"
#include "models/RoomListModel.h"
#include "models/TimelineModel.h"
#include "matrix/MockMatrixClient.h"
#include "matrix/TimelineEvent.h"
#include "threads/ThreadController.h"

namespace {

QList<QString> *g_warnings = nullptr;

void captureWarning(QtMsgType, const QMessageLogContext &, const QString &message)
{
    if (g_warnings)
        g_warnings->append(message);
}

QQuickItem *findVisual(QQuickItem *parent, const QString &name)
{
    if (!parent)
        return nullptr;
    if (parent->objectName() == name)
        return parent;
    for (QQuickItem *child : parent->childItems()) {
        if (QQuickItem *hit = findVisual(child, name))
            return hit;
    }
    return nullptr;
}

void settle(int ms = 150)
{
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < ms)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
}

constexpr int kSignalTimeoutMs = 5000;

const char *kReportScene = R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 900
    height: 900
    visible: true
    property real themeScale: 1.0
    onThemeScaleChanged: AppTheme.textScale = themeScale

    ReportDialog {
        objectName: "reportDialog"
        parent: Overlay.overlay
    }
}
)QML";

const char *kEntryScene = R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 900
    height: 800
    visible: true

    InvitePreviewCard {
        objectName: "inviteUnderTest"
        width: 600
        height: 500
        roomId: "!report:mock.local"
        reportRoomSupported: app.moderation.roomReportSupported
        onReportRoomRequested: app.moderation.beginRoomReport(roomId)
    }
    MemberProfilePopover {
        objectName: "profileUnderTest"
        parent: Overlay.overlay
    }
}
)QML";

}

class ReportDialogQmlTest : public QObject
{
    Q_OBJECT

    std::unique_ptr<AppController> m_app;
    std::unique_ptr<QQmlEngine> m_engine;
    std::unique_ptr<QObject> m_windowObject;
    QQuickWindow *m_window = nullptr;
    QObject *m_dialog = nullptr;

    QQuickItem *content() const
    {
        return m_dialog->property("contentItem").value<QQuickItem *>();
    }

    QVariant eval(const QString &js) const
    {
        QQmlExpression expression(qmlContext(content()), m_dialog, js);
        const QVariant value = expression.evaluate();
        if (expression.hasError())
            qWarning("%s", qPrintable(expression.error().toString()));
        return value;
    }

    void setStep(int step)
    {
        m_dialog->setProperty("step", step);
        settle();
    }

    QTemporaryDir m_home;

    struct Scene {
        std::unique_ptr<QQmlApplicationEngine> engine;
        QQuickWindow *window = nullptr;
        QObject *root = nullptr;
        QObject *dialog = nullptr;
    };

    static bool login(AppController &controller)
    {
        QSignalSpy spy(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        return spy.wait(kSignalTimeoutMs);
    }

    static QString firstRoomId(AppController &controller)
    {
        if (controller.roomList()->rowCount() == 0)
            return {};
        return controller.roomList()
            ->data(controller.roomList()->index(0, 0),
                   RoomListModel::RoomIdRole)
            .toString();
    }

    static TimelineEvent message(const QString &roomId, const QString &id,
                                 const QString &sender, bool encrypted = false)
    {
        TimelineEvent e;
        e.eventId = id;
        e.roomId = roomId;
        e.sender = sender;
        e.senderDisplayName = sender;
        e.body = QStringLiteral("body");
        e.type = TimelineEvent::TextMessage;
        e.status = TimelineEvent::Sent;
        e.timestamp = QDateTime::currentDateTimeUtc();
        e.isEncrypted = encrypted;
        e.isDecrypted = encrypted;
        return e;
    }

    static void seed(AppController &controller, const QString &roomId,
                     const QList<TimelineEvent> &events)
    {
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        controller.setCurrentRoomId(roomId);
        mock->resetTimelineForTest(roomId, events, 0);
        QTRY_VERIFY_WITH_TIMEOUT(controller.timeline()->rowCount()
                                     == events.size(), kSignalTimeoutMs);
    }

    static bool buildScene(AppController &controller, Scene &out,
                           const char *scene, int width = 900, int height = 900)
    {
        out.engine = std::make_unique<QQmlApplicationEngine>();
        out.engine->rootContext()->setContextProperty(QStringLiteral("app"),
                                                      &controller);
        out.engine->loadData(QByteArray(scene),
                             QUrl(QStringLiteral("qrc:/report-test-scene.qml")));
        if (out.engine->rootObjects().isEmpty())
            return false;
        out.root = out.engine->rootObjects().first();
        out.window = qobject_cast<QQuickWindow *>(out.root);
        if (!out.window)
            return false;
        out.window->resize(width, height);
        out.window->show();
        if (!QTest::qWaitForWindowExposed(out.window, kSignalTimeoutMs))
            return false;
        out.dialog = out.root->findChild<QObject *>(QStringLiteral("reportDialog"));
        return true;
    }

    static QObject *child(QObject *parent, const char *name)
    {
        return parent ? parent->findChild<QObject *>(QLatin1String(name))
                      : nullptr;
    }

    static bool click(QObject *item)
    {
        return item && QMetaObject::invokeMethod(item, "clicked");
    }

    static void openMessageReport(AppController &controller, Scene &scene,
                                  const QString &roomId, const QString &eventId)
    {
        controller.moderation()->beginMessageReport(roomId, eventId);
        QVERIFY(!controller.moderation()->reportDraft().isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(scene.dialog->property("visible").toBool(),
                                 kSignalTimeoutMs);
    }

    static void nextStep(Scene &scene)
    {
        QObject *next = child(scene.dialog, "reportNextButton");
        QVERIFY(next);
        QVERIFY(next->property("visible").toBool());
        QVERIFY(next->property("enabled").toBool());
        QVERIFY(click(next));
    }

    static void goToStep(Scene &scene, int target)
    {
        while (scene.dialog->property("step").toInt() < target)
            nextStep(scene);
        QCOMPARE(scene.dialog->property("step").toInt(), target);
    }

    static void focusDialogContent(Scene &scene)
    {
        auto *content = scene.dialog->property("contentItem")
                            .value<QQuickItem *>();
        QVERIFY(content);
        content->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(content->hasActiveFocus());
    }


private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_home.isValid());
        qputenv("XDG_CONFIG_HOME", m_home.path().toUtf8());
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(QStringLiteral("report-dialog-qml-test"));
    }

    void init()
    {
        g_warnings = new QList<QString>;
        qInstallMessageHandler(captureWarning);

        m_app = std::make_unique<AppController>(AppController::MockBackend);
        m_engine = std::make_unique<QQmlEngine>();
        m_engine->rootContext()->setContextProperty(QStringLiteral("app"),
                                                    m_app.get());
        QQmlComponent component(m_engine.get());
        component.setData(
            "import QtQuick\n"
            "import QtQuick.Controls\n"
            "import MatrixClient\n"
            "ApplicationWindow { width: 720; height: 900; visible: true;"
            " property alias dialog: d; ReportDialog { id: d } }",
            QUrl());
        m_windowObject.reset(component.create());
        QVERIFY2(m_windowObject, qPrintable(component.errorString()));
        m_window = qobject_cast<QQuickWindow *>(m_windowObject.get());
        QVERIFY(m_window);
        m_dialog = m_windowObject->property("dialog").value<QObject *>();
        QVERIFY(m_dialog);
        QVERIFY(QTest::qWaitForWindowExposed(m_window, 2000));

        m_app->moderation()->beginMessageReport(
            QStringLiteral("!room:mock.local"),
            QStringLiteral("$event:mock.local"));
        m_app->moderation()->setCategory(QStringLiteral("spam"));
        m_app->moderation()->setNote(QStringLiteral("why"));
        QTRY_VERIFY_WITH_TIMEOUT(eval(QStringLiteral("opened")).toBool(), 2000);
    }

    void cleanup()
    {
        m_windowObject.reset();
        m_engine.reset();
        m_app.reset();
        qInstallMessageHandler(nullptr);
        delete g_warnings;
        g_warnings = nullptr;
    }

    void reviewShowsTheDraftAndDrivesBackAndNext()
    {
        QVERIFY(m_app->moderation()->reportPromptActive());
        setStep(4);
        QCOMPARE(m_dialog->property("step").toInt(), 4);

        auto *preview = m_dialog->findChild<QObject *>(
            QStringLiteral("reportReasonText"));
        QVERIFY2(preview, "review step has no preview label");
        const QString previewText =
            m_app->moderation()->reportDraft()
                .value(QStringLiteral("previewText")).toString();
        QVERIFY(!previewText.isEmpty());
        QCOMPARE(preview->property("text").toString(), previewText);
        QTRY_VERIFY_WITH_TIMEOUT(preview->property("width").toReal() > 0, 2000);

        bool sawLoop = false;
        for (const QString &warning : *g_warnings)
            sawLoop = sawLoop || warning.contains(
                QStringLiteral("Binding loop detected"));
        QVERIFY2(!sawLoop, "the report dialog still reports a binding loop");

        auto *back = findVisual(content(), QStringLiteral("reportBackButton"));
        QVERIFY(back);
        QVERIFY2(back->isVisible(), "Back is missing on the review step");
        QMetaObject::invokeMethod(back, "clicked");
        settle();
        QCOMPARE(m_dialog->property("step").toInt(), 3);

        auto *next = findVisual(content(), QStringLiteral("reportNextButton"));
        QVERIFY(next);
        QMetaObject::invokeMethod(next, "clicked");
        settle();
        QCOMPARE(m_dialog->property("step").toInt(), 4);
    }

    void escapeKeepsEditingAndReopensOnKeepEditing()
    {
        QVERIFY(eval(QStringLiteral("opened")).toBool());
        setStep(3);
        QMetaObject::invokeMethod(m_dialog, "close");
        settle();
        QVERIFY(!eval(QStringLiteral("opened")).toBool());

        auto *keep = m_windowObject->findChild<QObject *>(
            QStringLiteral("reportKeepEditingButton"));
        QVERIFY2(keep, "the discard prompt has no Keep editing action");
        QMetaObject::invokeMethod(keep, "clicked");
        settle();
        QVERIFY2(eval(QStringLiteral("opened")).toBool(),
                 "Keep editing left the dialog closed");
        QCOMPARE(m_dialog->property("step").toInt(), 3);
    }

    void sendingCannotBeClosedIntoADiscardPrompt()
    {
        setStep(4);
        m_app->moderation()->submitReportDraft();
        QCOMPARE(m_app->moderation()->reportDraft()
                     .value(QStringLiteral("state")).toString(),
                 QStringLiteral("sending"));
        QMetaObject::invokeMethod(m_dialog, "close");
        settle(300);

        auto *discard = m_windowObject->findChild<QObject *>(
            QStringLiteral("reportDiscardDialog"));
        QVERIFY(discard);
        QVERIFY2(!discard->property("opened").toBool(),
                 "sending a report opened the 'nothing has been sent' prompt");
        QVERIFY2(eval(QStringLiteral("opened")).toBool(),
                 "closing during sending hid the report outcome");
        QCOMPARE(m_app->moderation()->reportDraft()
                     .value(QStringLiteral("state")).toString(),
                 QStringLiteral("sent"));
    }

    void aNewDraftReopensAClosedDialogAndReplacesTheDraft()
    {
        const QString firstEvent = QStringLiteral("$event:mock.local");
        m_app->moderation()->setNote(QStringLiteral("old note"));
        QCOMPARE(m_app->moderation()->reportDraft()
                     .value(QStringLiteral("eventId")).toString(),
                 firstEvent);

        QMetaObject::invokeMethod(m_dialog, "close");
        settle();
        QVERIFY(!eval(QStringLiteral("opened")).toBool());

        auto *discard = m_windowObject->findChild<QObject *>(
            QStringLiteral("reportDiscardDialog"));
        QVERIFY(discard);
        QTRY_VERIFY_WITH_TIMEOUT(discard->property("opened").toBool(), 2000);
        QTest::keyClick(m_window, Qt::Key_Escape);
        QTRY_VERIFY_WITH_TIMEOUT(eval(QStringLiteral("opened")).toBool(), 2000);

        const QString nextEvent = QStringLiteral("$next:mock.local");
        m_app->moderation()->beginMessageReport(
            QStringLiteral("!room:mock.local"), nextEvent);
        QTRY_VERIFY_WITH_TIMEOUT(eval(QStringLiteral("opened")).toBool(), 2000);
        const QVariantMap draft = m_app->moderation()->reportDraft();
        QCOMPARE(draft.value(QStringLiteral("eventId")).toString(), nextEvent);
        QVERIFY2(draft.value(QStringLiteral("note")).toString().isEmpty(),
                 "the previous draft's note survived the new report");
    }

    void roomAndUserReportsSkipEvidenceAndText()
    {
        const auto walkReport = [this](const QString &kind) {
            QCOMPARE(m_dialog->property("step").toInt(), 0);
            QVERIFY(m_app->moderation()->reportDraft()
                        .value(QStringLiteral("category")).toString().isEmpty());
            m_app->moderation()->setCategory(QStringLiteral("spam"));
            auto *next = findVisual(content(),
                                    QStringLiteral("reportNextButton"));
            QVERIFY(next);
            QMetaObject::invokeMethod(next, "clicked");
            settle();
            QCOMPARE(m_dialog->property("step").toInt(), 3);

            next = findVisual(content(), QStringLiteral("reportNextButton"));
            QVERIFY(next);
            QMetaObject::invokeMethod(next, "clicked");
            settle();
            QCOMPARE(m_dialog->property("step").toInt(), 4);

            auto *back = findVisual(content(),
                                    QStringLiteral("reportBackButton"));
            QVERIFY(back);
            QMetaObject::invokeMethod(back, "clicked");
            settle();
            QCOMPARE(m_dialog->property("step").toInt(), 3);

            back = findVisual(content(), QStringLiteral("reportBackButton"));
            QVERIFY(back);
            QMetaObject::invokeMethod(back, "clicked");
            settle();
            QCOMPARE(m_dialog->property("step").toInt(), 0);
            QCOMPARE(m_app->moderation()->reportDraft()
                         .value(QStringLiteral("kind")).toString(), kind);
        };

        m_dialog->setProperty("step", 0);
        m_app->moderation()->beginRoomReport(
            QStringLiteral("!room:mock.local"));
        settle();
        QCOMPARE(m_app->moderation()->reportDraft()
                     .value(QStringLiteral("kind")).toString(),
                 QStringLiteral("room"));
        walkReport(QStringLiteral("room"));

        m_dialog->setProperty("step", 0);
        m_app->moderation()->beginUserReport(
            QStringLiteral("@troll:mock.local"),
            QStringLiteral("!room:mock.local"));
        settle();
        QCOMPARE(m_app->moderation()->reportDraft()
                     .value(QStringLiteral("kind")).toString(),
                 QStringLiteral("user"));
        walkReport(QStringLiteral("user"));
    }

    void aLongEvidenceListScrollsWithoutHidingTheControls()
    {
        m_window->resize(720, 480);
        settle();
        QVERIFY(eval(QStringLiteral("AppTheme.textScale = 1.5")).isValid());

        m_app->moderation()->setEvidenceSource(
            [](const QString &, const QString &eventId) {
                QList<ReportEvidenceItem> items;
                ReportEvidenceItem reported;
                reported.eventId = eventId;
                reported.permalink = QStringLiteral("https://m/%1").arg(eventId);
                reported.preview = QStringLiteral("Troll: reported");
                reported.includable = true;
                items.append(reported);
                for (int i = 0; i < 20; ++i) {
                    ReportEvidenceItem item;
                    item.eventId = QStringLiteral("$ctx%1:mock.local").arg(i);
                    item.permalink = QStringLiteral("https://m/$ctx%1").arg(i);
                    item.preview = QStringLiteral("Troll: context %1").arg(i);
                    item.includable = true;
                    items.append(item);
                }
                return items;
            });
        m_app->moderation()->beginMessageReport(
            QStringLiteral("!room:mock.local"),
            QStringLiteral("$event:mock.local"));
        m_app->moderation()->setCategory(QStringLiteral("spam"));
        setStep(1);
        settle(300);

        auto *scroll = findVisual(content(),
                                  QStringLiteral("reportEvidenceScroll"));
        QVERIFY2(scroll, "the evidence checklist has no scroll view");
        QVERIFY(scroll->isVisible());
        QVERIFY(scroll->height() > 0);
        QVERIFY2(scroll->height() <= 480 * 0.35 + 2,
                 "the checklist is not bounded by the dialog height");
        QVERIFY2(scroll->property("contentHeight").toReal()
                     > scroll->height() + 1,
                 "21 evidence rows do not overflow the bounded checklist");
        QCOMPARE(m_dialog->property("step").toInt(), 1);

        auto *next = findVisual(content(), QStringLiteral("reportNextButton"));
        QVERIFY(next);
        QVERIFY2(next->isVisible(), "the checklist buried the Next control");
        const QPointF bottom = next->mapToItem(
            m_window->contentItem(), QPointF(0, next->height()));
        QVERIFY2(bottom.y() <= m_window->height(),
                 "the navigation controls fall below the window");

        scroll->setProperty("contentY", 160.0);
        settle();
        QVERIFY(scroll->property("contentY").toReal() > 0);

        eval(QStringLiteral("AppTheme.textScale = 1.0"));
    }

    void anUncertainOutcomeOffersDoneButNoRetry()
    {
        auto *mock = m_app->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        mock->mockReportFailCategory = QStringLiteral("uncertain");
        m_app->moderation()->beginMessageReport(
            QStringLiteral("!room:mock.local"),
            QStringLiteral("$event:mock.local"));
        m_app->moderation()->setCategory(QStringLiteral("spam"));
        setStep(4);
        m_app->moderation()->submitReportDraft();
        QTRY_COMPARE_WITH_TIMEOUT(
            m_app->moderation()->reportDraft()
                .value(QStringLiteral("state")).toString(),
            QStringLiteral("uncertain"), 2000);
        const int calls = mock->mockReportCallCount;

        auto *send = findVisual(content(),
                                QStringLiteral("reportSendButton"));
        QVERIFY(send);
        QVERIFY2(!send->isVisible(),
                 "an uncertain report still offers a duplicate POST");
        auto *done = findVisual(content(),
                                QStringLiteral("reportDoneButton"));
        QVERIFY(done);
        QVERIFY2(done->isVisible(), "an uncertain outcome cannot be closed");

        QMetaObject::invokeMethod(done, "clicked");
        settle();
        QCOMPARE(mock->mockReportCallCount, calls);
        QVERIFY(m_app->moderation()->reportDraft().isEmpty());
        QVERIFY(!eval(QStringLiteral("opened")).toBool());
    }

    void clearingTheDraftClosesTheDiscardPrompt()
    {
        auto *mock = m_app->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const int calls = mock->mockReportCallCount;
        setStep(3);
        QMetaObject::invokeMethod(m_dialog, "close");
        settle();
        auto *discard = m_windowObject->findChild<QObject *>(
            QStringLiteral("reportDiscardDialog"));
        QVERIFY(discard);
        QTRY_VERIFY_WITH_TIMEOUT(discard->property("opened").toBool(), 2000);

        QVERIFY(QMetaObject::invokeMethod(m_app->moderation(),
                                          "clearForLock"));
        settle();
        QVERIFY2(!discard->property("opened").toBool(),
                 "the discard prompt survived the lock clear");
        QVERIFY(!eval(QStringLiteral("opened")).toBool());
        QVERIFY(m_app->moderation()->reportDraft().isEmpty());
        QCOMPARE(mock->mockReportCallCount, calls);
    }

    void aThreadOnlyReplyReachesTheReportDraft()
    {
        auto *mock = m_app->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString room = QStringLiteral("!room:mock.local");
        const QString rootId = QStringLiteral("$root:mock.local");
        const QString replyId = QStringLiteral("$reply:mock.local");
        const QString threadId = MatrixClient::threadTimelineId(room, rootId);

        TimelineEvent root;
        root.eventId = rootId;
        root.itemId = QStringLiteral("uid-root");
        root.roomId = threadId;
        root.sender = QStringLiteral("@bob:mock.local");
        root.senderDisplayName = QStringLiteral("Bob");
        root.body = QStringLiteral("thread root");
        root.type = TimelineEvent::TextMessage;
        root.status = TimelineEvent::Sent;
        root.timestamp = QDateTime::fromMSecsSinceEpoch(1700000000000);

        TimelineEvent reply;
        reply.eventId = replyId;
        reply.itemId = QStringLiteral("uid-reply");
        reply.roomId = threadId;
        reply.sender = QStringLiteral("@bob:mock.local");
        reply.senderDisplayName = QStringLiteral("Bob");
        reply.body = QStringLiteral("thread reply");
        reply.type = TimelineEvent::TextMessage;
        reply.status = TimelineEvent::Sent;
        reply.isEncrypted = true;
        reply.isDecrypted = true;
        reply.threadRootId = rootId;
        reply.timestamp = QDateTime::fromMSecsSinceEpoch(1700000001000);

        mock->appendEventForTest(threadId, root);
        mock->appendEventForTest(threadId, reply);
        m_app->thread()->model()->setRoomId(threadId);
        QCOMPARE(m_app->thread()->model()->rowCount(), 2);

        m_app->moderation()->beginMessageReport(room, replyId);
        const QVariantList evidence =
            m_app->moderation()->reportDraft()
                .value(QStringLiteral("evidence")).toList();
        QVariantMap found;
        for (const QVariant &entry : evidence) {
            if (entry.toMap().value(QStringLiteral("eventId")).toString()
                == replyId) {
                found = entry.toMap();
                break;
            }
        }
        QVERIFY2(!found.isEmpty(),
                 "the thread-only reply is missing from the report draft");
        QVERIFY2(!found.value(QStringLiteral("permalink")).toString().isEmpty(),
                 "a thread reply must carry its matrix.to link");
        QVERIFY(found.value(QStringLiteral("permalink")).toString().contains(
            replyId));
        QCOMPARE(found.value(QStringLiteral("preview")).toString(),
                 QStringLiteral("Bob: thread reply"));
        QVERIFY2(found.value(QStringLiteral("encrypted")).toBool(),
                 "an encrypted thread reply must warn that its text is readable");
    }

    void unsupportedUserReportOffersAMessageFallbackWithoutSending()
    {
        auto *mock = m_app->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        mock->mockReportFailCategory = QStringLiteral("unsupported");
        QVERIFY(QMetaObject::invokeMethod(
            m_app->moderation(), "beginUserReport",
            Q_ARG(QString, QStringLiteral("@troll:mock.local")),
            Q_ARG(QString, QStringLiteral("!room:mock.local")),
            Q_ARG(QString, QStringLiteral("$event:mock.local"))));
        m_app->moderation()->setCategory(QStringLiteral("harassment"));
        m_app->moderation()->submitReportDraft();
        QTRY_COMPARE_WITH_TIMEOUT(
            m_app->moderation()->reportDraft()
                .value(QStringLiteral("state")).toString(),
            QStringLiteral("failed"), 2000);
        QCOMPARE(mock->mockReportCallCount, 1);

        auto *button = findVisual(content(),
                                  QStringLiteral("reportMessageInsteadButton"));
        QVERIFY2(button, "the unsupported report has no message fallback");
        QVERIFY(button->isVisible());
        QMetaObject::invokeMethod(button, "clicked");
        settle();
        QCOMPARE(m_app->moderation()->reportDraft()
                     .value(QStringLiteral("kind")).toString(),
                 QStringLiteral("message"));
        QCOMPARE(m_app->moderation()->reportDraft()
                     .value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$event:mock.local"));
        QCOMPARE(m_dialog->property("step").toInt(), 0);
        QCOMPARE(mock->mockReportCallCount, 1);
    }

    void evidencePreviewIsPlainText()
    {
        m_app->moderation()->setEvidenceSource(
            [](const QString &, const QString &eventId) {
                QList<ReportEvidenceItem> items;
                ReportEvidenceItem item;
                item.eventId = eventId;
                item.permalink = QStringLiteral("https://m/") + eventId;
                item.sender = QStringLiteral("@troll:mock.local");
                item.senderName = QStringLiteral("Troll");
                item.preview = QStringLiteral("<b>bold</b>");
                item.text = QStringLiteral("<b>bold</b>");
                items.append(item);
                return items;
            });
        m_app->moderation()->beginMessageReport(
            QStringLiteral("!room:mock.local"),
            QStringLiteral("$event:mock.local"));
        m_app->moderation()->setCategory(QStringLiteral("spam"));
        setStep(1);

        auto *preview = findVisual(content(),
                                   QStringLiteral("reportEvidencePreview"));
        QVERIFY2(preview, "the evidence checklist has no preview label");
        QCOMPARE(preview->property("textFormat").toInt(), int(Qt::PlainText));
        QCOMPARE(preview->property("text").toString(),
                 QStringLiteral("<b>bold</b>"));
    }

    void aLongMessagePreviewStaysOnOneLineAndKeepsSendOnScreen()
    {
        QString longPreview;
        for (int i = 0; i < 200; ++i)
            longPreview += QStringLiteral("line %1 of a very long message\n").arg(i);
        m_app->moderation()->setEvidenceSource(
            [&longPreview](const QString &, const QString &eventId) {
                ReportEvidenceItem item;
                item.eventId = eventId;
                item.permalink = QStringLiteral("https://m/") + eventId;
                item.sender = QStringLiteral("@troll:mock.local");
                item.senderName = QStringLiteral("Troll");
                item.preview = longPreview;
                item.text = QStringLiteral("body");
                return QList<ReportEvidenceItem>{ item };
            });
        m_app->moderation()->beginMessageReport(
            QStringLiteral("!room:mock.local"),
            QStringLiteral("$event:mock.local"));
        m_app->moderation()->setCategory(QStringLiteral("spam"));
        setStep(4);

        auto *detail = findVisual(content(),
                                  QStringLiteral("reportTargetDetail"));
        QVERIFY2(detail, "the review has no target preview label");
        QVERIFY2(detail->property("text").toString().size() <= 320,
                 "the target preview was not capped to one line of text");
        QCOMPARE(detail->property("maximumLineCount").toInt(), 1);
        QCOMPARE(detail->property("elide").toInt(), int(Qt::ElideRight));

        auto *send = findVisual(content(), QStringLiteral("reportSendButton"));
        QVERIFY(send);
        QVERIFY(send->isVisible());
        const qreal bottom =
            send->mapToItem(nullptr, QPointF(0, send->height())).y();
        QVERIFY2(bottom <= m_window->height(),
                 qPrintable(QStringLiteral("Send fell below the window: %1 > %2")
                                .arg(bottom).arg(m_window->height())));
    }

    void aLongSenderNameKeepsSendOnScreen()
    {
        m_app->moderation()->setEvidenceSource(
            [](const QString &, const QString &eventId) {
                ReportEvidenceItem item;
                item.eventId = eventId;
                item.sender = QStringLiteral("@sender:mock.local");
                item.senderName = QStringLiteral("Long display name\n").repeated(350);
                item.preview = QStringLiteral("Message");
                return QList<ReportEvidenceItem>{ item };
            });
        m_app->moderation()->beginMessageReport(
            QStringLiteral("!room:mock.local"),
            QStringLiteral("$event:mock.local"));
        m_app->moderation()->setCategory(QStringLiteral("spam"));
        setStep(4);

        const QString target = m_app->moderation()->reportDraft()
                                   .value(QStringLiteral("target")).toString();
        QVERIFY(target.startsWith(QStringLiteral("Long display name")));
        QVERIFY(target.size() <= 320);
        QVERIFY(!target.contains(QLatin1Char('\n')));
        auto *label = findVisual(content(), QStringLiteral("reportTarget"));
        QVERIFY(label);
        QCOMPARE(label->property("maximumLineCount").toInt(), 1);
        QCOMPARE(label->property("elide").toInt(), int(Qt::ElideRight));

        auto *send = findVisual(content(), QStringLiteral("reportSendButton"));
        QVERIFY(send && send->isVisible());
        const qreal bottom =
            send->mapToItem(nullptr, QPointF(0, send->height())).y();
        QVERIFY(bottom <= m_window->height());
    }

    void aSentUserReportOffersTheIgnoreAction()
    {
        auto *mock = m_app->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString user = QStringLiteral("@troll:mock.local");
        m_app->moderation()->beginUserReport(user,
                                             QStringLiteral("!room:mock.local"));
        m_app->moderation()->setCategory(QStringLiteral("spam"));
        m_app->moderation()->submitReportDraft();
        QTRY_COMPARE_WITH_TIMEOUT(
            m_app->moderation()->reportDraft()
                .value(QStringLiteral("state")).toString(),
            QStringLiteral("sent"), 2000);
        QCOMPARE(mock->mockIgnoreCallCount, 0);

        auto *ignore = findVisual(content(),
                                  QStringLiteral("reportIgnoreCheck"));
        QVERIFY2(ignore, "a sent user report has no ignore action");
        QVERIFY2(ignore->isVisible(),
                 "the ignore action is hidden on a user report");
        ignore->setProperty("checked", true);
        QMetaObject::invokeMethod(ignore, "clicked");
        QTRY_VERIFY_WITH_TIMEOUT(m_app->moderation()->isIgnored(user), 2000);
        QCOMPARE(mock->mockIgnoreCallCount, 1);
    }

    void aSecondSentReportStartsWithTheIgnoreBoxUnchecked()
    {
        auto *mock = m_app->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString user = QStringLiteral("@troll:mock.local");

        const auto sendUserReport = [this]() {
            m_app->moderation()->beginUserReport(
                QStringLiteral("@troll:mock.local"),
                QStringLiteral("!room:mock.local"));
            m_app->moderation()->setCategory(QStringLiteral("spam"));
            m_app->moderation()->submitReportDraft();
            QTRY_COMPARE_WITH_TIMEOUT(
                m_app->moderation()->reportDraft()
                    .value(QStringLiteral("state")).toString(),
                QStringLiteral("sent"), 2000);
        };

        sendUserReport();
        auto *ignore = findVisual(content(),
                                  QStringLiteral("reportIgnoreCheck"));
        QVERIFY2(ignore, "a sent user report has no ignore action");
        QVERIFY(ignore->isVisible());
        QVERIFY2(!ignore->property("checked").toBool(),
                 "the first sent screen pre-ticks the ignore box");
        ignore->setProperty("checked", true);
        QMetaObject::invokeMethod(ignore, "clicked");
        QTRY_VERIFY_WITH_TIMEOUT(m_app->moderation()->isIgnored(user), 2000);
        QCOMPARE(mock->mockIgnoreCallCount, 1);

        auto *done = findVisual(content(), QStringLiteral("reportDoneButton"));
        QVERIFY(done);
        QVERIFY(done->isVisible());
        QMetaObject::invokeMethod(done, "clicked");
        settle();
        QVERIFY(m_app->moderation()->reportDraft().isEmpty());

        m_app->moderation()->unignoreUser(user);
        QTRY_VERIFY_WITH_TIMEOUT(!m_app->moderation()->isIgnored(user), 2000);
        const int ignores = mock->mockIgnoreCallCount;

        sendUserReport();
        ignore = findVisual(content(), QStringLiteral("reportIgnoreCheck"));
        QVERIFY2(ignore, "the second sent report has no ignore action");
        QTRY_VERIFY(ignore->isVisible());
        QVERIFY2(!ignore->property("checked").toBool(),
                 "the second sent screen pre-ticks the ignore box");

        done = findVisual(content(), QStringLiteral("reportDoneButton"));
        QVERIFY(done);
        QMetaObject::invokeMethod(done, "clicked");
        settle();
        QCOMPARE(mock->mockIgnoreCallCount, ignores);
        QVERIFY(!m_app->moderation()->isIgnored(user));
    }

    void theStateReasonIsNamed()
    {
        QVariant value;
        QVERIFY(QMetaObject::invokeMethod(m_dialog, "reasonText",
                                          Q_RETURN_ARG(QVariant, value),
                                          Q_ARG(QVariant,
                                                QStringLiteral("state"))));
        const QString text = value.toString();
        QVERIFY2(!text.isEmpty(), "state rows show no exclusion reason");
        QVERIFY(text != QStringLiteral("removed"));
    }
    void reviewShowsExactRequestFields()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const TimelineEvent event =
            message(roomId, QStringLiteral("$report:mock.local"),
                    mock->currentUserId());
        seed(controller, roomId, {event});

        Scene scene;
        QVERIFY(buildScene(controller, scene, kReportScene));
        openMessageReport(controller, scene, roomId, event.eventId);
        controller.moderation()->setCategory(QStringLiteral("spam"));
        goToStep(scene, 4);

        QObject *reason = child(scene.dialog, "reportReasonText");
        QVERIFY(reason);
        QCOMPARE(reason->property("text").toString(),
                 controller.moderation()->reportDraft()
                     .value(QStringLiteral("previewText")).toString());
        QCOMPARE(reason->property("readOnly").toBool(), true);
        QCOMPARE(reason->property("textFormat").toInt(), int(Qt::PlainText));

        QObject *list = child(scene.dialog, "reportRequestList");
        QVERIFY(list);
        QMap<QString, QString> rows;
        const int count = list->property("count").toInt();
        QVERIFY(count >= 3);
        for (int i = 0; i < count; ++i) {
            QQuickItem *delegate = nullptr;
            QVERIFY(QMetaObject::invokeMethod(
                list, "itemAt", Q_RETURN_ARG(QQuickItem *, delegate),
                Q_ARG(int, i)));
            QVERIFY(delegate);
            QObject *label = child(delegate, "reportRequestLabel");
            QObject *value = child(delegate, "reportRequestValue");
            QVERIFY(label && value);
            rows.insert(label->property("text").toString(),
                        value->property("text").toString());
        }
        QVERIFY2(rows.contains(QStringLiteral("Recipient")),
                 "the review has no Recipient row");
        QVERIFY2(rows.contains(QStringLiteral("Room ID")),
                 "the review has no Room ID row");
        QVERIFY2(rows.contains(QStringLiteral("Event ID")),
                 "the review has no Event ID row");
        QCOMPARE(rows.value(QStringLiteral("Room ID")), roomId);
        QCOMPARE(rows.value(QStringLiteral("Event ID")), event.eventId);
        QVERIFY(rows.value(QStringLiteral("Recipient"))
                    .contains(QStringLiteral("mock.local")));
        QVERIFY2(!child(scene.dialog, "reportPreviewText"),
                 "the reason is shown twice");
    }

    void nothingSentBeforeSend()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const TimelineEvent event =
            message(roomId, QStringLiteral("$unsent:mock.local"),
                    mock->currentUserId());
        seed(controller, roomId, {event});

        Scene scene;
        QVERIFY(buildScene(controller, scene, kReportScene));
        openMessageReport(controller, scene, roomId, event.eventId);
        controller.moderation()->setCategory(QStringLiteral("spam"));

        goToStep(scene, 4);
        QObject *back = child(scene.dialog, "reportBackButton");
        QVERIFY(back);
        QVERIFY(click(back));
        QCOMPARE(scene.dialog->property("step").toInt(), 3);
        QCOMPARE(mock->mockReportCallCount, 0);
        goToStep(scene, 4);
        QCOMPARE(mock->mockReportCallCount, 0);

        QObject *cancel = child(scene.dialog, "reportCancelButton");
        QVERIFY(cancel);
        QVERIFY(click(cancel));
        QObject *discard = child(scene.root, "reportDiscardDialog");
        QVERIFY(discard);
        QTRY_VERIFY(discard->property("visible").toBool());
        QVERIFY(click(child(discard, "reportDiscardButton")));
        QTRY_VERIFY(controller.moderation()->reportDraft().isEmpty());
        QCOMPARE(mock->mockReportCallCount, 0);
    }

    void sendDisabledWhileSending()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const TimelineEvent event =
            message(roomId, QStringLiteral("$sending:mock.local"),
                    mock->currentUserId());
        seed(controller, roomId, {event});

        Scene scene;
        QVERIFY(buildScene(controller, scene, kReportScene));
        openMessageReport(controller, scene, roomId, event.eventId);
        controller.moderation()->setCategory(QStringLiteral("spam"));
        goToStep(scene, 4);

        QObject *send = child(scene.dialog, "reportSendButton");
        QObject *back = child(scene.dialog, "reportBackButton");
        QObject *cancel = child(scene.dialog, "reportCancelButton");
        QObject *busy = child(scene.dialog, "reportBusyIndicator");
        QVERIFY(send && back && cancel && busy);
        QVERIFY(click(send));

        QCOMPARE(controller.moderation()->reportDraft()
                     .value(QStringLiteral("state")).toString(),
                 QStringLiteral("sending"));
        QCOMPARE(mock->mockReportCallCount, 1);
        QCOMPARE(send->property("enabled").toBool(), false);
        QVERIFY(back->property("visible").toBool());
        QCOMPARE(back->property("enabled").toBool(), false);
        QVERIFY(busy->property("visible").toBool());
        QVERIFY(cancel->property("visible").toBool());
        QVERIFY(cancel->property("enabled").toBool());

        QTRY_COMPARE_WITH_TIMEOUT(
            controller.moderation()->reportDraft()
                .value(QStringLiteral("state")).toString(),
            QStringLiteral("sent"), kSignalTimeoutMs);
    }

    void retryShownOnFailureAndKeepsNote()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const TimelineEvent event =
            message(roomId, QStringLiteral("$failed:mock.local"),
                    mock->currentUserId());
        seed(controller, roomId, {event});

        Scene scene;
        QVERIFY(buildScene(controller, scene, kReportScene));
        openMessageReport(controller, scene, roomId, event.eventId);
        controller.moderation()->setCategory(QStringLiteral("spam"));
        goToStep(scene, 3);
        QObject *note = child(scene.dialog, "reportNoteField");
        QVERIFY(note);
        const QString noteText = QStringLiteral("Please look at this");
        note->setProperty("text", noteText);
        QTRY_COMPARE(controller.moderation()->reportDraft()
                         .value(QStringLiteral("note")).toString(),
                     noteText);
        goToStep(scene, 4);

        mock->mockReportFailCategory = QStringLiteral("network");
        QObject *send = child(scene.dialog, "reportSendButton");
        QVERIFY(send);
        QVERIFY(click(send));
        QTRY_COMPARE_WITH_TIMEOUT(
            controller.moderation()->reportDraft()
                .value(QStringLiteral("state")).toString(),
            QStringLiteral("failed"), kSignalTimeoutMs);

        QObject *error = child(scene.dialog, "reportErrorLabel");
        QObject *back = child(scene.dialog, "reportBackButton");
        QVERIFY(error && back);
        QVERIFY(error->property("visible").toBool());
        QVERIFY(!error->property("text").toString().isEmpty());
        QCOMPARE(send->property("text").toString(), QStringLiteral("Retry"));
        QVERIFY(back->property("visible").toBool());
        QVERIFY(back->property("enabled").toBool());
        QCOMPARE(controller.moderation()->reportDraft()
                     .value(QStringLiteral("note")).toString(),
                 noteText);

        QVERIFY(click(back));
        QCOMPARE(scene.dialog->property("step").toInt(), 3);
        QCOMPARE(note->property("text").toString(), noteText);
        goToStep(scene, 4);

        const int calls = mock->mockReportCallCount;
        QVERIFY(click(send));
        QCOMPARE(mock->mockReportCallCount, calls + 1);
        QTRY_COMPARE_WITH_TIMEOUT(
            controller.moderation()->reportDraft()
                .value(QStringLiteral("state")).toString(),
            QStringLiteral("failed"), kSignalTimeoutMs);
        QVERIFY(mock->mockReportReasons.size() >= 2);
        QCOMPARE(mock->mockReportReasons.last(),
                 mock->mockReportReasons.at(mock->mockReportReasons.size() - 2));
    }

    void noIgnoreControlWhileEditing()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const TimelineEvent event =
            message(roomId, QStringLiteral("$policy:mock.local"),
                    mock->currentUserId());
        seed(controller, roomId, {event});

        Scene scene;
        QVERIFY(buildScene(controller, scene, kReportScene));
        openMessageReport(controller, scene, roomId, event.eventId);
        controller.moderation()->setCategory(QStringLiteral("spam"));
        goToStep(scene, 4);

        const auto descendants = scene.dialog->findChildren<QObject *>();
        for (QObject *object : descendants) {
            const QString name = object->property("objectName").toString();
            if (!name.contains(QStringLiteral("ignore"), Qt::CaseInsensitive))
                continue;
            auto *item = qobject_cast<QQuickItem *>(object);
            QVERIFY2(!item || !item->isVisible(),
                     qPrintable(name));
        }
    }

    void encryptedWarningOnlyForEncryptedDraft()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const TimelineEvent plain =
            message(roomId, QStringLiteral("$plain:mock.local"),
                    mock->currentUserId());
        seed(controller, roomId, {plain});

        Scene scene;
        QVERIFY(buildScene(controller, scene, kReportScene));
        openMessageReport(controller, scene, roomId, plain.eventId);
        controller.moderation()->setCategory(QStringLiteral("spam"));
        goToStep(scene, 2);
        QObject *warning = child(scene.dialog, "reportEncryptedWarning");
        QVERIFY(warning);
        QCOMPARE(warning->property("visible").toBool(), false);
        QCOMPARE(controller.moderation()->reportDraft()
                     .value(QStringLiteral("encrypted")).toBool(), false);

        controller.moderation()->cancelReport();
        QTRY_VERIFY(controller.moderation()->reportDraft().isEmpty());
        const TimelineEvent encrypted =
            message(roomId, QStringLiteral("$secret:mock.local"),
                    mock->currentUserId(), true);
        seed(controller, roomId, {encrypted});
        openMessageReport(controller, scene, roomId, encrypted.eventId);
        controller.moderation()->setCategory(QStringLiteral("spam"));
        goToStep(scene, 2);
        QVERIFY(child(scene.dialog, "reportEncryptedWarning"));
        QTRY_VERIFY(child(scene.dialog, "reportEncryptedWarning")
                        ->property("visible").toBool());
        QCOMPARE(controller.moderation()->reportDraft()
                     .value(QStringLiteral("encrypted")).toBool(), true);
    }

    void dirtyEscapeAsksToDiscard()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const TimelineEvent event =
            message(roomId, QStringLiteral("$dirty:mock.local"),
                    mock->currentUserId());
        seed(controller, roomId, {event});

        Scene scene;
        QVERIFY(buildScene(controller, scene, kReportScene));
        openMessageReport(controller, scene, roomId, event.eventId);
        controller.moderation()->setCategory(QStringLiteral("spam"));
        QTRY_VERIFY(scene.dialog->property("dirty").toBool());
        focusDialogContent(scene);

        QTest::keyClick(scene.window, Qt::Key_Escape);
        QObject *discard = child(scene.root, "reportDiscardDialog");
        QVERIFY(discard);
        QTRY_VERIFY(discard->property("visible").toBool());
        QVERIFY(scene.dialog->property("visible").toBool());
        QVERIFY(!controller.moderation()->reportDraft().isEmpty());
    }

    void cleanEscapeCloses()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const TimelineEvent event =
            message(roomId, QStringLiteral("$clean:mock.local"),
                    mock->currentUserId());
        seed(controller, roomId, {event});

        Scene scene;
        QVERIFY(buildScene(controller, scene, kReportScene));
        openMessageReport(controller, scene, roomId, event.eventId);
        QCOMPARE(scene.dialog->property("dirty").toBool(), false);
        focusDialogContent(scene);

        QTest::keyClick(scene.window, Qt::Key_Escape);
        QTRY_VERIFY(!scene.dialog->property("visible").toBool());
        QTRY_VERIFY(controller.moderation()->reportDraft().isEmpty());
    }

    void roomAndUserEntriesHiddenWhenUnsupported()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);

        Scene scene;
        QVERIFY(buildScene(controller, scene, kEntryScene, 900, 800));
        auto *profile = scene.root->findChild<QObject *>(
            QStringLiteral("profileUnderTest"));
        auto *invite = scene.root->findChild<QObject *>(
            QStringLiteral("inviteUnderTest"));
        QVERIFY(profile && invite);

        QVariantMap member{
            { QStringLiteral("userId"), QStringLiteral("@stranger:mock.local") },
            { QStringLiteral("displayName"), QStringLiteral("Stranger") },
            { QStringLiteral("roomScoped"), false },
        };
        QVERIFY(QMetaObject::invokeMethod(profile, "openFor",
                                          Q_ARG(QVariant, member),
                                          Q_ARG(QVariant, QVariant())));
        QTRY_VERIFY(profile->property("opened").toBool());
        QObject *overflow = child(profile, "profileOverflowButton");
        QVERIFY(overflow);
        QVERIFY(click(overflow));
        QObject *reportUser = child(profile, "profileReportUserButton");
        QVERIFY(reportUser);
        QTRY_VERIFY(reportUser->property("visible").toBool());

        QObject *reportRoom = child(invite, "invitePreviewReportRoom");
        QVERIFY2(reportRoom, "the invite card has no room report action");
        QVERIFY(reportRoom->property("visible").toBool());
        QVERIFY(click(reportRoom));
        QCOMPARE(controller.moderation()->reportDraft()
                     .value(QStringLiteral("kind")).toString(),
                 QStringLiteral("room"));
        controller.moderation()->cancelReport();

        mock->mockUserReportSupported = false;
        mock->mockRoomReportSupported = false;
        mock->mockEmitReportSupportChanged();
        QTRY_VERIFY(!reportUser->property("visible").toBool());
        QTRY_VERIFY(!reportRoom->property("visible").toBool());

        mock->mockUserReportSupported = true;
        mock->mockRoomReportSupported = true;
        mock->mockEmitReportSupportChanged();
        QTRY_VERIFY(reportUser->property("visible").toBool());
        QTRY_VERIFY(reportRoom->property("visible").toBool());
    }

    void shortWindowScrollsTheBodyAndKeepsTheFooterInside()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        QList<TimelineEvent> events;
        for (int i = 0; i < 11; ++i)
            events.append(message(roomId,
                                  QStringLiteral("$full%1:mock.local").arg(i),
                                  mock->currentUserId()));
        seed(controller, roomId, events);
        const QString reported = events.at(5).eventId;

        Scene scene;
        QVERIFY(buildScene(controller, scene, kReportScene, 340, 420));
        openMessageReport(controller, scene, roomId, reported);
        controller.moderation()->setCategory(QStringLiteral("spam"));
        controller.moderation()->setIncludeText(true);
        QStringList extras;
        for (const TimelineEvent &event : events) {
            if (event.eventId != reported && extras.size() < 4)
                extras.append(event.eventId);
        }
        controller.moderation()->setEvidence(extras);
        controller.moderation()->setNote(QString(900, QLatin1Char('x')));
        goToStep(scene, 4);
        QVERIFY(scene.root->setProperty("themeScale", 1.7));
        QTest::qWait(100);

        QObject *scroll = child(scene.dialog, "reportBodyScroll");
        QVERIFY(scene.dialog->property("height").toReal() <= 420 - 48 + 1);
        QVERIFY(scroll);
        auto *flick = scroll->property("contentItem").value<QQuickItem *>();
        QVERIFY(flick);
        QTRY_VERIFY_WITH_TIMEOUT(
            flick->property("contentHeight").toReal() > flick->height() + 10,
            kSignalTimeoutMs);

        auto *content = scene.dialog->property("contentItem")
                            .value<QQuickItem *>();
        QVERIFY(content);
        const QStringList names{ QStringLiteral("reportCancelButton"),
                                 QStringLiteral("reportBackButton"),
                                 QStringLiteral("reportSendButton") };
        for (const QString &name : names) {
            auto *button = qobject_cast<QQuickItem *>(
                child(scene.dialog, name.toUtf8().constData()));
            QVERIFY2(button, qPrintable(name));
            QVERIFY2(button->isVisible(), qPrintable(name));
            const QRectF box = button->mapRectToItem(
                content, QRectF(0, 0, button->width(), button->height()));
            QVERIFY2(box.left() >= -1 && box.top() >= -1
                         && box.right() <= content->width() + 1
                         && box.bottom() <= content->height() + 1,
                     qPrintable(QStringLiteral("%1 leaves the dialog: %2,%3 %4x%5 in %6x%7")
                                    .arg(name).arg(box.x()).arg(box.y())
                                    .arg(box.width()).arg(box.height())
                                    .arg(content->width()).arg(content->height())));
        }

        auto *cancel = qobject_cast<QQuickItem *>(
            child(scene.dialog, "reportCancelButton"));
        auto *back = qobject_cast<QQuickItem *>(
            child(scene.dialog, "reportBackButton"));
        QVERIFY(cancel && back);
        cancel->forceActiveFocus(Qt::TabFocusReason);
        QVERIFY(cancel->hasActiveFocus());
        QTest::keyClick(scene.window, Qt::Key_Tab);
        QTRY_VERIFY(back->hasActiveFocus());
        QTest::keyClick(scene.window, Qt::Key_Return);
        QCOMPARE(scene.dialog->property("step").toInt(), 3);
    }

    void failedAttemptDiscardPromptDoesNotPromiseNondelivery()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const TimelineEvent event =
            message(roomId, QStringLiteral("$failedprompt:mock.local"),
                    mock->currentUserId());
        seed(controller, roomId, {event});

        Scene scene;
        QVERIFY(buildScene(controller, scene, kReportScene));
        openMessageReport(controller, scene, roomId, event.eventId);
        controller.moderation()->setCategory(QStringLiteral("spam"));
        goToStep(scene, 4);

        mock->mockReportFailCategory = QStringLiteral("network");
        QObject *send = child(scene.dialog, "reportSendButton");
        QVERIFY(send);
        QVERIFY(click(send));
        QTRY_COMPARE_WITH_TIMEOUT(
            controller.moderation()->reportDraft()
                .value(QStringLiteral("state")).toString(),
            QStringLiteral("failed"), kSignalTimeoutMs);

        QObject *cancel = child(scene.dialog, "reportCancelButton");
        QVERIFY(cancel);
        QVERIFY(click(cancel));
        QObject *discard = child(scene.root, "reportDiscardDialog");
        QVERIFY(discard);
        QTRY_VERIFY(discard->property("visible").toBool());
        auto *message = child(discard, "reportDiscardMessage");
        QVERIFY(message);
        const QString text = message->property("text").toString();
        QVERIFY2(!text.contains(QStringLiteral("Nothing has been sent"),
                                Qt::CaseInsensitive),
                 qPrintable(text));
        QVERIFY2(text.contains(QStringLiteral("may still have received"),
                               Qt::CaseInsensitive),
                 qPrintable(text));
        for (QObject *object : discard->findChildren<QObject *>()) {
            const QVariant value = object->property("text");
            if (value.isValid())
                QVERIFY2(!value.toString().contains(
                             QStringLiteral("Nothing has been sent"),
                             Qt::CaseInsensitive),
                         qPrintable(value.toString()));
        }
    }

    void narrowWidthStacksButtons()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString roomId = firstRoomId(controller);
        QVERIFY(!roomId.isEmpty());
        const TimelineEvent event =
            message(roomId, QStringLiteral("$narrow:mock.local"),
                    mock->currentUserId());
        seed(controller, roomId, {event});

        Scene scene;
        QVERIFY(buildScene(controller, scene, kReportScene, 340, 900));
        openMessageReport(controller, scene, roomId, event.eventId);
        controller.moderation()->setCategory(QStringLiteral("spam"));
        goToStep(scene, 4);

        QObject *grid = child(scene.dialog, "reportActionGrid");
        QVERIFY(grid);
        QTRY_VERIFY(grid->property("stacked").toBool());
        QCOMPARE(grid->property("columns").toInt(), 1);

        auto *content = scene.dialog->property("contentItem")
                            .value<QQuickItem *>();
        QVERIFY(content);
        QTRY_VERIFY(content->width() > 0);
        const QStringList names{ QStringLiteral("reportCancelButton"),
                                 QStringLiteral("reportBackButton"),
                                 QStringLiteral("reportSendButton") };
        qreal columnX = -1;
        for (const QString &name : names) {
            auto *button = qobject_cast<QQuickItem *>(
                child(scene.dialog, name.toUtf8().constData()));
            QVERIFY2(button, qPrintable(name));
            QVERIFY(button->isVisible());
            const QPointF topLeft = button->mapToItem(content, QPointF(0, 0));
            QVERIFY2(topLeft.x() >= -1, qPrintable(name));
            QVERIFY2(topLeft.y() >= -1, qPrintable(name));
            QVERIFY2(topLeft.x() + button->width() <= content->width() + 1,
                     qPrintable(name));
            if (columnX < 0)
                columnX = topLeft.x();
            else
                QVERIFY2(qAbs(topLeft.x() - columnX) <= 1,
                         qPrintable(name));
            QVERIFY2(button->width() > content->width() / 2,
                     qPrintable(name));
        }
    }
};

QTEST_MAIN(ReportDialogQmlTest)
#include "ReportDialogQmlTest.moc"
