import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

AppMenu {
    id: root

    property string kind: "microphone"

    readonly property bool isMicrophone: kind === "microphone"
    readonly property bool isCamera: kind === "camera"
    readonly property var captions: (typeof app !== "undefined" && app
                                     && typeof app.callCaptions !== "undefined")
                                    ? app.callCaptions : null
    readonly property string captionsState: root.captions
                                            ? root.captions.state
                                            : "unavailable"
    readonly property bool captionsActive: root.captions
                                           ? root.captions.active : false
    readonly property bool captionsUnavailable: root.captions
            ? (root.captionsState === "unavailable"
               || root.captionsState === "model_missing")
            : true
    property bool captionsExplanation: false
    readonly property string cameraPhase: app.callDevices.cameraSwitchPhase
    readonly property bool cameraCaptureLive: app.groupCall.cameraOn
                                              || app.calls.cameraOn
    readonly property bool cameraSwitching: root.isCamera
                                             && cameraPhase === "switching"
    readonly property bool cameraFailed: root.isCamera
                                         && cameraPhase === "failed"

    function cameraName(id) {
        if (id === "")
            return qsTr("System default")
        var rows = app.callDevices.cameras
        for (var i = 0; i < rows.length; ++i) {
            if (rows[i].id === id)
                return rows[i].description
        }
        return qsTr("The chosen camera")
    }

    readonly property var _entries: {
        var _ = root.refreshTick
        if (kind === "speaker")
            return app.callDevices.speakers
        if (kind === "camera")
            return app.callDevices.cameras
        return app.callDevices.microphones
    }

    property int refreshTick: 0
    Connections {
        target: app.callDevices
        function onDevicesChanged() { root.refreshTick++ }
        function onSelectionChanged() { root.refreshTick++ }
    }

    function selectDevice(id) {
        // The selection rebuilds this menu's rows; doing it inside the item's
        // triggered signal destroys the item before the menu can dismiss.
        Qt.callLater(function() {
            if (root.kind === "speaker")
                app.callDevices.selectSpeaker(id)
            else if (root.kind === "camera")
                app.callDevices.selectCamera(id)
            else
                app.callDevices.selectMicrophone(id)
        })
    }

    // A long notice wraps inside the capped menu width instead of eliding.
    component NoticeRow: Item {
        id: noticeRow
        property string text: ""
        implicitWidth: 200
        implicitHeight: visible ? noticeColumn.implicitHeight
                                  + AppTheme.spacing6 * 2 : 0

        ColumnLayout {
            id: noticeColumn
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: parent.top
            anchors.topMargin: AppTheme.spacing6
            anchors.leftMargin: AppTheme.menuItemPadding + 6
            anchors.rightMargin: AppTheme.menuItemPadding + 6

            Label {
                Layout.fillWidth: true
                Layout.preferredWidth: 1
                wrapMode: Text.WordWrap
                text: noticeRow.text
                color: AppTheme.warning
                font.pixelSize: AppTheme.textMeta
            }
        }
    }

    MenuSectionLabel {
        text: root.kind === "speaker" ? qsTr("Output device")
                                      : (root.kind === "camera"
                                         ? qsTr("Camera") : qsTr("Microphone"))
    }

    AppMenuItem {
        objectName: root.isCamera ? "callMenuCameraSystemDefault" : ""
        text: qsTr("System default")
              + (root.isCamera && root.cameraCaptureLive
                 && root.cameraPhase === "active"
                 && app.callDevices.appliedCameraId === ""
                 ? " " + qsTr("(in use)") : "")
        radio: true
        radioSelected: {
            var _ = root.refreshTick
            if (root.kind === "speaker")
                return app.callDevices.activeSpeakerId === ""
            if (root.kind === "camera")
                return app.callDevices.activeCameraId === ""
                       && !app.callDevices.preferredCameraMissing
            return app.callDevices.activeMicrophoneId === "" && !app.callDevices.microphonePinned
        }
        onTriggered: root.selectDevice("")
    }

    AppMenuSeparator {}

    Repeater {
        objectName: root.isCamera ? "callMenuCameraRows" : ""
        model: root._entries
        delegate: AppMenuItem {
            required property var modelData
            text: modelData.description
                  + (modelData.isDefault ? " " + qsTr("(default)") : "")
                  + (root.isCamera && root.cameraCaptureLive
                     && modelData.id === app.callDevices.appliedCameraId
                     ? " " + qsTr("(in use)") : "")
            radio: true
            radioSelected: modelData.chosen
            onTriggered: root.selectDevice(modelData.id)
        }
    }

    Loader {
        objectName: "callMenuCameraApplied"
        active: root.isCamera && root.cameraCaptureLive
                && root.cameraPhase === "active"
        visible: active
        sourceComponent: AppMenuItem {
            objectName: "callMenuCameraAppliedRow"
            enabled: false
            text: qsTr("Camera in use: %1")
                  .arg(root.cameraName(app.callDevices.appliedCameraId))
        }
    }

    Loader {
        objectName: "callMenuCameraSwitching"
        active: root.cameraSwitching
        visible: active
        sourceComponent: AppMenuItem {
            objectName: "callMenuCameraSwitchingRow"
            enabled: false
            text: app.callDevices.camerasChosenByDesktop
                  ? qsTr("Switching camera… Your desktop picks which camera.")
                  : qsTr("Switching camera…")
        }
    }

    Loader {
        objectName: "callMenuCameraFailed"
        active: root.cameraFailed
        visible: active
        sourceComponent: AppMenuItem {
            objectName: "callMenuCameraFailureText"
            enabled: false
            text: {
                var _phase = app.callDevices.cameraSwitchPhase
                var _failure = app.callDevices.cameraSwitchFailure
                return app.callDevices.cameraSwitchFailureText()
            }
        }
    }

    AppMenuItem {
        objectName: "callMenuCameraRetry"
        visible: root.cameraFailed
        text: qsTr("Try again")
        onTriggered: app.callDevices.retryCameraSwitch()
    }

    AppMenuItem {
        visible: root.isMicrophone && (app.callDevices.activeMicrophoneId !== ""
                                       || app.callDevices.preferredMicrophoneMissing)
        text: qsTr("Use only this microphone for this session")
        wrapText: true
        radio: true
        radioSelected: app.callDevices.microphonePinned
        onTriggered: app.callDevices.microphonePinned = !app.callDevices.microphonePinned
    }

    Loader {
        objectName: "callMenuMicrophoneMissing"
        active: root.isMicrophone
                && app.callDevices.preferredMicrophoneMissing
        visible: active
        sourceComponent: NoticeRow {
            text: app.callDevices.microphonePinned
                  ? qsTr("Waiting for your chosen microphone. Choose another input to speak.")
                  : qsTr("Your chosen microphone isn't connected")
        }
    }
    Loader {
        objectName: "callMenuMicrophoneUnusable"
        active: root.isMicrophone
                && app.callDevices.preferredMicrophoneUnusable
                && !app.callDevices.preferredMicrophoneMissing
        visible: active
        sourceComponent: NoticeRow {
            text: app.callDevices.microphonePinned
                  ? qsTr("Your chosen microphone could not be opened. Choose another input to speak.")
                  : qsTr("Your chosen microphone couldn't be opened. The call "
                       + "uses the system default.")
        }
    }
    Loader {
        objectName: "callMenuCameraMissing"
        active: root.kind === "camera"
                && app.callDevices.preferredCameraMissing
        visible: active
        sourceComponent: AppMenuItem {
            text: qsTr("Your chosen camera isn't connected")
            enabled: false
        }
    }

    Loader {
        objectName: "callMenuSpeakerMissing"
        active: root.kind === "speaker"
                && app.callDevices.preferredSpeakerMissing
        visible: active
        sourceComponent: NoticeRow {
            text: qsTr("Your chosen output device isn't connected")
        }
    }

    readonly property bool showsLevel: root.isMicrophone
                                       && app.groupCall.active
    AppMenuSeparator { visible: root.showsLevel }

    Item {
        objectName: "callMenuMicLevelRow"
        visible: root.showsLevel
        implicitWidth: 200
        implicitHeight: visible
                        ? levelColumn.implicitHeight + AppTheme.spacing6 * 2 : 0

        ColumnLayout {
            id: levelColumn
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: parent.top
            anchors.topMargin: AppTheme.spacing6
            anchors.leftMargin: AppTheme.menuItemPadding + 6
            anchors.rightMargin: AppTheme.menuItemPadding + 6
            spacing: 4

            RowLayout {
                Layout.fillWidth: true
                spacing: AppTheme.spacing6

                Label {
                    Layout.fillWidth: true
                    text: qsTr("Input level")
                    elide: Label.ElideRight
                    color: AppTheme.stormTextSecondary
                    font.pixelSize: AppTheme.textMeta
                    font.weight: AppTheme.weightMedium
                }
                Label {
                    objectName: "callMenuMicLevelState"
                    visible: app.groupCall.microphoneMuted
                             || app.groupCall.microphoneSilent
                    text: app.groupCall.microphoneMuted
                          ? qsTr("Muted") : qsTr("Nothing heard")
                    color: app.groupCall.microphoneMuted
                           ? AppTheme.stormTextMuted : AppTheme.warning
                    font.pixelSize: AppTheme.textMeta
                }
            }

            AudioLevelBar {
                objectName: "callMenuMicLevelBar"
                Layout.fillWidth: true
                Layout.preferredHeight: 8
                active: root.opened && !app.groupCall.microphoneMuted
                level: root.opened ? app.groupCall.microphoneLevel : 0
            }
        }
    }

    AppMenuSeparator { visible: root.isMicrophone }

    // A MenuItem so menu navigation lands on this row; the focus it gains
    // is passed straight to the slider, which is the row's only action.
    AppMenuItem {
        id: gainRow
        objectName: "callMenuMicGainRow"
        visible: root.isMicrophone
        activeFocusOnTab: visible
        leftPadding: 0
        rightPadding: 0
        onActiveFocusChanged: if (activeFocus)
            micGain.forceActiveFocus(Qt.ShortcutFocusReason)
        implicitWidth: 200
        implicitHeight: visible
                        ? gainColumn.implicitHeight + AppTheme.spacing6 * 2 : 0

        MouseArea {
            anchors.fill: parent
            z: -1
            onClicked: {}
        }

        contentItem: ColumnLayout {
            id: gainColumn
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: parent.top
            anchors.topMargin: AppTheme.spacing6
            anchors.leftMargin: AppTheme.menuItemPadding + 6
            anchors.rightMargin: AppTheme.menuItemPadding + 6
            spacing: 2

            RowLayout {
                Layout.fillWidth: true
                spacing: AppTheme.spacing6

                Icon {
                    name: micGain.value > 100 ? "graphic_eq" : "mic"
                    size: 15
                    color: micGain.value > 100 ? AppTheme.bolt
                                               : AppTheme.stormTextSecondary
                }
                Label {
                    Layout.fillWidth: true
                    text: qsTr("Input volume")
                    elide: Label.ElideRight
                    color: AppTheme.stormTextSecondary
                    font.pixelSize: AppTheme.textMeta
                    font.weight: AppTheme.weightMedium
                }
                Label {
                    objectName: "callMenuMicGainReadout"
                    text: Math.round(micGain.value) + "%"
                    color: AppTheme.stormText
                    font.pixelSize: AppTheme.textMeta
                    font.weight: AppTheme.weightMedium
                }
            }

            Slider {
                id: micGain
                objectName: "callMenuMicGainSlider"
                Layout.fillWidth: true
                from: 0
                to: 200
                stepSize: 1
                snapMode: Slider.SnapAlways
                value: app.settings.microphoneGain
                Accessible.name: qsTr("Input volume")
                // `onMoved`, never `onValueChanged`, which also fires for
                // values arriving from the store and would write them straight
                // back.
                onMoved: app.settings.microphoneGain = Math.round(value)
                onPressedChanged: if (app.settings.holdWritesWhileDragging)
                    app.settings.holdWritesWhileDragging(pressed)
                Component.onDestruction: if (pressed
                        && app.settings.holdWritesWhileDragging)
                    app.settings.holdWritesWhileDragging(false)
                Keys.onPressed: event => {
                    if (event.key === Qt.Key_Backtab
                            || (event.key === Qt.Key_Tab
                                && (event.modifiers & Qt.ShiftModifier))) {
                        root.moveHighlight(-1)
                        event.accepted = true
                        return
                    }
                    if (event.key === Qt.Key_Tab) {
                        root.moveHighlight(1)
                        event.accepted = true
                        return
                    }
                    if (event.key === Qt.Key_Return || event.key === Qt.Key_Enter
                            || event.key === Qt.Key_Space) {
                        event.accepted = true
                        return
                    }
                    let handled = true
                    let target = 0
                    const cur = Math.round(value)
                    if (event.key === Qt.Key_Home) target = from
                    else if (event.key === Qt.Key_End) target = to
                    else if (event.key === Qt.Key_PageUp) target = cur + 10
                    else if (event.key === Qt.Key_PageDown) target = cur - 10
                    else if (event.key === Qt.Key_Up) target = cur + 1
                    else if (event.key === Qt.Key_Down) target = cur - 1
                    else if (event.key === Qt.Key_Right)
                        target = cur + (mirrored ? -1 : 1)
                    else if (event.key === Qt.Key_Left)
                        target = cur + (mirrored ? 1 : -1)
                    else handled = false
                    if (!handled)
                        return
                    app.settings.microphoneGain = Math.max(from, Math.min(to, target))
                    event.accepted = true
                }

                background: Rectangle {
                    x: micGain.leftPadding
                    y: micGain.topPadding + micGain.availableHeight / 2 - 2
                    width: micGain.availableWidth
                    height: 4
                    radius: AppTheme.radiusPill
                    color: AppTheme.stormInset

                    Rectangle {
                        x: micGain.mirrored ? parent.width - width : 0
                        width: (micGain.mirrored ? 1 - micGain.visualPosition : micGain.visualPosition)
                               * parent.width
                        height: parent.height
                        radius: AppTheme.radiusPill
                        color: AppTheme.bolt
                    }

                    Rectangle {
                        objectName: "callMenuMicGainNeutralMark"
                        x: Math.round(parent.width / 2) - 1
                        y: -3
                        width: 2
                        height: parent.height + 6
                        radius: 1
                        color: AppTheme.stormTextMuted
                    }
                }
                handle: Rectangle {
                    x: micGain.leftPadding
                       + micGain.visualPosition * (micGain.availableWidth - width)
                    y: micGain.topPadding + micGain.availableHeight / 2 - height / 2
                    width: 14
                    height: 14
                    radius: 7
                    color: "#FFFFFF"
                    border.width: micGain.visualFocus ? 2 : 0
                    border.color: AppTheme.bolt
                }
            }

            Item {
                Layout.fillWidth: true
                implicitHeight: clipWarning.implicitHeight

                Label {
                    id: clipWarning
                    objectName: "callMenuMicGainClipWarning"
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    visible: micGain.value > 100
                    wrapMode: Text.WordWrap
                    text: qsTr("Above 100% amplifies and can clip.")
                    color: AppTheme.stormTextMuted
                    font.pixelSize: AppTheme.textMeta
                }
            }
        }
    }

    AppMenuItem {
        objectName: "callMenuMicGainReset"
        implicitHeight: root.isMicrophone ? AppTheme.menuItemHeight : 0
        visible: root.isMicrophone && app.settings.microphoneGain !== 100
        text: qsTr("Reset input volume")
        // Written explicitly: moving the slider's value programmatically
        // doesn't fire onMoved.
        onTriggered: app.settings.microphoneGain = 100
    }

    AppMenuSeparator { visible: root.isMicrophone }

    MenuSectionLabel {
        objectName: "callMenuNoiseHeading"
        visible: root.isMicrophone
        text: qsTr("Noise suppression")
    }

    // A Q_INVOKABLE read is not a binding dependency: refreshed on open.
    property var _noiseChoices: []
    onAboutToShow: {
        Qt.callLater(function() { app.callDevices.refreshDevices() })
        if (root.isMicrophone && app.groupCall)
            root._noiseChoices = app.groupCall.noiseSuppressionChoices()
        captionToggle.checked = root.captionsActive
    }

    function noiseTitle(key) {
        if (key === "off") return qsTr("Off")
        if (key === "webrtc") return qsTr("Standard (WebRTC)")
        if (key === "rnnoise") return qsTr("Strong (RNNoise) · Recommended")
        if (key === "deepfilternet") return qsTr("Advanced (DeepFilterNet)")
        return key
    }

    function noiseChoice(key) {
        for (var i = 0; i < root._noiseChoices.length; ++i)
            if (root._noiseChoices[i].key === key)
                return root._noiseChoices[i]
        return null
    }
    component NoiseModeItem: AppMenuItem {
        required property string modeKey
        readonly property var choice: root.noiseChoice(modeKey)
        objectName: "callMenuNoise_" + modeKey
        visible: root.isMicrophone && choice !== null
        text: root.noiseTitle(modeKey)
        radio: true
        radioSelected: app.settings.noiseSuppressionMode === modeKey
        enabled: choice !== null && choice.available
        ToolTip.visible: hovered && choice !== null && !choice.available
                         && (choice.reason || "").length > 0
        ToolTip.text: choice !== null ? (choice.reason || "") : ""
        onTriggered: {
            if (app.groupCall
                    && modeKey === app.groupCall.noiseSuppressionFailedMode
                    && modeKey === app.settings.noiseSuppressionMode)
                app.groupCall.retryNoiseSuppression()
            else
                app.settings.noiseSuppressionMode = modeKey
        }
    }
    NoiseModeItem { modeKey: "off" }
    NoiseModeItem { modeKey: "webrtc" }
    NoiseModeItem { modeKey: "rnnoise" }
    NoiseModeItem { modeKey: "deepfilternet" }

    AppMenuItem {
        objectName: "callMenuNoiseFailed"
        visible: root.isMicrophone && app.groupCall
                 && app.groupCall.noiseSuppressionFailedMode !== ""
        enabled: false
        text: (app.groupCall && app.groupCall.noiseSuppressionFallbackToWebrtc
               ? qsTr("%1 couldn't start; using WebRTC instead.")
               : qsTr("%1 couldn't start; your microphone is sent without it."))
              .arg(root.noiseTitle(app.groupCall
                                   ? app.groupCall.noiseSuppressionFailedMode
                                   : ""))
    }

    AppMenuItem {
        objectName: "callMenuNoiseSettings"
        visible: root.isMicrophone
        iconName: "settings"
        text: qsTr("More about these in Settings → Labs…")
        onTriggered: app.showSettingsSection("labs")
    }

    AppMenuSeparator {
        visible: root.kind === "speaker" && app.groupCall
                 && app.groupCall.active
    }

    AppMenuItem {
        id: captionToggle
        objectName: "callMenuCaptionsToggle"
        visible: root.kind === "speaker" && app.groupCall
                 && app.groupCall.active
        checkable: true
        checked: false
        text: qsTr("Live captions (experimental)")
        onTriggered: {
            if (root.captionsUnavailable) {
                root.captionsExplanation = true
                checked = false
                // The menu dismisses itself on a row trigger; reopening keeps
                // the explanation in front of the user instead of pretending
                // captions were enabled.
                Qt.callLater(function() {
                    if (!root.opened)
                        root.open()
                })
                return
            }
            if (root.captions)
                root.captions.setEnabledForCall(!root.captionsActive)
            checked = root.captions
                      ? root.captions.active : false
        }
    }

    Loader {
        objectName: "callMenuCaptionsExplanationHost"
        active: root.kind === "speaker" && root.captionsExplanation
                && root.captionsUnavailable
        visible: active
        sourceComponent: AppMenuItem {
            objectName: "callMenuCaptionsExplanation"
            enabled: false
            text: (root.captions && root.captions.availabilityDetail)
                || qsTr("Live captions need Local AI transcription. Turn it on in Settings › Labs › Local AI.")
        }
    }

    AppMenuItem {
        objectName: "callMenuCaptionsSettings"
        visible: root.kind === "speaker" && root.captionsExplanation
                 && root.captionsUnavailable
        iconName: "settings"
        text: qsTr("Open Local AI settings")
        onTriggered: {
            root.close()
            app.showSettingsSection("labs")
        }
    }

    Connections {
        target: root.captions
        function onStateChanged() {
            captionToggle.checked = root.captionsActive
        }
    }

    AppMenuSeparator {}

    AppMenuItem {
        objectName: "callMenuSoundSettings"
        iconName: "settings"
        text: qsTr("Sound settings…")
        onTriggered: app.showSettingsSection("sound")
    }
}
