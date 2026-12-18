
#include <QtTest/QtTest>

#include <cmath>

#include <QClipboard>
#include <QElapsedTimer>
#include <QGuiApplication>
#include <QMimeData>
#include <QStyleHints>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QScopeGuard>
#include <QSignalSpy>

#include "app/AppController.h"
#include "app/SettingsManager.h"
#include "auth/AuthManager.h"
#include "matrix/MockMatrixClient.h"
#include "media/MediaBridge.h"
#include "models/TimelineModel.h"

#include "PngFixture.h"

namespace {

const char *kScene = R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    id: win
    width: 900
    height: 700
    visible: true
    color: AppTheme.background

    ImageViewerOverlay { id: viewer }

    // The three call shapes the production hosts use, verbatim:
    // TimelinePane's delegate/thread entry point, and the Media tab's.
    function openFor(mediaKey, httpUrl) { viewer.openFor(mediaKey, httpUrl) }
    function openAt(list, index) { viewer.openAt(list, index) }
    function showAt(index) { viewer.showAt(index) }

    function isOpen() { return viewer.opened }
    // The Flickable the wheel handlers pan. Reached by objectName so the
    // case reads the REAL viewport rather than a number the scene keeps.
    function flickOf() {
        return viewer.contentItem
            ? findFlick(viewer.contentItem) : null
    }
    function findFlick(item) {
        if (!item)
            return null
        if (item.objectName === "imageViewerFlick")
            return item
        for (var i = 0; i < item.children.length; ++i) {
            var hit = findFlick(item.children[i])
            if (hit)
                return hit
        }
        return null
    }
    function contentX() { var f = flickOf(); return f ? f.contentX : -1 }
    function contentY() { var f = flickOf(); return f ? f.contentY : -1 }
    function pannable() { var f = flickOf(); return f ? f.interactive : false }
    // A Flickable's own wheel handling is ANIMATED, so a sample taken right
    // after a notch reads a position that is still travelling.
    function settled() {
        var f = flickOf()
        return f ? (!f.moving && !f.flicking && !f.dragging) : false
    }
    function zoomNow() { return viewer.zoom }
    function setZoom(z) { viewer.zoom = z }
    function fitView() { viewer.fitView() }
    function maxZoom() { return viewer.maxZoom }
    // The picture point, in fit-scale units, under a window position.
    function imagePointAt(sx, sy) {
        var f = flickOf()
        var p = f.mapFromItem(null, sx, sy)
        var offX = Math.max(0, (f.width - viewer.baseWidth * viewer.zoom) / 2)
        var offY = Math.max(0, (f.height - viewer.baseHeight * viewer.zoom) / 2)
        return Qt.point((f.contentX + p.x - offX) / viewer.zoom,
                        (f.contentY + p.y - offY) / viewer.zoom)
    }
    // The production entry point the Image's onStatusChanged uses.
    function fitTo(w, h) { viewer.fitImage(w, h); viewer.zoom = 4.0 }
    // Park the viewport in the MIDDLE of its range, so a move in either
    // direction is observable and the case does not depend on wherever the
    // previous one happened to leave it.
    function contentW() { var f = flickOf(); return f ? f.contentWidth : -1 }
    function contentH() { var f = flickOf(); return f ? f.contentHeight : -1 }
    function centreContent() {
        var f = flickOf()
        if (!f) return false
        f.contentX = Math.max(0, (f.contentWidth - f.width) / 2)
        f.contentY = Math.max(0, (f.contentHeight - f.height) / 2)
        return f.contentX > 1 && f.contentY > 1
    }
    function entryCount() { return viewer.entries.length }
    function totalEntries() { return viewer.totalEntries }
    function windowed() { return viewer.windowed }
    function currentOrdinal() { return viewer.currentOrdinal }
    function showingPlaceholder() { return viewer.showingPlaceholder }
    function subtitle() {
        var label = findNamed(viewer.contentItem, "viewerSubtitle")
        return label ? label.text : ""
    }
    function findNamed(item, name) {
        if (!item)
            return null
        if (item.objectName === name)
            return item
        for (var i = 0; i < item.children.length; ++i) {
            var hit = findNamed(item.children[i], name)
            if (hit)
                return hit
        }
        return null
    }
    function currentKey() {
        return viewer.current ? (viewer.current.mediaKey || "") : ""
    }
    function close() { viewer.close() }
    function resizeTo(w, h) { win.width = w; win.height = h }
    function currentIndex() { return viewer.currentIndex }
    // The right-click menu is a child of the overlay, found by objectName.
    // A Popup's default property is contentData, not data.
    function menuObject() {
        for (var i = 0; i < viewer.contentData.length; ++i) {
            var d = viewer.contentData[i]
            if (d && d.objectName === "imageViewerContextMenu")
                return d
        }
        return null
    }
    function menuOpened() {
        var m = menuObject()
        return m ? m.opened : false
    }
    function menuFound() { return menuObject() !== null }
    function closeMenu() {
        var m = menuObject()
        if (m)
            m.close()
    }
    function backgroundIsBlack() {
        return !!viewer.background
            && Qt.colorEqual(viewer.background.color, "#000000")
    }
    function noticeText() {
        var label = findNamed(viewer.contentItem, "imageViewerSaveNotice")
        return label ? label.text : ""
    }
}
)QML";

QVariantMap historyEntry(const QString &key)
{
    return QVariantMap{
        { QStringLiteral("row"), 0 },
        { QStringLiteral("eventId"), key },
        { QStringLiteral("roomId"), QStringLiteral("!general:mock.local") },
        { QStringLiteral("mediaKey"), key },
        { QStringLiteral("filename"), key + QStringLiteral(".png") },
        { QStringLiteral("sender"), QStringLiteral("@alice:mock.local") },
        { QStringLiteral("timestamp"), QDateTime::currentDateTimeUtc() },
        { QStringLiteral("mime"), QStringLiteral("image/png") },
        { QStringLiteral("httpUrl"), QUrl{} },
        { QStringLiteral("isImage"), true },
        { QStringLiteral("isVideo"), false },
        { QStringLiteral("isVisual"), true },
        { QStringLiteral("thumbAvailable"), false },
        { QStringLiteral("size"), qint64(10) },
    };
}

QVariantList manyEntries(int n)
{
    QVariantList list;
    for (int i = 0; i < n; ++i)
        list << historyEntry(QStringLiteral("$e%1").arg(i));
    return list;
}

TimelineEvent windowImage(const QString &key, bool spoiler = false)
{
    TimelineEvent event;
    event.eventId = key;
    event.sender = QStringLiteral("@alice:mock.local");
    event.senderDisplayName = QStringLiteral("Alice");
    event.timestamp = QDateTime::currentDateTimeUtc();
    event.type = TimelineEvent::Image;
    event.mediaKey = key;
    event.mediaSourceAvailable = true;
    event.mediaMimetype = QStringLiteral("image/png");
    event.mediaFilename = key + QStringLiteral(".png");
    event.mediaSpoiler = spoiler;
    return event;
}

}

class MediaViewerNavigationQmlTest : public QObject
{
    Q_OBJECT

private:
    AppController *m_controller = nullptr;
    QQmlEngine *m_engine = nullptr;
    QObject *m_root = nullptr;
    QQuickWindow *m_window = nullptr;

    QVariant call(const char *name)
    {
        QVariant out;
        const bool ok = QMetaObject::invokeMethod(
            m_root, name, Q_RETURN_ARG(QVariant, out));
        if (!ok)
            return {};
        return out;
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        QCoreApplication::setOrganizationName(
            QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("media-viewer-navigation-qml-test"));

        m_controller = new AppController(AppController::MockBackend);
        QSignalSpy loginSpy(m_controller->auth(), &AuthManager::loginSucceeded);
        m_controller->auth()->login(QStringLiteral("https://mock.local"),
                                    QStringLiteral("alice"),
                                    QStringLiteral("mock-password-fixture"));
        QVERIFY(loginSpy.wait(5000));
        QTRY_VERIFY(m_controller->loggedIn());
        const QString room = QStringLiteral("!general:mock.local");
        m_controller->openRoom(room);
        // Seed images through the mock's send path, so there is a loaded list
        // a wrong fallback could substitute from.
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        mock->sendImage(room, QStringLiteral("/fixtures/one.png"));
        mock->sendImage(room, QStringLiteral("/fixtures/two.png"));
        mock->sendImage(room, QStringLiteral("/fixtures/three.png"));
        QTRY_VERIFY(m_controller->timeline()->imageEntries().size() >= 3);

        m_engine = new QQmlEngine;
        m_engine->rootContext()->setContextProperty(QStringLiteral("app"),
                                                     m_controller);
        QQmlComponent component(m_engine);
        component.setData(QByteArray(kScene),
                          QUrl(QStringLiteral("mediaviewerscene.qml")));
        m_root = component.create();
        QVERIFY2(m_root, qPrintable(component.errorString()));
        component.setParent(m_root);
        m_window = qobject_cast<QQuickWindow *>(m_root);
        QVERIFY(m_window);
        QVERIFY(QTest::qWaitForWindowExposed(m_window));
    }

    void cleanupTestCase()
    {
        delete m_root;
        delete m_engine;
        delete m_controller;
    }

    void cleanup() { QMetaObject::invokeMethod(m_root, "close"); }

    void anImageOverTheDecodeBudgetSaysSoAndKeepsDownload()
    {
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        mock->setSupportsMediaBridgeForTest(true);
        const auto restore = qScopeGuard([mock] { mock->setSupportsMediaBridgeForTest(false); });
        const QString mxc = QStringLiteral("mxc://mock.local/eightk");
        mock->setAvatarBytesForTest(mxc, pngfixture::blackRgb(7680, 4320),
                                    QStringLiteral("image/png"));
        QVariantMap entry = historyEntry(QString());
        entry.insert(QStringLiteral("mxc"), mxc);
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "openAt", Q_ARG(QVariant, QVariant(QVariantList{entry})),
            Q_ARG(QVariant, QVariant(0))));

        QQuickItem *label = m_window->findChild<QQuickItem *>(QStringLiteral("viewerErrorLabel"));
        QVERIFY(label);
        QTRY_VERIFY(label->isVisible());
        QCOMPARE(label->property("text").toString(),
                 QStringLiteral("This image is too large to preview. Download it to view it."));
        QQuickItem *image = m_window->findChild<QQuickItem *>(QStringLiteral("viewerStaticImage"));
        QVERIFY(image);
        QCOMPARE(image->property("source").toUrl(), QUrl());
        QQuickItem *save = m_window->findChild<QQuickItem *>(QStringLiteral("viewerSaveButton"));
        QVERIFY(save);
        QTRY_VERIFY(save->isVisible());
    }

    void theStripStartsWhereTheCurrentThumbnailIs()
    {
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "resizeTo", Q_ARG(QVariant, QVariant(700)),
            Q_ARG(QVariant, QVariant(700))));
        QTRY_COMPARE(m_window->width(), 700);
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "openAt", Q_ARG(QVariant, QVariant(manyEntries(40))),
            Q_ARG(QVariant, QVariant(39))));
        QVERIFY(call("isOpen").toBool());
        QQuickItem *strip = m_window->findChild<QQuickItem *>(
            QStringLiteral("viewerThumbnailStrip"));
        QVERIFY(strip);
        QTRY_VERIFY(strip->opacity() > 0.99);
        const qreal cx = strip->property("contentX").toReal();
        const qreal cell = strip->property("cell").toReal();
        QVERIFY2(strip->property("contentWidth").toReal()
                     > strip->width() + 1,
                 "the fixture set does not overflow the strip");
        QVERIFY2(cx + strip->width() >= 39 * cell + 48 - 1,
                 qPrintable(QStringLiteral(
                     "strip left at the start (contentX=%1) with the "
                     "current thumbnail off to the right").arg(cx)));
    }

    void openingAtAnExplicitIndexOpensThatItemAndPagesThatList()
    {
        const QVariantList history = { historyEntry(QStringLiteral("$a")),
                                       historyEntry(QStringLiteral("$b")),
                                       historyEntry(QStringLiteral("$c")) };
        QVERIFY2(QMetaObject::invokeMethod(
                     m_root, "openAt", Q_ARG(QVariant, QVariant(history)),
                     Q_ARG(QVariant, QVariant(1))),
                 "the viewer has no way to be given a list and an index");
        QVERIFY(call("isOpen").toBool());
        QCOMPARE(call("currentKey").toString(), QStringLiteral("$b"));
        QCOMPARE(call("entryCount").toInt(), 3);

        QMetaObject::invokeMethod(m_root, "showAt", Q_ARG(QVariant, QVariant(2)));
        QCOMPARE(call("currentKey").toString(), QStringLiteral("$c"));
        QMetaObject::invokeMethod(m_root, "showAt", Q_ARG(QVariant, QVariant(0)));
        QCOMPARE(call("currentKey").toString(), QStringLiteral("$a"));
        QMetaObject::invokeMethod(m_root, "showAt", Q_ARG(QVariant, QVariant(3)));
        QCOMPARE(call("currentKey").toString(), QStringLiteral("$a"));
        QMetaObject::invokeMethod(m_root, "showAt", Q_ARG(QVariant, QVariant(4)));
        QCOMPARE(call("currentKey").toString(), QStringLiteral("$b"));
        QMetaObject::invokeMethod(m_root, "showAt", Q_ARG(QVariant, QVariant(0)));
        QCOMPARE(call("currentKey").toString(), QStringLiteral("$a"));
        QMetaObject::invokeMethod(m_root, "showAt", Q_ARG(QVariant, QVariant(-1)));
        QCOMPARE(call("currentKey").toString(), QStringLiteral("$c"));
    }

    void aRedactedImageLeavesTheViewerOnlyWithItsOwnEntries()
    {
        const QString room = QStringLiteral("!general:mock.local");
        const QVariantList history = { historyEntry(QStringLiteral("$redact1")),
                                       historyEntry(QStringLiteral("$keep2")) };
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "openAt", Q_ARG(QVariant, QVariant(history)),
            Q_ARG(QVariant, QVariant(0))));
        QVERIFY(call("isOpen").toBool());
        QCOMPARE(call("currentKey").toString(), QStringLiteral("$redact1"));

        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        QVERIFY(QMetaObject::invokeMethod(
            mock, "eventRedacted", Qt::DirectConnection,
            Q_ARG(QString, room), Q_ARG(QString, QStringLiteral("$redact1"))));
        QTRY_COMPARE(call("currentKey").toString(), QStringLiteral("$keep2"));
        QVERIFY(call("isOpen").toBool());

        QVERIFY(QMetaObject::invokeMethod(
            mock, "eventRedacted", Qt::DirectConnection,
            Q_ARG(QString, room), Q_ARG(QString, QStringLiteral("$keep2"))));
        QTRY_VERIFY(!call("isOpen").toBool());
    }

    void aRedactedEditClosesTheViewerForItsRootMedia()
    {
        const QString room = QStringLiteral("!general:mock.local");
        const QString root = QStringLiteral("$editroot");
        const QString edit = QStringLiteral("$editid");
        const QString key = root + QStringLiteral("#edit:") + edit;
        QVariantMap entry = historyEntry(key);
        entry.insert(QStringLiteral("eventId"), root);
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "openAt", Q_ARG(QVariant, QVariant(QVariantList{entry})),
            Q_ARG(QVariant, QVariant(0))));
        QVERIFY(call("isOpen").toBool());
        QCOMPARE(call("currentKey").toString(), key);

        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        QVERIFY(QMetaObject::invokeMethod(
            mock, "eventRedacted", Qt::DirectConnection,
            Q_ARG(QString, room), Q_ARG(QString, edit)));
        QTRY_VERIFY(!call("isOpen").toBool());
    }

    void aRedactedImageInAWindowedViewerLeavesTheTotalAndOrdinals()
    {
        const QString room = QStringLiteral("!general:mock.local");
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const int before = m_controller->timeline()->imageEntries().size();
        mock->appendEventForTest(room, windowImage(QStringLiteral("$gt12a")));
        mock->appendEventForTest(room, windowImage(QStringLiteral("$gt12b")));
        mock->appendEventForTest(room, windowImage(QStringLiteral("$gt12c")));
        QTRY_VERIFY(m_controller->timeline()->imageEntries().size() >= before + 3);

        QVERIFY(QMetaObject::invokeMethod(
            m_root, "openFor", Q_ARG(QVariant, QStringLiteral("$gt12b")),
            Q_ARG(QVariant, QString())));
        QVERIFY(call("isOpen").toBool());
        QVERIFY(call("windowed").toBool());
        QCOMPARE(call("currentKey").toString(), QStringLiteral("$gt12b"));
        const int totalBefore = call("totalEntries").toInt();
        const int ordinalBefore = call("currentOrdinal").toInt();
        const int entriesBefore = call("entryCount").toInt();
        QCOMPARE(ordinalBefore,
                 m_controller->timeline()->imageIndexFor(
                     QStringLiteral("$gt12b"), QString()));

        QVERIFY(QMetaObject::invokeMethod(
            mock, "eventRedacted", Qt::DirectConnection,
            Q_ARG(QString, room), Q_ARG(QString, QStringLiteral("$gt12b"))));
        QTRY_COMPARE(call("currentKey").toString(), QStringLiteral("$gt12c"));
        QVERIFY(call("isOpen").toBool());
        QCOMPARE(call("totalEntries").toInt(), totalBefore - 1);
        QCOMPARE(call("currentOrdinal").toInt(), ordinalBefore);
        QCOMPARE(call("entryCount").toInt(), entriesBefore - 1);

        QVERIFY(QMetaObject::invokeMethod(
            mock, "eventRedacted", Qt::DirectConnection,
            Q_ARG(QString, room), Q_ARG(QString, QStringLiteral("$gt12c"))));
        QTRY_COMPARE(call("currentKey").toString(), QStringLiteral("$gt12a"));
        QVERIFY(call("isOpen").toBool());
        QCOMPARE(call("totalEntries").toInt(), totalBefore - 2);
        QCOMPARE(call("currentOrdinal").toInt(), ordinalBefore - 1);
        QCOMPARE(call("entryCount").toInt(), entriesBefore - 2);

        QTest::keyClick(m_window, Qt::Key_Right);
        QCOMPARE(call("currentKey").toString(), QStringLiteral("$gt12a"));
        QTest::keyClick(m_window, Qt::Key_Left);
        QCOMPARE(call("currentOrdinal").toInt(), ordinalBefore - 2);
    }

    void aMediaTabEntryRenamesItsSenderWhenTheMembersArrive()
    {
        const QString room = QStringLiteral("!general:mock.local");
        m_controller->mediaHistory()->setProperty("roomId", room);
        QVariantMap entry = historyEntry(QStringLiteral("$late"));
        entry.insert(QStringLiteral("sender"), QStringLiteral("latecomer"));
        entry.insert(QStringLiteral("senderId"),
                     QStringLiteral("@latecomer:mock.local"));
        QMetaObject::invokeMethod(m_root, "openAt",
                                  Q_ARG(QVariant, QVariant(QVariantList{entry})),
                                  Q_ARG(QVariant, QVariant(0)));
        QVERIFY(call("isOpen").toBool());
        QTRY_VERIFY2(call("subtitle").toString().startsWith(
                         QStringLiteral("latecomer · ")),
                     qPrintable(call("subtitle").toString()));

        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        MemberInfo member;
        member.userId = QStringLiteral("@latecomer:mock.local");
        member.displayName = QStringLiteral("Late Comer");
        mock->setRoomMemberForTest(room, member);
        QTRY_VERIFY2(call("subtitle").toString().startsWith(
                         QStringLiteral("Late Comer · ")),
                     qPrintable(call("subtitle").toString()));
    }

    void anImpossibleIndexOpensNothing()
    {
        const QVariantList history = { historyEntry(QStringLiteral("$only")) };
        QMetaObject::invokeMethod(m_root, "openAt",
                                  Q_ARG(QVariant, QVariant(history)),
                                  Q_ARG(QVariant, QVariant(7)));
        QVERIFY(!call("isOpen").toBool());
        QMetaObject::invokeMethod(m_root, "openAt",
                                  Q_ARG(QVariant, QVariant(QVariantList{})),
                                  Q_ARG(QVariant, QVariant(0)));
        QVERIFY(!call("isOpen").toBool());
    }

    void aKeyThatIsNotInTheLoadedTimelineNeverOpensADifferentPicture()
    {
        const QVariantList loaded = m_controller->timeline()->imageEntries();
        QVERIFY2(loaded.size() >= 2,
                 "the fixture room has too few images for the old fallback to "
                 "have had anything to substitute");

        QMetaObject::invokeMethod(
            m_root, "openFor", Q_ARG(QVariant, QStringLiteral("$never-loaded")),
            Q_ARG(QVariant, QVariant(QUrl())));
        QVERIFY(call("isOpen").toBool());
        QCOMPARE(call("currentKey").toString(), QStringLiteral("$never-loaded"));
        QCOMPARE(call("entryCount").toInt(), 1);
    }

    void aKeyThatIsInTheLoadedTimelineStillOpensInsideThatList()
    {
        const QVariantList loaded = m_controller->timeline()->imageEntries();
        QVERIFY(loaded.size() >= 2);
        const QVariantMap first = loaded.first().toMap();
        const QString key = first.value(QStringLiteral("mediaKey")).toString();
        const QUrl url = first.value(QStringLiteral("httpUrl")).toUrl();
        QMetaObject::invokeMethod(m_root, "openFor", Q_ARG(QVariant, key),
                                  Q_ARG(QVariant, QVariant(url)));
        QVERIFY(call("isOpen").toBool());
        QCOMPARE(call("entryCount").toInt(), int(loaded.size()));
    }

    void theViewersKeyboardReachesIt()
    {
        const QVariantList history = { historyEntry(QStringLiteral("$a")),
                                       historyEntry(QStringLiteral("$b")),
                                       historyEntry(QStringLiteral("$c")) };
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "openAt", Q_ARG(QVariant, QVariant(history)),
            Q_ARG(QVariant, QVariant(1))));
        QVERIFY(call("isOpen").toBool());
        QCOMPARE(call("currentKey").toString(), QStringLiteral("$b"));

        QTest::keyClick(m_window, Qt::Key_Right);
        QVERIFY2(call("currentKey").toString() == QStringLiteral("$c"),
                 "Right did nothing: the popup never takes active focus, so "
                 "no key the viewer declares can reach it");
        QTest::keyClick(m_window, Qt::Key_Left);
        QCOMPARE(call("currentKey").toString(), QStringLiteral("$b"));
        QTest::keyClick(m_window, Qt::Key_Down);
        QCOMPARE(call("currentKey").toString(), QStringLiteral("$c"));
        QTest::keyClick(m_window, Qt::Key_Up);
        QCOMPARE(call("currentKey").toString(), QStringLiteral("$b"));
        QTest::keyClick(m_window, Qt::Key_Space);
        QCOMPARE(call("currentKey").toString(), QStringLiteral("$c"));
        QTest::keyClick(m_window, Qt::Key_Right);
        QCOMPARE(call("currentKey").toString(), QStringLiteral("$c"));
        QTest::keyClick(m_window, Qt::Key_Left);
        QCOMPARE(call("currentKey").toString(), QStringLiteral("$b"));

        QTest::keyClick(m_window, Qt::Key_Escape);
        QVERIFY2(!call("isOpen").toBool(),
                 "Escape did not close the viewer, and the decision to take "
                 "click-to-close off the picture rests on it");
    }

    void ctrlCCopiesTheDisplayedImage()
    {
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        mock->setSupportsMediaBridgeForTest(true);
        const auto restore = qScopeGuard(
            [mock] { mock->setSupportsMediaBridgeForTest(false); });
        const QString mxc = QStringLiteral("mxc://mock.local/viewer-copy");
        const QByteArray png = pngfixture::blackRgb(8, 8);
        mock->setAvatarBytesForTest(mxc, png, QStringLiteral("image/png"));
        QVariantMap entry = historyEntry(QString());
        entry.insert(QStringLiteral("mxc"), mxc);
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "openAt", Q_ARG(QVariant, QVariant(QVariantList{entry})),
            Q_ARG(QVariant, QVariant(0))));
        QVERIFY(call("isOpen").toBool());

        QGuiApplication::clipboard()->setText(QStringLiteral("untouched"));
        QSignalSpy copied(m_controller, &AppController::copyImageFinished);
        QTest::keyClick(m_window, Qt::Key_C, Qt::ControlModifier);
        QTRY_COMPARE(copied.count(), 1);
        QCOMPARE(copied.at(0).at(0).toBool(), true);
        const QMimeData *clip = QGuiApplication::clipboard()->mimeData();
        QVERIFY(clip);
        QCOMPARE(clip->data(QStringLiteral("image/png")), png);
        QTRY_COMPARE(call("noticeText").toString(), QStringLiteral("Copied"));
    }

    void aCopyThatFinishesAfterPagingDoesNotShowOnTheNextImage()
    {
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        mock->setSupportsMediaBridgeForTest(true);
        const auto restore = qScopeGuard(
            [mock] { mock->setSupportsMediaBridgeForTest(false); });
        const QString firstMxc = QStringLiteral("mxc://mock.local/paged-copy-a");
        const QString secondMxc = QStringLiteral("mxc://mock.local/paged-copy-b");
        const QByteArray firstBytes = pngfixture::blackRgb(8, 8);
        mock->setAvatarBytesForTest(firstMxc, firstBytes,
                                    QStringLiteral("image/png"));
        mock->setAvatarBytesForTest(secondMxc, pngfixture::blackRgb(4, 4),
                                    QStringLiteral("image/png"));
        QVariantMap first = historyEntry(QString());
        first.insert(QStringLiteral("mxc"), firstMxc);
        QVariantMap second = historyEntry(QString());
        second.insert(QStringLiteral("mxc"), secondMxc);
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "openAt",
            Q_ARG(QVariant, QVariant(QVariantList{first, second})),
            Q_ARG(QVariant, QVariant(0))));
        QVERIFY(call("isOpen").toBool());

        QGuiApplication::clipboard()->setText(QStringLiteral("untouched"));
        QSignalSpy copied(m_controller, &AppController::copyImageFinished);
        QTest::keyClick(m_window, Qt::Key_C, Qt::ControlModifier);
        QMetaObject::invokeMethod(m_root, "showAt", Q_ARG(QVariant, QVariant(1)));
        QCOMPARE(call("currentIndex").toInt(), 1);

        QTRY_COMPARE(copied.count(), 1);
        QCOMPARE(copied.at(0).at(0).toBool(), true);
        const QMimeData *clip = QGuiApplication::clipboard()->mimeData();
        QVERIFY(clip);
        QCOMPARE(clip->data(QStringLiteral("image/png")), firstBytes);
        QCOMPARE(call("noticeText").toString(), QString());
    }

    void anotherCopyOfTheOpenImageDoesNotShowInTheViewer()
    {
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        mock->setSupportsMediaBridgeForTest(true);
        const auto restore = qScopeGuard(
            [mock] { mock->setSupportsMediaBridgeForTest(false); });
        const QString mxc = QStringLiteral("mxc://mock.local/unrelated-copy");
        const QByteArray png = pngfixture::blackRgb(6, 6);
        mock->setAvatarBytesForTest(mxc, png, QStringLiteral("image/png"));
        QVariantMap entry = historyEntry(QString());
        entry.insert(QStringLiteral("mxc"), mxc);
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "openAt", Q_ARG(QVariant, QVariant(QVariantList{entry})),
            Q_ARG(QVariant, QVariant(0))));
        QVERIFY(call("isOpen").toBool());

        QGuiApplication::clipboard()->setText(QStringLiteral("untouched"));
        QSignalSpy copied(m_controller, &AppController::copyImageFinished);
        m_controller->copyImageToClipboard(mxc);
        QTRY_COMPARE(copied.count(), 1);
        QCOMPARE(copied.at(0).at(0).toBool(), true);
        const QMimeData *clip = QGuiApplication::clipboard()->mimeData();
        QVERIFY(clip);
        QCOMPARE(clip->data(QStringLiteral("image/png")), png);
        QCOMPARE(call("noticeText").toString(), QString());
    }

    void closingAndReopeningDropsACopyThatWasStillLoading()
    {
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        mock->setSupportsMediaBridgeForTest(true);
        const auto restore = qScopeGuard(
            [mock] { mock->setSupportsMediaBridgeForTest(false); });
        const QString mxc = QStringLiteral("mxc://mock.local/reopen-copy");
        mock->setAvatarBytesForTest(mxc, pngfixture::blackRgb(7, 7),
                                    QStringLiteral("image/png"));
        QVariantMap entry = historyEntry(QString());
        entry.insert(QStringLiteral("mxc"), mxc);
        const QVariant entries = QVariant(QVariantList{entry});
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "openAt", Q_ARG(QVariant, entries),
            Q_ARG(QVariant, QVariant(0))));
        QVERIFY(call("isOpen").toBool());

        QSignalSpy copied(m_controller, &AppController::copyImageFinished);
        QTest::keyClick(m_window, Qt::Key_C, Qt::ControlModifier);
        QMetaObject::invokeMethod(m_root, "close");
        QVERIFY(!call("isOpen").toBool());
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "openAt", Q_ARG(QVariant, entries),
            Q_ARG(QVariant, QVariant(0))));
        QVERIFY(call("isOpen").toBool());
        QCOMPARE(call("noticeText").toString(), QString());

        QTRY_COMPARE(copied.count(), 1);
        QCOMPARE(call("noticeText").toString(), QString());
    }

    void aFailedCopyOfTheOpenImageShowsItsOwnMessage()
    {
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        mock->setSupportsMediaBridgeForTest(true);
        const auto restore = qScopeGuard(
            [mock] { mock->setSupportsMediaBridgeForTest(false); });
        const QString mxc = QStringLiteral("mxc://mock.local/failing-copy");
        mock->setAvatarBytesForTest(
            mxc, QByteArray("<svg xmlns=\"http://www.w3.org/2000/svg\"/>"),
            QStringLiteral("image/png"));
        QVariantMap entry = historyEntry(QString());
        entry.insert(QStringLiteral("mxc"), mxc);
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "openAt", Q_ARG(QVariant, QVariant(QVariantList{entry})),
            Q_ARG(QVariant, QVariant(0))));
        QVERIFY(call("isOpen").toBool());

        QGuiApplication::clipboard()->setText(QStringLiteral("untouched"));
        QSignalSpy copied(m_controller, &AppController::copyImageFinished);
        QTest::keyClick(m_window, Qt::Key_C, Qt::ControlModifier);
        QTRY_COMPARE(copied.count(), 1);
        QCOMPARE(copied.at(0).at(0).toBool(), false);
        QTRY_COMPARE(call("noticeText").toString(),
                     QStringLiteral("This isn't a copyable image."));
        QCOMPARE(QGuiApplication::clipboard()->text(),
                 QStringLiteral("untouched"));
    }

    void theBackgroundTogglePersistsAndSwitchesToBlack()
    {
        auto *settings = m_controller->settings();
        QVERIFY(settings);
        const bool old =
            settings->property("imageViewerBlackBackground").toBool();
        const auto restore = qScopeGuard([settings, old] {
            settings->setProperty("imageViewerBlackBackground", old);
        });
        settings->setProperty("imageViewerBlackBackground", false);
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "openAt",
            Q_ARG(QVariant, QVariant(QVariantList{
                                historyEntry(QStringLiteral("$bg"))})),
            Q_ARG(QVariant, QVariant(0))));
        QVERIFY(call("isOpen").toBool());
        QVERIFY(!call("backgroundIsBlack").toBool());

        QQuickItem *button = m_window->findChild<QQuickItem *>(
            QStringLiteral("viewerBackgroundButton"));
        QVERIFY2(button, "the viewer has no background toggle");
        QMetaObject::invokeMethod(button, "click");
        QTRY_VERIFY(call("backgroundIsBlack").toBool());
        QCOMPARE(settings->property("imageViewerBlackBackground").toBool(),
                 true);

        SettingsManager restored;
        QCOMPARE(restored.property("imageViewerBlackBackground").toBool(),
                 true);

        QMetaObject::invokeMethod(m_root, "close");
        QTRY_VERIFY(!call("isOpen").toBool());
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "openAt",
            Q_ARG(QVariant, QVariant(QVariantList{
                                historyEntry(QStringLiteral("$bg"))})),
            Q_ARG(QVariant, QVariant(0))));
        QVERIFY(call("backgroundIsBlack").toBool());
    }

    void theLoadingSpinnerWaitsBeforeItShows()
    {
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        mock->setSupportsMediaBridgeForTest(true);
        const auto restore = qScopeGuard([mock] {
            mock->setSupportsMediaBridgeForTest(false);
            mock->setLoggedInForTest(true);
        });
        // A signed-out fetch is parked, so this item never finishes loading.
        mock->setLoggedInForTest(false);
        const QVariantList slow = {
            historyEntry(QStringLiteral("$viewer-slow")) };
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "openAt", Q_ARG(QVariant, QVariant(slow)),
            Q_ARG(QVariant, QVariant(0))));
        QVERIFY(call("isOpen").toBool());
        QQuickItem *spinner = m_window->findChild<QQuickItem *>(
            QStringLiteral("viewerSpinner"));
        QVERIFY2(spinner, "the viewer has no loading spinner");
        QVERIFY2(!spinner->isVisible(),
                 "the spinner appeared before the 400 ms delay");
        QTest::qWait(150);
        QVERIFY2(!spinner->isVisible(),
                 "the spinner appeared before the 400 ms delay");
        QTRY_VERIFY_WITH_TIMEOUT(spinner->isVisible(), 2000);
    }

    void theViewerShowsTheRowThumbnailWhileTheFullImageLoads()
    {
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        mock->setSupportsMediaBridgeForTest(true);
        const auto restore = qScopeGuard([mock] { mock->setSupportsMediaBridgeForTest(false); });
        const QString key = QStringLiteral("$thumb");
        MediaBridge *bridge = m_controller->mediaBridge();
        QVERIFY(bridge);
        // Only the class the timeline row caches is seeded; the full file never resolves.
        bridge->cacheMediaForTest(key, 1, pngfixture::blackRgb(16, 16));
        const QString thumbSource = bridge->mediaSource(key, QStringLiteral("thumb"));
        QVERIFY2(!thumbSource.isEmpty(), "the thumbnail fixture did not cache");

        const QVariantList entries{historyEntry(key)};
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "openAt", Q_ARG(QVariant, QVariant(entries)),
            Q_ARG(QVariant, QVariant(0))));
        QVERIFY(call("isOpen").toBool());
        QVERIFY2(call("showingPlaceholder").toBool(),
                 "the viewer did not show the thumbnail while the full image was pending");
        QQuickItem *image = m_window->findChild<QQuickItem *>(QStringLiteral("viewerStaticImage"));
        QVERIFY(image);
        QCOMPARE(image->property("source").toUrl(), QUrl(thumbSource));
        QVERIFY2(bridge->cachedSource(QStringLiteral("full:") + key).isEmpty(),
                 "the full image was already resolved when the thumbnail was asserted");
    }

    void openingALoadedImageShowsItsThumbnailBeforeTheFullImage()
    {
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        mock->setSupportsMediaBridgeForTest(true);
        const auto restore = qScopeGuard([mock] { mock->setSupportsMediaBridgeForTest(false); });
        const QString room = QStringLiteral("!general:mock.local");
        const QString key = QStringLiteral("$click-thumb");
        const int before = m_controller->timeline()->imageEntries().size();
        mock->appendEventForTest(room, windowImage(key));
        QTRY_VERIFY(m_controller->timeline()->imageEntries().size() >= before + 1);

        MediaBridge *bridge = m_controller->mediaBridge();
        QVERIFY(bridge);
        bridge->cacheMediaForTest(key, 1, pngfixture::blackRgb(16, 16));
        const QString thumbSource = bridge->mediaSource(key, QStringLiteral("thumb"));
        QVERIFY2(!thumbSource.isEmpty(), "the thumbnail fixture did not cache");
        QVERIFY(bridge->cachedSource(QStringLiteral("full:") + key).isEmpty());

        QVERIFY(QMetaObject::invokeMethod(
            m_root, "openFor", Q_ARG(QVariant, key), Q_ARG(QVariant, QString())));
        QVERIFY(call("isOpen").toBool());
        QVERIFY2(call("showingPlaceholder").toBool(),
                 "the click path did not show the row thumbnail while the full image was pending");
        QCOMPARE(call("currentKey").toString(), key);
        QQuickItem *image = m_window->findChild<QQuickItem *>(QStringLiteral("viewerStaticImage"));
        QVERIFY(image);
        QCOMPARE(image->property("source").toUrl(), QUrl(thumbSource));
        QVERIFY(bridge->cachedSource(QStringLiteral("full:") + key).isEmpty());
    }

    void openingUsesABoundedWindowAroundTheClickedImage()
    {
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString room = QStringLiteral("!general:mock.local");
        const int before = m_controller->timeline()->imageEntries().size();
        for (int i = 0; i < 120; ++i)
            mock->appendEventForTest(room, windowImage(QStringLiteral("$win%1").arg(i)));
        QTRY_VERIFY(m_controller->timeline()->imageEntries().size() >= before + 120);
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "openFor", Q_ARG(QVariant, QStringLiteral("$win60")),
            Q_ARG(QVariant, QString())));
        QVERIFY(call("isOpen").toBool());
        QVERIFY(call("windowed").toBool());
        QCOMPARE(call("currentKey").toString(), QStringLiteral("$win60"));
        QVERIFY2(call("totalEntries").toInt() > 2 * 40 + 1,
                 "the fixture has too few images to prove a bounded window");
        QVERIFY2(call("entryCount").toInt() <= 2 * 40 + 1,
                 qPrintable(QStringLiteral("openFor built %1 entries")
                                .arg(call("entryCount").toInt())));
    }

    void navigationExtendsTheWindowAcrossItsEdges()
    {
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString room = QStringLiteral("!general:mock.local");
        const int before = m_controller->timeline()->imageEntries().size();
        for (int i = 0; i < 20; ++i)
            mock->appendEventForTest(room, windowImage(QStringLiteral("$nav%1").arg(i)));
        const QString spoiler = QStringLiteral("$navSpoiler");
        mock->appendEventForTest(room, windowImage(spoiler, true));
        for (int i = 20; i < 100; ++i)
            mock->appendEventForTest(room, windowImage(QStringLiteral("$nav%1").arg(i)));
        QTRY_VERIFY(m_controller->timeline()->imageEntries().size() >= before + 101);

        QVERIFY(QMetaObject::invokeMethod(
            m_root, "openFor", Q_ARG(QVariant, QStringLiteral("$nav10")),
            Q_ARG(QVariant, QString())));
        QVERIFY(call("isOpen").toBool());
        QCOMPARE(call("currentKey").toString(), QStringLiteral("$nav10"));

        // Ten rights cross the covered spoiler after $nav19 and reach $nav20.
        for (int i = 0; i < 10; ++i)
            QTest::keyClick(m_window, Qt::Key_Right);
        QCOMPARE(call("currentKey").toString(), QStringLiteral("$nav20"));

        // Walk past the initial window's far edge; navigation must load the
        // next window in order rather than wrap inside the old one.
        for (int i = 0; i < 60; ++i)
            QTest::keyClick(m_window, Qt::Key_Right);
        QCOMPARE(call("currentKey").toString(), QStringLiteral("$nav80"));
        QVERIFY2(call("entryCount").toInt() <= 81,
                 qPrintable(QStringLiteral("navigation built %1 entries")
                                .arg(call("entryCount").toInt())));
        QCOMPARE(call("currentOrdinal").toInt(),
                 m_controller->timeline()->imageIndexFor(QStringLiteral("$nav80"),
                                                         QString()));

        QTest::keyClick(m_window, Qt::Key_Home);
        QCOMPARE(call("currentOrdinal").toInt(), 0);
        QVERIFY2(call("entryCount").toInt() <= 81,
                 qPrintable(QStringLiteral("Home built %1 entries")
                                .arg(call("entryCount").toInt())));
        QTest::keyClick(m_window, Qt::Key_End);
        QCOMPARE(call("currentOrdinal").toInt(),
                 call("totalEntries").toInt() - 1);
        QVERIFY2(call("entryCount").toInt() <= 81,
                 qPrintable(QStringLiteral("End built %1 entries")
                                .arg(call("entryCount").toInt())));
    }

    void nextAtTheLoadedEndDoesNotWrapAndTheWindowExtendsAtItsEdge()
    {
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString room = QStringLiteral("!general:mock.local");
        const int before = m_controller->timeline()->imageEntries().size();
        for (int i = 0; i < 120; ++i)
            mock->appendEventForTest(room, windowImage(QStringLiteral("$edge%1").arg(i)));
        QTRY_VERIFY(m_controller->timeline()->imageEntries().size() >= before + 120);

        QVERIFY(QMetaObject::invokeMethod(
            m_root, "openFor", Q_ARG(QVariant, QStringLiteral("$edge0")),
            Q_ARG(QVariant, QString())));
        QVERIFY(call("isOpen").toBool());
        QVERIFY(call("windowed").toBool());
        QCOMPARE(call("currentKey").toString(), QStringLiteral("$edge0"));

        for (int i = 0; i < 85; ++i)
            QTest::keyClick(m_window, Qt::Key_Right);
        QCOMPARE(call("currentKey").toString(), QStringLiteral("$edge85"));
        QVERIFY2(call("entryCount").toInt() <= 81,
                 qPrintable(QStringLiteral("crossing the window edge built %1 entries")
                                .arg(call("entryCount").toInt())));
        QCOMPARE(call("currentOrdinal").toInt(),
                 m_controller->timeline()->imageIndexFor(QStringLiteral("$edge85"),
                                                         QString()));

        QTest::keyClick(m_window, Qt::Key_End);
        QCOMPARE(call("currentKey").toString(), QStringLiteral("$edge119"));
        QCOMPARE(call("currentOrdinal").toInt(), call("totalEntries").toInt() - 1);
        QTest::keyClick(m_window, Qt::Key_Right);
        QCOMPARE(call("currentKey").toString(), QStringLiteral("$edge119"));
        QCOMPARE(call("currentOrdinal").toInt(), call("totalEntries").toInt() - 1);

        QTest::keyClick(m_window, Qt::Key_Home);
        QCOMPARE(call("currentOrdinal").toInt(), 0);
        QTest::keyClick(m_window, Qt::Key_Left);
        QCOMPARE(call("currentOrdinal").toInt(), 0);
    }

    void homeEndAndPageKeysNavigate()
    {
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "openAt", Q_ARG(QVariant, QVariant(manyEntries(26))),
            Q_ARG(QVariant, QVariant(10))));
        QVERIFY(call("isOpen").toBool());
        QTest::keyClick(m_window, Qt::Key_End);
        QCOMPARE(call("currentIndex").toInt(), 25);
        QTest::keyClick(m_window, Qt::Key_Home);
        QCOMPARE(call("currentIndex").toInt(), 0);
        QTest::keyClick(m_window, Qt::Key_PageDown);
        const int afterPage = call("currentIndex").toInt();
        QVERIFY2(afterPage > 1, "Page Down did not move");
        QTest::keyClick(m_window, Qt::Key_PageUp);
        QCOMPARE(call("currentIndex").toInt(), 0);
        QTest::keyClick(m_window, Qt::Key_PageUp);
        QCOMPARE(call("currentIndex").toInt(), 0);
        QTest::keyClick(m_window, Qt::Key_End);
        QTest::keyClick(m_window, Qt::Key_PageDown);
        QCOMPARE(call("currentIndex").toInt(), 25);
    }

    void theContextMenuOpensFromTheKeyboard()
    {
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "openAt", Q_ARG(QVariant, QVariant(manyEntries(3))),
            Q_ARG(QVariant, QVariant(0))));
        QVERIFY(call("isOpen").toBool());
        QVERIFY2(call("menuFound").toBool(),
                 "the harness cannot find the context menu");
        QVERIFY(!call("menuOpened").toBool());
        QTest::keyClick(m_window, Qt::Key_Menu);
        QTRY_VERIFY2(call("menuOpened").toBool(), "Menu key opened nothing");
        QMetaObject::invokeMethod(m_root, "closeMenu");
        QTRY_VERIFY(!call("menuOpened").toBool());
        QTest::keyClick(m_window, Qt::Key_F10, Qt::ShiftModifier);
        QTRY_VERIFY2(call("menuOpened").toBool(),
                     "Shift+F10 opened nothing");
        QMetaObject::invokeMethod(m_root, "closeMenu");
        QTRY_VERIFY(!call("menuOpened").toBool());
    }

    void theWheelOverTheStripScrollsTheStrip()
    {
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "openAt", Q_ARG(QVariant, QVariant(manyEntries(40))),
            Q_ARG(QVariant, QVariant(0))));
        QVERIFY(call("isOpen").toBool());
        QQuickItem *strip = m_window->findChild<QQuickItem *>(
            QStringLiteral("viewerThumbnailStrip"));
        QVERIFY(strip);
        QTRY_VERIFY(strip->opacity() > 0.99);
        const qreal cell = strip->property("cell").toReal();
        const qreal x0 = strip->property("contentX").toReal();
        const qreal zoom0 = call("zoomNow").toReal();
        const QPointF at = strip->mapToScene(
            QPointF(strip->width() / 2, strip->height() / 2));
        QTest::wheelEvent(m_window, at, QPoint(0, -120));
        QCoreApplication::processEvents();
        QTRY_COMPARE(strip->property("contentX").toReal(), x0 + cell);
        QCOMPARE(call("zoomNow").toReal(), zoom0);
        QTest::wheelEvent(m_window, at, QPoint(0, 120));
        QCoreApplication::processEvents();
        QTRY_COMPARE(strip->property("contentX").toReal(), x0);
    }

    void touchpadPixelDeltasMoveTheStripByWholeCells()
    {
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "openAt", Q_ARG(QVariant, QVariant(manyEntries(40))),
            Q_ARG(QVariant, QVariant(0))));
        QQuickItem *strip = m_window->findChild<QQuickItem *>(
            QStringLiteral("viewerThumbnailStrip"));
        QVERIFY(strip);
        QTRY_VERIFY(strip->opacity() > 0.99);
        const qreal cell = strip->property("cell").toReal();
        const QPointF at = strip->mapToScene(
            QPointF(strip->width() / 2, strip->height() / 2));
        for (int i = 0; i < 7; ++i) {
            QTest::wheelEvent(m_window, at, QPoint(0, 0), QPoint(0, -20));
            QCoreApplication::processEvents();
            const qreal x = strip->property("contentX").toReal();
            QVERIFY2(qFuzzyIsNull(std::fmod(x, cell)),
                     qPrintable(QStringLiteral("contentX=%1 is not a whole "
                                               "number of cells").arg(x)));
        }
        QCOMPARE(strip->property("contentX").toReal(), 2 * cell);
    }

    void ctrlWheelOverTheStripStillZooms()
    {
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "openAt", Q_ARG(QVariant, QVariant(manyEntries(40))),
            Q_ARG(QVariant, QVariant(0))));
        QQuickItem *strip = m_window->findChild<QQuickItem *>(
            QStringLiteral("viewerThumbnailStrip"));
        QVERIFY(strip);
        QTRY_VERIFY(strip->opacity() > 0.99);
        const qreal x0 = strip->property("contentX").toReal();
        const qreal zoom0 = call("zoomNow").toReal();
        const QPointF at = strip->mapToScene(
            QPointF(strip->width() / 2, strip->height() / 2));
        QTest::wheelEvent(m_window, at, QPoint(0, 120), QPoint(0, 0),
                          Qt::ControlModifier);
        QCoreApplication::processEvents();
        QTRY_VERIFY(call("zoomNow").toReal() != zoom0);
        QCOMPARE(strip->property("contentX").toReal(), x0);
    }

    void aResizeKeepsAScrolledStripPosition()
    {
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "resizeTo", Q_ARG(QVariant, QVariant(900)),
            Q_ARG(QVariant, QVariant(700))));
        QTRY_COMPARE(m_window->width(), 900);
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "openAt", Q_ARG(QVariant, QVariant(manyEntries(40))),
            Q_ARG(QVariant, QVariant(0))));
        QQuickItem *strip = m_window->findChild<QQuickItem *>(
            QStringLiteral("viewerThumbnailStrip"));
        QVERIFY(strip);
        QTRY_VERIFY(strip->opacity() > 0.99);
        const qreal cell = strip->property("cell").toReal();
        const QPointF at = strip->mapToScene(
            QPointF(strip->width() / 2, strip->height() / 2));
        for (int i = 0; i < 5; ++i)
            QTest::wheelEvent(m_window, at, QPoint(0, -120));
        QCoreApplication::processEvents();
        QTRY_COMPARE(strip->property("contentX").toReal(), 5 * cell);
        QTRY_VERIFY(!strip->property("moving").toBool());
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "resizeTo", Q_ARG(QVariant, QVariant(700)),
            Q_ARG(QVariant, QVariant(700))));
        QTRY_COMPARE(m_window->width(), 700);
        QCoreApplication::processEvents();
        QVERIFY2(strip->property("width").toReal() < 800,
                 "the resize did not change the strip's width");
        QCOMPARE(strip->property("contentX").toReal(), 5 * cell);
    }

    void shiftWheelFallsBackToVerticalWhenThereIsNoSidewaysOverflow()
    {
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "openAt", Q_ARG(QVariant, QVariant(manyEntries(2))),
            Q_ARG(QVariant, QVariant(0))));
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "fitTo", Q_ARG(QVariant, QVariant(200)),
            Q_ARG(QVariant, QVariant(8000))));
        QCoreApplication::processEvents();
        QTRY_VERIFY(call("pannable").toBool());
        QTRY_VERIFY(call("settled").toBool());
        QTRY_VERIFY(call("contentH").toReal() > m_window->height());
        QVERIFY2(call("contentW").toReal() <= m_window->width() + 1,
                 "the fixture overflows sideways too");
        QMetaObject::invokeMethod(m_root, "centreContent");
        QCoreApplication::processEvents();
        const qreal y0 = call("contentY").toReal();
        QTest::wheelEvent(m_window, QPointF(m_window->width() / 2.0,
                                            m_window->height() / 3.0),
                          QPoint(0, -120), QPoint(0, 0), Qt::ShiftModifier);
        QCoreApplication::processEvents();
        QTRY_VERIFY(call("contentY").toReal() != y0);
    }

    void shiftWheelPansHorizontally()
    {
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "openAt", Q_ARG(QVariant, QVariant(manyEntries(2))),
            Q_ARG(QVariant, QVariant(0))));
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "fitTo", Q_ARG(QVariant, QVariant(4000)),
            Q_ARG(QVariant, QVariant(4000))));
        QCoreApplication::processEvents();
        QTRY_VERIFY(call("pannable").toBool());
        QTRY_VERIFY(call("settled").toBool());
        QVERIFY(call("centreContent").toBool());
        QCoreApplication::processEvents();
        const QPointF centre(m_window->width() / 2.0,
                             m_window->height() / 2.0);
        const qreal x0 = call("contentX").toReal();
        const qreal y0 = call("contentY").toReal();
        QTest::wheelEvent(m_window, centre, QPoint(0, -120), QPoint(0, 0),
                          Qt::ShiftModifier);
        QCoreApplication::processEvents();
        QTRY_COMPARE(call("contentX").toReal(), x0 + 60.0);
        QCOMPARE(call("contentY").toReal(), y0);
    }

    void clickingAThumbnailSelectsItRatherThanClosingTheViewer()
    {
        const QVariantList history = { historyEntry(QStringLiteral("$a")),
                                       historyEntry(QStringLiteral("$b")),
                                       historyEntry(QStringLiteral("$c")) };
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "openAt", Q_ARG(QVariant, QVariant(history)),
            Q_ARG(QVariant, QVariant(0))));
        QVERIFY(call("isOpen").toBool());
        QCOMPARE(call("currentKey").toString(), QStringLiteral("$a"));

        auto *strip = m_window->findChild<QQuickItem *>(
            QStringLiteral("viewerThumbnailStrip"));
        QVERIFY2(strip, "the thumbnail strip is gone, so this case is "
                        "testing nothing");
        QTRY_VERIFY(strip->isVisible());
        QTRY_VERIFY(strip->opacity() > 0.99);
        auto *content = strip->property("contentItem").value<QQuickItem *>();
        QVERIFY(content);
        const auto findThird = [content]() -> QQuickItem * {
            const auto thumbs = content->childItems();
            for (QQuickItem *thumb : thumbs) {
                const QVariant idx = thumb->property("index");
                if (idx.isValid() && idx.toInt() == 2 && thumb->width() > 0)
                    return thumb;
            }
            return nullptr;
        };
        QQuickItem *third = nullptr;
        QTRY_VERIFY2((third = findThird()) != nullptr,
                     "no delegate for the third thumbnail");
        const QPointF centre = third->mapToScene(
            QPointF(third->width() / 2, third->height() / 2));
        QTest::mouseClick(m_window, Qt::LeftButton, Qt::NoModifier,
                          centre.toPoint());
        QCoreApplication::processEvents();

        const bool stillOpen = call("isOpen").toBool();
        const QString key = call("currentKey").toString();
        QVERIFY2(stillOpen,
                 qPrintable(QStringLiteral(
                     "clicking a thumbnail closed the viewer (click at %1,%2 "
                     "inside a %3x%4 thumbnail; current key after the click: "
                     "\"%5\"). The scrim's close handler fired on the same "
                     "press as the thumbnail's own.")
                     .arg(centre.x()).arg(centre.y())
                     .arg(third->width()).arg(third->height()).arg(key)));
        QCOMPARE(key, QStringLiteral("$c"));
    }

    void aTallImageAtFitClearsTheStripAndTheToolbar()
    {
        const QVariantList history = { historyEntry(QStringLiteral("$a")),
                                       historyEntry(QStringLiteral("$b")) };
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "openAt", Q_ARG(QVariant, QVariant(history)),
            Q_ARG(QVariant, QVariant(0))));
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "fitTo", Q_ARG(QVariant, QVariant(600)),
            Q_ARG(QVariant, QVariant(1600))));
        QCoreApplication::processEvents();
        auto *viewer = m_root->findChild<QObject *>(
            QStringLiteral("imageViewerOverlay"));
        auto *strip = m_root->findChild<QQuickItem *>(
            QStringLiteral("viewerThumbnailStrip"));
        auto *flick = m_root->findChild<QQuickItem *>(
            QStringLiteral("imageViewerFlick"));
        QVERIFY(viewer && strip && flick);
        const qreal height = viewer->property("baseHeight").toReal();
        QVERIFY(height > 0);
        const qreal bottom = flick->mapToScene(
            QPointF(0, (flick->height() + height) / 2)).y();
        const qreal stripTop = strip->mapToScene(QPointF(0, 0)).y();
        QVERIFY2(bottom <= stripTop,
                 qPrintable(QStringLiteral("picture ends at %1, strip starts at %2")
                                .arg(bottom).arg(stripTop)));
    }

    void doubleClickingThePictureZoomsItRatherThanClosingTheViewer()
    {
        const QVariantList history = { historyEntry(QStringLiteral("$a")),
                                       historyEntry(QStringLiteral("$b")) };
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "openAt", Q_ARG(QVariant, QVariant(history)),
            Q_ARG(QVariant, QVariant(0))));
        QVERIFY(call("isOpen").toBool());
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "fitTo", Q_ARG(QVariant, QVariant(4000)),
            Q_ARG(QVariant, QVariant(4000))));
        QCoreApplication::processEvents();
        QTRY_VERIFY(call("pannable").toBool());
        QVERIFY(QMetaObject::invokeMethod(m_root, "setZoom",
                                          Q_ARG(QVariant, QVariant(1.0))));
        QCoreApplication::processEvents();
        QTRY_COMPARE(call("zoomNow").toReal(), 1.0);

        const QPoint centre(m_window->width() / 2, m_window->height() / 2);
        QTest::mouseClick(m_window, Qt::LeftButton, Qt::NoModifier, centre);
        QCoreApplication::processEvents();
        QVERIFY2(call("isOpen").toBool(),
                 "clicking the picture closed the viewer: the scrim's close "
                 "handler fired on the same press as imageTap");
        QTest::qWait(QGuiApplication::styleHints()->mouseDoubleClickInterval() + 100);
        QCOMPARE(call("zoomNow").toReal(), 1.0);

        QTest::mouseClick(m_window, Qt::LeftButton, Qt::NoModifier, centre);
        QTest::mouseClick(m_window, Qt::LeftButton, Qt::NoModifier, centre);
        QCoreApplication::processEvents();
        QVERIFY(call("isOpen").toBool());
        QTRY_VERIFY2(call("zoomNow").toReal() > 1.0,
                     "double-clicking the picture did not zoom it");
        QTest::qWait(QGuiApplication::styleHints()->mouseDoubleClickInterval() + 100);
        QTest::mouseClick(m_window, Qt::LeftButton, Qt::NoModifier, centre);
        QTest::mouseClick(m_window, Qt::LeftButton, Qt::NoModifier, centre);
        QCoreApplication::processEvents();
        QVERIFY(call("isOpen").toBool());
        QTRY_COMPARE(call("zoomNow").toReal(), 1.0);
    }

    void aMissBetweenTwoThumbnailsDoesNothingRatherThanClosing()
    {
        const QVariantList history = { historyEntry(QStringLiteral("$a")),
                                       historyEntry(QStringLiteral("$b")),
                                       historyEntry(QStringLiteral("$c")) };
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "openAt", Q_ARG(QVariant, QVariant(history)),
            Q_ARG(QVariant, QVariant(0))));
        QVERIFY(call("isOpen").toBool());

        auto *strip = m_window->findChild<QQuickItem *>(
            QStringLiteral("viewerThumbnailStrip"));
        QVERIFY(strip);
        QTRY_VERIFY(strip->isVisible());
        QTRY_VERIFY(strip->opacity() > 0.99);
        auto *content = strip->property("contentItem").value<QQuickItem *>();
        QVERIFY(content);
        QQuickItem *first = nullptr;
        QQuickItem *second = nullptr;
        for (QQuickItem *thumb : content->childItems()) {
            const QVariant idx = thumb->property("index");
            if (!idx.isValid())
                continue;
            if (idx.toInt() == 0)
                first = thumb;
            else if (idx.toInt() == 1)
                second = thumb;
        }
        QVERIFY(first && second);
        const QPointF a = first->mapToScene(
            QPointF(first->width(), first->height() / 2));
        const QPointF b = second->mapToScene(QPointF(0, second->height() / 2));
        QVERIFY2(b.x() - a.x() >= 2,
                 "the thumbnails are flush, so this case has no gap to aim at");
        const QPoint miss(int((a.x() + b.x()) / 2), int(a.y()));
        QTest::mouseClick(m_window, Qt::LeftButton, Qt::NoModifier, miss);
        QCoreApplication::processEvents();

        QVERIFY2(call("isOpen").toBool(),
                 "a click in the gap between two thumbnails closed the "
                 "viewer");
        QCOMPARE(call("currentKey").toString(), QStringLiteral("$a"));
    }

    void oneWheelEventMovesEachAxisExactlyOnce()
    {
        const QVariantList history = { historyEntry(QStringLiteral("$a")),
                                       historyEntry(QStringLiteral("$b")) };
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "openAt", Q_ARG(QVariant, QVariant(history)),
            Q_ARG(QVariant, QVariant(0))));
        QVERIFY(call("isOpen").toBool());

        QVERIFY(QMetaObject::invokeMethod(
            m_root, "fitTo", Q_ARG(QVariant, QVariant(4000)),
            Q_ARG(QVariant, QVariant(4000))));
        QCoreApplication::processEvents();
        QTRY_VERIFY2(call("pannable").toBool(),
                     "the fixture image never became pannable, so this case "
                     "cannot tell a refused pan from nothing to pan to");
        QTRY_VERIFY(call("settled").toBool());
        QVERIFY2(call("centreContent").toBool(),
                 "the viewport has no room to move in both directions");
        QCoreApplication::processEvents();

        const QPointF centre(m_window->width() / 2.0,
                             m_window->height() / 2.0);
        const qreal x0 = call("contentX").toReal();
        const qreal y0 = call("contentY").toReal();
        QTest::wheelEvent(m_window, centre, QPoint(0, 0), QPoint(-40, -40));
        QCoreApplication::processEvents();
        QTRY_COMPARE(call("contentX").toReal(), x0 + 40.0);
        QCOMPARE(call("contentY").toReal(), y0 + 40.0);
    }

    void theWheelZoomsInAndBackOutToFitInBothModes()
    {
        openZoomFixture();
        const QPointF at(m_window->width() / 2.0 + 60,
                         m_window->height() / 2.0 - 40);
        for (Qt::KeyboardModifiers mods : { Qt::KeyboardModifiers(Qt::NoModifier),
                                            Qt::KeyboardModifiers(Qt::ControlModifier) }) {
            QMetaObject::invokeMethod(m_root, "fitView");
            QCoreApplication::processEvents();
            QTRY_COMPARE(call("zoomNow").toReal(), 1.0);
            QTest::wheelEvent(m_window, at, QPoint(0, 120), QPoint(), mods);
            QTest::wheelEvent(m_window, at, QPoint(0, 120), QPoint(), mods);
            QTRY_VERIFY(qFuzzyCompare(call("zoomNow").toReal(), 1.44));
            QTest::wheelEvent(m_window, at, QPoint(0, -120), QPoint(), mods);
            QTRY_VERIFY2(qFuzzyCompare(call("zoomNow").toReal(), 1.2),
                         "the wheel did not zoom back out once zoomed in");
            for (int i = 0; i < 3; ++i)
                QTest::wheelEvent(m_window, at, QPoint(0, -120), QPoint(), mods);
            QTRY_COMPARE(call("zoomNow").toReal(), 1.0);
            QCOMPARE(call("contentX").toReal(), 0.0);
            QCOMPARE(call("contentY").toReal(), 0.0);
            QVERIFY2(!call("pannable").toBool(), "fit did not recentre");
        }
    }

    void theWheelZoomKeepsThePointUnderTheCursor()
    {
        openZoomFixture();
        QVERIFY(QMetaObject::invokeMethod(m_root, "setZoom",
                                          Q_ARG(QVariant, QVariant(3.0))));
        QCoreApplication::processEvents();
        QTRY_VERIFY(call("pannable").toBool());
        QVERIFY(call("centreContent").toBool());
        QCoreApplication::processEvents();
        const QPointF at(m_window->width() / 2.0 + 120,
                         m_window->height() / 2.0 - 90);
        for (int delta : { -120, -120, 120 }) {
            QVariant before;
            QMetaObject::invokeMethod(m_root, "imagePointAt",
                                      Q_RETURN_ARG(QVariant, before),
                                      Q_ARG(QVariant, at.x()), Q_ARG(QVariant, at.y()));
            const qreal z0 = call("zoomNow").toReal();
            QTest::wheelEvent(m_window, at, QPoint(0, delta));
            QTRY_VERIFY(call("zoomNow").toReal() != z0);
            QVariant after;
            QMetaObject::invokeMethod(m_root, "imagePointAt",
                                      Q_RETURN_ARG(QVariant, after),
                                      Q_ARG(QVariant, at.x()), Q_ARG(QVariant, at.y()));
            const QPointF b = before.toPointF();
            const QPointF a = after.toPointF();
            QVERIFY2(qAbs(a.x() - b.x()) < 0.5 && qAbs(a.y() - b.y()) < 0.5,
                     qPrintable(QStringLiteral("(%1,%2) moved to (%3,%4)")
                                    .arg(b.x()).arg(b.y()).arg(a.x()).arg(a.y())));
        }
    }

    void theWheelStopsAtTheMaximumZoom()
    {
        openZoomFixture();
        const qreal max = call("maxZoom").toReal();
        QVERIFY(QMetaObject::invokeMethod(m_root, "setZoom",
                                          Q_ARG(QVariant, QVariant(max / 1.1))));
        QCoreApplication::processEvents();
        QTRY_VERIFY(call("pannable").toBool());
        const QPointF centre(m_window->width() / 2.0, m_window->height() / 2.0);
        for (int i = 0; i < 3; ++i)
            QTest::wheelEvent(m_window, centre, QPoint(0, 120));
        QTRY_COMPARE(call("zoomNow").toReal(), max);
    }

    void aTouchpadScrollPansAndNeverZooms()
    {
        openZoomFixture();
        QMetaObject::invokeMethod(m_root, "fitView");
        QCoreApplication::processEvents();
        QTRY_COMPARE(call("zoomNow").toReal(), 1.0);
        const QPointF centre(m_window->width() / 2.0, m_window->height() / 2.0);
        QTest::wheelEvent(m_window, centre, QPoint(0, 0), QPoint(0, 30));
        QCoreApplication::processEvents();
        QCOMPARE(call("zoomNow").toReal(), 1.0);

        QVERIFY(QMetaObject::invokeMethod(m_root, "setZoom",
                                          Q_ARG(QVariant, QVariant(3.0))));
        QCoreApplication::processEvents();
        QTRY_VERIFY(call("pannable").toBool());
        QVERIFY(call("centreContent").toBool());
        QCoreApplication::processEvents();
        const qreal y0 = call("contentY").toReal();
        QTest::wheelEvent(m_window, centre, QPoint(0, 0), QPoint(0, -30));
        QCoreApplication::processEvents();
        QTRY_COMPARE(call("contentY").toReal(), y0 + 30.0);
        QCOMPARE(call("zoomNow").toReal(), 3.0);
    }

    void aHighResolutionWheelZoomsInSmallSteps()
    {
        openZoomFixture();
        QMetaObject::invokeMethod(m_root, "fitView");
        QCoreApplication::processEvents();
        QTRY_COMPARE(call("zoomNow").toReal(), 1.0);
        const QPointF centre(m_window->width() / 2.0, m_window->height() / 2.0);
        for (int i = 0; i < 8; ++i)
            QTest::wheelEvent(m_window, centre, QPoint(0, 15));
        QTRY_VERIFY2(qFuzzyCompare(call("zoomNow").toReal(), 1.2),
                     qPrintable(QStringLiteral("eight 15-unit steps reached %1, not "
                                               "one notch").arg(call("zoomNow").toReal())));
        for (int i = 0; i < 8; ++i)
            QTest::wheelEvent(m_window, centre, QPoint(0, -15));
        QTRY_COMPARE(call("zoomNow").toReal(), 1.0);
    }

    // Qt's Wayland plugin hands a mouse wheel to Qt Quick from a TouchPad device
    // when the compositor offers pointer gestures (KDE Plasma does).
    void aWheelFromAWaylandStyleTouchPadDeviceStillZooms()
    {
        openZoomFixture();
        QMetaObject::invokeMethod(m_root, "fitView");
        QCoreApplication::processEvents();
        QTRY_COMPARE(call("zoomNow").toReal(), 1.0);
        static QPointingDevice *pad =
            QTest::createTouchDevice(QInputDevice::DeviceType::TouchPad);
        const QPointF centre(m_window->width() / 2.0, m_window->height() / 2.0);
        const auto send = [&](int dy) {
            QWheelEvent ev(centre, m_window->mapToGlobal(centre), QPoint(),
                           QPoint(0, dy), Qt::NoButton, Qt::NoModifier,
                           Qt::NoScrollPhase, false, Qt::MouseEventNotSynthesized,
                           pad);
            QCoreApplication::sendEvent(m_window, &ev);
            QCoreApplication::processEvents();
        };
        send(120);
        QTRY_VERIFY2(qFuzzyCompare(call("zoomNow").toReal(), 1.2),
                     "a wheel from a TouchPad-typed device did not zoom at fit");
        send(-120);
        QTRY_COMPARE(call("zoomNow").toReal(), 1.0);
    }

    void aWheelFromATouchPadTypedDeviceStepsTheStripByWholeCells()
    {
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "openAt", Q_ARG(QVariant, QVariant(manyEntries(40))),
            Q_ARG(QVariant, QVariant(0))));
        QQuickItem *strip = m_window->findChild<QQuickItem *>(
            QStringLiteral("viewerThumbnailStrip"));
        QVERIFY(strip);
        QTRY_VERIFY(strip->opacity() > 0.99);
        QTRY_VERIFY(!strip->property("moving").toBool());
        const qreal cell = strip->property("cell").toReal();
        const qreal x0 = strip->property("contentX").toReal();
        const qreal zoom0 = call("zoomNow").toReal();
        static QPointingDevice *pad =
            QTest::createTouchDevice(QInputDevice::DeviceType::TouchPad);
        const QPointF at = strip->mapToScene(
            QPointF(strip->width() / 2, strip->height() / 2));
        const auto send = [&](int dy) {
            QWheelEvent ev(at, m_window->mapToGlobal(at), QPoint(), QPoint(0, dy),
                           Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false,
                           Qt::MouseEventNotSynthesized, pad);
            QCoreApplication::sendEvent(m_window, &ev);
            QCoreApplication::processEvents();
        };
        send(-120);
        QCOMPARE(strip->property("contentX").toReal(), x0 + cell);
        // A high-resolution wheel's eighth-notches add up to one cell.
        for (int i = 0; i < 8; ++i)
            send(-15);
        QCOMPARE(strip->property("contentX").toReal(), x0 + 2 * cell);
        QCOMPARE(call("zoomNow").toReal(), zoom0);
    }

    void steppingAcrossTheWindowEdgeStaysBounded()
    {
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString room = QStringLiteral("!general:mock.local");
        const int before = m_controller->timeline()->imageEntries().size();
        for (int i = 0; i < 120; ++i)
            mock->appendEventForTest(room, windowImage(QStringLiteral("$perfA%1").arg(i)));
        QTRY_VERIFY(m_controller->timeline()->imageEntries().size() >= before + 120);

        QVERIFY(QMetaObject::invokeMethod(
            m_root, "openFor", Q_ARG(QVariant, QStringLiteral("$perfA60")),
            Q_ARG(QVariant, QString())));
        QVERIFY(call("isOpen").toBool());
        QCOMPARE(call("currentKey").toString(), QStringLiteral("$perfA60"));

        for (int i = 0; i < 40; ++i)
            QTest::keyClick(m_window, Qt::Key_Right);
        QCOMPARE(call("currentKey").toString(), QStringLiteral("$perfA100"));
        QCoreApplication::processEvents();

        QElapsedTimer timer;
        timer.start();
        QTest::keyClick(m_window, Qt::Key_Right);
        QCoreApplication::processEvents();
        const qint64 crossingMs = timer.elapsed();
        qInfo("perf-media-viewer step-cross-window-edge %lld ms",
              static_cast<long long>(crossingMs));
        QCOMPARE(call("currentKey").toString(), QStringLiteral("$perfA101"));
        QVERIFY2(call("entryCount").toInt() <= 81,
                 qPrintable(QStringLiteral("crossing built %1 entries")
                                .arg(call("entryCount").toInt())));
        QVERIFY2(crossingMs < 2000,
                 qPrintable(QStringLiteral("crossing the window edge took %1 ms")
                                .arg(crossingMs)));
    }

    void openingPagingZoomingAndClosingStayWithinBudget()
    {
        const auto measured = [](const char *label, const auto &act) {
            QElapsedTimer timer;
            timer.start();
            act();
            QCoreApplication::processEvents();
            const qint64 ms = timer.elapsed();
            qInfo("perf-media-viewer %s %lld ms", label,
                  static_cast<long long>(ms));
            return ms;
        };

        bool invoked = false;
        qint64 ms = measured("openAt-300", [&] {
            invoked = QMetaObject::invokeMethod(
                m_root, "openAt", Q_ARG(QVariant, QVariant(manyEntries(300))),
                Q_ARG(QVariant, QVariant(150)));
        });
        QVERIFY(invoked);
        QVERIFY2(ms < 2000,
                 qPrintable(QStringLiteral("openAt-300 took %1 ms").arg(ms)));
        QVERIFY(call("isOpen").toBool());
        QCOMPARE(call("entryCount").toInt(), 300);

        ms = measured("step-right", [&] { QTest::keyClick(m_window, Qt::Key_Right); });
        QVERIFY2(ms < 2000,
                 qPrintable(QStringLiteral("step-right took %1 ms").arg(ms)));
        QCOMPARE(call("currentIndex").toInt(), 151);

        ms = measured("zoom-in-key", [&] { QTest::keyClick(m_window, Qt::Key_Plus); });
        QVERIFY2(ms < 2000,
                 qPrintable(QStringLiteral("zoom-in-key took %1 ms").arg(ms)));

        ms = measured("close-escape", [&] { QTest::keyClick(m_window, Qt::Key_Escape); });
        QVERIFY2(ms < 2000,
                 qPrintable(QStringLiteral("close-escape took %1 ms").arg(ms)));
        QVERIFY2(!call("isOpen").toBool(), "Escape did not close the viewer");

        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString room = QStringLiteral("!general:mock.local");
        const int before = m_controller->timeline()->imageEntries().size();
        for (int i = 0; i < 120; ++i)
            mock->appendEventForTest(room, windowImage(QStringLiteral("$perfB%1").arg(i)));
        QTRY_VERIFY(m_controller->timeline()->imageEntries().size() >= before + 120);

        ms = measured("openFor-windowed", [&] {
            invoked = QMetaObject::invokeMethod(
                m_root, "openFor", Q_ARG(QVariant, QStringLiteral("$perfB60")),
                Q_ARG(QVariant, QString()));
        });
        QVERIFY(invoked);
        QVERIFY2(ms < 2000,
                 qPrintable(QStringLiteral("openFor-windowed took %1 ms").arg(ms)));
        QVERIFY(call("isOpen").toBool());
        QVERIFY(call("windowed").toBool());
        QCOMPARE(call("currentKey").toString(), QStringLiteral("$perfB60"));
        QVERIFY2(call("entryCount").toInt() <= 81,
                 qPrintable(QStringLiteral("openFor built %1 entries")
                                .arg(call("entryCount").toInt())));

        ms = measured("step-right-windowed",
                      [&] { QTest::keyClick(m_window, Qt::Key_Right); });
        QVERIFY2(ms < 2000,
                 qPrintable(QStringLiteral("step-right-windowed took %1 ms").arg(ms)));
        QCOMPARE(call("currentKey").toString(), QStringLiteral("$perfB61"));

        QVERIFY(QMetaObject::invokeMethod(
            m_root, "fitTo", Q_ARG(QVariant, QVariant(4000)),
            Q_ARG(QVariant, QVariant(4000))));
        QCoreApplication::processEvents();
        QMetaObject::invokeMethod(m_root, "fitView");
        QCoreApplication::processEvents();
        QTRY_COMPARE(call("zoomNow").toReal(), 1.0);

        ms = measured("zoom-plus-windowed",
                      [&] { QTest::keyClick(m_window, Qt::Key_Plus); });
        QVERIFY2(ms < 2000,
                 qPrintable(QStringLiteral("zoom-plus-windowed took %1 ms").arg(ms)));
        QTRY_VERIFY(call("zoomNow").toReal() > 1.0);

        ms = measured("zoom-minus-windowed",
                      [&] { QTest::keyClick(m_window, Qt::Key_Minus); });
        QVERIFY2(ms < 2000,
                 qPrintable(QStringLiteral("zoom-minus-windowed took %1 ms").arg(ms)));
        QTRY_COMPARE(call("zoomNow").toReal(), 1.0);

        ms = measured("close-windowed",
                      [&] { QTest::keyClick(m_window, Qt::Key_Escape); });
        QVERIFY2(ms < 2000,
                 qPrintable(QStringLiteral("close-windowed took %1 ms").arg(ms)));
        QVERIFY2(!call("isOpen").toBool(), "Escape did not close the viewer");
    }

    void thumbnailTapWheelScrollAndVideoEntryStayBounded()
    {
        const auto measured = [](const char *label, const auto &act) {
            QElapsedTimer timer;
            timer.start();
            act();
            QCoreApplication::processEvents();
            const qint64 ms = timer.elapsed();
            qInfo("perf-media-viewer %s %lld ms", label,
                  static_cast<long long>(ms));
            return ms;
        };

        QVERIFY(QMetaObject::invokeMethod(
            m_root, "openAt", Q_ARG(QVariant, QVariant(manyEntries(40))),
            Q_ARG(QVariant, QVariant(0))));
        QVERIFY(call("isOpen").toBool());
        QCOMPARE(call("currentKey").toString(), QStringLiteral("$e0"));

        auto *strip = m_window->findChild<QQuickItem *>(
            QStringLiteral("viewerThumbnailStrip"));
        QVERIFY(strip);
        QTRY_VERIFY(strip->isVisible());
        QTRY_VERIFY(strip->opacity() > 0.99);
        auto *content = strip->property("contentItem").value<QQuickItem *>();
        QVERIFY(content);
        QQuickItem *third = nullptr;
        const auto findThird = [content]() -> QQuickItem * {
            for (QQuickItem *thumb : content->childItems()) {
                const QVariant idx = thumb->property("index");
                if (idx.isValid() && idx.toInt() == 2 && thumb->width() > 0)
                    return thumb;
            }
            return nullptr;
        };
        QTRY_VERIFY2((third = findThird()) != nullptr,
                     "no delegate for the third thumbnail");
        const QPointF tapAt = third->mapToScene(
            QPointF(third->width() / 2, third->height() / 2));

        qint64 ms = measured("thumbnail-tap", [&] {
            QTest::mouseClick(m_window, Qt::LeftButton, Qt::NoModifier,
                              tapAt.toPoint());
        });
        QVERIFY2(ms < 2000,
                 qPrintable(QStringLiteral("thumbnail-tap took %1 ms").arg(ms)));
        QVERIFY2(call("isOpen").toBool(),
                 "tapping a thumbnail closed the viewer");
        QCOMPARE(call("currentKey").toString(), QStringLiteral("$e2"));

        const qreal cell = strip->property("cell").toReal();
        const qreal x0 = strip->property("contentX").toReal();
        const qreal zoom0 = call("zoomNow").toReal();
        const QPointF wheelAt = strip->mapToScene(
            QPointF(strip->width() / 2, strip->height() / 2));
        ms = measured("strip-wheel", [&] {
            QTest::wheelEvent(m_window, wheelAt, QPoint(0, -120));
        });
        QVERIFY2(ms < 2000,
                 qPrintable(QStringLiteral("strip-wheel took %1 ms").arg(ms)));
        QTRY_COMPARE(strip->property("contentX").toReal(), x0 + cell);
        QCOMPARE(call("zoomNow").toReal(), zoom0);
        QVERIFY(call("isOpen").toBool());

        QVariantMap video = historyEntry(QStringLiteral("$perfVideo"));
        video.insert(QStringLiteral("kind"), QStringLiteral("video"));
        video.insert(QStringLiteral("mime"), QStringLiteral("video/mp4"));
        video.insert(QStringLiteral("isImage"), false);
        video.insert(QStringLiteral("isVideo"), true);
        video.insert(QStringLiteral("isVisual"), true);
        video.insert(QStringLiteral("thumbAvailable"), true);
        const QVariantList withVideo{video,
                                     historyEntry(QStringLiteral("$perfStill"))};
        bool invoked = false;
        ms = measured("open-video-entry", [&] {
            invoked = QMetaObject::invokeMethod(
                m_root, "openAt", Q_ARG(QVariant, QVariant(withVideo)),
                Q_ARG(QVariant, QVariant(0)));
        });
        QVERIFY(invoked);
        QVERIFY2(ms < 2000,
                 qPrintable(QStringLiteral("open-video-entry took %1 ms").arg(ms)));
        QVERIFY(call("isOpen").toBool());
        QCOMPARE(call("currentKey").toString(), QStringLiteral("$perfVideo"));

        ms = measured("step-from-video-entry",
                      [&] { QTest::keyClick(m_window, Qt::Key_Right); });
        QVERIFY2(ms < 2000,
                 qPrintable(QStringLiteral("step-from-video-entry took %1 ms")
                                .arg(ms)));
        QCOMPARE(call("currentKey").toString(), QStringLiteral("$perfStill"));

        ms = measured("close-video-entry",
                      [&] { QTest::keyClick(m_window, Qt::Key_Escape); });
        QVERIFY2(ms < 2000,
                 qPrintable(QStringLiteral("close-video-entry took %1 ms").arg(ms)));
        QVERIFY2(!call("isOpen").toBool(), "Escape did not close the viewer");
    }

private:
    void openZoomFixture()
    {
        const QVariantList history = { historyEntry(QStringLiteral("$a")),
                                       historyEntry(QStringLiteral("$b")) };
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "openAt", Q_ARG(QVariant, QVariant(history)),
            Q_ARG(QVariant, QVariant(0))));
        QVERIFY(call("isOpen").toBool());
        QVERIFY(QMetaObject::invokeMethod(
            m_root, "fitTo", Q_ARG(QVariant, QVariant(4000)),
            Q_ARG(QVariant, QVariant(4000))));
        QCoreApplication::processEvents();
    }

    QTemporaryDir m_configHome;
};

QTEST_MAIN(MediaViewerNavigationQmlTest)
#include "MediaViewerNavigationQmlTest.moc"
