import QtQuick
import QtQuick.Controls
import QtQuick.Effects
import QtQuick.Layouts
import MatrixClient
import "DialogListKeys.js" as DialogListKeys

Popup {
    id: switcher
    signal discoverRequested(string startMode)
    signal globalSearchRequested(string query)
    signal savedMessagesRequested()
    signal automationRequested()
    signal scratchpadRequested()
    signal threadsRequested()
    signal returnToRoomRequested()
    signal focusFallbackRequested()
    parent: Overlay.overlay
    modal: true
    dim: true
    focus: true
    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
    width: Math.min(480, parent ? parent.width - 48 : 480)
    height: Math.min(460, parent ? parent.height - 120 : 460)
    x: parent ? (parent.width - width) / 2 : 0
    y: parent ? Math.max(60, parent.height * 0.12) : 0
    padding: 0

    property bool commandMode: false
    property string commandScope: "actions"
    property bool _pendingCommandMode: false
    property bool _pendingNewTab: false
    // Set by a pane placeholder: the chosen result replaces that pane's
    // target instead of opening a new pane.
    property string replacePaneId: ""

    Connections {
        target: app
        function onAccountSwitchingChanged() {
            if (switcher.replacePaneId !== "" && app.accountSwitching)
                switcher.close()
        }
        function onLoggedInChanged() {
            if (switcher.replacePaneId !== "" && !app.loggedIn)
                switcher.close()
        }
    }
    Connections {
        target: app.panes
        function onModelReset() {
            if (switcher.replacePaneId !== "")
                switcher.close()
        }
    }

    function openCommandMode() {
        switcher._pendingCommandMode = true
        open()
    }
    function openNewTabMode() {
        switcher._pendingNewTab = true
        open()
    }

    onOpened: {
        app.quickSwitcher.query = ""
        app.quickSwitcher.refresh()
        queryField.text = ""
        queryField.forceActiveFocus()
        resultList.currentIndex = app.quickSwitcher.count > 0 ? 0 : -1
        commandList.currentIndex = -1
        commandMode = switcher._pendingCommandMode
        switcher._pendingCommandMode = false
        commandScope = "actions"
        resultAnnounceTimer.stop()
        switcher._goneResultName = ""
        switcher._resultsQuery = app.quickSwitcher.query
        switcher._announcedState = switcher.resultAnnounceState()
    }
    onClosed: {
        app.quickSwitcher.reset()
        commandMode = false
        commandScope = "actions"
        switcher._pendingNewTab = false
        replacePaneId = ""
        if (switcher._labsRowsHeld)
            switcher.refreshLabsAccountRows()
        // A filtered-away opener may no longer be focusable. Wait until Qt
        // finishes dismissing the popup, then request a visible conversation
        // fallback only if it left no focused item behind.
        Qt.callLater(function() {
            var window = switcher.parent ? switcher.parent.Window.window : null
            if (app.currentScreen === 1 && window
                    && (!window.activeFocusItem
                           || window.activeFocusItem === queryField))
                switcher.focusFallbackRequested()
        })
    }

    function activate(row, newTab) {
        if (switcher.replacePaneId !== ""
                && (app.accountSwitching || !app.loggedIn
                    || (app.auth && app.auth.logoutPending))) {
            switcher.close()
            return
        }
        if (row < 0 || row >= app.quickSwitcher.count) return
        var r = app.quickSwitcher.resultAt(row)
        if (!r.roomId) return
        if (switcher.replacePaneId !== "" && !r.link && !r.isSpace) {
            app.workspaces.replacePaneTarget(switcher.replacePaneId, r.roomId, "")
            switcher.close()
            return
        }
        if (r.link) {
            // An event target or a room we are not in: the link flow previews
            // it and only an explicit Join joins.
            switcher.close()
            app.openMatrixLink(r.link)
            return
        }
        if (r.isSpace) {
            if (app.spaces) app.spaces.activeSpaceId = r.roomId
        } else if (newTab === true && app.settings.roomTabsEnabled) {
            if (app.openRoomInNewTab(r.roomId))
                app.requestComposerFocus(r.roomId)
        } else {
            // Rooms, DMs and invites open the room; an invite opens its
            // accept/decline view, never auto-accepted.
            app.openRoom(r.roomId)
            app.requestComposerFocus(r.roomId)
        }
        switcher.close()
    }

    function activateCommandRow(row) {
        var rows = switcher.commandRows
        if (row < 0 || row >= rows.length) return
        var r = rows[row]
        if (r.kind === "action") {
            if (r.enabled === false) return
            if (typeof r.run === "function") r.run()
            switcher.close()
        } else {
            switcher.activate(r.sourceRow)
        }
    }

    function buildCommandActions() {
        var actions = []
        // sequenceFor has no NOTIFY; rebinds move the rows through the revision.
        var _rev = app.shortcuts ? app.shortcuts.bindingRevision : 0
        function bound(id) {
            return _rev >= 0 && app.shortcuts ? app.shortcuts.sequenceFor(id) : ""
        }
        function keys(id) {
            var seq = bound(id)
            return app.shortcuts ? app.shortcuts.displayText(seq) : seq
        }
        actions.push({
            kind: "action", id: "open-settings",
            label: qsTr("Open Settings"), subtitle: qsTr("Application action"),
            sequence: keys("app.openSettings"),
            iconName: "settings", keywords: "settings preferences",
            enabled: true, run: function() { app.showSettings() }
        })
        actions.push({
                kind: "action", id: "saved-messages",
                label: qsTr("Saved messages"),
                subtitle: app.savedMessages ? qsTr("Open your saved message hub")
                                            : qsTr("Available after signing in"),
                sequence: keys("nav.savedMessages"),
                iconName: "bookmark",
                keywords: "saved bookmark messages",
                enabled: !!app.savedMessages,
                run: function() { switcher.savedMessagesRequested() }
            })
        actions.push({
                kind: "action", id: "automation-rules",
                label: qsTr("Automation rules"),
                subtitle: app.automation ? qsTr("Preview and manage local rules")
                                         : qsTr("Available after signing in"),
                iconName: "bolt",
                keywords: "automation rules local follow up",
                enabled: !!app.automation,
                run: function() { switcher.automationRequested() }
            }, {
                kind: "action", id: "scratchpad",
                label: qsTr("Private scratchpad"),
                subtitle: qsTr("Your own notes, kept on this device"),
                iconName: "draft",
                keywords: "scratchpad notes private unsent draft",
                enabled: app.loggedIn,
                run: function() { switcher.scratchpadRequested() }
            })
        actions.push({
                kind: "action", id: "threads-activity",
                label: qsTr("Threads activity"),
                subtitle: app.activity ? qsTr("Review threads across rooms")
                                       : qsTr("Available after signing in"),
                sequence: keys("nav.threadsActivity"),
                iconName: "forum",
                keywords: "threads activity unread following",
                enabled: !!app.activity,
                run: function() { switcher.threadsRequested() }
            })
        actions.push({
            kind: "action", id: "toggle-layout-preset",
            label: app.settings.layoutPreset === 1
                   ? qsTr("Use Lightning layout") : qsTr("Use compact layout"),
            subtitle: qsTr("Layout"), iconName: "grid_view",
            keywords: "layout preset compact nheko lightning density",
            enabled: true,
            run: function() {
                app.settings.layoutPreset = app.settings.layoutPreset === 1 ? 0 : 1
            }
        })
        actions.push({
            kind: "action", id: "move-thread-view",
            label: app.settings.threadPlacement === 1
                   ? qsTr("Move thread to side view")
                   : qsTr("Move thread to main view"),
            subtitle: app.thread.active ? qsTr("Current thread")
                                        : qsTr("Open a thread first"),
            sequence: keys("thread.togglePlacement"),
            iconName: "open_in_full", keywords: "thread move main side view",
            enabled: app.thread.active,
            run: function() {
                app.settings.threadPlacement = app.settings.threadPlacement === 1 ? 0 : 1
            }
        })
        actions.push({
            kind: "action", id: "return-to-room",
            label: qsTr("Return to room"),
            subtitle: app.thread.active ? qsTr("Close the current thread")
                                        : qsTr("Open a thread first"),
            iconName: "arrow_back", keywords: "return room close thread",
            enabled: app.thread.active,
            run: function() { switcher.returnToRoomRequested() }
        })
        actions.push({
            kind: "action", id: "open-thread-root",
            label: qsTr("Open thread root in room"),
            subtitle: app.thread.active ? qsTr("Jump to the original message")
                                        : qsTr("Open a thread first"),
            sequence: keys("thread.openRootInRoom"),
            iconName: "forum", keywords: "thread root context room original",
            enabled: app.thread.active && app.thread.rootEventId !== "",
            run: function() { app.pagination.jumpToEvent(app.thread.rootEventId) }
        })
        if (app.discovery && app.discovery.supported) {
            actions.push({
                kind: "action", id: "discover-rooms",
                label: qsTr("Discover rooms"),
                subtitle: qsTr("Browse the public room directory"),
                iconName: "explore",
                keywords: "discover explore browse public directory rooms",
                enabled: true,
                run: function() { switcher.discoverRequested("browse") }
            })
            actions.push({
                kind: "action", id: "join-room",
                label: qsTr("Join a room by address…"),
                subtitle: qsTr("#room:server, !roomid or a Matrix link"),
                iconName: "tag",
                keywords: "join room alias address link matrix",
                enabled: true,
                run: function() { switcher.discoverRequested("address") }
            })
        }
        if (app.messageSearch && app.messageSearch.supported) {
            actions.push({
                kind: "action", id: "search-messages",
                label: qsTr("Search messages…"),
                subtitle: qsTr("Server-side history search"),
                sequence: keys("nav.messageSearch"),
                iconName: "search",
                keywords: "search messages history find global",
                enabled: true,
                run: function() { switcher.globalSearchRequested("") }
            })
        }
        if (app.backdrops) {
            actions.push({
                kind: "action", id: "chat-background",
                label: qsTr("Chat background…"),
                subtitle: qsTr("Your own picture behind every room"),
                iconName: "image",
                keywords: "chat background wallpaper picture image backdrop",
                enabled: true,
                run: function() { switcherBackgroundDialog.openForDefault() }
            })
            if (app.currentRoomId !== "") {
                actions.push({
                    kind: "action", id: "room-chat-background",
                    label: qsTr("Chat background for this room…"),
                    subtitle: qsTr("Only the room you have open"),
                    iconName: "image",
                    keywords: "room chat background wallpaper picture image",
                    enabled: true,
                    run: function() {
                        var row = app.roomList.findRoom(app.currentRoomId)
                        switcherBackgroundDialog.openForRoom(
                            app.currentRoomId, (row && row.name) || "")
                    }
                })
            }
        }
        actions.push({
            kind: "action", id: "custom-theme",
            label: qsTr("Create your own theme…"),
            subtitle: qsTr("Colours and gradients, in Appearance"),
            iconName: "palette",
            keywords: "custom theme colour color gradient editor create",
            enabled: true,
            run: function() { app.showSettingsSection("appearance") }
        })
        if (app.workspaces) {
            actions.push({
                kind: "action", id: "workspace-new",
                label: qsTr("New workspace"), subtitle: "",
                iconName: "add",
                keywords: "workspace new create",
                enabled: true,
                run: function() { app.workspaces.createWorkspace("") }
            })
            actions.push({
                kind: "action", id: "workspace-rename",
                label: qsTr("Rename workspace…"), subtitle: "",
                iconName: "edit_square",
                keywords: "workspace rename edit",
                enabled: true,
                run: function() {
                    workspaceNameDialog.openFor(
                        app.workspaces.activeWorkspaceId,
                        switcher.workspaceNameFor(
                            app.workspaces.activeWorkspaceId))
                }
            })
            actions.push({
                kind: "action", id: "workspace-duplicate",
                label: qsTr("Duplicate workspace"), subtitle: "",
                iconName: "content_copy",
                keywords: "workspace duplicate copy",
                enabled: true,
                run: function() {
                    app.workspaces.duplicateWorkspace(
                        app.workspaces.activeWorkspaceId)
                }
            })
            const workspaceRows = app.workspaces.workspaces
            actions.push({
                kind: "action", id: "workspace-delete",
                label: qsTr("Delete workspace…"), subtitle: "",
                iconName: "delete",
                keywords: "workspace delete remove",
                enabled: workspaceRows.length > 1,
                run: function() {
                    workspaceDeleteDialog.openFor(
                        app.workspaces.activeWorkspaceId,
                        switcher.workspaceNameFor(
                            app.workspaces.activeWorkspaceId))
                }
            })
            for (let w = 0; w < workspaceRows.length; ++w) {
                const workspace = workspaceRows[w]
                if (workspace.active)
                    continue
                actions.push({
                    kind: "action", id: "switch-workspace-" + workspace.id,
                    label: qsTr("Switch to workspace: %1")
                        .arg(workspace.name),
                    subtitle: "", iconName: "workspaces",
                    keywords: "workspace switch " + workspace.name,
                    enabled: true,
                    run: function() {
                        app.workspaces.switchWorkspace(workspace.id)
                    }
                })
            }
            actions.push({
                kind: "action", id: "pane-open",
                label: qsTr("Open current room in new pane"),
                subtitle: app.workspaces.canOpenPane
                          ? "" : app.workspaces.paneLimitReason,
                iconName: "open_in_full",
                keywords: "pane open new split",
                enabled: app.workspaces.canOpenPane
                         && !app.settings.roomTabsEnabled
                         && app.currentRoomId !== "",
                run: function() {
                    app.workspaces.openInNewPane(app.currentRoomId, "")
                }
            })
            if (app.panes.count > 1) {
                actions.push({
                    kind: "action", id: "pane-close",
                    label: qsTr("Close pane"), subtitle: "",
                    iconName: "close",
                    keywords: "pane close remove",
                    enabled: true,
                    run: function() {
                        app.workspaces.closePane(app.panes.focusedPaneId)
                    }
                })
                actions.push({
                    kind: "action", id: "pane-focus-next",
                    label: qsTr("Focus next pane"), subtitle: "",
                    iconName: "arrow_forward",
                    keywords: "pane focus next",
                    enabled: true,
                    run: function() {
                        if (app.panes.focusNextPane())
                            Qt.callLater(function() {
                                app.requestComposerFocus(app.currentRoomId)
                            })
                    }
                })
                actions.push({
                    kind: "action", id: "pane-focus-prev",
                    label: qsTr("Focus previous pane"), subtitle: "",
                    iconName: "arrow_back",
                    keywords: "pane focus previous",
                    enabled: true,
                    run: function() {
                        if (app.panes.focusPreviousPane())
                            Qt.callLater(function() {
                                app.requestComposerFocus(app.currentRoomId)
                            })
                    }
                })
            }
        }
        var sectionDefs = [
            { key: "account", title: qsTr("Account"), icon: "account_circle" },
            { key: "appearance", title: qsTr("Appearance"), icon: "palette" },
            { key: "layout", title: qsTr("Layout"), icon: "grid_view" },
            { key: "chat", title: qsTr("Chat"), icon: "forum" },
            { key: "shortcuts", title: qsTr("Keyboard shortcuts"), icon: "keyboard" },
            { key: "notifications", title: qsTr("Notifications"), icon: "notifications" },
            { key: "sound", title: qsTr("Sound & video"), icon: "volume_up" },
            { key: "privacy", title: qsTr("Privacy & security"), icon: "verified_user" },
            { key: "sessions", title: qsTr("Sessions"), icon: "devices" },
            { key: "labs", title: qsTr("Labs"), icon: "science" },
            { key: "updates", title: qsTr("Updates"), icon: "download" },
            { key: "about", title: qsTr("About"), icon: "info" },
        ]
        for (var s = 0; s < sectionDefs.length; ++s) {
            (function(def) {
                actions.push({
                    kind: "action", id: "settings-" + def.key,
                    label: qsTr("Open %1").arg(def.title),
                    subtitle: qsTr("Settings"), iconName: def.icon,
                    keywords: "settings " + def.title,
                    enabled: true,
                    run: function() { app.showSettingsSection(def.key) }
                })
            })(sectionDefs[s])
        }
        var accountList = app.accountList
            ? (switcher.labsAccountRows || [])
            : (app.accounts ? app.accounts.accounts : [])
        for (var a = 0; a < accountList.length; ++a) {
            (function(acc) {
                if (acc.isActive) return
                var label = (acc.displayName && acc.displayName.length > 0)
                    ? acc.displayName : acc.userId
                actions.push({
                    kind: "action", id: "switch-" + acc.userId,
                    label: qsTr("Switch to %1").arg(label),
                    subtitle: acc.userId, iconName: "person",
                    keywords: "switch account " + label + " " + acc.userId,
                    enabled: !app.accountSwitching && !(app.auth && app.auth.logoutPending),
                    accountUserId: acc.userId,
                    run: function() { app.switchToAccount(acc.userId) }
                })
            })(accountList[a])
        }
        actions.push({
            kind: "action", id: "theme-match-system",
            label: qsTr("Theme: Match system"), subtitle: qsTr("Appearance"),
            iconName: "palette", keywords: "theme match system auto",
            enabled: true, run: function() { app.settings.theme = 0 }
        })
        var themes = AppTheme.themeList.filter(
            (t) => t.id !== 12 || (app.customTheme && app.customTheme.exists))
        for (var t = 0; t < themes.length; ++t) {
            (function(theme) {
                actions.push({
                    kind: "action", id: "theme-" + theme.id,
                    label: qsTr("Theme: %1").arg(theme.name),
                    subtitle: qsTr("Appearance"), iconName: "palette",
                    keywords: "theme " + theme.name,
                    enabled: true,
                    run: function() { app.settings.theme = theme.id }
                })
            })(themes[t])
        }
        return actions
    }
    readonly property var commandActions: buildCommandActions()
    function workspaceNameFor(id) {
        const list = app.workspaces ? app.workspaces.workspaces : []
        for (let i = 0; i < list.length; ++i) {
            if (list[i].id === id)
                return list[i].name
        }
        return ""
    }

    property var labsAccountRows: null
    // A host starting, running or pausing also signals rowsChanged. While the
    // switcher is open that change is held: replacing the rows would rebuild
    // the command list and put the keyboard back on the first entry under the
    // user's hands (the badges follow the feed anyway). Applied on close; any
    // other change is applied at once.
    property bool _labsRowsHeld: false
    function refreshLabsAccountRows() {
        const next = app.accountList ? app.accountList.rowsSnapshot() : null
        if (switcher.opened && switcher.activityFeed
                && switcher.activityFeed.sameAccountsIgnoringLiveState(
                    switcher.labsAccountRows, next)) {
            switcher._labsRowsHeld = true
            return
        }
        switcher._labsRowsHeld = false
        switcher.labsAccountRows = next
    }
    Connections {
        target: app
        ignoreUnknownSignals: true
        function onLiveAccountsActiveChanged() { switcher.refreshLabsAccountRows() }
    }
    Connections {
        target: app.accountList ? app.accountList : null
        function onRowsChanged() { switcher.refreshLabsAccountRows() }
    }
    readonly property AccountActivityFeed activityFeed: AccountActivityFeed {
        source: app.accountActivity ? app.accountActivity : null
        userIds: app.accountActivity
                 ? (switcher.labsAccountRows || []).map(a => a.userId || "") : []
    }
    ChatBackgroundDialog {
        id: switcherBackgroundDialog
        objectName: "switcherChatBackgroundDialog"
    }
    WorkspaceNameDialog {
        id: workspaceNameDialog
        objectName: "workspaceNameDialog"
        parent: Overlay.overlay
    }
    WorkspaceDeleteDialog {
        id: workspaceDeleteDialog
        objectName: "workspaceDeleteDialog"
        parent: Overlay.overlay
    }
    readonly property int resultRowHeight: 48
    readonly property int commandRowHeight: 44
    // Names are untrusted (a room or invite name is chosen by a stranger), so
    // the hover text is drawn by a plain-text Label; the attached tooltip text property
    // would auto-detect rich text and fetch remote <img> resources.
    component PlainTip: ToolTip {
        id: plainTip
        property bool shown: false
        property string plainText: ""
        onShownChanged: {
            if (shown) tipDelay.restart()
            else { tipDelay.stop(); hide() }
        }
        Timer {
            id: tipDelay
            interval: 600
            onTriggered: if (plainTip.shown) plainTip.show(plainTip.plainText)
        }
        contentItem: Label {
            objectName: "plainTipLabel"
            text: plainTip.plainText
            textFormat: Text.PlainText
            wrapMode: Text.Wrap
            font.family: AppTheme.uiFont
            font.pixelSize: AppTheme.textMeta
        }
    }
    readonly property bool hasOtherAccount: {
        var list = app.accountList ? (switcher.labsAccountRows || [])
                                   : (app.accounts ? app.accounts.accounts : [])
        for (var i = 0; i < list.length; ++i)
            if (!list[i].isActive) return true
        return false
    }
    // The native textfold policy, shared with Settings search and the models.
    function foldForSearch(text) {
        return app.foldForSearch(text)
    }
    function queryTokens(text) {
        var folded = foldForSearch(text)
        return folded.length === 0 ? [] : folded.split(" ")
    }
    readonly property string commandQueryLower: queryField.text.toLowerCase()
    readonly property var commandQueryTokens: queryTokens(queryField.text)
    function actionMatches(a) {
        var tokens = commandQueryTokens
        if (tokens.length === 0) return true
        var hay = foldForSearch(a.label + " " + (a.keywords || ""))
        for (var i = 0; i < tokens.length; ++i)
            if (hay.indexOf(tokens[i]) === -1) return false
        return true
    }
    function commandHintLabels() {
        var theme = "", sw = "", privacy = ""
        for (var i = 0; i < commandActions.length; ++i) {
            var a = commandActions[i]
            if (theme === "" && a.id.indexOf("theme-") === 0
                    && a.id !== "theme-match-system") theme = a.label
            else if (sw === "" && a.id.indexOf("switch-") === 0) sw = a.label
            else if (a.id === "settings-privacy") privacy = a.label
        }
        var out = []
        if (theme !== "") out.push(theme)
        if (sw !== "") out.push(sw)
        if (privacy !== "") out.push(privacy)
        return out
    }
    readonly property var commandHintExamples: commandHintLabels()
    readonly property string commandHintText: commandHintExamples.length === 0 ? ""
        : qsTr("Try %1").arg(commandHintExamples.map(l => "\u201c" + l + "\u201d").join(" \u00b7 "))
    readonly property var filteredCommandActions: commandActions.filter(actionMatches)

    function scopedEntityRowsFor(wantDm) {
        var rows = []
        const count = app.quickSwitcher.count
        for (var i = 0; i < count; ++i) {
            var r = app.quickSwitcher.resultAt(i)
            const isDm = r.category === "dm"
            if (wantDm !== isDm) continue
            r.kind = "entity"
            r.sourceRow = i
            rows.push(r)
        }
        return rows
    }
    readonly property var scopedEntityRows:
        commandScope === "rooms" ? scopedEntityRowsFor(false)
        : commandScope === "people" ? scopedEntityRowsFor(true)
        : []
    readonly property var commandRows:
        commandScope === "actions" ? filteredCommandActions : scopedEntityRows
    ListModel { id: commandRowModel }
    function commandRowKey(r) {
        return r.kind === "action" ? "action:" + r.actionId : "room:" + r.roomId
    }
    property string _commandRowsContext: ""
    // A new query or scope starts at the top; any other rebuild (an action
    // becoming available, an account changing) keeps Enter on the same entity,
    // or on the row that took its place if it is gone.
    function syncCommandRows() {
        const context = switcher.commandScope + "\n" + queryField.text
        const keptIndex = commandList.currentIndex
        const keptKey = context === switcher._commandRowsContext && keptIndex >= 0
                        && keptIndex < commandRowModel.count
                        ? switcher.commandRowKey(commandRowModel.get(keptIndex)) : ""
        const sameContext = context === switcher._commandRowsContext
        switcher._commandRowsContext = context
        const rows = []
        for (var i = 0; i < commandRows.length; ++i) {
            var r = commandRows[i]
            rows.push({
                kind: r.kind || "", label: r.label || "",
                actionId: r.kind === "action" ? (r.id || "") : "",
                name: r.name || "", subtitle: r.subtitle || "",
                sequence: r.sequence || "",
                iconName: r.iconName || "", category: r.category || "",
                roomId: r.roomId || "", avatarUrl: r.avatarUrl || "",
                accountUserId: r.accountUserId || "",
                enabled: r.enabled !== false })
        }
        // Same entries in the same order: update in place so delegates, hover and focus survive.
        if (sameContext && commandRowModel.count === rows.length
                && rows.every((row, k) => switcher.commandRowKey(row)
                                          === switcher.commandRowKey(commandRowModel.get(k)))) {
            for (var j = 0; j < rows.length; ++j)
                commandRowModel.set(j, rows[j])
            return
        }
        commandRowModel.clear()
        var next = rows.length > 0 ? 0 : -1
        for (var n = 0; n < rows.length; ++n) {
            commandRowModel.append(rows[n])
            if (keptKey !== "" && switcher.commandRowKey(rows[n]) === keptKey)
                next = n
        }
        if (keptKey !== "" && next >= 0
                && switcher.commandRowKey(commandRowModel.get(next)) !== keptKey)
            next = Math.min(keptIndex, commandRows.length - 1)
        commandList.currentIndex = next
    }

    property string _keptResultRoomId: ""
    property int _keptResultIndex: -1
    // Rooms change under an open palette; Enter must stay on the room the user
    // selected, not on whatever now occupies its row.
    Connections {
        target: app.quickSwitcher
        function onResultsAboutToChange() {
            const kept = resultList.currentIndex >= 0
                ? app.quickSwitcher.resultAt(resultList.currentIndex) : ({})
            switcher._keptResultIndex = resultList.currentIndex
            switcher._keptResultRoomId = kept.roomId || ""
            switcher._keptResultName = kept.name || kept.roomId || ""
        }
        function onResultsChanged() {
            const count = app.quickSwitcher.count
            var next = count > 0 ? 0 : -1
            const found = switcher._keptResultRoomId !== ""
                ? app.quickSwitcher.indexOfRoom(switcher._keptResultRoomId) : -1
            if (count > 0 && switcher._keptResultIndex >= 0) {
                next = found >= 0 ? found
                                  : Math.min(switcher._keptResultIndex, count - 1)
            }
            resultList.currentIndex = next
            if (next >= 0)
                resultList.positionViewAtIndex(next, ListView.Contain)
            // Narrowing by typing is not a disappearance worth naming.
            if (switcher._keptResultRoomId !== "" && found < 0
                    && switcher._resultsQuery === app.quickSwitcher.query)
                switcher._goneResultName = switcher._keptResultName
            switcher._resultsQuery = app.quickSwitcher.query
            if (switcher.opened)
                resultAnnounceTimer.restart()
        }
    }
    property string _keptResultName: ""
    property string _resultsQuery: ""
    property string _goneResultName: ""
    property string _announcedState: ""
    // What the screen reader was last told about the results; tests read it.
    property string lastResultAnnouncement: ""
    function resultAnnounceState() {
        const current = resultList.currentIndex >= 0
            ? app.quickSwitcher.resultAt(resultList.currentIndex) : ({})
        return app.quickSwitcher.count + "\n" + (current.roomId || "")
    }
    // Debounced so typing produces one announcement once results settle.
    Timer {
        id: resultAnnounceTimer
        interval: 700
        onTriggered: switcher.announceResults()
    }
    function announceResults() {
        if (!switcher.opened || switcher.commandMode)
            return
        const state = switcher.resultAnnounceState()
        if (state === switcher._announcedState && switcher._goneResultName === "")
            return
        switcher._announcedState = state
        const count = app.quickSwitcher.count
        const current = resultList.currentIndex >= 0
            ? app.quickSwitcher.resultAt(resultList.currentIndex) : ({})
        var parts = []
        if (switcher._goneResultName !== "")
            parts.push(qsTr("%1 is no longer listed.").arg(switcher._goneResultName))
        parts.push(count > 0 ? qsTr("%n result(s).", "", count) : qsTr("No results."))
        if (current.roomId)
            parts.push(qsTr("%1 selected.").arg(current.name || current.roomId))
        switcher._goneResultName = ""
        switcher.lastResultAnnouncement = parts.join(" ")
        // Accessible.announce needs Qt 6.8.
        if (typeof resultList.Accessible.announce === "function")
            resultList.Accessible.announce(switcher.lastResultAnnouncement)
    }
    onCommandRowsChanged: syncCommandRows()
    Component.onCompleted: {
        switcher.refreshLabsAccountRows()
        syncCommandRows()
    }

    function sectionLabelFor(category) {
        if (category === "room") return qsTr("ROOMS")
        if (category === "dm") return qsTr("PEOPLE")
        if (category === "space") return qsTr("SPACES")
        if (category === "invite") return qsTr("INVITES")
        if (category === "address") return qsTr("MATRIX ADDRESS")
        return category.toUpperCase()
    }
    function sectionStarts() {
        var starts = []
        var lastCat = null
        const count = app.quickSwitcher.count
        for (var i = 0; i < count; ++i) {
            var cat = app.quickSwitcher.resultAt(i).category
            if (cat !== lastCat) { starts.push(i); lastCat = cat }
        }
        return starts
    }
    function dialogAction(event) {
        if (!switcher.opened || !app.shortcuts
                || (queryField.activeFocus && queryField.inputMethodComposing))
            return ""
        const editingSelectedText = queryField.activeFocus && queryField.selectedText.length > 0
            && (event.matches(StandardKey.Copy) || event.matches(StandardKey.Cut))
        const action = app.shortcuts.dialogActionForKey(event.key, event.modifiers, editingSelectedText)
        return action === "dialog.submit" ? "" : action
    }
    function handleDialogKey(event) {
        if (app.settings.roomTabsEnabled
                && (event.key === Qt.Key_Return || event.key === Qt.Key_Enter)
                && (event.modifiers & Qt.ControlModifier)
                && !switcher.commandMode) {
            switcher.acceptCurrentInNewTab()
            event.accepted = true
            return true
        }
        const action = switcher.dialogAction(event)
        if (action === "dialog.close") {
            if (!event.isAutoRepeat)
                switcher.close()
        } else if (action === "dialog.activate") {
            if (!event.isAutoRepeat
                    && (switcher.activeCount() === 0
                        || DialogListKeys.visibleOrRevealCurrent(switcher.activeList())))
                switcher.acceptCurrent()
        } else if (action === "dialog.focusInput") {
            queryField.forceActiveFocus(Qt.ShortcutFocusReason)
        } else if (action === "dialog.previousItem" || action === "dialog.nextItem") {
            const delta = action === "dialog.previousItem" ? -1 : 1
            const current = switcher.activeList().currentIndex
            switcher.selectRow(current < 0 ? 0 : current + delta)
        } else {
            return false
        }
        event.accepted = true
        return true
    }

    function activeList() { return switcher.commandMode ? commandList : resultList }
    function activeCount() {
        return switcher.commandMode ? switcher.commandRows.length
                                    : app.quickSwitcher.count
    }
    function selectRow(index) {
        const cnt = switcher.activeCount()
        if (cnt <= 0) return
        const list = switcher.activeList()
        list.currentIndex = Math.max(0, Math.min(index, cnt - 1))
    }
    function pageRows(list) {
        var rowH = list === commandList ? switcher.commandRowHeight
                                        : switcher.resultRowHeight
        return Math.max(1, Math.floor(list.height / rowH) - 1)
    }
    function acceptCurrent() {
        if (switcher.commandMode) {
            switcher.activateCommandRow(commandList.currentIndex)
        } else if (app.quickSwitcher.count === 0) {
            if (searchMessagesButton.visible) searchMessagesButton.clicked()
            else if (exploreRoomsButton.visible) exploreRoomsButton.clicked()
        } else {
            switcher.activate(resultList.currentIndex,
                              switcher._pendingNewTab)
            switcher._pendingNewTab = false
        }
    }
    function acceptCurrentInNewTab() {
        if (switcher.commandMode || app.quickSwitcher.count === 0)
            return
        switcher.activate(resultList.currentIndex, true)
    }
    function jumpToSection(forward) {
        var starts = switcher.sectionStarts()
        if (starts.length === 0) return
        var cur = resultList.currentIndex < 0 ? 0 : resultList.currentIndex
        if (forward) {
            for (var i = 0; i < starts.length; ++i) {
                if (starts[i] > cur) { resultList.currentIndex = starts[i]; return }
            }
            resultList.currentIndex = starts[0]
        } else {
            for (var j = starts.length - 1; j >= 0; --j) {
                if (starts[j] < cur) { resultList.currentIndex = starts[j]; return }
            }
            resultList.currentIndex = starts[starts.length - 1]
        }
    }

    function escapeHtml(s) {
        return String(s)
            .replace(/&/g, "&amp;").replace(/</g, "&lt;")
            .replace(/>/g, "&gt;").replace(/"/g, "&quot;")
    }
    function highlightedName(name, query, tintColor) {
        var safe = escapeHtml(name)
        var q = (query || "").trim()
        if (q.length === 0) return safe
        var lowerSafe = safe.toLowerCase()
        var lowerQ = escapeHtml(q).toLowerCase()
        var idx = lowerSafe.indexOf(lowerQ)
        if (idx === -1) return safe
        return safe.slice(0, idx) + "<font color=\"" + tintColor + "\">"
             + safe.slice(idx, idx + lowerQ.length) + "</font>"
             + safe.slice(idx + lowerQ.length)
    }

    Overlay.modal: Rectangle {
        color: AppTheme.modalScrim
    }

    background: Item {
        id: bgWrap
        // Forward before specific handlers such as onReturnPressed. Merely
        // claiming ShortcutOverride does not prevent those from accepting.
        Item {
            id: dialogKeySink
            Keys.onPressed: (event) => switcher.handleDialogKey(event)
        }
        MultiEffect {
            source: card
            anchors.fill: card
            z: -1
            shadowEnabled: true
            shadowColor: AppTheme.shadow
            shadowBlur: 0.6
            shadowVerticalOffset: 2
            shadowHorizontalOffset: 0
        }
        Rectangle {
            id: card
            anchors.fill: parent
            color: AppTheme.stormPanel
            border.color: AppTheme.stormBorder
            border.width: 1
            radius: AppTheme.radiusCard
        }
    }

    contentItem: ColumnLayout {
        Keys.onShortcutOverride: (event) => {
            if (switcher.dialogAction(event) !== "")
                event.accepted = true
        }
        Keys.onPressed: (event) => switcher.handleDialogKey(event)
        spacing: 0

        RowLayout {
            Layout.fillWidth: true
            Layout.margins: AppTheme.spacing12
            spacing: AppTheme.spacing8

            Item {
                implicitWidth: 22
                implicitHeight: 22
                Icon {
                    anchors.centerIn: parent
                    visible: !switcher.commandMode
                    name: "search"
                    size: 19
                    color: AppTheme.stormTextMuted
                }
                Rectangle {
                    anchors.centerIn: parent
                    visible: switcher.commandMode
                    radius: AppTheme.radiusChip + 2
                    color: AppTheme.bolt
                    implicitWidth: 22
                    implicitHeight: 22
                    Icon {
                        anchors.centerIn: parent
                        name: "bolt"
                        size: 13
                        color: AppTheme.boltInk
                    }
                }
            }

            TextField {
                id: queryField
                Keys.forwardTo: [dialogKeySink]
                objectName: "quickSwitcherField"
                Layout.fillWidth: true
                placeholderText: switcher.commandMode
                    ? qsTr("Type a command…")
                    : qsTr("Jump to a room, person, or Space…")
                font.family: AppTheme.menuFont
                font.pixelSize: AppTheme.textTitle
                font.weight: AppTheme.weightMedium
                color: AppTheme.stormText
                placeholderTextColor: AppTheme.placeholderInk
                selectionColor: AppTheme.stormSelection
                selectedTextColor: AppTheme.stormText
                background: Item {}
                onTextChanged: {
                    if (!switcher.commandMode && text.length > 0 && text[0] === ">") {
                        switcher.commandMode = true
                        text = text.slice(1)
                        return
                    }
                    app.quickSwitcher.query = text
                    resultList.currentIndex = app.quickSwitcher.count > 0 ? 0 : -1
                }
                Keys.onShortcutOverride: (event) => {
                    if (switcher.dialogAction(event) !== "")
                        event.accepted = true
                }
                Keys.onPressed: (event) => {
                    if (event.matches(StandardKey.Copy)
                            || event.matches(StandardKey.Cut)) {
                        if (queryField.selectedText.length > 0) {
                            if (event.matches(StandardKey.Cut))
                                queryField.cut()
                            else
                                queryField.copy()
                            if (typeof app !== "undefined"
                                    && typeof app.noteClipboardCopy === "function")
                                app.noteClipboardCopy()
                            event.accepted = true
                        }
                        return
                    }
                    if (switcher.handleDialogKey(event))
                        return
                    if (!app.settings.roomTabsEnabled
                            && !switcher.commandMode
                            && switcher.replacePaneId === ""
                            && app.workspaces && app.workspaces.canOpenPane
                            && (event.modifiers & Qt.ControlModifier)
                            && (event.key === Qt.Key_Return
                                || event.key === Qt.Key_Enter)) {
                        const current = resultList.currentIndex
                        if (current >= 0
                                && current < app.quickSwitcher.count) {
                            const result = app.quickSwitcher.resultAt(current)
                            if (result.roomId && !result.link
                                    && !result.isSpace) {
                                app.workspaces.openInNewPane(result.roomId, "")
                                switcher.close()
                                event.accepted = true
                                return
                            }
                        }
                    }
                    if (switcher.commandMode && event.key === Qt.Key_Backspace
                        && queryField.text.length === 0) {
                        switcher.commandMode = false
                        event.accepted = true
                        return
                    }
                    if (event.key === Qt.Key_PageDown || event.key === Qt.Key_PageUp) {
                        const step = switcher.pageRows(switcher.activeList())
                        const cur = Math.max(0, switcher.activeList().currentIndex)
                        switcher.selectRow(event.key === Qt.Key_PageDown
                                           ? cur + step : cur - step)
                        event.accepted = true
                        return
                    }
                    if ((event.modifiers & Qt.ControlModifier)
                        && (event.key === Qt.Key_Home || event.key === Qt.Key_End)) {
                        switcher.selectRow(event.key === Qt.Key_Home
                                           ? 0 : switcher.activeCount() - 1)
                        event.accepted = true
                        return
                    }
                    if (!switcher.commandMode
                        && (event.key === Qt.Key_Tab || event.key === Qt.Key_Backtab)) {
                        switcher.jumpToSection(event.key === Qt.Key_Tab)
                        event.accepted = true
                    }
                }
                Keys.onDownPressed: {
                    if (switcher.commandMode) {
                        const cnt = switcher.commandRows.length
                        if (cnt > 0)
                            commandList.currentIndex =
                                Math.min(commandList.currentIndex + 1, cnt - 1)
                    } else if (app.quickSwitcher.count > 0) {
                        resultList.currentIndex =
                            Math.min(resultList.currentIndex + 1,
                                     app.quickSwitcher.count - 1)
                    }
                }
                Keys.onUpPressed: {
                    if (switcher.commandMode) {
                        if (commandList.currentIndex > 0)
                            commandList.currentIndex -= 1
                    } else if (resultList.currentIndex > 0) {
                        resultList.currentIndex -= 1
                    }
                }
                Keys.onReturnPressed: switcher.acceptCurrent()
                Keys.onEnterPressed: switcher.acceptCurrent()
            }

            MenuKeycap {
                keys: "ESC"
                header: true
            }
        }

        Rectangle {
            Layout.fillWidth: true
            implicitHeight: 1
            color: AppTheme.stormBorder
        }

        Row {
            visible: switcher.commandMode
            Layout.fillWidth: true
            Layout.margins: AppTheme.spacing12
            Layout.topMargin: AppTheme.spacing8
            Layout.bottomMargin: AppTheme.spacing8
            spacing: AppTheme.spacing6

            Repeater {
                model: [
                    { value: "actions", label: qsTr("Actions") },
                    { value: "rooms", label: qsTr("Rooms") },
                    { value: "people", label: qsTr("People") },
                ]
                delegate: AbstractButton {
                    id: scopeChip
                    Keys.forwardTo: [dialogKeySink]
                    required property var modelData
                    readonly property bool selected:
                        switcher.commandScope === modelData.value
                    implicitWidth: chipLabel.implicitWidth + AppTheme.spacing12 * 2
                    implicitHeight: 26
                    hoverEnabled: true
                    focusPolicy: Qt.TabFocus
                    Accessible.role: Accessible.RadioButton
                    Accessible.name: modelData.label
                    Accessible.checked: scopeChip.selected
                    onClicked: switcher.commandScope = modelData.value
                    Rectangle {
                        anchors.fill: parent
                        anchors.margins: -2
                        radius: AppTheme.radiusPill
                        color: "transparent"
                        border.color: AppTheme.bolt
                        border.width: 2
                        visible: scopeChip.visualFocus
                    }
                    contentItem: Label {
                        id: chipLabel
                        textFormat: Text.PlainText
                        text: scopeChip.modelData.label
                        color: scopeChip.selected ? AppTheme.boltInk
                                                  : scopeChip.hovered ? AppTheme.stormText
                                                  : AppTheme.stormTextMuted
                        font.family: AppTheme.menuFont
                        font.pixelSize: AppTheme.textMeta
                        font.weight: AppTheme.weightStrong
                        horizontalAlignment: Text.AlignHCenter
                        verticalAlignment: Text.AlignVCenter
                    }
                    background: Rectangle {
                        radius: AppTheme.radiusPill
                        color: scopeChip.selected ? AppTheme.bolt
                               : scopeChip.hovered ? AppTheme.stormSelection
                               : "transparent"
                        border.width: scopeChip.selected ? 0 : 1
                        border.color: AppTheme.stormBorderStrong
                    }
                }
            }
        }
        Rectangle {
            visible: switcher.commandMode
            Layout.fillWidth: true
            implicitHeight: 1
            color: AppTheme.stormBorder
        }

        ColumnLayout {
            objectName: "quickSwitcherEmptyState"
            visible: !switcher.commandMode && app.quickSwitcher.count === 0
            Layout.fillWidth: true
            Layout.margins: AppTheme.spacing16
            spacing: AppTheme.spacing8
            Label {
                Layout.fillWidth: true
                horizontalAlignment: Text.AlignHCenter
                text: queryField.text.length > 0
                      ? qsTr("No matching rooms, people or Spaces")
                      : qsTr("Type to search your rooms")
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.textBody
            }
            AppButton {
                id: searchMessagesButton
                Keys.forwardTo: [dialogKeySink]
                objectName: "quickSwitcherSearchMessages"
                Layout.alignment: Qt.AlignHCenter
                visible: queryField.text.length > 0
                         && !!(app.messageSearch && app.messageSearch.supported)
                storm: true
                kind: "ghost"
                size: "sm"
                iconName: "search"
                readonly property string shownQuery: {
                    var q = queryField.text.replace(/</g, "‹")
                    return q.length > 32 ? q.substring(0, 31) + "…" : q
                }
                text: qsTr("Search messages for “%1”").arg(shownQuery)
                onClicked: {
                    var q = queryField.text
                    switcher.close()
                    switcher.globalSearchRequested(q)
                }
            }
            AppButton {
                id: exploreRoomsButton
                Keys.forwardTo: [dialogKeySink]
                objectName: "quickSwitcherExploreRooms"
                Layout.alignment: Qt.AlignHCenter
                visible: queryField.text.length > 0
                         && !!(app.discovery && app.discovery.supported)
                storm: true
                kind: "ghost"
                size: "sm"
                iconName: "explore"
                text: qsTr("Look for public rooms")
                onClicked: {
                    switcher.close()
                    switcher.discoverRequested("browse")
                }
            }
        }
        Label {
            visible: switcher.commandMode && switcher.commandRows.length === 0
            Layout.fillWidth: true
            Layout.margins: AppTheme.spacing16
            horizontalAlignment: Text.AlignHCenter
            text: switcher.commandScope === "rooms" ? qsTr("No matching rooms")
                  : switcher.commandScope === "people" ? qsTr("No matching people")
                  : qsTr("No matching actions")
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.textBody
        }

        Item {
            visible: !switcher.commandMode
            Layout.fillWidth: true
            // Mode-dependent: a plain `true` leaves the column's height
            // distribution stale when the mode flips while closed
            // (openCommandMode() before open()), so the visible list would open
            // at 0 height.
            Layout.fillHeight: !switcher.commandMode
            MiddleClickScroller {
                objectName: "quickSwitcherMiddleClickScroller"
                anchors.fill: parent
                z: 1
                view: resultList
            }
            ListView {
                id: resultList
                Keys.forwardTo: [dialogKeySink]
                objectName: "quickSwitcherList"
                anchors.fill: parent
                clip: true
                model: app.quickSwitcher
                currentIndex: -1
                keyNavigationEnabled: false
                ScrollBar.vertical: AppScrollBar { policy: ScrollBar.AsNeeded }
                onCurrentIndexChanged: {
                    if (currentIndex === 0) positionViewAtBeginning()
                    else if (currentIndex > 0)
                        positionViewAtIndex(currentIndex, ListView.Contain)
                }

                section.property: "category"
                section.criteria: ViewSection.FullString
                section.delegate: MenuSectionLabel {
                    objectName: "quickSwitcherSection_" + section
                    width: resultList.width
                    readonly property int more:
                        app.quickSwitcher.hiddenByCategory[section] || 0
                    text: more > 0
                          ? switcher.sectionLabelFor(section) + "  \u00b7  "
                            + qsTr("%n MORE, TYPE TO NARROW", "", more)
                          : switcher.sectionLabelFor(section)
                    leftPadding: AppTheme.spacing16
                    topPadding: AppTheme.spacing8
                    bottomPadding: AppTheme.spacing4
                }

                delegate: ItemDelegate {
                    id: row
                    Keys.forwardTo: [dialogKeySink]
                    width: ListView.view.width
                    height: switcher.resultRowHeight
                    highlighted: ListView.isCurrentItem
                    onClicked: switcher.activate(index)
                    Accessible.name: model.name + " " + (model.subtitle || "")
                    Accessible.selected: row.highlighted
                    PlainTip {
                        objectName: "quickSwitcherRowTip"
                        shown: row.hovered && rowTitle.truncated
                        plainText: model.name || ""
                    }

                    background: Rectangle {
                        color: row.highlighted ? AppTheme.stormSelection : "transparent"
                        Icon {
                            visible: row.highlighted
                            name: "bolt"
                            size: 12
                            color: AppTheme.bolt
                            anchors.verticalCenter: parent.verticalCenter
                            anchors.left: parent.left
                            anchors.leftMargin: 0
                        }
                    }

                    RowLayout {
                        anchors.fill: parent
                        anchors.leftMargin: AppTheme.spacing16
                        anchors.rightMargin: AppTheme.spacing12
                        spacing: AppTheme.spacing10

                        Avatar {
                            size: 28
                            mxc: (model.category === "invite" && !(app.accountPrefs
                                  && app.accountPrefs.inviteAvatarsAllowed))
                                 ? "" : model.avatarUrl
                            name: model.name
                            colorKey: model.identityColorKey || model.roomId
                            circle: model.category === "dm"
                        }
                        ColumnLayout {
                            Layout.fillWidth: true
                            spacing: 0
                            Label {
                                id: rowTitle
                                Layout.fillWidth: true
                                textFormat: Text.StyledText
                                text: switcher.highlightedName(
                                    model.name, app.quickSwitcher.query,
                                    row.highlighted ? "" + AppTheme.stormLink
                                                    : "" + AppTheme.stormText)
                                color: row.highlighted ? AppTheme.stormText
                                                       : AppTheme.stormTextSecondary
                                font.family: AppTheme.menuFont
                                font.pixelSize: AppTheme.textSubtitle
                                font.weight: AppTheme.weightStrong
                                elide: Label.ElideRight
                            }
                            Label {
                                textFormat: Text.PlainText
                                Layout.fillWidth: true
                                visible: (model.subtitle || "").length > 0
                                text: model.subtitle || ""
                                color: row.highlighted ? AppTheme.stormTextSecondary
                                                     : AppTheme.stormTextMuted
                                font.family: AppTheme.uiFont
                                font.pixelSize: AppTheme.textMeta
                                elide: Label.ElideRight
                            }
                        }
                        MenuKeycap {
                            visible: row.highlighted
                            iconName: "keyboard_return"
                            tinted: true
                        }
                    }
                }
            }
        }

        Item {
            visible: switcher.commandMode
            Layout.fillWidth: true
            Layout.fillHeight: switcher.commandMode
            MiddleClickScroller {
                objectName: "quickSwitcherCommandMiddleClickScroller"
                anchors.fill: parent
                z: 1
                view: commandList
            }
            ListView {
                id: commandList
                Keys.forwardTo: [dialogKeySink]
                objectName: "quickSwitcherCommandList"
                anchors.fill: parent
                clip: true
                model: commandRowModel
                currentIndex: -1
                keyNavigationEnabled: false
                ScrollBar.vertical: AppScrollBar { policy: ScrollBar.AsNeeded }
                onCurrentIndexChanged: {
                    if (currentIndex === 0) positionViewAtBeginning()
                    else if (currentIndex > 0)
                        positionViewAtIndex(currentIndex, ListView.Contain)
                }

                delegate: ItemDelegate {
                    id: cmdRow
                    Keys.forwardTo: [dialogKeySink]
                    width: ListView.view.width
                    height: switcher.commandRowHeight
                    highlighted: ListView.isCurrentItem
                    enabled: model.kind !== "action" || model.enabled !== false
                    onClicked: switcher.activateCommandRow(index)
                    Accessible.name: model.kind === "action"
                        ? (model.label + " " + (model.subtitle || ""))
                        : (model.name + " " + (model.subtitle || ""))
                    Accessible.selected: cmdRow.highlighted
                    PlainTip {
                        objectName: "quickSwitcherCommandRowTip"
                        shown: cmdRow.hovered && commandRowTitleLabel.truncated
                        plainText: model.kind === "action" ? (model.label || "")
                                                           : (model.name || "")
                    }

                    background: Rectangle {
                        color: cmdRow.highlighted ? AppTheme.stormSelection : "transparent"
                        Icon {
                            visible: cmdRow.highlighted && cmdRow.enabled
                            name: "bolt"
                            size: 12
                            color: AppTheme.bolt
                            anchors.verticalCenter: parent.verticalCenter
                            anchors.left: parent.left
                            anchors.leftMargin: 0
                        }
                    }

                    RowLayout {
                        anchors.fill: parent
                        anchors.leftMargin: AppTheme.spacing16
                        anchors.rightMargin: AppTheme.spacing12
                        spacing: AppTheme.spacing10
                        opacity: cmdRow.enabled ? 1.0 : 0.5

                        Rectangle {
                            visible: model.kind === "action"
                            implicitWidth: 30
                            implicitHeight: 30
                            radius: AppTheme.radiusMd
                            color: AppTheme.stormInset
                            Icon {
                                anchors.centerIn: parent
                                name: model.kind === "action" ? model.iconName : ""
                                size: AppTheme.menuIconSize
                                color: cmdRow.highlighted ? AppTheme.bolt
                                                          : AppTheme.stormTextMuted
                            }
                        }
                        Avatar {
                            visible: model.kind === "entity"
                            size: 28
                            mxc: model.kind === "entity"
                                 && !(model.category === "invite" && !(app.accountPrefs
                                      && app.accountPrefs.inviteAvatarsAllowed))
                                 ? model.avatarUrl : ""
                            name: model.kind === "entity" ? model.name : ""
                            colorKey: model.kind === "entity" ? (model.identityColorKey || model.roomId) : ""
                            circle: model.kind === "entity" && model.category === "dm"
                        }
                        ColumnLayout {
                            Layout.fillWidth: true
                            spacing: 0
                            Label {
                                id: commandRowTitleLabel
                                objectName: "commandRowTitle"
                                Layout.fillWidth: true
                                textFormat: model.kind === "entity"
                                            ? Text.StyledText : Text.PlainText
                                text: model.kind === "action"
                                      ? (model.label || "")
                                      : switcher.highlightedName(
                                            model.name || "",
                                            switcher.commandQueryLower,
                                            cmdRow.highlighted ? "" + AppTheme.stormLink
                                                               : "" + AppTheme.stormText)
                                color: cmdRow.highlighted ? AppTheme.stormText
                                                          : AppTheme.stormTextSecondary
                                font.family: AppTheme.menuFont
                                font.pixelSize: AppTheme.textSubtitle
                                font.weight: AppTheme.weightStrong
                                elide: Label.ElideRight
                            }
                            Label {
                                textFormat: Text.PlainText
                                Layout.fillWidth: true
                                visible: (model.subtitle || "").length > 0
                                text: model.subtitle || ""
                                color: AppTheme.stormTextMuted
                                font.family: AppTheme.uiFont
                                font.pixelSize: AppTheme.textMeta
                                elide: Label.ElideRight
                            }
                        }
                        AccountActivityBadge {
                            objectName: "quickSwitcherAccountBadge"
                            readonly property var activity:
                                switcher.activityFeed.entryFor(model.accountUserId || "")
                            visible: (model.accountUserId || "").length > 0 && shown
                            liveState: activity.liveState
                            mentionCount: activity.mentionCount
                            unreadRooms: activity.unreadRooms
                            mentionsLowerBound: activity.mentionsLowerBound
                            hasUnread: activity.hasUnread
                            retainedUnreadRooms: activity.retainedUnreadRooms
                            retainedMentionCount: activity.retainedMentionCount
                            retainedHasUnread: activity.retainedHasUnread
                            retainedMentionsLowerBound: activity.retainedMentionsLowerBound
                        }
                        MenuKeycap {
                            objectName: "commandRowKeys"
                            visible: model.kind === "action"
                                     && (model.sequence || "").length > 0
                            keys: model.sequence || ""
                        }
                        MenuKeycap {
                            visible: cmdRow.highlighted
                            iconName: "keyboard_return"
                            tinted: true
                        }
                    }
                }
            }
        }

        Rectangle {
            Layout.fillWidth: true
            implicitHeight: 1
            color: AppTheme.stormBorder
        }

        Item {
            Layout.fillWidth: true
            Layout.margins: AppTheme.spacing12
            implicitHeight: Math.max(navigateFooter.implicitHeight,
                                     commandFooter.implicitHeight)

            Row {
                id: navigateFooter
                visible: !switcher.commandMode
                anchors.verticalCenter: parent.verticalCenter
                spacing: AppTheme.spacing16

                Row {
                    spacing: AppTheme.spacing4
                    Text {
                        text: "↑↓"
                        color: AppTheme.stormTextMuted
                        font.family: AppTheme.monoFont
                        font.pixelSize: AppTheme.textMeta
                        font.weight: AppTheme.weightBold
                    }
                    Label {
                        text: qsTr("navigate")
                        color: AppTheme.stormTextMuted
                        font.family: AppTheme.uiFont
                        font.pixelSize: AppTheme.textMeta
                    }
                }
                Row {
                    spacing: AppTheme.spacing4
                    Icon {
                        name: "keyboard_return"
                        size: AppTheme.textMeta + 2
                        color: AppTheme.stormTextMuted
                    }
                    Label {
                        text: qsTr("open")
                        color: AppTheme.stormTextMuted
                        font.family: AppTheme.uiFont
                        font.pixelSize: AppTheme.textMeta
                    }
                }
                Row {
                    spacing: AppTheme.spacing4
                    Icon {
                        name: "keyboard_tab"
                        size: AppTheme.textMeta + 2
                        color: AppTheme.stormTextMuted
                    }
                    Label {
                        text: qsTr("sections")
                        color: AppTheme.stormTextMuted
                        font.family: AppTheme.uiFont
                        font.pixelSize: AppTheme.textMeta
                    }
                }
                Row {
                    objectName: "quickSwitcherNewPaneHint"
                    visible: app.workspaces && app.workspaces.canOpenPane
                             && !app.settings.roomTabsEnabled
                    spacing: AppTheme.spacing4
                    MenuKeycap {
                        keys: "Ctrl+Enter"
                    }
                    Label {
                        text: qsTr("Open in new pane")
                        color: AppTheme.stormTextMuted
                        font.family: AppTheme.uiFont
                        font.pixelSize: AppTheme.textMeta
                    }
                }
                Row {
                    objectName: "quickSwitcherCommandHint"
                    spacing: AppTheme.spacing4
                    Text {
                        text: ">"
                        color: AppTheme.stormTextMuted
                        font.family: AppTheme.monoFont
                        font.pixelSize: AppTheme.textMeta
                        font.weight: AppTheme.weightBold
                    }
                    Label {
                        text: qsTr("commands")
                        color: AppTheme.stormTextMuted
                        font.family: AppTheme.uiFont
                        font.pixelSize: AppTheme.textMeta
                    }
                }
            }

            Label {
                id: commandFooter
                visible: switcher.commandMode
                anchors.verticalCenter: parent.verticalCenter
                width: parent.width
                elide: Label.ElideRight
                objectName: "quickSwitcherCommandFooter"
                text: switcher.commandHintText
                color: AppTheme.stormTextMuted
                font.family: AppTheme.uiFont
                font.pixelSize: AppTheme.textMeta
            }
        }
    }
}
