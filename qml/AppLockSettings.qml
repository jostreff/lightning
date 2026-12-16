import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

ColumnLayout {
    id: section
    objectName: "appLockSettings"
    spacing: AppTheme.spacing8

    readonly property var lock: app.appLock
    property string editorMode: ""
    property string editorError: ""
    property string pendingMode: ""

    function begin(mode) {
        editorMode = mode
        editorError = ""
        pendingMode = ""
        currentField.text = ""
        newField.text = ""
        confirmField.text = ""
        if (mode === "enable")
            newField.forceActiveFocus()
        else
            currentField.forceActiveFocus()
    }
    function end() {
        editorMode = ""
        editorError = ""
        pendingMode = ""
        currentField.text = ""
        newField.text = ""
        confirmField.text = ""
    }
    // Only the section Loader and the Settings screen gate this.
    readonly property bool shown: {
        if (!section.visible)
            return false
        var node = section.parent
        while (node) {
            if (node.objectName === "settingsScreenRoot")
                return node.visible && (!Window.window || Window.window.visible)
            if (typeof node.setSource === "function" && !node.visible)
                return false
            node = node.parent
        }
        return !Window.window || Window.window.visible
    }
    onShownChanged: if (!shown) section.end()
    function errorFor(error) {
        if (error === "wrong")
            return qsTr("That passcode is not correct.")
        if (error === "throttled")
            return qsTr("Too many attempts. Try again in %1 seconds.")
                .arg(section.lock.retryAfterSeconds)
        if (error === "invalid_verifier")
            return qsTr("The saved lock verifier is invalid. Use Forgot "
                        + "passcode on the lock screen to reset Lightning.")
        return error
    }
    function save() {
        editorError = ""
        if (editorMode === "disable") {
            pendingMode = "disable"
            lock.disable(currentField.text)
            return
        }
        if (newField.text !== confirmField.text) {
            editorError = qsTr("The two passcodes do not match.")
            return
        }
        const problem = lock.passcodeProblem(newField.text)
        if (problem.length > 0) {
            editorError = problem
            return
        }
        if (editorMode === "enable") {
            pendingMode = "enable"
            lock.setPasscode(newField.text)
            return
        }
        pendingMode = "change"
        lock.changePasscode(currentField.text, newField.text)
    }

    Label {
        text: qsTr("App lock")
        color: AppTheme.settingsHeading
        font.pixelSize: AppTheme.textTitle
        font.weight: AppTheme.weightStrong
        Layout.topMargin: AppTheme.spacing8
    }
    Pane {
        Layout.fillWidth: true
        background: Rectangle {
            color: AppTheme.stormPanel
            border.color: AppTheme.stormBorder
            radius: AppTheme.radiusMd
        }
        ColumnLayout {
            width: parent.width
            spacing: AppTheme.spacing8

            Label {
                objectName: "appLockState"
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                color: AppTheme.stormText
                font.pixelSize: AppTheme.textBody
                text: section.lock.enabled
                      ? qsTr("App lock is on. Lightning asks for your passcode "
                             + "after the chosen idle time and when it starts.")
                      : qsTr("Require a passcode to view your chats after "
                             + "Lightning is idle or starts.")
            }

            SettingsCheckBox {
                objectName: "appLockWhenHiddenCheck"
                palette.windowText: AppTheme.stormText
                text: qsTr("Lock when the window is hidden or minimized")
                checked: section.lock.lockWhenHidden
                onToggled: {
                    section.lock.lockWhenHidden = checked
                    checked = Qt.binding(function() {
                        return section.lock.lockWhenHidden
                    })
                }
            }
            SettingsCheckBox {
                objectName: "appLockClearClipboardCheck"
                palette.windowText: AppTheme.stormText
                text: qsTr("Clear clipboard content Lightning copied when locking")
                checked: section.lock.clearClipboard
                onToggled: {
                    section.lock.clearClipboard = checked
                    checked = Qt.binding(function() {
                        return section.lock.clearClipboard
                    })
                }
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: AppTheme.spacing8
                visible: !section.lock.enabled && section.editorMode === ""
                Item { Layout.fillWidth: true }
                AppButton {
                    objectName: "appLockSetButton"
                    storm: true
                    kind: "primary"
                    text: qsTr("Set a passcode")
                    onClicked: section.begin("enable")
                }
            }

            ColumnLayout {
                Layout.fillWidth: true
                spacing: AppTheme.spacing8
                visible: section.lock.enabled && section.editorMode === ""

                Label {
                    text: qsTr("Lock after")
                    color: AppTheme.stormText
                    font.pixelSize: AppTheme.textBody
                }
                AppComboBox {
                    id: timeoutCombo
                    objectName: "appLockTimeoutCombo"
                    storm: true
                    Layout.fillWidth: true
                    textRole: "label"
                    valueRole: "value"
                    model: [
                        { label: qsTr("1 minute"), value: 1 },
                        { label: qsTr("5 minutes"), value: 5 },
                        { label: qsTr("15 minutes"), value: 15 },
                        { label: qsTr("30 minutes"), value: 30 },
                        { label: qsTr("1 hour"), value: 60 },
                        { label: qsTr("Never (lock only when asked)"), value: 0 }
                    ]
                    Component.onCompleted: syncToValue(section.lock.timeoutMinutes)
                    Connections {
                        target: section.lock
                        function onStateChanged() {
                            timeoutCombo.syncToValue(section.lock.timeoutMinutes)
                        }
                    }
                    onActivated: section.lock.timeoutMinutes = currentValue
                    Accessible.name: qsTr("Lock after")
                }
                RowLayout {
                    Layout.fillWidth: true
                    spacing: AppTheme.spacing8
                    AppButton {
                        objectName: "appLockNowButton"
                        storm: true
                        text: qsTr("Lock now")
                        iconName: "lock"
                        onClicked: section.lock.lockNow()
                    }
                    AppButton {
                        objectName: "appLockChangeButton"
                        storm: true
                        text: qsTr("Change passcode")
                        onClicked: section.begin("change")
                    }
                    Item { Layout.fillWidth: true }
                    AppButton {
                        objectName: "appLockDisableButton"
                        storm: true
                        kind: "danger"
                        text: qsTr("Turn off")
                        onClicked: section.begin("disable")
                    }
                }
            }

            ColumnLayout {
                Layout.fillWidth: true
                spacing: AppTheme.spacing8
                visible: section.editorMode !== ""

                Label {
                    objectName: "appLockEditorTitle"
                    Layout.fillWidth: true
                    color: AppTheme.stormText
                    font.pixelSize: AppTheme.textBody
                    font.weight: AppTheme.weightStrong
                    text: section.editorMode === "enable" ? qsTr("Choose a passcode")
                        : section.editorMode === "change" ? qsTr("Change passcode")
                        : qsTr("Turn off app lock")
                }
                AppTextField {
                    id: currentField
                    objectName: "appLockCurrentField"
                    storm: true
                    Layout.fillWidth: true
                    visible: section.editorMode !== "enable"
                    placeholderText: qsTr("Current passcode")
                    echoMode: TextInput.Password
                    maximumLength: 128
                    inputMethodHints: Qt.ImhSensitiveData
                    onAccepted: section.save()
                    Accessible.name: qsTr("Current passcode")
                }
                AppTextField {
                    id: newField
                    objectName: "appLockNewField"
                    storm: true
                    Layout.fillWidth: true
                    visible: section.editorMode !== "disable"
                    placeholderText: qsTr("New passcode (at least 6 characters)")
                    echoMode: TextInput.Password
                    maximumLength: 128
                    inputMethodHints: Qt.ImhSensitiveData
                    onAccepted: section.save()
                    Accessible.name: qsTr("New passcode")
                }
                AppTextField {
                    id: confirmField
                    objectName: "appLockConfirmField"
                    storm: true
                    Layout.fillWidth: true
                    visible: section.editorMode !== "disable"
                    placeholderText: qsTr("Repeat the new passcode")
                    echoMode: TextInput.Password
                    maximumLength: 128
                    inputMethodHints: Qt.ImhSensitiveData
                    onAccepted: section.save()
                    Accessible.name: qsTr("Repeat the new passcode")
                }
                Label {
                    objectName: "appLockEditorError"
                    Layout.fillWidth: true
                    visible: section.editorError.length > 0
                    text: section.editorError
                    color: AppTheme.stormDanger
                    font.pixelSize: AppTheme.textMeta
                    wrapMode: Text.WordWrap
                }
                RowLayout {
                    Layout.fillWidth: true
                    spacing: AppTheme.spacing8
                    Item { Layout.fillWidth: true }
                    AppButton {
                        objectName: "appLockEditorCancel"
                        storm: true
                        kind: "ghost"
                        text: qsTr("Cancel")
                        onClicked: section.end()
                    }
                    AppButton {
                        objectName: "appLockEditorSave"
                        storm: true
                        kind: section.editorMode === "disable" ? "danger" : "primary"
                        text: section.editorMode === "enable" ? qsTr("Turn on")
                            : section.editorMode === "change" ? qsTr("Change")
                            : qsTr("Turn off")
                        enabled: !section.lock.verifying
                        onClicked: section.save()
                    }
                }
            }

            Label {
                objectName: "appLockThrottleHint"
                Layout.fillWidth: true
                visible: section.lock.retryAfterSeconds > 0
                text: qsTr("Too many attempts. Try again in %1 seconds.")
                    .arg(section.lock.retryAfterSeconds)
                color: AppTheme.stormDanger
                font.pixelSize: AppTheme.textMeta
                wrapMode: Text.WordWrap
            }
            SettingsHint {
                objectName: "appLockHint"
                text: qsTr("A lock hides the window and makes desktop "
                           + "notifications private. It is not disk "
                           + "encryption: anyone who can read your user "
                           + "account's files can read the message store. "
                           + "Forgotten passcodes cannot be recovered; "
                           + "resetting signs out every account on this device "
                           + "after you type the confirmation word.")
            }
            Connections {
                target: section.lock
                function onOperationFinished(op, ok, error) {
                    if (op !== section.pendingMode)
                        return
                    section.pendingMode = ""
                    if (ok)
                        section.end()
                    else
                        section.editorError = section.errorFor(error)
                }
            }
        }
    }
}
