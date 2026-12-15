import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

// Guided report: one dialog, C++ owns the draft. Nothing is sent before the
// review step's Send.
Dialog {
    id: root
    objectName: "reportDialog"
    property bool lockPreserveDraft: false
    property bool lockHidden: false
    readonly property bool lockRequestActive: active
    modal: true
    Overlay.modal: Rectangle { color: AppTheme.modalScrim }
    focus: true
    standardButtons: Dialog.NoButton
    closePolicy: root.dirty ? Popup.NoAutoClose
                            : (root.state === "sending" ? Popup.NoAutoClose
                                                        : Popup.CloseOnEscape)
    width: Math.min(520, parent ? parent.width - AppTheme.spacing24 * 2 : 520)
    height: Math.min(620, parent ? parent.height - AppTheme.spacing24 * 2 : 620)
    anchors.centerIn: parent
    padding: AppTheme.spacing16

    readonly property var draft: app.moderation.reportDraft
    readonly property bool active: !!draft && (draft.kind || "").length > 0
    readonly property string state: active ? draft.state : ""
    readonly property string kind: active ? draft.kind : ""
    readonly property bool messageKind: kind === "message"
    readonly property var evidence: active ? draft.evidence : []
    readonly property var requestRows: {
        if (!active || !draft.request || draft.request.length === 0)
            return []
        return draft.request.slice(0, draft.request.length - 1)
    }
    readonly property string reasonLabel: {
        if (!active || !draft.request || draft.request.length === 0)
            return ""
        return draft.request[draft.request.length - 1].label || ""
    }
    readonly property string currentReasonText: {
        if (!active || !draft.request || draft.request.length === 0)
            return ""
        return draft.request[draft.request.length - 1].value || ""
    }
    readonly property bool dirty: {
        if (!active)
            return false
        if ((draft.category || "").length > 0)
            return true
        if ((draft.note || "").length > 0)
            return true
        if (draft.includeText === true)
            return true
        const rows = evidence
        for (var i = 0; i < rows.length; ++i) {
            if (rows[i].included === true && rows[i].eventId !== draft.eventId)
                return true
        }
        return false
    }
    property int step: 0
    property bool closeAccepted: false
    property bool closedWhileSending: false
    property bool sendAttempted: false

    readonly property var categories: [
        { id: "spam", label: qsTr("Spam"),
          help: qsTr("Bulk messages, advertising or scams.") },
        { id: "harassment", label: qsTr("Harassment"),
          help: qsTr("Abuse, threats or targeted unwanted contact.") },
        { id: "illegal", label: qsTr("Illegal content"),
          help: qsTr("Content that breaks the law.") },
        { id: "impersonation", label: qsTr("Impersonation"),
          help: qsTr("Pretending to be someone else.") },
        { id: "other", label: qsTr("Other"),
          help: qsTr("Anything else the server's administrators should see.") }
    ]

    function reasonText(kind) {
        return reasonTextFor(kind)
    }

    function reasonTextFor(reason) {
        if (reason === "removed")
            return qsTr("removed")
        if (reason === "not_decrypted")
            return qsTr("not decrypted")
        if (reason === "not_sent")
            return qsTr("not sent yet")
        if (reason === "state")
            return qsTr("not a message")
        return ""
    }

    function kindText() {
        if (kind === "room")
            return qsTr("Room report")
        if (kind === "user")
            return qsTr("User report")
        return qsTr("Message report")
    }

    function targetText() {
        if (!active)
            return ""
        if (kind === "room")
            return qsTr("Room %1").arg(draft.target || draft.roomId)
        if (kind === "user")
            return qsTr("User %1").arg(draft.target || draft.userId)
        return qsTr("Message from %1").arg(draft.target || draft.targetId)
    }

    function toggleEvidence(eventId, on) {
        var ids = []
        for (var i = 0; i < root.evidence.length; ++i) {
            var item = root.evidence[i]
            if (item.eventId === eventId)
                continue
            if (item.included)
                ids.push(item.eventId)
        }
        if (on)
            ids.push(eventId)
        app.moderation.setEvidence(ids)
    }

    function nextStep() {
        if (step === 0)
            step = messageKind ? 1 : 3
        else if (step < 4)
            ++step
    }

    function prevStep() {
        if (step === 4)
            step = 3
        else if (step === 3)
            step = messageKind ? 2 : 0
        else if (step > 0)
            --step
    }

    function requestClose() {
        if (!active)
            return
        if (state === "sending")
            return
        if (state === "sent" || state === "uncertain") {
            closeAccepted = true
            app.moderation.cancelReport()
            return
        }
        if (dirty) {
            discardDialog.open()
            return
        }
        closeAccepted = true
        app.moderation.cancelReport()
    }

    onActiveChanged: {
        if (active) {
            closeAccepted = false
            closedWhileSending = false
            sendAttempted = false
            ignoreCheck.checked = false
            step = 0
            if (!opened && !app.appLock.locked)
                open()
        } else {
            closeAccepted = true
            discardDialog.close()
            noteField.text = ""
            if (visible)
                close()
        }
    }
    onKindChanged: step = 0
    onStateChanged: if (state === "sent") ignoreCheck.checked = false
    onClosed: {
        if (root.lockHidden || app.appLock.locked)
            return
        if (root.state === "sending") {
            Qt.callLater(function() {
                if (root.active && !root.opened && !app.appLock.locked)
                    root.open()
            })
            return
        }
        if (root.state === "sent" || root.state === "uncertain") {
            closeAccepted = false
            app.moderation.cancelReport()
            return
        }
        if (active && !closeAccepted) {
            if (dirty)
                discardDialog.open()
            else
                app.moderation.cancelReport()
            return
        }
        closeAccepted = false
    }
    onStepChanged: {
        if (step === 3)
            noteField.text = draft.note
    }
    Connections {
        target: app.moderation
        function onReportPromptChanged() {
            if (root.active && !root.opened && !app.appLock.locked
                && (root.state === "editing" || root.state === "failed"))
                root.open()
        }
    }

    background: Rectangle {
        radius: AppTheme.radiusLg
        color: AppTheme.stormPanel
        border.color: AppTheme.stormBorder
        border.width: 1
    }

    contentItem: ColumnLayout {
        spacing: AppTheme.spacing12
        Keys.onEscapePressed: root.requestClose()

        Label {
            objectName: "reportStepTitle"
            Layout.fillWidth: true
            text: {
                if (root.state === "sending")
                    return qsTr("Sending report…")
                if (root.state === "sent")
                    return qsTr("Report sent")
                if (root.step === 0)
                    return qsTr("What are you reporting?")
                if (root.step === 1)
                    return qsTr("Evidence")
                if (root.step === 2)
                    return qsTr("Message text")
                if (root.step === 3)
                    return qsTr("Note")
                return qsTr("Review")
            }
            color: AppTheme.stormText
            font.family: AppTheme.menuFont
            font.pixelSize: AppTheme.textTitle
            font.weight: AppTheme.weightBold
            wrapMode: Text.Wrap
            Accessible.name: text
        }

        Label {
            Layout.fillWidth: true
            visible: root.active && root.step === 0
            text: qsTr("Reports go to the administrators of %1. They are "
                       + "not sent to the reported person or to room "
                       + "moderators.").arg(root.active ? root.draft.recipient : "")
            color: AppTheme.stormTextSecondary
            font.pixelSize: AppTheme.textBody
            lineHeight: AppTheme.lineHeightBody
            lineHeightMode: Text.ProportionalHeight
            wrapMode: Text.Wrap
            textFormat: Text.PlainText
        }

        Label {
            Layout.fillWidth: true
            visible: root.active && root.state !== "sent" && root.state !== "sending"
            objectName: "reportTarget"
            text: root.targetText()
            color: AppTheme.stormText
            font.pixelSize: AppTheme.textBody
            wrapMode: Text.NoWrap
            maximumLineCount: 1
            elide: Text.ElideRight
            textFormat: Text.PlainText
        }

        Label {
            objectName: "reportTargetDetail"
            Layout.fillWidth: true
            visible: root.active && root.state !== "sent" && root.state !== "sending"
                     && (root.draft.targetPreview || "").length > 0
            text: root.active ? root.draft.targetPreview : ""
            color: AppTheme.stormTextSecondary
            font.pixelSize: AppTheme.textMeta
            wrapMode: Text.NoWrap
            maximumLineCount: 1
            elide: Text.ElideRight
            textFormat: Text.PlainText
        }

        ScrollView {
            id: bodyScroll
            objectName: "reportBodyScroll"
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.minimumHeight: 40
            clip: true
            ScrollBar.vertical: AppScrollBar { policy: ScrollBar.AsNeeded }

            ColumnLayout {
                width: bodyScroll.availableWidth
                spacing: AppTheme.spacing12

        ColumnLayout {
            Layout.fillWidth: true
            visible: root.state === "editing" || root.state === "failed"

            ColumnLayout {
                Layout.fillWidth: true
                visible: root.step === 0
                spacing: AppTheme.spacing8
                Repeater {
                    id: categoryList
                    objectName: "reportCategoryList"
                    model: root.categories
                    delegate: ColumnLayout {
                        required property var modelData
                        Layout.fillWidth: true
                        spacing: 0
                        RadioButton {
                            Layout.fillWidth: true
                            text: modelData.label
                            checked: root.active && root.draft.category === modelData.id
                            font.pixelSize: AppTheme.textBody
                            palette.windowText: AppTheme.stormText
                            Accessible.name: modelData.label
                            Accessible.description: modelData.help
                            onClicked: {
                                app.moderation.setCategory(modelData.id)
                                forceActiveFocus()
                            }
                        }
                        Label {
                            Layout.leftMargin: AppTheme.spacing24
                            Layout.fillWidth: true
                            text: modelData.help
                            color: AppTheme.stormTextSecondary
                            font.pixelSize: AppTheme.textMeta
                            wrapMode: Text.Wrap
                            textFormat: Text.PlainText
                        }
                    }
                }
            }

            ColumnLayout {
                Layout.fillWidth: true
                visible: root.step === 1 && root.messageKind
                spacing: AppTheme.spacing8
                Label {
                    Layout.fillWidth: true
                    text: qsTr("The reported message is always included. You "
                               + "may add up to four messages already loaded "
                               + "around it.")
                    color: AppTheme.stormTextSecondary
                    font.pixelSize: AppTheme.textBody
                    wrapMode: Text.Wrap
                    textFormat: Text.PlainText
                }
                Flickable {
                    id: evidenceScroll
                    objectName: "reportEvidenceScroll"
                    Layout.fillWidth: true
                    Layout.preferredHeight: Math.min(
                        evidenceColumn.implicitHeight,
                        Math.max(120, (root.parent ? root.parent.height : 600)
                                      * 0.35))
                    clip: true
                    contentWidth: width
                    contentHeight: evidenceColumn.implicitHeight
                    boundsBehavior: Flickable.StopAtBounds
                    ScrollBar.vertical: ScrollBar {
                        policy: evidenceScroll.contentHeight
                                    > evidenceScroll.height + 1
                                ? ScrollBar.AlwaysOn : ScrollBar.AlwaysOff
                    }
                    ColumnLayout {
                        id: evidenceColumn
                        width: evidenceScroll.width
                        spacing: AppTheme.spacing8
                        Repeater {
                            id: evidenceList
                            objectName: "reportEvidenceList"
                            model: root.evidence
                            delegate: RowLayout {
                                id: evidenceRow
                                required property var modelData
                                Layout.fillWidth: true
                                spacing: AppTheme.spacing8
                                readonly property string labelText: modelData.preview
                                    + (modelData.includable === true
                                       ? ""
                                       : " — " + root.reasonTextFor(
                                             modelData.reason))
                                SettingsCheckBox {
                                    Layout.alignment: Qt.AlignTop
                                    text: ""
                                    checked: evidenceRow.modelData.included === true
                                    enabled: evidenceRow.modelData.includable === true
                                    Accessible.name: evidenceRow.labelText
                                    Accessible.description:
                                        evidenceRow.modelData.includable === true
                                        ? "" : root.reasonTextFor(
                                                  evidenceRow.modelData.reason)
                                    onClicked: root.toggleEvidence(
                                                   evidenceRow.modelData.eventId,
                                                   checked)
                                }
                                Label {
                                    objectName: "reportEvidencePreview"
                                    Layout.fillWidth: true
                                    Layout.alignment: Qt.AlignVCenter
                                    text: evidenceRow.labelText
                                    textFormat: Text.PlainText
                                    wrapMode: Text.Wrap
                                    color: evidenceRow.modelData.includable === true
                                           ? AppTheme.stormText
                                           : AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    Accessible.name: text
                                }
                            }
                        }
                    }
                }
            }

            ColumnLayout {
                Layout.fillWidth: true
                visible: root.step === 2 && root.messageKind
                spacing: AppTheme.spacing8
                SettingsCheckBox {
                    id: includeTextCheck
                    objectName: "reportIncludeText"
                    Layout.fillWidth: true
                    text: qsTr("Include the text of the selected messages")
                    checked: root.active && root.draft.includeText === true
                    Accessible.name: text
                    onClicked: app.moderation.setIncludeText(checked)
                }
                Label {
                    objectName: "reportEncryptedWarning"
                    Layout.fillWidth: true
                    visible: root.active && root.draft.encrypted === true
                    text: qsTr("Your server's administrators will be able to "
                               + "read this text.")
                    color: AppTheme.stormTextSecondary
                    font.pixelSize: AppTheme.textBody
                    wrapMode: Text.Wrap
                    textFormat: Text.PlainText
                }
            }

            ColumnLayout {
                Layout.fillWidth: true
                visible: root.step === 3
                spacing: AppTheme.spacing8
                TextArea {
                    id: noteField
                    objectName: "reportNoteField"
                    Layout.fillWidth: true
                    Layout.preferredHeight: 120
                    font.pixelSize: AppTheme.textBody
                    color: AppTheme.stormFieldText
                    placeholderText: qsTr("Optional note (up to 1000 characters)")
                    placeholderTextColor: AppTheme.placeholderInk
                    wrapMode: TextArea.Wrap
                    background: Rectangle {
                        radius: AppTheme.radiusMd
                        color: AppTheme.stormInset
                        border.width: noteField.activeFocus ? 2 : 1
                        border.color: noteField.activeFocus ? AppTheme.bolt
                                                            : AppTheme.stormFieldBorder
                    }
                    Accessible.name: qsTr("Report note")
                    onTextChanged: {
                        if (text.length > 1000) {
                            var cut = text.substring(0, 1000)
                            text = cut
                            return
                        }
                        app.moderation.setNote(text)
                    }
                }
            }

            ColumnLayout {
                Layout.fillWidth: true
                visible: root.step === 4
                spacing: AppTheme.spacing8
                Label {
                    Layout.fillWidth: true
                    text: root.kindText()
                    color: AppTheme.stormTextSecondary
                    font.pixelSize: AppTheme.textBody
                    textFormat: Text.PlainText
                }
                Repeater {
                    id: requestList
                    objectName: "reportRequestList"
                    model: root.requestRows
                    delegate: ColumnLayout {
                        required property var modelData
                        Layout.fillWidth: true
                        spacing: 2
                        Label {
                            objectName: "reportRequestLabel"
                            Layout.fillWidth: true
                            text: modelData.label || ""
                            color: AppTheme.stormTextSecondary
                            font.pixelSize: AppTheme.textMeta
                            font.weight: AppTheme.weightStrong
                            textFormat: Text.PlainText
                        }
                        TextEdit {
                            objectName: "reportRequestValue"
                            Layout.fillWidth: true
                            readOnly: true
                            selectByMouse: true
                            activeFocusOnTab: true
                            text: modelData.value || ""
                            color: AppTheme.stormText
                            font.pixelSize: AppTheme.textBody
                            wrapMode: TextEdit.Wrap
                            textFormat: TextEdit.PlainText
                            Accessible.name: modelData.value || ""
                        }
                    }
                }
                Label {
                    Layout.fillWidth: true
                    text: root.reasonLabel
                    color: AppTheme.stormTextSecondary
                    font.pixelSize: AppTheme.textMeta
                    font.weight: AppTheme.weightStrong
                    textFormat: Text.PlainText
                }
                ScrollView {
                    objectName: "reportReasonScroll"
                    Layout.fillWidth: true
                    Layout.preferredHeight: 200
                    clip: true
                    TextArea {
                        id: reasonArea
                        objectName: "reportReasonText"
                        width: parent ? parent.width : 0
                        text: root.currentReasonText
                        readOnly: true
                        selectByMouse: true
                        textFormat: TextEdit.PlainText
                        wrapMode: TextEdit.Wrap
                        color: AppTheme.stormText
                        font.pixelSize: AppTheme.textBody
                        background: Rectangle {
                            radius: AppTheme.radiusMd
                            color: AppTheme.stormInset
                            border.width: 1
                            border.color: AppTheme.stormFieldBorder
                        }
                        Accessible.name: qsTr("Exactly what will be sent")
                    }
                }
            }
        }

        ColumnLayout {
            Layout.fillWidth: true
            visible: root.state === "sending" || root.state === "sent"
                              || root.state === "failed"
                              || root.state === "uncertain"
            spacing: AppTheme.spacing8
            BusyIndicator {
                objectName: "reportBusyIndicator"
                Layout.alignment: Qt.AlignHCenter
                visible: root.state === "sending"
                running: visible
            }
            Label {
                objectName: "reportErrorLabel"
                Layout.fillWidth: true
                visible: root.state === "failed"
                         || root.state === "uncertain"
                         || (root.state === "editing" && root.active
                             && (root.draft.error || "").length > 0)
                text: root.active ? root.draft.error : ""
                color: AppTheme.stormDanger
                font.pixelSize: AppTheme.textBody
                wrapMode: Text.Wrap
                textFormat: Text.PlainText
            }
            AppButton {
                objectName: "reportMessageInsteadButton"
                Layout.fillWidth: true
                storm: true
                kind: "primary"
                visible: root.state === "failed" && root.active
                         && root.draft.canReportMessageInstead === true
                text: qsTr("Report the message instead")
                Accessible.name: text
                onClicked: app.moderation.reportMessageInstead()
            }
            Label {
                Layout.fillWidth: true
                visible: root.state === "sending"
                text: qsTr("Waiting for the server…")
                color: AppTheme.stormTextSecondary
                font.pixelSize: AppTheme.textBody
                wrapMode: Text.Wrap
            }
            Label {
                Layout.fillWidth: true
                visible: root.state === "sent"
                text: qsTr("The report reached the server.")
                color: AppTheme.stormTextSecondary
                font.pixelSize: AppTheme.textBody
                wrapMode: Text.Wrap
            }
            SettingsCheckBox {
                id: ignoreCheck
                objectName: "reportIgnoreCheck"
                Layout.fillWidth: true
                visible: root.state === "sent" && root.active
                         && root.draft.canIgnore === true
                text: qsTr("Also ignore %1").arg(root.active ? root.draft.ignoreUserId : "")
                Accessible.name: text
                onClicked: if (checked) app.moderation.ignoreUser(root.draft.ignoreUserId)
            }
        }

            }
        }

        GridLayout {
            id: actionGrid
            objectName: "reportActionGrid"
            Layout.fillWidth: true
            columnSpacing: AppTheme.spacing8
            rowSpacing: AppTheme.spacing8
            readonly property bool stacked:
                cancelButton.implicitWidth + backButton.implicitWidth
                + nextButton.implicitWidth + sendButton.implicitWidth
                + doneButton.implicitWidth + columnSpacing * 4 > width
            columns: stacked ? 1 : 6
            Item { Layout.fillWidth: true; visible: !actionGrid.stacked }
            AppButton {
                id: cancelButton
                Layout.fillWidth: actionGrid.stacked
                objectName: "reportCancelButton"
                storm: true
                text: qsTr("Cancel")
                Accessible.name: text
                visible: root.state === "editing" || root.state === "failed"
                         || root.state === "sending"
                onClicked: root.requestClose()
            }
            AppButton {
                id: backButton
                Layout.fillWidth: actionGrid.stacked
                objectName: "reportBackButton"
                storm: true
                text: qsTr("Back")
                Accessible.name: text
                enabled: root.state !== "sending"
                visible: root.step > 0
                         && (root.state === "editing"
                             || root.state === "failed"
                             || root.state === "sending")
                onClicked: root.prevStep()
            }
            AppButton {
                id: nextButton
                Layout.fillWidth: actionGrid.stacked
                objectName: "reportNextButton"
                storm: true
                kind: "primary"
                text: qsTr("Next")
                Accessible.name: text
                visible: (root.state === "editing" || root.state === "failed")
                         && root.step < 4
                enabled: root.step !== 0
                         || (root.active && (root.draft.category || "").length > 0)
                onClicked: root.nextStep()
            }
            AppButton {
                id: sendButton
                Layout.fillWidth: actionGrid.stacked
                objectName: "reportSendButton"
                storm: true
                kind: "dangerPrimary"
                text: root.state === "failed" ? qsTr("Retry") : qsTr("Send")
                Accessible.name: text
                visible: (root.state === "editing" || root.state === "failed"
                          || root.state === "sending")
                         && root.step === 4
                enabled: (root.state === "editing" || root.state === "failed")
                         && root.active && (root.draft.category || "").length > 0
                onClicked: {
                    root.sendAttempted = true
                    app.moderation.submitReportDraft()
                }
            }
            AppButton {
                id: doneButton
                Layout.fillWidth: actionGrid.stacked
                objectName: "reportDoneButton"
                storm: true
                kind: "primary"
                text: qsTr("Done")
                Accessible.name: text
                visible: root.state === "sent" || root.state === "uncertain"
                onClicked: root.requestClose()
            }
        }
    }

    Dialog {
        id: discardDialog
        objectName: "reportDiscardDialog"
        readonly property bool lockPreserveDraft: root.lockPreserveDraft
        property bool lockHidden: false
        readonly property bool lockRequestActive: root.active
        modal: true
        title: qsTr("Discard report?")
        parent: Overlay.overlay
        anchors.centerIn: parent
        width: Math.min(400, root.width)
        standardButtons: Dialog.NoButton
        closePolicy: Popup.CloseOnEscape
        onClosed: if (!lockHidden && !app.appLock.locked && root.active && !root.opened)
                      root.open()
        contentItem: ColumnLayout {
            spacing: AppTheme.spacing12
            Label {
                objectName: "reportDiscardMessage"
                Layout.fillWidth: true
                text: root.sendAttempted
                      ? qsTr("Discard this report draft? The server may still have received this report.")
                      : qsTr("Discard this report draft? Nothing has been sent.")
                color: AppTheme.stormText
                font.pixelSize: AppTheme.textBody
                wrapMode: Text.Wrap
                textFormat: Text.PlainText
            }
            RowLayout {
                Layout.fillWidth: true
                Item { Layout.fillWidth: true }
                AppButton {
                    objectName: "reportKeepEditingButton"
                    storm: true
                    text: qsTr("Keep editing")
                    onClicked: {
                        discardDialog.close()
                        if (root.active)
                            root.open()
                    }
                }
                AppButton {
                    objectName: "reportDiscardButton"
                    storm: true
                    kind: "danger"
                    text: qsTr("Discard")
                    onClicked: {
                        root.closeAccepted = true
                        discardDialog.close()
                        app.moderation.cancelReport()
                    }
                }
            }
        }
    }
}
