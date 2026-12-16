import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts
import MatrixClient

MenuItem {
    id: root

    property string iconName: ""
    property bool danger: false
    property string accel: ""
    property string accelIconName: ""
    property bool radio: false
    property bool radioSelected: false
    property bool checkSlot: false
    property bool wrapText: false

    readonly property bool _active: root.highlighted
        || (root.hovered && (!root.menu?.dialogShortcuts || root.menu.currentIndex < 0))
    readonly property color _ink: !root.enabled ? AppTheme.stormTextFaint
                                  : root.danger ? AppTheme.menuDangerText
                                  : root._active ? AppTheme.menuItemActiveText
                                  : AppTheme.menuItemText

    function requestMenuFit() {
        var owner = root.menu
        if (owner && owner.visible && typeof owner.refitWidth === "function")
            Qt.callLater(owner.refitWidth)
    }
    onImplicitWidthChanged: requestMenuFit()
    onVisibleChanged: requestMenuFit()

    implicitHeight: visible ? (wrapText
        ? Math.max(AppTheme.menuItemHeight,
                   menuLabel.implicitHeight + AppTheme.spacing4 * 2)
        : AppTheme.menuItemHeight) : 0
    padding: AppTheme.menuItemPadding
    leftPadding: AppTheme.menuItemPadding + 6
    topPadding: 0
    bottomPadding: 0

    Accessible.description: radio || checkSlot
        ? ((radio ? radioSelected : checked) ? qsTr("Selected")
                                             : qsTr("Not selected"))
        : ""

    // The Basic indicator is placed at leftPadding, outside this layout.
    indicator: Item {
        visible: false
    }

    contentItem: RowLayout {
        spacing: AppTheme.menuIconGap
        Loader {
            active: root.checkable && !root.radio
            visible: active
            sourceComponent: Item {
                implicitWidth: AppTheme.menuIconSize
                implicitHeight: AppTheme.menuIconSize
                Icon {
                    objectName: "menuItemCheck"
                    visible: root.checked
                    name: "check"
                    size: AppTheme.menuIconSize
                    anchors.centerIn: parent
                    color: root._ink
                }
            }
        }
        Loader {
            active: root.radio
            visible: active
            sourceComponent: StormNode {
                size: 16
                complete: root.radioSelected
                iconName: root.radioSelected ? "check" : ""
            }
        }
        ControlIcon {
            objectName: "menuItemIcon"
            visible: !root.radio && (root.checkSlot || root.iconName.length > 0)
            Layout.preferredWidth: AppTheme.menuIconSize
            name: root.checkSlot ? (root.checked ? "check" : "") : root.iconName
            size: AppTheme.menuIconSize
            color: !root.enabled ? AppTheme.stormTextFaint
                   : root.danger ? AppTheme.stormDanger
                   : root._active ? AppTheme.menuHighlightIcon
                   : AppTheme.stormTextMuted
        }
        ControlLabel {
            id: menuLabel
            objectName: "menuItemLabel"
            Layout.fillWidth: true
            text: root.text
            // Menu rows carry remote text (room, member, file names) and
            // MenuItem has no textFormat, so this label pins plain text.
            textFormat: Text.PlainText
            wrapMode: root.wrapText ? Text.WordWrap : Text.NoWrap
            elide: root.wrapText ? Label.ElideNone : Label.ElideRight
            font.family: AppTheme.menuFont
            font.pixelSize: AppTheme.textBody
            font.weight: AppTheme.weightStrong
            color: root.radio && !root.radioSelected && root.enabled
                   && !root._active ? AppTheme.stormTextMuted : root._ink
        }
        MenuKeycap {
            visible: root.accel.length > 0 || root.accelIconName.length > 0
            keys: root.accel
            iconName: root.accelIconName
            active: root._active && root.enabled && !root.danger
            danger: root.danger
        }
        Icon {
            visible: root.subMenu !== null && root.subMenu !== undefined
            name: "chevron_right"
            size: AppTheme.menuIconSize - 2
            color: root._active ? AppTheme.stormTextSecondary
                                : AppTheme.stormTextMuted
        }
    }

    background: Rectangle {
        radius: AppTheme.menuItemRadius
        color: root._active && root.enabled
               ? (root.danger ? Qt.alpha(AppTheme.menuDangerTint, 0.10)
                              : AppTheme.menuHighlight)
               : root.radio && root.radioSelected ? AppTheme.menuHighlight
               : "transparent"

        Icon {
            objectName: "menuItemBolt"
            visible: root._active && root.enabled && !root.danger
            name: "bolt"
            size: 12
            color: AppTheme.menuHighlightIcon
            anchors.verticalCenter: parent.verticalCenter
            anchors.left: parent.left
            anchors.leftMargin: 0
        }
    }
}
