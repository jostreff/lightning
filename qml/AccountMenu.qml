import QtQuick
import QtQuick.Controls
import QtQuick.Effects
import QtQuick.Layouts
import MatrixClient

Popup {
    id: root
    objectName: "accountSwitcherPopover"
    modal: true
    width: 352
    height: Math.min(implicitHeight, Math.max(0, windowRoom - 2 * margins))
    margins: 0
    padding: AppTheme.spacing12
    // `CloseOnEscape` needs `focus: true`: QQuickPopup only handles Escape with
    // active focus, and a Popup's focus defaults to false. The same applies to
    // the two Dialogs below, whose Cancel buttons can't hold active focus
    // otherwise.
    focus: true
    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside

    readonly property bool connected: app.connectionStatus === qsTr("Connected")
    // Only the chooser host the current layout shows answers the link prompt.
    property bool chooserHostActive: true
    // Set only by the host that opened the prompt, so a duplicate cannot cancel it.
    property bool linkChoiceHosted: false
    property var linkChoiceCandidates: []

    readonly property int rowH: AppTheme.scaled(44)
    readonly property int maxVisibleRows: 6

    readonly property bool cryptoKnown: app.backendName === "rust"
                                        && !!app.cryptoHealth
    readonly property bool activeE2eeReady: root.cryptoKnown
                                            && app.cryptoHealth.cryptoReady === true
    readonly property bool activeHealthWarning: root.cryptoKnown
                                                && app.cryptoHealth.cryptoError === true
    readonly property int activeTrustCompleted: {
        if (!root.cryptoKnown || !app.cryptoHealth.cryptoSupported)
            return -1
        var n = 0
        if (app.cryptoHealth.ownIdentityVerified === CryptoHealthModel.Yes) n++
        if (app.cryptoHealth.currentDeviceVerified === CryptoHealthModel.Yes) n++
        if (app.cryptoHealth.crossSigningReady === true) n++
        return n
    }
    readonly property int activeTrustTotal: 3
    readonly property bool activeDeviceVerified:
        root.cryptoKnown && app.cryptoHealth.cryptoSupported
        && app.cryptoHealth.currentDeviceVerified === CryptoHealthModel.Yes

    readonly property bool hasActiveAccount:
        !!(app.accounts && app.accounts.activeUserId
           && app.accounts.activeUserId.length > 0)

    readonly property string healthyConnectionText: qsTr("Connected")
    function activeMetaText() {
        var parts = []
        if (app.workspacePresets && app.settings && app.settings.userId) {
            var workspace = app.workspacePresets.displayNameFor(app.settings.userId)
            if (workspace.length > 0)
                parts.push(workspace)
        }
        if (app.presence && app.presence.ownStatusText.length > 0)
            parts.push(app.presence.ownStatusText)
        var conn = app.connectionStatus || ""
        if (conn.length > 0 && conn !== root.healthyConnectionText)
            parts.push(conn)
        return parts.join(" · ")
    }

    property var labsRows: null
    function refreshLabsRows() {
        root.labsRows = app.accountList ? app.accountList.rowsSnapshot() : null
        root.syncRowIds(false)
    }
    // Keyed by user id so a row's data changes in place: reassigning a JS array model
    // rebuilds every card, dropping hover and focus. While open the order is held too.
    property var rowIds: []
    readonly property var rowsById: {
        const byId = {}
        const list = root.sortedAccounts
        for (let i = 0; i < list.length; i++)
            byId[list[i].userId || ""] = list[i]
        return byId
    }
    function syncRowIds(force) {
        const next = root.sortedAccounts.map(a => a.userId || "")
        const cur = root.rowIds
        if (next.length === cur.length) {
            let sameOrder = true
            const held = {}
            for (let i = 0; i < cur.length; i++) {
                held[cur[i]] = true
                if (cur[i] !== next[i])
                    sameOrder = false
            }
            if (sameOrder)
                return
            if (!force && root.visible && next.every(u => held[u] === true))
                return
        }
        root.rowIds = next
        cardList.forceLayout()
    }
    Component.onCompleted: root.refreshLabsRows()
    onAboutToShow: {
        root.syncRowIds(true)
        // Rows set while closed are otherwise built a frame after opening.
        cardList.forceLayout()
        cardList.positionViewAtBeginning()
        workspaceList.currentIndex = root.activeWorkspaceIndex()
        workspaceList.positionViewAtIndex(workspaceList.currentIndex,
                                          ListView.Contain)
    }
    onClosed: {
        root.syncRowIds(true)
        if (root.linkChoiceHosted && app.matrixLinkAccountChoicePending
                && typeof app.cancelMatrixLinkChoice === "function")
            app.cancelMatrixLinkChoice()
        root.linkChoiceHosted = false
        root.linkChoiceCandidates = []
    }
    Connections {
        target: app
        ignoreUnknownSignals: true
        function onMatrixLinkAccountChoiceRequested(link, accountUserIds) {
            if (root.chooserHostActive) {
                root.linkChoiceHosted = true
                root.linkChoiceCandidates = accountUserIds
                root.open()
            }
        }
    }
    Connections {
        target: app
        // The signal only exists in builds that carry Labs.
        ignoreUnknownSignals: true
        function onLiveAccountsActiveChanged() { root.refreshLabsRows() }
    }
    Connections {
        target: app.accountList ? app.accountList : null
        function onRowsChanged() { root.refreshLabsRows() }
    }
    Connections {
        target: app.accounts ? app.accounts : null
        function onAccountsChanged() { root.syncRowIds(false) }
    }

    readonly property AccountActivityFeed activityFeed: AccountActivityFeed {
        source: app.accountActivity ? app.accountActivity : null
        userIds: app.accountActivity
                 ? root.sortedAccounts.map(a => a.userId || "") : []
    }

    readonly property var sortedAccounts: {
        var list = app.accountList ? (root.labsRows || [])
                                   : (app.accounts ? app.accounts.accounts : [])
        var activeIndex = -1
        for (var i = 0; i < list.length; i++) {
            if (list[i].isActive === true) { activeIndex = i; break }
        }
        if (activeIndex > 0)
            return [list[activeIndex]].concat(list.slice(0, activeIndex),
                                              list.slice(activeIndex + 1))
        return list
    }

    function focusedRow() {
        for (let i = 0; i < cardList.count; i++) {
            const it = cardList.itemAtIndex(i)
            if (it && it.focusWithin)
                return i
        }
        return -1
    }
    function focusRow(i) {
        cardList.positionViewAtIndex(i, ListView.Contain)
        const it = cardList.itemAtIndex(i)
        if (it)
            it.forceActiveFocus(Qt.TabFocusReason)
    }

    function workspaceRows() {
        return app.workspaces ? app.workspaces.workspaces : []
    }
    function activeWorkspaceIndex() {
        const rows = root.workspaceRows()
        const active = app.workspaces ? app.workspaces.activeWorkspaceId : ""
        for (let i = 0; i < rows.length; ++i) {
            if (rows[i].id === active)
                return i
        }
        return 0
    }
    function activateWorkspace(index) {
        const rows = root.workspaceRows()
        if (index < 0 || index >= rows.length)
            return
        root.close()
        app.workspaces.switchWorkspace(rows[index].id)
    }

    background: Item {
        Rectangle {
            id: popoverBackground
            objectName: "accountPopoverBackground"
            anchors.fill: parent
            color: AppTheme.stormCanvas
            border.color: AppTheme.stormBorder
            border.width: 1
            radius: AppTheme.radiusLg
        }
        MultiEffect {
            source: popoverBackground
            anchors.fill: popoverBackground
            z: -1
            shadowEnabled: true
            shadowColor: AppTheme.shadow
            shadowBlur: 0.6
            shadowVerticalOffset: 2
            shadowHorizontalOffset: 0
        }
    }

    component FooterAction: AbstractButton {
        id: footerBtn
        property string iconName: ""
        property bool dangerAction: false

        readonly property color _ink:
            dangerAction ? AppTheme.stormDanger : AppTheme.stormTextSecondary

        Layout.fillWidth: true
        implicitHeight: 33
        hoverEnabled: true
        focusPolicy: Qt.TabFocus
        Accessible.role: Accessible.Button
        Accessible.name: footerBtn.text

        contentItem: RowLayout {
            spacing: AppTheme.spacing4
            Item { Layout.fillWidth: true }
            Icon { name: footerBtn.iconName; size: 15; color: footerBtn._ink }
            Label {
                text: footerBtn.text
                color: footerBtn._ink
                font.family: AppTheme.menuFont
                font.pixelSize: AppTheme.textMeta
                font.weight: AppTheme.weightStrong
            }
            Item { Layout.fillWidth: true }
        }
        background: Rectangle {
            radius: AppTheme.radiusTile
            color: footerBtn.enabled && (footerBtn.down || footerBtn.hovered)
                   ? (footerBtn.dangerAction ? AppTheme.stormDangerSoft
                                             : AppTheme.stormSelection)
                   : "transparent"
            border.width: 1
            border.color: footerBtn.dangerAction ? AppTheme.stormDangerBorder
                                                 : AppTheme.stormBorderStrong
        }
        Rectangle {
            anchors.fill: parent
            anchors.margins: -3
            radius: AppTheme.radiusTile + 3
            color: "transparent"
            border.width: 2
            border.color: AppTheme.bolt
            visible: footerBtn.visualFocus
        }
    }

    component QuickRow: AbstractButton {
        id: quickRow
        property string iconName: ""
        Layout.fillWidth: true
        implicitHeight: AppTheme.scaled(32)
        hoverEnabled: true
        focusPolicy: Qt.TabFocus
        Accessible.role: Accessible.Button
        Accessible.name: quickRow.text
        leftPadding: AppTheme.spacing8
        rightPadding: AppTheme.spacing8
        contentItem: RowLayout {
            spacing: AppTheme.spacing10
            Icon {
                name: quickRow.iconName
                size: 17
                color: quickRow.enabled ? AppTheme.stormTextSecondary
                                        : AppTheme.stormTextMuted
            }
            Label {
                Layout.fillWidth: true
                text: quickRow.text
                color: quickRow.enabled ? AppTheme.stormText
                                        : AppTheme.stormTextMuted
                font.family: AppTheme.menuFont
                font.pixelSize: AppTheme.textBody
                font.weight: AppTheme.weightMedium
                elide: Label.ElideRight
            }
        }
        background: Rectangle {
            radius: AppTheme.radiusTile
            color: quickRow.enabled && (quickRow.down || quickRow.hovered)
                   ? AppTheme.stormSelection : "transparent"
            Rectangle {
                anchors.fill: parent
                anchors.margins: -2
                radius: AppTheme.radiusTile + 2
                color: "transparent"
                border.width: 2
                border.color: AppTheme.bolt
                visible: quickRow.visualFocus
            }
        }
    }

    readonly property real windowRoom: {
        const ov = Overlay.overlay
        return (ov && ov.height > 0) ? ov.height : 100000
    }
    contentItem: Item {
        implicitHeight: contentColumn.implicitHeight + accountFooter.implicitHeight
                        + AppTheme.spacing10
        implicitWidth: Math.max(contentColumn.implicitWidth,
                                accountFooter.implicitWidth)

        Flickable {
            id: menuScroll
            objectName: "accountMenuScroll"
            anchors.fill: parent
            anchors.bottomMargin: accountFooter.height + AppTheme.spacing10
            clip: true
            contentWidth: width
            contentHeight: contentColumn.implicitHeight
            boundsBehavior: Flickable.StopAtBounds
            interactive: contentHeight > height
            ScrollBar.vertical: AppScrollBar {
                policy: menuScroll.contentHeight > menuScroll.height + 1
                        ? ScrollBar.AlwaysOn : ScrollBar.AlwaysOff
            }
            SmoothWheelArea {}
        }
    }

    ColumnLayout {
        id: contentColumn
        parent: menuScroll.contentItem
        width: menuScroll.width
        height: implicitHeight
        spacing: AppTheme.spacing10

        RowLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            Icon {
                name: "bolt"
                size: 14
                color: AppTheme.bolt
            }
            MenuSectionLabel { text: qsTr("Accounts") }
        }

        Label {
            objectName: "accountLinkChoiceHint"
            visible: app.matrixLinkAccountChoicePending
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            text: qsTr("Choose an account to open this link.")
            color: AppTheme.stormText
            font.pixelSize: AppTheme.textMeta
        }

        Rectangle { Layout.fillWidth: true; implicitHeight: 1; color: AppTheme.stormBorder }

        ListView {
            id: cardList
            objectName: "identityCardList"
            Layout.fillWidth: true
            clip: true
            spacing: 0
            model: root.rowIds
            // From the count, not contentHeight (0 until delegates exist, and
            // delegates need a nonzero viewport). Rows are exactly `rowH`.
            Layout.preferredHeight: {
                var n = cardList.count
                if (n <= 0)
                    return 0
                return n <= root.maxVisibleRows
                    ? n * root.rowH
                    : Math.round((root.maxVisibleRows + 0.5) * root.rowH)
            }
            // At height 0 (before the layout runs) every row but the first is incubated late.
            height: Layout.preferredHeight
            interactive: contentHeight > height
            Keys.onPressed: (event) => {
                var to = -1
                var cur = root.focusedRow()
                if (event.key === Qt.Key_Home) to = 0
                else if (event.key === Qt.Key_End) to = cardList.count - 1
                else if (event.key === Qt.Key_PageUp)
                    to = Math.max(0, (cur < 0 ? 0 : cur) - root.maxVisibleRows)
                else if (event.key === Qt.Key_PageDown)
                    to = Math.min(cardList.count - 1,
                                  (cur < 0 ? 0 : cur) + root.maxVisibleRows)
                if (to < 0)
                    return
                event.accepted = true
                root.focusRow(to)
            }
            ScrollBar.vertical: AppScrollBar { policy: ScrollBar.AsNeeded }

            delegate: IdentityCard {
                id: card
                required property string modelData
                required property int index
                readonly property var account: root.rowsById[card.modelData] || ({})
                objectName: "identityCard_" + card.modelData
                width: cardList.width
                rowHeight: root.rowH
                enabled: !app.accountSwitching
                         && !(app.auth && app.auth.logoutPending)
                         && (!app.matrixLinkAccountChoicePending
                             || root.linkChoiceCandidates.indexOf(
                                    card.modelData) >= 0)

                active: card.account.isActive === true
                displayName: card.account.displayName || ""
                userId: card.modelData
                // An inactive account's picture must not be fetched through the active session.
                avatarMxc: card.account.isActive === true ? (card.account.avatarUrl || "") : ""
                needsSignIn: card.account.needsSignIn === true
                             || card.account.sessionRevoked === true
                healthWarning: card.account.isActive === true
                               && root.activeHealthWarning

                readonly property var activity:
                    root.activityFeed.entryFor(card.modelData)
                liveState: card.activity.liveState
                mentionCount: card.activity.mentionCount
                unreadRooms: card.activity.unreadRooms
                mentionsLowerBound: card.activity.mentionsLowerBound
                activityDot: card.activity.hasUnread
                retainedUnreadRooms: card.activity.retainedUnreadRooms
                retainedMentionCount: card.activity.retainedMentionCount
                retainedHasUnread: card.activity.retainedHasUnread
                retainedMentionsLowerBound: card.activity.retainedMentionsLowerBound

                onFocusWithinChanged: if (card.focusWithin)
                    cardList.positionViewAtIndex(card.index, ListView.Contain)

                onActivated: {
                    if (app.matrixLinkAccountChoicePending
                            && typeof app.chooseMatrixLinkAccount === "function") {
                        if (app.chooseMatrixLinkAccount(card.modelData))
                            root.close()
                        return
                    }
                    if (card.modelData
                            === (app.accounts ? app.accounts.activeUserId : ""))
                        return
                    root.close()
                    app.switchToAccount(card.modelData)
                }
                onRemoveRequested: {
                    removeConfirm.targetUserId = card.modelData
                    root.close()
                    removeConfirm.open()
                }
            }
        }

        Rectangle {
            Layout.fillWidth: true
            implicitHeight: 1
            color: AppTheme.stormBorder
            visible: root.hasActiveAccount
        }

        RowLayout {
            id: statusStrip
            objectName: "accountStatusStrip"
            Layout.fillWidth: true
            spacing: AppTheme.spacing6
            // Gated on the account, not a child's `visible` (which folds in the
            // parent's and would loop).
            visible: root.hasActiveAccount

            Rectangle {
                Layout.alignment: Qt.AlignVCenter
                visible: metaLabel.text.length > 0
                width: 6
                height: 6
                radius: 3
                color: root.connected ? AppTheme.bolt : AppTheme.stormTextMuted
            }
            Label {
                id: metaLabel
                objectName: "accountStatusMeta"
                Layout.fillWidth: true
                Layout.alignment: Qt.AlignVCenter
                textFormat: Text.PlainText
                text: root.activeMetaText()
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.textMeta
                font.weight: AppTheme.weightMedium
                elide: Label.ElideRight
            }

            AbstractButton {
                id: trustChip
                objectName: "accountTrustChip"
                Layout.alignment: Qt.AlignVCenter
                visible: root.activeE2eeReady || root.activeTrustCompleted >= 0
                readonly property bool full:
                    root.activeTrustCompleted >= root.activeTrustTotal
                readonly property color ink:
                    full && root.activeE2eeReady ? AppTheme.stormSuccess
                                                 : AppTheme.stormTextMuted
                implicitWidth: trustInk.implicitWidth + AppTheme.spacing8
                implicitHeight: trustInk.implicitHeight + AppTheme.spacing4
                hoverEnabled: true
                focusPolicy: Qt.TabFocus
                Accessible.role: Accessible.Button
                readonly property string word:
                    root.activeTrustCompleted < 0 ? qsTr("Encrypted")
                    : trustChip.full ? qsTr("Verified")
                    : !root.activeDeviceVerified ? qsTr("Verify this device")
                    : qsTr("Finish security setup")
                Accessible.name: root.activeTrustCompleted >= 0
                    ? qsTr("%1: %2 of %3 trust checks done. Open Security and Recovery.")
                      .arg(trustChip.word)
                      .arg(root.activeTrustCompleted).arg(root.activeTrustTotal)
                    : qsTr("Encryption ready. Open Security and Recovery.")
                ToolTip {
                    objectName: "accountTrustTip"
                    y: trustChip.height + AppTheme.spacing4
                    visible: trustChip.hovered
                    delay: 500
                    text: root.activeTrustCompleted < 0 || trustChip.full
                        ? qsTr("Security and recovery")
                        : !root.activeDeviceVerified
                          ? qsTr("This device isn't verified yet. Verify it so "
                                 + "your other sessions trust it.")
                          : qsTr("Some security steps are not done yet. Open "
                                 + "Security and recovery to finish them.")
                }
                onClicked: { root.close(); app.showSettingsSection("security") }

                background: Rectangle {
                    radius: AppTheme.radiusSm
                    color: trustChip.hovered ? AppTheme.stormSelection
                                             : "transparent"
                }
                contentItem: RowLayout {
                    id: trustInk
                    spacing: 3
                    ControlIcon {
                        name: trustChip.full ? "verified_user" : "shield"
                        centreIn: parent
                        size: AppTheme.textMeta
                        color: trustChip.ink
                    }
                    ControlLabel {
                        objectName: "accountTrustWord"
                        text: trustChip.word
                        color: trustChip.ink
                        font.family: AppTheme.menuFont
                        font.pixelSize: AppTheme.textMeta
                        font.weight: AppTheme.weightStrong
                    }
                }
                Rectangle {
                    anchors.fill: parent
                    anchors.margins: -2
                    radius: AppTheme.radiusSm + 2
                    color: "transparent"
                    border.color: AppTheme.bolt
                    border.width: 2
                    visible: trustChip.visualFocus
                }
            }
        }

        Rectangle {
            Layout.fillWidth: true
            implicitHeight: 1
            color: AppTheme.stormBorder
            visible: root.hasActiveAccount
        }

        ColumnLayout {
            id: workspaceSection
            objectName: "accountWorkspaceSection"
            Layout.fillWidth: true
            spacing: 0
            visible: root.hasActiveAccount && !!app.workspaces

            MenuSectionLabel {
                Layout.fillWidth: true
                text: qsTr("Workspaces")
            }
            ListView {
                id: workspaceList
                objectName: "accountWorkspaceList"
                Layout.fillWidth: true
                Layout.preferredHeight: Math.min(
                    workspaceList.count * AppTheme.menuItemHeight,
                    3 * AppTheme.menuItemHeight)
                height: Layout.preferredHeight
                interactive: contentHeight > height
                clip: true
                model: app.workspaces ? app.workspaces.workspaces : []
                activeFocusOnTab: true
                currentIndex: 0
                Keys.onPressed: (event) => {
                    var to = -1
                    if (event.key === Qt.Key_Down)
                        to = Math.min(workspaceList.count - 1,
                                      workspaceList.currentIndex + 1)
                    else if (event.key === Qt.Key_Up)
                        to = Math.max(0, workspaceList.currentIndex - 1)
                    else if (event.key === Qt.Key_Home)
                        to = 0
                    else if (event.key === Qt.Key_End)
                        to = workspaceList.count - 1
                    if (to >= 0) {
                        workspaceList.currentIndex = to
                        workspaceList.positionViewAtIndex(to, ListView.Contain)
                        event.accepted = true
                    } else if (event.key === Qt.Key_Return
                               || event.key === Qt.Key_Enter) {
                        root.activateWorkspace(workspaceList.currentIndex)
                        event.accepted = true
                    }
                }
                ScrollBar.vertical: AppScrollBar { policy: ScrollBar.AsNeeded }

                delegate: AppMenuItem {
                    required property var modelData
                    required property int index
                    objectName: "accountWorkspaceRow_" + modelData.id
                    width: workspaceList.width
                    height: AppTheme.menuItemHeight
                    text: modelData.name
                    indicator: null
                    checkSlot: true
                    checked: modelData.active
                    onTriggered: {
                        root.close()
                        app.workspaces.switchWorkspace(modelData.id)
                    }
                }
            }
            AppMenuSeparator { Layout.fillWidth: true }
            AppMenuItem {
                objectName: "accountWorkspaceNew"
                Layout.fillWidth: true
                iconName: "add"
                text: qsTr("New workspace")
                onTriggered: {
                    root.close()
                    app.workspaces.createWorkspace("")
                }
            }
            AppMenuItem {
                objectName: "accountWorkspaceRename"
                Layout.fillWidth: true
                iconName: "edit_square"
                text: qsTr("Rename workspace…")
                onTriggered: {
                    const id = app.workspaces.activeWorkspaceId
                    const list = app.workspaces.workspaces
                    let name = ""
                    for (let i = 0; i < list.length; ++i) {
                        if (list[i].id === id) {
                            name = list[i].name
                            break
                        }
                    }
                    root.close()
                    workspaceNameDialog.openFor(id, name)
                }
            }
            AppMenuItem {
                objectName: "accountWorkspaceDuplicate"
                Layout.fillWidth: true
                iconName: "content_copy"
                text: qsTr("Duplicate workspace")
                onTriggered: {
                    root.close()
                    app.workspaces.duplicateWorkspace(
                        app.workspaces.activeWorkspaceId)
                }
            }
            AppMenuItem {
                objectName: "accountWorkspaceDelete"
                Layout.fillWidth: true
                enabled: app.workspaces && app.workspaces.workspaces.length > 1
                iconName: "delete"
                text: qsTr("Delete workspace…")
                onTriggered: {
                    const id = app.workspaces.activeWorkspaceId
                    const list = app.workspaces.workspaces
                    let name = ""
                    for (let i = 0; i < list.length; ++i) {
                        if (list[i].id === id) {
                            name = list[i].name
                            break
                        }
                    }
                    root.close()
                    workspaceDeleteDialog.openFor(id, name)
                }
            }
        }

        // The look of the app needs no account, so its row stays when none is
        // attached (seen on the mock, 2026-10-07: the menu was header, Add,
        // Settings, Sign out and nothing else). The account's own rows need one.
        ColumnLayout {
            objectName: "accountQuickRows"
            Layout.fillWidth: true
            spacing: 0
            QuickRow {
                objectName: "accountSetStatusItem"
                visible: root.hasActiveAccount
                iconName: "mood"
                text: app.presence && app.presence.ownStatusText.length > 0
                      ? qsTr("Edit status…") : qsTr("Set a status…")
                enabled: !!(app.presence && app.presence.supported)
                onClicked: { root.close(); statusDialog.openForEdit() }
            }
            QuickRow {
                objectName: "accountAppearanceItem"
                iconName: "palette"
                text: qsTr("Theme, colours and background")
                onClicked: { root.close(); app.showSettingsSection("appearance") }
            }
            QuickRow {
                objectName: "accountProfileItem"
                visible: root.hasActiveAccount
                iconName: "account_circle"
                text: qsTr("Name and picture")
                onClicked: { root.close(); app.showSettingsSection("account") }
            }
            QuickRow {
                objectName: "accountSecurityItem"
                visible: root.hasActiveAccount
                iconName: "verified_user"
                text: qsTr("Security and recovery")
                onClicked: { root.close(); app.showSettingsSection("security") }
            }
        }

    }

    RowLayout {
        id: accountFooter
        parent: root.contentItem
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        height: implicitHeight
        spacing: AppTheme.spacing8

        FooterAction {
            objectName: "accountFooterAdd"
            text: qsTr("Add")
            iconName: "person_add"
            enabled: !app.accountSwitching && !(app.auth && app.auth.logoutPending)
            onClicked: {
                root.close()
                if (app.auth)
                    app.auth.clearLastError()
                app.showLogin()
            }
        }
        FooterAction {
            objectName: "accountFooterSettings"
            text: qsTr("Settings")
            iconName: "settings"
            enabled: !app.accountSwitching && !(app.auth && app.auth.logoutPending)
            onClicked: { root.close(); app.showSettingsSection("general") }
        }
        FooterAction {
            objectName: "accountFooterSignOut"
            text: qsTr("Sign out")
            iconName: "logout"
            dangerAction: true
            enabled: !app.accountSwitching && !(app.auth && app.auth.logoutPending)
            onClicked: { root.close(); signOutConfirm.open() }
        }
    }

    StatusDialog { id: statusDialog }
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

    Dialog {
        id: removeConfirm
        objectName: "removeAccountConfirmDialog"
        property string targetUserId: ""
        parent: Overlay.overlay
        anchors.centerIn: parent
        width: Math.max(240, Math.min(420, parent ? parent.width - 32 : 420))
        modal: true
        // An explicit scrim: Basic's Overlay.modal uses palette.shadow, which
        // the app doesn't set, so `modal: true` alone draws nothing.
        Overlay.modal: Rectangle { color: AppTheme.modalScrim }
        title: qsTr("Remove account?")
        standardButtons: Dialog.NoButton
        focus: true
        closePolicy: Popup.CloseOnEscape

        background: Rectangle {
            color: AppTheme.stormPanel
            border.color: AppTheme.stormBorderStrong
            radius: AppTheme.radiusLg
        }

        header: Label {
            text: removeConfirm.title
            color: AppTheme.stormText
            font.family: AppTheme.menuFont
            font.pixelSize: AppTheme.textTitle
            font.weight: AppTheme.weightBold
            elide: Label.ElideRight
            leftPadding: AppTheme.spacing16
            rightPadding: AppTheme.spacing16
            topPadding: AppTheme.spacing16
            bottomPadding: AppTheme.spacing8
        }

        contentItem: ColumnLayout {
            spacing: AppTheme.spacing12
            Label {
                textFormat: Text.PlainText
                Layout.fillWidth: true
                text: (app.liveAccountsActive
                       && removeConfirm.targetUserId
                          !== (app.accounts ? app.accounts.activeUserId : ""))
                      ? qsTr("Remove %1 from this device? Its local Lightning "
                             + "data, encryption store, and sign-in are deleted "
                             + "from this computer, and this device is signed "
                             + "out on the server. Messages stay on the "
                             + "server, and other accounts are not affected.")
                        .arg(removeConfirm.targetUserId)
                      : qsTr("Remove %1 from this device? Its local Lightning "
                             + "data, encryption store, and sign-in are deleted "
                             + "from this computer only. Messages stay on the "
                             + "server, and other accounts are not affected.")
                        .arg(removeConfirm.targetUserId)
                lineHeight: AppTheme.lineHeightBody
                lineHeightMode: Text.ProportionalHeight
                wrapMode: Text.WordWrap
                color: AppTheme.stormText
            }
            RowLayout {
                Layout.fillWidth: true
                Item { Layout.fillWidth: true }
                AppButton {
                    storm: true
                    text: qsTr("Cancel")
                    focus: true
                    onClicked: removeConfirm.close()
                }
                AppButton {
                    storm: true
                    kind: "danger"
                    text: qsTr("Remove")
                    Accessible.name: qsTr("Confirm account removal")
                    onClicked: {
                        var target = removeConfirm.targetUserId
                        removeConfirm.close()
                        app.removeAccount(target)
                    }
                }
            }
        }
    }

    Dialog {
        id: signOutConfirm
        objectName: "signOutConfirmDialog"
        readonly property string targetUserId:
            app.accounts ? (app.accounts.activeUserId || "") : ""
        readonly property string targetDisplayName: {
            const list = app.accountList
                ? (root.labsRows || [])
                : (app.accounts ? app.accounts.accounts : [])
            for (let i = 0; i < list.length; i++) {
                if (list[i].userId === signOutConfirm.targetUserId)
                    return list[i].displayName || ""
            }
            return ""
        }
        parent: Overlay.overlay
        anchors.centerIn: parent
        width: Math.max(AppTheme.scaled(240), Math.min(AppTheme.scaled(420), parent ? parent.width - 32 : AppTheme.scaled(420)))
        modal: true
        Overlay.modal: Rectangle { color: AppTheme.modalScrim }
        title: qsTr("Sign out?")
        standardButtons: Dialog.NoButton
        focus: true
        closePolicy: Popup.CloseOnEscape

        function assessKeys(answered, bs, us, done, total, onServer, recovery, devices) {
            if (!app.backup || !app.cryptoHealth || !app.cryptoHealth.cryptoSupported)
                return { level: "ok", warns: false, pendingKeys: 0,
                         totalKeys: 0, otherVerifiedDevices: 0 }
            return app.backup.signOutKeyRisk(recovery, onServer, devices)
        }
        readonly property var keyRisk: assessKeys(
            app.backup ? app.backup.progressAnswered : false,
            app.backup ? app.backup.backupState : "",
            app.backup ? app.backup.uploadState : "",
            app.backup ? app.backup.backedUp : 0,
            app.backup ? app.backup.total : 0,
            app.cryptoHealth ? app.cryptoHealth.keyBackupAvailable : 0,
            app.cryptoHealth ? app.cryptoHealth.recoveryState : "",
            app.sessionDevices)
        onAboutToShow: {
            if (app.backup) app.backup.requestProgress()
            app.refreshSessionDevices()
        }

        background: Rectangle {
            color: AppTheme.stormPanel
            border.color: AppTheme.stormBorderStrong
            radius: AppTheme.radiusLg
        }

        header: Label {
            text: signOutConfirm.title
            color: AppTheme.stormText
            font.family: AppTheme.menuFont
            font.pixelSize: AppTheme.textTitle
            font.weight: AppTheme.weightBold
            elide: Label.ElideRight
            leftPadding: AppTheme.spacing16
            rightPadding: AppTheme.spacing16
            topPadding: AppTheme.spacing16
            bottomPadding: AppTheme.spacing8
        }

        contentItem: ColumnLayout {
            spacing: AppTheme.spacing12
            Label {
                objectName: "signOutAccountName"
                visible: signOutConfirm.targetUserId.length > 0
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                textFormat: Text.PlainText
                text: signOutConfirm.targetDisplayName.length > 0
                      && signOutConfirm.targetDisplayName !== signOutConfirm.targetUserId
                      ? signOutConfirm.targetDisplayName + "  ·  " + signOutConfirm.targetUserId
                      : signOutConfirm.targetUserId
                wrapMode: Text.WrapAtWordBoundaryOrAnywhere
                color: AppTheme.stormText
                font.family: AppTheme.menuFont
                font.weight: AppTheme.weightStrong
            }
            Label {
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                text: qsTr("You will be signed out of this session. "
                           + "Lightning's local data for this account is "
                           + "removed from this computer; your messages stay "
                           + "on the server, and encrypted history may need "
                           + "your recovery key after the next sign-in.")
                lineHeight: AppTheme.lineHeightBody
                lineHeightMode: Text.ProportionalHeight
                wrapMode: Text.WordWrap
                color: AppTheme.stormText
            }
            Label {
                objectName: "signOutUnsavedBackgrounds"
                readonly property int unsaved: app.backdrops
                                               ? app.backdrops.syncUnsaved : 0
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                visible: unsaved > 0
                textFormat: Text.PlainText
                text: qsTr("%n of your chat backgrounds is not saved on your "
                           + "homeserver yet. Signing out now deletes it from "
                           + "this device.", "", unsaved)
                lineHeight: AppTheme.lineHeightBody
                lineHeightMode: Text.ProportionalHeight
                wrapMode: Text.WordWrap
                color: AppTheme.stormDanger
            }
            Label {
                objectName: "signOutOwedRemovals"
                readonly property int owed: app.backdrops
                                            ? app.backdrops.syncOwedRemovals : 0
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                visible: owed > 0
                textFormat: Text.PlainText
                text: qsTr("%n chat background you removed is still on your "
                           + "homeserver and comes back when you sign in "
                           + "again.", "", owed)
                lineHeight: AppTheme.lineHeightBody
                lineHeightMode: Text.ProportionalHeight
                wrapMode: Text.WordWrap
                color: AppTheme.stormDanger
            }
            Label {
                objectName: "signOutKeyWarning"
                readonly property string level: signOutConfirm.keyRisk.level
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                visible: level !== "ok"
                textFormat: Text.PlainText
                text: {
                    const r = signOutConfirm.keyRisk
                    let t = ""
                    if (r.level === "checking")
                        return qsTr("Checking your key backup…")
                    if (r.level === "no_backup")
                        t = qsTr("Your room keys are not backed up. Encrypted "
                                 + "messages that only this session can read "
                                 + "cannot be read again once you sign out.")
                    else if (r.level === "no_recovery")
                        t = qsTr("You have no recovery key. Your keys are "
                                 + "backed up, but without a recovery key you "
                                 + "cannot unlock that backup after signing "
                                 + "in again.")
                    else if (r.level === "uploading")
                        t = qsTr("%n room key is not backed up yet. Signing "
                                 + "out now loses it for good.", "",
                                 r.pendingKeys)
                    else
                        t = qsTr("Lightning could not confirm that your room "
                                 + "keys are backed up.")
                    if (r.otherVerifiedDevices > 0)
                        t += " " + qsTr("%n other verified session keeps its "
                                        + "own keys, though not necessarily "
                                        + "every one this session holds.", "",
                                        r.otherVerifiedDevices)
                    else if (r.level === "no_backup" || r.level === "no_recovery")
                        t += " " + qsTr("You have no other verified session.")
                    return t
                }
                lineHeight: AppTheme.lineHeightBody
                lineHeightMode: Text.ProportionalHeight
                wrapMode: Text.WordWrap
                color: level === "checking" ? AppTheme.stormTextMuted
                                            : AppTheme.stormDanger
            }
            RowLayout {
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                Item { Layout.fillWidth: true }
                AppButton {
                    storm: true
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    Layout.maximumWidth: implicitWidth
                    text: qsTr("Cancel")
                    focus: true
                    onClicked: signOutConfirm.close()
                }
                AppButton {
                    objectName: "signOutSetUpRecovery"
                    storm: true
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    Layout.maximumWidth: implicitWidth
                    visible: signOutConfirm.keyRisk.level === "no_backup"
                             || signOutConfirm.keyRisk.level === "no_recovery"
                    text: qsTr("Set up recovery")
                    onClicked: {
                        signOutConfirm.close()
                        app.showSettingsSection("sessions")
                    }
                }
                AppButton {
                    objectName: "signOutConfirmButton"
                    storm: true
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    Layout.maximumWidth: implicitWidth
                    kind: "danger"
                    text: signOutConfirm.keyRisk.warns && signOutConfirm.keyRisk.level !== "checking"
                          ? qsTr("Sign out anyway") : qsTr("Sign out")
                    Accessible.name: qsTr("Confirm sign out")
                    onClicked: {
                        signOutConfirm.close()
                        app.auth.logout()
                    }
                }
            }
        }
    }
}
