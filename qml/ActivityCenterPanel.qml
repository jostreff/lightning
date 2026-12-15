import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient
import "DialogListKeys.js" as DialogListKeys

Dialog {
    id: root
    objectName: "activityCenterDialog"
    modal: true
    Overlay.modal: Rectangle { color: AppTheme.modalScrim }
    focus: true
    standardButtons: Dialog.NoButton
    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
    parent: Overlay.overlay
    width: Math.min(620, parent ? parent.width - AppTheme.spacing24 * 2 : 620)
    height: Math.min(640, parent ? parent.height - AppTheme.spacing24 * 2 : 640)
    anchors.centerIn: parent
    padding: AppTheme.spacing16

    readonly property var activity: app.activity
    readonly property var outbox: (typeof app !== "undefined" && app && app.outbox)
                                  ? app.outbox : null
    property string threadScope: "unread"
    property Item pointerResult: null
    property point lastResultPointerPosition: Qt.point(-1, -1)
    property bool unsentFilter: false
    readonly property bool unsentAvailable: !!outbox
        && (outbox.count > 0 || outbox.health !== "healthy")
    readonly property bool showingUnsent: unsentFilter
    onUnsentAvailableChanged: {
        if (!unsentAvailable && unsentFilter)
            Qt.callLater(root.leaveUnavailableUnsent)
    }
    readonly property bool showingThreads: !showingUnsent && !!activity
                                          && activity.filter === "threads"
    readonly property bool showingFollowUps: !showingUnsent && !!activity
                                            && activity.filter === "todo"
    readonly property var followUps: typeof app !== "undefined" ? app.followUps : null
    // A closed panel must not rescan timelines on every sync burst.
    readonly property int liveThreadRevision: opened && activity
                                              ? activity.threadActivityRevision : 0
    readonly property var threadRows: {
        if (!showingThreads || !activity || !activity.threadActivity)
            return []
        var revision = liveThreadRevision
        return activity.threadActivity(threadScope)
    }
    onShowingThreadsChanged: pointerResult = null
    onShowingFollowUpsChanged: pointerResult = null
    onShowingUnsentChanged: pointerResult = null
    onOpened: {
        pointerResult = null
        if (showingUnsent) {
            unsentList.forceActiveFocus(Qt.PopupFocusReason)
        } else if (showingFollowUps) {
            followUpList.forceActiveFocus(Qt.PopupFocusReason)
        } else if (showingThreads) {
            if (activity.refreshThreadFollowing)
                activity.refreshThreadFollowing()
            threadList.forceActiveFocus(Qt.PopupFocusReason)
        } else {
            listView.forceActiveFocus(Qt.PopupFocusReason)
        }
    }

    onClosed: {
        if (!activity)
            return
        activity.searchQuery = ""
        if (activity.releaseSeenRows)
            activity.releaseSeenRows()
    }

    function leaveUnavailableUnsent() {
        // A snapshot can change health before it replaces the rows.
        if (unsentAvailable || !unsentFilter)
            return
        unsentFilter = false
        if (!opened)
            return
        var target = showingFollowUps ? followUpList
                   : showingThreads ? threadList : listView
        target.forceActiveFocus(Qt.ShortcutFocusReason)
    }

    function openPanel() {
        openOnFilter("all")
    }
    function openThreads() {
        openOnFilter("threads")
    }
    function openOnFilter(filter) {
        unsentFilter = false
        if (activity)
            activity.filter = filter
        open()
    }

    function dialogAction(event) {
        if (!root.opened || activityOptionsMenu.visible || !app.shortcuts
                || (activitySearch.activeFocus && activitySearch.inputMethodComposing))
            return ""
        const copying = activitySearch.activeFocus && activitySearch.selectedText.length > 0
                        && (event.matches(StandardKey.Copy) || event.matches(StandardKey.Cut))
        const action = app.shortcuts.dialogActionForKey(event.key, event.modifiers, copying)
        if (action === "dialog.submit" || (action === "dialog.focusInput" && !activitySearch.visible))
            return ""
        return action
    }
    function isFindKey(event) {
        if (root.showingUnsent)
            return false
        if (!app.shortcuts)
            return event.key === Qt.Key_F && event.modifiers === Qt.ControlModifier
        const seq = app.shortcuts.sequenceFromKeyEvent(event.key, event.modifiers)
        return seq.length > 0 && seq === app.shortcuts.sequenceFor("room.find")
    }
    function searchHasText() {
        return !root.showingUnsent && (activitySearch.text.length > 0
            || (!!root.activity && root.activity.searchQuery.length > 0))
    }
    function clearSearch() {
        activitySearch.clear()
        if (root.activity)
            root.activity.searchQuery = ""
    }
    function focusSearch() {
        root.pointerResult = null
        activitySearch.forceActiveFocus(Qt.ShortcutFocusReason)
        activitySearch.selectAll()
    }
    function activeResults() {
        return root.showingUnsent ? unsentList
             : root.showingFollowUps ? followUpList
             : root.showingThreads ? threadList : listView
    }
    function pointAtResult(position) {
        if (!root.opened || activityOptionsMenu.visible)
            return
        const last = root.lastResultPointerPosition
        // Scrolling a row under a parked pointer must not take over selection.
        if (Math.abs(last.x - position.x) < 1 && Math.abs(last.y - position.y) < 1)
            return
        root.lastResultPointerPosition = position
        const list = root.activeResults()
        const local = list.contentItem.mapFromItem(null, position.x, position.y)
        const item = list.itemAt(local.x, local.y)
        root.pointerResult = item
        if (item)
            list.currentIndex = item.index
    }
    function focusResult(list, index) {
        root.pointerResult = null
        if (list.count > 0) {
            list.currentIndex = Math.max(0, Math.min(list.count - 1, index))
            list.positionViewAtIndex(list.currentIndex, ListView.Contain)
        }
        list.forceActiveFocus(Qt.ShortcutFocusReason)
    }
    function typedText(event) {
        if (root.showingUnsent
                || (event.modifiers & (Qt.ControlModifier | Qt.AltModifier | Qt.MetaModifier)))
            return ""
        const t = event.text || ""
        return t.length > 0 && t.trim().length > 0 && t.charCodeAt(0) >= 32
               && t.charCodeAt(0) !== 127 ? t : ""
    }
    function overridesShortcut(event) {
        return !activityOptionsMenu.visible
            && (root.dialogAction(event) !== ""
                || (activitySearch.visible && root.isFindKey(event))
                || (event.key === Qt.Key_Escape && root.searchHasText()))
    }
    function handleDialogKey(event) {
        if (activityOptionsMenu.visible)
            return false
        if (event.key === Qt.Key_Escape && root.searchHasText()) {
            if (!activitySearch.activeFocus && root.activeResults().activeFocus)
                root.focusSearch()
            else
                root.clearSearch()
            event.accepted = true
            return true
        }
        const action = root.dialogAction(event)
        switch (action) {
        case "dialog.close":
            event.accepted = true
            if (!event.isAutoRepeat)
                root.close()
            return true
        case "dialog.focusInput":
            root.pointerResult = null
            activitySearch.forceActiveFocus(Qt.ShortcutFocusReason)
            break
        case "dialog.activate": {
            event.accepted = true
            const list = root.activeResults()
            if (event.isAutoRepeat)
                return true
            if (list.activeFocus || (root.pointerResult && root.pointerResult === list.currentItem)) {
                if (DialogListKeys.visibleOrRevealCurrent(list))
                    list.openCurrent()
            }
            return true
        }
        case "dialog.previousItem":
        case "dialog.nextItem": {
            const list = root.activeResults()
            const next = action === "dialog.nextItem"
            if (activitySearch.activeFocus) {
                if (list.count > 0)
                    root.focusResult(list, next ? 0 : list.count - 1)
            } else {
                root.focusResult(list, list.currentIndex < 0 ? 0
                                 : list.currentIndex + (next ? 1 : -1))
            }
            break
        }
        default:
            if (activitySearch.visible && root.isFindKey(event)) {
                root.focusSearch()
                break
            }
            if (root.activeResults().activeFocus
                    && [Qt.Key_Up, Qt.Key_Down, Qt.Key_Home, Qt.Key_End,
                        Qt.Key_PageUp, Qt.Key_PageDown].indexOf(event.key) !== -1)
                root.pointerResult = null
            const typed = activitySearch.visible && !activitySearch.activeFocus
                        ? root.typedText(event) : ""
            if (typed.length === 0)
                return false
            activitySearch.forceActiveFocus(Qt.ShortcutFocusReason)
            activitySearch.insert(activitySearch.cursorPosition, typed)
            if (root.activity)
                root.activity.searchQuery = activitySearch.text
        }
        event.accepted = true
        return true
    }

    function openEntry(entryId) {
        if (!root.activity)
            return
        root.activity.open(entryId)
        root.close()
    }

    // Single-pass %N substitution. QML's String.arg() takes ONE argument and
    // each call rewrites the lowest-numbered marker anywhere in the string,
    // including markers an earlier substitution inserted, so a reaction key or
    // a room name containing "%2" could rewrite the sentence. This replaces
    // every marker of the TEMPLATE once and never rescans the inserted text.
    function fill(template, values) {
        return template.replace(/%([1-9])/g, function(m, d) {
            var i = parseInt(d, 10) - 1
            return i < values.length ? String(values[i]) : m
        })
    }
    function isolate(name) {
        var n = String(name === undefined || name === null ? "" : name)
        n = n.replace(/[\u202A-\u202E\u2066-\u2069]/g, "")
        return "\u2068" + n + "\u2069"
    }
    function reactionDisplay(key) {
        var k = key || ""
        if (k.indexOf("mxc://") !== 0)
            return k
        var code = ""
        if (typeof app !== "undefined" && app.stickers) {
            var rev = app.stickers.revision
            code = app.stickers.shortcodeForUrl(k)
        }
        return code && code.length > 0 ? code : qsTr("custom emoji")
    }
    function previewText(kind, preview, reactionKey) {
        var p = preview || ""
        if (kind === "reaction")
            return reactionDisplay(reactionKey || p)
        return p.indexOf("mxc://") === 0 ? reactionDisplay(p) : p
    }
    function rowAccessibleName(kind, reactionKey, roomName, senderName,
                               senderId, preview, encrypted, seen, timestampMs) {
        var body = encrypted ? qsTr("encrypted message")
                             : previewText(kind, preview, reactionKey)
        var vals = [kindLabel(kind, reactionKey), isolate(roomName),
                    isolate(senderLabel(senderName, senderId)), body,
                    timeLabel(timestampMs)]
        return fill(seen ? qsTr("%1 in %2, %3: %4, %5")
                         : qsTr("Unread. %1 in %2, %3: %4, %5"), vals)
    }

    readonly property var horizonChoices: [7, 14, 30, 60, 90, 180, 365, 0]

    function kindIcon(kind) {
        switch (kind) {
        case "dm": return "chat_bubble"
        case "mention": return "alternate_email"
        case "room_mention": return "alternate_email"
        case "reply": return "reply"
        case "thread": return "forum"
        case "reaction": return "add_reaction"
        case "invite": return "group_add"
        case "keyword": return "tag"
        }
        return "notifications"
    }
    function kindLabel(kind, reactionKey) {
        switch (kind) {
        case "mention": return qsTr("Mentioned you")
        case "room_mention": return qsTr("Mentioned everyone")
        case "reply": return qsTr("Replied to you")
        case "thread": return qsTr("Replied in your thread")
        case "reaction": return fill(qsTr("Reacted %1 to your message"),
                                     [reactionDisplay(reactionKey)])
        case "dm": return qsTr("New direct message")
        case "invite": return qsTr("Invited you")
        case "keyword": return qsTr("Keyword")
        case "highlight": return qsTr("Mention or keyword")
        }
        return ""
    }
    function timeLabel(ms) {
        if (!ms || ms <= 0)
            return ""
        var d = new Date(ms)
        var now = new Date()
        var sameDay = d.getFullYear() === now.getFullYear()
                      && d.getMonth() === now.getMonth()
                      && d.getDate() === now.getDate()
        return sameDay ? Qt.formatTime(d, app.settings.clockTimeFormat)
                       : Qt.locale(AppLocale.name).toString(d, Locale.ShortFormat)
    }
    function senderLabel(senderName, senderId) {
        var n = senderName || ""
        if (n.length === 0 || n === senderId) {
            var id = senderId || ""
            if (id.charAt(0) === "@")
                id = id.substring(1)
            var colon = id.indexOf(":")
            return colon > 0 ? id.substring(0, colon) : id
        }
        return n
    }

    background: Rectangle {
        radius: AppTheme.radiusLg
        color: AppTheme.stormPanel
        border.color: AppTheme.stormBorder
        border.width: 1
    }

    contentItem: ColumnLayout {
        id: panelColumn
        Keys.onShortcutOverride: (event) => {
            if (root.overridesShortcut(event))
                event.accepted = true
        }
        Keys.onPressed: (event) => root.handleDialogKey(event)
        spacing: AppTheme.spacing12

        RowLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            Label {
                text: qsTr("Activity")
                color: AppTheme.stormText
                font.family: AppTheme.menuFont
                font.pixelSize: AppTheme.textTitle
                font.weight: AppTheme.weightBold
            }
            StatusChip {
                storm: true
                visible: !root.showingUnsent && root.activity
                         && root.activity.unseenCount > 0
                label: root.activity
                       ? qsTr("%n new", "", root.activity.unseenCount) : ""
                tone: "bolt"
            }
            Item { Layout.fillWidth: true }
            AppButton {
                objectName: "activityMarkAllSeen"
                visible: !root.showingUnsent
                Keys.forwardTo: [dialogKeySink]
                storm: true
                kind: "ghost"
                size: "sm"
                iconName: "done_all"
                text: qsTr("Mark all seen")
                enabled: root.activity && root.activity.unseenCount > 0
                onClicked: root.activity.markAllSeen()
            }
            IconButton {
                id: activityOptionsButton
                objectName: "activityOptionsButton"
                visible: !root.showingUnsent
                Keys.forwardTo: [dialogKeySink]
                storm: true
                iconName: "more_horiz"
                size: "sm"
                Accessible.name: qsTr("Activity options")
                onClicked: activityOptionsMenu.open()
                AppMenu {
                    id: activityOptionsMenu
                    objectName: "activityOptionsMenu"
                    dialogShortcuts: app.shortcuts
                    parent: activityOptionsButton
                    x: activityOptionsButton.width - width
                    y: activityOptionsButton.height + 4
                    menuWidth: 280
                    onOpened: root.pointerResult = null

                    MenuSectionLabel {
                        text: qsTr("Hide read activity older than")
                        leftPadding: AppTheme.spacing12
                        rightPadding: AppTheme.spacing12
                        topPadding: AppTheme.spacing4
                        bottomPadding: AppTheme.spacing4
                    }
                    Repeater {
                        model: root.horizonChoices
                        delegate: AppMenuItem {
                            required property var modelData
                            objectName: "activityHorizon" + modelData
                            radio: true
                            radioSelected: !!root.activity
                                           && root.activity.readHorizonDays === modelData
                            text: modelData === 0 ? qsTr("Never hide")
                                  : modelData % 365 === 0
                                    ? qsTr("%n year(s)", "", modelData / 365)
                                    : qsTr("%n day(s)", "", modelData)
                            onTriggered: {
                                if (root.activity)
                                    root.activity.readHorizonDays = modelData
                            }
                        }
                    }
                    MenuSectionLabel {
                        text: qsTr("Unread rows are always shown")
                        leftPadding: AppTheme.spacing12
                        rightPadding: AppTheme.spacing12
                        topPadding: AppTheme.spacing4
                        bottomPadding: AppTheme.spacing4
                    }
                }
            }
            IconButton {
                Keys.forwardTo: [dialogKeySink]
                storm: true
                iconName: "close"
                size: "sm"
                Accessible.name: qsTr("Close")
                onClicked: root.close()
            }
        }

        SegmentedControl {
            objectName: "activityFilter"
            keyForwardTargets: [dialogKeySink]
            storm: true
            dense: true
            fitWidth: true
            Layout.fillWidth: true
            model: {
                var tabs = [
                    { value: "all", label: qsTr("All"),
                      tip: qsTr("Everything addressed to you, newest first") },
                    { value: "mentions", label: qsTr("Mentions") },
                    { value: "replies", label: qsTr("Replies") },
                    { value: "threads", label: qsTr("Threads") }
                ]
                if (root.followUps)
                    tabs.push({ value: "todo", label: qsTr("To do"),
                                tip: qsTr("Messages you marked as needing a reply or waiting") })
                if (root.unsentAvailable)
                    tabs.push({ value: "unsent", label: qsTr("Unsent"),
                                tip: qsTr("Messages and files that have not reached the server yet") })
                if (!root.activity || root.activity.reactionsVisible !== false)
                    tabs.push({ value: "reactions", label: qsTr("Reactions") })
                tabs.push({ value: "invites", label: qsTr("Invites") },
                          { value: "keywords", label: qsTr("Keywords") })
                return tabs
            }
            current: root.showingUnsent ? "unsent"
                                       : (root.activity ? root.activity.filter : "all")
            onActivated: (value) => {
                if (value === "unsent") {
                    if (!root.unsentAvailable)
                        return
                    root.unsentFilter = true
                    Qt.callLater(function() {
                        if (root.opened && root.showingUnsent)
                            unsentList.forceActiveFocus(Qt.ShortcutFocusReason)
                    })
                    return
                }
                root.unsentFilter = false
                if (!root.activity) return
                root.activity.filter = value
                if (value === "threads" && root.activity.refreshThreadFollowing)
                    root.activity.refreshThreadFollowing()
                Qt.callLater(function() {
                    (value === "todo" ? followUpList
                     : value === "threads" ? threadList : listView)
                        .forceActiveFocus(Qt.ShortcutFocusReason)
                })
            }
        }

        SegmentedControl {
            objectName: "threadActivityScope"
            visible: root.showingThreads
            keyForwardTargets: [dialogKeySink]
            storm: true
            dense: true
            fitWidth: true
            Layout.fillWidth: true
            model: [
                { value: "unread", label: qsTr("Unread") },
                { value: "mentioned", label: qsTr("Mentioned") },
                { value: "participating", label: qsTr("Participating") },
                { value: "following", label: qsTr("Following") },
                { value: "todo", label: qsTr("To do"),
                  tip: qsTr("Threads you marked, saved or set a reminder in") },
                { value: "all", label: qsTr("All known") }
            ]
            current: root.threadScope
            onActivated: (value) => root.threadScope = value
        }
        Label {
            visible: root.showingThreads
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.textMeta
            text: qsTr("Threads found through activity in this account. Older and unrelated threads may be missing. Muted rooms are hidden. Opening this list does not mark threads read.")
        }

        RowLayout {
            Layout.fillWidth: true
            visible: !root.showingUnsent && root.activity
                     && root.activity.filter === "keywords"
            spacing: AppTheme.spacing8
            Label {
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.textBody
                text: qsTr("Keywords are managed in Settings, under Notifications.")
            }
            AppButton {
                objectName: "activityOpenKeywordSettings"
                Keys.forwardTo: [dialogKeySink]
                storm: true
                kind: "secondary"
                size: "sm"
                text: qsTr("Open keyword settings")
                onClicked: {
                    root.close()
                    app.showSettingsSection("notifications")
                }
            }
        }

        readonly property bool historyHintApplies: !!root.activity
            && root.activity.historyUnavailable
            && root.activity.filter !== "invites"
            && root.activity.filter !== "keywords"
            && !root.showingThreads
            && !root.showingUnsent

        RowLayout {
            objectName: "activitySearchRow"
            visible: !root.showingFollowUps && !root.showingUnsent
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            TextField {
                id: activitySearch
                objectName: "activitySearch"
                Layout.fillWidth: true
                placeholderText: qsTr("Search loaded activity")
                Accessible.name: placeholderText
                text: root.activity ? root.activity.searchQuery : ""
                onTextEdited: if (root.activity) root.activity.searchQuery = text
                Keys.onPressed: (event) => {
                    if (activitySearch.selectedText.length > 0
                            && (event.matches(StandardKey.Copy) || event.matches(StandardKey.Cut))) {
                        if (event.matches(StandardKey.Cut))
                            activitySearch.cut()
                        else
                            activitySearch.copy()
                        if (typeof app !== "undefined"
                                && typeof app.noteClipboardCopy === "function")
                            app.noteClipboardCopy()
                        event.accepted = true
                    } else if (!root.handleDialogKey(event)
                            && event.key === Qt.Key_Down && event.modifiers === Qt.NoModifier
                            && !activitySearch.inputMethodComposing) {
                        const list = root.activeResults()
                        if (list.count > 0)
                            root.focusResult(list, 0)
                        event.accepted = true
                    }
                }
            }
            IconButton {
                objectName: "activityUnseenOnly"
                Keys.forwardTo: [dialogKeySink]
                visible: !root.showingThreads && !root.showingUnsent
                storm: true
                size: "sm"
                id: unseenOnlyButton
                active: !!root.activity && root.activity.unseenOnly === true
                // The unseen marker the rows carry, not a radio: a filled
                // radio glyph reads as "on" while the filter is off.
                Rectangle {
                    objectName: "activityUnseenOnlyDot"
                    anchors.centerIn: parent
                    width: 8
                    height: 8
                    radius: 4
                    color: unseenOnlyButton.contentItem.color
                }
                Accessible.role: Accessible.CheckBox
                Accessible.checkable: true
                Accessible.checked: active
                Accessible.name: qsTr("Unseen only")
                ToolTip.text: active ? qsTr("Showing unseen activity only")
                                     : qsTr("Show unseen activity only")
                ToolTip.visible: hovered
                ToolTip.delay: 500
                onClicked: if (root.activity)
                    root.activity.unseenOnly = !root.activity.unseenOnly
            }
            IconButton {
                objectName: "activityFavouritesOnly"
                Keys.forwardTo: [dialogKeySink]
                visible: !root.showingUnsent && !!app.roomList
                         && app.roomList.roomFavouritesSupported === true
                storm: true
                size: "sm"
                iconName: "star"
                active: !!root.activity && root.activity.favouritesOnly === true
                Accessible.role: Accessible.CheckBox
                Accessible.checkable: true
                Accessible.checked: active
                Accessible.name: qsTr("Favourites only")
                ToolTip.text: active ? qsTr("Showing activity from favourite rooms only")
                                     : qsTr("Show activity from favourite rooms only")
                ToolTip.visible: hovered
                ToolTip.delay: 500
                onClicked: if (root.activity)
                    root.activity.favouritesOnly = !root.activity.favouritesOnly
            }
        }

        CatchUpCard {
            Layout.fillWidth: true
            live: root.opened
            activity: root.activity
            visible: hasContent && !root.showingUnsent && !!root.activity
                     && root.activity.filter === "all"
                     && root.activity.searchQuery.length === 0
            onEntryOpened: root.close()
        }

        UnifiedInboxSection {
            Layout.fillWidth: true
            visible: hasContent && !root.showingUnsent && !!root.activity
                     && root.activity.filter === "all"
                     && root.activity.searchQuery.length === 0
            onEntryOpened: root.close()
            onSettingsOpened: root.close()
        }

        Label {
            objectName: "activityHistoryUnavailable"
            visible: panelColumn.historyHintApplies && listView.count > 0
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.textMeta
            text: qsTr("Older activity is not available from this server.")
        }

        Label {
            objectName: "activityEmptyState"
            visible: root.showingUnsent ? false
                     : root.showingFollowUps ? followUpList.count === 0
                     : root.showingThreads ? threadList.count === 0
                                           : listView.count === 0
            Layout.fillWidth: true
            Layout.topMargin: AppTheme.spacing24
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.WordWrap
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.textBody
            text: {
                if (!root.activity)
                    return ""
                if (root.showingFollowUps)
                    return qsTr("Nothing to do. Mark a message as needing a reply from its menu and it stays here until you mark it done.")
                if (root.activity && root.activity.searchQuery.trim().length > 0)
                    return qsTr("No loaded activity matches your search.")
                if (root.activity.unseenOnly && !root.showingThreads)
                    return qsTr("Nothing new.")
                if (root.activity.favouritesOnly)
                    return qsTr("No activity from favourite rooms.")
                if (root.showingThreads) {
                    var revision = root.activity.threadActivityRevision
                    var coverage = root.activity.threadCoverage
                        ? root.activity.threadCoverage(root.threadScope) : ""
                    if (coverage === "no_follow_support")
                        return qsTr("This server does not say which threads you follow.")
                    if (coverage === "history_unavailable")
                        return qsTr("Older activity is not available from this server, so threads may be missing. New thread replies will show up here as they arrive.")
                    if (root.threadScope === "todo")
                        return qsTr("No threads with a reply mark, a saved message or a reminder.")
                    if (root.threadScope === "mentioned")
                        return qsTr("No threads that mention you found in recent activity.")
                }
                if (root.showingThreads)
                    return root.threadScope === "following"
                           ? qsTr("No followed threads found in recent activity.")
                           : root.threadScope === "unread"
                             ? qsTr("No unread threads found in recent activity.")
                             : qsTr("No threads found in recent activity.")
                if (panelColumn.historyHintApplies)
                    return qsTr("Older activity is not available from this server. New mentions, replies and reactions will show up here as they arrive.")
                switch (root.activity.filter) {
                case "keywords":
                    return root.activity.keywords.length === 0
                           ? qsTr("No keywords are set. Add some in Settings, under Notifications.")
                           : qsTr("No message has used your keywords yet.")
                case "invites": return qsTr("No pending invites.")
                case "reactions": return qsTr("Nobody has reacted to your messages yet.")
                default: return qsTr("Nothing here yet. Mentions, replies and reactions to you will show up as they arrive.")
                }
            }
        }

        Item {
            id: listHost
            Item {
                id: dialogKeySink
                Keys.onPressed: (event) => root.handleDialogKey(event)
            }
            Layout.fillWidth: true
            Layout.fillHeight: true
            HoverHandler {
                onPointChanged: if (hovered) root.pointAtResult(point.scenePosition)
                onHoveredChanged: if (!hovered) root.pointerResult = null
            }
            Connections {
                target: root.activeResults()
                function onContentYChanged() { root.pointerResult = null }
            }
            ListView {
                id: listView
                objectName: "activityList"
                Keys.forwardTo: [dialogKeySink]
                anchors.fill: parent
                clip: true
                spacing: AppTheme.spacing4
                model: root.activity
                visible: !root.showingThreads && !root.showingFollowUps
                         && !root.showingUnsent
                activeFocusOnTab: true
                keyNavigationEnabled: true
                currentIndex: 0
                Accessible.role: Accessible.List
                Accessible.name: qsTr("Activity")
                Keys.onReturnPressed: listView.openCurrent()
                Keys.onEnterPressed: listView.openCurrent()
                Keys.onSpacePressed: listView.openCurrent()
                Keys.onPressed: function(event) {
                    if (listView.count === 0)
                        return
                    var page = Math.max(1, Math.floor(listView.height / 64))
                    var target = -1
                    switch (event.key) {
                    case Qt.Key_Home: target = 0; break
                    case Qt.Key_End: target = listView.count - 1; break
                    case Qt.Key_PageUp:
                        target = Math.max(0, listView.currentIndex - page); break
                    case Qt.Key_PageDown:
                        target = Math.min(listView.count - 1,
                                          listView.currentIndex + page); break
                    default: return
                    }
                    listView.currentIndex = target
                    listView.positionViewAtIndex(target, ListView.Contain)
                    event.accepted = true
                }
                onActiveFocusChanged: if (activeFocus && count > 0)
                    positionViewAtIndex(Math.max(0, currentIndex), ListView.Contain)
                function openCurrent() {
                    if (listView.currentIndex >= 0 && listView.currentIndex < listView.count
                            && listView.currentItem)
                        root.openEntry(listView.currentItem.entryId)
                }
                ScrollBar.vertical: ScrollBar { }
                footer: Item {
                    width: listView.width
                    height: root.activity && root.activity.activityHasMore
                            ? AppTheme.buttonHeightSm + AppTheme.spacing12 : 0
                    AppButton {
                        objectName: "activityLoadOlder"
                        anchors.centerIn: parent
                        visible: parent.height > 0
                        storm: true
                        kind: "ghost"
                        size: "sm"
                        enabled: root.activity && !root.activity.threadPageLoading
                        text: root.activity && root.activity.threadPageLoading
                              ? qsTr("Loading…")
                              : root.activity && root.activity.threadPageFailed
                                ? qsTr("Retry older activity")
                                : qsTr("Load older activity")
                        onClicked: root.activity.loadOlderActivity()
                    }
                }
                delegate: Rectangle {
                    id: row
                    required property int index
                    required property string entryId
                    required property string kind
                    required property string roomId
                    required property string roomName
                    required property string senderId
                    required property string senderName
                    required property string preview
                    required property double timestampMs
                    required property string eventId
                    required property string threadRootId
                    required property bool seen
                    required property bool encrypted
                    required property string reactionKey
                    width: ListView.view.width
                    implicitHeight: rowContent.implicitHeight + AppTheme.spacing12 * 2
                    radius: AppTheme.radiusTile
                    readonly property bool pointerHighlighted:
                        root.pointerResult === row && row.ListView.isCurrentItem
                    color: pointerHighlighted ? AppTheme.stormSelection : AppTheme.stormInset
                    border.width: 1
                    border.color: row.seen ? AppTheme.stormBorder : AppTheme.stormBorderStrong
                    Accessible.role: Accessible.Button
                    objectName: "activityRow"
                    readonly property string a11yName: root.rowAccessibleName(
                        row.kind, row.reactionKey, row.roomName, row.senderName,
                        row.senderId, row.preview, row.encrypted, row.seen,
                        row.timestampMs)
                    Accessible.name: row.a11yName
                    Accessible.onPressAction: root.openEntry(row.entryId)
                    Rectangle {
                        objectName: "activityRowFocusRing"
                        anchors.fill: parent
                        radius: parent.radius
                        color: "transparent"
                        border.width: 2
                        border.color: AppTheme.stormBorderStrong
                        visible: row.ListView.isCurrentItem && listView.activeFocus
                                 && !row.pointerHighlighted
                    }
                    TapHandler {
                        gesturePolicy: TapHandler.WithinBounds
                        onTapped: {
                            listView.currentIndex = row.index
                            root.openEntry(row.entryId)
                        }
                    }
                    RowLayout {
                        id: rowContent
                        anchors.fill: parent
                        anchors.margins: AppTheme.spacing12
                        spacing: AppTheme.spacing10
                        Rectangle {
                            Layout.alignment: Qt.AlignTop
                            Layout.topMargin: 6
                            width: 8; height: 8; radius: 4
                            color: AppTheme.bolt
                            visible: !row.seen
                        }
                        Icon {
                            Layout.alignment: Qt.AlignTop
                            name: root.kindIcon(row.kind)
                            size: 18
                            color: row.seen ? AppTheme.stormTextMuted : AppTheme.stormText
                        }
                        ColumnLayout {
                            Layout.fillWidth: true
                            spacing: AppTheme.spacing2
                            RowLayout {
                                Layout.fillWidth: true
                                spacing: AppTheme.spacing6
                                Label {
                                    text: row.roomName
                                    // Room names are attacker-chosen, and an
                                    // unsolicited invite puts a stranger's here;
                                    // with AutoText, markup such as `<img src=...>`
                                    // would render and beacon.
                                    textFormat: Text.PlainText
                                    color: AppTheme.stormText
                                    font.pixelSize: AppTheme.textBody
                                    font.weight: row.seen ? AppTheme.weightBody
                                                          : AppTheme.weightStrong
                                    elide: Text.ElideRight
                                    Layout.maximumWidth: 240
                                }
                                Label {
                                    text: root.kindLabel(row.kind, row.reactionKey)
                                    textFormat: Text.PlainText
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.textMeta
                                    elide: Text.ElideRight
                                    Layout.fillWidth: true
                                }
                                Label {
                                    text: root.timeLabel(row.timestampMs)
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.textMeta
                                }
                            }
                            Label {
                                Layout.fillWidth: true
                                text: row.encrypted
                                      ? qsTr("Encrypted message")
                                      : (row.kind === "invite"
                                         ? root.fill(qsTr("From %1"), [root.isolate(
                                               root.senderLabel(row.senderName,
                                                                row.senderId))])
                                         : (root.isolate(root.senderLabel(
                                                row.senderName, row.senderId))
                                            + ": " + root.previewText(
                                                row.kind, row.preview,
                                                row.reactionKey)))
                                color: row.encrypted ? AppTheme.stormTextMuted
                                                     : AppTheme.stormTextSecondary
                                font.italic: row.encrypted
                                font.pixelSize: AppTheme.textBody
                                wrapMode: Text.Wrap
                                maximumLineCount: 2
                                elide: Text.ElideRight
                                textFormat: Text.PlainText
                            }
                        }
                    }
                }
            }
            ListView {
                id: threadList
                objectName: "threadActivityList"
                visible: root.showingThreads
                anchors.fill: parent
                clip: true
                spacing: AppTheme.spacing4
                model: root.threadRows
                activeFocusOnTab: true
                currentIndex: 0
                Accessible.role: Accessible.List
                Accessible.name: qsTr("Threads activity")
                Keys.forwardTo: [dialogKeySink]
                Keys.onReturnPressed: openCurrent()
                Keys.onEnterPressed: openCurrent()
                Keys.onSpacePressed: openCurrent()
                function openCurrent() {
                    if (currentItem) currentItem.openThread()
                }
                ScrollBar.vertical: ScrollBar { }
                footer: Item {
                    width: threadList.width
                    height: root.activity && root.activity.activityHasMore
                            ? AppTheme.buttonHeightSm + AppTheme.spacing12 : 0
                    AppButton {
                        anchors.centerIn: parent
                        visible: parent.height > 0
                        storm: true
                        kind: "ghost"
                        size: "sm"
                        enabled: root.activity && !root.activity.threadPageLoading
                        text: root.activity && root.activity.threadPageLoading
                              ? qsTr("Loading…")
                              : root.activity && root.activity.threadPageFailed
                                ? qsTr("Retry older activity")
                                : qsTr("Load older activity")
                        onClicked: root.activity.loadOlderActivity()
                    }
                }
                delegate: Rectangle {
                    id: threadRow
                    required property int index
                    required property var modelData
                    width: threadList.width
                    implicitHeight: threadContent.implicitHeight + AppTheme.spacing12 * 2
                    radius: AppTheme.radiusTile
                    readonly property bool pointerHighlighted:
                        root.pointerResult === threadRow && threadRow.ListView.isCurrentItem
                    color: pointerHighlighted ? AppTheme.stormSelection : AppTheme.stormInset
                    border.width: threadRow.ListView.isCurrentItem && threadList.activeFocus
                                  && !pointerHighlighted ? 2 : 1
                    border.color: AppTheme.stormBorder
                    function openThread() {
                        threadList.currentIndex = index
                        if (root.activity && root.activity.openThreadActivity)
                            root.activity.openThreadActivity(modelData.roomId,
                                modelData.rootEventId, modelData.eventId)
                        root.close()
                    }
                    Accessible.role: Accessible.Button
                    Accessible.name: root.fill(qsTr("Thread in %1, %2: %3"),
                        [root.isolate(modelData.roomName),
                         root.isolate(modelData.senderName),
                         modelData.encrypted ? qsTr("Encrypted message")
                                             : modelData.preview])
                    Accessible.onPressAction: openThread()
                    TapHandler { onTapped: threadRow.openThread() }
                    RowLayout {
                        id: threadContent
                        anchors.fill: parent
                        anchors.margins: AppTheme.spacing12
                        spacing: AppTheme.spacing8
                        Icon { name: "forum"; size: 18; color: AppTheme.stormText }
                        ColumnLayout {
                            Layout.fillWidth: true
                            spacing: AppTheme.spacing2
                            RowLayout {
                                Layout.fillWidth: true
                                Label {
                                    text: modelData.roomName
                                    textFormat: Text.PlainText
                                    color: AppTheme.stormText
                                    font.weight: AppTheme.weightStrong
                                    elide: Text.ElideRight
                                    Layout.fillWidth: true
                                }
                                Label {
                                    text: root.timeLabel(modelData.timestampMs)
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.textMeta
                                }
                            }
                            Label {
                                Layout.fillWidth: true
                                text: !modelData.senderName
                                      ? qsTr("No new replies in loaded activity")
                                      : root.isolate(modelData.senderName) + ": "
                                        + (modelData.encrypted ? qsTr("Encrypted message")
                                                               : modelData.preview)
                                textFormat: Text.PlainText
                                color: AppTheme.stormTextMuted
                                elide: Text.ElideRight
                            }
                            Label {
                                Layout.fillWidth: true
                                text: modelData.rootPreview
                                      ? root.fill(qsTr("Root: %1"),
                                                  [modelData.rootPreview])
                                      : qsTr("Root context loads when opened")
                                textFormat: Text.PlainText
                                color: AppTheme.stormTextMuted
                                font.pixelSize: AppTheme.textMeta
                                elide: Text.ElideRight
                            }
                            Label {
                                objectName: "threadActivityTags"
                                Layout.fillWidth: true
                                readonly property var tags: {
                                    var t = []
                                    if (modelData.mention) t.push(qsTr("Mention"))
                                    if (modelData.following) t.push(qsTr("Following"))
                                    if (modelData.needsReply) t.push(qsTr("Needs reply"))
                                    if (modelData.waiting) t.push(qsTr("Waiting for reply"))
                                    if (modelData.saved) t.push(qsTr("Saved"))
                                    if (modelData.reminderMs > 0)
                                        t.push(root.fill(qsTr("Reminder: %1"),
                                                         [root.timeLabel(modelData.reminderMs)]))
                                    return t
                                }
                                visible: tags.length > 0
                                text: tags.join(" · ")
                                color: AppTheme.stormTextMuted
                                font.pixelSize: AppTheme.textMeta
                                wrapMode: Text.WordWrap
                            }
                        }
                        Rectangle {
                            width: 8; height: 8; radius: 4
                            color: AppTheme.bolt
                            visible: modelData.unread
                        }
                    }
                }
            }
            FollowUpsList {
                id: followUpList
                anchors.fill: parent
                visible: root.showingFollowUps
                activity: root.activity
                pointerResult: root.pointerResult
                Keys.forwardTo: [dialogKeySink]
                onEntryOpened: root.close()
            }
            OutboxList {
                id: unsentList
                anchors.fill: parent
                visible: root.showingUnsent
                outbox: root.outbox
                Keys.forwardTo: [dialogKeySink]
                onConversationOpened: root.close()
            }
            MiddleClickScroller {
                objectName: "activityMiddleClickScroller"
                anchors.fill: parent
                z: 1
                visible: !root.showingThreads && !root.showingFollowUps
                         && !root.showingUnsent
                view: listView
            }
        }
    }
}
