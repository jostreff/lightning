import QtQuick
import QtQuick.Controls
import MatrixClient

Rectangle {
    id: root

    readonly property var tabs: app.roomTabs ? app.roomTabs.tabs : []
    property int focusedTabIndex: -1
    property int dragFrom: -1
    property int dragTarget: -1
    property bool committingDrag: false

    property var tabWidths: []

    function noteTabWidth(index, width) {
        var widths = tabWidths.slice()
        widths[index] = width
        tabWidths = widths
    }

    function dragTargetIndex(from, contentX) {
        var insertion = 0
        var start = 0
        for (var i = 0; i < tabs.length; ++i) {
            var w = tabWidths[i] || 0
            if (w > 0 && contentX > start + w / 2)
                insertion = i + 1
            start += w
        }
        return insertion > from ? insertion - 1 : insertion
    }
    Connections {
        target: app.roomTabs
        function onTabsChanged() {
            if (root.dragFrom >= 0 && !root.committingDrag) {
                root.dragFrom = -1
                root.dragTarget = -1
            }
        }
    }

    visible: app.settings.roomTabsEnabled && tabs.length > 0
             && app.currentScreen === 1
    implicitHeight: visible ? AppTheme.scaled(36) : 0
    color: AppTheme.timelineBackground

    Rectangle {
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        height: 1
        color: AppTheme.border
    }

    ListView {
        id: tabList
        objectName: "roomTabList"
        anchors.fill: parent
        orientation: ListView.Horizontal
        boundsBehavior: Flickable.StopAtBounds
        clip: true
        interactive: root.dragFrom < 0
        model: root.tabs
        onCountChanged: {
            if (root.dragFrom >= 0) {
                root.dragFrom = -1
                root.dragTarget = -1
            }
        }

        delegate: FocusScope {
            id: tabItem
            required property int index
            required property var modelData

            readonly property bool current: modelData.active === true
            readonly property string roomTitle: modelData.name || qsTr("Room")
            readonly property string label: modelData.threadPanel
                ? roomTitle + " · " + qsTr("Thread")
                : roomTitle
            readonly property bool unread: modelData.hasUnread === true
                || modelData.unreadCount > 0
                || modelData.highlightCount > 0
            readonly property bool dragging: tabDrag.active
            property real dragShift: 0
            property real dragStartSceneX: 0
            property real dragStartContentX: 0

            objectName: "roomTab_" + index
            width: Math.max(AppTheme.scaled(150),
                            Math.min(AppTheme.scaled(240),
                                     labelText.implicitWidth + AppTheme.spacing24 + AppTheme.spacing16))
            height: tabList.height
            activeFocusOnTab: true
            z: dragging ? 2 : 0
            opacity: dragging ? 0.85 : 1
            transform: Translate { x: tabItem.dragging ? tabItem.dragShift : 0 }
            Accessible.role: Accessible.PageTab
            Accessible.name: label
            Accessible.selected: current

            onActiveFocusChanged: {
                if (activeFocus)
                    root.focusedTabIndex = index
            }
            Component.onCompleted: {
                root.noteTabWidth(index, width)
                if (index === root.focusedTabIndex)
                    Qt.callLater(() => tabItem.forceActiveFocus(Qt.OtherFocusReason))
            }
            onWidthChanged: root.noteTabWidth(index, width)
            Component.onDestruction: {
                if (root.dragFrom === index) {
                    root.dragFrom = -1
                    root.dragTarget = -1
                }
            }

            Keys.onReturnPressed: app.roomTabs.activateTab(index)
            Keys.onEnterPressed: app.roomTabs.activateTab(index)
            Keys.onSpacePressed: app.roomTabs.activateTab(index)
            Keys.onLeftPressed: (event) => {
                if (event.modifiers & Qt.ControlModifier) {
                    if (index > 0) {
                        root.focusedTabIndex = index - 1
                        app.roomTabs.moveTab(index, index - 1)
                    }
                } else if (index > 0) {
                    tabList.currentIndex = index - 1
                    root.focusedTabIndex = index - 1
                    app.roomTabs.activateTab(index - 1)
                }
                event.accepted = true
            }
            Keys.onRightPressed: (event) => {
                if (event.modifiers & Qt.ControlModifier) {
                    if (index + 1 < tabList.count) {
                        root.focusedTabIndex = index + 1
                        app.roomTabs.moveTab(index, index + 1)
                    }
                } else if (index + 1 < tabList.count) {
                    tabList.currentIndex = index + 1
                    root.focusedTabIndex = index + 1
                    app.roomTabs.activateTab(index + 1)
                }
                event.accepted = true
            }
            Keys.onPressed: (event) => {
                if (event.key === Qt.Key_Delete) {
                    app.roomTabs.closeTab(index)
                    event.accepted = true
                }
            }

            Rectangle {
                anchors.fill: parent
                anchors.topMargin: AppTheme.spacing4
                anchors.bottomMargin: AppTheme.spacing4
                radius: AppTheme.radiusMd
                color: tabItem.current ? AppTheme.surface
                     : tabHover.hovered ? AppTheme.hover : "transparent"
                border.width: tabItem.activeFocus ? 1 : 0
                border.color: AppTheme.focusRing
            }

            HoverHandler {
                id: tabHover
                cursorShape: Qt.PointingHandCursor
            }

            TapHandler {
                enabled: root.dragFrom < 0
                acceptedButtons: Qt.LeftButton | Qt.MiddleButton
                onTapped: (eventPoint, button) => {
                    tabItem.forceActiveFocus(Qt.MouseFocusReason)
                    if (button === Qt.MiddleButton)
                        app.roomTabs.closeTab(tabItem.index)
                    else
                        app.roomTabs.activateTab(tabItem.index)
                }
            }

            DragHandler {
                id: tabDrag
                acceptedButtons: Qt.LeftButton
                target: null
                yAxis.enabled: false
                onActiveChanged: {
                    if (active) {
                        root.dragFrom = tabItem.index
                        root.dragTarget = tabItem.index
                        tabItem.dragShift = 0
                        tabItem.dragStartSceneX = centroid.scenePosition.x
                        tabItem.dragStartContentX = tabItem.x + centroid.position.x
                        tabItem.forceActiveFocus(Qt.MouseFocusReason)
                    } else {
                        if (root.dragTarget >= 0)
                            root.focusedTabIndex = root.dragTarget
                        if (root.dragFrom === tabItem.index
                            && root.dragTarget >= 0
                            && root.dragTarget !== root.dragFrom) {
                            root.committingDrag = true
                            app.roomTabs.moveTab(root.dragFrom, root.dragTarget)
                            root.committingDrag = false
                        }
                        root.dragFrom = -1
                        root.dragTarget = -1
                        tabItem.dragShift = 0
                    }
                }
                onCentroidChanged: {
                    if (!active || root.dragFrom !== tabItem.index)
                        return
                    tabItem.dragShift = centroid.scenePosition.x
                                       - tabItem.dragStartSceneX
                    root.dragTarget = root.dragTargetIndex(
                        tabItem.index,
                        tabItem.dragStartContentX + tabItem.dragShift)
                }
            }

            Avatar {
                id: tabAvatar
                objectName: "roomTabAvatar_" + tabItem.index
                anchors.left: parent.left
                anchors.leftMargin: AppTheme.spacing8
                anchors.verticalCenter: parent.verticalCenter
                size: AppTheme.scaled(18)
                width: size
                height: size
                labelSize: 9
                circle: modelData.isDirect === true
                squareRadius: AppTheme.radiusSm
                roomGlyph: modelData.isDirect !== true
                name: tabItem.roomTitle
                mxc: modelData.avatarUrl || ""
            }

            Text {
                id: labelText
                anchors.left: tabAvatar.right
                anchors.leftMargin: AppTheme.spacing6
                anchors.right: unreadBadge.visible ? unreadBadge.left
                                                   : closeButton.left
                anchors.rightMargin: AppTheme.spacing4
                anchors.verticalCenter: parent.verticalCenter
                text: tabItem.label
                textFormat: Text.PlainText
                elide: Text.ElideRight
                color: tabItem.current ? AppTheme.textPrimary
                                       : AppTheme.textSecondary
                font.pixelSize: AppTheme.textMeta
                font.weight: tabItem.current ? AppTheme.weightStrong
                                             : Font.Normal
            }

            Rectangle {
                id: unreadBadge
                objectName: "roomTabUnread_" + tabItem.index
                visible: tabItem.unread
                anchors.right: closeButton.left
                anchors.rightMargin: AppTheme.spacing4
                anchors.verticalCenter: parent.verticalCenter
                width: modelData.highlightCount > 0 || modelData.unreadCount > 1
                       ? Math.max(AppTheme.scaled(16), badgeText.implicitWidth
                                                      + AppTheme.spacing6)
                       : AppTheme.scaled(8)
                height: AppTheme.scaled(16)
                radius: height / 2
                color: modelData.highlightCount > 0
                       ? AppTheme.roomMentionBadge : AppTheme.unreadCountFill
                Text {
                    id: badgeText
                    anchors.centerIn: parent
                    visible: modelData.highlightCount > 0
                             || modelData.unreadCount > 1
                    text: modelData.highlightCount > 0
                          ? "@" + modelData.highlightCount
                          : String(modelData.unreadCount || "")
                    color: modelData.highlightCount > 0
                           ? AppTheme.mentionBadgeInk : AppTheme.unreadCountInk
                    font.pixelSize: AppTheme.scaled(10)
                    font.weight: AppTheme.weightStrong
                    textFormat: Text.PlainText
                }
            }

            IconButton {
                id: closeButton
                objectName: "roomTabClose_" + tabItem.index
                anchors.right: parent.right
                anchors.rightMargin: AppTheme.spacing4
                anchors.verticalCenter: parent.verticalCenter
                size: "sm"
                iconName: "close"
                iconSize: 12
                visible: tabItem.current || tabHover.hovered
                Accessible.name: qsTr("Close tab")
                ToolTip.text: Accessible.name
                ToolTip.visible: hovered
                onClicked: app.roomTabs.closeTab(tabItem.index)
            }

            Rectangle {
                objectName: "roomTabDropEdge_" + tabItem.index
                visible: root.dragFrom >= 0
                         && root.dragTarget === tabItem.index
                         && root.dragFrom !== tabItem.index
                anchors.top: parent.top
                anchors.bottom: parent.bottom
                x: root.dragTarget > root.dragFrom ? tabItem.width - width : 0
                width: AppTheme.scaled(3)
                color: AppTheme.accent
                z: 3
            }
        }
    }
}
