import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

// Ephemeral live captions for the current SFU call. Nothing here is stored,
// sent or exported; closing the call drops every segment.
Rectangle {
    id: root

    objectName: "callCaptionsPanel"
    Accessible.role: Accessible.StaticText
    Accessible.name: qsTr("Live captions")

    readonly property var captions: (typeof app !== "undefined" && app
                                     && typeof app.callCaptions !== "undefined")
                                    ? app.callCaptions : null
    readonly property string captionState: root.captions
                                           ? root.captions.state : "unavailable"
    readonly property var segments: root.captions
                                     ? root.captions.segments : null
    readonly property bool failed: root.captionState === "failed"
    readonly property bool retryable: root.failed
                                      || root.captionState === "unsupported_language"
    readonly property int maxSegments: 3
    readonly property int rowHeight: AppTheme.scaled(20)
    // Test hook: rows must use this rather than rich-text formatting.
    readonly property int plainTextFormat: Text.PlainText

    property string lastAnnouncement: ""
    property var _announceQueue: []
    property bool _announceCooling: false

    implicitHeight: content.implicitHeight + AppTheme.spacing8 * 2
    color: AppTheme.stormInset
    radius: AppTheme.radiusSm
    border.width: 1
    border.color: AppTheme.stormBorder

    function textIsRtl(value) {
        return /[\u0590-\u08FF\uFB1D-\uFDFF\uFE70-\uFEFF]/.test(value || "")
    }

    function clearAnnouncements() {
        root._announceQueue = []
        root.lastAnnouncement = ""
    }

    function dispatchAnnouncement(text) {
        root.lastAnnouncement = text
        // Accessible.announce needs Qt 6.8.
        if (typeof root.Accessible.announce === "function")
            root.Accessible.announce(text)
    }

    function pumpAnnouncements() {
        if (root._announceCooling || root._announceQueue.length === 0)
            return
        var text = root._announceQueue.join("\n")
        root._announceQueue = []
        root._announceCooling = true
        announceTimer.restart()
        root.dispatchAnnouncement(text)
    }

    readonly property string stateText: {
        switch (root.captionState) {
        case "loading":
            return qsTr("Starting captions…")
        case "running":
            return rowRepeater.count === 0
                   ? qsTr("Listening for speech…")
                   : qsTr("Captions are on. Audio is processed on this device.")
        case "lagging":
            return qsTr("Captions are behind; some speech was skipped")
        case "failed":
            return qsTr("Captions stopped after an error.")
        case "model_missing":
            return qsTr("Captions need a speech model. Open Local AI settings to download one.")
        case "unavailable":
            return (root.captions && root.captions.availabilityDetail)
                || qsTr("Live captions need Local AI transcription. Turn it on in Settings › Labs › Local AI.")
        case "unsupported_language":
            return qsTr("The installed speech model doesn't support this language.")
        case "no_speech":
            return qsTr("Listening for speech…")
        case "stopped":
            return qsTr("Captions are off.")
        default:
            return qsTr("Captions are off.")
        }
    }

    Connections {
        target: root.segments
        function onModelReset() { root.clearAnnouncements() }
    }

    Connections {
        target: root.captions
        function onAnnouncementStreamReset() { root.clearAnnouncements() }
        function onFinalSegmentReady(text) {
            root._announceQueue.push(text)
            root.pumpAnnouncements()
        }
        function onStateChanged() {
            if (root.captionState === "stopped"
                    || root.captionState === "unavailable")
                root.clearAnnouncements()
        }
    }

    Timer {
        id: announceTimer
        interval: 2000
        repeat: false
        onTriggered: {
            root._announceCooling = false
            root.pumpAnnouncements()
        }
    }

    ColumnLayout {
        id: content
        anchors.fill: parent
        anchors.margins: AppTheme.spacing8
        spacing: AppTheme.spacing4

        RowLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing6

            Text {
                objectName: "callCaptionsStatus"
                Layout.fillWidth: true
                text: qsTr("Experimental · processed on this device")
                textFormat: Text.PlainText
                color: AppTheme.stormTextSecondary
                font.pixelSize: AppTheme.textMeta
                font.weight: AppTheme.weightMedium
                elide: Text.ElideRight
                Accessible.role: Accessible.StaticText
            }

            CallControlButton {
                objectName: "callCaptionsStop"
                diameter: 26
                glyphSize: 14
                iconName: "close"
                tooltip: qsTr("Stop live captions")
                Accessible.name: qsTr("Stop live captions")
                onClicked: if (root.captions)
                               root.captions.setEnabledForCall(false)
            }
        }

        Text {
            objectName: "callCaptionsStateText"
            Layout.fillWidth: true
            text: root.stateText
            textFormat: Text.PlainText
            color: root.retryable ? AppTheme.stormDanger
                                  : AppTheme.stormTextSecondary
            font.pixelSize: AppTheme.textMeta
            wrapMode: Text.WordWrap
            Accessible.role: Accessible.StaticText
        }

        Item {
            id: rowViewport
            objectName: "callCaptionsRowsViewport"
            Layout.fillWidth: true
            implicitHeight: Math.min(rowColumn.implicitHeight,
                                     root.maxSegments * root.rowHeight)
            clip: true

            Column {
                id: rowColumn
                width: rowViewport.width
                // Bottom-aligned and clipped: the last rows stay on screen
                // while older ones scroll out of the reserved strip.
                y: rowViewport.height - implicitHeight
                spacing: 2

                Repeater {
                    id: rowRepeater
                    objectName: "callCaptionsRows"
                    model: root.segments
                    delegate: Item {
                        required property string text
                        required property bool segmentFinal
                        required property int index
                        objectName: "callCaptionSegmentRow"
                        width: rowColumn.width
                        height: segmentLabel.implicitHeight
                        Accessible.role: Accessible.StaticText

                        Text {
                            id: segmentLabel
                            objectName: "callCaptionSegmentText"
                            width: parent.width
                            text: parent.text
                            textFormat: root.plainTextFormat
                            color: parent.segmentFinal ? AppTheme.stormText
                                                : AppTheme.stormTextMuted
                            font.pixelSize: AppTheme.scaled(13)
                            font.italic: !parent.segmentFinal
                            wrapMode: Text.WordWrap
                            horizontalAlignment: Text.AlignLeft
                            LayoutMirroring.enabled: root.textIsRtl(parent.text)
                            Accessible.role: Accessible.StaticText
                        }
                    }
                }
            }
        }

        AppButton {
            objectName: "callCaptionsRetry"
            visible: root.retryable
            text: qsTr("Retry")
            size: "sm"
            storm: true
            Accessible.name: qsTr("Retry captions")
            onClicked: if (root.captions)
                           root.captions.retry()
        }
    }
}
