import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

Rectangle {
    id: root

    signal closeRequested()
    signal jumpToEventRequested(string eventId)
    signal findLoadedRequested()

    property bool historyAvailable: true
    property bool roomEncrypted: false
    property bool serverAvailable: true
    property string preferredSource: ""
    readonly property string activeSource: app.messageSearch.source
    property bool filterEditing: false
    property var draftFrom: []
    property var draftMentions: []
    property var draftTypes: []
    property string draftAfter: ""
    property string draftBefore: ""
    property string draftPinned: "any"
    property string memberNeedle: ""
    property string memberSection: ""
    property string dateError: ""
    property bool savingView: false

    color: AppTheme.surface

    function cloneStrings(value) {
        var out = []
        if (!value) return out
        for (var i = 0; i < value.length; ++i)
            out.push(String(value[i]))
        return out
    }

    function beginFilters() {
        var applied = app.messageSearch.filters || ({})
        draftFrom = cloneStrings(applied.fromUserIds)
        draftMentions = cloneStrings(applied.mentionUserIds)
        draftTypes = cloneStrings(applied.contentTypes)
        draftAfter = applied.afterDate || ""
        draftBefore = applied.beforeDate || ""
        draftPinned = applied.pinnedMode || "any"
        memberNeedle = ""
        memberSection = ""
        dateError = ""
        filterEditing = true
    }

    function contains(values, value) {
        return values.indexOf(value) >= 0
    }

    function toggleValue(propertyName, value) {
        var values = cloneStrings(root[propertyName])
        var at = values.indexOf(value)
        if (at >= 0) values.splice(at, 1)
        else values.push(value)
        root[propertyName] = values
    }

    onVisibleChanged: if (visible) {
        filterEditing = false
        ensureRoster(); applySource(); focusQuery()
    }
    function focusQuery() {
        Qt.callLater(function () {
            if (root.visible && searchField.visible && searchField.enabled) {
                searchField.forceActiveFocus()
                searchField.selectAll()
            }
        })
    }
    Component.onCompleted: if (visible) { ensureRoster(); applySource() }

    function applySource() {
        var local = app.messageSearch.localAvailable
        var wanted = preferredSource !== "" ? preferredSource
                                            : (local ? "local" : "server")
        if (wanted === "server" && !serverAvailable && local)
            wanted = "local"
        if (wanted === "local" && !local)
            wanted = "server"
        if (app.messageSearch.source !== wanted)
            app.messageSearch.source = wanted
        if (local)
            app.messageSearch.refreshIndexStats()
    }

    function chooseSource(value) {
        preferredSource = value
        app.messageSearch.source = value
    }

    function ensureRoster() {
        if (!app.roomInfo || !app.currentRoomId)
            return
        if (app.roomInfo.roomId !== app.currentRoomId)
            app.roomInfo.roomId = app.currentRoomId
    }

    function filteredMembers() {
        var snapshot = app.roomInfo.members
        var rows = app.roomInfo.filterMembers(memberNeedle)
        var joined = []
        for (var i = 0; i < rows.length; ++i) {
            if (rows[i].membership === "joined") joined.push(rows[i])
        }
        return joined
    }

    function parseLocalDate(text) {
        var match = /^(\d{4})-(\d{2})-(\d{2})$/.exec(text)
        if (!match) return -1
        var year = Number(match[1])
        var month = Number(match[2])
        var day = Number(match[3])
        var date = new Date(year, month - 1, day)
        if (date.getFullYear() !== year || date.getMonth() !== month - 1
                || date.getDate() !== day) return -1
        return date.getTime()
    }

    function clearDraft() {
        draftFrom = []
        draftMentions = []
        draftTypes = []
        draftAfter = ""
        draftBefore = ""
        draftPinned = "any"
        dateError = ""
    }

    function applyFilters() {
        var afterMs = draftAfter.length > 0 ? parseLocalDate(draftAfter) : 0
        var beforeMs = draftBefore.length > 0 ? parseLocalDate(draftBefore) : 0
        if (afterMs < 0 || beforeMs < 0) {
            dateError = qsTr("Use dates in YYYY-MM-DD format.")
            return
        }
        if (afterMs > 0 && beforeMs > 0 && afterMs >= beforeMs) {
            dateError = qsTr("The before date must be later than the after date.")
            return
        }
        dateError = ""
        app.messageSearch.filters = {
            fromUserIds: cloneStrings(draftFrom),
            mentionUserIds: cloneStrings(draftMentions),
            contentTypes: cloneStrings(draftTypes),
            afterDate: draftAfter,
            beforeDate: draftBefore,
            afterMs: afterMs,
            beforeMs: beforeMs,
            pinnedMode: draftPinned,
            pinnedEventIds: app.pinned && app.pinned.roomId === app.currentRoomId
                            ? cloneStrings(app.pinned.ids) : []
        }
        filterEditing = false
        app.messageSearch.search()
    }

    function typeLabel(value) {
        if (value === "image") return qsTr("Image")
        if (value === "video") return qsTr("Video")
        if (value === "audio") return qsTr("Audio")
        if (value === "file") return qsTr("File")
        if (value === "link") return qsTr("Link")
        if (value === "sticker") return qsTr("Sticker")
        return value
    }

    function hasActiveFilters() {
        var value = app.messageSearch.filters || ({})
        return !!((value.fromUserIds && value.fromUserIds.length > 0)
            || (value.mentionUserIds && value.mentionUserIds.length > 0)
            || (value.contentTypes && value.contentTypes.length > 0)
            || (value.afterMs && Number(value.afterMs) > 0)
            || (value.beforeMs && Number(value.beforeMs) > 0)
            || (value.pinnedMode && value.pinnedMode !== "any"))
    }

    function filterUnsupported(name) {
        var source = activeSource
        return source === "local"
               && app.messageSearch.unsupportedFilters.indexOf(name) >= 0
    }

    function emptyText() {
        var st = app.messageSearch.state
        // A filtered server search that ran out of its page budget has not
        // looked at everything: never claim there is nothing.
        if (st === "no_results" && app.messageSearch.scanLimited)
            return qsTr("No matches in the searched range. Search further to look deeper.")
        if (st === "error")
            return qsTr("Search could not be completed.")
        if (st === "too_short")
            return qsTr("Type at least %1 characters.")
                .arg(app.messageSearch.minLocalChars)
        if (activeSource === "server")
            return qsTr("No matching messages. Try a less common word, or search the local index.")
        return qsTr("No matching messages")
    }

    function commitSavedView() {
        if (!root.savingView)
            return
        if (app.messageSearch.saveSearchView(savedViewNameField.text)) {
            savedViewNameField.text = ""
            root.savingView = false
        }
    }

    function searchServerForShortQuery() {
        app.messageSearch.source = "server"
    }

    function activateResult(index) {
        var row = app.messageSearch.rowAt(index)
        if (!row.eventId)
            return
        root.jumpToEventRequested(row.eventId)
    }

    function activateCurrent() {
        if (resultsList.currentIndex >= 0)
            root.activateResult(resultsList.currentIndex)
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 0

        PanelHeader {
            leadingInset: AppTheme.spacing12
            closeLabel: root.filterEditing ? qsTr("Cancel filters")
                                           : qsTr("Close search")
            onCloseClicked: root.filterEditing ? root.filterEditing = false
                                               : root.closeRequested()
            Label {
                text: root.filterEditing ? qsTr("Search filters")
                                         : qsTr("Search messages")
                color: AppTheme.textPrimary
                font.pixelSize: AppTheme.textTitle
                font.weight: AppTheme.weightBold
                elide: Label.ElideRight
                Layout.fillWidth: true
            }
            IconButton {
                objectName: "roomSearchSaveViewButton"
                visible: !root.filterEditing
                iconName: "bookmark"
                active: root.savingView
                Accessible.name: qsTr("Save this search")
                ToolTip.text: Accessible.name
                ToolTip.visible: hovered
                ToolTip.delay: 500
                onClicked: {
                    root.savingView = !root.savingView
                    if (root.savingView)
                        Qt.callLater(function () {
                            savedViewNameField.forceActiveFocus()
                        })
                }
            }
            IconButton {
                visible: !root.filterEditing
                iconName: "settings"
                active: root.hasActiveFilters()
                Accessible.name: qsTr("Search filters")
                ToolTip.text: Accessible.name
                ToolTip.visible: hovered
                ToolTip.delay: 500
                onClicked: root.beginFilters()
            }
        }

        Rectangle { Layout.fillWidth: true; implicitHeight: 1; color: AppTheme.border }

        ColumnLayout {
            visible: !root.filterEditing
            Layout.fillWidth: true
            Layout.fillHeight: true
            spacing: AppTheme.spacing8

            AppTextField {
                id: searchField
                objectName: "roomSearchField"
                Layout.fillWidth: true
                Layout.leftMargin: AppTheme.spacing12
                Layout.rightMargin: AppTheme.spacing12
                Layout.topMargin: AppTheme.spacing12
                searchIcon: true
                clearButton: true
                enabled: root.historyAvailable
                placeholderText: qsTr("Search room history…")
                text: app.messageSearch.query
                onTextChanged: app.messageSearch.query = text
                onAccepted: app.messageSearch.search()
                Keys.onDownPressed: (event) => {
                    if (resultsList.count > 0) {
                        resultsList.currentIndex = Math.max(
                            0, resultsList.currentIndex)
                        resultsList.forceActiveFocus(Qt.TabFocusReason)
                        event.accepted = true
                    }
                }
            }

            RowLayout {
                objectName: "roomSearchSaveViewRow"
                visible: root.savingView
                Layout.fillWidth: true
                Layout.leftMargin: AppTheme.spacing12
                Layout.rightMargin: AppTheme.spacing12
                spacing: AppTheme.spacing8
                AppTextField {
                    id: savedViewNameField
                    objectName: "roomSearchSavedViewName"
                    Layout.fillWidth: true
                    placeholderText: qsTr("Name this search")
                    onAccepted: root.commitSavedView()
                    Keys.onEscapePressed: root.savingView = false
                }
                AppButton {
                    objectName: "roomSearchSaveViewConfirm"
                    text: qsTr("Save")
                    enabled: savedViewNameField.text.trim().length > 0
                    onClicked: root.commitSavedView()
                }
                AppButton {
                    text: qsTr("Cancel")
                    onClicked: root.savingView = false
                }
            }
            Label {
                objectName: "roomSearchSavedViewError"
                Layout.fillWidth: true
                Layout.leftMargin: AppTheme.spacing12
                Layout.rightMargin: AppTheme.spacing12
                visible: text.length > 0
                text: app.messageSearch.savedViewsError
                color: AppTheme.danger
                font.pixelSize: AppTheme.textMeta
                wrapMode: Text.Wrap
            }

            Rectangle {
                visible: !root.historyAvailable
                Layout.fillWidth: true
                Layout.leftMargin: AppTheme.spacing12
                Layout.rightMargin: AppTheme.spacing12
                implicitHeight: unavailableCol.implicitHeight + AppTheme.spacing12 * 2
                radius: AppTheme.radiusMd
                color: AppTheme.card
                border.width: 1
                border.color: AppTheme.border
                ColumnLayout {
                    id: unavailableCol
                    anchors.fill: parent
                    anchors.margins: AppTheme.spacing12
                    spacing: AppTheme.spacing8
                    Label {
                        Layout.fillWidth: true
                        text: qsTr("The server cannot search end-to-end encrypted room history. You can still find text in messages currently loaded on this device.")
                        color: AppTheme.textSecondary
                        font.pixelSize: AppTheme.textBody
                        lineHeight: AppTheme.lineHeightBody
                        lineHeightMode: Text.ProportionalHeight
                        wrapMode: Text.Wrap
                    }
                    AppButton {
                        text: qsTr("Find in loaded messages")
                        onClicked: root.findLoadedRequested()
                    }
                }
            }

            SegmentedControl {
                objectName: "roomSearchSourceToggle"
                dense: true
                Layout.fillWidth: false
                Layout.leftMargin: AppTheme.spacing12
                visible: root.historyAvailable
                         && app.messageSearch.localAvailable
                         && root.serverAvailable
                model: [
                    { label: qsTr("Indexed"), value: "local",
                      tip: qsTr("Lightning's own index. Works in encrypted "
                                + "rooms.") },
                    { label: qsTr("Server"), value: "server",
                      tip: qsTr("Your homeserver's search. Covers history "
                                + "this device has never seen, and cannot "
                                + "read encrypted rooms.") }
                ]
                current: app.messageSearch.source
                onActivated: (value) => root.chooseSource(value)
            }

            Label {
                objectName: "roomSearchHint"
                visible: root.historyAvailable
                Layout.fillWidth: true
                Layout.leftMargin: AppTheme.spacing12
                Layout.rightMargin: AppTheme.spacing12
                text: root.activeSource === "local"
                      ? qsTr("Searching Lightning's own index. Works in encrypted rooms.")
                      : qsTr("Searching your homeserver. It cannot read encrypted rooms and ignores very common words. Additional filters are applied to a bounded result window.")
                color: AppTheme.textMuted
                font.pixelSize: AppTheme.textMeta
                lineHeight: AppTheme.lineHeightBody
                lineHeightMode: Text.ProportionalHeight
                wrapMode: Text.Wrap
            }

            Label {
                objectName: "roomSearchIgnoredFiltersHint"
                visible: root.historyAvailable
                         && root.activeSource === "local"
                         && app.messageSearch.ignoredFilters.length > 0
                Layout.fillWidth: true
                Layout.leftMargin: AppTheme.spacing12
                Layout.rightMargin: AppTheme.spacing12
                text: qsTr("The Sticker and mention filters are not applied to indexed search. Switch to Server to use them.")
                color: AppTheme.warning
                font.pixelSize: AppTheme.textMeta
                lineHeight: AppTheme.lineHeightBody
                lineHeightMode: Text.ProportionalHeight
                wrapMode: Text.Wrap
            }

            RoomSearchCoverage {
                objectName: "roomSearchCoverageRow"
                visible: root.historyAvailable && root.activeSource === "local"
                Layout.fillWidth: true
                Layout.leftMargin: AppTheme.spacing12
                Layout.rightMargin: AppTheme.spacing12
                labelName: "roomSearchCoverage"
                actionName: "roomSearchIndexRoomButton"
            }

            Item {
                visible: !root.historyAvailable
                Layout.fillWidth: true
                Layout.fillHeight: true
            }

            ListView {
                id: resultsList
                objectName: "roomSearchResultsList"
                visible: root.historyAvailable
                Layout.fillWidth: true
                Layout.fillHeight: true
                Layout.leftMargin: AppTheme.spacing8
                Layout.rightMargin: AppTheme.spacing8
                clip: true
                spacing: AppTheme.spacing4
                model: app.messageSearch
                keyNavigationEnabled: true
                activeFocusOnTab: true
                currentIndex: 0
                highlightMoveDuration: 0
                Keys.onReturnPressed: root.activateCurrent()
                Keys.onEnterPressed: root.activateCurrent()
                Keys.onPressed: (event) => {
                    if (resultsList.count === 0)
                        return
                    var page = Math.max(1, Math.floor(
                        resultsList.height / 56))
                    if (event.key === Qt.Key_PageDown)
                        resultsList.currentIndex = Math.min(
                            resultsList.count - 1, resultsList.currentIndex + page)
                    else if (event.key === Qt.Key_PageUp)
                        resultsList.currentIndex = Math.max(
                            0, resultsList.currentIndex - page)
                    else if (event.key === Qt.Key_Home)
                        resultsList.currentIndex = 0
                    else if (event.key === Qt.Key_End)
                        resultsList.currentIndex = resultsList.count - 1
                    else
                        return
                    event.accepted = true
                }
                ScrollBar.vertical: AppScrollBar { policy: ScrollBar.AsNeeded }
                onAtYEndChanged: {
                    if (atYEnd && app.messageSearch.canLoadMore)
                        app.messageSearch.loadMore()
                }
                delegate: ItemDelegate {
                    id: resultDelegate
                    required property int index
                    required property string sender
                    required property string senderDisplayName
                    required property string senderAvatarUrl
                    required property var timestampMs
                    required property string body
                    required property string filename
                    width: resultsList.width
                    implicitHeight: resultRow.implicitHeight + AppTheme.spacing8 * 2
                    hoverEnabled: true
                    readonly property bool keyFocused:
                        resultsList.activeFocus && ListView.isCurrentItem
                    onClicked: {
                        resultsList.currentIndex = index
                        resultsList.forceActiveFocus(Qt.MouseFocusReason)
                        root.activateResult(index)
                    }
                    Accessible.name: qsTr("Open message from %1")
                        .arg(senderDisplayName || sender)
                    background: Rectangle {
                        radius: AppTheme.radiusMd
                        color: resultDelegate.hovered || resultDelegate.highlighted
                               || resultDelegate.keyFocused
                               ? AppTheme.hover : "transparent"
                        border.width: resultDelegate.keyFocused ? 2 : 0
                        border.color: AppTheme.bolt
                    }
                    contentItem: RowLayout {
                        id: resultRow
                        spacing: AppTheme.spacing8
                        Avatar {
                            size: 30
                            Layout.alignment: Qt.AlignTop
                            mxc: resultDelegate.senderAvatarUrl
                            name: resultDelegate.senderDisplayName
                                  || resultDelegate.sender
                            colorKey: resultDelegate.sender
                        }
                        ColumnLayout {
                            Layout.fillWidth: true
                            spacing: 2
                            RowLayout {
                                Layout.fillWidth: true
                                Label {
                                    // Untrusted text: never markup.
                                    textFormat: Text.PlainText
                                    text: resultDelegate.senderDisplayName
                                          || resultDelegate.sender
                                    color: AppTheme.userColor(resultDelegate.sender)
                                    font.pixelSize: AppTheme.textMeta
                                    font.weight: AppTheme.weightStrong
                                    elide: Label.ElideRight
                                    Layout.fillWidth: true
                                }
                                Label {
                                    text: new Date(Number(resultDelegate.timestampMs))
                                              .toLocaleDateString(Qt.locale(AppLocale.name), Locale.ShortFormat)
                                    textFormat: Text.PlainText
                                    color: AppTheme.textMuted
                                    font.pixelSize: AppTheme.textMeta
                                }
                            }
                            Label {
                                textFormat: Text.PlainText
                                Layout.fillWidth: true
                                text: resultDelegate.body
                                color: AppTheme.textSecondary
                                font.pixelSize: AppTheme.textMeta
                                lineHeight: AppTheme.lineHeightBody
                                lineHeightMode: Text.ProportionalHeight
                                wrapMode: Text.Wrap
                                maximumLineCount: 3
                                elide: Label.ElideRight
                            }
                            Label {
                                objectName: "roomSearchResultFilename"
                                visible: resultDelegate.filename.length > 0
                                textFormat: Text.PlainText
                                Layout.fillWidth: true
                                text: resultDelegate.filename
                                color: AppTheme.textMuted
                                font.pixelSize: AppTheme.textMeta
                                elide: Label.ElideMiddle
                            }
                        }
                    }
                    MouseArea {
                        anchors.fill: parent
                        acceptedButtons: Qt.RightButton
                        onClicked: resultMenu.popup()
                    }
                    AppMenu {
                        id: resultMenu
                        objectName: "roomSearchResultMenu"
                        AppMenuItem {
                            objectName: "roomSearchResultViewInChat"
                            text: qsTr("View in chat")
                            onTriggered: root.activateResult(resultDelegate.index)
                        }
                    }
                }

                footer: Item {
                    width: resultsList.width
                    height: footerCol.implicitHeight + AppTheme.spacing12 * 2
                    ColumnLayout {
                        id: footerCol
                        anchors.centerIn: parent
                        spacing: AppTheme.spacing8
                        AppBusyIndicator {
                            visible: app.messageSearch.state === "loading"
                                     || app.messageSearch.state === "loading_more"
                            running: visible
                            size: 24
                            Layout.alignment: Qt.AlignHCenter
                        }
                        Label {
                            visible: (app.messageSearch.state === "no_results"
                                      && !indexEmptyState.visible)
                                     || app.messageSearch.state === "error"
                                     || app.messageSearch.state === "too_short"
                            objectName: "roomSearchEmptyLabel"
                            Layout.fillWidth: true
                            Layout.maximumWidth: resultsList.width
                                                 - AppTheme.spacing12 * 2
                            wrapMode: Text.Wrap
                            horizontalAlignment: Text.AlignHCenter
                            text: root.emptyText()
                            color: AppTheme.textMuted
                            font.pixelSize: AppTheme.textBody
                        }
                        RowLayout {
                            objectName: "roomSearchTooShortActions"
                            visible: app.messageSearch.state === "too_short"
                            Layout.alignment: Qt.AlignHCenter
                            spacing: AppTheme.spacing8
                            AppButton {
                                objectName: "roomSearchShortServerButton"
                                visible: app.messageSearch.source === "local"
                                         && app.messageSearch.serverAvailable
                                text: qsTr("Search the server for this text")
                                onClicked: root.searchServerForShortQuery()
                            }
                            AppButton {
                                objectName: "roomSearchShortLoadedButton"
                                text: qsTr("Find in loaded messages")
                                onClicked: root.findLoadedRequested()
                            }
                        }
                        SearchIndexEmptyState {
                            id: indexEmptyState
                            offerIndexing: root.roomEncrypted
                            visible: root.activeSource === "local"
                                     && app.messageSearch.state === "no_results"
                            Layout.fillWidth: true
                            Layout.maximumWidth: resultsList.width
                                                 - AppTheme.spacing12 * 2
                        }
                        AppButton {
                            visible: app.messageSearch.canLoadMore
                                     && app.messageSearch.state !== "loading_more"
                            text: app.messageSearch.scanLimited
                                  ? qsTr("Search further") : qsTr("Load more")
                            onClicked: app.messageSearch.loadMore()
                        }
                    }
                }
            }
        }

        ScrollView {
            id: criteriaScroll
            visible: root.filterEditing
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            topPadding: AppTheme.spacing12
            ScrollBar.vertical: AppScrollBar { policy: ScrollBar.AsNeeded }
            contentWidth: availableWidth

            ColumnLayout {
                width: criteriaScroll.availableWidth
                spacing: AppTheme.spacing16

                SearchMemberSection {
                    Layout.fillWidth: true
                    title: qsTr("From")
                    description: qsTr("Sent by any selected user")
                    sectionKey: "from"
                    selectedValues: root.draftFrom
                    expanded: root.memberSection === sectionKey
                    needle: expanded ? root.memberNeedle : ""
                    members: expanded ? root.filteredMembers() : []
                    onToggleExpanded: {
                        root.memberSection = expanded ? "" : sectionKey
                        root.memberNeedle = ""
                        if (root.memberSection !== "")
                            root.ensureRoster()
                    }
                    onNeedleChangedByUser: (value) => root.memberNeedle = value
                    onUserToggled: (userId) => root.toggleValue("draftFrom", userId)
                }

                SearchMemberSection {
                    Layout.fillWidth: true
                    title: qsTr("Mentions")
                    description: qsTr("Mentions any selected user")
                    sectionKey: "mentions"
                    enabled: !root.filterUnsupported("mentions")
                    opacity: enabled ? 1 : 0.45
                    selectedValues: root.draftMentions
                    expanded: root.memberSection === sectionKey
                    needle: expanded ? root.memberNeedle : ""
                    members: expanded ? root.filteredMembers() : []
                    onToggleExpanded: {
                        root.memberSection = expanded ? "" : sectionKey
                        root.memberNeedle = ""
                        if (root.memberSection !== "")
                            root.ensureRoster()
                    }
                    onNeedleChangedByUser: (value) => root.memberNeedle = value
                    onUserToggled: (userId) => root.toggleValue("draftMentions", userId)
                }

                ColumnLayout {
                    Layout.fillWidth: true
                    Layout.leftMargin: AppTheme.spacing12
                    Layout.rightMargin: AppTheme.spacing12
                    spacing: AppTheme.spacing6
                    Label { text: qsTr("Date"); color: AppTheme.textPrimary; font.weight: AppTheme.weightBold }
                    Label { text: qsTr("Use local dates in YYYY-MM-DD format"); color: AppTheme.textMuted; font.pixelSize: AppTheme.textMeta; wrapMode: Text.Wrap; Layout.fillWidth: true }
                    AppTextField {
                        Layout.fillWidth: true
                        placeholderText: qsTr("On or after, YYYY-MM-DD")
                        text: root.draftAfter
                        inputMethodHints: Qt.ImhDate
                        onTextChanged: root.draftAfter = text
                    }
                    AppTextField {
                        Layout.fillWidth: true
                        placeholderText: qsTr("Before, YYYY-MM-DD")
                        text: root.draftBefore
                        inputMethodHints: Qt.ImhDate
                        onTextChanged: root.draftBefore = text
                    }
                    Label {
                        visible: root.dateError.length > 0
                        Layout.fillWidth: true
                        text: root.dateError
                        color: AppTheme.danger
                        font.pixelSize: AppTheme.textMeta
                        lineHeight: AppTheme.lineHeightBody
                        lineHeightMode: Text.ProportionalHeight
                        wrapMode: Text.Wrap
                    }
                }

                ColumnLayout {
                    Layout.fillWidth: true
                    Layout.leftMargin: AppTheme.spacing12
                    Layout.rightMargin: AppTheme.spacing12
                    spacing: AppTheme.spacing6
                    Label { text: qsTr("Has"); color: AppTheme.textPrimary; font.weight: AppTheme.weightBold }
                    Label { text: qsTr("Contains any selected content type"); color: AppTheme.textMuted; font.pixelSize: AppTheme.textMeta; wrapMode: Text.Wrap; Layout.fillWidth: true }
                    Label {
                        objectName: "searchUnsupportedFiltersHint"
                        visible: root.filterUnsupported("sticker")
                        Layout.fillWidth: true
                        text: qsTr("Sticker and Mentions need Server search; the local index does not store them.")
                        color: AppTheme.textMuted
                        font.pixelSize: AppTheme.textMeta
                        wrapMode: Text.Wrap
                    }
                    Flow {
                        Layout.fillWidth: true
                        spacing: AppTheme.spacing6
                        Repeater {
                            model: ["image", "video", "audio", "file", "link", "sticker"]
                            CheckBox {
                                required property string modelData
                                palette.windowText: AppTheme.textPrimary
                                text: root.typeLabel(modelData)
                                enabled: !root.filterUnsupported(modelData)
                                checked: root.contains(root.draftTypes, modelData)
                                onClicked: root.toggleValue("draftTypes", modelData)
                            }
                        }
                    }
                }

                ColumnLayout {
                    Layout.fillWidth: true
                    Layout.leftMargin: AppTheme.spacing12
                    Layout.rightMargin: AppTheme.spacing12
                    Layout.bottomMargin: AppTheme.spacing12
                    spacing: AppTheme.spacing6
                    Label { text: qsTr("Pinned"); color: AppTheme.textPrimary; font.weight: AppTheme.weightBold }
                    Label { text: qsTr("Whether the message is pinned"); color: AppTheme.textMuted; font.pixelSize: AppTheme.textMeta; wrapMode: Text.Wrap; Layout.fillWidth: true }
                    AppComboBox {
                        Layout.fillWidth: true
                        model: [qsTr("Any"), qsTr("Pinned"), qsTr("Not pinned")]
                        currentIndex: root.draftPinned === "pinned" ? 1
                                      : root.draftPinned === "not_pinned" ? 2 : 0
                        onActivated: (index) => {
                            root.draftPinned = index === 1 ? "pinned"
                                               : index === 2 ? "not_pinned" : "any"
                        }
                    }
                }
            }
        }

        Rectangle {
            visible: root.filterEditing
            Layout.fillWidth: true
            implicitHeight: 1
            color: AppTheme.border
        }
        GridLayout {
            visible: root.filterEditing
            Layout.fillWidth: true
            Layout.margins: AppTheme.spacing12
            columnSpacing: AppTheme.spacing8
            rowSpacing: AppTheme.spacing8
            // Against the panel, not this grid: two columns would widen the grid
            // (and every row above it) to fit themselves.
            columns: clearFiltersButton.implicitWidth + columnSpacing
                     + confirmFilters.implicitWidth
                     <= root.width - 2 * AppTheme.spacing12 ? 2 : 1
            AppButton {
                id: clearFiltersButton
                text: qsTr("Clear filters")
                onClicked: root.clearDraft()
            }
            RowLayout {
                id: confirmFilters
                Layout.fillWidth: true
                spacing: AppTheme.spacing8
                Item { Layout.fillWidth: true }
                AppButton {
                    text: qsTr("Cancel")
                    onClicked: root.filterEditing = false
                }
                AppButton {
                    text: qsTr("Apply filters")
                    kind: "primary"
                    enabled: root.historyAvailable
                    onClicked: root.applyFilters()
                }
            }
        }
    }
}
