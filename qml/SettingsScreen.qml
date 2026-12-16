import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

Item {
    id: root
    property string renamingSessionDeviceId: ""
    objectName: "settingsScreenRoot"
    // A minted recovery key must not stay in memory once the user leaves the
    // card, including on a section change: this screen is a warm Loader kept
    // alive across opens. An armed destructive confirmation is cleared too, or
    // coming back later would turn a two-press action into one.
    function forgetTransientBackupState() {
        if (root.storeUnlockDialogRef)
            root.storeUnlockDialogRef.wipe()
        if (app.backup)
            app.backup.dismissRecoveryKey()
        if (root.backupCardRef)
            root.backupCardRef.pendingConfirm = ""
    }
    readonly property string storeProtectionState:
        (typeof app !== "undefined" && app && app.storeProtectionState)
        ? app.storeProtectionState : "unsupported"
    readonly property bool storeProtectionAvailable:
        typeof app !== "undefined" && app
        && app.storeProtectionAvailable === true
    function storeProtectionStatusText() {
        var state = root.storeProtectionState
        if (state === "protected")
            return qsTr("Protected")
        if (state === "partial")
            return qsTr("Partly protected")
        if (state === "protected_with_plaintext_copy")
            return qsTr("Protected, old copy remains")
        if (state === "locked")
            return qsTr("Locked")
        if (state === "needs_inspection")
            return qsTr("Storage needs inspection")
        if (state === "unprotected")
            return qsTr("Not protected")
        return qsTr("Not available")
    }
    function storeProtectionDetailText() {
        var state = root.storeProtectionState
        var requested = typeof app !== "undefined" && app && app.settings
                        && app.settings.labsProtectFreshStores === true
        if (state === "protected")
            return qsTr("This account's local storage is protected. "
                        + "An unlocked running app, the operating system, "
                        + "backups and snapshots remain outside this protection.")
        if (state === "partial")
            return qsTr("Some of this account's local stores are protected "
                        + "and some are not.")
        if (state === "protected_with_plaintext_copy")
            return qsTr("The encrypted copy is in use, but the old unprotected "
                        + "copy is still on this device. Remove it from "
                        + "Protect storage to finish.")
        if (state === "locked")
            return qsTr("This account's protected local storage is locked. "
                        + "It is not missing and nothing was changed. "
                        + "Unlock it to use it again; you do not need to sign in again.")
        if (state === "needs_inspection")
            return qsTr("Lightning could not classify this account's local "
                        + "storage safely. Nothing was created or changed, "
                        + "and no sign-in is needed. Check again after an update.")
        if (state === "unprotected") {
            if (requested)
                return qsTr("This account's local storage is not protected. "
                            + "Protection is requested for newly created accounts; "
                            + "this existing account is unchanged.")
            return qsTr("This account's local storage is not protected, and "
                        + "anyone who can copy the account folder can read it.")
        }
        return qsTr("Local storage protection is not available for this "
                    + "account in this session.")
    }
    onVisibleChanged: {
        if (!visible) {
            root.forgetTransientBackupState()
            root.anchorCache = ({})
            if (settingsSearchField)
                settingsSearchField.text = ""
            if (root.nameColorPickerRef)
                root.nameColorPickerRef.open = false
        } else {
            root.scheduleSectionWarming()
            Qt.callLater(root.ensurePageFocus)
        }
    }
    property bool shortcutRowsBuilt: false
    Timer {
        interval: 1500
        running: !root.shortcutRowsBuilt
        onTriggered: root.shortcutRowsBuilt = true
    }
    onSectionChanged: {
        root.anchorCache = ({})
        sectionBuildTimer.restart()
        if (root.keptSections.indexOf(root.section) < 0)
            root.keptSections = root.keptSections.concat([root.section])
        if (root.section === "shortcuts")
            root.shortcutRowsBuilt = true
        root.setOutlineExpanded(root.section, true)
        root.forgetTransientBackupState()
        root.outlinePinned = -1
        root.scheduleOutlineRefresh()
    }

    property bool showRecoveryDiagnostics: false
    property bool storedMediaClearing: false
    property string storedMediaStatus: ""
    property var storedMediaClearOp: 0
    property string storedMediaClearAccount: ""
    property string storedMediaClearSession: ""

    function abandonStoredMediaClear() {
        root.storedMediaClearOp = 0
        root.storedMediaClearAccount = ""
        root.storedMediaClearSession = ""
        root.storedMediaClearing = false
        root.storedMediaStatus = ""
    }

    // FontManager, or null. `fonts` is a context property from main.cpp that
    // several suites do not install, and `visible: false` does not stop
    // bindings being created, so every reference goes through this guarded
    // alias.
    readonly property var fontManager:
        (typeof fonts !== "undefined") ? fonts : null

    property string settingsSearchQuery: ""
    readonly property var timelineVisibilityChoices: [
        { label: qsTr("Show"), value: 0 },
        { label: qsTr("On hover"), value: 1 },
        { label: qsTr("Hide"), value: 2 }
    ]
    // One row per file in data/sounds; SoundRegistry resolves each to the
    // user's converted copy or the bundled WAV.
    readonly property var soundEventChoices: [
        { event: "message", label: qsTr("Message notification") },
        { event: "mention", label: qsTr("Mention") },
        { event: "ring", label: qsTr("Incoming call ring") },
        { event: "call-waiting", label: qsTr("Call waiting") },
        { event: "ringback", label: qsTr("Outgoing call ringback") },
        { event: "join", label: qsTr("Someone joined a call") },
        { event: "leave", label: qsTr("Someone left a call") },
        { event: "connected", label: qsTr("Call connected") },
        { event: "disconnected", label: qsTr("Call disconnected") },
        { event: "ended", label: qsTr("Call ended") },
        { event: "mute", label: qsTr("Microphone muted") },
        { event: "unmute", label: qsTr("Microphone unmuted") },
        { event: "deafen", label: qsTr("Deafened") },
        { event: "undeafen", label: qsTr("Undeafened") },
        { event: "hand-raised", label: qsTr("Hand raised") },
        { event: "share-start", label: qsTr("Screen share started") },
        { event: "share-stop", label: qsTr("Screen share stopped") }
    ]
    property string soundImportError: ""
    property int soundImportRequest: -1
    readonly property var baseSearchIndex: [
        { title: qsTr("Account"), keywords: QT_TR_NOOP("account profile"),
          section: "account", breadcrumb: qsTr("Account"),
          anchor: "accountIdentityCard" },
        { title: qsTr("About you"),
          keywords: QT_TR_NOOP("about you bio biography profile note status description"),
          section: "account", breadcrumb: qsTr("Account"),
          anchor: "ownBioSection" },
        { title: qsTr("Change password"),
          keywords: QT_TR_NOOP("password change account security"),
          section: "account", breadcrumb: qsTr("Account"),
          anchor: "changePasswordCard" },
        { title: qsTr("Network and proxy"),
          keywords: QT_TR_NOOP("network proxy socks http connection tor"),
          section: "account", breadcrumb: qsTr("Account"),
          anchor: "networkRouteCard" },
        { title: qsTr("Homeserver"), keywords: QT_TR_NOOP("homeserver server url"),
          section: "account", breadcrumb: qsTr("Account"),
          anchor: "homeserverField" },
        { title: qsTr("Start minimized"), keywords: QT_TR_NOOP("startup minimized"),
          section: "account", breadcrumb: qsTr("Account · Startup"),
          anchor: "startMinimizedCheck" },

        { title: qsTr("Theme"),
          keywords: QT_TR_NOOP("theme moss indigo teal light dark graphite midnight nordic purple warm"),
          section: "appearance", breadcrumb: qsTr("Appearance"),
          anchor: "featuredThemeFlow" },
        { title: qsTr("Match system light/dark"),
          keywords: QT_TR_NOOP("match system auto theme"), section: "appearance",
          breadcrumb: qsTr("Appearance · Theme"), control: "matchSystem",
          anchor: "matchSystemSwitch" },
        { title: qsTr("Layout preset"),
          keywords: QT_TR_NOOP("layout preset nheko compact density dense lightning "
                         + "one click"),
          section: "layout", breadcrumb: qsTr("Layout · Messages and threads"),
          anchor: "layoutPresetControl" },
        { title: qsTr("Starter layouts"),
          keywords: QT_TR_NOOP("starter layout goal preset compact chat community "
                         + "focused reading calls get started new"),
          section: "layout", breadcrumb: qsTr("Layout · Messages and threads"),
          anchor: "starterLayoutsCard" },
        { title: qsTr("Message layout"),
          keywords: QT_TR_NOOP("message layout modern bubbles compact small avatars"),
          section: "layout", breadcrumb: qsTr("Layout · Messages and threads"),
          control: "messageLayout",
          anchor: "messageLayoutControl" },
        { title: qsTr("Use bubbles in"),
          keywords: QT_TR_NOOP("bubbles bubble scope direct messages private public "
                         + "group rooms all rooms"),
          section: "layout", breadcrumb: qsTr("Layout · Messages and threads"),
          anchor: "bubbleScopeCombo" },
        { title: qsTr("Thread style"),
          keywords: QT_TR_NOOP("thread threads style panel inline nheko element interleaved"),
          section: "layout", breadcrumb: qsTr("Layout · Messages and threads"),
          anchor: "threadStyleControl" },
        { title: qsTr("Threads open in"),
          keywords: QT_TR_NOOP("thread threads open placement main view side panel "
                         + "column full width nheko element"),
          section: "layout", breadcrumb: qsTr("Layout · Messages and threads"),
          anchor: "threadPlacementControl" },
        { title: qsTr("Collapse the thread's first message"),
          keywords: QT_TR_NOOP("thread threads root first message original header card "
                         + "collapse collapsed compact one line expand"),
          section: "layout", breadcrumb: qsTr("Layout · Messages and threads"),
          control: "threadRootCollapsed",
          anchor: "threadRootCollapsedCheck" },
        { title: qsTr("Message spacing"),
          keywords: QT_TR_NOOP("message spacing density compact cozy roomy gap padding"),
          section: "layout", breadcrumb: qsTr("Layout · Messages and threads"),
          anchor: "messageSpacingControl" },
        { title: qsTr("Chat background"),
          keywords: QT_TR_NOOP("chat background wallpaper picture image photo backdrop "
                         + "room conversation own set custom others shared hide"),
          section: "appearance",
          breadcrumb: qsTr("Appearance · Background and depth"),
          anchor: "chatBackgroundSettingsSection" },
        { title: qsTr("Gradients"),
          keywords: QT_TR_NOOP("gradient gradients linear radial fade glow two-tone "
                         + "colour color custom theme background room list "
                         + "rail surface"),
          section: "appearance",
          breadcrumb: qsTr("Appearance · Custom colours and gradients"),
          anchor: "customThemeGradientButton" },
        { title: qsTr("Custom theme"),
          keywords: QT_TR_NOOP("custom theme own colours colors palette editor "
                         + "create make build accent"),
          section: "appearance",
          breadcrumb: qsTr("Appearance · Custom colours and gradients"),
          anchor: "customThemeRow" },
        { title: qsTr("Depth"),
          keywords: QT_TR_NOOP("depth gradient shading shadow flat surfaces 3d"),
          section: "appearance",
          breadcrumb: qsTr("Appearance · Background and depth"),
          anchor: "surfaceDepthControl" },
        { title: qsTr("Spaces rail depth"),
          keywords: QT_TR_NOOP("spaces rail depth space bar sidebar nesting regions "
                         + "classic old style flat tint indent"),
          section: "layout",
          breadcrumb: qsTr("Layout · Room list and panels"),
          control: "spacesRailDepth",
          anchor: "spacesRailDepthControl" },
        { title: qsTr("Text size"), keywords: QT_TR_NOOP("text size font scale"),
          section: "appearance", breadcrumb: qsTr("Appearance"),
          anchor: "textScaleSlider" },
        { title: qsTr("Interface zoom"),
          keywords: QT_TR_NOOP("interface zoom scale bigger ui size"),
          section: "appearance", breadcrumb: qsTr("Appearance"),
          anchor: "interfaceZoomSlider" },
        { title: qsTr("Text rendering"),
          keywords: QT_TR_NOOP("text rendering anti-aliasing antialiasing aliasing "
                         + "smooth hinting font native blurry fuzzy sharp "
                         + "subpixel fontconfig"),
          section: "appearance", breadcrumb: qsTr("Appearance"),
          anchor: "textRenderingCombo" },
        { title: qsTr("Font"), keywords: QT_TR_NOOP("font family typeface"),
          section: "appearance", breadcrumb: qsTr("Appearance"),
          anchor: "uiFontSelector" },
        { title: qsTr("Code font"),
          keywords: QT_TR_NOOP("code font monospace mono fixed width typeface"),
          section: "appearance", breadcrumb: qsTr("Appearance · Font"),
          anchor: "monoFontCombo" },
        { title: qsTr("Your own fonts"),
          keywords: QT_TR_NOOP("import font file ttf otf install custom typeface"),
          section: "appearance", breadcrumb: qsTr("Appearance · Font"),
          anchor: "importedFontCard" },
        { title: qsTr("Language"), keywords: QT_TR_NOOP("language locale"),
          section: "appearance", breadcrumb: qsTr("Appearance"),
          anchor: "languageCombo" },
        { title: qsTr("Show room activity"),
          keywords: QT_TR_NOOP("room activity membership joins leaves profile routine"),
          section: "chat", breadcrumb: qsTr("Chat · Timeline"),
          control: "showRoomActivity",
          anchor: "showRoomActivityCheck" },
        { title: qsTr("Mouse-wheel speed"),
          keywords: QT_TR_NOOP("wheel speed scroll timeline"), section: "chat",
          breadcrumb: qsTr("Chat · Timeline"),
          anchor: "timelineWheelSpeedCombo" },
        { title: qsTr("When returning to a conversation"),
          keywords: QT_TR_NOOP("return reopen room position latest selected message "
                         + "reading restore remember scroll"),
          section: "chat", breadcrumb: qsTr("Chat · Timeline"),
          anchor: "conversationReturnCombo" },
        { title: qsTr("Show the message selection outline when returning"),
          keywords: QT_TR_NOOP("selection outline highlight return reopen keyboard"),
          section: "chat", breadcrumb: qsTr("Chat · Timeline"),
          anchor: "showSelectionOnReturnCheck" },
        { title: qsTr("Select the destination after keyboard reply jumps"),
          keywords: "",
          section: "chat", breadcrumb: qsTr("Chat · Replying"),
          anchor: "selectReplyJumpTargetCheck" },
        { title: qsTr("Skip the replies popup when there is only one reply"),
          keywords: "",
          section: "chat", breadcrumb: qsTr("Chat · Replying"),
          anchor: "skipSingleReplyPickerCheck" },
        { title: qsTr("Joins, leaves and invites"),
          keywords: QT_TR_NOOP("membership join leave invite kick ban activity hide"),
          section: "chat", breadcrumb: qsTr("Chat · Timeline"),
          control: "showMembershipEvents",
          anchor: "showMembershipEventsCheck" },
        { title: qsTr("Display name and avatar changes"),
          keywords: QT_TR_NOOP("profile change display name avatar activity hide"),
          section: "chat", breadcrumb: qsTr("Chat · Timeline"),
          control: "showProfileChangeEvents",
          anchor: "showProfileChangeEventsCheck" },
        { title: qsTr("Show hidden events"),
          keywords: QT_TR_NOOP("hidden events unsupported unknown debug developer state"),
          section: "chat", breadcrumb: qsTr("Chat · Timeline"),
          control: "showHiddenEvents",
          anchor: "showHiddenEventsCheck" },
        { title: qsTr("Show a placeholder for removed messages"),
          keywords: QT_TR_NOOP("removed deleted redacted redaction message placeholder hide"),
          section: "chat", breadcrumb: qsTr("Chat · Timeline"),
          control: "showRedactions",
          anchor: "showRedactionsCheck" },
        { title: qsTr("Collapse media and link embeds"),
          keywords: QT_TR_NOOP("embed embeds collapse collapsed compact single line "
                         + "clutter declutter media image picture gif sticker "
                         + "video audio voice file attachment link preview "
                         + "expand arrow"),
          section: "chat", breadcrumb: qsTr("Chat · Timeline"),
          control: "collapseEmbeds",
          anchor: "collapseEmbedsCheck" },
        { title: qsTr("Avatars in messages"),
          keywords: QT_TR_NOOP("avatar avatars picture profile sender hide hover "
                         + "gutter declutter"),
          section: "chat", breadcrumb: qsTr("Chat · Timeline"),
          anchor: "timelineAvatarsCombo" },
        { title: qsTr("Reactions"),
          keywords: QT_TR_NOOP("reaction reactions emoji chips hide hover declutter"),
          section: "chat", breadcrumb: qsTr("Chat · Timeline"),
          anchor: "timelineReactionsCombo" },
        { title: qsTr("Read receipts"),
          keywords: QT_TR_NOOP("read receipts seen faces avatars hide hover declutter"),
          section: "chat", breadcrumb: qsTr("Chat · Timeline"),
          anchor: "timelineReadReceiptsCombo" },
        { title: qsTr("Message actions on hover"),
          keywords: QT_TR_NOOP("message actions hover bar toolbar react reply thread "
                         + "popup hide declutter irc"),
          section: "chat", breadcrumb: qsTr("Chat · Timeline"),
          anchor: "timelineMessageActionsCombo" },
        { title: qsTr("Show emoji-only messages large"),
          keywords: QT_TR_NOOP("big large emoji jumbo size"),
          section: "chat", breadcrumb: qsTr("Chat · Timeline"),
          control: "largeEmoji",
          anchor: "largeEmojiCheck" },
        { title: qsTr("Go to the newest message when I send"),
          keywords: QT_TR_NOOP("send jump scroll bottom latest newest stay place history"),
          section: "chat", breadcrumb: qsTr("Chat · Timeline"),
          control: "jumpToNewestOnSend",
          anchor: "jumpToNewestOnSendCheck" },
        { title: qsTr("Reduce motion"),
          keywords: QT_TR_NOOP("reduced motion animation accessibility vestibular"),
          section: "appearance",
          breadcrumb: qsTr("Appearance · Motion and time"),
          control: "reducedMotion",
          anchor: "reducedMotionCheck" },
        { title: qsTr("Animated images"),
          keywords: QT_TR_NOOP("gif gifs autoplay animated animation avatar avatars "
                         + "banner sticker stickers emoji webp background play "
                         + "hover pause stop focus cpu battery resources"),
          section: "appearance",
          breadcrumb: qsTr("Appearance · Motion and time"),
          anchor: "gifAutoplayCombo" },
        { title: qsTr("Increase contrast"),
          keywords: QT_TR_NOOP("high contrast accessibility borders text readable vision"),
          section: "appearance",
          breadcrumb: qsTr("Appearance · Accessibility"),
          anchor: "highContrastCheck" },
        { title: qsTr("Low vision preset"),
          keywords: QT_TR_NOOP("low vision accessibility large text scale contrast "
                         + "underlined links focus ring grayscale colour blind"),
          section: "appearance",
          breadcrumb: qsTr("Appearance · Accessibility"),
          control: "lowVision",
          anchor: "lowVisionCheck" },
        { title: qsTr("Focus mode"),
          keywords: QT_TR_NOOP("focus mode calm distraction concentration one conversation "
                         + "pause notifications reduce motion accessibility"),
          section: "appearance",
          breadcrumb: qsTr("Appearance · Accessibility"),
          control: "focusMode",
          anchor: "focusModeCheck" },
        { title: qsTr("Always underline links"),
          keywords: QT_TR_NOOP("underline links mentions accessibility colour blind"),
          section: "appearance",
          breadcrumb: qsTr("Appearance · Accessibility"),
          anchor: "underlineLinksCheck" },
        { title: qsTr("Name colour readability"),
          keywords: QT_TR_NOOP("name color colour contrast sender readable strong weak off"),
          section: "appearance",
          breadcrumb: qsTr("Appearance · Accessibility"),
          anchor: "nameColorCorrectionControl" },
        { title: qsTr("Show profile colours from other users"),
          keywords: QT_TR_NOOP("profile card colour color background name sable theme"),
          section: "appearance",
          breadcrumb: qsTr("Appearance · Accessibility"),
          anchor: "showProfileColorsCheck" },
        { title: qsTr("Disable cursor blinking"),
          keywords: QT_TR_NOOP("text cursor caret blink steady accessibility"),
          section: "appearance",
          breadcrumb: qsTr("Appearance · Motion and time"),
          anchor: "disableCursorBlinkCheck" },
        { title: qsTr("Smooth scrolling"),
          keywords: QT_TR_NOOP("smooth scrolling scroll wheel glide animation instant jumpy mouse"),
          section: "appearance",
          breadcrumb: qsTr("Appearance · Motion and time"),
          control: "smoothScrolling",
          anchor: "smoothScrollingCheck" },
        { title: qsTr("Always show scrollbars"),
          keywords: QT_TR_NOOP("scrollbar scrollbars scroll bar always visible show hide "
                         + "overlay fade thin accessibility"),
          section: "appearance",
          breadcrumb: qsTr("Appearance · Motion and time"),
          control: "alwaysShowScrollbars",
          anchor: "alwaysShowScrollbarsCheck" },
        { title: qsTr("Clock"),
          keywords: QT_TR_NOOP("clock 24 hour time format am pm timestamp"),
          section: "appearance",
          breadcrumb: qsTr("Appearance · Motion and time"),
          anchor: "clockFormatCombo" },
        { title: qsTr("Show Space banners"),
          keywords: QT_TR_NOOP("space banner header image hide show"),
          section: "layout", breadcrumb: qsTr("Layout · Room list and panels"),
          control: "spaceBannersVisible",
          anchor: "spaceBannersVisibleCheck" },
        { title: qsTr("Show bridge badges in the room list"),
          keywords: QT_TR_NOOP("bridge network badge chip tag whatsapp rcs sms telegram room list hide"),
          section: "layout", breadcrumb: qsTr("Layout · Room list and panels"),
          anchor: "showBridgeBadgesCheck" },
        { title: qsTr("Compact room list"),
          keywords: QT_TR_NOOP("room list compact one line preview last message hide dense"),
          section: "layout", breadcrumb: qsTr("Layout · Room list and panels"),
          anchor: "compactRoomListCheck" },
        { title: qsTr("Conversation list width"),
          keywords: QT_TR_NOOP("room list width panel size sidebar"),
          section: "layout", breadcrumb: qsTr("Layout · Room list and panels"),
          anchor: "roomListWidthSlider" },
        { title: qsTr("Keep the room list still while I use it"),
          keywords: QT_TR_NOOP("room list order sort reorder jump move still hold "
                         + "freeze stable recent activity conversation list "
                         + "sidebar channels new message"),
          section: "layout", breadcrumb: qsTr("Layout · Room list and panels"),
          control: "keepRoomListOrderStill",
          anchor: "keepRoomListOrderStillCheck" },
        { title: qsTr("Keep running in the tray"),
          keywords: QT_TR_NOOP("tray system tray minimize close background icon "
                         + "taskbar quit close to tray menu bar"),
          section: "layout", breadcrumb: qsTr("Layout · System tray"),
          anchor: "closeToTrayCheck", requiresTray: true },
        { title: qsTr("Start in the tray"),
          keywords: QT_TR_NOOP("tray start startup minimized background icon "
                         + "menu bar hidden"),
          section: "layout", breadcrumb: qsTr("Layout · System tray"),
          anchor: "startInTrayCheck", requiresTray: true },
        { title: qsTr("Side panel width"),
          keywords: QT_TR_NOOP("side panel width members threads size"),
          section: "layout", breadcrumb: qsTr("Layout · Room list and panels"),
          anchor: "sidePanelWidthSlider" },
        { title: qsTr("Enter starts a new line"),
          keywords: QT_TR_NOOP("enter newline send composer message box return"),
          section: "chat", breadcrumb: qsTr("Chat · Message box"),
          control: "enterInsertsNewline",
          anchor: "enterInsertsNewlineCheck" },
        { title: qsTr("Undo send delay"),
          keywords: QT_TR_NOOP("undo send grace delay cancel take back recall "
                               + "composer message box seconds"),
          section: "chat", breadcrumb: qsTr("Chat · Message box"),
          anchor: "undoSendCombo" },
        { title: qsTr("Vim-style editing in the composer"),
          keywords: QT_TR_NOOP("vim modal normal insert mode keys editor composer "
                         + "message box hjkl"),
          section: "chat", breadcrumb: qsTr("Chat · Message box"),
          control: "vimComposer",
          anchor: "vimComposerCheck" },
        { title: qsTr("Show the Vim mode badge"),
          keywords: QT_TR_NOOP("vim insert normal mode badge indicator cursor "
                         + "block bar message box"),
          section: "chat", breadcrumb: qsTr("Chat · Message box"),
          control: "vimShowModeBadge",
          anchor: "vimShowModeBadgeCheck" },
        { title: qsTr("Show which account you're sending from"),
          keywords: QT_TR_NOOP("account cue avatar sending from identity signed in "
                         + "multiple accounts composer message box"),
          section: "chat", breadcrumb: qsTr("Chat · Message box"),
          control: "showAccountCue",
          anchor: "showAccountCueCheck" },
        { title: qsTr("Send text with an attachment as its caption"),
          keywords: QT_TR_NOOP("caption attachment upload text description"),
          section: "chat", breadcrumb: qsTr("Chat · Message box"),
          control: "sendTextAsCaption",
          anchor: "sendTextAsCaptionCheck" },
        { title: qsTr("Emoji and sticker packs"),
          keywords: QT_TR_NOOP("emoji sticker pack custom emote use everywhere "
                         + "room space export import zip share"),
          section: "chat",
          breadcrumb: qsTr("Chat · Emoji and sticker packs"),
          anchor: "stickerPacksSettings" },
        { title: qsTr("Convert :shortcode: to emoji"),
          keywords: QT_TR_NOOP("emoji shortcode colon convert autoconvert "
                         + "auto-convert thumbsup smiley slack discord"),
          section: "chat", breadcrumb: qsTr("Chat · Message box"),
          control: "emojiShortcodeAutoConvert",
          anchor: "emojiShortcodeAutoConvertCheck" },
        { title: qsTr("Message box buttons"),
          keywords: QT_TR_NOOP("composer buttons hide show emoji gif sticker stickers "
                         + "voice microphone formatting schedule send later "
                         + "declutter simplify"),
          section: "chat", breadcrumb: qsTr("Chat · Message box"),
          anchor: "composerButtonsHeading" },
        { title: qsTr("Check spelling as you type"),
          keywords: QT_TR_NOOP("spell spelling checker dictionary typo underline language"),
          section: "chat", breadcrumb: qsTr("Chat · Message box"),
          anchor: "spellCheckEnabledCheck" },
        { title: qsTr("Spelling language"),
          keywords: QT_TR_NOOP("spell spelling language dictionary automatic system"),
          section: "chat", breadcrumb: qsTr("Chat · Message box"),
          anchor: "spellLanguageCombo" },
        { title: qsTr("Also check"),
          keywords: QT_TR_NOOP("spell spelling languages several multiple second extra dictionary bilingual"),
          section: "chat", breadcrumb: qsTr("Chat · Message box"),
          anchor: "spellExtraLanguageCombo" },
        { title: qsTr("Correct obvious typos as you type"),
          keywords: QT_TR_NOOP("autocorrect auto correct autocorrection typo fix replace capital"),
          section: "chat", breadcrumb: qsTr("Chat · Message box"),
          anchor: "autocorrectCheck" },
        { title: qsTr("Personal dictionary"),
          keywords: QT_TR_NOOP("spell spelling dictionary personal words added learned remove"),
          section: "chat", breadcrumb: qsTr("Chat · Message box"),
          anchor: "personalDictionaryHeading" },

        { title: qsTr("Stream Info"),
          keywords: QT_TR_NOOP("call video screen share codec encoder bitrate FPS debug overlay"),
          section: "shortcuts", breadcrumb: qsTr("Keyboard shortcuts"),
          anchor: "shortcutsHeading" },
        { title: qsTr("Keyboard shortcuts"),
          keywords: QT_TR_NOOP("keyboard shortcut shortcuts key keys binding rebind hotkey"),
          section: "shortcuts", breadcrumb: qsTr("Keyboard shortcuts"),
          anchor: "shortcutsHeading" },
        { title: qsTr("Use call keys from any window"),
          keywords: QT_TR_NOOP("call keys global shortcuts mute deafen leave hotkey desktop portal"),
          section: "shortcuts", breadcrumb: qsTr("Keyboard shortcuts"),
          anchor: "globalShortcutsCheck", platform: "linux" },
        { title: qsTr("Reset all shortcuts"),
          keywords: QT_TR_NOOP("reset shortcuts default keys"),
          section: "shortcuts", breadcrumb: qsTr("Keyboard shortcuts"),
          anchor: "shortcutResetAllButton" },
        { title: qsTr("Bold, italic and code keys"),
          keywords: QT_TR_NOOP("bold italic strikethrough code quote list formatting keys"),
          section: "shortcuts",
          breadcrumb: qsTr("Keyboard shortcuts · Message formatting"),
          anchor: "shortcutRow_composer.bold" },
        { title: qsTr("Send to the selected message's thread"),
          keywords: QT_TR_NOOP("inline threads composer target send keyboard shortcut"),
          section: "shortcuts", breadcrumb: qsTr("Keyboard shortcuts · Threads"),
          anchor: "shortcutRow_thread.targetSelectedMessage" },
        { title: qsTr("Send to the room instead of a thread"),
          keywords: QT_TR_NOOP("inline threads reset composer target room keyboard shortcut"),
          section: "shortcuts", breadcrumb: qsTr("Keyboard shortcuts · Threads"),
          anchor: "shortcutRow_thread.resetComposerTarget" },
        { title: qsTr("Reserved keys"),
          keywords: QT_TR_NOOP("esc escape reserved keys close thread find bar "
                         + "room information settings"),
          section: "shortcuts", breadcrumb: qsTr("Keyboard shortcuts"),
          anchor: "shortcutReservedKeysHelp" },
        { title: qsTr("Close the thread"),
          keywords: QT_TR_NOOP("close thread panel side view shortcut"),
          section: "shortcuts", breadcrumb: qsTr("Keyboard shortcuts"),
          anchor: "shortcutRow_thread.close" },

        { title: qsTr("Microphone"),
          keywords: QT_TR_NOOP("microphone mic input device voice call audio sound"),
          section: "sound",
          breadcrumb: qsTr("Sound & video · Microphone"),
          control: "callDevice_microphone",
          anchor: "callDevice_microphone" },
        { title: qsTr("Microphone volume"),
          keywords: QT_TR_NOOP("microphone volume gain mic input level loud quiet boost amplify sound"),
          section: "sound",
          breadcrumb: qsTr("Sound & video · Microphone"),
          anchor: "microphoneGainSlider" },
        { title: qsTr("Microphone test"),
          keywords: QT_TR_NOOP("microphone mic test check try level meter hear "
                         + "myself yourself echo loopback working"),
          section: "sound",
          breadcrumb: qsTr("Sound & video · Microphone"),
          anchor: "microphoneTestSection" },
        { title: qsTr("Noise suppression"),
          keywords: QT_TR_NOOP("noise suppression cancellation denoise background "
                         + "microphone mic fan keyboard"),
          section: "sound",
          breadcrumb: qsTr("Sound & video · Microphone"),
          anchor: "soundNoiseSuppressionRow" },
        { title: qsTr("Output device"),
          keywords: QT_TR_NOOP("speaker output headphones headset device voice call audio sound"),
          section: "sound",
          breadcrumb: qsTr("Sound & video · Output"),
          control: "callDevice_speaker",
          anchor: "callDevice_speaker" },
        { title: qsTr("Media playback volume"),
          keywords: QT_TR_NOOP("volume sound audio video voice message playback level media loud"),
          section: "sound",
          breadcrumb: qsTr("Sound & video · Media"),
          anchor: "mediaVolumeSettingSlider" },
        { title: qsTr("Audio player position"),
          keywords: QT_TR_NOOP("audio player voice message music now playing strip dock docked pop out floating mini player"),
          section: "sound",
          breadcrumb: qsTr("Sound & video · Media"),
          anchor: "voicePlayerDockedCheck" },
        { title: qsTr("Pause on audio output loss"),
          keywords: QT_TR_NOOP("headphones disconnect output device privacy pause "
                         + "speakers bluetooth unplug audio output loss"),
          section: "sound",
          breadcrumb: qsTr("Sound & video · Media playback"),
          anchor: "pauseOnDeviceLossCheck" },
        { title: qsTr("Voice message listening"),
          keywords: QT_TR_NOOP("silence skip skip silence voice message volume level "
                         + "loudness quiet speech listening"),
          section: "sound",
          breadcrumb: qsTr("Sound & video · Media playback"),
          anchor: "voiceSkipSilenceCheck" },
        { title: qsTr("Album art"),
          keywords: QT_TR_NOOP("album art cover artwork audio file music big large square compact"),
          section: "sound",
          breadcrumb: qsTr("Sound & video · Media playback"),
          anchor: "albumArtStyleCombo" },
        { title: qsTr("Camera"),
          keywords: QT_TR_NOOP("camera webcam video device call"),
          section: "sound",
          breadcrumb: qsTr("Sound & video · Camera"),
          control: "callDevice_camera",
          anchor: "callDevice_camera" },
        { title: qsTr("Camera resolution"),
          keywords: QT_TR_NOOP("camera resolution quality webcam video call"),
          section: "sound",
          breadcrumb: qsTr("Sound & video · Quality"),
          anchor: "cameraResolutionRow" },
        { title: qsTr("Screen share resolution"),
          keywords: QT_TR_NOOP("screen share resolution quality sharing call"),
          section: "sound",
          breadcrumb: qsTr("Sound & video · Quality"),
          anchor: "shareResolutionRow" },
        { title: qsTr("Screen share frame rate"),
          keywords: QT_TR_NOOP("screen share frame rate fps quality sharing call"),
          section: "sound",
          breadcrumb: qsTr("Sound & video · Quality"),
          anchor: "shareFrameRateRow" },
        { title: qsTr("Screen share bitrate limit"),
          keywords: QT_TR_NOOP("screen share bitrate limit kbps mbps quality sharing bandwidth call"),
          section: "sound",
          breadcrumb: qsTr("Sound & video · Quality"),
          anchor: "shareBitrateRow" },
        { title: qsTr("Call sounds"),
          keywords: QT_TR_NOOP("call sounds join leave mute deafen unmute screen share hand chime beep effects"),
          section: "sound",
          breadcrumb: qsTr("Sound & video · Call sounds"),
          anchor: "callSoundsEnabledCheck" },
        { title: qsTr("Custom sound files"),
          keywords: QT_TR_NOOP("custom sound sounds replace file ringtone message mention "
                         + "notification wav mp3 flac ogg opus m4a aiff"),
          section: "sound",
          breadcrumb: qsTr("Sound & video · Sounds"),
          anchor: "soundEventList" },
        { title: qsTr("Ringer volume"),
          keywords: QT_TR_NOOP("ringer ringtone ring volume incoming call loud"),
          section: "sound",
          breadcrumb: qsTr("Sound & video · Call sounds"),
          anchor: "ringerVolumeSlider" },
        { title: qsTr("Float the call when Lightning is minimised"),
          keywords: QT_TR_NOOP("float picture in picture pip call window minimised"),
          section: "sound",
          breadcrumb: qsTr("Sound & video · Calls"),
          anchor: "callPictureInPictureCheck" },
        { title: qsTr("Ring for incoming voice calls"),
          keywords: QT_TR_NOOP("ring ringer ringtone sound incoming call alert"),
          section: "notifications", breadcrumb: qsTr("Notifications"),
          anchor: "ringForCallsCheck" },
        { title: qsTr("Desktop notifications"),
          keywords: QT_TR_NOOP("notifications desktop enable"),
          section: "notifications", breadcrumb: qsTr("Notifications"),
          control: "notificationsEnabled",
          anchor: "notificationsEnabledCheck" },
        { title: qsTr("Unread dot"),
          keywords: QT_TR_NOOP("unread dot badge indicator room list bold "
                         + "muted mentions hide"),
          section: "notifications", breadcrumb: qsTr("Notifications"),
          anchor: "unreadDotModeCombo" },
        { title: qsTr("Mark all rooms read automatically"),
          keywords: QT_TR_NOOP("mark all read automatically auto timer interval "
                         + "minutes unread clear"),
          section: "notifications", breadcrumb: qsTr("Notifications"),
          anchor: "autoMarkReadCombo" },
        { title: qsTr("Notification preview"),
          keywords: QT_TR_NOOP("notification preview privacy sender message"),
          section: "notifications", breadcrumb: qsTr("Notifications"),
          anchor: "notificationPreviewCombo" },

        { title: qsTr("Notification preview in encrypted rooms"),
          keywords: QT_TR_NOOP("notification preview encrypted body privacy hide message text"),
          section: "notifications",
          breadcrumb: qsTr("Notifications"),
          anchor: "notificationPreviewEncryptedCombo" },
        { title: qsTr("Notification sound"),
          keywords: QT_TR_NOOP("notification sound mute"), section: "notifications",
          breadcrumb: qsTr("Notifications"),
          anchor: "notificationSoundCombo" },
        { title: qsTr("Notification sound style and volume"),
          keywords: QT_TR_NOOP("notification sound chime lightning system default "
                         + "volume mention test"),
          section: "notifications",
          breadcrumb: qsTr("Notifications"),
          anchor: "notificationSoundSourceCombo" },
        { title: qsTr("Muted people"),
          keywords: QT_TR_NOOP("mute muted people person users senders silence "
                         + "no notifications from user"),
          section: "notifications", breadcrumb: qsTr("Notifications"),
          anchor: "mutedPeopleCard" },
        { title: qsTr("Mute all notifications"),
          keywords: QT_TR_NOOP("mute all silence everything pause notifications "
                         + "push rules account"),
          section: "notifications",
          breadcrumb: qsTr("Notifications · Account notification rules"),
          anchor: "pushMasterMuteSwitch" },
        { title: qsTr("Default alerts"),
          keywords: QT_TR_NOOP("default alerts direct messages rooms all messages "
                         + "mentions only push rules"),
          section: "notifications",
          breadcrumb: qsTr("Notifications · Account notification rules"),
          anchor: "pushDmDefaultCombo" },
        { title: qsTr("Mentions"),
          keywords: QT_TR_NOOP("mention mentions @room user id display name "
                         + "username highlight alert"),
          section: "notifications",
          breadcrumb: qsTr("Notifications · Account notification rules"),
          anchor: "pushMentionUserIdCombo" },
        { title: qsTr("Keywords"),
          keywords: QT_TR_NOOP("keyword keywords word notify when someone says "
                         + "push rules"),
          section: "notifications",
          breadcrumb: qsTr("Notifications · Account notification rules"),
          anchor: "pushKeywordField" },
        { title: qsTr("Other events"),
          keywords: QT_TR_NOOP("other events reactions invitations invites bots "
                         + "bot notices"),
          section: "notifications",
          breadcrumb: qsTr("Notifications · Account notification rules"),
          anchor: "pushEventReactionsCombo" },
        { title: qsTr("Not getting notifications?"),
          keywords: QT_TR_NOOP("troubleshoot troubleshooter not getting notifications "
                         + "missing no notification test check"),
          section: "notifications",
          breadcrumb: qsTr("Notifications · Account notification rules"),
          anchor: "troubleshooterRunButton" },

        { title: qsTr("App lock"),
          keywords: QT_TR_NOOP("app lock passcode pin unlock idle timeout "
                         + "screen privacy"),
          section: "privacy",
          breadcrumb: qsTr("Privacy & security · App lock"),
          anchor: "appLockState" },
        { title: qsTr("Lock now"),
          keywords: QT_TR_NOOP("app lock passcode lock screen now"),
          section: "privacy",
          breadcrumb: qsTr("Privacy & security · App lock"),
          anchor: "appLockState" },
        { title: qsTr("Only exchange messages with verified devices"),
          keywords: QT_TR_NOOP("invisible crypto msc4153 cross-signed verified "
                         + "device trust insecure exclude encryption"),
          section: "privacy",
          breadcrumb: qsTr("Privacy & security · Device trust"),
          anchor: "strictDeviceTrustCheck" },

        { title: qsTr("Keep downloaded media on this device"),
          keywords: QT_TR_NOOP("media cache video image picture file download "
                         + "offline storage disk keep clear"),
          section: "privacy",
          breadcrumb: qsTr("Privacy & security · Media kept on this device"),
          anchor: "keepMediaOnDeviceCheck" },

        { title: qsTr("Event cache retention"),
          keywords: QT_TR_NOOP("event cache history disk storage retention "
                         + "days cached messages clear vacuum"),
          section: "privacy",
          breadcrumb: qsTr("Privacy & security · Event cache"),
          anchor: "eventCacheRetentionCombo" },

        { title: qsTr("Download folder"),
          keywords: QT_TR_NOOP("download downloads folder save saved files location "
                         + "directory where"),
          section: "privacy",
          breadcrumb: qsTr("Privacy & security · Downloads"),
          anchor: "downloadFolderLabel" },
        { title: qsTr("Always ask where to save files"),
          keywords: QT_TR_NOOP("download downloads save folder location directory "
                         + "ask where file"),
          section: "privacy",
          breadcrumb: qsTr("Privacy & security · Downloads"),
          anchor: "alwaysAskWhereToSaveCheck" },

        { title: qsTr("Read receipts"),
          keywords: QT_TR_NOOP("read receipt receipts private seen ticks blue "
                         + "m.read.private privacy"),
          section: "privacy",
          breadcrumb: qsTr("Privacy & security · Reading and typing"),
          anchor: "readReceiptModeCombo" },

        { title: qsTr("Let others see when I am typing"),
          keywords: QT_TR_NOOP("typing notice notification composing indicator "
                         + "privacy"),
          section: "privacy",
          breadcrumb: qsTr("Privacy & security · Reading and typing"),
          anchor: "sendTypingCheck" },

        { title: qsTr("Share my online status"),
          keywords: QT_TR_NOOP("presence online idle offline status share"),
          section: "privacy", breadcrumb: qsTr("Privacy & security · Presence"),
          anchor: "sharePresenceCheck" },

        { title: qsTr("Show online status dots"),
          keywords: QT_TR_NOOP("presence online idle offline status dot show hide "
                         + "matrix.org"),
          section: "privacy", breadcrumb: qsTr("Privacy & security · Presence"),
          anchor: "presenceDisplayCombo" },

        { title: qsTr("Ignored users"),
          keywords: QT_TR_NOOP("ignore ignored block user mute person hide"),
          section: "privacy",
          breadcrumb: qsTr("Privacy & security · Ignored users"),
          anchor: "ignoredUsersCard" },
        { title: qsTr("Index encrypted rooms"),
          keywords: QT_TR_NOOP("message search index all rooms history local "
                         + "encrypted older messages backfill"),
          section: "privacy",
          breadcrumb: qsTr("Privacy & security · Message search index"),
          anchor: "indexAllRoomsButton" },
        { title: qsTr("Index older messages in the background"),
          keywords: QT_TR_NOOP("message search index background automatic "
                         + "startup older messages encrypted history"),
          section: "privacy",
          breadcrumb: qsTr("Privacy & security · Message search index"),
          anchor: "backgroundIndexingCheck" },
        { title: qsTr("Sign out other sessions"),
          keywords: QT_TR_NOOP("sessions devices sign out remove device delete"),
          section: "sessions",
          breadcrumb: qsTr("Sessions"),
          anchor: "signOutOtherSessionsButton" },

        { title: qsTr("Automatically load previews in unencrypted rooms"),
          keywords: QT_TR_NOOP("link preview privacy"), section: "privacy",
          breadcrumb: qsTr("Privacy & security · Link previews"),
          control: "autoLoadLinkPreviews",
          anchor: "autoPreviewCheck" },
        { title: qsTr("Allow incoming room invitations"),
          keywords: QT_TR_NOOP("invite invitation block reject spam privacy"),
          section: "privacy",
          breadcrumb: qsTr("Privacy & security · Media previews"),
          anchor: "allowInvitesCheck" },
        { title: qsTr("Show avatars in room invitations"),
          keywords: QT_TR_NOOP("invite invitation avatar picture privacy"),
          section: "privacy",
          breadcrumb: qsTr("Privacy & security · Media previews"),
          anchor: "inviteAvatarsCheck" },
        { title: qsTr("Load previews in encrypted rooms"),
          keywords: QT_TR_NOOP("link preview encrypted"), section: "privacy",
          breadcrumb: qsTr("Privacy & security · Link previews"),
          anchor: "encryptedPreviewCheck" },
        { title: qsTr("Show images and videos from links inline"),
          keywords: QT_TR_NOOP("link preview image video embed inline media player viewer"),
          section: "privacy",
          breadcrumb: qsTr("Privacy & security · Link previews"),
          anchor: "inlineLinkMediaCheck" },
        { title: qsTr("Preload videos and audio"),
          keywords: QT_TR_NOOP("video audio voice preload prefetch download size megabytes data disk instant play"),
          section: "privacy", breadcrumb: qsTr("Privacy & security · Media"),
          anchor: "videoPrefetchCheck" },
        { title: qsTr("Use less data for media"),
          keywords: QT_TR_NOOP("low bandwidth data metered mobile profile media "
                         + "preview animated gif video preload save"),
          section: "privacy", breadcrumb: qsTr("Privacy & security · Media"),
          anchor: "lowBandwidthProfilePane" },
        { title: qsTr("Spoiler blur"),
          keywords: QT_TR_NOOP("spoiler blur hidden image video msc4193"),
          section: "privacy", breadcrumb: qsTr("Privacy & security · Media"),
          anchor: "spoilerBlurSlider" },
        { title: qsTr("Photo details when sending"),
          keywords: QT_TR_NOOP("photo image exif gps location metadata strip remove "
                         + "privacy upload picture camera"),
          section: "privacy", breadcrumb: qsTr("Privacy & security · Media"),
          anchor: "imageMetadataCombo" },
        { title: qsTr("GIF safe search"),
          keywords: QT_TR_NOOP("gif safe search rating"), section: "privacy",
          breadcrumb: qsTr("Privacy & security · GIFs"),
          anchor: "gifRatingCombo" },
        { title: qsTr("Preferred GIF provider"),
          keywords: QT_TR_NOOP("gif provider giphy klipy"), section: "privacy",
          breadcrumb: qsTr("Privacy & security · GIFs"),
          anchor: "gifProviderCombo" },
        { title: qsTr("Store recently used GIFs"),
          keywords: QT_TR_NOOP("gif recents store"), section: "privacy",
          breadcrumb: qsTr("Privacy & security · GIFs"),
          anchor: "starredGifsSummaryLabel" },
        { title: qsTr("Security status"),
          keywords: QT_TR_NOOP("e2ee encryption status cross-signing backup"),
          section: "privacy", breadcrumb: qsTr("Privacy & security"),
          anchor: "cryptoHealthSummary" },
        { title: qsTr("Recovery center"),
          keywords: QT_TR_NOOP("recovery center backup verify verification "
                         + "recovery key credentials keyring"),
          section: "privacy", breadcrumb: qsTr("Privacy & security · Recovery"),
          anchor: "recoveryCenterSection" },
        { title: qsTr("Recovery key or passphrase"),
          keywords: QT_TR_NOOP("recovery key passphrase backup restore"),
          section: "privacy", breadcrumb: qsTr("Privacy & security · Recovery"),
          anchor: "recoveryInputField" },
        { title: qsTr("Import room keys"),
          keywords: QT_TR_NOOP("import room keys export"), section: "privacy",
          breadcrumb: qsTr("Privacy & security · Recovery"),
          anchor: "importRoomKeysHeading" },
        { title: qsTr("Export room keys"),
          keywords: QT_TR_NOOP("export room keys backup file passphrase element"),
          section: "privacy",
          breadcrumb: qsTr("Privacy & security · Recovery"),
          anchor: "exportRoomKeysHeading" },
        { title: qsTr("Danger Zone"),
          keywords: QT_TR_NOOP("reset danger local session"), section: "privacy",
          breadcrumb: qsTr("Privacy & security · Recovery"),
          anchor: "dangerZone" },

        { title: qsTr("Sessions"), keywords: QT_TR_NOOP("sessions devices"),
          section: "sessions", breadcrumb: qsTr("Sessions"),
          anchor: "sessionsHeading" },
        { title: qsTr("Current session"),
          keywords: QT_TR_NOOP("device id session status"), section: "sessions",
          breadcrumb: qsTr("Sessions"),
          anchor: "currentSessionHeading" },
        { title: qsTr("Sign in another device"),
          keywords: QT_TR_NOOP("qr code scan sign in another device phone link "
                         + "msc4108 login"),
          section: "sessions", breadcrumb: qsTr("Sessions"),
          anchor: "qrLoginOpenButton" },

        { title: qsTr("Verify this session"),
          keywords: QT_TR_NOOP("verify verification sas cross-signing"),
          section: "sessions", breadcrumb: qsTr("Sessions"),
          anchor: "verificationStatusCard" },
        { title: qsTr("Get set up on this device"),
          keywords: QT_TR_NOOP("get set up step 1 of 2 trust onboarding "
                         + "verify setup this device"),
          section: "privacy",
          breadcrumb: qsTr("Privacy & security · Device trust"),
          anchor: "trustOnboardingCard" },

        { title: qsTr("Microphone noise suppression"),
          keywords: QT_TR_NOOP("noise suppression cancellation microphone background "
                         + "webrtc rnnoise deepfilternet denoise"),
          section: "labs", breadcrumb: qsTr("Labs"),
          anchor: "noiseSuppressionCard" },
        { title: qsTr("Room tabs"),
          keywords: QT_TR_NOOP("tabs tab rooms open restore remember session thread "
                         + "workspace"),
          section: "labs", breadcrumb: qsTr("Labs"),
          anchor: "roomTabsLabSwitch" },
        { title: qsTr("Run several accounts at once"),
          keywords: QT_TR_NOOP("accounts several multiple background always signed "
                         + "in live keep running switch"),
          section: "labs", breadcrumb: qsTr("Labs"),
          anchor: "labsConcurrentAccountsSwitch" },
        { title: qsTr("Protect storage for new accounts"),
          keywords: QT_TR_NOOP("protect encrypted local storage new accounts "
                         + "fresh stores passphrase vault experimental"),
          section: "labs", breadcrumb: qsTr("Labs"),
          anchor: "labsProtectFreshStoresSwitch" },
        { title: qsTr("Local AI"),
          keywords: QT_TR_NOOP("local ai offline on device transcription ocr "
                         + "translation dictation model download import"),
          section: "labs", breadcrumb: qsTr("Labs"),
          anchor: "localAiMasterSwitch" },
        { title: qsTr("Transcribe voice messages"),
          keywords: QT_TR_NOOP("transcription voice message audio speech whisper"),
          section: "labs", breadcrumb: qsTr("Labs · Local AI"),
          anchor: "localAiMasterSwitch" },
        { title: qsTr("Extract text from images"),
          keywords: QT_TR_NOOP("ocr image text tesseract extract"),
          section: "labs", breadcrumb: qsTr("Labs · Local AI"),
          anchor: "localAiMasterSwitch" },
        { title: qsTr("Translate messages"),
          keywords: QT_TR_NOOP("translation translate language bergamot"),
          section: "labs", breadcrumb: qsTr("Labs · Local AI"),
          anchor: "localAiMasterSwitch" },
        { title: qsTr("Dictation"),
          keywords: QT_TR_NOOP("dictation speech to text microphone voice typing"),
          section: "labs", breadcrumb: qsTr("Labs · Local AI"),
          anchor: "localAiMasterSwitch" },
        { title: qsTr("Summarize messages"),
          keywords: QT_TR_NOOP("summarize summary messages local ai"),
          section: "labs", breadcrumb: qsTr("Labs · Local AI"),
          anchor: "localAiMasterSwitch" },
        { title: qsTr("Remove messages later"),
          keywords: QT_TR_NOOP("delete remove later expiry disappear schedule "
                         + "own messages removal"),
          section: "labs", breadcrumb: qsTr("Labs"),
          anchor: "labsMessageExpirySwitch" },
        { title: qsTr("Game activity"),
          keywords: QT_TR_NOOP("playing game status steam presence activity"),
          section: "labs", breadcrumb: qsTr("Labs"),
          anchor: "gameActivityCard" },
        { title: qsTr("Music activity"),
          keywords: QT_TR_NOOP("listening music spotify song status presence activity"),
          section: "labs", breadcrumb: qsTr("Labs"),
          anchor: "musicActivityCard" },
        { title: qsTr("Backend"), keywords: QT_TR_NOOP("backend rust http mock"),
          section: "labs", breadcrumb: qsTr("Labs"),
          anchor: "labsBackendLine" },
        { title: qsTr("Sync mode"), keywords: QT_TR_NOOP("sync sliding"),
          section: "labs", breadcrumb: qsTr("Labs"),
          anchor: "labsSyncModeLine" },
        { title: qsTr("Connection"), keywords: QT_TR_NOOP("connection status"),
          section: "labs", breadcrumb: qsTr("Labs"),
          anchor: "labsConnectionLine" },
        { title: qsTr("Refresh current room"),
          keywords: QT_TR_NOOP("refresh reload timeline"), section: "labs",
          breadcrumb: qsTr("Labs"),
          anchor: "labsRefreshRoomButton" },

        { title: qsTr("Export and import settings"),
          keywords: QT_TR_NOOP("export import backup settings file restore"),
          section: "account", breadcrumb: qsTr("Account · Settings file"),
          anchor: "settingsFileCard" },
        { title: qsTr("Sync settings across your devices"),
          keywords: QT_TR_NOOP("sync settings devices account data backup"),
          section: "account", breadcrumb: qsTr("Account · Sync"),
          anchor: "settingsSyncCard" },

        { title: qsTr("Back up this account"),
          keywords: QT_TR_NOOP("recovery bundle room keys backup restore passphrase encrypted history"),
          section: "privacy", breadcrumb: qsTr("Privacy & security · Recovery bundle"),
          anchor: "recoveryBundleCard" },
        { title: qsTr("Local storage passphrase"),
          keywords: QT_TR_NOOP("storage passphrase vault unlock enroll keyringless encrypted local"),
          section: "privacy", breadcrumb: qsTr("Privacy & security · Local storage"),
          anchor: "storeUnlockCard" },

        { title: qsTr("About"), keywords: QT_TR_NOOP("about version license"),
          section: "about", breadcrumb: qsTr("About"),
          anchor: "aboutAppLogo" },

        { title: qsTr("Updates"),
          keywords: QT_TR_NOOP("update version upgrade check download install"),
          section: "updates", breadcrumb: qsTr("Updates"),
          anchor: "updatesSection" },
        { title: qsTr("Automatically check for updates"),
          keywords: QT_TR_NOOP("update automatic check background"),
          section: "updates", breadcrumb: qsTr("Updates · Automatic checks"),
          anchor: "updatesSection" },
        { title: qsTr("Conversation list"),
          keywords: QT_TR_NOOP("conversation list classic channels folders room list layout"),
          section: "layout", breadcrumb: qsTr("Layout · Room list and panels"),
          anchor: "roomNavigationLayoutCards" },
        { title: qsTr("Show the Spaces rail"),
          keywords: QT_TR_NOOP("spaces rail sidebar show hide"),
          section: "layout", breadcrumb: qsTr("Layout · Room list and panels"),
          anchor: "showSpacesRailCheck" },
        { title: qsTr("Show the room list"),
          keywords: QT_TR_NOOP("room list sidebar show hide"),
          section: "layout", breadcrumb: qsTr("Layout · Room list and panels"),
          anchor: "showRoomListCheck" },
        { title: qsTr("Application icon"),
          keywords: QT_TR_NOOP("application icon app icon window icon taskbar"),
          section: "appearance", breadcrumb: qsTr("Appearance"),
          anchor: "chooseAppIconButton" },
    ]
    // Built from the registry so a rebind updates the indexed sequence in the
    // same pass that repaints the rows.
    readonly property var shortcutSearchIndex: {
        var _rev = app.shortcuts ? app.shortcuts.bindingRevision : 0
        if (!app.shortcuts)
            return []
        var rows = app.shortcuts.searchEntries()
        var out = []
        for (var i = 0; i < rows.length; ++i) {
            var r = rows[i]
            out.push({
                title: r.description,
                keywords: r.category + " " + r.id.replace(/[._]/g, " ")
                          + " " + r.sequence,
                section: "shortcuts",
                breadcrumb: qsTr("Keyboard shortcuts") + " · " + r.category,
                anchor: "shortcutRow_" + r.id
            })
        }
        return out
    }
    readonly property var searchIndex:
        root.baseSearchIndex.concat(root.shortcutSearchIndex)
    readonly property var matchedSearchResults: {
        var words = app.foldForSearch(root.settingsSearchQuery)
                        .split(/\s+/).filter(function(w) { return w.length > 0 })
        if (words.length === 0) return []
        return root.searchIndex.filter(function(e) {
            if (e.platform !== undefined && e.platform !== Qt.platform.os)
                return false
            if (e.requiresTray === true && !app.trayAvailable)
                return false
            // The keywords are marked, not translated, in the index: the
            // haystack carries the translation AND the English source, so an
            // English term still finds the entry in any language.
            var hay = app.foldForSearch(
                e.title + " " + qsTr(e.keywords) + " " + e.keywords
                + " " + e.breadcrumb)
            var hayTokens = hay.split(/\s+/).filter(function(t) { return t.length > 0 })
            for (var i = 0; i < words.length; ++i) {
                var word = words[i]
                // A plural also finds its singular: "Threads" must reach
                // "Move the current thread..." and "Reply in thread".
                var plural = word.length > 2 && word.charAt(word.length - 1) === "s"
                // A word matches only at a token's start, so "bar" cannot reach "sidebar".
                var found = false
                for (var t = 0; t < hayTokens.length && !found; ++t) {
                    var token = hayTokens[t]
                    found = token.indexOf(word) === 0
                            || (plural && token.indexOf(word.slice(0, -1)) === 0)
                }
                if (!found)
                    return false
            }
            return true
        })
    }
    readonly property var matchedSearchSections: {
        var s = {}
        for (var i = 0; i < root.matchedSearchResults.length; ++i)
            s[root.matchedSearchResults[i].section] = true
        return s
    }
    function trustStateText(state) {
        switch (state) {
        case "Verified": return qsTr("Verified")
        case "Not verified": return qsTr("Not verified")
        case "Cross-signing unavailable": return qsTr("Cross-signing unavailable")
        case "Unknown": return qsTr("Unknown")
        default: return state
        }
    }

    function sessionFactText(fact, state) {
        var groups = {
            verification: { verified: qsTr("Verified"),
                            unverified: qsTr("Not verified") },
            crossSigning: { cross_signed: qsTr("Cross-signed"),
                            not_cross_signed: qsTr("Not cross-signed") },
            policy: { included: qsTr("Included"),
                      excluded: qsTr("Not included"),
                      not_required: qsTr("Not required") }
        }
        var group = groups[fact]
        return (group && group[state]) ? group[state] : qsTr("Unknown")
    }

    function backupStateText(state) {
        switch (state) {
        case "unknown": return qsTr("unknown")
        case "creating": return qsTr("creating")
        case "enabling": return qsTr("enabling")
        case "resuming": return qsTr("resuming")
        case "enabled": return qsTr("enabled")
        case "downloading": return qsTr("downloading")
        case "disabling": return qsTr("disabling")
        case "uploading": return qsTr("uploading")
        case "done": return qsTr("done")
        case "error": return qsTr("error")
        case "idle": return qsTr("idle")
        default: return state
        }
    }

    function escapeHtml(s) {
        return String(s)
            .replace(/&/g, "&amp;").replace(/</g, "&lt;")
            .replace(/>/g, "&gt;").replace(/"/g, "&quot;")
    }
    function highlightedTitle(title, query) {
        var safe = escapeHtml(title)
        var q = (query || "").trim()
        if (q.length === 0) return safe
        var lowerSafe = safe.toLowerCase()
        var lowerQ = escapeHtml(q).toLowerCase()
        var idx = lowerSafe.indexOf(lowerQ)
        if (idx === -1) {
            var words = lowerQ.split(/\s+/)
            for (var w = 0; w < words.length && idx === -1; ++w) {
                if (words[w].length > 0) {
                    idx = lowerSafe.indexOf(words[w])
                    if (idx !== -1)
                        lowerQ = words[w]
                }
            }
        }
        if (idx === -1) return safe
        return safe.slice(0, idx) + "<font color=\"" + AppTheme.stormLink + "\">"
             + safe.slice(idx, idx + lowerQ.length) + "</font>"
             + safe.slice(idx + lowerQ.length)
    }

    property string searchRevealAnchor: ""

    function findInPane(node, name) {
        if (!node)
            return null
        if (node.objectName === name)
            return node
        var kids = node.children
        for (var i = 0; i < kids.length; ++i) {
            var hit = root.findInPane(kids[i], name)
            if (hit)
                return hit
        }
        return null
    }

    function revealSearchResult(entry) {
        if (!entry)
            return
        root.section = entry.section
        root.searchRevealAnchor = entry.anchor || ""
        root.applySearchReveal(true)
        // Repeat until the pane holds still: a section change relayouts the
        // pane in the polish pass before the next frame, so the first y read
        // can be stale. One frame apart, stopping when two passes agree,
        // bounded at twelve.
        searchRevealSettle.ticks = 0
        searchRevealSettle.lastTop = -1
        searchRevealSettle.restart()
    }

    function sectionHeadingOf(node) {
        for (var n = node; n && n !== contentColumn; n = n.parent) {
            var sibs = n.parent ? n.parent.children : []
            var at = -1
            for (var i = 0; i < sibs.length; ++i) {
                if (sibs[i] === n) { at = i; break }
            }
            for (var j = at - 1; j >= 0; --j) {
                var s = sibs[j]
                if (s.visible && typeof s.text === "string"
                        && s.font && s.font.pixelSize === AppTheme.textTitle)
                    return s
            }
        }
        return null
    }

    function applySearchReveal(flash) {
        if (root.searchRevealAnchor.length === 0)
            return -1
        var target = root.findInPane(contentColumn, root.searchRevealAnchor)
        if (!target)
            return -1
        var top = target.mapToItem(contentFlick.contentItem, 0, 0).y
        var maxY = Math.max(0, contentFlick.contentHeight - contentFlick.height)
        var land = top - AppTheme.spacing24 * 2
        var heading = root.sectionHeadingOf(target)
        if (heading) {
            var headTop = heading.mapToItem(contentFlick.contentItem, 0, 0).y
                          - AppTheme.spacing8
            var targetBottom = top + target.height
            if (headTop < land && targetBottom - headTop <= contentFlick.height)
                land = headTop
        }
        settingsWheelArea.stopGlide()
        contentFlick.contentY = Math.max(0, Math.min(land, maxY))
        if (flash)
            searchRevealHalo.flashOver(target)
        else
            searchRevealHalo.placeOver(target)
        return top
    }

    function jumpToFirstShown(anchors) {
        for (var i = 0; i < anchors.length; ++i) {
            var target = root.findInPane(contentColumn, anchors[i])
            if (target && target.visible) {
                root.revealSearchResult({ section: root.section,
                                          anchor: anchors[i] })
                return anchors[i]
            }
        }
        return ""
    }

    readonly property var shortcutOutline: {
        app.shortcuts.bindingRevision
        return app.shortcuts.categoryOutline()
    }
    readonly property var pageOutlines: ({
        shortcuts: root.shortcutOutline,
        "account": [
            { label: qsTr("Profile"), anchors: ["accountIdentityCard"] },
            { label: qsTr("About you"), anchors: ["ownBioSection"] },
            { label: qsTr("Password"), anchors: ["changePasswordCard"] },
            { label: qsTr("Network"), anchors: ["networkRouteCard"] },
        ],
        "appearance": [
            { label: qsTr("Theme"), anchors: ["featuredThemeFlow"] },
            { label: qsTr("Custom colours and gradients"),
              anchors: ["customThemeRow"] },
            { label: qsTr("Chat background and depth"),
              anchors: ["chatBackgroundSettingsSection"] },
            { label: qsTr("Text and fonts"), anchors: ["textScaleSlider"] },
            { label: qsTr("Application icon"), anchors: ["appIconPreview"] },
            { label: qsTr("Language"), anchors: ["languageCombo"] },
            { label: qsTr("Accessibility"), anchors: ["accessibilityHeading"] },
            { label: qsTr("Motion and time"), anchors: ["reducedMotionCheck"] },
        ],
        "layout": [
            { label: qsTr("Messages and threads"),
              anchors: ["layoutPresetHeading", "layoutPresetControl"] },
            { label: qsTr("Starter layouts"),
              anchors: ["starterLayoutsHeading", "starterLayoutsCard"] },
            { label: qsTr("Room list and panels"),
              anchors: ["roomListLayoutHeading", "roomNavigationLayoutCards"] },
            { label: qsTr("System tray"), anchors: ["closeToTrayCheck"] },
        ],
        "chat": [
            { label: qsTr("Timeline"), anchors: ["showRoomActivityCheck"] },
            { label: qsTr("Forwarding"), anchors: ["forwardWithSenderByDefaultCheck"] },
            { label: qsTr("Replying"), anchors: ["selectReplyJumpTargetCheck"] },
            { label: qsTr("Message box"),
              anchors: ["enterInsertsNewlineCheck"] },
            { label: qsTr("Emoji and sticker packs"),
              anchors: ["stickerPacksSettings"] },
        ],
        "notifications": [
            { label: qsTr("Desktop notifications"),
              anchors: ["notificationsEnabledCheck"] },
            { label: qsTr("Previews"), anchors: ["notificationPreviewCombo"] },
            { label: qsTr("Sound"), anchors: ["notificationSoundCombo"] },
            { label: qsTr("Calls"), anchors: ["ringForCallsCheck"] },
            { label: qsTr("Muted people"), anchors: ["mutedPeopleCard"] },
            { label: qsTr("Unread dot"), anchors: ["unreadDotModeCombo"] },
            { label: qsTr("Mute all"), anchors: ["pushMasterMuteSwitch"] },
            { label: qsTr("Default alerts"), anchors: ["pushDmDefaultCombo"] },
            { label: qsTr("Mentions"), anchors: ["pushMentionUserIdCombo"] },
            { label: qsTr("Keywords"), anchors: ["pushKeywordField"] },
            { label: qsTr("Other events"),
              anchors: ["pushEventReactionsCombo"] },
            { label: qsTr("Not getting notifications?"),
              anchors: ["troubleshooterRunButton"] },
        ],
        "sound": [
            { label: qsTr("Microphone"), anchors: ["callDevice_microphone"] },
            { label: qsTr("Speaker"), anchors: ["callDevice_speaker"] },
            { label: qsTr("Camera"), anchors: ["callDevice_camera"] },
            { label: qsTr("Media volume"),
              anchors: ["mediaVolumeSettingSlider", "pauseOnDeviceLossCheck",
                        "voiceSkipSilenceCheck", "voiceLevelVolumeCheck"] },
            { label: qsTr("Call sounds"), anchors: ["callSoundsEnabledCheck"] },
            { label: qsTr("Sound files"), anchors: ["soundEventList"] },
        ],
        "privacy": [
            { label: qsTr("Device trust"), anchors: ["strictDeviceTrustCheck"] },
            { label: qsTr("Reading and typing"),
              anchors: ["readReceiptModeCombo"] },
            { label: qsTr("Ignored users"), anchors: ["ignoredUsersCard"] },
            { label: qsTr("Message search"), anchors: ["searchIndexHelpText"] },
            { label: qsTr("Link previews and GIFs"),
              anchors: ["autoPreviewCheck"] },
            { label: qsTr("Media and downloads"),
              anchors: ["keepMediaOnDeviceCheck"] },
            { label: qsTr("Storage on this device"),
              anchors: ["storageDashboardPane"] },
            { label: qsTr("Event cache"),
              anchors: ["eventCacheRetentionCombo"] },
            { label: qsTr("Recovery center"),
              anchors: ["recoveryCenterSection"] },
            { label: qsTr("Encryption"),
              anchors: ["cryptoHealthSummary", "privacyStorageFactsCard"] },
            { label: qsTr("Recovery key"),
              anchors: ["recoveryKeyCard", "recoveryEntry"] },
            { label: qsTr("Local storage passphrase"),
              anchors: ["storeUnlockCard"] },
        ],
    })
    function outlineEntries(sectionKey) {
        return root.pageOutlines[sectionKey] || []
    }

    property int outlineActive: -1
    property int outlinePinned: -1
    property real outlinePinnedY: 0

    property var anchorCache: ({})
    function anchorItem(anchor) {
        var hit = root.anchorCache[anchor]
        if (hit)
            return hit
        hit = root.findInPane(contentColumn, anchor)
        if (hit)
            root.anchorCache[anchor] = hit
        return hit
    }
    function firstShownAnchor(anchors) {
        for (var i = 0; i < anchors.length; ++i) {
            var target = root.anchorItem(anchors[i])
            if (target && target.visible)
                return target
        }
        return null
    }

    function refreshOutlineActive() {
        var entries = root.outlineEntries(root.section)
        if (entries.length === 0) {
            root.outlineActive = -1
            return
        }
        var y = contentFlick.contentY
        var maxY = Math.max(0, contentFlick.contentHeight - contentFlick.height)
        if (root.outlinePinned >= 0) {
            if (root.outlinePinned < entries.length
                && (searchRevealSettle.running
                    || Math.abs(y - root.outlinePinnedY) <= 2)) {
                root.outlineActive = root.outlinePinned
                return
            }
            root.outlinePinned = -1
        }
        var probe = y + AppTheme.spacing24 * 2 + 8
        var active = -1
        var firstShown = -1
        var lastShown = -1
        for (var i = 0; i < entries.length; ++i) {
            var target = root.firstShownAnchor(entries[i].anchors)
            if (!target)
                continue
            if (firstShown < 0)
                firstShown = i
            lastShown = i
            if (target.mapToItem(contentFlick.contentItem, 0, 0).y <= probe)
                active = i
        }
        if (maxY > 0 && y >= maxY - 2 && lastShown >= 0)
            active = lastShown
        root.outlineActive = active >= 0 ? active : firstShown
    }
    Timer {
        id: outlineTimer
        interval: 50
        onTriggered: root.refreshOutlineActive()
    }
    function scheduleOutlineRefresh() {
        if (!outlineTimer.running)
            outlineTimer.start()
    }
    function revealOutlineEntry(sectionKey, index) {
        var entries = root.outlineEntries(sectionKey)
        if (index < 0 || index >= entries.length)
            return ""
        if (sectionKey !== root.section)
            root.section = sectionKey
        var used = root.jumpToFirstShown(entries[index].anchors)
        if (used.length > 0) {
            root.outlinePinned = index
            root.outlinePinnedY = contentFlick.contentY
            root.outlineActive = index
        } else if (!root.sectionLive(sectionKey)) {
            outlineRevealTimer.pendingSection = sectionKey
            outlineRevealTimer.pendingIndex = index
            outlineRevealTimer.restart()
        }
        return used
    }

    readonly property string settingsLinkPrefix: "lightning://settings/"
    function settingsLink(sectionKey, anchor) {
        return root.settingsLinkPrefix + sectionKey + "?focus="
               + encodeURIComponent(anchor)
    }
    function parseSettingsLink(text) {
        var t = String(text || "").trim()
        if (t.indexOf(root.settingsLinkPrefix) !== 0)
            return null
        var rest = t.slice(root.settingsLinkPrefix.length)
        var q = rest.indexOf("?")
        var sectionKey = q < 0 ? rest : rest.slice(0, q)
        if (root.sectionTitle(sectionKey) === sectionKey)
            return null
        var anchor = ""
        if (q >= 0) {
            var m = /(?:^|&)focus=([^&]*)/.exec(rest.slice(q + 1))
            if (m) {
                try { anchor = decodeURIComponent(m[1]) } catch (e) { return null }
            }
        }
        if (anchor.length > 0 && !/^[A-Za-z0-9_.-]+$/.test(anchor))
            return null
        return { section: sectionKey, anchor: anchor }
    }
    function openSettingsLink(text) {
        var link = root.parseSettingsLink(text)
        if (!link)
            return false
        root.revealSearchResult({
            section: root.sectionForAnchor(link.anchor, link.section),
            anchor: link.anchor })
        return true
    }
    function sectionForAnchor(anchor, fallback) {
        if (!anchor || anchor.length === 0)
            return fallback
        for (var i = 0; i < root.searchIndex.length; ++i) {
            if (root.searchIndex[i].anchor === anchor)
                return root.searchIndex[i].section
        }
        for (var key in root.pageOutlines) {
            var entries = root.pageOutlines[key]
            for (var j = 0; j < entries.length; ++j) {
                if (entries[j].anchors.indexOf(anchor) >= 0)
                    return key
            }
        }
        return fallback
    }

    // Starter layouts: presentation-only goals applied through the ordinary
    // setters, with the replaced values held here so Revert can restore them.
    // The snapshot lives only in this session; it is not written to settings.
    property var starterLayoutSnapshot: []
    property string appliedStarterLayout: ""
    readonly property var starterLayoutPlans: [
        { key: "compactChat", label: qsTr("Compact chat"),
          changes: qsTr("Message layout: Compact · Message spacing: Compact · "
                        + "Collapse media and link embeds: on"),
          keys: ["messageLayout", "messageSpacing", "collapseEmbeds"],
          apply: function() {
              app.settings.messageLayout = 2
              app.settings.messageSpacing = 0
              app.settings.collapseEmbeds = true
          } },
        { key: "community", label: qsTr("Community navigation"),
          changes: qsTr("Conversation list: Channels · Spaces rail: shown · "
                        + "Room list: shown"),
          keys: ["roomNavigationLayout", "spacesRailVisible", "roomListVisible"],
          apply: function() {
              app.settings.roomNavigationLayout = 1
              app.settings.spacesRailVisible = true
              app.settings.roomListVisible = true
          } },
        { key: "reading", label: qsTr("Focused reading"),
          changes: qsTr("Message spacing: Roomy · Collapse media and link "
                        + "embeds: on · Room list: hidden"),
          keys: ["messageSpacing", "collapseEmbeds", "roomListVisible"],
          apply: function() {
              app.settings.messageSpacing = 2
              app.settings.collapseEmbeds = true
              app.settings.roomListVisible = false
          } },
        { key: "calls", label: qsTr("Calls"),
          changes: qsTr("Room list: hidden · Call picture-in-picture: on"),
          keys: ["roomListVisible", "callPictureInPicture"],
          apply: function() {
              app.settings.roomListVisible = false
              app.settings.callPictureInPicture = true
          } },
    ]
    function setStarterLayoutKey(key, value) {
        if (key === "messageLayout") app.settings.messageLayout = value
        else if (key === "messageSpacing") app.settings.messageSpacing = value
        else if (key === "collapseEmbeds") app.settings.collapseEmbeds = value
        else if (key === "roomNavigationLayout")
            app.settings.roomNavigationLayout = value
        else if (key === "spacesRailVisible")
            app.settings.spacesRailVisible = value
        else if (key === "roomListVisible") app.settings.roomListVisible = value
        else if (key === "callPictureInPicture")
            app.settings.callPictureInPicture = value
    }
    function applyStarterLayout(plan) {
        // One snapshot per applied-preset session: a key already recorded keeps
        // the value it had before the first preset touched it.
        var snapshot = root.starterLayoutSnapshot.slice()
        for (var i = 0; i < plan.keys.length; ++i) {
            var key = plan.keys[i]
            var recorded = false
            for (var j = 0; j < snapshot.length; ++j) {
                if (snapshot[j].key === key) {
                    recorded = true
                    break
                }
            }
            if (!recorded)
                snapshot.push({ key: key, value: app.settings[key] })
        }
        plan.apply()
        root.starterLayoutSnapshot = snapshot
        root.appliedStarterLayout = plan.label
    }
    function revertStarterLayout() {
        for (var i = 0; i < root.starterLayoutSnapshot.length; ++i) {
            var entry = root.starterLayoutSnapshot[i]
            root.setStarterLayoutKey(entry.key, entry.value)
        }
        root.starterLayoutSnapshot = []
        root.appliedStarterLayout = ""
    }
    function indexEntryAtContentY(y) {
        var best = null
        var bestDistance = 1e9
        for (var i = 0; i < root.searchIndex.length; ++i) {
            var e = root.searchIndex[i]
            if (e.section !== root.section)
                continue
            var t = root.anchorItem(e.anchor)
            if (!t || !t.visible)
                continue
            var top = t.mapToItem(contentFlick.contentItem, 0, 0).y
            var bottom = top + t.height
            if (y < top - AppTheme.spacing8 || y > bottom + AppTheme.spacing8)
                continue
            var d = Math.abs(y - (top + bottom) / 2)
            if (d < bestDistance) {
                best = e
                bestDistance = d
            }
        }
        return best
    }
    property string linkMenuTarget: ""

    property string themeEditorStartRole: ""

    Timer {
        id: outlineRevealTimer
        interval: 0
        property string pendingSection: ""
        property int pendingIndex: -1
        onTriggered: {
            var key = pendingSection
            var index = pendingIndex
            pendingSection = ""
            pendingIndex = -1
            if (key.length > 0)
                root.revealOutlineEntry(key, index)
        }
    }

    Timer {
        id: searchRevealSettle
        interval: 16
        repeat: true
        property int ticks: 0
        property real lastTop: -1
        onTriggered: {
            var top = root.applySearchReveal(lastTop < 0)
            if (top < 0 || (lastTop >= 0 && Math.abs(top - lastTop) < 0.5)
                || ++ticks >= 12) {
                root.outlinePinnedY = contentFlick.contentY
                running = false
                ticks = 0
                lastTop = -1
                return
            }
            lastTop = top
        }
    }

    component SettingsGroupLabel: Label {
        Layout.topMargin: AppTheme.spacing8
        color: AppTheme.stormTextMuted
        font.family: AppTheme.menuSectionFont
        font.pixelSize: AppTheme.menuSectionSize
        font.weight: AppTheme.menuSectionWeight
        font.letterSpacing: AppTheme.menuSectionTracking
    }

    component ConfirmDialog: Dialog {
        id: confirmDialog
        property string confirmText: qsTr("Confirm")
        property string confirmKind: "primary"
        anchors.centerIn: parent
        modal: true
        property Item focusBeforeOpen: null
        onAboutToShow: {
            var win = confirmDialog.parent ? confirmDialog.parent.Window.window : null
            focusBeforeOpen = win ? win.activeFocusItem : null
        }
        onOpened: confirmCancelButton.forceActiveFocus(Qt.PopupFocusReason)
        onClosed: {
            if (focusBeforeOpen && focusBeforeOpen.visible)
                focusBeforeOpen.forceActiveFocus(Qt.PopupFocusReason)
            focusBeforeOpen = null
        }
        width: 340
        padding: AppTheme.spacing20
        background: Rectangle {
            color: AppTheme.stormPanel
            border.color: AppTheme.stormBorderStrong
            border.width: 1
            radius: AppTheme.radiusLg
        }
        header: Label {
            text: confirmDialog.title
            visible: text.length > 0
            color: AppTheme.stormText
            font.family: AppTheme.menuFont
            font.pixelSize: AppTheme.textTitle
            font.weight: AppTheme.weightBold
            elide: Label.ElideRight
            leftPadding: AppTheme.spacing20
            rightPadding: AppTheme.spacing20
            topPadding: AppTheme.spacing16
            bottomPadding: AppTheme.spacing8
        }
        footer: Item {
            implicitHeight: confirmFooter.implicitHeight + AppTheme.spacing20 * 2
            RowLayout {
                id: confirmFooter
                anchors.right: parent.right
                anchors.rightMargin: AppTheme.spacing20
                anchors.verticalCenter: parent.verticalCenter
                spacing: AppTheme.spacing8
                AppButton {
                    id: confirmCancelButton
                    objectName: "confirmDialogCancel"
                    storm: true
                    text: qsTr("Cancel")
                    onClicked: confirmDialog.reject()
                }
                AppButton {
                    objectName: "confirmDialogConfirm"
                    storm: true
                    kind: confirmDialog.confirmKind
                    text: confirmDialog.confirmText
                    onClicked: confirmDialog.accept()
                }
            }
        }
    }

    component SettingsCard: Pane {
        Layout.fillWidth: true
        background: Rectangle {
            objectName: "settingsCardSurface"
            color: AppTheme.stormPanel
            border.color: AppTheme.stormBorder
            radius: AppTheme.radiusMd
        }
    }

    component SettingsSlider: Slider {
        id: styledSlider
        // The custom background and handle have no implicit height: without
        // this the slider is zero pixels tall and cannot be pressed.
        implicitHeight: 24
        snapMode: Slider.SnapAlways
        background: Rectangle {
            x: styledSlider.leftPadding
            y: styledSlider.topPadding + styledSlider.availableHeight / 2 - 2
            width: styledSlider.availableWidth
            height: 4
            radius: AppTheme.radiusPill
            color: AppTheme.stormInset
            Rectangle {
                x: styledSlider.mirrored ? parent.width - width : 0
                width: (styledSlider.mirrored ? 1 - styledSlider.visualPosition : styledSlider.visualPosition)
                       * parent.width
                height: parent.height
                radius: AppTheme.radiusPill
                color: AppTheme.bolt
            }
        }
        handle: Rectangle {
            x: styledSlider.leftPadding
               + styledSlider.visualPosition * (styledSlider.availableWidth - width)
            y: styledSlider.topPadding + styledSlider.availableHeight / 2 - height / 2
            width: 16
            height: 16
            radius: 8
            color: "#FFFFFF"
            Rectangle {
                anchors.fill: parent
                anchors.topMargin: 1
                anchors.bottomMargin: -1
                radius: 8
                z: -1
                color: "#40000000"
            }
            border.width: styledSlider.visualFocus ? 2 : 1
            border.color: styledSlider.visualFocus ? AppTheme.bolt
                                                   : AppTheme.stormBorderStrong
        }
    }

    function navGroupShown(keys) {
        if (root.navCollapsed)
            return false
        if (root.settingsSearchQuery.trim().length === 0
                || root.matchedSearchResults.length === 0)
            return true
        for (var i = 0; i < keys.length; ++i) {
            if (root.matchedSearchSections[keys[i]] === true)
                return true
        }
        return false
    }

    property var expandedOutlines: ({})
    function outlineExpanded(key) { return root.expandedOutlines[key] === true }
    function outlineCollapsed(key) { return !root.outlineExpanded(key) }
    function setOutlineExpanded(key, open) {
        if (root.outlineExpanded(key) === open)
            return
        var next = Object.assign({}, root.expandedOutlines)
        if (open)
            next[key] = true
        else
            delete next[key]
        root.expandedOutlines = next
    }
    function toggleOutline(key) {
        root.setOutlineExpanded(key, !root.outlineExpanded(key))
    }

    component SettingsNavOutlineFor: SettingsNavOutline {
        required property string sectionKey
        objectName: "settingsNavOutline_" + sectionKey
        shown: root.outlineExpanded(sectionKey) && !root.navCollapsed
               && root.settingsSearchQuery.trim().length === 0
        entries: root.outlineEntries(sectionKey)
        activeIndex: root.section === sectionKey ? root.outlineActive : -1
        onEntryActivated: (index) => root.revealOutlineEntry(sectionKey, index)
        onEntryFocused: (entry) => navFlick.ensureVisibleItem(entry)
        onParentRequested: {
            var row = root.findInPane(navColumn, "settingsNavRow_" + sectionKey)
            if (row)
                row.forceActiveFocus(Qt.TabFocusReason)
        }
    }

    component SettingsNavRow: ItemDelegate {
        id: navRow
        property string sectionKey: ""
        property string iconName: ""
        property string navLabel: ""
        property bool alert: false
        readonly property bool hasOutline:
            root.outlineEntries(sectionKey).length > 0
        readonly property bool outlineOpen:
            hasOutline && root.outlineExpanded(sectionKey)
        objectName: "settingsNavRow_" + sectionKey
        Layout.fillWidth: true
        implicitHeight: Math.max(32, navRowText.implicitHeight * AppTheme.lineHeightBody
                                     + AppTheme.spacing12)
        readonly property int caretGutter: 4 + 11 + AppTheme.spacing4
        leftPadding: root.navCollapsed ? padding : padding + caretGutter
        PlainToolTip {
            objectName: "settingsNavRowTip_" + navRow.sectionKey
            visible: root.navCollapsed && navRow.hovered
            text: navRow.navLabel
            delay: 300
            x: navRow.width + AppTheme.spacing4
            y: (navRow.height - height) / 2
        }
        topPadding: 0
        bottomPadding: 0
        visible: root.settingsSearchQuery.trim().length === 0
                 || root.matchedSearchResults.length === 0
                 || root.matchedSearchSections[sectionKey] === true
        highlighted: root.section === sectionKey
        focusPolicy: Qt.TabFocus
        onActiveFocusChanged: if (activeFocus) navFlick.ensureVisibleItem(navRow)
        Accessible.name: navLabel
        Accessible.selected: navRow.highlighted
        function activate() {
            if (!navRow.hasOutline) {
                root.section = navRow.sectionKey
            } else {
                var fold = navRow.outlineOpen && root.section === navRow.sectionKey
                root.section = navRow.sectionKey
                root.setOutlineExpanded(navRow.sectionKey, !fold)
            }
        }
        onClicked: navRow.activate()
        Keys.onPressed: (event) => {
            if ((event.key === Qt.Key_Return || event.key === Qt.Key_Enter)
                    && (event.modifiers & ~Qt.KeypadModifier) === Qt.NoModifier) {
                if (!event.isAutoRepeat)
                    navRow.activate()
                event.accepted = true
                return
            }
            if (!navRow.hasOutline || event.modifiers !== Qt.NoModifier)
                return
            var openKey = navRow.mirrored ? Qt.Key_Left : Qt.Key_Right
            var closeKey = navRow.mirrored ? Qt.Key_Right : Qt.Key_Left
            if (event.key === openKey && !navRow.outlineOpen) {
                root.setOutlineExpanded(navRow.sectionKey, true)
                event.accepted = true
            } else if (event.key === closeKey && navRow.outlineOpen) {
                root.setOutlineExpanded(navRow.sectionKey, false)
                event.accepted = true
            }
        }
        contentItem: RowLayout {
            spacing: AppTheme.spacing8
            ControlIcon {
                objectName: "settingsNavIcon_" + navRow.sectionKey
                name: navRow.iconName
                size: 16
                Layout.alignment: Qt.AlignVCenter
                Layout.preferredHeight: navRowText.implicitHeight
                color: navRow.highlighted ? AppTheme.settingsNavSelectedMark
                                          : AppTheme.stormTextMuted
            }
            ControlLabel {
                horizontalAlignment: Text.AlignLeft
                id: navRowText
                // not-body-copy: body leading would lift the letters off the icon's centre line
                objectName: "navRowLabel_" + navRow.sectionKey
                text: navRow.navLabel
                visible: !root.navCollapsed
                Layout.fillWidth: true
                Layout.alignment: Qt.AlignVCenter
                color: navRow.highlighted ? AppTheme.stormText
                                          : AppTheme.settingsNavText
                font.family: AppTheme.menuFont
                font.pixelSize: AppTheme.settingsOptionSize
                font.weight: navRow.highlighted ? AppTheme.weightBold : AppTheme.weightStrong
                wrapMode: Text.WordWrap
            }
            AbstractButton {
                id: navChevron
                objectName: "settingsNavChevronButton_" + navRow.sectionKey
                visible: navRow.hasOutline && !root.navCollapsed
                Layout.alignment: Qt.AlignVCenter
                implicitWidth: 24
                implicitHeight: 24
                hoverEnabled: true
                focusPolicy: Qt.TabFocus
                Accessible.role: Accessible.Button
                Accessible.name: navRow.outlineOpen
                                 ? qsTr("Collapse %1").arg(navRow.navLabel)
                                 : qsTr("Expand %1").arg(navRow.navLabel)
                Accessible.description: navRow.outlineOpen
                                        ? qsTr("Sub-sections shown")
                                        : qsTr("Sub-sections hidden")
                onClicked: root.toggleOutline(navRow.sectionKey)
                Keys.onReturnPressed: (event) => {
                    if (!event.isAutoRepeat)
                        root.toggleOutline(navRow.sectionKey)
                    event.accepted = true
                }
                Keys.onEnterPressed: (event) => {
                    if (!event.isAutoRepeat)
                        root.toggleOutline(navRow.sectionKey)
                    event.accepted = true
                }
                background: Rectangle {
                    radius: AppTheme.radiusSm
                    color: navChevron.down ? AppTheme.settingsNavSelected
                         : navChevron.hovered
                           ? Qt.alpha(AppTheme.settingsNavSelected, 0.7)
                           : "transparent"
                    border.width: navChevron.visualFocus ? 2 : 0
                    border.color: AppTheme.bolt
                }
                contentItem: Icon {
                    objectName: "settingsNavChevron_" + navRow.sectionKey
                    name: navRow.outlineOpen ? "expand_more"
                        : (navChevron.mirrored ? "chevron_left" : "chevron_right")
                    size: 16
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                    color: navRow.highlighted ? AppTheme.stormText
                                              : AppTheme.stormTextMuted
                }
            }
            Rectangle {
                objectName: "settingsNavAlert_" + navRow.sectionKey
                visible: navRow.alert
                Layout.alignment: Qt.AlignVCenter
                Layout.rightMargin: AppTheme.spacing4
                implicitWidth: 8
                implicitHeight: 8
                radius: 4
                color: AppTheme.stormDanger
                Accessible.role: Accessible.Indicator
                Accessible.name: qsTr("Needs attention")
            }
        }
        background: Rectangle {
            objectName: "settingsNavRowFill_" + navRow.sectionKey
            radius: AppTheme.radiusTile
            color: navRow.highlighted ? AppTheme.settingsNavSelected
                 : navRow.hovered ? Qt.alpha(AppTheme.settingsNavSelected, 0.55)
                 : "transparent"
            border.width: navRow.visualFocus ? 2 : 0
            border.color: AppTheme.bolt
            Icon {
                objectName: "settingsNavCaret"
                visible: navRow.highlighted
                name: "bolt"
                size: 11
                color: AppTheme.settingsNavSelectedMark
                anchors.verticalCenter: parent.verticalCenter
                anchors.left: parent.left
                anchors.leftMargin: 4
            }
        }
    }

    property string section: "account"
    property var keptSections: []
    // A section joins builtSections one event-loop turn after it becomes
    // current or kept, so its heading paints before its body instantiates.
    property var builtSections: []
    function sectionLive(key) {
        return root.builtSections.indexOf(key) >= 0
    }
    Timer {
        id: sectionBuildTimer
        interval: 0
        onTriggered: root.activateKeptSections()
    }
    function activateKeptSections() {
        var wanted = root.keptSections.concat([root.section])
        var next = root.builtSections
        var changed = false
        for (var i = 0; i < wanted.length; ++i) {
            if (next.indexOf(wanted[i]) < 0) {
                if (!changed) {
                    next = next.slice()
                    changed = true
                }
                next.push(wanted[i])
            }
        }
        if (changed)
            root.builtSections = next
    }
    onKeptSectionsChanged: {
        var kept = root.builtSections.filter(function(key) {
            return key === root.section || root.keptSections.indexOf(key) >= 0
        })
        if (kept.length !== root.builtSections.length)
            root.builtSections = kept
        sectionBuildTimer.restart()
    }
    // Sections are built off the click path so a first switch only flips visibility.
    property var warmQueue: []
    function scheduleSectionWarming() {
        var all = ["appearance", "privacy", "account", "sessions", "layout",
                   "chat", "notifications", "sound", "shortcuts", "labs", "about"]
        var queue = root.warmQueue.slice()
        for (var i = 0; i < all.length; ++i) {
            var key = all[i]
            if (key !== root.section && root.keptSections.indexOf(key) < 0
                    && queue.indexOf(key) < 0)
                queue.push(key)
        }
        root.warmQueue = queue
    }
    Timer {
        interval: 16
        repeat: true
        running: root.warmQueue.length > 0
        onTriggered: {
            var queue = root.warmQueue.slice()
            var key = queue.shift()
            root.warmQueue = queue
            if (key && root.keptSections.indexOf(key) < 0)
                root.keptSections = root.keptSections.concat([key])
        }
    }
    property bool identityEditing: false
    property var nameColorPickerRef: null
    property var backupCardRef: null
    property var storeUnlockDialogRef: null

    readonly property bool navNarrow: root.width < 720
    property bool navOpenAtNarrow: false
    readonly property bool navCollapsed: navNarrow && !navOpenAtNarrow
    onNavNarrowChanged: if (!navNarrow) navOpenAtNarrow = false
    onNavCollapsedChanged: {
        if (navCollapsed)
            settingsSearchField.text = ""
    }

    function sectionTitle(key) {
        if (key === "account") return qsTr("Account")
        if (key === "appearance") return qsTr("Appearance")
        if (key === "layout") return qsTr("Layout")
        if (key === "chat") return qsTr("Chat")
        if (key === "shortcuts") return qsTr("Keyboard shortcuts")
        if (key === "notifications") return qsTr("Notifications")
        if (key === "sound") return qsTr("Sound & video")
        if (key === "privacy") return qsTr("Privacy & security")
        if (key === "sessions") return qsTr("Sessions")
        if (key === "labs") return qsTr("Labs")
        if (key === "updates") return qsTr("Updates")
        if (key === "about") return qsTr("About")
        return key
    }
    function sectionIcon(key) {
        if (key === "account") return "account_circle"
        if (key === "appearance") return "palette"
        if (key === "layout") return "grid_view"
        if (key === "chat") return "forum"
        if (key === "shortcuts") return "keyboard_return"
        if (key === "notifications") return "notifications"
        if (key === "sound") return "volume_up"
        if (key === "privacy") return "verified_user"
        if (key === "sessions") return "devices"
        if (key === "labs") return "science"
        if (key === "updates") return "download"
        if (key === "about") return "info"
        return "settings"
    }

    function formatBytes(n) {
        if (!n || n <= 0) return "0 B"
        if (n < 1024) return n + " B"
        if (n < 1024 * 1024) return Math.round(n / 1024) + " KB"
        return Number(n / (1024 * 1024)).toLocaleString(Qt.locale(AppLocale.name), "f", 1) + " MB"
    }

    function mapLegacySection(key) {
        if (key === "general") return "appearance"
        if (key === "security") return "privacy"
        if (key === "advanced") return "labs"
        return key
    }

    Component.onCompleted: {
        app.installSettingsNavigation(root)
        var requested = app.takeRequestedSettingsSection()
        if (requested.length > 0)
            section = mapLegacySection(requested)
        root.scheduleSectionWarming()
        sectionBuildTimer.restart()
        if (app.takeSettingsSearchFocusRequested())
            root.focusSettingsSearch()
    }
    function focusSettingsSearch() {
        if (root.navCollapsed)
            root.navOpenAtNarrow = true
        navWheelArea.stopGlide()
        navFlick.cancelFlick()
        navFlick.contentY = 0
        settingsSearchField.forceActiveFocus(Qt.ShortcutFocusReason)
    }
    Connections {
        target: app
        function onSettingsSectionRequested(requested) {
            if (requested.length > 0)
                section = mapLegacySection(requested)
            app.takeRequestedSettingsSection()
        }
        function onSettingsSearchFocusRequested() {
            root.focusSettingsSearch()
        }
    }

    function goBack() {
        app.loggedIn ? app.showMain() : app.showLogin()
    }

    function spellLanguageLabel(tag) {
        if (app.spell) {
            var options = app.spell.languageOptions
            for (var i = 0; i < options.length; ++i) {
                if (options[i].tag === tag)
                    return options[i].label
            }
        }
        return tag
    }

    function copyToClipboard(value) {
        if (!value || value.length === 0) return
        settingsClipboardHelper.text = value
        settingsClipboardHelper.selectAll()
        settingsClipboardHelper.copy()
        if (typeof app !== "undefined" && typeof app.noteClipboardCopy === "function") app.noteClipboardCopy()
        settingsClipboardHelper.text = ""
    }
    TextEdit {
        id: settingsClipboardHelper
        objectName: "settingsClipboardHelper"
        visible: false
        width: 0
        height: 0
    }
    Shortcut {
        sequence: "Escape"
        // Shortcuts are dispatched before the focused item sees the key, so
        // disable this while an inline editor is open or its own Escape handler
        // is dead. `root.visible` is required: the screen is kept alive when
        // hidden, and a second enabled Escape in the window would make Qt fire
        // neither.
        enabled: (!app.appLock.locked) && (root.visible && !root.identityEditing
                 && root.renamingSessionDeviceId === "")
        onActivated: root.dismissLayer()
    }
    function dismissLayer() {
        var focused = root.Window.window ? root.Window.window.activeFocusItem
                                         : null
        if (settingsSearchField && settingsSearchField.text.length > 0)
            settingsSearchField.text = ""
        else if (root.nameColorPickerRef && root.nameColorPickerRef.open)
            root.nameColorPickerRef.open = false
        else if (root.isTextEditor(focused)
                 && focused !== settingsSearchField
                 && root.isInsideContent(focused)) {
            if (typeof focused.revertTyped === "function")
                focused.revertTyped()
            contentFlick.forceActiveFocus()
        } else
            root.goBack()
    }

    function moveSection(delta) {
        var rows = []
        for (var i = 0; i < navColumn.children.length; ++i) {
            var child = navColumn.children[i]
            if (child.objectName.indexOf("settingsNavRow_") === 0
                    && child.visible && child.enabled)
                rows.push(child)
        }
        if (rows.length === 0)
            return
        var current = -1
        for (var j = 0; j < rows.length; ++j) {
            if (rows[j].sectionKey === root.section)
                current = j
        }
        var next = current < 0 ? (delta < 0 ? rows.length - 1 : 0)
                               : Math.max(0, Math.min(rows.length - 1, current + delta))
        root.section = rows[next].sectionKey
        rows[next].forceActiveFocus(Qt.ShortcutFocusReason)
    }
    function moveSubsection(delta) {
        if (settingsSearchField.text.length > 0) {
            settingsSearchField.text = ""
            Qt.callLater(function() { root.moveSubsection(delta) })
            return
        }
        var entries = root.outlineEntries(root.section)
        var available = []
        for (var i = 0; i < entries.length; ++i) {
            if (root.firstShownAnchor(entries[i].anchors))
                available.push(i)
        }
        if (available.length === 0)
            return
        root.refreshOutlineActive()
        var current = available.indexOf(root.outlineActive)
        var next = current < 0 ? (delta < 0 ? available.length - 1 : 0)
                               : Math.max(0, Math.min(available.length - 1, current + delta))
        if (root.outlineCollapsed(root.section))
            root.toggleOutline(root.section)
        root.revealOutlineEntry(root.section, available[next])
        var outline = root.findInPane(navColumn, "settingsNavOutline_" + root.section)
        if (outline)
            outline.focusEntry(available[next])
    }
    readonly property bool dialogShortcutsEnabled:
        !root.identityEditing && root.renamingSessionDeviceId === ""
    Connections {
        target: app
        function onSettingsDialogActionRequested(action) {
            if (action === "dialog.close")
                root.dismissLayer()
            else if (action === "dialog.focusInput")
                root.focusSettingsSearch()
            else if (action === "dialog.previousItem" || action === "dialog.nextItem"
                     || action === "settings.previousPage" || action === "settings.nextPage")
                root.moveSection(action === "dialog.previousItem" || action === "settings.previousPage" ? -1 : 1)
            else if (action === "settings.previousSubsection" || action === "settings.nextSubsection")
                root.moveSubsection(action === "settings.previousSubsection" ? -1 : 1)
            else if (action === "settings.halfPageUp" || action === "settings.halfPageDown")
                root.pageScrollBy(Math.max(24, contentFlick.height / 2)
                                  * (action === "settings.halfPageUp" ? -1 : 1))
        }
    }

    function isTextEditor(it) {
        return !!it && it.cursorPosition !== undefined
               && it.inputMethodHints !== undefined
    }
    function isInsideContent(it) {
        for (var p = it; p; p = p.parent) {
            if (p === contentFlick.contentItem || p === contentFlick)
                return true
        }
        return false
    }
    function pageScrollBy(dy) {
        var maxY = Math.max(0, contentFlick.contentHeight - contentFlick.height)
        settingsWheelArea.stopGlide()
        contentFlick.contentY = Math.max(0, Math.min(maxY, contentFlick.contentY + dy))
    }
    function openLinkMenuForFocus() {
        var f = root.Window.window ? root.Window.window.activeFocusItem : null
        if (!f || !root.isInsideContent(f))
            return false
        var p = f.mapToItem(contentFlick.contentItem, f.width / 2, f.height / 2)
        var entry = root.indexEntryAtContentY(p.y)
        if (!entry)
            return false
        root.linkMenuTarget = root.settingsLink(entry.section, entry.anchor)
        settingLinkMenu.popup(contentFlick, Math.max(0, p.x),
                              Math.max(0, p.y - contentFlick.contentY))
        return true
    }
    function ensurePageFocus() {
        if (!root.visible || !root.Window.window)
            return
        var f = root.Window.window.activeFocusItem
        for (var p = f; p; p = p.parent) {
            if (p === root)
                return
        }
        contentFlick.forceActiveFocus()
    }
    function isInsideNav(it) {
        for (var p = it; p; p = p.parent) {
            if (p === navFlick.contentItem || p === navFlick)
                return true
        }
        return false
    }
    Keys.onPressed: (event) => {
        var focused = root.Window.window ? root.Window.window.activeFocusItem : null
        var inContent = root.isInsideContent(focused)
        var inNav = root.isInsideNav(focused)
        var pageTarget = inNav ? navFlick : contentFlick
        var pagesHere = inContent || inNav || focused === root
        var page = Math.max(48, pageTarget.height - 48)
        var scrollTarget = function (dy) {
            if (inNav) {
                var maxY = Math.max(0, navFlick.contentHeight - navFlick.height)
                navFlick.contentY = Math.max(0, Math.min(maxY, navFlick.contentY + dy))
            } else {
                root.pageScrollBy(dy)
            }
        }
        switch (event.key) {
        case Qt.Key_PageDown:
            if (pagesHere) { scrollTarget(page); event.accepted = true }
            break
        case Qt.Key_PageUp:
            if (pagesHere) { scrollTarget(-page); event.accepted = true }
            break
        case Qt.Key_Home:
            if (pagesHere) { scrollTarget(-1e9); event.accepted = true }
            break
        case Qt.Key_End:
            if (pagesHere) { scrollTarget(1e9); event.accepted = true }
            break
        case Qt.Key_Down:
            if (inContent) { root.pageScrollBy(48); event.accepted = true }
            break
        case Qt.Key_Up:
            if (inContent) { root.pageScrollBy(-48); event.accepted = true }
            break
        case Qt.Key_Menu:
            event.accepted = root.openLinkMenuForFocus()
            break
        case Qt.Key_F10:
            if (event.modifiers & Qt.ShiftModifier)
                event.accepted = root.openLinkMenuForFocus()
            break
        }
    }
    Shortcut {
        sequences: {
            var _rev = app.shortcuts.bindingRevision
            return [app.shortcuts.sequenceFor("app.openSettings")]
        }
        enabled: (!app.appLock.locked) && (root.visible)
        onActivated: root.focusSettingsSearch()
    }

    Connections {
        target: app.demo
        enabled: app.screenshotDemoActive
        function onDemoFocusSettingsSearch(query) {
            settingsSearchField.text = query
            settingsSearchField.forceActiveFocus()
        }
    }

    ConfirmDialog {
        id: clearIndexConfirm
        title: qsTr("Clear the search index?")
        confirmText: qsTr("Clear index")
        confirmKind: "dangerPrimary"
        onAccepted: app.messageSearch.clearIndex()
        Label {
            width: 280
            wrapMode: Text.WordWrap
            color: AppTheme.stormTextSecondary
            font.pixelSize: AppTheme.settingsOptionSize
            lineHeight: AppTheme.lineHeightBody
            lineHeightMode: Text.ProportionalHeight
            text: qsTr("Searching your history stops working until Lightning "
                + "has indexed it again, which it does on its own. No "
                + "messages are deleted — the index is only a copy Lightning "
                + "built so it can search.")
        }
    }

    ConfirmDialog {
        id: gifClearConfirm
        property string kind: ""
        function open(k) { kind = k; title = k === "favorites"
            ? qsTr("Clear saved provider GIFs?") : qsTr("Clear recent GIFs?"); visible = true }
        confirmText: qsTr("Clear")
        confirmKind: "dangerPrimary"
        Label {
            width: 280
            wrapMode: Text.WordWrap
            color: AppTheme.stormTextSecondary
            font.pixelSize: AppTheme.settingsOptionSize
            lineHeight: AppTheme.lineHeightBody
            lineHeightMode: Text.ProportionalHeight
            text: gifClearConfirm.kind === "favorites"
                ? qsTr("Remove every provider GIF you've saved on this device? "
                       + "GIFs you saved out of chats are unaffected. This "
                       + "cannot be undone.")
                : qsTr("Clear the list of recently used GIFs on this device?")
        }
        onAccepted: {
            if (kind === "favorites") app.gif.favorites.clearAll()
            else if (kind === "recent") app.gif.recent.clearAll()
        }
    }

    ConfirmDialog {
        id: starredGifsClearConfirm
        objectName: "starredGifsClearConfirm"
        title: qsTr("Clear images saved on this device?")
        confirmText: qsTr("Delete")
        confirmKind: "dangerPrimary"
        Label {
            width: 280
            wrapMode: Text.WordWrap
            color: AppTheme.stormTextSecondary
            font.pixelSize: AppTheme.settingsOptionSize
            lineHeight: AppTheme.lineHeightBody
            lineHeightMode: Text.ProportionalHeight
            text: qsTr("Delete every image you saved out of a chat from this "
                       + "device? Saved provider GIFs are unaffected — they "
                       + "are only links. This cannot be undone.")
        }
        onAccepted: app.gif.starredStore.clearAll()
    }

    ConfirmDialog {
        id: displayNameClearConfirm
        objectName: "displayNameClearConfirm"
        title: qsTr("Clear your display name?")
        confirmText: qsTr("Clear name")
        confirmKind: "dangerPrimary"
        Label {
            width: 280
            wrapMode: Text.WordWrap
            color: AppTheme.stormTextSecondary
            font.pixelSize: AppTheme.settingsOptionSize
            lineHeight: AppTheme.lineHeightBody
            lineHeightMode: Text.ProportionalHeight
            text: qsTr("People will see your Matrix ID instead. You can set a "
                       + "new display name at any time.")
        }
        onAccepted: app.clearOwnDisplayName()
    }

    Rectangle {
        objectName: "settingsPageGround"
        anchors.fill: parent
        color: AppTheme.settingsPage
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 0

        Rectangle {
            objectName: "settingsHeaderBar"
            Layout.fillWidth: true
            implicitHeight: AppTheme.headerBandHeight
            color: AppTheme.settingsPage
            RowLayout {
                anchors.fill: parent
                anchors.leftMargin: AppTheme.spacing24
                anchors.rightMargin: AppTheme.headerActionGutter
                spacing: AppTheme.spacing8 + 2
                Icon {
                    name: root.sectionIcon(root.section)
                    size: 22
                    color: AppTheme.bolt
                }
                Label {
                    objectName: "settingsHeaderTitle"
                    text: qsTr("Settings")
                    color: AppTheme.settingsHeading
                    font.family: AppTheme.menuFont
                    font.pixelSize: AppTheme.textTitle
                    font.weight: AppTheme.weightBold
                    elide: Label.ElideRight
                    Layout.fillWidth: true
                }
                IconButton {
                    storm: true
                    objectName: "settingsCloseButton"
                    iconName: "close"
                    iconSize: 20
                    Accessible.name: qsTr("Close settings")
                    ToolTip.text: qsTr("Close settings")
                    ToolTip.visible: hovered
                    ToolTip.delay: 500
                    onClicked: root.goBack()
                }
            }
        }
        Rectangle { Layout.fillWidth: true; implicitHeight: 1; color: AppTheme.settingsDivider }

        RowLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            spacing: 0

            Rectangle {
                objectName: "settingsNavColumn"
                Layout.fillHeight: true
                Layout.preferredWidth: root.navCollapsed
                    ? 56 : Math.max(200, Math.min(300, root.width * 0.3))
                Layout.minimumWidth: root.navCollapsed ? 56 : 200
                color: AppTheme.settingsNav
                clip: true

                Flickable {
                    id: navFlick
                    objectName: "settingsNavFlick"
                    anchors.fill: parent
                    contentWidth: width
                    contentHeight: navColumn.height + AppTheme.spacing12 * 2
                    boundsBehavior: Flickable.StopAtBounds
                    clip: true
                    ScrollBar.vertical: AppScrollBar { policy: ScrollBar.AsNeeded }
                    SmoothWheelArea { id: navWheelArea }
                    function ensureVisibleItem(it) {
                        var top = it.mapToItem(navFlick.contentItem, 0, 0).y
                        var bottom = top + it.height
                        if (top < navFlick.contentY)
                            navFlick.contentY = Math.max(0, top - AppTheme.spacing12)
                        else if (bottom > navFlick.contentY + navFlick.height)
                            navFlick.contentY = Math.min(
                                Math.max(0, navFlick.contentHeight - navFlick.height),
                                bottom - navFlick.height + AppTheme.spacing12)
                    }
                ColumnLayout {
                    id: navColumn
                    x: AppTheme.spacing12
                    y: AppTheme.spacing12
                    width: navFlick.width - AppTheme.spacing12 * 2
                    height: Math.max(implicitHeight,
                                     navFlick.height - AppTheme.spacing12 * 2)
                    spacing: 2

                    IconButton {
                        objectName: "settingsNavExpandButton"
                        visible: root.navCollapsed
                        storm: true
                        iconName: "search"
                        Layout.alignment: Qt.AlignHCenter
                        Accessible.name: qsTr("Show settings names and search")
                        ToolTip.text: qsTr("Show settings names and search")
                        ToolTip.visible: hovered
                        ToolTip.delay: 500
                        onClicked: root.navOpenAtNarrow = true
                    }
                    RowLayout {
                        visible: !root.navCollapsed
                        spacing: AppTheme.spacing8
                        Layout.leftMargin: AppTheme.spacing8
                        Layout.topMargin: AppTheme.spacing4
                        Layout.bottomMargin: 0
                        Icon {
                            name: "bolt"
                            size: 15
                            color: AppTheme.bolt
                        }
                        Label {
                            text: qsTr("Settings")
                            color: AppTheme.settingsHeading
                            font.family: AppTheme.menuFont
                            font.pixelSize: AppTheme.textTitle
                            font.weight: AppTheme.weightBold
                            Layout.fillWidth: true
                        }
                        IconButton {
                            objectName: "settingsNavCollapseButton"
                            visible: root.navNarrow
                            storm: true
                            iconName: "chevron_left"
                            size: "sm"
                            Accessible.name: qsTr("Show icons only")
                            ToolTip.text: qsTr("Show icons only")
                            ToolTip.visible: hovered
                            ToolTip.delay: 500
                            onClicked: root.navOpenAtNarrow = false
                        }
                    }

                    RowLayout {
                        visible: !root.navCollapsed
                        Layout.fillWidth: true
                        Layout.bottomMargin: AppTheme.spacing4
                        spacing: AppTheme.spacing6
                        AppTextField {
                            id: settingsSearchField
                            objectName: "settingsSearchField"
                            Layout.fillWidth: true
                            searchIcon: true
                            clearButton: true
                            storm: true
                            placeholderText: qsTr("Search settings…")
                            Accessible.name: qsTr("Search settings")
                            onTextChanged: {
                                root.settingsSearchQuery = text
                                navFlick.contentY = 0
                                if (root.openSettingsLink(text))
                                    Qt.callLater(function() {
                                        settingsSearchField.text = ""
                                    })
                            }
                            onAccepted: {
                                if (root.matchedSearchResults.length > 0)
                                    root.revealSearchResult(
                                        root.matchedSearchResults[0])
                            }
                        }
                        MenuKeycap {
                            keys: {
                                var _rev = app.shortcuts.bindingRevision
                                return app.shortcuts.sequenceFor(
                                    "app.openSettings")
                            }
                        }
                    }

                    ColumnLayout {
                        objectName: "settingsSearchResults"
                        visible: !root.navCollapsed
                                 && root.settingsSearchQuery.trim().length > 0
                        Layout.fillWidth: true
                        spacing: AppTheme.spacing4

                        Label {
                            objectName: "settingsSearchNoResults"
                            visible: root.matchedSearchResults.length === 0
                            Layout.fillWidth: true
                            text: qsTr("No matching settings")
                            color: AppTheme.stormTextMuted
                            font.pixelSize: AppTheme.settingsHintSize
                        }

                        Repeater {
                            model: root.matchedSearchResults
                            delegate: Rectangle {
                                id: resultRow
                                required property var modelData
                                required property int index
                                objectName: "settingsSearchResult_" + index
                                Layout.fillWidth: true
                                radius: AppTheme.radiusLg
                                color: resultHover.hovered
                                       ? AppTheme.selectedHover : "transparent"
                                implicitHeight: resultContent.implicitHeight
                                                + AppTheme.spacing8

                                RowLayout {
                                    id: resultContent
                                    anchors.left: parent.left
                                    anchors.right: parent.right
                                    anchors.verticalCenter: parent.verticalCenter
                                    anchors.margins: AppTheme.spacing8
                                    spacing: AppTheme.spacing8

                                    ColumnLayout {
                                        Layout.fillWidth: true
                                        spacing: 0
                                        Label {
                                            objectName: "settingsSearchResultTitle_"
                                                        + resultRow.index
                                            Layout.fillWidth: true
                                            textFormat: Text.StyledText
                                            text: root.highlightedTitle(
                                                resultRow.modelData.title,
                                                root.settingsSearchQuery)
                                            color: AppTheme.stormText
                                            font.pixelSize: AppTheme.settingsOptionSize
                                            font.weight: AppTheme.weightStrong
                                            elide: Label.ElideRight
                                        }
                                        Label {
                                            Layout.fillWidth: true
                                            text: resultRow.modelData.breadcrumb
                                            color: AppTheme.stormTextMuted
                                            font.pixelSize: AppTheme.settingsHintSize
                                            elide: Label.ElideRight
                                        }
                                        TapHandler {
                                            onTapped: root.revealSearchResult(
                                                resultRow.modelData)
                                        }

                                        SegmentedControl {
                                            storm: true
                                            objectName: "settingsSearchInlineMessageLayout_" + resultRow.index
                                            visible: resultRow.modelData.control === "messageLayout"
                                            dense: true
                                            Layout.topMargin: AppTheme.spacing4
                                            model: [
                                                { label: qsTr("Modern"), value: 0 },
                                                { label: qsTr("Bubbles"), value: 1 },
                                                { label: qsTr("Compact"), value: 2 },
                                            ]
                                            current: app.settings.messageLayout
                                            onActivated: (value) =>
                                                app.settings.messageLayout = value
                                        }

                                        SegmentedControl {
                                            storm: true
                                            objectName: "settingsSearchInlineRailDepth_" + resultRow.index
                                            visible: resultRow.modelData.control === "spacesRailDepth"
                                            dense: true
                                            enabled: app.settings.spacesRailVisible
                                            opacity: enabled ? 1.0 : 0.5
                                            Layout.topMargin: AppTheme.spacing4
                                            model: [
                                                { label: qsTr("Regions"), value: 0 },
                                                { label: qsTr("Classic"), value: 1 },
                                            ]
                                            current: app.settings.spacesRailDepthStyle
                                            onActivated: (value) =>
                                                app.settings.spacesRailDepthStyle = value
                                        }
                                    }

                                    IconButton {
                                        storm: true
                                        objectName: "settingsSearchResultCopyLink_"
                                                    + resultRow.index
                                        iconName: "link"
                                        size: "sm"
                                        Accessible.name: qsTr("Copy link to this setting")
                                        ToolTip.text: qsTr("Copy link to this setting")
                                        ToolTip.visible: hovered
                                        ToolTip.delay: 500
                                        onClicked: root.copyToClipboard(
                                            root.settingsLink(
                                                resultRow.modelData.section,
                                                resultRow.modelData.anchor))
                                    }
                                    AppSwitch {
                                        objectName: "settingsSearchInlineMatchSystem_" + resultRow.index
                                        visible: resultRow.modelData.control === "matchSystem"
                                        checked: app.settings.theme === 0
                                        Accessible.name: qsTr("Match system light/dark")
                                        onToggled: app.settings.theme =
                                            app.settings.theme === 0
                                                ? AppTheme.effectiveTheme : 0
                                    }
                                    AppSwitch {
                                        objectName: "settingsSearchInlineShowRoomActivity_" + resultRow.index
                                        visible: resultRow.modelData.control === "showRoomActivity"
                                        checked: app.settings.showRoomActivity
                                        Accessible.name: qsTr("Show room activity")
                                        onToggled: app.settings.showRoomActivity =
                                            !app.settings.showRoomActivity
                                    }
                                    AppSwitch {
                                        objectName: "settingsSearchInlineAutoLoadPreviews_" + resultRow.index
                                        visible: resultRow.modelData.control === "autoLoadLinkPreviews"
                                        checked: app.settings.autoLoadLinkPreviews
                                        Accessible.name: qsTr(
                                            "Automatically load previews in unencrypted rooms")
                                        onToggled: app.settings.autoLoadLinkPreviews =
                                            !app.settings.autoLoadLinkPreviews
                                    }
                                    AppSwitch {
                                        objectName: "settingsSearchInlineNotificationsEnabled_" + resultRow.index
                                        visible: resultRow.modelData.control === "notificationsEnabled"
                                        checked: app.settings.notificationsEnabled
                                        Accessible.name: qsTr("Desktop notifications")
                                        onToggled: app.settings.notificationsEnabled =
                                            !app.settings.notificationsEnabled
                                    }
                                    AppSwitch {
                                        objectName: "settingsSearchInlineShowMembership_" + resultRow.index
                                        visible: resultRow.modelData.control === "showMembershipEvents"
                                        enabled: app.settings.showRoomActivity
                                        checked: app.settings.showMembershipEvents
                                        Accessible.name: qsTr("Joins, leaves and invites")
                                        onToggled: app.settings.showMembershipEvents =
                                            !app.settings.showMembershipEvents
                                    }
                                    AppSwitch {
                                        objectName: "settingsSearchInlineShowProfileChanges_" + resultRow.index
                                        visible: resultRow.modelData.control === "showProfileChangeEvents"
                                        enabled: app.settings.showRoomActivity
                                        checked: app.settings.showProfileChangeEvents
                                        Accessible.name: qsTr("Display name and avatar changes")
                                        onToggled: app.settings.showProfileChangeEvents =
                                            !app.settings.showProfileChangeEvents
                                    }
                                    AppSwitch {
                                        objectName: "settingsSearchInlineShowHiddenEvents_" + resultRow.index
                                        visible: resultRow.modelData.control === "showHiddenEvents"
                                        checked: app.settings.showHiddenEvents
                                        Accessible.name: qsTr("Show hidden events")
                                        onToggled: app.settings.showHiddenEvents =
                                            !app.settings.showHiddenEvents
                                    }
                                    AppSwitch {
                                        objectName: "settingsSearchInlineShowRedactions_" + resultRow.index
                                        visible: resultRow.modelData.control === "showRedactions"
                                        checked: app.settings.showRedactions
                                        Accessible.name: qsTr("Show a placeholder for removed messages")
                                        onToggled: app.settings.showRedactions =
                                            !app.settings.showRedactions
                                    }
                                    AppSwitch {
                                        objectName: "settingsSearchInlineThreadRootCollapsed_" + resultRow.index
                                        visible: resultRow.modelData.control === "threadRootCollapsed"
                                        checked: app.settings.threadRootCollapsed
                                        Accessible.name: qsTr("Collapse the thread's first message")
                                        onToggled: app.settings.threadRootCollapsed =
                                            !app.settings.threadRootCollapsed
                                    }
                                    AppSwitch {
                                        objectName: "settingsSearchInlineCollapseEmbeds_" + resultRow.index
                                        visible: resultRow.modelData.control === "collapseEmbeds"
                                        checked: app.settings.collapseEmbeds
                                        Accessible.name: qsTr("Collapse media and link embeds")
                                        onToggled: app.settings.collapseEmbeds =
                                            !app.settings.collapseEmbeds
                                    }
                                    AppSwitch {
                                        objectName: "settingsSearchInlineLargeEmoji_" + resultRow.index
                                        visible: resultRow.modelData.control === "largeEmoji"
                                        checked: app.settings.largeEmoji
                                        Accessible.name: qsTr("Show emoji-only messages large")
                                        onToggled: app.settings.largeEmoji =
                                            !app.settings.largeEmoji
                                    }
                                    AppSwitch {
                                        objectName: "settingsSearchInlineJumpToNewestOnSend_" + resultRow.index
                                        visible: resultRow.modelData.control === "jumpToNewestOnSend"
                                        checked: app.settings.jumpToNewestOnSend
                                        Accessible.name: qsTr("Go to the newest message when I send")
                                        onToggled: app.settings.jumpToNewestOnSend =
                                            !app.settings.jumpToNewestOnSend
                                    }
                                    AppSwitch {
                                        objectName: "settingsSearchInlineReducedMotion_" + resultRow.index
                                        visible: resultRow.modelData.control === "reducedMotion"
                                        checked: app.settings.reducedMotion
                                        Accessible.name: qsTr("Reduce motion")
                                        onToggled: app.settings.reducedMotion =
                                            !app.settings.reducedMotion
                                    }
                                    AppSwitch {
                                        objectName: "settingsSearchInlineFocusMode_" + resultRow.index
                                        visible: resultRow.modelData.control === "focusMode"
                                        checked: app.settings.focusMode
                                        Accessible.name: qsTr("Focus mode")
                                        onToggled: app.settings.focusMode =
                                            !app.settings.focusMode
                                    }
                                    AppSwitch {
                                        objectName: "settingsSearchInlineLowVision_" + resultRow.index
                                        visible: resultRow.modelData.control === "lowVision"
                                        checked: app.settings.lowVision
                                        Accessible.name: qsTr("Low vision preset")
                                        onToggled: app.settings.lowVision =
                                            !app.settings.lowVision
                                    }
                                    AppSwitch {
                                        objectName: "settingsSearchInlineSmoothScrolling_" + resultRow.index
                                        visible: resultRow.modelData.control === "smoothScrolling"
                                        checked: app.settings.smoothScrolling
                                        Accessible.name: qsTr("Smooth scrolling")
                                        onToggled: app.settings.smoothScrolling =
                                            !app.settings.smoothScrolling
                                    }
                                    AppSwitch {
                                        objectName: "settingsSearchInlineAlwaysShowScrollbars_" + resultRow.index
                                        visible: resultRow.modelData.control === "alwaysShowScrollbars"
                                        checked: app.settings.alwaysShowScrollbars
                                        Accessible.name: qsTr("Always show scrollbars")
                                        onToggled: app.settings.alwaysShowScrollbars =
                                            !app.settings.alwaysShowScrollbars
                                    }
                                    AppSwitch {
                                        objectName: "settingsSearchInlineSpaceBanners_" + resultRow.index
                                        visible: resultRow.modelData.control === "spaceBannersVisible"
                                        checked: app.settings.spaceBannersVisible
                                        Accessible.name: qsTr("Show Space banners")
                                        onToggled: app.settings.spaceBannersVisible =
                                            !app.settings.spaceBannersVisible
                                    }
                                    AppSwitch {
                                        objectName: "settingsSearchInlineKeepRoomOrder_" + resultRow.index
                                        visible: resultRow.modelData.control === "keepRoomListOrderStill"
                                        checked: app.settings.keepRoomListOrderStill
                                        Accessible.name: qsTr("Keep the room list still while I use it")
                                        onToggled: app.settings.keepRoomListOrderStill =
                                            !app.settings.keepRoomListOrderStill
                                    }
                                    AppSwitch {
                                        objectName: "settingsSearchInlineEnterNewline_" + resultRow.index
                                        visible: resultRow.modelData.control === "enterInsertsNewline"
                                        checked: app.settings.enterInsertsNewline
                                        Accessible.name: qsTr("Enter starts a new line")
                                        onToggled: app.settings.enterInsertsNewline =
                                            !app.settings.enterInsertsNewline
                                    }
                                    AppSwitch {
                                        objectName: "settingsSearchInlineVimComposer_" + resultRow.index
                                        visible: resultRow.modelData.control === "vimComposer"
                                        checked: app.settings.vimComposer
                                        Accessible.name: qsTr("Vim-style editing in the composer")
                                        onToggled: app.settings.vimComposer =
                                            !app.settings.vimComposer
                                    }
                                    AppSwitch {
                                        objectName: "settingsSearchInlineVimShowModeBadge_" + resultRow.index
                                        visible: resultRow.modelData.control === "vimShowModeBadge"
                                        checked: app.settings.vimShowModeBadge
                                        enabled: app.settings.vimComposer
                                        Accessible.name: qsTr("Show the Vim mode badge")
                                        onToggled: app.settings.vimShowModeBadge =
                                            !app.settings.vimShowModeBadge
                                    }
                                    AppSwitch {
                                        objectName: "settingsSearchInlineShowAccountCue_" + resultRow.index
                                        visible: resultRow.modelData.control === "showAccountCue"
                                        checked: app.settings.showAccountCue
                                        Accessible.name: qsTr("Show which account you're sending from")
                                        onToggled: app.settings.showAccountCue =
                                            !app.settings.showAccountCue
                                    }
                                    AppSwitch {
                                        objectName: "settingsSearchInlineTextAsCaption_" + resultRow.index
                                        visible: resultRow.modelData.control === "sendTextAsCaption"
                                        checked: app.settings.sendTextAsCaption
                                        Accessible.name: qsTr(
                                            "Send text with an attachment as its caption")
                                        onToggled: app.settings.sendTextAsCaption =
                                            !app.settings.sendTextAsCaption
                                    }
                                    AppSwitch {
                                        objectName: "settingsSearchInlineEmojiShortcodeAutoConvert_" + resultRow.index
                                        visible: resultRow.modelData.control === "emojiShortcodeAutoConvert"
                                        checked: app.settings.emojiShortcodeAutoConvert
                                        Accessible.name: qsTr("Convert :shortcode: to emoji")
                                        onToggled: app.settings.emojiShortcodeAutoConvert =
                                            !app.settings.emojiShortcodeAutoConvert
                                    }
                                }
                                HoverHandler { id: resultHover }
                                Accessible.role: Accessible.Button
                                Accessible.name: resultRow.modelData.title + " "
                                    + resultRow.modelData.breadcrumb
                            }
                        }

                        Flow {
                            visible: root.matchedSearchResults.length === 0
                            Layout.fillWidth: true
                            Layout.topMargin: AppTheme.spacing4
                            spacing: AppTheme.spacing4
                            Repeater {
                                model: [
                                    qsTr("theme"), qsTr("background"),
                                    qsTr("gradient"), qsTr("microphone"),
                                    qsTr("notifications"), qsTr("privacy"),
                                ]
                                delegate: Rectangle {
                                    id: quickChip
                                    required property string modelData
                                    radius: AppTheme.radiusPill
                                    color: quickChipHover.hovered
                                           ? AppTheme.stormSelection : AppTheme.stormInset
                                    implicitWidth: quickChipLabel.implicitWidth
                                                   + AppTheme.spacing12
                                    implicitHeight: quickChipLabel.implicitHeight
                                                    + AppTheme.spacing6
                                    Label {
                                        id: quickChipLabel
                                        anchors.centerIn: parent
                                        text: quickChip.modelData
                                        font.pixelSize: AppTheme.settingsHintSize
                                        font.weight: AppTheme.weightMedium
                                        color: AppTheme.stormTextSecondary
                                    }
                                    HoverHandler { id: quickChipHover }
                                    TapHandler {
                                        onTapped: {
                                            settingsSearchField.text = quickChip.modelData
                                            settingsSearchField.forceActiveFocus()
                                        }
                                    }
                                    Accessible.role: Accessible.Button
                                    Accessible.name: qsTr("Search for %1")
                                        .arg(quickChip.modelData)
                                }
                            }
                        }
                    }

                    SettingsNavGroupLabel {
                        objectName: "settingsNavGroup_user"
                        text: qsTr("User")
                        shown: root.navGroupShown(["account", "privacy", "sessions"])
                    }
                    SettingsNavRow {
                        sectionKey: "account"
                        iconName: "account_circle"
                        navLabel: qsTr("Account")
                    }
                    SettingsNavOutlineFor { sectionKey: "account" }
                    SettingsNavRow {
                        sectionKey: "privacy"
                        iconName: "verified_user"
                        navLabel: qsTr("Privacy & security")
                    }
                    SettingsNavOutlineFor { sectionKey: "privacy" }
                    SettingsNavRow {
                        sectionKey: "sessions"
                        iconName: "devices"
                        navLabel: qsTr("Sessions")
                        alert: app.sessionVerificationWarning
                    }

                    SettingsNavGroupLabel {
                        objectName: "settingsNavGroup_interface"
                        text: qsTr("Interface")
                        shown: root.navGroupShown(["appearance", "layout", "chat",
                                                   "shortcuts"])
                    }
                    SettingsNavRow {
                        sectionKey: "appearance"
                        iconName: "palette"
                        navLabel: qsTr("Appearance")
                    }
                    SettingsNavOutlineFor { sectionKey: "appearance" }
                    SettingsNavRow {
                        sectionKey: "layout"
                        iconName: "grid_view"
                        navLabel: qsTr("Layout")
                    }
                    SettingsNavOutlineFor { sectionKey: "layout" }
                    SettingsNavRow {
                        sectionKey: "chat"
                        iconName: "forum"
                        navLabel: qsTr("Chat")
                    }
                    SettingsNavOutlineFor { sectionKey: "chat" }
                    SettingsNavRow {
                        sectionKey: "shortcuts"
                        iconName: "keyboard"
                        navLabel: qsTr("Keyboard shortcuts")
                    }
                    SettingsNavOutlineFor { sectionKey: "shortcuts" }

                    SettingsNavGroupLabel {
                        objectName: "settingsNavGroup_behavior"
                        text: qsTr("Behavior")
                        shown: root.navGroupShown(["notifications", "sound", "labs"])
                    }
                    SettingsNavRow {
                        sectionKey: "notifications"
                        iconName: "notifications"
                        navLabel: qsTr("Notifications")
                    }
                    SettingsNavOutlineFor { sectionKey: "notifications" }
                    SettingsNavRow {
                        sectionKey: "sound"
                        iconName: "volume_up"
                        navLabel: qsTr("Sound & video")
                    }
                    SettingsNavOutlineFor { sectionKey: "sound" }
                    SettingsNavRow {
                        sectionKey: "labs"
                        iconName: "science"
                        navLabel: qsTr("Labs")
                    }
                    Item { Layout.fillHeight: true }

                    ColumnLayout {
                        Layout.fillWidth: true
                        spacing: 0
                        visible: !root.navCollapsed
                                 && root.settingsSearchQuery.trim().length > 0
                        Rectangle {
                            Layout.fillWidth: true
                            implicitHeight: 1
                            color: AppTheme.stormBorder
                        }
                        Label {
                            objectName: "settingsSearchMatchCounter"
                            Layout.fillWidth: true
                            Layout.topMargin: AppTheme.spacing8
                            Layout.bottomMargin: AppTheme.spacing4
                            Layout.leftMargin: AppTheme.spacing8
                            text: {
                                var sections = 0
                                for (var k in root.matchedSearchSections) {
                                    if (root.matchedSearchSections[k] === true)
                                        sections++
                                }
                                return qsTr("Matches · %1").arg(
                                    qsTr("%n section(s)", "", sections) + " · "
                                    + qsTr("%n setting(s)", "",
                                           root.matchedSearchResults.length))
                            }
                            font.pixelSize: AppTheme.settingsHintSize
                            font.weight: AppTheme.weightMedium
                            color: AppTheme.stormTextMuted
                            elide: Label.ElideRight
                        }
                    }

                    SettingsNavGroupLabel {
                        objectName: "settingsNavGroup_about"
                        text: qsTr("About")
                        shown: root.navGroupShown(["updates", "about"])
                    }
                    SettingsNavRow {
                        sectionKey: "updates"
                        iconName: "download"
                        navLabel: qsTr("Updates")
                    }
                    SettingsNavRow {
                        sectionKey: "about"
                        iconName: "info"
                        navLabel: qsTr("About")
                    }
                }
                }
            }
            Rectangle { Layout.fillHeight: true; implicitWidth: 1; color: AppTheme.settingsDivider }

            Item {
                Layout.fillWidth: true
                Layout.fillHeight: true
            StormBand {
                objectName: "aboutStormBand"
                visible: root.section === "about"
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                height: 190
                backdropColor: AppTheme.stormDeep
            }
            Flickable {
                id: contentFlick
                objectName: "settingsContentFlick"
                anchors.fill: parent
                contentHeight: contentColumn.implicitHeight + AppTheme.spacing24 * 2
                clip: true
                ScrollBar.vertical: AppScrollBar { policy: ScrollBar.AsNeeded }
                SmoothWheelArea { id: settingsWheelArea }
                Connections {
                    target: root
                    function onSectionChanged() {
                        settingsWheelArea.stopGlide()
                        contentFlick.contentY = 0
                        root.ensurePageFocus()
                    }
                }

                TapHandler {
                    acceptedButtons: Qt.LeftButton
                    gesturePolicy: TapHandler.DragThreshold
                    onTapped: {
                        var f = root.Window.window
                                ? root.Window.window.activeFocusItem : null
                        if (!root.isInsideContent(f))
                            contentFlick.forceActiveFocus(Qt.MouseFocusReason)
                    }
                }
                onContentYChanged: root.scheduleOutlineRefresh()
                onContentHeightChanged: root.scheduleOutlineRefresh()

                Item {
                    id: linkMenuLayer
                    objectName: "settingLinkMenuLayer"
                    z: 50
                    x: 0
                    y: 0
                    width: contentFlick.width
                    height: contentFlick.contentHeight
                    TapHandler {
                        acceptedButtons: Qt.RightButton
                        acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
                        onTapped: (point) => {
                            var entry = root.indexEntryAtContentY(
                                point.position.y)
                            if (!entry)
                                return
                            root.linkMenuTarget = root.settingsLink(
                                entry.section, entry.anchor)
                            settingLinkMenu.popup(
                                contentFlick, point.position.x,
                                point.position.y - contentFlick.contentY)
                        }
                    }
                }
                AppMenu {
                    id: settingLinkMenu
                    objectName: "settingLinkMenu"
                    AppMenuItem {
                        objectName: "settingLinkMenuCopy"
                        iconName: "link"
                        text: qsTr("Copy link to this setting")
                        onTriggered: root.copyToClipboard(root.linkMenuTarget)
                    }
                }

                Rectangle {
                    id: searchRevealHalo
                    objectName: "settingsSearchRevealHalo"
                    z: 5
                    opacity: 0
                    enabled: false
                    visible: opacity > 0
                    color: "transparent"
                    radius: AppTheme.radiusMd
                    border.width: 2
                    border.color: AppTheme.bolt
                    function placeOver(target) {
                        var p = target.mapToItem(contentFlick.contentItem, 0, 0)
                        searchRevealHalo.x = p.x - AppTheme.spacing6
                        searchRevealHalo.y = p.y - AppTheme.spacing6
                        searchRevealHalo.width = target.width + AppTheme.spacing6 * 2
                        searchRevealHalo.height = target.height + AppTheme.spacing6 * 2
                    }
                    function flashOver(target) {
                        searchRevealHalo.placeOver(target)
                        haloFlash.restart()
                    }
                    SequentialAnimation {
                        id: haloFlash
                        PropertyAction {
                            target: searchRevealHalo
                            property: "opacity"
                            value: 1.0
                        }
                        PauseAnimation { duration: 400 }
                        NumberAnimation {
                            target: searchRevealHalo
                            property: "opacity"
                            to: 0.0
                            duration: 650
                        }
                    }
                }

                ColumnLayout {
                    id: contentColumn
                    x: AppTheme.spacing24
                    y: AppTheme.spacing24
                    width: Math.min(860, contentFlick.width - AppTheme.spacing24 * 2)
                    spacing: AppTheme.spacing16

                    Label {
                        objectName: "appearanceHeading"
                        visible: root.section === "appearance"
                        text: qsTr("Appearance")
                        color: AppTheme.settingsHeading
                        font.pixelSize: AppTheme.textTitle
                        font.weight: AppTheme.weightBold
                    }
                    Label {
                        visible: root.section === "appearance"
                        Layout.fillWidth: true
                        Layout.topMargin: -AppTheme.spacing12
                        text: qsTr("Theme, colours and gradients, chat background, "
                                   + "text and fonts — per account. How the window "
                                   + "is arranged is under Layout; the timeline and "
                                   + "the message box are under Chat.")
                        color: AppTheme.settingsText
                        font.pixelSize: AppTheme.settingsOptionSize
                        wrapMode: Text.WordWrap
                        lineHeight: AppTheme.lineHeightBody
                        lineHeightMode: Text.ProportionalHeight
                    }
                    Loader {
                        Layout.fillWidth: true
                        Layout.topMargin: -AppTheme.spacing4
                        active: root.sectionLive("appearance")
                        asynchronous: root.section !== "appearance"
                        visible: root.section === "appearance"
                        sourceComponent: ColumnLayout {
                        Layout.fillWidth: true
                        spacing: AppTheme.spacing12

                        SettingsGroupLabel { text: qsTr("Theme") }
                        Flow {
                            id: featuredThemeFlow
                            objectName: "featuredThemeFlow"
                            Layout.fillWidth: true
                            spacing: 14
                            function previewFor(id, name) {
                                var p = AppTheme.paletteForTheme(id)
                                return { id: id, name: name,
                                         frame: p.background, rail: p.sidebar,
                                         bar1: p.border, bar2: p.surface,
                                         accent: p.accent }
                            }
                            Repeater {
                                model: [
                                    featuredThemeFlow.previewFor(9,  qsTr("Indigo Night")),
                                    featuredThemeFlow.previewFor(8,  qsTr("Moss Light")),
                                    featuredThemeFlow.previewFor(10, qsTr("Deep Teal")),
                                    featuredThemeFlow.previewFor(11, qsTr("Storm")),
                                ]
                                delegate: Rectangle {
                                    id: themeCard
                                    required property var modelData
                                    objectName: "featuredThemeCard_" + modelData.id
                                    readonly property bool selectedTheme:
                                        app.settings.theme === modelData.id
                                    readonly property bool inEffect:
                                        app.settings.theme === 0
                                        && AppTheme.effectiveTheme === modelData.id
                                    readonly property bool cardIsLive:
                                        selectedTheme || inEffect
                                    implicitWidth: 150
                                    implicitHeight: previewTop.height
                                                    + Math.ceil(cardFoot.height)
                                    radius: AppTheme.radiusLg
                                    color: AppTheme.stormPanel
                                    border.width: 0
                                    Accessible.role: Accessible.RadioButton
                                    Accessible.name: themeCard.inEffect
                                        ? qsTr("%1 (in effect)").arg(modelData.name)
                                        : modelData.name
                                    Accessible.checked: themeCard.selectedTheme
                                    Accessible.focusable: true
                                    activeFocusOnTab: true
                                    Keys.onReturnPressed: app.settings.theme = modelData.id
                                    Keys.onSpacePressed: app.settings.theme = modelData.id

                                    Rectangle {
                                        anchors.fill: parent
                                        anchors.margins: -3
                                        radius: parent.radius + 3
                                        z: -1
                                        visible: themeCard.cardIsLive
                                        color: "transparent"
                                        border.width: 3
                                        border.color: Qt.alpha(AppTheme.bolt,
                                                               0.18)
                                    }
                                    Rectangle {
                                        anchors.fill: parent
                                        anchors.margins: -6
                                        radius: parent.radius + 6
                                        z: -1
                                        visible: themeCard.activeFocus
                                        color: "transparent"
                                        border.width: 2
                                        border.color: AppTheme.bolt
                                    }

                                    Rectangle {
                                        id: previewTop
                                        objectName: "themeCardPreview_" + themeCard.modelData.id
                                        anchors.top: parent.top
                                        anchors.left: parent.left
                                        anchors.right: parent.right
                                        height: 96
                                        color: themeCard.modelData.frame
                                        topLeftRadius: AppTheme.radiusLg - 1
                                        topRightRadius: AppTheme.radiusLg - 1
                                        Rectangle {
                                            x: 10; y: 10
                                            width: 26
                                            height: parent.height - 20
                                            radius: 6
                                            color: themeCard.modelData.rail
                                        }
                                        Column {
                                            id: previewBars
                                            x: 10 + 26 + 6
                                            y: 10
                                            spacing: 6
                                            readonly property real barSpan:
                                                previewTop.width - x - 10
                                            Rectangle {
                                                width: previewBars.barSpan * 0.7
                                                height: 8
                                                radius: 4
                                                color: themeCard.modelData.bar1
                                            }
                                            Rectangle {
                                                width: previewBars.barSpan * 0.5
                                                height: 8
                                                radius: 4
                                                color: themeCard.modelData.bar2
                                            }
                                            Rectangle {
                                                objectName: "themeCardAccentBar_" + themeCard.modelData.id
                                                width: previewBars.barSpan * 0.6
                                                height: 8
                                                radius: 4
                                                color: themeCard.modelData.accent
                                            }
                                        }
                                    }

                                    Rectangle {
                                        id: cardFoot
                                        objectName: "themeCardFoot_"
                                                    + themeCard.modelData.id
                                        anchors.top: previewTop.bottom
                                        anchors.left: parent.left
                                        anchors.right: parent.right
                                        height: footRow.implicitHeight + 20
                                        color: AppTheme.stormPanel
                                        bottomLeftRadius: AppTheme.radiusLg - 1
                                        bottomRightRadius: AppTheme.radiusLg - 1
                                        RowLayout {
                                            id: footRow
                                            anchors.fill: parent
                                            anchors.leftMargin: 12
                                            anchors.rightMargin: 12
                                            spacing: 8
                                            Rectangle {
                                                objectName: "themeCardRadio_"
                                                            + themeCard.modelData.id
                                                implicitWidth: 14
                                                implicitHeight: 14
                                                radius: 7
                                                color: themeCard.selectedTheme
                                                       ? AppTheme.bolt : "transparent"
                                                border.width: 2
                                                border.color: themeCard.cardIsLive
                                                              ? AppTheme.bolt
                                                              : AppTheme.stormTextMuted
                                                Rectangle {
                                                    anchors.centerIn: parent
                                                    width: 5; height: 5; radius: 2.5
                                                    visible: themeCard.selectedTheme
                                                    color: AppTheme.stormText
                                                }
                                            }
                                            Label {
                                                horizontalAlignment: Text.AlignLeft
                                                text: themeCard.modelData.name
                                                textFormat: Text.PlainText
                                                color: AppTheme.stormText
                                                font.pixelSize: AppTheme.settingsOptionSize
                                                font.weight: AppTheme.weightStrong
                                                elide: Label.ElideRight
                                                Layout.fillWidth: true
                                            }
                                        }
                                    }

                                    Rectangle {
                                        objectName: "themeCardOutline_"
                                                    + themeCard.modelData.id
                                        anchors.fill: parent
                                        z: 5
                                        radius: AppTheme.radiusLg
                                        color: "transparent"
                                        border.width: themeCard.cardIsLive ? 2 : 1
                                        border.color: themeCard.cardIsLive
                                                      ? AppTheme.bolt
                                                      : AppTheme.stormTextMuted
                                    }

                                    TapHandler {
                                        onTapped: app.settings.theme =
                                            themeCard.modelData.id
                                    }
                                    HoverHandler { cursorShape: Qt.PointingHandCursor }
                                }
                            }
                        }

                        SettingsGroupLabel { text: qsTr("More themes") }
                        Flow {
                            Layout.fillWidth: true
                            spacing: AppTheme.spacing8
                            Repeater {
                                model: AppTheme.themeList.filter(
                                    (t) => t.id !== 8 && t.id !== 9 && t.id !== 10
                                           && t.id !== 11 && t.id !== 12)
                                delegate: Rectangle {
                                    id: miniThemeCard
                                    required property var modelData
                                    objectName: "miniThemeCard_" + modelData.id
                                    readonly property var pal:
                                        AppTheme.paletteForTheme(modelData.id)
                                    readonly property bool selectedTheme:
                                        app.settings.theme === modelData.id
                                    implicitWidth: miniRow.implicitWidth + 24
                                    implicitHeight: 34
                                    radius: AppTheme.radiusTile
                                    color: selectedTheme ? AppTheme.stormSelection
                                           : miniHover.hovered
                                             ? Qt.alpha(AppTheme.stormSelection, 0.55)
                                             : AppTheme.stormInset
                                    // Integer border: 1.5px renders as two
                                    // half-covered rows.
                                    border.width: selectedTheme ? 2 : 0
                                    border.color: AppTheme.bolt
                                    Accessible.role: Accessible.RadioButton
                                    Accessible.name: modelData.name
                                    Accessible.focusable: true
                                    activeFocusOnTab: true
                                    Keys.onReturnPressed: app.settings.theme = modelData.id
                                    Keys.onSpacePressed: app.settings.theme = modelData.id
                                    Rectangle {
                                        anchors.fill: parent
                                        anchors.margins: -3
                                        radius: parent.radius + 3
                                        visible: miniThemeCard.activeFocus
                                        color: "transparent"
                                        border.width: 2
                                        border.color: AppTheme.bolt
                                    }
                                    RowLayout {
                                        id: miniRow
                                        anchors.centerIn: parent
                                        spacing: 6
                                        Rectangle {
                                            implicitWidth: 12; implicitHeight: 12
                                            radius: 4
                                            color: miniThemeCard.pal.background
                                            border.color: miniThemeCard.pal.border
                                            Rectangle {
                                                anchors.right: parent.right
                                                anchors.bottom: parent.bottom
                                                width: 5; height: 5; radius: 2
                                                color: miniThemeCard.pal.accent
                                            }
                                        }
                                        Label {
                                            text: miniThemeCard.modelData.name
                                            textFormat: Text.PlainText
                                            color: miniThemeCard.selectedTheme
                                                   ? AppTheme.stormText
                                                   : AppTheme.stormTextSecondary
                                            font.pixelSize: AppTheme.settingsHintSize
                                            font.weight: AppTheme.weightStrong
                                        }
                                    }
                                    TapHandler {
                                        onTapped: app.settings.theme =
                                            miniThemeCard.modelData.id
                                    }
                                    HoverHandler {
                                        id: miniHover
                                        cursorShape: Qt.PointingHandCursor
                                    }
                                }
                            }
                        }

                        SettingsGroupLabel { text: qsTr("Custom colours and gradients") }
                        Rectangle {
                            id: customThemeRow
                            objectName: "customThemeRow"
                            Layout.fillWidth: true
                            implicitHeight: customThemeLayout.implicitHeight
                                            + AppTheme.spacing12 * 2
                            radius: AppTheme.radiusTile
                            readonly property bool selectedTheme:
                                app.settings.theme === 12
                            color: selectedTheme ? AppTheme.stormSelection
                                                 : AppTheme.stormInset
                            border.width: selectedTheme ? 2 : 0
                            border.color: AppTheme.bolt

                            RowLayout {
                                id: customThemeLayout
                                anchors.fill: parent
                                anchors.margins: AppTheme.spacing12
                                spacing: AppTheme.spacing12

                                Row {
                                    spacing: 2
                                    Repeater {
                                        model: app.customTheme.exists
                                               ? ["rail", "roomList", "timelineBackground",
                                                  "sidePanel", "accent"]
                                               : []
                                        delegate: Rectangle {
                                            id: stripSwatch
                                            required property string modelData
                                            width: 10
                                            height: 28
                                            radius: 2
                                            color: {
                                                var o = app.customTheme.colors
                                                var pal = AppTheme.paletteForTheme(12)
                                                return pal[modelData] !== undefined
                                                       ? pal[modelData]
                                                       : AppTheme.stormTextMuted
                                            }
                                            readonly property var gradientSpec:
                                                AppTheme.inheritedGradient(
                                                    modelData,
                                                    app.customTheme.gradients,
                                                    app.customTheme.colors)
                                            ThemedSurface {
                                                anchors.fill: parent
                                                visible: stripSwatch.gradientSpec !== null
                                                role: stripSwatch.modelData
                                                flatFill: false
                                                specOverride: stripSwatch.gradientSpec
                                            }
                                        }
                                    }
                                }

                                ColumnLayout {
                                    Layout.fillWidth: true
                                    spacing: 2
                                    Label {
                                        text: !app.customTheme.exists
                                              ? qsTr("Build your own theme")
                                              : app.customTheme.name.length > 0
                                                ? app.customTheme.name
                                                : qsTr("Your theme")
                                        textFormat: Text.PlainText
                                        color: AppTheme.stormText
                                        font.pixelSize: AppTheme.settingsOptionSize
                                        font.weight: AppTheme.weightStrong
                                    }
                                    Label {
                                        Layout.fillWidth: true
                                        wrapMode: Text.WordWrap
                                        lineHeight: AppTheme.lineHeightBody
                                        lineHeightMode: Text.ProportionalHeight
                                        text: !app.customTheme.exists
                                              ? qsTr("Pick a colour for any part of the window, or a gradient for its large areas, and watch a sample room repaint.")
                                              : app.customTheme.themes.length > 1
                                                ? qsTr("%n colour(s) changed. %1 themes saved.",
                                                       "custom theme summary",
                                                       app.customTheme.overrideCount)
                                                      .arg(app.customTheme.themes.length)
                                                : qsTr("%n colour(s) changed. Pick a colour for any part of the window.",
                                                       "custom theme summary",
                                                       app.customTheme.overrideCount)
                                        color: AppTheme.stormTextMuted
                                        font.pixelSize: AppTheme.settingsHintSize
                                    }
                                    Label {
                                        objectName: "customThemeGradientSummary"
                                        Layout.fillWidth: true
                                        visible: text.length > 0
                                        elide: Text.ElideRight
                                        textFormat: Text.PlainText
                                        color: AppTheme.stormTextSecondary
                                        font.pixelSize: AppTheme.settingsHintSize
                                        text: {
                                            var g = app.customTheme.gradients
                                            var roles = app.customTheme.roles
                                            var names = []
                                            for (var i = 0; g && i < roles.length; ++i) {
                                                if (g[roles[i].key])
                                                    names.push(roles[i].label)
                                            }
                                            return names.length > 0
                                                   ? qsTr("Gradients: %1").arg(names.join(", "))
                                                   : ""
                                        }
                                    }
                                    Flow {
                                        Layout.fillWidth: true
                                        Layout.topMargin: AppTheme.spacing6
                                        spacing: AppTheme.spacing8
                                        AppButton {
                                            objectName: "customThemeEditButton"
                                            kind: app.customTheme.exists ? "secondary"
                                                                         : "primary"
                                            storm: true
                                            text: app.customTheme.exists ? qsTr("Edit colours")
                                                                         : qsTr("Create a theme")
                                            onClicked: {
                                                root.themeEditorStartRole = ""
                                                themeEditorLoader.active = true
                                            }
                                        }
                                        AppButton {
                                            objectName: "customThemeGradientButton"
                                            storm: true
                                            iconName: "palette"
                                            text: qsTr("Add a gradient")
                                            Accessible.description: qsTr(
                                                "Opens the theme editor on the "
                                                + "conversation background, where "
                                                + "you can choose a gradient")
                                            onClicked: {
                                                root.themeEditorStartRole = "background"
                                                themeEditorLoader.active = true
                                            }
                                        }
                                        AppButton {
                                            objectName: "customThemeUseButton"
                                            storm: true
                                            visible: app.customTheme.exists
                                                     && !customThemeRow.selectedTheme
                                            text: qsTr("Use this theme")
                                            onClicked: app.settings.theme = 12
                                        }
                                    }
                                }
                            }
                        }

                        Loader {
                            id: themeEditorLoader
                            objectName: "themeEditorLoader"
                            active: false
                            sourceComponent: ThemeEditorDialog {
                                initialRole: root.themeEditorStartRole
                            }
                            onLoaded: item.open()
                            onActiveChanged: {
                                if (!active)
                                    root.themeEditorStartRole = ""
                            }
                            Connections {
                                target: themeEditorLoader.item
                                function onClosed() {
                                    themeEditorLoader.active = false
                                }
                            }
                            Connections {
                                target: app.demo
                                enabled: app.screenshotDemoActive
                                function onDemoOpenThemeEditor(role) {
                                    root.themeEditorStartRole = role
                                    themeEditorLoader.active = true
                                }
                            }
                        }

                        AbstractButton {
                            id: matchSystemSwitch
                            objectName: "matchSystemSwitch"
                            Layout.topMargin: AppTheme.spacing8
                            implicitWidth: matchRow.implicitWidth
                            implicitHeight: 24
                            hoverEnabled: true
                            focusPolicy: Qt.TabFocus
                            checkable: true
                            checked: app.settings.theme === 0
                            Accessible.role: Accessible.CheckBox
                            Accessible.name: qsTr("Match system light/dark")
                            onClicked: app.settings.theme =
                                app.settings.theme === 0 ? AppTheme.effectiveTheme : 0
                            contentItem: RowLayout {
                                id: matchRow
                                spacing: 10
                                Rectangle {
                                    objectName: "matchSystemTrack"
                                    readonly property bool hot:
                                        matchSystemSwitch.hovered
                                        || matchSystemSwitch.down
                                    implicitWidth: 36
                                    implicitHeight: 20
                                    radius: AppTheme.radiusPill
                                    color: {
                                        if (app.settings.theme === 0)
                                            return hot ? AppTheme.accentHover
                                                       : AppTheme.bolt
                                        return hot ? Qt.lighter(
                                                         AppTheme.stormBorderStrong, 1.18)
                                                   : AppTheme.stormBorderStrong
                                    }
                                    Behavior on color {
                                        enabled: !AppTheme.reducedMotion
                                        ColorAnimation { duration: 120 }
                                    }
                                    Rectangle {
                                        width: 16; height: 16; radius: 8
                                        scale: matchSystemSwitch.down ? 1.12 : 1.0
                                        Behavior on scale {
                                            enabled: !AppTheme.reducedMotion
                                            NumberAnimation { duration: 90 }
                                        }
                                        color: app.settings.theme === 0
                                               ? AppTheme.boltInk : "#FFFFFF"
                                        y: 2
                                        x: app.settings.theme === 0 ? 18 : 2
                                        Behavior on x {
                                            NumberAnimation { duration: 150 }
                                        }
                                    }
                                }
                                Label {
                                    text: qsTr("Match system light/dark")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                }
                            }
                            background: Item {}
                            Rectangle {
                                anchors.fill: parent
                                anchors.margins: -4
                                radius: AppTheme.radiusMd
                                color: "transparent"
                                border.width: 2
                                border.color: AppTheme.bolt
                                visible: matchSystemSwitch.visualFocus
                            }
                        }
                        Label {
                            Layout.fillWidth: true
                            Layout.leftMargin: AppTheme.spacing4
                            wrapMode: Text.WordWrap
                            lineHeight: AppTheme.lineHeightBody
                            lineHeightMode: Text.ProportionalHeight
                            color: AppTheme.stormTextMuted
                            font.pixelSize: AppTheme.settingsHintSize
                            text: qsTr("When on, Lightning follows the system scheme: "
                                       + "Moss Light in light mode, Indigo Night in dark mode.")
                        }

                        ChatBackgroundSettings {
                            objectName: "chatBackgroundSettingsSection"
                            Layout.fillWidth: true
                            onMakeGradientRequested: {
                                root.themeEditorStartRole = "background"
                                themeEditorLoader.active = true
                            }
                        }

                        SettingsGroupLabel { text: qsTr("Text size") }
                        RowLayout {
                            Layout.fillWidth: true
                            spacing: AppTheme.spacing12
                            Label {
                                text: "A"
                                color: AppTheme.stormTextMuted
                                font.pixelSize: AppTheme.scaled(12)
                                Layout.preferredWidth: 20
                            }
                            Slider {
                                id: textScaleSlider
                                objectName: "textScaleSlider"
                                implicitHeight: 24
                                Layout.fillWidth: true
                                Layout.maximumWidth: 320
                                from: 75
                                to: 150
                                stepSize: 5
                                snapMode: Slider.SnapAlways
                                value: app.settings.textScale
                                onMoved: if (!pressed)
                                    app.settings.textScale = Math.round(value)
                                onPressedChanged: if (!pressed)
                                    app.settings.textScale = Math.round(value)
                                Accessible.name: qsTr("Message text size")
                                background: Rectangle {
                                    x: textScaleSlider.leftPadding
                                    y: textScaleSlider.topPadding
                                       + textScaleSlider.availableHeight / 2 - 2
                                    width: textScaleSlider.availableWidth
                                    height: 4
                                    radius: AppTheme.radiusPill
                                    color: AppTheme.stormInset
                                    Rectangle {
                                        x: textScaleSlider.mirrored ? parent.width - width : 0
                                        width: (textScaleSlider.mirrored ? 1 - textScaleSlider.visualPosition : textScaleSlider.visualPosition)
                                               * parent.width
                                        height: parent.height
                                        radius: AppTheme.radiusPill
                                        color: AppTheme.bolt
                                    }
                                }
                                handle: Rectangle {
                                    x: textScaleSlider.leftPadding
                                       + textScaleSlider.visualPosition
                                         * (textScaleSlider.availableWidth - width)
                                    y: textScaleSlider.topPadding
                                       + textScaleSlider.availableHeight / 2
                                       - height / 2
                                    width: 16; height: 16; radius: 8
                                    color: "#FFFFFF"
                                    Rectangle {
                                        anchors.fill: parent
                                        anchors.topMargin: 1
                                        anchors.bottomMargin: -1
                                        radius: 8
                                        z: -1
                                        color: "#40000000"
                                    }
                                    border.width: textScaleSlider.visualFocus ? 2 : 1
                                    border.color: textScaleSlider.visualFocus
                                                  ? AppTheme.bolt
                                                  : AppTheme.stormBorderStrong
                                }
                            }
                            Label {
                                text: "A"
                                color: AppTheme.stormTextMuted
                                font.pixelSize: AppTheme.scaled(18)
                                Layout.preferredWidth: 20
                            }
                            SettingsPercentBox {
                                objectName: "textScalePercentBox"
                                slider: textScaleSlider
                                follows: app.settings.textScale
                            }
                        }
                        Label {
                            Layout.fillWidth: true
                            Layout.leftMargin: AppTheme.spacing4
                            wrapMode: Text.WordWrap
                            lineHeight: AppTheme.lineHeightBody
                            lineHeightMode: Text.ProportionalHeight
                            color: AppTheme.stormTextMuted
                            font.pixelSize: AppTheme.settingsHintSize
                            text: qsTr("Scales message, list and Settings text, "
                                       + "and the Spaces rail with it, so its "
                                       + "nesting levels stay readable at any "
                                       + "size. Icons and the window layout keep "
                                       + "their size — Interface zoom below "
                                       + "scales the whole window.")
                        }

                        SettingsGroupLabel { text: qsTr("Interface zoom") }
                        RowLayout {
                            Layout.fillWidth: true
                            spacing: AppTheme.spacing12
                            Item { Layout.preferredWidth: 20 }
                            Slider {
                                id: interfaceZoomSlider
                                objectName: "interfaceZoomSlider"
                                implicitHeight: 24
                                Layout.fillWidth: true
                                Layout.maximumWidth: 320
                                from: 75
                                to: 150
                                stepSize: 5
                                snapMode: Slider.SnapAlways
                                value: app.settings.interfaceZoom
                                onMoved: if (!pressed)
                                    app.settings.interfaceZoom = Math.round(value)
                                onPressedChanged: if (!pressed)
                                    app.settings.interfaceZoom = Math.round(value)
                                Accessible.name: qsTr("Interface zoom")
                                background: Rectangle {
                                    x: interfaceZoomSlider.leftPadding
                                    y: interfaceZoomSlider.topPadding
                                       + interfaceZoomSlider.availableHeight / 2
                                       - 2
                                    width: interfaceZoomSlider.availableWidth
                                    height: 4
                                    radius: AppTheme.radiusPill
                                    color: AppTheme.stormInset
                                    Rectangle {
                                        x: interfaceZoomSlider.mirrored ? parent.width - width : 0
                                        width: (interfaceZoomSlider.mirrored ? 1 - interfaceZoomSlider.visualPosition : interfaceZoomSlider.visualPosition)
                                               * parent.width
                                        height: parent.height
                                        radius: AppTheme.radiusPill
                                        color: AppTheme.bolt
                                    }
                                }
                                handle: Rectangle {
                                    x: interfaceZoomSlider.leftPadding
                                       + interfaceZoomSlider.visualPosition
                                         * (interfaceZoomSlider.availableWidth
                                            - width)
                                    y: interfaceZoomSlider.topPadding
                                       + interfaceZoomSlider.availableHeight / 2
                                       - height / 2
                                    width: 16; height: 16; radius: 8
                                    color: "#FFFFFF"
                                    Rectangle {
                                        anchors.fill: parent
                                        anchors.topMargin: 1
                                        anchors.bottomMargin: -1
                                        radius: 8
                                        z: -1
                                        color: "#40000000"
                                    }
                                    border.width: interfaceZoomSlider.visualFocus
                                                  ? 2 : 1
                                    border.color: interfaceZoomSlider.visualFocus
                                                  ? AppTheme.bolt
                                                  : AppTheme.stormBorderStrong
                                }
                            }
                            Item { Layout.preferredWidth: 20 }
                            SettingsPercentBox {
                                objectName: "interfaceZoomPercentBox"
                                slider: interfaceZoomSlider
                                follows: app.settings.interfaceZoom
                            }
                        }
                        Label {
                            Layout.fillWidth: true
                            Layout.leftMargin: AppTheme.spacing4
                            wrapMode: Text.WordWrap
                            lineHeight: AppTheme.lineHeightBody
                            lineHeightMode: Text.ProportionalHeight
                            color: AppTheme.stormTextMuted
                            font.pixelSize: AppTheme.settingsHintSize
                            text: qsTr("Scales the entire interface — text, "
                                       + "icons and layout. Ctrl+= and Ctrl+- "
                                       + "adjust it anywhere. Takes effect the "
                                       + "next time Lightning starts.")
                        }

                        SettingsGroupLabel { text: qsTr("Text rendering") }
                        AppComboBox {
                            id: textRenderingCombo
                            objectName: "textRenderingCombo"
                            storm: true
                            Layout.fillWidth: true
                            Layout.maximumWidth: 420
                            textRole: "label"
                            valueRole: "value"
                            model: [
                                { label: qsTr("Smooth (default)"), value: 0 },
                                { label: qsTr("Native (follows your system's "
                                              + "font hinting and anti-aliasing)"),
                                  value: 1 }
                            ]
                            function syncFromSetting() {
                                syncToValue(app.settings.textRendering)
                            }
                            Component.onCompleted: syncFromSetting()
                            Connections {
                                target: app.settings
                                function onTextRenderingChanged() {
                                    textRenderingCombo.syncFromSetting()
                                }
                            }
                            onActivated: app.settings.textRendering = currentValue
                            Accessible.name: qsTr("Text rendering")
                        }
                        Label {
                            Layout.fillWidth: true
                            Layout.leftMargin: AppTheme.spacing4
                            wrapMode: Text.WordWrap
                            lineHeight: AppTheme.lineHeightBody
                            lineHeightMode: Text.ProportionalHeight
                            color: AppTheme.stormTextMuted
                            font.pixelSize: AppTheme.settingsHintSize
                            text: qsTr("Native hands text to your system's "
                                       + "font renderer, so it follows its "
                                       + "hinting and anti-aliasing settings. "
                                       + "Takes effect the next time "
                                       + "Lightning starts.")
                        }

                        SettingsGroupLabel { text: qsTr("Font") }
                        ColumnLayout {
                            objectName: "uiFontSelector"
                            Layout.fillWidth: true
                            spacing: AppTheme.spacing4
                            Repeater {
                                model: app.settings.uiFontChoices()
                                ItemDelegate {
                                    id: fontRow
                                    required property string modelData
                                    readonly property bool selected:
                                        app.settings.uiFont === modelData
                                    Layout.fillWidth: true
                                    Layout.maximumWidth: 420
                                    implicitHeight: 56
                                    topPadding: 0
                                    bottomPadding: 0
                                    Accessible.name:
                                        qsTr("Use the %1 font").arg(modelData)
                                    onClicked:
                                        app.settings.uiFont = modelData
                                    background: Rectangle {
                                        radius: AppTheme.radiusMd
                                        color: fontRow.selected
                                               ? AppTheme.stormSelection
                                               : (fontRow.hovered || fontRow.down)
                                                 ? Qt.alpha(AppTheme.stormSelection, 0.55)
                                                 : AppTheme.stormInset
                                        border.width: 1
                                        border.color: fontRow.visualFocus
                                                      ? AppTheme.bolt
                                                      : fontRow.selected
                                                        ? AppTheme.bolt
                                                        : AppTheme.stormBorder
                                    }
                                    contentItem: RowLayout {
                                        spacing: AppTheme.spacing12
                                        ColumnLayout {
                                            Layout.fillWidth: true
                                            spacing: 0
                                            Label {
                                                text: fontRow.modelData
                                                font.family: fontRow.modelData
                                                font.pixelSize: AppTheme.settingsOptionSize
                                                font.weight: AppTheme.weightStrong
                                                color: AppTheme.stormText
                                            }
                                            Label {
                                                text: qsTr("Messages, rooms and settings")
                                                font.family: fontRow.modelData
                                                font.pixelSize: AppTheme.settingsOptionSize
                                                color: AppTheme.stormTextMuted
                                            }
                                        }
                                        Icon {
                                            visible: fontRow.selected
                                            name: "check"
                                            size: 16
                                            color: AppTheme.bolt
                                        }
                                    }
                                }
                            }
                        }
                        Label {
                            Layout.fillWidth: true
                            Layout.leftMargin: AppTheme.spacing4
                            wrapMode: Text.WordWrap
                            lineHeight: AppTheme.lineHeightBody
                            lineHeightMode: Text.ProportionalHeight
                            color: AppTheme.stormTextMuted
                            font.pixelSize: AppTheme.settingsHintSize
                            text: qsTr("Applies to the whole interface. Code, Matrix "
                                       + "IDs, icons, and emoji keep their own fonts.")
                        }

                        SettingsCard {
                            objectName: "systemFontCard"
                            visible: root.fontManager !== null
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8

                                Label {
                                    text: qsTr("Interface font")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    font.weight: AppTheme.weightStrong
                                }
                                AppComboBox {
                                    id: systemUiFontCombo
                                    objectName: "systemUiFontCombo"
                                    storm: true
                                    filterable: true
                                    filterPlaceholder: qsTr("Search fonts")
                                    Layout.fillWidth: true
                                    model: root.fontManager ? root.fontManager.uiFamilies : []
                                    restoreAfterModelReset: false
                                    Accessible.name: qsTr("Interface font family")
                                    // Never bind currentIndex (see
                                    // AppComboBox): indexOfValue() is -1 at
                                    // creation.
                                    Component.onCompleted:
                                        syncToValue(root.fontManager ? root.fontManager.storedUiFamily : "")
                                    onModelChanged:
                                        syncToValue(root.fontManager ? root.fontManager.storedUiFamily : "")
                                    Connections {
                                        target: root.fontManager
                                        function onSelectionChanged() {
                                            systemUiFontCombo.syncToValue(
                                                root.fontManager.storedUiFamily)
                                        }
                                    }
                                    onActivated: root.fontManager.setUiFamily(currentText)
                                }
                                Label {
                                    objectName: "uiFontMissingNotice"
                                    visible: root.fontManager && !root.fontManager.uiFamilyAvailable
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: root.fontManager
                                        ? (root.fontManager.uiFamilyUnavailableReason === "unusable"
                                           ? qsTr("\u201C%1\u201D has no letters to draw text "
                                                  + "with — it is an emoji or icon face — so "
                                                  + "Lightning is using %2. Pick another font "
                                                  + "above.")
                                                 .arg(root.fontManager.storedUiFamily)
                                           : qsTr("\u201C%1\u201D is not installed on this "
                                               + "computer, so Lightning is drawing %2 "
                                               + "instead. Your choice is kept — install "
                                               + "the font and it comes back.")
                                              .arg(root.fontManager.storedUiFamily))
                                              .arg(root.fontManager.uiFamily)
                                        : ""
                                }

                                Label {
                                    text: qsTr("Code font")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    font.weight: AppTheme.weightStrong
                                }
                                AppComboBox {
                                    id: monoFontCombo
                                    objectName: "monoFontCombo"
                                    storm: true
                                    filterable: true
                                    filterPlaceholder: qsTr("Search fonts")
                                    Layout.fillWidth: true
                                    model: root.fontManager ? root.fontManager.monospaceFamilies : []
                                    restoreAfterModelReset: false
                                    Accessible.name: qsTr("Monospace font family")
                                    Component.onCompleted:
                                        syncToValue(root.fontManager ? root.fontManager.storedMonospaceFamily : "")
                                    onModelChanged:
                                        syncToValue(root.fontManager ? root.fontManager.storedMonospaceFamily : "")
                                    Connections {
                                        target: root.fontManager
                                        function onSelectionChanged() {
                                            monoFontCombo.syncToValue(
                                                root.fontManager.storedMonospaceFamily)
                                        }
                                    }
                                    onActivated: root.fontManager.setMonospaceFamily(currentText)
                                }
                                Label {
                                    objectName: "monoFontMissingNotice"
                                    visible: root.fontManager && !root.fontManager.monospaceFamilyAvailable
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: root.fontManager
                                        ? (root.fontManager.monospaceFamilyUnavailableReason === "unusable"
                                           ? qsTr("\u201C%1\u201D cannot draw letters and "
                                                  + "digits — it is an emoji or icon face — so "
                                                  + "code is drawn in %2. Pick another font "
                                                  + "above.")
                                                 .arg(root.fontManager.storedMonospaceFamily)
                                                 .arg(root.fontManager.monospaceFamily)
                                           : qsTr("\u201C%1\u201D is not installed, so code "
                                               + "is drawn in %2. Your choice is kept.")
                                              .arg(root.fontManager.storedMonospaceFamily)
                                              .arg(root.fontManager.monospaceFamily))
                                        : ""
                                }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("The code font is used for code blocks, "
                                               + "keyboard shortcuts and Matrix "
                                               + "identifiers.")
                                }
                            }
                        }

                        SettingsCard {
                            objectName: "importedFontCard"
                            visible: root.fontManager !== null
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8
                                Label {
                                    text: qsTr("Your own fonts")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    font.weight: AppTheme.weightStrong
                                }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Load a TrueType or OpenType file that is "
                                               + "not installed system-wide. Lightning "
                                               + "keeps its own copy, so moving or "
                                               + "deleting the original changes nothing. "
                                               + "Only fonts you pick here are ever "
                                               + "loaded.")
                                }
                                Repeater {
                                    model: root.fontManager ? root.fontManager.importedFonts : []
                                    RowLayout {
                                        id: importedRow
                                        required property var modelData
                                        Layout.fillWidth: true
                                        spacing: AppTheme.spacing8
                                        Label {
                                            Layout.fillWidth: true
                                            elide: Text.ElideRight
                                            color: importedRow.modelData.available
                                                   ? AppTheme.stormText
                                                   : AppTheme.stormTextMuted
                                            font.pixelSize: AppTheme.settingsOptionSize
                                            text: importedRow.modelData.available
                                                  ? importedRow.modelData.families.join(", ")
                                                  : qsTr("Unavailable — the file is gone")
                                        }
                                        AppButton {
                                            storm: true
                                            text: qsTr("Remove")
                                            Accessible.name: qsTr("Remove this imported font")
                                            onClicked: root.fontManager.removeImportedFont(
                                                           importedRow.modelData.fileName)
                                        }
                                    }
                                }
                                Label {
                                    objectName: "fontImportError"
                                    visible: root.fontManager && root.fontManager.lastImportError.length > 0
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormDanger
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: {
                                        if (!root.fontManager) return ""
                                        switch (root.fontManager.lastImportError) {
                                        case "unsupported_extension":
                                            return qsTr("Only .ttf and .otf font files "
                                                        + "can be loaded.")
                                        case "not_a_font":
                                            return qsTr("That file is not a font.")
                                        case "too_large":
                                            return qsTr("That file is too large to load "
                                                        + "as a font.")
                                        case "empty":
                                            return qsTr("That file is empty.")
                                        case "not_a_file":
                                        case "unreadable":
                                            return qsTr("That file could not be read.")
                                        case "not_a_local_file":
                                            return qsTr("Only a file on this computer can "
                                                        + "be loaded.")
                                        case "already_imported":
                                            return qsTr("That font is already loaded.")
                                        case "store_full":
                                            return qsTr("Remove one of your loaded fonts "
                                                        + "first — Lightning keeps at "
                                                        + "most %1.")
                                                       .arg(root.fontManager.importedFontLimit)
                                        case "rejected_by_font_database":
                                            return qsTr("That font file could not be "
                                                        + "read as a font.")
                                        case "copy_failed":
                                        case "no_store":
                                            return qsTr("Lightning could not save a copy "
                                                        + "of that font.")
                                        default:
                                            return root.fontManager.lastImportError.length > 0
                                                   ? qsTr("That font could not be loaded.")
                                                   : ""
                                        }
                                    }
                                }
                                AppButton {
                                    objectName: "importFontButton"
                                    storm: true
                                    text: qsTr("Load a font file…")
                                    onClicked: fontFileDialog.open()
                                }
                                NativeFileDialog {
                                    id: fontFileDialog
                                    purpose: "font"
                                    currentFolder: app.defaultFileDialogFolder()
                                    title: qsTr("Choose a font file")
                                    fileMode: "open"
                                    nameFilters: [
                                        qsTr("Fonts (*.ttf *.otf)")
                                    ]
                                    onAccepted: root.fontManager.importFontFile(selectedFile)
                                }
                            }
                        }

                        SettingsCard {
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8
                                Label {
                                    text: qsTr("Application icon")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    font.weight: AppTheme.weightStrong
                                }
                                RowLayout {
                                    spacing: AppTheme.spacing12
                                    Image {
                                        objectName: "appIconPreview"
                                        source: app.appIconSource
                                        sourceSize.width: 48
                                        sourceSize.height: 48
                                        Layout.preferredWidth: 48
                                        Layout.preferredHeight: 48
                                        fillMode: Image.PreserveAspectFit
                                        Accessible.role: Accessible.Graphic
                                        Accessible.name:
                                            qsTr("Current application icon")
                                    }
                                    Label {
                                        Layout.fillWidth: true
                                        wrapMode: Text.WordWrap
                                        lineHeight: AppTheme.lineHeightBody
                                        lineHeightMode: Text.ProportionalHeight
                                        color: AppTheme.stormTextMuted
                                        font.pixelSize: AppTheme.settingsHintSize
                                        text: qsTr("Applies to the window and to task "
                                                   + "switchers that follow the running "
                                                   + "window. The desktop launcher keeps "
                                                   + "the packaged Lightning icon.")
                                    }
                                }
                                Label {
                                    id: customAppIconError
                                    objectName: "customAppIconError"
                                    property string message: ""
                                    visible: message.length > 0
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormDanger
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: message
                                }
                                RowLayout {
                                    spacing: AppTheme.spacing8
                                    AppButton {
                                        objectName: "chooseAppIconButton"
                                        storm: true
                                        text: qsTr("Choose image…")
                                        onClicked: appIconDialog.open()
                                    }
                                    AppButton {
                                        objectName: "resetAppIconButton"
                                        storm: true
                                        visible: app.settings.customAppIconEnabled
                                        text: qsTr("Reset to Lightning default")
                                        onClicked: {
                                            customAppIconError.message = ""
                                            app.resetCustomAppIcon()
                                        }
                                    }
                                }
                                NativeFileDialog {
                                    id: appIconDialog
                                    purpose: "image"
                                    currentFolder: app.defaultFileDialogFolder()
                                    title: qsTr("Choose an application icon image")
                                    fileMode: "open"
                                    nameFilters: [
                                        ImageFormats.nameFilter(qsTr("Images (*.png *.jpg *.jpeg *.webp *.bmp *.gif)")),
                                        qsTr("All files (*)")
                                    ]
                                    onAccepted: customAppIconError.message =
                                        app.setCustomAppIconFromFile(selectedFile)
                                }
                            }
                        }
                        }
                    }

                    Loader {
                        Layout.fillWidth: true
                        active: root.sectionLive("appearance")
                        asynchronous: root.section !== "appearance"
                        visible: root.section === "appearance"
                        sourceComponent: ColumnLayout {
                        Layout.fillWidth: true
                        spacing: AppTheme.spacing12

                        SettingsCard {
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8
                                Label {
                                    text: qsTr("Language")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                }
                                AppComboBox {
                                    id: languageCombo
                                    objectName: "languageCombo"
                                    storm: true
                                    Layout.fillWidth: true
                                    model: app.localization.languages
                                    textRole: "endonym"
                                    valueRole: "code"
                                    enabled: app.localization.translationsAvailable

                                    function syncIndex() {
                                        syncToValue(app.localization.language)
                                    }
                                    Component.onCompleted: syncIndex()
                                    onModelChanged: if (languageResync) languageResync.restart()
                                    Timer {
                                        id: languageResync
                                        interval: 0
                                        onTriggered: languageCombo.syncIndex()
                                    }
                                    Connections {
                                        target: app.localization
                                        function onLanguageChanged() {
                                            languageResync.restart()
                                        }
                                    }
                                    onActivated: app.localization.language = currentValue
                                    Accessible.name: qsTr("Interface language")
                                }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    text: {
                                        if (!app.localization.translationsAvailable)
                                            return qsTr("This build was compiled without translations, so the interface stays in English.")
                                        if (app.localization.language === "system")
                                            return qsTr("Following your desktop: %1.")
                                                .arg(app.localization.endonymOf(
                                                    app.localization.effectiveLanguage))
                                        return qsTr("The interface changes immediately. A few strings already on screen update when you next open their panel.")
                                    }
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                }
                            }
                        }

                        }
                    }

                    Loader {
                        Layout.fillWidth: true
                        active: root.sectionLive("appearance")
                        asynchronous: root.section !== "appearance"
                        visible: root.section === "appearance"
                        sourceComponent: ColumnLayout {
                        Layout.fillWidth: true
                        spacing: AppTheme.spacing12

                        SettingsCard {
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8
                                Label {
                                    objectName: "accessibilityHeading"
                                    text: qsTr("Accessibility")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    font.weight: AppTheme.weightStrong
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "lowVisionCheck"
                                    text: qsTr("Low vision preset")
                                    checked: app.settings.lowVision
                                    onToggled: app.settings.lowVision = checked
                                    Accessible.description: qsTr(
                                        "Largest message text, stronger "
                                        + "contrast and underlined links in "
                                        + "one switch")
                                }
                                SettingsHint {
                                    text: qsTr("Sets the message text to its largest size, turns on "
                                               + "Increase contrast and Always underline links, and "
                                               + "makes the keyboard's focus ring thicker. Turning "
                                               + "it off puts the three back the way they were.")
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "highContrastCheck"
                                    text: qsTr("Increase contrast")
                                    checked: app.settings.highContrast
                                    onToggled: app.settings.highContrast = checked
                                    Accessible.description: qsTr(
                                        "Make secondary text and borders stronger")
                                }
                                SettingsHint {
                                    text: qsTr("Pulls secondary text toward the main text "
                                               + "colour and strengthens borders, on any theme.")
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "underlineLinksCheck"
                                    text: qsTr("Always underline links")
                                    checked: app.settings.underlineLinks
                                    onToggled: app.settings.underlineLinks = checked
                                    Accessible.description: qsTr(
                                        "Underline mentions and in-app links as well")
                                }
                                SettingsHint {
                                    text: qsTr("Web links in messages are always underlined. "
                                               + "This adds mentions and the link texts in "
                                               + "cards and previews.")
                                }
                                Label {
                                    Layout.topMargin: AppTheme.spacing8
                                    text: qsTr("Name colour readability")
                                    color: AppTheme.stormText
                                    font.pixelSize: AppTheme.settingsOptionSize
                                }
                                SegmentedControl {
                                    storm: true
                                    objectName: "nameColorCorrectionControl"
                                    model: [
                                        { label: qsTr("Strong"), value: 0 },
                                        { label: qsTr("Weak"), value: 1 },
                                        { label: qsTr("Off"), value: 2 },
                                    ]
                                    current: app.settings.nameColorCorrection
                                    onActivated: (value) =>
                                        app.settings.nameColorCorrection = value
                                    Accessible.description: qsTr(
                                        "How strongly sender name colours are adjusted "
                                        + "to stay readable")
                                }
                                SettingsHint {
                                    text: qsTr("Sender names are lightened or darkened until "
                                               + "they read against the background: Strong "
                                               + "aims for 4.5:1, Weak for 3:1, Off keeps the "
                                               + "colour exactly as chosen.")
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "showProfileColorsCheck"
                                    text: qsTr("Show profile colours from other users")
                                    checked: app.settings.showProfileColors
                                    onToggled: app.settings.showProfileColors = checked
                                    Accessible.description: qsTr(
                                        "Use the card and name colours people set on their profile")
                                }
                                SettingsHint {
                                    text: qsTr("Some clients let people colour their profile "
                                               + "card and name. When off, profiles use your "
                                               + "theme only.")
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "focusModeCheck"
                                    text: qsTr("Focus mode")
                                    checked: app.settings.focusMode
                                    onToggled: app.settings.focusMode = checked
                                    Accessible.description: qsTr(
                                        "Calm the window and pause message "
                                        + "notifications while you work")
                                }
                                SettingsHint {
                                    text: qsTr("Pauses message notifications until you turn "
                                               + "this off (one summary then), hides the "
                                               + "conversation list and the Spaces rail, and "
                                               + "reduces motion. Calls and security prompts "
                                               + "still come through. Your previous switches "
                                               + "are restored.")
                                }
                            }
                        }

                        SettingsCard {
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8
                                Label {
                                    text: qsTr("Motion and time")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    font.weight: AppTheme.weightStrong
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "reducedMotionCheck"
                                    text: qsTr("Reduce motion")
                                    checked: app.settings.reducedMotion
                                    onToggled: app.settings.reducedMotion = checked
                                    Accessible.description: qsTr(
                                        "Shorten or remove interface animations")
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "disableCursorBlinkCheck"
                                    text: qsTr("Disable cursor blinking")
                                    checked: app.settings.disableCursorBlink
                                    onToggled: app.settings.disableCursorBlink = checked
                                    Accessible.description: qsTr(
                                        "Keep text cursors steady in all text inputs. When off, follow the system cursor setting.")
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "smoothScrollingCheck"
                                    text: qsTr("Smooth scrolling")
                                    checked: app.settings.smoothScrolling
                                    onToggled: app.settings.smoothScrolling = checked
                                    Accessible.description: qsTr(
                                        "Glide the view when you turn the mouse wheel. Turning this off moves the same distance instantly.")
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "alwaysShowScrollbarsCheck"
                                    text: qsTr("Always show scrollbars")
                                    checked: app.settings.alwaysShowScrollbars
                                    onToggled: app.settings.alwaysShowScrollbars = checked
                                    Accessible.description: qsTr(
                                        "Keep scrollbars visible at full width wherever a view can scroll, instead of fading them out when you stop scrolling.")
                                }
                                Label {
                                    Layout.fillWidth: true
                                    Layout.leftMargin: AppTheme.spacing4
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Shortens or removes interface "
                                               + "animations — panel slides, "
                                               + "fades and list reorders. "
                                               + "Media you play still plays.")
                                }
                                Label {
                                    Layout.topMargin: AppTheme.spacing8
                                    text: qsTr("Animated images")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                }
                                AppComboBox {
                                    storm: true
                                    id: gifAutoplayCombo
                                    objectName: "gifAutoplayCombo"
                                    Layout.fillWidth: true
                                    textRole: "label"; valueRole: "value"
                                    Accessible.name: qsTr("Animated images")
                                    Accessible.description: qsTr(
                                        "Whether GIFs, stickers and animated avatars "
                                        + "play on their own, only under the pointer, "
                                        + "or not at all")
                                    model: [
                                        { label: qsTr("Play automatically"), value: 0 },
                                        { label: qsTr("Play on hover"),      value: 1 },
                                        { label: qsTr("Don't play"),         value: 2 },
                                    ]
                                    function syncFromSettings() {
                                        syncToValue(app.settings.gifAutoplay)
                                    }
                                    Component.onCompleted: syncFromSettings()
                                    Connections {
                                        target: app.settings
                                        function onGifAutoplayChanged() {
                                            gifAutoplayCombo.syncFromSettings()
                                        }
                                    }
                                    onActivated: app.settings.gifAutoplay = currentValue
                                }
                                Label {
                                    objectName: "gifAutoplayHint"
                                    Layout.fillWidth: true
                                    Layout.leftMargin: AppTheme.spacing4
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("GIFs, stickers, animated avatars, "
                                               + "banners and chat backgrounds. They "
                                               + "pause while Lightning is not "
                                               + "focused; with Reduce motion on, "
                                               + "they play only under the pointer.")
                                }
                                Label {
                                    Layout.topMargin: AppTheme.spacing8
                                    text: qsTr("Clock")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                }
                                AppComboBox {
                                    id: clockFormatCombo
                                    objectName: "clockFormatCombo"
                                    storm: true
                                    Layout.fillWidth: true
                                    textRole: "label"
                                    valueRole: "value"
                                    model: [
                                        { label: qsTr("Follow the system"), value: 0 },
                                        { label: qsTr("12-hour (1:05 PM)"),  value: 1 },
                                        { label: qsTr("24-hour (13:05)"),    value: 2 }
                                    ]
                                    function syncFromSetting() {
                                        syncToValue(app.settings.clockFormat)
                                    }
                                    Component.onCompleted: syncFromSetting()
                                    Connections {
                                        target: app.settings
                                        function onClockFormatChanged() {
                                            clockFormatCombo.syncFromSetting()
                                        }
                                    }
                                    onActivated: app.settings.clockFormat = currentValue
                                    Accessible.name: qsTr("Clock format")
                                }
                            }
                        }

                        }
                    }

                    Label {
                        objectName: "layoutHeading"
                        visible: root.section === "layout"
                        text: qsTr("Layout")
                        color: AppTheme.settingsHeading
                        font.pixelSize: AppTheme.textTitle
                        font.weight: AppTheme.weightBold
                    }
                    Label {
                        visible: root.section === "layout"
                        Layout.fillWidth: true
                        Layout.topMargin: -AppTheme.spacing12
                        text: qsTr("How the window is arranged: messages and threads, "
                                   + "the room list, the Spaces rail and the panels "
                                   + "— per account.")
                        color: AppTheme.settingsText
                        font.pixelSize: AppTheme.settingsOptionSize
                        wrapMode: Text.WordWrap
                        lineHeight: AppTheme.lineHeightBody
                        lineHeightMode: Text.ProportionalHeight
                    }
                    Loader {
                        Layout.fillWidth: true
                        Layout.topMargin: -AppTheme.spacing4
                        active: root.sectionLive("layout")
                        asynchronous: root.section !== "layout"
                        visible: root.section === "layout"
                        sourceComponent: ColumnLayout {
                        Layout.fillWidth: true
                        spacing: AppTheme.spacing12

                        SettingsGroupLabel {
                            objectName: "layoutPresetHeading"
                            text: qsTr("Messages and threads")
                        }
                        SettingsCard {
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing12
                                SettingsChoiceRow {
                                    label: qsTr("Layout preset")
                                    SegmentedControl {
                                        storm: true
                                        objectName: "layoutPresetControl"
                                        model: [
                                            { label: qsTr("Lightning"), value: 0 },
                                            { label: qsTr("Nheko compact"), value: 1 },
                                        ]
                                        current: app.settings.layoutPreset
                                        onActivated: (value) =>
                                            app.settings.layoutPreset = value
                                        Accessible.description: layoutPresetHint.text
                                    }
                                    RowLayout {
                                        Layout.fillWidth: true
                                        spacing: AppTheme.spacing8
                                        Label {
                                            id: layoutPresetHint
                                            objectName: "layoutPresetHint"
                                            textFormat: Text.PlainText
                                            Layout.fillWidth: true
                                            Layout.leftMargin: AppTheme.spacing4
                                            wrapMode: Text.WordWrap
                                            lineHeight: AppTheme.lineHeightBody
                                            lineHeightMode: Text.ProportionalHeight
                                            color: AppTheme.stormTextMuted
                                            font.pixelSize: AppTheme.settingsHintSize
                                            text: app.settings.layoutPreset === 1
                                                  ? (app.settings.layoutPresetCustomized
                                                     ? qsTr("Nheko compact, customized. Your "
                                                            + "Lightning layout is kept and "
                                                            + "comes back when you switch.")
                                                     : qsTr("Flat rows with a small avatar "
                                                            + "above each sender's messages, "
                                                            + "Nheko's close row spacing, and threads in "
                                                            + "the main view. Your fonts, text "
                                                            + "size and colours are unchanged."))
                                                  : qsTr("Lightning's own layout. Nheko "
                                                         + "compact is a denser layout you can "
                                                         + "switch back from at any time. A "
                                                         + "preset sets the three choices just "
                                                         + "below it; a choice it set says so.")
                                        }
                                        AppButton {
                                            objectName: "layoutPresetResetButton"
                                            storm: true
                                            size: "sm"
                                            visible: app.settings.layoutPreset === 1
                                                     && app.settings.layoutPresetCustomized
                                            text: qsTr("Reset preset")
                                            Accessible.description: qsTr(
                                                "Returns message layout, spacing and thread "
                                                + "placement to the Nheko compact values. "
                                                + "Nothing else changes.")
                                            onClicked: app.settings.resetLayoutPresetOverrides()
                                        }
                                    }
                                }
                                LayoutPresetPreview {
                                    Layout.fillWidth: true
                                    objectName: "layoutPresetPreview"
                                    messageLayout: app.settings.messageLayout
                                    messageSpacing: app.settings.messageSpacing
                                    threadPlacement: app.settings.threadPlacement
                                    roomListWidth: app.settings.roomListWidth
                                }
                                Label {
                                    Layout.fillWidth: true
                                    text: qsTr("Preview uses your current font and colours. "
                                               + "The preset changes message layout, spacing "
                                               + "and where threads open; reset restores only "
                                               + "those three choices.")
                                    textFormat: Text.PlainText
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                }
                                SettingsChoiceRow {
                                    label: qsTr("Message layout")
                                    SegmentedControl {
                                        storm: true
                                        objectName: "messageLayoutControl"
                                        model: [
                                            { label: qsTr("Modern"), value: 0 },
                                            { label: qsTr("Bubbles"), value: 1 },
                                            { label: qsTr("Compact"), value: 2 },
                                            { label: qsTr("Small avatars"), value: 3 },
                                        ]
                                        current: app.settings.messageLayout
                                        onActivated: (value) =>
                                            app.settings.messageLayout = value
                                    }
                                    PresetOriginLabel {
                                        objectName: "messageLayoutPresetOrigin"
                                        key: "messageLayout"
                                    }
                                    Label {
                                        visible: bubbleScopeCombo.visible
                                        Layout.fillWidth: true
                                        Layout.topMargin: AppTheme.spacing8
                                        text: qsTr("Use bubbles in")
                                        color: AppTheme.stormTextSecondary
                                        font.pixelSize: AppTheme.settingsOptionSize
                                    }
                                    AppComboBox {
                                        storm: true
                                        id: bubbleScopeCombo
                                        objectName: "bubbleScopeCombo"
                                        visible: app.settings.messageLayout === 1
                                        Layout.fillWidth: true
                                        textRole: "label"
                                        valueRole: "value"
                                        model: [
                                            { label: qsTr("Direct messages"), value: 0 },
                                            { label: qsTr("Direct messages and private rooms"),
                                              value: 1 },
                                            { label: qsTr("All rooms"), value: 2 },
                                        ]
                                        function syncFromSetting() {
                                            syncToValue(app.settings.bubbleScope)
                                        }
                                        Component.onCompleted: syncFromSetting()
                                        Connections {
                                            target: app.settings
                                            function onBubbleScopeChanged() {
                                                bubbleScopeCombo.syncFromSetting()
                                            }
                                        }
                                        onActivated: app.settings.bubbleScope = currentValue
                                        Accessible.name: qsTr("Use bubbles in")
                                    }
                                    Label {
                                        Layout.fillWidth: true
                                        Layout.leftMargin: AppTheme.spacing4
                                        wrapMode: Text.WordWrap
                                        lineHeight: AppTheme.lineHeightBody
                                        lineHeightMode: Text.ProportionalHeight
                                        color: AppTheme.stormTextMuted
                                        font.pixelSize: AppTheme.settingsHintSize
                                        text: qsTr("Bubbles applies to the rooms chosen under "
                                                   + "“Use bubbles in”; other rooms keep "
                                                   + "the Modern rows. Compact tightens every timeline. "
                                                   + "Small avatars puts a small avatar beside each "
                                                   + "sender's name, above their messages.")
                                    }
                                }
                                SettingsChoiceRow {
                                    label: qsTr("Message spacing")
                                    SegmentedControl {
                                        storm: true
                                        objectName: "messageSpacingControl"
                                        model: [
                                            { label: qsTr("Compact"), value: 0 },
                                            { label: qsTr("Cozy"), value: 1 },
                                            { label: qsTr("Roomy"), value: 2 },
                                        ]
                                        current: app.settings.messageSpacing
                                        onActivated: (value) =>
                                            app.settings.messageSpacing = value
                                        Accessible.description: qsTr(
                                            "Space between messages and between senders")
                                    }
                                    PresetOriginLabel {
                                        objectName: "messageSpacingPresetOrigin"
                                        key: "messageSpacing"
                                    }
                                }
                                SettingsChoiceRow {
                                    label: qsTr("Threads open in")
                                    SegmentedControl {
                                        storm: true
                                        objectName: "threadPlacementControl"
                                        model: [
                                            { label: qsTr("Main view"), value: 1 },
                                            { label: qsTr("Side panel"), value: 0 },
                                        ]
                                        current: app.settings.threadPlacement
                                        onActivated: (value) =>
                                            app.settings.threadPlacement = value
                                    }
                                    PresetOriginLabel {
                                        objectName: "threadPlacementPresetOrigin"
                                        key: "threadPlacement"
                                    }
                                    Label {
                                        Layout.fillWidth: true
                                        Layout.leftMargin: AppTheme.spacing4
                                        wrapMode: Text.WordWrap
                                        lineHeight: AppTheme.lineHeightBody
                                        lineHeightMode: Text.ProportionalHeight
                                        color: AppTheme.stormTextMuted
                                        font.pixelSize: AppTheme.textMeta
                                        text: qsTr("Where an opened thread is shown: in place of "
                                                   + "the room, with Back to return, or beside it. "
                                                   + "Either way it loads the thread's whole "
                                                   + "history and keeps its own draft.")
                                    }
                                }
                                SettingsChoiceRow {
                                    label: qsTr("Thread style")
                                    SegmentedControl {
                                        storm: true
                                        objectName: "threadStyleControl"
                                        model: [
                                            { label: qsTr("Thread panel"), value: 0 },
                                            { label: qsTr("Inline"), value: 1 },
                                        ]
                                        current: app.settings.threadStyle
                                        onActivated: (value) =>
                                            app.settings.threadStyle = value
                                    }
                                    Label {
                                        Layout.fillWidth: true
                                        Layout.leftMargin: AppTheme.spacing4
                                        wrapMode: Text.WordWrap
                                        lineHeight: AppTheme.lineHeightBody
                                        lineHeightMode: Text.ProportionalHeight
                                        color: AppTheme.stormTextMuted
                                        font.pixelSize: AppTheme.textMeta
                                        text: qsTr("Thread panel keeps thread replies out of the "
                                                   + "room, like Element. Inline keeps them in the "
                                                   + "room in time order with a thread tag, like "
                                                   + "Nheko; click a tag to open that thread.")
                                    }
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "threadRootCollapsedCheck"
                                    text: qsTr("Collapse the thread's first message")
                                    checked: app.settings.threadRootCollapsed
                                    onToggled: app.settings.threadRootCollapsed = checked
                                    Accessible.description: qsTr(
                                        "Show the message a thread started from as one line "
                                        + "at the top of the thread")
                                }
                            }
                        }

                        SettingsGroupLabel {
                            objectName: "starterLayoutsHeading"
                            text: qsTr("Starter layouts")
                        }
                        SettingsCard {
                            objectName: "starterLayoutsCard"
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing12
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("A starting point for a goal. Each one "
                                               + "changes only the choices written under "
                                               + "its button — never security, privacy, "
                                               + "sync or anything else. Every control "
                                               + "stays editable, and Revert puts back "
                                               + "exactly what you had.")
                                }
                                GridLayout {
                                    columns: root.width < 720 ? 1 : 2
                                    columnSpacing: AppTheme.spacing16
                                    rowSpacing: AppTheme.spacing12
                                    Repeater {
                                        model: root.starterLayoutPlans
                                        delegate: ColumnLayout {
                                            required property var modelData
                                            Layout.fillWidth: true
                                            spacing: AppTheme.spacing4
                                            AppButton {
                                                storm: true
                                                objectName: "starterLayoutButton_"
                                                            + modelData.key
                                                text: modelData.label
                                                Accessible.description: modelData.changes
                                                onClicked: root.applyStarterLayout(
                                                    modelData)
                                            }
                                            Label {
                                                Layout.fillWidth: true
                                                wrapMode: Text.WordWrap
                                                textFormat: Text.PlainText
                                                lineHeight: AppTheme.lineHeightBody
                                                lineHeightMode: Text.ProportionalHeight
                                                color: AppTheme.stormTextMuted
                                                font.pixelSize: AppTheme.settingsHintSize
                                                text: modelData.changes
                                            }
                                        }
                                    }
                                }
                                RowLayout {
                                    visible: root.appliedStarterLayout.length > 0
                                    spacing: AppTheme.spacing8
                                    Label {
                                        objectName: "starterLayoutApplied"
                                        Layout.fillWidth: true
                                        wrapMode: Text.WordWrap
                                        textFormat: Text.PlainText
                                        lineHeight: AppTheme.lineHeightBody
                                        lineHeightMode: Text.ProportionalHeight
                                        color: AppTheme.stormTextSecondary
                                        font.pixelSize: AppTheme.settingsHintSize
                                        text: qsTr("%1 applied. The controls above "
                                                   + "still work.").arg(
                                                  root.appliedStarterLayout)
                                    }
                                    AppButton {
                                        storm: true
                                        objectName: "starterLayoutRevertButton"
                                        size: "sm"
                                        text: qsTr("Revert")
                                        Accessible.description: qsTr(
                                            "Puts back the presentation choices this "
                                            + "starter layout replaced")
                                        onClicked: root.revertStarterLayout()
                                    }
                                }
                            }
                        }

                        SettingsGroupLabel {
                            objectName: "roomListLayoutHeading"
                            text: qsTr("Room list and panels")
                        }
                        SettingsCard {
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing12
                                SettingsChoiceRow {
                                    label: qsTr("Conversation list")
                                    RowLayout {
                                        objectName: "roomNavigationLayoutCards"
                                        Layout.fillWidth: true
                                        spacing: AppTheme.spacing12

                                        NavigationLayoutCard {
                                            objectName: "navLayoutClassicCard"
                                            Layout.fillWidth: true
                                            compact: true
                                            variant: "classic"
                                            title: qsTr("Classic")
                                            subtitle: qsTr("One list, most recent first, "
                                                           + "with message previews.")
                                            current: app.settings.roomNavigationLayout === 0
                                            onClicked: app.settings.roomNavigationLayout = 0
                                        }
                                        NavigationLayoutCard {
                                            objectName: "navLayoutChannelsCard"
                                            Layout.fillWidth: true
                                            compact: true
                                            variant: "channels"
                                            title: qsTr("Channels")
                                            subtitle: qsTr("Every space as a collapsible "
                                                           + "folder of its rooms.")
                                            current: app.settings.roomNavigationLayout === 1
                                            onClicked: app.settings.roomNavigationLayout = 1
                                        }
                                    }
                                    Label {
                                        Layout.fillWidth: true
                                        Layout.leftMargin: AppTheme.spacing4
                                        wrapMode: Text.WordWrap
                                        lineHeight: AppTheme.lineHeightBody
                                        lineHeightMode: Text.ProportionalHeight
                                        color: AppTheme.stormTextMuted
                                        font.pixelSize: AppTheme.settingsHintSize
                                        text: qsTr("Channels lists every space you are in as "
                                                   + "a folder, with the rooms it contains "
                                                   + "underneath. Rooms in no space, and your "
                                                   + "direct messages, stay together in Rooms.")
                                    }
                                }
                            }
                        }
                        SettingsCard {
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "showSpacesRailCheck"
                                    text: qsTr("Show the Spaces rail (Ctrl+Shift+B)")
                                    checked: app.settings.spacesRailVisible
                                    onToggled: app.settings.spacesRailVisible = checked
                                    Accessible.description: qsTr(
                                        "Show the narrow strip of Spaces down the far edge")
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "showRoomListCheck"
                                    text: qsTr("Show the room list (Ctrl+B)")
                                    checked: app.settings.roomListVisible
                                    onToggled: app.settings.roomListVisible = checked
                                    Accessible.description: qsTr(
                                        "Show the column of rooms and people")
                                }
                                Label {
                                    Layout.fillWidth: true
                                    Layout.leftMargin: AppTheme.spacing4
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Drag the line between two panels to "
                                               + "resize them. Widths are remembered.")
                                }

                                Label {
                                    objectName: "spacesRailDepthLabel"
                                    Layout.topMargin: AppTheme.spacing4
                                    Layout.leftMargin: AppTheme.spacing4
                                    text: qsTr("Spaces rail depth")
                                    color: AppTheme.stormText
                                    font.family: AppTheme.uiFont
                                    font.pixelSize: AppTheme.settingsHintSize
                                    font.weight: AppTheme.weightStrong
                                }
                                SegmentedControl {
                                    storm: true
                                    objectName: "spacesRailDepthControl"
                                    Layout.leftMargin: AppTheme.spacing4 - 12
                                    enabled: app.settings.spacesRailVisible
                                    opacity: enabled ? 1.0 : 0.5
                                    model: [
                                        { label: qsTr("Regions"), value: 0 },
                                        { label: qsTr("Classic"), value: 1 },
                                    ]
                                    current: app.settings.spacesRailDepthStyle
                                    onActivated: (value) =>
                                        app.settings.spacesRailDepthStyle = value
                                    Accessible.description: qsTr(
                                        "Choose how the Spaces rail shows which "
                                        + "Space contains which")
                                    SettingsNeedsBadge {
                                        needs: qsTr("Show the Spaces rail")
                                    }
                                }
                                Label {
                                    Layout.fillWidth: true
                                    Layout.leftMargin: AppTheme.spacing4
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Regions tint the rail behind a Space "
                                               + "and everything inside it. Classic is "
                                               + "the flat rail from earlier versions, "
                                               + "where a nested Space steps in instead. "
                                               + "Both show the same Spaces.")
                                }
                            }
                        }

                        SettingsCard {
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8
                                Label {
                                    text: qsTr("Room list")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    font.weight: AppTheme.weightStrong
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "showBridgeBadgesCheck"
                                    text: qsTr("Show bridge badges in the room list")
                                    checked: app.settings.showBridgeBadges
                                    onToggled: app.settings.showBridgeBadges = checked
                                    Accessible.description: qsTr(
                                        "Show the network name, such as WhatsApp, beside bridged rooms")
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "compactRoomListCheck"
                                    text: qsTr("Compact room list (hide message previews)")
                                    checked: app.settings.compactRoomList
                                    onToggled: app.settings.compactRoomList = checked
                                    Accessible.description: qsTr(
                                        "One line per room, without the last message")
                                }
                                Label {
                                    Layout.topMargin: AppTheme.spacing8
                                    text: app.settings.roomListWidth
                                          < app.settings.roomListExpandedMinWidth
                                          ? qsTr("Conversation list: compact")
                                          : qsTr("Conversation list width: %1 px")
                                              .arg(app.settings.roomListWidth)
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                }
                                SettingsSlider {
                                    objectName: "roomListWidthSlider"
                                    Layout.fillWidth: true
                                    from: app.settings.roomListExpandedMinWidth
                                    to: app.settings.roomListMaxWidth
                                    stepSize: 10
                                    value: Math.max(app.settings.roomListExpandedMinWidth,
                                                    app.settings.roomListWidth)
                                    onMoved: {
                                        app.settings.roomListWidth = Math.round(value)
                                        app.settings.setRoomListExpandedWidth(Math.round(value))
                                    }
                                    Accessible.name: qsTr("Conversation list width")
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "keepRoomListOrderStillCheck"
                                    Layout.topMargin: AppTheme.spacing8
                                    text: qsTr("Keep the room list still while I use it")
                                    checked: app.settings.keepRoomListOrderStill
                                    onToggled: app.settings.keepRoomListOrderStill = checked
                                }
                                Label {
                                    Layout.fillWidth: true
                                    Layout.leftMargin: AppTheme.spacing4
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("New messages still update a room's preview "
                                               + "and badge at once, but it only moves up "
                                               + "when you open another room, switch "
                                               + "Space, tab or search, or come back to "
                                               + "the window.")
                                }
                            }
                        }

                        SettingsCard {
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8
                                Label {
                                    text: qsTr("Banners and side panel")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    font.weight: AppTheme.weightStrong
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "spaceBannersVisibleCheck"
                                    text: qsTr("Show Space banners")
                                    checked: app.settings.spaceBannersVisible
                                    onToggled: app.settings.spaceBannersVisible = checked
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "spaceBannerExpandedCheck"
                                    Layout.leftMargin: AppTheme.spacing16
                                    enabled: app.settings.spaceBannersVisible
                                    text: qsTr("Show the whole banner instead of a strip")
                                    checked: app.settings.spaceBannerExpanded
                                    onToggled: app.settings.spaceBannerExpanded = checked
                                    SettingsNeedsBadge { needs: qsTr("Show Space banners") }
                                }
                                Label {
                                    Layout.topMargin: AppTheme.spacing8
                                    text: qsTr("Side panel width: %1 px")
                                        .arg(app.settings.sidePanelWidth)
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                }
                                SettingsSlider {
                                    objectName: "sidePanelWidthSlider"
                                    Layout.fillWidth: true
                                    from: app.settings.sidePanelMinWidth
                                    to: app.settings.sidePanelMaxWidth
                                    stepSize: 10
                                    value: app.settings.sidePanelWidth
                                    onMoved: app.settings.sidePanelWidth = Math.round(value)
                                    Accessible.name: qsTr("Side panel width")
                                }
                            }
                        }

                        SettingsGroupLabel {
                            visible: app.trayAvailable
                            text: Qt.platform.os === "osx" ? qsTr("Menu bar") : qsTr("System tray")
                        }
                        SettingsCard {
                            visible: app.trayAvailable
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "closeToTrayCheck"
                                    text: Qt.platform.os === "osx" ? qsTr("Show Lightning in the menu bar")
                                                       : qsTr("Keep running in the tray when the window is closed")
                                    readonly property bool iconForced:
                                        Qt.platform.os === "osx"
                                        && app.settings.notificationsEnabled
                                    enabled: !iconForced
                                    checked: iconForced || app.settings.closeToTray
                                    onToggled: app.settings.closeToTray = checked
                                    Accessible.description: iconForced
                                        ? qsTr("Notifications need the menu bar icon")
                                        : ""
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "startInTrayCheck"
                                    text: Qt.platform.os === "osx" ? qsTr("Start hidden in the menu bar")
                                                       : qsTr("Start in the tray")
                                    enabled: app.settings.closeToTray
                                    checked: app.settings.startInTray
                                    onToggled: app.settings.startInTray = checked
                                    SettingsNeedsBadge { needs: qsTr("Keep running in the tray") }
                                }
                                Label {
                                    Layout.fillWidth: true
                                    Layout.leftMargin: AppTheme.spacing4
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: Qt.platform.os === "osx"
                                          ? (app.settings.notificationsEnabled
                                             ? qsTr("Notifications need the menu bar icon, so it stays "
                                                    + "while desktop notifications are on. Closing the "
                                                    + "window always hides it, and Lightning keeps "
                                                    + "running. Click the icon to bring the window "
                                                    + "back. Cmd+Q quits.")
                                             : qsTr("Closing the window always hides it, and Lightning keeps "
                                                    + "running. Click the menu bar icon to bring the "
                                                    + "window back. Cmd+Q quits."))
                                          : qsTr("Click the tray icon to bring the window "
                                                 + "back. Ctrl+Q quits.")
                                }
                            }
                        }

                        }
                    }

                    Label {
                        objectName: "chatHeading"
                        visible: root.section === "chat"
                        text: qsTr("Chat")
                        color: AppTheme.settingsHeading
                        font.pixelSize: AppTheme.textTitle
                        font.weight: AppTheme.weightBold
                    }
                    Label {
                        visible: root.section === "chat"
                        Layout.fillWidth: true
                        Layout.topMargin: -AppTheme.spacing12
                        text: qsTr("What a room shows, and how you write in it "
                                   + "— per account.")
                        color: AppTheme.settingsText
                        font.pixelSize: AppTheme.settingsOptionSize
                        wrapMode: Text.WordWrap
                        lineHeight: AppTheme.lineHeightBody
                        lineHeightMode: Text.ProportionalHeight
                    }
                    Loader {
                        Layout.fillWidth: true
                        Layout.topMargin: -AppTheme.spacing4
                        active: root.sectionLive("chat")
                        asynchronous: root.section !== "chat"
                        visible: root.section === "chat"
                        sourceComponent: ColumnLayout {
                        Layout.fillWidth: true
                        spacing: AppTheme.spacing12

                        SettingsCard {
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8
                                Label {
                                    text: qsTr("Timeline")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    font.weight: AppTheme.weightStrong
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "showRoomActivityCheck"
                                    text: qsTr("Show room activity")
                                    checked: app.settings.showRoomActivity
                                    onToggled: app.settings.showRoomActivity = checked
                                    Accessible.description: qsTr(
                                        "Show membership, profile, and room setting updates in timelines")
                                }
                                Label {
                                    Layout.fillWidth: true
                                    Layout.leftMargin: AppTheme.spacing4
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Hide routine joins, leaves, profile changes, "
                                               + "and room setting updates. Messages and "
                                               + "decryption warnings remain visible.")
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "showMembershipEventsCheck"
                                    Layout.leftMargin: AppTheme.spacing16
                                    enabled: app.settings.showRoomActivity
                                    text: qsTr("Joins, leaves and invites")
                                    checked: app.settings.showMembershipEvents
                                    onToggled: app.settings.showMembershipEvents = checked
                                    Accessible.description: qsTr(
                                        "Show membership changes in timelines")
                                    SettingsNeedsBadge { needs: qsTr("Show room activity") }
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "showProfileChangeEventsCheck"
                                    Layout.leftMargin: AppTheme.spacing16
                                    enabled: app.settings.showRoomActivity
                                    text: qsTr("Display name and avatar changes")
                                    checked: app.settings.showProfileChangeEvents
                                    onToggled: app.settings.showProfileChangeEvents = checked
                                    Accessible.description: qsTr(
                                        "Show profile changes in timelines")
                                    SettingsNeedsBadge { needs: qsTr("Show room activity") }
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "showHiddenEventsCheck"
                                    text: qsTr("Show hidden events")
                                    checked: app.settings.showHiddenEvents
                                    onToggled: app.settings.showHiddenEvents = checked
                                    Accessible.description: qsTr(
                                        "Also list events the timeline normally hides, such as unsupported event types")
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "showRedactionsCheck"
                                    text: qsTr("Show a placeholder for removed messages")
                                    checked: app.settings.showRedactions
                                    onToggled: app.settings.showRedactions = checked
                                    Accessible.description: qsTr(
                                        "Leave a Message deleted row where a message was removed")
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "collapseEmbedsCheck"
                                    Layout.topMargin: AppTheme.spacing8
                                    text: qsTr("Collapse media and link embeds")
                                    checked: app.settings.collapseEmbeds
                                    onToggled: app.settings.collapseEmbeds = checked
                                    Accessible.description: qsTr(
                                        "Show attachments and link previews as one line "
                                        + "with an arrow that expands them")
                                }
                                Label {
                                    objectName: "collapseEmbedsHint"
                                    Layout.fillWidth: true
                                    Layout.leftMargin: AppTheme.spacing4
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Pictures, GIFs, stickers, video, audio, "
                                               + "voice messages, files and loaded link "
                                               + "previews each become one line naming what "
                                               + "they are. Click the arrow, or focus the "
                                               + "line and press Enter, to show one. Reply "
                                               + "quotes, thread cards, polls and shared "
                                               + "places are not affected. A collapsed "
                                               + "attachment is not downloaded until you "
                                               + "expand it.")
                                }
                                Label {
                                    Layout.topMargin: AppTheme.spacing8
                                    text: qsTr("Avatars in messages")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                }
                                AppComboBox {
                                    storm: true
                                    id: timelineAvatarsCombo
                                    objectName: "timelineAvatarsCombo"
                                    Layout.fillWidth: true
                                    textRole: "label"
                                    valueRole: "value"
                                    model: root.timelineVisibilityChoices
                                    function syncFromSetting() {
                                        syncToValue(app.settings.timelineAvatars)
                                    }
                                    Component.onCompleted: syncFromSetting()
                                    Connections {
                                        target: app.settings
                                        function onTimelineAvatarsChanged() {
                                            timelineAvatarsCombo.syncFromSetting()
                                        }
                                    }
                                    onActivated: app.settings.timelineAvatars = currentValue
                                    Accessible.description: qsTr("Show sender pictures beside messages, only on the message under the pointer, or not at all")
                                }
                                Label {
                                    Layout.topMargin: AppTheme.spacing8
                                    text: qsTr("Reactions")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                }
                                AppComboBox {
                                    storm: true
                                    id: timelineReactionsCombo
                                    objectName: "timelineReactionsCombo"
                                    Layout.fillWidth: true
                                    textRole: "label"
                                    valueRole: "value"
                                    model: root.timelineVisibilityChoices
                                    function syncFromSetting() {
                                        syncToValue(app.settings.timelineReactions)
                                    }
                                    Component.onCompleted: syncFromSetting()
                                    Connections {
                                        target: app.settings
                                        function onTimelineReactionsChanged() {
                                            timelineReactionsCombo.syncFromSetting()
                                        }
                                    }
                                    onActivated: app.settings.timelineReactions = currentValue
                                    Accessible.description: qsTr("Show reactions under messages, only on the message under the pointer, or not at all")
                                }
                                Label {
                                    Layout.topMargin: AppTheme.spacing8
                                    text: qsTr("Read receipts")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                }
                                AppComboBox {
                                    storm: true
                                    id: timelineReadReceiptsCombo
                                    objectName: "timelineReadReceiptsCombo"
                                    Layout.fillWidth: true
                                    textRole: "label"
                                    valueRole: "value"
                                    model: root.timelineVisibilityChoices
                                    function syncFromSetting() {
                                        syncToValue(app.settings.timelineReadReceipts)
                                    }
                                    Component.onCompleted: syncFromSetting()
                                    Connections {
                                        target: app.settings
                                        function onTimelineReadReceiptsChanged() {
                                            timelineReadReceiptsCombo.syncFromSetting()
                                        }
                                    }
                                    onActivated: app.settings.timelineReadReceipts = currentValue
                                    Accessible.description: qsTr("Show who has read up to a message, only on the message under the pointer, or not at all")
                                }
                                Label {
                                    Layout.topMargin: AppTheme.spacing8
                                    text: qsTr("Message actions on hover")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                }
                                AppComboBox {
                                    storm: true
                                    id: timelineMessageActionsCombo
                                    objectName: "timelineMessageActionsCombo"
                                    Layout.fillWidth: true
                                    textRole: "label"
                                    valueRole: "value"
                                    model: [root.timelineVisibilityChoices[0],
                                            root.timelineVisibilityChoices[2]]
                                    function syncFromSetting() {
                                        syncToValue(app.settings.timelineMessageActions)
                                    }
                                    Component.onCompleted: syncFromSetting()
                                    Connections {
                                        target: app.settings
                                        function onTimelineMessageActionsChanged() {
                                            timelineMessageActionsCombo.syncFromSetting()
                                        }
                                    }
                                    onActivated: app.settings.timelineMessageActions = currentValue
                                    Accessible.description: qsTr("Show the react, reply and thread buttons on the message under the pointer, or not at all. The right-click menu offers every action either way")
                                }
                                Label {
                                    objectName: "timelineVisibilityHint"
                                    Layout.fillWidth: true
                                    Layout.leftMargin: AppTheme.spacing4
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Applies to rooms, threads and jump-to-message "
                                               + "views. \"On hover\" also shows them on the "
                                               + "message selected with the keyboard. Hiding "
                                               + "read receipts here does not stop sending "
                                               + "your own; that is under Privacy.")
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "largeEmojiCheck"
                                    Layout.topMargin: AppTheme.spacing8
                                    text: qsTr("Show emoji-only messages large")
                                    checked: app.settings.largeEmoji
                                    onToggled: app.settings.largeEmoji = checked
                                    Accessible.description: qsTr(
                                        "Draw a message of one to three emoji at a larger size")
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "jumpToNewestOnSendCheck"
                                    text: qsTr("Go to the newest message when I send")
                                    checked: app.settings.jumpToNewestOnSend
                                    onToggled: app.settings.jumpToNewestOnSend = checked
                                    Accessible.description: qsTr(
                                        "When off, sending from up in history keeps your place. "
                                        + "A reply always keeps your place.")
                                }
                                Label {
                                    Layout.topMargin: AppTheme.spacing8
                                    text: qsTr("Mouse-wheel speed")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                }
                                AppComboBox {
                                    storm: true
                                    id: wheelSpeedCombo
                                    objectName: "timelineWheelSpeedCombo"
                                    Layout.fillWidth: true
                                    textRole: "label"
                                    valueRole: "value"
                                    model: [
                                        { label: qsTr("Standard"),  value: 0 },
                                        { label: qsTr("Fast"),      value: 1 },
                                        { label: qsTr("Very fast"), value: 2 }
                                    ]
                                    function syncFromSetting() {
                                        syncToValue(app.settings.timelineWheelSpeed)
                                    }
                                    Component.onCompleted: syncFromSetting()
                                    Connections {
                                        target: app.settings
                                        function onTimelineWheelSpeedChanged() {
                                            wheelSpeedCombo.syncFromSetting()
                                        }
                                    }
                                    onActivated: app.settings.timelineWheelSpeed = currentValue
                                    Accessible.description: qsTr(
                                        "How far one physical mouse-wheel notch scrolls the timeline")
                                }
                                Label {
                                    Layout.fillWidth: true
                                    Layout.leftMargin: AppTheme.spacing4
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("How far one physical mouse-wheel notch moves "
                                               + "the timeline. Touchpad and precision scrolling "
                                               + "stay fine-grained regardless of this setting.")
                                }
                                Label {
                                    Layout.topMargin: AppTheme.spacing8
                                    text: qsTr("When returning to a conversation")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                }
                                AppComboBox {
                                    storm: true
                                    id: returnModeCombo
                                    objectName: "conversationReturnCombo"
                                    Layout.fillWidth: true
                                    textRole: "label"
                                    valueRole: "value"
                                    model: [
                                        { label: qsTr("Previous position"), value: 0 },
                                        { label: qsTr("Latest messages"), value: 1 },
                                        { label: qsTr("Selected message when available"),
                                          value: 2 }
                                    ]
                                    function syncFromSetting() {
                                        syncToValue(app.settings.conversationReturnMode)
                                    }
                                    Component.onCompleted: syncFromSetting()
                                    Connections {
                                        target: app.settings
                                        function onConversationReturnModeChanged() {
                                            returnModeCombo.syncFromSetting()
                                        }
                                    }
                                    onActivated: app.settings.conversationReturnMode = currentValue
                                    Accessible.description: qsTr(
                                        "Where a room opens when you come back to it")
                                }
                                Label {
                                    objectName: "conversationReturnHint"
                                    Layout.fillWidth: true
                                    Layout.leftMargin: AppTheme.spacing4
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Previous position puts you back where you were "
                                               + "reading, or at the newest messages if you "
                                               + "were following them. Selected message opens "
                                               + "at the message you last selected with the "
                                               + "keyboard, and otherwise at your previous "
                                               + "position. Opening a link or a notification "
                                               + "always goes to its message.")
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "showSelectionOnReturnCheck"
                                    text: qsTr("Show the message selection outline when returning")
                                    checked: app.settings.showSelectionOnReturn
                                    onToggled: app.settings.showSelectionOnReturn = checked
                                    Accessible.description: qsTr(
                                        "Outline the message you last selected without "
                                        + "moving the keyboard focus")
                                }
                            }
                        }

                        SettingsCard {
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8
                                Label {
                                    text: qsTr("Forwarding")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    font.weight: AppTheme.weightStrong
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "forwardWithSenderByDefaultCheck"
                                    text: qsTr("Include original sender by default")
                                    checked: app.settings.forwardWithSenderByDefault
                                    onToggled: app.settings.forwardWithSenderByDefault = checked
                                    Accessible.description: forwardingContextHint.text
                                }
                                Label {
                                    id: forwardingContextHint
                                    Layout.fillWidth: true
                                    Layout.leftMargin: AppTheme.spacing4
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("When forwarding multiple messages, include the original sender, room name, and time in each copy.")
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "autoCloseSuccessfulForwardCheck"
                                    text: qsTr("Close the Forward dialog after all copies are sent")
                                    checked: app.settings.autoCloseSuccessfulForward
                                    onToggled: app.settings.autoCloseSuccessfulForward = checked
                                }
                            }
                        }

                        SettingsCard {
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8
                                Label {
                                    text: qsTr("Replying")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    font.weight: AppTheme.weightStrong
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "selectReplyJumpTargetCheck"
                                    text: qsTr("Select the destination after keyboard reply jumps")
                                    checked: app.settings.selectReplyJumpTarget
                                    onToggled: app.settings.selectReplyJumpTarget = checked
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "skipSingleReplyPickerCheck"
                                    text: qsTr("Skip the replies popup when there is only one reply")
                                    checked: app.settings.skipSingleReplyPicker
                                    onToggled: app.settings.skipSingleReplyPicker = checked
                                }
                            }
                        }

                        SettingsCard {
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8
                                Label {
                                    text: qsTr("Message box")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    font.weight: AppTheme.weightStrong
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "enterInsertsNewlineCheck"
                                    text: qsTr("Enter starts a new line")
                                    checked: app.settings.enterInsertsNewline
                                    onToggled: app.settings.enterInsertsNewline = checked
                                }
                                Label {
                                    Layout.fillWidth: true
                                    Layout.leftMargin: AppTheme.spacing4
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: app.settings.enterInsertsNewline
                                        ? qsTr("Enter starts a new line; Ctrl+Enter sends.")
                                        : qsTr("Enter sends; Shift+Enter starts a new line.")
                                }
                                Label {
                                    Layout.topMargin: AppTheme.spacing8
                                    Layout.leftMargin: AppTheme.spacing4
                                    text: qsTr("Undo send delay")
                                    color: AppTheme.stormText
                                    font.pixelSize: AppTheme.settingsOptionSize
                                }
                                AppComboBox {
                                    id: undoSendCombo
                                    objectName: "undoSendCombo"
                                    storm: true
                                    Layout.fillWidth: true
                                    textRole: "label"
                                    valueRole: "value"
                                    model: [
                                        { label: qsTr("Off"), value: 0 },
                                        { label: qsTr("3 seconds"), value: 3 },
                                        { label: qsTr("5 seconds"), value: 5 },
                                        { label: qsTr("10 seconds"), value: 10 }
                                    ]
                                    function syncFromSetting() {
                                        syncToValue(app.settings.undoSendSeconds)
                                    }
                                    Component.onCompleted: syncFromSetting()
                                    Connections {
                                        target: app.settings
                                        function onUndoSendSecondsChanged() {
                                            undoSendCombo.syncFromSetting()
                                        }
                                    }
                                    onActivated: app.settings.undoSendSeconds = currentValue
                                    Accessible.name: qsTr("Undo send delay")
                                }
                                Label {
                                    Layout.fillWidth: true
                                    Layout.leftMargin: AppTheme.spacing4
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Holds a text message briefly so it can be "
                                               + "taken back before it is sent. It cannot "
                                               + "recall a message the server already has.")
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "vimComposerCheck"
                                    Layout.topMargin: AppTheme.spacing8
                                    text: qsTr("Vim-style editing in the composer")
                                    checked: app.settings.vimComposer
                                    onToggled: app.settings.vimComposer = checked
                                }
                                Label {
                                    Layout.fillWidth: true
                                    Layout.leftMargin: AppTheme.spacing4
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("The Normal-mode key is rebindable under "
                                               + "Keyboard shortcuts. Normal mode supports hjkl, "
                                               + "w b e, d c y with counts, p, u and Ctrl+R; "
                                               + "i or a returns to typing, and Enter in Normal mode sends.")
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "vimShowModeBadgeCheck"
                                    Layout.topMargin: AppTheme.spacing8
                                    text: qsTr("Show the Vim mode badge")
                                    checked: app.settings.vimShowModeBadge
                                    enabled: app.settings.vimComposer
                                    onToggled: app.settings.vimShowModeBadge = checked
                                }
                                Label {
                                    Layout.fillWidth: true
                                    Layout.leftMargin: AppTheme.spacing4
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("When the badge is hidden, the cursor is a bar "
                                               + "while typing and a coloured block in Normal mode.")
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "showAccountCueCheck"
                                    Layout.topMargin: AppTheme.spacing8
                                    text: qsTr("Show which account you're sending from")
                                    checked: app.settings.showAccountCue
                                    onToggled: app.settings.showAccountCue = checked
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "spellCheckEnabledCheck"
                                    Layout.topMargin: AppTheme.spacing8
                                    text: qsTr("Check spelling as you type")
                                    checked: app.settings.spellCheckEnabled
                                    enabled: !app.spell || app.spell.available
                                    onToggled: app.settings.spellCheckEnabled = checked
                                }
                                RowLayout {
                                    Layout.fillWidth: true
                                    Layout.leftMargin: AppTheme.spacing4
                                    spacing: AppTheme.spacing8
                                    enabled: app.settings.spellCheckEnabled
                                    Label {
                                        text: qsTr("Spelling language")
                                        color: AppTheme.stormText
                                        font.pixelSize: AppTheme.settingsOptionSize
                                    }
                                    AppComboBox {
                                        id: spellLanguageCombo
                                        objectName: "spellLanguageCombo"
                                        storm: true
                                        Layout.fillWidth: true
                                        Layout.maximumWidth: 320
                                        textRole: "label"
                                        valueRole: "tag"
                                        model: app.spell ? app.spell.languageOptions : []
                                        restoreAfterModelReset: false
                                        Accessible.name: qsTr("Spelling language")
                                        Component.onCompleted:
                                            syncToValue(app.settings.spellCheckLanguage)
                                        onModelChanged:
                                            syncToValue(app.settings.spellCheckLanguage)
                                        Connections {
                                            target: app.settings
                                            function onSpellCheckLanguageChanged() {
                                                spellLanguageCombo.syncToValue(
                                                    app.settings.spellCheckLanguage)
                                            }
                                        }
                                        onActivated: app.settings.spellCheckLanguage =
                                                         currentValue === undefined
                                                         ? "" : currentValue
                                    }
                                }
                                Label {
                                    objectName: "spellCheckDetail"
                                    Layout.fillWidth: true
                                    Layout.leftMargin: AppTheme.spacing4
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: app.spell && app.spell.available
                                           ? AppTheme.stormTextMuted : AppTheme.stormText
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: {
                                        if (!app.spell)
                                            return ""
                                        if (app.spell.available) {
                                            var name = app.spell.backendName
                                            var engine = name === "windows"
                                                ? qsTr("Windows spell checker")
                                                : name === "macos"
                                                  ? qsTr("macOS spell checker")
                                                  : name === "hunspell"
                                                    ? qsTr("Hunspell (system and bundled dictionaries)")
                                                    : name === "enchant"
                                                      ? qsTr("Enchant (system dictionaries)")
                                                      : qsTr("Enchant and Hunspell")
                                            return engine + " · " + qsTr("Dictionary: %1")
                                                .arg(app.spell.languageLabel.length > 0
                                                     ? app.spell.languageLabel
                                                     : app.spell.language)
                                        }
                                        var reason = app.spell.unavailableReason
                                        var os = Qt.platform.os
                                        if (reason === "no-platform")
                                            return qsTr("Spell checking is not available in this build for this operating system.")
                                        if (reason === "no-library") {
                                            if (os === "windows")
                                                return qsTr("Spell checking is unavailable: the Windows spell-checking service could not be started.")
                                            return qsTr("Spell checking is unavailable because neither the Hunspell nor the enchant-2 spelling library could be loaded.")
                                        }
                                        var wanted = app.settings.spellCheckLanguage.length > 0
                                            ? app.settings.spellCheckLanguage : qsTr("your system language")
                                        var how = os === "windows"
                                            ? qsTr("Add the language under Windows Settings › Time & language › Language to install its spelling.")
                                            : os === "osx"
                                              ? qsTr("Add the language under System Settings › Keyboard › Text Input.")
                                              : qsTr("Install your distribution's spelling dictionary for that language (usually a hunspell package). Flatpak and Snap see only the dictionaries they bundle.")
                                        return qsTr("Spell checking is unavailable because no system dictionary is installed for %1.").arg(wanted) + " " + how
                                    }
                                }
                                RowLayout {
                                    Layout.fillWidth: true
                                    Layout.leftMargin: AppTheme.spacing4
                                    spacing: AppTheme.spacing8
                                    enabled: app.settings.spellCheckEnabled
                                    visible: !!app.spell
                                             && app.spell.availableLanguages.length > 1
                                    Label {
                                        text: qsTr("Also check")
                                        color: AppTheme.stormText
                                        font.pixelSize: AppTheme.settingsOptionSize
                                    }
                                    AppComboBox {
                                        id: spellExtraCombo
                                        objectName: "spellExtraLanguageCombo"
                                        storm: true
                                        Layout.fillWidth: true
                                        Layout.maximumWidth: 320
                                        textRole: "label"
                                        valueRole: "tag"
                                        displayText: qsTr("Add a language…")
                                        restoreAfterModelReset: false
                                        Accessible.name: qsTr("Add a spelling language")
                                        model: {
                                            var out = []
                                            if (!app.spell)
                                                return out
                                            var chosen = app.settings.spellCheckExtraLanguages
                                            var options = app.spell.languageOptions
                                            for (var i = 0; i < options.length; ++i) {
                                                var tag = options[i].tag
                                                if (tag === ""
                                                        || tag === app.settings.spellCheckLanguage
                                                        || chosen.indexOf(tag) >= 0)
                                                    continue
                                                out.push(options[i])
                                            }
                                            return out
                                        }
                                        onActivated: (index) => {
                                            var tag = valueAt(index)
                                            if (tag === undefined || tag === "")
                                                return
                                            var list = app.settings.spellCheckExtraLanguages.slice()
                                            list.push(tag)
                                            app.settings.spellCheckExtraLanguages = list
                                        }
                                    }
                                }
                                Flow {
                                    objectName: "spellExtraLanguageChips"
                                    Layout.fillWidth: true
                                    Layout.leftMargin: AppTheme.spacing4
                                    spacing: AppTheme.spacing6
                                    visible: app.settings.spellCheckExtraLanguages.length > 0
                                    Repeater {
                                        model: app.settings.spellCheckExtraLanguages
                                        delegate: Rectangle {
                                            id: extraChip
                                            objectName: "spellExtraLanguageChip"
                                            required property string modelData
                                            radius: height / 2
                                            color: AppTheme.stormInset
                                            border.width: 1
                                            border.color: AppTheme.stormFieldBorder
                                            implicitHeight: 28
                                            implicitWidth: chipRow.implicitWidth
                                                           + AppTheme.spacing8 + AppTheme.spacing4
                                            RowLayout {
                                                id: chipRow
                                                anchors.verticalCenter: parent.verticalCenter
                                                x: AppTheme.spacing8
                                                spacing: AppTheme.spacing4
                                                Label {
                                                    textFormat: Text.PlainText
                                                    text: root.spellLanguageLabel(extraChip.modelData)
                                                    color: AppTheme.stormText
                                                    font.pixelSize: AppTheme.settingsHintSize
                                                }
                                                IconButton {
                                                    objectName: "spellExtraLanguageRemove"
                                                    implicitWidth: 20
                                                    implicitHeight: 20
                                                    radius: AppTheme.radiusControl
                                                    iconName: "close"
                                                    iconSize: 12
                                                    Accessible.name: qsTr("Stop checking %1")
                                                        .arg(root.spellLanguageLabel(extraChip.modelData))
                                                    onClicked: {
                                                        var list = app.settings.spellCheckExtraLanguages.slice()
                                                        var at = list.indexOf(extraChip.modelData)
                                                        if (at >= 0)
                                                            list.splice(at, 1)
                                                        app.settings.spellCheckExtraLanguages = list
                                                    }
                                                }
                                            }
                                        }
                                    }
                                }
                                Label {
                                    objectName: "spellMissingLanguages"
                                    textFormat: Text.PlainText
                                    Layout.fillWidth: true
                                    Layout.leftMargin: AppTheme.spacing4
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormText
                                    font.pixelSize: AppTheme.settingsHintSize
                                    visible: !!app.spell && app.settings.spellCheckEnabled
                                             && app.spell.missingLanguages.length > 0
                                    text: {
                                        if (!app.spell)
                                            return ""
                                        var names = []
                                        var missing = app.spell.missingLanguages
                                        for (var i = 0; i < missing.length; ++i)
                                            names.push(root.spellLanguageLabel(missing[i]))
                                        return qsTr("No dictionary is installed for %1, so it is not checked.")
                                            .arg(names.join(", "))
                                    }
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "autocorrectCheck"
                                    Layout.topMargin: AppTheme.spacing4
                                    text: qsTr("Correct obvious typos as you type")
                                    checked: !!app.spell && app.spell.autocorrectEnabled
                                    enabled: app.settings.spellCheckEnabled
                                             && (!app.spell || app.spell.available)
                                    onToggled: app.settings.autocorrectMode = checked ? 1 : 2
                                }
                                Label {
                                    objectName: "autocorrectDetail"
                                    Layout.fillWidth: true
                                    Layout.leftMargin: AppTheme.spacing4
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: Qt.platform.os === "osx"
                                        ? qsTr("Only clear typos are changed, after you finish the word, and never in code, links, mentions or commands. Press Backspace or ⌘Z right after a correction to undo it.")
                                        : qsTr("Only clear typos are changed, after you finish the word, and never in code, links, mentions or commands. Press Backspace or Ctrl+Z right after a correction to undo it.")
                                }
                                Label {
                                    objectName: "personalDictionaryHeading"
                                    Layout.topMargin: AppTheme.spacing8
                                    text: qsTr("Personal dictionary")
                                    color: AppTheme.stormText
                                    font.pixelSize: AppTheme.settingsOptionSize
                                }
                                Label {
                                    objectName: "personalDictionaryEmpty"
                                    Layout.fillWidth: true
                                    Layout.leftMargin: AppTheme.spacing4
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    visible: !app.spell || app.spell.personalWords.length === 0
                                    text: qsTr("Words you add with “Add to dictionary” are listed here and accepted in every language.")
                                }
                                ListView {
                                    id: personalWordsList
                                    objectName: "personalDictionaryList"
                                    Layout.fillWidth: true
                                    Layout.leftMargin: AppTheme.spacing4
                                    Layout.maximumWidth: 420
                                    Layout.preferredHeight: Math.min(contentHeight, 180)
                                    visible: !!app.spell && app.spell.personalWords.length > 0
                                    clip: true
                                    boundsBehavior: Flickable.StopAtBounds
                                    model: app.spell ? app.spell.personalWords : []
                                    ScrollBar.vertical: AppScrollBar { thin: true }
                                    SmoothWheelArea {
                                        enabled: personalWordsList.contentHeight
                                                 > personalWordsList.height + 0.5
                                    }
                                    delegate: RowLayout {
                                        id: wordRow
                                        required property string modelData
                                        width: ListView.view ? ListView.view.width : 0
                                        height: 28
                                        spacing: AppTheme.spacing4
                                        Label {
                                            Layout.fillWidth: true
                                            textFormat: Text.PlainText
                                            text: wordRow.modelData
                                            color: AppTheme.stormText
                                            font.pixelSize: AppTheme.settingsOptionSize
                                            elide: Label.ElideRight
                                        }
                                        IconButton {
                                            objectName: "personalDictionaryRemove"
                                            implicitWidth: 24
                                            implicitHeight: 24
                                            radius: AppTheme.radiusControl
                                            iconName: "close"
                                            iconSize: 14
                                            Accessible.name: qsTr("Remove “%1” from the dictionary")
                                                .arg(wordRow.modelData)
                                            onClicked: app.spell.removeFromDictionary(wordRow.modelData)
                                        }
                                    }
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "sendTextAsCaptionCheck"
                                    Layout.topMargin: AppTheme.spacing8
                                    text: qsTr("Send text with an attachment as its caption")
                                    checked: app.settings.sendTextAsCaption
                                    onToggled: app.settings.sendTextAsCaption = checked
                                }
                                Label {
                                    Layout.fillWidth: true
                                    Layout.leftMargin: AppTheme.spacing4
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("One event instead of two. Clients "
                                               + "that do not understand captions "
                                               + "show the attachment without the "
                                               + "text.")
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "emojiShortcodeAutoConvertCheck"
                                    Layout.topMargin: AppTheme.spacing8
                                    text: qsTr("Convert :shortcode: to emoji")
                                    checked: app.settings.emojiShortcodeAutoConvert
                                    onToggled: app.settings.emojiShortcodeAutoConvert = checked
                                }
                                Label {
                                    Layout.fillWidth: true
                                    Layout.leftMargin: AppTheme.spacing4
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Typing a shortcode like "
                                               + "\":thumbsup:\" turns it into "
                                               + "the emoji as soon as it is "
                                               + "complete. Custom pack "
                                               + "shortcodes are unaffected.")
                                }

                                Label {
                                    objectName: "composerButtonsHeading"
                                    Layout.topMargin: AppTheme.spacing16
                                    Layout.leftMargin: AppTheme.spacing4
                                    text: qsTr("Message box buttons")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    font.weight: AppTheme.weightStrong
                                }
                                Label {
                                    Layout.fillWidth: true
                                    Layout.leftMargin: AppTheme.spacing4
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Turn off what you do not use. "
                                               + "Attach stays: in a narrow "
                                               + "window it is where the other "
                                               + "actions move to.")
                                }
                                Repeater {
                                    model: [
                                        { key: "formatting",
                                          label: qsTr("Formatting") },
                                        { key: "emoji", label: qsTr("Emoji") },
                                        { key: "media",
                                          label: qsTr("GIFs and stickers") },
                                        { key: "voice",
                                          label: qsTr("Voice message") },
                                        { key: "sendOptions",
                                          label: qsTr("Send options") },
                                    ]
                                    SettingsCheckBox {
                                        required property var modelData
                                        palette.windowText: AppTheme.stormText
                                        objectName: "composerButtonCheck_"
                                                    + modelData.key
                                        Layout.leftMargin: AppTheme.spacing4
                                        text: modelData.label
                                        // Guarded because a binding that throws
                                        // sticks at its last value, and this one
                                        // decides whether a control exists (see
                                        // Avatar.qml's `bridge`).
                                        checked: {
                                            if (typeof app === "undefined"
                                                    || !app || !app.settings)
                                                return true
                                            return app.settings
                                                .hiddenComposerButtons
                                                .indexOf(modelData.key) < 0
                                        }
                                        onToggled: {
                                            if (app && app.settings)
                                                app.settings.setComposerButtonShown(
                                                    modelData.key, checked)
                                        }
                                    }
                                }
                            }
                        }

                        SettingsCard {
                            StickerPacksSettings {
                                objectName: "stickerPacksSettings"
                                width: parent.width
                            }
                        }
                        }
                    }

                    Label {
                        objectName: "shortcutsHeading"
                        visible: root.section === "shortcuts"
                        text: qsTr("Keyboard shortcuts")
                        color: AppTheme.settingsHeading
                        font.pixelSize: AppTheme.textTitle
                        font.weight: AppTheme.weightBold
                    }
                    Label {
                        visible: root.section === "shortcuts"
                        Layout.fillWidth: true
                        Layout.topMargin: -AppTheme.spacing12
                        wrapMode: Text.WordWrap
                        lineHeight: AppTheme.lineHeightBody
                        lineHeightMode: Text.ProportionalHeight
                        text: qsTr("Per account, like your theme. Press Change "
                                   + "and then the combination you want.")
                        color: AppTheme.settingsText
                        font.pixelSize: AppTheme.settingsHintSize
                    }
                    Loader {
                        Layout.fillWidth: true
                        Layout.topMargin: -AppTheme.spacing4
                        active: root.sectionLive("shortcuts")
                        asynchronous: root.section !== "shortcuts"
                        visible: root.section === "shortcuts"
                        sourceComponent: ColumnLayout {
                        Layout.fillWidth: true
                        spacing: AppTheme.spacing12

                        SettingsCard {
                            objectName: "shortcutPracticeCard"
                            id: practiceCard
                            // While practising every key is claimed through
                            // ShortcutOverride and compared with the bindings
                            // only: no shortcut action runs.
                            property bool practicing: false
                            property int practiceIndex: 0
                            property string practiceOutcome: ""
                            readonly property var practiceActions: [
                                "app.openSettings", "app.shortcutsHelp",
                                "nav.quickSwitcher", "nav.messageSearch",
                                "nav.nextRoom", "nav.nextUnreadRoom",
                                "room.markAllRead",
                            ]
                            readonly property string currentAction:
                                practiceActions[practiceIndex]
                            function start() {
                                practicing = true
                                practiceOutcome = ""
                                Qt.callLater(function() {
                                    practiceSink.forceActiveFocus()
                                })
                            }
                            function stop() {
                                practicing = false
                                practiceOutcome = ""
                            }
                            function nextPractice() {
                                practiceIndex =
                                    (practiceIndex + 1) % practiceActions.length
                                practiceOutcome = ""
                            }
                            function practicePress(key, modifiers) {
                                if (!practicing)
                                    return false
                                if (key === Qt.Key_Escape) {
                                    stop()
                                    return true
                                }
                                const pressed =
                                    app.shortcuts.sequenceFromKeyEvent(
                                        key, modifiers)
                                const expected =
                                    app.shortcuts.normalize(
                                        app.shortcuts.sequenceFor(currentAction))
                                if (pressed.length > 0
                                        && app.shortcuts.normalize(pressed)
                                               === expected)
                                    practiceOutcome = "correct"
                                else
                                    practiceOutcome =
                                        pressed.length > 0 ? "wrong" : "none"
                                return true
                            }
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "shortcutPracticeCheck"
                                    text: qsTr("Practice shortcuts")
                                    checked: practiceCard.practicing
                                    onToggled: practiceCard.practicing
                                        ? practiceCard.stop()
                                        : practiceCard.start()
                                    Item {
                                        id: practiceSink
                                        objectName: "shortcutPracticeSink"
                                        width: 0
                                        height: 0
                                        focus: false
                                        activeFocusOnTab: false
                                        Keys.onShortcutOverride: (event) => {
                                            if (practiceCard.practicing)
                                                event.accepted = true
                                        }
                                        Keys.onPressed: (event) => {
                                            if (!practiceCard.practicing)
                                                return
                                            event.accepted = true
                                            if (event.isAutoRepeat)
                                                return
                                            if (practiceCard.practicePress(
                                                    event.key, event.modifiers))
                                                event.accepted = true
                                        }
                                        onActiveFocusChanged: {
                                            if (!activeFocus && practiceCard.practicing)
                                                practiceCard.stop()
                                        }
                                    }
                                }
                                Label {
                                    Layout.fillWidth: true
                                    Layout.leftMargin: AppTheme.spacing4
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Lightning asks for a shortcut and "
                                               + "checks what you press against your "
                                               + "own bindings. No action runs while "
                                               + "you practise, so nothing is sent, "
                                               + "changed or deleted.")
                                }
                                ColumnLayout {
                                    visible: practiceCard.practicing
                                    width: parent.width
                                    spacing: AppTheme.spacing8
                                    Label {
                                        objectName: "shortcutPracticePrompt"
                                        Layout.fillWidth: true
                                        wrapMode: Text.WordWrap
                                        textFormat: Text.PlainText
                                        lineHeight: AppTheme.lineHeightBody
                                        lineHeightMode: Text.ProportionalHeight
                                        color: AppTheme.stormText
                                        font.pixelSize: AppTheme.settingsOptionSize
                                        text: qsTr("Press: %1  (%2)").arg(
                                                  app.shortcuts.descriptionFor(
                                                      practiceCard.currentAction))
                                              .arg(app.shortcuts.displayText(
                                                       app.shortcuts.sequenceFor(
                                                           practiceCard.currentAction)))
                                    }
                                    Label {
                                        objectName: "shortcutPracticeResult"
                                        Layout.fillWidth: true
                                        wrapMode: Text.WordWrap
                                        textFormat: Text.PlainText
                                        lineHeight: AppTheme.lineHeightBody
                                        lineHeightMode: Text.ProportionalHeight
                                        color: practiceCard.practiceOutcome
                                               === "correct"
                                                   ? AppTheme.stormTextSecondary
                                                   : AppTheme.stormTextMuted
                                        font.pixelSize: AppTheme.settingsHintSize
                                        text: {
                                            if (practiceCard.practiceOutcome
                                                    === "correct")
                                                return qsTr("Correct — that is %1.")
                                                           .arg(
                                                               app.shortcuts
                                                                   .descriptionFor(
                                                                   practiceCard
                                                                       .currentAction))
                                            if (practiceCard.practiceOutcome
                                                    === "wrong")
                                                return qsTr("That is not the "
                                                            + "binding for %1. "
                                                            + "Try again.").arg(
                                                               app.shortcuts
                                                                   .descriptionFor(
                                                                   practiceCard
                                                                       .currentAction))
                                            if (practiceCard.practiceOutcome
                                                    === "none")
                                                return qsTr("That key alone is not "
                                                            + "a shortcut here. "
                                                            + "Try again.")
                                            return ""
                                        }
                                    }
                                    RowLayout {
                                        spacing: AppTheme.spacing8
                                        AppButton {
                                            storm: true
                                            objectName: "shortcutPracticeNextButton"
                                            size: "sm"
                                            text: qsTr("Try another")
                                            onClicked: practiceCard.nextPractice()
                                        }
                                        AppButton {
                                            storm: true
                                            objectName: "shortcutPracticeStopButton"
                                            size: "sm"
                                            text: qsTr("Stop practising")
                                            onClicked: practiceCard.stop()
                                        }
                                    }
                                }
                            }
                        }

                        SettingsCard {
                            visible: Qt.platform.os === "linux"
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "globalShortcutsCheck"
                                    text: qsTr("Use call keys from any window")
                                    checked: app.settings.globalShortcutsEnabled
                                    onToggled: app.settings.globalShortcutsEnabled = checked
                                }
                                Label {
                                    Layout.fillWidth: true
                                    Layout.leftMargin: AppTheme.spacing4
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Mute, deafen and leave the call while another "
                                               + "window has the focus. Your desktop asks "
                                               + "before it allows this.")
                                }
                                Label {
                                    objectName: "globalShortcutsStatus"
                                    visible: app.settings.globalShortcutsEnabled
                                    Layout.fillWidth: true
                                    Layout.leftMargin: AppTheme.spacing4
                                    textFormat: Text.PlainText
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: app.globalShortcuts.statusText
                                }
                                AppButton {
                                    objectName: "globalShortcutsConfigure"
                                    storm: true
                                    visible: app.globalShortcuts.canConfigure
                                    text: qsTr("Change the keys in your desktop's settings")
                                    onClicked: app.globalShortcuts.configure()
                                }
                            }
                        }

                        Loader {
                            Layout.fillWidth: true
                            active: app.shortcuts.conflictCount > 0
                            visible: active
                            sourceComponent: Rectangle {
                                objectName: "shortcutConflictBanner"
                                implicitHeight: conflictBannerLabel.implicitHeight
                                                + AppTheme.spacing12 * 2
                                radius: AppTheme.radiusMd
                                color: AppTheme.stormDangerSoft
                                border.width: 1
                                border.color: AppTheme.stormDangerBorder
                                Label {
                                    id: conflictBannerLabel
                                    anchors.fill: parent
                                    anchors.margins: AppTheme.spacing12
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormText
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Some shortcuts share a key. Qt fires "
                                               + "neither of two shortcuts on the same "
                                               + "combination, so both actions are "
                                               + "currently doing nothing. Change one "
                                               + "of each pair, or reset everything.")
                                }
                            }
                        }

                        Repeater {
                            model: root.shortcutRowsBuilt ? root.shortcutOutline : []
                            delegate: SettingsCard {
                                id: shortcutCategoryCard
                                required property var modelData
                                objectName: modelData.anchors[0]
                                readonly property bool isDialogCategory: {
                                    app.shortcuts.bindingRevision
                                    return modelData.label === app.shortcuts.categoryFor("dialog.previousItem")
                                }
                                ColumnLayout {
                                    width: parent.width
                                    spacing: AppTheme.spacing8
                                    Label {
                                        objectName: shortcutCategoryCard.isDialogCategory
                                            ? "shortcutDialogsHeading" : ""
                                        text: shortcutCategoryCard.modelData.label
                                        textFormat: Text.PlainText
                                        color: AppTheme.stormTextSecondary
                                        font.pixelSize: AppTheme.settingsOptionSize
                                        font.weight: AppTheme.weightStrong
                                    }
                                    Label {
                                        objectName: shortcutCategoryCard.isDialogCategory
                                            ? "shortcutDialogsScopeHelp" : ""
                                        visible: shortcutCategoryCard.isDialogCategory
                                        Layout.fillWidth: true
                                        wrapMode: Text.WordWrap
                                        textFormat: Text.PlainText
                                        lineHeight: AppTheme.lineHeightBody
                                        lineHeightMode: Text.ProportionalHeight
                                        color: AppTheme.stormTextMuted
                                        font.pixelSize: AppTheme.textMeta
                                        text: qsTr("Shared shortcuts are available in Activity and its options menu, "
                                                   + "Quick Switcher, Settings, Forward, Replies, the message menu, "
                                                   + "single-message Delete/Remove confirmation, emoji suggestions, "
                                                   + "reaction pickers, and the Select messages bar. Each surface "
                                                   + "only uses the actions it supports. Enter keeps its usual behavior "
                                                   + "without a binding and can do something different from Activate. "
                                                   + "In a field with selected text, Copy and Cut take priority over Dismiss.")
                                    }
                                    Repeater {
                                        model: app.shortcuts
                                        delegate: Loader {
                                            id: shortcutRowLoader
                                            required property var model
                                            active: model.shortcutCategory
                                                    === shortcutCategoryCard.modelData.label
                                            visible: active
                                            asynchronous: root.section !== "shortcuts"
                                            Layout.fillWidth: true
                                            sourceComponent: ShortcutRow {
                                                // ShortcutRegistry::roleNames prefixes
                                                // its roles so they can be assigned to
                                                // this component's like-named properties.
                                                actionId: shortcutRowLoader.model.shortcutId
                                                description: shortcutRowLoader.model.shortcutDescription
                                                currentSequence: shortcutRowLoader.model.shortcutCurrent
                                                defaultSequence: shortcutRowLoader.model.shortcutDefault
                                                isDefault: shortcutRowLoader.model.shortcutIsDefault
                                                conflictsWith: shortcutRowLoader.model.shortcutConflict
                                                shadowNote: shortcutRowLoader.model.shortcutShadow
                                                overlapNote: shortcutRowLoader.model.shortcutOverlap
                                                compact: contentColumn.width < 560
                                            }
                                        }
                                    }
                                }
                            }
                        }

                        SettingsCard {
                            objectName: "shortcutReservedKeysHelp"
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("A global shortcut can be one key on "
                                               + "its own, such as a letter, F5 or a "
                                               + "numpad key; the numpad counts "
                                               + "separately from the main keyboard. "
                                               + "A lone letter, digit or symbol works "
                                               + "only while you are not typing in a "
                                               + "text field, so typing always wins.\n\n"
                                               + "Settings page actions also accept Tab "
                                               + "and Shift+Tab; those bindings replace "
                                               + "normal focus traversal only in Settings.\n\n"
                                               + "Message formatting keys apply only "
                                               + "while the message box has focus. "
                                               + "Everywhere else, the same key still "
                                               + "does its usual job.\n\n"
                                               + "Escape and a few keys Lightning uses "
                                               + "itself are reserved. A key another "
                                               + "action has by default can be taken: "
                                               + "that action then has no key until you "
                                               + "give it one.")
                                }
                                AppButton {
                                    storm: true
                                    size: "sm"
                                    objectName: "shortcutResetAllButton"
                                    text: qsTr("Reset all shortcuts")
                                    enabled: app.shortcuts.anyCustomised
                                    onClicked: app.shortcuts.resetAll()
                                }
                            }
                        }
                        }
                    }

                    Label {
                        objectName: "privacyHeading"
                        visible: root.section === "privacy"
                        text: qsTr("Privacy & security")
                        color: AppTheme.settingsHeading
                        font.pixelSize: AppTheme.textTitle
                        font.weight: AppTheme.weightBold
                    }
                    Label {
                        visible: root.section === "privacy"
                        Layout.fillWidth: true
                        Layout.topMargin: -AppTheme.spacing4
                        text: qsTr("Network privacy, encryption health, and recovery.")
                        color: AppTheme.stormTextMuted
                        font.pixelSize: AppTheme.settingsOptionSize
                        wrapMode: Text.WordWrap
                        lineHeight: AppTheme.lineHeightBody
                        lineHeightMode: Text.ProportionalHeight
                    }
                    Loader {
                        Layout.fillWidth: true
                        Layout.topMargin: -AppTheme.spacing4
                        active: root.sectionLive("privacy")
                        asynchronous: root.section !== "privacy"
                        visible: root.section === "privacy"
                        sourceComponent: ColumnLayout {
                        Layout.fillWidth: true
                        spacing: AppTheme.spacing12

                        Label {
                            text: qsTr("Device trust")
                            color: AppTheme.settingsHeading
                            font.pixelSize: AppTheme.textTitle
                            font.weight: AppTheme.weightStrong
                            Layout.topMargin: AppTheme.spacing8
                        }
                        SettingsCard {
                            ColumnLayout {
                                id: strictTrustCard
                                width: parent.width
                                spacing: AppTheme.spacing8
                                readonly property bool strictTrustVerificationOffer:
                                    app.settings.strictDeviceTrust
                                    && app.sessionTrustState !== "Verified"
                                    && app.sessionTrustState !== "Cross-signing unavailable"
                                readonly property bool verificationRunning:
                                    (app.verificationActive
                                     || app.verificationState === "starting")
                                    && app.verificationState !== "done"
                                    && app.verificationState !== "cancelled"
                                    && !app.verificationState.startsWith("failed")

                                SettingsCheckBox {
                                    objectName: "strictDeviceTrustCheck"
                                    Layout.fillWidth: true
                                    palette.windowText: AppTheme.stormText
                                    contentItem: Label {
                                        objectName: "strictDeviceTrustLabel"
                                        leftPadding: parent.indicator.width
                                                     + parent.spacing
                                        wrapMode: Text.WordWrap
                                        verticalAlignment: Text.AlignVCenter
                                        color: parent.enabled
                                               ? AppTheme.stormText
                                               : AppTheme.stormTextMuted
                                        font: parent.font
                                        text: parent.text
                                    }
                                    Rectangle {
                                        objectName: "checkFocusRing"
                                        anchors.fill: parent
                                        radius: 4
                                        color: "transparent"
                                        border.color: AppTheme.stormText
                                        border.width: 2
                                        visible: parent.visualFocus
                                    }
                                    text: qsTr("Only exchange messages with "
                                               + "verified devices")
                                    checked: app.settings.strictDeviceTrust
                                    onToggled:
                                        app.settings.strictDeviceTrust = checked
                                }
                                Label {
                                    objectName: "strictDeviceTrustDetail"
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Room keys are not shared with "
                                               + "devices their owner has not "
                                               + "cross-signed, and messages "
                                               + "from unsigned devices are not "
                                               + "decrypted. Messages already "
                                               + "readable through a legacy "
                                               + "session stay readable. Calls "
                                               + "follow the same rule, so a "
                                               + "call can be silent in one "
                                               + "direction. Anyone who has "
                                               + "not cross-signed their own "
                                               + "devices becomes unreadable "
                                               + "to you, and you to them.")
                                }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Devices in past conversations "
                                               + "that are not verified may stop "
                                               + "being readable. This setting "
                                               + "does not guarantee that "
                                               + "existing history stays "
                                               + "readable.")
                                }
                                RowLayout {
                                    Layout.fillWidth: true
                                    spacing: AppTheme.spacing12
                                    Label {
                                        objectName: "strictDeviceTrustConfiguredValue"
                                        color: AppTheme.stormText
                                        font.pixelSize: AppTheme.settingsHintSize
                                        text: app.settings.strictDeviceTrust
                                              ? qsTr("Configured: On")
                                              : qsTr("Configured: Off")
                                    }
                                    Label {
                                        objectName: "strictDeviceTrustEffectiveValue"
                                        Layout.fillWidth: true
                                        color: AppTheme.stormTextMuted
                                        font.pixelSize: AppTheme.settingsHintSize
                                        text: app.strictDeviceTrustEffective
                                              ? qsTr("In effect in this session: On")
                                              : qsTr("In effect in this session: Off")
                                    }
                                }
                                Label {
                                    objectName: "strictDeviceTrustPendingNotice"
                                    Layout.fillWidth: true
                                    visible: app.strictDeviceTrustPendingRestart
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    font.weight: AppTheme.weightStrong
                                    text: qsTr("Saved. Restart Lightning or "
                                               + "reconnect this account to "
                                               + "apply it. Until then, this "
                                               + "session keeps the policy it "
                                               + "started with.")
                                }
                                Label {
                                    objectName: "strictDeviceTrustVerificationNotice"
                                    Layout.fillWidth: true
                                    visible: strictTrustCard.strictTrustVerificationOffer
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Strict trust works best when "
                                               + "this session is verified, so "
                                               + "your other sessions can "
                                               + "share keys with it. "
                                               + "Verification is a separate "
                                               + "step and never starts by "
                                               + "itself.")
                                }
                                RowLayout {
                                    Layout.fillWidth: true
                                    spacing: AppTheme.spacing8
                                    visible: strictTrustCard.strictTrustVerificationOffer
                                             || strictTrustCard.verificationRunning
                                    AppButton {
                                        objectName: "strictDeviceTrustVerifyButton"
                                        storm: true
                                        size: "sm"
                                        visible: strictTrustCard.strictTrustVerificationOffer
                                                 && !strictTrustCard.verificationRunning
                                        text: qsTr("Verify this session")
                                        onClicked: app.startOwnVerification()
                                    }
                                    Label {
                                        objectName: "strictDeviceTrustVerificationInProgress"
                                        Layout.fillWidth: true
                                        visible: strictTrustCard.verificationRunning
                                        wrapMode: Text.WordWrap
                                        lineHeight: AppTheme.lineHeightBody
                                        lineHeightMode: Text.ProportionalHeight
                                        color: AppTheme.stormTextMuted
                                        font.pixelSize: AppTheme.settingsHintSize
                                        text: qsTr("Verification is in progress. "
                                                   + "It does not change this setting.")
                                    }
                                    AppButton {
                                        objectName: "strictDeviceTrustCancelVerificationButton"
                                        storm: true
                                        kind: "ghost"
                                        size: "sm"
                                        visible: strictTrustCard.verificationRunning
                                                 && app.verificationActive
                                        text: qsTr("Cancel verification")
                                        onClicked: app.cancelVerification()
                                    }
                                }
                            }
                        }

                        Label {
                            text: qsTr("Reading and typing")
                            color: AppTheme.settingsHeading
                            font.pixelSize: AppTheme.textTitle
                            font.weight: AppTheme.weightStrong
                            Layout.topMargin: AppTheme.spacing8
                        }
                        SettingsCard {
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8

                                Label {
                                    text: qsTr("Read receipts")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    font.weight: AppTheme.weightStrong
                                }
                                AppComboBox {
                                    storm: true
                                    objectName: "readReceiptModeCombo"
                                    Layout.fillWidth: true
                                    model: [
                                        qsTr("Send read receipts"),
                                        qsTr("Private — only my own devices")
                                    ]
                                    currentIndex: app.settings.readReceiptMode
                                    onActivated: (index) =>
                                        app.settings.readReceiptMode = index
                                }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Private receipts still clear the "
                                               + "unread badge on your own other "
                                               + "devices; nobody else sees them. "
                                               + "Receipts you have already sent "
                                               + "cannot be taken back, and other "
                                               + "people's receipts are still "
                                               + "shown to you.")
                                }

                                SettingsCheckBox {
                                    objectName: "sendTypingCheck"
                                    palette.windowText: AppTheme.stormText
                                    Rectangle {
                                        objectName: "checkFocusRing"
                                        anchors.fill: parent
                                        radius: 4
                                        color: "transparent"
                                        border.color: AppTheme.stormText
                                        border.width: 2
                                        visible: parent.visualFocus
                                    }
                                    text: qsTr("Let others see when I am typing")
                                    checked: app.settings.sendTypingNotifications
                                    onToggled:
                                        app.settings.sendTypingNotifications = checked
                                }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Typing notices are the most frequent "
                                               + "thing a chat client discloses — "
                                               + "every few keystrokes, to everyone "
                                               + "in the room. Turning this off does "
                                               + "not hide other people's.")
                                }
                            }
                        }

                        Label {
                            visible: app.presence && app.presence.supported
                            text: qsTr("Presence")
                            color: AppTheme.settingsHeading
                            font.pixelSize: AppTheme.textTitle
                            font.weight: AppTheme.weightStrong
                            Layout.topMargin: AppTheme.spacing8
                        }
                        SettingsCard {
                            visible: app.presence && app.presence.supported
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8

                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "sharePresenceCheck"
                                    Rectangle {
                                        objectName: "checkFocusRing"
                                        anchors.fill: parent
                                        radius: 4
                                        color: "transparent"
                                        border.color: AppTheme.stormText
                                        border.width: 2
                                        visible: parent.visualFocus
                                    }
                                    text: qsTr("Share my online status")
                                    checked: app.settings.sharePresence
                                    onToggled: app.settings.sharePresence = checked
                                }
                                Label {
                                    Layout.fillWidth: true
                                    Layout.leftMargin: AppTheme.spacing4
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Tells your homeserver when you are online or "
                                               + "idle, so people you share rooms with can see "
                                               + "it. Turning this off publishes offline once "
                                               + "and stops updates; whether others' status is "
                                               + "visible to you is decided by their servers, "
                                               + "not by this switch.")
                                }
                                Label {
                                    text: qsTr("Show online status dots")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    font.weight: AppTheme.weightStrong
                                    Layout.topMargin: AppTheme.spacing4
                                }
                                AppComboBox {
                                    storm: true
                                    objectName: "presenceDisplayCombo"
                                    Layout.fillWidth: true
                                    model: [
                                        qsTr("Automatic — only if my server provides it"),
                                        qsTr("Always"),
                                        qsTr("Never")
                                    ]
                                    currentIndex: app.settings.presenceDisplay
                                    onActivated: (index) =>
                                        app.settings.presenceDisplay = index
                                }
                                Label {
                                    Layout.fillWidth: true
                                    Layout.leftMargin: AppTheme.spacing4
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Online, away and offline dots next to people. "
                                               + "Some servers, such as matrix.org, never share "
                                               + "anyone's status, so everyone would look "
                                               + "offline; Automatic hides the dots there. "
                                               + "Never also stops asking the server.")
                                }
                            }
                        }

                        Label {
                            visible: app.moderation.supported
                            text: qsTr("Ignored users")
                            color: AppTheme.settingsHeading
                            font.pixelSize: AppTheme.textTitle
                            font.weight: AppTheme.weightStrong
                            Layout.topMargin: AppTheme.spacing8
                        }
                        SettingsCard {
                            id: ignoredUsersCard
                            objectName: "ignoredUsersCard"
                            visible: app.moderation.supported
                            property string unignoreError: ""
                            property string unignoreUserId: ""
                            property var removedIds: []
                            property var shownIds: []
                            function syncShown() {
                                var cur = app.moderation.ignoredUsers
                                var out = []
                                for (var i = 0; i < shownIds.length; ++i) {
                                    var id = shownIds[i]
                                    if (cur.indexOf(id) >= 0
                                            || removedIds.indexOf(id) >= 0
                                            || id === unignoreUserId)
                                        out.push(id)
                                }
                                for (var j = 0; j < cur.length; ++j) {
                                    if (out.indexOf(cur[j]) < 0)
                                        out.push(cur[j])
                                }
                                if (out.join("\n") !== shownIds.join("\n"))
                                    shownIds = out
                                var kept = removedIds.filter(
                                    function (id) { return cur.indexOf(id) < 0 })
                                if (kept.length !== removedIds.length)
                                    removedIds = kept
                            }
                            function focusNeighbour(id) {
                                var idx = shownIds.indexOf(id)
                                var order = []
                                for (var a = idx + 1; a < shownIds.length; ++a)
                                    order.push(a)
                                for (var b = idx - 1; b >= 0; --b)
                                    order.push(b)
                                for (var k = 0; k < order.length; ++k) {
                                    var row = ignoredRows.itemAt(order[k])
                                    if (row && !row.gone && row.stopButton.enabled) {
                                        row.stopButton.forceActiveFocus(
                                            Qt.TabFocusReason)
                                        return
                                    }
                                }
                                ignoredUsersCard.forceActiveFocus(
                                    Qt.TabFocusReason)
                            }
                            property bool restoreFocus: false
                            readonly property bool paneShown:
                                root.visible && root.section === "privacy"
                            onPaneShownChanged: {
                                if (!paneShown && removedIds.length > 0) {
                                    removedIds = []
                                    syncShown()
                                }
                            }
                            Component.onCompleted: syncShown()
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8

                                Connections {
                                    target: app.moderation
                                    function onStateChanged() {
                                        ignoredUsersCard.syncShown()
                                    }
                                    function onIgnoreActionFinished(
                                        userId, ignored, ok, message) {
                                        if (userId !== ignoredUsersCard.unignoreUserId)
                                            return
                                        ignoredUsersCard.unignoreUserId = ""
                                        ignoredUsersCard.unignoreError =
                                            ok ? "" : message
                                        if (ok && !ignored) {
                                            ignoredUsersCard.removedIds =
                                                ignoredUsersCard.removedIds
                                                    .concat([userId])
                                            ignoredUsersCard.syncShown()
                                            if (ignoredUsersCard.restoreFocus) {
                                                ignoredUsersCard.restoreFocus =
                                                    false
                                                Qt.callLater(
                                                    ignoredUsersCard
                                                        .focusNeighbour,
                                                    userId)
                                            }
                                        } else {
                                            ignoredUsersCard.restoreFocus = false
                                        }
                                    }
                                }

                                Label {
                                    objectName: "ignoredEmptyState"
                                    visible: app.moderation.ignoredUsers.length === 0
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    text: qsTr("Nobody is ignored. Ignore a "
                                               + "person from their profile "
                                               + "to hide their messages "
                                               + "everywhere, on every "
                                               + "device.")
                                }
                                Repeater {
                                    id: ignoredRows
                                    model: ignoredUsersCard.shownIds
                                    delegate: RowLayout {
                                        id: ignoredRow
                                        required property string modelData
                                        readonly property bool gone:
                                            ignoredUsersCard.removedIds
                                                .indexOf(modelData) >= 0
                                        property alias stopButton: stopBtn
                                        Layout.fillWidth: true
                                        Layout.minimumHeight: 26
                                        spacing: AppTheme.spacing8
                                        Label {
                                            Layout.fillWidth: true
                                            text: modelData
                                            color: ignoredRow.gone
                                                   ? AppTheme.stormTextMuted
                                                   : AppTheme.stormText
                                            font.family: AppTheme.monoFont
                                            font.pixelSize: AppTheme.settingsOptionSize
                                            elide: Label.ElideRight
                                            HoverHandler { id: idHover }
                                            ToolTip.text: modelData
                                            ToolTip.delay: 500
                                            ToolTip.visible:
                                                idHover.hovered && truncated
                                        }
                                        Label {
                                            objectName: "ignoredRowGone"
                                            visible: ignoredRow.gone
                                            text: qsTr("No longer ignored")
                                            color: AppTheme.stormTextMuted
                                            font.pixelSize: AppTheme.settingsHintSize
                                        }
                                        AppButton {
                                            id: stopBtn
                                            objectName: "stopIgnoringButton"
                                            visible: !ignoredRow.gone
                                            storm: true
                                            implicitHeight: 26
                                            leftPadding: 10
                                            rightPadding: 10
                                            enabled: !app.moderation.busy
                                            text: qsTr("Stop ignoring")
                                            Accessible.name:
                                                qsTr("Stop ignoring %1")
                                                    .arg(modelData)
                                            onClicked: {
                                                ignoredUsersCard.restoreFocus =
                                                    stopBtn.visualFocus
                                                ignoredUsersCard.unignoreError = ""
                                                ignoredUsersCard.unignoreUserId =
                                                    modelData
                                                app.moderation
                                                    .unignoreUser(modelData)
                                            }
                                        }
                                    }
                                }
                                Label {
                                    objectName: "ignoredUsersWriteError"
                                    visible: ignoredUsersCard.unignoreError.length > 0
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormDanger
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: ignoredUsersCard.unignoreError
                                }
                                Label {
                                    visible: app.moderation.ignoredUsers.length > 0
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Ignoring hides a person's "
                                               + "messages and invites in "
                                               + "every room. The list is "
                                               + "stored in your Matrix "
                                               + "account and applies on "
                                               + "all your clients.")
                                }
                            }
                        }

                        AppLockSettings {
                            objectName: "appLockSettingsSection"
                            Layout.fillWidth: true
                        }

                        // The local message index stores decrypted message text
                        // (the sanctioned exception in CLAUDE.md §6), so the
                        // user must be able to see it and clear it.
                        Label {
                            text: qsTr("Message search index")
                            color: AppTheme.settingsHeading
                            font.pixelSize: AppTheme.textTitle
                            font.weight: AppTheme.weightStrong
                            Layout.topMargin: AppTheme.spacing8
                            visible: app.messageSearch.localAvailable
                        }
                        SettingsCard {
                            visible: app.messageSearch.localAvailable
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8
                                Label {
                                    objectName: "searchIndexHelpText"
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    textFormat: Text.PlainText
                                    text: qsTr("Lightning keeps its own index "
                                        + "of the messages it has seen, so "
                                        + "you can search rooms your "
                                        + "homeserver cannot — encrypted ones "
                                        + "included. It stores the message "
                                        + "text on this device only, in this "
                                        + "account's own folder, and it is "
                                        + "deleted when the account is "
                                        + "removed. Until the index is encrypted, "
                                        + "its on-disk message text may remain "
                                        + "readable. Device disk encryption is "
                                        + "still recommended.")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsHintSize
                                }
                                RowLayout {
                                    Layout.fillWidth: true
                                    spacing: AppTheme.spacing12
                                    Label {
                                        objectName: "searchIndexStatsLabel"
                                        Layout.fillWidth: true
                                        wrapMode: Text.WordWrap
                                        lineHeight: AppTheme.lineHeightBody
                                        lineHeightMode: Text.ProportionalHeight
                                        textFormat: Text.PlainText
                                        text: {
                                            const state = app.messageSearch.indexRebuildState
                                            if (state === "locked")
                                                return qsTr("Search index is locked")
                                            if (state === "pending_source")
                                                return qsTr("Waiting for the message store to rebuild the search index")
                                            if (state === "rebuilding")
                                                return qsTr("Rebuilding the search index")
                                            if (state === "failed")
                                                return qsTr("Search index is unavailable")
                                            return qsTr("%n message(s) indexed", "",
                                                        app.messageSearch.indexedMessages)
                                        }
                                        color: AppTheme.stormText
                                        font.pixelSize: AppTheme.settingsHintSize
                                    }
                                    AppButton {
                                        objectName: "clearSearchIndexButton"
                                        text: qsTr("Clear index")
                                        kind: "danger"
                                        enabled: app.messageSearch.indexedMessages > 0
                                        onClicked: clearIndexConfirm.visible = true
                                    }
                                }

                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "backgroundIndexingCheck"
                                    Layout.topMargin: AppTheme.spacing8
                                    Rectangle {
                                        objectName: "checkFocusRing"
                                        anchors.fill: parent
                                        radius: 4
                                        color: "transparent"
                                        border.color: AppTheme.stormText
                                        border.width: 2
                                        visible: parent.visualFocus
                                    }
                                    text: qsTr("Index older messages in the background")
                                    checked: app.settings.backgroundIndexing
                                    onToggled: app.settings.backgroundIndexing = checked
                                }
                                Label {
                                    objectName: "indexAllHelpText"
                                    Layout.fillWidth: true
                                    Layout.topMargin: AppTheme.spacing8
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    textFormat: Text.PlainText
                                    text: qsTr("Index encrypted rooms fetches "
                                        + "older history for every encrypted room "
                                        + "you are in, one room at a time and up "
                                        + "to the same per-room limit as "
                                        + "Index this room, so you can "
                                        + "search it here. It can "
                                        + "take a long time and uses "
                                        + "bandwidth, and like the rest of "
                                        + "the index it stores the decrypted "
                                        + "message text on this device. "
                                        + "Messages that cannot be decrypted "
                                        + "yet are skipped until their keys "
                                        + "arrive — run it again then and "
                                        + "they are added. It pauses during "
                                        + "calls and continues after a "
                                        + "restart. With background indexing "
                                        + "on, it runs by itself shortly "
                                        + "after start-up and walks only "
                                        + "rooms not yet indexed.")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsHintSize
                                }
                                Label {
                                    objectName: "indexAllProgressLabel"
                                    visible: text !== ""
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    textFormat: Text.PlainText
                                    color: AppTheme.stormText
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    text: {
                                        var s = app.messageSearch
                                        var st = s.indexAllState
                                        var lines = []
                                        var underWay = s.indexAllActive
                                            || s.indexAllResumable
                                        if (underWay) {
                                            var where = qsTr("%1 of %2 rooms")
                                                .arg(s.indexAllPosition)
                                                .arg(s.indexAllTotal)
                                            if (s.indexAllActive
                                                    && s.indexAllRoomName !== "")
                                                where += " · " + s.indexAllRoomName
                                            lines.push(where)
                                            lines.push(qsTr("%n message(s) added",
                                                            "", s.indexAllWritten))
                                            if (st === "held")
                                                lines.push(qsTr("Waiting while a "
                                                    + "call is active or a "
                                                    + "timeline is scrolling"))
                                            else if (st === "backoff")
                                                lines.push(qsTr("The server asked "
                                                    + "Lightning to slow down; "
                                                    + "trying again shortly"))
                                            else if (st === "paused")
                                                lines.push(qsTr("Paused"))
                                            else if (st === "stopped")
                                                lines.push(qsTr("Continues once "
                                                    + "this account is connected"))
                                            else if (s.indexAllEtaMs > 0)
                                                lines.push(qsTr("About %n minute(s) left",
                                                    "", Math.max(1, Math.round(
                                                        s.indexAllEtaMs / 60000))))
                                        } else if (st === "done") {
                                            lines.push(s.indexAllTotal > 0
                                                ? qsTr("Finished: each room was "
                                                       + "indexed back to its "
                                                       + "start or to the "
                                                       + "per-room limit")
                                                : qsTr("Nothing new to do: an "
                                                       + "earlier run already "
                                                       + "covered every room"))
                                            if (s.indexAllWritten > 0)
                                                lines.push(qsTr("%n message(s) added",
                                                                "", s.indexAllWritten))
                                        } else if (st === "cancelled") {
                                            lines.push(qsTr("Stopped. Rooms "
                                                + "already indexed stay "
                                                + "indexed."))
                                        }
                                        if (s.indexAllUndecryptable > 0)
                                            lines.push(qsTr("%n message(s) could "
                                                + "not be decrypted yet and "
                                                + "were skipped", "",
                                                s.indexAllUndecryptable))
                                        if (s.indexAllFailedRooms > 0)
                                            lines.push(qsTr("%n room(s) could not "
                                                + "be fetched and will be "
                                                + "tried next time", "",
                                                s.indexAllFailedRooms))
                                        return lines.join("\n")
                                    }
                                }
                                AppProgressBar {
                                    objectName: "indexAllProgressBar"
                                    visible: app.messageSearch.indexAllActive
                                             || app.messageSearch.indexAllResumable
                                    Layout.fillWidth: true
                                    value: app.messageSearch.indexAllTotal > 0
                                           ? app.messageSearch.indexAllPosition
                                             / app.messageSearch.indexAllTotal
                                           : 0
                                }
                                RowLayout {
                                    Layout.fillWidth: true
                                    spacing: AppTheme.spacing12
                                    AppButton {
                                        objectName: "indexAllRoomsButton"
                                        text: app.messageSearch.indexAllActive
                                              ? qsTr("Pause")
                                              : app.messageSearch.indexAllResumable
                                                ? qsTr("Resume")
                                                : qsTr("Index encrypted rooms")
                                        kind: app.messageSearch.indexAllActive
                                              ? "secondary" : "primary"
                                        onClicked: {
                                            if (app.messageSearch.indexAllActive)
                                                app.messageSearch.pauseIndexAll()
                                            else
                                                app.messageSearch.indexAllRooms()
                                        }
                                    }
                                    AppButton {
                                        objectName: "indexAllCancelButton"
                                        text: qsTr("Stop")
                                        kind: "ghost"
                                        visible: app.messageSearch.indexAllActive
                                                 || app.messageSearch.indexAllResumable
                                        onClicked: app.messageSearch.cancelIndexAll()
                                    }
                                    Item { Layout.fillWidth: true }
                                }
                            }
                        }
                        MediaPreviewSettings {
                            objectName: "mediaPreviewSettingsSection"
                            Layout.fillWidth: true
                        }
                        Label {
                            text: qsTr("Link previews & media")
                            color: AppTheme.settingsHeading
                            font.pixelSize: AppTheme.textTitle
                            font.weight: AppTheme.weightStrong
                            Layout.topMargin: AppTheme.spacing8
                        }
                        SettingsCard {
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8

                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    id: autoPreviewCheck
                                    objectName: "autoPreviewCheck"
                                    text: qsTr("Automatically load previews in unencrypted rooms")
                                    checked: app.settings.autoLoadLinkPreviews
                                    onToggled: app.settings.autoLoadLinkPreviews = checked
                                }
                                SettingsHint {
                                    objectName: "autoPreviewHint"
                                    text: qsTr("If your homeserver cannot build the preview, "
                                               + "Lightning fetches the link itself and the "
                                               + "site sees your IP address.")
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "encryptedPreviewCheck"
                                    text: qsTr("Load previews in encrypted rooms")
                                    checked: app.settings.loadPreviewsInEncryptedRooms
                                    onToggled: app.settings.loadPreviewsInEncryptedRooms = checked
                                }
                                SettingsHint {
                                    objectName: "encryptedPreviewHint"
                                    text: qsTr("Asking for a preview tells your homeserver which "
                                               + "link was in an encrypted message.")
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "inlineLinkMediaCheck"
                                    text: qsTr("Show images and videos from links inline")
                                    checked: app.settings.showLinkMediaInline
                                    onToggled: app.settings.showLinkMediaInline = checked
                                }
                                Label {
                                    Layout.fillWidth: true
                                    Layout.leftMargin: AppTheme.spacing4
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("A picture opens in Lightning's viewer and a video plays here. "
                                               + "A video, or a picture too large to preview, is downloaded "
                                               + "from the link's site only when you press Play or open it.")
                                }
                                RowLayout {
                                    Layout.fillWidth: true
                                    Layout.leftMargin: AppTheme.spacing4
                                    spacing: AppTheme.spacing8
                                    Rectangle {
                                        Layout.fillHeight: true
                                        implicitWidth: 2
                                        radius: 1
                                        color: AppTheme.stormDangerBorder
                                    }
                                    Label {
                                        Layout.fillWidth: true
                                        wrapMode: Text.WordWrap
                                        lineHeight: AppTheme.lineHeightBody
                                        lineHeightMode: Text.ProportionalHeight
                                        color: AppTheme.stormTextSecondary
                                        font.pixelSize: AppTheme.settingsHintSize
                                        text: qsTr("Your homeserver loads the preview, so the "
                                                   + "linked site sees your server rather than "
                                                   + "you. If your server cannot — many have "
                                                   + "previews turned off — Lightning loads it "
                                                   + "directly instead, which may reveal your IP "
                                                   + "address and request timing to a site the "
                                                   + "sender chose. Asking your homeserver also "
                                                   + "tells it which link was previewed, which in "
                                                   + "an encrypted room it would not otherwise "
                                                   + "know. No JavaScript is executed. Both "
                                                   + "switches are off by default; leave them off "
                                                   + "and use the “Show” button on each message's "
                                                   + "link card to decide one at a time.")
                                    }
                                }

                                Rectangle {
                                    Layout.fillWidth: true
                                    implicitHeight: 1
                                    color: AppTheme.stormBorder
                                }

                                Label {
                                    text: qsTr("Media")
                                    color: AppTheme.stormText
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    font.weight: AppTheme.weightStrong
                                    Layout.topMargin: AppTheme.spacing4
                                }

                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "videoPrefetchCheck"
                                    text: qsTr("Preload videos and audio")
                                    checked: app.settings.videoPrefetchEnabled
                                    onToggled: app.settings.videoPrefetchEnabled = checked
                                    Accessible.name: qsTr("Preload videos and audio")
                                }
                                Label {
                                    Layout.fillWidth: true
                                    Layout.leftMargin: AppTheme.spacing4
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Downloads videos up to the size below, and audio "
                                               + "and voice messages, before you press Play, so "
                                               + "playback starts at once. This uses data and disk "
                                               + "space even for media you never play. When off, "
                                               + "nothing is downloaded until you press Play.")
                                }
                                ColumnLayout {
                                    objectName: "videoPrefetchLimitRow"
                                    Layout.fillWidth: true
                                    spacing: AppTheme.spacing4
                                    visible: app.settings.videoPrefetchEnabled
                                    Label {
                                        objectName: "videoPrefetchLimitLabel"
                                        text: qsTr("Up to %1 MB").arg(app.settings.videoPrefetchMaxMb)
                                        color: AppTheme.stormTextSecondary
                                        font.pixelSize: AppTheme.settingsOptionSize
                                    }
                                    RowLayout {
                                        Layout.fillWidth: true
                                        spacing: AppTheme.spacing8
                                        SettingsSlider {
                                            objectName: "videoPrefetchSlider"
                                            Layout.fillWidth: true
                                            from: app.settings.videoPrefetchMinMb
                                            to: app.settings.videoPrefetchLimitMb
                                            stepSize: 1
                                            value: app.settings.videoPrefetchMaxMb
                                            onMoved: app.settings.videoPrefetchMaxMb = Math.round(value)
                                            Accessible.name: qsTr("Largest video to preload, in megabytes")
                                        }
                                        AppTextField {
                                            id: videoPrefetchField
                                            storm: true
                                            objectName: "videoPrefetchField"
                                            implicitWidth: 72
                                            horizontalAlignment: TextInput.AlignRight
                                            inputMethodHints: Qt.ImhDigitsOnly
                                            validator: RegularExpressionValidator { regularExpression: /[0-9]{0,4}/ }
                                            text: String(app.settings.videoPrefetchMaxMb)
                                            Accessible.name: qsTr("Largest video to preload, in megabytes")
                                            onEditingFinished: {
                                                var n = parseInt(text, 10)
                                                if (!isNaN(n))
                                                    app.settings.videoPrefetchMaxMb = n
                                                videoPrefetchField.syncFromSettings()
                                            }
                                            function syncFromSettings() {
                                                text = String(app.settings.videoPrefetchMaxMb)
                                            }
                                            Connections {
                                                target: app.settings
                                                function onVideoPrefetchMaxMbChanged() {
                                                    videoPrefetchField.syncFromSettings()
                                                }
                                            }
                                        }
                                        Label {
                                            text: qsTr("MB")
                                            color: AppTheme.stormTextSecondary
                                            font.pixelSize: AppTheme.settingsOptionSize
                                        }
                                    }
                                }

                                LowBandwidthProfileCard {
                                    objectName: "lowBandwidthProfileSection"
                                    Layout.topMargin: AppTheme.spacing4
                                }

                                Label {
                                    font.pixelSize: AppTheme.textBody
                                    objectName: "spoilerBlurLabel"
                                    text: qsTr("Spoiler blur")
                                    color: AppTheme.stormTextSecondary
                                }
                                SettingsSlider {
                                    objectName: "spoilerBlurSlider"
                                    Layout.fillWidth: true
                                    from: 0
                                    to: 100
                                    stepSize: 5
                                    value: app.settings.spoilerBlurStrength
                                    onMoved: app.settings.spoilerBlurStrength = Math.round(value)
                                    Accessible.name: qsTr("Spoiler blur strength")
                                }

                                Label {
                                    font.pixelSize: AppTheme.textBody
                                    text: qsTr("Photo details when sending"); color: AppTheme.stormTextSecondary }
                                PhotoMetadataSetting { Layout.fillWidth: true }

                                Label {
                                    font.pixelSize: AppTheme.textBody
                                    text: qsTr("GIF safe search"); color: AppTheme.stormTextSecondary }
                                AppComboBox {
                                    storm: true
                                    id: gifRatingCombo
                                    objectName: "gifRatingCombo"
                                    Layout.fillWidth: true
                                    textRole: "label"; valueRole: "value"
                                    Accessible.name: qsTr("GIF safe search rating")
                                    model: [
                                        { label: qsTr("G — strict"),  value: 0 },
                                        { label: qsTr("PG"),          value: 1 },
                                        { label: qsTr("PG-13"),       value: 2 },
                                        { label: qsTr("R — all"),     value: 3 },
                                    ]
                                    function syncFromSettings() {
                                        syncToValue(app.settings.gifSafeSearch)
                                    }
                                    Component.onCompleted: syncFromSettings()
                                    Connections {
                                        target: app.settings
                                        function onGifSafeSearchChanged() {
                                            gifRatingCombo.syncFromSettings()
                                        }
                                    }
                                    onActivated: app.settings.gifSafeSearch = currentValue
                                }

                                Label {
                                    font.pixelSize: AppTheme.textBody
                                    text: qsTr("Preferred GIF provider"); color: AppTheme.stormTextSecondary }
                                AppComboBox {
                                    storm: true
                                    id: gifProviderCombo
                                    objectName: "gifProviderCombo"
                                    Layout.fillWidth: true
                                    textRole: "label"; valueRole: "value"
                                    Accessible.name: qsTr("Preferred GIF provider")
                                    model: [
                                        { label: "GIPHY", value: "giphy" },
                                        { label: "KLIPY", value: "klipy" },
                                    ]
                                    function syncFromSettings() {
                                        syncToValue(app.settings.gifPreferredProvider)
                                    }
                                    Component.onCompleted: syncFromSettings()
                                    Connections {
                                        target: app.settings
                                        function onGifPreferredProviderChanged() {
                                            gifProviderCombo.syncFromSettings()
                                        }
                                    }
                                    onActivated: app.settings.gifPreferredProvider = currentValue
                                }
                                SettingsHint {
                                    objectName: "gifProviderHint"
                                    text: qsTr("Only the words you search for go to the provider. "
                                               + "Your Matrix ID, rooms and messages never do.")
                                }
                                Label {
                                    Layout.fillWidth: true
                                    Layout.leftMargin: AppTheme.spacing4
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("GIPHY: %1 · KLIPY: %2")
                                        .arg(app.gif.providerConfigured("giphy")
                                             ? qsTr("configured") : qsTr("no API key"))
                                        .arg(app.gif.providerConfigured("klipy")
                                             ? qsTr("configured") : qsTr("no API key"))
                                }

                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    text: qsTr("Store recently used GIFs")
                                    checked: app.settings.storeRecentGifs
                                    onToggled: app.settings.storeRecentGifs = checked
                                    Accessible.name: qsTr("Store recently used GIFs")
                                }
                                Label {
                                    Layout.fillWidth: true
                                    Layout.leftMargin: AppTheme.spacing4
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("GIF searches are sent directly to the "
                                               + "selected provider. Saved and recent "
                                               + "GIFs are stored locally on this device "
                                               + "and are not synchronized; search terms "
                                               + "are not saved.")
                                }

                                RowLayout {
                                    Layout.fillWidth: true
                                    spacing: AppTheme.spacing8
                                    AppButton {
                                        storm: true
                                        kind: "danger"
                                        text: qsTr("Clear recent GIFs")
                                        enabled: app.gif.recent.count > 0
                                        onClicked: gifClearConfirm.open("recent")
                                    }
                                    AppButton {
                                        storm: true
                                        kind: "danger"
                                        text: qsTr("Clear saved provider GIFs")
                                        enabled: app.gif.favorites.count > 0
                                        onClicked: gifClearConfirm.open("favorites")
                                    }
                                }

                                Rectangle {
                                    Layout.fillWidth: true
                                    implicitHeight: 1
                                    color: AppTheme.stormBorder
                                }

                                Label {
                                    text: qsTr("Images saved from chats")
                                    color: AppTheme.stormText
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    font.weight: AppTheme.weightStrong
                                    Layout.topMargin: AppTheme.spacing4
                                }
                                Label {
                                    objectName: "starredGifsSummaryLabel"
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("%1 image(s), %2 — kept on this "
                                               + "device only and removed "
                                               + "when you sign out of this "
                                               + "account.")
                                        .arg(app.gif.starredStore.count)
                                        .arg(root.formatBytes(
                                            app.gif.starredStore.totalBytes))
                                }
                                AppButton {
                                    objectName: "clearStarredGifsButton"
                                    storm: true
                                    kind: "danger"
                                    text: qsTr("Clear all images saved from chats")
                                    enabled: app.gif.starredStore.count > 0
                                    onClicked: starredGifsClearConfirm.open()
                                }

                                Label {
                                    text: qsTr("Hidden images")
                                    color: AppTheme.stormText
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    font.weight: AppTheme.weightStrong
                                    Layout.topMargin: AppTheme.spacing4
                                }
                                Label {
                                    objectName: "hiddenMediaSummaryLabel"
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: app.mediaVisibility.hiddenCount === 0
                                        ? qsTr("You have not hidden any images. Hiding one affects only what you see, and nothing is sent.")
                                        : (app.mediaVisibility.hiddenCount === 1
                                           ? qsTr("1 image is hidden on this device for this account.")
                                           : qsTr("%1 images are hidden on this device for this account.")
                                             .arg(app.mediaVisibility.hiddenCount))
                                }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("You can hide up to %1 images. Show an image to free a slot.")
                                        .arg(app.mediaVisibility.capacity)
                                }
                                ListView {
                                    id: hiddenMediaList
                                    objectName: "hiddenMediaList"
                                    visible: app.mediaVisibility.hiddenCount > 0
                                    Layout.fillWidth: true
                                    Layout.preferredHeight:
                                        Math.min(contentHeight,
                                                 AppTheme.scaled(180))
                                    clip: true
                                    spacing: AppTheme.spacingXS
                                    ScrollBar.vertical:
                                        AppScrollBar { policy: ScrollBar.AsNeeded }
                                    SmoothWheelArea {}
                                    model: app.mediaVisibility.hiddenKeys
                                    delegate: RowLayout {
                                        required property string modelData
                                        width: hiddenMediaList.width
                                        spacing: AppTheme.spacingXS
                                        Label {
                                            Layout.fillWidth: true
                                            text: modelData
                                            textFormat: Text.PlainText
                                            elide: Label.ElideMiddle
                                            color: AppTheme.stormTextSecondary
                                            font.pixelSize:
                                                AppTheme.settingsHintSize
                                        }
                                        AppButton {
                                            storm: true
                                            text: qsTr("Show")
                                            Accessible.name:
                                                qsTr("Show this hidden image")
                                            onClicked:
                                                app.mediaVisibility.show(
                                                    modelData)
                                        }
                                    }
                                }
                                AppButton {
                                    objectName: "showAllHiddenMediaButton"
                                    storm: true
                                    text: qsTr("Show all hidden images")
                                    enabled: app.mediaVisibility.hiddenCount > 0
                                    onClicked: app.mediaVisibility.clear()
                                }

                                Label {
                                    text: qsTr("Media kept on this device")
                                    color: AppTheme.stormText
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    font.weight: AppTheme.weightStrong
                                    Layout.topMargin: AppTheme.spacing4
                                }
                                SettingsCheckBox {
                                    objectName: "keepMediaOnDeviceCheck"
                                    palette.windowText: AppTheme.stormText
                                    text: qsTr("Keep downloaded media on this device")
                                    checked: app.settings.keepMediaOnDevice
                                    onToggled:
                                        app.settings.keepMediaOnDevice = checked
                                }
                                Label {
                                    objectName: "keepMediaOnDeviceState"
                                    readonly property string keepState:
                                        app.mediaKeepState
                                    visible: app.settings.keepMediaOnDevice
                                             && text !== ""
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    font.pixelSize: AppTheme.settingsHintSize
                                    color: keepState.indexOf("notKept") === 0
                                           ? AppTheme.stormDanger
                                           : AppTheme.stormTextSecondary
                                    text: {
                                        switch (keepState) {
                                        case "kept":
                                            return qsTr("Kept on this device, "
                                                        + "including media from "
                                                        + "encrypted rooms.")
                                        case "keptExceptEncrypted":
                                            return qsTr("Kept, except media from "
                                                        + "encrypted rooms: no "
                                                        + "secure system keyring "
                                                        + "holds the key.")
                                        case "keptExceptEncryptedPendingUpload":
                                            return qsTr("Kept this session, "
                                                        + "except media from "
                                                        + "encrypted rooms, while "
                                                        + "an attachment from an "
                                                        + "earlier session "
                                                        + "finishes uploading.")
                                        case "notKeptNewSignIn":
                                            return qsTr("Not kept this session: "
                                                        + "this account was just "
                                                        + "signed in. Media is kept "
                                                        + "from the next start.")
                                        case "notKeptKeyring":
                                            return qsTr("Not kept this session: "
                                                        + "the system keyring is "
                                                        + "locked or unavailable, "
                                                        + "or its key could not "
                                                        + "be read.")
                                        case "notKeptStore":
                                            return qsTr("Not kept this session: "
                                                        + "the media store on this "
                                                        + "device could not be "
                                                        + "opened.")
                                        }
                                        return ""
                                    }
                                }
                                Label {
                                    objectName: "keepMediaOnDeviceNote"
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Pictures, videos and files you "
                                               + "open are kept in this account's "
                                               + "folder, so they open again "
                                               + "without downloading: up to about "
                                               + "2 GB, for 60 days after you "
                                               + "last open them, and removed when "
                                               + "you sign out. They are kept "
                                               + "encrypted, and the key is kept "
                                               + "in your system keyring. Media you "
                                               + "open in encrypted rooms is kept "
                                               + "only then; on macOS, in a "
                                               + "portable install and on a "
                                               + "desktop with no system keyring "
                                               + "the key is kept on this disk "
                                               + "instead, and media you open in "
                                               + "encrypted rooms is not kept. "
                                               + "While the keyring is locked, "
                                               + "and in an account's first "
                                               + "session, nothing is kept. Files "
                                               + "over 100 MB from unencrypted "
                                               + "rooms are kept unencrypted; "
                                               + "files over 100 MB from "
                                               + "encrypted rooms are downloaded "
                                               + "again each session. "
                                               + "Attachments you "
                                               + "send, from any room, are kept "
                                               + "the same way until they are "
                                               + "uploaded and then for up to 60 "
                                               + "days, whatever this setting "
                                               + "says. Turning it off stops "
                                               + "keeping media you open; Clear "
                                               + "removes what is already kept.")
                                }
                                Label {
                                    objectName: "clearStoredMediaNote"
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Clearing removes media you have "
                                               + "downloaded, so it downloads "
                                               + "again when you open it. "
                                               + "Attachments that have not "
                                               + "been uploaded yet are kept.")
                                }
                                AppButton {
                                    objectName: "clearStoredMediaButton"
                                    storm: true
                                    kind: "danger"
                                    text: qsTr("Clear kept media")
                                    enabled: !root.storedMediaClearing
                                    onClicked: {
                                        root.storedMediaStatus = ""
                                        root.storedMediaClearAccount =
                                            app.accounts.activeUserId
                                        root.storedMediaClearSession =
                                            app.sessionDeviceId
                                        root.storedMediaClearOp =
                                            app.clearStoredMedia()
                                        root.storedMediaClearing =
                                            root.storedMediaClearOp !== 0
                                        if (!root.storedMediaClearing)
                                            root.storedMediaStatus = qsTr(
                                                "Nothing was cleared: no account "
                                                + "is signed in.")
                                    }
                                }
                                Label {
                                    objectName: "storedMediaStatusLabel"
                                    visible: root.storedMediaStatus !== ""
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: root.storedMediaStatus
                                }
                                Label {
                                    objectName: "clearStoredMediaPendingNote"
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Protected pending data: "
                                               + "attachments that have not been "
                                               + "uploaded yet are kept. This "
                                               + "screen cannot show how much "
                                               + "space they use.")
                                }
                                Connections {
                                    target: app
                                    function onStoredMediaCleared(opId, ok, files, bytes, outcome) {
                                        if (opId !== root.storedMediaClearOp)
                                            return
                                        if (root.storedMediaClearAccount
                                                !== app.accounts.activeUserId
                                                || root.storedMediaClearSession
                                                !== app.sessionDeviceId) {
                                            root.abandonStoredMediaClear()
                                            return
                                        }
                                        root.storedMediaClearOp = 0
                                        root.storedMediaClearAccount = ""
                                        root.storedMediaClearSession = ""
                                        root.storedMediaClearing = false
                                        if (!ok || outcome === "clean_failed"
                                                || outcome === "policy_restore_failed")
                                            root.storedMediaStatus = qsTr(
                                                "Some kept media could not be "
                                                + "removed. Try again. "
                                                + "Attachments that have not been "
                                                + "uploaded were kept.")
                                        else if (outcome === "nothing_to_clean")
                                            root.storedMediaStatus = qsTr(
                                                "No kept media needed removing. "
                                                + "Attachments that have not been "
                                                + "uploaded were kept.")
                                        else if (outcome === "cleaned" && files > 0)
                                            root.storedMediaStatus = qsTr(
                                                "Kept media removed, including "
                                                + "%1 of large files. "
                                                + "Attachments that have not been "
                                                + "uploaded were kept.")
                                                .arg(root.formatBytes(bytes))
                                        else if (outcome === "cleaned")
                                            root.storedMediaStatus = qsTr(
                                                "Kept media removed. It downloads "
                                                + "again when you open it. "
                                                + "Attachments that have not been "
                                                + "uploaded were kept.")
                                        else
                                            root.storedMediaStatus = qsTr(
                                                "Cleaning finished. This build "
                                                + "cannot verify how much media "
                                                + "was removed. Attachments that "
                                                + "have not been uploaded were "
                                                + "kept.")
                                    }
                                    function onSecurityStateChanged() {
                                        if (root.storedMediaClearOp !== 0
                                                && root.storedMediaClearSession
                                                !== app.sessionDeviceId)
                                            root.abandonStoredMediaClear()
                                    }
                                }
                                Connections {
                                    target: app.accounts
                                    function onActiveUserIdChanged() {
                                        if (root.storedMediaClearOp !== 0
                                                && root.storedMediaClearAccount
                                                !== app.accounts.activeUserId)
                                            root.abandonStoredMediaClear()
                                    }
                                }

                                Label {
                                    text: qsTr("Downloads")
                                    color: AppTheme.stormText
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    font.weight: AppTheme.weightStrong
                                    Layout.topMargin: AppTheme.spacing8
                                }
                                RowLayout {
                                    Layout.fillWidth: true
                                    spacing: AppTheme.spacing8
                                    Label {
                                        objectName: "downloadFolderLabel"
                                        Layout.fillWidth: true
                                        Layout.minimumWidth: 0
                                        textFormat: Text.PlainText
                                        elide: Text.ElideMiddle
                                        color: AppTheme.stormTextSecondary
                                        font.pixelSize: AppTheme.settingsHintSize
                                        text: app.downloads
                                            ? qsTr("Save files to %1")
                                              .arg(app.downloads.folderDisplay)
                                            : ""
                                    }
                                    AppButton {
                                        objectName: "downloadFolderChangeButton"
                                        storm: true
                                        size: "sm"
                                        text: qsTr("Change…")
                                        enabled: !!app.downloads
                                                 && !app.downloads.sandboxRequiresAsking
                                        onClicked: app.downloads.chooseFolder()
                                    }
                                    AppButton {
                                        objectName: "downloadFolderResetButton"
                                        storm: true
                                        size: "sm"
                                        kind: "ghost"
                                        visible: !!app.downloads && app.downloads.customFolder
                                        text: qsTr("Use the Downloads folder")
                                        onClicked: app.downloads.resetFolder()
                                    }
                                }
                                SettingsCheckBox {
                                    objectName: "alwaysAskWhereToSaveCheck"
                                    palette.windowText: AppTheme.stormText
                                    text: qsTr("Always ask where to save files")
                                    checked: !!app.downloads && app.downloads.asksWhereToSave
                                    enabled: !!app.downloads
                                             && !app.downloads.sandboxRequiresAsking
                                    onToggled:
                                        app.settings.alwaysAskWhereToSave = checked
                                }
                                Label {
                                    objectName: "alwaysAskWhereToSaveNote"
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    textFormat: Text.PlainText
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: !!app.downloads && app.downloads.sandboxRequiresAsking
                                        ? qsTr("This copy of Lightning runs in "
                                               + "a sandbox that cannot write to "
                                               + "your Downloads folder, so it "
                                               + "asks where to save each file.")
                                        : qsTr("Download saves a file here "
                                               + "without asking and never "
                                               + "replaces one that is already "
                                               + "there: a second copy is saved "
                                               + "as \"name (1)\". Save as… "
                                               + "always asks. Lightning never "
                                               + "opens a downloaded file by "
                                               + "itself.")
                                }
                            }
                        }
                        }
                    }

                    Label {
                        objectName: "notificationsHeading"
                        visible: root.section === "notifications"
                        text: qsTr("Notifications")
                        color: AppTheme.settingsHeading
                        font.pixelSize: AppTheme.textTitle
                        font.weight: AppTheme.weightStrong
                    }
                    Loader {
                        Layout.fillWidth: true
                        Layout.topMargin: -AppTheme.spacing4
                        active: root.sectionLive("notifications")
                        asynchronous: root.section !== "notifications"
                        visible: root.section === "notifications"
                        sourceComponent: ColumnLayout {
                        Layout.fillWidth: true
                        spacing: AppTheme.spacing12
                        SettingsCard {
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "notificationsEnabledCheck"
                                    text: qsTr("Desktop notifications")
                                    checked: app.settings.notificationsEnabled
                                    onToggled: app.settings.notificationsEnabled = checked
                                }
                                Label {
                                    text: qsTr("Notification preview")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    font.weight: AppTheme.weightStrong
                                }
                                AppComboBox {
                                    storm: true
                                    objectName: "notificationPreviewCombo"
                                    Layout.fillWidth: true
                                    enabled: app.settings.notificationsEnabled
                                    model: [
                                        qsTr("Sender and message"),
                                        qsTr("Sender only"),
                                        qsTr("Private")
                                    ]
                                    currentIndex: app.settings.notificationPreview
                                    onActivated: (index) =>
                                        app.settings.notificationPreview = index
                                }
                                Label {
                                    objectName: "notificationPreviewHelp"
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Sender and message is the default: "
                                               + "a notification carries the message "
                                               + "text. Sender only shows who wrote "
                                               + "and never what they wrote, and "
                                               + "Private withholds the sender and "
                                               + "the room as well. "
                                               + "Encrypted messages that cannot be "
                                               + "decrypted always show a generic "
                                               + "notification. Notifications are "
                                               + "suppressed while the room is open, "
                                               + "focused, and at the latest message.")
                                }
                                // A separate level for encrypted rooms: a
                                // notification body is written to the desktop
                                // daemon and its log in plaintext, outside the
                                // room's encryption.
                                Label {
                                    text: qsTr("In encrypted rooms")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    font.weight: AppTheme.weightStrong
                                }
                                AppComboBox {
                                    storm: true
                                    objectName: "notificationPreviewEncryptedCombo"
                                    Layout.fillWidth: true
                                    enabled: app.settings.notificationsEnabled
                                    model: [
                                        qsTr("Sender and message"),
                                        qsTr("Sender only"),
                                        qsTr("Private"),
                                        qsTr("Same as other rooms")
                                    ]
                                    currentIndex:
                                        app.settings.notificationPreviewEncrypted
                                    onActivated: (index) =>
                                        app.settings.notificationPreviewEncrypted = index
                                }
                                Label {
                                    text: qsTr("Notification sound")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    font.weight: AppTheme.weightStrong
                                }
                                AppComboBox {
                                    storm: true
                                    objectName: "notificationSoundCombo"
                                    Layout.fillWidth: true
                                    enabled: app.settings.notificationsEnabled
                                    model: [
                                        qsTr("Off"),
                                        qsTr("Mentions and direct messages"),
                                        qsTr("All notifications")
                                    ]
                                    currentIndex: app.settings.notificationSound
                                    onActivated: (index) =>
                                        app.settings.notificationSound = index
                                }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("The sound plays only when a "
                                               + "notification is shown, so muted and "
                                               + "active rooms stay silent. Bursts are "
                                               + "coalesced into a single alert.")
                                }
                                Label {
                                    text: qsTr("Notification sound style")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    font.weight: AppTheme.weightStrong
                                }
                                AppComboBox {
                                    storm: true
                                    objectName: "notificationSoundSourceCombo"
                                    Layout.fillWidth: true
                                    enabled: app.settings.notificationsEnabled
                                        && app.settings.notificationSound !== 0
                                    model: [
                                        qsTr("Lightning"),
                                        qsTr("System default")
                                    ]
                                    currentIndex:
                                        app.settings.notificationSoundSource
                                    onActivated: (index) =>
                                        app.settings.notificationSoundSource = index
                                }
                                RowLayout {
                                    Layout.fillWidth: true
                                    spacing: AppTheme.spacing8
                                    Label {
                                        Layout.fillWidth: true
                                        text: qsTr("Notification volume")
                                        color: AppTheme.stormText
                                        font.pixelSize: AppTheme.settingsOptionSize
                                        font.weight: AppTheme.weightMedium
                                    }
                                    SettingsPercentBox {
                                        objectName: "notificationVolumePercentBox"
                                        slider: notificationSoundVolumeSlider
                                        follows: app.settings.notificationSoundVolume
                                    }
                                    AppButton {
                                        objectName: "notificationSoundPreviewButton"
                                        storm: true
                                        size: "sm"
                                        text: qsTr("Test")
                                        Accessible.name:
                                            qsTr("Play the message sound")
                                        onClicked:
                                            app.callSounds.previewNotification(false)
                                    }
                                    AppButton {
                                        objectName: "notificationMentionPreviewButton"
                                        storm: true
                                        size: "sm"
                                        text: qsTr("Test mention")
                                        Accessible.name:
                                            qsTr("Play the mention sound")
                                        onClicked:
                                            app.callSounds.previewNotification(true)
                                    }
                                }
                                SettingsSlider {
                                    id: notificationSoundVolumeSlider
                                    objectName: "notificationSoundVolumeSlider"
                                    Layout.fillWidth: true
                                    from: 0
                                    to: 100
                                    stepSize: 5
                                    enabled: app.settings.notificationsEnabled
                                        && app.settings.notificationSound !== 0
                                        && app.settings.notificationSoundSource === 0
                                    value: app.settings.notificationSoundVolume
                                    Accessible.name: qsTr("Notification volume")
                                    onMoved: app.settings.notificationSoundVolume =
                                             Math.round(value)
                                }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Lightning plays its own chime, and "
                                               + "mentions get a slightly more urgent "
                                               + "one; the desktop's notification sound "
                                               + "is turned off. It stays quiet during "
                                               + "calls. Choose System default to let the "
                                               + "desktop play its own, where the desktop "
                                               + "can; on macOS it cannot, and Lightning's "
                                               + "chime plays instead.")
                                }
                                SettingsCheckBox {
                                    objectName: "ringForCallsCheck"
                                    palette.windowText: AppTheme.stormText
                                    text: qsTr("Ring for incoming voice calls")
                                    enabled: app.settings.notificationsEnabled
                                    checked: app.settings.ringForCalls
                                    onToggled:
                                        app.settings.ringForCalls = checked
                                    Accessible.description:
                                        qsTr("Repeat the call sound while an "
                                             + "incoming voice call is "
                                             + "ringing. This is independent of "
                                             + "Notification sound: the ring "
                                             + "follows this setting alone. "
                                             + "Turning it off still shows "
                                             + "the call — it only silences "
                                             + "the ring.")
                                    SettingsNeedsBadge { needs: qsTr("Desktop notifications") }
                                }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: (app.serverRoomNotificationModes
                                           ? qsTr("Per-room notification modes (set "
                                                  + "from Room information) are saved "
                                                  + "to your account's notification "
                                                  + "settings (server push rules). ")
                                           : qsTr("Per-room notification modes (set "
                                                  + "from Room information) apply to "
                                                  + "this device only — they are not "
                                                  + "server push rules. "))
                                          + qsTr("Lightning does not register for "
                                                 + "push, so its notifications arrive "
                                                 + "only while it is running, in the "
                                                 + "window or the tray.")
                                }
                            }
                        }
                        Label {
                            text: qsTr("Muted people")
                            color: AppTheme.settingsHeading
                            font.pixelSize: AppTheme.textTitle
                            font.weight: AppTheme.weightStrong
                            Layout.topMargin: AppTheme.spacing8
                        }
                        SettingsCard {
                            id: mutedPeopleCard
                            objectName: "mutedPeopleCard"
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8

                                Label {
                                    objectName: "mutedPeopleEmpty"
                                    visible:
                                        app.settings.mutedSenders.length === 0
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    text: qsTr("Nobody is muted. Mute a "
                                               + "person from their profile "
                                               + "card or a member list.")
                                }
                                Repeater {
                                    id: mutedPeopleRows
                                    objectName: "mutedPeopleRows"
                                    model: app.settings.mutedSenders
                                    delegate: RowLayout {
                                        id: mutedRow
                                        required property var modelData
                                        Layout.fillWidth: true
                                        Layout.minimumHeight: 26
                                        spacing: AppTheme.spacing8
                                        ColumnLayout {
                                            Layout.fillWidth: true
                                            spacing: 0
                                            Label {
                                                Layout.fillWidth: true
                                                textFormat: Text.PlainText
                                                color: AppTheme.stormText
                                                font.pixelSize:
                                                    AppTheme.settingsOptionSize
                                                elide: Label.ElideRight
                                                text:
                                                    mutedRow.modelData.name
                                                    && mutedRow.modelData
                                                       .name.length > 0
                                                    ? mutedRow.modelData.name
                                                    : mutedRow.modelData
                                                      .userId
                                            }
                                            Label {
                                                Layout.fillWidth: true
                                                visible:
                                                    (mutedRow.modelData.name
                                                     || "").length > 0
                                                textFormat: Text.PlainText
                                                color: AppTheme.stormTextMuted
                                                font.family: AppTheme.monoFont
                                                font.pixelSize:
                                                    AppTheme.settingsHintSize
                                                elide: Label.ElideRight
                                                text: mutedRow.modelData.userId
                                            }
                                        }
                                        AppButton {
                                            objectName:
                                                "mutedPeopleUnmuteButton"
                                            storm: true
                                            implicitHeight: 26
                                            leftPadding: 10
                                            rightPadding: 10
                                            text: qsTr("Unmute")
                                            Accessible.name:
                                                qsTr("Unmute %1")
                                                    .arg(mutedRow.modelData
                                                         .name
                                                         && mutedRow.modelData
                                                            .name.length > 0
                                                         ? mutedRow.modelData
                                                           .name
                                                         : mutedRow.modelData
                                                           .userId)
                                            onClicked:
                                                app.settings.unmuteSender(
                                                    mutedRow.modelData.userId)
                                        }
                                    }
                                }
                                Label {
                                    visible: app.settings.mutedSenders.length > 0
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("A muted person's messages keep "
                                               + "appearing and keep counting "
                                               + "as unread; they never raise "
                                               + "a desktop notification or "
                                               + "play a sound, in any room "
                                               + "of this account. The list "
                                               + "is saved on this device "
                                               + "only.")
                                }
                            }
                        }
                        SettingsCard {
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8

                                Label {
                                    text: qsTr("Unread dot")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    font.weight: AppTheme.weightStrong
                                }
                                AppComboBox {
                                    storm: true
                                    objectName: "unreadDotModeCombo"
                                    Layout.fillWidth: true
                                    model: [
                                        qsTr("All rooms"),
                                        qsTr("Only rooms with notifications on"),
                                        qsTr("Never")
                                    ]
                                    currentIndex: app.settings.unreadDotMode
                                    onActivated: (index) =>
                                        app.settings.unreadDotMode = index
                                }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Muted rooms never show it. With "
                                               + "notifications on only, a room set to "
                                               + "mentions and keywords, or following "
                                               + "an account default of mentions only, "
                                               + "shows no dot. Mention badges are "
                                               + "always shown.")
                                }
                                Label {
                                    text: qsTr("Mark all rooms read automatically")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    font.weight: AppTheme.weightStrong
                                }
                                RowLayout {
                                    id: autoReadRow
                                    Layout.fillWidth: true
                                    spacing: AppTheme.spacing8
                                    readonly property var presets: [0, 15, 30, 60]
                                    property bool custom: false
                                    readonly property int minutes:
                                        app.settings.autoMarkReadMinutes
                                    readonly property int presetIndex:
                                        presets.indexOf(minutes)
                                    AppComboBox {
                                        storm: true
                                        objectName: "autoMarkReadCombo"
                                        Layout.fillWidth: true
                                        model: [
                                            qsTr("Off"),
                                            qsTr("Every 15 minutes"),
                                            qsTr("Every 30 minutes"),
                                            qsTr("Every hour"),
                                            qsTr("Custom")
                                        ]
                                        currentIndex: autoReadRow.custom
                                                      || autoReadRow.presetIndex < 0
                                                      ? 4 : autoReadRow.presetIndex
                                        onActivated: (index) => {
                                            if (index === 4) {
                                                autoReadRow.custom = true
                                                if (autoReadRow.minutes === 0)
                                                    app.settings.autoMarkReadMinutes = 45
                                                return
                                            }
                                            autoReadRow.custom = false
                                            app.settings.autoMarkReadMinutes =
                                                autoReadRow.presets[index]
                                        }
                                    }
                                    AppTextField {
                                        objectName: "autoMarkReadMinutesField"
                                        storm: true
                                        visible: autoReadRow.custom
                                                 || autoReadRow.presetIndex < 0
                                        Layout.preferredWidth: 96
                                        text: String(autoReadRow.minutes)
                                        placeholderText: qsTr("Minutes")
                                        Accessible.name: qsTr("Minutes between automatic mark-read passes")
                                        inputMethodHints: Qt.ImhDigitsOnly
                                        validator: IntValidator { bottom: 5; top: 1440 }
                                        function commitMinutes() {
                                            if (acceptableInput)
                                                app.settings.autoMarkReadMinutes =
                                                    parseInt(text, 10)
                                            text = Qt.binding(() => String(autoReadRow.minutes))
                                        }
                                        onEditingFinished: commitMinutes()
                                        // A validator suppresses editingFinished for "3".
                                        onActiveFocusChanged: if (!activeFocus) commitMinutes()
                                    }
                                }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Sends read receipts for every unread "
                                               + "room except the one you have open, "
                                               + "as Mark all as read does, following "
                                               + "your read receipt privacy. Custom "
                                               + "takes 5 to 1440 minutes.")
                                }
                            }
                        }
                        NotificationRulesSettings {
                            Layout.fillWidth: true
                        }
                        }
                    }

                    Label {
                        objectName: "soundHeading"
                        visible: root.section === "sound"
                        text: qsTr("Sound & video")
                        color: AppTheme.settingsHeading
                        font.pixelSize: AppTheme.textTitle
                        font.weight: AppTheme.weightStrong
                    }
                    Loader {
                        Layout.fillWidth: true
                        Layout.topMargin: -AppTheme.spacing4
                        active: root.sectionLive("sound")
                        asynchronous: root.section !== "sound"
                        visible: root.section === "sound"
                        sourceComponent: ColumnLayout {
                        NoiseSuppressionSelector {
                            id: noiseTitles
                            objectName: "noiseSuppressionTitleSource"
                            visible: false
                        }
                        Layout.fillWidth: true
                        spacing: AppTheme.spacing12
                        SettingsCard {
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8

                                CallDeviceSettings {
                                    objectName: "callDeviceSettings"
                                    Layout.fillWidth: true
                                    activated: visible
                                }
                            }
                        }
                        SettingsCard {
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8

                                CallQualitySettings {
                                    objectName: "callQualitySettings"
                                    Layout.fillWidth: true
                                }
                            }
                        }

                        SettingsCard {
                            objectName: "soundNoiseSuppressionRow"
                            RowLayout {
                                width: parent.width
                                spacing: AppTheme.spacing12
                                Icon {
                                    name: "science"
                                    size: 18
                                    color: AppTheme.stormTextSecondary
                                    Layout.alignment: Qt.AlignVCenter
                                }
                                ColumnLayout {
                                    Layout.fillWidth: true
                                    spacing: 2
                                    Label {
                                        Layout.fillWidth: true
                                        text: qsTr("Microphone noise suppression")
                                        color: AppTheme.stormText
                                        font.pixelSize: AppTheme.settingsOptionSize
                                        font.weight: AppTheme.weightStrong
                                        elide: Text.ElideRight
                                    }
                                    Label {
                                        objectName: "soundNoiseSuppressionValue"
                                        Layout.fillWidth: true
                                        text: qsTr("%1 · an experiment, set in Labs or "
                                                   + "from the call's microphone menu")
                                              .arg(noiseTitles.titleFor(
                                                  app.settings.noiseSuppressionMode))
                                        textFormat: Text.PlainText
                                        color: AppTheme.stormTextMuted
                                        font.pixelSize: AppTheme.settingsHintSize
                                        elide: Text.ElideRight
                                    }
                                }
                                AppButton {
                                    objectName: "soundNoiseSuppressionOpenLabs"
                                    storm: true
                                    size: "sm"
                                    text: qsTr("Change…")
                                    Accessible.name: qsTr("Change noise suppression in Labs")
                                    onClicked: root.revealSearchResult(
                                        { section: "labs", anchor: "noiseSuppressionCard" })
                                }
                            }
                        }

                        Label {
                            text: qsTr("Media playback")
                            color: AppTheme.stormText
                            font.pixelSize: AppTheme.settingsOptionSize
                            font.weight: AppTheme.weightBold
                        }
                        SettingsCard {
                            ColumnLayout {
                                width: parent.width
                                spacing: 4

                                RowLayout {
                                    Layout.fillWidth: true
                                    spacing: AppTheme.spacing8

                                    Icon {
                                        name: mediaVolumeSettingSlider.value <= 0
                                              ? "volume_off" : "volume_up"
                                        size: 18
                                        color: AppTheme.stormTextSecondary
                                    }
                                    Label {
                                        Layout.fillWidth: true
                                        text: qsTr("Media playback volume")
                                        color: AppTheme.stormText
                                        font.pixelSize: AppTheme.settingsOptionSize
                                        font.weight: AppTheme.weightMedium
                                    }
                                    SettingsPercentBox {
                                        objectName: "mediaVolumeSettingReadout"
                                        slider: mediaVolumeSettingSlider
                                        follows: app.settings.mediaVolume
                                        valueScale: 100
                                    }
                                }
                                SettingsSlider {
                                    id: mediaVolumeSettingSlider
                                    objectName: "mediaVolumeSettingSlider"
                                    Layout.fillWidth: true
                                    from: 0
                                    to: 1
                                    stepSize: 0.05
                                    value: app.settings.mediaVolume
                                    Accessible.name: qsTr("Media playback volume")
                                    // onMoved, not onValueChanged, which would
                                    // also fire for values coming from the
                                    // store and write them back.
                                    onMoved: app.settings.mediaVolume = value
                                }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("The level voice messages, audio files and videos start at. Changing the volume on a player remembers it here too.")
                                }
                                SettingsCheckBox {
                                    objectName: "voicePlayerDockedCheck"
                                    palette.windowText: AppTheme.stormText
                                    text: qsTr("Show the audio player as a strip under the header")
                                    checked: app.settings.voicePlayerDocked
                                    onToggled: app.settings.voicePlayerDocked = checked
                                    Accessible.description: qsTr("When off, the player for voice messages and audio files floats over the window, and you can move and resize it.")
                                }
                                SettingsCheckBox {
                                    objectName: "pauseOnDeviceLossCheck"
                                    palette.windowText: AppTheme.stormText
                                    text: qsTr("Pause playback when the audio output disconnects")
                                    checked: app.settings.pauseOnDeviceLoss
                                    onToggled:
                                        app.settings.pauseOnDeviceLoss = checked
                                    Accessible.description: qsTr("When headphones or another output goes away, playing pauses instead of moving to a new output. Turn this off to keep following output changes.")
                                }
                                SettingsCheckBox {
                                    objectName: "voiceSkipSilenceCheck"
                                    palette.windowText: AppTheme.stormText
                                    text: qsTr("Skip long silences in voice messages")
                                    checked: app.settings.voiceSkipSilence
                                    onToggled:
                                        app.settings.voiceSkipSilence = checked
                                    Accessible.description: qsTr("Plays on past quiet pauses of a second or more. The time and seeking still follow the original recording.")
                                }
                                SettingsCheckBox {
                                    objectName: "voiceLevelVolumeCheck"
                                    palette.windowText: AppTheme.stormText
                                    text: qsTr("Level the volume of voice messages")
                                    checked: app.settings.voiceLevelVolume
                                    onToggled:
                                        app.settings.voiceLevelVolume = checked
                                    Accessible.description: qsTr("Raises quiet voice messages and lowers loud ones by analysing each file on this device. Applies to voice messages only.")
                                }
                                Label {
                                    text: qsTr("Album art")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                }
                                AppComboBox {
                                    storm: true
                                    id: albumArtStyleCombo
                                    objectName: "albumArtStyleCombo"
                                    Layout.fillWidth: true
                                    textRole: "label"; valueRole: "value"
                                    Accessible.name: qsTr("Album art")
                                    Accessible.description: qsTr("How the cover of an audio file is shown: a small tile beside the play button, a larger tile beside the title and controls, or a big square above the controls. A file with no cover, or a narrow message, always gets the small tile.")
                                    model: [
                                        { label: qsTr("Compact"), value: "compact" },
                                        { label: qsTr("Card"),    value: "card" },
                                        { label: qsTr("Large"),   value: "large" },
                                    ]
                                    function syncFromSettings() {
                                        syncToValue(app.settings.albumArtStyle)
                                    }
                                    Component.onCompleted: syncFromSettings()
                                    Connections {
                                        target: app.settings
                                        function onAlbumArtStyleChanged() {
                                            albumArtStyleCombo.syncFromSettings()
                                        }
                                    }
                                    onActivated: app.settings.albumArtStyle = currentValue
                                }
                            }
                        }

                        Label {
                            text: qsTr("Call sounds")
                            color: AppTheme.stormText
                            font.pixelSize: AppTheme.settingsOptionSize
                            font.weight: AppTheme.weightBold
                        }
                        SettingsCard {
                            ColumnLayout {
                                width: parent.width
                                spacing: 4

                                SettingsCheckBox {
                                    objectName: "callSoundsEnabledCheck"
                                    palette.windowText: AppTheme.stormText
                                    text: qsTr("Play sounds during calls")
                                    checked: app.settings.callSoundsEnabled
                                    onToggled:
                                        app.settings.callSoundsEnabled = checked
                                    Accessible.description:
                                        qsTr("Short sounds when you join or "
                                             + "leave a call, when others "
                                             + "do, and when you mute or "
                                             + "share your screen.")
                                }
                                SettingsCheckBox {
                                    objectName: "callSoundsPresenceCheck"
                                    Layout.leftMargin: AppTheme.spacing24
                                    palette.windowText: AppTheme.stormText
                                    text: qsTr("People joining and leaving")
                                    enabled: app.settings.callSoundsEnabled
                                    checked: app.settings.callSoundsPresence
                                    onToggled:
                                        app.settings.callSoundsPresence = checked
                                    SettingsNeedsBadge { needs: qsTr("Play sounds during calls") }
                                }
                                SettingsCheckBox {
                                    objectName: "callSoundsControlsCheck"
                                    Layout.leftMargin: AppTheme.spacing24
                                    palette.windowText: AppTheme.stormText
                                    text: qsTr("Muting and deafening")
                                    enabled: app.settings.callSoundsEnabled
                                    checked: app.settings.callSoundsControls
                                    onToggled:
                                        app.settings.callSoundsControls = checked
                                    SettingsNeedsBadge { needs: qsTr("Play sounds during calls") }
                                }
                                SettingsCheckBox {
                                    objectName: "callSoundsShareAndHandCheck"
                                    Layout.leftMargin: AppTheme.spacing24
                                    palette.windowText: AppTheme.stormText
                                    text: qsTr("Screen shares and raised hands")
                                    enabled: app.settings.callSoundsEnabled
                                    checked: app.settings.callSoundsShareAndHand
                                    onToggled:
                                        app.settings.callSoundsShareAndHand = checked
                                    SettingsNeedsBadge { needs: qsTr("Play sounds during calls") }
                                }

                                RowLayout {
                                    Layout.fillWidth: true
                                    Layout.topMargin: AppTheme.spacing8
                                    spacing: AppTheme.spacing8
                                    Label {
                                        Layout.fillWidth: true
                                        text: qsTr("Call sound volume")
                                        color: AppTheme.stormText
                                        font.pixelSize: AppTheme.settingsOptionSize
                                        font.weight: AppTheme.weightMedium
                                    }
                                    SettingsPercentBox {
                                        objectName: "callSoundVolumePercentBox"
                                        slider: callSoundVolumeSlider
                                        follows: app.settings.callSoundVolume
                                    }
                                    AppButton {
                                        objectName: "callSoundPreviewButton"
                                        storm: true
                                        size: "sm"
                                        text: qsTr("Test")
                                        Accessible.name:
                                            qsTr("Play a call sound")
                                        onClicked: app.callSounds.preview("connected")
                                    }
                                }
                                SettingsSlider {
                                    id: callSoundVolumeSlider
                                    objectName: "callSoundVolumeSlider"
                                    Layout.fillWidth: true
                                    from: 0
                                    to: 100
                                    stepSize: 5
                                    enabled: app.settings.callSoundsEnabled
                                    value: app.settings.callSoundVolume
                                    Accessible.name: qsTr("Call sound volume")
                                    onMoved: app.settings.callSoundVolume =
                                             Math.round(value)
                                }

                                RowLayout {
                                    Layout.fillWidth: true
                                    Layout.topMargin: AppTheme.spacing8
                                    spacing: AppTheme.spacing8
                                    Label {
                                        Layout.fillWidth: true
                                        text: qsTr("Ringer volume")
                                        color: AppTheme.stormText
                                        font.pixelSize: AppTheme.settingsOptionSize
                                        font.weight: AppTheme.weightMedium
                                    }
                                    SettingsPercentBox {
                                        objectName: "ringerVolumePercentBox"
                                        slider: ringerVolumeSlider
                                        follows: app.settings.ringerVolume
                                    }
                                    AppButton {
                                        objectName: "ringerPreviewButton"
                                        storm: true
                                        size: "sm"
                                        text: qsTr("Test")
                                        Accessible.name:
                                            qsTr("Play the ringer")
                                        onClicked: app.callSounds.preview("ring")
                                    }
                                }
                                SettingsSlider {
                                    id: ringerVolumeSlider
                                    objectName: "ringerVolumeSlider"
                                    Layout.fillWidth: true
                                    from: 0
                                    to: 100
                                    stepSize: 5
                                    value: app.settings.ringerVolume
                                    Accessible.name: qsTr("Ringer volume")
                                    onMoved: app.settings.ringerVolume =
                                             Math.round(value)
                                }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("These sounds play only on this computer; nobody else in the call hears them. While you are deafened, only your own actions make a sound. Whether a call rings at all is set under Notifications.")
                                }
                            }
                        }

                        Label {
                            text: qsTr("Sounds")
                            color: AppTheme.stormText
                            font.pixelSize: AppTheme.settingsOptionSize
                            font.weight: AppTheme.weightBold
                        }
                        Label {
                            Layout.fillWidth: true
                            wrapMode: Text.WordWrap
                            lineHeight: AppTheme.lineHeightBody
                            lineHeightMode: Text.ProportionalHeight
                            color: AppTheme.stormTextMuted
                            font.pixelSize: AppTheme.settingsHintSize
                            text: qsTr("Replace any sound with a file of your "
                                       + "own. Files are converted on this "
                                       + "computer to the format Lightning "
                                       + "plays, and only the copy in "
                                       + "Lightning's own folder is used. A "
                                       + "custom notification sound overrides "
                                       + "the style picked under "
                                       + "Notifications.")
                        }
                        SettingsCard {
                            objectName: "soundEventList"
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8

                                Repeater {
                                    model: root.soundEventChoices
                                    delegate: ColumnLayout {
                                        objectName: "soundEventRow_"
                                                    + modelData.event
                                        Layout.fillWidth: true
                                        spacing: 2

                                        RowLayout {
                                            Layout.fillWidth: true
                                            spacing: AppTheme.spacing8
                                            Label {
                                                Layout.fillWidth: true
                                                text: modelData.label
                                                textFormat: Text.PlainText
                                                color: AppTheme.stormText
                                                font.pixelSize:
                                                    AppTheme.settingsOptionSize
                                                font.weight:
                                                    AppTheme.weightMedium
                                            }
                                            Label {
                                                visible: resetSoundButton.isCustom
                                                text: qsTr("Custom file")
                                                color: AppTheme.stormTextMuted
                                                font.pixelSize:
                                                    AppTheme.settingsHintSize
                                            }
                                        }
                                        RowLayout {
                                            Layout.fillWidth: true
                                            spacing: AppTheme.spacing8
                                            AppButton {
                                                objectName: "soundPreview_"
                                                            + modelData.event
                                                storm: true
                                                size: "sm"
                                                text: qsTr("Play")
                                                Accessible.name: qsTr(
                                                    "Play the %1 sound")
                                                    .arg(modelData.label)
                                                onClicked:
                                                    app.callSounds.preview(
                                                        modelData.event)
                                            }
                                            AppButton {
                                                objectName: "soundChoose_"
                                                            + modelData.event
                                                storm: true
                                                size: "sm"
                                                text: qsTr("Choose file…")
                                                Accessible.name: qsTr(
                                                    "Choose a file for the %1 "
                                                    + "sound").arg(modelData.label)
                                                onClicked: {
                                                    soundFilePicker.targetEvent =
                                                        modelData.event
                                                    soundFilePicker.open()
                                                }
                                            }
                                            AppButton {
                                                id: resetSoundButton
                                                objectName: "soundReset_"
                                                            + modelData.event
                                                storm: true
                                                size: "sm"
                                                text: qsTr("Reset to default")
                                                Accessible.name: qsTr(
                                                    "Reset the %1 sound to its "
                                                    + "default").arg(modelData.label)
                                                property bool isCustom:
                                                    app.soundRegistry.revision >= 0
                                                    && app.soundRegistry.hasCustom(
                                                        modelData.event)
                                                enabled: isCustom
                                                onClicked:
                                                    app.soundRegistry.resetSound(
                                                        modelData.event)
                                            }
                                        }
                                    }
                                }
                                Label {
                                    objectName: "soundImportWaitingLabel"
                                    visible: root.soundImportRequest >= 0
                                    Layout.fillWidth: true
                                    text: qsTr("Adding the sound…")
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                }
                                Label {
                                    objectName: "soundImportErrorLabel"
                                    visible: root.soundImportError !== ""
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormDanger
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: root.soundImportError
                                    textFormat: Text.PlainText
                                }
                            }
                        }
                        NativeFileDialog {
                            id: soundFilePicker
                            objectName: "soundFilePicker"
                            property string targetEvent: ""
                            purpose: "sound"
                            fileMode: "open"
                            title: qsTr("Choose a sound file")
                            nameFilters: [
                                qsTr("Audio files (*.wav *.mp3 *.flac *.ogg *.oga *.opus *.m4a *.aac *.aiff *.aif)")
                            ]
                            currentFolder: app.defaultFileDialogFolder()
                            onAccepted: {
                                root.soundImportError = ""
                                root.soundImportRequest =
                                    app.soundRegistry.importSound(
                                        targetEvent, selectedFile)
                            }
                        }
                        Connections {
                            target: app.soundRegistry
                            function onImportFinished(requestId, event,
                                                      errorText) {
                                if (requestId !== root.soundImportRequest)
                                    return
                                root.soundImportRequest = -1
                                root.soundImportError = errorText
                            }
                        }
                        }
                    }

                    Label {
                        objectName: "accountHeading"
                        visible: root.section === "account"
                        text: qsTr("Account")
                        color: AppTheme.settingsHeading
                        font.pixelSize: AppTheme.textTitle
                        font.weight: AppTheme.weightStrong
                    }
                    Loader {
                        Layout.fillWidth: true
                        Layout.topMargin: -AppTheme.spacing4
                        active: root.sectionLive("account")
                        asynchronous: root.section !== "account"
                        visible: root.section === "account"
                        sourceComponent: ColumnLayout {
                        Layout.fillWidth: true
                        spacing: AppTheme.spacing12
                        SettingsCard {
                            id: accountIdentityCard
                            objectName: "accountIdentityCard"
                            property var accountRecord: ({})
                            function refreshAccountRecord() {
                                accountRecord =
                                    (app.accounts && app.accounts.activeUserId)
                                    ? app.accounts.account(app.accounts.activeUserId)
                                    : ({})
                            }
                            Component.onCompleted: refreshAccountRecord()
                            onEditingDisplayNameChanged: root.identityEditing = editingDisplayName
                            Component.onDestruction: root.identityEditing = false
                            Connections {
                                target: app.accounts
                                function onAccountsChanged() {
                                    accountIdentityCard.refreshAccountRecord()
                                }
                                function onActiveUserIdChanged() {
                                    accountIdentityCard.refreshAccountRecord()
                                }
                            }
                            readonly property string accountDisplayName:
                                accountRecord && accountRecord.displayName
                                ? accountRecord.displayName : ""

                            property bool editingDisplayName: false
                            function beginDisplayNameEdit() {
                                displayNameField.text =
                                    accountIdentityCard.accountDisplayName
                                app.dismissOwnDisplayNameError()
                                editingDisplayName = true
                                displayNameField.forceActiveFocus()
                                displayNameField.selectAll()
                            }
                            function cancelDisplayNameEdit() {
                                if (app.ownDisplayNameBusy) return
                                editingDisplayName = false
                                app.dismissOwnDisplayNameError()
                                displayNameField.text =
                                    accountIdentityCard.accountDisplayName
                            }
                            function commitDisplayName() {
                                if (app.ownDisplayNameBusy) return
                                var wanted = displayNameField.text.trim()
                                if (wanted === accountIdentityCard.accountDisplayName) {
                                    editingDisplayName = false
                                    app.dismissOwnDisplayNameError()
                                    return
                                }
                                app.submitOwnDisplayName(wanted)
                            }
                            Connections {
                                target: app
                                function onOwnDisplayNameSaved() {
                                    accountIdentityCard.editingDisplayName = false
                                }
                                function onLoggedInChanged() {
                                    accountIdentityCard.editingDisplayName = false
                                }
                            }
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8
                                RowLayout {
                                    spacing: AppTheme.spacing12
                                    Avatar {
                                        size: 48
                                        circle: false
                                        squareRadius: 14
                                        mxc: accountIdentityCard.accountRecord
                                             && accountIdentityCard.accountRecord.avatarUrl
                                             ? accountIdentityCard.accountRecord.avatarUrl : ""
                                        name: accountIdentityCard.accountDisplayName.length > 0
                                              ? accountIdentityCard.accountDisplayName
                                              : (app.accounts ? (app.accounts.activeUserId || "") : "")
                                        colorKey: app.accounts ? (app.accounts.activeUserId || "") : ""
                                    }
                                    ColumnLayout {
                                        Layout.fillWidth: true
                                        spacing: 2
                                        RowLayout {
                                            Layout.fillWidth: true
                                            spacing: AppTheme.spacing8
                                            Label {
                                                text: accountIdentityCard.accountDisplayName.length > 0
                                                      ? accountIdentityCard.accountDisplayName
                                                      : (app.accounts
                                                         ? (app.accounts.activeUserId || qsTr("(signed out)"))
                                                         : "")
                                                textFormat: Text.PlainText
                                                color: AppTheme.stormText
                                                font.pixelSize: AppTheme.textTitle
                                                font.weight: AppTheme.weightBold
                                                elide: Label.ElideRight
                                                Layout.maximumWidth: 300
                                            }
                                            StatusChip {
                                                storm: true
                                                visible: app.backendName === "rust"
                                                label: root.trustStateText(app.sessionTrustState)
                                                iconName: app.sessionTrustState === "Verified"
                                                          ? "verified_user" : ""
                                                tone: app.sessionTrustState === "Verified"
                                                      ? "success"
                                                      : app.sessionTrustState === "Not verified"
                                                        ? "danger" : "neutral"
                                            }
                                            Item { Layout.fillWidth: true }
                                        }
                                        RowLayout {
                                            Layout.fillWidth: true
                                            spacing: AppTheme.spacing4
                                            Label {
                                                Layout.fillWidth: true
                                                text: app.accounts ? (app.accounts.activeUserId || "") : ""
                                                color: AppTheme.stormTextMuted
                                                font.family: AppTheme.monoFont
                                                font.pixelSize: AppTheme.settingsHintSize
                                                elide: Label.ElideMiddle
                                            }
                                            IconButton {
                                                objectName: "copyMatrixIdButton"
                                                implicitWidth: 24
                                                implicitHeight: 24
                                                radius: AppTheme.radiusControl
                                                iconName: "content_copy"
                                                iconSize: 14
                                                visible: app.accounts
                                                         && app.accounts.activeUserId !== ""
                                                Accessible.name: qsTr("Copy Matrix ID")
                                                ToolTip.text: matrixIdCopied.running
                                                    ? qsTr("Copied") : qsTr("Copy Matrix ID")
                                                ToolTip.visible: hovered
                                                ToolTip.delay: 500
                                                onClicked: {
                                                    root.copyToClipboard(
                                                        app.accounts
                                                        ? app.accounts.activeUserId : "")
                                                    matrixIdCopied.restart()
                                                }
                                                Timer {
                                                    id: matrixIdCopied
                                                    interval: 1500
                                                }
                                            }
                                        }
                                        Label {
                                            visible: app.backendName === "rust" && app.sessionDeviceId !== ""
                                            text: qsTr("Device %1").arg(app.sessionDeviceId)
                                            color: AppTheme.stormTextMuted
                                            font.family: AppTheme.monoFont
                                            font.pixelSize: AppTheme.settingsHintSize
                                        }
                                    }
                                }
                                ColumnLayout {
                                    objectName: "ownDisplayNameSection"
                                    Layout.fillWidth: true
                                    spacing: AppTheme.spacing8
                                    visible: app.canEditOwnDisplayName
                                    Label {
                                        text: qsTr("Display name")
                                        color: AppTheme.stormTextSecondary
                                        font.pixelSize: AppTheme.settingsOptionSize
                                        font.weight: AppTheme.weightStrong
                                    }
                                    RowLayout {
                                        Layout.fillWidth: true
                                        spacing: AppTheme.spacing8
                                        visible: !accountIdentityCard.editingDisplayName
                                        Label {
                                            font.pixelSize: AppTheme.textBody
                                            objectName: "ownDisplayNameValue"
                                            Layout.fillWidth: true
                                            elide: Label.ElideRight
                                            text: accountIdentityCard.accountDisplayName.length > 0
                                                  ? accountIdentityCard.accountDisplayName
                                                  : qsTr("Not set")
                                            textFormat: Text.PlainText
                                            color: accountIdentityCard.accountDisplayName.length > 0
                                                   ? AppTheme.stormText
                                                   : AppTheme.stormTextMuted
                                        }
                                        AppButton {
                                            objectName: "editDisplayNameButton"
                                            storm: true
                                            text: qsTr("Edit")
                                            Accessible.name: qsTr("Edit display name")
                                            onClicked: accountIdentityCard.beginDisplayNameEdit()
                                        }
                                    }
                                    ColumnLayout {
                                        Layout.fillWidth: true
                                        spacing: AppTheme.spacing8
                                        visible: accountIdentityCard.editingDisplayName
                                        AppTextField {
                                            id: displayNameField
                                            objectName: "ownDisplayNameField"
                                            storm: true
                                            Layout.fillWidth: true
                                            enabled: !app.ownDisplayNameBusy
                                            placeholderText: qsTr("Your display name")
                                            Accessible.name: qsTr("Display name")
                                            onAccepted: accountIdentityCard.commitDisplayName()
                                            Keys.onEscapePressed: accountIdentityCard.cancelDisplayNameEdit()
                                        }
                                        Label {
                                            Layout.fillWidth: true
                                            horizontalAlignment: Text.AlignRight
                                            font.pixelSize: AppTheme.settingsHintSize
                                            readonly property int used:
                                                app.displayNameLength(displayNameField.text.trim())
                                            visible: used > app.ownDisplayNameMaxLength() - 40
                                            color: used > app.ownDisplayNameMaxLength()
                                                   ? AppTheme.stormDanger
                                                   : AppTheme.stormTextMuted
                                            text: qsTr("%1 / %2 characters")
                                                  .arg(used)
                                                  .arg(app.ownDisplayNameMaxLength())
                                        }
                                        Label {
                                            objectName: "ownDisplayNameError"
                                            Layout.fillWidth: true
                                            wrapMode: Text.WordWrap
                                            lineHeight: AppTheme.lineHeightBody
                                            lineHeightMode: Text.ProportionalHeight
                                            visible: app.ownDisplayNameError.length > 0
                                            color: AppTheme.stormDanger
                                            font.pixelSize: AppTheme.settingsHintSize
                                            text: app.ownDisplayNameError
                                            textFormat: Text.PlainText
                                        }
                                        RowLayout {
                                            Layout.fillWidth: true
                                            spacing: AppTheme.spacing8
                                            AppButton {
                                                objectName: "saveDisplayNameButton"
                                                storm: true
                                                kind: "primary"
                                                text: app.ownDisplayNameBusy
                                                      ? qsTr("Saving…") : qsTr("Save")
                                                enabled: !app.ownDisplayNameBusy
                                                         && displayNameField.text.trim().length > 0
                                                         && displayNameField.text.trim()
                                                            !== accountIdentityCard.accountDisplayName
                                                         && app.displayNameLength(
                                                                displayNameField.text.trim())
                                                            <= app.ownDisplayNameMaxLength()
                                                onClicked: accountIdentityCard.commitDisplayName()
                                            }
                                            AppButton {
                                                objectName: "cancelDisplayNameButton"
                                                storm: true
                                                text: qsTr("Cancel")
                                                enabled: !app.ownDisplayNameBusy
                                                onClicked: accountIdentityCard.cancelDisplayNameEdit()
                                            }
                                            Item { Layout.fillWidth: true }
                                            AppButton {
                                                objectName: "clearDisplayNameButton"
                                                storm: true
                                                kind: "danger"
                                                text: qsTr("Clear")
                                                visible: accountIdentityCard.accountDisplayName.length > 0
                                                enabled: !app.ownDisplayNameBusy
                                                onClicked: displayNameClearConfirm.visible = true
                                            }
                                        }
                                    }
                                }
                                ColumnLayout {
                                    Layout.fillWidth: true
                                    Layout.topMargin: AppTheme.spacing16
                                    spacing: AppTheme.spacing8
                                    visible: app.nameColors.available
                                             && app.nameColors.supported
                                    Label {
                                        text: qsTr("Name colour")
                                        color: AppTheme.stormText
                                        font.pixelSize: AppTheme.settingsOptionSize
                                        font.weight: AppTheme.weightStrong
                                    }
                                    Label {
                                        objectName: "nameColorHelpText"
                                        Layout.fillWidth: true
                                        wrapMode: Text.WordWrap
                                        lineHeight: AppTheme.lineHeightBody
                                        lineHeightMode: Text.ProportionalHeight
                                        textFormat: Text.PlainText
                                        text: qsTr("Other Lightning users see "
                                            + "this colour on your name. It is "
                                            + "adjusted to stay readable on "
                                            + "whatever theme they use.")
                                        color: AppTheme.stormTextSecondary
                                        font.pixelSize: AppTheme.settingsHintSize
                                    }
                                    Flow {
                                        objectName: "nameColorSwatchFlow"
                                        Layout.fillWidth: true
                                        spacing: AppTheme.spacing8
                                        Repeater {
                                            model: 9
                                            Rectangle {
                                                required property int index
                                                objectName: "nameColorSwatch"
                                                implicitWidth: 30
                                                implicitHeight: 30
                                                radius: 15
                                                readonly property string hex:
                                                    // String(): comparing a color to a hex
                                                    // string with === is never true.
                                                    String(AppTheme.nameInkForSlot(index)).toLowerCase()
                                                color: AppTheme.nameInkForSlot(index)
                                                border.width: app.nameColors.ownColor.toLowerCase()
                                                              === hex ? 3 : 1
                                                border.color: border.width > 1
                                                              ? AppTheme.stormText
                                                              : AppTheme.stormBorderStrong
                                                TapHandler {
                                                    onTapped: app.nameColors.setOwnColor(parent.hex)
                                                }
                                            }
                                        }
                                        Rectangle {
                                            id: nameColorCustomSwatch
                                            objectName: "nameColorCustomSwatch"
                                            implicitWidth: 30
                                            implicitHeight: 30
                                            radius: 15
                                            readonly property bool ownIsCustom: {
                                                const own = app.nameColors.ownColor.toLowerCase()
                                                if (own.length === 0) return false
                                                for (let i = 0; i < 9; ++i)
                                                    if (String(AppTheme.nameInkForSlot(i)).toLowerCase() === own)
                                                        return false
                                                return true
                                            }
                                            color: ownIsCustom ? app.nameColors.ownColor : AppTheme.stormInset
                                            border.width: ownIsCustom ? 3 : 1
                                            border.color: ownIsCustom ? AppTheme.stormText : AppTheme.stormBorderStrong
                                            Icon {
                                                anchors.centerIn: parent
                                                name: "add"
                                                size: 16
                                                color: AppTheme.stormText
                                                visible: !nameColorCustomSwatch.ownIsCustom
                                            }
                                            Accessible.role: Accessible.Button
                                            Accessible.name: qsTr("Custom colour")
                                            ToolTip.text: qsTr("Custom colour…")
                                            ToolTip.visible: customHover.hovered
                                            ToolTip.delay: 600
                                            HoverHandler { id: customHover }
                                            TapHandler {
                                                onTapped: {
                                                    nameColorPicker.draft = app.nameColors.ownColor.length > 0
                                                        ? app.nameColors.ownColor
                                                        : String(AppTheme.nameInkForSlot(0))
                                                    nameColorPicker.selectedColor = nameColorPicker.draft
                                                    nameColorPicker.open = !nameColorPicker.open
                                                }
                                            }
                                        }
                                        Item {
                                            implicitWidth: clearNameColorButton.implicitWidth
                                            implicitHeight: 30
                                            AppButton {
                                                id: clearNameColorButton
                                                objectName: "clearNameColorButton"
                                                anchors.verticalCenter: parent.verticalCenter
                                                storm: true
                                                kind: "ghost"
                                                text: qsTr("Use theme colour")
                                                enabled: !app.nameColors.busy
                                                         && app.nameColors.ownColor.length > 0
                                                onClicked: app.nameColors.setOwnColor("")
                                            }
                                        }
                                    }
                                    ColorPickerPanel {
                                        id: nameColorPicker
                                        objectName: "nameColorPicker"
                                        Component.onCompleted: root.nameColorPickerRef = nameColorPicker
                                        Component.onDestruction: root.nameColorPickerRef = null
                                        property bool open: false
                                        property string draft: ""
                                        Layout.fillWidth: true
                                        visible: open
                                        title: qsTr("Custom name colour")
                                        subtitle: qsTr("Any colour. Other people see it adjusted to stay readable on their theme.")
                                        suggestions: {
                                            const out = []
                                            for (let i = 0; i < 9; ++i)
                                                out.push(String(AppTheme.nameInkForSlot(i)))
                                            return out
                                        }
                                        function toHex(c) {
                                            function two(v) {
                                                const s = Math.round(v * 255).toString(16).toUpperCase()
                                                return s.length < 2 ? "0" + s : s
                                            }
                                            return "#" + two(c.r) + two(c.g) + two(c.b)
                                        }
                                        onPicked: (value) => draft = toHex(value)
                                        onClosed: open = false
                                    }
                                    RowLayout {
                                        Layout.fillWidth: true
                                        visible: nameColorPicker.open
                                        spacing: AppTheme.spacing8
                                        Rectangle {
                                            implicitWidth: 30
                                            implicitHeight: 30
                                            radius: 15
                                            color: nameColorPicker.draft.length > 0 ? nameColorPicker.draft : "transparent"
                                            border.width: 1
                                            border.color: AppTheme.stormBorderStrong
                                        }
                                        Label {
                                            objectName: "nameColorDraftLabel"
                                            text: nameColorPicker.draft
                                            color: AppTheme.stormTextSecondary
                                            font.family: AppTheme.monoFont
                                            font.pixelSize: AppTheme.settingsHintSize
                                        }
                                        Item { Layout.fillWidth: true }
                                        AppButton {
                                            objectName: "applyNameColorButton"
                                            storm: true
                                            text: qsTr("Apply")
                                            enabled: !app.nameColors.busy && nameColorPicker.draft.length > 0
                                                     && nameColorPicker.draft.toLowerCase() !== app.nameColors.ownColor.toLowerCase()
                                            onClicked: app.nameColors.setOwnColor(nameColorPicker.draft)
                                        }
                                        AppButton {
                                            storm: true
                                            text: qsTr("Cancel")
                                            onClicked: nameColorPicker.open = false
                                        }
                                    }
                                    Label {
                                        objectName: "nameColorError"
                                        Layout.fillWidth: true
                                        wrapMode: Text.WordWrap
                                        lineHeight: AppTheme.lineHeightBody
                                        lineHeightMode: Text.ProportionalHeight
                                        textFormat: Text.PlainText
                                        visible: app.nameColors.lastError.length > 0
                                        color: AppTheme.stormDanger
                                        font.pixelSize: AppTheme.settingsHintSize
                                        text: app.nameColors.lastError
                                              === "unsupported"
                                            ? qsTr("Your homeserver cannot store "
                                                   + "a name colour.")
                                            : qsTr("That colour could not be saved.")
                                    }
                                }

                                ColumnLayout {
                                    objectName: "ownAvatarSection"
                                    Layout.fillWidth: true
                                    spacing: AppTheme.spacing8
                                    visible: app.canEditOwnAvatar()

                                    Label {
                                        text: qsTr("Profile picture")
                                        color: AppTheme.stormTextSecondary
                                        font.pixelSize: AppTheme.settingsOptionSize
                                        font.weight: AppTheme.weightStrong
                                    }
                                    RowLayout {
                                        Layout.fillWidth: true
                                        spacing: AppTheme.spacing12
                                        Avatar {
                                            objectName: "ownAvatarPreview"
                                            size: AppTheme.scaled(64)
                                            mxc: accountIdentityCard.accountRecord
                                                 && accountIdentityCard.accountRecord.avatarUrl
                                                 ? accountIdentityCard.accountRecord.avatarUrl : ""
                                            name: accountIdentityCard.accountDisplayName
                                            colorKey: app.accounts
                                                ? (app.accounts.activeUserId || "") : ""
                                        }
                                        ColumnLayout {
                                            Layout.fillWidth: true
                                            spacing: AppTheme.spacing8
                                            RowLayout {
                                                spacing: AppTheme.spacing8
                                                AppButton {
                                                    objectName: "chooseOwnAvatarButton"
                                                    storm: true
                                                    kind: "primary"
                                                    text: app.ownAvatarBusy
                                                        ? qsTr("Uploading…")
                                                        : qsTr("Change picture")
                                                    enabled: !app.ownAvatarBusy
                                                    onClicked: ownAvatarFileDialog.open()
                                                }
                                                AppButton {
                                                    objectName: "removeOwnAvatarButton"
                                                    storm: true
                                                    text: qsTr("Remove")
                                                    visible: !!(accountIdentityCard.accountRecord
                                                             && accountIdentityCard.accountRecord.avatarUrl
                                                             && accountIdentityCard.accountRecord.avatarUrl.length > 0)
                                                    enabled: !app.ownAvatarBusy
                                                    onClicked: app.clearOwnAvatar()
                                                }
                                            }
                                            Label {
                                                Layout.fillWidth: true
                                                wrapMode: Text.WordWrap
                                                lineHeight: AppTheme.lineHeightBody
                                                lineHeightMode: Text.ProportionalHeight
                                                text: qsTr("You choose which part of the image to use.")
                                                color: AppTheme.stormTextMuted
                                                font.pixelSize: AppTheme.settingsHintSize
                                            }
                                        }
                                    }
                                    Label {
                                        objectName: "ownAvatarError"
                                        Layout.fillWidth: true
                                        wrapMode: Text.WordWrap
                                        lineHeight: AppTheme.lineHeightBody
                                        lineHeightMode: Text.ProportionalHeight
                                        visible: app.ownAvatarError.length > 0
                                        text: app.ownAvatarError
                                        color: AppTheme.stormDanger
                                        font.pixelSize: AppTheme.settingsHintSize
                                    }
                                    NativeFileDialog {
                                        id: ownAvatarFileDialog
                                        purpose: "image"
                                        currentFolder: app.defaultFileDialogFolder()
                                        title: qsTr("Choose a profile picture")
                                        nameFilters: [ImageFormats.nameFilter(qsTr("Images (*.png *.jpg *.jpeg *.webp *.gif *.bmp *.svg)"))]
                                        onAccepted: ownAvatarCrop.openFor(selectedFile)
                                    }
                                    ImageCropDialog {
                                        id: ownAvatarCrop
                                        role: "avatar"
                                        // Pass the URL as-is; stripping "file://"
                                        // breaks Windows paths.
                                        onCropped: function (file) {
                                            app.submitOwnAvatar(file)
                                        }
                                    }
                                }

                                ColumnLayout {
                                    objectName: "ownBioSection"
                                    Layout.fillWidth: true
                                    spacing: AppTheme.spacing8
                                    visible: !!(app.bio && app.bio.available)
                                    // Nothing else asks for your own bio until your profile card opens.
                                    onVisibleChanged: if (visible) app.bio.request(app.accounts.activeUserId)
                                    Component.onCompleted: if (visible) app.bio.request(app.accounts.activeUserId)

                                    Label {
                                        text: qsTr("About you")
                                        color: AppTheme.stormTextSecondary
                                        font.pixelSize: AppTheme.settingsOptionSize
                                        font.weight: AppTheme.weightStrong
                                    }
                                    Label {
                                        Layout.fillWidth: true
                                        wrapMode: Text.WordWrap
                                        lineHeight: AppTheme.lineHeightBody
                                        lineHeightMode: Text.ProportionalHeight
                                        text: qsTr("A short note about yourself. Anyone who opens your profile can read it.")
                                        color: AppTheme.stormTextMuted
                                        font.pixelSize: AppTheme.settingsHintSize
                                    }
                                    ScrollView {
                                        Layout.fillWidth: true
                                        Layout.preferredHeight: AppTheme.scaled(96)
                                        clip: true
                                        TextArea {
                                            id: ownBioField
                                            objectName: "ownBioField"
                                            property bool dirty: false
                                            text: app.bio ? app.bio.ownBio : ""
                                            onTextChanged: if (activeFocus) dirty = true
                                            enabled: !!(app.bio && app.bio.supported
                                                     && !app.bio.busy)
                                            wrapMode: TextArea.Wrap
                                            Keys.onPressed: (event) => {
                                                if (!event.matches(StandardKey.Copy)
                                                        && !event.matches(StandardKey.Cut))
                                                    return
                                                if (ownBioField.selectedText.length > 0) {
                                                    if (event.matches(StandardKey.Cut))
                                                        ownBioField.cut()
                                                    else
                                                        ownBioField.copy()
                                                    if (typeof app !== "undefined"
                                                            && typeof app.noteClipboardCopy === "function")
                                                        app.noteClipboardCopy()
                                                    event.accepted = true
                                                }
                                            }
                                            placeholderText: qsTr("Say something about yourself")
                                            placeholderTextColor: AppTheme.placeholderInk
                                            color: AppTheme.stormText
                                            font.pixelSize: AppTheme.scaled(13)
                                            background: Rectangle {
                                                radius: AppTheme.radiusSm
                                                color: AppTheme.stormInset
                                                border.width: 1
                                                border.color: ownBioField.activeFocus
                                                    ? AppTheme.bolt
                                                    : AppTheme.stormBorder
                                            }
                                        }
                                    }
                                    RowLayout {
                                        Layout.fillWidth: true
                                        spacing: AppTheme.spacing8
                                        Label {
                                            objectName: "ownBioCounter"
                                            text: qsTr("%1 / %2")
                                                .arg(ownBioField.text.length)
                                                .arg(app.bio ? app.bio.maxLength : 0)
                                            color: (app.bio && ownBioField.text.length > app.bio.maxLength)
                                                ? AppTheme.stormDanger : AppTheme.stormTextMuted
                                            font.pixelSize: AppTheme.settingsHintSize
                                        }
                                        Item { Layout.fillWidth: true }
                                        AppButton {
                                            objectName: "saveOwnBioButton"
                                            storm: true
                                            kind: "primary"
                                            text: app.bio && app.bio.busy
                                                ? qsTr("Saving…") : qsTr("Save")
                                            enabled: !!(app.bio && app.bio.supported
                                                     && !app.bio.busy
                                                     && ownBioField.text !== app.bio.ownBio
                                                     && ownBioField.text.length <= app.bio.maxLength)
                                            onClicked: {
                                                app.bio.setOwnBio(ownBioField.text)
                                                ownBioField.dirty = false
                                            }
                                        }
                                        AppButton {
                                            objectName: "clearOwnBioButton"
                                            storm: true
                                            text: qsTr("Clear")
                                            visible: !!(app.bio && app.bio.ownBio.length > 0)
                                            enabled: !!(app.bio && app.bio.supported
                                                     && !app.bio.busy)
                                            onClicked: {
                                                app.bio.clearOwnBio()
                                                ownBioField.dirty = false
                                            }
                                        }
                                    }
                                    Label {
                                        objectName: "ownBioUnsupportedNote"
                                        Layout.fillWidth: true
                                        wrapMode: Text.WordWrap
                                        lineHeight: AppTheme.lineHeightBody
                                        lineHeightMode: Text.ProportionalHeight
                                        visible: !!(app.bio && !app.bio.supported)
                                        text: qsTr("Your homeserver does not support profile bios yet.")
                                        color: AppTheme.stormTextMuted
                                        font.pixelSize: AppTheme.settingsHintSize
                                    }
                                    Label {
                                        objectName: "ownBioError"
                                        Layout.fillWidth: true
                                        wrapMode: Text.WordWrap
                                        lineHeight: AppTheme.lineHeightBody
                                        lineHeightMode: Text.ProportionalHeight
                                        visible: !!(app.bio && app.bio.lastError.length > 0)
                                        text: app.bio ? app.bio.lastError : ""
                                        color: AppTheme.stormDanger
                                        font.pixelSize: AppTheme.settingsHintSize
                                    }
                                }
                                ColumnLayout {
                                    id: ownProfileFieldsSection
                                    objectName: "ownProfileFieldsSection"
                                    Layout.fillWidth: true
                                    spacing: AppTheme.spacing8
                                    visible: !!(app.profileFields && app.profileFields.available)
                                    onVisibleChanged: if (visible) app.profileFields.requestOwn()
                                    Component.onCompleted: if (visible) app.profileFields.requestOwn()

                                    Label {
                                        text: qsTr("Time zone")
                                        color: AppTheme.stormTextSecondary
                                        font.pixelSize: AppTheme.settingsOptionSize
                                        font.weight: AppTheme.weightStrong
                                    }
                                    Label {
                                        objectName: "ownProfileFieldsPublicNote"
                                        Layout.fillWidth: true
                                        wrapMode: Text.WordWrap
                                        lineHeight: AppTheme.lineHeightBody
                                        lineHeightMode: Text.ProportionalHeight
                                        text: qsTr("Your profile shows your local time. Your time zone and pronouns are public: anyone can read them.")
                                        color: AppTheme.stormTextMuted
                                        font.pixelSize: AppTheme.settingsHintSize
                                    }
                                    Label {
                                        objectName: "ownTimezoneUnavailableNote"
                                        Layout.fillWidth: true
                                        wrapMode: Text.WordWrap
                                        lineHeight: AppTheme.lineHeightBody
                                        lineHeightMode: Text.ProportionalHeight
                                        visible: !(app.profileFields
                                                   && app.profileFields.timezonesAvailable)
                                        text: qsTr("This device has no time zone list, so your time zone cannot be set here and local times are not shown.")
                                        color: AppTheme.stormTextMuted
                                        font.pixelSize: AppTheme.settingsHintSize
                                    }
                                    RowLayout {
                                        id: ownTimezoneRow
                                        objectName: "ownTimezoneRow"
                                        Layout.fillWidth: true
                                        spacing: AppTheme.spacing8
                                        visible: !!(app.profileFields
                                                 && app.profileFields.timezonesAvailable)
                                        AppComboBox {
                                            id: ownTimezoneCombo
                                            objectName: "ownTimezoneCombo"
                                            storm: true
                                            filterable: true
                                            filterPlaceholder: qsTr("Search time zones")
                                            Layout.fillWidth: true
                                            readonly property string notSet: qsTr("Not set")
                                            model: [notSet].concat(app.profileFields
                                                ? app.profileFields.timezones : [])
                                            restoreAfterModelReset: false
                                            enabled: !!(app.profileFields
                                                     && app.profileFields.canEditTimezone
                                                     && !app.profileFields.busy)
                                            Accessible.name: qsTr("Time zone")
                                            function sync() {
                                                var own = app.profileFields
                                                    ? app.profileFields.ownTimezone : ""
                                                syncToValue(own.length > 0 ? own : notSet)
                                            }
                                            // Never bind currentIndex (see AppComboBox).
                                            Component.onCompleted: sync()
                                            onModelChanged: sync()
                                            Connections {
                                                target: app.profileFields || null
                                                function onRevisionChanged() { ownTimezoneCombo.sync() }
                                                function onLastErrorChanged() { ownTimezoneCombo.sync() }
                                            }
                                            onActivated: app.profileFields.setOwnTimezone(
                                                currentIndex === 0 ? "" : currentText)
                                        }
                                        AppButton {
                                            objectName: "useSystemTimezoneButton"
                                            storm: true
                                            readonly property string zone:
                                                app.profileFields ? app.profileFields.systemTimezone : ""
                                            visible: zone.length > 0
                                                     && zone !== app.profileFields.ownTimezone
                                            enabled: ownTimezoneCombo.enabled
                                            text: qsTr("Use %1").arg(zone)
                                            onClicked: app.profileFields.setOwnTimezone(zone)
                                        }
                                    }
                                    Label {
                                        Layout.topMargin: AppTheme.spacing8
                                        text: qsTr("Pronouns")
                                        color: AppTheme.stormTextSecondary
                                        font.pixelSize: AppTheme.settingsOptionSize
                                        font.weight: AppTheme.weightStrong
                                    }
                                    RowLayout {
                                        Layout.fillWidth: true
                                        spacing: AppTheme.spacing8
                                        AppTextField {
                                            id: ownPronounsField
                                            objectName: "ownPronounsField"
                                            storm: true
                                            Layout.fillWidth: true
                                            maximumLength: 80
                                            text: app.profileFields ? app.profileFields.ownPronouns : ""
                                            enabled: !!(app.profileFields
                                                     && app.profileFields.canEditPronouns
                                                     && !app.profileFields.busy)
                                            placeholderText: qsTr("she/her, they/them")
                                            Accessible.name: qsTr("Pronouns")
                                            onAccepted: app.profileFields.setOwnPronouns(text)
                                        }
                                        AppButton {
                                            objectName: "saveOwnPronounsButton"
                                            storm: true
                                            kind: "primary"
                                            text: qsTr("Save")
                                            enabled: ownPronounsField.enabled
                                                     && ownPronounsField.text.trim()
                                                        !== app.profileFields.ownPronouns
                                            onClicked: app.profileFields.setOwnPronouns(
                                                ownPronounsField.text)
                                        }
                                    }
                                    Label {
                                        objectName: "ownProfileFieldsUnsupportedNote"
                                        Layout.fillWidth: true
                                        wrapMode: Text.WordWrap
                                        lineHeight: AppTheme.lineHeightBody
                                        lineHeightMode: Text.ProportionalHeight
                                        visible: !!(app.profileFields
                                                 && !app.profileFields.canEditTimezone
                                                 && !app.profileFields.canEditPronouns)
                                        text: qsTr("Your homeserver does not allow these profile fields.")
                                        color: AppTheme.stormTextMuted
                                        font.pixelSize: AppTheme.settingsHintSize
                                    }
                                    Label {
                                        objectName: "ownProfileFieldsError"
                                        Layout.fillWidth: true
                                        wrapMode: Text.WordWrap
                                        lineHeight: AppTheme.lineHeightBody
                                        lineHeightMode: Text.ProportionalHeight
                                        visible: !!(app.profileFields
                                                 && app.profileFields.lastError.length > 0)
                                        text: app.profileFields
                                            ? qsTr("Could not update your profile (%1).")
                                                .arg(app.profileFields.lastError)
                                            : ""
                                        color: AppTheme.stormDanger
                                        font.pixelSize: AppTheme.settingsHintSize
                                    }
                                }
                                AppButton {
                                    storm: true
                                    text: qsTr("Open Privacy & security")
                                    onClicked: root.section = "privacy"
                                }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("To sign out, use the account menu at the "
                                               + "bottom of the sidebar.")
                                }
                            }
                        }
                        SettingsCard {
                            id: profileBannerCard
                            visible: app.banners && app.banners.available
                            readonly property bool serverSupports:
                                app.banners && app.banners.supported
                            readonly property string ownUserId:
                                app.accounts ? app.accounts.activeUserId : ""
                            readonly property bool shown: root.visible
                            onShownChanged: if (shown) profileBannerCard.ask()
                            Component.onCompleted: if (root.visible) profileBannerCard.ask()
                            onOwnUserIdChanged: profileBannerCard.ask()
                            function ask() {
                                if (app.banners && app.banners.available
                                        && profileBannerCard.ownUserId !== "")
                                    app.banners.request(profileBannerCard.ownUserId)
                            }
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8
                                Label {
                                    text: qsTr("Profile banner")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    font.weight: AppTheme.weightStrong
                                }
                                Rectangle {
                                    objectName: "ownProfileBannerPreview"
                                    Layout.fillWidth: true
                                    Layout.preferredHeight: Math.round(
                                        Math.max(60, width / 3))
                                    radius: AppTheme.radiusMd
                                    color: AppTheme.stormInset
                                    border.width: 1
                                    border.color: AppTheme.stormBorder
                                    clip: true
                                    Image {
                                        id: ownBannerImage
                                        anchors.fill: parent
                                        fillMode: Image.PreserveAspectCrop
                                        asynchronous: true
                                        visible: status === Image.Ready
                                        opacity: ownBannerMotion.shown ? 0 : 1
                                        readonly property string mxc: {
                                            if (!app.banners)
                                                return ""
                                            var _dep = app.banners.revision
                                            return app.banners.ownBanner
                                        }
                                        // A counter, never an assignment to
                                        // `source`, which would destroy the
                                        // binding.
                                        property int resolveTick: 0
                                        source: {
                                            var _tick = resolveTick
                                            return mxc.length > 0
                                                && app.mediaBridge.supported
                                                ? app.mediaBridge.wideImageSource(mxc)
                                                : ""
                                        }
                                        Component.onCompleted: {
                                            if (mxc.length > 0
                                                    && source.toString().length === 0)
                                                resolveTick++
                                        }
                                        Connections {
                                            target: app.mediaBridge
                                            enabled: ownBannerImage.mxc.length > 0
                                            function onMediaCached(key) {
                                                if (key.endsWith(":" + ownBannerImage.mxc)
                                                    && ownBannerImage.source.toString().length === 0)
                                                    ownBannerImage.resolveTick++
                                            }
                                            function onMediaRetryable(key) {
                                                if (key.endsWith(":" + ownBannerImage.mxc)
                                                    && ownBannerImage.source.toString().length === 0)
                                                    ownBannerImage.resolveTick++
                                            }
                                        }
                                    }
                                    BannerMotion {
                                        id: ownBannerMotion
                                        objectName: "ownProfileBannerMotion"
                                        anchors.fill: parent
                                        mxc: ownBannerImage.mxc
                                        stillReady: ownBannerImage.status === Image.Ready
                                    }
                                    Label {
                                        anchors.centerIn: parent
                                        visible: !ownBannerImage.visible
                                        text: qsTr("No banner")
                                        color: AppTheme.stormTextMuted
                                        font.pixelSize: AppTheme.settingsHintSize
                                    }
                                }
                                RowLayout {
                                    spacing: AppTheme.spacing8
                                    AppButton {
                                        objectName: "chooseProfileBannerButton"
                                        storm: true
                                        text: qsTr("Choose image…")
                                        enabled: !app.banners.busy
                                                 && profileBannerCard.serverSupports
                                        onClicked: bannerFileDialog.open()
                                    }
                                    AppButton {
                                        objectName: "removeProfileBannerButton"
                                        storm: true
                                        kind: "danger"
                                        text: qsTr("Remove")
                                        visible: app.banners.ownBanner.length > 0
                                        enabled: !app.banners.busy
                                                 && profileBannerCard.serverSupports
                                        onClicked: app.banners.clearOwnBanner()
                                    }
                                }
                                Label {
                                    objectName: "profileBannerError"
                                    Layout.fillWidth: true
                                    visible: text.length > 0
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormDanger
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: {
                                        if (!profileBannerCard.serverSupports)
                                            return ""
                                        var e = app.banners.lastError
                                        if (e.length === 0)
                                            return ""
                                        if (e === "unsupported_image")
                                            return qsTr("That file is not an image Lightning can "
                                                        + "upload. PNG, JPEG, GIF, WebP and BMP "
                                                        + "work; the file's contents decide, not "
                                                        + "its name.")
                                        if (e === "forbidden")
                                            return qsTr("Your homeserver refused the banner.")
                                        return qsTr("The banner could not be saved (%1).").arg(e)
                                    }
                                }
                                Label {
                                    objectName: "profileBannerUnsupported"
                                    Layout.fillWidth: true
                                    visible: !profileBannerCard.serverSupports
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Your homeserver does not support profile banners "
                                               + "yet. They need extended profile fields "
                                               + "(MSC4133), which most servers have not enabled. "
                                               + "Nothing is wrong with your image.")
                                }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("A wide image shown behind your profile card, "
                                               + "about 3:1. It is part of your public profile, "
                                               + "so anyone who can see your account can see it. "
                                               + "Saved under both the standard and the Commet "
                                               + "field names, so clients that already show "
                                               + "banners will show yours.")
                                }
                                NativeFileDialog {
                                    id: bannerFileDialog
                                    purpose: "image"
                                    currentFolder: app.defaultFileDialogFolder()
                                    title: qsTr("Choose a banner image")
                                    nameFilters: [ImageFormats.nameFilter(qsTr("Images (*.png *.jpg *.jpeg *.webp *.gif *.bmp *.svg)"))]
                                    onAccepted: ownBannerCrop.openFor(
                                        selectedFile)
                                }
                                ImageCropDialog {
                                    id: ownBannerCrop
                                    role: "banner"
                                    onCropped: function (file) {
                                        app.banners.setOwnBanner(
                                            file.toString())
                                    }
                                }
                            }
                        }

                        SettingsCard {
                            objectName: "changePasswordCard"
                            visible: !!app.passwordChange
                                     && app.passwordChange.available
                            ChangePasswordSection {
                                width: parent.width
                            }
                        }

                        SettingsCard {
                            objectName: "emailAddressesCard"
                            visible: !!app.accountManagement
                                     && app.accountManagement.available
                            EmailAddressesSection {
                                width: parent.width
                            }
                        }

                        SettingsCard {
                            objectName: "deactivateAccountCard"
                            visible: !!app.accountManagement
                                     && app.accountManagement.available
                            DeactivateAccountSection {
                                width: parent.width
                            }
                        }

                        SettingsCard {
                            objectName: "networkRouteCard"
                            visible: !!app.networkRoute && app.networkRoute.available
                            NetworkRouteSettings {
                                width: parent.width
                            }
                        }

                        SettingsCard {
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8
                                Label {
                                    text: qsTr("Homeserver")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    font.weight: AppTheme.weightStrong
                                }
                                AppTextField {
                                    storm: true
                                    objectName: "homeserverField"
                                    Layout.fillWidth: true
                                    text: app.settings.homeserverUrl
                                    placeholderText: "https://matrix.org"
                                    onEditingFinished: app.settings.homeserverUrl = text
                                }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Changing the homeserver takes effect at the next sign-in.")
                                }
                            }
                        }

                        SettingsCard {
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8
                                Label {
                                    text: qsTr("Startup")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    font.weight: AppTheme.weightStrong
                                }
                                SettingsCheckBox {
                                    palette.windowText: AppTheme.stormText
                                    objectName: "startMinimizedCheck"
                                    text: qsTr("Start minimized")
                                    checked: app.settings.startMinimized
                                    onToggled: app.settings.startMinimized = checked
                                }
                            }
                        }

                        SettingsBackupSection {
                            Layout.fillWidth: true
                        }

                        }
                    }

                    Loader {
                        Layout.fillWidth: true
                        active: root.sectionLive("privacy")
                        asynchronous: root.section !== "privacy"
                        visible: root.section === "privacy"
                        sourceComponent: ColumnLayout {
                        Layout.fillWidth: true
                        spacing: AppTheme.spacing12

                        StorageDashboardCard {
                            objectName: "storageDashboardSection"
                            Layout.fillWidth: true
                        }

                        SettingsCard {
                            objectName: "eventCacheRetentionCard"
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8
                                Label {
                                    text: qsTr("Event cache")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    font.weight: AppTheme.weightStrong
                                }
                                AppComboBox {
                                    storm: true
                                    id: eventCacheRetentionCombo
                                    objectName: "eventCacheRetentionCombo"
                                    Layout.fillWidth: true
                                    textRole: "label"
                                    valueRole: "value"
                                    Accessible.name: qsTr("Event cache retention")
                                    Accessible.description: qsTr(
                                        "How long cached room history is kept for rooms "
                                        + "you have not opened")
                                    model: [
                                        { label: qsTr("7 days"), value: 7 },
                                        { label: qsTr("30 days"), value: 30 },
                                        { label: qsTr("90 days"), value: 90 },
                                        { label: qsTr("180 days"), value: 180 },
                                        { label: qsTr("365 days"), value: 365 },
                                    ]
                                    function syncFromSettings() {
                                        syncToValue(app.settings.eventCacheRetentionDays)
                                    }
                                    Component.onCompleted: syncFromSettings()
                                    Connections {
                                        target: app.settings
                                        function onEventCacheRetentionDaysChanged() {
                                            eventCacheRetentionCombo.syncFromSettings()
                                        }
                                    }
                                    onActivated: app.settings.eventCacheRetentionDays = currentValue
                                }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("After the first sync, cached history "
                                               + "for rooms not opened for longer "
                                               + "than this is removed from this "
                                               + "device and the cache is compacted. "
                                               + "A room open now, or with a thread "
                                               + "panel open, is kept. Opening a room "
                                               + "again fetches its history from the "
                                               + "server.")
                                }
                            }
                        }

                        SettingsCard {
                            objectName: "privacyEgressCard"
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8
                                Label {
                                    text: qsTr("What leaves this device")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    font.weight: AppTheme.weightStrong
                                }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("A policy view of this client's "
                                               + "network egress. It names the "
                                               + "kind of recipient, never your "
                                               + "rooms, accounts or links.")
                                }
                                Repeater {
                                    model: app.privacyOverview
                                           ? app.privacyOverview.flows : []
                                    delegate: ColumnLayout {
                                        required property var modelData
                                        objectName: "privacyFlow_" + modelData.id
                                        Layout.fillWidth: true
                                        spacing: AppTheme.spacing2
                                        RowLayout {
                                            Layout.fillWidth: true
                                            Label {
                                                Layout.fillWidth: true
                                                text: modelData.title
                                                textFormat: Text.PlainText
                                                color: AppTheme.stormText
                                                font.pixelSize: AppTheme.settingsOptionSize
                                                font.weight: AppTheme.weightMedium
                                                wrapMode: Text.WordWrap
                                                lineHeight: AppTheme.lineHeightBody
                                                lineHeightMode: Text.ProportionalHeight
                                            }
                                            Label {
                                                objectName: "privacyFlowState_"
                                                            + modelData.id
                                                text: modelData.category === "local"
                                                      ? qsTr("On this device")
                                                      : modelData.enabled
                                                        ? (modelData.userInitiated
                                                           ? qsTr("On request")
                                                           : qsTr("On"))
                                                        : qsTr("Off")
                                                color: modelData.category !== "local"
                                                       && !modelData.enabled
                                                       ? AppTheme.stormTextMuted
                                                       : AppTheme.stormText
                                                font.pixelSize: AppTheme.settingsHintSize
                                            }
                                        }
                                        Label {
                                            Layout.fillWidth: true
                                            wrapMode: Text.WordWrap
                                            lineHeight: AppTheme.lineHeightBody
                                            lineHeightMode: Text.ProportionalHeight
                                            color: AppTheme.stormTextMuted
                                            font.pixelSize: AppTheme.settingsHintSize
                                            text: modelData.summary
                                            textFormat: Text.PlainText
                                        }
                                        Label {
                                            Layout.fillWidth: true
                                            wrapMode: Text.WordWrap
                                            color: AppTheme.stormTextMuted
                                            font.pixelSize: AppTheme.settingsHintSize
                                            lineHeight: AppTheme.lineHeightBody
                                            lineHeightMode: Text.ProportionalHeight
                                            text: qsTr("Recipient: %1 · Control: %2")
                                                  .arg(modelData.destination)
                                                  .arg(modelData.control)
                                            textFormat: Text.PlainText
                                        }
                                    }
                                }
                            }
                        }

                        SettingsCard {
                            objectName: "trustOnboardingCard"
                            visible: app.trustOnboarding
                                     && app.trustOnboarding.step !== "unsupported"
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8
                                Label {
                                    text: qsTr("Get set up on this device")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    font.weight: AppTheme.weightStrong
                                }
                                Label {
                                    objectName: "trustOnboardingRemaining"
                                    Layout.fillWidth: true
                                    text: app.trustOnboarding
                                          ? app.trustOnboarding.remainingText : ""
                                    textFormat: Text.PlainText
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                }
                                Label {
                                    objectName: "trustOnboardingStatus"
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: app.trustOnboarding
                                           && app.trustOnboarding.step === "done"
                                           ? AppTheme.stormSuccess
                                           : AppTheme.stormText
                                    text: app.trustOnboarding
                                          ? app.trustOnboarding.statusText : ""
                                    textFormat: Text.PlainText
                                }
                                RowLayout {
                                    spacing: AppTheme.spacing8
                                    AppButton {
                                        objectName: "trustOnboardingVerifyButton"
                                        storm: true
                                        kind: "primary"
                                        size: "sm"
                                        visible: app.trustOnboarding
                                                 && app.trustOnboarding.nextAction === "verify"
                                        text: qsTr("Verify this session")
                                        onClicked: app.startOwnVerification()
                                    }
                                    AppButton {
                                        objectName: "trustOnboardingBackupButton"
                                        storm: true
                                        kind: "primary"
                                        size: "sm"
                                        visible: app.trustOnboarding
                                                 && app.trustOnboarding.nextAction === "backup"
                                        readonly property bool needsCrossSigning:
                                            app.cryptoHealth.crossSigningSetup === "not_set_up"
                                            || app.cryptoHealth.crossSigningSetup === "unconfirmed"
                                        text: qsTr("Set up recovery and backup")
                                        onClicked: {
                                            if (app.cryptoHealth.keyBackupAvailable
                                                    === CryptoHealthModel.No
                                                && !app.cryptoHealth.secretStorageAvailable
                                                && needsCrossSigning) {
                                                root.revealSearchResult({
                                                    section: "privacy",
                                                    anchor: "crossSigningSetupCard" })
                                            } else if (app.cryptoHealth.keyBackupAvailable
                                                       === CryptoHealthModel.No) {
                                                app.backup.runAction("create_backup")
                                            } else {
                                                root.revealSearchResult({
                                                    section: "privacy",
                                                    anchor: "recoveryInputField" })
                                            }
                                        }
                                    }
                                }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Verifying this session and having a "
                                               + "usable backup are separate. Neither "
                                               + "step is marked done until the "
                                               + "encryption state says so, and a "
                                               + "finished screen is not trust.")
                                }
                            }
                        }

                        SettingsCard {
                            objectName: "activityPauseCard"
                            ColumnLayout {
                                id: pauseCard
                                width: parent.width
                                spacing: AppTheme.spacing8
                                property bool wantPresence: true
                                property bool wantTyping: true
                                property bool wantActivity: true
                                property bool wantReceipts: true
                                Label {
                                    text: qsTr("Pause activity sharing")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    font.weight: AppTheme.weightStrong
                                }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("For a meeting or a screen share: "
                                               + "stop the selected activity for a "
                                               + "set time without changing your "
                                               + "long-term preferences.")
                                }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Presence, typing, receipts and "
                                               + "game/music are device settings, "
                                               + "so a pause covers this device. "
                                               + "A custom status is paused only "
                                               + "for the account it was started "
                                               + "on and comes back when you "
                                               + "return to that account.")
                                }
                                Label {
                                    objectName: "activityPauseState"
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: app.activityPause
                                           && app.activityPause.active
                                           ? AppTheme.bolt : AppTheme.stormText
                                    text: app.activityPause
                                          && app.activityPause.active
                                          ? app.activityPause.scopeText
                                            + " "
                                            + app.activityPause.remainingText
                                          : qsTr("Nothing is paused.")
                                    textFormat: Text.PlainText
                                }
                                RowLayout {
                                    visible: !(app.activityPause
                                               && app.activityPause.active)
                                    spacing: AppTheme.spacing8
                                    SettingsCheckBox {
                                        objectName: "pausePresenceCheck"
                                        text: qsTr("Online status")
                                        checked: pauseCard.wantPresence
                                        onToggled: pauseCard.wantPresence = checked
                                    }
                                    SettingsCheckBox {
                                        objectName: "pauseTypingCheck"
                                        text: qsTr("Typing")
                                        checked: pauseCard.wantTyping
                                        onToggled: pauseCard.wantTyping = checked
                                    }
                                    SettingsCheckBox {
                                        objectName: "pauseActivityCheck"
                                        text: qsTr("Game and music")
                                        checked: pauseCard.wantActivity
                                        onToggled: pauseCard.wantActivity = checked
                                    }
                                    SettingsCheckBox {
                                        objectName: "pauseReceiptsCheck"
                                        text: qsTr("Public receipts")
                                        checked: pauseCard.wantReceipts
                                        onToggled: pauseCard.wantReceipts = checked
                                    }
                                }
                                RowLayout {
                                    visible: !(app.activityPause
                                               && app.activityPause.active)
                                    spacing: AppTheme.spacing8
                                    AppButton {
                                        objectName: "pauseActivityButton"
                                        storm: true
                                        kind: "primary"
                                        size: "sm"
                                        text: qsTr("Pause for 1 hour")
                                        onClicked: {
                                            var scopes = []
                                            if (pauseCard.wantPresence)
                                                scopes.push("presence")
                                            if (pauseCard.wantTyping)
                                                scopes.push("typing")
                                            if (pauseCard.wantActivity)
                                                scopes.push("activity")
                                            if (pauseCard.wantReceipts)
                                                scopes.push("receipts")
                                            app.activityPause.pauseFor(60, scopes)
                                        }
                                    }
                                    AppButton {
                                        objectName: "pauseActivity15Button"
                                        storm: true
                                        size: "sm"
                                        text: qsTr("15 minutes")
                                        onClicked: {
                                            var scopes = []
                                            if (pauseCard.wantPresence)
                                                scopes.push("presence")
                                            if (pauseCard.wantTyping)
                                                scopes.push("typing")
                                            if (pauseCard.wantActivity)
                                                scopes.push("activity")
                                            if (pauseCard.wantReceipts)
                                                scopes.push("receipts")
                                            app.activityPause.pauseFor(15, scopes)
                                        }
                                    }
                                    Item { Layout.fillWidth: true }
                                    AppButton {
                                        objectName: "resumeActivityButton"
                                        storm: true
                                        kind: "danger"
                                        size: "sm"
                                        visible: app.activityPause
                                                 && app.activityPause.active
                                        text: qsTr("Resume now")
                                        onClicked: app.activityPause.resumeNow()
                                    }
                                }
                                Label {
                                    objectName: "activityPauseAudience"
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: app.activityPause
                                          ? app.activityPause.audienceText : ""
                                    textFormat: Text.PlainText
                                }
                            }
                        }

                        SettingsCard {
                            objectName: "workspacePresetCard"
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8
                                Label {
                                    text: qsTr("Workspace label")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    font.weight: AppTheme.weightStrong
                                }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("A local name and colour for this "
                                               + "account's workspace, shown when "
                                               + "you switch. It is a label, not "
                                               + "another account: it does not "
                                               + "isolate data and moves no "
                                               + "secret or draft between "
                                               + "accounts.")
                                }
                                RowLayout {
                                    Layout.fillWidth: true
                                    spacing: AppTheme.spacing8
                                    AppTextField {
                                        id: workspaceNameField
                                        objectName: "workspaceNameField"
                                        Layout.fillWidth: true
                                        placeholderText: qsTr("e.g. Work")
                                        text: app.workspacePresets
                                              ? app.workspacePresets.displayNameFor(
                                                    app.settings.userId) : ""
                                        onEditingFinished: app.workspacePresets.setPreset(
                                            app.settings.userId, text,
                                            workspaceAccentCombo.currentValue)
                                    }
                                    AppComboBox {
                                        id: workspaceAccentCombo
                                        objectName: "workspaceAccentCombo"
                                        Layout.preferredWidth: 140
                                        textRole: "label"
                                        valueRole: "value"
                                        model: [
                                            { label: qsTr("No colour"), value: "" },
                                            { label: qsTr("Bolt"), value: "bolt" },
                                            { label: qsTr("Green"), value: "green" },
                                            { label: qsTr("Violet"), value: "violet" },
                                            { label: qsTr("Orange"), value: "orange" },
                                            { label: qsTr("Red"), value: "red" },
                                            { label: qsTr("Blue"), value: "blue" },
                                        ]
                                        Component.onCompleted: syncToValue(
                                            app.workspacePresets
                                            ? app.workspacePresets.accentFor(
                                                  app.settings.userId) : "")
                                        onActivated: app.workspacePresets.setPreset(
                                            app.settings.userId,
                                            workspaceNameField.text,
                                            currentValue)
                                    }
                                    AppButton {
                                        objectName: "workspaceClearButton"
                                        storm: true
                                        size: "sm"
                                        text: qsTr("Clear")
                                        onClicked: {
                                            app.workspacePresets.clearPreset(
                                                app.settings.userId)
                                            workspaceNameField.text = ""
                                            workspaceAccentCombo.syncToValue("")
                                        }
                                    }
                                }
                            }
                        }

                        RecoveryCenterSection {
                            Layout.fillWidth: true
                            onNavigateRequested: function(sectionKey, anchor) {
                                root.revealSearchResult({
                                    section: sectionKey, anchor: anchor })
                            }
                        }

                        SettingsCard {
                            objectName: "privacyStorageFactsCard"
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8
                                Label {
                                    font.pixelSize: AppTheme.textBody
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    text: qsTr("Secret backend: %1").arg(app.settings.secretBackendName)
                                }
                                Label {
                                    font.pixelSize: AppTheme.textBody
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    visible: app.settings.secretsAreSecure
                                    color: AppTheme.stormSuccess
                                    text: qsTr("Access tokens are stored in the system credential store: %1. Logout clears them.")
                                              .arg(app.settings.secretBackendName)
                                }
                                Label {
                                    font.pixelSize: AppTheme.textBody
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    visible: !app.settings.secretsAreSecure
                                    color: AppTheme.stormDanger
                                    text: app.settings.secretsArePortable
                                          ? qsTr("Portable mode: access tokens are encrypted inside this portable folder, with the key stored beside them, so anyone who copies the folder can use your session. Keep the folder private.")
                                          : (Qt.platform.os === "osx"
                                           || Qt.platform.os === "windows")
                                          ? qsTr("Insecure fallback active: access tokens are stored in the application's settings file (plaintext) because the system credential store could not be used. Restart to try again.")
                                          : qsTr("Insecure fallback active: access tokens are stored in QSettings (plaintext). Install a Secret Service provider (e.g. gnome-keyring, KWallet with libsecret support) and restart to enable secure storage.")
                                }
                                Label {
                                    font.pixelSize: AppTheme.textBody
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    text: qsTr("Crypto backend: %1").arg(app.crypto.backendDescription)
                                }
                                Label {
                                    font.pixelSize: AppTheme.textBody
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: app.crypto.supportsE2ee ? AppTheme.stormSuccess : AppTheme.stormTextMuted
                                    text: qsTr("E2EE status: %1").arg(app.crypto.statusString)
                                }
                            }
                        }

                        SettingsCard {
                            visible: app.backendName === "rust"
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8
                                RowLayout {
                                    Layout.fillWidth: true
                                    Label {
                                        text: qsTr("Security status")
                                        color: AppTheme.stormTextSecondary
                                        font.pixelSize: AppTheme.settingsOptionSize
                                        font.weight: AppTheme.weightStrong
                                    }
                                    Item { Layout.fillWidth: true }
                                    Label {
                                        objectName: "cryptoHealthRefresh"
                                        text: qsTr("Refresh")
                                        color: AppTheme.stormLink
                                        font.pixelSize: AppTheme.settingsOptionSize
                                        font.underline: true
                                        MouseArea {
                                            anchors.fill: parent
                                            cursorShape: Qt.PointingHandCursor
                                            onClicked: app.refreshCryptoHealth()
                                        }
                                    }
                                }
                                Label {
                                    font.pixelSize: AppTheme.textBody
                                    objectName: "cryptoHealthSummary"
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormText
                                    text: app.cryptoHealth.statusSummary
                                }
                                RowLayout {
                                    objectName: "cryptoBootstrapStatus"
                                    visible: app.cryptoBootstrap.active
                                    Layout.fillWidth: true
                                    spacing: AppTheme.spacing8
                                    AppBusyIndicator {
                                        size: 14
                                        color: AppTheme.bolt
                                        visible: running
                                        running: app.cryptoBootstrap.phase
                                                     === CryptoBootstrapModel.WaitingForKeys
                                                 || app.cryptoBootstrap.phase
                                                     === CryptoBootstrapModel.SecretsPending
                                                 || app.cryptoBootstrap.phase
                                                     === CryptoBootstrapModel.SecretReceived
                                                 || app.cryptoBootstrap.phase
                                                     === CryptoBootstrapModel.RestoringHistory
                                    }
                                    Label {
                                        Layout.fillWidth: true
                                        wrapMode: Text.WordWrap
                                        lineHeight: AppTheme.lineHeightBody
                                        lineHeightMode: Text.ProportionalHeight
                                        color: app.cryptoBootstrap.phase
                                                   === CryptoBootstrapModel.Ready
                                               ? AppTheme.stormSuccess
                                               : app.cryptoBootstrap.needsRecoveryKey
                                                 ? AppTheme.bolt
                                                 : AppTheme.stormText
                                        font.pixelSize: AppTheme.settingsOptionSize
                                        text: app.cryptoBootstrap.statusMessage
                                        textFormat: Text.PlainText
                                        Accessible.role: Accessible.StaticText
                                        Accessible.name: text
                                    }
                                }
                                AppButton {
                                    storm: true
                                    objectName: "requestKeysAgain"
                                    visible: app.cryptoBootstrap.canRequestKeys
                                    enabled: app.loggedIn
                                    text: qsTr("Request keys again")
                                    Accessible.name: text
                                    onClicked: app.requestEncryptionKeys()
                                }
                                readonly property bool verifyAgainOffered:
                                    app.cryptoBootstrap.phase
                                        === CryptoBootstrapModel.IdentityIncomplete
                                    || app.cryptoBootstrap.phase
                                        === CryptoBootstrapModel.ManualRecoveryRequired
                                AppButton {
                                    storm: true
                                    objectName: "verifyAgainForKeys"
                                    visible: parent.verifyAgainOffered
                                    enabled: app.loggedIn
                                             && (!app.verificationActive
                                                 || app.verificationState === "done"
                                                 || app.verificationState === "cancelled"
                                                 || app.verificationState.indexOf("failed") === 0)
                                    text: app.cryptoBootstrap.phase
                                              === CryptoBootstrapModel.IdentityIncomplete
                                          ? qsTr("Verify this session again")
                                          : qsTr("Verify another session to request keys")
                                    Accessible.name: text
                                    onClicked: {
                                        root.section = "sessions"
                                        app.startOwnVerification()
                                    }
                                }
                                AppButton {
                                    storm: true
                                    objectName: "verifyAgainWithRecoveryKey"
                                    visible: parent.verifyAgainOffered
                                             && app.sessionTrustState !== "Verified"
                                    enabled: app.loggedIn
                                    text: qsTr("Use recovery key instead")
                                    Accessible.name: text
                                    onClicked: healthRecoveryEntry.visible
                                               = !healthRecoveryEntry.visible
                                }
                                RecoveryKeyEntry {
                                    id: healthRecoveryEntry
                                    objectName: "healthRecoveryEntry"
                                    Layout.fillWidth: true
                                    visible: false
                                    fieldObjectName: "healthRecoveryField"
                                    buttonText: qsTr("Use recovery key")
                                }
                                Label {
                                    font.pixelSize: AppTheme.textBody
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    text: {
                                        var device = app.cryptoHealth.currentDeviceVerified
                                        var deviceText = device === CryptoHealthModel.Yes
                                            ? qsTr("Yes")
                                            : device === CryptoHealthModel.No
                                              ? qsTr("No") : qsTr("Unknown")
                                        return qsTr("Current session verified: %1").arg(deviceText)
                                    }
                                }
                                Label {
                                    font.pixelSize: AppTheme.textBody
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    text: app.cryptoHealth.crossSigningReady
                                          ? qsTr("Cross-signing: ready")
                                          : app.cryptoHealth.crossSigningAvailable
                                            ? qsTr("Cross-signing: not complete on this session")
                                            : qsTr("Cross-signing: not set up")
                                }
                                Label {
                                    font.pixelSize: AppTheme.textBody
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    text: app.cryptoHealth.keyBackupUsable
                                          ? qsTr("Key backup: active on this session")
                                          : app.cryptoHealth.keyBackupAvailable === CryptoHealthModel.Yes
                                            ? qsTr("Key backup: exists, but this session cannot use it yet")
                                            : app.cryptoHealth.keyBackupAvailable === CryptoHealthModel.No
                                              ? qsTr("Key backup: none found")
                                              : qsTr("Key backup: checking…")
                                }
                                Label {
                                    font.pixelSize: AppTheme.textBody
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    text: app.cryptoHealth.recoveryAvailable
                                          ? qsTr("Recovery: set up")
                                          : app.cryptoHealth.recoveryRequired
                                            ? qsTr("Recovery: set up, but secrets are missing here")
                                            : qsTr("Recovery: not set up")
                                }
                                Label {
                                    font.pixelSize: AppTheme.textBody
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    text: app.cryptoHealth.cryptoSyncing
                                          ? qsTr("Encryption sync: active")
                                          : app.cryptoHealth.cryptoReady
                                            ? qsTr("Encryption sync: ready")
                                            : qsTr("Encryption sync: waiting")
                                }
                                AbstractButton {
                                    id: recoveryDiagnosticsToggle
                                    objectName: "recoveryDiagnosticsToggle"
                                    visible: app.cryptoBootstrap.active
                                    Layout.fillWidth: true
                                    implicitHeight: 28
                                    hoverEnabled: true
                                    focusPolicy: Qt.TabFocus
                                    Accessible.role: Accessible.Button
                                    Accessible.name: root.showRecoveryDiagnostics
                                        ? qsTr("Hide recovery diagnostics")
                                        : qsTr("Recovery diagnostics")
                                    onClicked: root.showRecoveryDiagnostics
                                        = !root.showRecoveryDiagnostics
                                    contentItem: RowLayout {
                                        spacing: AppTheme.spacing4
                                        Label {
                                            text: root.showRecoveryDiagnostics
                                                  ? qsTr("Hide recovery diagnostics")
                                                  : qsTr("Recovery diagnostics")
                                            color: AppTheme.stormLink
                                            font.pixelSize: AppTheme.settingsOptionSize
                                        }
                                        Icon {
                                            name: "expand_more"
                                            size: 16
                                            color: AppTheme.stormLink
                                            rotation: root.showRecoveryDiagnostics ? 180 : 0
                                            Behavior on rotation {
                                                enabled: !AppTheme.reducedMotion
                                                NumberAnimation { duration: 120 }
                                            }
                                        }
                                        Item { Layout.fillWidth: true }
                                    }
                                    background: Rectangle {
                                        radius: AppTheme.radiusMd
                                        color: (recoveryDiagnosticsToggle.hovered
                                                || recoveryDiagnosticsToggle.down)
                                               ? Qt.alpha(AppTheme.stormSelection, 0.55)
                                               : "transparent"
                                    }
                                    Rectangle {
                                        anchors.fill: parent
                                        anchors.margins: -4
                                        radius: AppTheme.radiusMd + 4
                                        color: "transparent"
                                        border.width: 2
                                        border.color: AppTheme.bolt
                                        visible: recoveryDiagnosticsToggle.visualFocus
                                    }
                                }
                                ColumnLayout {
                                    objectName: "recoveryDiagnostics"
                                    visible: root.showRecoveryDiagnostics
                                             && app.cryptoBootstrap.active
                                    Layout.fillWidth: true
                                    spacing: AppTheme.spacing4
                                    Label {
                                        Layout.fillWidth: true
                                        color: AppTheme.stormTextMuted
                                        font.pixelSize: AppTheme.settingsOptionSize
                                        text: qsTr("Own identity: %1").arg(
                                            app.cryptoBootstrap.ownIdentity === "verified"
                                                ? qsTr("verified")
                                                : app.cryptoBootstrap.ownIdentity === "unverified"
                                                  ? qsTr("not verified on this session")
                                                  : qsTr("not checked yet"))
                                    }
                                    Label {
                                        Layout.fillWidth: true
                                        color: AppTheme.stormTextMuted
                                        font.pixelSize: AppTheme.settingsOptionSize
                                        text: qsTr("Cross-signing private keys: %1").arg(
                                            app.cryptoBootstrap.crossSigningSecrets === "complete"
                                                ? qsTr("present")
                                                : app.cryptoBootstrap.crossSigningSecrets === "incomplete"
                                                  ? qsTr("missing on this session")
                                                  : qsTr("not checked yet"))
                                    }
                                    Label {
                                        Layout.fillWidth: true
                                        color: AppTheme.stormTextMuted
                                        font.pixelSize: AppTheme.settingsOptionSize
                                        text: {
                                            var s = app.cryptoBootstrap.requestState
                                            var label = s === "requested"
                                                ? qsTr("sent")
                                                : s === "already_pending"
                                                  ? qsTr("pending")
                                                  : s === "none_missing"
                                                    ? qsTr("nothing missing")
                                                    : s === "identity_unverified"
                                                      ? qsTr("blocked — identity not verified")
                                                      : s === "no_eligible_devices"
                                                        ? qsTr("no verified session to ask")
                                                        : s === "unavailable"
                                                          ? qsTr("could not be created")
                                                          : qsTr("not sent yet")
                                            return qsTr("Secret request: %1 (%n attempt(s))",
                                                        "",
                                                        app.cryptoBootstrap.requestAttempts)
                                                .arg(label)
                                        }
                                    }
                                    Label {
                                        Layout.fillWidth: true
                                        color: AppTheme.stormTextMuted
                                        font.pixelSize: AppTheme.settingsOptionSize
                                        visible: app.cryptoBootstrap.requestAttempts > 0
                                        text: qsTr("Verified sessions available: %1")
                                            .arg(app.cryptoBootstrap.eligibleDevices)
                                    }
                                    Label {
                                        Layout.fillWidth: true
                                        color: AppTheme.stormTextMuted
                                        font.pixelSize: AppTheme.settingsOptionSize
                                        text: qsTr("Backup key usable: %1").arg(
                                            app.cryptoHealth.keyBackupUsable
                                                ? qsTr("yes") : qsTr("no"))
                                    }
                                    Label {
                                        Layout.fillWidth: true
                                        color: AppTheme.stormTextMuted
                                        font.pixelSize: AppTheme.settingsOptionSize
                                        visible: app.cryptoBootstrap.keysReceived > 0
                                        text: qsTr("Room keys imported: %1")
                                            .arg(app.cryptoBootstrap.keysReceived)
                                    }
                                }
                            }
                        }

                        }
                    }

                    Label {
                        visible: root.section === "sessions"
                        text: qsTr("Sessions")
                        color: AppTheme.settingsHeading
                        font.pixelSize: AppTheme.textTitle
                        font.weight: AppTheme.weightBold
                    }
                    Label {
                        objectName: "sessionsHeading"
                        visible: root.section === "sessions"
                        Layout.fillWidth: true
                        Layout.topMargin: -AppTheme.spacing4
                        text: qsTr("This account's Matrix sessions and device "
                                   + "verification.")
                        color: AppTheme.stormTextMuted
                        font.pixelSize: AppTheme.settingsOptionSize
                        wrapMode: Text.WordWrap
                        lineHeight: AppTheme.lineHeightBody
                        lineHeightMode: Text.ProportionalHeight
                    }
                    Loader {
                        Layout.fillWidth: true
                        Layout.topMargin: -AppTheme.spacing4
                        active: root.sectionLive("sessions")
                        asynchronous: root.section !== "sessions"
                        visible: root.section === "sessions"
                        sourceComponent: ColumnLayout {
                        Layout.fillWidth: true
                        spacing: AppTheme.spacing12
                        onVisibleChanged: {
                            if (visible && app.backendName === "rust")
                                app.refreshSessionDevices()
                        }

                        SettingsCard {
                            visible: app.qrLogin && app.qrLogin.available
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8
                                MenuSectionLabel {
                                    text: qsTr("Sign in another device")
                                }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Use a code instead of a "
                                               + "password. The new device is "
                                               + "signed in and verified in "
                                               + "one step, so it can read "
                                               + "your existing encrypted "
                                               + "conversations immediately.")
                                }
                                AppButton {
                                    objectName: "qrLoginOpenButton"
                                    text: qsTr("Sign in another device…")
                                    onClicked: qrLoginDialog.openDialog()
                                }
                            }
                        }

                        Rectangle {
                            objectName: "crossSigningDetailCard"
                            Layout.fillWidth: true
                            visible: app.cryptoHealth
                                     && app.cryptoHealth.cryptoSupported
                            radius: AppTheme.radiusMd
                            color: AppTheme.stormInset
                            border.color: AppTheme.stormBorder
                            border.width: 1
                            implicitHeight: crossSigningCol.implicitHeight
                                            + AppTheme.spacing16 * 2
                            ColumnLayout {
                                id: crossSigningCol
                                anchors.fill: parent
                                anchors.margins: AppTheme.spacing16
                                spacing: AppTheme.spacing6
                                MenuSectionLabel { text: qsTr("Cross-signing") }
                                Repeater {
                                    model: [
                                        { label: qsTr("Master key"),
                                          ok: app.cryptoHealth.hasMasterKey },
                                        { label: qsTr("Self-signing key"),
                                          ok: app.cryptoHealth.hasSelfSigningKey },
                                        { label: qsTr("User-signing key"),
                                          ok: app.cryptoHealth.hasUserSigningKey },
                                        { label: qsTr("This session verified"),
                                          ok: app.cryptoHealth.currentDeviceVerified
                                              === CryptoHealthModel.Yes },
                                        { label: qsTr("Secrets recoverable (secret storage)"),
                                          ok: app.cryptoHealth.secretStorageAvailable }
                                    ]
                                    delegate: RowLayout {
                                        required property var modelData
                                        Layout.fillWidth: true
                                        spacing: AppTheme.spacing8
                                        Label {
                                            Layout.fillWidth: true
                                            text: modelData.label
                                            textFormat: Text.PlainText
                                            color: AppTheme.stormText
                                            font.pixelSize: AppTheme.settingsOptionSize
                                        }
                                        StatusChip {
                                            storm: true
                                            label: modelData.ok ? qsTr("Available")
                                                                : qsTr("Missing")
                                            tone: modelData.ok ? "success" : "neutral"
                                        }
                                    }
                                }
                            }
                        }

                        Rectangle {
                            id: backupCard
                            objectName: "backupManagementCard"
                            Component.onDestruction: root.backupCardRef = null
                            Layout.fillWidth: true
                            visible: app.cryptoHealth
                                     && app.cryptoHealth.cryptoSupported
                                     && app.backup
                            radius: AppTheme.radiusMd
                            color: AppTheme.stormInset
                            border.color: AppTheme.stormBorder
                            border.width: 1
                            implicitHeight: backupCol.implicitHeight
                                            + AppTheme.spacing16 * 2
                            property string pendingConfirm: ""
                            readonly property bool shown: root.visible
                            onShownChanged: if (shown && app.backup) app.backup.requestProgress()
                            Component.onCompleted: {
                                root.backupCardRef = backupCard
                                if (root.visible && app.backup)
                                    app.backup.requestProgress()
                            }
                            ColumnLayout {
                                id: backupCol
                                anchors.fill: parent
                                anchors.margins: AppTheme.spacing16
                                spacing: AppTheme.spacing8
                                MenuSectionLabel { text: qsTr("Key backup") }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormText
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    text: {
                                        var h = app.cryptoHealth
                                        if (h.keyBackupAvailable === CryptoHealthModel.Unknown)
                                            return qsTr("Lightning could not check whether this "
                                                        + "account has a key backup. Nothing has "
                                                        + "been ruled out.")
                                        if (h.keyBackupAvailable === CryptoHealthModel.No)
                                            return qsTr("No key backup exists for this account.")
                                        if (h.keyBackupUsable)
                                            return qsTr("Backup active — this session can use it (%1).")
                                                       .arg(root.backupStateText(h.keyBackupState))
                                        return qsTr("A backup exists but this session cannot use it yet (%1). Restore with your recovery key first.")
                                                   .arg(root.backupStateText(h.keyBackupState))
                                    }
                                }
                                Label {
                                    Layout.fillWidth: true
                                    visible: app.backup.uploadState.length > 0
                                             && app.backup.uploadState !== "unknown"
                                    color: AppTheme.stormTextMuted
                                    font.family: AppTheme.monoFont
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: app.backup.uploadState === "uploading"
                                          ? qsTr("Uploading room keys: %1 of %2")
                                                .arg(app.backup.backedUp).arg(app.backup.total)
                                          : qsTr("Upload: %1 · backup: %2")
                                                .arg(root.backupStateText(app.backup.uploadState))
                                                .arg(root.backupStateText(app.backup.backupState))
                                }
                                Label {
                                    Layout.fillWidth: true
                                    visible: app.backup.error.length > 0
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormDanger
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    text: app.backup.error
                                }
                                Label {
                                    Layout.fillWidth: true
                                    visible: app.backup.savedRecoveryKeyPending
                                             && app.backup.recoveryKey.length === 0
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormDanger
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    text: qsTr("Lightning has not recorded that you saved the new recovery key. Only confirm if you have a copy of that key.")
                                }
                                AppButton {
                                    visible: app.backup.savedRecoveryKeyPending
                                             && app.backup.recoveryKey.length === 0
                                    enabled: !app.backup.busy
                                    storm: true
                                    kind: "primary"
                                    size: "sm"
                                    text: qsTr("I have saved it")
                                    onClicked: app.backup.acknowledgeSavedRecoveryKey()
                                }
                                Rectangle {
                                    Layout.fillWidth: true
                                    visible: app.backup.recoveryKey.length > 0
                                    radius: AppTheme.radiusTile
                                    color: AppTheme.stormCanvas
                                    border.color: AppTheme.stormBorderStrong
                                    border.width: 1
                                    implicitHeight: keyCol.implicitHeight + AppTheme.spacing12 * 2
                                    ColumnLayout {
                                        id: keyCol
                                        anchors.fill: parent
                                        anchors.margins: AppTheme.spacing12
                                        spacing: AppTheme.spacing6
                                        Label {
                                            Layout.fillWidth: true
                                            wrapMode: Text.WordWrap
                                            lineHeight: AppTheme.lineHeightBody
                                            lineHeightMode: Text.ProportionalHeight
                                            color: AppTheme.stormText
                                            font.pixelSize: AppTheme.settingsOptionSize
                                            font.weight: AppTheme.weightStrong
                                            text: qsTr("Your new recovery key. Write it down now: Lightning does not keep it, and it will not be shown again once you leave this card.")
                                        }
                                        TextEdit {
                                            id: backupRecoveryKeyText
                                            objectName: "backupRecoveryKeyText"
                                            Layout.fillWidth: true
                                            readOnly: true
                                            selectByMouse: true
                                            wrapMode: TextEdit.Wrap
                                            color: AppTheme.stormText
                                            font.family: AppTheme.monoFont
                                            font.pixelSize: AppTheme.settingsOptionSize
                                            text: app.backup.recoveryKey
                                            Keys.onPressed: (event) => {
                                                if (!event.matches(StandardKey.Copy))
                                                    return
                                                if (backupRecoveryKeyText.selectedText.length > 0) {
                                                    backupRecoveryKeyText.copy()
                                                    if (typeof app !== "undefined"
                                                            && typeof app.noteClipboardCopy === "function")
                                                        app.noteClipboardCopy()
                                                }
                                                event.accepted = true
                                            }
                                        }
                                        RowLayout {
                                            Item { Layout.fillWidth: true }
                                            AppButton {
                                                storm: true
                                                kind: "primary"
                                                size: "sm"
                                                text: qsTr("I have saved it")
                                                onClicked: app.backup.acknowledgeSavedRecoveryKey()
                                            }
                                        }
                                    }
                                }
                                Label {
                                    Layout.fillWidth: true
                                    visible: backupCard.pendingConfirm.length > 0
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormDanger
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    text: backupCard.pendingConfirm === "reset_key"
                                          ? qsTr("Resetting creates a NEW recovery key and the old one stops working — anything currently recoverable only with the old key is gone. Press again to confirm.")
                                          : backupCard.pendingConfirm === "disable_and_delete"
                                            ? qsTr("Deleting the backup removes every room key stored on the server. Keys only in this session stay here; keys only in the backup are gone. Press again to confirm.")
                                            : qsTr("Disabling recovery removes secret storage and the backup from the server. Press again to confirm.")
                                }
                                Flow {
                                    Layout.fillWidth: true
                                    spacing: AppTheme.spacing8
                                    AppButton {
                                        objectName: "backupEnableButton"
                                        visible: app.cryptoHealth.keyBackupAvailable === CryptoHealthModel.No
                                                 && !app.cryptoHealth.secretStorageAvailable
                                        storm: true
                                        kind: "primary"
                                        size: "sm"
                                        enabled: !app.backup.busy
                                        // Recovery created while the account has no
                                        // cross-signing identity would leave no
                                        // identity keys in it, so a recovery key
                                        // could never verify a new session. That
                                        // case goes through the cross-signing
                                        // setup first (it also creates the
                                        // recovery key); its password prompt
                                        // lives on that page.
                                        readonly property bool needsCrossSigning:
                                            app.cryptoHealth.crossSigningSetup === "not_set_up"
                                            || app.cryptoHealth.crossSigningSetup === "unconfirmed"
                                        text: app.backup.busy && app.backup.lastAction === "enable"
                                              ? qsTr("Setting up…")
                                              : needsCrossSigning
                                                ? qsTr("Set up cross-signing and recovery…")
                                                : qsTr("Set up recovery and backup")
                                        onClicked: {
                                            if (needsCrossSigning) {
                                                root.section = "privacy"
                                                Qt.callLater(function () {
                                                    root.revealSearchResult({
                                                        section: "privacy",
                                                        anchor: "crossSigningSetupCard" })
                                                })
                                            }
                                            else
                                                app.backup.runAction("enable")
                                        }
                                    }
                                    AppButton {
                                        objectName: "backupCreateButton"
                                        visible: app.cryptoHealth.keyBackupAvailable === CryptoHealthModel.No
                                                 && app.cryptoHealth.secretStorageAvailable
                                        storm: true
                                        kind: "primary"
                                        size: "sm"
                                        enabled: !app.backup.busy
                                        text: qsTr("Create backup")
                                        onClicked: app.backup.runAction("create_backup")
                                    }
                                    AppButton {
                                        objectName: "backupResetKeyButton"
                                        visible: app.cryptoHealth.secretStorageAvailable
                                                 && app.cryptoHealth.crossSigningReady
                                                 && app.cryptoHealth.currentDeviceVerified
                                                    === CryptoHealthModel.Yes
                                        storm: true
                                        kind: backupCard.pendingConfirm === "reset_key" ? "danger" : "secondary"
                                        size: "sm"
                                        enabled: !app.backup.busy
                                        text: qsTr("New recovery key")
                                        onClicked: {
                                            if (backupCard.pendingConfirm === "reset_key") {
                                                backupCard.pendingConfirm = ""
                                                app.backup.runAction("reset_key")
                                            } else {
                                                backupCard.pendingConfirm = "reset_key"
                                            }
                                        }
                                    }
                                    AppButton {
                                        objectName: "backupDeleteButton"
                                        visible: app.cryptoHealth.keyBackupAvailable === CryptoHealthModel.Yes
                                        storm: true
                                        kind: "danger"
                                        size: "sm"
                                        enabled: !app.backup.busy
                                        text: qsTr("Delete backup")
                                        onClicked: {
                                            if (backupCard.pendingConfirm === "disable_and_delete") {
                                                backupCard.pendingConfirm = ""
                                                app.backup.runAction("disable_and_delete")
                                            } else {
                                                backupCard.pendingConfirm = "disable_and_delete"
                                            }
                                        }
                                    }
                                    AppButton {
                                        visible: backupCard.pendingConfirm.length > 0
                                        storm: true
                                        kind: "ghost"
                                        size: "sm"
                                        text: qsTr("Cancel")
                                        onClicked: backupCard.pendingConfirm = ""
                                    }
                                }
                            }
                        }

                        TrustCard {
                            id: sessionsTrustCard
                            objectName: "sessionsTrustCard"
                            Layout.fillWidth: true
                            visible: app.cryptoHealth
                                     && app.cryptoHealth.cryptoSupported
                            property var accountRecord: ({})
                            function refreshAccountRecord() {
                                accountRecord =
                                    (app.accounts && app.accounts.activeUserId)
                                    ? app.accounts.account(app.accounts.activeUserId)
                                    : ({})
                            }
                            Component.onCompleted: refreshAccountRecord()
                            Connections {
                                target: app.accounts
                                function onAccountsChanged() {
                                    sessionsTrustCard.refreshAccountRecord()
                                }
                                function onActiveUserIdChanged() {
                                    sessionsTrustCard.refreshAccountRecord()
                                }
                            }
                            readonly property bool devicesVerified:
                                app.sessionDevicesFailed
                                || app.sessionDevicesLoading
                                ? false
                                : app.sessionDevices.length > 0
                                  // `trusted` is the SDK's own answer per row
                                  // (crossSigned for this session, whose
                                  // is_verified() is a constant true; verified
                                  // for the others, whose signature alone is
                                  // not trust).
                                  ? app.sessionDevices.every(
                                        d => d.trusted === true)
                                  : app.cryptoHealth.currentDeviceVerified
                                    === CryptoHealthModel.Yes
                            readonly property var chainSteps: [
                                { label: qsTr("IDENTITY"), iconName: "person",
                                  complete: app.cryptoHealth.ownIdentityVerified
                                            === CryptoHealthModel.Yes },
                                { label: qsTr("%1 DEVICES")
                                        .arg(app.sessionDevices.length),
                                  iconName: "devices",
                                  complete: devicesVerified },
                                { label: qsTr("CROSS-SIGN"), iconName: "key",
                                  complete: app.cryptoHealth.crossSigningReady
                                            === true }
                            ]
                            displayName: accountRecord
                                         && accountRecord.displayName
                                         ? accountRecord.displayName
                                         : (app.accounts
                                            ? app.accounts.activeUserId : "")
                            userId: app.accounts ? app.accounts.activeUserId
                                                 : ""
                            avatarMxc: accountRecord && accountRecord.avatarUrl
                                       ? accountRecord.avatarUrl : ""
                            steps: chainSteps
                            statusText: {
                                var complete = 0
                                for (var i = 0; i < chainSteps.length; ++i) {
                                    if (chainSteps[i].complete)
                                        ++complete
                                }
                                return qsTr("%1 of 3 checks complete")
                                       .arg(complete)
                            }
                            readonly property bool identityAvailable:
                                app.cryptoHealth.crossSigningSetup !== "not_set_up"
                                && app.cryptoHealth.crossSigningSetup !== "unconfirmed"
                            showVerify: !app.verificationActive
                                        && app.verificationState === ""
                                        && app.sessionTrustState !== "Verified"
                                        && identityAvailable
                            showRecoveryOption: app.backendName === "rust"
                                                && app.sessionTrustState !== "Verified"
                                                && identityAvailable
                            onVerifyRequested: app.startOwnVerification()
                            onRecoveryRequested: sessionsRecoveryCard.open
                                                 = !sessionsRecoveryCard.open
                        }
                        SettingsCard {
                            id: sessionsRecoveryCard
                            objectName: "sessionsRecoveryCard"
                            property bool open: false
                            visible: open
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Enter your recovery key or passphrase. It "
                                               + "restores your message keys, and if "
                                               + "your account's cross-signing keys are "
                                               + "stored with it, this session becomes "
                                               + "verified without another device.")
                                }
                                RecoveryKeyEntry {
                                    id: sessionsRecoveryEntry
                                    objectName: "sessionsRecoveryEntry"
                                    Layout.fillWidth: true
                                    fieldObjectName: "sessionsRecoveryField"
                                    buttonText: qsTr("Use recovery key")
                                }
                            }
                        }

                        SettingsCard {
                            visible: app.backendName === "rust"
                            ColumnLayout {
                                id: sessionsListCard
                                width: parent.width
                                spacing: AppTheme.spacing8

                                property string actionNotice: ""
                                property bool actionNoticeError: false
                                function currentDeviceId() {
                                    for (var i = 0; i < app.sessionDevices.length; ++i) {
                                        if (app.sessionDevices[i].isCurrent === true)
                                            return app.sessionDevices[i].deviceId
                                    }
                                    return ""
                                }
                                function signOutOne(deviceId) {
                                    actionNotice = ""
                                    if (app.activeAccountIsOAuth())
                                        app.uia.requestManagementUrl(deviceId)
                                    else
                                        app.uia.signOutDevices(
                                            [deviceId], currentDeviceId())
                                }
                                function signOutAllOthers() {
                                    actionNotice = ""
                                    if (app.activeAccountIsOAuth()) {
                                        app.uia.requestManagementUrl("")
                                        return
                                    }
                                    var ids = []
                                    for (var i = 0; i < app.sessionDevices.length; ++i) {
                                        var d = app.sessionDevices[i]
                                        if (d.isCurrent !== true)
                                            ids.push(d.deviceId)
                                    }
                                    app.uia.signOutDevices(ids, currentDeviceId())
                                }
                                Connections {
                                    target: app.uia
                                    function onSignOutFinished(ok, message) {
                                        sessionsListCard.actionNotice = message
                                        sessionsListCard.actionNoticeError = !ok
                                    }
                                    function onManagementUrlReady(url) {
                                        app.media.openWebUrl(url)
                                        sessionsListCard.actionNotice = qsTr(
                                            "Manage this in the account "
                                            + "page that just opened, then "
                                            + "press Refresh here.")
                                        sessionsListCard.actionNoticeError = false
                                    }
                                }
                                RowLayout {
                                    Layout.fillWidth: true
                                    RowLayout {
                                        spacing: AppTheme.spacing6
                                        Icon {
                                            name: "devices"
                                            size: 13
                                            color: AppTheme.stormTextFaint
                                        }
                                        MenuSectionLabel { text: qsTr("Sessions") }
                                    }
                                    Item { Layout.fillWidth: true }
                                    Label {
                                        objectName: "sessionDevicesRefresh"
                                        text: app.sessionDevicesLoading
                                              ? qsTr("Loading…") : qsTr("Refresh")
                                        color: AppTheme.stormLink
                                        font.pixelSize: AppTheme.settingsOptionSize
                                        font.underline: !app.sessionDevicesLoading
                                        MouseArea {
                                            anchors.fill: parent
                                            cursorShape: Qt.PointingHandCursor
                                            enabled: !app.sessionDevicesLoading
                                            onClicked: app.refreshSessionDevices()
                                        }
                                    }
                                }
                                Label {
                                    visible: app.sessionDevicesFailed
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormDanger
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    text: qsTr("The session list could not be loaded.")
                                }
                                Label {
                                    visible: !app.sessionDevicesFailed
                                             && !app.sessionDevicesLoading
                                             && app.sessionDevices.length === 0
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    text: qsTr("Press Refresh to load this account's sessions.")
                                }
                                SegmentedControl {
                                    id: sessionFilter
                                    objectName: "sessionFilter"
                                    storm: true
                                    dense: true
                                    model: [
                                        { value: "all", label: qsTr("All") },
                                        { value: "current", label: qsTr("Current") },
                                        { value: "verified", label: qsTr("Verified") },
                                        { value: "unverified", label: qsTr("Unverified") }
                                    ]
                                    current: "all"
                                    onActivated: (value) => current = value
                                }
                                Label {
                                    visible: app.sessionDeviceRenameError.length > 0
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormDanger
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    text: app.sessionDeviceRenameError
                                }
                                Repeater {
                                    model: {
                                        var all = app.sessionDevices
                                        var f = sessionFilter.current
                                        if (f === "all")
                                            return all
                                        var out = []
                                        for (var i = 0; i < all.length; ++i) {
                                            var d = all[i]
                                            if (f === "current" && d.isCurrent === true)
                                                out.push(d)
                                            else if (f === "verified" && d.trusted === true)
                                                out.push(d)
                                            else if (f === "unverified"
                                                     && d.hasCryptoIdentity === true
                                                     && d.trusted !== true)
                                                out.push(d)
                                        }
                                        return out
                                    }
                                    delegate: Rectangle {
                                        Layout.fillWidth: true
                                        radius: AppTheme.radiusTile
                                        color: AppTheme.stormInset
                                        border.width: 1
                                        border.color: modelData.isCurrent === true
                                                      ? AppTheme.stormBorderStrong
                                                      : AppTheme.stormBorder
                                        implicitHeight: sessionTileRow.implicitHeight
                                                        + AppTheme.spacing8 * 2

                                        RowLayout {
                                            id: sessionTileRow
                                            anchors.left: parent.left
                                            anchors.right: parent.right
                                            anchors.verticalCenter: parent.verticalCenter
                                            anchors.leftMargin: AppTheme.spacing8 + 2
                                            anchors.rightMargin: AppTheme.spacing8 + 2
                                            spacing: AppTheme.spacing8 + 2

                                            Rectangle {
                                                implicitWidth: 30
                                                implicitHeight: 30
                                                radius: AppTheme.radiusTile
                                                color: AppTheme.stormCanvas
                                                border.width: 1
                                                border.color: AppTheme.stormBorder
                                                Icon {
                                                    anchors.centerIn: parent
                                                    name: "devices"
                                                    size: 16
                                                    color: modelData.isCurrent === true
                                                           ? AppTheme.bolt
                                                           : AppTheme.stormTextSecondary
                                                }
                                            }

                                            ColumnLayout {
                                                Layout.fillWidth: true
                                                spacing: 2
                                                RowLayout {
                                                    Layout.fillWidth: true
                                                    spacing: AppTheme.spacing6
                                                    Label {
                                                        text: (modelData.displayName
                                                               && modelData.displayName.length > 0)
                                                              ? modelData.displayName
                                                              : modelData.deviceId
                                                        textFormat: Text.PlainText
                                                        color: AppTheme.stormText
                                                        font.pixelSize: AppTheme.settingsOptionSize
                                                        font.weight: AppTheme.weightStrong
                                                        elide: Label.ElideRight
                                                        Layout.fillWidth: true
                                                    }
                                                    StatusChip {
                                                        storm: true
                                                        visible: modelData.isCurrent === true
                                                        label: qsTr("This session")
                                                        tone: "accent"
                                                    }
                                                    StatusChip {
                                                        storm: true
                                                        label: modelData.trusted === true
                                                              ? qsTr("Verified")
                                                              : modelData.hasCryptoIdentity === true
                                                                ? qsTr("Not verified")
                                                                : qsTr("No encryption")
                                                        iconName: modelData.trusted === true
                                                                  ? "verified_user" : ""
                                                        tone: modelData.trusted === true
                                                              ? "success" : "neutral"
                                                    }
                                                }
                                                Label {
                                                    Layout.fillWidth: true
                                                    color: AppTheme.stormTextMuted
                                                    font.family: AppTheme.monoFont
                                                    font.pixelSize: AppTheme.settingsHintSize
                                                    elide: Label.ElideRight
                                                    text: {
                                                        var parts = [ modelData.deviceId ]
                                                        if (modelData.lastSeen
                                                            && !isNaN(modelData.lastSeen.getTime()))
                                                            parts.push(qsTr("last seen %1").arg(
                                                                Qt.locale(AppLocale.name).toString(modelData.lastSeen,
                                                                                  "d MMM yyyy hh:mm")))
                                                        if (modelData.lastSeenIp
                                                            && modelData.lastSeenIp.length > 0)
                                                            parts.push(modelData.lastSeenIp)
                                                        return parts.join(" · ")
                                                    }
                                                }
                                                RowLayout {
                                                    Layout.fillWidth: true
                                                    spacing: AppTheme.spacing8
                                                    Label {
                                                        objectName: "sessionVerification_"
                                                                    + modelData.deviceId
                                                        Layout.fillWidth: true
                                                        color: AppTheme.stormTextMuted
                                                        font.pixelSize: AppTheme.settingsHintSize
                                                        elide: Label.ElideRight
                                                        text: qsTr("Verification: %1")
                                                              .arg(root.sessionFactText("verification",
                                                                                        modelData.verificationState))
                                                    }
                                                    Label {
                                                        objectName: "sessionCrossSigning_"
                                                                    + modelData.deviceId
                                                        Layout.fillWidth: true
                                                        color: AppTheme.stormTextMuted
                                                        font.pixelSize: AppTheme.settingsHintSize
                                                        elide: Label.ElideRight
                                                        text: qsTr("Cross-signing: %1")
                                                              .arg(root.sessionFactText("crossSigning",
                                                                                        modelData.crossSigningState))
                                                    }
                                                    Label {
                                                        objectName: "sessionPolicyInclusion_"
                                                                    + modelData.deviceId
                                                        Layout.fillWidth: true
                                                        color: AppTheme.stormTextMuted
                                                        font.pixelSize: AppTheme.settingsHintSize
                                                        elide: Label.ElideRight
                                                        text: qsTr("Strict trust: %1")
                                                              .arg(root.sessionFactText("policy",
                                                                                        modelData.policyInclusionState))
                                                    }
                                                }
                                            }

                                            AppButton {
                                                objectName: "sessionRenameButton_"
                                                            + modelData.deviceId
                                                visible: !renameField.visible
                                                storm: true
                                                kind: "ghost"
                                                size: "sm"
                                                enabled: !app.sessionDeviceRenaming
                                                text: qsTr("Rename")
                                                Accessible.name:
                                                    qsTr("Rename session %1")
                                                        .arg(modelData.deviceId)
                                                onClicked: {
                                                    renameField.text =
                                                        modelData.displayName || ""
                                                    renameField.visible = true
                                                    renameField.forceActiveFocus()
                                                }
                                            }
                                            AppTextField {
                                                id: renameField
                                                objectName: "sessionRenameField_"
                                                            + modelData.deviceId
                                                visible: false
                                                storm: true
                                                Layout.preferredWidth: 160
                                                placeholderText: qsTr("Session name")
                                                onAccepted: {
                                                    if (text.trim().length > 0)
                                                        app.renameSessionDevice(
                                                            modelData.deviceId, text)
                                                    visible = false
                                                }
                                                onVisibleChanged: {
                                                    if (visible)
                                                        root.renamingSessionDeviceId = modelData.deviceId
                                                    else if (root.renamingSessionDeviceId === modelData.deviceId)
                                                        root.renamingSessionDeviceId = ""
                                                }
                                                Component.onDestruction: {
                                                    if (root.renamingSessionDeviceId === modelData.deviceId)
                                                        root.renamingSessionDeviceId = ""
                                                }
                                                Keys.onEscapePressed: function(event) {
                                                    event.accepted = true
                                                    visible = false
                                                }
                                            }
                                            AppButton {
                                                objectName: "sessionSignOutButton_"
                                                            + modelData.deviceId
                                                visible: modelData.isCurrent !== true
                                                         && app.uia.supported
                                                storm: true
                                                kind: "danger"
                                                implicitHeight: 26
                                                leftPadding: 10
                                                rightPadding: 10
                                                enabled: !app.uia.busy
                                                         && !app.uia.challengeActive
                                                text: qsTr("Sign out")
                                                Accessible.name:
                                                    qsTr("Sign out session %1")
                                                        .arg(modelData.deviceId)
                                                onClicked:
                                                    sessionsListCard.signOutOne(
                                                        modelData.deviceId)
                                            }
                                        }
                                    }
                                }
                                Label {
                                    visible: sessionsListCard.actionNotice.length > 0
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: sessionsListCard.actionNoticeError
                                           ? AppTheme.stormDanger
                                           : AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    text: sessionsListCard.actionNotice
                                    Accessible.name: text
                                }
                                AppButton {
                                    objectName: "signOutOtherSessionsButton"
                                    visible: app.uia.supported
                                             && app.sessionDevices.length > 1
                                    storm: true
                                    kind: "danger"
                                    Layout.alignment: Qt.AlignLeft
                                    enabled: !app.uia.busy
                                             && !app.uia.challengeActive
                                    text: qsTr("Sign out all other sessions")
                                    Accessible.name: text
                                    onClicked: sessionsListCard.signOutAllOthers()
                                }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    text: qsTr("Signing out a session may require "
                                               + "your account password. "
                                               + "Verification below always "
                                               + "requires explicit confirmation "
                                               + "on both sessions.")
                                }
                            }
                        }

                        SettingsCard {
                            visible: app.backendName === "rust"
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8

                                RowLayout {
                                    Layout.fillWidth: true
                                    spacing: AppTheme.spacing6
                                    Icon {
                                        name: "key"
                                        size: 13
                                        color: AppTheme.stormTextFaint
                                    }
                                    MenuSectionLabel {
                                        objectName: "currentSessionHeading"
                                        text: qsTr("Current session")
                                    }
                                    Item { Layout.fillWidth: true }
                                    StatusChip {
                                        storm: true
                                        label: root.trustStateText(app.sessionTrustState)
                                        iconName: app.sessionTrustState === "Verified"
                                                  ? "verified_user" : ""
                                        tone: app.sessionTrustState === "Verified"
                                              ? "success"
                                              : app.sessionTrustState === "Not verified"
                                                ? "danger" : "neutral"
                                    }
                                }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.family: AppTheme.monoFont
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Device ID: %1").arg(
                                        app.sessionDeviceId !== ""
                                            ? app.sessionDeviceId
                                            : (app.rustDeviceIdRedacted !== ""
                                                ? app.rustDeviceIdRedacted
                                                : qsTr("(not yet available)")))
                                }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    visible: app.sessionTrustState !== "Verified"
                                    text: qsTr(
                                        "Verify this session using another session already " +
                                        "signed in to this Matrix account, or with your " +
                                        "recovery key. Verifying with another session does " +
                                        "not import room keys — key import is a separate " +
                                        "action below.")
                                }
                                RowLayout {
                                    Layout.fillWidth: true
                                    spacing: AppTheme.spacing8
                                    visible: !app.verificationActive
                                            && app.verificationState === ""
                                            && !(app.cryptoHealth
                                                 && app.cryptoHealth.cryptoSupported)
                                    AppButton {
                                        storm: true
                                        text: app.sessionTrustState === "Verified"
                                            ? qsTr("Verify again")
                                            : qsTr("Verify this session")
                                        enabled: app.loggedIn
                                        onClicked: app.startOwnVerification()
                                    }
                                    AppButton {
                                        storm: true
                                        objectName: "plainVerifyRecoveryButton"
                                        kind: "ghost"
                                        visible: app.backendName === "rust"
                                                 && app.sessionTrustState !== "Verified"
                                        enabled: app.loggedIn
                                        text: qsTr("Use recovery key instead")
                                        Accessible.name: text
                                        onClicked: plainVerifyRecoveryEntry.visible
                                                   = !plainVerifyRecoveryEntry.visible
                                    }
                                    Label {
                                        font.pixelSize: AppTheme.textBody
                                        visible: app.sessionTrustState === "Verified"
                                        Layout.fillWidth: true
                                        color: AppTheme.stormSuccess
                                        text: qsTr("This Lightning session is verified through Matrix cross-signing.")
                                        wrapMode: Text.WordWrap
                                        lineHeight: AppTheme.lineHeightBody
                                        lineHeightMode: Text.ProportionalHeight
                                    }
                                    Item {
                                        visible: app.sessionTrustState !== "Verified"
                                        Layout.fillWidth: true
                                    }
                                }

                                RecoveryKeyEntry {
                                    id: plainVerifyRecoveryEntry
                                    objectName: "plainVerifyRecoveryEntry"
                                    Layout.fillWidth: true
                                    visible: false
                                    fieldObjectName: "plainVerifyRecoveryField"
                                    buttonText: qsTr("Use recovery key")
                                }

                                Pane {
                                    objectName: "verificationStatusCard"
                                    Layout.fillWidth: true
                                    visible: app.cryptoHealth
                                             && app.cryptoHealth.cryptoSupported
                                             && !app.verificationActive
                                             && app.verificationState === ""
                                    background: Rectangle {
                                        color: AppTheme.stormInset
                                        border.color:
                                            app.sessionVerificationNeeded
                                            ? AppTheme.stormDanger
                                            : AppTheme.stormBorder
                                        radius: AppTheme.radiusSm
                                    }
                                    RowLayout {
                                        width: parent.width
                                        spacing: AppTheme.spacing8
                                        Icon {
                                            name: app.sessionVerificationNeeded
                                                  ? "warning" : "verified_user"
                                            size: 18
                                            color: app.sessionVerificationNeeded
                                                   ? AppTheme.stormDanger
                                                   : AppTheme.stormSuccess
                                            visible: app.sessionTrustState === "Verified"
                                                     || app.sessionVerificationNeeded
                                        }
                                        Label {
                                            font.pixelSize: AppTheme.textBody
                                            objectName: "verificationRestingStatus"
                                            Layout.fillWidth: true
                                            wrapMode: Text.WordWrap
                                            lineHeight: AppTheme.lineHeightBody
                                            lineHeightMode: Text.ProportionalHeight
                                            color: app.sessionVerificationNeeded
                                                   ? AppTheme.stormText
                                                   : AppTheme.stormTextMuted
                                            Accessible.role: Accessible.StaticText
                                            Accessible.name: text
                                            text: app.sessionVerificationNeeded
                                                ? qsTr("This session is not verified. Verify it "
                                                       + "to prove it is yours, so your other "
                                                       + "sessions share encryption keys with it.")
                                                : app.sessionTrustState === "Verified"
                                                  ? qsTr("This session is verified through Matrix "
                                                         + "cross-signing.")
                                                  : app.sessionTrustState === "Cross-signing unavailable"
                                                    ? qsTr("This account has no cross-signing identity "
                                                           + "yet, so there is nothing to verify "
                                                           + "against.")
                                                    : qsTr("Checking this session's verification "
                                                           + "state\u2026")
                                        }
                                        AppButton {
                                            storm: true
                                            objectName: "verificationDismissButton"
                                            text: qsTr("Stop reminding me")
                                            visible: app.sessionVerificationWarning
                                            onClicked: app.dismissVerificationWarning()
                                        }
                                    }
                                }
                            }
                        }

                        }
                    }

                    Loader {
                        Layout.fillWidth: true
                        active: root.sectionLive("privacy")
                        asynchronous: root.section !== "privacy"
                        visible: root.section === "privacy"
                        sourceComponent: ColumnLayout {
                        Layout.fillWidth: true
                        spacing: AppTheme.spacing12

                        CrossSigningSetupCard {
                            Layout.fillWidth: true
                        }

                        SettingsCard {
                            objectName: "recoveryKeyCard"
                            visible: app.backendName === "rust"
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8

                                MenuSectionLabel { text: qsTr("Recovery key") }

                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr(
                                        "Entering your recovery key or passphrase restores your " +
                                        "message keys and verifies this session, with no second " +
                                        "device needed, when your account's cross-signing keys " +
                                        "are stored with them. Without it, some old messages may show " +
                                        "\"[unable to decrypt yet]\" until another verified device " +
                                        "shares the room keys.")
                                }

                                Label {
                                    font.pixelSize: AppTheme.textBody
                                    text: qsTr("Recovery key or passphrase")
                                    font.weight: AppTheme.weightStrong
                                    color: AppTheme.stormText
                                }
                                RecoveryKeyEntry {
                                    id: recoveryEntry
                                    objectName: "recoveryEntry"
                                    Layout.fillWidth: true
                                    fieldObjectName: "recoveryInputField"
                                    buttonText: qsTr("Restore keys")
                                }

                                RoomKeyImportPanel {
                                    Layout.fillWidth: true
                                }
                                RoomKeyExportSection {
                                    Layout.fillWidth: true
                                    Layout.topMargin: AppTheme.spacing8
                                }

                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr(
                                        "Verification establishes trust in this session. " +
                                        "Secure Backup and room-key imports provide decryption keys " +
                                        "for message history. These are separate operations.")
                                }
                            }
                        }

                        SettingsRecoveryBundleCard {}

                        SettingsCard {
                            id: storeUnlockCard
                            objectName: "storeUnlockCard"
                            readonly property var storeUnlock:
                                (typeof app !== "undefined" && app && app.storeUnlock)
                                ? app.storeUnlock : null
                            readonly property string storeMode:
                                storeUnlock === null || !storeUnlock.available ? ""
                                : !storeUnlock.vaultExists ? "enroll"
                                : storeUnlock.unlocked ? "change" : "unlock"
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8
                                Label {
                                    text: qsTr("Local storage passphrase")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    font.weight: AppTheme.weightStrong
                                }
                                Label {
                                    objectName: "storeUnlockStatus"
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    textFormat: Text.PlainText
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: {
                                        var unlock = storeUnlockCard.storeUnlock
                                        if (unlock === null || !unlock.available)
                                            return qsTr("Passphrase storage is not available in this build.")
                                        if (!unlock.vaultExists)
                                            return qsTr("No passphrase vault for this account yet. "
                                                        + "If your system has a secure credential store "
                                                        + "(keyring), using it is recommended; a "
                                                        + "passphrase vault is the alternative for "
                                                        + "systems without one.")
                                        return unlock.unlocked
                                               ? qsTr("A passphrase vault exists for this account "
                                                      + "and is unlocked.")
                                               : qsTr("A passphrase vault exists for this account "
                                                      + "and is locked.")
                                    }
                                    Accessible.name: text
                                }
                                Label {
                                    objectName: "storeProtectionStatus"
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    textFormat: Text.PlainText
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormText
                                    font.pixelSize: AppTheme.settingsHintSize
                                    font.weight: AppTheme.weightStrong
                                    text: qsTr("Local storage: %1")
                                          .arg(root.storeProtectionStatusText())
                                    Accessible.name: text
                                }
                                Label {
                                    objectName: "storeProtectionDetail"
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    textFormat: Text.PlainText
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: root.storeProtectionDetailText()
                                    Accessible.name: text
                                }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    textFormat: Text.PlainText
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    visible: storeUnlockCard.storeMode === "enroll"
                                    color: AppTheme.stormDanger
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("If you forget the passphrase, the local data it "
                                               + "protects may become unreadable.")
                                }
                                AppButton {
                                    storm: true
                                    kind: "primary"
                                    objectName: "storeUnlockOpenButton"
                                    Layout.alignment: Qt.AlignLeft
                                    text: storeUnlockCard.storeMode === "enroll"
                                          ? qsTr("Set a passphrase…")
                                          : storeUnlockCard.storeMode === "change"
                                            ? qsTr("Change passphrase…")
                                            : qsTr("Unlock with passphrase…")
                                    Accessible.name: text
                                    enabled: storeUnlockCard.storeMode.length > 0
                                             && app.loggedIn
                                    onClicked: storeUnlockDialogItem.openFor(
                                                   storeUnlockCard.storeMode)
                                }
                            }
                            StoreUnlockDialog {
                                id: storeUnlockDialogItem
                                Component.onCompleted: root.storeUnlockDialogRef = storeUnlockDialogItem
                                Component.onDestruction: if (root.storeUnlockDialogRef === storeUnlockDialogItem) root.storeUnlockDialogRef = null
                            }
                        }

                        SettingsCard {
                            objectName: "offlineArchiveCard"
                            Layout.fillWidth: true
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8
                                Label {
                                    text: qsTr("Offline archive")
                                    color: AppTheme.stormTextSecondary
                                    font.pixelSize: AppTheme.settingsOptionSize
                                    font.weight: AppTheme.weightStrong
                                }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    textFormat: Text.PlainText
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.textMeta
                                    text: qsTr("One encrypted file holding the "
                                               + "selected rooms' messages, to open "
                                               + "later without signing in. Different "
                                               + "from the recovery bundle above: that "
                                               + "holds room keys only, no message text.")
                                }
                                AppButton {
                                    objectName: "offlineArchiveExportButton"
                                    storm: true
                                    Layout.alignment: Qt.AlignLeft
                                    text: qsTr("Export offline archive…")
                                    Accessible.name: qsTr("Export offline archive")
                                    onClicked: archiveExportDialog.openExport()
                                }
                            }
                        }

                        ArchiveExportDialog {
                            id: archiveExportDialog
                            objectName: "archiveExportDialogHost"
                        }

                        SettingsCard {
                            visible: app.backendName === "rust"
                            background: Rectangle {
                                color: AppTheme.stormPanel
                                border.color: dangerZone.expanded ? AppTheme.stormDanger
                                                                  : AppTheme.stormBorder
                                radius: AppTheme.radiusMd
                            }
                            ColumnLayout {
                                id: dangerZone
                                objectName: "dangerZone"
                                property bool expanded: false
                                width: parent.width
                                spacing: AppTheme.spacing8

                                RowLayout {
                                    Layout.fillWidth: true
                                    Label {
                                        font.pixelSize: AppTheme.textBody
                                        text: qsTr("Danger Zone")
                                        color: AppTheme.stormDanger
                                        font.weight: AppTheme.weightStrong
                                    }
                                    Item { Layout.fillWidth: true }
                                    AppButton {
                                        storm: true
                                        text: dangerZone.expanded ? qsTr("Hide") : qsTr("Show")
                                        Accessible.name: qsTr("Toggle danger zone")
                                        onClicked: dangerZone.expanded = !dangerZone.expanded
                                    }
                                }
                                ColumnLayout {
                                    visible: dangerZone.expanded
                                    Layout.fillWidth: true
                                    spacing: AppTheme.spacing8
                                    Label {
                                        Layout.fillWidth: true
                                        wrapMode: Text.WordWrap
                                        lineHeight: AppTheme.lineHeightBody
                                        lineHeightMode: Text.ProportionalHeight
                                        color: AppTheme.stormTextMuted
                                        font.pixelSize: AppTheme.settingsHintSize
                                        text: qsTr(
                                            "Reset deletes only Lightning's local Rust SDK store " +
                                            "for this account (also available from a terminal: " +
                                            "lightning-matrix --reset-crypto-store). It does not touch " +
                                            "server messages or Element data. You will need to sign " +
                                            "in again afterwards.")
                                    }
                                    AppButton {
                                        storm: true
                                        id: resetDangerButton
                                        kind: "danger"
                                        text: qsTr("Reset local Lightning session")
                                        onClicked: resetConfirmDialog.open()
                                    }
                                    Label {
                                        font.pixelSize: AppTheme.textBody
                                        Layout.fillWidth: true
                                        wrapMode: Text.WordWrap
                                        lineHeight: AppTheme.lineHeightBody
                                        lineHeightMode: Text.ProportionalHeight
                                        visible: resetStatus.text !== ""
                                        color: resetStatus.ok ? AppTheme.stormSuccess : AppTheme.stormDanger
                                        text: resetStatus.text
                                    }
                                }
                                QtObject {
                                    id: resetStatus
                                    property bool ok: false
                                    property string text: ""
                                }
                                Connections {
                                    target: app
                                    function onLocalRustStoreResetResult(ok, message) {
                                        resetStatus.ok = ok
                                        resetStatus.text = message
                                    }
                                }
                                ConfirmDialog {
                                    id: resetConfirmDialog
                                    title: qsTr("Reset local Lightning session?")
                                    confirmText: qsTr("Reset")
                                    confirmKind: "dangerPrimary"
                                    width: 440
                                    Label {
                                        width: 380
                                        wrapMode: Text.WordWrap
                                        color: AppTheme.stormTextSecondary
                                        font.pixelSize: AppTheme.settingsOptionSize
                                        lineHeight: AppTheme.lineHeightBody
                                        lineHeightMode: Text.ProportionalHeight
                                        text: qsTr(
                                            "This deletes Lightning's local Matrix Rust SDK " +
                                            "store and any saved smoke session for this " +
                                            "account. Server messages, Element data, and " +
                                            "other accounts are untouched. You will need to " +
                                            "sign in again after this.")
                                    }
                                    onAccepted: app.resetLocalRustStore()
                                }
                            }
                        }
                        }
                    }

                    Label {
                        objectName: "labsHeading"
                        visible: root.section === "labs"
                        text: qsTr("Labs")
                        color: AppTheme.settingsHeading
                        font.pixelSize: AppTheme.textTitle
                        font.weight: AppTheme.weightBold
                    }
                    Label {
                        visible: root.section === "labs"
                        Layout.fillWidth: true
                        Layout.topMargin: -AppTheme.spacing4
                        text: qsTr("Experimental features, and diagnostics.")
                        color: AppTheme.stormTextMuted
                        font.pixelSize: AppTheme.settingsOptionSize
                        wrapMode: Text.WordWrap
                        lineHeight: AppTheme.lineHeightBody
                        lineHeightMode: Text.ProportionalHeight
                    }
                    Loader {
                        Layout.fillWidth: true
                        Layout.topMargin: -AppTheme.spacing4
                        active: root.sectionLive("labs")
                        asynchronous: root.section !== "labs"
                        visible: root.section === "labs"
                        sourceComponent: ColumnLayout {
                        Layout.fillWidth: true
                        spacing: AppTheme.spacing12
                        SettingsGroupLabel {
                            objectName: "noiseSuppressionHeading"
                            text: qsTr("Microphone noise suppression")
                        }
                        SettingsCard {
                            objectName: "noiseSuppressionCard"
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8
                                Label {
                                    Layout.fillWidth: true
                                    text: qsTr("Filters background noise out of "
                                               + "your microphone in calls. One "
                                               + "method runs at a time, and a "
                                               + "change applies to a call in "
                                               + "progress.")
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                }
                                NoiseSuppressionSelector {
                                    id: noiseSelector
                                    Layout.fillWidth: true
                                    selected: app.settings.noiseSuppressionMode
                                    failedMode: app.groupCall
                                        ? app.groupCall.noiseSuppressionFailedMode
                                        : ""
                                    fellBackToWebrtc: app.groupCall
                                        ? app.groupCall.noiseSuppressionFallbackToWebrtc
                                        : false
                                    function refresh() {
                                        choices = app.groupCall
                                            ? app.groupCall.noiseSuppressionChoices()
                                            : []
                                    }
                                    Component.onCompleted: refresh()
                                    onVisibleChanged: if (visible) refresh()
                                    onChosen: (key) => {
                                        if (app.groupCall
                                                && key === app.groupCall.noiseSuppressionFailedMode
                                                && key === app.settings.noiseSuppressionMode)
                                            app.groupCall.retryNoiseSuppression()
                                        else
                                            app.settings.noiseSuppressionMode = key
                                    }
                                }
                            }
                        }
                        LocalAiSettings {}
                        SettingsGroupLabel {
                            objectName: "gameActivityHeading"
                            text: qsTr("Game activity")
                        }
                        SettingsCard {
                            objectName: "gameActivityCard"
                            GameActivitySettings {
                                width: parent.width
                            }
                        }
                        SettingsGroupLabel {
                            objectName: "musicActivityHeading"
                            text: qsTr("Music activity")
                        }
                        SettingsCard {
                            objectName: "musicActivityCard"
                            MusicActivitySettings {
                                width: parent.width
                            }
                        }
                        SettingsCard {
                            objectName: "roomTabsLabCard"
                            RowLayout {
                                width: parent.width
                                spacing: AppTheme.spacing12
                                ColumnLayout {
                                    Layout.fillWidth: true
                                    spacing: AppTheme.spacing4
                                    Label {
                                        Layout.fillWidth: true
                                        text: qsTr("Room tabs")
                                        color: AppTheme.stormText
                                        font.weight: AppTheme.weightStrong
                                        wrapMode: Text.WordWrap
                                        lineHeight: AppTheme.lineHeightBody
                                        lineHeightMode: Text.ProportionalHeight
                                    }
                                    Label {
                                        Layout.fillWidth: true
                                        text: qsTr("Keep open rooms as tabs above "
                                                   + "the conversation. Each account "
                                                   + "restores its own tabs and open "
                                                   + "thread.")
                                        color: AppTheme.stormTextMuted
                                        font.pixelSize: AppTheme.settingsHintSize
                                        wrapMode: Text.WordWrap
                                        lineHeight: AppTheme.lineHeightBody
                                        lineHeightMode: Text.ProportionalHeight
                                    }
                                }
                                AppSwitch {
                                    objectName: "roomTabsLabSwitch"
                                    checked: app.settings.roomTabsEnabled
                                    Accessible.name: qsTr("Room tabs")
                                    onToggled: app.settings.roomTabsEnabled =
                                        !(app.settings.roomTabsEnabled === true)
                                }
                            }
                        }
                        LabsConcurrentAccountsCard {}
                        SettingsGroupLabel {
                            objectName: "labsProtectFreshStoresHeading"
                            text: qsTr("Encrypted local storage")
                        }
                        SettingsCard {
                            id: labsProtectCard
                            objectName: "labsProtectFreshStoresCard"
                            readonly property var storeUnlock:
                                (typeof app !== "undefined" && app && app.storeUnlock)
                                ? app.storeUnlock : null
                            readonly property var storeMigration:
                                (typeof app !== "undefined" && app && app.storeMigration)
                                ? app.storeMigration : null
                            readonly property bool migrationAvailable:
                                storeMigration !== null
                                && storeMigration.available === true
                            readonly property bool secureBackend:
                                typeof app !== "undefined" && app && app.settings
                                && app.settings.secretsAreSecure === true
                            readonly property bool needsVault:
                                !secureBackend && storeUnlock !== null
                                && storeUnlock.available === true
                                && (root.storeProtectionState === "locked"
                                    || root.storeProtectionState === "unprotected")
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8
                                RowLayout {
                                    Layout.fillWidth: true
                                    spacing: AppTheme.spacing12
                                    Label {
                                        Layout.fillWidth: true
                                        text: qsTr("Protect storage for new accounts")
                                        color: AppTheme.stormText
                                        font.pixelSize: AppTheme.settingsOptionSize
                                        font.weight: AppTheme.weightStrong
                                        wrapMode: Text.WordWrap
                                        lineHeight: AppTheme.lineHeightBody
                                        lineHeightMode: Text.ProportionalHeight
                                    }
                                    AppSwitch {
                                        objectName: "labsProtectFreshStoresSwitch"
                                        checked: typeof app !== "undefined" && app
                                                 && app.settings
                                                 && app.settings.labsProtectFreshStores === true
                                        enabled: typeof app !== "undefined" && app
                                                 && !!app.settings
                                                 && (root.storeProtectionAvailable
                                                     || app.settings.labsProtectFreshStores === true)
                                        Accessible.name: qsTr("Protect storage for new accounts")
                                        onToggled: app.settings.labsProtectFreshStores =
                                            !(app.settings.labsProtectFreshStores === true)
                                    }
                                }
                                Label {
                                    objectName: "labsProtectFreshStoresHelp"
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    textFormat: Text.PlainText
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("When on, a newly created account opens its "
                                               + "local stores with per-account keys. "
                                               + "This request does not protect, migrate or "
                                               + "sign in again any existing account, and "
                                               + "turning it off does not unprotect a store "
                                               + "that was created protected.")
                                    Accessible.name: text
                                }
                                Label {
                                    objectName: "labsProtectFreshStoresStatus"
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    textFormat: Text.PlainText
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormText
                                    font.pixelSize: AppTheme.settingsHintSize
                                    font.weight: AppTheme.weightStrong
                                    text: qsTr("Local storage: %1")
                                          .arg(root.storeProtectionStatusText())
                                    Accessible.name: text
                                }
                                Label {
                                    objectName: "labsProtectFreshStoresDetail"
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    textFormat: Text.PlainText
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: root.storeProtectionDetailText()
                                    Accessible.name: text
                                }
                                Label {
                                    objectName: "labsProtectFreshStoresUnavailable"
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    textFormat: Text.PlainText
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    visible: !root.storeProtectionAvailable
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Not available in this session. "
                                               + "Protecting a new account's storage "
                                               + "needs a secure credential store to "
                                               + "keep its store keys; without one, "
                                               + "Lightning cannot create a protected "
                                               + "account here.")
                                    Accessible.name: text
                                }
                                AppButton {
                                    objectName: "labsProtectFreshStoresVaultButton"
                                    storm: true
                                    kind: "primary"
                                    Layout.alignment: Qt.AlignLeft
                                    visible: labsProtectCard.needsVault
                                    text: labsProtectCard.storeUnlock !== null
                                          && labsProtectCard.storeUnlock.vaultExists
                                          ? qsTr("Unlock with passphrase…")
                                          : qsTr("Set a passphrase…")
                                    Accessible.name: text
                                    enabled: labsProtectCard.needsVault
                                    onClicked: root.revealSearchResult(
                                        { section: "privacy", anchor: "storeUnlockCard" })
                                }
                                AppButton {
                                    objectName: "labsProtectExistingButton"
                                    storm: true
                                    Layout.alignment: Qt.AlignLeft
                                    visible: root.storeProtectionState === "unprotected"
                                             || root.storeProtectionState === "partial"
                                             || root.storeProtectionState === "protected_with_plaintext_copy"
                                    enabled: labsProtectCard.migrationAvailable
                                    text: root.storeProtectionState === "protected_with_plaintext_copy"
                                          ? qsTr("Remove the old unprotected copy…")
                                          : qsTr("Protect existing storage…")
                                    Accessible.name: text
                                    onClicked: storeProtectionDialogItem.open()
                                }
                                Label {
                                    objectName: "labsProtectExistingUnavailable"
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    textFormat: Text.PlainText
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    visible: (root.storeProtectionState === "unprotected"
                                              || root.storeProtectionState === "partial"
                                              || root.storeProtectionState === "protected_with_plaintext_copy")
                                             && !labsProtectCard.migrationAvailable
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Protecting storage is not available "
                                               + "for this account yet.")
                                    Accessible.name: text
                                }
                                StoreProtectionDialog {
                                    id: storeProtectionDialogItem
                                }
                            }
                        }
                        Label {
                            objectName: "labsMemoryAdmissionReason"
                            visible: typeof app !== "undefined" && app
                                     && app.liveAccountsMemoryPressure === true
                            Layout.fillWidth: true
                            wrapMode: Text.WordWrap
                            lineHeight: AppTheme.lineHeightBody
                            lineHeightMode: Text.ProportionalHeight
                            textFormat: Text.PlainText
                            color: AppTheme.stormTextMuted
                            font.pixelSize: AppTheme.settingsHintSize
                            text: qsTr("New background accounts wait while memory is tight. Accounts already running keep working.")
                            Accessible.role: Accessible.StaticText
                            Accessible.name: text
                        }
                        LabsMessageExpiryCard {}
                        SettingsCard {
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8
                                Label {
                                    font.pixelSize: AppTheme.textBody
                                    objectName: "labsBackendLine"
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    text: qsTr("Backend: %1").arg(app.backendName)
                                }
                                Label {
                                    font.pixelSize: AppTheme.textBody
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    objectName: "labsSyncModeLine"
                                    visible: app.syncModeLabel !== ""
                                    color: AppTheme.stormTextMuted
                                    text: qsTr("Sync mode: %1").arg(app.syncModeLabel)
                                }
                                Label {
                                    font.pixelSize: AppTheme.textBody
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    objectName: "labsConnectionLine"
                                    color: AppTheme.stormTextMuted
                                    text: qsTr("Connection: %1").arg(app.connectionStatus)
                                }
                                AppButton {
                                    objectName: "labsRefreshRoomButton"
                                    storm: true
                                    text: qsTr("Refresh current room")
                                    enabled: app.currentRoomId !== ""
                                    onClicked: app.reloadCurrentRoomTimeline(50)
                                }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Rebuilds the open room's timeline from the "
                                               + "SDK. Safe at any time.")
                                }
                            }
                        }
                        }
                    }

                    UpdatesSettingsSection {
                        objectName: "updatesSection"
                        visible: root.section === "updates" && !!app.updateManager
                        Layout.fillWidth: true
                    }

                    Label {
                        objectName: "updatesUnavailableLabel"
                        visible: root.section === "updates" && !app.updateManager
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        color: AppTheme.stormTextSecondary
                        font.pixelSize: AppTheme.settingsOptionSize
                        lineHeight: AppTheme.lineHeightBody
                        lineHeightMode: Text.ProportionalHeight
                        text: qsTr("Updates are handled by your distribution's package manager.")
                    }

                    Label {
                        objectName: "aboutHeading"
                        visible: root.section === "about"
                        text: qsTr("About")
                        color: AppTheme.settingsHeading
                        font.pixelSize: AppTheme.textTitle
                        font.weight: AppTheme.weightStrong
                    }
                    Loader {
                        Layout.fillWidth: true
                        Layout.topMargin: -AppTheme.spacing4
                        active: root.sectionLive("about")
                        asynchronous: root.section !== "about"
                        visible: root.section === "about"
                        sourceComponent: ColumnLayout {
                        Layout.fillWidth: true
                        spacing: AppTheme.spacing12
                        SettingsCard {
                            ColumnLayout {
                                width: parent.width
                                spacing: AppTheme.spacing8
                                RowLayout {
                                    spacing: AppTheme.spacing12
                                    Image {
                                        objectName: "aboutAppLogo"
                                        source: app.appIconSource
                                        sourceSize.width: 56
                                        sourceSize.height: 56
                                        Layout.preferredWidth: 56
                                        Layout.preferredHeight: 56
                                        fillMode: Image.PreserveAspectFit
                                        Accessible.role: Accessible.Graphic
                                        Accessible.name: qsTr("Lightning logo")
                                    }
                                    ColumnLayout {
                                        Layout.fillWidth: true
                                        spacing: 2
                                        Label {
                                            text: qsTr("Lightning %1").arg(app.appVersion)
                                            color: AppTheme.stormText
                                            font.pixelSize: AppTheme.settingsOptionSize
                                            font.weight: AppTheme.weightStrong
                                        }
                                        Label {
                                            font.pixelSize: AppTheme.textBody
                                            Layout.fillWidth: true
                                            wrapMode: Text.WordWrap
                                            lineHeight: AppTheme.lineHeightBody
                                            lineHeightMode: Text.ProportionalHeight
                                            color: AppTheme.stormTextMuted
                                            text: qsTr("A native C++/Qt Matrix desktop client. "
                                                       + "No Electron, no web view.")
                                        }
                                    }
                                }
                                Label {
                                    visible: app.backendName === "rust"
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("Matrix engine: matrix-sdk 0.20.0 / matrix-sdk-ui 0.20.0 (Rust)")
                                }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    lineHeight: AppTheme.lineHeightBody
                                    lineHeightMode: Text.ProportionalHeight
                                    color: AppTheme.stormTextMuted
                                    font.pixelSize: AppTheme.settingsHintSize
                                    text: qsTr("License: GPL-3.0-or-later")
                                }
                            }
                        }

                        AboutToolsSection { }
                        DeveloperToolsSection { }
                        LogExportCard {}

                        Item {
                            Layout.fillWidth: true
                            Layout.preferredHeight: AppTheme.spacing24
                        }
                        }
                    }
                }
            }

            }
        }
    }

    QrLoginDialog {
        id: qrLoginDialog
    }
}
