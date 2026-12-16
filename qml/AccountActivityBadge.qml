import QtQuick
import QtQuick.Controls
import MatrixClient

UnreadBadge {
    id: root

    property int mentionCount: 0
    property int unreadRooms: 0
    property bool mentionsLowerBound: false
    property bool hasUnread: false
    property int retainedUnreadRooms: 0
    property int retainedMentionCount: 0
    property bool retainedHasUnread: false
    property bool retainedMentionsLowerBound: false
    property int liveState: 0
    property bool activeAccount: false

    readonly property bool running: root.liveState === AccountActivityModel.Running
    readonly property bool retainedShown: !root.running
        && (root.liveState === AccountActivityModel.NotLive
            || root.liveState === AccountActivityModel.Starting
            || root.liveState === AccountActivityModel.Paused)
        && (root.retainedMentionCount > 0 || root.retainedHasUnread)
    readonly property bool shown: !root.activeAccount
        && ((root.running && (root.mentionCount > 0 || root.hasUnread))
            || root.retainedShown)
    readonly property int shownMentionCount: root.running ? root.mentionCount
                                                           : root.retainedMentionCount
    readonly property int shownUnreadCount: root.running ? root.unreadRooms
                                                         : root.retainedUnreadRooms
    readonly property bool shownLowerBound: root.running ? root.mentionsLowerBound
                                                         : root.retainedMentionsLowerBound

    count: root.shown ? Math.max(0, root.shownMentionCount > 0
                                ? root.shownMentionCount : root.shownUnreadCount) : 0
    mention: root.shown && root.shownMentionCount > 0
    dot: root.shown && root.shownMentionCount <= 0 && root.shownUnreadCount <= 0
    text: root.dotOnly ? ""
          : root.mention
            ? (root.count > 99 ? "@99+"
               : root.shownLowerBound ? "@" + qsTr("%1+").arg(root.count)
               : "@" + String(root.count))
            : root.count > 99 ? "99+" : String(root.count)

    readonly property string stateLabel: {
        switch (root.liveState) {
        case AccountActivityModel.Active: return qsTr("Active")
        case AccountActivityModel.Running: return qsTr("Running")
        case AccountActivityModel.Starting: return qsTr("Starting")
        case AccountActivityModel.Paused: return qsTr("Paused (limit reached)")
        case AccountActivityModel.NeedsSignIn: return qsTr("Needs sign-in")
        case AccountActivityModel.KeyringLocked: return qsTr("Keyring locked")
        case AccountActivityModel.Stopped: return qsTr("Stopped (error)")
        case AccountActivityModel.StoreBusy: return qsTr("Store busy (restart to reopen)")
        case AccountActivityModel.EncryptionDataMissing: return qsTr("Encryption data missing")
        case AccountActivityModel.OpenToFinishSetup: return qsTr("Open to finish setup")
        case AccountActivityModel.Stopping: return qsTr("Stopping")
        default: return ""
        }
    }
    readonly property string activityLabel: !root.shown ? ""
        : root.mention
          ? (root.shownLowerBound
             ? qsTr("At least %n mention(s)", "", root.count)
             : qsTr("%n mention(s)", "", root.count))
          : root.count > 0 ? qsTr("%n unread room(s)", "", root.count)
          : qsTr("New messages")

    Accessible.role: Accessible.StaticText
    Accessible.name: root.activityLabel
    Accessible.ignored: !root.shown
}
