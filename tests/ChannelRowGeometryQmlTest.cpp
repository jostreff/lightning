
#include <QtTest/QtTest>

#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlError>
#include <QQuickItem>
#include <QQuickWindow>
#include <QDir>
#include <QSet>
#include <QQmlExpression>
#include <QImage>
#include <QScopeGuard>
#include <QFont>
#include <QScopeGuard>

#include <algorithm>
#include <cmath>
#include <memory>

namespace {

QVariant themeValue(QObject *scope, const QString &js)
{
    QQmlExpression e(qmlContext(scope), nullptr, js);
    const QVariant v = e.evaluate();
    if (e.hasError())
        qWarning("%s", qPrintable(e.error().toString()));
    return v;
}

QColor asColor(const QVariant &v)
{
    return v.metaType() == QMetaType::fromType<QColor>() ? v.value<QColor>()
                                                         : QColor(v.toString());
}

double lstar(const QColor &c)
{
    auto lin = [](double v) {
        return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4);
    };
    const double y = 0.2126 * lin(c.redF()) + 0.7152 * lin(c.greenF())
                     + 0.0722 * lin(c.blueF());
    return y <= 0.008856 ? y * 903.3 : 116.0 * std::cbrt(y) - 16.0;
}

double contrastOf(const QColor &a, const QColor &b)
{
    auto lum = [](const QColor &c) {
        auto lin = [](double v) {
            return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4);
        };
        return 0.2126 * lin(c.redF()) + 0.7152 * lin(c.greenF())
               + 0.0722 * lin(c.blueF());
    };
    const double la = lum(a), lb = lum(b);
    return (std::max(la, lb) + 0.05) / (std::min(la, lb) + 0.05);
}

}

class ChannelRowGeometryQmlTest : public QObject
{
    Q_OBJECT

private:
    struct Harness {
        // Declared first so it is destroyed last: the warnings lambda holds a
        // reference and the engine can emit during teardown.
        QStringList warnings;
        // The engine's root context holds this, so it must outlive the engine.
        std::unique_ptr<QObject> appStub;
        std::unique_ptr<QQmlEngine> engine;
        std::unique_ptr<QQuickWindow> window;
        std::unique_ptr<QObject> rootOwner;
        QQuickItem *root = nullptr;
        QQuickItem *loader = nullptr;

        QQuickItem *item() const
        {
            return loader ? loader->property("item").value<QQuickItem *>()
                          : nullptr;
        }
    };

    bool build(Harness &h, const QString &body, bool withAppStub = false)
    {
        h.engine = std::make_unique<QQmlEngine>();
        connect(h.engine.get(), &QQmlEngine::warnings, this,
                [&h](const QList<QQmlError> &errors) {
                    for (const auto &e : errors)
                        h.warnings << e.toString();
                });
        if (withAppStub) {
            QQmlComponent stub(h.engine.get());
            stub.setData(QByteArrayLiteral(R"(
import QtQuick
QtObject {
    property QtObject roomList: QtObject {
        property bool roomFavouritesSupported: true
        function isRoomArchived(roomId) { return false }
    }
    property QtObject roomInfo: QtObject {
        property string roomId: ""
        property bool canInvite: false
    }
}
)"),
                         QUrl(QStringLiteral("qrc:/channelrowtest-appstub.qml")));
            if (!stub.errors().isEmpty()) {
                qWarning("%s", qPrintable(stub.errorString()));
                return false;
            }
            h.appStub.reset(stub.create());
            if (!h.appStub)
                return false;
            h.engine->rootContext()->setContextProperty(
                QStringLiteral("app"), h.appStub.get());
        }
        QQmlComponent component(h.engine.get());
        const QString source = QStringLiteral(R"(
import QtQuick
import QtQuick.Controls
import MatrixClient
Item {
    id: outer
    objectName: "outer"
    width: 300
    height: 600
    // The presenter's delegate shape: a Loader given the list's WIDTH and no
    // height at all, so its height is whatever the loaded row reports.
    Loader {
        id: rowLoader
        objectName: "rowLoader"
        width: outer.width
        sourceComponent: rowComponent
    }
    Component {
        id: rowComponent
        %1
    }
}
)").arg(body);
        component.setData(source.toUtf8(),
                          QUrl(QStringLiteral("qrc:/channelrowtest.qml")));
        if (!component.errors().isEmpty()) {
            qWarning("%s", qPrintable(component.errorString()));
            return false;
        }
        h.rootOwner.reset(component.create());
        h.root = qobject_cast<QQuickItem *>(h.rootOwner.get());
        if (!h.root)
            return false;
        h.loader = h.root->findChild<QQuickItem *>(QStringLiteral("rowLoader"));
        if (!h.loader)
            return false;

        h.window = std::make_unique<QQuickWindow>();
        h.window->resize(400, 700);
        h.root->setParentItem(h.window->contentItem());
        h.window->show();
        QCoreApplication::processEvents();
        h.loader->polish();
        QCoreApplication::processEvents();
        return true;
    }

    void checkRowHasGeometry(const QString &body, const char *label)
    {
        Harness h;
        QVERIFY2(build(h, body), label);
        QQuickItem *row = h.item();
        QVERIFY2(row != nullptr, label);
        QVERIFY2(row->height() > 0,
                 qPrintable(QStringLiteral("%1: row height is %2 — a row with "
                                           "no height stacks every other row "
                                           "on top of it at y=0")
                                .arg(QLatin1String(label))
                                .arg(row->height())));
        QCOMPARE(h.loader->height(), row->height());
        QCOMPARE(row->width(), 300.0);
        for (const QString &warning : h.warnings)
            QVERIFY2(!warning.contains(QStringLiteral("Unable to assign")),
                     qPrintable(warning));
    }

    static QQuickItem *threadBadgeOf(QQuickItem *row)
    {
        return row->findChild<QQuickItem *>(QStringLiteral("threadUnreadBadge"));
    }

    QString fxName = QStringLiteral("Room");
    QString fxNetworkLabel;
    bool fxBadges = true;
    bool fxCompact = false;
    int fxWidth = 300;
    QString fxJoinRule;
    QString fxColorKey = QStringLiteral("!r:x");
    bool fxRawUnread = false;

    struct ClassicRow {
        QStringList warnings;
        std::unique_ptr<QObject> appStub;
        std::unique_ptr<QQmlEngine> engine;
        std::unique_ptr<QQuickWindow> window;
        std::unique_ptr<QObject> rootOwner;
        QQuickItem *row = nullptr;
    };

    bool buildClassicRow(ClassicRow &h, int unread, int highlight, int kind,
                         const QString &membership = QStringLiteral("joined"),
                         bool direct = false,
                         const QString &inviter = QString())
    {
        h.engine = std::make_unique<QQmlEngine>();
        connect(h.engine.get(), &QQmlEngine::warnings, this,
                [&h](const QList<QQmlError> &errors) {
                    for (const auto &e : errors)
                        h.warnings << e.toString();
                });
        QQmlComponent stub(h.engine.get());
        stub.setData(QStringLiteral(R"(
import QtQuick
QtObject {
    property QtObject settings: QtObject {
        property bool showBridgeBadges: %1
        property bool compactRoomList: %2
        signal roomNotificationModeChanged(string roomId)
        property string clockTimeFormat: "HH:mm"
        function roomNotificationMode(id) { return 0 }
    }
    property QtObject discovery: QtObject { function cancelKnock(id) {} }
    property QtObject roomInfo: QtObject {
        property int mutualSummaryRevision: 0
        function mutualRoomHint(id) {
            return id === "@bk010:x" ? "2 room(s) in common" : ""
        }
    }
    property QtObject presence: QtObject {
        property int revision: 0
        property int sessionEpoch: 0
        function stateFor(u) { return "online" }
        function infoFor(u) { return ({ state: "online" }) }
        function watch(u) {}
        function unwatch(u) {}
    }
    function textFontWithEmoji(f) { return f }
}
)").arg(fxBadges ? QStringLiteral("true") : QStringLiteral("false"), fxCompact ? QStringLiteral("true") : QStringLiteral("false")).toUtf8(),
                     QUrl(QStringLiteral("qrc:/classicrow-appstub.qml")));
        if (!stub.errors().isEmpty()) {
            qWarning("%s", qPrintable(stub.errorString()));
            return false;
        }
        h.appStub.reset(stub.create());
        h.engine->rootContext()->setContextProperty(QStringLiteral("app"),
                                                    h.appStub.get());
        QQmlComponent component(h.engine.get());
        const QString source = QStringLiteral(R"(
import QtQuick
import MatrixClient
Item {
    width: %9
    height: 200
    ListView {
        objectName: "list"
        anchors.fill: parent
        model: ListModel {
            ListElement { roomId: "!r:x"; name: "%7"; membership: "%4"
                          hasUnread: true; markedUnread: false
                          unreadCount: %1; highlightCount: %2
                          threadUnreadKind: %3; isDirect: %5
                          lastMessagePreview: "hello"; lastActivity: 0
                          avatarUrl: ""; encrypted: false; isSpace: false
                          invitePending: false; inviter: "%6"; isFavourite: false
                          inviterUserId: "@bk010:x"
                          identityColorKey: "%11"; network: ""; networkLabel: "%8"
                          category: "conversation"; memberCount: 3
                          joinRule: "%10"; rawUnread: %12 }
        }
        delegate: RoomDelegate { width: %9 }
    }
}
)").arg(unread).arg(highlight).arg(kind)
         .arg(membership, direct ? QStringLiteral("true") : QStringLiteral("false"),
              inviter)
         .arg(fxName, fxNetworkLabel).arg(fxWidth).arg(fxJoinRule, fxColorKey)
         .arg(fxRawUnread ? QStringLiteral("true") : QStringLiteral("false"));
        component.setData(source.toUtf8(),
                          QUrl(QStringLiteral("qrc:/classicrow.qml")));
        if (!component.errors().isEmpty()) {
            qWarning("%s", qPrintable(component.errorString()));
            return false;
        }
        h.rootOwner.reset(component.create());
        auto *root = qobject_cast<QQuickItem *>(h.rootOwner.get());
        if (!root)
            return false;
        h.window = std::make_unique<QQuickWindow>();
        h.window->resize(400, 300);
        root->setParentItem(h.window->contentItem());
        h.window->show();
        QCoreApplication::processEvents();
        auto *list = root->findChild<QQuickItem *>(QStringLiteral("list"));
        if (!list)
            return false;
        QQuickItem *content = list->property("contentItem").value<QQuickItem *>();
        const auto kids = content->childItems();
        for (QQuickItem *k : kids) {
            if (k->property("showGroupDivider").isValid()) {
                h.row = k;
                break;
            }
        }
        return h.row != nullptr;
    }

    struct Lobby {
        QStringList warnings;
        std::unique_ptr<QObject> appStub;
        std::unique_ptr<QQmlEngine> engine;
        std::unique_ptr<QQuickWindow> window;
        std::unique_ptr<QObject> rootOwner;
        QQuickItem *root = nullptr;
        QQuickItem *lobby = nullptr;
        QQuickItem *column = nullptr;
    };

    static QString lobbyFixture(bool subspaceCollapsed, bool withVoz = true)
    {
        // Topics include markup on purpose: it must render as text. The href is
        // unquoted and scheme-less on purpose: moc 6.11 does not parse C++ raw
        // strings, and an escaped quote or a "//" inside this one made it drop
        // the whole class (empty .moc).
        return QStringLiteral(R"([
          { sectionId: "!home:x", isRoot: true, roomId: "!home:x", name: "",
            selectable: false, roomCount: 3, spaceCount: 0, matchCount: 3,
            unreadTotal: 2, highlightTotal: 0, hasUnread: true,
            collapsed: false,
            rows: [
              { roomId: "!general:x", parentId: "!home:x", name: "General",
                topic: "Say hello, introduce yourself and read the rules first",
                joined: true, isSpace: false, suggested: true, members: 128,
                hasUnread: true, unreadCount: 2, highlightCount: 0,
                membership: "joined", selectable: true },
              { roomId: "!rules:x", parentId: "!home:x",
                name: "A rather long room name that should elide before the badges",
                topic: "<b>bold</b> <a href=evil.example>link</a> <img src=x>",
                joined: true, isSpace: false, suggested: false, members: 12,
                membership: "joined", selectable: true },
              { roomId: "!offer:x", parentId: "!home:x", name: "Unjoined room",
                topic: "Visible before joining", joined: false, isSpace: false,
                members: 7, membership: "", joinRule: "public",
                via: ["x"], selectable: true }
            ] },
          { sectionId: "!subA:x", isRoot: false, roomId: "!subA:x",
            name: "Comunidade", selectable: true, suggested: true,
            roomCount: 2, spaceCount: 1, matchCount: 3, unreadTotal: 4,
            highlightTotal: 1, hasUnread: true, collapsed: %1,
            rows: %2 }%3
        ])")
            .arg(subspaceCollapsed ? QStringLiteral("true")
                                   : QStringLiteral("false"),
                 subspaceCollapsed ? QStringLiteral("[]") : QStringLiteral(R"([
              { roomId: "!a1:x", parentId: "!subA:x", name: "Off topic",
                topic: "Anything goes", joined: true, isSpace: false,
                members: 40, membership: "joined", selectable: false },
              { roomId: "!deep:x", parentId: "!subA:x", name: "Deep",
                topic: "", joined: true, isSpace: true, childCount: 3,
                membership: "joined", selectable: false },
              { roomId: "!a3:x", parentId: "!subA:x", name: "Voice lounge",
                topic: "Only via hierarchy", joined: false, isSpace: false,
                membership: "knocked", joinRule: "knock", selectable: false }
            ])"),
                 withVoz ? QStringLiteral(R"(,
          { sectionId: "!subB:x", isRoot: false, roomId: "!subB:x",
            name: "Voz", selectable: true, roomCount: 0, spaceCount: 0,
            matchCount: 0, unreadTotal: 0, highlightTotal: 0,
            hasUnread: false, collapsed: false, rows: [] })")
                         : QString());
    }

    bool buildLobby(Lobby &h, bool subspaceCollapsed, bool canManage = true,
                    int width = 600, const QString &extra = QString(),
                    bool rebuildOnFold = false)
    {
        h.engine = std::make_unique<QQmlEngine>();
        connect(h.engine.get(), &QQmlEngine::warnings, this,
                [&h](const QList<QQmlError> &errors) {
                    for (const auto &e : errors)
                        h.warnings << e.toString();
                });
        QQmlComponent component(h.engine.get());
        const QString source = QStringLiteral(R"(
import QtQuick
import MatrixClient
Rectangle {
    width: %1 + 40
    height: 1100
    color: AppTheme.background
    property string log: ""
    property bool rebuildOnFold: %4
    property var expandedData: %5
    property var foldedData: %6
    SpaceLobby {
        id: lobbyUnderTest
        objectName: "lobbyUnderTest"
        x: 20
        width: %1
        canManage: %2
        selectedIds: ({ "!general:x": true })
        sections: %3
        %7
        onOpenRoomRequested: (id) => parent.log += "open:" + id + ";"
        onOpenSpaceRequested: (id) => parent.log += "space:" + id + ";"
        onSelectionToggled: (id) => parent.log += "select:" + id + ";"
        onCollapseToggled: (id, c) => {
            parent.log += "fold:" + id + ":" + c + ";"
            if (parent.rebuildOnFold)
                lobbyUnderTest.sections = JSON.parse(JSON.stringify(
                    c ? parent.foldedData : parent.expandedData))
        }
        onJoinRequested: (id, via, sp) => parent.log += "join:" + id + ";"
    }
}
)")
            .arg(QString::number(width),
                 canManage ? QStringLiteral("true") : QStringLiteral("false"),
                 lobbyFixture(subspaceCollapsed),
                 rebuildOnFold ? QStringLiteral("true")
                               : QStringLiteral("false"),
                 lobbyFixture(false, true), lobbyFixture(true, false), extra);
        component.setData(source.toUtf8(),
                          QUrl(QStringLiteral("qrc:/lobbytest.qml")));
        if (!component.errors().isEmpty()) {
            qWarning("%s", qPrintable(component.errorString()));
            return false;
        }
        h.rootOwner.reset(component.create());
        h.root = qobject_cast<QQuickItem *>(h.rootOwner.get());
        if (!h.root)
            return false;
        h.lobby = h.root->findChild<QQuickItem *>(
            QStringLiteral("lobbyUnderTest"));
        if (!h.lobby)
            return false;
        h.window = std::make_unique<QQuickWindow>();
        h.window->resize(int(h.root->width()), int(h.root->height()));
        h.root->setParentItem(h.window->contentItem());
        h.window->show();
        for (int i = 0; i < 4; ++i) {
            QCoreApplication::processEvents();
            h.lobby->polish();
        }
        h.window->requestActivate();
        return QTest::qWaitForWindowExposed(h.window.get());
    }

    // SpaceLobby as TimelinePane hosts it: fillWidth in a centred ColumnLayout
    // column (the Space home column), with the guide panel's manager granting
    // edit/propose/review so every guide-header button is visible.
    bool buildLobbyInColumn(Lobby &h, int windowWidth, int columnWidth)
    {
        h.engine = std::make_unique<QQmlEngine>();
        connect(h.engine.get(), &QQmlEngine::warnings, this,
                [&h](const QList<QQmlError> &errors) {
                    for (const auto &e : errors)
                        h.warnings << e.toString();
                });
        QQmlComponent stub(h.engine.get());
        stub.setData(QByteArrayLiteral(R"(
import QtQuick
QtObject {
    property QtObject settings: QtObject {
        signal roomNotificationModeChanged(string roomId)
        function roomNotificationMode(id) { return 0 }
    }
    property QtObject mediaBridge: QtObject {}
    property QtObject spaces: QtObject {
        property string activeSpaceId: "!s:x"
        property string communityRoomId: "!s:x"
        property bool communityBusy: false
        property string communityMessage: ""
        property var communityState: ({
            guide: { welcome: "", rules: "", rooms: [], links: [] },
            can_edit_guide: true, can_propose: true, can_review: true,
            can_enable: true, proposals: [] })
        property var communityReview: ({})
        signal communityChanged()
        function loadCommunity(id) {}
        function communityAction(action, payload) {}
        function invalidateCommunityReview() {}
        function guideRooms(sections) { return [] }
        function audiencePreview(rule, history, allowed) { return "" }
        function spaceMembershipUncertain(id) { return false }
    }
}
)"), QUrl(QStringLiteral("qrc:/lobbycolumn-appstub.qml")));
        if (!stub.errors().isEmpty()) {
            qWarning("%s", qPrintable(stub.errorString()));
            return false;
        }
        h.appStub.reset(stub.create());
        if (!h.appStub)
            return false;
        h.engine->rootContext()->setContextProperty(QStringLiteral("app"),
                                                    h.appStub.get());
        QQmlComponent component(h.engine.get());
        const QString source = QStringLiteral(R"(
import QtQuick
import QtQuick.Layouts
import MatrixClient
Rectangle {
    width: %1
    height: 1100
    color: AppTheme.background
    ColumnLayout {
        objectName: "narrowColumn"
        x: (%1 - %2) / 2
        y: 20
        width: %2
        height: 1000
        SpaceLobby {
            id: lobbyUnderTest
            objectName: "lobbyUnderTest"
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            canManage: true
            selectedIds: ({ "!general:x": true })
            sections: %3
        }
    }
}
)").arg(windowWidth).arg(columnWidth).arg(lobbyFixture(false));
        component.setData(source.toUtf8(),
                          QUrl(QStringLiteral("qrc:/lobbycolumntest.qml")));
        if (!component.errors().isEmpty()) {
            qWarning("%s", qPrintable(component.errorString()));
            return false;
        }
        h.rootOwner.reset(component.create());
        h.root = qobject_cast<QQuickItem *>(h.rootOwner.get());
        if (!h.root)
            return false;
        h.lobby = h.root->findChild<QQuickItem *>(
            QStringLiteral("lobbyUnderTest"));
        h.column = h.root->findChild<QQuickItem *>(
            QStringLiteral("narrowColumn"));
        if (!h.lobby || !h.column)
            return false;
        h.window = std::make_unique<QQuickWindow>();
        h.window->resize(windowWidth, 1100);
        h.root->setParentItem(h.window->contentItem());
        h.window->show();
        for (int i = 0; i < 4; ++i) {
            QCoreApplication::processEvents();
            h.lobby->polish();
        }
        h.window->requestActivate();
        return QTest::qWaitForWindowExposed(h.window.get());
    }

    static QQuickItem *buttonByText(QQuickItem *item, const QString &text)
    {
        if (!item)
            return nullptr;
        bool isButton = false;
        for (const QMetaObject *meta = item->metaObject(); meta;
             meta = meta->superClass()) {
            if (QByteArray(meta->className()).contains("AbstractButton")) {
                isButton = true;
                break;
            }
        }
        if (isButton && item->isVisible()
            && item->property("text").toString() == text)
            return item;
        for (QQuickItem *child : item->childItems()) {
            if (QQuickItem *hit = buttonByText(child, text))
                return hit;
        }
        return nullptr;
    }

    static void collect(QQuickItem *item, const QString &name,
                        QList<QQuickItem *> &out)
    {
        if (!item)
            return;
        if (item->objectName() == name && item->isVisible())
            out.append(item);
        for (QQuickItem *child : item->childItems())
            collect(child, name, out);
    }
    static QList<QQuickItem *> all(QQuickItem *root, const char *name)
    {
        QList<QQuickItem *> out;
        collect(root, QString::fromLatin1(name), out);
        std::sort(out.begin(), out.end(), [](QQuickItem *a, QQuickItem *b) {
            return a->mapToScene(QPointF()).y() < b->mapToScene(QPointF()).y();
        });
        return out;
    }
    static QRectF sceneRect(QQuickItem *it)
    {
        return it->mapRectToScene(QRectF(0, 0, it->width(), it->height()));
    }
    static bool contains(const QRectF &outer, const QRectF &inner)
    {
        const qreal e = 0.5;
        return inner.left() >= outer.left() - e
               && inner.right() <= outer.right() + e
               && inner.top() >= outer.top() - e
               && inner.bottom() <= outer.bottom() + e;
    }
    static QQuickItem *ancestorNamed(QQuickItem *it, const char *name)
    {
        for (QQuickItem *p = it ? it->parentItem() : nullptr; p;
             p = p->parentItem()) {
            if (p->objectName() == QLatin1String(name))
                return p;
        }
        return nullptr;
    }
    static QString attached(QQuickItem *it, const char *what)
    {
        QQmlExpression expr(qmlContext(it), it,
                            QStringLiteral("Accessible.%1")
                                .arg(QLatin1String(what)));
        return expr.evaluate().toString();
    }
    static QString nameOf(QQuickItem *row)
    {
        QList<QQuickItem *> names;
        collect(row, QStringLiteral("spaceLobbyRowName"), names);
        return names.isEmpty() ? QString()
                               : names.first()->property("text").toString();
    }
    static QQuickItem *sectionWithId(QQuickItem *root, const QString &id)
    {
        for (QQuickItem *sec : all(root, "spaceLobbySection")) {
            if (sec->property("modelData").toMap()
                    .value(QStringLiteral("sectionId")).toString() == id)
                return sec;
        }
        return nullptr;
    }
    static QQuickItem *firstIn(QQuickItem *root, const char *name)
    {
        QList<QQuickItem *> found;
        collect(root, QString::fromLatin1(name), found);
        return found.isEmpty() ? nullptr : found.first();
    }
    static bool runJs(Lobby &h, const QString &js)
    {
        QQmlExpression expr(qmlContext(h.root), h.root, js);
        expr.evaluate();
        QCoreApplication::processEvents();
        return !expr.hasError();
    }
    static QQuickItem *rowNamed(QQuickItem *root, const QString &name)
    {
        for (QQuickItem *row : all(root, "spaceUnifiedChildRow")) {
            if (nameOf(row) == name)
                return row;
        }
        return nullptr;
    }

    QQuickItem *buildSpaceMemberChip(Harness &h, const QString &name)
    {
        const QString body = QStringLiteral(R"(
        Item {
            height: 40
            SpaceMemberChip {
                objectName: "chip"
                modelData: ({ userId: "@someone:example.org",
                              displayName: "%1", avatarUrl: "" })
            }
        })").arg(name);
        if (!build(h, body) || !h.item())
            return nullptr;
        return h.item()->findChild<QQuickItem *>(QStringLiteral("chip"));
    }

private Q_SLOTS:
    void channelRowHasRealHeightInsideAWidthAssignedLoader()
    {
        checkRowHasGeometry(QStringLiteral(R"(
        ChannelDelegate {
            width: 300
            roomId: "!room:example.org"
            channelName: "general"
        })"),
                            "channel row");
    }

    void spaceFolderHeaderHasRealHeightInsideAWidthAssignedLoader()
    {
        checkRowHasGeometry(QStringLiteral(R"(
        ChannelCategoryHeader {
            width: 300
            headerId: "!space:example.org"
            headerName: "Engineering"
            showsAvatar: true
        })"),
                            "space folder header");
    }

    void groupHeaderHasRealHeightInsideAWidthAssignedLoader()
    {
        checkRowHasGeometry(QStringLiteral(R"(
        ChannelCategoryHeader {
            width: 300
            headerId: "@rooms"
            headerName: "Rooms"
        })"),
                            "group header");
    }

    void channelRowsFollowTheTextScale()
    {
        struct Case { const char *label; QString body; QString text; };
        const QList<Case> cases = {
            { "channel row", QStringLiteral(R"(
        ChannelDelegate { width: 300; roomId: "!r:example.org"
                          channelName: "scalecheck" })"),
              QStringLiteral("scalecheck") },
            { "group header", QStringLiteral(R"(
        ChannelCategoryHeader { width: 300; headerId: "@rooms"
                                headerName: "scalecheck" })"),
              QStringLiteral("scalecheck") },
            { "navigation row", QStringLiteral(R"(
        ChannelNavRow { width: 300; label: "scalecheck"; iconName: "home" })"),
              QStringLiteral("scalecheck") },
        };
        for (const Case &c : cases) {
            Harness h;
            QVERIFY2(build(h, c.body), c.label);
            QQmlExpression set(qmlContext(h.root), nullptr,
                               QStringLiteral("AppTheme.textScale = 1.4"));
            const auto restore = qScopeGuard([&h] {
                QQmlExpression undo(qmlContext(h.root), nullptr,
                                    QStringLiteral("AppTheme.textScale = 1.0"));
                undo.evaluate();
            });
            set.evaluate();
            QVERIFY2(!set.hasError(), qPrintable(set.error().toString()));
            QCoreApplication::processEvents();
            h.loader->polish();
            QCoreApplication::processEvents();
            QQuickItem *row = h.item();
            QVERIFY2(row, c.label);
            QQmlExpression px(qmlContext(h.root), nullptr,
                              QStringLiteral("AppTheme.%1")
                                  .arg(QLatin1String(
                                      QByteArray(c.label) == "group header"
                                          ? "textMeta"
                                          : "textBody")));
            const int scaledPx = px.evaluate().toInt();
            QVERIFY2(scaledPx > (QByteArray(c.label) == "group header" ? 12 : 14),
                     "the harness did not apply the text scale");
            QQuickItem *label = nullptr;
            const auto all = row->findChildren<QQuickItem *>();
            for (QQuickItem *it : all) {
                if (it->property("text").toString() == c.text) {
                    label = it;
                    break;
                }
            }
            QVERIFY2(label, c.label);
            QCOMPARE(label->property("font").value<QFont>().pixelSize(),
                     scaledPx);
            QVERIFY2(row->height() >= 2 * scaledPx,
                     qPrintable(QStringLiteral("%1: height %2 for a %3 px font")
                                    .arg(QLatin1String(c.label))
                                    .arg(row->height()).arg(scaledPx)));
            QVERIFY2(label->height() <= row->height(), c.label);
        }
    }

    void navigationRowsHaveRealHeightInsideAWidthAssignedLoader()
    {
        checkRowHasGeometry(QStringLiteral(R"(
        ChannelNavRow {
            width: 300
            label: "Lobby"
            iconName: "home"
        })"),
                            "lobby row");
        checkRowHasGeometry(QStringLiteral(R"(
        ChannelNavRow {
            width: 300
            label: "Message Search"
            iconName: "search"
        })"),
                            "message search row");
    }

    void aNavigationRowIsClickableAcrossItsHeight()
    {
        Harness h;
        QVERIFY(build(h, QStringLiteral(R"(
        ChannelNavRow {
            width: 300
            label: "Message Search"
            iconName: "search"
            property int clicks: 0
            onClicked: clicks += 1
        })")));
        QQuickItem *row = h.item();
        QVERIFY(row);
        QVERIFY(row->height() > 0);
        const QPointF centre =
            row->mapToScene(QPointF(row->width() / 2, row->height() / 2));
        QTest::mouseClick(h.window.get(), Qt::LeftButton, Qt::NoModifier,
                          centre.toPoint());
        QCoreApplication::processEvents();
        QCOMPARE(row->property("clicks").toInt(), 1);
    }

    void theGlobeMarksOnlyAPublicRoomThatIsNotADm()
    {
        struct Case { QString rule; bool direct; bool globe; };
        const QList<Case> cases{
            { QStringLiteral("public"), false, true },
            { QStringLiteral("public"), true, false },
            { QString(), false, false },
            { QStringLiteral("invite"), false, false },
            { QStringLiteral("knock"), false, false },
        };
        for (const Case &c : cases) {
            const QString tag = c.rule + (c.direct ? QStringLiteral(" dm") : QString());
            fxJoinRule = c.rule;
            ClassicRow row;
            QVERIFY2(buildClassicRow(row, 0, 0, 0, QStringLiteral("joined"), c.direct),
                     qPrintable(tag));
            auto *badge = row.row->findChild<QQuickItem *>(QStringLiteral("roomPublicBadge"));
            QVERIFY2(badge, qPrintable(tag));
            QCOMPARE(badge->isVisible(), c.globe);

            Harness h;
            QVERIFY2(build(h, QStringLiteral(R"(
        ChannelDelegate {
            width: 300
            roomId: "!room:example.org"
            channelName: "general"
            isDirect: %1
            joinRule: "%2"
        })").arg(c.direct ? QStringLiteral("true") : QStringLiteral("false"), c.rule)),
                     qPrintable(tag));
            auto *corner = h.item()->findChild<QQuickItem *>(QStringLiteral("channelAvatarBadge"));
            QVERIFY2(corner, qPrintable(tag));
            QCOMPARE(corner->property("active").toBool(), c.globe);
        }
        fxJoinRule.clear();
    }

    void theAvatarCornerMarksStayClearOfTheUnreadBadge()
    {
        struct Case { const char *label; bool direct; bool compact; int width; };
        const Case cases[] = {
            { "public room", false, false, 300 },
            { "public room narrow", false, false, 220 },
            { "public room compact", false, true, 220 },
            { "dm with presence", true, false, 300 },
            { "dm with presence compact", true, true, 220 },
        };
        const auto restore = qScopeGuard([this] {
            fxJoinRule.clear();
            fxColorKey = QStringLiteral("!r:x");
            fxCompact = false;
            fxWidth = 300;
        });
        QStringList failures;
        for (const Case &c : cases) {
            fxJoinRule = QStringLiteral("public");
            fxColorKey = c.direct ? QStringLiteral("@peer:x") : QStringLiteral("!r:x");
            fxCompact = c.compact;
            fxWidth = c.width;
            ClassicRow row;
            QVERIFY2(buildClassicRow(row, 12, 3, 0, QStringLiteral("joined"), c.direct),
                     c.label);
            QCoreApplication::processEvents();
            auto *globe = row.row->findChild<QQuickItem *>(QStringLiteral("roomPublicBadge"));
            auto *badge = row.row->findChild<QQuickItem *>(QStringLiteral("roomUnreadBadge"));
            auto *name = row.row->findChild<QQuickItem *>(QStringLiteral("roomNameLabel"));
            QQuickItem *presence = nullptr;
            for (auto *it : row.row->findChildren<QQuickItem *>())
                if (it->property("presenceState").isValid() && it->property("dotSize").isValid())
                    presence = it;
            QVERIFY2(globe && badge && name && presence, c.label);
            QTRY_VERIFY2(badge->isVisible(), c.label);
            if (globe->isVisible() == c.direct || presence->isVisible() != c.direct)
                failures << QStringLiteral("%1: globe %2 presence %3")
                                .arg(QLatin1String(c.label)).arg(globe->isVisible())
                                .arg(presence->isVisible());
            QQuickItem *mark = c.direct ? presence : globe;
            const auto inRow = [&](QQuickItem *i) {
                return QRectF(i->mapToItem(row.row, QPointF()), i->size());
            };
            const QRectF bounds(0, 0, row.row->width(), row.row->height());
            for (QQuickItem *i : { mark, badge, name }) {
                const QRectF r = inRow(i);
                if (!bounds.adjusted(-0.5, -0.5, 0.5, 0.5).contains(r))
                    failures << QStringLiteral("%1: %2 %3,%4 %5x%6 leaves the %7x%8 row")
                                    .arg(QLatin1String(c.label), i->objectName())
                                    .arg(r.x()).arg(r.y()).arg(r.width()).arg(r.height())
                                    .arg(bounds.width()).arg(bounds.height());
            }
            if (inRow(mark).intersects(inRow(badge)) || inRow(mark).intersects(inRow(name)))
                failures << QStringLiteral("%1: the avatar mark meets the badge or the name")
                                .arg(QLatin1String(c.label));
        }
        QVERIFY2(failures.isEmpty(), qPrintable(failures.join(QLatin1Char('\n'))));
    }

    void aChannelRowWithNoNameYetStillOccupiesItsRow()
    {
        checkRowHasGeometry(QStringLiteral(R"(
        ChannelDelegate {
            width: 300
            roomId: "!room:example.org"
        })"),
                            "nameless channel row");
    }

    // Medium (500) and Regular (400) render identically in most fonts;
    // unread must reach a weight that actually looks bold.
    void unreadChannelNameIsBoldNotJustMedium()
    {
        struct Case { const char *label; bool unread; int weight; };
        const Case cases[] = {
            { "read", false, int(QFont::Normal) },
            { "unread", true, int(QFont::Bold) },
        };
        for (const auto &c : cases) {
            Harness h;
            QVERIFY2(build(h, QStringLiteral(R"(
        ChannelDelegate {
            width: 300
            roomId: "!room:example.org"
            channelName: "general"
            hasUnread: %1
        })").arg(c.unread ? QStringLiteral("true") : QStringLiteral("false"))),
                     c.label);
            QQuickItem *row = h.item();
            QVERIFY2(row, c.label);
            auto *loader = row->findChild<QQuickItem *>(
                QStringLiteral("channelNameLoader"));
            QVERIFY2(loader, c.label);
            auto *nameItem = loader->property("item").value<QQuickItem *>();
            QVERIFY2(nameItem, c.label);
            QCOMPARE(int(nameItem->property("font").value<QFont>().weight()),
                     c.weight);
        }
    }

    // A Mentions-only room must still bold for a plain message even
    // though the same notification gate keeps readsUnread (and the mark
    // bar it drives) hidden. hasActivity alone sees through that gate.
    void unreadChannelNameSurvivesAGatedHasUnreadSignal()
    {
        Harness h;
        QVERIFY(build(h, QStringLiteral(R"(
        ChannelDelegate {
            width: 300
            roomId: "!room:example.org"
            channelName: "general"
            hasUnread: false
            rawUnread: true
        })")));
        QQuickItem *row = h.item();
        QVERIFY(row);
        // Confirms hasUnread is really off, and that readsUnread (which
        // also drives the unread mark bar) stays gated by it; only
        // hasActivity (bold) must see through to the raw signal.
        QVERIFY(!row->property("hasUnread").toBool());
        QVERIFY(!row->property("readsUnread").toBool());
        QVERIFY(row->property("hasActivity").toBool());
        auto *loader = row->findChild<QQuickItem *>(
            QStringLiteral("channelNameLoader"));
        QVERIFY(loader);
        auto *nameItem = loader->property("item").value<QQuickItem *>();
        QVERIFY(nameItem);
        QCOMPARE(int(nameItem->property("font").value<QFont>().weight()),
                 int(QFont::Bold));
    }

    void aChannelRowIsClickableAcrossItsHeight()
    {
        Harness h;
        QVERIFY(build(h, QStringLiteral(R"(
        ChannelDelegate {
            width: 300
            roomId: "!room:example.org"
            channelName: "general"
            property int clicks: 0
            onClicked: clicks += 1
        })")));
        QQuickItem *row = h.item();
        QVERIFY(row);
        QVERIFY(row->height() > 0);
        const QPointF centre =
            row->mapToScene(QPointF(row->width() / 2, row->height() / 2));
        QTest::mouseClick(h.window.get(), Qt::LeftButton, Qt::NoModifier,
                          centre.toPoint());
        QCoreApplication::processEvents();
        QCOMPARE(row->property("clicks").toInt(), 1);
    }

    void aChannelRowCarriesTheSharedActionsMenu()
    {
        Harness h;
        QVERIFY(build(h, QStringLiteral(R"(
        ChannelDelegate {
            width: 300
            roomId: "!room:example.org"
            channelName: "general"
        })")));
        QQuickItem *row = h.item();
        QVERIFY(row);
        QVERIFY2(row->findChild<QObject *>(QStringLiteral("channelContextMenu"))
                     == nullptr,
                 "the row builds its context menu eagerly");
        QVERIFY(QMetaObject::invokeMethod(row, "openContextMenu"));
        QCoreApplication::processEvents();
        QObject *menu =
            row->findChild<QObject *>(QStringLiteral("channelContextMenu"));
        QVERIFY2(menu != nullptr,
                 "the Channels row has no context menu, so favourite / mute / "
                 "mark read / copy link / leave are unreachable in that "
                 "layout");
        QVERIFY(QString::fromUtf8(menu->metaObject()->className())
                    .contains(QStringLiteral("RoomActionsMenu")));
    }

    void aQuietRoomTheServerStillCountsOffersMarkAsRead()
    {
        Harness h;
        QVERIFY(build(h, QStringLiteral(R"(
        ChannelDelegate {
            width: 300
            roomId: "!room:example.org"
            channelName: "quiet"
            notificationMode: 2
            rawUnread: true
        })")));
        QQuickItem *row = h.item();
        QVERIFY(row);
        QVERIFY(!row->property("readsUnread").toBool());
        QVERIFY(QMetaObject::invokeMethod(row, "openContextMenu"));
        QCoreApplication::processEvents();
        QObject *menu =
            row->findChild<QObject *>(QStringLiteral("channelContextMenu"));
        QVERIFY(menu);
        QVERIFY(menu->property("isUnread").toBool());
        row->setProperty("rawUnread", false);
        QVERIFY(!menu->property("isUnread").toBool());
    }

    void aRecycledRowClosesItsOpenMenu()
    {
        Harness h;
        QVERIFY(build(h, QStringLiteral(R"(
        ChannelDelegate {
            width: 300
            roomId: "!room:example.org"
            channelName: "alx"
        })"),true));
        QQuickItem *row = h.item();
        QVERIFY(row);
        QVERIFY(QMetaObject::invokeMethod(row, "openContextMenu"));
        QObject *menu =
            row->findChild<QObject *>(QStringLiteral("channelContextMenu"));
        QVERIFY(menu);
        QTRY_VERIFY(menu->property("opened").toBool());
        row->setProperty("roomId", QStringLiteral("!other:example.org"));
        QTRY_VERIFY(!menu->property("opened").toBool());
    }

    void anInvitationRowMenuOffersAcceptAndReject()
    {
        for (const bool invite : { true, false }) {
            Harness h;
            QVERIFY(build(h, QStringLiteral(R"(
        ChannelDelegate {
            width: 300
            roomId: "!room:example.org"
            channelName: "alx"
            isInvite: %1
        })").arg(invite ? QStringLiteral("true") : QStringLiteral("false")),
true));
            QQuickItem *row = h.item();
            QVERIFY(row);
            QVERIFY(QMetaObject::invokeMethod(row, "openContextMenu"));
            QCoreApplication::processEvents();
            QObject *menu =
                row->findChild<QObject *>(QStringLiteral("channelContextMenu"));
            QVERIFY(menu);
            QObject *accept =
                menu->findChild<QObject *>(QStringLiteral("roomAcceptInviteItem"));
            QObject *reject =
                menu->findChild<QObject *>(QStringLiteral("roomRejectInviteItem"));
            QObject *leave =
                menu->findChild<QObject *>(QStringLiteral("roomLeaveItem"));
            QVERIFY2(accept && reject && leave,
                     "the room menu has no invitation actions");
            QCOMPARE(accept->property("visible").toBool(), invite);
            QCOMPARE(reject->property("visible").toBool(), invite);
            QCOMPARE(leave->property("visible").toBool(), !invite);
            if (!invite)
                continue;

            QSignalSpy accepted(row, SIGNAL(acceptInvite()));
            QSignalSpy rejected(row, SIGNAL(rejectInvite()));
            QVERIFY(rejected.isValid());
            QVERIFY(QMetaObject::invokeMethod(reject, "triggered"));
            QCOMPARE(rejected.count(), 1);
            QCOMPARE(accepted.count(), 0);
            QVERIFY(QMetaObject::invokeMethod(accept, "triggered"));
            QCOMPARE(accepted.count(), 1);
        }
    }

    void theRoomMenuOffersInviteWhereAllowed()
    {
        struct Case { bool invite; bool direct; QString open; bool can; bool shown; };
        const Case cases[] = {
            { false, false, QString(),               false, true  },
            { false, false, QStringLiteral("!room:example.org"), true,  true  },
            { false, false, QStringLiteral("!room:example.org"), false, false },
            { true,  false, QString(),               false, false },
            { false, true,  QString(),               false, false },
        };
        for (const Case &c : cases) {
            Harness h;
            QVERIFY(build(h, QStringLiteral(R"(
        ChannelDelegate {
            width: 300
            roomId: "!room:example.org"
            channelName: "alx"
            isInvite: %1
            isDirect: %2
        })").arg(c.invite ? QStringLiteral("true") : QStringLiteral("false"),
                 c.direct ? QStringLiteral("true") : QStringLiteral("false")),
true));
            QObject *info = h.appStub->property("roomInfo").value<QObject *>();
            QVERIFY(info);
            info->setProperty("roomId", c.open);
            info->setProperty("canInvite", c.can);
            QQuickItem *row = h.item();
            QVERIFY(row);
            QVERIFY(QMetaObject::invokeMethod(row, "openContextMenu"));
            QCoreApplication::processEvents();
            QObject *menu =
                row->findChild<QObject *>(QStringLiteral("channelContextMenu"));
            QVERIFY(menu);
            QObject *item =
                menu->findChild<QObject *>(QStringLiteral("roomInviteItem"));
            QVERIFY2(item, "the room menu has no invite item");
            QCOMPARE(item->property("visible").toBool(), c.shown);
            if (!c.shown)
                continue;
            QSignalSpy requested(row, SIGNAL(inviteRequested()));
            QVERIFY(requested.isValid());
            QVERIFY(QMetaObject::invokeMethod(item, "triggered"));
            QCOMPARE(requested.count(), 1);
        }
    }

    void aChannelRowHeldUnreadByAThreadDrawsTheThreadGlyphNotACount()
    {
        Harness h;
        QVERIFY(build(h, QStringLiteral(R"(
        ChannelDelegate {
            width: 300
            roomId: "!room:example.org"
            channelName: "general"
            unreadCount: 3
            hasUnread: true
            threadUnreadKind: 1
        })"),
true));
        QQuickItem *row = h.item();
        QVERIFY(row);
        QQuickItem *badge = threadBadgeOf(row);
        QVERIFY2(badge != nullptr && badge->isVisible(),
                 "an unread held by a thread shows no thread indicator");
        QCOMPARE(badge->property("kind").toInt(), 1);
        QCOMPARE(badge->property("label").toString(),
                 QStringLiteral("Unread in a thread"));
        QVERIFY2(row->property("threadOnly").toBool(), "row ignores the kind");
        const auto labels = row->findChildren<QQuickItem *>();
        for (QQuickItem *item : labels)
            QVERIFY2(!QString::fromLatin1(item->metaObject()->className())
                          .startsWith(QStringLiteral("UnreadBadge")),
                     "the plain unread pill is drawn beside the thread glyph");
        const QRectF r = badge->mapRectToItem(
            row, QRectF(0, 0, badge->width(), badge->height()));
        QVERIFY2(QRectF(0, 0, row->width(), row->height()).contains(r),
                 qPrintable(QStringLiteral("thread glyph outside its row: %1,%2 %3x%4")
                                .arg(r.x()).arg(r.y()).arg(r.width()).arg(r.height())));
    }

    void aChannelRowWithMentionInAThreadSaysSo()
    {
        Harness h;
        QVERIFY(build(h, QStringLiteral(R"(
        ChannelDelegate {
            width: 300
            roomId: "!room:example.org"
            channelName: "general"
            unreadCount: 1
            highlightCount: 1
            hasUnread: true
            threadUnreadKind: 2
        })"),
true));
        QQuickItem *badge = threadBadgeOf(h.item());
        QVERIFY(badge && badge->isVisible());
        QCOMPARE(badge->property("kind").toInt(), 2);
        QCOMPARE(badge->property("label").toString(),
                 QStringLiteral("Mention in a thread"));
    }

    void aChannelRowWithPlainUnreadOrMutedDrawsNoThreadGlyph()
    {
        {
            Harness h;
            QVERIFY(build(h, QStringLiteral(R"(
            ChannelDelegate {
                width: 300
                roomId: "!room:example.org"
                channelName: "general"
                unreadCount: 3
                hasUnread: true
            })"),
true));
            QQuickItem *badge = threadBadgeOf(h.item());
            QVERIFY2(!badge || !badge->isVisible(),
                     "plain unread was labelled as a thread");
        }
        {
            Harness h;
            QVERIFY(build(h, QStringLiteral(R"(
            ChannelDelegate {
                width: 300
                roomId: "!room:example.org"
                channelName: "general"
                unreadCount: 3
                hasUnread: true
                threadUnreadKind: 1
                notificationMode: 2
            })"),
true));
            QQuickItem *badge = threadBadgeOf(h.item());
            QVERIFY2(!badge || !badge->isVisible(),
                     "a muted room is silent, thread unread included");
        }
    }

    void aClassicRowHeldUnreadByAThreadDrawsTheGlyphInsteadOfTheCount()
    {
        ClassicRow h;
        QVERIFY(buildClassicRow(h, 4, 0, 1));
        QQuickItem *badge = threadBadgeOf(h.row);
        QVERIFY2(badge && badge->isVisible(), "no thread glyph on the Classic row");
        QVERIFY2(!h.row->findChild<QQuickItem *>(QStringLiteral("roomUnreadBadge"))
                      ->isVisible(),
                 "the numeric pill is drawn beside the thread glyph");
        QVERIFY2(!h.row->findChild<QQuickItem *>(QStringLiteral("roomUnreadDot"))
                      ->isVisible(),
                 "the plain unread dot is drawn beside the thread glyph");
        const QRectF r = badge->mapRectToItem(
            h.row, QRectF(0, 0, badge->width(), badge->height()));
        QVERIFY2(QRectF(0, 0, h.row->width(), h.row->height()).contains(r),
                 "thread glyph outside the Classic row");
        for (const QString &w : h.warnings)
            QVERIFY2(!w.contains(QStringLiteral("ReferenceError")), qPrintable(w));
    }

    void anInvitationRowNamesItsInviterInFull()
    {
        for (const bool direct : { true, false }) {
            ClassicRow h;
            QVERIFY(buildClassicRow(h, 0, 0, 0, QStringLiteral("invited"), direct,
                                    QStringLiteral("bk010")));
            auto *label = h.row->findChild<QQuickItem *>(
                QStringLiteral("roomInviteLabel"));
            auto *buttons = h.row->findChild<QQuickItem *>(
                QStringLiteral("roomInviteButtons"));
            QVERIFY(label && buttons);
            QTRY_VERIFY(label->isVisible() && buttons->isVisible());
            QCOMPARE(label->property("text").toString(),
                     direct ? QStringLiteral("bk010 invited you to chat")
                            : QStringLiteral("bk010 invited you to a room"));
            QVERIFY2(!label->property("truncated").toBool(),
                     qPrintable(QStringLiteral("the invitation line is elided "
                                               "at %1 px")
                                    .arg(label->width())));
            const qreal labelBottom =
                label->mapToItem(h.row, QPointF(0, label->height())).y();
            const qreal buttonsTop = buttons->mapToItem(h.row, QPointF(0, 0)).y();
            QVERIFY2(buttonsTop >= labelBottom,
                     "the buttons share the invitation line again");
            const QRectF r = buttons->mapRectToItem(
                h.row, QRectF(0, 0, buttons->width(), buttons->height()));
            QVERIFY2(QRectF(0, 0, h.row->width(), h.row->height()).contains(r),
                     "the invitation buttons are outside the row");
            for (const QString &w : h.warnings)
                QVERIFY2(!w.contains(QStringLiteral("ReferenceError")), qPrintable(w));
        }
    }

    void anInvitationRowShowsTheInviterAndTheirRoomsInCommon()
    {
        ClassicRow h;
        QVERIFY(buildClassicRow(h, 0, 0, 0, QStringLiteral("invited"), true,
                                QStringLiteral("bk010")));
        auto *hint = h.row->findChild<QQuickItem *>(
            QStringLiteral("roomInviteCommonRooms"));
        QVERIFY2(hint, "the invitation row says nothing about shared rooms");
        QTRY_VERIFY(hint->isVisible());
        QCOMPARE(hint->property("text").toString(),
                 QStringLiteral("2 room(s) in common"));
        auto *area = h.row->findChild<QQuickItem *>(
            QStringLiteral("roomInviterProfileArea"));
        QVERIFY2(area, "the inviter cannot be opened from the invitation row");
        QVERIFY(area->property("enabled").toBool() && area->width() > 0);
        QSignalSpy asked(h.row, SIGNAL(inviterProfileRequested(QVariant,QQuickItem*)));
        QVERIFY(asked.isValid());
        const QPoint at = area->mapToScene(
            QPointF(area->width() / 2, area->height() / 2)).toPoint();
        QTest::mouseClick(h.window.get(), Qt::LeftButton, {}, at);
        QCOMPARE(asked.count(), 1);
        const QVariantMap member = asked.at(0).at(0).toMap();
        QCOMPARE(member.value(QStringLiteral("userId")).toString(),
                 QStringLiteral("@bk010:x"));
        QCOMPARE(member.value(QStringLiteral("displayName")).toString(),
                 QStringLiteral("bk010"));
        QCOMPARE(member.value(QStringLiteral("roomScoped")).toBool(), false);

        auto *label = h.row->findChild<QQuickItem *>(
            QStringLiteral("roomInviteLabel"));
        QVERIFY(label && area->width() < label->width() - 20);
        QSignalSpy rowClicked(h.row, SIGNAL(clicked()));
        QTest::mouseClick(h.window.get(), Qt::LeftButton, {},
                          label->mapToScene(QPointF(label->width() - 4,
                                                    label->height() / 2)).toPoint());
        QCOMPARE(asked.count(), 1);
        QCOMPARE(rowClicked.count(), 1);

        h.row->forceActiveFocus();
        QTest::keyClick(h.window.get(), Qt::Key_Menu);
        QObject *menu = nullptr;
        QTRY_VERIFY((menu = h.row->findChild<QObject *>(
                         QStringLiteral("inviteContextMenu"))) != nullptr);
        QTRY_VERIFY(menu->property("opened").toBool());
        auto *view = menu->findChild<QObject *>(
            QStringLiteral("inviteViewInviterItem"));
        QVERIFY(view && view->property("visible").toBool());
        QMetaObject::invokeMethod(view, "triggered");
        QCOMPARE(asked.count(), 2);
    }

    void anInvitationWithNoInviterNameOpensNoCard()
    {
        ClassicRow h;
        QVERIFY(buildClassicRow(h, 0, 0, 0, QStringLiteral("invited"), true,
                                QString()));
        auto *area = h.row->findChild<QQuickItem *>(
            QStringLiteral("roomInviterProfileArea"));
        QVERIFY(area);
        QVERIFY(!area->property("enabled").toBool());
    }

    void aBridgeChipNeverHidesTheRoomName()
    {
        ClassicRow h;
        fxName = QStringLiteral("Family group chat");
        fxNetworkLabel = QStringLiteral("Google Messages (RCS)");
        fxWidth = 260;
        QVERIFY(buildClassicRow(h, 0, 0, 0));
        auto *chip = h.row->findChild<QQuickItem *>(QStringLiteral("roomNetworkTag"));
        auto *name = h.row->findChild<QQuickItem *>(QStringLiteral("roomNameLabel"));
        QVERIFY(chip && chip->isVisible());
        QVERIFY(name);
        const QRectF c = chip->mapRectToItem(h.row, QRectF(0, 0, chip->width(), chip->height()));
        const QRectF n = name->mapRectToItem(h.row, QRectF(0, 0, name->width(), name->height()));
        QVERIFY2(n.width() >= 72, qPrintable(QStringLiteral("name width %1").arg(n.width())));
        QVERIFY2(n.right() <= c.left() + 0.5, "the chip overlaps the name");
        QVERIFY2(c.width() <= (n.width() + c.width()) / 2 + 0.5,
                 "the chip took more than half of the name line");
    }

    void theBridgeBadgeSettingHidesTheChip()
    {
        fxNetworkLabel = QStringLiteral("WhatsApp");
        fxBadges = false;
        ClassicRow off;
        QVERIFY(buildClassicRow(off, 0, 0, 0));
        auto *chip = off.row->findChild<QQuickItem *>(QStringLiteral("roomNetworkTag"));
        QVERIFY(!chip || !chip->isVisible());
        fxBadges = true;
        ClassicRow on;
        QVERIFY(buildClassicRow(on, 0, 0, 0));
        chip = on.row->findChild<QQuickItem *>(QStringLiteral("roomNetworkTag"));
        QVERIFY(chip && chip->isVisible());
    }

    void aCompactRowIsOneLineAndKeepsItsUnreadPill()
    {
        ClassicRow full;
        QVERIFY(buildClassicRow(full, 4, 0, 0));
        const qreal fullHeight = full.row->implicitHeight();
        fxCompact = true;
        ClassicRow compact;
        QVERIFY(buildClassicRow(compact, 4, 0, 0));
        auto *preview = compact.row->findChild<QQuickItem *>(QStringLiteral("roomPreviewLabel"));
        QVERIFY(!preview || !preview->isVisible());
        QVERIFY2(compact.row->implicitHeight() < fullHeight - 8,
                 qPrintable(QStringLiteral("compact %1 vs full %2")
                                .arg(compact.row->implicitHeight()).arg(fullHeight)));
        auto *badge = compact.row->findChild<QQuickItem *>(QStringLiteral("roomUnreadBadge"));
        QVERIFY(badge && badge->isVisible());
    }

    void aClassicRowWithAPlainCountKeepsItsPill()
    {
        ClassicRow h;
        QVERIFY(buildClassicRow(h, 4, 0, 0));
        QVERIFY(h.row->findChild<QQuickItem *>(QStringLiteral("roomUnreadBadge"))
                    ->isVisible());
        QQuickItem *badge = threadBadgeOf(h.row);
        QVERIFY(!badge || !badge->isVisible());
    }

    void aMutedFavouriteDrawsItsStarClearOfTheBell()
    {
        Harness h;
        QVERIFY(build(h, QStringLiteral(R"(
        ChannelDelegate {
            width: 300
            roomId: "!room:example.org"
            channelName: "general"
            isFavourite: true
            notificationMode: 2
        })"),
true));
        QQuickItem *row = h.item();
        QVERIFY(row);

        QQuickItem *star =
            row->findChild<QQuickItem *>(QStringLiteral("channelFavouriteStar"));
        QQuickItem *bell =
            row->findChild<QQuickItem *>(QStringLiteral("channelMutedGlyph"));
        QVERIFY2(star != nullptr, "the row has no favourite star at all");
        QVERIFY2(bell != nullptr, "the row has no mute glyph at all");

        QVERIFY2(star->property("active").toBool(),
                 "the favourite star is not shown on a favourited row, so the "
                 "overlap assertion below would prove nothing");
        QVERIFY2(bell->property("active").toBool(),
                 "the mute glyph is not shown on a muted row, so the overlap "
                 "assertion below would prove nothing");
        QVERIFY(star->width() > 0);
        QVERIFY(bell->width() > 0);

        const QRectF starRect = star->mapRectToScene(
            QRectF(0, 0, star->width(), star->height()));
        const QRectF bellRect = bell->mapRectToScene(
            QRectF(0, 0, bell->width(), bell->height()));

        QVERIFY2(!starRect.intersects(bellRect),
                 qPrintable(
                     QStringLiteral(
                         "the favourite star and the mute glyph overlap: star "
                         "x=[%1,%2] bell x=[%3,%4]. A muted favourite draws "
                         "one mark on top of the other.")
                         .arg(starRect.left())
                         .arg(starRect.right())
                         .arg(bellRect.left())
                         .arg(bellRect.right())));

        QVERIFY2(starRect.right() <= bellRect.left(),
                 "the favourite star is not left of the mute glyph");
    }

    void aSpaceMemberChipShowsAShortNameWhole()
    {
        const QStringList names = { QStringLiteral("cfa"), QStringLiteral("Alice"),
                                    QStringLiteral("Wide Name Mm"),
                                    QStringLiteral("iiiii") };
        for (const QString &name : names) {
            Harness h;
            QQuickItem *chip = buildSpaceMemberChip(h, name);
            QVERIFY2(chip, qPrintable(name));
            auto *label = chip->findChild<QQuickItem *>(
                QStringLiteral("spaceMemberChipName"));
            QVERIFY(label);
            QTRY_VERIFY(label->x() > 20);
            QCoreApplication::processEvents();
            QVERIFY2(!label->property("truncated").toBool(),
                     qPrintable(QStringLiteral("\"%1\" is elided: label %2 of %3 px")
                                    .arg(name).arg(label->width())
                                    .arg(label->implicitWidth())));
            QVERIFY(chip->width() <= 240);
        }
    }

    void aSpaceMemberChipStopsALongNameAtTheCap()
    {
        Harness h;
        QQuickItem *chip = buildSpaceMemberChip(
            h, QStringLiteral("A display name far too long to fit in any chip at all"));
        QVERIFY(chip);
        auto *label = chip->findChild<QQuickItem *>(QStringLiteral("spaceMemberChipName"));
        QVERIFY(label);
        QTRY_VERIFY(label->x() > 20);
        QCOMPARE(chip->width(), 240.0);
        QVERIFY(label->property("truncated").toBool());
    }

    void theLobbyToolbarWrapsInsteadOfWideningTheColumn()
    {
        Lobby h;
        QVERIFY(buildLobby(h,false,true,
332));
        auto *remove = h.lobby->findChild<QQuickItem *>(
            QStringLiteral("spaceChildRemoveSelectedButton"));
        auto *suggest = h.lobby->findChild<QQuickItem *>(
            QStringLiteral("spaceChildSuggestToggleButton"));
        auto *filter = h.lobby->findChild<QQuickItem *>(
            QStringLiteral("spaceChildFilterField"));
        QVERIFY(remove && suggest && filter);
        QVERIFY(remove->isVisible() && suggest->isVisible());
        for (QQuickItem *item : {remove, suggest, filter}) {
            const QPointF end =
                item->mapToItem(h.lobby, QPointF(item->width(), 0));
            QVERIFY2(end.x() <= 332.5,
                     qPrintable(QStringLiteral("%1 ends at %2 in a 332 px lobby")
                                    .arg(item->objectName()).arg(end.x())));
        }
        QVERIFY2(filter->width() <= 332.5,
                 qPrintable(QString::number(filter->width())));
    }

    void theLobbyToolbarKeepsItsWideLookWhenThereIsRoom()
    {
        Lobby h;
        QVERIFY(buildLobby(h,false,true,
600));
        auto *suggest = h.lobby->findChild<QQuickItem *>(
            QStringLiteral("spaceChildSuggestToggleButton"));
        auto *remove = h.lobby->findChild<QQuickItem *>(
            QStringLiteral("spaceChildRemoveSelectedButton"));
        auto *toolbar = h.lobby->findChild<QQuickItem *>(
            QStringLiteral("spaceLobbyToolbar"));
        QVERIFY(suggest && remove && toolbar);
        const QPointF end = suggest->mapToItem(h.lobby, QPointF(suggest->width(), 0));
        QVERIFY2(qAbs(end.x() - 600) < 1.5,
                 qPrintable(QStringLiteral("actions end at %1, not at the right edge")
                                .arg(end.x())));
        const auto kids = toolbar->childItems();
        QQuickItem *title = nullptr;
        for (QQuickItem *kid : kids)
            if (kid->inherits("QQuickText")
                || QByteArray(kid->metaObject()->className()).contains("Label")) {
                title = kid;
                break;
            }
        QVERIFY(title);
        const qreal titleCentre =
            title->mapToItem(h.lobby, QPointF(0, title->height() / 2)).y();
        const qreal buttonCentre =
            remove->mapToItem(h.lobby, QPointF(0, remove->height() / 2)).y();
        QVERIFY2(qAbs(titleCentre - buttonCentre) < 1.5,
                 qPrintable(QStringLiteral("title centre %1, button centre %2")
                                .arg(titleCentre).arg(buttonCentre)));
    }

    // At 760px and 640px windows the sidebars leave the Space column ~340px
    // / ~260px: every guide-header and toolbar button must stay inside it at
    // its full implicit width (wrapped, not shrunk or clipped at the edge).
    void theLobbyToolbarsStayInsideANarrowColumn()
    {
        const QPair<int, int> cases[] = {{760, 340}, {640, 260}, {760, 600}};
        for (const QPair<int, int> &c : cases) {
            Lobby h;
            QVERIFY2(buildLobbyInColumn(h, c.first, c.second),
                     qPrintable(QStringLiteral("window %1 column %2 did not build")
                                    .arg(c.first).arg(c.second)));
            QTRY_COMPARE_WITH_TIMEOUT(h.column->width(), qreal(c.second), 2000);
            QVERIFY2(h.lobby->width() <= c.second + 0.5,
                     qPrintable(QStringLiteral("window %1: the lobby widened "
                                               "the %2px column to %3px")
                                    .arg(c.first).arg(c.second)
                                    .arg(h.lobby->width())));
            const qreal columnRight =
                h.column->mapToScene(QPointF(h.column->width(), 0)).x();
            const qreal columnLeft =
                h.column->mapToScene(QPointF(0, 0)).x();
            QList<QQuickItem *> buttons;
            for (const char *name : {"spaceGuideEdit",
                                     "spaceAnnouncementsOpen",
                                     "spaceChildRemoveSelectedButton",
                                     "spaceChildSuggestToggleButton"}) {
                auto *button = h.lobby->findChild<QQuickItem *>(
                    QString::fromLatin1(name));
                QVERIFY2(button, name);
                buttons.append(button);
            }
            auto *refresh = buttonByText(h.lobby, QStringLiteral("Refresh"));
            QVERIFY2(refresh, "the guide Refresh button is missing");
            buttons.append(refresh);
            for (QQuickItem *button : buttons) {
                QVERIFY2(button->isVisible(),
                         qPrintable(button->objectName()));
                QVERIFY2(button->width() >= button->implicitWidth() - 0.5,
                         qPrintable(QStringLiteral("%1 is %2px in a %3px "
                                                   "window: shrunk below its "
                                                   "%4px label")
                                        .arg(button->objectName().isEmpty()
                                                 ? QStringLiteral("Refresh")
                                                 : button->objectName())
                                        .arg(button->width()).arg(c.first)
                                        .arg(button->implicitWidth())));
                const qreal right = button->mapToScene(
                    QPointF(button->width(), 0)).x();
                const qreal left = button->mapToScene(QPointF(0, 0)).x();
                QVERIFY2(left >= columnLeft - 0.5 && right <= columnRight + 0.5,
                         qPrintable(QStringLiteral("%1 spans scene x %2..%3, "
                                                   "the %4px column at "
                                                   "%5..%6 in a %7px window")
                                        .arg(button->objectName().isEmpty()
                                                 ? QStringLiteral("Refresh")
                                                 : button->objectName())
                                        .arg(left).arg(right).arg(c.second)
                                        .arg(columnLeft).arg(columnRight)
                                        .arg(c.first)));
            }
            if (c.second < 400) {
                // Narrow: something must have wrapped onto a later row.
                const qreal editTop = buttons.at(0)->mapToScene(QPointF()).y();
                const qreal refreshTop = refresh->mapToScene(QPointF()).y();
                const qreal removeTop = buttons.at(2)->mapToScene(QPointF()).y();
                const qreal suggestTop = buttons.at(3)->mapToScene(QPointF()).y();
                QVERIFY2(refreshTop > editTop || suggestTop > removeTop,
                         "narrow column: no button wrapped to a second row");
            } else {
                // Wide: the guide header keeps its right-aligned single row.
                QVERIFY2(qAbs(refresh->mapToScene(QPointF()).y()
                              - buttons.at(0)->mapToScene(QPointF()).y()) < 1.5,
                         "wide column: the guide buttons left the first row");
                const qreal refreshRight = refresh->mapToScene(
                    QPointF(refresh->width(), 0)).x();
                QVERIFY2(qAbs(refreshRight - columnRight) < 1.5,
                         qPrintable(QStringLiteral("wide column: Refresh "
                                                   "ends at %1, column at %2")
                                        .arg(refreshRight).arg(columnRight)));
            }
            for (const QString &w : h.warnings)
                QVERIFY2(!w.contains(QStringLiteral("Binding loop")),
                         qPrintable(w));
        }
    }

    void lobbyRowTrailingControlsStayInsideANarrowColumn()
    {
        const QPair<int, int> cases[] = {{760, 340}, {640, 260}};
        for (const QPair<int, int> &c : cases) {
            Lobby h;
            QVERIFY2(buildLobbyInColumn(h, c.first, c.second),
                     qPrintable(QStringLiteral("window %1 column %2 did not build")
                                    .arg(c.first).arg(c.second)));
            QTRY_COMPARE_WITH_TIMEOUT(h.column->width(), qreal(c.second), 2000);
            const qreal columnLeft =
                h.column->mapToScene(QPointF(0, 0)).x();
            const qreal columnRight =
                h.column->mapToScene(QPointF(h.column->width(), 0)).x();
            QQuickItem *general = rowNamed(h.lobby, QStringLiteral("General"));
            QVERIFY2(general, "the Suggested+unread fixture row is missing");
            QList<QQuickItem *> unread;
            collect(general, QStringLiteral("spaceLobbyRowUnread"), unread);
            QCOMPARE(unread.size(), 1);
            bool suggested = false;
            for (QQuickItem *it : general->findChildren<QQuickItem *>()) {
                if (it->isVisible()
                    && it->property("text").toString() == QLatin1String("Suggested"))
                    suggested = true;
            }
            QVERIFY2(suggested && unread.first()->isVisible(),
                     "the fixture row lost its Suggested chip or unread badge");
            QStringList failures;
            const auto checkInside = [&](QQuickItem *owner, QQuickItem *box) {
                const QRectF r = sceneRect(box);
                if (!contains(sceneRect(owner), r)
                    || r.left() < columnLeft - 0.5
                    || r.right() > columnRight + 0.5)
                    failures << QStringLiteral(
                                    "window %1 column %2: %3 in %4 spans x %5..%6, "
                                    "the column is %7..%8")
                                    .arg(c.first).arg(c.second)
                                    .arg(box->objectName()).arg(owner->objectName())
                                    .arg(r.left()).arg(r.right())
                                    .arg(columnLeft).arg(columnRight);
            };
            const auto rows = all(h.lobby, "spaceUnifiedChildRow");
            QVERIFY2(!rows.isEmpty(), "no lobby rows were built");
            for (QQuickItem *row : rows) {
                for (const char *name : {"spaceChildSelectBox",
                                         "spaceLobbyRowUnread",
                                         "spaceLobbyRowMention",
                                         "spaceLobbyOpenGlyph",
                                         "spaceLobbyJoinButton"}) {
                    QList<QQuickItem *> boxes;
                    collect(row, QString::fromLatin1(name), boxes);
                    for (QQuickItem *box : boxes)
                        checkInside(row, box);
                }
            }
            for (QQuickItem *header : all(h.lobby, "spaceLobbySectionHeader")) {
                for (const char *name : {"spaceChildSelectBox",
                                         "spaceLobbySectionMenuButton"}) {
                    QList<QQuickItem *> boxes;
                    collect(header, QString::fromLatin1(name), boxes);
                    for (QQuickItem *box : boxes)
                        checkInside(header, box);
                }
            }
            QVERIFY2(failures.isEmpty(), qPrintable(failures.join(QLatin1Char('\n'))));
            for (const QString &w : h.warnings)
                QVERIFY2(!w.contains(QStringLiteral("Binding loop")),
                         qPrintable(w));
        }
    }

    void theLobbySectionsAndRowsDoNotOverlap()
    {
        Lobby h;
        QVERIFY(buildLobby(h,false));
        const auto sections = all(h.lobby, "spaceLobbySection");
        QCOMPARE(sections.size(), 3);
        for (int i = 1; i < sections.size(); ++i) {
            QVERIFY2(sceneRect(sections[i - 1]).bottom()
                         <= sceneRect(sections[i]).top() + 0.5,
                     qPrintable(QStringLiteral("section %1 overlaps section %2")
                                    .arg(i - 1).arg(i)));
        }
        const auto headers = all(h.lobby, "spaceLobbySectionHeader");
        const auto cards = all(h.lobby, "spaceLobbySectionCard");
        QCOMPARE(headers.size(), 3);
        QCOMPARE(cards.size(), 3);
        for (int i = 0; i < 3; ++i) {
            QVERIFY(headers[i]->height() > 0);
            QVERIFY(contains(sceneRect(sections[i]), sceneRect(headers[i])));
            QVERIFY(contains(sceneRect(sections[i]), sceneRect(cards[i])));
            QVERIFY2(sceneRect(headers[i]).bottom()
                         <= sceneRect(cards[i]).top() + 0.5,
                     qPrintable(QStringLiteral(
                         "section %1's header is drawn over its own rows")
                                    .arg(i)));
        }
        const auto rows = all(h.lobby, "spaceUnifiedChildRow");
        QCOMPARE(rows.size(), 6);
        for (int i = 0; i < rows.size(); ++i) {
            QQuickItem *card = ancestorNamed(rows[i], "spaceLobbySectionCard");
            QVERIFY2(card, "a lobby row outside any section card");
            QVERIFY2(contains(sceneRect(card), sceneRect(rows[i])),
                     qPrintable(QStringLiteral("row %1 (%2) escapes its card")
                                    .arg(i).arg(nameOf(rows[i]))));
            if (i > 0 && ancestorNamed(rows[i - 1], "spaceLobbySectionCard")
                             == card) {
                QVERIFY2(sceneRect(rows[i - 1]).bottom()
                             <= sceneRect(rows[i]).top() + 0.5,
                         "two rows in one section overlap");
            }
            QList<QQuickItem *> name, topic;
            collect(rows[i], QStringLiteral("spaceLobbyRowName"), name);
            collect(rows[i], QStringLiteral("spaceLobbyRowTopic"), topic);
            QCOMPARE(name.size(), 1);
            QVERIFY(contains(sceneRect(rows[i]), sceneRect(name.first())));
            if (!topic.isEmpty()) {
                QVERIFY(contains(sceneRect(rows[i]), sceneRect(topic.first())));
                QVERIFY2(sceneRect(name.first()).bottom()
                             <= sceneRect(topic.first()).top() + 0.5,
                         "a row's topic is drawn over its name");
            }
        }
        QQuickItem *longRow = rowNamed(h.lobby,
            QStringLiteral("A rather long room name that should elide before "
                           "the badges"));
        QVERIFY(longRow);
        QList<QQuickItem *> longName, glyph;
        collect(longRow, QStringLiteral("spaceLobbyRowName"), longName);
        collect(longRow, QStringLiteral("spaceLobbyOpenGlyph"), glyph);
        QCOMPARE(glyph.size(), 1);
        QVERIFY(sceneRect(longName.first()).right()
                <= sceneRect(glyph.first()).left());
        for (const QString &w : h.warnings)
            QVERIFY2(!w.contains(QStringLiteral("Binding loop"))
                         && !w.contains(QStringLiteral("recursive rearrange"))
                         && !w.contains(QStringLiteral("Unable to assign")),
                     qPrintable(w));
    }

    void aLobbyTopicIsPlainTextOnOneLine()
    {
        Lobby h;
        QVERIFY(buildLobby(h, false));
        QQuickItem *row = rowNamed(h.lobby,
            QStringLiteral("A rather long room name that should elide before "
                           "the badges"));
        QVERIFY(row);
        QList<QQuickItem *> topic;
        collect(row, QStringLiteral("spaceLobbyRowTopic"), topic);
        QCOMPARE(topic.size(), 1);
        QCOMPARE(topic.first()->property("textFormat").toInt(),
                 int(Qt::PlainText));
        QVERIFY(topic.first()->property("text").toString().contains(
            QStringLiteral("<a href=")));
        QCOMPARE(topic.first()->property("lineCount").toInt(), 1);
        QQuickItem *deep = rowNamed(h.lobby, QStringLiteral("Deep"));
        QVERIFY(deep);
        QList<QQuickItem *> none;
        collect(deep, QStringLiteral("spaceLobbyRowTopic"), none);
        QVERIFY(none.isEmpty());
        QQuickItem *offer = rowNamed(h.lobby, QStringLiteral("Unjoined room"));
        QVERIFY(offer);
        QList<QQuickItem *> offerTopic;
        collect(offer, QStringLiteral("spaceLobbyRowTopic"), offerTopic);
        QCOMPARE(offerTopic.size(), 1);
        QCOMPARE(offerTopic.first()->property("text").toString(),
                 QStringLiteral("Visible before joining"));
    }

    void lobbyRowsAndHeadersHaveAccessibleNames()
    {
        Lobby h;
        QVERIFY(buildLobby(h,true));
        QQuickItem *general = rowNamed(h.lobby, QStringLiteral("General"));
        QQuickItem *offer = rowNamed(h.lobby, QStringLiteral("Unjoined room"));
        QVERIFY(general && offer);
        QCOMPARE(attached(general, "name"), QStringLiteral("General"));
        QVERIFY(attached(general, "description").contains(
            QStringLiteral("Say hello")));
        QVERIFY2(attached(offer, "name").contains(QStringLiteral("not joined")),
                 qPrintable(attached(offer, "name")));
        const auto headers = all(h.lobby, "spaceLobbySectionHeader");
        QCOMPARE(headers.size(), 3);
        QVERIFY(attached(headers[0], "name").contains(QStringLiteral("Rooms")));
        QVERIFY(attached(headers[1], "name").contains(QStringLiteral("Comunidade")));
        QVERIFY(attached(headers[1], "name").contains(QStringLiteral("collapsed")));
        QVERIFY(attached(headers[2], "name").contains(QStringLiteral("expanded")));
        QList<QQuickItem *> boxes;
        collect(general, QStringLiteral("spaceChildSelectBox"), boxes);
        QCOMPARE(boxes.size(), 1);
        QVERIFY(attached(boxes.first(), "name").contains(QStringLiteral("General")));
    }

    void aFoldedLobbySectionBuildsNoRows()
    {
        Lobby h;
        QVERIFY(buildLobby(h,true));
        const auto sections = all(h.lobby, "spaceLobbySection");
        QCOMPARE(sections.size(), 3);
        QList<QQuickItem *> rowsInFolded;
        collect(sections[1], QStringLiteral("spaceUnifiedChildRow"),
                rowsInFolded);
        QVERIFY(rowsInFolded.isEmpty());
        QCOMPARE(all(h.lobby, "spaceUnifiedChildRow").size(), 3);
        QVERIFY(sceneRect(sections[1]).bottom()
                <= sceneRect(sections[2]).top() + 0.5);
        QVERIFY(firstIn(sections[1], "spaceLobbyFoldedUnread"));
        QVERIFY(!firstIn(sections[2], "spaceLobbyFoldedUnread"));
    }

    void aRebuildKeepsTheSectionMenuOpen()
    {
        Lobby h;
        QVERIFY(buildLobby(h, false));
        QObject *menu = h.lobby->findChild<QObject *>(
            QStringLiteral("spaceLobbySectionMenu"));
        QVERIFY(menu);
        QQuickItem *button = firstIn(sectionWithId(h.lobby,
                                                   QStringLiteral("!subA:x")),
                                     "spaceLobbySectionMenuButton");
        QVERIFY(button);
        QTest::mouseClick(h.window.get(), Qt::LeftButton, {},
                          button->mapToScene(QPointF(button->width() / 2,
                                                     button->height() / 2))
                              .toPoint());
        QTRY_VERIFY(menu->property("opened").toBool());

        QVERIFY(runJs(h, QStringLiteral(
            "lobbyUnderTest.sections = JSON.parse(JSON.stringify(expandedData))")));
        QVERIFY2(menu->property("opened").toBool(),
                 "a rebuild closed the open section menu");
        QVERIFY(runJs(h, QStringLiteral(
            "lobbyUnderTest.sections = JSON.parse(JSON.stringify(foldedData))")));
        QVERIFY(menu->property("opened").toBool());
        QCOMPARE(menu->property("target").toMap()
                     .value(QStringLiteral("sectionId")).toString(),
                 QStringLiteral("!subA:x"));
        QObject *open = menu->findChild<QObject *>(
            QStringLiteral("spaceLobbyOpenSpace"));
        QVERIFY(open);
        QMetaObject::invokeMethod(open, "triggered");
        QVERIFY2(h.root->property("log").toString()
                     .contains(QStringLiteral("space:!subA:x;")),
                 qPrintable(h.root->property("log").toString()));

        QVERIFY(runJs(h, QStringLiteral(
            "lobbyUnderTest.sections = JSON.parse(JSON.stringify(expandedData))")));
        QMetaObject::invokeMethod(menu, "open");
        QTRY_VERIFY(menu->property("opened").toBool());
        QVERIFY(runJs(h, QStringLiteral(
            "lobbyUnderTest.sections = [expandedData[0]]")));
        QTRY_VERIFY(!menu->property("opened").toBool());
    }

    void keyboardFoldTwiceKeepsFocus()
    {
        Lobby h;
        QVERIFY(buildLobby(h, false, true, 600, QString(),
true));
        QVERIFY(QTest::qWaitForWindowActive(h.window.get()));
        auto header = [&] {
            return firstIn(sectionWithId(h.lobby, QStringLiteral("!subA:x")),
                           "spaceLobbySectionHeader");
        };
        QVERIFY(header());
        header()->forceActiveFocus();
        QVERIFY(header()->hasActiveFocus());
        QTest::keyClick(h.window.get(), Qt::Key_Return);
        QTRY_VERIFY(header() && header()->hasActiveFocus());
        QCOMPARE(all(h.lobby, "spaceLobbySection").size(), 2);
        QTest::keyClick(h.window.get(), Qt::Key_Return);
        QTRY_VERIFY(header() && header()->hasActiveFocus());
        QCOMPARE(all(h.lobby, "spaceLobbySection").size(), 3);
        QCOMPARE(h.root->property("log").toString(),
                 QStringLiteral("fold:!subA:x:true;fold:!subA:x:false;"));
    }

    void aLobbyWaitingForHierarchySaysLoading()
    {
        Lobby h;
        QVERIFY(buildLobby(h, false, true, 600,
                           QStringLiteral("loadingIds: ({ \"!subB:x\": true })")));
        QQuickItem *voz = sectionWithId(h.lobby, QStringLiteral("!subB:x"));
        QVERIFY(voz);
        QQuickItem *empty = firstIn(voz, "spaceLobbySectionEmpty");
        QVERIFY(empty);
        QCOMPARE(empty->property("text").toString(),
                 QStringLiteral("Loading rooms…"));
        QVERIFY(runJs(h, QStringLiteral("lobbyUnderTest.loadingIds = ({})")));
        QCOMPARE(empty->property("text").toString(),
                 QStringLiteral("No rooms yet"));
        QVERIFY(runJs(h, QStringLiteral(
            "lobbyUnderTest.sections = []; lobbyUnderTest.homeLoading = true")));
        QQuickItem *title = nullptr;
        QList<QQuickItem *> t;
        collect(h.lobby, QStringLiteral("spaceLobbyEmptyTitle"), t);
        QVERIFY(!t.isEmpty());
        title = t.first();
        QCOMPARE(title->property("text").toString(),
                 QStringLiteral("Loading rooms…"));
    }

    void lobbyTapsReachTheRightTarget()
    {
        Lobby h;
        QVERIFY(buildLobby(h, false));
        auto click = [&](QQuickItem *it, QPointF local) {
            QTest::mouseClick(h.window.get(), Qt::LeftButton, {},
                              it->mapToScene(local).toPoint());
            QCoreApplication::processEvents();
        };
        auto log = [&] { return h.root->property("log").toString(); };
        QQuickItem *general = rowNamed(h.lobby, QStringLiteral("General"));
        QVERIFY(general);
        click(general, QPointF(80, general->height() / 2));
        QCOMPARE(log(), QStringLiteral("open:!general:x;"));

        QList<QQuickItem *> boxes;
        collect(general, QStringLiteral("spaceChildSelectBox"), boxes);
        QCOMPARE(boxes.size(), 1);
        click(boxes.first(), QPointF(boxes.first()->width() / 2,
                                     boxes.first()->height() / 2));
        QCOMPARE(log(), QStringLiteral("open:!general:x;select:!general:x;"));

        QQuickItem *offer = rowNamed(h.lobby, QStringLiteral("Unjoined room"));
        QVERIFY(offer);
        click(offer, QPointF(80, offer->height() / 2));
        QCOMPARE(log(), QStringLiteral("open:!general:x;select:!general:x;"));

        QQuickItem *deep = rowNamed(h.lobby, QStringLiteral("Deep"));
        QVERIFY(deep);
        click(deep, QPointF(80, deep->height() / 2));
        QVERIFY(log().endsWith(QStringLiteral("space:!deep:x;")));
        QList<QQuickItem *> deepBoxes;
        collect(deep, QStringLiteral("spaceChildSelectBox"), deepBoxes);
        QVERIFY(deepBoxes.isEmpty());

        const auto headers = all(h.lobby, "spaceLobbySectionHeader");
        QQuickItem *headerBox = firstIn(headers[1], "spaceChildSelectBox");
        QVERIFY(headerBox);
        click(headerBox, QPointF(headerBox->width() / 2,
                                 headerBox->height() / 2));
        QVERIFY2(log().endsWith(QStringLiteral("select:!subA:x;")),
                 qPrintable(log()));
        QQuickItem *menuButton =
            firstIn(headers[1], "spaceLobbySectionMenuButton");
        QVERIFY(menuButton);
        click(menuButton, QPointF(menuButton->width() / 2,
                                  menuButton->height() / 2));
        QObject *menu = h.lobby->findChild<QObject *>(
            QStringLiteral("spaceLobbySectionMenu"));
        QVERIFY(menu);
        QTRY_VERIFY(menu->property("opened").toBool());
        QVERIFY2(!log().contains(QStringLiteral("fold:")), qPrintable(log()));
        QMetaObject::invokeMethod(menu, "close");
        QTRY_VERIFY(!menu->property("opened").toBool());

        click(headers[1], QPointF(headers[1]->width() * 0.6,
                                  headers[1]->height() / 2));
        QVERIFY2(log().endsWith(QStringLiteral("fold:!subA:x:true;")),
                 qPrintable(log()));
    }

    void lobbySnapshotForReview()
    {
        const QString dir = qEnvironmentVariable("LIGHTNING_LOBBY_SHOT_DIR");
        if (dir.isEmpty())
            QSKIP("set LIGHTNING_LOBBY_SHOT_DIR to write the lobby snapshot");
        QDir().mkpath(dir);
        for (const bool manage : { true, false }) {
            Lobby h;
            QVERIFY(buildLobby(h, false, manage, 720));
            const QImage img = h.window->grabWindow();
            QVERIFY(!img.isNull());
            QVERIFY(img.save(QDir(dir).filePath(
                manage ? QStringLiteral("lobby-after-manager.png")
                       : QStringLiteral("lobby-after-member.png"))));
        }
    }

    void anUnreadRoomNameWearsTheUnreadInkInEveryLayout()
    {
        const QColor mark(QStringLiteral("#A0FF98"));
        const QString custom = QStringLiteral(
            "AppTheme.customBase = 5;"
            "AppTheme.customOverrides = ({ roomNameUnread: '#A0FF98' });"
            "AppTheme.mode = 12; AppTheme.mode");

        for (const bool unread : { true, false }) {
            fxRawUnread = unread;
            ClassicRow h;
            const bool built = buildClassicRow(h, 0, 0, 0);
            fxRawUnread = false;
            QVERIFY(built);
            QCOMPARE(themeValue(h.row, custom).toInt(), 12);
            QCoreApplication::processEvents();
            auto *name = h.row->findChild<QQuickItem *>(QStringLiteral("roomNameLabel"));
            QVERIFY(name);
            const QColor ink = name->property("color").value<QColor>();
            if (unread)
                QCOMPARE(ink, mark);
            else
                QCOMPARE(ink, themeValue(h.row, QStringLiteral("AppTheme.roomName"))
                                  .value<QColor>());
            QVERIFY2(unread == (ink == mark), unread ? "classic unread" : "classic read");
        }

        for (const bool unread : { true, false }) {
            Harness h;
            QVERIFY(build(h, QStringLiteral(R"(
        ChannelDelegate {
            width: 300
            roomId: "!room:example.org"
            channelName: "general"
            rawUnread: %1
        })").arg(unread ? QStringLiteral("true") : QStringLiteral("false"))));
            QCOMPARE(themeValue(h.root, custom).toInt(), 12);
            QCoreApplication::processEvents();
            QQuickItem *row = h.item();
            QVERIFY(row);
            auto *loader = row->findChild<QQuickItem *>(QStringLiteral("channelNameLoader"));
            QVERIFY(loader);
            auto *name = loader->property("item").value<QQuickItem *>();
            QVERIFY(name);
            const QColor ink = name->property("color").value<QColor>();
            if (unread)
                QVERIFY2(ink == mark,
                         qPrintable(QStringLiteral("an unread channel is %1, not the "
                                                   "unread room name colour %2")
                                        .arg(ink.name(), mark.name())));
            else
                QCOMPARE(ink, themeValue(h.root, QStringLiteral("AppTheme.channelText"))
                                  .value<QColor>());
        }
    }

    void readRoomNamesAreDimmerThanUnreadOnEveryTheme()
    {
        Harness h;
        QVERIFY(build(h, QStringLiteral(R"(
        ChannelDelegate { width: 300; roomId: "!r:example.org"; channelName: "x" })")));
        QSet<QString> palettes;
        QStringList failures;
        int checked = 0;
        for (int mode = 1; mode <= 11; ++mode) {
            QCOMPARE(themeValue(h.root, QStringLiteral("AppTheme.mode = %1; AppTheme.mode")
                                            .arg(mode)).toInt(), mode);
            const auto c = [&](const char *token) {
                return asColor(themeValue(h.root, QStringLiteral("AppTheme.")
                                                      + QLatin1String(token)));
            };
            const QColor list = c("roomList");
            const QColor unread = c("roomNameUnread");
            palettes.insert(list.name() + unread.name());
            QCOMPARE(c("channelTextUnread"), unread);
            for (const char *token : { "roomName", "channelText" }) {
                const QColor read = c(token);
                const double ratio = contrastOf(read, list);
                const double gap = std::abs(lstar(read) - lstar(unread));
                ++checked;
                if (ratio < 4.5 || gap < 17.5)
                    failures << QStringLiteral("theme %1 %2 %3 on %4: %5:1, %6 L* from unread %7")
                                    .arg(mode).arg(QLatin1String(token), read.name(), list.name())
                                    .arg(ratio, 0, 'f', 2).arg(gap, 0, 'f', 1)
                                    .arg(unread.name());
            }
        }
        QCOMPARE(palettes.size(), 11);
        QCOMPARE(checked, 22);
        QVERIFY2(failures.isEmpty(), qPrintable(failures.join(QStringLiteral("\n"))));
    }

    void theThemePreviewDrawsAnUnreadRoomInBothLayouts()
    {
        for (const bool channels : { false, true }) {
            QQmlEngine engine;
            QQmlComponent c(&engine);
            c.setData(QStringLiteral(R"(
import QtQuick
import MatrixClient
Item {
    width: 1000
    height: 640
    ThemePreviewDemo {
        objectName: "demo"
        anchors.fill: parent
        pal: AppTheme.paletteForTheme(5)
        channels: %1
    }
}
)").arg(channels ? QStringLiteral("true") : QStringLiteral("false")).toUtf8(),
                      QUrl(QStringLiteral("qrc:/previewunread.qml")));
            std::unique_ptr<QObject> owner(c.create());
            QVERIFY2(owner, qPrintable(c.errorString()));
            auto *root = qobject_cast<QQuickItem *>(owner.get());
            QQuickWindow window;
            window.resize(1000, 640);
            root->setParentItem(window.contentItem());
            window.show();
            QVERIFY(QTest::qWaitForWindowExposed(&window));
            const QColor want = asColor(themeValue(root, QStringLiteral(
                "AppTheme.paletteForTheme(5).roomNameUnread")));
            const QColor read = asColor(themeValue(root, channels
                ? QStringLiteral("AppTheme.paletteForTheme(5).channelText")
                : QStringLiteral("AppTheme.paletteForTheme(5).roomName")));
            QVERIFY(want.isValid() && want != read);
            int drawn = 0;
            QList<QQuickItem *> stack{ root };
            while (!stack.isEmpty()) {
                QQuickItem *it = stack.takeLast();
                stack << it->childItems();
                if (!it->property("isThemeRegion").toBool() || !it->isVisible()
                        || it->property("role").toString() != QLatin1String("roomNameUnread"))
                    continue;
                QQuickItem *text = it->parentItem();
                QCOMPARE(text->property("color").value<QColor>(), want);
                QCOMPARE(int(text->property("font").value<QFont>().weight()),
                         int(QFont::Bold));
                ++drawn;
            }
            QVERIFY2(drawn > 0, channels ? "the Channels preview draws no unread room"
                                         : "the Classic preview draws no unread room");
        }
    }
};

QTEST_MAIN(ChannelRowGeometryQmlTest)
#include "ChannelRowGeometryQmlTest.moc"
