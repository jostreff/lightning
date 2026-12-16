import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

Item {
    id: root
    property string groupId: ""
    property var entries: []
    property bool expanded: false
    property var timelineModel: null
    property string menuEventId: ""
    signal toggleRequested()
    signal viewSourceRequested(string eventId)

    function copyToClipboard(value) {
        if (!value || value.length === 0)
            return
        var helper = Qt.createQmlObject(
                    "import QtQuick; TextEdit { visible: false }", root)
        helper.text = value
        helper.selectAll()
        helper.copy()
        if (typeof app !== "undefined" && typeof app.noteClipboardCopy === "function")
            app.noteClipboardCopy()
        helper.destroy()
    }
    function openEntryMenu(anchor, entry, x, y) {
        var eventId = entry && entry.eventId ? entry.eventId : ""
        if (eventId === "")
            return
        root.menuEventId = eventId
        var target = Overlay.overlay || root.Window.window.contentItem
        var p = anchor.mapToItem(target, x, y)
        entryMenu.popup(target, p.x, p.y)
    }
    function openMenuAt(x, y) {
        for (var i = 0; i < activityRepeater.count; ++i) {
            var block = activityRepeater.itemAt(i)
            if (!block)
                continue
            var p = block.mapFromItem(root, x, y)
            if (p.x >= 0 && p.x <= block.width && p.y >= 0 && p.y <= block.height) {
                root.openEntryMenu(block, block.modelData, p.x, p.y)
                return
            }
        }
    }
    readonly property string menuPermalink:
        root.menuEventId !== "" && root.timelineModel
        && typeof root.timelineModel.messagePermalink === "function"
        ? root.timelineModel.messagePermalink(root.menuEventId) : ""

    function entryIsCall(entry) {
        if (!entry)
            return false;
        var kind = entry.eventKind || "";
        return kind === "m.call" || kind === "m.call.video";
    }
    readonly property var entriesWithoutCalls: {
        if (!entries || entries.length === 0)
            return [];
        var kept = [];
        for (var i = 0; i < entries.length; ++i) {
            if (!root.entryIsCall(entries[i]))
                kept.push(entries[i]);
        }
        return kept;
    }
    readonly property int entryCount: entriesWithoutCalls.length
    readonly property bool hasSecurityChanges: {
        for (var i = 0; i < entriesWithoutCalls.length; ++i) {
            var kind = entriesWithoutCalls[i].eventKind || ""
            if (kind === "m.room.power_levels"
                || kind === "m.room.encryption"
                || kind === "m.room.join_rules"
                || kind === "m.room.history_visibility"
                || kind === "m.room.server_acl")
                return true
        }
        return false
    }
    readonly property bool canExpand: entryCount > 0
    readonly property bool onlyHiddenEvents: {
        for (var i = 0; i < entriesWithoutCalls.length; ++i) {
            if (entriesWithoutCalls[i].eventKind !== "hidden_event")
                return false
        }
        return entriesWithoutCalls.length > 0
    }

    function sameCalendarDay(a, b) {
        return a.getFullYear() === b.getFullYear()
               && a.getMonth() === b.getMonth()
               && a.getDate() === b.getDate()
    }
    function validDate(value) {
        if (!value || typeof value.getTime !== "function")
            return false
        return !isNaN(value.getTime())
    }
    // Same wording as the timeline's date dividers (MessageDelegate.dayLabel).
    function dayLabel(ts) {
        if (!root.validDate(ts))
            return ""
        var stamp = new Date(ts.getFullYear(), ts.getMonth(), ts.getDate())
        var now = new Date(AppLocale.dayStartMs)
        var days = Math.round((now.getTime() - stamp.getTime()) / 86400000)
        if (days === 0) return qsTr("Today")
        if (days === 1) return qsTr("Yesterday")
        if (days > 1 && days < 7)
            return Qt.locale(AppLocale.name).toString(ts, "dddd")
        return Qt.locale(AppLocale.name).toString(
            ts, ts.getFullYear() === now.getFullYear() ? "d MMMM"
                                                       : "d MMMM yyyy")
    }
    function timeLabel(value) {
        if (!root.validDate(value))
            return ""
        // Standalone component tests load this without the app context.
        if (typeof app !== "undefined" && app && app.settings)
            return Qt.formatTime(value, app.settings.clockTimeFormat)
        var locale = Qt.locale(AppLocale.name)
        return locale.toString(value, locale.timeFormat(Locale.ShortFormat))
    }

    readonly property bool spansDays: {
        if (root.entryCount < 2)
            return false
        var first = root.entriesWithoutCalls[0].timestamp
        var last = root.entriesWithoutCalls[root.entryCount - 1].timestamp
        return root.validDate(first) && root.validDate(last)
               && !root.sameCalendarDay(first, last)
    }
    readonly property int renderedEntryCount: activityRepeater.count
    readonly property real expandedContentHeight: expandedColumn.height
    implicitHeight: entryCount > 0 ? activityColumn.implicitHeight : 0

    Column {
        id: activityColumn
        width: parent.width
        height: implicitHeight
        spacing: 1

        Control {
            id: summaryRow
            objectName: "stateActivitySummary"
            width: parent.width
            height: implicitHeight
            implicitHeight: summaryContent.implicitHeight + AppTheme.spacingXS * 2
            enabled: root.canExpand
            hoverEnabled: true
            focusPolicy: root.canExpand ? Qt.StrongFocus : Qt.NoFocus
            Accessible.role: Accessible.Button
            Accessible.name: summaryLabel.text
            Accessible.description: root.expanded ? qsTr("Collapse room updates")
                                                  : qsTr("Expand room updates")

            background: Rectangle {
                radius: AppTheme.radiusSm
                color: summaryRow.hovered || summaryRow.activeFocus
                       ? AppTheme.hover : "transparent"
                border.width: summaryRow.visualFocus ? 2 : 0
                border.color: AppTheme.focusRing
            }
            contentItem: RowLayout {
                id: summaryContent
                spacing: AppTheme.spacingXS
                Icon {
                    objectName: "stateActivityChevron"
                    visible: root.canExpand
                    name: root.expanded ? "expand_more" : "chevron_right"
                    size: AppTheme.textSubtitle
                    color: AppTheme.textMuted
                }
                Label {
                    id: summaryLabel
                    objectName: "stateActivitySummaryLabel"
                    Layout.fillWidth: true
                    textFormat: Text.PlainText
                    text: {
                        if (root.entryCount === 0)
                            return qsTr("Room updated")
                        if (root.onlyHiddenEvents)
                            return qsTr("%n hidden event(s)",
                                        "collapsed group of events the timeline normally hides",
                                        root.entryCount)
                        var summary = root.spansDays
                            ? qsTr("%n room update(s) since %1",
                                   "collapsed state-event group spanning days",
                                   root.entryCount)
                                .arg(root.dayLabel(root.entriesWithoutCalls[0].timestamp))
                            : qsTr("%n room update(s)",
                                   "collapsed state-event group",
                                   root.entryCount)
                        if (root.hasSecurityChanges)
                            summary = qsTr("%1 · permissions or security changed")
                                .arg(summary)
                        return summary
                    }
                    color: AppTheme.textMuted
                    font.pixelSize: AppTheme.textMeta
                    elide: Label.ElideRight
                }
            }

            TapHandler {
                enabled: root.canExpand
                onTapped: {
                    summaryRow.forceActiveFocus(Qt.MouseFocusReason)
                    root.toggleRequested()
                }
            }
            TapHandler {
                objectName: "stateActivitySummaryContextTap"
                enabled: root.canExpand
                acceptedButtons: Qt.RightButton
                acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
                onTapped: (eventPoint, button) => {
                    if (root.expanded || root.entryCount !== 1)
                        return
                    // A collapsed single update has no entry block to hit.
                    var p = root.mapFromItem(summaryRow, eventPoint.position.x,
                                             eventPoint.position.y)
                    root.openEntryMenu(root, root.entriesWithoutCalls[0],
                                       p.x, p.y)
                }
            }
            Keys.onPressed: (event) => {
                if (root.canExpand
                    && (event.key === Qt.Key_Return || event.key === Qt.Key_Enter
                        || event.key === Qt.Key_Space)) {
                    root.toggleRequested()
                    event.accepted = true
                }
            }
        }

        Column {
            id: expandedColumn
            objectName: "stateActivityExpandedContent"
            x: AppTheme.spacingM
            width: Math.max(0, parent.width - x)
            height: visible ? implicitHeight : 0
            spacing: 1
            visible: root.expanded && root.canExpand

            Repeater {
                id: activityRepeater
                objectName: "stateActivityRepeater"
                model: expandedColumn.visible ? root.entriesWithoutCalls : []
                Column {
                    id: entryBlock
                    required property var modelData
                    required property int index
                    width: expandedColumn.width
                    spacing: 1

                    Label {
                        objectName: "stateActivityDayLabel"
                        // The first day is already the summary's "since" day.
                        visible: root.spansDays
                                 && root.validDate(entryBlock.modelData.timestamp)
                                 && entryBlock.index > 0
                                 && (!root.validDate(root.entriesWithoutCalls[entryBlock.index - 1].timestamp)
                                     || !root.sameCalendarDay(
                                         root.entriesWithoutCalls[entryBlock.index - 1].timestamp,
                                         entryBlock.modelData.timestamp))
                        text: root.dayLabel(entryBlock.modelData.timestamp)
                        textFormat: Text.PlainText
                        color: AppTheme.textMuted
                        font.pixelSize: AppTheme.textMeta
                        font.weight: Font.DemiBold
                        topPadding: entryBlock.index === 0 ? 0 : AppTheme.spacingXS
                    }

                    RowLayout {
                        id: entryRow
                        readonly property var modelData: entryBlock.modelData
                        objectName: "stateActivityEntry"
                        width: entryBlock.width
                        spacing: 6

                        readonly property bool hiddenEvent:
                            entryRow.modelData.eventKind === "hidden_event"
                        readonly property string entryGlyph: {
                            var kind = entryRow.modelData.eventKind || ""
                            if (kind === "hidden_event")
                                return "visibility_off"
                            if (kind === "membership") {
                                var change = entryRow.modelData.membershipChange || ""
                                if (change === "joined")
                                    return "keyboard_tab"
                                if (change === "left")
                                    return "logout"
                                if (change === "invited")
                                    return "person_add"
                                if (change === "kicked" || change === "revoked")
                                    return "person_remove"
                                if (change === "banned")
                                    return "block"
                                if (change === "unbanned")
                                    return "check_circle"
                                return "group"
                            }
                            if (kind === "member_profile")
                                return "edit_square"
                            if (kind === "m.room.name" || kind === "m.room.topic")
                                return "edit_square"
                            if (kind === "m.room.avatar")
                                return "image"
                            if (kind === "m.room.encryption")
                                return "lock"
                            if (kind === "m.room.pinned_events")
                                return "push_pin"
                            if (kind === "m.room.canonical_alias")
                                return "link"
                            if (kind === "m.room.power_levels")
                                return "shield"
                            return "info"
                        }

                        Icon {
                            name: entryRow.entryGlyph
                            size: AppTheme.textMeta
                            color: AppTheme.textMuted
                            Layout.alignment: Qt.AlignTop
                            Layout.topMargin: 2
                            Accessible.ignored: true
                        }

                        Label {
                        objectName: "stateActivityEntryText"
                        Layout.fillWidth: true
                        height: Math.max(16, implicitHeight)
                        text: entryRow.modelData.description || ""
                        font.italic: entryRow.hiddenEvent
                        // Mandatory, a security control: the sentence embeds remote
                        // display names, and AutoText would promote markup to
                        // StyledText, so an <img> in a name would make every viewer
                        // fetch its URL. Plain text fetches nothing.
                        textFormat: Text.PlainText
                        color: AppTheme.textMuted
                        font.pixelSize: AppTheme.textMeta
                        lineHeight: AppTheme.lineHeightBody
                        lineHeightMode: Text.ProportionalHeight
                        wrapMode: Text.WordWrap
                        Accessible.name: text
                        }

                        Label {
                            objectName: "stateActivityEntryTime"
                            visible: text.length > 0
                            text: root.timeLabel(entryRow.modelData.timestamp)
                            textFormat: Text.PlainText
                            color: AppTheme.textMuted
                            font.pixelSize: AppTheme.textMeta
                            Layout.alignment: Qt.AlignTop
                            Accessible.ignored: true
                        }
                    }
                }
            }
        }
    }

    AppMenu {
        id: entryMenu
        objectName: "stateEventContextMenu"
        menuWidth: AppTheme.menuWidthMessage
        contextLabel: qsTr("Room update")
        AppMenuItem {
            objectName: "stateRowViewSourceMenuItem"
            iconName: "code"
            text: qsTr("View source")
            enabled: root.menuEventId !== ""
            onTriggered: root.viewSourceRequested(root.menuEventId)
        }
        AppMenuItem {
            objectName: "stateRowCopyLinkMenuItem"
            iconName: "link"
            text: qsTr("Copy link to event")
            enabled: root.menuPermalink.length > 0
            onTriggered: root.copyToClipboard(root.menuPermalink)
        }
        AppMenuItem {
            objectName: "stateRowCopyEventIdMenuItem"
            iconName: "content_copy"
            text: qsTr("Copy event ID")
            enabled: root.menuEventId !== ""
            onTriggered: root.copyToClipboard(root.menuEventId)
        }
    }
}
