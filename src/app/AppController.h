#pragma once

#include "app/ConversationController.h"
#include "app/ConversationPane.h"
#include "app/PaneManager.h"
#include "app/WorkspaceController.h"
#include "app/RoomTabsController.h"
#include "app/RoomDiscoveryController.h"
#include "app/DraftStore.h"
#include "app/SnippetStore.h"
#include "app/ForwardController.h"
#include "app/BulkRedactionController.h"
#include "app/ModerationController.h"
#include "app/NotificationTroubleshooter.h"
#include "app/RecoveryCenter.h"
#include "app/PushRulesController.h"
#include "app/UiaController.h"
#include "app/PasswordChangeController.h"
#include "app/AccountManagementController.h"
#include "app/RoomKeyExportController.h"
#include "app/StoreProtectionController.h"
#include "app/StoreUnlockController.h"
#include "backup/PortableBackupController.h"
#include "backup/RecoveryBundleExportController.h"
#include "backup/ArchiveExportController.h"
#include "backup/BackupFile.h"
#include "models/MessageSearchController.h"
#include "models/OfflinePackController.h"
#include "models/RoomExport.h"
#include "models/RoomExportController.h"
#include "models/WidgetController.h"
#include "app/RoomInfoController.h"
#include "matrix/PendingOps.h"
#include "app/RoomBatchController.h"
#include "app/OrganizationUndoController.h"
#include "app/AutoMarkReadController.h"
#include "app/SettingsManager.h"
#include "app/AppLockController.h"
#include "backup/ArchiveModel.h"
#include "backup/ArchiveOpenController.h"
#include "app/CustomThemeStore.h"
#include "app/NetworkRouteController.h"
#include "media/MediaVisibilityStore.h"
#include "spaces/RailEntryModel.h"
#include "spaces/RailLayoutStore.h"
#include "i18n/LocalizationManager.h"
#include "app/GlobalShortcutsPortal.h"
#include "app/ShortcutRegistry.h"
#include "auth/AccountManager.h"
#include "auth/AuthManager.h"
#include "crypto/CryptoBootstrapModel.h"
#include "crypto/CryptoHealthModel.h"
#include "crypto/IdentityChangeModel.h"
#include "crypto/CryptoManager.h"
#include "crypto/TrustOnboarding.h"
#include "privacy/PrivacyOverview.h"
#include "crypto/RecoveryCenterModel.h"
#include "crypto/QrImageProvider.h"
#include "app/AboutController.h"
#include "app/PolicyListController.h"
#include "app/RoomCardsController.h"
#include "models/PollDecision.h"
#include "models/PollCloseController.h"
#include "app/ModerationQueueController.h"
#include "crypto/QrLoginController.h"
#include "crypto/OwnDeviceKeyWatch.h"
#include "storage/AppDataPaths.h"
#include "storage/BridgeLabelStore.h"
#include "app/CloseBehavior.h"
#include "app/TrayIcon.h"
#include "notifications/InviteNoticeTracker.h"
#include "notifications/NotificationManager.h"
#include "accounts/RevocationProofs.h"
#include "accounts/WorkspacePresets.h"
#include "models/AccountActivityModel.h"
#include "models/AccountListModel.h"
#include "models/UnifiedInboxModel.h"
#include "app/NotificationNotices.h"
#include "text/SpellChecker.h"
#ifdef LIGHTNING_ENABLE_LOCAL_AI
#include "summaries/SummaryController.h"
#endif

#include <QDeadlineTimer>
#include <QByteArray>
#include <QElapsedTimer>
#include <QTimer>

#include <functional>
#include <optional>
#include <utility>
#include <vector>
#include "profile/NameColorManager.h"
#include "profile/ProfileBannerManager.h"
#include "backdrop/ChatBackdropController.h"
#include "settings/SettingsSyncController.h"
#include "profile/ProfileBadges.h"
#include "profile/ProfileBioManager.h"
#include "profile/ProfileFieldsManager.h"
#include "profile/UserProfileResolver.h"
#include "app/AccountAvatarStore.h"
#include "media/MediaBridge.h"
#include "app/DownloadsController.h"
#include "app/FileChooser.h"
#include "app/LogExportController.h"
#include "app/FileLauncher.h"
#include "media/StagedImageStore.h"
#include "media/ImageCropper.h"
#include "media/MediaPlaybackController.h"
#include "app/DocumentController.h"
#include "media/SharedPlaybackController.h"
#include "media/SharedPlaybackPlayer.h"
#include "media/VoicePlaybackController.h"
#include "media/MediaManager.h"
#include "media/VoiceRecorder.h"
#include "models/MessageComposer.h"
#include "models/MentionSuggestionModel.h"
#include "models/EmojiCatalog.h"
#include "models/LinkPreviewController.h"
#include "gif/GifSearchController.h"
#include "gif/GifSendController.h"
#include "stickers/StickerPackManager.h"
#include "gif/MatrixGifTransport.h"
#include "models/PaginationController.h"
#include "models/QuickSwitcherModel.h"
#include "models/ReadReceiptCoordinator.h"
#include "models/DirectAvatarResolver.h"
#include "models/RoomListModel.h"
#include "models/SpaceChannelModel.h"
#include "models/ScrollAnchorStore.h"
#include "models/TimelineModel.h"
#include "app/PinnedMessagesController.h"
#include "app/RoomPollsController.h"
#include "app/SavedMessagesController.h"
#include "app/RemindersController.h"
#include "app/MessageExpiryController.h"
#include "app/FollowUpController.h"
#include "app/MeetingNotesController.h"
#include "app/RoomKnowledgeController.h"
#include "app/AutomationRules.h"
#include "app/RoomUpgradeController.h"
#include "app/OpenRoomPermissions.h"
#include "models/TimelineScrollController.h"
#include "spaces/SpaceManager.h"
#include "spaces/RoomClosureController.h"
#include "spaces/SpaceModerationController.h"
#include "threads/ThreadController.h"
#include "models/ContextController.h"
#include "calls/CallController.h"
#include "calls/CallLanePolicy.h"
#include "calls/RtcController.h"
#include "calls/AudioDeviceTester.h"
#include "calls/CallDeviceController.h"
#include "calls/SfuCallController.h"
#include "calls/CallSoundController.h"
#include "presence/ActivityPause.h"
#include "calls/SoundRegistry.h"
#include "presence/PresenceManager.h"
#include "presence/GameActivity.h"
#include "presence/MusicActivity.h"
#ifdef LIGHTNING_UPDATER_ENABLED
#include "update/UpdateManager.h"
#endif
#include "threads/ThreadManager.h"

#include <QFont>
#include <QObject>
#include <QRect>
#include <QString>
#include <QList>
#include <QPointer>
#include <QSet>
#include <QStringList>
#include <QUrl>
#include <QVariantList>
#include <memory>

#include "RoomHistory.h"

namespace lightning {
class MouseNavigationFilter;
class ResourcePolicy;
class WorkPermits;
}

class CallCaptionController;
class MatrixClient;

namespace lightning::ai {
class AiController;
struct SourceScope;
}
class MprisServer;
class NotificationManager;
namespace lightning::accounts {
class SessionPool;
}
class QQuickItem;
class QQuickWindow;
class QSettings;
class QWindow;
class ReverseListProxyModel;
class SecretStore;

class AppController : public QObject
{
    Q_OBJECT

    Q_PROPERTY(Screen currentScreen READ currentScreen NOTIFY currentScreenChanged)
    Q_PROPERTY(QString currentRoomId READ currentRoomId WRITE setCurrentRoomId NOTIFY currentRoomIdChanged)
    Q_PROPERTY(RoomTabsController* roomTabs READ roomTabs CONSTANT)
    Q_PROPERTY(bool roomTabsRestoringAnchor READ roomTabsRestoringAnchor
                   NOTIFY roomTabsRestoreChanged)
    Q_PROPERTY(bool loggedIn READ loggedIn NOTIFY loggedInChanged)
    Q_PROPERTY(QString appVersion READ appVersion CONSTANT)
    // The colour emoji family, or empty when the host has none. Here rather
    // than on EmojiCatalog, whose test target links only Qt6::Core.
    Q_PROPERTY(QString emojiFontFamily READ emojiFontFamily CONSTANT)
    Q_PROPERTY(QString appIconSource READ appIconSource NOTIFY appIconChanged)
    Q_PROPERTY(bool screenshotDemoActive READ screenshotDemoActive CONSTANT)
    Q_PROPERTY(QObject* demo READ demoController CONSTANT)
    Q_PROPERTY(QString backendName READ backendName CONSTANT)
    Q_PROPERTY(bool serverRoomNotificationModes READ serverRoomNotificationModes
               CONSTANT)
    Q_PROPERTY(QString connectionStatus READ connectionStatus NOTIFY connectionStatusChanged)
    Q_PROPERTY(QString syncModeLabel READ syncModeLabel NOTIFY syncModeChanged)
    Q_PROPERTY(bool systemDarkMode READ systemDarkMode NOTIFY systemDarkModeChanged)
    // True when the scene graph runs on Qt Quick's software backend, which
    // cannot draw video. Set once from main.cpp from the actual renderer
    // interface; false until then.
    Q_PROPERTY(bool softwareRenderer READ softwareRenderer
               NOTIFY softwareRendererChanged)
    Q_PROPERTY(bool softwareRendererNoticeVisible
               READ softwareRendererNoticeVisible
               NOTIFY softwareRendererNoticeVisibleChanged)
    Q_PROPERTY(QString softwareRendererNoticeContext
               READ softwareRendererNoticeContext
               NOTIFY softwareRendererNoticeVisibleChanged)
    Q_PROPERTY(bool animationsSuspended READ animationsSuspended
               NOTIFY animationsSuspendedChanged)
    Q_PROPERTY(bool initialSyncDone READ initialSyncDone NOTIFY initialSyncDoneChanged)
    Q_PROPERTY(bool localRustResetRequired READ localRustResetRequired
               NOTIFY localRustResetRequiredChanged)
    Q_PROPERTY(bool signInErrorExplainedByCard READ signInErrorExplainedByCard
               NOTIFY signInErrorExplainedByCardChanged)
    Q_PROPERTY(QString localSessionFailureReasonCode
               READ localSessionFailureReasonCode
               NOTIFY localSessionFailureChanged)
    Q_PROPERTY(QString localSessionFailureUserId
               READ localSessionFailureUserId
               NOTIFY localSessionFailureChanged)
    Q_PROPERTY(QString localSessionFailureHomeserver
               READ localSessionFailureHomeserver
               NOTIFY localSessionFailureChanged)
    Q_PROPERTY(QStringList accountRemovalLeftovers
               READ accountRemovalLeftovers
               NOTIFY localSessionFailureChanged)
    Q_PROPERTY(bool accountSwitching READ accountSwitching
               NOTIFY accountSwitchingChanged)
    // A saved account's sign-in cannot be read because the secret store says
    // it cannot answer (no Secret Service on the bus, a store that failed to
    // open, a lookup that errors): the login screen says so instead of
    // looking signed out, and offers retryKeyring(), which may ask to unlock a
    // locked keyring once more. Never true where no native store exists at
    // all, since the plaintext store is the real one there (CLAUDE.md §6).
    Q_PROPERTY(bool keyringUnavailable READ keyringUnavailable
               NOTIFY keyringUnavailableChanged)
    Q_PROPERTY(QString mediaKeepState READ mediaKeepState
               NOTIFY mediaKeepStateChanged)
    Q_PROPERTY(QString storeProtectionState READ storeProtectionState
               NOTIFY storeProtectionStateChanged)
    Q_PROPERTY(bool storeProtectionAvailable READ storeProtectionAvailable
               NOTIFY storeProtectionStateChanged)

    Q_PROPERTY(bool canEditOwnDisplayName READ canEditOwnDisplayName
               NOTIFY loggedInChanged)
    Q_PROPERTY(bool ownDisplayNameBusy READ ownDisplayNameBusy
               NOTIFY ownDisplayNameStateChanged)
    Q_PROPERTY(QString ownDisplayNameError READ ownDisplayNameError
               NOTIFY ownDisplayNameStateChanged)
    Q_PROPERTY(bool ownAvatarBusy READ ownAvatarBusy
               NOTIFY ownAvatarStateChanged)
    Q_PROPERTY(QString ownAvatarError READ ownAvatarError
               NOTIFY ownAvatarStateChanged)

    Q_PROPERTY(QString rustDeviceIdRedacted READ rustDeviceIdRedacted NOTIFY rustDeviceIdChanged)

    Q_PROPERTY(QString sessionTrustState READ sessionTrustState NOTIFY securityStateChanged)
    Q_PROPERTY(QString sessionDeviceId READ sessionDeviceId NOTIFY securityStateChanged)
    Q_PROPERTY(bool ownIdentityAvailable READ ownIdentityAvailable NOTIFY securityStateChanged)
    Q_PROPERTY(bool crossSigningAvailable READ crossSigningAvailable NOTIFY securityStateChanged)

    // The strict-trust policy the running SDK handle was built with, which can
    // differ from the saved setting until the account reconnects or Lightning
    // restarts. Changing the setting never rebuilds the live client.
    Q_PROPERTY(bool strictDeviceTrustEffective READ strictDeviceTrustEffective
                   NOTIFY strictDeviceTrustPolicyChanged)
    Q_PROPERTY(bool strictDeviceTrustPendingRestart
                   READ strictDeviceTrustPendingRestart
                   NOTIFY strictDeviceTrustPolicyChanged)

    // True only when the check answered that the curve25519 key published
    // on the server differs from the local Olm account's, so nothing sent to
    // this device can be decrypted. Never true when the check could not run
    // (offline, no keys yet, server error). Has its own notify signal so
    // per-row bindings do not re-evaluate on every trust update.
    Q_PROPERTY(bool encryptionIdentityBroken READ encryptionIdentityBroken
                   NOTIFY encryptionIdentityBrokenChanged)
    Q_PROPERTY(bool sessionVerificationNeeded READ sessionVerificationNeeded
                   NOTIFY securityStateChanged)
    Q_PROPERTY(bool sessionVerificationWarning READ sessionVerificationWarning
                   NOTIFY sessionVerificationWarningChanged)

    // Restart notice for a restore() the SDK call could not finish. The
    // verdict comes from the same reconciliation state as the health facts.
    Q_PROPERTY(QString recoveryInterruptedState READ recoveryInterruptedState
                   NOTIFY recoveryInterruptedChanged)
    Q_PROPERTY(bool recoveryInterruptedSessionVerified
                   READ recoveryInterruptedSessionVerified
                   NOTIFY recoveryInterruptedChanged)
    Q_PROPERTY(bool recoveryInterruptedBackupUsable
                   READ recoveryInterruptedBackupUsable
                   NOTIFY recoveryInterruptedChanged)

    Q_PROPERTY(QString roomKeyImportState READ roomKeyImportState NOTIFY roomKeyImportStateChanged)
    /// Bumped whenever an input of `canStartCall()` changes. QML bindings
    /// that call `canStartCall()` must also read this, or they never
    /// re-evaluate.
    Q_PROPERTY(int callGateRevision READ callGateRevision
                   NOTIFY callGateRevisionChanged)
    // Bumped whenever the per-room outbound call result changes, so QML
    // bindings that call callResultNotice() re-evaluate.
    Q_PROPERTY(quint64 callResultRevision READ callResultRevision
                   NOTIFY callResultRevisionChanged)
    Q_PROPERTY(int roomKeyImportImportedCount READ roomKeyImportImportedCount NOTIFY roomKeyImportStateChanged)
    Q_PROPERTY(int roomKeyImportTotalCount READ roomKeyImportTotalCount NOTIFY roomKeyImportStateChanged)
    Q_PROPERTY(int roomKeyImportAffectedRoomCount READ roomKeyImportAffectedRoomCount NOTIFY roomKeyImportStateChanged)
    Q_PROPERTY(QString roomKeyImportLastMessage READ roomKeyImportLastMessage NOTIFY roomKeyImportStateChanged)
    Q_PROPERTY(bool roomKeyImportRunning READ roomKeyImportRunning NOTIFY roomKeyImportStateChanged)

    Q_PROPERTY(bool verificationActive READ verificationActive NOTIFY verificationStateChanged)
    Q_PROPERTY(QString verificationFlowId READ verificationFlowId NOTIFY verificationStateChanged)
    Q_PROPERTY(QString verificationOtherUser READ verificationOtherUser NOTIFY verificationStateChanged)
    Q_PROPERTY(QString verificationOtherDevice READ verificationOtherDevice NOTIFY verificationStateChanged)
    Q_PROPERTY(QString verificationTargetUserId READ verificationTargetUserId NOTIFY verificationStateChanged)
    Q_PROPERTY(QString verificationTargetDisplayName READ verificationTargetDisplayName NOTIFY verificationStateChanged)
    Q_PROPERTY(bool verificationIsSelfVerification READ verificationIsSelfVerification NOTIFY verificationStateChanged)
    Q_PROPERTY(QString verificationState READ verificationState NOTIFY verificationStateChanged)
    // Wording only, never trust: which side the flow verifies, read when it
    // started ("this_session", "other_session", "other_user", or "" when
    // this session's state was undetermined), and why a "cancelled" flow
    // ended ("mismatch", "user", "timeout", or "").
    Q_PROPERTY(QString verificationRole READ verificationRole NOTIFY verificationStateChanged)
    Q_PROPERTY(QString verificationCancelReason READ verificationCancelReason NOTIFY verificationStateChanged)
    Q_PROPERTY(QString verificationFailureCategory READ verificationFailureCategory NOTIFY verificationStateChanged)
    Q_PROPERTY(QString verificationTerminalText READ verificationTerminalText NOTIFY verificationStateChanged)
    Q_PROPERTY(QVariantList verificationEmojis READ verificationEmojis NOTIFY verificationStateChanged)
    Q_PROPERTY(QVariantList verificationDecimals READ verificationDecimals NOTIFY verificationStateChanged)

    Q_PROPERTY(bool verificationQrAvailable READ verificationQrAvailable NOTIFY verificationStateChanged)
    Q_PROPERTY(QString verificationQrImage READ verificationQrImage NOTIFY verificationStateChanged)
    Q_PROPERTY(bool verificationQrScanned READ verificationQrScanned NOTIFY verificationStateChanged)
    Q_PROPERTY(bool verificationQrConfirming READ verificationQrConfirming NOTIFY verificationStateChanged)

    Q_PROPERTY(SettingsManager* settings READ settings CONSTANT)
    Q_PROPERTY(ShortcutRegistry* shortcuts READ shortcuts CONSTANT)
    Q_PROPERTY(GlobalShortcutsPortal* globalShortcuts READ globalShortcuts CONSTANT)
    Q_PROPERTY(LocalizationManager* localization READ localization CONSTANT)
    Q_PROPERTY(CustomThemeStore* customTheme READ customTheme CONSTANT)
    Q_PROPERTY(NetworkRouteController* networkRoute READ networkRoute CONSTANT)
    Q_PROPERTY(RailLayoutStore* railLayout READ railLayout CONSTANT)
    Q_PROPERTY(RailEntryModel* railEntries READ railEntries CONSTANT)
    Q_PROPERTY(ProfileBannerManager* banners READ banners CONSTANT)
    Q_PROPERTY(ChatBackdropController* backdrops READ backdrops CONSTANT)
    Q_PROPERTY(SettingsSyncController* settingsSync READ settingsSync CONSTANT)
    Q_PROPERTY(NameColorManager* nameColors READ nameColors CONSTANT)
    Q_PROPERTY(ProfileBioManager* bio READ bio CONSTANT)
    Q_PROPERTY(ProfileFieldsManager* profileFields READ profileFields CONSTANT)
    Q_PROPERTY(UserProfileResolver* userProfiles READ userProfiles CONSTANT)
    Q_PROPERTY(ProfileBadges* badges READ badges CONSTANT)
    Q_PROPERTY(ImageCropper* imageCrop READ imageCrop CONSTANT)
    Q_PROPERTY(AuthManager* auth READ auth CONSTANT)
    Q_PROPERTY(AccountManager* accounts READ accounts CONSTANT)
    Q_PROPERTY(bool liveAccountsLabsAvailable READ liveAccountsLabsAvailable
               CONSTANT)
    Q_PROPERTY(bool liveAccountsActive READ liveAccountsActive
               NOTIFY liveAccountsActiveChanged)
    Q_PROPERTY(AccountActivityModel* accountActivity READ accountActivity
               NOTIFY liveAccountsActiveChanged)
    Q_PROPERTY(UnifiedInboxModel* unifiedInbox READ unifiedInbox
               NOTIFY liveAccountsActiveChanged)
    Q_PROPERTY(bool matrixLinkAccountChoicePending READ matrixLinkAccountChoicePending
               NOTIFY matrixLinkAccountChoiceChanged)
    Q_PROPERTY(AccountListModel* accountList READ accountList
               NOTIFY liveAccountsActiveChanged)
    Q_PROPERTY(int liveAccountCount READ liveAccountCount
               NOTIFY liveAccountCountChanged)
    Q_PROPERTY(bool liveAccountsMemoryPressure READ liveAccountsMemoryPressure
               NOTIFY liveAccountsMemoryPressureChanged)
    Q_PROPERTY(int maxLiveAccounts READ maxLiveAccounts CONSTANT)
    Q_PROPERTY(int maxPinnedAccounts READ maxPinnedAccounts CONSTANT)
    Q_PROPERTY(RoomListModel* roomList READ roomList CONSTANT)
    Q_PROPERTY(RoomBatchController* roomBatch READ roomBatch CONSTANT)
    Q_PROPERTY(OrganizationUndoController* organizationUndo READ organizationUndo CONSTANT)
    Q_PROPERTY(RoomListModel* allRooms READ allRooms CONSTANT)
    Q_PROPERTY(SpaceChannelModel* spaceChannels READ spaceChannels CONSTANT)
    Q_PROPERTY(WidgetController* widgets READ widgets CONSTANT)
    Q_PROPERTY(QuickSwitcherModel* quickSwitcher READ quickSwitcher CONSTANT)
    Q_PROPERTY(ConversationPane* primaryPane READ primaryPane CONSTANT)
    Q_PROPERTY(PaneManager* panes READ panes CONSTANT)
    Q_PROPERTY(WorkspaceController* workspaces READ workspaces CONSTANT)
    Q_PROPERTY(ConversationPane* focusedPane READ focusedPane
                   NOTIFY focusedPaneChanged)
    Q_PROPERTY(TimelineModel* timeline READ timeline
                   NOTIFY focusedPaneChanged)
    Q_PROPERTY(QAbstractItemModel* timelineView READ timelineView
                   NOTIFY focusedPaneChanged)
    Q_PROPERTY(MessageComposer* composer READ composer
                   NOTIFY focusedPaneChanged)
    Q_PROPERTY(QObject* richComposer READ richComposer
                   NOTIFY focusedPaneChanged)
    Q_PROPERTY(QObject* spell READ spellChecker CONSTANT)
    // Whether a system tray exists; QML hides the tray settings otherwise.
    // NOT constant: a StatusNotifierWatcher (Linux tray host) can appear or
    // go away while Lightning is running, so this is re-checked and the
    // property re-evaluated rather than frozen at the first read.
    Q_PROPERTY(bool trayAvailable READ trayAvailable NOTIFY trayAvailableChanged)
    Q_PROPERTY(QRect restorableWindowGeometry READ restorableWindowGeometry
                   CONSTANT)
    Q_PROPERTY(MentionSuggestionModel* mentionSuggestions READ mentionSuggestions
                   NOTIFY focusedPaneChanged)
    Q_PROPERTY(EmojiCatalog* emojiCatalog READ emojiCatalog CONSTANT)
    Q_PROPERTY(MediaManager* media READ media CONSTANT)
    Q_PROPERTY(CryptoManager* crypto READ crypto CONSTANT)
    Q_PROPERTY(QrLoginController* qrLogin READ qrLogin CONSTANT)
    Q_PROPERTY(PolicyListController* policy READ policy CONSTANT)
    Q_PROPERTY(RoomCardsController* roomCards READ roomCards CONSTANT)
    Q_PROPERTY(PollDecision* pollDecision READ pollDecision CONSTANT)
    Q_PROPERTY(PollCloseController* pollClose READ pollClose CONSTANT)
    Q_PROPERTY(ModerationQueueController* moderationQueue READ moderationQueue CONSTANT)
    Q_PROPERTY(AboutController* about READ about CONSTANT)
    Q_PROPERTY(CryptoHealthModel* cryptoHealth READ cryptoHealth CONSTANT)
    Q_PROPERTY(IdentityChangeModel* identityChanges READ identityChanges CONSTANT)
    Q_PROPERTY(RecoveryCenter* recovery READ recovery CONSTANT)
    Q_PROPERTY(RecoveryCenterModel* recoveryCenter READ recoveryCenter CONSTANT)
    Q_PROPERTY(ArchiveOpenController* archiveOpen READ archiveOpen CONSTANT)
    Q_PROPERTY(ArchiveModel* archiveModel READ archiveModel CONSTANT)
    Q_PROPERTY(QObject* backup READ backup CONSTANT)
    Q_PROPERTY(AppLockController* appLock READ appLock CONSTANT)
    Q_PROPERTY(QObject* accountPrefs READ accountPrefs CONSTANT)
    Q_PROPERTY(QObject* scheduledSends READ scheduledSends CONSTANT)
    Q_PROPERTY(QObject* drafts READ drafts CONSTANT)
    Q_PROPERTY(QObject* snippets READ snippets CONSTANT)
    Q_PROPERTY(QObject* activity READ activity CONSTANT)
    Q_PROPERTY(QObject* outbox READ outbox CONSTANT)
    Q_PROPERTY(QObject* mediaHistory READ mediaHistory CONSTANT)
    // The account's private scratchpad; the panel is its only QML surface.
    Q_PROPERTY(QObject* scratchpad READ scratchpad CONSTANT)
    Q_PROPERTY(CryptoBootstrapModel* cryptoBootstrap READ cryptoBootstrap CONSTANT)
    Q_PROPERTY(QVariantList sessionDevices READ sessionDevices NOTIFY sessionDevicesChanged)
    Q_PROPERTY(bool idleTrimBlocked MEMBER m_idleTrimBlocked)
    Q_PROPERTY(bool timelineWindowActive MEMBER m_timelineWindowActive)
    Q_PROPERTY(bool activeRoomAtLatest READ activeRoomAtLatest
                   WRITE setActiveRoomAtLatest NOTIFY activeRoomAtLatestChanged)
    Q_PROPERTY(bool activeRoomHydrating READ activeRoomHydrating
                   WRITE setActiveRoomHydrating
                   NOTIFY activeRoomHydratingChanged)
    Q_PROPERTY(bool sessionDevicesLoading READ sessionDevicesLoading NOTIFY sessionDevicesChanged)
    Q_PROPERTY(QString sessionDeviceRenameError READ sessionDeviceRenameError
                   NOTIFY sessionDevicesChanged)
    Q_PROPERTY(bool sessionDeviceRenaming READ sessionDeviceRenaming
                   NOTIFY sessionDevicesChanged)
    Q_PROPERTY(bool sessionDevicesFailed READ sessionDevicesFailed NOTIFY sessionDevicesChanged)
    Q_PROPERTY(SpaceManager* spaces READ spaces CONSTANT)
    Q_PROPERTY(ThreadManager* threads READ threads CONSTANT)
    Q_PROPERTY(PresenceManager* presence READ presence CONSTANT)
    Q_PROPERTY(GameActivity* gameActivity READ gameActivity CONSTANT)
    Q_PROPERTY(MusicActivity* musicActivity READ musicActivity CONSTANT)
    Q_PROPERTY(ActivityPause* activityPause READ activityPause CONSTANT)
    Q_PROPERTY(PrivacyOverview* privacyOverview READ privacyOverview CONSTANT)
    Q_PROPERTY(TrustOnboarding* trustOnboarding READ trustOnboarding CONSTANT)
    Q_PROPERTY(WorkspacePresets* workspacePresets READ workspacePresets CONSTANT)
    Q_PROPERTY(CallController* calls READ calls CONSTANT)
    Q_PROPERTY(RtcController* rtc READ rtc CONSTANT)
    Q_PROPERTY(SfuCallController* groupCall READ groupCall CONSTANT)
    Q_PROPERTY(QObject *callCaptions READ callCaptions CONSTANT)
    Q_PROPERTY(CallDeviceController* callDevices READ callDevices CONSTANT)
    Q_PROPERTY(CallSoundController* callSounds READ callSounds CONSTANT)
    Q_PROPERTY(SoundRegistry* soundRegistry READ soundRegistry CONSTANT)
    Q_PROPERTY(AudioDeviceTester* audioTester READ audioTester CONSTANT)
    Q_PROPERTY(PinnedMessagesController* pinned READ pinned
                   NOTIFY focusedPaneChanged)
    Q_PROPERTY(RoomPollsController* roomPolls READ roomPolls
                   NOTIFY focusedPaneChanged)
    Q_PROPERTY(SavedMessagesController* savedMessages READ savedMessages CONSTANT)
    Q_PROPERTY(RemindersController* reminders READ reminders CONSTANT)
    Q_PROPERTY(MessageExpiryController* messageExpiry READ messageExpiry CONSTANT)
    Q_PROPERTY(FollowUpController* followUps READ followUps CONSTANT)
    Q_PROPERTY(MeetingNotesController* meetingNotes READ meetingNotes CONSTANT)
    Q_PROPERTY(RoomKnowledgeController* roomKnowledge READ roomKnowledge CONSTANT)
    Q_PROPERTY(AutomationRulesController* automation READ automation CONSTANT)
    Q_PROPERTY(bool quietHoursActive READ quietHoursActive NOTIFY quietHoursActiveChanged)
    Q_PROPERTY(RoomUpgradeController* roomUpgrade READ roomUpgrade CONSTANT)
    Q_PROPERTY(OpenRoomPermissions* openRoomPermissions
                   READ openRoomPermissions NOTIFY focusedPaneChanged)
    Q_PROPERTY(ThreadController* thread READ thread
                   NOTIFY focusedPaneChanged)
    Q_PROPERTY(ContextController* eventContext READ eventContext CONSTANT)
    Q_PROPERTY(ConversationController* conversations READ conversations CONSTANT)
    Q_PROPERTY(RoomDiscoveryController* discovery READ discovery CONSTANT)
    Q_PROPERTY(MessageSearchController* messageSearch READ messageSearch CONSTANT)
    Q_PROPERTY(UiaController* uia READ uia CONSTANT)
    Q_PROPERTY(PasswordChangeController* passwordChange READ passwordChange CONSTANT)
    Q_PROPERTY(AccountManagementController* accountManagement READ accountManagement CONSTANT)
    Q_PROPERTY(RoomKeyExportController* roomKeyExport READ roomKeyExport CONSTANT)
    Q_PROPERTY(StoreUnlockController* storeUnlock READ storeUnlock CONSTANT)
    Q_PROPERTY(StoreProtectionController* storeMigration READ storeMigration CONSTANT)
    Q_PROPERTY(PortableBackupController* portableBackup READ portableBackup CONSTANT)
    Q_PROPERTY(RecoveryBundleExportController* recoveryBundleExport
                   READ recoveryBundleExport CONSTANT)
    Q_PROPERTY(ArchiveExportController* archiveExport READ archiveExport CONSTANT)
    Q_PROPERTY(RoomExportController* roomExport READ roomExport CONSTANT)
    Q_PROPERTY(OfflinePackController* offlinePacks READ offlinePacks CONSTANT)
    Q_PROPERTY(ModerationController* moderation READ moderation CONSTANT)
    Q_PROPERTY(PushRulesController* pushRules READ pushRules CONSTANT)
    Q_PROPERTY(NotificationTroubleshooter* notificationTroubleshooter
                   READ notificationTroubleshooter CONSTANT)
    Q_PROPERTY(ForwardController* forward READ forward CONSTANT)
    Q_PROPERTY(BulkRedactionController* bulkRedaction READ bulkRedaction CONSTANT)
    Q_PROPERTY(RoomInfoController* roomInfo READ roomInfo CONSTANT)
    Q_PROPERTY(SpaceModerationController* spaceModeration
                   READ spaceModeration CONSTANT)
    Q_PROPERTY(RoomClosureController* roomClosure READ roomClosure CONSTANT)
    Q_PROPERTY(MediaBridge* mediaBridge READ mediaBridge CONSTANT)
    Q_PROPERTY(FileChooser* files READ files CONSTANT)
    Q_PROPERTY(LogExportController* logExport READ logExport CONSTANT)
    Q_PROPERTY(DownloadsController* downloads READ downloads CONSTANT)
    Q_PROPERTY(AccountAvatarStore* accountAvatars READ accountAvatars CONSTANT)
    Q_PROPERTY(MediaVisibilityStore* mediaVisibility READ mediaVisibility
                   CONSTANT)
    Q_PROPERTY(VoiceRecorder* voiceRecorder READ voiceRecorder CONSTANT)
    Q_PROPERTY(QObject *ai READ ai CONSTANT)
    Q_PROPERTY(QObject *summaries READ summaries CONSTANT)
    Q_PROPERTY(QString voiceOwner READ voiceOwner NOTIFY voiceOwnerChanged)
    Q_PROPERTY(MediaPlaybackController* playback READ playback CONSTANT)
    Q_PROPERTY(VoicePlaybackController* voicePlayback READ voicePlayback
                   CONSTANT)
    Q_PROPERTY(SharedPlaybackController* sharedPlayback READ sharedPlayback
                   CONSTANT)
    Q_PROPERTY(DocumentController* document READ document CONSTANT)
    Q_PROPERTY(SharedPlaybackPlayer* sharedPlaybackPlayer
                   READ sharedPlaybackPlayer CONSTANT)
    Q_PROPERTY(QVariantMap sharedPlaybackInvitation
                   READ sharedPlaybackInvitation
                   NOTIFY sharedPlaybackInvitationChanged)
    Q_PROPERTY(PaginationController* pagination READ pagination
                   NOTIFY focusedPaneChanged)
    Q_PROPERTY(ReadReceiptCoordinator* readReceipts READ readReceipts
                   NOTIFY focusedPaneChanged)
    Q_PROPERTY(LinkPreviewController* linkPreviews READ linkPreviews CONSTANT)
    Q_PROPERTY(GifSearchController* gif READ gif CONSTANT)
    Q_PROPERTY(GifSendController* gifSend READ gifSend CONSTANT)
    Q_PROPERTY(StickerPackManager* stickers READ stickers CONSTANT)
#ifdef LIGHTNING_UPDATER_ENABLED
    Q_PROPERTY(lightning::update::UpdateManager* updateManager READ updateManager CONSTANT)
#else
    Q_PROPERTY(QObject* updateManager READ updateManager CONSTANT)
#endif
    Q_PROPERTY(TimelineScrollController* timelineScroll READ timelineScroll
                   NOTIFY focusedPaneChanged)
    Q_PROPERTY(TimelineScrollController* threadScroll READ threadScroll
                   NOTIFY focusedPaneChanged)

public:
    enum Screen {
        LoginScreen = 0,
        MainScreen = 1,
        SettingsScreen = 2,
        BootScreen = 3,
    };
    Q_ENUM(Screen)

    enum Backend {
        HttpBackend = 0,
        MockBackend = 1,
        RustBackend = 2,
    };
    Q_ENUM(Backend)

    static bool isBackendCompiled(Backend backend);

    explicit AppController(Backend backend = HttpBackend,
                           bool screenshotDemo = false,
                           QObject *parent = nullptr);
    using SecretStoreFactory =
        std::function<std::unique_ptr<SecretStore>(QObject *parent)>;
    AppController(Backend backend, bool screenshotDemo,
                  SecretStoreFactory secretStoreFactory,
                  QObject *parent = nullptr);
    ~AppController() override;

    // Quiesce background work (playback, sync) while the event dispatcher is
    // still valid, so no worker posts events during teardown (avoids
    // QEventDispatcherWin32 "Invalid window handle" on close). Wired to
    // aboutToQuit; idempotent.
    void prepareForShutdown();
    bool isShuttingDown() const { return m_shuttingDown; }

    Screen currentScreen() const { return m_currentScreen; }
    QString currentRoomId() const { return m_currentRoomId; }
    RoomTabsController *roomTabs() const { return m_roomTabs.get(); }
    bool roomTabsRestoringAnchor() const;
    int roomTabsAnchorRestoresForTest() const;
    bool loggedIn() const;
    QString appVersion() const { return QStringLiteral(APP_VERSION); }
    QString emojiFontFamily() const;

    // A QFont with the emoji face as a fallback family. QML's font type has
    // no `families`, so this is the only way to give mixed text colour emoji.
    Q_INVOKABLE QFont textFontWithEmoji(const QString &family, int pixelSize,
                                        bool italic = false) const;

    // The shared matching fold for QML text surfaces (textfold::foldForSearch).
    Q_INVOKABLE QString foldForSearch(const QString &text) const;

    // Custom application icon. The file is validated and normalized by
    // appicon::normalizeIconBytes (raster only, SVG refused) and a copy is
    // stored under app data. Returns "" on success or a translated error.
    // Launchers keep the packaged icon from the installed desktop entry.
    Q_INVOKABLE QString setCustomAppIconFromFile(const QUrl &fileUrl);
    Q_INVOKABLE void resetCustomAppIcon();

    Q_INVOKABLE static QRect centredWindowRect(int width, int height);

    static bool windowGeometryIsReachable(const QRect &geometry);
    static QRect fitWindowGeometry(const QRect &geometry);
    static QRect fitWindowGeometry(const QRect &geometry,
                                   const QList<QRect> &screenAreas);

    Q_INVOKABLE void noteWindowPlacement(const QString &how, int x, int y,
                                         int width, int height) const;
    QString appIconSource() const;
    bool screenshotDemoActive() const { return m_screenshotDemoActive; }
    // Development-only: enter demo mode and auto-login the demo account. A
    // no-op unless the mock backend is active.
    void beginScreenshotDemo(const QString &initialAccount = QString());
    void applyDemoLaunchOptions(const QString &scenario, const QString &theme,
                                const QString &appearance, const QString &size,
                                bool hideControls);
    QObject *demoController() const { return m_demoController; }
#ifdef LIGHTNING_ENABLE_SCREENSHOT_DEMO
    void stageDemoVerification(const QString &otherDevice,
                               const QVariantList &emojis);
#endif
    QString backendName() const;
    bool serverRoomNotificationModes() const;
    QString connectionStatus() const { return m_connectionStatus; }
    QString syncModeLabel() const;
    bool systemDarkMode() const;
    bool softwareRenderer() const { return m_softwareRenderer; }
    void setSoftwareRenderer(bool software);
    bool softwareRendererNoticeVisible() const
    {
        return m_softwareRendererNoticeVisible;
    }
    void setGlRenderer(const QString &glRenderer);
    Q_INVOKABLE void dismissSoftwareRendererNotice();
    QString softwareRendererNoticeContext() const
    {
        return m_softwareRendererNoticeContext;
    }
    bool animationsSuspended() const { return m_animationsSuspended; }
    bool initialSyncDone() const;
    QString rustDeviceIdRedacted() const;
    bool localRustResetRequired() const { return m_localRustResetRequired; }
    // Public (not Q_INVOKABLE) so C++ tests can set the state; the real
    // source is a Rust-backend rejection a mock test cannot produce.
    void setLocalSessionFailure(const QString &reasonCode,
                                const QString &userId,
                                const QString &homeserver);
    void clearLocalSessionFailure()
    { setLocalSessionFailure(QString{}, QString{}, QString{}); }
    bool signInErrorExplainedByCard() const;
    QString localSessionFailureReasonCode() const
    { return m_localSessionFailureReason; }
    QString localSessionFailureUserId() const
    { return m_localSessionFailureUserId; }
    QString localSessionFailureHomeserver() const
    { return m_localSessionFailureHomeserver; }
    QStringList accountRemovalLeftovers() const { return m_removalLeftovers; }
    bool accountSwitching() const { return m_accountSwitching; }
    bool keyringUnavailable() const { return m_keyringUnavailable; }
    QString mediaKeepState() const;
    QString storeProtectionState() const { return m_storeProtectionState; }
    bool storeProtectionAvailable() const;
    void setStoreProtectionActualForTest(const QString &actualState);

    SettingsManager *settings() const;
    AppLockController *appLock() const { return m_appLock.get(); }
    ArchiveOpenController *archiveOpen() const { return m_archiveOpen.get(); }
    ArchiveModel *archiveModel() const { return m_archiveModel.get(); }
    Q_INVOKABLE void openArchiveViewer();
    Q_INVOKABLE QString exportArchiveRoomText(const QUrl &fileUrl,
                                              bool allowPlaintext);
    ShortcutRegistry *shortcuts() const;
    GlobalShortcutsPortal *globalShortcuts() const { return m_globalShortcuts.get(); }
    LocalizationManager *localization() const;
    CustomThemeStore *customTheme() const;
    NetworkRouteController *networkRoute() const;
    RailLayoutStore *railLayout() const;
    RailEntryModel *railEntries() const;
    ProfileBannerManager *banners() const;
    ChatBackdropController *backdrops() const { return m_backdrops.get(); }
    SettingsSyncController *settingsSync() const { return m_settingsSync.get(); }
    NameColorManager *nameColors() const;
    ProfileBioManager *bio() const;
    ProfileFieldsManager *profileFields() const;
    UserProfileResolver *userProfiles() const { return m_userProfiles.get(); }
    ProfileBadges *badges() const;
    ImageCropper *imageCrop() { return &m_imageCrop; }
    AuthManager *auth() const;
    AccountManager *accounts() const;
    bool liveAccountsLabsAvailable() const
    { return m_liveAccountsLabsAvailable; }
    bool liveAccountsActive() const { return m_sessionPool != nullptr; }
    AccountActivityModel *accountActivity() const
    { return m_accountActivity.get(); }
    AccountListModel *accountList() const { return m_accountList.get(); }
    UnifiedInboxModel *unifiedInbox() const
    { return m_accountActivity ? m_unifiedInbox : nullptr; }
    Q_INVOKABLE bool openUnifiedInboxEntry(const QString &accountUserId,
                                           const QString &roomId,
                                           const QString &eventId,
                                           const QString &threadRootId);
    int liveAccountCount() const { return m_liveAccountCount; }
    bool liveAccountsMemoryPressure() const { return m_liveAccountsMemoryPressure; }
    int maxLiveAccounts() const;
    int maxPinnedAccounts() const;
    Q_INVOKABLE QString setAccountKeepRunning(const QString &userId, bool on);
    RoomListModel *roomList() const;
    RoomBatchController *roomBatch() const { return m_roomBatch.get(); }
    OrganizationUndoController *organizationUndo() const { return m_organizationUndo.get(); }
    Q_INVOKABLE int currentKeyboardModifiers() const;
    RoomListModel *allRooms() const;
    SpaceChannelModel *spaceChannels() const;
    WidgetController *widgets() const { return m_widgets.get(); }
    QuickSwitcherModel *quickSwitcher() const;
    ConversationPane *primaryPane() const { return m_primaryPane.get(); }
    ConversationPane *focusedPane() const;
    PaneManager *panes() const;
    WorkspaceController *workspaces() const;
    quint64 accountLifecycleGeneration() const
    { return m_paneLifecycleGeneration; }
    // Test-only: a second pane sharing the live client, settings and drafts.
    Q_INVOKABLE ConversationPane *createDetachedPaneForTest();
    // Test-only: the mock backend keeps anchors in memory otherwise, so a
    // restart test cannot prove the file round-trip.
    void setAnchorPersistenceForTest(bool on);
    bool anchorPersistenceEnabled() const
    { return m_backend == RustBackend || m_anchorPersistenceForTest; }
    TimelineModel *timeline() const { return focusedPane()->timeline(); }
    QAbstractItemModel *timelineView() const
    { return focusedPane()->timelineView(); }
    MessageComposer *composer() const { return focusedPane()->composer(); }
    QObject *richComposer() const { return focusedPane()->richComposer(); }
    QObject *scratchpad() const;
    MentionSuggestionModel *mentionSuggestions() const
    { return focusedPane()->mentionSuggestions(); }
    EmojiCatalog *emojiCatalog() const { return m_emojiCatalog.get(); }
    MediaManager *media() const;
    CryptoManager *crypto() const;
    QrLoginController *qrLogin() const { return m_qrLogin.get(); }
    PolicyListController *policy() const { return m_policy.get(); }
    RoomCardsController *roomCards() const { return m_roomCards.get(); }
    PollDecision *pollDecision() const { return m_pollDecision.get(); }
    PollCloseController *pollClose() const { return m_pollClose.get(); }
    ModerationQueueController *moderationQueue() const { return m_moderationQueue.get(); }
    AboutController *about() const { return m_about.get(); }
    CryptoHealthModel *cryptoHealth() const { return m_cryptoHealth.get(); }
    IdentityChangeModel *identityChanges() const { return m_identityChanges.get(); }
    RecoveryCenter *recovery() const { return m_recovery.get(); }
    RecoveryCenterModel *recoveryCenter() const { return m_recoveryCenter.get(); }
    QObject *backup() const;
    QObject *accountPrefs() const;
    QObject *scheduledSends() const;
    QObject *drafts() const { return m_draftStore.get(); }
    QObject *snippets() const { return m_snippets.get(); }
    QObject *activity() const;
    QObject *outbox() const;
    QObject *mediaHistory() const;
    CryptoBootstrapModel *cryptoBootstrap() const
    { return m_cryptoBootstrap.get(); }
    Q_INVOKABLE void refreshCryptoHealth();
    QVariantList sessionDevices() const { return m_sessionDevices; }
    bool sessionDevicesLoading() const { return m_sessionDevicesLoading; }
    bool sessionDevicesFailed() const { return m_sessionDevicesFailed; }
    Q_INVOKABLE void refreshSessionDevices();
    Q_INVOKABLE quint64 clearStoredMedia();
    Q_INVOKABLE void renameSessionDevice(const QString &deviceId,
                                         const QString &name);
    QString sessionDeviceRenameError() const { return m_sessionDeviceRenameError; }
    bool sessionDeviceRenaming() const { return m_sessionDeviceRenameOp != 0; }
    bool activeRoomAtLatest() const { return m_activeRoomAtLatest; }
    bool activeRoomHydrating() const { return m_activeRoomHydrating; }
    void setActiveRoomAtLatest(bool atLatest);
    void setActiveRoomHydrating(bool hydrating);
    SpaceManager *spaces() const;
    ThreadManager *threads() const;
    PresenceManager *presence() const;
    GameActivity *gameActivity() const;
    MusicActivity *musicActivity() const;
    ActivityPause *activityPause() const;
    PrivacyOverview *privacyOverview() const;
    TrustOnboarding *trustOnboarding() const;
    WorkspacePresets *workspacePresets() const;
    CallController *calls() const;
    Q_INVOKABLE bool startCall(const QString &roomId, bool withVideo = false);
    Q_INVOKABLE bool canStartCall(const QString &roomId) const;
    QString legacyCallPeer(const QString &roomId) const;
    Q_INVOKABLE QVariantMap callFormats(const QString &roomId) const;
    Q_INVOKABLE QString preferredCallLane(const QString &roomId) const;
    /// Latest terminal outbound result for a room, or an empty map. Memory
    /// only: it survives room changes for this account and never persists.
    Q_INVOKABLE QVariantMap callResultNotice(const QString &roomId) const;
    Q_INVOKABLE void dismissCallResultNotice(const QString &roomId);
    Q_INVOKABLE bool canRedialCall(const QString &roomId) const;
    Q_INVOKABLE bool redialCall(const QString &roomId);
    quint64 callResultRevision() const { return m_callResultRevision; }
    int callGateRevision() const { return m_callGateRevision; }
    RtcController *rtc() const;
    SfuCallController *groupCall() const;
    QObject *callCaptions();
    CallDeviceController *callDevices() const;
    CallSoundController *callSounds() const;
    SoundRegistry *soundRegistry() const;
    AudioDeviceTester *audioTester() const;
    void enableCallSounds();
    void enableCallMediaEngine();

private:

    void applyPrivacyPreferences();
    void applyThreadStyle(bool reopen);
    void applyShowHiddenEvents(bool reopen);
    void reopenCurrentRoomTimeline();
    void applyReceiptThreading();
    void applyStrictDeviceTrust();
    friend class PrivacySettingsQmlTest;
    void applyKeepMediaOnDevice();
    void applyEventCacheRetentionDays();
    bool notificationActionIsForCurrentAccount(const QString &accountUserId);
    bool claimAccountBoundOpen(const QString &accountUserId,
                               const QString &roomId, const QString &eventId,
                               const QString &threadRootId);
    struct ParkedOpen;
    void switchToAccountImpl(const QString &userId, const ParkedOpen *action);
    void copyImageBytesToClipboard(const QList<quint64> &requestIds, bool ok,
                                   const QByteArray &bytes,
                                   const QString &category);

public:
    QString restoreRoomIdForTest() const { return m_restoreRoomId; }
    void setRestoreWindowMsForTest(int ms) { m_restoreWindowMs = ms; }
    void armRestoreForTest(const QString &roomId) { armRestoreRoom(roomId); }
    NotificationManager *notificationsForTest() const
    { return m_notifications.get(); }
    std::shared_ptr<lightning::WorkPermits> workPermitsForTest() const;
    lightning::accounts::SessionPool *sessionPoolForTest() const
    { return m_sessionPool.get(); }
    const lightning::accounts::RevocationProofs &revocationProofsForTest() const
    { return m_revocationProofs; }
    QStringList liveAccountsStepsForTest() const { return m_liveAccountsSteps; }
    void setLiveAccountsQuitBudgetMsForTest(int ms)
    { m_liveAccountsQuitBudgetMs = ms; }
    void setParkedOpenTimeoutMsForTest(int ms) { m_parkedOpenTimeoutMs = ms; }
    void setMatrixLinkResolveBudgetMsForTest(int ms) { m_matrixLinkResolveBudgetMs = ms; }
    bool hasParkedOpenForTest() const { return m_parkedOpen.has_value(); }
    // Date-jump deadline seams; the lookup is injected so the read path is
    // exercised without a live homeserver.
    void setDateJumpLookupForTest(
        std::function<quint64(const QString &, qint64)> lookup);
    void setDateJumpClockForTest(std::function<qint64()> clock);
    void expireDateJumpsForTest();
    int pendingDateJumpsForTest() const { return int(m_pendingDateJumps.size()); }
    void setParkedOpenForTest(const QString &userId, const QString &roomId,
                              const QString &eventId,
                              const QString &threadRootId, quint64 epoch);
    PinnedMessagesController *pinned() const { return focusedPane()->pinned(); }
    RoomPollsController *roomPolls() const { return focusedPane()->roomPolls(); }
    SavedMessagesController *savedMessages() const { return m_savedMessages.get(); }
    RemindersController *reminders() const { return m_reminders.get(); }
    MessageExpiryController *messageExpiry() const
    { return m_messageExpiry.get(); }
    FollowUpController *followUps() const { return m_followUps.get(); }
    MeetingNotesController *meetingNotes() const { return m_meetingNotes.get(); }
    RoomKnowledgeController *roomKnowledge() const
    { return m_roomKnowledge.get(); }
    AutomationRulesController *automation() const { return m_automation.get(); }
    bool quietHoursActive() const { return m_quietHoursActive; }
    RoomUpgradeController *roomUpgrade() const { return m_roomUpgrade.get(); }
    OpenRoomPermissions *openRoomPermissions() const
    { return focusedPane()->openRoomPermissions(); }
    ThreadController *thread() const { return focusedPane()->thread(); }
    ContextController *eventContext() const { return m_eventContext.get(); }
    ConversationController *conversations() const { return m_conversations.get(); }
    RoomDiscoveryController *discovery() const { return m_discovery.get(); }
    MessageSearchController *messageSearch() const { return m_messageSearch.get(); }
    UiaController *uia() const { return m_uia.get(); }
    PasswordChangeController *passwordChange() const
    {
        return m_passwordChange.get();
    }
    AccountManagementController *accountManagement() const
    {
        return m_accountManagement.get();
    }
    RoomKeyExportController *roomKeyExport() const
    {
        return m_roomKeyExport.get();
    }
    StoreUnlockController *storeUnlock() const
    {
        return m_storeUnlock.get();
    }
    StoreProtectionController *storeMigration() const
    {
        return m_storeMigration.get();
    }
    PortableBackupController *portableBackup() const
    {
        return m_portableBackup.get();
    }
    RecoveryBundleExportController *recoveryBundleExport() const
    {
        return m_recoveryBundleExport.get();
    }
    ArchiveExportController *archiveExport() const
    {
        return m_archiveExport.get();
    }
    RoomExportController *roomExport() const { return m_roomExport.get(); }
    OfflinePackController *offlinePacks() const
    {
        return m_offlinePacks.get();
    }
    ModerationController *moderation() const { return m_moderation.get(); }
    PushRulesController *pushRules() const { return m_pushRules.get(); }
    NotificationTroubleshooter *notificationTroubleshooter() const
    { return m_notificationTroubleshooter.get(); }
    ForwardController *forward() const { return m_forward.get(); }
    BulkRedactionController *bulkRedaction() const { return m_bulkRedaction.get(); }
    Q_INVOKABLE bool activeAccountIsOAuth() const
    {
        return m_settings
               && m_settings->isOAuthAccount(m_settings->activeAccountUserId());
    }
    RoomInfoController *roomInfo() const { return m_roomInfo.get(); }
    SpaceModerationController *spaceModeration() const
    {
        return m_spaceModeration.get();
    }
    RoomClosureController *roomClosure() const { return m_roomClosure.get(); }
    MediaBridge *mediaBridge() const { return m_mediaBridge.get(); }
    FileChooser *files() const { return m_fileChooser.get(); }
    LogExportController *logExport() const { return m_logExport.get(); }
    DownloadsController *downloads() const { return m_downloads.get(); }
    AccountAvatarStore *accountAvatars() const
    {
        return m_accountAvatars.get();
    }
    MediaVisibilityStore *mediaVisibility() const
    { return m_mediaVisibility.get(); }
    VoiceRecorder *voiceRecorder()
    {
        if (!m_voiceRecorder)
            m_voiceRecorder = std::make_unique<VoiceRecorder>(this);
        return m_voiceRecorder.get();
    }
    QObject *ai();
    QObject *summaries();
    int aiSourceTrackingCountForTest() const;
    TimelineModel *aiModelForSource(const lightning::ai::SourceScope &source,
                                    const QString &eventId) const;
#ifdef LIGHTNING_ENABLE_LOCAL_AI
    Q_INVOKABLE QVariantMap dictationOwner(const QString &kind,
                                          const QString &paneId = QString()) const;
#endif
    QString voiceOwner() const { return m_voiceOwner; }
    Q_INVOKABLE bool startVoiceRecording(const QString &owner);
    Q_INVOKABLE bool voiceRecordingBusy() const;
    void setVoiceRecorderForTest(std::unique_ptr<VoiceRecorder> recorder);
    Q_INVOKABLE void endVoiceRecording();
    Q_INVOKABLE void cancelVoiceRecording();
    // Delete a finalized recording the user chose not to send. Only deletes
    // a file the recorder itself produced, never an arbitrary QML path.
    Q_INVOKABLE bool discardPreparedVoice(const QString &localPath);
    MediaPlaybackController *playback() const { return m_playback.get(); }
    VoicePlaybackController *voicePlayback() const
    {
        return m_voicePlayback.get();
    }
    SharedPlaybackController *sharedPlayback() const
    {
        return m_sharedPlayback.get();
    }
    DocumentController *document() const { return m_document.get(); }
    SharedPlaybackPlayer *sharedPlaybackPlayer() const
    {
        return m_sharedPlaybackPlayer.get();
    }
    QVariantMap sharedPlaybackInvitation() const;
    static QVariantMap remoteInvitationSource(
        const QVariantMap &resolvedSource, const QString &expectedRevision);
    static QVariantMap remoteInvitationSource(
        const QList<QVariantMap> &resolvedSources,
        const QString &expectedRevision);
    QString voicePrefetchKey() const { return m_voicePrefetchKey; }
    int voicePrefetchDropsForTest() const { return m_voicePrefetchDrops; }
    PaginationController *pagination() const { return focusedPane()->pagination(); }
    ReadReceiptCoordinator *readReceipts() const
    { return focusedPane()->readReceipts(); }
    LinkPreviewController *linkPreviews() const { return m_linkPreviews.get(); }
    GifSearchController *gif() const { return m_gif.get(); }
#ifdef LIGHTNING_UPDATER_ENABLED
    lightning::update::UpdateManager *updateManager() const { return m_updateManager.get(); }
#else
    QObject *updateManager() const { return nullptr; }
#endif
    GifSendController *gifSend() const { return m_gifSend.get(); }
    StickerPackManager *stickers() const { return m_stickers.get(); }
    TimelineScrollController *timelineScroll() const
    { return focusedPane()->timelineScroll(); }
    TimelineScrollController *threadScroll() const
    { return focusedPane()->threadScroll(); }
    SecretStore *secretStore() const { return m_secretStore.get(); }

public Q_SLOTS:
    void setCurrentRoomId(const QString &roomId);
    void showLogin();
    bool showMain();
    void showSettings();
    void openRoom(const QString &roomId);
    void openMatrixLink(const QString &link);
    // From argv or a second launch: held until a signed-in MainScreen takes it.
    void queueExternalMatrixLink(const QString &link)
    {
        m_externalMatrixLink = link;
        Q_EMIT externalMatrixLinkQueued();
    }
    QString takeExternalMatrixLink();
    QString userIdFromMatrixLink(const QString &link) const;
    bool matrixLinkAccountChoicePending() const
    { return m_pendingMatrixLink.has_value() && m_pendingMatrixLink->choosing; }
    Q_INVOKABLE bool chooseMatrixLinkAccount(const QString &accountUserId);
    Q_INVOKABLE void cancelMatrixLinkChoice();
    Q_INVOKABLE bool matrixLinkCurrent(const QString &request) const;
    Q_INVOKABLE bool resolveMatrixLink(const QString &request);
    Q_INVOKABLE bool completeMatrixLink(const QString &request);
    Q_INVOKABLE bool joinMatrixLink(const QString &request);
    Q_INVOKABLE bool knockMatrixLink(const QString &request, const QString &reason);
    Q_INVOKABLE void cancelMatrixLink(const QString &request);

    void openSpaceHome(const QString &spaceId);
    // Switches the Space selection and returns to the room last opened inside
    // that Space (an empty id is Home/no Space, its own scope), falling back
    // to openSpaceHome's behaviour when nothing joinable is remembered.
    Q_INVOKABLE void openSpace(const QString &spaceId);
    Q_INVOKABLE void openLobby();
    Q_INVOKABLE bool navigateBack();
    Q_INVOKABLE bool navigateRoomBack();
    Q_INVOKABLE bool navigateRoomForward();
    /// Opens the next (or previous) room in the order the room list shows,
    /// wrapping at the ends. Invites, Spaces and headers are skipped.
    Q_INVOKABLE bool openAdjacentRoom(bool backward, bool unreadOnly = false);
    /// Switches to the next (or previous) signed-in account in saved order,
    /// wrapping at the ends, through switchToAccount().
    Q_INVOKABLE bool switchToAdjacentAccount(bool backward);
    Q_INVOKABLE void recordSearchResult(const QString &roomId,
                                      const QString &eventId);
    Q_INVOKABLE bool navigateRoomHistoryFromKeyboard(QQuickItem *within,
                                                     bool forward);
    Q_INVOKABLE void installMouseNavigation(QQuickItem *within);
    Q_INVOKABLE void installSettingsNavigation(QQuickItem *within);
    Q_INVOKABLE bool hasOpenPopup(QQuickItem *within) const;
    void clearRoomHistoryForTest() { m_roomHistory.clear(); }
    Q_INVOKABLE bool dismissPopupForEscape(QQuickItem *within);
    Q_INVOKABLE void requestComposerFocus(const QString &roomId);
    // Clears the launch focus request once QML has acted on it.
    Q_INVOKABLE void consumeStartupComposerFocus(const QString &roomId);
    Q_INVOKABLE void redriveStartupComposerFocus();
    // Creates a paused shared-playback invitation for a validated media row.
    // The timeline model re-resolves the account, room and source identity.
    Q_INVOKABLE quint64 startSharedPlayback(QObject *timelineModel,
                                            const QString &roomId,
                                            const QString &eventId,
                                            bool spoilerRevealed);
    Q_INVOKABLE void clearSharedPlaybackInvitation();
    void primeSharedPlaybackStartForTest(quint64 opId, const QString &roomId,
                                         const QString &eventId,
                                         const QVariantMap &source);
    bool sharedPlaybackStartPendingForTest() const
    {
        return m_sharedPlaybackStartOpId != 0
               || !m_sharedPlaybackPendingSource.isEmpty()
               || !m_sharedPlaybackPendingRoomId.isEmpty()
               || !m_sharedPlaybackPendingEventId.isEmpty();
    }
    quint64 sharedPlaybackStartOpIdForTest() const
    {
        return m_sharedPlaybackStartOpId;
    }
    void clearSharedPlaybackPending();
    void setSharedPlaybackPendingForTest(quint64 opId,
                                         const QVariantMap &source,
                                         const QString &roomId,
                                         const QString &eventId);
    bool hasSharedPlaybackPendingForTest() const
    {
        return m_sharedPlaybackStartOpId != 0;
    }

    Q_INVOKABLE void setRoomNotificationMode(const QString &roomId, int mode);
    Q_INVOKABLE void setSpaceMuted(const QString &spaceId, bool mute);
    Q_INVOKABLE bool spaceIsMuted(const QString &spaceId) const;
    Q_INVOKABLE void markSpaceRead(const QString &spaceId);
    Q_INVOKABLE void registerMainWindow(QObject *window);
    static bool focusBelongsToMainWindow(const QWindow *main,
                                         const QWindow *focus);
    Q_INVOKABLE quint64 jumpToDate(qint64 timestampMs);

    Q_INVOKABLE int exportableMessageCount() const;
    Q_INVOKABLE QString suggestedExportFileName(const QString &format) const;
    Q_INVOKABLE QString startRoomExport(const QUrl &fileUrl,
                                        const QString &format,
                                        const QString &range, int count,
                                        const QString &fromDate,
                                        const QString &toDate,
                                        bool includeAttachments,
                                        int sizeLimitMb,
                                        bool includeEncryptedText);
    Q_INVOKABLE QString startArchiveExport(const QUrl &fileUrl,
                                           const QString &passphrase,
                                           bool includeMedia,
                                           int mediaBudgetMb,
                                           bool overwriteConsent,
                                           bool allRooms,
                                           const QVariantList &selectedRoomIds,
                                           int rangeMode,
                                           int limit);
private:
    roomexport::Options exportOptions() const;
public:
    Q_INVOKABLE void requestRoomNotificationMode(const QString &roomId);
    Q_INVOKABLE void requestRoomBridgeInfo(const QString &roomId,
                                           bool allowNetwork);
    Q_INVOKABLE bool roomNotificationModeSyncFailed(const QString &roomId) const;
    bool roomNotificationModeDecidesLocally(const QString &roomId) const;

    Q_INVOKABLE void switchToAccount(const QString &userId);

    bool canEditOwnDisplayName() const;
    bool ownDisplayNameBusy() const { return m_displayNameOp != 0; }
    QString ownDisplayNameError() const { return m_displayNameError; }
    Q_INVOKABLE int ownDisplayNameMaxLength() const { return 255; }
    Q_INVOKABLE int displayNameLength(const QString &name) const;
    // {answerId, answerText, voters:[{userId, name}]} in poll answer order.
    Q_INVOKABLE QVariantList pollVoters(const QString &roomId,
                                       const QString &threadRootId,
                                       const QString &pollEventId) const;
    static QVariantList pollVoterRows(MatrixClient *client,
                                      const QString &roomId,
                                      const QString &threadRootId,
                                      const QString &pollEventId);
    Q_INVOKABLE bool submitOwnDisplayName(const QString &name);
    Q_INVOKABLE bool clearOwnDisplayName();
    Q_INVOKABLE void dismissOwnDisplayNameError();

    bool ownAvatarBusy() const { return m_avatarOp != 0; }
    QString ownAvatarError() const { return m_avatarError; }
    Q_INVOKABLE bool canEditOwnAvatar() const;
    Q_INVOKABLE bool submitOwnAvatar(const QUrl &fileUrl);
    Q_INVOKABLE bool clearOwnAvatar();
    Q_INVOKABLE void dismissOwnAvatarError();

    Q_INVOKABLE void removeAccount(const QString &userId);
    Q_INVOKABLE void retryAccountRemoval();

    Q_INVOKABLE void showSettingsSection(const QString &section);
    Q_INVOKABLE QString takeRequestedSettingsSection();
    Q_INVOKABLE void requestSettingsSearchFocus();
    Q_INVOKABLE bool takeSettingsSearchFocusRequested();

    Q_INVOKABLE void applyControlPalette(const QVariantMap &roles);

    // Recovery-key restore. The key goes straight to Rust and is never
    // stored or logged. No-op on non-Rust backends; results arrive via
    // recoveryStateChanged().
    Q_INVOKABLE void requestRecoverFromBackup(const QString &recoveryKey);

    Q_INVOKABLE void resetLocalRustStore();

    // Reset for an explicit identity; QML never computes paths or deletes
    // files. The login screen uses repairLocalSession() instead.
    Q_INVOKABLE void resetLocalRustSession(const QString &homeserver,
                                           const QString &user);

    Q_INVOKABLE void repairLocalSession();

    Q_INVOKABLE bool localResetHelpsFor(const QString &reasonCode) const;

    Q_INVOKABLE bool retryKeyring();

    // Sanitized support bundle for the clipboard: versions, capabilities,
    // lifecycle state and error categories only. Never tokens, keys,
    // recovery material, message bodies, room ids or paths.
    Q_INVOKABLE QString sessionDiagnosticsText() const;
    Q_INVOKABLE void copySessionDiagnostics();
    // QML calls this after a text copy so the local lock may clear only
    // content Lightning put on the clipboard.
    Q_INVOKABLE void noteClipboardCopy();
    Q_INVOKABLE void closeTransientPopupsForLock(QObject *window);
    Q_INVOKABLE void reopenTransientPopupsAfterUnlock();

    void retryDecryptionInCurrentRoom();

    Q_INVOKABLE void reloadCurrentRoomTimeline(int limit = 30);
    Q_INVOKABLE void showThread(const QString &roomId,
                                const QString &rootEventId);
    Q_INVOKABLE bool openRoomInNewTab(const QString &roomId);
    Q_INVOKABLE void dismissStatusError();
    static int statusErrorExpiryMs(int length);
    void setStatusErrorExpiryMsForTest(int ms);
    void setAccountRootCleanupFailureForTest(bool fail)
    { m_accountRootCleanupFailureForTest = fail; }

    Q_INVOKABLE bool trimHistoryAndJumpToLive();
    static bool historyTrimAllowed(bool rustBackend, bool roomOpen,
                                   bool paginationBusy, bool threadOpen,
                                   int loadedRows, int rowThreshold)
    {
        if (!rustBackend || !roomOpen)
            return false;
        if (paginationBusy)
            return false;
        if (threadOpen)
            return false;
        return loadedRows > rowThreshold;
    }
    Q_INVOKABLE int historyTrimRowThreshold() const { return 400; }

    static constexpr qint64 kIdleLiveTrimQuietMs = 2 * 60 * 1000;
    static bool idleLiveTrimDue(bool followingLatest, qint64 msSinceInput,
                                bool windowActive, bool blocked,
                                bool accountSwitching)
    {
        return followingLatest && msSinceInput >= kIdleLiveTrimQuietMs
            && !windowActive && !blocked && !accountSwitching;
    }
    void setInputIdleProbe(std::function<qint64()> probe)
    { m_inputIdleMs = std::move(probe); }
    bool idleLiveTrimArmed() const { return m_idleLiveTrimTimer.isActive(); }

    Q_INVOKABLE quint64 copyImageToClipboard(const QString &mediaKey);
    Q_INVOKABLE void starChatGif(const QString &mediaKey);
    Q_INVOKABLE bool isChatGifStarred(const QString &mediaKey) const;
    Q_INVOKABLE void unstarChatGif(const QString &mediaKey);

    Q_INVOKABLE void acceptVerification();
    Q_INVOKABLE void confirmVerification();
    Q_INVOKABLE void mismatchVerification();
    Q_INVOKABLE void cancelVerification();

    Q_INVOKABLE void confirmQrVerification();

    Q_INVOKABLE void startOwnVerification();
    // Selects another account and shows the DM/invite disclosure; no request
    // is sent until startUserVerification().
    Q_INVOKABLE void beginUserVerification(const QString &userId,
                                           const QString &displayName);
    Q_INVOKABLE void startUserVerification();

    // Route a locally refused send to its recovery flow; never resends.
    Q_INVOKABLE bool openSendPolicyRecovery(const QString &accountUserId,
                                            const QString &category,
                                            const QStringList &userIds);

    Q_INVOKABLE void requestEncryptionKeys();

    Q_INVOKABLE void refreshSessionTrustState();

    // Import encrypted room keys from a local file. The passphrase goes
    // straight to Rust and is never stored or logged.
    Q_INVOKABLE void importRoomKeys(const QUrl &fileUrl, const QString &passphrase);

    bool verificationActive() const
    {
        return m_verificationStartAttempt != 0 || !m_verificationFlowId.isEmpty();
    }
    QString verificationFlowId() const { return m_verificationFlowId; }
    QString verificationOtherUser() const { return m_verificationOtherUser; }
    QString verificationOtherDevice() const { return m_verificationOtherDevice; }
    QString verificationTargetUserId() const { return m_verificationTargetUserId; }
    QString verificationTargetDisplayName() const
    { return m_verificationTargetDisplayName; }
    bool verificationIsSelfVerification() const { return m_verificationIsSelf; }
    QString verificationState() const { return m_verificationState; }
    QString verificationRole() const { return m_verificationRole; }
    QString verificationCancelReason() const { return m_verificationCancelReason; }
    QString verificationFailureCategory() const { return m_verificationFailureCategory; }
    QString verificationTerminalText() const;
    static QString sessionTrustStateFor(const QString &sdkVerificationState,
                                        bool ownIdentityAvailable,
                                        bool deviceCrossSigned);
    QVariantList verificationEmojis() const { return m_verificationEmojis; }
    QVariantList verificationDecimals() const { return m_verificationDecimals; }
    bool verificationQrAvailable() const { return !m_verificationQrToken.isEmpty(); }
    QString verificationQrImage() const
    {
        return m_verificationQrToken.isEmpty()
            ? QString{}
            : QStringLiteral("image://lightning-qr/") + m_verificationQrToken;
    }
    bool trayAvailable() const { return m_trayAvailable; }
    Q_INVOKABLE bool closeHidesWindow(bool quitIntended) const;
    bool eventFilter(QObject *watched, QEvent *event) override;
    Q_INVOKABLE bool activationRestoresWindow(bool hiddenByClose,
                                              bool windowHidden) const;
    Q_INVOKABLE QUrl defaultFileDialogFolder() const;
    QObject *spellChecker() { return &m_spell; }
    QRect restorableWindowGeometry() const { return m_restorableWindowGeometry; }
    bool verificationQrScanned() const { return m_verificationQrScanned; }
    bool verificationQrConfirming() const { return m_verificationQrConfirming; }
    quint64 verificationOperationIdForTest() const
    { return m_verificationOpId; }

    // Owned here so it outlives the QML engine that holds the provider.
    QrCodeStore *qrCodeStore() { return &m_qrCodeStore; }
    StagedImageStore *stagedImages() { return &m_stagedImages; }

    QString sessionTrustState() const { return m_sessionTrustState; }
    QString recoveryInterruptedState() const { return m_recoveryInterruptedState; }
    bool recoveryInterruptedSessionVerified() const
    { return m_recoveryInterruptedSessionVerified; }
    bool recoveryInterruptedBackupUsable() const
    { return m_recoveryInterruptedBackupUsable; }
    bool strictDeviceTrustEffective() const;
    bool strictDeviceTrustPendingRestart() const
    { return m_settings
             && m_settings->strictDeviceTrust() != strictDeviceTrustEffective(); }
    bool sessionVerificationNeeded() const;
    bool sessionVerificationWarning() const;
    // Dismiss the verification badges for the active account (persisted).
    // Does not claim the session is verified.
    Q_INVOKABLE void dismissVerificationWarning();
    QString sessionDeviceId() const { return m_sessionDeviceId; }
    bool ownIdentityAvailable() const { return m_ownIdentityAvailable; }
    bool crossSigningAvailable() const { return m_crossSigningAvailable; }
    bool encryptionIdentityBroken() const
    { return m_ownDeviceKeyWatch.broken(); }

    QString roomKeyImportState() const { return m_roomKeyImportState; }
    int roomKeyImportImportedCount() const { return m_roomKeyImportImported; }
    int roomKeyImportTotalCount() const { return m_roomKeyImportTotal; }
    int roomKeyImportAffectedRoomCount() const { return m_roomKeyImportAffected; }
    QString roomKeyImportLastMessage() const { return m_roomKeyImportMessage; }
    bool roomKeyImportRunning() const { return m_roomKeyImportRunning; }

Q_SIGNALS:
    void sharedPlaybackInvitationChanged();
    void idleLiveHistoryTrimmed();
    void trayShowRequested();
    void storedMediaCleared(quint64 opId, bool ok, qint64 files, qint64 bytes,
                            const QString &outcome);
    void mediaKeepStateChanged();

    void voiceOwnerChanged();
    void roomNotificationModesRetried(int roomCount);
    void roomNotificationModesRefreshed(int roomCount);
    void roomNotificationModeSent(const QString &roomId, int mode);
    void currentScreenChanged();
    void settingsSectionRequested(const QString &section);
    void settingsDialogActionRequested(const QString &action);
    void settingsSearchFocusRequested();
    void trayAvailableChanged();
    void appIconChanged();
    void initialSyncDoneChanged();
    void accountSwitchingChanged();
    void liveAccountsActiveChanged();
    void liveAccountCountChanged();
    void liveAccountsMemoryPressureChanged();
    void keyringUnavailableChanged();
    void storeProtectionStateChanged();
    void ownDisplayNameStateChanged();
    void ownAvatarStateChanged();
    void ownAvatarSaved();
    void applicationQuitIntended();
    void archiveViewerRequested();
    void ownDisplayNameSaved();
    void currentRoomIdChanged();
    void roomTabsRestoreChanged();
    void roomTabsRestoreFailed();
    void focusedPaneChanged();
    void composerFocusRequested(const QString &roomId);
    void startupComposerFocusRequested(const QString &roomId);
    void loggedInChanged();
    void quietHoursActiveChanged();
    void connectionStatusChanged();
    void syncModeChanged();
    void systemDarkModeChanged();
    void softwareRendererChanged();
    void softwareRendererNoticeVisibleChanged();
    void animationsSuspendedChanged();
    void errorReported(const QString &message);
    void noticeReported(const QString &message);
    void callStartRefused(const QString &message);
    void matrixLinkRequested(const QString &link, const QString &request);
    void matrixLinkNavigationEnded(const QString &request);
    // No account information in the URI and more than one eligible account:
    // the existing account switcher must choose one before anything resolves.
    void matrixLinkAccountChoiceRequested(const QString &link,
                                          const QStringList &accountUserIds);
    void matrixLinkAccountChoiceChanged();
    void externalMatrixLinkQueued();
    /// Row, in the room list's own model, of the room openAdjacentRoom() opened.
    void roomCycled(int row);
    void rustDeviceIdChanged();
    void localRustResetRequiredChanged();
    void localSessionFailureChanged();
    void signInErrorExplainedByCardChanged();
    void recoveryStateChanged(const QString &state, const QString &message);
    void recoveryInterruptedChanged();

    void localRustStoreResetResult(bool ok, const QString &message);

    void timelinesReloadedAfterIgnoreChange(bool room, bool thread);

    void verificationStateChanged();
    // Carries no trust value: consumers must re-read the peer from the SDK.
    void verificationPeerCompleted(const QString &userId);
    void sessionVerificationWarningChanged();
    void sessionDevicesChanged();
    void activeRoomAtLatestChanged();
    void activeRoomHydratingChanged();
    void copyImageFinished(bool ok, const QString &message, quint64 requestId);
    void jumpToDateFinished(quint64 opId, bool ok, const QString &category);
    void notificationOpenRequested(const QString &roomId,
                                   const QString &eventId,
                                   const QString &threadRootId);
    void roomTimelineReady(const QString &roomId);

    void roomNotificationModeSyncStateChanged(const QString &roomId);

    void securityStateChanged();
    void strictDeviceTrustPolicyChanged();
    void encryptionIdentityBrokenChanged();
    void roomKeyImportStateChanged();
    void callGateRevisionChanged();
    void callResultRevisionChanged();
    void roomKeyImportCompleted(int imported, int total, int affectedRooms);

private:
    QString spaceMutePriorKey(const QString &roomId) const;
    void recordSpaceMutePrior(QSettings &store, const QString &roomId,
                              int current) const;
    int spaceUnmuteMode(QSettings &store, const QString &roomId, int current,
                        int *restored) const;
    void refreshOwnProfile(qint64 minIntervalMs);
    static constexpr qint64 kOwnProfileEventRefreshMs = 2000;
    static constexpr qint64 kOwnProfileActivationRefreshMs = 60000;
    void playNextVoiceMessage(const QString &roomId,
                              const QString &afterEventId,
                              const QString &threadRootId,
                              const QVariantList &snapshot);
    QVariantList liveVoiceRun(const QString &roomId,
                              const QString &afterEventId,
                              const QString &threadRootId,
                              bool *known) const;
    QString verificationRoleAtStart(bool isSelf) const;
    bool verificationEventIsCurrent(const QString &flowId, quint64 attempt,
                                    int weStarted) const;
    bool verificationEventIsCurrent(const QString &flowId) const;
#ifdef ENABLE_RUST_SDK_BACKEND
    bool hasCurrentUserVerificationStart();
#endif
    void armStatusErrorExpiry(quint64 seq);
    void clearStatusError(bool keepCallNotice);
    bool statusErrorIsRunningCallNotice() const;
    struct CallResult {
        quint64 accountGeneration = 0;
        quint64 callGeneration = 0;
        CallController::EndReason reason = CallController::EndReason::None;
        QString category;
        QString text;
        bool video = false;
        quint64 permissionRevision = 0;
    };
    static constexpr int kCallResultRoomCap = 64;
    void recordCallResult(quint64 accountGeneration, quint64 callGeneration,
                          const QString &roomId,
                          CallController::EndReason reason, bool wasActive,
                          const QString &category, bool video);
    bool dispatchLegacyCall(const QString &roomId, bool withVideo);
    QString callResultText(CallController::EndReason reason,
                           const QString &category, bool wasActive) const;
    static QString finiteCallCategory(const QString &category);
    void clearCallResult(const QString &roomId);
    void clearCallResults();
    void notifyCallResultChanged();
    OpenRoomPermissions *openRoomPermissionsFor(const QString &roomId) const;
    void closeCurrentRoomNoLongerIn(const QString &roomId);
    bool callAcceptOffered(const QString &roomId, bool rtcLane) const;
    void routeNotificationOpen(const QString &roomId, const QString &eventId,
                               const QString &threadRootId);
    void setCurrentScreen(Screen s);
    void setConnectionStatus(const QString &s);
    void applyAppIcon();
    void onLoginSucceeded();
    void onLoggedOut();
    void endRevokedSession(const QString &userId);
    void setLocalRustResetRequired(bool required);
    void setAccountSwitching(bool switching);
    void clearQueuedAccountSwitch(const char *reason);
    void failAccountSwitch(const QString &message);

    enum class SignInState {
        Usable,
        Gone,
        Unreadable,
        KeyringLost,
    };
    SignInState signInStateFor(const QString &userId) const;
    // Switches to the newest saved account that can be read; false when none
    // can, with *anyUnreadable set if the keyring hid at least one.
    bool continueWithSavedAccount(const QString &skipUserId,
                                  bool *anyUnreadable);
    void refreshKeyringUnavailable();
    void setKeyringUnavailable(bool unavailable);
    void explainUnrestoredLaunch();
    void noteKeyringLostSession(const QString &userId);
    // Clears every cache that must not leak across accounts. Used on account
    // change; logout clears the same state through loggedOut connections.
    void clearCrossAccountCaches();
    void armSwitchTraceFirstFrame();
    void disarmSwitchTraceFirstFrame();
    QMetaObject::Connection m_switchTraceRowsConnection;
    QMetaObject::Connection m_switchTraceResetConnection;
    QMetaObject::Connection m_switchTraceFrameConnection;

    bool resolveRemovalIdentity(const QString &userId,
                                matrix::app_data::AccountIdentity *identity) const;
    QString accountRootFor(const QString &userId) const;
    QString legacyAccountRoot(const QString &userId,
                              const QString &recordedRoot) const;
    void adoptLegacyAccountFiles(const QString &userId, const QString &root);
    void removeSignedOutAccountFiles(const QString &userId);
    bool removeAccountLocalState(const matrix::app_data::AccountIdentity &identity,
                                 bool *refused = nullptr,
                                 const QString &keyringBackend = QString());
    bool removeAccountLocalStateFiles(
        const matrix::app_data::AccountIdentity &identity,
        bool *refused = nullptr,
        const QString &keyringBackend = QString());
    void finishPendingBackendRemoval(bool ok);
    void recordPendingRemovalIdentity(
        const matrix::app_data::AccountIdentity &identity);
    bool retryPendingRemovalCleanup(const QString &userId);

    // ── Concurrent live accounts (Labs). Nothing here runs while
    // liveAccountsActive() is false; every caller checks m_sessionPool. ──
    // Turns live accounts on or off to match the setting, the test override
    // and the bridge.
    void applyLiveAccountsLabs();
    void applyStoreProtectionPreference();
    void refreshStoreProtectionState();
    void dropStoreProtectionState();
    void startLiveAccounts();
    void stopLiveAccounts();
    void feedLiveAccountsForeground();
    void refreshLiveAccountCount();
    bool beginLiveAccountSwitch(const QString &target, quint64 actionRequest);
#ifdef LIGHTNING_ENABLE_LOCAL_AI
    void configureDictation();
    QString dictationOwnerInvalidReason(const QString &accountId,
                                        const QString &paneId,
                                        const QString &roomId,
                                        const QString &threadRootId,
                                        quint64 composerGeneration) const;
    bool anyCallActive() const;
#endif
    bool claimCrossAccountOpen(const QString &accountUserId,
                               const QString &roomId, const QString &eventId,
                               const QString &threadRootId);
    void routeMatrixLink(const QString &link, bool external);
    void dispatchMatrixLink();
    void clearPendingMatrixLink();
    void beginMatrixLinkNavigation(const QString &link, const QString &accountUserId,
                                   quint64 serial);
    void retireMatrixLinkNavigation();
    struct MatrixLinkTarget;
    std::optional<MatrixLinkTarget> resolvedMatrixLinkTarget(const QString &request) const;
    void navigateMatrixLink(const QString &request, const QString &roomId, bool isSpace);
    QStringList matrixLinkAccounts() const;
    friend class CrossAccountOpenTest;
    friend class PaneManagerTest;
    friend class VerificationFlowTest;
    void dispatchAccountAction(const ParkedOpen &action);
    void tryFireParkedOpen();
    void cancelParkedOpenFor(const QString &accountUserId);
    void removeLiveBackgroundAccount(const QString &userId);
    void finishLiveBackgroundRemoval(
        const QString &userId,
        const matrix::app_data::AccountIdentity &identity, bool resolved,
        bool storeFree, int serverSignOut, const QString &expectedDeviceId);
    void onLiveSwitchReleased(const QString &target, int result);
    void abandonLiveRelease(const QString &userId);
    void endLiveSwitchWithoutSession();
    void cancelLiveSwitchRelease();
    void finishFallbackRelease(const QString &fallback, int result);
    void reopenLiveAccountActivity(const QString &userId);
    void onHostSignInExpired(const QString &userId);
    QString liveAccountLabel(const QString &userId) const;
    void noteLiveAccountsStep(const QString &step, const QString &userId);
    void noteShutdownStep(const QString &step);
    QStringList accountRemovalLeftoversFor(
        const matrix::app_data::AccountIdentity &identity) const;

    void requestOwnDeviceKeyCheck();
    void applyOwnDeviceKeyAgreement(matrix::crypto::KeyAgreement agreement);

    static std::unique_ptr<MatrixClient> makeClient(Backend backend,
                                                    SettingsManager *settings,
                                                    QObject *parent);

    Backend m_backend;
    int m_appIconRevision = 0;
    bool m_screenshotDemo = false;
    Screen m_currentScreen = LoginScreen;
    QString m_currentRoomId;
    QString m_externalMatrixLink;
    lightning::RoomHistory m_roomHistory;
    bool m_roomHistoryNavigating = false;
    std::unique_ptr<RoomTabsController> m_roomTabs;
    bool m_roomTabsOpenInNewTab = false;
    bool m_workspaceRestoringRoom = false;
    QString m_workspaceRestoreRoom;
    QString m_workspaceRestoreAnchor;
    QString m_workspaceRestoreThread;
    QString m_lastThreadRoom;
    bool m_workspaceRestorePanel = false;
    bool m_workspaceJumpPending = false;
    bool m_workspaceJumpIssued = false;
    bool m_workspaceReadHold = false;
    bool m_workspacePrunedAfterSync = false;
    QString m_restoreRoomId;
    int m_restoreWindowMs = 30000;
    bool m_reopeningRestoredRoom = false;
    bool m_restoreComposerFocus = false;
    QString m_startupComposerFocusRoom;
    void armRestoreRoom(const QString &roomId);
    void activateRoomTab(int index, const QString &roomId,
                         const QString &thread, const QString &anchor,
                         bool threadPanel);
    void scheduleRoomTabsRestore(const QString &roomId);
    void finishWorkspaceAnchorRestore(bool located);
    void pruneWorkspaceAfterInitialSync();
    void noteWorkspaceReadHold(bool hold);
    void syncRoomTabThread();
    void clearRestoreRoom();
    void scheduleStartupComposerFocus();
    bool stepRoomHistory(bool forward);
    bool roomHistoryNavigationAllowed() const;
    QPointer<lightning::MouseNavigationFilter> m_mouseNavigation;
    QPointer<QQuickItem> m_settingsNavigation;
    notices::RecentIds m_notifiedEventIds{2048};
    QSet<QString> m_joinedRoomIds;
    QPointer<QQuickWindow> m_mainWindow;
    QQuickWindow *mainWindow();
    void refreshMainWindowState();
    void applyWindowActiveToPanes(bool active);
    void alertMainWindow();
public:
    Q_INVOKABLE void activateMainWindowForNotificationClick();
    // The AI action's originating message model picks its pane explicitly.
    Q_INVOKABLE void runLocalAiForModel(const QString &capability,
                                        QObject *timelineModel,
                                        const QString &eventId,
                                        const QVariantMap &params = {});
    Q_INVOKABLE bool canRunLocalAiForModel(const QString &capability,
                                           QObject *timelineModel,
                                           const QString &eventId) const;
    Q_INVOKABLE QString localAiPaneIdForModel(QObject *timelineModel) const;
private:
    void handleLiveEvent(const QString &composedRoomId,
                         const TimelineEvent &event);
    NotificationManager::Context notificationContextFor(
        const QString &roomId, const TimelineEvent &event,
        bool fromThread) const;
    int noticePreviewFor(const QString &roomId) const;
    void applyFocusedPaneGlobals();
    void applyRoomGlobals(const QString &roomId);
    void syncFocusedPaneFlags();
    void onFocusedPaneChanged();
    ConversationPane *createExtraPane(const QString &paneId);
    void wireExtraPane(ConversationPane *pane);
    void wireAiPane(ConversationPane *pane);
    ConversationPane *paneForAiEvent(const QString &roomId,
                                     const QString &eventId) const;
    QString aiSourceKey(const QString &paneId, const QString &viewRootId,
                        const QString &roomId, const QString &eventId) const;
    QByteArray aiFingerprintForModel(QObject *timelineModel,
                                     const QString &eventId) const;
    bool masterMuteIsOn() const;
    void resetSessionNotificationState();
    bool applyRecoveryInterruptedState(const QString &state);
    void clearRecoveryInterruptedNotice();
    QString m_recoveryInterruptedState;
    bool m_recoveryInterruptedSessionVerified = false;
    bool m_recoveryInterruptedBackupUsable = false;
#ifdef LIGHTNING_ENABLE_LOCAL_AI
    void updateAiAdmission();
    ConversationPane *aiPaneForModel(QObject *timelineModel, QString *viewRoot) const;
    ConversationPane *aiPaneForSource(const lightning::ai::SourceScope &source) const;
    QHash<QString, QByteArray> m_aiSourceContent;
#endif
    QSet<QString> m_memberHydratedRooms;
    QHash<QString, bool> m_bridgeReadRooms;
    BridgeLabelStore m_bridgeLabels;
    QTimer m_bridgeSaveTimer;
    QString m_requestedSettingsSection;
    bool m_settingsSearchFocusRequested = false;
    QString m_connectionStatus;
    bool m_localRustResetRequired = false;
    QString m_localSessionFailureReason;
    QString m_localSessionFailureUserId;
    QString m_localSessionFailureHomeserver;
    matrix::app_data::AccountIdentity m_removalRetryIdentity;
    QStringList m_removalLeftovers;
    bool m_resetResultPending = false;
    bool m_accountSwitching = false;
    QString m_queuedSwitchTarget;
    QString m_adoptTarget;
    quint64 m_queuedSwitchEpoch = 0;
    quint64 m_paneLifecycleGeneration = 0;
    bool m_keyringUnavailable = false;
    // An account whose removal was refused at sign-out; Try again must not
    // reopen it in place of the accounts the keyring hid.
    QString m_keyringRetrySkipUserId;
    bool m_revokedDetach = false;
    QString m_switchFallbackUserId;
    QString m_lastSessionUserId;
    // Its recorded root: a Rust sign-out drops the record before loggedOut.
    QString m_sessionAccountRoot;
    void signOutAccountResidue(const QString &userId);
    // Removing the active account needs a server logout first, so the
    // removal finishes in onLoggedOut. The identity is resolved before the
    // logout, because sign-out removes the saved record it is keyed on.
    // Empty user id = no removal pending.
    QString m_pendingRemovalUserId;
    matrix::app_data::AccountIdentity m_pendingRemovalIdentity;
    bool m_pendingRemovalResolved = false;
    bool m_pendingRemovalAwaitBackendCleanup = false;
    QString m_pendingRemovalKeyringBackend;
    bool m_accountRootCleanupFailureForTest = false;
    quint64 m_displayNameOp = 0;
    quint64 m_avatarOp = 0;
    quint64 m_avatarOpCounter = 0;
    QString m_avatarError;
    quint64 m_displayNameOpCounter = 0;
    QString m_displayNameError;
    bool dispatchOwnDisplayName(const QString &name);
    QString ownDisplayNameUnavailableReason() const;
    QString cachedOwnDisplayName() const;
    void retireOwnDisplayNameWrite();
    void retireOwnAvatarWrite();
    QString m_addAccountReturnTo;
    bool m_abandoningBrowserSignIn = false;
    bool m_backgroundRestore = false;
    bool m_localSessionRaiseInFlight = false;
    quint64 m_localSessionRaiseSerial = 0;
    QString m_cardExplainedError;
    quint64 m_loginFailures = 0;

    std::unique_ptr<SecretStore> m_secretStore;
    // Stores replaced by retryKeyring(). Kept alive for the life of the
    // process, never destroyed: a caller may still hold the old pointer.
    std::vector<std::unique_ptr<SecretStore>> m_retiredSecretStores;
    SecretStoreFactory m_secretStoreFactory;
    std::unique_ptr<SettingsManager> m_settings;
    std::unique_ptr<LocalizationManager> m_localization;
    std::unique_ptr<ShortcutRegistry> m_shortcuts;
    std::unique_ptr<GlobalShortcutsPortal> m_globalShortcuts;
    std::unique_ptr<CustomThemeStore> m_customTheme;
    std::unique_ptr<NetworkRouteController> m_networkRoute;
    std::unique_ptr<RailLayoutStore> m_railLayout;
    std::unique_ptr<RailEntryModel> m_railEntries;
    std::unique_ptr<ProfileBannerManager> m_banners;
    std::unique_ptr<ChatBackdropController> m_backdrops;
    std::unique_ptr<SettingsSyncController> m_settingsSync;
    std::unique_ptr<NameColorManager> m_nameColors;
    std::unique_ptr<ProfileBioManager> m_bio;
    std::unique_ptr<ProfileFieldsManager> m_profileFields;
    std::unique_ptr<UserProfileResolver> m_userProfiles;
    std::unique_ptr<ProfileBadges> m_badges;
    bool m_shuttingDown = false;
    bool m_screenshotDemoActive = false;
    bool m_softwareRenderer = false;
    bool m_softwareRendererNoticeVisible = false;
    QString m_softwareRendererNoticeContext = QStringLiteral("generic");
    QObject *m_demoController = nullptr;
    lightning::accounts::RevocationProofs m_revocationProofs;
    bool m_liveAccountsLabsAvailable = false;
    QString m_storeProtectionState = QStringLiteral("unsupported");
    QString m_storeProtectionUserId;
    bool m_lastStoreProtectionAvailable = false;
    QString m_storeProtectionActualForTest;
    bool m_storeProtectionActualForTestSet = false;
    qint64 m_appStartWallMs = 0;
    std::unique_ptr<AccountActivityModel> m_accountActivity;
    // Owned by m_accountActivity (its QObject child).
    UnifiedInboxModel *m_unifiedInbox = nullptr;
    std::unique_ptr<AccountListModel> m_accountList;
    std::unique_ptr<lightning::accounts::SessionPool> m_sessionPool;
    QPointer<QObject> m_retiredLivePool;
    QPointer<QObject> m_retiredAccountList;
    QPointer<QObject> m_retiredAccountActivity;
    bool m_liveAccountsStopping = false;
    bool m_liveAccountsQuitBegun = false;
    QElapsedTimer m_liveAccountsQuitTimer;
    int m_liveAccountsQuitBudgetMs = 15000;
    int m_liveAccountCount = 0;
    bool m_liveAccountsMemoryPressure = false;
    QString m_liveAccountsForeground;
    quint64 m_liveSwitchTicket = 0;
    quint64 m_liveSwitchActionRequest = 0;
    QString m_liveSwitchTarget;
    QString m_liveSwitchReleased;
    quint64 m_liveFallbackTicket = 0;
    QString m_liveFallbackTarget;
    struct ParkedOpen {
        QString userId;
        QString roomId;
        QString eventId;
        QString threadRootId;
        quint64 epoch = 0;
        quint64 request = 0;
    };
    std::optional<ParkedOpen> m_parkedOpen;
    std::optional<ParkedOpen> m_queuedAccountAction;
    quint64 m_accountActionSerial = 0;
    quint64 m_accountActionRequest = 0;
    std::unique_ptr<QTimer> m_parkedOpenTimer;
    int m_parkedOpenTimeoutMs = 30000;
    struct ClaimedOpen {
        QString roomId;
        QString eventId;
        QString threadRootId;
    };
    std::optional<ClaimedOpen> m_claimedOpen;
    struct PendingMatrixLink {
        QString link;
        QString userId;
        QStringList candidates;
        quint64 request = 0;
        bool choosing = false;
    };
    std::optional<PendingMatrixLink> m_pendingMatrixLink;
    quint64 m_matrixLinkSerial = 0;
    quint64 m_matrixLinkSwitchAttempt = 0;
    struct MatrixLinkTarget {
        QString target;
        QString roomId;
        QString eventId;
        QStringList via;
        QString membership;
        bool isSpace = false;
    };
    struct MatrixLinkNavigation {
        QString request;
        QString userId;
        QString link;
        quint64 generation = 0;
        QDeadlineTimer deadline;
        std::optional<MatrixLinkTarget> target;
        bool navigating = false;
    };
    std::optional<MatrixLinkNavigation> m_matrixLinkNavigation;
    int m_matrixLinkResolveBudgetMs = 30000;
    QSet<QString> m_liveRemovals;
    QStringList m_liveAccountsSteps;
    std::unique_ptr<MatrixClient> m_client;
    std::unique_ptr<AccountManager> m_accounts;
    std::unique_ptr<AuthManager> m_auth;
    // One DM-avatar resolver for every room-list owner, so its cache and its
    // profile fetches (and the periodic refresh) are not multiplied. Declared
    // BEFORE the models that use it: they are destroyed first.
    std::unique_ptr<DirectAvatarResolver> m_directAvatars;
    std::unique_ptr<RoomListModel> m_roomList;
    std::unique_ptr<RoomBatchController> m_roomBatch;
    std::unique_ptr<OrganizationUndoController> m_organizationUndo;
    std::unique_ptr<AutoMarkReadController> m_autoMarkRead;
    std::unique_ptr<RoomListModel> m_allRooms;
    std::unique_ptr<SpaceChannelModel> m_spaceChannels;
    std::unique_ptr<WidgetController> m_widgets;
    std::unique_ptr<QuickSwitcherModel> m_quickSwitcher;
    bool m_anchorPersistenceForTest = false;
    // The anchor store outlives the pane: its PaginationController flushes it
    // on destruction.
    std::unique_ptr<ScrollAnchorStore> m_primaryAnchorStore;
    std::unique_ptr<ConversationPane> m_primaryPane;
    std::vector<std::unique_ptr<ConversationPane>> m_testPanes;
    std::unique_ptr<PaneManager> m_panes;
    std::unique_ptr<WorkspaceController> m_workspaces;
    QPointer<ConversationPane> m_lastFocusedPane;
    bool m_workspaceLoading = false;
    std::unique_ptr<DraftStore> m_draftStore;
    std::unique_ptr<class ScratchpadController> m_scratchpad;
    std::unique_ptr<SnippetStore> m_snippets;
    std::unique_ptr<EmojiCatalog> m_emojiCatalog;
    std::unique_ptr<NotificationManager> m_notifications;
    std::unique_ptr<AppLockController> m_appLock;
    QList<QPointer<QObject>> m_lockHiddenPopups;
    std::unique_ptr<MediaManager> m_media;
    std::unique_ptr<CryptoManager> m_crypto;
    std::unique_ptr<CryptoHealthModel> m_cryptoHealth;
    std::unique_ptr<IdentityChangeModel> m_identityChanges;
    std::unique_ptr<class BackupController> m_backup;
    std::unique_ptr<RecoveryCenter> m_recovery;
    std::unique_ptr<RecoveryCenterModel> m_recoveryCenter;
    std::unique_ptr<ArchiveOpenController> m_archiveOpen;
    std::unique_ptr<ArchiveModel> m_archiveModel;
    std::unique_ptr<class AccountPrefsController> m_accountPrefs;
    std::unique_ptr<class ScheduledSendController> m_scheduledSends;
    std::unique_ptr<class ActivityModel> m_activity;
    std::unique_ptr<class OutboxModel> m_outbox;
    std::unique_ptr<class MediaHistoryModel> m_mediaHistory;
    bool m_activitySeeded = false;
    QTimer m_activitySeedRetryTimer;
    int m_activitySeedAttempts = 0;
    QHash<quint64, QString> m_pendingDateJumps;
    struct MediaClearRequest {
        QString accountUserId;
        QString sessionDeviceId;
    };
    QHash<quint64, MediaClearRequest> m_mediaClearRequests;
    matrix::pending::PendingTracker m_dateJumpPending;
    QTimer m_dateJumpSweep;
    std::function<quint64(const QString &, qint64)> m_dateJumpLookupForTest;
    void sweepDateJumps();
    void retireDateJumps();
    QTimer m_searchIndexTimer;
    // Each row of the open room stays a live delegate (~0.5 MB) until the room
    // closes, so a room left open at the live edge grows with every message.
    QTimer m_idleLiveTrimTimer;
    std::function<qint64()> m_inputIdleMs;
    // Published by TimelinePane: state a timeline reset would destroy.
    bool m_idleTrimBlocked = false;
    bool m_timelineWindowActive = true;
    bool m_windowActive = false;
    std::unique_ptr<lightning::ResourcePolicy> m_resourcePolicy;
    void refreshResourcePolicyInteraction();
    void armIdleLiveTrim();
    void onIdleLiveTrimTimeout();
    std::unique_ptr<CryptoBootstrapModel> m_cryptoBootstrap;
    // Generation captured when a crypto-health query is dispatched, so an
    // answer arriving after a logout or switch is rejected.
    quint64 m_cryptoQueryGeneration = 1;
    QVariantList m_sessionDevices;
    bool m_sessionDevicesLoading = false;
    quint64 m_sessionDeviceRenameOp = 0;
    QString m_sessionDeviceRenameError;
    bool m_sessionDevicesFailed = false;
    QString m_handoffTrustFetchKey;
    bool m_activeRoomAtLatest = false;
    bool m_activeRoomHydrating = false;
    InviteNoticeTracker m_inviteNotices;
    QTimer m_inviteNoticeTimer;
    void processInviteNotices();
    QSet<QString> m_notificationModeRetryReads;
    QHash<QString, int> m_notificationModeWritesInFlight;
    QHash<QString, int> m_notificationModeServerSeen;
    QHash<QString, int> m_notificationModeSentModes;
    bool m_retryNotificationModesWhenSynced = false;
    std::unique_ptr<SpaceManager> m_spaces;
    std::unique_ptr<ThreadManager> m_threads;
    std::unique_ptr<PresenceManager> m_presence;
    std::unique_ptr<GameActivity> m_gameActivity;
    std::unique_ptr<MusicActivity> m_musicActivity;
    std::unique_ptr<ActivityPause> m_activityPause;
    std::unique_ptr<PrivacyOverview> m_privacyOverview;
    std::unique_ptr<TrustOnboarding> m_trustOnboarding;
    std::unique_ptr<WorkspacePresets> m_workspacePresets;
    std::unique_ptr<CallController> m_calls;
    int m_callGateRevision = 0;
    lightning::calls::LegacyFallbackArm m_legacyFallback;
    lightning::calls::CallFailureNotice m_callNotice;
    void withdrawCallFailure();
    QHash<QString, CallResult> m_callResults;
    QList<QString> m_callResultOrder;
    quint64 m_callResultRevision = 0;
    quint64 m_callResultAccountGeneration = 0;
    QString m_pendingSendCategory;
    QString m_pendingSendRoom;
    QString m_mediaFailureRoom;
    bool m_mediaFailureOutbound = false;
    QString m_pendingOutboundRoom;
    bool m_pendingOutboundVideo = false;
    std::unique_ptr<RtcController> m_rtc;
    // Declared before the call controller it follows: SfuCallController emits
    // stateChanged from its destructor, and that must not reach a freed one.
    std::unique_ptr<CallCaptionController> m_callCaptions;
    quint64 m_callCaptionAccountEpoch = 0;
    quint64 m_callCaptionGeneration = 0;
    bool m_callCaptionWasActive = false;
    void updateCallCaptionContext();
    std::unique_ptr<SfuCallController> m_groupCall;
    std::unique_ptr<CallDeviceController> m_callDevices;
    // Declared before the controller that plays through it, so the player is
    // destroyed first.
    std::unique_ptr<SoundRegistry> m_soundRegistry;
    std::unique_ptr<CallSoundController> m_callSounds;
    std::unique_ptr<AudioDeviceTester> m_audioTester;
    QString m_announcedCallId;
    QString m_announcedCaller;
    bool m_announcedVideo = false;
    QHash<QString, bool> m_callVideoIntent;
    notices::RingAnnounceLimiter m_ringLimiter;
    QHash<QString, quint64> m_callNoticeGeneration;
    quint64 m_callNoticeSerial = 0;
    void noteRtcSessionForRing(const QString &roomId);
    std::unique_ptr<SavedMessagesController> m_savedMessages;
    std::unique_ptr<RemindersController> m_reminders;
    std::unique_ptr<MessageExpiryController> m_messageExpiry;
    std::unique_ptr<FollowUpController> m_followUps;
    std::unique_ptr<MeetingNotesController> m_meetingNotes;
    std::unique_ptr<RoomKnowledgeController> m_roomKnowledge;
    std::unique_ptr<AutomationRulesController> m_automation;
    QTimer m_quietHoursTimer;
    bool m_quietHoursActive = false;
    struct {
        bool valid = false;
        bool roomListVisible = true;
        bool railVisible = true;
    } m_focusPanelsPrior;
    void refreshQuietHours();
    std::unique_ptr<RoomUpgradeController> m_roomUpgrade;
    std::unique_ptr<ContextController> m_eventContext;
    std::unique_ptr<ConversationController> m_conversations;
    std::unique_ptr<RoomDiscoveryController> m_discovery;
    std::unique_ptr<MessageSearchController> m_messageSearch;
    std::unique_ptr<UiaController> m_uia;
    std::unique_ptr<PasswordChangeController> m_passwordChange;
    std::unique_ptr<AccountManagementController> m_accountManagement;
    std::unique_ptr<RoomKeyExportController> m_roomKeyExport;
    std::unique_ptr<StoreUnlockController> m_storeUnlock;
    std::unique_ptr<StoreProtectionController> m_storeMigration;
    std::unique_ptr<PortableBackupController> m_portableBackup;
    std::unique_ptr<RecoveryBundleExportController> m_recoveryBundleExport;
    std::unique_ptr<ArchiveExportController> m_archiveExport;
    std::unique_ptr<PortableBackupImportAdapter> m_portableKeyImporter;
    quint64 m_standaloneImportOp = 0;
    std::unique_ptr<RoomExportController> m_roomExport;
    std::unique_ptr<OfflinePackController> m_offlinePacks;
    std::unique_ptr<ModerationController> m_moderation;
    std::unique_ptr<PushRulesController> m_pushRules;
    std::unique_ptr<NotificationTroubleshooter> m_notificationTroubleshooter;
    std::unique_ptr<ForwardController> m_forward;
    std::unique_ptr<BulkRedactionController> m_bulkRedaction;
    QSet<QString> m_pendingStarKeys;
    QMultiHash<QString, quint64> m_pendingCopyRequests;
    quint64 m_nextCopyRequestId = 0;
    std::unique_ptr<RoomInfoController> m_roomInfo;
    std::unique_ptr<SpaceModerationController> m_spaceModeration;
    std::unique_ptr<RoomClosureController> m_roomClosure;
    std::unique_ptr<MediaBridge> m_mediaBridge;
    std::unique_ptr<FileChooser> m_fileChooser;
    std::unique_ptr<LogExportController> m_logExport;
    QString logExportDiagnostics() const;
    QStringList logExportLiterals() const;
    std::unique_ptr<FileLauncher> m_fileLauncher;
    // Declared after the bridge, chooser and launcher it points at, so it is
    // destroyed first.
    std::unique_ptr<DownloadsController> m_downloads;
    std::unique_ptr<AccountAvatarStore> m_accountAvatars;
    std::unique_ptr<MediaVisibilityStore> m_mediaVisibility;
    std::unique_ptr<VoiceRecorder> m_voiceRecorder;
#ifdef LIGHTNING_ENABLE_LOCAL_AI
    std::unique_ptr<lightning::ai::AiController> m_ai;
    std::unique_ptr<summaries::SummaryController> m_summaries;
#endif
    QString m_voiceOwner;
    void retryFailedNotificationModes();
    void refreshStoredNotificationModes();
    void sendRoomNotificationMode(const QString &roomId, int mode);
    void adoptServerNotificationMode(const QString &roomId, int mode);
    int m_lastConnectionState = -1;
    std::unique_ptr<MediaPlaybackController> m_playback;
    std::unique_ptr<VoicePlaybackController> m_voicePlayback;
    std::unique_ptr<SharedPlaybackController> m_sharedPlayback;
    std::unique_ptr<DocumentController> m_document;
    std::unique_ptr<SharedPlaybackPlayer> m_sharedPlaybackPlayer;
    QVariantMap m_sharedPlaybackInvitation;
    QVariantMap m_remotePlaybackInvitation;
    qint64 m_remotePlaybackReceivedMs = 0;
    QMetaObject::Connection m_invitationSeekabilityConnection;
    QMetaObject::Connection m_invitationThreadSeekabilityConnection;
    quint64 m_playbackDiscoveryGeneration = 0;
    QString m_playbackDiscoveryRoomId;
    void subscribePlaybackDiscovery();
    void unsubscribePlaybackDiscovery();
    void handleRemotePlaybackSession(const QString &roomId,
                                     const QString &sessionId,
                                     const QString &senderId,
                                     const QVariantMap &content);
    quint64 m_sharedPlaybackStartOpId = 0;
    QVariantMap m_sharedPlaybackPendingSource;
    QString m_sharedPlaybackPendingRoomId;
    QString m_sharedPlaybackPendingEventId;
    void updateVoicePrefetch();
    void scheduleVoicePrefetchUpdate();
    void resetVoicePrefetch();
    QString m_voicePrefetchKey;
    qint64 m_ownProfileRefreshMs = 0;
    QString m_voiceAutoplayEventId;
    bool m_voiceAutoplayStarting = false;
    int m_voiceAutoplaySkips = 0;
    static constexpr int kMaxVoiceAutoplaySkips = 3;
    bool m_voicePrefetchOwned = false;
    bool m_voicePrefetchQueued = false;
    int m_voicePrefetchDrops = 0;
    std::unique_ptr<LinkPreviewController> m_linkPreviews;
    std::unique_ptr<MatrixGifTransport> m_gifTransport;
    std::unique_ptr<GifSearchController> m_gif;
#ifdef LIGHTNING_UPDATER_ENABLED
    std::unique_ptr<lightning::update::UpdateManager> m_updateManager;
#endif
    std::unique_ptr<GifSendController> m_gifSend;
    std::unique_ptr<StickerPackManager> m_stickers;

    QrCodeStore m_qrCodeStore;
    std::unique_ptr<QrLoginController> m_qrLogin;
    std::unique_ptr<PolicyListController> m_policy;
    std::unique_ptr<RoomCardsController> m_roomCards;
    std::unique_ptr<PollDecision> m_pollDecision;
    std::unique_ptr<PollCloseController> m_pollClose;
    std::unique_ptr<ModerationQueueController> m_moderationQueue;
    std::unique_ptr<AboutController> m_about;
    StagedImageStore m_stagedImages;
    ImageCropper m_imageCrop;
    TrayIcon m_tray;
    SpellChecker m_spell;
    void applyTrayState();
    void refreshTrayAccountLabel();
    int m_lastBadgeNumber = -1;
    void refreshTrayUnread();
    QTimer m_trayUnreadCoalesce;
    void refreshTrayState();
    void refreshTrayAvailability();
    bool m_trayAvailable = false;
    QTimer m_trayAvailabilityTimer;
    QRect m_restorableWindowGeometry;
    bool m_currentRoomListed = false;
    QString m_statusError;
    quint64 m_statusErrorSeq = 0;
    bool m_statusErrorOwnNavigation = false;
    QString m_callStatusNotice;
    int m_statusErrorExpiryForTestMs = 0;
    bool m_conversationsBusySeen = false;
    bool m_discoveryBusySeen = false;
    quint64 m_currentRoomOpenSerial = 0;
    QString m_verificationQrToken;
    bool m_verificationQrScanned = false;
    bool m_verificationQrConfirming = false;
    void clearVerificationQr();

    QString m_verificationFlowId;
    QString m_verificationOtherUser;
    QString m_verificationTargetUserId;
    QString m_verificationTargetDisplayName;
    quint64 m_verificationOpId = 0;
#ifdef ENABLE_RUST_SDK_BACKEND
    struct PendingUserVerificationStart {
        QPointer<MatrixClient> client;
        QString accountId;
        QString targetUserId;
        quint64 generation = 0;
        quint64 lifecycle = 0;
        quint64 opId = 0;
        bool cancelled = false;
    };
    std::optional<PendingUserVerificationStart> m_pendingUserVerificationStart;
#endif
    QString m_verificationNoticeKey;
    QString m_verificationNotifiedFlow;
    QString m_verificationOtherDevice;
    bool    m_verificationIsSelf = false;
    QString m_verificationRole;
    QString m_verificationAccountId;
    QString m_verificationDirection;
    quint64 m_verificationStartSerial = 0;
    quint64 m_verificationStartAttempt = 0;
    QString m_verificationCancelReason;
    QString m_verificationFailureCategory;
    QString m_verificationState;
    QVariantList m_verificationEmojis;
    QVariantList m_verificationDecimals;

    matrix::crypto::OwnDeviceKeyWatch m_ownDeviceKeyWatch;
    QTimer m_ownDeviceKeyTimer;

    QString m_sessionTrustState = QStringLiteral("Unknown");
    bool    m_strictDeviceTrustEffective = false;
    QString m_ownVerificationState;
    QString m_sessionDeviceId;
    bool    m_ownIdentityAvailable = false;
    bool    m_crossSigningAvailable = false;

    QString m_roomKeyImportState;
    int     m_roomKeyImportImported = 0;
    int     m_roomKeyImportTotal = 0;
    int     m_roomKeyImportAffected = 0;
    QString m_roomKeyImportMessage;
    bool    m_roomKeyImportRunning = false;
    QStringList m_roomKeyImportAffectedRoomIds;

    QTimer m_mainWindowDiscoveryTimer;
    bool m_animationsSuspended = false;
    void refreshAnimationsSuspended();
    // MPRIS for the voice/audio player. Declared last so it is destroyed
    // first, before the player it reads.
    std::unique_ptr<MprisServer> m_mpris;
};
