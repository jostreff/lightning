import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

ColumnLayout {
    id: root
    objectName: "roomKeyImportPanel"

    property url selectedFileUrl: ""
    property string selectedFileName: ""
    property bool running: false
    property string statusText: ""
    property color statusColor: AppTheme.stormTextMuted

    spacing: AppTheme.spacing8

    function clearSelection() {
        selectedFileUrl = ""
        selectedFileName = ""
        importPassphraseField.text = ""
    }
    // Only the section Loader and the Settings screen gate this.
    readonly property bool shown: {
        if (!root.visible)
            return false
        var node = root.parent
        while (node) {
            if (node.objectName === "settingsScreenRoot")
                return node.visible && (!Window.window || Window.window.visible)
            if (typeof node.setSource === "function" && !node.visible)
                return false
            node = node.parent
        }
        return !Window.window || Window.window.visible
    }
    onShownChanged: if (!shown && !root.running)
        root.clearSelection()

    Label {
        font.pixelSize: AppTheme.textBody
        objectName: "importRoomKeysHeading"
        text: qsTr("Import room keys")
        font.weight: AppTheme.weightStrong
        color: AppTheme.stormText
    }
    Label {
        Layout.fillWidth: true
        wrapMode: Text.WordWrap
        lineHeight: AppTheme.lineHeightBody
        lineHeightMode: Text.ProportionalHeight
        color: AppTheme.stormTextMuted
        font.pixelSize: AppTheme.settingsHintSize
        text: qsTr(
            "Import an encrypted Matrix room-key export from another " +
            "session. Imported keys may unlock older encrypted messages, " +
            "but they do not verify this session.")
    }
    RowLayout {
        Layout.fillWidth: true
        spacing: AppTheme.spacing8
        AppButton {
            storm: true
            text: qsTr("Choose key export")
            enabled: app.loggedIn && !root.running
            onClicked: importFileDialog.open()
        }
        Label {
            objectName: "roomKeyImportFileName"
            font.pixelSize: AppTheme.textBody
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            lineHeight: AppTheme.lineHeightBody
            lineHeightMode: Text.ProportionalHeight
            elide: Text.ElideMiddle
            color: AppTheme.stormTextMuted
            text: root.selectedFileName === ""
                ? qsTr("(no file selected)")
                : root.selectedFileName
            textFormat: Text.PlainText
        }
    }
    RowLayout {
        Layout.fillWidth: true
        spacing: AppTheme.spacing8
        visible: root.selectedFileUrl.toString() !== ""
        AppTextField {
            storm: true
            id: importPassphraseField
            objectName: "roomKeyImportPassphraseField"
            Layout.fillWidth: true
            echoMode: TextInput.Password
            placeholderText: qsTr("Export passphrase")
            enabled: !root.running
            onAccepted: {
                if (text.length > 0)
                    importStartButton.clicked()
            }
        }
        AppButton {
            storm: true
            id: importStartButton
            text: root.running
                ? qsTr("Importing…")
                : qsTr("Import")
            enabled: !root.running
                && importPassphraseField.text.length > 0
            onClicked: {
                app.importRoomKeys(root.selectedFileUrl,
                                   importPassphraseField.text)
                importPassphraseField.text = ""
            }
        }
        AppButton {
            storm: true
            text: qsTr("Clear")
            enabled: !root.running
            onClicked: root.clearSelection()
        }
    }
    ProgressBar {
        id: keyImportProgress
        Layout.fillWidth: true
        visible: root.running
        indeterminate: app.roomKeyImportTotalCount === 0
        from: 0
        to: Math.max(1, app.roomKeyImportTotalCount)
        value: app.roomKeyImportImportedCount
        implicitHeight: 4
        background: Rectangle {
            implicitHeight: 4
            radius: AppTheme.radiusPill
            color: AppTheme.stormInset
        }
        contentItem: Item {
            implicitHeight: 4
            clip: true
            Rectangle {
                height: parent.height
                radius: AppTheme.radiusPill
                color: AppTheme.bolt
                width: keyImportProgress.indeterminate
                       ? parent.width * 0.35
                       : parent.width
                         * keyImportProgress.position
                SequentialAnimation on x {
                    running: keyImportProgress.indeterminate
                             && keyImportProgress.visible
                             && !MotionPolicy.suspended
                             && !AppTheme.reducedMotion
                    loops: Animation.Infinite
                    NumberAnimation {
                        from: -keyImportProgress.width * 0.35
                        to: keyImportProgress.width
                        duration: 1100
                        easing.type: Easing.InOutQuad
                    }
                }
            }
        }
    }
    Label {
        objectName: "roomKeyImportStatus"
        font.pixelSize: AppTheme.textBody
        Layout.fillWidth: true
        wrapMode: Text.WordWrap
        lineHeight: AppTheme.lineHeightBody
        lineHeightMode: Text.ProportionalHeight
        visible: root.statusText !== ""
        color: root.statusColor
        text: root.statusText
        textFormat: Text.PlainText
    }
    NativeFileDialog {
        id: importFileDialog
        objectName: "roomKeyImportFileDialog"
        purpose: "keys"
        currentFolder: app.defaultFileDialogFolder()
        title: qsTr("Select encrypted Matrix room-key export")
        fileMode: "open"
        onAccepted: {
            root.selectedFileUrl = selectedFile
            root.selectedFileName = selectedFile.toString().split('/').pop()
            root.statusText = ""
        }
    }
    Connections {
        target: app
        function onRoomKeyImportStateChanged() {
            var state = app.roomKeyImportState
            if (state === "importing") {
                root.running = true
                root.statusText = qsTr("Importing room keys…")
                if (app.roomKeyImportLastMessage !== "")
                    root.statusText += "\n" + app.roomKeyImportLastMessage
                root.statusColor = AppTheme.stormTextMuted
            } else if (state === "done") {
                root.running = false
                var doneText = qsTr(
                    "Room-key import complete.\n" +
                    "Imported sessions: %1\n" +
                    "Affected rooms: %2\n" +
                    "Note: importing keys does not verify this session.")
                    .arg(app.roomKeyImportImportedCount)
                    .arg(app.roomKeyImportAffectedRoomCount)
                if (app.roomKeyImportLastMessage !== "")
                    doneText += "\n" + app.roomKeyImportLastMessage
                root.statusText = doneText
                root.statusColor = AppTheme.stormSuccess
                root.clearSelection()
            } else if (state === "failed") {
                root.running = false
                root.statusText = app.roomKeyImportLastMessage
                root.statusColor = AppTheme.stormDanger
                importPassphraseField.text = ""
            } else if (state === "") {
                root.running = false
                root.statusText = ""
                root.statusColor = AppTheme.stormTextMuted
                importFileDialog.discardSelection()
                root.clearSelection()
            }
        }
    }
}
