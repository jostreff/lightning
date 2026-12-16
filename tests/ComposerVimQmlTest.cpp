#include <QtTest/QtTest>

#include <QGuiApplication>
#include <QKeyEvent>
#include <QCoreApplication>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QScopeGuard>

#include "app/AppController.h"
#include "app/ShortcutRegistry.h"
#include "app/SettingsManager.h"
#include "matrix/MockMatrixClient.h"
#include "models/MessageComposer.h"
#include "models/VimKeymap.h"

namespace {

const char *kScene = R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 900
    height: 420
    visible: true
    MessageComposerBar {
        objectName: "composerBar"
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
    }
}
)QML";

const QString kRoom = QStringLiteral("!general:mock.local");

} // namespace

class ComposerVimQmlTest : public QObject
{
    Q_OBJECT

    AppController *m_controller = nullptr;
    QQmlEngine *m_engine = nullptr;
    QObject *m_root = nullptr;
    QQuickWindow *m_window = nullptr;
    QStringList m_warnings;
    QStringList m_actions;

    QQuickItem *item(const char *name) const
    {
        return m_root->findChild<QQuickItem *>(QLatin1String(name));
    }
    QQuickItem *input() const { return item("composerInput"); }
    VimKeymap *vim() const { return m_controller->composer()->vim(); }
    QString text() const { return input()->property("text").toString(); }
    int cursor() const { return input()->property("cursorPosition").toInt(); }

    void type(const QString &keys)
    {
        for (const QChar c : keys) {
            if (c == u'$')
                QTest::keyClick(m_window, Qt::Key_Dollar, Qt::ShiftModifier);
            else if (c.isUpper())
                QTest::keyClick(m_window, c.toLatin1(), Qt::ShiftModifier);
            else
                QTest::keyClick(m_window, c.toLatin1());
        }
    }

    void focusFresh(const QString &content = QString())
    {
        m_controller->setCurrentRoomId(kRoom);
        vim()->enterInsert();
        m_controller->composer()->cancelReplyOrEdit();
        input()->setProperty("text", content);
        input()->setProperty("cursorPosition", content.size());
        QMetaObject::invokeMethod(input(), "forceActiveFocus");
        QTRY_VERIFY(input()->hasActiveFocus());
    }

public Q_SLOTS:
    void noteAction(const QString &id) { m_actions << id; }

private Q_SLOTS:
    void initTestCase()
    {
        m_controller = new AppController(AppController::MockBackend);
        m_controller->settings()->setVimComposer(false);
        m_engine = new QQmlEngine(this);
        connect(m_engine, &QQmlEngine::warnings, this,
                [this](const QList<QQmlError> &warnings) {
                    for (const auto &w : warnings)
                        m_warnings.append(w.toString());
                });
        m_engine->rootContext()->setContextProperty(QStringLiteral("app"),
                                                    m_controller);
        QQmlComponent component(m_engine);
        component.setData(QByteArray(kScene), QUrl(QStringLiteral("vimscene.qml")));
        m_root = component.create();
        QVERIFY2(m_root, qPrintable(component.errorString()));
        m_window = qobject_cast<QQuickWindow *>(m_root);
        QVERIFY(m_window);
        QVERIFY(QTest::qWaitForWindowExposed(m_window));
        QVERIFY(input());
    }

    void cleanup()
    {
        m_controller->settings()->setVimComposer(false);
        m_controller->settings()->setVimShowModeBadge(true);
        m_controller->settings()->setComposerMode(QStringLiteral("markdown"));
        m_controller->shortcuts()->resetAll();
    }

    void cleanupTestCase()
    {
        m_controller->settings()->setVimComposer(false);
        m_controller->settings()->setVimShowModeBadge(true);
        m_controller->settings()->setComposerMode(QStringLiteral("markdown"));
        m_controller->shortcuts()->resetAll();
        delete m_root;
        delete m_controller;
    }

    void offByDefaultEscapeKeepsTyping()
    {
        QVERIFY(!m_controller->settings()->vimComposer());
        focusFresh();
        auto *badge = item("composerVimMode");
        QVERIFY(badge);
        QVERIFY(!badge->isVisible());
        type(QStringLiteral("ab"));
        QTest::keyClick(m_window, Qt::Key_Escape);
        QVERIFY(!vim()->normal());
        type(QStringLiteral("x"));
        QCOMPARE(text(), QStringLiteral("abx"));
    }

    void escapeTogglesModesAndNormalDoesNotType()
    {
        m_controller->settings()->setVimComposer(true);
        focusFresh();
        auto *badge = item("composerVimMode");
        auto *label = item("composerVimModeLabel");
        QVERIFY(badge && label);
        QTRY_VERIFY(badge->isVisible());
        QCOMPARE(label->property("text").toString(), QStringLiteral("INSERT"));
        QVERIFY(input()->inputMethodQuery(Qt::ImEnabled).toBool());

        type(QStringLiteral("hello world"));
        QCOMPARE(text(), QStringLiteral("hello world"));
        QTest::keyClick(m_window, Qt::Key_Escape);
        QVERIFY(vim()->normal());
        QCOMPARE(label->property("text").toString(), QStringLiteral("NORMAL"));
        QCOMPARE(cursor(), 10);
        QVERIFY(input()->property("readOnly").toBool());
        QVERIFY(!input()->inputMethodQuery(Qt::ImEnabled).toBool());

        type(QStringLiteral("qzZQ;,."));
        QTest::keyClick(m_window, Qt::Key_Slash);
        QCOMPARE(text(), QStringLiteral("hello world"));
        QVERIFY(vim()->normal());

        type(QStringLiteral("2"));
        QCOMPARE(label->property("text").toString(), QStringLiteral("NORMAL 2"));
        type(QStringLiteral("b"));
        QCOMPARE(cursor(), 0);
        type(QStringLiteral("dw"));
        QCOMPARE(text(), QStringLiteral("world"));
        type(QStringLiteral("$x"));
        QCOMPARE(text(), QStringLiteral("worl"));
        QCOMPARE(cursor(), 3);

        type(QStringLiteral("u"));
        QCOMPARE(text(), QStringLiteral("world"));
        type(QStringLiteral("u"));
        QCOMPARE(text(), QStringLiteral("hello world"));
        QTest::keyClick(m_window, Qt::Key_R, Qt::ControlModifier);
        QCOMPARE(text(), QStringLiteral("world"));
        QVERIFY(vim()->normal());

        type(QStringLiteral("A"));
        QVERIFY(!vim()->normal());
        QCOMPARE(label->property("text").toString(), QStringLiteral("INSERT"));
        QVERIFY(input()->inputMethodQuery(Qt::ImEnabled).toBool());
        type(QStringLiteral("!"));
        QCOMPARE(text(), QStringLiteral("world!"));

        QTest::keyClick(m_window, Qt::Key_Escape);
        type(QStringLiteral("0yyp"));
        QCOMPARE(text(), QStringLiteral("world!\nworld!"));
        type(QStringLiteral("ggOtop"));
        QCOMPARE(text(), QStringLiteral("top\nworld!\nworld!"));
        QTest::keyClick(m_window, Qt::Key_Escape);
        type(QStringLiteral("jdd"));
        QCOMPARE(text(), QStringLiteral("top\nworld!"));
        type(QStringLiteral("ggcwnew"));
        QCOMPARE(text(), QStringLiteral("new\nworld!"));
        QVERIFY(m_warnings.isEmpty());
    }

    void enterInNormalModeSends()
    {
        m_controller->settings()->setVimComposer(true);
        focusFresh();
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        type(QStringLiteral("ship it"));
        QTest::keyClick(m_window, Qt::Key_Escape);
        QVERIFY(vim()->normal());
        QTest::keyClick(m_window, Qt::Key_Return);
        QTRY_COMPARE(mock->lastSentBodyForTest(), QStringLiteral("ship it"));
        QTRY_COMPARE(text(), QString());
        QVERIFY(!vim()->normal());
        QVERIFY(input()->hasActiveFocus());
    }

    void shiftKAndJInNormalModeMoveTheMessageSelection()
    {
        m_controller->settings()->setVimComposer(true);
        focusFresh(QStringLiteral("one\ntwo"));
        QObject *bar = m_root->findChild<QObject *>(QStringLiteral("composerBar"));
        QVERIFY(bar);
        QObject::connect(bar, SIGNAL(timelineKeyRequested(QString)), this,
                         SLOT(noteAction(QString)));
        m_actions.clear();

        QTest::keyClick(m_window, Qt::Key_Escape);
        QVERIFY(vim()->normal());
        const int caret = cursor();
        QTest::keyClick(m_window, Qt::Key_K, Qt::ShiftModifier);
        QTest::keyClick(m_window, Qt::Key_J, Qt::ShiftModifier);
        QCOMPARE(m_actions, (QStringList{ QStringLiteral("timeline.olderMessage"),
                                          QStringLiteral("timeline.newerMessage") }));
        QVERIFY(vim()->normal());
        QCOMPARE(text(), QStringLiteral("one\ntwo"));
        QCOMPARE(cursor(), caret);
        QVERIFY(input()->hasActiveFocus());

        m_actions.clear();
        QTest::keyClick(m_window, Qt::Key_K);
        QTest::keyClick(m_window, Qt::Key_J);
        QVERIFY(m_actions.isEmpty());
        QTest::keyClick(m_window, Qt::Key_I);
        QTest::keyClick(m_window, Qt::Key_K, Qt::ShiftModifier);
        QVERIFY(m_actions.isEmpty());
    }

    void cyrillicPhysicalKeysRunVimCommandsInNormalMode()
    {
        m_controller->settings()->setVimComposer(true);
        auto *registry = m_controller->shortcuts();
        registry->setKeyboardPlatformForTesting(ShortcutRegistry::KeyboardPlatform::Xkb);
        QCoreApplication::instance()->installEventFilter(registry);
        focusFresh(QStringLiteral("123"));
        QTest::keyClick(m_window, Qt::Key_Escape);
        QVERIFY(vim()->normal());
        QCOMPARE(cursor(), 2);
        const auto sendRu = [this](int key, quint32 scan) {
            const QString text = QChar(ushort(key));
            QKeyEvent override(QEvent::ShortcutOverride, key, Qt::NoModifier, scan,
                               quint32(key), 0, text);
            QCoreApplication::sendEvent(m_window, &override);
            QKeyEvent press(QEvent::KeyPress, key, Qt::NoModifier, scan, quint32(key), 0, text);
            QCoreApplication::sendEvent(m_window, &press);
        };
        sendRu(0x0440, 43);
        QCOMPARE(cursor(), 1);
        sendRu(0x0447, 53);
        QCOMPARE(text(), QStringLiteral("13"));
        QVERIFY(vim()->normal());
    }

    void escapeEntersNormalBeforeCancellingAReply()
    {
        m_controller->settings()->setVimComposer(true);
        focusFresh(QStringLiteral("draft"));
        MessageComposer *composer = m_controller->composer();
        composer->beginReply(QStringLiteral("$event:mock.local"),
                             QStringLiteral("@alice:mock.local"),
                             QStringLiteral("hi"));
        QVERIFY(composer->isReplying());
        QTest::keyClick(m_window, Qt::Key_Escape);
        QVERIFY(vim()->normal());
        QVERIFY(composer->isReplying());
        QCOMPARE(text(), QStringLiteral("draft"));
        QTest::keyClick(m_window, Qt::Key_Escape);
        QVERIFY(!composer->isReplying());
        QVERIFY(vim()->normal());
        QCOMPARE(text(), QStringLiteral("draft"));

        composer->beginReply(QStringLiteral("$event:mock.local"),
                             QStringLiteral("@alice:mock.local"),
                             QStringLiteral("hi"));
        type(QStringLiteral("2d"));
        QTest::keyClick(m_window, Qt::Key_Escape);
        QVERIFY(vim()->pending().isEmpty());
        QVERIFY(composer->isReplying());
        QTest::keyClick(m_window, Qt::Key_Escape);
        QVERIFY(!composer->isReplying());
        QVERIFY(vim()->normal());
        QCOMPARE(text(), QStringLiteral("draft"));
    }

    void escapeEntersNormalBeforeCancellingAnEdit()
    {
        m_controller->settings()->setVimComposer(true);
        focusFresh(QStringLiteral("draft"));
        MessageComposer *composer = m_controller->composer();
        composer->beginEdit(QStringLiteral("$event:mock.local"),
                            QStringLiteral("original body"));
        QVERIFY(composer->isEditing());
        QTest::keyClick(m_window, Qt::Key_Escape);
        QVERIFY(vim()->normal());
        QVERIFY(composer->isEditing());
        QTest::keyClick(m_window, Qt::Key_Escape);
        QVERIFY(!composer->isEditing());
        QVERIFY(vim()->normal());
    }

    void withVimOffEscapeCancelsAnEditAtOnce()
    {
        QVERIFY(!m_controller->settings()->vimComposer());
        focusFresh(QStringLiteral("draft"));
        MessageComposer *composer = m_controller->composer();
        composer->beginEdit(QStringLiteral("$event:mock.local"),
                            QStringLiteral("original body"));
        QVERIFY(composer->isEditing());
        QTest::keyClick(m_window, Qt::Key_Escape);
        QVERIFY(!composer->isEditing());
        QVERIFY(!vim()->normal());
    }

    void completionPopupsStayClosedInNormalMode()
    {
        m_controller->settings()->setVimComposer(true);
        focusFresh();
        QObject *popup = m_root->findChild<QObject *>(QStringLiteral("mentionPopup"));
        QVERIFY(popup);
        type(QStringLiteral("@roo"));
        QTRY_VERIFY(popup->property("visible").toBool());
        QTest::keyClick(m_window, Qt::Key_Escape);
        QTRY_VERIFY(!popup->property("visible").toBool());
        QVERIFY(!vim()->normal());
        QTest::keyClick(m_window, Qt::Key_Escape);
        QVERIFY(vim()->normal());
        type(QStringLiteral("h"));
        QTest::qWait(50);
        QVERIFY(!popup->property("visible").toBool());
        type(QStringLiteral("A"));
        QVERIFY(!vim()->normal());
        type(QStringLiteral("m"));
        QTRY_VERIFY(popup->property("visible").toBool());
        QTest::keyClick(m_window, Qt::Key_Escape);
    }

    void normalModeEntryKeyIsRebindable()
    {
        m_controller->settings()->setVimComposer(true);
        QCOMPARE(m_controller->shortcuts()->setBinding(
                     QStringLiteral("composer.vimInsertEscape"),
                     QStringLiteral("Ctrl+[")), QString());
        focusFresh();
        QTest::keyClick(m_window, Qt::Key_Escape);
        QVERIFY(!vim()->normal());
        QTest::keyClick(m_window, Qt::Key_BracketLeft, Qt::ControlModifier);
        QVERIFY(vim()->normal());
    }

    void twoKeyEntrySequenceHonoursTheTimeout()
    {
        m_controller->settings()->setVimComposer(true);
        QCOMPARE(m_controller->shortcuts()->setBinding(
                     QStringLiteral("composer.vimInsertEscape"),
                     QStringLiteral("J, K")), QString());
        focusFresh();
        QTest::keyClick(m_window, Qt::Key_J);
        QTest::qWait(700);
        QTest::keyClick(m_window, Qt::Key_K);
        QVERIFY(!vim()->normal());
        QCOMPARE(text(), QStringLiteral("jk"));

        focusFresh(QStringLiteral("ab"));
        QTest::keyClick(m_window, Qt::Key_J);
        QTest::keyClick(m_window, Qt::Key_K);
        QVERIFY(vim()->normal());
        QCOMPARE(text(), QStringLiteral("ab"));
    }

    void hiddenBadgeMarksTheCursorByMode()
    {
        m_controller->settings()->setVimComposer(true);
        m_controller->settings()->setVimShowModeBadge(false);
        focusFresh();
        auto *badge = item("composerVimMode");
        auto *idle = item("composerIdleCaret");
        QVERIFY(badge && idle);
        QVERIFY(!badge->isVisible());
        QCOMPARE(idle->property("block").toBool(), false);
        QCOMPARE(idle->property("accent").toBool(), false);

        QTest::keyClick(m_window, Qt::Key_Escape);
        QVERIFY(vim()->normal());
        QVERIFY(!badge->isVisible());
        QCOMPARE(idle->property("block").toBool(), true);
        QCOMPARE(idle->property("accent").toBool(), true);

        type(QStringLiteral("i"));
        QVERIFY(!vim()->normal());
        QCOMPARE(idle->property("block").toBool(), false);
        QCOMPARE(idle->property("accent").toBool(), false);
    }

    void twoKeyEntrySequenceAbortsWhenTheCaretMoved()
    {
        m_controller->settings()->setVimComposer(true);
        QCOMPARE(m_controller->shortcuts()->setBinding(
                     QStringLiteral("composer.vimInsertEscape"),
                     QStringLiteral("J, K")), QString());
        focusFresh(QStringLiteral("ab"));
        QTest::keyClick(m_window, Qt::Key_J);
        QCOMPARE(text(), QStringLiteral("abj"));
        input()->setProperty("cursorPosition", 0);
        QTest::keyClick(m_window, Qt::Key_K);
        QVERIFY(!vim()->normal());
        QVERIFY(text().contains(QStringLiteral("ab")));
        QCOMPARE(text(), QStringLiteral("kabj"));
    }

    void identicalChordsCompleteTheEntrySequence()
    {
        m_controller->settings()->setVimComposer(true);
        QCOMPARE(m_controller->shortcuts()->setBinding(
                     QStringLiteral("composer.vimInsertEscape"),
                     QStringLiteral("J, J")), QString());
        focusFresh(QStringLiteral("ab"));
        QTest::keyClick(m_window, Qt::Key_J);
        QTest::keyClick(m_window, Qt::Key_J);
        QVERIFY(vim()->normal());
        QCOMPARE(text(), QStringLiteral("ab"));
    }

    void normalModeEscapeIsRebindable_data()
    {
        QTest::addColumn<QString>("mode");
        QTest::newRow("markdown") << QStringLiteral("markdown");
        QTest::newRow("rich") << QStringLiteral("rich");
    }

    void normalModeEscapeIsRebindable()
    {
        QFETCH(QString, mode);
        m_controller->settings()->setVimComposer(true);
        m_controller->settings()->setComposerMode(mode);
        QCOMPARE(m_controller->shortcuts()->setBinding(
                     QStringLiteral("composer.vimNormalEscape"),
                     QStringLiteral("Ctrl+]")), QString());
        m_controller->setCurrentRoomId(kRoom);
        vim()->enterInsert();
        m_controller->composer()->cancelReplyOrEdit();
        auto *editor = item(mode == QStringLiteral("rich")
                                ? "composerRichInput" : "composerInput");
        QVERIFY(editor);
        editor->forceActiveFocus();
        QTRY_VERIFY(editor->hasActiveFocus());
        QTest::keyClick(m_window, Qt::Key_Escape);
        QVERIFY(vim()->normal());

        m_controller->composer()->beginReply(QStringLiteral("$event:mock.local"),
                                             QStringLiteral("@alice:mock.local"),
                                             QStringLiteral("hi"));
        QVERIFY(m_controller->composer()->isReplying());
        QTest::keyClick(m_window, Qt::Key_BracketRight, Qt::ControlModifier);
        QVERIFY(!m_controller->composer()->isReplying());
        QVERIFY(vim()->normal());

        m_controller->composer()->beginEdit(QStringLiteral("$event:mock.local"),
                                            QStringLiteral("original body"));
        QVERIFY(m_controller->composer()->isEditing());
        QTest::keyClick(m_window, Qt::Key_BracketRight, Qt::ControlModifier);
        QVERIFY(!m_controller->composer()->isEditing());
        QVERIFY(vim()->normal());
    }

    void vimEntrySecondChordIsClaimedOnlyWhileArmed()
    {
        m_controller->settings()->setVimComposer(true);
        QCOMPARE(m_controller->shortcuts()->setBinding(
                     QStringLiteral("composer.vimInsertEscape"),
                     QStringLiteral("J, Ctrl+K")), QString());
        focusFresh(QStringLiteral("ab"));
        QKeyEvent unarmed(QEvent::ShortcutOverride, Qt::Key_K,
                          Qt::ControlModifier);
        QCoreApplication::sendEvent(m_window, &unarmed);
        QVERIFY(!unarmed.isAccepted());

        QTest::keyClick(m_window, Qt::Key_J);
        QVERIFY(!vim()->normal());
        QKeyEvent armed(QEvent::ShortcutOverride, Qt::Key_K,
                        Qt::ControlModifier);
        QCoreApplication::sendEvent(m_window, &armed);
        QVERIFY(armed.isAccepted());

        QTest::keyClick(m_window, Qt::Key_K, Qt::ControlModifier);
        QVERIFY(vim()->normal());
        QCOMPARE(text(), QStringLiteral("ab"));
    }

    void disablingTheSettingReturnsToInsert()
    {
        m_controller->settings()->setVimComposer(true);
        focusFresh(QStringLiteral("abc"));
        QTest::keyClick(m_window, Qt::Key_Escape);
        QVERIFY(vim()->normal());
        m_controller->settings()->setVimComposer(false);
        QVERIFY(!vim()->normal());
        QVERIFY(!input()->property("readOnly").toBool());
        type(QStringLiteral("d"));
        QVERIFY(text().contains(u'd'));
    }
};

QTEST_MAIN(ComposerVimQmlTest)
#include "ComposerVimQmlTest.moc"
