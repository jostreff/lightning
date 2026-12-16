#include "app/AppController.h"

#include "matrix/BridgeNetwork.h"

#include "app/FontManager.h"
#include "app/LogExport.h"
#include "app/GuiStallTracer.h"
#include "app/MouseNavigationFilter.h"
#include "app/ResourcePolicy.h"

#include "app/RichComposerBridge.h"
#include "app/RendererNotice.h"
#include "app/MembershipLostNotice.h"
#include "update/InstallType.h"
#include <QSettings>
#include <QKeyEvent>
#include <QKeySequence>
#include <QCoreApplication>
#include "backup/ArchiveRoomScope.h"
#include "crypto/BackupController.h"
#include "privacy/AccountPrefsController.h"
#include "crypto/E2eeDiagnostics.h"
#include "models/ScheduledSendController.h"
#include "models/TextFold.h"
#include "models/ActivityModel.h"
#include "models/MediaHistoryModel.h"
#include "models/OutboxModel.h"

#include <algorithm>
#include <functional>
#include <QCryptographicHash>

#include "app/CustomAppIcon.h"
#include "app/ApplicationBadge.h"
#include "app/SessionDiagnostics.h"
#include "app/SettingsManager.h"
#ifdef LIGHTNING_ENABLE_LOCAL_AI
#include "ai/AiController.h"
#include "ai/DictationController.h"
#include "ai/AiPreparers.h"
#include "ai/TranscriptionPreparer.h"
#include "summaries/SummaryController.h"

namespace {

void connectSummaryResults(lightning::ai::AiController *ai,
                           summaries::SummaryController *summaries)
{
    QObject::connect(ai, &lightning::ai::AiController::resultReady, summaries,
                     [ai, summaries](quint64 jobId) {
        if (jobId == 0)
            return;
        const auto result = ai->submitResult(jobId);
        if (result)
            summaries->onJobResult(*result);
    }, Qt::QueuedConnection);
    QObject::connect(ai, &lightning::ai::AiController::settingsChanged,
                     summaries, &summaries::SummaryController::stateChanged);
    QObject::connect(ai, &lightning::ai::AiController::revisionChanged,
                     summaries, &summaries::SummaryController::stateChanged);
}

} // namespace
#endif
#include "app/ScratchpadController.h"
#include "app/ClipboardWriteNotifier.h"
#include "auth/AccountManager.h"
#include "auth/AuthManager.h"
#include "crypto/CryptoManager.h"
#ifndef LIGHTNING_RUST_ONLY
#include "matrix/CppHttpMatrixClient.h"
#include "matrix/MockMatrixClient.h"
#endif
#include "matrix/NetworkRoute.h"
#include "matrix/PresentableName.h"
#include "matrix/RoomUnreadRule.h"
#include "media/ImageFormatSupport.h"
#include "media/ImageMetadataSize.h"
#include "media/MediaManager.h"
#include "media/MprisServer.h"
#include "models/MessageComposer.h"
#include "models/EmojiCatalog.h"
#include "models/MessageHtml.h"
#include "models/RoomListModel.h"
#include "models/SpaceChannelModel.h"
#include "models/ReverseListProxyModel.h"
#include "models/TimelineModel.h"
#include "models/TimelineScrollController.h"
#include "notifications/NotificationManager.h"
#include "notifications/NotificationContextBuilder.h"
#include "notifications/QuietHours.h"
#include "app/SwitchTrace.h"
#include "accounts/RustBridgeApi.h"
#include "accounts/SessionScheduler.h"
#include "accounts/SessionPool.h"
#include "accounts/StoreOwnershipRegistry.h"
#include "spaces/SpaceManager.h"
#include "storage/SecretStore.h"
#include "storage/InMemorySecretStore.h"
#ifdef LIGHTNING_ENABLE_SCREENSHOT_DEMO
#include "app/ScreenshotDemoController.h"
#endif
#include "calls/CallController.h"
#include "calls/captions/CallCaptionController.h"
#ifdef LIGHTNING_ENABLE_LOCAL_AI
#include "calls/captions/AiCaptionRecognizer.h"
#endif
#include "calls/OneToOneDm.h"
#include "calls/CallSoundPlayer.h"
#include "calls/SoundRegistry.h"
#ifdef HAVE_LIGHTNING_WEBRTC
#include "app/SandboxEnvironment.h"
#include "calls/CameraPortal.h"
#include "calls/GstBootstrap.h"
#include "calls/GstCallMediaBackend.h"
#include "calls/ScreenCastPortal.h"
#include "calls/SfuMediaEngine.h"
#endif
#include "presence/PresenceManager.h"
#include "threads/ThreadManager.h"

#ifdef ENABLE_RUST_SDK_BACKEND
#include "matrix/RustSdkMatrixClient.h"
#endif

#include "matrix/RustSessionPolicy.h"

#include "matrix/MatrixClient.h"
#include "storage/AppDataPaths.h"
#include "storage/PassphraseSecretStore.h"

#include <QClipboard>
#include <QCryptographicHash>
#include <QImage>
#include <QMimeData>

#include <cstring>
#include <QDate>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QIcon>
#include <QSaveFile>
#include <QTemporaryDir>
#include <QScopedValueRollback>
#include <QScreen>
#include <QBuffer>
#include <QImageReader>
#include <QStandardPaths>
#include <QSysInfo>
#include <QPointer>
#include <QQuickItem>
#include <QQuickWindow>
#include <QTimer>
#include <optional>
#include <utility>
#include <QPalette>
#include <QRandomGenerator>
#include <QStyleHints>
#include <QUuid>
#include <QLoggingCategory>
#include <memory>
#include <type_traits>

#ifdef Q_OS_UNIX
#include <sys/resource.h>
#endif
#ifdef Q_OS_MACOS
#include <climits>
#endif

namespace {

QByteArray clipboardContentHash()
{
    QClipboard *clipboard = QGuiApplication::clipboard();
    if (!clipboard)
        return {};
    const QMimeData *mime = clipboard->mimeData();
    if (mime && mime->hasText()) {
        return QCryptographicHash::hash(mime->text().toUtf8(),
                                        QCryptographicHash::Sha256);
    }
    const QImage image = clipboard->image();
    if (image.isNull())
        return {};
    QByteArray png;
    QBuffer buffer(&png);
    if (!buffer.open(QIODevice::WriteOnly) || !image.save(&buffer, "PNG"))
        return {};
    return QCryptographicHash::hash(png, QCryptographicHash::Sha256);
}

} // namespace

Q_LOGGING_CATEGORY(lcApp, "matrix.app")

namespace {
quiethours::Schedule quietScheduleOf(const SettingsManager &settings)
{
    quiethours::Schedule s;
    s.enabled = settings.quietHoursEnabled();
    s.startMinute = settings.quietHoursStart();
    s.endMinute = settings.quietHoursEnd();
    s.allowMentions = settings.quietHoursAllowMentions();
    s.allowDirect = settings.quietHoursAllowDirect();
    s.allowedRooms = settings.quietHoursRooms();
    return s;
}

// Verification failures cross the bridge as a closed category, never SDK
// prose: anything else is shown as the generic unknown outcome.
QString normalizedVerificationCategory(const QString &category)
{
    static const QStringList known{
        QStringLiteral("own_identity_missing"),
        QStringLiteral("user_identity_missing"),
        QStringLiteral("network"),
        QStringLiteral("cancelled_remote"),
        QStringLiteral("cancelled_local"),
        QStringLiteral("unsupported"),
        QStringLiteral("mismatch"),
        QStringLiteral("timeout"),
        QStringLiteral("unknown"),
        QStringLiteral("user_identity_missing"),
    };
    return known.contains(category) ? category : QStringLiteral("unknown");
}

quint64 newVerificationOperationId()
{
    quint64 id = 0;
    // The reply carries this ID through QJsonValue::toInteger() as qint64.
    while (id == 0)
        id = QRandomGenerator::global()->generate64() >> 1;
    return id;
}
}

namespace {
struct NotificationAction
{
    enum class Kind { MarkRead, Reply };
    Kind kind = Kind::MarkRead;
    QString accountUserId;
    QString roomId;
    QString eventId;
    QString threadRootId;
    QString text;
    QString deviceId;
    bool attempted = false;
    bool invalidated = false;
    quint64 releaseTicket = 0;
};

// A notification action outlives the account it was raised for: hold it until
// that account is back in front, and never let the foreground one run it.
class NotificationActionQueue final : public QObject
{
public:
    explicit NotificationActionQueue(QObject *parent = nullptr)
        : QObject(parent)
    {
        m_timeout.setSingleShot(true);
        connect(&m_timeout, &QTimer::timeout, this, [this] {
            QList<NotificationAction> expired;
            expired.swap(m_actions);
            for (const NotificationAction &action : expired)
                if (m_fail)
                    m_fail(action);
        });
    }

    void setHandlers(std::function<void()> pump,
                     std::function<void(const NotificationAction &)> fail)
    {
        m_pump = std::move(pump);
        m_fail = std::move(fail);
    }

    void add(NotificationAction action, int timeoutMs)
    {
        if (m_actions.isEmpty())
            m_timeout.start(std::max(1, timeoutMs));
        m_actions.append(std::move(action));
        pumpNow();
    }

    void rememberSaved(const QStringList &userIds)
    {
        for (const QString &userId : userIds) {
            if (!userId.isEmpty())
                m_knownSaved.insert(userId);
        }
    }

    bool wasSaved(const QString &userId) const
    {
        return m_knownSaved.contains(userId);
    }

    void pumpNow()
    {
        if (m_pumping) {
            m_pumpAgain = true;
            return;
        }
        m_pumping = true;
        do {
            m_pumpAgain = false;
            if (m_pump)
                m_pump();
        } while (m_pumpAgain);
        m_pumping = false;
        if (m_actions.isEmpty())
            m_timeout.stop();
    }

    QList<NotificationAction> &actions() { return m_actions; }

    void drop(int index)
    {
        if (index < 0 || index >= m_actions.size())
            return;
        m_actions.removeAt(index);
        if (m_actions.isEmpty())
            m_timeout.stop();
    }

    void failFor(const QString &accountUserId)
    {
        QList<NotificationAction> failed;
        for (int i = m_actions.size() - 1; i >= 0; --i) {
            if (m_actions.at(i).accountUserId == accountUserId)
                failed.prepend(m_actions.takeAt(i));
        }
        if (m_actions.isEmpty())
            m_timeout.stop();
        for (const NotificationAction &action : failed)
            if (m_fail)
                m_fail(action);
        if (!m_actions.isEmpty())
            QMetaObject::invokeMethod(this, [this] { pumpNow(); },
                                      Qt::QueuedConnection);
    }
private:
    QList<NotificationAction> m_actions;
    QTimer m_timeout;
    std::function<void()> m_pump;
    std::function<void(const NotificationAction &)> m_fail;
    QSet<QString> m_knownSaved;
    bool m_pumping = false;
    bool m_pumpAgain = false;
};

NotificationActionQueue *notificationActionQueue(AppController *app)
{
    return static_cast<NotificationActionQueue *>(
        app->findChild<QObject *>(QStringLiteral("notificationActionQueue")));
}
}

namespace {
#ifdef LIGHTNING_UPDATER_ENABLED
constexpr int kAutomaticUpdateCheckDelayMs =
    int(lightning::update::UpdateManager::kStartupQuietPeriodMs) + 5 * 1000;
#endif

std::unique_ptr<SecretStore> makeSecretStore(
    const AppController::SecretStoreFactory &factory, QObject *parent)
{
    return factory ? factory(parent) : SecretStore::createDefault(parent);
}
}

bool AppController::isBackendCompiled(Backend backend)
{
    switch (backend) {
    case MockBackend:
    case HttpBackend:
#ifdef LIGHTNING_RUST_ONLY
        return false;
#else
        return true;
#endif
    case RustBackend:
#ifdef ENABLE_RUST_SDK_BACKEND
        return true;
#else
        return false;
#endif
    }
    return false;
}

std::unique_ptr<MatrixClient> AppController::makeClient(Backend backend,
                                                        SettingsManager *settings,
                                                        QObject *parent)
{
#ifdef LIGHTNING_RUST_ONLY
    Q_UNUSED(backend);
    return std::make_unique<RustSdkMatrixClient>(settings, parent);
#else
    switch (backend) {
    case MockBackend: {
        auto mock = std::make_unique<MockMatrixClient>(parent);
        mock->setSettings(settings);
        return mock;
    }
    case RustBackend:
#ifdef ENABLE_RUST_SDK_BACKEND
        return std::make_unique<RustSdkMatrixClient>(settings, parent);
#else
        qCCritical(lcApp)
            << "RustBackend selected but not compiled in; falling back to HTTP";
        return std::make_unique<CppHttpMatrixClient>(settings, parent);
#endif
    case HttpBackend:
    default:
        return std::make_unique<CppHttpMatrixClient>(settings, parent);
    }
#endif
}

AppController::AppController(Backend backend, bool screenshotDemo,
                             QObject *parent)
    : AppController(backend, screenshotDemo, SecretStoreFactory{}, parent)
{
}

AppController::AppController(Backend backend, bool screenshotDemo,
                             SecretStoreFactory secretStoreFactory,
                             QObject *parent)
    : QObject(parent)
    , m_backend(backend)
    , m_screenshotDemo(screenshotDemo)
    // Screenshot-demo mode must never construct a production secure store,
    // whose constructor probes the real Secret Service.
    , m_secretStore(screenshotDemo
                        ? std::unique_ptr<SecretStore>(
                              std::make_unique<InMemorySecretStore>(this))
                        : makeSecretStore(secretStoreFactory, this))
    , m_secretStoreFactory(std::move(secretStoreFactory))
    , m_settings(std::make_unique<SettingsManager>(this))
{
    m_appStartWallMs = QDateTime::currentMSecsSinceEpoch();
#ifdef LIGHTNING_RUST_ONLY
    // Fail closed: a release binary must never run a non-Rust backend.
    if (backend != RustBackend)
        qFatal("LIGHTNING_RUST_ONLY: refusing to start a non-Rust backend");
#endif
    // Wire the SecretStore before anything reads accessToken(); this also
    // migrates a legacy plaintext token.
    m_settings->setSecretStore(m_secretStore.get());
    m_roomTabs = std::make_unique<RoomTabsController>(this);
    m_roomTabs->setSettings(m_settings.get());
    m_roomTabs->setEnabled(m_settings->roomTabsEnabled());
    connect(m_roomTabs.get(), &RoomTabsController::activationRequested, this,
            [this](int, const QString &room, const QString &thread,
                   const QString &anchor, bool threadPanel) {
                activateRoomTab(-1, room, thread, anchor, threadPanel);
            });
    connect(m_roomTabs.get(), &RoomTabsController::tabLimitReached, this,
            [this] {
                Q_EMIT errorReported(
                    tr("All tab slots are in use. Close a tab before opening "
                       "another."));
            });

    if (qobject_cast<QGuiApplication *>(QCoreApplication::instance())) {
        auto *hints = QGuiApplication::styleHints();
        if (m_settings->disableCursorBlink())
            hints->setCursorFlashTime(0);
        connect(m_settings.get(), &SettingsManager::disableCursorBlinkChanged,
                this, [this, hints] {
                    hints->setCursorFlashTime(
                        m_settings->disableCursorBlink() ? 0 : -1);
                });
    }

    // Installs no catalog until main.cpp calls applyStoredLanguage() before
    // the QML engine loads.
    m_localization = std::make_unique<LocalizationManager>(m_settings.get(), this);
    connect(AppLocale::instance(), &AppLocale::changed,
            m_settings.get(), &SettingsManager::clockFormatChanged);
    m_customTheme = std::make_unique<CustomThemeStore>(m_settings.get(), this);
    m_networkRoute = std::make_unique<NetworkRouteController>(m_settings.get(), this);
    m_shortcuts = std::make_unique<ShortcutRegistry>(m_settings.get(), this);
    // Its labels are translated when the tables are built, which is before
    // the stored language is applied, so rebuild them on every change.
    connect(m_localization.get(), &LocalizationManager::languageChanged,
            m_shortcuts.get(), &ShortcutRegistry::retranslate);
    m_globalShortcuts =
        std::make_unique<GlobalShortcutsPortal>(m_shortcuts.get(), this);
    connect(m_settings.get(), &SettingsManager::globalShortcutsEnabledChanged,
            this, [this] {
                m_globalShortcuts->setEnabled(
                    m_settings->globalShortcutsEnabled());
            });
    m_globalShortcuts->setEnabled(m_settings->globalShortcutsEnabled());
    connect(m_settings.get(), &SettingsManager::roomTabsEnabledChanged, this,
            [this] {
                const bool on = m_settings->roomTabsEnabled();
                m_roomTabs->setEnabled(on);
                if (!on) {
                    m_roomTabs->endAccount();
                    m_workspaceRestoreRoom.clear();
                    m_workspaceJumpPending = false;
                    noteWorkspaceReadHold(false);
                    return;
                }
                if (!m_client || m_screenshotDemo)
                    return;
                const QString uid = m_client->currentUserId();
                if (uid.isEmpty())
                    return;
                m_roomTabs->startAccount(uid,
                                          m_settings->lastOpenedRoom(uid));
                if (m_workspaces)
                    m_workspaces->collapseActiveToFocused();
                pruneWorkspaceAfterInitialSync();
                if (!m_currentRoomId.isEmpty()) {
                    m_roomTabs->noteRoomOpened(m_currentRoomId, false);
                    scheduleRoomTabsRestore(m_currentRoomId);
                }
            });
    m_railLayout = std::make_unique<RailLayoutStore>(m_settings.get(), this);
    m_railEntries = std::make_unique<RailEntryModel>(this);
    m_mediaVisibility = std::make_unique<MediaVisibilityStore>(this);
    m_mediaVisibility->setSettings(m_settings.get());
    m_banners = std::make_unique<ProfileBannerManager>(this);
    m_backdrops = std::make_unique<ChatBackdropController>(this);
    m_backdrops->setSettings(m_settings.get());
    m_settingsSync = std::make_unique<SettingsSyncController>(this);
    m_settingsSync->setSettings(m_settings.get());
    m_settingsSync->setShortcuts(m_shortcuts.get());
    m_settingsSync->setCustomThemes(m_customTheme.get());
    m_nameColors = std::make_unique<NameColorManager>(this);
    m_bio = std::make_unique<ProfileBioManager>(this);
    m_profileFields = std::make_unique<ProfileFieldsManager>(this);
    m_userProfiles = std::make_unique<UserProfileResolver>(this);
    m_badges = std::make_unique<ProfileBadges>(this);
    // The cropper previews through the in-memory staged-image store, so QML
    // never loads a user-chosen file:// path (which could render an SVG).
    m_imageCrop.setStagedImages(&m_stagedImages);

    m_client       = makeClient(backend, m_settings.get(), this);
#ifdef ENABLE_RUST_SDK_BACKEND
    if (auto *rust = qobject_cast<RustSdkMatrixClient *>(m_client.get())) {
        rust->setRevocationProofs(&m_revocationProofs);
        rust->setStoreProtectionRequested(m_settings->labsProtectFreshStores());
    }
#endif
    m_accounts     = std::make_unique<AccountManager>(m_settings.get(), this);
    m_auth         = std::make_unique<AuthManager>(m_client.get(), this);
    m_directAvatars = std::make_unique<DirectAvatarResolver>(this);
    m_roomList     = std::make_unique<RoomListModel>(this);
    m_allRooms     = std::make_unique<RoomListModel>(this);
    m_organizationUndo = std::make_unique<OrganizationUndoController>(this);
    m_organizationUndo->setSources(m_railLayout.get(), m_roomList.get());
    connect(m_settings.get(), &SettingsManager::sessionChanged,
            m_organizationUndo.get(), &OrganizationUndoController::clear);
    m_roomList->setDirectAvatarResolver(m_directAvatars.get());
    m_roomList->setInviterNameSource([this](const QString &userId) {
        m_userProfiles->request(userId);
        return m_userProfiles->profile(userId).displayName;
    });
    connect(m_userProfiles.get(), &UserProfileResolver::resolved,
            m_roomList.get(), [this](const QString &userId) {
                m_roomList->inviterNameChanged(userId);
            });
    m_allRooms->setDirectAvatarResolver(m_directAvatars.get());
    m_roomTabs->setRoomSummaryProvider([this](const QString &roomId) {
        QVariantMap room = m_roomList->findRoom(roomId);
        const RoomInfo info = m_client->roomInfo(roomId);
        room.insert(QStringLiteral("highlightCount"), info.highlightCount);
        room.insert(QStringLiteral("hasUnread"),
                    info.hasUnreadMessages || info.unreadCount > 0
                        || info.highlightCount > 0);
        return room;
    });
    m_quickSwitcher = std::make_unique<QuickSwitcherModel>(this);
    m_primaryAnchorStore = std::make_unique<ScrollAnchorStore>(this);
    m_primaryPane = std::make_unique<ConversationPane>(this);
    m_panes = std::make_unique<PaneManager>(this);
    m_panes->setPrimaryPane(m_primaryPane.get());
    wireAiPane(m_primaryPane.get());
    m_panes->setClient(m_client.get());
    m_panes->setSettings(m_settings.get());
    m_panes->setAccountContextProvider(
        [this] { return m_client ? m_client->currentUserId() : QString(); },
        [this] { return m_paneLifecycleGeneration; });
    m_panes->setReturnModeProvider([this] {
        return m_settings ? m_settings->conversationReturnMode() : 0;
    });
    m_panes->setPaneFactory([this](const QString &paneId) {
        return createExtraPane(paneId);
    });
    m_workspaces = std::make_unique<WorkspaceController>(
        m_panes.get(), m_settings.get(), this);
    m_workspaces->setLifecycleGenerationProvider([this] {
        return m_paneLifecycleGeneration;
    });
    connect(m_panes.get(), &PaneManager::focusedPaneChanged, this,
            &AppController::onFocusedPaneChanged);
    const auto reopenPrimaryPane = [this] {
        if (m_panes->rowCount() == 1 && m_primaryPane->isVisible()
            && !m_accountSwitching && !m_workspaceLoading
            && m_currentScreen == MainScreen
            && m_primaryPane->availability() == ConversationPane::Available)
            onFocusedPaneChanged();
    };
    connect(m_primaryPane.get(), &ConversationPane::availabilityChanged,
            this, reopenPrimaryPane);
    connect(m_primaryPane.get(), &ConversationPane::visibleChanged,
            this, reopenPrimaryPane);
    m_lastFocusedPane = m_primaryPane.get();
    connect(AppLocale::instance(), &AppLocale::changed,
            primaryPane()->timeline(), &TimelineModel::retranslate);
    m_idleLiveTrimTimer.setSingleShot(true);
    connect(&m_idleLiveTrimTimer, &QTimer::timeout, this,
            &AppController::onIdleLiveTrimTimeout);
    connect(this, &AppController::currentRoomIdChanged, &m_idleLiveTrimTimer,
            &QTimer::stop);
    connect(primaryPane()->timeline(), &QAbstractItemModel::rowsInserted, this,
            &AppController::armIdleLiveTrim);
    const auto noteCopy = [this] { noteClipboardCopy(); };
    primaryPane()->composer()->vim()->setClipboardWriteNotifier(noteCopy);
    primaryPane()->composer()->threadVim()->setClipboardWriteNotifier(noteCopy);
    lightning::clipboard::writeNotifier() = noteCopy;
    m_policy       = std::make_unique<PolicyListController>(this);
    m_roomCards    = std::make_unique<RoomCardsController>(this);
    m_pollDecision = std::make_unique<PollDecision>(this);
    m_pollClose    = std::make_unique<PollCloseController>(this);
    m_moderationQueue = std::make_unique<ModerationQueueController>(this);
    m_about        = std::make_unique<AboutController>(this);
    connect(m_about.get(), &AboutController::clipboardCopied, this,
            &AppController::noteClipboardCopy);
    connect(m_localization.get(), &LocalizationManager::languageChanged,
            m_about.get(), &AboutController::versionSummaryChanged);
    m_archiveOpen = std::make_unique<ArchiveOpenController>(this);
    m_archiveModel = std::make_unique<ArchiveModel>(this);
    m_archiveModel->setController(m_archiveOpen.get());
    m_qrLogin      = std::make_unique<QrLoginController>(this);
    m_qrLogin->setQrStore(&m_qrCodeStore);
    primaryPane()->composer()->attachments()->setStagedImages(&m_stagedImages);

    const QString spellRoot = matrix::app_data::primaryRoot();
    m_spell.setPersonalDictionaryPath(
        spellRoot.isEmpty()
            ? QString()
            : spellRoot + QStringLiteral("/spelling/personal-dictionary.txt"));
    m_spell.configure(m_settings->spellCheckLanguage(),
                      m_settings->spellCheckExtraLanguages(),
                      m_localization->effectiveLanguage());
    m_spell.setEnabled(m_settings->spellCheckEnabled());
    auto applyAutocorrect = [this] {
        const int mode = m_settings->autocorrectMode();
        m_spell.setAutocorrectEnabled(mode == 0 ? SpellChecker::autocorrectDefault()
                                                : mode == 1);
    };
    applyAutocorrect();
    connect(m_settings.get(), &SettingsManager::autocorrectModeChanged, this,
            applyAutocorrect);
    connect(m_settings.get(), &SettingsManager::spellCheckEnabledChanged, this,
            [this] { m_spell.setEnabled(m_settings->spellCheckEnabled()); });
    connect(m_settings.get(), &SettingsManager::spellCheckLanguageChanged, this,
            [this] { m_spell.setPreferredLanguage(m_settings->spellCheckLanguage()); });
    connect(m_settings.get(), &SettingsManager::spellCheckExtraLanguagesChanged, this,
            [this] { m_spell.setExtraLanguages(m_settings->spellCheckExtraLanguages()); });
    connect(m_localization.get(), &LocalizationManager::languageChanged, this,
            [this] { m_spell.setInterfaceLanguage(m_localization->effectiveLanguage()); });

    applyPrivacyPreferences();
    connect(m_settings.get(), &SettingsManager::readReceiptModeChanged, this,
            [this] { applyPrivacyPreferences(); });
    applyThreadStyle(false);
    connect(m_settings.get(), &SettingsManager::threadStyleChanged, this,
            [this] { applyThreadStyle(true); });
    applyShowHiddenEvents(false);
    connect(m_settings.get(), &SettingsManager::showHiddenEventsChanged, this,
            [this] { applyShowHiddenEvents(true); });
    connect(primaryPane()->timeline(), &TimelineModel::threadPresentationChanged, this,
            [this] {
                m_settings->setHideThreadReplies(
                    primaryPane()->timeline()->hideThreadReplies());
                applyReceiptThreading();
            });
    primaryPane()->timeline()->setHideThreadReplies(m_settings->hideThreadReplies());
    connect(m_settings.get(), &SettingsManager::hideThreadRepliesChanged, this,
            [this] {
                primaryPane()->timeline()->setHideThreadReplies(
                    m_settings->hideThreadReplies());
            });
    // MSC4153 is applied at client build time, so a change affects the next
    // client only.
    m_strictDeviceTrustEffective = m_settings->strictDeviceTrust();
    connect(m_settings.get(), &SettingsManager::strictDeviceTrustChanged, this,
            [this] {
                applyStrictDeviceTrust();
                Q_EMIT strictDeviceTrustPolicyChanged();
            });
    applyStrictDeviceTrust();
    connect(m_settings.get(), &SettingsManager::keepMediaOnDeviceChanged, this,
            [this] { applyKeepMediaOnDevice(); });
    applyKeepMediaOnDevice();
    connect(m_settings.get(), &SettingsManager::eventCacheRetentionDaysChanged, this,
            [this] { applyEventCacheRetentionDays(); });
    applyEventCacheRetentionDays();
    connect(m_settings.get(), &SettingsManager::labsProtectFreshStoresChanged, this,
            [this] {
                applyStoreProtectionPreference();
                refreshStoreProtectionState();
            });
    applyStoreProtectionPreference();
    connect(m_settings.get(), &SettingsManager::secretBackendChanged, this,
            [this] { refreshStoreProtectionState(); });
    connect(m_settings.get(), &SettingsManager::sendTypingNotificationsChanged,
            this, [this] { applyPrivacyPreferences(); });

    connect(&m_tray, &TrayIcon::showRequested,
            this, &AppController::trayShowRequested);
    // "Quit Lightning" in the tray menu. Announce the intent first, as the
    // updater does: close-to-tray would otherwise refuse the window close and
    // abort the quit.
    connect(&m_tray, &TrayIcon::quitRequested, this, [this] {
        Q_EMIT applicationQuitIntended();
        QCoreApplication::quit();
    });
    connect(m_settings.get(), &SettingsManager::closeToTrayChanged,
            this, &AppController::refreshTrayState);
    connect(m_settings.get(), &SettingsManager::notificationsEnabledChanged,
            this, &AppController::refreshTrayState);
    connect(m_accounts.get(), &AccountManager::accountsChanged,
            this, &AppController::refreshTrayAccountLabel);
    connect(m_accounts.get(), &AccountManager::activeUserIdChanged, this, [this] {
        const QString current =
            m_settings ? m_settings->activeAccountUserId() : QString();
        for (auto it = m_mediaClearRequests.begin();
             it != m_mediaClearRequests.end();) {
            if (it->accountUserId != current)
                it = m_mediaClearRequests.erase(it);
            else
                ++it;
        }
    });
    connect(this, &AppController::trayAvailableChanged,
            this, &AppController::applyTrayState);
    refreshTrayState();
#ifdef Q_OS_MACOS
    if (QCoreApplication::instance())
        QCoreApplication::instance()->installEventFilter(this);
    QGuiApplication::setQuitOnLastWindowClosed(false);
#endif
    m_trayAvailabilityTimer.setInterval(4000);
    connect(&m_trayAvailabilityTimer, &QTimer::timeout,
            this, &AppController::refreshTrayAvailability);
    m_trayAvailabilityTimer.start();

    if (const QRect stored = m_settings->initialWindowGeometry();
            !stored.isEmpty()) {
        if (windowGeometryIsReachable(stored)) {
            m_restorableWindowGeometry = fitWindowGeometry(stored);
            if (m_restorableWindowGeometry != stored)
                qCInfo(lcApp, "stored window geometry fitted to its screen");
        } else {
            qCInfo(lcApp, "stored window geometry ignored: off-screen");
        }
    }
    m_draftStore   = std::make_unique<DraftStore>(this);
    m_draftStore->setSettings(m_settings.get());
    primaryPane()->composer()->setDraftStore(m_draftStore.get());
    m_scratchpad = std::make_unique<ScratchpadController>(this);
    m_scratchpad->setSettings(m_settings.get());
    m_scratchpad->setDrafts(m_draftStore.get());
    m_scratchpad->setComposer(primaryPane()->composer());
    m_snippets     = std::make_unique<SnippetStore>(this);
    m_snippets->setSettings(m_settings.get());
    m_emojiCatalog = std::make_unique<EmojiCatalog>(m_settings.get(), this);
    m_notifications= std::make_unique<NotificationManager>(this);
    m_appLock = std::make_unique<AppLockController>(m_settings.get(), this);
    m_appLock->setAccountSource([this] {
        QStringList ids = m_accounts ? m_accounts->knownUserIds() : QStringList{};
        const QString active = m_settings->activeAccountUserId();
        ids.removeAll(active);
        if (!active.isEmpty())
            ids.append(active);
        return ids;
    });
    m_appLock->setAccountRemover([this](const QString &userId) {
        removeAccount(userId);
    });
    m_appLock->setCleanupRetrier([this](const QString &userId) {
        return retryPendingRemovalCleanup(userId);
    });
    m_appLock->setShortcutAllowedCheck([this](const QString &sequence) {
        const QString action = m_shortcuts
            ? m_shortcuts->actionForSequence(sequence) : QString{};
        return action == QLatin1String("call.toggleMute")
            || action == QLatin1String("call.leave")
            || action == QLatin1String("app.lock")
            || action == QLatin1String("app.quit");
    });
    connect(m_accounts.get(), &AccountManager::accountsChanged,
            m_appLock.get(), &AppLockController::refreshAccountCount);
    m_notifications->setAppLocked(m_appLock->locked());
    m_tray.setLocked(m_appLock->locked());
    connect(m_appLock.get(), &AppLockController::lockedChanged, this, [this] {
        const bool locked = m_appLock->locked();
#ifdef LIGHTNING_ENABLE_LOCAL_AI
        if (m_ai)
            m_ai->setAccount(!locked && loggedIn()
                                 ? m_settings->activeAccountUserId() : QString{});
#endif
        m_notifications->setAppLocked(locked);
        m_tray.setLocked(locked);
        if (m_mpris)
            m_mpris->refreshMetadata();
        if (locked) {
            if (m_voicePlayback)
                m_voicePlayback->pause();
            if (m_playback)
                m_playback->stopAll();
            if (m_moderation)
                m_moderation->clearForLock();
            if (auto *clipboard = QGuiApplication::clipboard()) {
                const QByteArray hash = clipboardContentHash();
                if (m_appLock->shouldClearClipboard(hash)) {
                    clipboard->clear();
                    m_appLock->forgetClipboardHashes();
                }
            }
        } else {
            const QString ringingId = m_calls ? m_calls->activeCallId()
                                              : QString{};
            if (!ringingId.isEmpty() && m_calls
                && m_calls->state() == CallController::State::Ringing) {
                const QString roomId = m_calls->activeRoomId();
                const bool rtcLane = m_calls->rtcRing();
                m_notifications->setCallAcceptOffered(
                    ringingId, callAcceptOffered(roomId, rtcLane), rtcLane);
                QTimer::singleShot(0, this, [this, ringingId] {
                    if (!m_appLock || m_appLock->locked() || !m_calls
                        || m_calls->activeCallId() != ringingId
                        || m_calls->state() != CallController::State::Ringing)
                        return;
                    const QString room = m_calls->activeRoomId();
                    const bool rtc = m_calls->rtcRing();
                    m_notifications->setCallAcceptOffered(
                        ringingId, callAcceptOffered(room, rtc), rtc);
                });
            }
            const AppLockController::PendingActivation pending =
                m_appLock->takePendingActivation();
            if (pending.valid()) {
                Q_EMIT trayShowRequested();
                if (m_sessionPool && !pending.accountUserId.isEmpty()
                    && pending.accountUserId
                        != m_settings->activeAccountUserId()) {
                    claimCrossAccountOpen(pending.accountUserId,
                                          pending.roomId, pending.eventId,
                                          pending.threadRootId);
                } else {
                    routeNotificationOpen(pending.roomId, pending.eventId,
                                          pending.threadRootId);
                }
            }
        }
        refreshTrayAccountLabel();
        refreshTrayUnread();
    });
    m_media        = std::make_unique<MediaManager>(this);
    m_crypto       = std::make_unique<CryptoManager>(this);
    m_cryptoHealth = std::make_unique<CryptoHealthModel>(this);
    m_identityChanges = std::make_unique<IdentityChangeModel>(this);
    m_backup       = std::make_unique<BackupController>(this);
    m_recovery     = std::make_unique<RecoveryCenter>(this);
    m_recovery->setInputsProvider([this] {
        RecoveryCenter::Inputs in;
        switch (m_client ? m_client->connectionState()
                         : MatrixClient::Disconnected) {
        case MatrixClient::Syncing:
            in.sync = RecoveryCenter::SyncHealthy;
            break;
        case MatrixClient::Connecting:
            in.sync = m_client && m_client->initialSyncDone()
                          ? RecoveryCenter::SyncHealthy
                          : RecoveryCenter::SyncUnknown;
            break;
        case MatrixClient::Offline:
            in.sync = RecoveryCenter::SyncOffline;
            break;
        case MatrixClient::Error:
            in.sync = RecoveryCenter::SyncError;
            break;
        case MatrixClient::Disconnected:
            in.sync = RecoveryCenter::SyncUnknown;
            break;
        }
        in.syncEverSucceeded = m_client && m_client->initialSyncDone();
        in.cryptoSupported = m_cryptoHealth && m_cryptoHealth->cryptoSupported();
        in.cryptoError = m_cryptoHealth && m_cryptoHealth->cryptoError();
        in.cryptoObserved =
            m_cryptoHealth
            && (m_cryptoHealth->cryptoReady() || m_cryptoHealth->cryptoError());
        in.recoveryRequired =
            m_cryptoHealth && m_cryptoHealth->recoveryRequired();
        in.keyBackupUsable = m_cryptoHealth && m_cryptoHealth->keyBackupUsable();
        in.recoveryAvailable =
            m_cryptoHealth && m_cryptoHealth->recoveryAvailable();
        switch (NotificationTroubleshooter::probeDeliveryPath()) {
        case NotificationTroubleshooter::DesktopService:
            in.notificationPath = RecoveryCenter::NotificationDesktop;
            break;
        case NotificationTroubleshooter::TrayBalloon:
            in.notificationPath = RecoveryCenter::NotificationTray;
            break;
        case NotificationTroubleshooter::NoPath:
            in.notificationPath = RecoveryCenter::NotificationNone;
            break;
        }
        in.notificationsEnabled =
            m_settings && m_settings->notificationsEnabled();
        if (m_downloads) {
            for (const QVariant &value : m_downloads->items()) {
                if (value.toMap().value(QStringLiteral("state")).toString()
                    == QLatin1String("failed")) {
                    ++in.failedDownloads;
                }
            }
        }
        return in;
    });
    m_recovery->setActionHandler([this](const QString &id) {
        if (id == QLatin1String("retry_sync")) {
            if (m_client)
                m_client->startSync();
        } else if (id == QLatin1String("open_recovery")) {
            showSettingsSection(QStringLiteral("privacy"));
        } else if (id == QLatin1String("open_notifications")) {
            showSettingsSection(QStringLiteral("notifications"));
        } else if (id == QLatin1String("retry_downloads")) {
            QList<int> direct;
            int asked = -1;
            if (m_downloads) {
                for (const QVariant &value : m_downloads->items()) {
                    const QVariantMap item = value.toMap();
                    if (item.value(QStringLiteral("state")).toString()
                        != QLatin1String("failed")) {
                        continue;
                    }
                    const int downloadId = item.value(QStringLiteral("id")).toInt();
                    if (item.value(QStringLiteral("asked")).toBool()) {
                        if (asked < 0)
                            asked = downloadId;
                    } else {
                        direct.append(downloadId);
                    }
                }
            }
            for (const int downloadId : direct)
                m_downloads->retry(downloadId);
            // One Save File dialog at a time; the next click retries the next.
            if (asked >= 0)
                m_downloads->retry(asked);
        }
        if (m_recovery)
            m_recovery->refresh();
    });
    const auto refreshRecovery = [this] {
        if (m_recovery)
            m_recovery->refresh();
    };
    connect(m_client.get(), &MatrixClient::connectionStateChanged, this,
            refreshRecovery);
    connect(m_client.get(), &MatrixClient::initialSyncDoneChanged, this,
            refreshRecovery);
    connect(m_cryptoHealth.get(), &CryptoHealthModel::healthChanged, this,
            refreshRecovery);
    connect(m_settings.get(), &SettingsManager::notificationsEnabledChanged,
            this, refreshRecovery);
    connect(m_settings.get(), &SettingsManager::sessionChanged, this, [this] {
        if (m_recovery)
            m_recovery->reset();
    });
    m_accountPrefs = std::make_unique<AccountPrefsController>(this);
    m_privacyOverview = std::make_unique<PrivacyOverview>(this);
    m_privacyOverview->setSettings(m_settings.get());
    m_workspacePresets = std::make_unique<WorkspacePresets>(this);
    m_trustOnboarding = std::make_unique<TrustOnboarding>(this);
    m_trustOnboarding->setHealth(m_cryptoHealth.get());
    m_trustOnboarding->setUserId(m_settings->userId());
    connect(m_settings.get(), &SettingsManager::sessionChanged, this, [this] {
        m_trustOnboarding->setUserId(m_settings->userId());
    });
    m_scheduledSends = std::make_unique<ScheduledSendController>(this);
    m_widgets = std::make_unique<WidgetController>(this);
    m_activity = std::make_unique<ActivityModel>(this);
    m_outbox = std::make_unique<OutboxModel>(this);
    m_mediaHistory = std::make_unique<MediaHistoryModel>(this);
    connect(AppLocale::instance(), &AppLocale::changed,
            m_mediaHistory.get(), &MediaHistoryModel::retranslate);
    m_cryptoBootstrap = std::make_unique<CryptoBootstrapModel>(this);
    m_recoveryCenter = std::make_unique<RecoveryCenterModel>(this);
    m_recoveryCenter->setSources(m_cryptoHealth.get(), m_cryptoBootstrap.get(),
                                 m_backup.get());
    m_recoveryCenter->setHealthRefresh([this] { refreshCryptoHealth(); });
    m_recoveryCenter->setAccountUserId(
        m_settings ? m_settings->activeAccountUserId() : QString());
    m_recoveryCenter->setCredentialsUnavailable(m_keyringUnavailable);
    connect(this, &AppController::keyringUnavailableChanged, m_recoveryCenter.get(),
            [this] {
        m_recoveryCenter->setCredentialsUnavailable(m_keyringUnavailable);
    });
    m_spaces       = std::make_unique<SpaceManager>(this);
    m_threads      = std::make_unique<ThreadManager>(this);
    m_presence     = std::make_unique<PresenceManager>(this);
    m_presence->setSettings(m_settings.get());
    m_gameActivity = std::make_unique<GameActivity>(this);
    m_gameActivity->setPresence(m_presence.get());
    m_gameActivity->setSettings(m_settings.get());
    m_musicActivity = std::make_unique<MusicActivity>(this);
    m_musicActivity->setPresence(m_presence.get());
    m_musicActivity->setSettings(m_settings.get());
    m_activityPause = std::make_unique<ActivityPause>(this);
    m_activityPause->setSettings(m_settings.get());
    m_activityPause->setPresence(m_presence.get());
    m_scheduledSends->setSettings(m_settings.get());
    m_activity->setNotificationModeSource([this](const QString &id) {
        return m_settings ? m_settings->roomNotificationMode(id) : 0;
    });
    m_activity->setStore({ [this] { return m_settings->activityState(); },
                           [this](const QVariantMap &state) {
                               m_settings->setActivityState(state);
                           } });
    m_activity->setReadHorizonDays(m_settings->activityReadHorizonDays());
    m_activity->setUnseenOnly(m_settings->activityUnseenOnly());
    connect(m_activity.get(), &ActivityModel::unseenOnlyChanged, this, [this] {
        m_settings->setActivityUnseenOnly(m_activity->unseenOnly());
    });
    connect(m_settings.get(), &SettingsManager::activityReadHorizonDaysChanged,
            this, [this] {
        m_activity->setReadHorizonDays(m_settings->activityReadHorizonDays());
    });
    connect(m_activity.get(), &ActivityModel::readHorizonDaysChanged, this,
            [this] {
        m_settings->setActivityReadHorizonDays(m_activity->readHorizonDays());
        if (m_client && m_activitySeeded
            && m_client->connectionState() == MatrixClient::Syncing)
            m_client->requestActivitySeed(60);
    });
    m_calls        = std::make_unique<CallController>(this);
    {
        // The pool may be off or idle; only a live legacy call needs resume
        // detection, so this scheduler probes just for that interval.
        auto *callResumeScheduler =
            new lightning::accounts::SessionScheduler({}, {}, this);
        connect(callResumeScheduler,
                &lightning::accounts::SessionScheduler::resumeDetected,
                m_calls.get(),
                &CallController::requestTransportHealthAfterResume);
        connect(m_calls.get(), &CallController::stateChanged, this,
                [this, callResumeScheduler] {
                    const CallController::State state = m_calls->state();
                    const bool eligible = !m_calls->rtcSession()
                        && (state == CallController::State::Connecting
                            || state == CallController::State::Active);
                    if (eligible && !callResumeScheduler->probeRunning())
                        callResumeScheduler->startProbe();
                    else if (!eligible && callResumeScheduler->probeRunning())
                        callResumeScheduler->stopProbe();
                });
    }
    m_rtc          = std::make_unique<RtcController>(this);
    m_rtc->setDeviceTrustResolver(
        [this](const QString &, const QString &device) {
            return m_crypto->isOwnDeviceHandoffEligible(device);
        });
    m_groupCall    = std::make_unique<SfuCallController>(this);
    m_groupCall->setHandoffTrustResolver(
        [this](const QString &device) {
            return m_crypto->isOwnDeviceHandoffEligible(device);
        });
    connect(m_crypto.get(), &CryptoManager::ownDeviceTrustChanged, this,
            [this] {
                if (!m_currentRoomId.isEmpty()) {
                    bool anyTrusted = false;
                    for (const QVariant &value :
                         m_rtc->ownOtherDeviceCandidates(m_currentRoomId)) {
                        if (value.toMap().value(QStringLiteral("trusted"))
                                .toBool()) {
                            anyTrusted = true;
                            break;
                        }
                    }
                    if (!anyTrusted)
                        m_handoffTrustFetchKey.clear();
                }
                m_rtc->notifyDeviceTrustChanged();
            });
    m_callDevices  = std::make_unique<CallDeviceController>(this);
    m_soundRegistry = std::make_unique<SoundRegistry>(m_settings.get(), this);
    m_callSounds   = std::make_unique<CallSoundController>(this);
    m_audioTester  = std::make_unique<AudioDeviceTester>(this);
#ifdef LIGHTNING_UPDATER_ENABLED
    m_updateManager = std::make_unique<lightning::update::UpdateManager>(this);
    m_about->setPackageKind(m_updateManager->installTypeLabel());
    QTimer::singleShot(kAutomaticUpdateCheckDelayMs, m_updateManager.get(), [this] {
        m_updateManager->maybeCheckAutomatically();
    });
    connect(m_updateManager.get(), &lightning::update::UpdateManager::quitRequested,
            this, [this] {
                // The helper waits for this process to exit before installing.
                // Announce the intent first: close-to-tray would otherwise
                // refuse the window close and abort the quit, leaving the
                // helper to time out.
                Q_EMIT applicationQuitIntended();
                QCoreApplication::quit();
            });
#else
    m_about->setPackageKind(lightning::update::installTypeLabel(
        lightning::update::detectInstallType()));
#endif
#ifdef HAVE_LIGHTNING_WEBRTC
    m_about->setGstreamerVersion(lightning::gst::versionString());
#endif
    m_savedMessages = std::make_unique<SavedMessagesController>(this);
    m_roomUpgrade  = std::make_unique<RoomUpgradeController>(this);
    connect(primaryPane()->thread(), &ThreadController::stateChanged, this, [this] {
        syncRoomTabThread();
        if (m_roomHistoryNavigating || m_currentRoomId.isEmpty())
            return;
        if (primaryPane()->thread()->active()) {
            if (primaryPane()->thread()->roomId() == m_currentRoomId)
                m_roomHistory.visitThread(m_currentRoomId,
                                          primaryPane()->thread()->rootEventId());
            return;
        }
        const auto places = m_roomHistory.places();
        const int cursor = m_roomHistory.cursor();
        if (cursor >= 0 && cursor < places.size()
            && places.at(cursor).kind == lightning::RoomHistory::Place::Thread
            && places.at(cursor).roomId == m_currentRoomId)
            m_roomHistory.visit(m_currentRoomId);
    });
    m_eventContext = std::make_unique<ContextController>(this);
    connect(AppLocale::instance(), &AppLocale::changed,
            primaryPane()->thread()->model(), &TimelineModel::retranslate);
    connect(AppLocale::instance(), &AppLocale::changed,
            m_eventContext->model(), &TimelineModel::retranslate);
    primaryPane()->thread()->attachments()->setStagedImages(&m_stagedImages);
    const auto applySenderGrouping = [this] {
        const int window =
            m_settings->layoutPreset() == SettingsManager::kLayoutPresetNhekoCompact
            ? 60 * 60 : TimelineModel::kDefaultSenderGroupWindowSeconds;
        primaryPane()->timeline()->setSenderGroupWindowSeconds(window);
        if (primaryPane()->thread() && primaryPane()->thread()->model())
            primaryPane()->thread()->model()->setSenderGroupWindowSeconds(window);
    };
    applySenderGrouping();
    connect(m_settings.get(), &SettingsManager::layoutPresetChanged, this,
            applySenderGrouping);
    primaryPane()->richComposerBridge()->setThread(primaryPane()->thread());
    m_conversations= std::make_unique<ConversationController>(this);
    m_discovery = std::make_unique<RoomDiscoveryController>(this);
    m_messageSearch = std::make_unique<MessageSearchController>(this);
    m_about->setSearch(m_messageSearch.get());
    m_uia = std::make_unique<UiaController>(this);
    m_passwordChange = std::make_unique<PasswordChangeController>(this);
    m_passwordChange->setOAuthAccountCheck(
        [this] { return activeAccountIsOAuth(); });
    m_accountManagement = std::make_unique<AccountManagementController>(this);
    m_accountManagement->setOAuthAccountCheck(
        [this] { return activeAccountIsOAuth(); });
    m_accountManagement->setUiaController(m_uia.get());
    m_roomKeyExport = std::make_unique<RoomKeyExportController>(this);
    m_portableBackup = std::make_unique<PortableBackupController>(this);
    m_portableBackup->setSettings(m_settings.get());
    m_portableKeyImporter = std::make_unique<PortableBackupImportAdapter>(this);
#ifdef ENABLE_RUST_SDK_BACKEND
    if (auto *rust = qobject_cast<RustSdkMatrixClient *>(m_client.get())) {
        m_portableKeyImporter->setBackend(
            [rust] {
                return rust->isLoggedIn() && !rust->roomKeyImportActive();
            },
            [rust](quint64 opId, const QString &path,
                   const QString &passphrase, bool authenticateOnly) {
                if (!rust->isLoggedIn() || rust->roomKeyImportActive())
                    return false;
                if (authenticateOnly)
                    rust->authenticateRoomKeys(path, passphrase, opId);
                else
                    rust->importRoomKeys(path, passphrase, opId);
                return true;
            },
            [rust] { return rust->roomKeyImportActive(); },
            [rust](quint64 opId) {
                PortableBackupImportTerminal terminal;
                const QVariantMap record = rust->roomKeyImportTerminal(opId);
                if (record.isEmpty())
                    return terminal;
                terminal.valid = true;
                terminal.ok = record.value(QStringLiteral("ok")).toBool();
                terminal.authentication =
                    record.value(QStringLiteral("kind")).toString()
                    == QLatin1String("authenticate");
                terminal.imported =
                    record.value(QStringLiteral("imported")).toInt();
                terminal.total = record.value(QStringLiteral("total")).toInt();
                terminal.affectedRooms =
                    record.value(QStringLiteral("affected_rooms")).toInt();
                terminal.category =
                    record.value(QStringLiteral("category")).toString();
                for (const QVariant &id :
                     record.value(QStringLiteral("room_ids")).toList())
                    terminal.roomIds.append(id.toString());
                return terminal;
            },
            [rust] { return rust->handleGeneration(); });
        m_portableBackup->setKeyPreflight(
            [rust](const QByteArray &bytes, QString *category) {
                return rust->validateRoomKeyExport(bytes, category);
            });
        m_portableKeyImporter->setRetirementReceipts(
            [](quint64 receipt) {
                return RustSdkMatrixClient::importReceiptComplete(receipt);
            },
            [](quint64 receipt) {
                RustSdkMatrixClient::forgetImportReceipt(receipt);
            });
        connect(rust, &RustSdkMatrixClient::rustHandleRetired,
                m_portableKeyImporter.get(),
                &PortableBackupImportAdapter::releaseRetired);
        connect(rust, &RustSdkMatrixClient::roomKeyImportStarted,
                m_portableKeyImporter.get(),
                &PortableBackupImportAdapter::backendStarted);
        connect(rust, &RustSdkMatrixClient::roomKeyAuthStarted,
                m_portableKeyImporter.get(),
                &PortableBackupImportAdapter::backendStarted);
        connect(rust, &RustSdkMatrixClient::roomKeyImportProgress,
                m_portableKeyImporter.get(),
                &PortableBackupImportAdapter::backendProgress);
        connect(rust, &RustSdkMatrixClient::roomKeyImportDone,
                m_portableKeyImporter.get(),
                &PortableBackupImportAdapter::backendFinished);
        connect(rust, &RustSdkMatrixClient::roomKeyImportFailed,
                m_portableKeyImporter.get(),
                [this](quint64 opId, const QString &category,
                       const QString &message) {
                    Q_UNUSED(message);
                    m_portableKeyImporter->backendFailed(opId, category);
                });
        connect(rust, &RustSdkMatrixClient::roomKeyAuthDone,
                m_portableKeyImporter.get(),
                &PortableBackupImportAdapter::backendAuthFinished);
        connect(rust, &RustSdkMatrixClient::roomKeyAuthFailed,
                m_portableKeyImporter.get(),
                [this](quint64 opId, const QString &category,
                       const QString &message) {
                    Q_UNUSED(message);
                    m_portableKeyImporter->backendAuthFailed(opId, category);
                });
    }
#endif
    m_portableBackup->setImporter(m_portableKeyImporter.get());
    m_recoveryBundleExport = std::make_unique<RecoveryBundleExportController>(this);
    m_recoveryBundleExport->setSettings(m_settings.get());
    m_archiveExport = std::make_unique<ArchiveExportController>(this);
    connect(m_accounts.get(), &AccountManager::activeUserIdChanged, this,
            [this] {
                if (m_portableKeyImporter)
                    m_portableKeyImporter->retire();
                if (m_portableBackup)
                    m_portableBackup->setAccountId(m_accounts->activeUserId());
                if (m_recoveryBundleExport)
                    m_recoveryBundleExport->setAccountId(m_accounts->activeUserId());
                if (m_archiveExport)
                    m_archiveExport->setAccountId(m_accounts->activeUserId());
            });
    m_portableBackup->setAccountId(m_accounts->activeUserId());
    m_recoveryBundleExport->setAccountId(m_accounts->activeUserId());
    m_archiveExport->setAccountId(m_accounts->activeUserId());
    m_storeUnlock = std::make_unique<StoreUnlockController>(this);
    m_storeMigration = std::make_unique<StoreProtectionController>(this);
    m_storeMigration->setBackend(std::make_unique<UnavailableStoreMigrationBackend>());
    const auto bindStoreUnlock = [this] {
        if (!m_storeUnlock)
            return;
        const QString userId = m_accounts->activeUserId();
        m_storeUnlock->setAccount(userId, accountLifecycleGeneration());
        std::unique_ptr<StoreUnlockBackend> backend;
        matrix::app_data::AccountIdentity identity;
        const QVariantMap record =
            userId.isEmpty() ? QVariantMap{} : m_settings->accountRecord(userId);
        const QString homeserver =
            record.value(QStringLiteral("homeserver")).toString();
        const QString deviceId =
            record.value(QStringLiteral("deviceId")).toString();
        if (!userId.isEmpty() && m_settings->resolveSavedIdentity(userId, &identity)
            && !identity.accountRoot.isEmpty() && !homeserver.isEmpty()
            && !deviceId.isEmpty()) {
            // A vault enrolled before a divergent store slug was recorded
            // sits under the canonical root, bound to the canonical slug.
            const QString vaultName = QStringLiteral("passphrase-vault.age");
            QString vaultRoot = identity.accountRoot;
            QString vaultRecordId = identity.effectiveStoreSlug();
            const QString canonicalRoot =
                matrix::app_data::accountRoot(identity.userId);
            if (!canonicalRoot.isEmpty() && canonicalRoot != vaultRoot
                && !m_settings->isRecordedRootOfAnotherAccount(userId,
                                                               canonicalRoot)
                && !QFile::exists(QDir(vaultRoot).filePath(vaultName))
                && QFile::exists(QDir(canonicalRoot).filePath(vaultName))) {
                vaultRoot = canonicalRoot;
                vaultRecordId = identity.slug;
            }
            PassphraseVaultCodec::Account account{
                vaultRecordId, homeserver, userId, deviceId, userId};
            auto store = std::make_unique<PassphraseSecretStore>(
                QDir(vaultRoot).filePath(vaultName), account);
            backend = std::make_unique<PassphraseStoreUnlockBackend>(
                std::move(store), createPassphraseVaultCodec());
        }
        m_storeUnlock->setBackend(std::move(backend));
        if (m_storeMigration) {
            if (!userId.isEmpty() && m_settings->resolveSavedIdentity(userId, &identity)
                && !identity.rustStorePath.isEmpty())
                m_storeMigration->setAccount(userId, accountLifecycleGeneration(),
                                             identity.rustStorePath);
            else
                m_storeMigration->setAccount(QString(), 0, QString());
        }
    };
    connect(m_accounts.get(), &AccountManager::activeUserIdChanged, this,
            [this] { dropStoreProtectionState(); });
    connect(m_accounts.get(), &AccountManager::activeUserIdChanged, this,
            bindStoreUnlock);
    bindStoreUnlock();
    connect(m_storeUnlock.get(), &StoreUnlockController::stateChanged, this,
            [this] { refreshStoreProtectionState(); });
    connect(m_storeMigration.get(), &StoreProtectionController::stateChanged, this,
            [this] { refreshStoreProtectionState(); });
    refreshStoreProtectionState();
    m_roomExport = std::make_unique<RoomExportController>(this);
    m_offlinePacks = std::make_unique<OfflinePackController>(this);
    m_moderation = std::make_unique<ModerationController>(this);
    m_moderation->setEvidenceSource(
        [this](const QString &roomId, const QString &eventId)
            -> QList<ReportEvidenceItem> {
            QList<TimelineModel *> models;
            if (m_panes) {
                for (ConversationPane *pane : m_panes->panes()) {
                    if (!pane)
                        continue;
                    if (pane->timeline())
                        models.append(pane->timeline());
                    if (pane->thread())
                        models.append(pane->thread()->model());
                }
            }
            if (m_eventContext)
                models.append(m_eventContext->model());
            return report::collectEvidence(models, roomId, eventId);
        });
    m_moderation->setRoomEncryptedLookup([this](const QString &roomId) {
        if (m_client) {
            for (const RoomInfo &room : m_client->rooms()) {
                if (room.id == roomId)
                    return !room.encryptionKnown || room.encrypted;
            }
        }
        // Unknown room state is disclosed as encrypted: the warning fails closed.
        return true;
    });
    m_pushRules = std::make_unique<PushRulesController>(this);
    connect(m_pushRules.get(), &PushRulesController::stateChanged,
            this, [this] {
        m_activity->setReactionsVisible(!m_pushRules->loaded()
                                        || m_pushRules->eventReactions() != 0);
    });
    connect(m_pushRules.get(), &PushRulesController::accountDefaultChanged,
            this, [this] {
        refreshStoredNotificationModes();
        requestRoomNotificationMode(m_currentRoomId);
    });
    m_settings->setAccountRulesQuiet([this](const QString &roomId) {
        if (!m_pushRules || !m_pushRules->loaded())
            return false;
        if (m_pushRules->masterMute())
            return true;
        const bool dmAll = m_pushRules->dmAll();
        const bool roomsAll = m_pushRules->roomsAll();
        if (dmAll == roomsAll)
            return !dmAll;
        const bool direct = m_client && m_client->roomInfo(roomId).isDirect;
        return direct ? !dmAll : !roomsAll;
    });
    connect(m_pushRules.get(), &PushRulesController::stateChanged, this,
            [this, last = std::make_shared<int>(-1)] {
        const int now = !m_pushRules->loaded() ? 0
            : 1 | (m_pushRules->masterMute() ? 2 : 0)
                | (m_pushRules->dmAll() ? 4 : 0) | (m_pushRules->roomsAll() ? 8 : 0);
        if (now == *last)
            return;
        *last = now;
        m_settings->accountRulesChanged();
    });
    m_notificationTroubleshooter =
        std::make_unique<NotificationTroubleshooter>(this);
    m_notificationTroubleshooter->setInputsProvider(
        [this](const QString &roomId) {
            NotificationTroubleshooter::Inputs in;
            in.delivery = NotificationTroubleshooter::probeDeliveryPath();
            in.platform = NotificationTroubleshooter::currentPlatform();
            in.appEnabled = m_settings && m_settings->notificationsEnabled();
            in.rulesKnown = m_pushRules && m_pushRules->loaded();
            in.masterMute = m_pushRules && m_pushRules->masterMute();
            in.roomId = roomId;
            in.trayIconShown = m_tray.enabled();
            if (!roomId.isEmpty() && m_settings
                && m_settings->hasStoredRoomNotificationMode(roomId))
                in.roomMode = m_settings->roomNotificationMode(roomId);
            if (!roomId.isEmpty() && m_pushRules) {
                const bool direct =
                    m_client && m_client->roomInfo(roomId).isDirect;
                in.accountDefaultLevel = notices::accountDefaultLevel(
                    m_pushRules->loaded(), direct, m_pushRules->dmAll(),
                    m_pushRules->roomsAll());
            }
            in.roomIsDirect =
                !roomId.isEmpty() && m_client && m_client->roomInfo(roomId).isDirect;
            in.roomSnoozed = m_reminders && m_reminders->isSnoozed(roomId);
            in.quietNow = m_quietHoursActive;
            in.quietAllowsMentions = m_settings->quietHoursAllowMentions();
            in.quietAllowsDirect = m_settings->quietHoursAllowDirect();
            in.quietAllowsRoom = !roomId.isEmpty()
                && m_settings->quietHoursRooms().contains(roomId);
            in.desktopInhibited =
                m_notifications && m_notifications->desktopInhibited();
            return in;
        });
    m_notificationTroubleshooter->setTestSender([this] {
        if (!m_notifications)
            return;
        // A real notification through the normal path. It names nothing of
        // the account: a body is written to the desktop's log in plaintext.
        m_notifications->showGeneric(
            tr("Lightning"),
            tr("This is a test notification. If you can read it, desktop "
               "notifications work."));
    });
    m_forward      = std::make_unique<ForwardController>(this);
    m_bulkRedaction = std::make_unique<BulkRedactionController>(this);
    m_roomInfo     = std::make_unique<RoomInfoController>(this);
    m_roomBatch    = std::make_unique<RoomBatchController>(this);
    m_autoMarkRead = std::make_unique<AutoMarkReadController>(this);
    m_autoMarkRead->setExcludedRooms([this] {
        QStringList open{ m_currentRoomId };
        if (m_panes) {
            for (const QString &room : m_panes->targetRoomIds()) {
                if (!open.contains(room))
                    open.append(room);
            }
        }
        if (focusedPane()->thread() && focusedPane()->thread()->active()
            && !open.contains(focusedPane()->thread()->roomId()))
            open.append(focusedPane()->thread()->roomId());
        return open;
    });
    m_autoMarkRead->setIntervalMinutes(m_settings->autoMarkReadMinutes());
    connect(m_settings.get(), &SettingsManager::autoMarkReadMinutesChanged, this,
            [this] { m_autoMarkRead->setIntervalMinutes(m_settings->autoMarkReadMinutes()); });
    m_spaceModeration = std::make_unique<SpaceModerationController>(this);
    m_spaceModeration->setScopeResolver([this](const QString &spaceId) {
        return m_spaces ? m_spaces->moderationScopeRoomIds(spaceId)
                        : QStringList{};
    });
    m_roomClosure = std::make_unique<RoomClosureController>(this);
    m_roomClosure->setScopeResolver([this](const QString &spaceId) {
        return m_spaces ? m_spaces->moderationScopeRoomIds(spaceId)
                        : QStringList{};
    });
    m_roomClosure->setParentResolver([this](const QString &roomId) {
        QStringList parents;
        if (!m_client)
            return parents;
        for (const RoomInfo &room : m_client->rooms()) {
            if (room.isSpace && room.membership == RoomInfo::Joined
                && room.childRoomIds.contains(roomId)) {
                parents.append(room.id);
            }
        }
        return parents;
    });
    m_roomClosure->setRoomInfoResolver([this](const QString &roomId) {
        if (m_client) {
            for (const RoomInfo &room : m_client->rooms()) {
                if (room.id == roomId)
                    return QVariantMap{ { QStringLiteral("name"), room.name },
                                        { QStringLiteral("isSpace"),
                                          room.isSpace } };
            }
        }
        return QVariantMap{};
    });
    m_mediaBridge  = std::make_unique<MediaBridge>(this);
    m_fileChooser = std::make_unique<FileChooser>(this);
    m_fileChooser->setFolderMemory(
        [this](const QString &purpose) {
            return m_settings ? m_settings->lastFileFolder(purpose) : QUrl();
        },
        [this](const QString &purpose, const QUrl &folder) {
            if (m_settings)
                m_settings->rememberFileFolder(purpose, folder);
        });
    m_fileChooser->setDefaultFolder([this] { return defaultFileDialogFolder(); });
    m_logExport = std::make_unique<LogExportController>(this);
    m_logExport->setDiagnosticsProvider(
        [this] { return logExportDiagnostics(); });
    m_logExport->setLiteralsProvider([this] { return logExportLiterals(); });
    m_fileLauncher = std::make_unique<FileLauncher>(this);
    m_downloads = std::make_unique<DownloadsController>(
        m_mediaBridge.get(), m_fileChooser.get(), m_fileLauncher.get(), this);
    m_downloads->setSettings(m_settings.get());
    connect(m_downloads.get(), &DownloadsController::itemsChanged, this,
            refreshRecovery);
    m_accountAvatars = std::make_unique<AccountAvatarStore>(this);
    connect(m_mediaBridge.get(), &MediaBridge::mediaCached, this,
            [this](const QString &cacheKey) {
                if (!m_settings || !m_accountAvatars)
                    return;
                const QString uid = m_settings->activeAccountUserId();
                if (uid.isEmpty())
                    return;
                const QString mxc =
                    m_settings->accountRecord(uid)
                        .value(QStringLiteral("avatarUrl")).toString();
                if (mxc.isEmpty() || !cacheKey.endsWith(mxc))
                    return;
                const QByteArray bytes = m_mediaBridge->cachedBytes(cacheKey);
                if (!bytes.isEmpty())
                    m_accountAvatars->store(uid, bytes);
            });
    m_notifications->setFallbackTray(&m_tray);
    m_notifications->setSoundSource(m_settings->notificationSoundSource());
    connect(m_settings.get(), &SettingsManager::notificationSoundSourceChanged,
            this, [this] {
        m_notifications->setSoundSource(m_settings->notificationSoundSource());
    });
    m_notifications->setOwnSoundPlayer([this](bool mention) {
        return m_callSounds->playNotificationSound(mention);
    });
    m_notifications->setOwnSoundOverride([this](bool mention) {
        return m_soundRegistry
            && m_soundRegistry->hasCustom(mention ? QStringLiteral("mention")
                                                  : QStringLiteral("message"));
    });
    m_notifications->setSoundAllowedCheck([this] {
        return !m_callSounds || m_callSounds->policy().allowsNotificationSound();
    });
    m_reminders = std::make_unique<RemindersController>(this);
    m_messageExpiry = std::make_unique<MessageExpiryController>(this);
    m_messageExpiry->setEnabled(m_settings->labsMessageExpiry());
    connect(m_settings.get(), &SettingsManager::labsMessageExpiryChanged, this,
            [this] {
                m_messageExpiry->setEnabled(m_settings->labsMessageExpiry());
            });
    m_roomCards->setReminders(m_reminders.get());
    m_pollClose->setSettings(m_settings.get());
    m_pollClose->setActiveUser(m_settings->activeAccountUserId());
    connect(m_settings.get(), &SettingsManager::sessionChanged, this, [this] {
        m_pollClose->setActiveUser(m_settings->activeAccountUserId());
    });
    m_followUps = std::make_unique<FollowUpController>(this);
    m_roomKnowledge = std::make_unique<RoomKnowledgeController>(this);
    m_followUps->setRoomNameSource([this](const QString &roomId) {
        return m_client ? m_client->roomInfo(roomId).name : QString();
    });
    connect(m_client.get(), &MatrixClient::roomsChanged, m_followUps.get(),
            &FollowUpController::refreshRoomNames);
    connect(m_client.get(), &MatrixClient::roomUpdated, m_followUps.get(),
            &FollowUpController::refreshRoomNames);
    connect(m_client.get(), &MatrixClient::initialSyncDoneChanged, m_followUps.get(),
            &FollowUpController::refreshRoomNames);
    m_meetingNotes = std::make_unique<MeetingNotesController>(this);
    m_meetingNotes->setRoomNameSource([this](const QString &roomId) {
        return m_client ? m_client->roomInfo(roomId).name : QString();
    });
    m_meetingNotes->setAuthorSource([this] {
        const QString uid = m_client ? m_client->currentUserId() : QString();
        if (uid.isEmpty())
            return uid;
        const QString name = m_userProfiles->profile(uid).displayName;
        return name.isEmpty() ? uid : name;
    });
    m_automation = std::make_unique<AutomationRulesController>(this);
    m_automation->setFollowUps(m_followUps.get());
    m_activity->setPersonalThreadSource([this] {
        QHash<QString, ActivityModel::PersonalThread> byRoot;
        const auto at = [&byRoot](const QString &room, const QString &root,
                                  const QString &event) -> ActivityModel::PersonalThread & {
            ActivityModel::PersonalThread &t = byRoot[room + QChar(0x1f) + root];
            t.roomId = room;
            t.rootId = root;
            if (t.eventId.isEmpty())
                t.eventId = event;
            return t;
        };
        for (const FollowUpController::Item &item : m_followUps->entries()) {
            if (item.rootId.isEmpty())
                continue;
            auto &t = at(item.roomId, item.rootId, item.eventId);
            t.needsReply = t.needsReply || item.state == QLatin1String("reply");
            t.waiting = t.waiting || item.state == QLatin1String("waiting");
        }
        for (const QVariant &v : m_savedMessages->entries()) {
            const QVariantMap m = v.toMap();
            const QString root = m.value(QStringLiteral("threadRootId")).toString();
            if (!root.isEmpty())
                at(m.value(QStringLiteral("roomId")).toString(), root,
                   m.value(QStringLiteral("eventId")).toString()).saved = true;
        }
        for (const RemindersController::Reminder &r : m_reminders->reminders()) {
            if (r.rootId.isEmpty())
                continue;
            auto &t = at(r.roomId, r.rootId, r.eventId);
            if (t.reminderMs <= 0 || r.dueMs < t.reminderMs)
                t.reminderMs = r.dueMs;
        }
        return byRoot.values();
    });
    const auto personalChanged = [this] { m_activity->personalThreadsChanged(); };
    connect(m_followUps.get(), &FollowUpController::changed, this, personalChanged);
    connect(m_savedMessages.get(), &SavedMessagesController::changed, this, personalChanged);
    connect(m_reminders.get(), &RemindersController::changed, this, personalChanged);
    m_reminders->setPreviewPolicy(
        [this](const QString &roomId) { return noticePreviewFor(roomId); });
    connect(m_reminders.get(), &RemindersController::notify, this,
            [this](const QString &title, const QString &body,
                   const QString &roomId, const QString &eventId,
                   const QString &threadRootId) {
        m_notifications->showGeneric(title, body, roomId, {}, true, {}, {},
                                     eventId, threadRootId);
    });
    connect(m_reminders.get(), &RemindersController::snoozeEnded, this,
            [this](const QString &roomId) {
        m_notifications->releaseHeld(QStringLiteral("snooze:") + roomId);
    });
    m_notifications->setHoldCheck(
        [this](const QString &roomId, bool direct, bool mention,
               const QString &accountUserId) -> QString {
        if (accountUserId.isEmpty() && m_reminders->isSnoozed(roomId))
            return QStringLiteral("snooze:") + roomId;
        // Focus mode pauses message cards only; calls and generic notices
        // (security prompts) never consult this check.
        if (m_settings->focusMode())
            return QStringLiteral("focus:") + accountUserId;
        if (m_quietHoursActive
            && !quiethours::lets(quietScheduleOf(*m_settings), roomId, direct,
                                 mention))
            return QStringLiteral("quiet:") + accountUserId;
        return {};
    });
    // Only the user switching Focus mode off, never an account switch: with no
    // snapshot (Focus mode was already on at startup) Focus mode itself hid the
    // lists, so leaving it shows them. Emitted before focusModeChanged.
    connect(m_settings.get(), &SettingsManager::focusModeToggled, this,
            [this](bool on) {
        if (on || m_focusPanelsPrior.valid)
            return;
        m_settings->setRoomListVisible(true);
        m_settings->setSpacesRailVisible(true);
    });
    connect(m_settings.get(), &SettingsManager::focusModeChanged, this,
            [this] {
        if (!m_settings->focusMode()) {
            m_notifications->releaseHeld(QStringLiteral("focus"));
            if (m_focusPanelsPrior.valid) {
                m_settings->setRoomListVisible(
                    m_focusPanelsPrior.roomListVisible);
                m_settings->setSpacesRailVisible(
                    m_focusPanelsPrior.railVisible);
                m_focusPanelsPrior.valid = false;
            }
            return;
        }
        // Snapshot only the first entry, so a switch between two focusing
        // accounts never records the already-hidden panels as the priors.
        if (!m_focusPanelsPrior.valid) {
            m_focusPanelsPrior.valid = true;
            m_focusPanelsPrior.roomListVisible = m_settings->roomListVisible();
            m_focusPanelsPrior.railVisible = m_settings->spacesRailVisible();
        }
        m_settings->setRoomListVisible(false);
        m_settings->setSpacesRailVisible(false);
    });
    m_quietHoursTimer.setInterval(30 * 1000);
    connect(&m_quietHoursTimer, &QTimer::timeout, this,
            &AppController::refreshQuietHours);
    connect(m_settings.get(), &SettingsManager::quietHoursChanged, this,
            &AppController::refreshQuietHours);
    refreshQuietHours();
    connect(m_notifications.get(), &NotificationManager::messageDelivered,
            this, [this](const QString &, bool) { alertMainWindow(); });
    m_notifications->setAvatarProvider(
        [this](const QString &mxc, bool request) {
            if (request)
                m_mediaBridge->avatarSource(mxc, 64);
            return m_mediaBridge->cachedAvatarImage(mxc);
        },
        [this](const QString &mxc) {
            return !m_mediaBridge->avatarFailureCategory(mxc).isEmpty();
        });
    connect(m_mediaBridge.get(), &MediaBridge::mediaCached,
            m_notifications.get(),
            [this](const QString &cacheKey) {
                if (cacheKey.startsWith(QLatin1String("mxc:")))
                    m_notifications->avatarCacheChanged();
            });

    primaryPane()->composer()->setEmoticonSearch(
        [this](const QString &prefix, int limit) {
            m_stickers->refreshIfStale();
            return m_stickers->findEmoticons(prefix, limit);
        });
    primaryPane()->composer()->setEmoticonResolver([this](const QString &shortcode) {
        return m_stickers->uniqueEmoticonUrl(shortcode);
    });
    primaryPane()->composer()->setUnicodeEmojiSearch(
        [this](const QString &prefix, int limit) {
            return m_emojiCatalog->completionsForPrefix(prefix, limit);
        });
    primaryPane()->composer()->setUnicodeShortcodeResolver([this](const QString &code) {
        return m_emojiCatalog->emojiForShortcode(code);
    });
    primaryPane()->composer()->setUnicodeEmojiUseRecorder([this](const QString &emoji) {
        m_emojiCatalog->recordUse(emoji);
    });
    connect(m_settings.get(), &SettingsManager::emojiShortcodeAutoConvertChanged,
            this, [this] {
                primaryPane()->composer()->setEmojiAutoConvertEnabled(
                    m_settings->emojiShortcodeAutoConvert());
            });
    primaryPane()->composer()->setEmojiAutoConvertEnabled(
        m_settings->emojiShortcodeAutoConvert());
    primaryPane()->composer()->setThreadDraftKey([this] {
        return MatrixClient::threadTimelineId(primaryPane()->thread()->roomId(),
                                              primaryPane()->thread()->rootEventId());
    });
    primaryPane()->thread()->setOutgoingEmoji([this](QString &body, QVariantMap &spec) {
        primaryPane()->composer()->applyOutgoingEmoji(body, spec);
    });
    const auto inlineAspect = MessageHtml::rememberingAspect(
        [this](const QString &source) { return m_mediaBridge->cachedImageSize(source); });
    const auto inlineResolver = [this](const QString &mxc) {
        return m_mediaBridge->mxcImageSource(mxc, 64);
    };
    for (TimelineModel *model : { primaryPane()->timeline(), primaryPane()->thread()->model() }) {
        model->setInlineImageAspect(inlineAspect);
        model->setInlineImageResolver(inlineResolver);
    }
    connect(m_mediaBridge.get(), &MediaBridge::mediaCached,
            primaryPane()->timeline(),
            [this](const QString &) {
                primaryPane()->timeline()->notifyInlineImagesChanged();
                primaryPane()->thread()->model()->notifyInlineImagesChanged();
            });
    connect(m_mediaBridge.get(), &MediaBridge::mediaFetchFailed,
            m_notifications.get(),
            [this](const QString &cacheKey, const QString &) {
                if (cacheKey.startsWith(QLatin1String("mxc:")))
                    m_notifications->avatarCacheChanged();
            });
    m_playback     = std::make_unique<MediaPlaybackController>(this);
    m_voicePlayback = std::make_unique<VoicePlaybackController>(this);
    m_voicePlayback->setMediaBridge(m_mediaBridge.get());
    m_voicePlayback->setAudibility(m_playback.get());
    m_voicePlayback->setSettings(m_settings.get());
    m_voicePlayback->setRoomNameResolver([this](const QString &roomId) {
        return m_allRooms
            ? m_allRooms->findRoom(roomId).value(QStringLiteral("name"))
                  .toString()
            : QString();
    });
    m_sharedPlayback = std::make_unique<SharedPlaybackController>(this);
    m_sharedPlaybackPlayer = std::make_unique<SharedPlaybackPlayer>(this);
    m_sharedPlaybackPlayer->setMediaBridge(m_mediaBridge.get());
    m_sharedPlaybackPlayer->setAudibility(m_playback.get());
    m_sharedPlaybackPlayer->setSharedPlayback(m_sharedPlayback.get());
    connect(m_mediaBridge.get(), &MediaBridge::eventMediaInvalidated, this,
            [this](const QString &roomId, const QString &eventId) {
                if (!m_sharedPlayback || !m_sharedPlaybackPlayer)
                    return;
                if (m_sharedPlayback->roomId() == roomId
                    && m_sharedPlayback->sourceEventId() == eventId) {
                    m_sharedPlaybackPlayer->handleSourceInvalidated(
                        QStringLiteral("redacted"));
                }
            });
    connect(m_client.get(), &MatrixClient::eventRedacted, this,
            [this](const QString &roomId, const QString &eventId) {
                if (!m_sharedPlayback)
                    return;
                if (m_sharedPlayback->roomId() == roomId
                    && m_sharedPlayback->sessionId() == eventId) {
                    m_sharedPlayback->handleSessionInvalidated();
                } else if (m_sharedPlayback->roomId() == roomId
                           && !m_sharedPlayback->sourceEventId().isEmpty()
                           && m_sharedPlayback->sourceEventId() == eventId) {
                    m_sharedPlayback->sourceFailed(
                        m_sharedPlayback->sessionGeneration(),
                        QStringLiteral("redacted"));
                }
            });
    connect(m_client.get(), &MatrixClient::eventChangedAt, this,
            [this](const QString &timelineId, int, const TimelineEvent &event) {
                if (!m_sharedPlayback || !m_sharedPlaybackPlayer
                    || MatrixClient::isContextTimelineId(timelineId))
                    return;
                const QString remoteSource = m_remotePlaybackInvitation
                                               .value(QStringLiteral(
                                                   "sourceEventId"))
                                               .toString();
                if (!remoteSource.isEmpty()
                    && (event.eventId == remoteSource
                        || event.replacesEventId == remoteSource))
                    Q_EMIT sharedPlaybackInvitationChanged();
                const QString source = m_sharedPlayback->sourceEventId();
                const QString roomId = MatrixClient::threadTimelineRoomId(timelineId);
                if (source.isEmpty() || roomId != m_sharedPlayback->roomId()
                    || (event.eventId != source
                        && event.replacesEventId != source))
                    return;
                if (event.redacted) {
                    m_sharedPlaybackPlayer->handleSourceInvalidated(
                        QStringLiteral("redacted"));
                } else if (event.edited) {
                    m_sharedPlaybackPlayer->handleSourceInvalidated(
                        QStringLiteral("edited"));
                }
            });
    connect(m_client.get(), &MatrixClient::productEventFinished, this,
            [this](quint64 opId, int kind, const QString &roomId,
                   const QString &, const QString &sessionId, quint64,
                   bool ok, bool shared, const QString &stage,
                   const QString &eventId, const QString &) {
                Q_UNUSED(stage);
                if (kind
                        != int(MatrixClient::ProductEventKind::PlaybackSession)
                    || opId == 0 || opId != m_sharedPlaybackStartOpId)
                    return;
                m_sharedPlaybackStartOpId = 0;
                if (!ok || !shared || eventId.isEmpty()) {
                    m_sharedPlaybackPendingSource.clear();
                    m_sharedPlaybackPendingRoomId.clear();
                    m_sharedPlaybackPendingEventId.clear();
                    return;
                }
                const QString session = sessionId.isEmpty() ? eventId
                                                            : sessionId;
                m_sharedPlaybackInvitation = {
                    { QStringLiteral("roomId"),
                      m_sharedPlaybackPendingRoomId.isEmpty()
                          ? roomId : m_sharedPlaybackPendingRoomId },
                    { QStringLiteral("sessionId"), session },
                    { QStringLiteral("sourceEventId"),
                      m_sharedPlaybackPendingEventId },
                    { QStringLiteral("sourceRevision"),
                      m_sharedPlaybackPendingSource.value(
                          QStringLiteral("revision")) },
                    { QStringLiteral("accountId"),
                      m_sharedPlayback->accountId() },
                    { QStringLiteral("source"),
                      m_sharedPlaybackPendingSource },
                };
                m_sharedPlaybackPendingSource.clear();
                m_sharedPlaybackPendingRoomId.clear();
                m_sharedPlaybackPendingEventId.clear();
                Q_EMIT sharedPlaybackInvitationChanged();
            });
    connect(m_sharedPlayback.get(),
            &SharedPlaybackController::subscriptionRequested, this,
            [this](const QString &roomId, const QString &sessionId) {
                if (!m_client || !m_client->supportsProductEvents())
                    return;
                const quint64 generation =
                    m_client->subscribeProductEvents(roomId, QString(),
                                                     sessionId);
                m_playbackDiscoveryGeneration = 0;
                m_playbackDiscoveryRoomId.clear();
                m_sharedPlayback->setViewGeneration(generation);
            });
    connect(m_sharedPlayback.get(),
            &SharedPlaybackController::subscriptionReleased, this,
            [this](quint64 generation) {
                if (m_client && generation != 0)
                    m_client->unsubscribeProductEvents(generation);
                subscribePlaybackDiscovery();
            });
    connect(m_sharedPlayback.get(), &SharedPlaybackController::sampleRequested,
            this,
            [this](const QString &roomId, const QString &sessionId,
                   const QString &sourceRevision, quint64 clock,
                   const QString &controlId, const QString &nonce,
                   const QString &transactionId) {
                if (!m_client || !m_client->supportsProductEvents())
                    return;
                m_client->sendPlaybackControl(
                    roomId, sessionId,
                    MatrixClient::PlaybackControlKind::RequestSample, clock,
                    controlId, sourceRevision, 0, false, 1000, 0, nonce,
                    transactionId, m_sharedPlayback->viewGeneration());
            });
    connect(m_client.get(), &MatrixClient::productEventReceived, this,
            [this](int kind, const QString &roomId, const QString &,
                   const QString &sessionId, const QString &eventId,
                   const QString &senderId, const QVariantMap &content,
                   quint64 viewGeneration) {
                if (kind == int(MatrixClient::ProductEventKind::PlaybackSession)) {
                    handleRemotePlaybackSession(roomId, sessionId, senderId,
                                                content);
                    return;
                }
                if (kind != int(MatrixClient::ProductEventKind::Playback))
                    return;
                if (content.value(QStringLiteral("kind")).toString()
                        == QLatin1String("end")
                    && !m_remotePlaybackInvitation.isEmpty()
                    && m_remotePlaybackInvitation
                               .value(QStringLiteral("sessionId"))
                               .toString()
                           == sessionId
                    && content.value(QStringLiteral("source_revision"))
                               .toString()
                           == m_remotePlaybackInvitation
                                  .value(QStringLiteral("sourceRevision"))
                                  .toString()) {
                    m_remotePlaybackInvitation.clear();
                    m_remotePlaybackReceivedMs = 0;
                    Q_EMIT sharedPlaybackInvitationChanged();
                }
                m_sharedPlayback->handlePlaybackEvent(
                    roomId, sessionId, eventId, senderId, content, false,
                    false, viewGeneration);
            });
    connect(this, &AppController::currentRoomIdChanged, this, [this] {
        if (!m_remotePlaybackInvitation.isEmpty()
            && m_remotePlaybackInvitation
                       .value(QStringLiteral("roomId"))
                       .toString()
                   != currentRoomId()) {
            m_remotePlaybackInvitation.clear();
            m_remotePlaybackReceivedMs = 0;
        }
        subscribePlaybackDiscovery();
        if (m_invitationSeekabilityConnection)
            disconnect(m_invitationSeekabilityConnection);
        if (m_invitationThreadSeekabilityConnection)
            disconnect(m_invitationThreadSeekabilityConnection);
        const auto refreshForSource = [this](const QString &eventId) {
            const QString remoteSource = m_remotePlaybackInvitation
                                             .value(QStringLiteral(
                                                 "sourceEventId"))
                                             .toString();
            if (!remoteSource.isEmpty() && eventId == remoteSource)
                Q_EMIT sharedPlaybackInvitationChanged();
        };
        if (TimelineModel *model = timeline()) {
            m_invitationSeekabilityConnection = connect(
                model, &TimelineModel::sharedPlaybackSeekabilityRecorded,
                this, refreshForSource);
        }
        if (focusedPane() && focusedPane()->thread()) {
            m_invitationThreadSeekabilityConnection = connect(
                focusedPane()->thread()->model(),
                &TimelineModel::sharedPlaybackSeekabilityRecorded, this,
                refreshForSource);
        }
        Q_EMIT sharedPlaybackInvitationChanged();
    });
    connect(m_client.get(), &MatrixClient::loginSucceeded, this,
            [this](const QString &userId) {
                m_sharedPlayback->setAccount(userId, 1);
                m_sharedPlaybackPlayer->setAccount(userId, 1);
            });
    connect(m_client.get(), &MatrixClient::loggedOut, this, [this] {
        m_sharedPlayback->setAccount(QString(), 0);
        m_sharedPlaybackPlayer->setAccount(QString(), 0);
        clearSharedPlaybackPending();
    });
    connect(this, &AppController::accountSwitchingChanged, this, [this] {
        if (!m_accountSwitching)
            return;
        clearSharedPlaybackInvitation();
        clearSharedPlaybackPending();
        if (m_sharedPlaybackPlayer)
            m_sharedPlaybackPlayer->unload();
        if (m_sharedPlayback)
            m_sharedPlayback->leave();
    });
    connect(m_client.get(), &MatrixClient::roomMembershipLost, this,
            [this](const QString &roomId, const QString &, const QString &) {
                if (m_sharedPlayback->roomId() == roomId)
                    m_sharedPlayback->handleMembershipLost();
            });
    connect(m_client.get(), &MatrixClient::connectionStateChanged, this,
            [this](MatrixClient::ConnectionState state) {
                if (state == MatrixClient::Disconnected
                    || state == MatrixClient::Offline
                    || state == MatrixClient::Error) {
                    m_sharedPlayback->handleDisconnected();
                } else if (state == MatrixClient::Syncing) {
                    m_sharedPlayback->handleReconnected();
                }
            });
    m_document = std::make_unique<DocumentController>(this);
    m_document->setClient(m_client.get());
    connect(m_client.get(), &MatrixClient::loggedOut, this, [this] {
        m_document->handleAccountRetired();
    });
    m_mpris = std::make_unique<MprisServer>(m_voicePlayback.get());
    connect(m_mpris.get(), &MprisServer::raiseRequested, this,
            &AppController::trayShowRequested);
    m_mpris->setPreviewPolicy([this](const QString &roomId) {
        if (m_appLock && m_appLock->locked())
            return notices::kPreviewPrivate;
        return noticePreviewFor(roomId);
    });
    connect(m_settings.get(), &SettingsManager::notificationPreviewChanged,
            m_mpris.get(), &MprisServer::refreshMetadata);
    connect(m_settings.get(),
            &SettingsManager::notificationPreviewEncryptedChanged,
            m_mpris.get(), &MprisServer::refreshMetadata);
    // A reader back at the live edge, or a window losing focus, adds no rows.
    connect(primaryPane()->readReceipts(), &ReadReceiptCoordinator::inputsChanged, this,
            &AppController::armIdleLiveTrim);
    m_linkPreviews = std::make_unique<LinkPreviewController>(this);
    m_mediaBridge->setLinkMediaResolver([this](const QString &mediaKey) {
        return m_linkPreviews ? m_linkPreviews->resolveLinkMedia(mediaKey)
                              : QVariantMap{};
    });
    m_gifTransport = std::make_unique<MatrixGifTransport>(this);
    m_gif          = std::make_unique<GifSearchController>(this);
    m_gif->setTransport(m_gifTransport.get());
    m_gifSend      = std::make_unique<GifSendController>(this);
    m_stickers     = std::make_unique<StickerPackManager>(this);
    m_stickers->setLocalStatePath([] {
        const QSettings settings;
        const QFileInfo file(settings.fileName());
        const QString dir = file.isAbsolute() && QFileInfo(file.absolutePath()).isDir()
            ? file.absolutePath()
            : QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation);
        return dir + QStringLiteral("/image-packs-local.ini");
    }());
    m_stickers->setPrivateMediaFetch([this](const QString &mediaKey) {
        m_mediaBridge->fetchFullForStar(mediaKey);
    });
    connect(m_mediaBridge.get(), &MediaBridge::mediaBytesForStar, m_stickers.get(),
            [this](const QString &mediaKey, bool ok, const QByteArray &bytes,
                   const QString &) {
                m_stickers->onPrivateMediaBytes(mediaKey, ok, bytes);
            });
    primaryPane()->composer()->setCustomEmojiUseRecorder([this](const QVariantMap &row) {
        m_stickers->recordCustomUse(row);
    });
    m_gifSend->setRecentModel(m_gif->recent());
    m_gifSend->setLocalGifReader([this](const QString &hash) {
        return m_gif->starredStore()->readBytes(hash);
    });
    connect(m_mediaBridge.get(), &MediaBridge::mediaBytesForStar, this,
            [this](const QString &mediaKey, bool ok, const QByteArray &bytes,
                   const QString &category) {
        // Only keys this account asked to star or copy. The fetch is shared
        // with ForwardController, and writing every forwarded image into the
        // on-disk saved-media store would persist decrypted media nobody
        // chose to keep. The bridge dedups in-flight fetches by key, so one
        // signal may have to service both a copy and a star claim: no early
        // return between the two branches.
        const QList<quint64> copyRequests =
            m_pendingCopyRequests.values(mediaKey);
        m_pendingCopyRequests.remove(mediaKey);
        const bool wasStar = m_pendingStarKeys.remove(mediaKey);
        if (!copyRequests.isEmpty())
            copyImageBytesToClipboard(copyRequests, ok, bytes, category);
        if (!wasStar)
            return;
        if (ok)
            m_gif->starredStore()->starBytes(mediaKey, bytes);
        else
            m_gif->starredStore()->reportFetchFailed(mediaKey, category);
    });
    connect(m_mediaBridge.get(), &MediaBridge::videoDimensionsLearned, this,
            [this](const QString &mediaKey, int width, int height) {
        if (m_settings)
            m_settings->setKnownVideoDimensions(mediaKey, width, height);
    });
    connect(m_mediaBridge.get(), &MediaBridge::playableSizeLearned, this,
            [this](const QString &mediaKey, qint64 bytes) {
        if (m_settings)
            m_settings->setKnownMediaSizeBytes(mediaKey, bytes);
    });

    m_gif->setRating(m_settings->gifSafeSearch());
    m_gif->setActiveProvider(m_settings->gifPreferredProvider());
    m_gif->recent()->setRecordingEnabled(m_settings->storeRecentGifs());
    connect(m_settings.get(), &SettingsManager::gifSafeSearchChanged, this,
            [this] { m_gif->setRating(m_settings->gifSafeSearch()); });
    connect(m_settings.get(), &SettingsManager::gifPreferredProviderChanged, this,
            [this] { m_gif->setActiveProvider(m_settings->gifPreferredProvider()); });
    connect(m_settings.get(), &SettingsManager::storeRecentGifsChanged, this,
            [this] {
                m_gif->recent()->setRecordingEnabled(m_settings->storeRecentGifs());
            });
    connect(m_settings.get(),
            &SettingsManager::verificationWarningDismissedChanged, this,
            [this] { Q_EMIT sessionVerificationWarningChanged(); });
    connect(this, &AppController::securityStateChanged, this,
            [this] { Q_EMIT sessionVerificationWarningChanged(); });

    m_crypto->setBackendName(backendName());

    connect(m_client.get(), &MatrixClient::typingChanged, this,
            [this](const QString &roomId) {
        if (!m_presence || MatrixClient::isThreadTimelineId(roomId))
            return;
        const QStringList typists = m_client->typingUsersFor(roomId);
        for (const QString &userId : typists)
            m_presence->noteTyping(userId);
    });

    connect(m_client.get(), &MatrixClient::eventAppended, this,
            &AppController::handleLiveEvent);
    connect(m_client.get(), &MatrixClient::liveEventObserved, this,
            &AppController::handleLiveEvent);
    connect(m_client.get(), &MatrixClient::callSignalReceived, this,
            [this](const CallSignal &signal) {
        if (signal.kind != CallSignal::Kind::RtcNotification || signal.own
            || signal.eventId.isEmpty())
            return;
        if (m_callVideoIntent.size() >= 16)
            m_callVideoIntent.clear();
        m_callVideoIntent.insert(
            signal.eventId,
            signal.callIntent.compare(QLatin1String("video"),
                                      Qt::CaseInsensitive) == 0);
    });
    connect(m_client.get(), &MatrixClient::eventDecrypted, this,
            [this](const QString &composedRoomId, const TimelineEvent &event) {
        if (MatrixClient::isContextTimelineId(composedRoomId))
            return;
        const bool fromThread = MatrixClient::isThreadTimelineId(composedRoomId);
        const QString roomId = fromThread
            ? MatrixClient::threadTimelineRoomId(composedRoomId)
            : composedRoomId;
        if (roomId.isEmpty() || event.eventId.isEmpty())
            return;
        NotificationManager::Context context =
            notificationContextFor(roomId, event, fromThread);
        if (m_sessionPool)
            context.accountLabel =
                liveAccountLabel(m_settings->activeAccountUserId());
        m_notifications->processDecrypted(event, context);
    });
    connect(m_client.get(), &MatrixClient::eventChangedAt, this,
            [this](const QString &timelineId, int, TimelineEvent event) {
        if (MatrixClient::isContextTimelineId(timelineId))
            return;
        const bool fromThread = MatrixClient::isThreadTimelineId(timelineId);
        const QString roomId = MatrixClient::threadTimelineRoomId(timelineId);
        event.roomId = roomId;
        if (fromThread && event.threadRootId.isEmpty())
            event.threadRootId = MatrixClient::threadTimelineRootId(timelineId);
        m_notifications->processUpdated(
            event, notificationContextFor(roomId, event, fromThread));
    });
    connect(m_client.get(), &MatrixClient::eventRedacted, this,
            [this](const QString &, const QString &eventId) {
        if (!eventId.isEmpty())
            m_notifications->withdrawEvent(eventId);
    });
    connect(m_client.get(), &MatrixClient::roomHighlightsUnnotified, this,
            [this](const QString &roomId, int count) {
        if (roomId.isEmpty() || MatrixClient::isThreadTimelineId(roomId))
            return;
        const bool muted = m_settings->roomNotificationMode(roomId)
            == static_cast<int>(NotificationManager::Muted);
        const bool visible = roomId == m_currentRoomId && m_activeRoomAtLatest;
        if (!notices::highlightSummaryAllowed(
                m_settings->notificationsEnabled(), m_client->initialSyncDone(),
                muted, visible, masterMuteIsOn(), count))
            return;
        const int preview = noticePreviewFor(roomId);
        const RoomInfo info = m_client->roomInfo(roomId);
        m_notifications->showGeneric(
            tr("New mentions"),
            notices::highlightSummaryBody(preview, count, info.name),
            roomId,
            notices::showsRoomAvatar(preview)
                ? m_roomList->findRoom(roomId)
                      .value(QStringLiteral("avatarUrl")).toString()
                : QString(),
            m_settings->notificationSound() != 0,
            notices::highlightSummaryKey(roomId));
    });
    connect(m_notifications.get(), &NotificationManager::openRequested, this,
            [this](const QString &roomId, const QString &eventId,
                   const QString &threadRootId) {
        if (m_claimedOpen) {
            const ClaimedOpen claimed = *std::exchange(m_claimedOpen,
                                                       std::nullopt);
            if (claimed.roomId == roomId && claimed.eventId == eventId
                && claimed.threadRootId == threadRootId)
                return;
        }
        routeNotificationOpen(roomId, eventId, threadRootId);
    });
    auto *actionQueue = new NotificationActionQueue(this);
    actionQueue->setObjectName(QStringLiteral("notificationActionQueue"));
    actionQueue->rememberSaved(m_settings->savedAccountUserIds());
    const auto tellActionFailed = [this](const QString &accountUserId) {
        notificationActionIsForCurrentAccount(accountUserId);
    };
    const auto failAction = [this, tellActionFailed](
                                const NotificationAction &action) {
        if (action.releaseTicket != 0
            && m_liveSwitchTicket == action.releaseTicket
            && m_liveSwitchTarget == action.accountUserId)
            cancelLiveSwitchRelease();
        tellActionFailed(action.accountUserId);
    };
    const auto performAction = [this](const NotificationAction &action) {
        if (!m_client || action.accountUserId != m_client->currentUserId())
            return false;
        if (action.kind == NotificationAction::Kind::MarkRead) {
            if (m_roomList)
                m_roomList->markRoomRead(action.roomId);
            m_notifications->closeRoomNotifications(action.roomId);
            return true;
        }
        if (action.roomId.isEmpty() || action.text.isEmpty())
            return false;
        if (!action.threadRootId.isEmpty())
            m_client->sendThreadReply(action.roomId, action.threadRootId,
                                      action.text);
        else
            m_client->sendTextMessage(action.roomId, action.text);
        if (m_roomList)
            m_roomList->markRoomRead(action.roomId);
        m_notifications->closeRoomNotifications(action.roomId);
        qCInfo(lcApp) << "notification reply sent"
                      << "thread=" << !action.threadRootId.isEmpty();
        return true;
    };
    const auto pumpActions = [this, actionQueue, failAction, performAction] {
        if (!m_client || !m_settings)
            return;
        while (!actionQueue->actions().isEmpty()) {
            const NotificationAction action = actionQueue->actions().first();
            const QVariantMap record =
                m_settings->accountRecord(action.accountUserId);
            const bool savedNow = !record.isEmpty();
            const bool wasSaved = actionQueue->wasSaved(action.accountUserId);
            if (action.invalidated
                || (savedNow
                    && record.value(QStringLiteral("deviceId")).toString()
                           != action.deviceId)) {
                actionQueue->drop(0);
                failAction(action);
                continue;
            }
            if (!savedNow && (wasSaved
                              || action.accountUserId != m_client->currentUserId())) {
                actionQueue->drop(0);
                failAction(action);
                continue;
            }
            // A backend that never persisted a record (the mock, a legacy
            // session) still owns the live current account.
            const bool legacyCurrent = !savedNow && !wasSaved;
            if (action.accountUserId == m_client->currentUserId()) {
                if (m_accountSwitching || !m_client->isLoggedIn()
                    || (!legacyCurrent
                        && m_settings->activeAccountUserId()
                               != action.accountUserId)
                    || m_client->roomInfo(action.roomId).id.isEmpty())
                    return;
                actionQueue->drop(0);
                if (!performAction(action))
                    failAction(action);
                continue;
            }
            if (m_liveAccountsStopping)
                return;
            if (action.attempted) {
                if (m_accountSwitching || !m_liveSwitchTarget.isEmpty()
                    || !m_queuedSwitchTarget.isEmpty())
                    return;
                actionQueue->drop(0);
                failAction(action);
                continue;
            }
            actionQueue->actions().first().attempted = true;
            const quint64 previousTicket = m_liveSwitchTicket;
            switchToAccount(action.accountUserId);
            if (m_liveSwitchTicket != 0 && m_liveSwitchTicket != previousTicket
                && m_liveSwitchTarget == action.accountUserId
                && !actionQueue->actions().isEmpty()
                && actionQueue->actions().first().accountUserId == action.accountUserId)
                actionQueue->actions().first().releaseTicket = m_liveSwitchTicket;
            if (m_accountSwitching || !m_liveSwitchTarget.isEmpty()
                || !m_queuedSwitchTarget.isEmpty())
                return;
        }
    };
    actionQueue->setHandlers(pumpActions, failAction);
    connect(this, &AppController::accountSwitchingChanged, actionQueue,
            [actionQueue] { actionQueue->pumpNow(); });
    connect(m_auth.get(), &AuthManager::loginSucceeded, actionQueue,
            [actionQueue] { actionQueue->pumpNow(); });
    connect(m_settings.get(), &SettingsManager::accountsChanged, actionQueue,
            [this, actionQueue] {
                actionQueue->rememberSaved(m_settings->savedAccountUserIds());
                // Record loss invalidates actions even while the queue head waits.
                for (NotificationAction &action : actionQueue->actions()) {
                    const QVariantMap record =
                        m_settings->accountRecord(action.accountUserId);
                    if ((record.isEmpty()
                         && actionQueue->wasSaved(action.accountUserId))
                        || (!record.isEmpty()
                            && record.value(QStringLiteral("deviceId")).toString()
                                   != action.deviceId))
                        action.invalidated = true;
                }
                actionQueue->pumpNow();
            });
    connect(m_client.get(), &MatrixClient::roomsChanged, actionQueue,
            [actionQueue] { actionQueue->pumpNow(); });
    connect(this, &AppController::liveAccountsActiveChanged, actionQueue,
            [actionQueue] { actionQueue->pumpNow(); });
    connect(m_notifications.get(), &NotificationManager::openRequestedForAccount,
            this, [this](const QString &accountUserId, const QString &roomId,
                         const QString &eventId, const QString &threadRootId) {
        if (m_appLock && m_appLock->locked()) {
            m_appLock->setPendingActivation(accountUserId, roomId, eventId, threadRootId);
            Q_EMIT trayShowRequested();
            return;
        }
        if (!accountUserId.isEmpty()
            && (accountUserId != m_settings->activeAccountUserId()
                || m_accountSwitching || !m_client->isLoggedIn()
                || accountUserId != m_client->currentUserId())) {
            qCInfo(lcApp) << "notification open for another account acct="
                          << matrix::app_data::safeUserSlug(accountUserId);
            claimAccountBoundOpen(accountUserId, roomId, eventId,
                                  threadRootId);
        }
    });
    // A notification card outlives the account that raised it: run the action
    // through that account, never through whichever account is in front.
    connect(m_notifications.get(), &NotificationManager::markReadRequested,
            this, [this, actionQueue, tellActionFailed](
                      const QString &accountUserId, const QString &roomId,
                      const QString &eventId) {
        if (roomId.isEmpty())
            return;
        if (accountUserId.isEmpty()) {
            tellActionFailed(accountUserId);
            return;
        }
        NotificationAction action;
        action.kind = NotificationAction::Kind::MarkRead;
        action.accountUserId = accountUserId;
        action.roomId = roomId;
        action.eventId = eventId;
        action.deviceId =
            m_settings->accountRecord(accountUserId)
                .value(QStringLiteral("deviceId")).toString();
        if (m_settings->hasSavedAccount(accountUserId))
            actionQueue->rememberSaved(QStringList{ accountUserId });
        actionQueue->add(action, m_parkedOpenTimeoutMs);
    });
    connect(m_notifications.get(), &NotificationManager::replyRequested, this,
            [this, actionQueue, tellActionFailed](
                const QString &accountUserId, const QString &roomId,
                const QString &threadRootId, const QString &text) {
        if (roomId.isEmpty() || text.isEmpty())
            return;
        if (accountUserId.isEmpty()) {
            tellActionFailed(accountUserId);
            return;
        }
        NotificationAction action;
        action.kind = NotificationAction::Kind::Reply;
        action.accountUserId = accountUserId;
        action.roomId = roomId;
        action.threadRootId = threadRootId;
        action.text = text;
        action.deviceId =
            m_settings->accountRecord(accountUserId)
                .value(QStringLiteral("deviceId")).toString();
        if (m_settings->hasSavedAccount(accountUserId))
            actionQueue->rememberSaved(QStringList{ accountUserId });
        actionQueue->add(action, m_parkedOpenTimeoutMs);
    });
    connect(m_client.get(), &MatrixClient::roomNotificationModeChanged, this,
            [this](const QString &roomId, int mode, bool userDefined) {
        const bool retrying = m_notificationModeRetryReads.remove(roomId);
        const bool writing = m_notificationModeWritesInFlight.contains(roomId);
        const bool unsynced = m_settings->roomNotificationModeUnsynced(roomId);
        const int local = m_settings->roomNotificationMode(roomId);
        // Before the first sync the SDK may still hold its fallback rule set,
        // which reads as "no rule" everywhere.
        const bool rulesKnown = m_client->initialSyncDone();
        if (userDefined && rulesKnown && mode >= 0 && mode <= 2
            && (!writing || mode == local))
            m_notificationModeServerSeen.insert(roomId, mode);
        else if (!userDefined && rulesKnown && !writing)
            m_notificationModeServerSeen.insert(roomId, 3);
        const int sentModes = m_notificationModeSentModes.value(roomId);
        if (userDefined && rulesKnown && mode >= 0 && mode <= 2 && mode != local
            && (sentModes & (1 << mode))) {
            m_notificationModeServerSeen.insert(roomId, mode);
            if (writing)
                m_notificationModeWritesInFlight.insert(roomId, mode);
            else if (unsynced)
                m_settings->setRoomNotificationModeUnsynced(roomId, true, mode);
        }
        if (retrying)
            m_notificationModeSentModes.remove(roomId);
        if (!userDefined) {
            if (unsynced) {
                if (!retrying || !rulesKnown || writing)
                    return;
                if (local == 3) {
                    m_settings->setRoomNotificationModeUnsynced(roomId, false);
                    Q_EMIT roomNotificationModeSyncStateChanged(roomId);
                    return;
                }
                const int base = m_settings->roomNotificationModeUnsyncedBase(roomId);
                if (base == 1 || base == 2) {
                    adoptServerNotificationMode(roomId, 3);
                    return;
                }
                sendRoomNotificationMode(roomId, local);
                return;
            }
            if (writing || !rulesKnown
                || m_settings->roomNotificationModeDeviceOnly(roomId))
                return;
            m_settings->setRoomNotificationMode(roomId, 3);
            return;
        }
        if (mode < 0 || mode > 2)
            return;
        if (mode == local) {
            m_notificationModeWritesInFlight.remove(roomId);
            m_notificationModeSentModes.remove(roomId);
            if (unsynced) {
                m_settings->setRoomNotificationModeUnsynced(roomId, false);
                Q_EMIT roomNotificationModeSyncStateChanged(roomId);
            }
            return;
        }
        if (unsynced) {
            if (!retrying || !rulesKnown || writing) {
                qCDebug(lcApp) << "room notification report differs while"
                               << "unsynced (kept local value)";
                return;
            }
            const int base = m_settings->roomNotificationModeUnsyncedBase(roomId);
            if (base < 0 || mode == base) {
                sendRoomNotificationMode(roomId, local);
                return;
            }
            adoptServerNotificationMode(roomId, mode);
            return;
        }
        if (writing)
            return;
        m_settings->setRoomNotificationMode(roomId, mode);
    });
    connect(m_client.get(), &MatrixClient::roomNotificationModeCleared, this,
            [this](const QString &roomId) {
        if (m_settings->roomNotificationMode(roomId) != 3) {
            if (m_notificationModeSentModes.value(roomId) & (1 << 3)) {
                m_notificationModeServerSeen.insert(roomId, 3);
                if (m_notificationModeWritesInFlight.contains(roomId))
                    m_notificationModeWritesInFlight.insert(roomId, 3);
                else if (m_settings->roomNotificationModeUnsynced(roomId))
                    m_settings->setRoomNotificationModeUnsynced(roomId, true, 3);
            }
            return;
        }
        m_notificationModeServerSeen.insert(roomId, 3);
        m_notificationModeWritesInFlight.remove(roomId);
        m_notificationModeSentModes.remove(roomId);
        if (!m_settings->roomNotificationModeUnsynced(roomId))
            return;
        m_settings->setRoomNotificationModeUnsynced(roomId, false);
        Q_EMIT roomNotificationModeSyncStateChanged(roomId);
    });
    connect(m_client.get(), &MatrixClient::roomNotificationModeWriteFailed,
            this, [this](const QString &roomId) {
        const int base = m_notificationModeWritesInFlight.value(roomId, -1);
        m_notificationModeWritesInFlight.remove(roomId);
        if (m_settings->roomNotificationModeUnsynced(roomId))
            return;
        m_settings->setRoomNotificationModeUnsynced(roomId, true, base);
        Q_EMIT roomNotificationModeSyncStateChanged(roomId);
    });
    connect(m_client.get(), &MatrixClient::loggedOut, this,
            [this] {
                // Close the starred-GIF store on every session detach,
                // including a plain switch: onLoggedOut() returns early while
                // switching, so the picker would otherwise show the outgoing
                // account's rows until the next login. Deletion is separate
                // (onLoggedOut() and removeAccount()).
                m_gif->closeStarredStore();
                m_reminders->close();
                m_messageExpiry->close();
                m_followUps->close();
                m_messageSearch->closeSavedSearches();
                m_savedMessages->closeMetaStore();
                m_meetingNotes->close();
                m_roomKnowledge->close();
                m_playback->closeMediaBookmarks();
                m_automation->close();
                m_savedMessages->setReadStatePath({});
                m_notifications->clearPendingFor(QString());
                m_inviteNotices.clear();
                m_inviteNoticeTimer.stop();
                resetSessionNotificationState();
                m_roomHistory.clear();
                if (m_sessionDeviceRenameOp != 0
                    || !m_sessionDeviceRenameError.isEmpty()) {
                    m_sessionDeviceRenameOp = 0;
                    m_sessionDeviceRenameError.clear();
                    Q_EMIT sessionDevicesChanged();
                }
            });
    connect(m_client.get(), &MatrixClient::roomMembersReceived, this,
            [this](quint64, const QString &roomId, const QVariantMap &snapshot) {
                if (!snapshot.value(QStringLiteral("ok")).toBool())
                    m_memberHydratedRooms.remove(roomId);
            });
    connect(m_client.get(), &MatrixClient::roomMembersEvicted, this,
            [this](const QString &roomId) {
                m_memberHydratedRooms.remove(roomId);
            });
    connect(m_client.get(), &MatrixClient::roomBridgesReceived, this,
            [this](quint64, const QString &roomId, bool ok,
                   const QVariantList &bridges) {
                if (!ok) {
                    m_bridgeReadRooms.remove(roomId);
                    return;
                }
                matrix::bridge::AdvertisedBridgeLabel best;
                for (const QVariant &entry : bridges) {
                    const QVariantMap row = entry.toMap();
                    const auto resolved =
                        matrix::bridge::labelForAdvertisedBridge(
                            row.value(QStringLiteral("protocol")).toString(),
                            row.value(QStringLiteral("protocolName")).toString(),
                            row.value(QStringLiteral("network")).toString());
                    if (resolved.label.isEmpty())
                        continue;
                    if (!matrix::bridge::labelForNetworkId(resolved.networkId)
                             .isEmpty()) {
                        best = resolved;
                        break;
                    }
                    if (best.label.isEmpty())
                        best = resolved;
                }
                if (m_roomList)
                    m_roomList->setAdvertisedBridge(roomId, best.networkId,
                                                    best.label);
                if (!best.label.isEmpty() || bridges.isEmpty())
                    {
                    m_bridgeLabels.rememberDeferred(roomId, best.networkId,
                                                    best.label);
                    // Coalesced: one write after the burst of first visits,
                    // not an fsync on the GUI thread for each of them.
                    m_bridgeSaveTimer.start();
                }
            });
    m_bridgeSaveTimer.setSingleShot(true);
    m_bridgeSaveTimer.setInterval(3000);
    connect(&m_bridgeSaveTimer, &QTimer::timeout, this,
            [this] { m_bridgeLabels.flushAsync(); });
    m_inviteNoticeTimer.setSingleShot(true);
    connect(&m_inviteNoticeTimer, &QTimer::timeout, this,
            &AppController::processInviteNotices);
    connect(m_client.get(), &MatrixClient::roomsChanged, this, [this] {
        const auto rooms = m_client->rooms();
        QSet<QString> current;
        QSet<QString> joined;
        for (const auto &room : rooms) {
            if (room.membership == RoomInfo::Joined)
                joined.insert(room.id);
            if (room.membership != RoomInfo::Invited) {
                if (m_inviteNotices.forget(room.id)) {
                    m_activity->inviteResolved(room.id);
                    m_notifications->closeRoomNotifications(room.id);
                }
                if (room.membership == RoomInfo::Left
                    && m_joinedRoomIds.contains(room.id)) {
                    m_notifications->closeRoomNotifications(room.id);
                }
                continue;
            }
            current.insert(room.id);
            m_activity->noteInvite(room);
        }
        for (const auto &room : rooms) {
            if (room.membership != RoomInfo::Joined)
                m_joinedRoomIds.remove(room.id);
        }
        m_joinedRoomIds.unite(joined);
        m_roomTabs->refreshSummaries();
        pruneWorkspaceAfterInitialSync();
        m_inviteNotices.observe(current, m_client->initialSyncDone(),
                                QDateTime::currentMSecsSinceEpoch());
        processInviteNotices();
        if (!m_restoreRoomId.isEmpty()) {
            if (!m_currentRoomId.isEmpty() || m_currentScreen == SettingsScreen) {
                clearRestoreRoom();
            } else {
                const auto wanted = std::find_if(
                    rooms.cbegin(), rooms.cend(), [this](const RoomInfo &room) {
                        return room.id == m_restoreRoomId
                               && room.membership == RoomInfo::Joined;
                    });
                if (wanted != rooms.cend()) {
                    const QString target = std::exchange(m_restoreRoomId, {});
                    const bool focusComposer =
                        std::exchange(m_restoreComposerFocus, false);
                    qCInfo(lcApp) << "reopening the last room for this account";
                    m_workspaceRestoringRoom = true;
                    // A restore must not claim the room for whatever Space
                    // scope happens to be active.
                    const QScopedValueRollback restoring(
                        m_reopeningRestoredRoom, true);
                    openRoom(target);
                    m_workspaceRestoringRoom = false;
                    if (focusComposer) {
                        m_startupComposerFocusRoom = target;
                        scheduleStartupComposerFocus();
                    }
                }
            }
        }
        if (m_currentRoomId.isEmpty())
            return;
        const auto listed = std::find_if(
            rooms.cbegin(), rooms.cend(),
            [this](const RoomInfo &room) { return room.id == m_currentRoomId; });
        if (listed != rooms.cend() && listed->membership != RoomInfo::Left) {
            m_currentRoomListed = true;
        } else if (listed != rooms.cend()) {
            if (!m_panes || !m_panes->paneForRoom(m_currentRoomId))
                closeCurrentRoomNoLongerIn(m_currentRoomId);
        } else if (m_currentRoomListed) {
            // Keyed to this opening and this account: after a switch or a
            // sign-out the next session may open the same id before its own
            // list has loaded, and that is not a room that went away.
            const QString gone = m_currentRoomId;
            const quint64 serial = m_currentRoomOpenSerial;
            const QString account = m_client->currentUserId();
            QTimer::singleShot(InviteNoticeTracker::kGoneGraceMs, this,
                               [this, gone, serial, account] {
                if (m_currentRoomId != gone || !m_client
                    || m_currentRoomOpenSerial != serial
                    || m_client->currentUserId() != account)
                    return;
                const RoomInfo info = m_client->roomInfo(gone);
                if ((info.id.isEmpty() || info.membership == RoomInfo::Left)
                    && (!m_panes || !m_panes->paneForRoom(gone)))
                    closeCurrentRoomNoLongerIn(gone);
            });
        }
    });
    m_trayUnreadCoalesce.setSingleShot(true);
    m_trayUnreadCoalesce.setInterval(0);
    connect(&m_trayUnreadCoalesce, &QTimer::timeout, this,
            &AppController::refreshTrayUnread);
    connect(m_client.get(), &MatrixClient::roomsChanged, this,
            [this] { m_trayUnreadCoalesce.start(); });
    connect(m_client.get(), &MatrixClient::roomUpdated, this,
            [this](const QString &) {
                m_trayUnreadCoalesce.start();
                m_roomTabs->refreshSummaries();
            });
    if (m_settings)
        connect(m_settings.get(), &SettingsManager::roomNotificationModeChanged, this,
                [this](const QString &) { m_trayUnreadCoalesce.start(); });

    m_mediaHistory->setClient(m_client.get());
    m_identityChanges->setClient(m_client.get());
    m_qrLogin->setClient(m_client.get());
    m_policy->setClient(m_client.get());
    m_roomCards->setClient(m_client.get());
    m_pollClose->setClient(m_client.get());
    connect(m_client.get(), &MatrixClient::initialSyncDoneChanged,
            m_pollClose.get(), [this] {
                if (m_client && m_client->initialSyncDone())
                    m_pollClose->reload();
            });
    m_moderationQueue->setClient(m_client.get());
    m_about->setClient(m_client.get());
    applyPrivacyPreferences();
    applyThreadStyle(false);
    applyShowHiddenEvents(false);
    m_spaces->setClient(m_client.get());
    m_threads->setClient(m_client.get());
    m_presence->setClient(m_client.get());
    m_calls->setClient(m_client.get());
    m_rtc->setClient(m_client.get());
    m_groupCall->setClient(m_client.get());
    m_groupCall->setRtcController(m_rtc.get());
    m_rtc->setDeviceTrustResolver(
        [this](const QString &, const QString &deviceId) {
            return m_crypto
                && m_crypto->isOwnDeviceHandoffEligible(deviceId);
        });
    m_groupCall->setHandoffTrustResolver(
        [this](const QString &deviceId) {
            return m_crypto
                && m_crypto->isOwnDeviceHandoffEligible(deviceId);
        });
    // SfuCallController reads the microphone gain and per-participant volumes
    // through the settings; without this every volume control is inert.
    m_groupCall->setSettings(m_settings.get());
    connect(m_groupCall.get(), &SfuCallController::stateChanged, this,
            &AppController::updateCallCaptionContext);
    connect(this, &AppController::errorReported, this,
            [this](const QString &message) {
                m_callNotice.reported(message);
                m_statusError = message;
                const quint64 seq = ++m_statusErrorSeq;
                if (!message.isEmpty())
                    armStatusErrorExpiry(seq);
            });
    connect(m_groupCall.get(), &SfuCallController::callFailed, this,
            [this](const QString &reason) {
                if (const auto report = m_callNotice.failed(reason)) {
                    m_callStatusNotice = *report;
                    Q_EMIT errorReported(*report);
                }
            });
    connect(m_calls.get(), &CallController::sendFailed, this,
            [this](const QString &category) {
                if (m_calls->state() != CallController::State::Inviting)
                    return;
                m_pendingSendCategory = finiteCallCategory(category);
                m_pendingSendRoom = m_calls->activeRoomId();
            });
    connect(m_calls.get(), &CallController::callEnded, this,
            [this](quint64 accountGeneration, quint64 callGeneration,
                   const QString &roomId, const QString &callId, int direction,
                   int reason, bool wasActive) {
                Q_UNUSED(callId);
                const auto endReason =
                    static_cast<CallController::EndReason>(reason);
                const bool outbound =
                    static_cast<CallController::Direction>(direction)
                    == CallController::Direction::Outbound;
                if (outbound) {
                    QString category;
                    bool video = false;
                    if (endReason == CallController::EndReason::SendFailed
                        && m_pendingSendRoom == roomId) {
                        category = std::exchange(m_pendingSendCategory,
                                                 QString{});
                    }
                    if (m_pendingOutboundRoom == roomId) {
                        video = m_pendingOutboundVideo;
                        m_pendingOutboundRoom.clear();
                        m_pendingOutboundVideo = false;
                    }
                    m_pendingSendCategory.clear();
                    m_pendingSendRoom.clear();
                    recordCallResult(accountGeneration, callGeneration, roomId,
                                     endReason, wasActive, category, video);
                }
                m_mediaFailureRoom =
                    endReason == CallController::EndReason::MediaFailed
                    ? roomId : QString{};
                m_mediaFailureOutbound =
                    !m_mediaFailureRoom.isEmpty() && outbound;
            });
    connect(m_calls.get(), &CallController::mediaFailureEnded, this,
            [this](const QString &category, bool wasActive) {
                const QString roomId =
                    std::exchange(m_mediaFailureRoom, QString{});
                const bool outbound =
                    std::exchange(m_mediaFailureOutbound, false);
                if (roomId.isEmpty())
                    return;
                if (!outbound) {
                    // Inbound calls keep the existing visible notice; only an
                    // outbound result owns the in-room notice.
                    if (const auto report = m_callNotice.failed(
                            CallController::mediaFailureNotice(category,
                                                               wasActive))) {
                        m_callStatusNotice = *report;
                        Q_EMIT errorReported(*report);
                    }
                    return;
                }
                auto it = m_callResults.find(roomId);
                if (it == m_callResults.end()
                    || it->reason != CallController::EndReason::MediaFailed) {
                    return;
                }
                it->text = CallController::mediaFailureNotice(category,
                                                              wasActive);
                notifyCallResultChanged();
            });
    connect(m_calls.get(), &CallController::stateChanged, this, [this] {
        if (m_calls->state() == CallController::State::Active)
            withdrawCallFailure();
    });
    connect(this, &AppController::callStartRefused, this,
            [this](const QString &message) { Q_EMIT errorReported(message); });
    connect(m_rtc.get(), &RtcController::membershipRefused, this,
            [this](const QString &roomId) {
                const auto armed = m_legacyFallback.take(roomId);
                if (!armed.fallBack)
                    return;
                const bool withVideo = armed.video;
                if (roomId != m_currentRoomId
                    || (m_settings
                        && m_settings->callFormat()
                            == QLatin1String("matrixrtc"))
                    || (withVideo && !m_calls->videoSupported())
                    || preferredCallLane(roomId) != QLatin1String("legacy")
                    || m_groupCall->active()
                    || (m_calls->state() != CallController::State::Idle
                        && m_calls->state() != CallController::State::Ended)) {
                    return;
                }
                qCInfo(lcApp) << "matrixrtc membership refused; placing the "
                                 "call on the legacy 1:1 lane instead";
                dispatchLegacyCall(roomId, withVideo);
            });
    connect(this, &AppController::currentRoomIdChanged, this, [this] {
        m_legacyFallback.roomChanged();
        const bool callRunning =
            m_groupCall->active() || m_calls->sessionLive();
        if (const auto report = m_callNotice.roomChanged(callRunning))
            Q_EMIT errorReported(*report);
        if (!m_statusErrorOwnNavigation)
            clearStatusError(true);
    });
    connect(m_spaces.get(), &SpaceManager::activeSpaceIdChanged, this, [this] {
        if (!m_statusErrorOwnNavigation)
            clearStatusError(true);
    });
    m_conversationsBusySeen = m_conversations->busy();
    connect(m_conversations.get(), &ConversationController::busyChanged, this,
            [this] {
                const bool busy = m_conversations->busy();
                const bool started = busy && !m_conversationsBusySeen;
                m_conversationsBusySeen = busy;
                if (started)
                    clearStatusError(true);
            });
    m_discoveryBusySeen = m_discovery->busy();
    connect(m_discovery.get(), &RoomDiscoveryController::busyChanged, this,
            [this] {
                const bool busy = m_discovery->busy();
                const bool started = busy && !m_discoveryBusySeen;
                m_discoveryBusySeen = busy;
                if (started)
                    clearStatusError(true);
            });
    connect(m_groupCall.get(), &SfuCallController::stateChanged, this,
            [this] {
                if (m_groupCall->active())
                    m_calls->noteAnsweredByOtherLane(m_groupCall->roomId());
                using Phase = lightning::calls::LegacyFallbackArm::Phase;
                switch (m_groupCall->state()) {
                case SfuCallController::State::Idle:
                    m_legacyFallback.phaseChanged(Phase::Idle);
                    break;
                case SfuCallController::State::Preparing:
                    m_legacyFallback.phaseChanged(Phase::Preparing);
                    break;
                case SfuCallController::State::Failed:
                    m_legacyFallback.phaseChanged(Phase::Failed);
                    break;
                case SfuCallController::State::Ended:
                    m_legacyFallback.phaseChanged(Phase::Ended);
                    break;
                default:
                    m_legacyFallback.phaseChanged(Phase::PastTheGate);
                    break;
                }
            });
    {
        const auto applyCallRoom = [this] {
            QString room;
            if (m_groupCall->active()) {
                room = m_groupCall->roomId();
            } else {
                const CallController::State legacy = m_calls->state();
                if (legacy == CallController::State::Inviting
                    || legacy == CallController::State::Connecting
                    || legacy == CallController::State::Active)
                    room = m_calls->activeRoomId();
            }
            m_roomList->setCallRoomId(room);
            m_spaceChannels->setCallRoomId(room);
        };
        connect(m_groupCall.get(), &SfuCallController::stateChanged,
                m_roomList.get(), applyCallRoom);
        connect(m_calls.get(), &CallController::stateChanged,
                m_roomList.get(), applyCallRoom);
    }
    m_callDevices->setSettings(m_settings.get());
    m_audioTester->setDeviceController(m_callDevices.get());
    m_audioTester->setSettings(m_settings.get());
    {
        const auto updateTesterCallState = [this] {
            const CallController::State legacy = m_calls->state();
            // Ringing holds no media yet; answering re-blocks via Connecting.
            const bool legacyBusy = legacy == CallController::State::Inviting
                || legacy == CallController::State::Connecting
                || legacy == CallController::State::Active;
            m_audioTester->setCallActive(m_groupCall->active() || legacyBusy);
        };
        // The tester is the CONTEXT object, not `this`: it is declared after
        // the call controllers, so it is destroyed BEFORE them, and the group
        // call's destructor emits stateChanged (teardown -> Ended) into a
        // handler that would call setCallActive on a freed tester. A context
        // object disconnects the handler when it dies.
        connect(m_groupCall.get(), &SfuCallController::stateChanged,
                m_audioTester.get(), updateTesterCallState);
        connect(m_calls.get(), &CallController::stateChanged,
                m_audioTester.get(), updateTesterCallState);
    }
    m_callSounds->setSettings(m_settings.get());
    m_callSounds->setGroupCall(m_groupCall.get());
    m_callSounds->setLegacyCalls(m_calls.get());
    m_calls->setSenderIgnoredCheck([this](const QString &userId) {
        return m_moderation && m_moderation->isIgnored(userId);
    });
    m_calls->setRingPolicyCheck([this](const QString &) {
        return !masterMuteIsOn();
    });
    m_calls->setRoomMutedCheck([this](const QString &roomId) {
        return m_settings->roomNotificationMode(roomId)
            == static_cast<int>(NotificationManager::Muted);
    });
    m_calls->setBacklogSuppressed(!m_client->initialSyncDone());
    connect(m_client.get(), &MatrixClient::initialSyncDoneChanged, this,
            [this] {
                m_calls->setBacklogSuppressed(!m_client->initialSyncDone());
                if (m_client->initialSyncDone())
                    m_rtc->discover(m_currentRoomId);
            });
    connect(this, &AppController::currentRoomIdChanged, this, [this] {
        if (!m_client || !m_client->initialSyncDone())
            return;
        if (!m_rtc->discoveryWorthRetrying())
            return;
        m_rtc->discover(m_currentRoomId);
    });

    connect(this, &AppController::currentRoomIdChanged, this, [this] {
        if (m_forward && m_forward->selecting())
            m_forward->cancelSelecting();
        if (m_bulkRedaction)
            m_bulkRedaction->cancel();
    });

    connect(m_calls.get(), &CallController::callStartedNotice, this,
            [this](const QString &roomId, const QString &eventId,
                   const QString &senderId, qint64 remainingMs) {
        Q_UNUSED(eventId);
        if (roomId.isEmpty() || remainingMs <= 0)
            return;
        const bool muted = m_settings->roomNotificationMode(roomId)
            == static_cast<int>(NotificationManager::Muted);
        const bool visible = roomId == m_currentRoomId && m_activeRoomAtLatest;
        const bool ignored = m_moderation && m_moderation->isIgnored(senderId);
        const bool own = !senderId.isEmpty()
            && senderId == m_client->currentUserId();
        if (!m_calls->noticeAllowed(roomId, senderId))
            return;
        if (!notices::callStartedNoticeAllowed(
                m_settings->notificationsEnabled(), m_client->initialSyncDone(),
                muted, visible, masterMuteIsOn(), ignored, own))
            return;
        const int preview = noticePreviewFor(roomId);
        const RoomInfo info = m_client->roomInfo(roomId);
        const QString caller =
            CallController::callerNameIn(m_client.get(), roomId, senderId);
        const QString key = notices::callStartedKey(roomId);
        m_notifications->showGeneric(
            tr("Call started"),
            notices::callStartedBody(preview, caller,
                                     info.isDirect ? QString() : info.name),
            roomId,
            notices::showsRoomAvatar(preview)
                ? m_roomList->findRoom(roomId)
                      .value(QStringLiteral("avatarUrl")).toString()
                : QString(),
            false, key);
        const quint64 generation = ++m_callNoticeSerial;
        m_callNoticeGeneration.insert(roomId, generation);
        QTimer::singleShot(
            int(qBound<qint64>(qint64(1000), remainingMs,
                               qint64(10 * 60 * 1000))), this,
            [this, roomId, key, generation] {
                if (m_callNoticeGeneration.value(roomId) != generation)
                    return;
                m_callNoticeGeneration.remove(roomId);
                if (m_notifications)
                    m_notifications->withdrawGeneric(key);
            });
    });

    connect(m_calls.get(), &CallController::incomingCallStarted, this,
            [this](const QString &roomId, const QString &callId,
                   const QString &senderId, qint64 remainingMs) {
                if (m_calls->rtcRing() && m_calls->activeRoomId() == roomId)
                    noteRtcSessionForRing(roomId);
                if (!m_settings->notificationsEnabled())
                    return;
                if (!m_calls->shouldRing())
                    return;
                const auto verdict = m_ringLimiter.admit(
                    senderId, callId, QDateTime::currentMSecsSinceEpoch());
                if (verdict == notices::RingAnnounceLimiter::Verdict::Refuse) {
                    qCInfo(lcApp) << "incoming call announcement refused:"
                                  << "sender over the per-sender ring cap";
                    return;
                }
                const int preview = noticePreviewFor(roomId);
                const RoomInfo info = m_client->roomInfo(roomId);
                const QString roomName = info.name;
                const QString caller =
                    CallController::callerNameIn(m_client.get(), roomId,
                                                 senderId);
                const bool video = m_callVideoIntent.value(callId, false);
                const QString title = notices::incomingCallTitle(video);
                const QString body = notices::incomingCallBody(
                    preview, caller, roomName, info.isDirect, video);
#ifdef HAVE_QT_DBUS
                constexpr bool kPlatformLoopsCallSound = true;
#else
                constexpr bool kPlatformLoopsCallSound = false;
#endif
                const notices::RingPlan plan = notices::ringPlan(
                    m_settings->ringForCalls(),
                    m_callSounds->isRingSilenced(callId),
                    m_callSounds->ringerAvailable(), kPlatformLoopsCallSound,
                    m_notifications->desktopInhibited());
                m_announcedCallId = callId;
                m_announcedCaller = caller;
                m_announcedVideo = video;
                const bool rtcLane = m_calls->rtcRing();
                if (rtcLane)
                    m_rtc->refresh(roomId);
                const bool acceptOffered = callAcceptOffered(roomId, rtcLane);
                m_notifications->showIncomingCall(
                    roomId, callId, title, body, plan.cardSound,
                    static_cast<int>(qBound<qint64>(
                        qint64(5), remainingMs / 1000, qint64(300))),
                    acceptOffered, rtcLane,plan.ring);
                alertMainWindow();
                if (plan.ownRinger) {
                    m_callSounds->startIncomingRing(callId);
                    const int ringSeconds = static_cast<int>(qBound<qint64>(
                        qint64(5), remainingMs / 1000 - 3, qint64(300)));
                    QTimer::singleShot(
                        2500, this,
                        [this, roomId, callId, title, body, ringSeconds] {
                            if (m_announcedCallId != callId
                                || m_callSounds->ringingCallId() != callId
                                || m_callSounds->isRingSilenced(callId)
                                || m_callSounds->ringerAvailable())
                                return;
                            const bool rtcLane = m_calls->rtcRing();
                            const bool acceptOffered =
                                callAcceptOffered(roomId, rtcLane);
#ifdef HAVE_QT_DBUS
                            qCWarning(lcApp)
                                << "own ringer not playing (sound thread "
                                   "stuck); falling back to the desktop's "
                                   "call sound";
                            m_callSounds->stopIncomingRing();
                            m_notifications->showIncomingCall(
                                roomId, callId, title, body,
true, ringSeconds, acceptOffered,
                                rtcLane,true);
                            m_callSounds->noteAnnouncedRing(callId);
#else
                            qCWarning(lcApp)
                                << "own ringer not playing (sound thread "
                                   "stuck); restarting it (this platform "
                                   "cannot loop a desktop call sound)";
                            m_callSounds->stopIncomingRing();
                            m_callSounds->startIncomingRing(callId);
                            m_notifications->showIncomingCall(
                                roomId, callId, title, body,
true, ringSeconds, acceptOffered,
                                rtcLane,true);
#endif
                        });
                } else if (plan.ring) {
                    m_callSounds->noteAnnouncedRing(callId);
                }
            });
    connect(m_notifications.get(),
            &NotificationManager::callSilenceRequested, this,
            [this](const QString &callId) {
                m_callSounds->silenceRing(callId);
            });
    connect(m_callSounds.get(), &CallSoundController::ringSilenced, this,
            [this](const QString &callId) {
                m_notifications->silenceIncomingCall(callId);
            });
    connect(m_callSounds.get(), &CallSoundController::ringDismissed, this,
            [this](const QString &callId) {
                m_notifications->stopIncomingCall(callId);
            });
    connect(m_notifications.get(), &NotificationManager::callCardDismissed,
            this, [this](const QString &callId) {
                if (!callId.isEmpty())
                    m_callSounds->dismissRing(callId);
            });
    // Sign-out leaves a live group call FIRST, so its MatrixRTC membership is
    // retracted while the session can still send it. Live 2026-10-07 the
    // logout ran first: "retraction could not be dispatched", and the deleted
    // device stayed in the room's call as a ghost until its membership
    // expired (~5 min). Bounded: a server that does not answer cannot hold
    // the sign-out; the delayed leave (MSC4140) or expiry then covers it.
    // A deferred sign-out whose session is no longer current was dropped:
    // the removal or reset that asked for it did not happen either.
    connect(m_auth.get(), &AuthManager::logoutAbandoned, this, [this] {
        m_pendingRemovalUserId.clear();
        m_pendingRemovalIdentity = {};
        m_pendingRemovalResolved = false;
        m_pendingRemovalAwaitBackendCleanup = false;
        m_pendingRemovalKeyringBackend.clear();
        if (m_resetResultPending) {
            m_resetResultPending = false;
            Q_EMIT localRustStoreResetResult(
                false, tr("The sign-out was cancelled because the account "
                          "changed. Nothing was reset."));
        }
    });
    auto beforeLogout = std::make_shared<std::function<void(std::function<void()>)>>();
    *beforeLogout = [this, again = std::weak_ptr(beforeLogout)](
                        std::function<void()> proceed) {
        if (primaryPane()->readReceipts())
            primaryPane()->readReceipts()->flushFullyReadMarker();
        SfuCallController *call = m_groupCall.get();
        if (call && call->active()) {
            qCInfo(lcApp) << "sign-out: leaving the call first";
            call->leave();
        }
        if (m_presence && m_presence->withdrawActivityLine()) {
            m_presence->whenFarewellSettled(
                PresenceManager::kSignOutFarewellBudgetMs, this, [again, proceed] {
                    if (const auto self = again.lock())
                        (*self)(proceed);
                });
            return;
        }
        if (!call || !call->membershipWritesPending()) {
            proceed();
            return;
        }
        constexpr int kSignOutCallLeaveBoundMs = 4000;
        auto *waiter = new QObject(this);
        auto done = std::make_shared<bool>(false);
        QPointer<SfuCallController> callGuard(call);
        auto finish = [this, waiter, done, proceed, callGuard](bool settled) {
            if (*done)
                return;
            *done = true;
            if (!settled)
                qCWarning(lcApp)
                    << "sign-out: the call's membership retraction did not "
                       "settle within" << kSignOutCallLeaveBoundMs
                    << "ms; signing out anyway";
            // Nothing of this account's may be retried once its session is
            // gone: the next account would send it.
            if (callGuard)
                callGuard->abandonOutstandingMembershipWrites();
            waiter->deleteLater();
            // Never inside the stack that delivered the answer (the backend's
            // event drain): the logout tears that machinery down.
            QTimer::singleShot(0, this, proceed);
        };
        connect(call, &SfuCallController::membershipWritesSettled, waiter,
                [finish] { finish(true); });
        QTimer::singleShot(kSignOutCallLeaveBoundMs, waiter,
                           [finish] { finish(false); });
    };
    m_auth->setKeyringReady([this] {
        SecretStore *store = m_settings ? m_settings->secretStore() : nullptr;
        if (!store)
            return true;
        store->allowUnlockPrompt();
        return store->unlockedForWriting();
    });
    m_auth->setBeforeLogout([beforeLogout](std::function<void()> proceed) {
        (*beforeLogout)(std::move(proceed));
    });
    connect(m_calls.get(), &CallController::incomingCallEnded, this,
            [this](const QString &roomId, const QString &callId,
                   int reason, bool missed) {
                Q_UNUSED(reason);
                m_notifications->stopIncomingCall(callId);
                const bool wasAnnounced = m_announcedCallId == callId;
                const QString caller = wasAnnounced ? m_announcedCaller
                                                    : QString();
                const bool video = wasAnnounced && m_announcedVideo;
                if (wasAnnounced) {
                    m_announcedCallId.clear();
                    m_announcedCaller.clear();
                    m_announcedVideo = false;
                }
                m_callVideoIntent.remove(callId);
                if (!missed || !wasAnnounced)
                    return;
                if (!m_settings->notificationsEnabled())
                    return;
                const int preview = noticePreviewFor(roomId);
                const RoomInfo info = m_client->roomInfo(roomId);
                m_notifications->showGeneric(
                    tr("Missed call"),
                    notices::missedCallBody(preview, caller, info.name,
                                            info.isDirect, video),
                    roomId,
                    notices::showsRoomAvatar(preview)
                        ? m_roomList->findRoom(roomId)
                              .value(QStringLiteral("avatarUrl")).toString()
                        : QString());
            });
    connect(m_notifications.get(),
            &NotificationManager::callDeclineRequested, this,
            [this](const QString &callId) {
                if (m_calls->activeCallId() == callId)
                    m_calls->rejectIncoming();
            });
    connect(m_rtc.get(), &RtcController::sessionChanged, this,
            [this](const QString &roomId) { noteRtcSessionForRing(roomId); });
    connect(m_rtc.get(), &RtcController::sessionChanged, this,
            [this](const QString &roomId) {
                const QString callId = m_calls->activeCallId();
                if (callId.isEmpty() || callId != m_announcedCallId)
                    return;
                if (roomId.isEmpty() || roomId != m_calls->activeRoomId())
                    return;
                const bool rtcLane = m_calls->rtcRing();
                m_notifications->setCallAcceptOffered(
                    callId, callAcceptOffered(roomId, rtcLane), rtcLane);
            });
    connect(m_notifications.get(),
            &NotificationManager::callAcceptRequested, this,
            [this](const QString &callId) {
                if (m_calls->activeCallId() != callId)
                    return;
                const QString roomId = m_calls->activeRoomId();
                if (m_appLock && m_appLock->locked()) {
                    if (!roomId.isEmpty()) {
                        m_appLock->setPendingActivation(
                            m_settings->activeAccountUserId(), roomId,
                            QString());
                    }
                    Q_EMIT trayShowRequested();
                    return;
                }
                routeNotificationOpen(roomId, QString(), QString());
                const bool rtcLane = m_calls->rtcRing();
                const bool ok = rtcLane
                    ? m_groupCall->join(roomId,false)
                    : m_calls->answer();
                if (ok) {
                    qCInfo(lcApp) << "notification accept lane="
                                  << (rtcLane ? "matrixrtc" : "legacy")
                                  << "ok= true";
                } else {
                    qCWarning(lcApp) << "notification accept REFUSED lane="
                                     << (rtcLane ? "matrixrtc" : "legacy")
                                     << "refusal="
                                     << (rtcLane
                                             ? m_rtc->joinBlockReason(roomId)
                                             : m_calls->lastRefusal());
                }
            });
    primaryPane()->pinned()->setClient(m_client.get());
    primaryPane()->roomPolls()->setClient(m_client.get());
    m_savedMessages->setClient(m_client.get());
    m_reminders->setClient(m_client.get());
    m_messageExpiry->setClient(m_client.get());
    m_notificationTroubleshooter->setClient(m_client.get());
    m_roomUpgrade->setClient(m_client.get());
    primaryPane()->openRoomPermissions()->setClient(m_client.get());
    connect(primaryPane()->openRoomPermissions(), &OpenRoomPermissions::answerReceived,
            this, &AppController::notifyCallResultChanged);
    m_backup->setClient(m_client.get());
    m_accountPrefs->setEmojiCatalog(m_emojiCatalog.get());
    m_accountPrefs->setClient(m_client.get());
    connect(m_backup.get(), &BackupController::cryptoHealthStale, this,
            &AppController::refreshCryptoHealth, Qt::UniqueConnection);
    m_scheduledSends->setClient(m_client.get());
    m_widgets->setClient(m_client.get());
    if (m_settings && m_localization) {
        const auto pushPresentation = [this] {
            QString name = QString::fromLatin1(
                QMetaEnum::fromType<SettingsManager::Theme>()
                    .valueToKey(m_settings->theme()));
            if (name.endsWith(QLatin1String("Theme")))
                name.chop(5);
            m_widgets->setPresentation(
                name.toLower(),
                m_localization ? m_localization->effectiveLanguage() : QString());
        };
        pushPresentation();
        connect(m_settings.get(), &SettingsManager::themeChanged, this,
                pushPresentation);
    }
    connect(this, &AppController::currentRoomIdChanged, this, [this] {
        m_widgets->setRoomId(m_currentRoomId);
    });
    m_activity->setClient(m_client.get());
    connect(m_activity.get(), &ActivityModel::openRequested, this,
            [this](const QString &roomId, const QString &eventId,
                   const QString &threadRootId) {
        routeNotificationOpen(roomId, eventId, threadRootId);
    });
    m_outbox->setClient(m_client.get());
    connect(m_outbox.get(), &OutboxModel::openConversationRequested, this,
            [this](const QString &roomId, const QString &threadRootId) {
        routeNotificationOpen(roomId, QString(), threadRootId);
    });
    connect(m_savedMessages.get(), &SavedMessagesController::openRequested, this,
            [this](const QString &roomId, const QString &eventId,
                   const QString &threadRootId) {
        routeNotificationOpen(roomId, eventId, threadRootId);
    }, Qt::QueuedConnection);
    // Deliver after TimelineModel and PaginationController have handled the
    // backend reset; setRoomId() also resets the model before Rust is ready.
    connect(m_client.get(), &MatrixClient::timelineReset, this,
            [this](const QString &roomId) { Q_EMIT roomTimelineReady(roomId); },
            Qt::QueuedConnection);
    connect(m_client.get(), &MatrixClient::reactionEventReceived, this,
            [this](const QString &roomId, const QString &reactionEventId,
                   const QString &targetEventId, const QString &senderId,
                   const QString &key, qint64 timestampMs, bool targetIsOwn) {
        if (m_moderation && m_moderation->isIgnored(senderId))
            return;
        const RoomInfo info = m_client->roomInfo(roomId);
        m_activity->noteReaction(roomId, info.name.isEmpty() ? roomId : info.name,
                                 reactionEventId, targetEventId, senderId,
                                 m_client->displayNameFor(roomId, senderId), key,
                                 timestampMs, targetIsOwn);
    });
    const auto closeThreadCards = [this](const QString &roomId,
                                         const QString &rootEventId) {
        const QString realRoom = MatrixClient::isThreadTimelineId(roomId)
            ? MatrixClient::threadTimelineRoomId(roomId)
            : roomId;
        if (realRoom.isEmpty() || rootEventId.isEmpty())
            return;
        m_notifications->closeThreadNotifications(realRoom, rootEventId);
    };
    connect(primaryPane()->thread(), &ThreadController::threadReadSent, this,
            [closeThreadCards](const QString &roomId, const QString &rootEventId,
                               qint64) { closeThreadCards(roomId, rootEventId); });
    connect(m_client.get(), &MatrixClient::threadReadMarkerAdvanced, this,
            [closeThreadCards](const QString &roomId, const QString &rootEventId,
                               quint64) { closeThreadCards(roomId, rootEventId); });
    m_activity->setIgnoredCheck([this](const QString &userId) {
        return m_moderation && m_moderation->isIgnored(userId);
    });
    connect(m_client.get(), &MatrixClient::ignoredUsersChanged, this,
            [this](const QStringList &users) {
        for (const QString &userId : users)
            m_activity->dropSender(userId);
        // matrix-sdk clears EVERY room's event cache on an ignore-list change
        // (event_cache/tasks.rs, ignore_user_list_update_task), which empties
        // the open room and thread timelines, and nothing refilled them: the
        // room read "No messages here yet" until it was reopened. Reopen them
        // as Refresh does, a beat later so the SDK's own clear lands first,
        // and only what is still the same room and thread by then.
        if (m_backend != RustBackend)
            return;
        const QString room = m_currentRoomId;
        const QString threadRoom = primaryPane()->thread() ? primaryPane()->thread()->roomId() : QString();
        const QString threadRoot =
            primaryPane()->thread() ? primaryPane()->thread()->rootEventId() : QString();
        // The 250 ms is a bet that the SDK's clear_all_rooms() has landed;
        // it is not ordered with this. The line below says how long it was
        // and whether the open timeline had been emptied by then (items=0),
        // so a recurrence can be read from a log rather than guessed at.
        QElapsedTimer sinceChange;
        sinceChange.start();
        QTimer::singleShot(250, this, [this, room, threadRoom, threadRoot,
                                       sinceChange] {
            const bool reloadRoom =
                !room.isEmpty() && m_currentRoomId == room;
            if (reloadRoom) {
                qCInfo(lcApp) << "ignore-list change: reopening the open room"
                              << matrix::e2ee::redactId(room)
                              << "after_ms=" << sinceChange.elapsed()
                              << "items=" << m_client->timeline(room).size();
                reloadCurrentRoomTimeline();
            }
            const bool reopenThread = primaryPane()->thread() && !threadRoot.isEmpty()
                && primaryPane()->thread()->roomId() == threadRoom
                && primaryPane()->thread()->rootEventId() == threadRoot;
            if (reopenThread)
                primaryPane()->thread()->reopen();
            Q_EMIT timelinesReloadedAfterIgnoreChange(reloadRoom,
                                                      reopenThread);
        });
    });
    connect(m_client.get(), &MatrixClient::eventCacheRepaired, this, [this] {
        if (m_backend != RustBackend)
            return;
        if (!m_currentRoomId.isEmpty())
            reloadCurrentRoomTimeline();
        if (primaryPane()->thread() && primaryPane()->thread()->active())
            primaryPane()->thread()->reopen();
    });
    if (m_moderation) {
        connect(m_moderation.get(), &ModerationController::ignoreActionFinished,
                this, [this](const QString &userId, bool ignored, bool ok,
                             const QString &) {
            if (ignored && ok && !userId.isEmpty())
                m_activity->dropSender(userId);
        });
    }
    connect(m_client.get(), &MatrixClient::eventAtTimestampReceived, this,
            [this](quint64 opId, const QString &roomId, bool ok,
                   const QString &eventId, qint64 timestampMs,
                   const QString &category) {
        Q_UNUSED(timestampMs);
        const bool expected = m_pendingDateJumps.contains(opId);
        const matrix::pending::Settled settled = m_dateJumpPending.settle(
            m_dateJumpPending.bridge(), opId, m_currentRoomOpenSerial,
            ok ? matrix::operations::Outcome::Succeeded
               : matrix::operations::Outcome::Failed);
        if (!expected)
            return;
        m_pendingDateJumps.remove(opId);
        if (settled.verdict == matrix::pending::Settlement::Late) {
            // The deadline already reported no answer; do not complete the
            // same lookup twice.
            return;
        }
        if (settled.verdict != matrix::pending::Settlement::Won)
            return;
        const QString room = settled.context.roomId;
        if (room != roomId || roomId != m_currentRoomId) {
            Q_EMIT jumpToDateFinished(opId, false, QStringLiteral("stale"));
            return;
        }
        if (!ok || eventId.isEmpty()) {
            Q_EMIT jumpToDateFinished(opId, false, category);
            return;
        }
        if (primaryPane()->pagination())
            primaryPane()->pagination()->jumpToEvent(eventId);
        Q_EMIT jumpToDateFinished(opId, true, QString());
    });
    m_dateJumpSweep.setInterval(1000);
    connect(&m_dateJumpSweep, &QTimer::timeout, this,
            &AppController::sweepDateJumps);
    m_activitySeedRetryTimer.setSingleShot(true);
    connect(&m_activitySeedRetryTimer, &QTimer::timeout, this, [this] {
        if (!m_client || m_activitySeeded
            || m_client->connectionState() != MatrixClient::Syncing)
            return;
        m_activitySeeded = true;
        m_client->requestActivitySeed(60);
    });
    connect(m_client.get(), &MatrixClient::activitySeedFailed, this,
            [this](const QString &category) {
        if (ActivityModel::seedFailureIsPermanent(category)) {
            qCInfo(lcApp) << "activity seed unsupported by this server; not retrying";
            m_activitySeedRetryTimer.stop();
            return;
        }
        m_activitySeeded = false;
        const int delay =
            notices::activitySeedRetryDelayMs(m_activitySeedAttempts);
        qCInfo(lcApp) << "activity seed failed; retry in ms=" << delay;
        if (delay < 0)
            return;
        ++m_activitySeedAttempts;
        m_activitySeedRetryTimer.start(delay);
    });
    connect(m_client.get(), &MatrixClient::activitySeedReceived, this,
            [this](const QVariantList &entries) {
        m_activitySeedAttempts = 0;
        m_activitySeedRetryTimer.stop();
        QVariantList named;
        for (const QVariant &v : entries) {
            QVariantMap m = v.toMap();
            const QString roomId = m.value(QStringLiteral("roomId")).toString();
            const QString senderId = m.value(QStringLiteral("senderId")).toString();
            m.insert(QStringLiteral("senderName"),
                     m_client->displayNameFor(roomId, senderId));
            m.insert(QStringLiteral("roomName"), m_client->roomInfo(roomId).name);
            named.append(m);
        }
        m_activity->seed(named, true);
    });
    connect(m_client.get(), &MatrixClient::connectionStateChanged, this,
            [this](MatrixClient::ConnectionState state) {
        if (state == MatrixClient::Syncing && !m_activitySeeded) {
            m_activitySeeded = true;
            m_client->requestActivitySeed(60);
        }
        if (state == MatrixClient::Syncing) {
            m_messageSearch->sweepIndex();
            m_messageSearch->refreshIndexStats();
            if (!m_searchIndexTimer.isActive())
                m_searchIndexTimer.start();
        } else {
            m_searchIndexTimer.stop();
        }
    });
    connect(m_client.get(), &MatrixClient::storedMediaCleared, this,
            [this](quint64 opId, bool ok, qint64 files, qint64 bytes,
                   const QString &outcome) {
        const auto request = m_mediaClearRequests.find(opId);
        if (request == m_mediaClearRequests.end())
            return;  // not a Settings request: AboutController tracks its own
        const QString account = request->accountUserId;
        const QString device = request->sessionDeviceId;
        m_mediaClearRequests.erase(request);
        if (!m_settings || account != m_settings->activeAccountUserId()
            || device != m_settings->deviceId())
            return;  // the account or session changed since the request
        Q_EMIT storedMediaCleared(opId, ok, files, bytes, outcome);
    });
    connect(m_client.get(), &MatrixClient::mediaKeepStateChanged, this,
            &AppController::mediaKeepStateChanged);
    m_searchIndexTimer.setInterval(5 * 60 * 1000);
    m_searchIndexTimer.setSingleShot(false);
    connect(&m_searchIndexTimer, &QTimer::timeout, this, [this] {
        m_messageSearch->sweepIndex();
    });
    m_resourcePolicy = std::make_unique<lightning::ResourcePolicy>(this);
    const auto applyResourcePolicy = [this] {
        m_messageSearch->setIndexAllHolds(m_resourcePolicy->indexHoldBits());
        m_mediaBridge->setAdmissionLimits(
            m_resourcePolicy->mediaMaxConcurrent(),
            m_resourcePolicy->mediaMaxHeavyConcurrent(),
            m_resourcePolicy->prefetchAllowed());
        const auto permits = m_resourcePolicy->workPermits();
        m_mediaBridge->setWorkPermits(permits);
        if (m_panes) {
            for (ConversationPane *pane : m_panes->panes()) {
                if (!pane)
                    continue;
                if (pane->composer() && pane->composer()->attachments())
                    pane->composer()->attachments()->setWorkPermits(permits);
                if (pane->thread() && pane->thread()->attachments())
                    pane->thread()->attachments()->setWorkPermits(permits);
            }
        }
    };
    connect(m_resourcePolicy.get(), &lightning::ResourcePolicy::changed,
            this, applyResourcePolicy);
    const auto refreshResourcePolicyCall = [this] {
        using CallState = CallController::State;
        const int oneToOne = m_calls ? m_calls->stateInt()
                                     : static_cast<int>(CallState::Idle);
        const bool inCall =
            (oneToOne != static_cast<int>(CallState::Idle)
             && oneToOne != static_cast<int>(CallState::Ended))
            || (m_groupCall && m_groupCall->active());
        m_resourcePolicy->setCallActive(inCall);
    };
    connect(m_calls.get(), &CallController::stateChanged, this,
            refreshResourcePolicyCall);
    connect(m_groupCall.get(), &SfuCallController::stateChanged, this,
            refreshResourcePolicyCall);
    connect(primaryPane()->timelineScroll(), &TimelineScrollController::motionActiveChanged,
            this, [this] {
        refreshResourcePolicyInteraction();
    });
    connect(this, &AppController::focusedPaneChanged, this,
            &AppController::refreshResourcePolicyInteraction);
    applyResourcePolicy();
    m_ownDeviceKeyTimer.setInterval(
        static_cast<int>(matrix::crypto::OwnDeviceKeyWatch::kRecheckIntervalMs));
    m_ownDeviceKeyTimer.setSingleShot(false);
    connect(&m_ownDeviceKeyTimer, &QTimer::timeout, this,
            [this] { requestOwnDeviceKeyCheck(); });
    // A redacted message must not stay findable in the local index.
    connect(m_client.get(), &MatrixClient::eventRedacted, this,
            [this](const QString &roomId, const QString &eventId) {
        Q_UNUSED(roomId);
        if (m_client && !eventId.isEmpty())
            m_client->forgetIndexedEvent(eventId);
    });
    // Nor may a redacted voice message keep playing. The backend signals the
    // redaction directly, and the Rust SDK also rewrites the open timeline's
    // row, so the clip is re-checked against the open room timeline and the
    // thread timeline whenever either changes
    // (a row rewritten, rows inserted, a reload) and on every room switch.
    // That covers a redaction seen live, one that landed while another room
    // was open, and a clip whose event was already redacted when its room is
    // reopened. A redaction in a room that is open in neither timeline is
    // caught when that room is next opened.
    // Only this event's media keys are released; another event sharing the
    // same MXC keeps its own.
    connect(m_client.get(), &MatrixClient::eventRedacted,
            m_mediaBridge.get(), &MediaBridge::invalidateEvent);
    connect(m_client.get(), &MatrixClient::eventRedacted, this,
            [this](const QString &roomId, const QString &eventId) {
        m_voicePlayback->handleRedaction(roomId, eventId);
        m_playback->forgetMediaBookmarks(roomId, eventId);
        if (m_voicePlayback->active() && m_voicePlayback->roomId() == roomId) {
            QVariantList queue = m_voicePlayback->upNext();
            const auto before = queue.size();
            queue.removeIf([&eventId](const QVariant &item) {
                return item.toMap().value(QStringLiteral("eventId"))
                           .toString() == eventId;
            });
            if (queue.size() != before)
                m_voicePlayback->setUpNext(queue);
        }
    });
    connect(m_voicePlayback.get(), &VoicePlaybackController::clipFinished, this,
            [this](const QString &eventId, const QString &roomId,
                   const QString &threadRootId, bool isVoice,
                   const QVariantList &upNext) {
        if (!isVoice || m_voicePlayback->active())
            return;
        m_voiceAutoplaySkips = 0;
        playNextVoiceMessage(roomId, eventId, threadRootId, upNext);
    });
    connect(m_voicePlayback.get(), &VoicePlaybackController::currentChanged,
            this, [this] {
        if (m_voiceAutoplayStarting)
            return;
        if (m_voicePlayback->eventId() != m_voiceAutoplayEventId
            || m_voiceAutoplayEventId.isEmpty()) {
            m_voiceAutoplayEventId.clear();
            m_voiceAutoplaySkips = 0;
        }
    });
    connect(m_voicePlayback.get(), &VoicePlaybackController::fetchStateChanged,
            this, [this] {
        const QString failed = m_voicePlayback->eventId();
        if (failed.isEmpty() || failed != m_voiceAutoplayEventId
            || m_voicePlayback->fetchState() != QLatin1String("failed"))
            return;
        const QString room = m_voicePlayback->roomId();
        QMetaObject::invokeMethod(this, [this, failed, room] {
            if (m_voicePlayback->eventId() != failed
                || m_voicePlayback->fetchState() != QLatin1String("failed"))
                return;
            const QString thread = m_voicePlayback->threadRootId();
            const QVariantList queue = m_voicePlayback->upNext();
            if (m_voiceAutoplaySkips >= kMaxVoiceAutoplaySkips) {
                qCInfo(lcApp) << "voice auto-play stopped after"
                              << m_voiceAutoplaySkips << "unplayable clips";
                m_voiceAutoplayEventId.clear();
                return;
            }
            ++m_voiceAutoplaySkips;
            qCInfo(lcApp) << "voice auto-play skipped an unplayable clip";
            playNextVoiceMessage(room, failed, thread, queue);
        }, Qt::QueuedConnection);
    });
    connect(m_voicePlayback.get(), &VoicePlaybackController::currentChanged,
            this, [this] { scheduleVoicePrefetchUpdate(); });
    connect(primaryPane()->timeline(), &QAbstractItemModel::rowsInserted, this,
            [this] { scheduleVoicePrefetchUpdate(); });
    connect(primaryPane()->timeline(), &QAbstractItemModel::modelReset, this,
            [this] { scheduleVoicePrefetchUpdate(); });
    connect(primaryPane()->thread()->model(), &QAbstractItemModel::rowsInserted, this,
            [this] { scheduleVoicePrefetchUpdate(); });
    connect(primaryPane()->thread()->model(), &QAbstractItemModel::modelReset, this,
            [this] { scheduleVoicePrefetchUpdate(); });
    connect(m_voicePlayback.get(), &VoicePlaybackController::upNextChanged,
            this, [this] { scheduleVoicePrefetchUpdate(); });
    const auto checkVoiceRedaction = [this] {
        if (!m_voicePlayback->active())
            return;
        const QString eventId = m_voicePlayback->eventId();
        const QString roomId = m_voicePlayback->roomId();
        if (primaryPane()->timeline()->isEventRedacted(roomId, eventId)
            || primaryPane()->thread()->model()->isEventRedacted(roomId, eventId)) {
            m_voicePlayback->handleRedaction(roomId, eventId);
            m_playback->forgetMediaBookmarks(roomId, eventId);
        }
    };
    for (TimelineModel *model : { primaryPane()->timeline(), primaryPane()->thread()->model() }) {
        connect(model, &QAbstractItemModel::dataChanged, this,
                [checkVoiceRedaction](const QModelIndex &, const QModelIndex &,
                                      const QList<int> &roles) {
            if (roles.isEmpty() || roles.contains(TimelineModel::RedactedRole))
                checkVoiceRedaction();
        });
        connect(model, &QAbstractItemModel::rowsInserted, this,
                checkVoiceRedaction);
        connect(model, &QAbstractItemModel::modelReset, this,
                checkVoiceRedaction);
    }
    connect(this, &AppController::currentRoomIdChanged, this,
            checkVoiceRedaction);
    const auto voiceCallWasLive = std::make_shared<bool>(false);
    const auto sharedCallWasLive = std::make_shared<bool>(false);
    const auto pauseForCall = [this, voiceCallWasLive, sharedCallWasLive] {
        using CallState = CallController::State;
        const auto oneToOne = m_calls->state();
        const bool callLive = oneToOne == CallState::Inviting
            || oneToOne == CallState::Connecting
            || oneToOne == CallState::Active
            || m_groupCall->active();
        if (callLive && !*voiceCallWasLive)
            m_voicePlayback->pauseForCall();
        else if (!callLive && *voiceCallWasLive)
            m_voicePlayback->resumeAfterCall();
        *voiceCallWasLive = callLive;
        if (callLive && !*sharedCallWasLive)
            m_sharedPlayback->handleCallStarted();
        else if (!callLive && *sharedCallWasLive)
            m_sharedPlayback->handleCallEnded();
        *sharedCallWasLive = callLive;
    };
    connect(m_calls.get(), &CallController::stateChanged, this,
            pauseForCall);
    connect(m_groupCall.get(), &SfuCallController::stateChanged, this,
            pauseForCall);
    primaryPane()->thread()->setClient(m_client.get());
    m_eventContext->setClient(m_client.get());
    primaryPane()->thread()->setDraftStore(m_draftStore.get());
    m_draftStore->setClient(m_client.get());
    m_scratchpad->setClient(m_client.get());
    m_roomList->setClient(m_client.get());
    m_roomList->setSpaceManager(m_spaces.get());
    m_roomList->setNotificationModeSource([this](const QString &id) {
        return m_settings->roomUnreadPolicy(id);
    });
    m_spaces->setNotificationModeSource([this](const QString &id) {
        return m_settings->roomUnreadPolicy(id);
    });
    m_quickSwitcher->setNotificationModeSource([this](const QString &id) {
        return m_settings->roomUnreadPolicy(id);
    });
    connect(m_settings.get(), &SettingsManager::roomNotificationModeChanged,
            m_spaces.get(),
            [this](const QString &) { m_spaces->notificationModesChanged(); });
    connect(m_settings.get(), &SettingsManager::roomNotificationModeChanged,
            m_activity.get(),
            [this](const QString &) { m_activity->notificationModesChanged(); });
    connect(m_settings.get(), &SettingsManager::roomNotificationModeChanged,
            m_roomList.get(),
            [this](const QString &) { m_roomList->notificationModeChanged(); });
    m_allRooms->setClient(m_client.get());
    m_spaces->setPersonalRoomOrder([this](const QString &space, const QStringList &ids) {
        return m_railLayout->orderedRooms(space, ids);
    });
    connect(m_railLayout.get(), &RailLayoutStore::layoutChanged,
            m_spaces.get(), &SpaceManager::spacesChanged);
    m_railEntries->setSources(m_spaces.get(), m_railLayout.get());
    m_railEntries->setRoomSources(m_client.get(), m_settings.get());
    const auto applyRailStyle = [this] {
        m_railEntries->setFlat(m_settings->spacesRailDepthStyle()
                               == SettingsManager::kRailDepthClassic);
    };
    connect(m_settings.get(), &SettingsManager::spacesRailDepthStyleChanged,
            this, applyRailStyle);
    applyRailStyle();
    m_railLayout->setClient(m_client.get());
    const auto applyRailSort = [this] {
        m_railLayout->setSortMode(m_settings->railSort());
    };
    connect(m_settings.get(), &SettingsManager::railSortChanged, this,
            applyRailSort);
    applyRailSort();
    m_spaceChannels = std::make_unique<SpaceChannelModel>(this);
    m_spaceChannels->setSources(m_client.get(), m_spaces.get(),
                                m_railLayout.get());
    m_spaceChannels->setSettings(m_settings.get());
    m_spaceChannels->setDirectAvatarResolver(m_directAvatars.get());
    const auto applyRoomOrderHold = [this] {
        const bool still = m_settings->keepRoomListOrderStill();
        m_roomList->setDeferReordering(still);
        m_spaceChannels->setDeferReordering(still);
    };
    connect(m_settings.get(), &SettingsManager::keepRoomListOrderStillChanged,
            this, applyRoomOrderHold);
    applyRoomOrderHold();
    const auto applyRoomListSort = [this] {
        const int mode = m_settings->roomListSortForModels();
        m_roomList->setSortMode(mode);
        m_spaceChannels->setSortMode(mode);
    };
    connect(m_settings.get(), &SettingsManager::roomListSortChanged, this,
            applyRoomListSort);
    applyRoomListSort();
    m_quickSwitcher->setClient(m_client.get());
    m_quickSwitcher->setSpaceManager(m_spaces.get());
    primaryPane()->timeline()->setClient(m_client.get());
    primaryPane()->timeline()->setProfileResolver(m_userProfiles.get());
    primaryPane()->composer()->setClient(m_client.get());
    primaryPane()->mentionSuggestions()->setClient(m_client.get());
    m_banners->setClient(m_client.get());
    m_backdrops->setClient(m_client.get());
    m_settingsSync->setClient(m_client.get());
    m_backdrops->setMediaBridge(m_mediaBridge.get());
    m_backdrops->setSpaces(m_spaces.get());
    m_backdrops->setStagedImages(&m_stagedImages);
    m_mediaBridge->setStagedBytesProvider([this](const QString &token) {
        return m_backdrops && m_backdrops->ownsStagedToken(token)
            ? m_stagedImages.bytes(token) : QByteArray();
    });
    m_nameColors->setClient(m_client.get());
    m_bio->setClient(m_client.get());
    m_profileFields->setClient(m_client.get());
    m_userProfiles->setClient(m_client.get());
    m_media->setClient(m_client.get());
    m_conversations->setClient(m_client.get());
    m_discovery->setClient(m_client.get());
    m_messageSearch->setClient(m_client.get());
    m_messageSearch->setSettings(m_settings.get());
    m_messageSearch->setProfileResolver(m_userProfiles.get());
    m_uia->setClient(m_client.get());
    m_passwordChange->setClient(m_client.get());
    m_accountManagement->setClient(m_client.get());
    m_roomKeyExport->setClient(m_client.get());
    m_recoveryBundleExport->setClient(m_client.get());
    m_archiveExport->setClient(m_client.get());
    m_roomExport->setClient(m_client.get());
    m_offlinePacks->setClient(m_client.get());
    m_moderation->setClient(m_client.get());
    m_pushRules->setClient(m_client.get());
    m_forward->setClient(m_client.get());
    m_bulkRedaction->setClient(m_client.get());
    m_forward->setMediaBridge(m_mediaBridge.get());
    m_roomInfo->setClient(m_client.get());
    m_roomBatch->configure(m_client.get(), m_roomList.get(), m_roomInfo.get(),
                           [this](const QString &id, int mode) {
        setRoomNotificationMode(id, mode);
    }, [this](const QString &id) {
        return m_settings->roomNotificationMode(id);
    });
    connect(m_client.get(), &MatrixClient::loginSucceeded, m_roomBatch.get(),
            [this](const QString &id) { m_roomBatch->setAccount(id); });
    connect(this, &AppController::accountSwitchingChanged, m_roomBatch.get(),
            [this] { if (m_accountSwitching) m_roomBatch->setAccount({}); });
    m_autoMarkRead->setSources(m_client.get(), m_roomList.get());
    if (m_client->isLoggedIn())
        m_autoMarkRead->setAccount(m_client->currentUserId());
    connect(m_client.get(), &MatrixClient::loginSucceeded, m_autoMarkRead.get(),
            [this](const QString &id) { m_autoMarkRead->setAccount(id); });
    connect(this, &AppController::accountSwitchingChanged, m_autoMarkRead.get(),
            [this] { if (m_accountSwitching) m_autoMarkRead->setAccount({}); });
#ifdef LIGHTNING_ENABLE_LOCAL_AI
    connect(this, &AppController::accountSwitchingChanged, this, [this] {
        updateAiAdmission();
        if (m_summaries)
            m_summaries->resetForAccountChange();
        if (m_accountSwitching) {
            m_aiSourceContent.clear();
            if (m_ai)
                m_ai->setAccount({});
        }
    });
#endif
    m_spaceModeration->setClient(m_client.get());
    m_roomClosure->setClient(m_client.get());
    m_mediaBridge->setClient(m_client.get());
    primaryPane()->pagination()->setAnchorStore(m_primaryAnchorStore.get());
    primaryPane()->pagination()->setClient(m_client.get());
    primaryPane()->pagination()->setTimelineModel(primaryPane()->timeline());
    primaryPane()->pagination()->setAnchorFileResolver([this](const QString &userId) {
        return matrix::app_data::scrollPositionsFile(accountRootFor(userId));
    });
    primaryPane()->pagination()->setAnchorPersistence(anchorPersistenceEnabled());
    primaryPane()->pagination()->setContextOpener([this](const QString &eventId,
                                          qreal restoreOffset) {
        return m_eventContext->open(m_currentRoomId, eventId, restoreOffset);
    });
    primaryPane()->pagination()->setContextCloser([this] { m_eventContext->close(); });
    connect(this, &AppController::roomTimelineReady, this,
            [this](const QString &roomId) {
                if (!m_roomTabs || !m_roomTabs->enabled()
                    || roomId != m_currentRoomId
                    || roomId != m_workspaceRestoreRoom
                    || m_workspaceJumpIssued) {
                    return;
                }
                m_workspaceJumpIssued = true;
                if (m_workspaceRestorePanel
                    && !m_workspaceRestoreThread.isEmpty()) {
                    showThread(roomId, m_workspaceRestoreThread);
                }
                PaginationController *pagination =
                    focusedPane() ? focusedPane()->pagination() : nullptr;
                if (!m_workspaceRestoreAnchor.isEmpty() && pagination) {
                    m_workspaceJumpPending = true;
                    m_roomTabs->noteAnchorRestoreForTest();
                    noteWorkspaceReadHold(true);
                    pagination->jumpToEvent(m_workspaceRestoreAnchor);
                } else {
                    noteWorkspaceReadHold(false);
                }
            });
    connect(primaryPane()->pagination(), &PaginationController::targetLocated, this,
            [this](int, qreal, bool) { finishWorkspaceAnchorRestore(true); });
    connect(m_eventContext.get(), &ContextController::targetLocated, this,
            [this](int) {
                if (m_workspaceJumpPending
                    && m_eventContext->roomId() == m_workspaceRestoreRoom
                    && m_eventContext->eventId() == m_workspaceRestoreAnchor)
                    finishWorkspaceAnchorRestore(true);
            });
    connect(primaryPane()->pagination(), &PaginationController::navigationChanged, this,
            [this] {
                if (!m_workspaceJumpPending
                    || primaryPane()->pagination()->navigating())
                    return;
                QTimer::singleShot(0, this, [this] {
                    if (m_workspaceJumpPending)
                        finishWorkspaceAnchorRestore(false);
                });
            });
    connect(m_eventContext.get(), &ContextController::openFailed, this,
            [this](const QString &roomId, const QString &eventId,
                   const QString &) {
        if (roomId == m_currentRoomId && primaryPane()->pagination())
            primaryPane()->pagination()->walkToEvent(eventId);
    });
    connect(m_eventContext.get(), &ContextController::restoreFailed,
            primaryPane()->pagination(), &PaginationController::failContextRestore);
    connect(m_eventContext.get(), &ContextController::threadReplyHit, this,
            [this](const QString &roomId, const QString &rootId,
                   const QString &eventId) {
        if (roomId != m_currentRoomId || !primaryPane()->thread())
            return;
        primaryPane()->thread()->openThreadAt(roomId, rootId, eventId);
    });
    primaryPane()->readReceipts()->setClient(m_client.get());
    primaryPane()->readReceipts()->setTimelineModel(primaryPane()->timeline());
    connect(primaryPane()->readReceipts(), &ReadReceiptCoordinator::receiptSent, this,
            [this](const QString &roomId, const QString &, qint64 timestampMs) {
        if (m_activity)
            m_activity->markRoomReadUpTo(roomId, timestampMs);
    });
    connect(primaryPane()->thread(), &ThreadController::threadReadSent, this,
            [this](const QString &roomId, const QString &rootId, qint64 ms) {
        if (m_activity)
            m_activity->markRoomReadUpTo(roomId, ms, rootId);
    });
    connect(m_roomList.get(), &RoomListModel::roomMarkedRead, this,
            [this](const QString &roomId) {
        if (m_activity)
            m_activity->markRoomReadNow(roomId);
    });

    const auto applyRoomActivityVisibility = [this]() {
        const bool shown = m_settings->showRoomActivity();
        primaryPane()->timeline()->setShowRoomActivity(shown);
        const bool members = m_settings->showMembershipEvents();
        const bool profiles = m_settings->showProfileChangeEvents();
        const bool redactions =
            m_settings->showRedactions() || m_settings->showHiddenEvents();
        primaryPane()->timeline()->setShowMembershipEvents(members);
        primaryPane()->timeline()->setShowProfileChangeEvents(profiles);
        primaryPane()->timeline()->setShowRedactions(redactions);
        if (m_eventContext) {
            m_eventContext->model()->setShowRoomActivity(shown);
            m_eventContext->model()->setShowMembershipEvents(members);
            m_eventContext->model()->setShowProfileChangeEvents(profiles);
            m_eventContext->model()->setShowRedactions(redactions);
        }
        if (primaryPane()->thread()) {
            primaryPane()->thread()->model()->setShowRoomActivity(shown);
            primaryPane()->thread()->model()->setShowMembershipEvents(members);
            primaryPane()->thread()->model()->setShowProfileChangeEvents(profiles);
            primaryPane()->thread()->model()->setShowRedactions(redactions);
        }
    };
    applyRoomActivityVisibility();
    connect(m_settings.get(), &SettingsManager::showRoomActivityChanged,
            this, applyRoomActivityVisibility);
    connect(m_settings.get(), &SettingsManager::showMembershipEventsChanged,
            this, applyRoomActivityVisibility);
    connect(m_settings.get(), &SettingsManager::showProfileChangeEventsChanged,
            this, applyRoomActivityVisibility);
    connect(m_settings.get(), &SettingsManager::showHiddenEventsChanged,
            this, applyRoomActivityVisibility);
    connect(m_settings.get(), &SettingsManager::showRedactionsChanged, this,
            [this, applyRoomActivityVisibility] {
                applyRoomActivityVisibility();
                reopenCurrentRoomTimeline();
                if (primaryPane()->thread())
                    primaryPane()->thread()->reopen();
            });
    m_linkPreviews->setClient(m_client.get());
    m_gifTransport->setClient(m_client.get());
    m_gifSend->setClient(m_client.get());
    m_stickers->setClient(m_client.get());

    m_linkPreviews->setAutoLoadUnencrypted(m_settings->autoLoadLinkPreviews());
    m_linkPreviews->setAllowEncrypted(m_settings->loadPreviewsInEncryptedRooms());
    connect(m_settings.get(), &SettingsManager::autoLoadLinkPreviewsChanged,
            this, [this]() {
        m_linkPreviews->setAutoLoadUnencrypted(m_settings->autoLoadLinkPreviews());
    });
    connect(m_settings.get(), &SettingsManager::loadPreviewsInEncryptedRoomsChanged,
            this, [this]() {
        m_linkPreviews->setAllowEncrypted(
            m_settings->loadPreviewsInEncryptedRooms());
    });
    m_linkPreviews->setInlineMedia(m_settings->showLinkMediaInline());
    connect(m_settings.get(), &SettingsManager::showLinkMediaInlineChanged,
            this, [this]() {
        m_linkPreviews->setInlineMedia(m_settings->showLinkMediaInline());
    });

    primaryPane()->timelineScroll()->setWheelSpeedValue(m_settings->timelineWheelSpeed());
    primaryPane()->threadScroll()->setWheelSpeedValue(m_settings->timelineWheelSpeed());
    connect(m_settings.get(), &SettingsManager::timelineWheelSpeedChanged,
            this, [this]() {
        primaryPane()->timelineScroll()->setWheelSpeedValue(m_settings->timelineWheelSpeed());
        primaryPane()->threadScroll()->setWheelSpeedValue(m_settings->timelineWheelSpeed());
    });

    if (auto *guiApp =
            qobject_cast<QGuiApplication *>(QCoreApplication::instance())) {
        refreshMainWindowState();
        refreshAnimationsSuspended();
        connect(guiApp, &QGuiApplication::applicationStateChanged, this,
                [this](Qt::ApplicationState state) {
                    refreshMainWindowState();
                    refreshAnimationsSuspended();
                    if (state == Qt::ApplicationActive) {
                        refreshOwnProfile(kOwnProfileActivationRefreshMs);
                        if (m_messageExpiry)
                            m_messageExpiry->recheck();
                    }
                });
        connect(guiApp, &QGuiApplication::focusWindowChanged, this,
                [this](QWindow *) { refreshMainWindowState(); });
        // QtGui has no window-list changed signal; poll until the main window exists.
        m_mainWindowDiscoveryTimer.setInterval(100);
        connect(&m_mainWindowDiscoveryTimer, &QTimer::timeout, this, [this] {
            refreshAnimationsSuspended();
            if (m_mainWindow)
                m_mainWindowDiscoveryTimer.stop();
        });
        m_mainWindowDiscoveryTimer.start();
        // Orderly shutdown while the window and event dispatcher are still
        // valid, before the QML engine is destroyed.
        connect(guiApp, &QGuiApplication::aboutToQuit, this,
                &AppController::prepareForShutdown);
        if (auto *hints = guiApp->styleHints()) {
            connect(hints, &QStyleHints::colorSchemeChanged, this,
                    [this](Qt::ColorScheme) { Q_EMIT systemDarkModeChanged(); });
        }
        applyAppIcon();
    }

    connect(m_conversations.get(), &ConversationController::conversationReady,
            this, [this](const QString &roomId) {
        const QScopedValueRollback keep(m_statusErrorOwnNavigation, true);
        openRoom(roomId);
    });
    connect(m_conversations.get(), &ConversationController::spaceReady,
            this, [this](const QString &spaceId) {
        const QScopedValueRollback keep(m_statusErrorOwnNavigation, true);
        if (m_spaces)
            m_spaces->setActiveSpaceId(spaceId);
        setCurrentRoomId(QString());
    });
    connect(m_conversations.get(), &ConversationController::spacePlacementFailed,
            this, [this](const QString &) {
        Q_EMIT errorReported(
            tr("The room was created, but adding it to the Space failed."));
    });
    connect(m_conversations.get(), &ConversationController::avatarUploadFailed,
            this, [this](const QString &) {
        Q_EMIT errorReported(
            tr("The room was created, but setting its picture failed."));
    });
    connect(m_uia.get(), &UiaController::signOutFinished, this,
            [this](bool, const QString &) { refreshSessionDevices(); });
    connect(m_passwordChange.get(), &PasswordChangeController::finished, this,
            [this](bool ok, const QString &) {
                if (ok)
                    refreshSessionDevices();
            });
    connect(m_accountManagement.get(), &AccountManagementController::deactivated,
            this, [this] {
                const QString target = m_settings->activeAccountUserId();
                if (!target.isEmpty())
                    removeAccount(target);
            });
    connect(m_discovery.get(), &RoomDiscoveryController::roomJoined,
            this, [this](const QString &roomId) {
        if (m_roomUpgrade && m_roomUpgrade->consumeAbandonedJoin(roomId))
            return;
        openRoom(roomId);
    });
    connect(m_discovery.get(), &RoomDiscoveryController::spaceJoined,
            this, [this](const QString &spaceId) {
        if (m_spaces)
            m_spaces->selectJoinedSpace(spaceId);
        setCurrentRoomId(QString());
    });
    connect(m_discovery.get(), &RoomDiscoveryController::spaceJoinedInPlace,
            this, [this](const QString &spaceId) {
        if (m_spaces)
            m_spaces->selectJoinedSpace(spaceId);
        const QString name = m_client ? m_client->roomInfo(spaceId).name
                                      : QString();
        Q_EMIT noticeReported(name.isEmpty() ? tr("Joined the space")
                                             : tr("Joined %1").arg(name));
    });
    connect(m_discovery.get(), &RoomDiscoveryController::matrixLinkJoined,
            this, &AppController::navigateMatrixLink);
    m_roomUpgrade->setDiscovery(m_discovery.get());
    m_roomUpgrade->setSpaces(m_spaces.get());
    connect(m_roomUpgrade.get(), &RoomUpgradeController::navigateRequested,
            this, &AppController::openRoom);
    connect(m_forward.get(), &ForwardController::forwarded,
            this, &AppController::openRoom);
    connect(m_forward.get(), &ForwardController::forwardFailed, this,
            [this](const QString &, const QString &message) {
        Q_EMIT noticeReported(message);
    });
    connect(m_rtc.get(), &RtcController::availabilityChanged, this,
            [this] {
                ++m_callGateRevision;
                Q_EMIT callGateRevisionChanged();
            });
    {
        auto lastLane = std::make_shared<QString>();
        const auto recheck = [this, lastLane] {
            const QString lane = m_currentRoomId.isEmpty()
                ? QString() : preferredCallLane(m_currentRoomId);
            if (lane == *lastLane)
                return;
            *lastLane = lane;
            ++m_callGateRevision;
            Q_EMIT callGateRevisionChanged();
        };
        connect(m_roomList.get(), &QAbstractItemModel::dataChanged, this,
                recheck);
        connect(m_roomList.get(), &QAbstractItemModel::rowsInserted, this,
                recheck);
        connect(m_roomList.get(), &QAbstractItemModel::modelReset, this,
                recheck);
        connect(this, &AppController::currentRoomIdChanged, this, recheck);
    }
    connect(m_rtc.get(), &RtcController::sessionChanged, this,
            [this](const QString &) {
                ++m_callGateRevision;
                Q_EMIT callGateRevisionChanged();
            });
    connect(m_rtc.get(), &RtcController::sessionChanged, this,
            [this](const QString &roomId) {
                if (roomId.isEmpty() || roomId != m_currentRoomId)
                    return;
                QStringList untrusted;
                for (const QVariant &value :
                     m_rtc->ownOtherDeviceCandidates(roomId)) {
                    const QVariantMap row = value.toMap();
                    if (!row.value(QStringLiteral("trusted")).toBool()) {
                        untrusted.append(
                            row.value(QStringLiteral("deviceId")).toString());
                    }
                }
                if (untrusted.isEmpty()) {
                    m_handoffTrustFetchKey.clear();
                    return;
                }
                untrusted.sort();
                const QString key = roomId + QLatin1Char('|')
                    + untrusted.join(QLatin1Char(','));
                if (key == m_handoffTrustFetchKey)
                    return;
                m_handoffTrustFetchKey = key;
                refreshSessionDevices();
            });
    m_rtc->setEncryptionResolver([this](const QString &roomId) {
        if (roomId.isEmpty() || !m_client)
            return RtcController::RoomEncryption::Unknown;
        const RoomInfo room = m_client->roomInfo(roomId);
        if (room.id.isEmpty() || !room.encryptionKnown)
            return RtcController::RoomEncryption::Unknown;
        return room.encrypted ? RtcController::RoomEncryption::Yes
                              : RtcController::RoomEncryption::No;
    });
    connect(m_roomInfo.get(), &RoomInfoController::roomLeft,
            this, &AppController::closeCurrentRoomNoLongerIn);

    connect(m_auth.get(), &AuthManager::loginSucceeded,
            this, &AppController::onLoginSucceeded);
    connect(m_auth.get(), &AuthManager::loggedOut,
            this, &AppController::onLoggedOut);
    if (lightning::switchtrace::enabled()) {
        connect(this, &AppController::loggedInChanged, this, [this] {
            lightning::switchtrace::noteLoggedIn(loggedIn());
        });
    }
    connect(m_auth.get(), &AuthManager::lastErrorChanged, this,
            &AppController::signInErrorExplainedByCardChanged);
    connect(m_auth.get(), &AuthManager::isLoggingInChanged, this, [this] {
        if (m_auth->isLoggingIn()) {
            retireMatrixLinkNavigation();
            m_backgroundRestore = false;
        }
    });
    connect(m_auth.get(), &AuthManager::logoutPendingChanged, this, [this] {
        if (m_auth->logoutPending())
            retireMatrixLinkNavigation();
    });
    connect(m_auth.get(), &AuthManager::loginFailed, this,
            [this](const QString &reason) {
        ++m_loginFailures;
        m_cardExplainedError =
            std::exchange(m_localSessionRaiseInFlight, false) ? reason : QString{};
        Q_EMIT signInErrorExplainedByCardChanged();
        if (m_abandoningBrowserSignIn)
            return;
        if (lightning::switchtrace::awaitingLogin())
            lightning::switchtrace::finish(lightning::switchtrace::Outcome::Failed);
        if (m_accountSwitching) {
            if (m_sessionPool)
                cancelParkedOpenFor(m_settings->activeAccountUserId());
            if (!m_switchFallbackUserId.isEmpty()) {
                failAccountSwitch(tr("Could not switch accounts — returning "
                                     "to the previous account."));
            } else {
                setAccountSwitching(false);
                setCurrentScreen(LoginScreen);
                Q_EMIT loggedInChanged();
            }
            return;
        }
        if (m_backgroundRestore) {
            qCWarning(lcApp) << "add-account return restore failed — not "
                                "retrying it";
            m_backgroundRestore = false;
        } else if (!m_addAccountReturnTo.isEmpty() && !m_client->isLoggedIn()
            && m_settings->hasSavedAccount(m_addAccountReturnTo)) {
            qCInfo(lcApp) << "add-account attempt failed — restoring"
                          << "slug=" << matrix::app_data::safeUserSlug(
                                 m_addAccountReturnTo);
            if (!reason.isEmpty())
                Q_EMIT errorReported(reason);
            m_backgroundRestore = true;
            m_settings->setActiveAccountUserId(m_addAccountReturnTo);
            if (!m_client->restoreSession())
                m_backgroundRestore = false;
        }
        if (m_currentScreen == BootScreen) {
            qCInfo(lcApp) << "startup restore failed — showing login";
            setCurrentScreen(LoginScreen);
            Q_EMIT loggedInChanged();
        }
    });
    connect(m_client.get(), &MatrixClient::userProfileFinished, this,
            [this](quint64, bool ok, const QString &userId,
                   const QString &displayName, const QString &avatarUrl,
                   const QString &) {
        if (!ok || userId.isEmpty() || userId != m_client->currentUserId())
            return;
        m_accounts->updateProfile(userId, displayName, avatarUrl);
    });
    connect(m_client.get(), &MatrixClient::eventAppended, this,
            [this](const QString &roomId, const TimelineEvent &event) {
        if (event.stateKind != QLatin1String("member_profile")
            || MatrixClient::isThreadTimelineId(roomId) || !m_client
            || event.sender.isEmpty()
            || event.sender != m_client->currentUserId())
            return;
        refreshOwnProfile(kOwnProfileEventRefreshMs);
    });
    connect(m_client.get(), &MatrixClient::ownAvatarChanged, this,
            [this](quint64 opId, bool ok, const QString &error) {
        if (opId == 0 || opId != m_avatarOp)
            return;
        m_avatarOp = 0;
        if (!ok) {
            m_avatarError = error.isEmpty()
                ? tr("The picture could not be saved. Please try again.")
                : error;
            Q_EMIT ownAvatarStateChanged();
            return;
        }
        m_avatarError.clear();
        Q_EMIT ownAvatarStateChanged();
        const QString uid = m_client ? m_client->currentUserId() : QString{};
        if (!uid.isEmpty())
            m_client->fetchUserProfile(uid);
        Q_EMIT ownAvatarSaved();
    });

    connect(m_client.get(), &MatrixClient::ownDisplayNameChanged, this,
            [this](quint64 opId, bool ok, const QString &error) {
        if (opId == 0 || opId != m_displayNameOp)
            return;
        m_displayNameOp = 0;
        if (!ok) {
            m_displayNameError = error.isEmpty()
                ? tr("The display name could not be saved. Please try again.")
                : error;
            Q_EMIT ownDisplayNameStateChanged();
            return;
        }
        m_displayNameError.clear();
        Q_EMIT ownDisplayNameStateChanged();
        const QString uid = m_client ? m_client->currentUserId() : QString{};
        if (!uid.isEmpty())
            m_client->fetchUserProfile(uid);
        Q_EMIT ownDisplayNameSaved();
    });
    connect(m_client.get(), &MatrixClient::loggedOut, this,
            [this] { m_mediaClearRequests.clear(); });
    connect(m_client.get(), &MatrixClient::loggedOut, this,
            &AppController::retireOwnDisplayNameWrite);
    connect(m_client.get(), &MatrixClient::loggedOut, this,
            &AppController::retireOwnAvatarWrite);
    // Hidden images are per account. resetForSession(), not clear(): clear()
    // writes and would erase the persisted list on sign-out.
    connect(m_client.get(), &MatrixClient::loggedOut, this, [this] {
        m_mediaVisibility->resetForSession();
    });
    connect(m_client.get(), &MatrixClient::loggedOut, this, [this] {
        if (m_downloads)
            m_downloads->clear();
    });
    connect(m_client.get(), &MatrixClient::loggedOut, this, [this] {
        ++m_callCaptionAccountEpoch;
        m_callCaptionWasActive = false;
        updateCallCaptionContext();
    });
    connect(m_client.get(), &MatrixClient::errorOccurred,
            this, &AppController::errorReported);
    connect(m_client.get(), &MatrixClient::roomMembershipLost, this,
            [this](const QString &roomId, const QString &loss,
                   const QString &roomName) {
                const bool wasOpen = !roomId.isEmpty() && roomId == m_currentRoomId;
                if (m_panes)
                    m_panes->noteMembershipLoss(roomId, loss);
                closeCurrentRoomNoLongerIn(roomId);
                const QString notice =
                    lightning::rooms::membershipLostNotice(loss, roomName, wasOpen);
                if (!notice.isEmpty())
                    Q_EMIT errorReported(notice);
            });
    auto refreshConnectionStatus = [this]() {
        const MatrixClient::ConnectionState state = m_client->connectionState();
        switch (state) {
        case MatrixClient::Disconnected:
            setConnectionStatus(m_client->isLoggedIn()
                ? tr("Idle")
                : tr("Not connected"));
            break;
        case MatrixClient::Connecting:
            setConnectionStatus(tr("Connecting…"));
            break;
        case MatrixClient::Syncing:
            setConnectionStatus(m_client->initialSyncDone()
                ? tr("Connected")
                : tr("Loading rooms…"));
            break;
        case MatrixClient::Error:
            setConnectionStatus(tr("Error"));
            break;
        case MatrixClient::Offline:
            setConnectionStatus(tr("Offline — retrying"));
            break;
        }
    };
    connect(m_client.get(), &MatrixClient::connectionStateChanged,
            this, refreshConnectionStatus);
    connect(m_client.get(), &MatrixClient::connectionStateChanged, this,
            [this](MatrixClient::ConnectionState state) {
                if (state == MatrixClient::Syncing
                    && m_lastConnectionState
                           != static_cast<int>(MatrixClient::Syncing))
                    retryFailedNotificationModes();
                m_lastConnectionState = static_cast<int>(state);
            });
    connect(m_client.get(), &MatrixClient::pushRulesChanged, this,
            [this] { refreshStoredNotificationModes(); });
    connect(m_client.get(), &MatrixClient::initialSyncDoneChanged, this, [this, refreshConnectionStatus] {
        refreshConnectionStatus();
        if (m_client->initialSyncDone())
            pruneWorkspaceAfterInitialSync();
        Q_EMIT initialSyncDoneChanged();
        if (m_client->initialSyncDone()) {
            refreshStoredNotificationModes();
            if (m_retryNotificationModesWhenSynced)
                retryFailedNotificationModes();
        }
    });
    connect(m_client.get(), &MatrixClient::syncModeChanged,
            this, &AppController::syncModeChanged);
    if (m_localization)
        connect(m_localization.get(), &LocalizationManager::languageChanged,
                m_client.get(), refreshConnectionStatus);
    setConnectionStatus(tr("Not connected"));

#ifdef ENABLE_RUST_SDK_BACKEND
    if (auto *rust = qobject_cast<RustSdkMatrixClient *>(m_client.get())) {
        connect(rust, &RustSdkMatrixClient::keyBackupResult,
                this, [this](const QString &state, const QString &message) {
            if (applyRecoveryInterruptedState(state))
                return;
            Q_EMIT recoveryStateChanged(state, message);
            if (state == QLatin1String("ok") && !m_currentRoomId.isEmpty())
                retryDecryptionInCurrentRoom();
        });
        connect(rust, &MatrixClient::loginSucceeded,
                this, [this, rust](const QString &) {
            clearRecoveryInterruptedNotice();
            Q_EMIT rustDeviceIdChanged();
            rust->refreshOwnDeviceStatus();
            requestOwnDeviceKeyCheck();
            if (!m_ownDeviceKeyTimer.isActive())
                m_ownDeviceKeyTimer.start();
            // Start a fresh crypto epoch for the new session, then capture it
            // at dispatch so a logout before the answer arrives rejects it.
            m_crypto->retireOwnDeviceTrust();
            m_handoffTrustFetchKey.clear();
            m_cryptoHealth->resetForNewGeneration();
            m_cryptoQueryGeneration = m_cryptoHealth->generation();
            if (m_recoveryCenter) {
                m_recoveryCenter->resetForAccount(
                    m_settings ? m_settings->activeAccountUserId() : QString());
            }
            rust->queryCryptoHealth();
        });
        // Re-read once sync has run: loginSucceeded fires before the first
        // /keys/query, so on a first sign-in the own identity is not known
        // yet and would latch as "Cross-signing unavailable", which never
        // prompts for verification.
        connect(rust, &MatrixClient::initialSyncDoneChanged, this, [this, rust] {
            if (!rust->initialSyncDone())
                return;
            rust->refreshOwnDeviceStatus();
            requestOwnDeviceKeyCheck();
            refreshSessionDevices();
            m_cryptoQueryGeneration = m_cryptoHealth->generation();
            rust->queryCryptoHealth();
        });
        m_cryptoHealth->setSupported(true);
        connect(rust, &RustSdkMatrixClient::cryptoHealthUpdated,
                this, [this](const QVariantMap &snapshot) {
            m_cryptoHealth->applySnapshot(snapshot, m_cryptoQueryGeneration);
        });
        connect(rust, &RustSdkMatrixClient::cryptoBootstrapEvent,
                this, [this, rust](const QString &kind, const QString &state,
                                   quint64 count, quint64 inconclusive) {
            m_cryptoBootstrap->applyEvent(kind, state, count, inconclusive);
            if (kind == QLatin1String("verification_state")) {
                m_ownVerificationState = state;
                rust->refreshOwnDeviceStatus();
            }
        });
        connect(rust, &MatrixClient::loginSucceeded, this,
                [this](const QString &) { m_cryptoBootstrap->reset(); });
        connect(rust, &MatrixClient::connectionStateChanged,
                this, [this](MatrixClient::ConnectionState state) {
            m_cryptoHealth->setSyncing(state == MatrixClient::Syncing);
        });
        connect(rust, &MatrixClient::loggedOut, this, [this] {
            clearRecoveryInterruptedNotice();
            m_cryptoHealth->resetForNewGeneration();
            m_cryptoBootstrap->reset();
            if (m_recoveryCenter) {
                m_recoveryCenter->resetForAccount(
                    m_settings ? m_settings->activeAccountUserId() : QString());
            }
            m_sessionDevices.clear();
            m_sessionDevicesLoading = false;
            m_sessionDevicesFailed = false;
            Q_EMIT sessionDevicesChanged();
        });
        connect(rust, &RustSdkMatrixClient::deviceListUpdated,
                this, [this, rust](bool ok, const QVariantList &devices) {
            const bool issueQueued =
                m_crypto->applyOwnDeviceTrustList(ok, devices);
            QVariantList sorted = devices;
            std::sort(sorted.begin(), sorted.end(),
                      [](const QVariant &a, const QVariant &b) {
                const QVariantMap ma = a.toMap();
                const QVariantMap mb = b.toMap();
                const bool ca = ma.value(QStringLiteral("isCurrent")).toBool();
                const bool cb = mb.value(QStringLiteral("isCurrent")).toBool();
                if (ca != cb)
                    return ca;
                return ma.value(QStringLiteral("lastSeen")).toDateTime()
                       > mb.value(QStringLiteral("lastSeen")).toDateTime();
            });
            m_sessionDevices = sorted;
            m_sessionDevicesLoading = false;
            m_sessionDevicesFailed = !ok;
            if (m_recoveryCenter) {
                m_recoveryCenter->setSessionDevices(ok, sorted);
            }
            Q_EMIT sessionDevicesChanged();
            if (issueQueued) {
                m_sessionDevicesLoading = true;
                m_sessionDevicesFailed = false;
                Q_EMIT sessionDevicesChanged();
                rust->requestDeviceList();
            }
        });
        connect(rust, &MatrixClient::deviceRenamed, this,
                [this](quint64 opId, bool ok, const QString &category) {
            if (opId == 0 || opId != m_sessionDeviceRenameOp)
                return;
            m_sessionDeviceRenameOp = 0;
            m_sessionDeviceRenameError = ok
                ? QString()
                : (category == QLatin1String("forbidden")
                       ? tr("The server refused to rename this session.")
                       : tr("The session could not be renamed."));
            Q_EMIT sessionDevicesChanged();
            if (ok)
                refreshSessionDevices();
        });
        connect(this, &AppController::verificationStateChanged,
                this, [this] {
            m_cryptoHealth->setPendingVerificationCount(
                verificationActive() ? 1 : 0);
            const QString wantedKey =
                (m_verificationState == QLatin1String("requested")
                 && !m_verificationFlowId.isEmpty())
                ? notices::verificationNoticeKey(m_verificationFlowId)
                : QString();
            if (!m_verificationNoticeKey.isEmpty()
                && m_verificationNoticeKey != wantedKey) {
                m_notifications->withdrawGeneric(m_verificationNoticeKey);
                m_verificationNoticeKey.clear();
            }
            if (!wantedKey.isEmpty()
                && m_verificationFlowId != m_verificationNotifiedFlow) {
                m_verificationNotifiedFlow = m_verificationFlowId;
                if (notices::verificationNoticeAllowed(
                        m_settings->notificationsEnabled(),
                        m_pushRules && m_pushRules->loaded(),
                        m_pushRules && m_pushRules->masterMute())) {
                    // A display name or localpart, never the full MXID: the
                    // body sits in the desktop's history in plaintext. No
                    // room, so the stricter preview level applies.
                    const QString other = m_verificationIsSelf
                        ? QString()
                        : CallController::presentableCallerName(
                              m_verificationOtherUser, QString());
                    m_verificationNoticeKey = wantedKey;
                    m_notifications->showGeneric(
                        tr("Verification request"),
                        notices::verificationBody(noticePreviewFor(QString()),
                                                  m_verificationIsSelf, other),
                        QString(), QString(),false, wantedKey);
                }
            }
        });
        connect(rust, &MatrixClient::loggedOut,
                this, [this] {
            m_pendingUserVerificationStart.reset();
            m_verificationFlowId.clear();
            m_verificationOtherUser.clear();
            m_verificationOtherDevice.clear();
            m_verificationTargetUserId.clear();
            m_verificationTargetDisplayName.clear();
            m_verificationOpId = 0;
            m_verificationIsSelf = false;
            m_verificationRole.clear();
            m_verificationAccountId.clear();
            m_verificationDirection.clear();
            m_verificationStartAttempt = 0;
            m_verificationCancelReason.clear();
            m_verificationState.clear();
            m_verificationEmojis.clear();
            m_verificationDecimals.clear();
            clearVerificationQr();
            Q_EMIT verificationStateChanged();
            m_sessionTrustState = QStringLiteral("Unknown");
            m_ownVerificationState.clear();
            m_sessionDeviceId.clear();
            m_ownIdentityAvailable = false;
            m_crossSigningAvailable = false;
            m_crypto->retireOwnDeviceTrust();
            m_handoffTrustFetchKey.clear();
            m_ownDeviceKeyTimer.stop();
            const bool wasBroken = m_ownDeviceKeyWatch.broken();
            m_ownDeviceKeyWatch.reset();
            if (wasBroken)
                Q_EMIT encryptionIdentityBrokenChanged();
            if (m_portableKeyImporter)
                m_portableKeyImporter->retire();
            if (m_portableBackup)
                m_portableBackup->setAccountId(QString());
            if (m_recoveryBundleExport)
                m_recoveryBundleExport->setAccountId(QString());
            if (m_archiveExport)
                m_archiveExport->setAccountId(QString());
            m_roomKeyImportState.clear();
            m_roomKeyImportImported = 0;
            m_roomKeyImportTotal = 0;
            m_roomKeyImportAffected = 0;
            m_roomKeyImportMessage.clear();
            m_roomKeyImportRunning = false;
            m_roomKeyImportAffectedRoomIds.clear();
            Q_EMIT securityStateChanged();
            Q_EMIT roomKeyImportStateChanged();
        });
        connect(rust, &RustSdkMatrixClient::verificationRequestReceived,
                this, [this](const QString &flowId, const QString &otherUser,
                             const QString &otherDevice, bool isSelf,
                             bool weStarted) {
            m_verificationFlowId = flowId;
            m_verificationOtherUser = otherUser;
            m_verificationOtherDevice = otherDevice;
            m_verificationTargetUserId.clear();
            m_verificationTargetDisplayName.clear();
            m_verificationOpId = 0;
            m_verificationIsSelf = isSelf;
            m_verificationAccountId = m_client ? m_client->currentUserId() : QString();
            m_verificationDirection = weStarted
                ? QStringLiteral("outgoing") : QStringLiteral("incoming");
            m_verificationStartAttempt = 0;
            m_verificationRole = verificationRoleAtStart(isSelf);
            m_verificationState = QStringLiteral("requested");
            m_verificationEmojis.clear();
            m_verificationDecimals.clear();
            clearVerificationQr();
            Q_EMIT verificationStateChanged();
        });
        connect(rust, &RustSdkMatrixClient::verificationReady,
                this, [this](const QString &flowId) {
            if (flowId != m_verificationFlowId) return;
            if (m_verificationState != QLatin1String("requested")
                && m_verificationState != QLatin1String("starting")
                && m_verificationState
                       != QLatin1String("waiting_for_other_session"))
                return;
            m_verificationState = QStringLiteral("ready");
            Q_EMIT verificationStateChanged();
        });
        connect(rust, &RustSdkMatrixClient::verificationSasReady,
                this, [this](const QString &flowId,
                             const QVariantList &emojis,
                             const QVariantList &decimals) {
            if (flowId.isEmpty() || !verificationEventIsCurrent(flowId)) return;
            m_verificationEmojis = emojis;
            m_verificationDecimals = decimals;
            m_verificationState = QStringLiteral("sas_ready");
            Q_EMIT verificationStateChanged();
        });
        connect(rust, &RustSdkMatrixClient::verificationSasConfirmed,
                this, [this](const QString &flowId) {
            if (flowId != m_verificationFlowId) return;
            if (m_verificationState != QLatin1String("confirming")) return;
            m_verificationState = QStringLiteral("waiting_for_peer");
            Q_EMIT verificationStateChanged();
        });
        connect(rust, &RustSdkMatrixClient::verificationQrReady,
                this, [this](const QString &flowId, int modules,
                             const QByteArray &bits) {
            if (flowId.isEmpty() || flowId != m_verificationFlowId) return;
            if (m_verificationState == QLatin1String("done")
                || m_verificationState == QLatin1String("cancelled")
                || m_verificationState.startsWith(QLatin1String("failed")))
                return;
            const QString token =
                QUuid::createUuid().toString(QUuid::WithoutBraces);
            if (!m_qrCodeStore.setCode(token, modules, bits)) {
                return;
            }
            m_verificationQrToken = token;
            m_verificationQrScanned = false;
            m_verificationQrConfirming = false;
            Q_EMIT verificationStateChanged();
        });
        connect(rust, &RustSdkMatrixClient::verificationQrScanned,
                this, [this](const QString &flowId) {
            if (flowId != m_verificationFlowId) return;
            if (m_verificationQrToken.isEmpty()) return;
            m_verificationQrScanned = true;
            Q_EMIT verificationStateChanged();
        });
        connect(rust, &RustSdkMatrixClient::verificationQrConfirmed,
                this, [this](const QString &flowId) {
            if (flowId != m_verificationFlowId) return;
            if (m_verificationQrToken.isEmpty()) return;
            m_verificationQrConfirming = true;
            Q_EMIT verificationStateChanged();
        });
        connect(rust, &RustSdkMatrixClient::verificationQrDismissed,
                this, [this](const QString &flowId, const QString &) {
            if (flowId != m_verificationFlowId) return;
            if (m_verificationQrToken.isEmpty()) return;
            clearVerificationQr();
            Q_EMIT verificationStateChanged();
        });
        connect(rust, &RustSdkMatrixClient::verificationDone,
                this, [this, rust](const QString &flowId) {
            if (flowId.isEmpty() || !verificationEventIsCurrent(flowId)) return;
            const QString completedPeer = m_verificationDirection
                    == QLatin1String("outgoing")
                ? m_verificationTargetUserId : QString();
            m_verificationState = QStringLiteral("done");
            m_verificationStartAttempt = 0;
            m_verificationFailureCategory.clear();
            m_verificationOpId = 0;
            clearVerificationQr();
            Q_EMIT verificationStateChanged();
            if (!completedPeer.isEmpty())
                Q_EMIT verificationPeerCompleted(completedPeer);
            // Re-query SDK trust; only the SDK snapshot may promote to
            // "Verified".
            rust->refreshOwnDeviceStatus();
            requestOwnDeviceKeyCheck();
            if (!m_currentRoomId.isEmpty()) {
                qCInfo(lcApp) << "verification=done; retrying decryption in"
                              << matrix::e2ee::redactId(m_currentRoomId);
                retryDecryptionInCurrentRoom();
            }
            refreshCryptoHealth();
        });
        connect(rust, &RustSdkMatrixClient::verificationCancelled,
                this, [this](const QString &flowId, const QString &category,
                             quint64 attempt, int weStarted) {
            if (!verificationEventIsCurrent(flowId, attempt, weStarted)) return;
            m_verificationCancelReason = normalizedVerificationCategory(category);
            m_verificationFailureCategory.clear();
            m_verificationStartAttempt = 0;
            m_verificationState = QStringLiteral("cancelled");
            clearVerificationQr();
            Q_EMIT verificationStateChanged();
        });
        connect(rust, &RustSdkMatrixClient::verificationFailed,
                this, [this](const QString &flowId, const QString &category,
                             quint64 attempt, int weStarted) {
            if (!verificationEventIsCurrent(flowId, attempt, weStarted)) return;
            m_verificationCancelReason.clear();
            m_verificationFailureCategory = normalizedVerificationCategory(category);
            m_verificationStartAttempt = 0;
            m_verificationState = QStringLiteral("failed");
            clearVerificationQr();
            Q_EMIT verificationStateChanged();
        });

        connect(rust, &RustSdkMatrixClient::verificationRequestStarted,
                this, [this](const QString &flowId,
                             const QString &otherUser,
                             bool isSelf) {
            // Other-user starts arrive on verificationUserRequestStarted with
            // the explicit target; anything else here would be unsolicited.
            if (!isSelf || flowId.isEmpty()) return;
            m_verificationFlowId = flowId;
            m_verificationOtherUser = otherUser;
            m_verificationOtherDevice.clear();
            m_verificationTargetUserId.clear();
            m_verificationTargetDisplayName.clear();
            m_verificationOpId = 0;
            m_verificationIsSelf = isSelf;
            m_verificationAccountId = m_client ? m_client->currentUserId() : QString();
            m_verificationDirection = QStringLiteral("outgoing");
            m_verificationStartAttempt = 0;
            m_verificationRole = verificationRoleAtStart(isSelf);
            m_verificationState = QStringLiteral("waiting_for_other_session");
            m_verificationEmojis.clear();
            m_verificationDecimals.clear();
            clearVerificationQr();
            Q_EMIT verificationStateChanged();
        });
        connect(rust, &RustSdkMatrixClient::verificationUserRequestStarted,
                this, [this, rust](const QString &flowId,
                                   const QString &otherUser,
                                   quint64 lifecycle,
                                   quint64 opId,
                                   const QString &targetUserId) {
            if (!hasCurrentUserVerificationStart())
                return;
            const auto &start = *m_pendingUserVerificationStart;
            if (start.client.data() != rust || flowId.isEmpty()
                || start.generation == 0 || lifecycle == 0
                || opId != start.opId || lifecycle != start.lifecycle
                || targetUserId != start.targetUserId
                || otherUser != start.targetUserId)
                return;
            const bool cancelled = start.cancelled;
            m_pendingUserVerificationStart.reset();
            if (cancelled) {
                rust->cancelVerification(flowId);
                return;
            }
            if (m_verificationState != QLatin1String("starting")
                || opId != m_verificationOpId
                || targetUserId != m_verificationTargetUserId)
                return;
            m_verificationFlowId = flowId;
            m_verificationOtherUser = otherUser;
            m_verificationOtherDevice.clear();
            m_verificationIsSelf = false;
            m_verificationDirection = QStringLiteral("outgoing");
            m_verificationRole = QStringLiteral("other_user");
            m_verificationState = QStringLiteral("waiting_for_other_session");
            m_verificationOpId = 0;
            m_verificationCancelReason.clear();
            m_verificationFailureCategory.clear();
            m_verificationEmojis.clear();
            m_verificationDecimals.clear();
            clearVerificationQr();
            Q_EMIT verificationStateChanged();
        });
        connect(rust, &RustSdkMatrixClient::verificationUserRequestStartFailed,
                this, [this, rust](const QString &targetUserId,
                                   quint64 opId,
                                   const QString &category,
                                   quint64 lifecycle) {
            if (!hasCurrentUserVerificationStart())
                return;
            const auto &start = *m_pendingUserVerificationStart;
            if (start.client.data() != rust || opId != start.opId
                || lifecycle != start.lifecycle
                || targetUserId != start.targetUserId)
                return;
            const bool cancelled = start.cancelled;
            m_pendingUserVerificationStart.reset();
            if (cancelled || m_verificationState != QLatin1String("starting")
                || opId != m_verificationOpId
                || targetUserId != m_verificationTargetUserId)
                return;
            m_verificationFlowId.clear();
            m_verificationOpId = 0;
            m_verificationCancelReason.clear();
            m_verificationFailureCategory = normalizedVerificationCategory(category);
            m_verificationState = QStringLiteral("failed");
            clearVerificationQr();
            Q_EMIT verificationStateChanged();
        });

        // Cross-signing snapshot and room-key import lifecycle.
        //
        // The label reads `deviceCrossSigned` (the fallback before the first
        // verification_state, and required for Verified after it), never
        // Device::is_verified(): matrix-sdk marks our own device locally
        // trusted when it creates it, so is_verified() is always true here and
        // would also suppress the verify-this-session prompt
        // (sessionVerificationNeeded()).
        connect(rust, &RustSdkMatrixClient::ownDeviceStatusUpdated,
                this, [this](const QString &deviceId,
                             bool ownIdentityAvailable,
                             bool,
                             bool deviceCrossSigned,
                             bool hasMaster,
                             bool hasSelf,
                             bool hasUser) {
            // Any own identity or device update makes an earlier list stale.
            m_crypto->clearOwnDeviceTrust();
            m_sessionDeviceId = deviceId;
            m_ownIdentityAvailable = ownIdentityAvailable;
            m_crossSigningAvailable = hasMaster || hasSelf || hasUser
                                      || ownIdentityAvailable;
            m_sessionTrustState = sessionTrustStateFor(
                m_ownVerificationState, ownIdentityAvailable, deviceCrossSigned);
            if (m_sessionTrustState == QLatin1String("Verified") && m_settings)
                m_settings->setVerificationWarningDismissed(false);
            Q_EMIT securityStateChanged();
            Q_EMIT rustDeviceIdChanged();
        });
        // Surface a device whose identity key cannot decrypt anything. The
        // latch lives in OwnDeviceKeyWatch so "could not be established" is
        // never presented as "your encryption is destroyed".
        connect(rust, &RustSdkMatrixClient::ownDeviceIdentityKeyChecked,
                this, [this](bool established, bool matchesServer) {
            if (!established) {
                applyOwnDeviceKeyAgreement(
                    matrix::crypto::KeyAgreement::Unknown);
                return;
            }
            if (!matchesServer)
                m_crypto->clearOwnDeviceTrust();
            applyOwnDeviceKeyAgreement(
                matchesServer ? matrix::crypto::KeyAgreement::Matches
                              : matrix::crypto::KeyAgreement::Mismatch);
        });
        connect(m_portableKeyImporter.get(), &PortableBackupKeyImporter::started,
                this, [this](quint64 opId) {
            if (opId != m_standaloneImportOp)
                return;
            m_roomKeyImportState = QStringLiteral("importing");
            m_roomKeyImportImported = 0;
            m_roomKeyImportTotal = 0;
            m_roomKeyImportAffected = 0;
            m_roomKeyImportMessage.clear();
            m_roomKeyImportRunning = true;
            m_roomKeyImportAffectedRoomIds.clear();
            Q_EMIT roomKeyImportStateChanged();
        });
        connect(m_portableKeyImporter.get(), &PortableBackupKeyImporter::progress,
                this, [this](quint64 opId, int imported, int total) {
            if (opId != m_standaloneImportOp)
                return;
            m_roomKeyImportImported = imported;
            m_roomKeyImportTotal = total;
            Q_EMIT roomKeyImportStateChanged();
        });
        connect(m_portableKeyImporter.get(), &PortableBackupKeyImporter::finished,
                this, [this](quint64 opId, int imported, int total, int affected,
                             const QStringList &roomIds) {
            if (opId != m_standaloneImportOp)
                return;
            m_standaloneImportOp = 0;
            m_roomKeyImportImported = imported;
            m_roomKeyImportTotal = total;
            m_roomKeyImportAffected = affected;
            m_roomKeyImportAffectedRoomIds = roomIds;
            m_roomKeyImportMessage.clear();
            m_roomKeyImportRunning = false;
            m_roomKeyImportState = QStringLiteral("done");
            Q_EMIT roomKeyImportStateChanged();
            Q_EMIT roomKeyImportCompleted(imported, total, affected);
        });
        connect(m_portableKeyImporter.get(), &PortableBackupKeyImporter::failed,
                this, [this](quint64 opId, const QString &category) {
            if (opId != m_standaloneImportOp)
                return;
            m_standaloneImportOp = 0;
            m_roomKeyImportRunning = false;
            m_roomKeyImportState = QStringLiteral("failed");
            if (category == QLatin1String("bad_passphrase")) {
                m_roomKeyImportMessage = tr(
                    "The passphrase is incorrect or the key export is corrupted.");
            } else if (category == QLatin1String("invalid_file")
                       || category == QLatin1String("file_too_large")) {
                m_roomKeyImportMessage = tr(
                    "The selected file is not a supported encrypted Matrix "
                    "room-key export.");
            } else if (category == QLatin1String("unsupported_work_factor")) {
                m_roomKeyImportMessage = tr(
                    "This key export asks for more key-derivation work than "
                    "Lightning will perform.");
            } else if (category == QLatin1String("indeterminate")) {
                m_roomKeyImportMessage = tr(
                    "The room-key import was interrupted before its result was "
                    "known. It may still complete.");
            } else if (category == QLatin1String("read_failed")) {
                m_roomKeyImportMessage = tr(
                    "Lightning could not read the selected file.");
            } else if (category == QLatin1String("already_running")) {
                m_roomKeyImportMessage = tr(
                    "A room-key import is already in progress.");
            } else if (category == QLatin1String("not_signed_in")) {
                m_roomKeyImportMessage = tr("Not signed in.");
            } else if (category == QLatin1String("retired")) {
                m_roomKeyImportMessage = tr(
                    "The room-key import stopped because the account changed.");
            } else {
                m_roomKeyImportMessage = tr("Room-key import failed.");
            }
            Q_EMIT roomKeyImportStateChanged();
        });
        connect(rust, &RustSdkMatrixClient::roomKeyImportRefused,
                this, [this](const QString &category, const QString &message,
                             quint64 opId, bool authenticateOnly) {
            if (opId != 0) {
                if (authenticateOnly)
                    m_portableKeyImporter->backendAuthFailed(opId, category);
                else
                    m_portableKeyImporter->backendFailed(opId, category);
                return;
            }
            m_roomKeyImportMessage = category == QLatin1String("already_running")
                ? tr("A room-key import is already in progress.") : message;
            if (!m_roomKeyImportRunning)
                m_roomKeyImportState = QStringLiteral("failed");
            Q_EMIT roomKeyImportStateChanged();
        });
        connect(rust, &RustSdkMatrixClient::roomKeysApplied,
                this, [this](const QString &roomId, int sessionCount) {
            Q_UNUSED(sessionCount);
            if (roomId != m_currentRoomId)
                return;
            m_roomKeyImportMessage =
                tr("Imported room keys applied to the open timeline.");
            Q_EMIT roomKeyImportStateChanged();
        });
        connect(rust, &RustSdkMatrixClient::localSessionResetRequired,
                this, [this](const QString &reasonCode, const QString &userId,
                             const QString &homeserver) {
            setLocalSessionFailure(reasonCode, userId, homeserver);
            setLocalRustResetRequired(true);
        });
        // Same payload for conditions a local reset cannot repair (missing
        // store, revoked token, contested ownership): the destructive action
        // is never armed, since deleting local data would not help and could
        // throw away the only copy of room keys.
        connect(rust, &RustSdkMatrixClient::localSessionBlocked,
                this, [this](const QString &reasonCode, const QString &userId,
                             const QString &homeserver) {
            setLocalSessionFailure(reasonCode, userId, homeserver);
            setLocalRustResetRequired(false);
            if (reasonCode == QLatin1String("access_token_revoked")
                || reasonCode == QLatin1String("access_token_expired")) {
                m_accounts->markSessionRevoked(userId);
                if (m_client->isLoggedIn()) {
                    QMetaObject::invokeMethod(this, [this, userId] {
                        endRevokedSession(userId);
                    }, Qt::QueuedConnection);
                }
            } else if (reasonCode == QLatin1String("secret_backend_unavailable")
                       && m_client->isLoggedIn()
                       && userId == m_client->currentUserId()) {
                QMetaObject::invokeMethod(this, [this, userId] {
                    endRevokedSession(userId);
                }, Qt::QueuedConnection);
            }
        });
        connect(rust, &RustSdkMatrixClient::localSessionCleanupFinished,
                this, [this](bool ok, const QString &message) {
            setLocalRustResetRequired(!ok);
            if (ok)
                clearLocalSessionFailure();
            if (!m_pendingRemovalUserId.isEmpty()
                && m_pendingRemovalAwaitBackendCleanup)
                finishPendingBackendRemoval(ok);
            if (m_resetResultPending) {
                m_resetResultPending = false;
                Q_EMIT localRustStoreResetResult(ok, message);
            }
        });
    }
#endif

    m_liveAccountsLabsAvailable =
        !qEnvironmentVariableIsSet("LIGHTNING_LABS_LIVE_ACCOUNTS")
        || lightning::switchtrace::enabledFromEnvValue(
            qgetenv("LIGHTNING_LABS_LIVE_ACCOUNTS"));
    if (m_liveAccountsLabsAvailable) {
        connect(m_settings.get(),
                &SettingsManager::labsConcurrentAccountsChanged, this,
                [this] { applyLiveAccountsLabs(); });
        applyLiveAccountsLabs();
    } else {
        qCInfo(lcApp) << "live accounts (Labs) forced off by LIGHTNING_LABS_LIVE_ACCOUNTS";
    }

    // Startup with a saved account is a restoration state: the login form
    // must not instantiate until the outcome is known. Success reaches
    // MainScreen via loginSucceeded, every failure via loginFailed. The mock
    // restores from its account registry. Screenshot-demo mode runs its own
    // restore from beginScreenshotDemo, so this one must not race it.
    const bool sessionReadable = !m_screenshotDemo && m_settings->hasSession();
    if (!m_screenshotDemo && !sessionReadable)
        explainUnrestoredLaunch();
    connect(m_settings.get(), &SettingsManager::accountsChanged, this, [this] {
        if (m_keyringUnavailable)
            refreshKeyringUnavailable();
    });
    const bool hasRestorableSession = !m_screenshotDemo
        && (sessionReadable
            || (m_backend == MockBackend
                && !m_settings->activeAccountUserId().isEmpty()));
    if (hasRestorableSession) {
        setCurrentScreen(BootScreen);
        if (lightning::switchtrace::enabled()) {
            lightning::switchtrace::begin(QString(),
                                          m_settings->activeAccountUserId(),
                                          lightning::switchtrace::Path::Startup);
        }
        if (!m_client->restoreSession()) {
            lightning::switchtrace::finish(
                lightning::switchtrace::Outcome::Failed);
            setCurrentScreen(LoginScreen);
        }
        Q_EMIT rustDeviceIdChanged();
    }
}

void AppController::scheduleVoicePrefetchUpdate()
{
    if (m_voicePrefetchQueued)
        return;
    m_voicePrefetchQueued = true;
    QMetaObject::invokeMethod(this, [this] {
        m_voicePrefetchQueued = false;
        updateVoicePrefetch();
    }, Qt::QueuedConnection);
}

void AppController::resetVoicePrefetch()
{
    m_voicePrefetchKey.clear();
    m_voicePrefetchOwned = false;
}

void AppController::updateVoicePrefetch()
{
    QString wanted;
    QVariantMap next;
    if (m_voicePlayback->active() && m_voicePlayback->isVoice()) {
        bool known = false;
        const QVariantList run = liveVoiceRun(m_voicePlayback->roomId(),
                                              m_voicePlayback->eventId(),
                                              m_voicePlayback->threadRootId(),
                                              &known);
        if (known)
            m_voicePlayback->setUpNext(run);
        const QVariantList queue = m_voicePlayback->upNext();
        if (!queue.isEmpty()) {
            next = queue.constFirst().toMap();
            wanted = next.value(QStringLiteral("mediaKey")).toString();
        }
    }
    if (wanted == m_voicePrefetchKey)
        return;
    const QString old = m_voicePrefetchKey;
    const bool ownedOld = m_voicePrefetchOwned;
    m_voicePrefetchKey = wanted;
    m_voicePrefetchOwned = false;
    if (!old.isEmpty() && old != m_voicePlayback->mediaKey()) {
        ++m_voicePrefetchDrops;
        if (ownedOld && m_mediaBridge)
            m_mediaBridge->cancelPrefetch(old);
    }
    if (wanted.isEmpty() || !m_mediaBridge || !m_mediaBridge->supported()
        || !m_settings->videoPrefetchEnabled())
        return;
    double size = next.value(QStringLiteral("fileSize")).toDouble();
    if (size <= 0)
        size = m_settings->knownMediaSizeBytes(wanted);
    const bool alreadyPrefetching = m_mediaBridge->hasPrefetch(wanted);
    m_mediaBridge->prefetchPlayable(wanted, size);
    m_voicePrefetchOwned =
        !alreadyPrefetching && m_mediaBridge->hasPrefetch(wanted);
}

void AppController::refreshAnimationsSuspended()
{
    bool suspended =
        QGuiApplication::applicationState() != Qt::ApplicationActive;
    if (QQuickWindow *window = mainWindow()) {
        const QWindow::Visibility visibility = window->visibility();
        // Hidden, minimized and non-renderable windows present no frames; a
        // running animation there only decodes and wakes the process.
        if (!window->isVisible() || !window->isExposed()
            || visibility == QWindow::Hidden
            || visibility == QWindow::Minimized)
            suspended = true;
    }
    if (suspended == m_animationsSuspended)
        return;
    m_animationsSuspended = suspended;
    Q_EMIT animationsSuspendedChanged();
}

AppController::~AppController()
{
    if (m_callCaptions)
        m_callCaptions->setEnabledForCall(false);
#ifdef LIGHTNING_ENABLE_LOCAL_AI
    if (m_ai)
        m_ai->clearAll();
#endif
    lightning::clipboard::writeNotifier() = {};
    if (m_workspaces)
        m_workspaces->flushNow();
    // Live accounts (Labs): the pool may be destroyed only after its hosts
    // were retired and awaited (SessionPool's contract), and it points at
    // members destroyed before m_client. A quit has done both already
    // (prepareForShutdown); a controller torn down without one (tests) does
    // them here, while everything the pool points at is alive.
    if (m_sessionPool) {
        m_sessionPool->disconnect(this);
        if (!m_liveAccountsQuitBegun) {
            m_liveAccountsQuitBegun = true;
            m_liveAccountsQuitTimer.start();
            m_sessionPool->beginQuit();
        }
        const qint64 remaining = std::max<qint64>(
            0, m_liveAccountsQuitBudgetMs - m_liveAccountsQuitTimer.elapsed());
        m_sessionPool->waitForQuit(int(remaining));
        m_parkedOpenTimer.reset();
        m_sessionPool.reset();
        m_accountList.reset();
        m_accountActivity.reset();
    }
    delete m_retiredLivePool.data();
    delete m_retiredAccountList.data();
    delete m_retiredAccountActivity.data();
    // Members die in reverse declaration order. ~SfuCallController always
    // emits stateChanged (Idle -> Ended, even with no call), and our lambdas
    // on it touch m_messageSearch and m_voicePlayback, already destroyed: a
    // use-after-free at exit (timeline-pane-qml, 2026-10-07). m_rtc's lambdas
    // read members destroyed before it too. Cut these senders off first.
    if (m_groupCall)
        m_groupCall->disconnect(this);
    if (m_calls)
        m_calls->disconnect(this);
    if (primaryPane()->timelineScroll())
        primaryPane()->timelineScroll()->disconnect(this);
    if (m_rtc)
        m_rtc->disconnect(this);
    // Panes and their threads are QObject children and die after the AI member
    // they would call.
    for (ConversationPane *pane : findChildren<ConversationPane *>()) {
        if (ThreadController *thread = pane->thread())
            thread->disconnect(this);
        pane->disconnect(this);
    }
}

bool AppController::notificationActionIsForCurrentAccount(
    const QString &accountUserId)
{
    const QString current = m_client ? m_client->currentUserId() : QString();
    const bool currentAccount = !current.isEmpty() && accountUserId == current;
    qCWarning(lcApp) << "notification action could not reach its account"
                     << matrix::app_data::safeUserSlug(accountUserId);
    if (m_notifications && m_settings && m_settings->notificationsEnabled()) {
        m_notifications->showGeneric(
            tr("Lightning"),
            tr("That notification's account is not available, so nothing was "
               "sent. Open that account and try again."));
    }
    return currentAccount;
}

bool AppController::claimAccountBoundOpen(const QString &accountUserId,
                                          const QString &roomId,
                                          const QString &eventId,
                                          const QString &threadRootId)
{
    // Consume the following legacy signal even when the named account is refused.
    m_claimedOpen = ClaimedOpen{ roomId, eventId, threadRootId };
    if (!m_settings->hasSavedAccount(accountUserId)) {
        Q_EMIT errorReported(tr("That account is not signed in on this device."));
        return true;
    }
    if (m_sessionPool)
        return claimCrossAccountOpen(accountUserId, roomId, eventId, threadRootId);
    Q_EMIT errorReported(tr("Switch to that account and try again."));
    return true;
}

void AppController::applyStrictDeviceTrust()
{
#ifdef ENABLE_RUST_SDK_BACKEND
    RustSdkMatrixClient::setStrictDeviceTrust(m_settings->strictDeviceTrust());
#endif
}

bool AppController::strictDeviceTrustEffective() const
{
#ifdef ENABLE_RUST_SDK_BACKEND
    if (m_backend == RustBackend && m_client) {
        if (const auto *rust =
                qobject_cast<const RustSdkMatrixClient *>(m_client.get()))
            return rust->strictDeviceTrustEffective();
    }
#endif
    return m_strictDeviceTrustEffective;
}

void AppController::applyKeepMediaOnDevice()
{
#ifdef ENABLE_RUST_SDK_BACKEND
    RustSdkMatrixClient::setKeepMediaOnDevice(m_settings->keepMediaOnDevice());
#endif
}

void AppController::applyEventCacheRetentionDays()
{
#ifdef ENABLE_RUST_SDK_BACKEND
    RustSdkMatrixClient::setEventCacheRetentionDays(
        m_settings->eventCacheRetentionDays());
#endif
}

void AppController::applyStoreProtectionPreference()
{
    // Request only: the next store open decides, toggling never reopens one.
#ifdef ENABLE_RUST_SDK_BACKEND
    if (m_client) {
        if (auto *rust = qobject_cast<RustSdkMatrixClient *>(m_client.get()))
            rust->setStoreProtectionRequested(m_settings->labsProtectFreshStores());
    }
#endif
}

bool AppController::storeProtectionAvailable() const
{
    bool rustBackend = m_storeProtectionActualForTestSet;
#ifdef ENABLE_RUST_SDK_BACKEND
    rustBackend = rustBackend
        || (m_client && qobject_cast<RustSdkMatrixClient *>(m_client.get()));
#endif
    const bool secureBackend = m_settings && m_settings->secretsAreSecure();
    // New accounts' keys go to the configured secret store, not the active account's vault.
    return SettingsManager::storeProtectionCapabilityAvailable(
        rustBackend, secureBackend, false);
}

void AppController::refreshStoreProtectionState()
{
    const QString userId = m_accounts ? m_accounts->activeUserId() : QString();
    QString actual;
#ifdef ENABLE_RUST_SDK_BACKEND
    if (m_client && !userId.isEmpty()) {
        if (auto *rust = qobject_cast<RustSdkMatrixClient *>(m_client.get())) {
            if (rust->currentUserId() == userId)
                actual = rust->storeProtectionState();
        }
    }
#endif
    if (m_storeProtectionActualForTestSet)
        actual = m_storeProtectionActualForTest;
    const QString token = SettingsManager::computedStoreProtectionStatus(actual);
    const bool available = storeProtectionAvailable();
    if (token != m_storeProtectionState || userId != m_storeProtectionUserId
        || available != m_lastStoreProtectionAvailable) {
        m_storeProtectionState = token;
        m_storeProtectionUserId = userId;
        m_lastStoreProtectionAvailable = available;
        Q_EMIT storeProtectionStateChanged();
    }
}

void AppController::setStoreProtectionActualForTest(const QString &actualState)
{
    m_storeProtectionActualForTest = actualState;
    m_storeProtectionActualForTestSet = !actualState.isEmpty();
    refreshStoreProtectionState();
}

void AppController::dropStoreProtectionState()
{
    m_storeProtectionActualForTest.clear();
    m_storeProtectionActualForTestSet = false;
    m_storeProtectionUserId.clear();
    const bool available = storeProtectionAvailable();
    const bool availabilityChanged = available != m_lastStoreProtectionAvailable;
    m_lastStoreProtectionAvailable = available;
    if (m_storeProtectionState != QLatin1String("unsupported")
        || availabilityChanged) {
        m_storeProtectionState = QStringLiteral("unsupported");
        Q_EMIT storeProtectionStateChanged();
    }
}

QString AppController::mediaKeepState() const
{
    return m_client ? m_client->mediaKeepState() : QString();
}

quint64 AppController::clearStoredMedia()
{
    if (!m_client)
        return 0;
    const quint64 opId = m_client->clearStoredMedia();
    if (opId != 0 && m_settings)
        m_mediaClearRequests.insert(opId, {m_settings->activeAccountUserId(),
                                           m_settings->deviceId()});
    return opId;
}

void AppController::applyPrivacyPreferences()
{
    if (m_client)
        m_client->setReadReceiptPrivacy(m_settings->readReceiptMode());
    if (primaryPane()->composer())
        primaryPane()->composer()->setTypingNotificationsEnabled(
            m_settings->sendTypingNotifications());
}

ConversationPane *AppController::focusedPane() const
{
    if (m_panes && m_panes->focusedPane())
        return m_panes->focusedPane();
    return m_primaryPane.get();
}

PaneManager *AppController::panes() const
{
    return m_panes.get();
}

std::shared_ptr<lightning::WorkPermits> AppController::workPermitsForTest() const
{
    return m_resourcePolicy ? m_resourcePolicy->workPermits() : nullptr;
}

WorkspaceController *AppController::workspaces() const
{
    return m_workspaces.get();
}

void AppController::setAnchorPersistenceForTest(bool on)
{
    m_anchorPersistenceForTest = on;
    if (m_primaryAnchorStore)
        m_primaryAnchorStore->setPersistence(anchorPersistenceEnabled());
}

ConversationPane *AppController::createExtraPane(const QString &paneId)
{
    auto *pane = new ConversationPane(this);
    pane->setPaneId(paneId);
    if (m_resourcePolicy) {
        const auto permits = m_resourcePolicy->workPermits();
        pane->composer()->attachments()->setWorkPermits(permits);
        pane->thread()->attachments()->setWorkPermits(permits);
    }
    wireExtraPane(pane);
    wireAiPane(pane);
    return pane;
}

void AppController::refreshResourcePolicyInteraction()
{
    if (m_resourcePolicy && focusedPane())
        m_resourcePolicy->setInteracting(focusedPane()->timelineScroll()->motionActive());
}

void AppController::wireAiPane(ConversationPane *pane)
{
#ifdef LIGHTNING_ENABLE_LOCAL_AI
    if (!pane)
        return;
    const QString paneId = pane->paneId();
    const QString prefix = paneId + QChar(0x1f);
    const auto invalidatePane = [this, prefix] {
        for (auto it = m_aiSourceContent.begin(); it != m_aiSourceContent.end();) {
            if (it.key().startsWith(prefix))
                it = m_aiSourceContent.erase(it);
            else
                ++it;
        }
        if (m_ai) {
            m_ai->revalidateSources();
            m_ai->dictation()->revalidate();
        }
    };
    connect(pane, &ConversationPane::targetChanged, this, invalidatePane);
    connect(pane, &QObject::destroyed, this, invalidatePane);
    if (ThreadController *thread = pane->thread()) {
        connect(thread, &ThreadController::stateChanged, this, [this, prefix, thread] {
            const QString activeRoot = thread->active() ? thread->rootEventId() : QString();
            for (auto it = m_aiSourceContent.begin();
                 it != m_aiSourceContent.end();) {
                const QString view = it.key().section(QChar(0x1f), 1, 1);
                if (it.key().startsWith(prefix) && !view.isEmpty() && view != activeRoot)
                    it = m_aiSourceContent.erase(it);
                else
                    ++it;
            }
            if (m_ai) {
                m_ai->revalidateSources();
                m_ai->dictation()->revalidate();
            }
        });
    }
#else
    Q_UNUSED(pane);
#endif
}

ConversationPane *AppController::paneForAiEvent(const QString &roomId,
                                                const QString &eventId) const
{
    if (!m_panes || roomId.isEmpty())
        return nullptr;
    const auto hasEvent = [&eventId](ConversationPane *pane) {
        ThreadController *thread = pane->thread();
        return (thread && thread->active()
                && !thread->model()->messageDetails(eventId).isEmpty())
            || !pane->timeline()->messageDetails(eventId).isEmpty();
    };
    ConversationPane *focused = m_panes->focusedPane();
    if (focused && focused->roomId() == roomId && hasEvent(focused))
        return focused;
    ConversationPane *fallback = nullptr;
    for (ConversationPane *pane : m_panes->panes()) {
        if (!pane || pane->roomId() != roomId)
            continue;
        if (hasEvent(pane))
            return pane;
        if (!fallback)
            fallback = pane;
    }
    return fallback;
}

void AppController::wireExtraPane(ConversationPane *pane)
{
    if (!pane)
        return;
    MessageComposer *composer = pane->composer();
    if (m_resourcePolicy) {
        const auto permits = m_resourcePolicy->workPermits();
        composer->attachments()->setWorkPermits(permits);
        pane->thread()->attachments()->setWorkPermits(permits);
    }
    composer->attachments()->setStagedImages(&m_stagedImages);
    if (m_resourcePolicy) {
        const auto permits = m_resourcePolicy->workPermits();
        composer->attachments()->setWorkPermits(permits);
        pane->thread()->attachments()->setWorkPermits(permits);
    }
    composer->setDraftStore(m_draftStore.get());
    composer->setClient(m_client.get());
    composer->setTypingNotificationsEnabled(
        m_settings->sendTypingNotifications());
    composer->setEmojiAutoConvertEnabled(
        m_settings->emojiShortcodeAutoConvert());
    composer->setEmoticonSearch([this](const QString &prefix, int limit) {
        m_stickers->refreshIfStale();
        return m_stickers->findEmoticons(prefix, limit);
    });
    composer->setEmoticonResolver([this](const QString &shortcode) {
        return m_stickers->uniqueEmoticonUrl(shortcode);
    });
    composer->setUnicodeEmojiSearch([this](const QString &prefix, int limit) {
        return m_emojiCatalog->completionsForPrefix(prefix, limit);
    });
    composer->setUnicodeShortcodeResolver([this](const QString &code) {
        return m_emojiCatalog->emojiForShortcode(code);
    });
    composer->setUnicodeEmojiUseRecorder([this](const QString &emoji) {
        m_emojiCatalog->recordUse(emoji);
    });
    composer->setCustomEmojiUseRecorder([this](const QVariantMap &row) {
        m_stickers->recordCustomUse(row);
    });
    composer->setThreadDraftKey([pane] {
        return MatrixClient::threadTimelineId(pane->thread()->roomId(),
                                              pane->thread()->rootEventId());
    });
    pane->richComposerBridge()->setThread(pane->thread());

    TimelineModel *timeline = pane->timeline();
    timeline->setClient(m_client.get());
    timeline->setProfileResolver(m_userProfiles.get());
    timeline->setHideThreadReplies(m_settings->hideThreadReplies());
    timeline->setShowRoomActivity(m_settings->showRoomActivity());
    timeline->setShowMembershipEvents(m_settings->showMembershipEvents());
    timeline->setShowProfileChangeEvents(m_settings->showProfileChangeEvents());
    timeline->setShowRedactions(m_settings->showRedactions()
                               || m_settings->showHiddenEvents());
    const int groupWindow = m_settings->layoutPreset()
        == SettingsManager::kLayoutPresetNhekoCompact
        ? 60 * 60 : TimelineModel::kDefaultSenderGroupWindowSeconds;
    timeline->setSenderGroupWindowSeconds(groupWindow);
    const auto inlineAspect = MessageHtml::rememberingAspect(
        [this](const QString &source) {
            return m_mediaBridge->cachedImageSize(source);
        });
    const auto inlineResolver = [this](const QString &mxc) {
        return m_mediaBridge->mxcImageSource(mxc, 64);
    };
    timeline->setInlineImageAspect(inlineAspect);
    timeline->setInlineImageResolver(inlineResolver);

    ThreadController *thread = pane->thread();
    thread->setClient(m_client.get());
    thread->setDraftStore(m_draftStore.get());
    thread->attachments()->setStagedImages(&m_stagedImages);
    if (m_resourcePolicy) {
        composer->attachments()->setWorkPermits(m_resourcePolicy->workPermits());
        thread->attachments()->setWorkPermits(m_resourcePolicy->workPermits());
    }
    thread->model()->setInlineImageAspect(inlineAspect);
    thread->model()->setInlineImageResolver(inlineResolver);
    thread->model()->setSenderGroupWindowSeconds(groupWindow);
    thread->model()->setShowRoomActivity(m_settings->showRoomActivity());
    thread->model()->setShowMembershipEvents(m_settings->showMembershipEvents());
    thread->model()->setShowProfileChangeEvents(
        m_settings->showProfileChangeEvents());
    thread->model()->setShowRedactions(m_settings->showRedactions()
                                       || m_settings->showHiddenEvents());
    thread->setOutgoingEmoji([pane](QString &body, QVariantMap &spec) {
        pane->composer()->applyOutgoingEmoji(body, spec);
    });
    connect(thread, &ThreadController::threadReadSent, this,
            [this](const QString &roomId, const QString &rootId, qint64 ms) {
        if (m_activity)
            m_activity->markRoomReadUpTo(roomId, ms, rootId);
    });

    pane->pinned()->setClient(m_client.get());
    pane->roomPolls()->setClient(m_client.get());
    pane->openRoomPermissions()->setClient(m_client.get());
    connect(pane->openRoomPermissions(), &OpenRoomPermissions::answerReceived,
            this, &AppController::notifyCallResultChanged);

    PaginationController *pagination = pane->pagination();
    pagination->setAnchorStore(m_primaryAnchorStore.get());
    pagination->setClient(m_client.get());
    pagination->setTimelineModel(timeline);
    pagination->setAnchorPersistence(anchorPersistenceEnabled());
    pagination->setAnchorFileResolver([this](const QString &userId) {
        return matrix::app_data::scrollPositionsFile(accountRootFor(userId));
    });
    pagination->setContextOpener([this, pane](const QString &eventId,
                                              qreal restoreOffset) {
        return m_eventContext->open(pane->roomId(), eventId, restoreOffset);
    });
    pagination->setContextCloser([this] { m_eventContext->close(); });
    connect(m_eventContext.get(), &ContextController::restoreFailed,
            pagination, &PaginationController::failContextRestore);

    ReadReceiptCoordinator *receipts = pane->readReceipts();
    receipts->setClient(m_client.get());
    receipts->setTimelineModel(timeline);
    receipts->setWindowActive(m_windowActive);
    connect(receipts, &ReadReceiptCoordinator::receiptSent, this,
            [this](const QString &roomId, const QString &, qint64 timestampMs) {
        if (m_activity)
            m_activity->markRoomReadUpTo(roomId, timestampMs);
    });
    connect(receipts, &ReadReceiptCoordinator::inputsChanged, this,
            &AppController::armIdleLiveTrim);

    connect(pane->timelineScroll(), &TimelineScrollController::motionActiveChanged,
            this, &AppController::refreshResourcePolicyInteraction);
    const auto noteCopy = [this] { noteClipboardCopy(); };
    pane->composer()->vim()->setClipboardWriteNotifier(noteCopy);
    pane->composer()->threadVim()->setClipboardWriteNotifier(noteCopy);
    pane->timelineScroll()->setWheelSpeedValue(m_settings->timelineWheelSpeed());
    pane->threadScroll()->setWheelSpeedValue(m_settings->timelineWheelSpeed());
}

void AppController::showThread(const QString &roomId,
                               const QString &rootEventId)
{
    if (roomId.isEmpty() || rootEventId.isEmpty())
        return;
    if (m_roomTabs && m_roomTabs->enabled()) {
        m_lastThreadRoom = roomId;
        m_roomTabs->setThread(roomId, rootEventId, true);
    }
    ConversationPane *pane = nullptr;
    if (m_panes) {
        for (ConversationPane *candidate : m_panes->panes()) {
            if (candidate && candidate->roomId() == roomId
                && candidate->threadRootId() == rootEventId) {
                pane = candidate;
                break;
            }
        }
        if (!pane)
            pane = m_panes->paneForRoom(roomId);
    }
    if (!pane && m_workspaces) {
        m_workspaces->retargetFocused(roomId);
        pane = m_panes ? m_panes->paneForRoom(roomId) : nullptr;
    }
    if (!pane)
        pane = focusedPane();
    if (!pane)
        return;
    if (m_panes && m_panes->focusedPaneId() != pane->paneId())
        m_panes->focusPane(pane->paneId());
    if (m_workspaces
        && m_workspaces->setThreadPanel(pane->paneId(), rootEventId, true))
        return;
    pane->thread()->openThread(roomId, rootEventId);
}

void AppController::applyReceiptThreading()
{
    if (!m_client || !primaryPane()->timeline())
        return;
    m_client->setUnthreadedReadReceipts(
        primaryPane()->timeline()->threadRepliesInline()
        && primaryPane()->timeline()->threadFilterRootId().isEmpty()
        && !primaryPane()->timeline()->hideThreadReplies());
}

void AppController::applyThreadStyle(bool reopen)
{
    const bool inlineThreads =
        m_settings
        && m_settings->threadStyle() == SettingsManager::kThreadStyleInline;
    const bool changed =
        primaryPane()->timeline() && primaryPane()->timeline()->threadRepliesInline() != inlineThreads;
    if (m_client)
        m_client->setThreadRepliesInLiveTimeline(inlineThreads);
    if (primaryPane()->timeline())
        primaryPane()->timeline()->setThreadRepliesInline(inlineThreads);
    applyReceiptThreading();
    if (reopen && changed)
        reopenCurrentRoomTimeline();
}

void AppController::applyShowHiddenEvents(bool reopen)
{
    if (!m_client || !m_settings)
        return;
    m_client->setShowHiddenEvents(m_settings->showHiddenEvents());
    if (!reopen)
        return;
    reopenCurrentRoomTimeline();
    if (primaryPane()->thread())
        primaryPane()->thread()->reopen();
}

void AppController::reopenCurrentRoomTimeline()
{
    if (!m_client || m_currentRoomId.isEmpty())
        return;
#ifdef ENABLE_RUST_SDK_BACKEND
    if (m_backend == RustBackend) {
        if (auto *rust = qobject_cast<RustSdkMatrixClient *>(m_client.get()))
            rust->openRoomTimeline(m_currentRoomId);
        return;
    }
#endif
    primaryPane()->timeline()->reloadFromBackend();
}

void AppController::prepareForShutdown()
{
    if (m_shuttingDown)
        return;
    m_shuttingDown = true;
    if (m_roomTabs) {
        if (!m_currentRoomId.isEmpty())
            m_roomTabs->captureAnchor(m_currentRoomId);
        m_roomTabs->saveNow();
    }
    if (m_callCaptions)
        m_callCaptions->setEnabledForCall(false);
#ifdef LIGHTNING_ENABLE_LOCAL_AI
    if (m_ai)
        m_ai->clearAll();
#endif
    m_bridgeSaveTimer.stop();
    m_bridgeLabels.flush();
    if (m_workspaces)
        m_workspaces->flushNow();

    QElapsedTimer shutdownTimer;
    shutdownTimer.start();
    qCInfo(lcApp) << "quit: prepareForShutdown begin";
    if (QQuickWindow *window = mainWindow())
        window->hide();

    if (m_sessionPool) {
        m_liveAccountsQuitBegun = true;
        m_liveAccountsQuitTimer.start();
        const QString foreground = m_settings->activeAccountUserId();
        if (!foreground.isEmpty() && m_client && m_client->isLoggedIn())
            m_settings->setLastLiveAtFor(foreground,
                                         QDateTime::currentMSecsSinceEpoch());
        noteLiveAccountsStep(QStringLiteral("quit:begin"), QString());
        m_sessionPool->beginQuit();
    }

    if (m_sharedPlaybackPlayer)
        m_sharedPlaybackPlayer->unload();
    if (m_sharedPlayback)
        m_sharedPlayback->leave();
    if (m_playback) {
        stalltrace::Scope stallScope("quit-stop-playback");
        if (m_voicePlayback)
            m_voicePlayback->stop();
        m_playback->stopAll();
    }

    // Leave the call before stopSync(): the membership retraction and the SFU
    // Leave both need the client, and otherwise we linger in the call as a
    // ghost participant. Not left to ~SfuCallController, whose timing depends
    // on member destruction order. leave() is safe in any state, including
    // mid-join; the client's bounded Rust task join gives the sends time to
    // land. teardown() also drains the media engine (webrtcbin/ICE), which
    // docs/open-items.md records as bounded at up to 2 s on its own.
    bool callActionsQueued = false;
    if (m_groupCall) {
        callActionsQueued = m_groupCall->active();
        stalltrace::Scope stallScope("quit-leave-call");
        m_groupCall->leave();
    }

    if (m_calls && m_calls->sessionLive()) {
        stalltrace::Scope stallScope("quit-legacy-hangup");
        callActionsQueued = m_calls->hangup() || callActionsQueued;
    }

    // The sends above ride the backend's tracked action pool. Join that pool
    // now, with the shutdown's own action-join budget, while the client can
    // still send; a blocked network cannot hold the quit past that budget.
    if (m_client && callActionsQueued) {
        stalltrace::Scope stallScope("quit-drain-actions");
#ifdef ENABLE_RUST_SDK_BACKEND
        if (auto *rust = qobject_cast<RustSdkMatrixClient *>(m_client.get()))
            rust->drainShutdownActions();
#endif
        noteShutdownStep(QStringLiteral("quit:actions-drained"));
    }

    const bool farewell = m_presence && m_presence->withdrawActivityLine();
    if (m_gameActivity)
        m_gameActivity->shutdown();
    if (m_musicActivity)
        m_musicActivity->shutdown();
    if (farewell) {
        stalltrace::Scope stallScope("quit-presence-farewell");
        m_presence->settleFarewell(PresenceManager::kFarewellBudgetMs);
    }

    if (m_client) {
        stalltrace::Scope stallScope("quit-stop-sync");
        m_client->stopSync();
    }
    noteShutdownStep(QStringLiteral("quit:foreground-stopped"));
    if (m_sessionPool) {
        stalltrace::Scope stallScope("quit-live-accounts");
#ifdef ENABLE_RUST_SDK_BACKEND
        if (auto *rust = qobject_cast<RustSdkMatrixClient *>(m_client.get())) {
            noteLiveAccountsStep(QStringLiteral("quit:foreground-retiring"),
                                 QString());
            if (!QMetaObject::invokeMethod(rust, "beginQuitRetirement",
                                           Qt::DirectConnection)) {
                qCWarning(lcApp)
                    << "live accounts: the foreground store cannot start "
                       "closing before the background accounts are awaited; "
                       "the quit waits for them one after the other";
            }
        }
#endif
        const qint64 remaining = std::max<qint64>(
            0, m_liveAccountsQuitBudgetMs - m_liveAccountsQuitTimer.elapsed());
        const bool drained = m_sessionPool->waitForQuit(int(remaining));
        int stillRestoring = 0;
        if (m_sessionPool) {
            for (const QString &uid : m_settings->keepRunningUserIds()) {
                if (m_sessionPool->liveState(uid)
                    == AccountActivityModel::Starting)
                    ++stillRestoring;
            }
        }
        const bool overBudget = !drained || stillRestoring > 0;
        noteLiveAccountsStep(overBudget ? QStringLiteral("quit:over-budget")
                                        : QStringLiteral("quit:drained"),
                             QString());
        if (overBudget) {
            qCWarning(lcApp) << "background accounts did not all retire within"
                             << remaining << "ms at quit; still restoring:"
                             << stillRestoring;
        }
    }

    const qint64 elapsed = shutdownTimer.elapsed();
    qCInfo(lcApp) << "quit: prepareForShutdown end elapsed_ms=" << elapsed;
    if (elapsed >= 1000) {
        qCInfo(lcApp) << "prepareForShutdown took" << elapsed
                      << "ms before the window can finish closing";
    }
}

bool AppController::loggedIn() const
{
    return m_auth && m_auth->isLoggedIn();
}

QString AppController::userIdFromMatrixLink(const QString &link) const
{
    return MessageHtml::userIdFromLink(link);
}

QStringList AppController::matrixLinkAccounts() const
{
    QStringList eligible;
    if (!m_settings)
        return eligible;
    for (const QString &uid : m_settings->savedAccountUserIds()) {
        if (uid.isEmpty() || m_liveRemovals.contains(uid))
            continue;
        if (m_accountActivity) {
            if (m_accountActivity->isRemoved(uid))
                continue;
        }
        if (signInStateFor(uid) != SignInState::Usable)
            continue;
        eligible.append(uid);
    }
    return eligible;
}

void AppController::routeMatrixLink(const QString &link, bool external)
{
    if (link.trimmed().isEmpty())
        return;
    const quint64 serial = ++m_matrixLinkSerial;
    retireMatrixLinkNavigation();
    if (serial != m_matrixLinkSerial)
        return;
    // A person's link is presentation, not a room: any signed-in account can
    // show the profile, and it neither joins nor sends.
    if (!MessageHtml::userIdFromLink(link).isEmpty()) {
        clearPendingMatrixLink();
        if (serial == m_matrixLinkSerial)
            Q_EMIT matrixLinkRequested(link, QString{});
        return;
    }
    // Clicked inside an account's own UI: that session is the choice, even
    // when Settings has no record yet (first interactive sign-in).
    if (!external) {
        const QString captured = m_client && m_client->isLoggedIn()
            ? m_client->currentUserId() : QString{};
        clearPendingMatrixLink();
        if (!captured.isEmpty()) {
            beginMatrixLinkNavigation(link, captured, serial);
            return;
        }
        // No foreground session to scope it to: choose an eligible account
        // exactly like an external link instead of guessing one.
    }
    const QStringList eligible = matrixLinkAccounts();
    if (eligible.isEmpty()) {
        clearPendingMatrixLink();
        qCInfo(lcApp) << "matrix link refused: no signed-in account";
        if (!external) {
            // Keep the UI handoff; the empty request starts no navigation.
            Q_EMIT matrixLinkRequested(link, QString{});
        }
        Q_EMIT errorReported(
            tr("No signed-in account can open this link."));
        return;
    }
    QString target;
    if (eligible.size() == 1) {
        target = eligible.first();
    } else {
        m_matrixLinkSwitchAttempt = 0;
        m_pendingMatrixLink = PendingMatrixLink{
            link, QString{}, eligible, serial, true };
        Q_EMIT matrixLinkAccountChoiceChanged();
        Q_EMIT matrixLinkAccountChoiceRequested(link, eligible);
        qCInfo(lcApp) << "matrix link needs an account choice accounts="
                      << eligible.size();
        return;
    }
    m_matrixLinkSwitchAttempt = 0;
    m_pendingMatrixLink = PendingMatrixLink{
        link, target, eligible, serial, false };
    Q_EMIT matrixLinkAccountChoiceChanged();
    dispatchMatrixLink();
}

void AppController::dispatchMatrixLink()
{
    if (!m_pendingMatrixLink || m_pendingMatrixLink->choosing)
        return;
    const PendingMatrixLink pending = *m_pendingMatrixLink;
    bool removed = false;
    if (m_accountActivity)
        removed = m_accountActivity->isRemoved(pending.userId);
    const bool usable =
        m_settings && m_settings->hasSavedAccount(pending.userId)
        && !m_liveRemovals.contains(pending.userId) && !removed
        && signInStateFor(pending.userId) == SignInState::Usable;
    if (!usable) {
        qCWarning(lcApp) << "matrix link target is no longer usable";
        clearPendingMatrixLink();
        Q_EMIT errorReported(
            tr("That account can't open this link. Nothing was opened."));
        return;
    }
    const bool inFront = m_client && m_client->isLoggedIn()
        && m_client->currentUserId() == pending.userId
        && m_settings->activeAccountUserId() == pending.userId;
    if (m_accountSwitching || m_liveSwitchTarget == pending.userId)
        return;
    if (!inFront) {
        if (m_matrixLinkSwitchAttempt == pending.request) {
            clearPendingMatrixLink();
            Q_EMIT errorReported(
                tr("That account can't open this link. Nothing was opened."));
            return;
        }
        m_matrixLinkSwitchAttempt = pending.request;
        switchToAccount(pending.userId);
        QMetaObject::invokeMethod(this, [this, request = pending.request] {
            if (m_pendingMatrixLink && m_pendingMatrixLink->request == request)
                dispatchMatrixLink();
        }, Qt::QueuedConnection);
        return;
    }
    m_pendingMatrixLink.reset();
    Q_EMIT matrixLinkAccountChoiceChanged();
    qCInfo(lcApp) << "matrix link dispatched acct="
                  << matrix::app_data::safeUserSlug(pending.userId);
    beginMatrixLinkNavigation(pending.link, pending.userId, pending.request);
}

void AppController::beginMatrixLinkNavigation(const QString &link,
                                              const QString &accountUserId,
                                              quint64 serial)
{
    if (serial != m_matrixLinkSerial || m_pendingMatrixLink)
        return;
    const QString request = QString::number(serial);
    m_matrixLinkNavigation = MatrixLinkNavigation{
        request, accountUserId, link, m_auth->sessionGeneration(),
        QDeadlineTimer(m_matrixLinkResolveBudgetMs, Qt::PreciseTimer),
        std::nullopt, false };
    if (!matrixLinkCurrent(request)) {
        retireMatrixLinkNavigation();
        Q_EMIT errorReported(tr("That account can't open this link. Nothing was opened."));
        return;
    }
    QTimer::singleShot(m_matrixLinkResolveBudgetMs, Qt::PreciseTimer, this,
                       [this, request] {
        if (!m_matrixLinkNavigation || m_matrixLinkNavigation->request != request)
            return;
        cancelMatrixLink(request);
        Q_EMIT errorReported(tr("Opening this link timed out."));
    });
    Q_EMIT matrixLinkRequested(link, request);
}

bool AppController::matrixLinkCurrent(const QString &request) const
{
    if (request.isEmpty() || !m_matrixLinkNavigation
        || m_matrixLinkNavigation->request != request)
        return false;
    const auto &navigation = *m_matrixLinkNavigation;
    if (m_accountActivity) {
        if (m_accountActivity->isRemoved(navigation.userId))
            return false;
    }
    return !navigation.deadline.hasExpired() && !m_shuttingDown
        && !m_accountSwitching && m_liveSwitchTarget.isEmpty()
        && m_auth && !m_auth->logoutPending() && !m_auth->isLoggingIn()
        && m_auth->sessionGeneration() == navigation.generation
        && m_client && m_client->isLoggedIn() && !navigation.userId.isEmpty()
        && m_client->currentUserId() == navigation.userId
        && !m_liveRemovals.contains(navigation.userId);
}

void AppController::cancelMatrixLink(const QString &request)
{
    if (m_matrixLinkNavigation && m_matrixLinkNavigation->request == request)
        retireMatrixLinkNavigation();
}

void AppController::retireMatrixLinkNavigation()
{
    if (!m_matrixLinkNavigation)
        return;
    const QString request = m_matrixLinkNavigation->request;
    m_matrixLinkNavigation.reset();
    m_discovery->cancelLinkResolution(request);
    Q_EMIT matrixLinkNavigationEnded(request);
}

bool AppController::resolveMatrixLink(const QString &request)
{
    if (!matrixLinkCurrent(request) || m_matrixLinkNavigation->navigating
        || (m_matrixLinkNavigation->target && m_discovery->busy()))
        return false;
    m_matrixLinkNavigation->target.reset();
    const QString link = m_matrixLinkNavigation->link;
    return m_discovery->resolveForLink(link, request);
}

std::optional<AppController::MatrixLinkTarget>
AppController::resolvedMatrixLinkTarget(const QString &request) const
{
    if (!matrixLinkCurrent(request) || m_matrixLinkNavigation->navigating
        || m_discovery->resolvedLinkRequest() != request
        || m_discovery->resolveState() != QLatin1String("resolved"))
        return std::nullopt;
    const QVariantMap result = m_discovery->resolved();
    MatrixLinkTarget target;
    target.target = result.value(QStringLiteral("target")).toString();
    target.roomId = result.value(QStringLiteral("roomId")).toString();
    if (target.roomId.isEmpty() && target.target.startsWith(QLatin1Char('!')))
        target.roomId = target.target;
    if (target.target.isEmpty() || (!target.roomId.isEmpty()
                                    && !target.roomId.startsWith(QLatin1Char('!'))))
        return std::nullopt;
    target.eventId = result.value(QStringLiteral("eventId")).toString();
    target.via = result.value(QStringLiteral("via")).toStringList();
    if (result.value(QStringLiteral("previewOk")).toBool()) {
        target.membership = result.value(QStringLiteral("membership")).toString();
        target.isSpace = result.value(QStringLiteral("isSpace")).toBool();
    }
    return target;
}

bool AppController::completeMatrixLink(const QString &request)
{
    const auto target = resolvedMatrixLinkTarget(request);
    if (!target || target->membership != QLatin1String("joined")
        || target->roomId.isEmpty())
        return false;
    m_matrixLinkNavigation->target = target;
    navigateMatrixLink(request, target->roomId, target->isSpace);
    return true;
}

bool AppController::joinMatrixLink(const QString &request)
{
    const auto target = resolvedMatrixLinkTarget(request);
    if (!target || m_discovery->busy() || target->membership == QLatin1String("joined")
        || target->membership == QLatin1String("knocked")
        || target->membership == QLatin1String("banned")
        || m_discovery->resolved().value(QStringLiteral("previewCategory")).toString()
            == QLatin1String("not_found"))
        return false;
    m_matrixLinkNavigation->target = target;
    // Prefer the resolved room ID: an alias can change between preview and join.
    return m_discovery->joinForLink(request,
        target->roomId.isEmpty() ? target->target : target->roomId,
        target->via, target->isSpace);
}

bool AppController::knockMatrixLink(const QString &request, const QString &reason)
{
    const auto target = resolvedMatrixLinkTarget(request);
    if (!target || target->membership == QLatin1String("joined")
        || target->membership == QLatin1String("invited")
        || target->membership == QLatin1String("knocked")
        || target->membership == QLatin1String("banned"))
        return false;
    return m_discovery->knockForLink(request,
        target->roomId.isEmpty() ? target->target : target->roomId,
        target->via, reason);
}

void AppController::navigateMatrixLink(const QString &request,
                                       const QString &roomId, bool isSpace)
{
    if (!matrixLinkCurrent(request) || m_matrixLinkNavigation->navigating
        || !m_matrixLinkNavigation->target)
        return;
    const MatrixLinkTarget target = *m_matrixLinkNavigation->target;
    if (!roomId.startsWith(QLatin1Char('!'))
        || (!target.roomId.isEmpty() && target.roomId != roomId)) {
        cancelMatrixLink(request);
        return;
    }
    m_matrixLinkNavigation->navigating = true;
    if (isSpace || m_client->roomInfo(roomId).isSpace) {
        if (m_spaces)
            m_spaces->selectJoinedSpace(roomId);
        setCurrentRoomId(QString{});
        cancelMatrixLink(request);
        return;
    }
    const quint64 roomSerial = m_currentRoomOpenSerial + (m_currentRoomId != roomId);
    openRoom(roomId);
    if (target.eventId.isEmpty()) {
        cancelMatrixLink(request);
        return;
    }
    // Keep the deferred event landing on the same request and room incarnation.
    QMetaObject::invokeMethod(this, [this, request, roomId, roomSerial,
                                     eventId = target.eventId] {
        if (matrixLinkCurrent(request) && m_currentRoomId == roomId
            && m_currentRoomOpenSerial == roomSerial)
            pagination()->jumpToEvent(eventId);
        cancelMatrixLink(request);
    }, Qt::QueuedConnection);
}

bool AppController::chooseMatrixLinkAccount(const QString &accountUserId)
{
    if (!m_pendingMatrixLink || !m_pendingMatrixLink->choosing
        || !m_pendingMatrixLink->candidates.contains(accountUserId))
        return false;
    if (!m_settings->hasSavedAccount(accountUserId)
        || signInStateFor(accountUserId) != SignInState::Usable) {
        clearPendingMatrixLink();
        Q_EMIT errorReported(
            tr("That account can't open this link. Nothing was opened."));
        return false;
    }
    m_pendingMatrixLink->userId = accountUserId;
    m_pendingMatrixLink->choosing = false;
    m_matrixLinkSwitchAttempt = 0;
    Q_EMIT matrixLinkAccountChoiceChanged();
    dispatchMatrixLink();
    return true;
}

void AppController::cancelMatrixLinkChoice()
{
    if (m_pendingMatrixLink && m_pendingMatrixLink->choosing)
        clearPendingMatrixLink();
}

void AppController::clearPendingMatrixLink()
{
    if (!m_pendingMatrixLink)
        return;
    m_pendingMatrixLink.reset();
    Q_EMIT matrixLinkAccountChoiceChanged();
}

void AppController::openMatrixLink(const QString &link)
{
    routeMatrixLink(link, false);
}

QString AppController::takeExternalMatrixLink()
{
    const QString link = std::exchange(m_externalMatrixLink, {});
    if (link.isEmpty() || link.startsWith(QLatin1String("file:")))
        return link;
    routeMatrixLink(link, true);
    return {};
}

QString AppController::backendName() const
{
    switch (m_backend) {
    case MockBackend: return QStringLiteral("mock");
    case RustBackend: return QStringLiteral("rust");
    case HttpBackend:
    default:          return QStringLiteral("http");
    }
}

bool AppController::serverRoomNotificationModes() const
{
    return m_client && m_client->supportsServerNotificationModes();
}

void AppController::setRoomNotificationMode(const QString &roomId, int mode)
{
    // The composite thread-timeline id must never reach settings keys or a
    // protocol call.
    if (roomId.isEmpty() || mode < 0 || mode > 3
        || MatrixClient::isThreadTimelineId(roomId))
        return;
    m_settings->setRoomNotificationMode(roomId, mode);
    if (m_client && m_client->supportsServerNotificationModes()) {
        if (!m_notificationModeWritesInFlight.contains(roomId)) {
            m_notificationModeWritesInFlight.insert(
                roomId, m_settings->roomNotificationModeUnsynced(roomId)
                            ? m_settings->roomNotificationModeUnsyncedBase(roomId)
                            : m_notificationModeServerSeen.value(roomId, -1));
        }
        sendRoomNotificationMode(roomId, mode);
    }
}

void AppController::sendRoomNotificationMode(const QString &roomId, int mode)
{
    m_notificationModeSentModes[roomId] |= 1 << mode;
    if (mode == 3)
        m_client->clearRoomNotificationMode(roomId);
    else
        m_client->setRoomNotificationMode(roomId, mode);
    Q_EMIT roomNotificationModeSent(roomId, mode);
}

void AppController::adoptServerNotificationMode(const QString &roomId, int mode)
{
    m_notificationModeSentModes.remove(roomId);
    m_settings->setRoomNotificationMode(roomId, mode);
    m_settings->setRoomNotificationModeUnsynced(roomId, false);
    Q_EMIT roomNotificationModeSyncStateChanged(roomId);
    qCInfo(lcApp) << "room notification mode changed elsewhere since a failed"
                  << "write; adopted mode=" << mode;
}

void AppController::retryFailedNotificationModes()
{
    if (!m_client || !m_client->supportsServerNotificationModes())
        return;
    const QStringList pending = m_settings->unsyncedRoomNotificationModes();
    if (pending.isEmpty())
        return;
    if (!m_client->initialSyncDone()) {
        m_retryNotificationModesWhenSynced = true;
        return;
    }
    m_retryNotificationModesWhenSynced = false;
    for (const QString &roomId : pending) {
        m_notificationModeRetryReads.insert(roomId);
        m_client->requestRoomNotificationMode(roomId);
    }
    qCDebug(lcApp) << "retrying room notification rules:" << pending.size();
    Q_EMIT roomNotificationModesRetried(static_cast<int>(pending.size()));
}

void AppController::requestRoomNotificationMode(const QString &roomId)
{
    if (roomId.isEmpty() || MatrixClient::isThreadTimelineId(roomId)
        || !m_client || !m_client->supportsServerNotificationModes())
        return;
    m_client->requestRoomNotificationMode(roomId);
}

void AppController::requestRoomBridgeInfo(const QString &roomId,
                                          bool allowNetwork)
{
    if (roomId.isEmpty() || MatrixClient::isThreadTimelineId(roomId)
        || !m_client || !m_client->supportsRoomBridges())
        return;
    if (m_bridgeLabels.knows(roomId))
        return;
    const auto seen = m_bridgeReadRooms.constFind(roomId);
    if (seen != m_bridgeReadRooms.constEnd() && (*seen || !allowNetwork))
        return;
    if (m_client->roomBridges(roomId, allowNetwork) != 0)
        m_bridgeReadRooms.insert(roomId, allowNetwork);
}

bool AppController::roomNotificationModeSyncFailed(const QString &roomId) const
{
    return m_settings->roomNotificationModeUnsynced(roomId);
}

bool AppController::roomNotificationModeDecidesLocally(const QString &roomId) const
{
    return m_settings->roomNotificationModeUnsynced(roomId)
        || m_settings->roomNotificationModeDeviceOnly(roomId);
}

void AppController::refreshStoredNotificationModes()
{
    if (!m_client || !m_client->supportsServerNotificationModes()
        || !m_client->initialSyncDone())
        return;
    int asked = 0;
    m_client->requestAllRoomNotificationModes();
    const QStringList rooms = m_settings->accountRoomNotificationModeRooms();
    for (const QString &roomId : rooms) {
        if (m_settings->roomNotificationModeUnsynced(roomId))
            continue;
        m_client->requestRoomNotificationMode(roomId);
        ++asked;
    }
    qCDebug(lcApp) << "room notification modes refreshed rooms=" << asked;
    Q_EMIT roomNotificationModesRefreshed(asked);
}

void AppController::refreshOwnProfile(qint64 minIntervalMs)
{
    if (!m_client || !m_client->isLoggedIn())
        return;
    const QString uid = m_client->currentUserId();
    if (uid.isEmpty())
        return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (m_ownProfileRefreshMs > 0 && now - m_ownProfileRefreshMs >= 0
        && now - m_ownProfileRefreshMs < minIntervalMs)
        return;
    m_ownProfileRefreshMs = now;
    m_client->fetchUserProfile(uid);
}

QVariantList AppController::liveVoiceRun(const QString &roomId,
                                         const QString &afterEventId,
                                         const QString &threadRootId,
                                         bool *known) const
{
    const QString thread =
        threadRootId == afterEventId ? QString() : threadRootId;
    TimelineModel *model = thread.isEmpty() ? primaryPane()->timeline()
                                            : primaryPane()->thread()->model();
    const bool holds = model && !afterEventId.isEmpty()
        && model->realRoomIdForEvent(afterEventId) == roomId
        && (thread.isEmpty()
            || MatrixClient::threadTimelineRootId(model->roomId()) == thread);
    if (known)
        *known = holds;
    if (!holds)
        return {};
    return model->voiceRunAfter(roomId, afterEventId, thread);
}

void AppController::playNextVoiceMessage(const QString &roomId,
                                         const QString &afterEventId,
                                         const QString &threadRootId,
                                         const QVariantList &snapshot)
{
    bool known = false;
    const QVariantList live =
        liveVoiceRun(roomId, afterEventId, threadRootId, &known);
    const QVariantList run = known ? live : snapshot;
    m_voiceAutoplayEventId.clear();
    if (run.isEmpty())
        return;
    QVariantMap next = run.constFirst().toMap();
    if (next.value(QStringLiteral("roomName")).toString().isEmpty()
        && m_allRooms)
        next.insert(QStringLiteral("roomName"),
                    m_allRooms->findRoom(roomId).value(QStringLiteral("name")));
    m_voiceAutoplayEventId = next.value(QStringLiteral("eventId")).toString();
    {
        const QScopedValueRollback starting(m_voiceAutoplayStarting, true);
        m_voicePlayback->play(m_voiceAutoplayEventId, roomId,
                              next.value(QStringLiteral("mediaKey")).toString(),
                              next);
    }
    if (m_voicePlayback->eventId() == m_voiceAutoplayEventId)
        m_voicePlayback->setUpNext(run.mid(1));
}

#ifdef LIGHTNING_ENABLE_LOCAL_AI
void AppController::configureDictation()
{
    if (!m_ai)
        return;
    auto *dictation = m_ai->dictation();
    dictation->setSettingsManager(m_settings.get());
    dictation->setOwnerValidator(
        [this](const lightning::ai::DictationOwner &owner) {
            return dictationOwnerInvalidReason(owner.accountId, owner.paneId,
                                               owner.roomId, owner.threadRootId,
                                               owner.composerGeneration);
        });
    dictation->setMicrophoneAcquire([this](const QString &key) -> QString {
        if (anyCallActive())
            return QStringLiteral("call_active");
        if (m_voiceRecorder
            && (m_voiceRecorder->recording() || m_voiceRecorder->processing()))
            return QStringLiteral("microphone_busy");
        if (!m_voiceOwner.isEmpty() && m_voiceOwner != key)
            return QStringLiteral("microphone_busy");
        m_voiceOwner = key;
        Q_EMIT voiceOwnerChanged();
        return {};
    });
    dictation->setMicrophoneRelease([this](const QString &key) {
        if (m_voiceOwner != key)
            return;
        m_voiceOwner.clear();
        Q_EMIT voiceOwnerChanged();
    });
    dictation->setPlaybackPause([this] {
        if (m_voicePlayback)
            m_voicePlayback->pause();
    });

    if (m_appLock) {
        connect(m_appLock.get(), &AppLockController::stateChanged, this, [this] {
            if (m_ai && m_appLock && m_appLock->locked())
                m_ai->dictation()->interrupt(QStringLiteral("app_locked"));
        });
    }
    if (m_calls) {
        connect(m_calls.get(), &CallController::stateChanged, this, [this] {
            if (m_ai && anyCallActive())
                m_ai->dictation()->callStateChanged();
        });
    }
    if (m_groupCall) {
        connect(m_groupCall.get(), &SfuCallController::stateChanged, this,
                [this] {
                    if (m_ai && anyCallActive())
                        m_ai->dictation()->callStateChanged();
                });
    }
    connect(this, &AppController::applicationQuitIntended, this, [this] {
        if (m_ai)
            m_ai->dictation()->interrupt(QStringLiteral("window_closed"));
    });
}

QVariantMap AppController::dictationOwner(const QString &kind,
                                          const QString &paneId) const
{
    lightning::ai::DictationOwner owner;
    if (!m_panes || !m_client)
        return owner.toVariantMap();
    const QString id = paneId.isEmpty() ? m_panes->focusedPaneId() : paneId;
    const PaneSourceRef ref = kind == QLatin1String("thread")
        ? m_panes->captureThreadSource(id)
        : m_panes->captureSource(id);
    if (ref.paneId.isEmpty())
        return owner.toVariantMap();
    if (kind == QLatin1String("thread") && !ref.threadSource)
        return owner.toVariantMap();
    owner.accountId = ref.accountUserId;
    owner.paneId = ref.paneId;
    owner.roomId = ref.roomId;
    owner.threadRootId = ref.threadSource ? ref.threadRootId : QString();
    owner.composerGeneration = ref.composerGeneration;
    return owner.toVariantMap();
}

QString AppController::dictationOwnerInvalidReason(
    const QString &accountId, const QString &paneId, const QString &roomId,
    const QString &threadRootId, quint64 composerGeneration) const
{
    const QString account = m_client ? m_client->currentUserId() : QString();
    if (accountId.isEmpty() || accountId != account || m_accountSwitching)
        return QStringLiteral("account_changed");
    if (m_appLock && m_appLock->locked())
        return QStringLiteral("app_locked");
    ConversationPane *pane = m_panes ? m_panes->paneForId(paneId) : nullptr;
    if (!pane && m_primaryPane && paneId == m_primaryPane->paneId())
        pane = m_primaryPane.get();
    if (!pane)
        return QStringLiteral("pane_closed");
    if (roomId != pane->roomId())
        return QStringLiteral("room_changed");
    if (!threadRootId.isEmpty()) {
        ThreadController *thread = pane->thread();
        const bool threadOpen = pane->threadRootId() == threadRootId
            || (thread && thread->active() && thread->roomId() == roomId
                && thread->rootEventId() == threadRootId);
        if (!threadOpen)
            return QStringLiteral("thread_changed");
        if (composerGeneration != pane->threadComposerGeneration())
            return QStringLiteral("composer_changed");
        return {};
    }
    if (composerGeneration != pane->composerGeneration())
        return QStringLiteral("composer_changed");
    return {};
}

bool AppController::anyCallActive() const
{
    const bool legacy =
        m_calls && m_calls->state() != CallController::State::Idle
        && m_calls->state() != CallController::State::Ended;
    return legacy || (m_groupCall && m_groupCall->active());
}
#endif

quint64 AppController::startSharedPlayback(QObject *timelineModel,
                                             const QString &roomId,
                                             const QString &eventId,
                                             bool spoilerRevealed)
{
    auto *model = qobject_cast<TimelineModel *>(timelineModel);
    if (!model || roomId.isEmpty() || eventId.isEmpty() || !m_client
        || !m_client->supportsProductEvents())
        return 0;
    if (m_sharedPlaybackStartOpId != 0
        || !m_sharedPlayback->sessionId().isEmpty())
        return 0;
    const QVariantMap source = model->sharedPlaybackSource(
        model->ownUserId(), roomId, eventId, spoilerRevealed);
    const bool pending =
        source.value(QStringLiteral("category")).toString()
            == QLatin1String("not_ready")
        && source.value(QStringLiteral("reason")).toString()
            == QLatin1String("seekability_pending");
    if (!source.value(QStringLiteral("eligible")).toBool() && !pending)
        return 0;
    if (source.value(QStringLiteral("accountId")).toString()
        != m_sharedPlayback->accountId())
        return 0;
    const QString revision =
        source.value(QStringLiteral("revision")).toString();
    if (revision.size() != 64
        || source.value(QStringLiteral("mediaKey")).toString().isEmpty())
        return 0;
    const quint64 opId = m_client->startPlaybackSession(
        roomId, eventId, revision,
        static_cast<quint64>(SharedPlaybackController::kSessionMaxMs),
        QUuid::createUuid().toString(QUuid::WithoutBraces),
        m_sharedPlayback->viewGeneration());
    if (!opId)
        return 0;
    m_sharedPlaybackStartOpId = opId;
    m_sharedPlaybackPendingSource = source;
    m_sharedPlaybackPendingRoomId = roomId;
    m_sharedPlaybackPendingEventId = eventId;
    return opId;
}

void AppController::primeSharedPlaybackStartForTest(quint64 opId,
                                                    const QString &roomId,
                                                    const QString &eventId,
                                                    const QVariantMap &source)
{
    m_sharedPlaybackStartOpId = opId;
    m_sharedPlaybackPendingSource = source;
    m_sharedPlaybackPendingRoomId = roomId;
    m_sharedPlaybackPendingEventId = eventId;
}

QVariantMap AppController::sharedPlaybackInvitation() const
{
    if (!m_sharedPlaybackInvitation.isEmpty())
        return m_sharedPlaybackInvitation;
    if (m_remotePlaybackInvitation.isEmpty())
        return {};
    QVariantMap invitation = m_remotePlaybackInvitation;
    invitation.remove(QStringLiteral("senderId"));
    const QString roomId =
        invitation.value(QStringLiteral("roomId")).toString();
    const QString sourceEventId =
        invitation.value(QStringLiteral("sourceEventId")).toString();
    const QString revision =
        invitation.value(QStringLiteral("sourceRevision")).toString();
    QVariantMap source;
    {
        QList<QVariantMap> resolved;
        const auto resolveFrom = [&](TimelineModel *model) {
            if (model && model->realRoomIdForEvent(sourceEventId) == roomId)
                resolved.append(model->sharedPlaybackSource(
                    m_sharedPlayback->accountId(), roomId, sourceEventId,
                    true));
        };
        resolveFrom(timeline());
        if (focusedPane() && focusedPane()->thread())
            resolveFrom(focusedPane()->thread()->model());
        source = remoteInvitationSource(resolved, revision);
    }
    invitation.insert(QStringLiteral("source"), source);
    invitation.insert(QStringLiteral("ageMs"),
                      m_remotePlaybackReceivedMs > 0
                          ? qMax<qint64>(0, QDateTime::currentMSecsSinceEpoch()
                                                - m_remotePlaybackReceivedMs)
                          : -1);
    return invitation;
}

QVariantMap AppController::remoteInvitationSource(
    const QVariantMap &resolvedSource, const QString &expectedRevision)
{
    if (resolvedSource.isEmpty()
        || resolvedSource.value(QStringLiteral("revision")).toString()
               != expectedRevision)
        return {};
    return resolvedSource;
}

QVariantMap AppController::remoteInvitationSource(
    const QList<QVariantMap> &resolvedSources,
    const QString &expectedRevision)
{
    for (const QVariantMap &resolved : resolvedSources) {
        QVariantMap source =
            remoteInvitationSource(resolved, expectedRevision);
        if (!source.isEmpty())
            return source;
    }
    return {};
}

void AppController::subscribePlaybackDiscovery()
{
    if (!m_client || !m_client->supportsProductEvents()
        || !m_sharedPlayback
        || !m_sharedPlayback->sessionId().isEmpty())
        return;
    const QString roomId = currentRoomId();
    if (roomId.isEmpty() || m_playbackDiscoveryRoomId == roomId)
        return;
    unsubscribePlaybackDiscovery();
    m_playbackDiscoveryGeneration =
        m_client->subscribeProductEvents(roomId, QString(), QString());
    m_playbackDiscoveryRoomId = roomId;
}

void AppController::unsubscribePlaybackDiscovery()
{
    if (m_client && m_playbackDiscoveryGeneration != 0)
        m_client->unsubscribeProductEvents(m_playbackDiscoveryGeneration);
    m_playbackDiscoveryGeneration = 0;
    m_playbackDiscoveryRoomId.clear();
}

void AppController::handleRemotePlaybackSession(const QString &roomId,
                                                const QString &sessionId,
                                                const QString &senderId,
                                                const QVariantMap &content)
{
    if (roomId.isEmpty() || !sessionId.startsWith(QLatin1Char('$'))
        || senderId.isEmpty() || !m_sharedPlayback)
        return;
    if (m_sharedPlayback->sessionId() == sessionId
        || (!m_sharedPlayback->sessionId().isEmpty()
            && m_sharedPlayback->roomId() != roomId))
        return;
    if (content.value(QStringLiteral("v")).toInt(0) != 1)
        return;
    const QString sourceEventId =
        content.value(QStringLiteral("source_event_id")).toString();
    const QString revision =
        content.value(QStringLiteral("source_revision")).toString();
    const quint64 maxDurationMs = static_cast<quint64>(
        content.value(QStringLiteral("max_duration_ms")).toLongLong(0));
    if (!sourceEventId.startsWith(QLatin1Char('$')) || revision.size() != 64
        || maxDurationMs == 0
        || maxDurationMs
               > static_cast<quint64>(SharedPlaybackController::kSessionMaxMs))
        return;
    for (const QChar ch : revision) {
        if (!ch.isDigit() && (ch < QLatin1Char('a') || ch > QLatin1Char('f')))
            return;
    }
    m_remotePlaybackInvitation = {
        { QStringLiteral("roomId"), roomId },
        { QStringLiteral("sessionId"), sessionId },
        { QStringLiteral("sourceEventId"), sourceEventId },
        { QStringLiteral("sourceRevision"), revision },
        { QStringLiteral("accountId"), m_sharedPlayback->accountId() },
        { QStringLiteral("senderId"), senderId },
        { QStringLiteral("senderDisplayName"),
          m_client ? m_client->displayNameFor(roomId, senderId) : senderId },
        { QStringLiteral("maxDurationMs"),
          QVariant::fromValue<qint64>(static_cast<qint64>(maxDurationMs)) },
    };
    m_remotePlaybackReceivedMs = QDateTime::currentMSecsSinceEpoch();
    Q_EMIT sharedPlaybackInvitationChanged();
}

void AppController::clearSharedPlaybackInvitation()
{
    unsubscribePlaybackDiscovery();
    const bool hadInvitation = !m_sharedPlaybackInvitation.isEmpty()
        || !m_remotePlaybackInvitation.isEmpty();
    m_sharedPlaybackStartOpId = 0;
    m_sharedPlaybackPendingSource.clear();
    m_sharedPlaybackPendingRoomId.clear();
    m_sharedPlaybackPendingEventId.clear();
    m_sharedPlaybackInvitation.clear();
    m_remotePlaybackInvitation.clear();
    m_remotePlaybackReceivedMs = 0;
    if (hadInvitation)
        Q_EMIT sharedPlaybackInvitationChanged();
}

void AppController::clearSharedPlaybackPending()
{
    m_sharedPlaybackStartOpId = 0;
    m_sharedPlaybackPendingSource.clear();
    m_sharedPlaybackPendingRoomId.clear();
    m_sharedPlaybackPendingEventId.clear();
}

void AppController::setSharedPlaybackPendingForTest(
    quint64 opId, const QVariantMap &source, const QString &roomId,
    const QString &eventId)
{
    m_sharedPlaybackStartOpId = opId;
    m_sharedPlaybackPendingSource = source;
    m_sharedPlaybackPendingRoomId = roomId;
    m_sharedPlaybackPendingEventId = eventId;
}

bool AppController::startVoiceRecording(const QString &owner)
{
    if (owner != QLatin1String("room") && owner != QLatin1String("thread"))
        return false;
    if (m_voiceRecorder
        && (m_voiceRecorder->recording() || m_voiceRecorder->processing()))
        return false;
    if (!m_voiceOwner.isEmpty() && m_voiceOwner != owner)
        return false;
    if (!voiceRecorder()->start())
        return false;
    if (m_voicePlayback)
        m_voicePlayback->pause();
    if (m_voiceOwner != owner) {
        m_voiceOwner = owner;
        Q_EMIT voiceOwnerChanged();
    }
    return true;
}

void AppController::setVoiceRecorderForTest(std::unique_ptr<VoiceRecorder> recorder)
{
    m_voiceOwner.clear();
    m_voiceRecorder = std::move(recorder);
    Q_EMIT voiceOwnerChanged();
}

bool AppController::voiceRecordingBusy() const
{
    return !m_voiceOwner.isEmpty()
        || (m_voiceRecorder
            && (m_voiceRecorder->recording() || m_voiceRecorder->processing()));
}

void AppController::endVoiceRecording()
{
    if (m_voiceOwner != QLatin1String("room")
        && m_voiceOwner != QLatin1String("thread"))
        return;
    m_voiceOwner.clear();
    Q_EMIT voiceOwnerChanged();
}

bool AppController::discardPreparedVoice(const QString &localPath)
{
    if (localPath.isEmpty() || !m_voiceRecorder)
        return false;
    if (!m_voiceRecorder->ownsPath(localPath))
        return false;
    return QFile::remove(localPath);
}

void AppController::cancelVoiceRecording()
{
    if (m_voiceOwner != QLatin1String("room")
        && m_voiceOwner != QLatin1String("thread"))
        return;
    if (m_voiceRecorder)
        m_voiceRecorder->cancel();
    m_voiceOwner.clear();
    Q_EMIT voiceOwnerChanged();
}

SettingsManager *AppController::settings() const { return m_settings.get(); }
ShortcutRegistry *AppController::shortcuts() const
{ return m_shortcuts.get(); }
LocalizationManager *AppController::localization() const
{ return m_localization.get(); }
CustomThemeStore *AppController::customTheme() const
{ return m_customTheme.get(); }

NetworkRouteController *AppController::networkRoute() const
{ return m_networkRoute.get(); }
RailLayoutStore *AppController::railLayout() const
{ return m_railLayout.get(); }

RailEntryModel *AppController::railEntries() const
{ return m_railEntries.get(); }
ProfileBannerManager *AppController::banners() const
{ return m_banners.get(); }
NameColorManager *AppController::nameColors() const
{ return m_nameColors.get(); }
ProfileBioManager *AppController::bio() const
{ return m_bio.get(); }
ProfileFieldsManager *AppController::profileFields() const
{ return m_profileFields.get(); }
ProfileBadges *AppController::badges() const
{ return m_badges.get(); }
AuthManager *AppController::auth() const { return m_auth.get(); }

#ifdef LIGHTNING_ENABLE_SCREENSHOT_DEMO
static QString resolveDemoAccountId(const QString &hint)
{
    const QString h = hint.trimmed().toLower();
    if (h.isEmpty() || h == QLatin1String("personal") || h == QLatin1String("alex")
        || h == QLatin1String("@alex:lightning.example"))
        return QStringLiteral("@alex:lightning.example");
    if (h == QLatin1String("work") || h == QLatin1String("taylor")
        || h == QLatin1String("@taylor:workplace.example"))
        return QStringLiteral("@taylor:workplace.example");
    if (h == QLatin1String("community") || h == QLatin1String("nova")
        || h == QLatin1String("@nova:community.example"))
        return QStringLiteral("@nova:community.example");
    return QStringLiteral("@alex:lightning.example");
}
#endif

void AppController::beginScreenshotDemo(const QString &initialAccount)
{
#ifdef LIGHTNING_ENABLE_SCREENSHOT_DEMO
    // Mock backend only; fail closed on anything else.
    if (m_backend != MockBackend) {
        qCWarning(lcApp)
            << "beginScreenshotDemo ignored: active backend is not the mock";
        return;
    }
    // The demo must never run on a production secure secret store.
    if (m_secretStore && m_secretStore->isSecure())
        qFatal("screenshot-demo: refusing to run on a production secure "
               "SecretStore (libsecret/keychain must not be initialized)");
    m_screenshotDemoActive = true;

    // Tests never call this, so the shared mock fixtures stay unchanged.
    MockMatrixClient *mock = qobject_cast<MockMatrixClient *>(m_client.get());
    if (mock) {
        mock->setScreenshotDemoMode(true);
        if (!m_demoController)
            m_demoController = new ScreenshotDemoController(this, mock, this);
    }

    m_settings->clearDemoAccounts();
    struct DemoAcct { const char *hs; const char *uid; const char *name; const char *avatar; };
    static const DemoAcct kAccounts[] = {
        { "https://lightning.example", "@alex:lightning.example",
          "Alex Morgan", "mxc://lightning.example/avatar-alex" },
        { "https://workplace.example", "@taylor:workplace.example",
          "Taylor Reed", "mxc://lightning.example/avatar-taylor" },
        { "https://community.example", "@nova:community.example",
          "Nova", "mxc://lightning.example/avatar-nova" },
    };
    int order = 1;
    for (const auto &a : kAccounts) {
        m_settings->registerDemoAccount(
            QString::fromLatin1(a.hs), QString::fromLatin1(a.uid),
            QString::fromLatin1(a.name), QString::fromLatin1(a.avatar), order++);
    }

    QString activeUid = resolveDemoAccountId(initialAccount);
    if (!m_settings->hasSavedAccount(activeUid))
        activeUid = QStringLiteral("@alex:lightning.example");
    m_settings->setActiveAccountUserId(activeUid);

    // Show the boot surface while the mock restores, then reach MainScreen via
    // the normal loginSucceeded path.
    setCurrentScreen(BootScreen);
    if (!m_client->restoreSession()) {
        // Fall back to a direct mock login so the demo still boots.
        const QVariantMap rec = m_settings->accountRecord(activeUid);
        m_auth->login(rec.value(QStringLiteral("homeserver")).toString(),
                      activeUid.section(QLatin1Char(':'), 0, 0).mid(1),
                      QStringLiteral("demo"));
    }
#endif
}
void AppController::applyDemoLaunchOptions(const QString &scenario,
                                           const QString &theme,
                                           const QString &appearance,
                                           const QString &size,
                                           bool hideControls)
{
#ifdef LIGHTNING_ENABLE_SCREENSHOT_DEMO
    if (auto *d = qobject_cast<ScreenshotDemoController *>(m_demoController))
        d->applyLaunchOptions(scenario, theme, appearance, size, hideControls);
#else
    Q_UNUSED(scenario); Q_UNUSED(theme); Q_UNUSED(appearance);
    Q_UNUSED(size); Q_UNUSED(hideControls);
#endif
}

AccountManager *AppController::accounts() const { return m_accounts.get(); }
RoomListModel *AppController::roomList() const { return m_roomList.get(); }
int AppController::currentKeyboardModifiers() const { return int(QGuiApplication::keyboardModifiers()); }
RoomListModel *AppController::allRooms() const { return m_allRooms.get(); }
SpaceChannelModel *AppController::spaceChannels() const
{ return m_spaceChannels.get(); }
QuickSwitcherModel *AppController::quickSwitcher() const
{ return m_quickSwitcher.get(); }
QObject *AppController::scratchpad() const { return m_scratchpad.get(); }
#ifdef LIGHTNING_ENABLE_LOCAL_AI
namespace {
bool modelContainsEvent(TimelineModel *model, const QString &eventId)
{
    if (!model)
        return false;
    for (int row = 0; row < model->rowCount(); ++row) {
        if (model->index(row, 0).data(TimelineModel::EventIdRole).toString()
            == eventId)
            return true;
    }
    return false;
}
}

void AppController::updateAiAdmission()
{
    if (m_ai) {
        const bool blocked = m_accountSwitching
            || (m_appLock && m_appLock->locked()) || !m_client
            || !m_client->isLoggedIn();
        m_ai->setAdmissionBlocked(blocked);
        if (!blocked && m_ai->accountId().isEmpty()) {
            QString account = m_settings ? m_settings->activeAccountUserId()
                                         : QString();
            if (account.isEmpty())
                account = m_client->currentUserId();
            if (!account.isEmpty())
                m_ai->setAccount(account);
        }
    }
}

TimelineModel *AppController::aiModelForSource(
    const lightning::ai::SourceScope &source, const QString &eventId) const
{
    ConversationPane *pane = aiPaneForSource(source);
    if (!pane)
        return nullptr;
    TimelineModel *model = source.threadRootId.isEmpty() ? pane->timeline()
                                                        : pane->thread()->model();
    return modelContainsEvent(model, eventId) ? model : nullptr;
}

ConversationPane *AppController::aiPaneForSource(const lightning::ai::SourceScope &source) const
{
    if (!m_panes || !m_client || !m_client->isLoggedIn()
        || m_accountSwitching || (m_appLock && m_appLock->locked()))
        return nullptr;
    ConversationPane *pane = m_panes->paneForId(source.paneId);
    PaneSourceRef ref = m_panes->captureSource(source.paneId);
    if (!pane && m_primaryPane && source.paneId == m_primaryPane->paneId()) {
        pane = m_primaryPane.get();
        ref.accountUserId = m_client ? m_client->currentUserId() : QString();
        ref.generation = m_paneLifecycleGeneration;
        ref.paneId = pane->paneId();
        ref.roomId = pane->roomId();
        ref.composerGeneration = pane->composerGeneration();
    }
    if (!pane || ref.accountUserId != source.accountId
        || ref.generation != source.accountGeneration || ref.roomId != source.roomId
        || ref.composerGeneration != source.composerGeneration)
        return nullptr;
    if (source.threadRootId.isEmpty())
        return pane;
    ThreadController *thread = pane->thread();
    return thread && thread->active() && thread->rootEventId() == source.threadRootId
        ? pane : nullptr;
}

ConversationPane *AppController::aiPaneForModel(QObject *timelineModel, QString *viewRoot) const
{
    if (!m_panes || !timelineModel)
        return nullptr;
    QList<ConversationPane *> panes = m_panes->panes();
    if (primaryPane() && !panes.contains(primaryPane()))
        panes.append(primaryPane());
    for (ConversationPane *candidate : panes) {
        if (!candidate)
            continue;
        if (candidate->timeline() == timelineModel) {
            viewRoot->clear();
            return candidate;
        }
        ThreadController *thread = candidate->thread();
        if (thread && thread->active() && thread->model() == timelineModel) {
            *viewRoot = thread->rootEventId();
            return candidate;
        }
    }
    return nullptr;
}

QString AppController::localAiPaneIdForModel(QObject *timelineModel) const
{
    QString viewRoot;
    const auto *pane = aiPaneForModel(timelineModel, &viewRoot);
    return pane ? pane->paneId() : QString();
}

QString AppController::aiSourceKey(const QString &paneId,
                                    const QString &viewRootId,
                                    const QString &roomId,
                                    const QString &eventId) const
{
    return paneId + QChar(0x1f) + viewRootId + QChar(0x1f) + roomId
        + QChar(0x1f) + eventId;
}

QByteArray AppController::aiFingerprintForModel(QObject *timelineModel,
                                                const QString &eventId) const
{
    auto *model = qobject_cast<TimelineModel *>(timelineModel);
    if (!model)
        return {};
    for (int row = 0; row < model->rowCount(); ++row) {
        const QModelIndex index = model->index(row, 0);
        if (index.data(TimelineModel::EventIdRole).toString() != eventId)
            continue;
        QStringList parts{
            index.data(TimelineModel::BodyRole).toString(),
            index.data(TimelineModel::FormattedBodyRole).toString(),
            index.data(TimelineModel::MediaKeyRole).toString(),
        };
        return QCryptographicHash::hash(parts.join(QChar(0x1e)).toUtf8(),
                                        QCryptographicHash::Sha256);
    }
    return {};
}

int AppController::aiSourceTrackingCountForTest() const
{
    return int(m_aiSourceContent.size());
}

bool AppController::canRunLocalAiForModel(const QString &capability,
                                          QObject *timelineModel,
                                          const QString &eventId) const
{
    if (m_accountSwitching || (m_appLock && m_appLock->locked()))
        return false;
    QString viewRootId;
    ConversationPane *pane = aiPaneForModel(timelineModel, &viewRootId);
    if (!pane || eventId.isEmpty())
        return false;
    auto *controller = qobject_cast<lightning::ai::AiController *>(const_cast<AppController *>(this)->ai());
    if (!controller)
        return false;
    return controller->canRunForEventInView(pane->paneId(), viewRootId,
                                             capability, pane->roomId(), eventId);
}

void AppController::runLocalAiForModel(const QString &capability,
                                        QObject *timelineModel,
                                        const QString &eventId,
                                        const QVariantMap &params)
{
    if (m_accountSwitching || (m_appLock && m_appLock->locked()))
        return;
    QString viewRootId;
    ConversationPane *pane = aiPaneForModel(timelineModel, &viewRootId);
    if (!pane || eventId.isEmpty())
        return;
    auto *controller = qobject_cast<lightning::ai::AiController *>(ai());
    if (!controller)
        return;
    const QString paneId = pane->paneId();
    const QString roomId = pane->roomId();
    controller->runForEventInView(paneId, viewRootId, capability, roomId, eventId, params);
}
#else
TimelineModel *AppController::aiModelForSource(
    const lightning::ai::SourceScope &, const QString &) const
{
    return nullptr;
}

QString AppController::localAiPaneIdForModel(QObject *) const
{
    return {};
}

QString AppController::aiSourceKey(const QString &, const QString &,
                                    const QString &, const QString &) const
{
    return {};
}

QByteArray AppController::aiFingerprintForModel(QObject *, const QString &) const
{
    return {};
}

int AppController::aiSourceTrackingCountForTest() const
{
    return 0;
}

bool AppController::canRunLocalAiForModel(const QString &, QObject *,
                                          const QString &) const
{
    return false;
}

void AppController::runLocalAiForModel(const QString &, QObject *,
                                        const QString &, const QVariantMap &)
{
}
#endif

QObject *AppController::ai()
{
#ifdef LIGHTNING_ENABLE_LOCAL_AI
    if (!m_ai) {
        m_ai = std::make_unique<lightning::ai::AiController>(
            this, nullptr, m_resourcePolicy.get());
        if (loggedIn() && (!m_appLock || !m_appLock->locked())) {
            QString account = m_settings ? m_settings->activeAccountUserId()
                                         : QString();
            if (account.isEmpty() && m_client)
                account = m_client->currentUserId();
            if (!account.isEmpty())
                m_ai->setAccount(account);
        }
        updateAiAdmission();

        lightning::ai::PreparerContext context;
        context.client = m_client.get();
        context.media = m_mediaBridge.get();
        context.ai = m_ai.get();
        context.localization = m_localization.get();
        context.modelFor = [this](const QString &roomId, const QString &eventId)
            -> TimelineModel * {
            ConversationPane *pane = paneForAiEvent(roomId, eventId);
            if (!pane)
                return nullptr;
            ThreadController *thread = pane->thread();
            if (thread && thread->active()
                && !thread->model()->messageDetails(eventId).isEmpty())
                return thread->model();
            return pane->timeline();
        };
        context.modelForSource = [this](const lightning::ai::SourceScope &scope,
                                        const QString &eventId)
            -> TimelineModel * {
            return aiModelForSource(scope, eventId);
        };
        context.isMediaHidden = [this](const QString &key) {
            return m_mediaVisibility && m_mediaVisibility->isHidden(key);
        };
        lightning::ai::registerAvailablePreparers(*m_ai, context);
        configureDictation();

        m_ai->setSourceResolver(
            [this](const QString &paneId, const QString &viewRootId,
                   const QString &roomId, const QString &eventId) {
                lightning::ai::SourceScope scope;
                if (!m_panes)
                    return scope;
                ConversationPane *pane = paneId.isEmpty()
                    ? paneForAiEvent(roomId, eventId)
                    : m_panes->paneForId(paneId);
                if (!pane && m_primaryPane
                    && paneId == m_primaryPane->paneId())
                    pane = m_primaryPane.get();
                if (!pane || pane->roomId() != roomId)
                    return scope;
                PaneSourceRef ref = m_panes->captureSource(pane->paneId());
                if (ref.paneId.isEmpty()) {
                    ref.accountUserId = m_client ? m_client->currentUserId()
                                                 : QString();
                    ref.generation = m_paneLifecycleGeneration;
                    ref.paneId = pane->paneId();
                    ref.roomId = pane->roomId();
                    ref.threadRootId = pane->threadRootId();
                    ref.composerGeneration = pane->composerGeneration();
                }
                ThreadController *thread = pane->thread();
                if (paneId.isEmpty()) {
                    const bool inThread = thread && thread->active()
                        && !thread->model()->messageDetails(eventId).isEmpty();
                    scope.threadRootId = inThread ? thread->rootEventId()
                                                  : ref.threadRootId;
                } else if (viewRootId.isEmpty()) {
                    if (!modelContainsEvent(pane->timeline(), eventId))
                        return scope;
                    scope.threadRootId.clear();
                } else {
                    if (!thread || !thread->active()
                        || thread->rootEventId() != viewRootId
                        || !modelContainsEvent(thread->model(), eventId))
                        return scope;
                    scope.threadRootId = viewRootId;
                }
                scope.accountId = ref.accountUserId;
                scope.accountGeneration = ref.generation;
                scope.paneId = ref.paneId;
                scope.roomId = ref.roomId;
                scope.composerGeneration = ref.composerGeneration;
                return scope;
            },
            [this](const lightning::ai::SourceScope &scope) {
                return aiPaneForSource(scope) != nullptr;
            });
        m_ai->setSourceRevision(
            [this](const lightning::ai::SourceScope &scope,
                   const QString &eventId) -> QString {
                TimelineModel *model = aiModelForSource(scope, eventId);
                if (!model)
                    return {};
                return lightning::ai::TranscriptionPreparer::sourceRevision(
                    model,
                    scope.accountId.isEmpty() && m_client
                        ? m_client->currentUserId() : scope.accountId,
                    scope.roomId, eventId);
            });

        connect(m_ai.get(), &lightning::ai::AiController::operationStarted,
                this, [this](const lightning::ai::SourceScope &source,
                             const QString &eventId) {
                    const QByteArray digest =
                        aiFingerprintForModel(aiModelForSource(source, eventId), eventId);
                    if (digest.isEmpty())
                        return;
                    m_aiSourceContent.insert(aiSourceKey(source.paneId,
                        source.threadRootId, source.roomId, eventId), digest);
                    while (m_aiSourceContent.size() > 256)
                        m_aiSourceContent.erase(m_aiSourceContent.begin());
                });
        connect(m_ai.get(), &lightning::ai::AiController::operationDiscarded,
                this, [this](const QString &paneId, const QString &viewRootId,
                             const QString &roomId, const QString &eventId) {
                    m_aiSourceContent.remove(
                        aiSourceKey(paneId, viewRootId, roomId, eventId));
                });
        if (m_client) {
            connect(m_client.get(), &MatrixClient::loggedOut, m_ai.get(), [this] {
                m_aiSourceContent.clear();
                if (m_ai) {
                    m_ai->setAdmissionBlocked(true);
                    m_ai->setAccount({});
                    m_ai->clearAll();
                }
            });
            connect(m_client.get(), &MatrixClient::eventRedacted, m_ai.get(),
                    [this](const QString &roomId, const QString &eventId) {
                        for (auto it = m_aiSourceContent.begin();
                             it != m_aiSourceContent.end();) {
                            if (it.key().section(QChar(0x1f), 2, 2) == roomId
                                && it.key().section(QChar(0x1f), 3, 3) == eventId)
                                it = m_aiSourceContent.erase(it);
                            else
                                ++it;
                        }
                        if (m_ai)
                            m_ai->invalidateSource(roomId, eventId, true);
                    });
            connect(m_client.get(), &MatrixClient::eventEdited, m_ai.get(),
                    [this](const QString &roomId, const QString &eventId) {
                        if (m_ai)
                            m_ai->invalidateSource(roomId, eventId, false);
                    });
            connect(m_client.get(), &MatrixClient::eventReplaced, m_ai.get(),
                    [this](const QString &roomId, const QString &oldEventId,
                           const TimelineEvent &) {
                        if (m_ai)
                            m_ai->invalidateSource(roomId, oldEventId, false);
                    });
            connect(m_client.get(), &MatrixClient::eventChangedAt, m_ai.get(),
                    [this](const QString &timelineId, int, const TimelineEvent &event) {
                        if (!event.edited
                            || MatrixClient::isContextTimelineId(timelineId))
                            return;
                        const QString roomId =
                            MatrixClient::threadTimelineRoomId(timelineId);
                        const QStringList parts{
                            event.body, event.formattedBody, event.mediaKey };
                        const QByteArray digest = QCryptographicHash::hash(
                            parts.join(QChar(0x1e)).toUtf8(),
                            QCryptographicHash::Sha256);
                        bool changed = false;
                        bool known = false;
                        for (auto it = m_aiSourceContent.begin();
                             it != m_aiSourceContent.end();) {
                            const bool match =
                                it.key().section(QChar(0x1f), 2, 2) == roomId
                                && it.key().section(QChar(0x1f), 3, 3)
                                    == event.eventId;
                            if (!match) {
                                ++it;
                                continue;
                            }
                            known = true;
                            if (it.value() != digest)
                                changed = true;
                            ++it;
                        }
                        if (known && !changed)
                            return;
                        for (auto it = m_aiSourceContent.begin();
                             it != m_aiSourceContent.end();) {
                            if (it.key().section(QChar(0x1f), 2, 2) == roomId
                                && it.key().section(QChar(0x1f), 3, 3)
                                    == event.eventId)
                                it = m_aiSourceContent.erase(it);
                            else
                                ++it;
                        }
                        if (m_ai)
                            m_ai->invalidateSource(roomId, event.eventId, false);
                    });
        }
        if (m_roomInfo) {
            connect(m_roomInfo.get(), &RoomInfoController::roomLeft, m_ai.get(),
                    [this](const QString &roomId) {
                        for (auto it = m_aiSourceContent.begin();
                             it != m_aiSourceContent.end();) {
                            if (it.key().section(QChar(0x1f), 2, 2) == roomId)
                                it = m_aiSourceContent.erase(it);
                            else
                                ++it;
                        }
                        if (m_ai)
                            m_ai->invalidateRoom(roomId);
                    });
        }
        if (m_appLock) {
            connect(m_appLock.get(), &AppLockController::lockedChanged, m_ai.get(),
                    [this] {
                        updateAiAdmission();
                        if (m_appLock->locked()) {
                            m_aiSourceContent.clear();
                            m_ai->clearAll();
                        }
                    });
        }
        if (m_summaries)
            connectSummaryResults(m_ai.get(), m_summaries.get());
    }
    return m_ai.get();
#else
    return nullptr;
#endif
}

QObject *AppController::summaries()
{
#ifdef LIGHTNING_ENABLE_LOCAL_AI
    if (!m_summaries) {
        m_summaries = std::make_unique<summaries::SummaryController>(this);
        m_summaries->setClient(m_client.get());
        if (ConversationPane *pane = focusedPane()) {
            m_summaries->setTimelineModel(pane->timeline());
            m_summaries->setThreadController(pane->thread());
            m_summaries->setPaginationController(pane->pagination());
        }
        m_summaries->setRoomListModel(m_roomList.get());
        m_summaries->setCurrentUserId([this]() -> QString {
            return m_auth ? m_auth->currentUserId() : QString();
        });

        summaries::SummaryEngine engine;
        engine.availability = [this]() -> QString {
            return m_ai ? m_ai->availability(QStringLiteral("summarization"))
                        : QStringLiteral("not_started");
        };
        engine.modelLabel = [this]() -> QString {
            if (!m_ai)
                return {};
            const QString selected =
                m_ai->selectedModel(QStringLiteral("summarization"));
            const QVariantList models =
                m_ai->models(QStringLiteral("summarization"));
            for (const QVariant &model : models) {
                const QVariantMap map = model.toMap();
                if (map.value(QStringLiteral("id")).toString() == selected) {
                    const QString name =
                        map.value(QStringLiteral("displayName")).toString();
                    return name.isEmpty() ? selected : name;
                }
            }
            return selected;
        };
        engine.enabled = [this] {
            auto *controller = qobject_cast<lightning::ai::AiController *>(ai());
            return controller
                && controller->enabled()
                && controller->capabilityEnabled(QStringLiteral("summarization"));
        };
        engine.submit = [this](const lightning::ai::JobRequest &request)
            -> quint64 {
            auto *controller =
                qobject_cast<lightning::ai::AiController *>(ai());
            return controller ? controller->submit(request) : 0;
        };
        engine.cancel = [this](quint64 jobId) {
            auto *controller =
                qobject_cast<lightning::ai::AiController *>(ai());
            if (controller)
                controller->cancel(jobId);
        };
        engine.openModelSettings = [this] {
            showSettingsSection(QStringLiteral("labs"));
        };
        m_summaries->setEngine(engine);

        connect(this, &AppController::focusedPaneChanged, m_summaries.get(),
                [this] {
                    if (auto *pane = focusedPane()) {
                        m_summaries->setTimelineModel(pane->timeline());
                        m_summaries->setThreadController(pane->thread());
                        m_summaries->setPaginationController(pane->pagination());
                    }
                });
        if (m_ai)
            connectSummaryResults(m_ai.get(), m_summaries.get());
        if (m_roomInfo) {
            connect(m_roomInfo.get(), &RoomInfoController::roomLeft,
                    m_summaries.get(),
                    &summaries::SummaryController::onRoomLeft);
        }
    }
    return m_summaries.get();
#else
    return nullptr;
#endif
}

QObject *AppController::backup() const { return m_backup.get(); }
QObject *AppController::accountPrefs() const { return m_accountPrefs.get(); }
QObject *AppController::scheduledSends() const { return m_scheduledSends.get(); }
QObject *AppController::activity() const { return m_activity.get(); }
QObject *AppController::outbox() const { return m_outbox.get(); }

QObject *AppController::mediaHistory() const
{
    return m_mediaHistory.get();
}
MediaManager *AppController::media() const { return m_media.get(); }
CryptoManager *AppController::crypto() const { return m_crypto.get(); }
SpaceManager *AppController::spaces() const { return m_spaces.get(); }
ThreadManager *AppController::threads() const { return m_threads.get(); }
PresenceManager *AppController::presence() const { return m_presence.get(); }
GameActivity *AppController::gameActivity() const { return m_gameActivity.get(); }
MusicActivity *AppController::musicActivity() const { return m_musicActivity.get(); }
ActivityPause *AppController::activityPause() const { return m_activityPause.get(); }
PrivacyOverview *AppController::privacyOverview() const { return m_privacyOverview.get(); }
TrustOnboarding *AppController::trustOnboarding() const { return m_trustOnboarding.get(); }
WorkspacePresets *AppController::workspacePresets() const { return m_workspacePresets.get(); }
CallController *AppController::calls() const { return m_calls.get(); }

QString AppController::preferredCallLane(const QString &roomId) const
{
    if (roomId.isEmpty())
        return QString();
    const bool rtc =
        m_rtc && m_rtc->joinBlock(roomId) == RtcController::JoinBlock::None;
    const bool legacy = m_calls && m_calls->mediaBackendAvailable()
        && !legacyCallPeer(roomId).isEmpty();
    const QString format =
        m_settings ? m_settings->callFormat() : QStringLiteral("auto");
    if (format == QLatin1String("legacy") && legacy)
        return QStringLiteral("legacy");
    if (rtc)
        return QStringLiteral("matrixrtc");
    return legacy ? QStringLiteral("legacy") : QString();
}

QVariantMap AppController::callFormats(const QString &roomId) const
{
    const bool rtc = !roomId.isEmpty() && m_rtc
        && m_rtc->joinBlock(roomId) == RtcController::JoinBlock::None;
    const bool legacy = !roomId.isEmpty() && m_calls
        && m_calls->mediaBackendAvailable()
        && !legacyCallPeer(roomId).isEmpty();
    const QString lane = preferredCallLane(roomId);
    QVariantMap out;
    out.insert(QStringLiteral("matrixrtc"), rtc);
    out.insert(QStringLiteral("legacy"), legacy);
    out.insert(QStringLiteral("lane"), lane);
    out.insert(QStringLiteral("autoLane"),
               rtc ? QStringLiteral("matrixrtc")
                   : (legacy ? QStringLiteral("legacy") : QString()));
    out.insert(QStringLiteral("video"),
               lane == QLatin1String("matrixrtc")
                   || (lane == QLatin1String("legacy")
                       && m_calls->videoSupported()));
    return out;
}

QString AppController::legacyCallPeer(const QString &roomId) const
{
    if (!m_client)
        return QString();
    return calls::oneToOneDmPeer(m_client->roomInfo(roomId),true);
}

void AppController::withdrawCallFailure()
{
    if (const auto report = m_callNotice.withdraw())
        Q_EMIT errorReported(*report);
}

QString AppController::finiteCallCategory(const QString &category)
{
    static const QSet<QString> known = {
        QStringLiteral("rate_limited"), QStringLiteral("forbidden"),
        QStringLiteral("alias_taken"),  QStringLiteral("invalid"),
        QStringLiteral("unrecognized"), QStringLiteral("not_found"),
        QStringLiteral("network"),
    };
    return known.contains(category) ? category : QString();
}

QString AppController::callResultText(CallController::EndReason reason,
                                      const QString &category,
                                      bool wasActive) const
{
    switch (reason) {
    case CallController::EndReason::InviteTimeout:
        return tr("No answer.");
    case CallController::EndReason::RemoteReject:
        return tr("The call was declined.");
    case CallController::EndReason::Busy:
        return tr("They're busy right now.");
    case CallController::EndReason::SendFailed:
        if (category == QLatin1String("forbidden"))
            return tr("You don't have permission to call in this room.");
        if (category == QLatin1String("rate_limited"))
            return tr("Too many call attempts. Wait a moment and try again.");
        if (category == QLatin1String("network"))
            return tr("The call couldn't be sent. Check your connection and try again.");
        return tr("The call couldn't be sent.");
    case CallController::EndReason::MediaFailed:
        return CallController::mediaFailureNotice(category, wasActive);
    case CallController::EndReason::AnsweredElsewhere:
        return tr("The call was answered on another device.");
    case CallController::EndReason::DeclinedElsewhere:
        return tr("The call was declined on another device.");
    case CallController::EndReason::GlareReplaced:
        return tr("This call was replaced by another call.");
    default:
        return {};
    }
}

void AppController::notifyCallResultChanged()
{
    ++m_callResultRevision;
    Q_EMIT callResultRevisionChanged();
}

void AppController::clearCallResult(const QString &roomId)
{
    if (!m_callResults.contains(roomId))
        return;
    m_callResults.remove(roomId);
    m_callResultOrder.removeAll(roomId);
    notifyCallResultChanged();
}

void AppController::clearCallResults()
{
    const bool changed = !m_callResults.isEmpty();
    m_callResults.clear();
    m_callResultOrder.clear();
    m_pendingSendCategory.clear();
    m_pendingSendRoom.clear();
    m_mediaFailureRoom.clear();
    m_mediaFailureOutbound = false;
    m_pendingOutboundRoom.clear();
    m_pendingOutboundVideo = false;
    if (changed)
        notifyCallResultChanged();
}

void AppController::recordCallResult(quint64 accountGeneration,
                                     quint64 callGeneration,
                                     const QString &roomId,
                                     CallController::EndReason reason,
                                     bool wasActive,
                                     const QString &category, bool video)
{
    if (roomId.isEmpty())
        return;
    if (accountGeneration < m_callResultAccountGeneration)
        return;
    if (accountGeneration > m_callResultAccountGeneration) {
        clearCallResults();
        m_callResultAccountGeneration = accountGeneration;
    }
    const auto existing = m_callResults.constFind(roomId);
    if (existing != m_callResults.constEnd()
        && existing->callGeneration > callGeneration) {
        return;
    }
    const QString text = callResultText(reason, category, wasActive);
    if (text.isEmpty())
        return;
    const bool hadEntry = existing != m_callResults.constEnd();
    if (!hadEntry) {
        while (m_callResults.size() >= kCallResultRoomCap
               && !m_callResultOrder.isEmpty()) {
            m_callResults.remove(m_callResultOrder.takeFirst());
        }
    } else {
        m_callResultOrder.removeAll(roomId);
    }
    CallResult result;
    result.accountGeneration = accountGeneration;
    result.callGeneration = callGeneration;
    result.reason = reason;
    result.category = category;
    result.text = text;
    result.video = video;
    const auto *permissions = openRoomPermissionsFor(roomId);
    result.permissionRevision = permissions ? permissions->answerRevision() : 0;
    m_callResults.insert(roomId, result);
    m_callResultOrder.append(roomId);
    notifyCallResultChanged();
}

QVariantMap AppController::callResultNotice(const QString &roomId) const
{
    const auto it = m_callResults.constFind(roomId);
    if (it == m_callResults.constEnd())
        return {};
    QVariantMap out;
    out.insert(QStringLiteral("text"), it->text);
    out.insert(QStringLiteral("reason"), static_cast<int>(it->reason));
    out.insert(QStringLiteral("category"), it->category);
    out.insert(QStringLiteral("video"), it->video);
    return out;
}

void AppController::dismissCallResultNotice(const QString &roomId)
{
    clearCallResult(roomId);
}

OpenRoomPermissions *AppController::openRoomPermissionsFor(const QString &roomId) const
{
    ConversationPane *pane = m_panes ? m_panes->paneForRoom(roomId) : nullptr;
    if (!pane && focusedPane()->roomId() == roomId)
        pane = focusedPane();
    return pane ? pane->openRoomPermissions() : nullptr;
}

bool AppController::canRedialCall(const QString &roomId) const
{
    if (!m_callResults.contains(roomId) || !m_calls || !m_groupCall)
        return false;
    if (m_groupCall->active())
        return false;
    if (m_calls->state() != CallController::State::Idle
        && m_calls->state() != CallController::State::Ended) {
        return false;
    }
    if (m_client && m_client->networkRouteActive())
        return false;
    const QString lane = preferredCallLane(roomId);
    if (lane.isEmpty())
        return false;
    const CallResult result = m_callResults.value(roomId);
    const auto *permissions = openRoomPermissionsFor(roomId);
    if (lane == QLatin1String("legacy") && permissions
        && permissions->roomId() == roomId
        && permissions->callSendKnown()
        && !permissions->canSendCallInvite()) {
        return false;
    }
    if (lane == QLatin1String("legacy")
        && result.reason == CallController::EndReason::SendFailed
        && result.category == QLatin1String("forbidden")) {
        // A refused send must not invite another attempt before revalidation.
        if (!permissions
            || permissions->roomId() != roomId
            || permissions->answerRevision()
                <= result.permissionRevision
            || !permissions->callSendKnown()
            || !permissions->canSendCallInvite()) {
            return false;
        }
    }
    const bool video = result.video;
    if (video && lane == QLatin1String("legacy")
        && !m_calls->videoSupported()) {
        return false;
    }
    return true;
}

bool AppController::redialCall(const QString &roomId)
{
    if (!canRedialCall(roomId))
        return false;
    const bool video = m_callResults.value(roomId).video;
    return startCall(roomId, video);
}

bool AppController::dispatchLegacyCall(const QString &roomId, bool withVideo)
{
    // placeCall can fail terminally before it returns, so settle these first.
    const bool hadResult = m_callResults.contains(roomId);
    const CallResult previousResult =
        hadResult ? m_callResults.value(roomId) : CallResult{};
    const QString previousRoom = m_pendingOutboundRoom;
    const bool previousVideo = m_pendingOutboundVideo;

    m_pendingOutboundRoom = roomId;
    m_pendingOutboundVideo = withVideo;
    clearCallResult(roomId);
    const bool ok =
        m_calls->placeCall(roomId, legacyCallPeer(roomId), withVideo);
    qCInfo(lcApp) << "legacy call dispatched ok=" << ok;
    if (ok) {
        withdrawCallFailure();
        return true;
    }
    if (m_pendingOutboundRoom == roomId) {
        m_pendingOutboundRoom = previousRoom;
        m_pendingOutboundVideo = previousVideo;
    }
    if (hadResult && !m_callResults.contains(roomId)) {
        m_callResults.insert(roomId, previousResult);
        m_callResultOrder.append(roomId);
        notifyCallResultChanged();
    }
    return false;
}

bool AppController::canStartCall(const QString &roomId) const
{
    return !preferredCallLane(roomId).isEmpty();
}

bool AppController::startCall(const QString &roomId, bool withVideo)
{
    if (m_client && m_client->networkRouteActive()) {
        qCInfo(lcApp) << "call start refused: the account uses a network route";
        Q_EMIT callStartRefused(
            tr("Calls aren't available while this account uses a proxy."));
        return false;
    }
    // Re-read the room's encryption now rather than trusting the value
    // recorded on navigation, which may predate `m.room.encryption` arriving
    // and would let the call join in cleartext. Unknown still fails closed.
    if (!roomId.isEmpty() && m_rtc && m_roomList) {
        const QVariantMap room = m_roomList->findRoom(roomId);
        const bool known =
            room.value(QStringLiteral("encryptionKnown")).toBool();
        if (known) {
            m_rtc->setRoomEncrypted(
                roomId, room.value(QStringLiteral("encrypted")).toBool());
        }
    }
    const QString lane = preferredCallLane(roomId);
    qCInfo(lcApp) << "call start requested lane=" << lane
                  << "video=" << withVideo
                  << "rtcBlock="
                  << (m_rtc ? m_rtc->joinBlockReason(roomId)
                            : QStringLiteral("<no controller>"));
    if (lane == QLatin1String("matrixrtc")) {
        const bool ok = m_groupCall->join(roomId, withVideo);
        qCInfo(lcApp) << "matrixrtc join dispatched ok=" << ok;
        m_legacyFallback.buttonJoinDispatched(roomId, withVideo, ok);
        if (ok)
            clearCallResult(roomId);
        return ok;
    }
    if (lane == QLatin1String("legacy")) {
        if (withVideo && !m_calls->videoSupported()) {
            Q_EMIT callStartRefused(
                tr("Video calls need a MatrixRTC service, which isn't "
                   "available here yet."));
            return false;
        }
        // The backend may report a terminal failure from inside placeCall's
        // createOffer(); the attempt's identity and the old result must be
        // settled before that can happen.
        return dispatchLegacyCall(roomId, withVideo);
    }

    if (m_rtc) {
        const QString reason = m_rtc->joinBlockReason(roomId);
        if (reason == QLatin1String("media_encryption_unavailable")) {
            Q_EMIT callStartRefused(
                tr("This room is encrypted, and encrypted calls aren't "
                   "available yet on this build."));
            return false;
        }
        if (reason == QLatin1String("no_transport")) {
            Q_EMIT callStartRefused(
                tr("Calling isn't available on this homeserver because no "
                   "MatrixRTC service is configured."));
            return false;
        }
        if (reason == QLatin1String("undiscovered")) {
            Q_EMIT callStartRefused(
                tr("Still checking whether calling is available…"));
            return false;
        }
    }
    Q_EMIT callStartRefused(tr("Calling isn't available here."));
    return false;
}
RtcController *AppController::rtc() const { return m_rtc.get(); }
SfuCallController *AppController::groupCall() const
{
    return m_groupCall.get();
}

QObject *AppController::callCaptions()
{
    if (!m_callCaptions) {
        m_callCaptions = std::make_unique<CallCaptionController>(this);
#ifdef LIGHTNING_ENABLE_LOCAL_AI
        auto *recognizer = new AiCaptionRecognizer(
            qobject_cast<lightning::ai::AiController *>(ai()),
            [this] { return m_groupCall ? m_groupCall->roomId() : QString(); },
            m_callCaptions.get());
        m_callCaptions->setRecognizer(recognizer);
#endif
        const auto updateTap = [this] {
            m_groupCall->setCaptionTap(
                m_callCaptions->wantsAudio() ? m_callCaptions->sharedMixer() : nullptr,
                m_callCaptions->streamId());
        };
        connect(m_callCaptions.get(), &CallCaptionController::stateChanged,
                m_groupCall.get(), updateTap);
        connect(m_callCaptions.get(), &CallCaptionController::announcementStreamReset,
                m_groupCall.get(), updateTap);
        updateCallCaptionContext();
    }
    return m_callCaptions.get();
}

void AppController::updateCallCaptionContext()
{
    if (!m_callCaptions)
        return;
    const bool active = m_groupCall && m_groupCall->active();
    if (active && !m_callCaptionWasActive)
        ++m_callCaptionGeneration;
    m_callCaptionWasActive = active;
    m_callCaptions->setCallContext(m_callCaptionAccountEpoch,
                                   m_callCaptionGeneration, active);
}

CallDeviceController *AppController::callDevices() const
{
    return m_callDevices.get();
}

CallSoundController *AppController::callSounds() const
{
    return m_callSounds.get();
}

SoundRegistry *AppController::soundRegistry() const
{
    return m_soundRegistry.get();
}

AudioDeviceTester *AppController::audioTester() const
{
    return m_audioTester.get();
}

void AppController::enableCallSounds()
{
    if (m_callSounds->sink())
        return;
    QPointer<SettingsManager> settings = m_settings.get();
    auto player = std::make_unique<CallSoundPlayer>([settings] {
        return settings ? settings->preferredSpeakerId() : QString();
    }, this, m_soundRegistry->sourceSnapshot());
    connect(m_soundRegistry.get(), &SoundRegistry::changed, player.get(),
            &CallSoundPlayer::soundsChanged);
    CallDeviceController *devices = m_callDevices.get();
    devices->hasSpeaker();
    player->followOutputChanges(devices,
                                &CallDeviceController::audioOutputsChanged,
                                [devices] { return devices->hasSpeaker(); });
    m_callSounds->setSink(std::move(player));
}

void AppController::enableCallMediaEngine()
{
    // Both lanes report through the one device controller, which ignores a
    // generation lower than the last request: keep one monotonic source and
    // remember which lane owns the accepted request.
    enum class CameraSwitchLane { None, Legacy, Sfu };
    struct CameraSwitchOwner
    {
        quint64 generation = 0;
        quint64 serial = 0;
        QString requestedId;
        CameraSwitchLane lane = CameraSwitchLane::None;
    };
    auto cameraSwitch = std::make_shared<CameraSwitchOwner>();
#ifdef HAVE_LIGHTNING_WEBRTC
    if (qEnvironmentVariableIsSet("LIGHTNING_DISABLE_WEBRTC")) {
        qCInfo(lcApp) << "voice-call media engine disabled by environment";
        return;
    }
    QString whyNot;
    if (GstCallMediaBackend::runtimeAvailable(&whyNot)) {
        auto *engine = new GstCallMediaBackend(this);
        m_calls->setMediaBackend(engine);
        auto *cameraPortal = new CameraPortal(engine);
        cameraPortal->refreshCapability();
        engine->setAudioDeviceResolver([this] {
            GstCallMediaBackend::AudioDevicePlan plan;
            if (!m_settings || !m_callDevices)
                return plan;
            if (!m_settings->preferredMicrophoneId().isEmpty()) {
                const auto mic = m_callDevices->microphoneSelection();
                const SfuMediaEngine::MicrophoneCapture capture =
                    SfuMediaEngine::resolveMicrophoneCapture(mic);
                plan.microphoneFront =
                    SfuMediaEngine::microphoneFrontDescription(capture);
                plan.microphoneBinding = capture.binding;
                m_callDevices->noteMicrophoneBinding(
                    mic.id, capture.fellBack || capture.binding.refused);
            }
            if (!m_settings->preferredSpeakerId().isEmpty()) {
                const auto speaker = m_callDevices->speakerSelection();
                const SfuMediaEngine::OutputSink sink =
                    SfuMediaEngine::resolveSpeakerSink(
                        {speaker.id, speaker.description});
                plan.speakerSink = sink.sink;
                plan.speakerBinding = sink.binding;
            }
            return plan;
        });
        engine->setCameraResolver([this, cameraPortal](int portalFd) {
            GstCallMediaBackend::CameraPlan plan;
            if (qEnvironmentVariableIsSet("LIGHTNING_CALL_TEST_CAMERA")) {
                plan.front = QStringLiteral(
                    "videotestsrc is-live=true pattern=ball name=capsrc "
                    "! video/x-raw,width=640,height=360,"
                    "framerate=(fraction)30/1");
                return plan;
            }
            const bool direct = portalFd < 0;
#ifdef Q_OS_LINUX
            if (direct && sandboxenv::isSandboxed()) {
                if (cameraPortal->capability()
                    != portal::Capability::Unavailable)
                    plan.needsPortal = true;
                else
                    plan.refusal = QStringLiteral("camera_unavailable");
                return plan;
            }
#endif
            const QString source = SfuMediaEngine::cameraSource(portalFd);
            if (direct && m_callDevices) {
                const auto camera = m_callDevices->cameraSelection();
                // Never another camera in place of the chosen one.
                if (camera.id.isEmpty() && camera.preferredMissing) {
                    plan.refusal = QStringLiteral("camera_unavailable");
                    return plan;
                }
                if (!camera.id.isEmpty()) {
                    const auto resolved = SfuMediaEngine::resolveCameraBinding(
                        source, {camera.id, camera.description});
                    plan.binding = resolved.binding;
                    if (plan.binding.refused) {
                        plan.refusal = resolved.refusal;
                        return plan;
                    }
                }
            }
            plan.front =
                QStringLiteral("%1 name=capsrc ! %2 "
                               "! queue max-size-buffers=4 leaky=downstream "
                               "! videoconvert ! videoscale ! %3 "
                               "! capsfilter caps=\"%4\"")
                    .arg(source,
                         direct ? QStringLiteral("@ENTRY@")
                                : SfuMediaEngine::portalCameraEntry(),
                         SfuMediaEngine::cameraRateStage(!direct),
                         SfuMediaEngine::cameraLimitsCaps(!direct));
            if (direct) {
                plan.probe =
                    QStringLiteral("%1 name=capsrc ! fakesink").arg(source);
                plan.chooseEntry = [](GstElement *probe) {
                    QString ioMode = QStringLiteral("auto");
                    return SfuMediaEngine::captureCameraEntry(
                        probe, SfuMediaEngine::jpegCameraChainAvailable(),
                        &ioMode);
                };
            }
            return plan;
        });
        struct PortalRequestState
        {
            QString callId;
            quint64 serial = 0;
            bool outstanding = false;
        };
        auto portalRequest = std::make_shared<PortalRequestState>();
        connect(engine, &GstCallMediaBackend::cameraAccessNeeded, cameraPortal,
                [cameraPortal, portalRequest](const QString &callId,
                                              quint64 serial) {
                    // Cancel the predecessor first so its synchronous
                    // cancellation cannot be mistaken for this request.
                    if (portalRequest->outstanding) {
                        portalRequest->outstanding = false;
                        cameraPortal->cancel();
                    }
                    portalRequest->callId = callId;
                    portalRequest->serial = serial;
                    portalRequest->outstanding = true;
                    cameraPortal->requestAccess();
                });
        connect(cameraPortal, &CameraPortal::ready, engine,
                [engine, portalRequest](int fd) {
                    if (!portalRequest->outstanding) {
                        engine->providePortalCamera(QString(), 0, fd, QString());
                        return;
                    }
                    const QString callId = portalRequest->callId;
                    const quint64 serial = portalRequest->serial;
                    portalRequest->outstanding = false;
                    engine->providePortalCamera(callId, serial, fd, QString());
                });
        const auto refused = [engine, portalRequest](const QString &category) {
            if (!portalRequest->outstanding)
                return;
            const QString callId = portalRequest->callId;
            const quint64 serial = portalRequest->serial;
            portalRequest->outstanding = false;
            engine->providePortalCamera(callId, serial, -1, category);
        };
        connect(cameraPortal, &CameraPortal::cancelled, engine,
                [refused] { refused(QStringLiteral("cancelled")); });
        connect(cameraPortal, &CameraPortal::failed, engine, refused);
        connect(m_calls.get(), &CallController::cameraFailed, this,
                [this](const QString &category) {
                    qCWarning(lcApp) << "call camera failed category="
                                     << category;
                    Q_EMIT errorReported(tr("Your camera couldn't be started. "
                                            "The call goes on without it."));
                });
        auto lastCameraId = std::make_shared<QString>(
            m_callDevices ? m_callDevices->activeCameraId() : QString());
        connect(m_callDevices.get(),
                &CallDeviceController::activeDevicesChanged, engine,
                [this, engine, cameraSwitch, lastCameraId] {
                    engine->audioDevicesChanged();
                    const QString id = m_callDevices->activeCameraId();
                    if (id == *lastCameraId)
                        return;
                    *lastCameraId = id;
                    if (!m_calls->cameraOn()
                        || m_calls->activeCallId().isEmpty())
                        return;
                    const QString callId = m_calls->activeCallId();
                    if (!engine->canReplaceCamera(callId))
                        return;
                    const quint64 serial = m_callDevices->noteCameraSwitchStarted(
                        ++cameraSwitch->generation, id);
                    if (serial == 0)
                        return;
                    cameraSwitch->lane = CameraSwitchLane::Legacy;
                    cameraSwitch->serial = serial;
                    cameraSwitch->requestedId = id;
                    engine->cameraSelectionChanged(callId, serial);
                });
        connect(engine, &GstCallMediaBackend::cameraSelectionApplied, this,
                [this, cameraSwitch](const QString &, quint64 serial) {
                    if (!m_callDevices
                        || cameraSwitch->lane != CameraSwitchLane::Legacy
                        || serial != cameraSwitch->serial)
                        return;
                    m_callDevices->noteCameraSwitchApplied(
                        serial, cameraSwitch->generation,
                        cameraSwitch->requestedId);
                });
        connect(engine, &GstCallMediaBackend::cameraSelectionFailed, this,
                [this, cameraSwitch](const QString &, quint64 serial,
                                     const QString &category) {
                    if (!m_callDevices
                        || cameraSwitch->lane != CameraSwitchLane::Legacy
                        || serial != cameraSwitch->serial)
                        return;
                    m_callDevices->noteCameraSwitchFailed(
                        serial, cameraSwitch->generation, category);
                });
        connect(m_callDevices.get(),
                &CallDeviceController::cameraSwitchRetryRequested, engine,
                [this, engine, cameraSwitch](const QString &requestedId) {
                    if (!m_calls->sessionLive()
                        || m_calls->activeCallId().isEmpty())
                        return;
                    const quint64 serial = m_callDevices->noteCameraSwitchStarted(
                        ++cameraSwitch->generation, requestedId);
                    if (serial == 0)
                        return;
                    cameraSwitch->lane = CameraSwitchLane::Legacy;
                    cameraSwitch->serial = serial;
                    if (!m_calls->retryCameraSelection(serial))
                        m_callDevices->noteCameraSwitchFailed(
                            serial, cameraSwitch->generation,
                            QStringLiteral("start_failed"));
                });
        connect(m_calls.get(), &CallController::videoStateChanged, this,
                [this, cameraSwitch, cameraPortal, portalRequest] {
                    if (!m_calls->sessionLive() || m_calls->cameraOn())
                        return;
                    if (portalRequest->outstanding) {
                        portalRequest->outstanding = false;
                        cameraPortal->cancel();
                    }
                    if (m_callDevices
                        && cameraSwitch->lane == CameraSwitchLane::Legacy)
                        m_callDevices->noteCameraSwitchedOff(
                            cameraSwitch->generation);
                });
        connect(m_calls.get(), &CallController::stateChanged, this,
                [this, cameraSwitch, cameraPortal, portalRequest] {
                    if (m_calls->sessionLive())
                        return;
                    if (portalRequest->outstanding) {
                        portalRequest->outstanding = false;
                        cameraPortal->cancel();
                    }
                    if (cameraSwitch->lane != CameraSwitchLane::Legacy)
                        return;
                    if (m_callDevices)
                        m_callDevices->noteCameraCallEnded(
                            cameraSwitch->generation);
                    cameraSwitch->lane = CameraSwitchLane::None;
                });
        qCInfo(lcApp) << "voice-call media engine active (webrtcbin)";
    }
    QString sfuWhyNot;
    if (SfuMediaEngine::runtimeAvailable(&sfuWhyNot)) {
        auto *sfu = new SfuMediaEngine(this);
        m_groupCall->setMediaEngine(sfu);
        m_audioTester->setRuntimeAvailable(true);
        const auto applySfuDevices = [this, sfu] {
            const auto camera = m_callDevices->cameraSelection();
            const auto microphone = m_callDevices->microphoneSelection();
            const auto speaker = m_callDevices->speakerSelection();
            sfu->setPreferredDevices({camera.id, camera.description,
                                      camera.preferredMissing},
                                     microphone,
                                     {speaker.id, speaker.description});
        };
        applySfuDevices();
        const QPointer<CallDeviceController> switchDevices = m_callDevices.get();
        m_groupCall->setCameraSwitchReporter(
            {[switchDevices, cameraSwitch](quint64, const QString &id) {
                 if (!switchDevices)
                     return quint64(0);
                 const quint64 serial = switchDevices->noteCameraSwitchStarted(
                     ++cameraSwitch->generation, id);
                 if (serial != 0) {
                     cameraSwitch->lane = CameraSwitchLane::Sfu;
                     cameraSwitch->serial = serial;
                 }
                 return serial;
             },
             [switchDevices, cameraSwitch](quint64 serial, quint64,
                                           const QString &id) {
                 if (!switchDevices
                     || cameraSwitch->lane != CameraSwitchLane::Sfu
                     || serial != cameraSwitch->serial)
                     return false;
                 return switchDevices->noteCameraSwitchApplied(
                     serial, cameraSwitch->generation, id);
             },
             [switchDevices, cameraSwitch](quint64 serial, quint64,
                                           const QString &category) {
                 if (!switchDevices
                     || cameraSwitch->lane != CameraSwitchLane::Sfu
                     || serial != cameraSwitch->serial)
                     return false;
                 return switchDevices->noteCameraSwitchFailed(
                     serial, cameraSwitch->generation, category);
             },
             [switchDevices, cameraSwitch](quint64) {
                 if (!switchDevices
                     || cameraSwitch->lane != CameraSwitchLane::Sfu)
                     return;
                 switchDevices->noteCameraCallEnded(cameraSwitch->generation);
                 cameraSwitch->lane = CameraSwitchLane::None;
             }});
        connect(m_callDevices.get(),
                &CallDeviceController::activeDevicesChanged, sfu,
                applySfuDevices);
        connect(m_callDevices.get(),
                &CallDeviceController::cameraSwitchRetryRequested, this,
                [this, applySfuDevices](const QString &requestedId) {
                    if (!m_groupCall->active())
                        return;
                    applySfuDevices();
                    m_groupCall->retryCameraSwitch(requestedId);
                });
        connect(sfu, &SfuMediaEngine::microphoneBound, m_callDevices.get(),
                &CallDeviceController::noteMicrophoneBinding);
        connect(m_callDevices.get(),
                &CallDeviceController::audioOutputsChanged, sfu,
                [this, sfu] {
                    if (!sfu->active())
                        return;
                    sfu->notifyAudioOutputsChanged(
                        m_callDevices->hasSpeaker());
                });
        if (m_client)
            m_client->setCallMediaCapable(true);
        m_rtc->setMediaAvailable(true);
        m_rtc->setMediaEncryptionAvailable(true);
        // Probed asynchronously: a slow portal must not hold up startup.
        auto *screenCast = new ScreenCastPortal(this);
        connect(screenCast, &ScreenCastPortal::capabilityChanged, this,
                [screenCast] {
                    qCInfo(lcApp) << "screen-share portal capability="
                                  << int(screenCast->capability());
                });
        screenCast->refreshCapability();
        m_groupCall->setScreenCastPortal(screenCast);
        auto *groupCamera = new CameraPortal(this);
        connect(groupCamera, &CameraPortal::capabilityChanged, this,
                [groupCamera] {
                    qCInfo(lcApp) << "camera portal capability="
                                  << int(groupCamera->capability())
                                  << "present="
                                  << int(groupCamera->cameraPresence());
                });
        groupCamera->refreshCapability();
        m_groupCall->setCameraPortal(groupCamera);
        auto *preflightCamera = new CameraPortal(this);
        preflightCamera->refreshCapability();
        m_audioTester->setCameraPortal(preflightCamera);
        qCInfo(lcApp) << "group-call media engine active (webrtcbin/SFU)";
    } else {
        qCInfo(lcApp) << "group-call media engine unavailable:" << sfuWhyNot;
    }
    if (!GstCallMediaBackend::runtimeAvailable(&whyNot)) {
        qCInfo(lcApp) << "voice-call media engine unavailable:" << whyNot;
    }
#else
    qCInfo(lcApp) << "voice-call media engine not built into this binary";
#endif
}

QString AppController::verificationRoleAtStart(bool isSelf) const
{
    if (!isSelf)
        return QStringLiteral("other_user");
    if (sessionVerificationNeeded())
        return QStringLiteral("this_session");
    if (m_sessionTrustState == QLatin1String("Verified"))
        return QStringLiteral("other_session");
    return {};
}

QString AppController::sessionTrustStateFor(const QString &sdkVerificationState,
                                           bool ownIdentityAvailable,
                                           bool deviceCrossSigned)
{
    // Verified needs the SDK's `verification_state()` and the snapshot's
    // deviceCrossSigned to agree; before the first state arrives the snapshot
    // alone decides.
    if (sdkVerificationState == QLatin1String("verified"))
        return deviceCrossSigned ? QStringLiteral("Verified")
                                 : QStringLiteral("Not verified");
    if (sdkVerificationState == QLatin1String("unknown"))
        // Not cross-signed, an SDK "unknown" is settled: not verified.
        return deviceCrossSigned ? QStringLiteral("Unknown")
                                 : QStringLiteral("Not verified");
    if (!ownIdentityAvailable)
        return QStringLiteral("Cross-signing unavailable");
    if (sdkVerificationState == QLatin1String("unknown"))
        return QStringLiteral("Unknown");
    if (sdkVerificationState == QLatin1String("unverified") || !deviceCrossSigned)
        return QStringLiteral("Not verified");
    return QStringLiteral("Verified");
}

bool AppController::verificationEventIsCurrent(const QString &flowId,
                                               quint64 attempt,
                                               int weStarted) const
{
    if (!m_verificationAccountId.isEmpty() && m_client
        && m_client->currentUserId() != m_verificationAccountId)
        return false;
    if (m_verificationState == QLatin1String("done")
        || m_verificationState == QLatin1String("cancelled")
        || m_verificationState.startsWith(QLatin1String("failed")))
        return false;
    if (flowId.isEmpty()) {
        // An outgoing other-user start failure has its own operation-scoped
        // signal; a bare failure must not close the consent dialog.
        if (!m_verificationTargetUserId.isEmpty() || m_verificationOpId != 0)
            return false;
        // A pre-flow failure belongs to the outgoing start that is active now.
        if (weStarted != 1 || m_verificationStartAttempt == 0)
            return false;
        return attempt != 0 && attempt == m_verificationStartAttempt;
    }
    if (flowId != m_verificationFlowId || m_verificationDirection.isEmpty())
        return false;
    if (weStarted >= 0) {
        const int expected = m_verificationDirection == QLatin1String("outgoing")
            ? 1 : 0;
        if (weStarted != expected)
            return false;
    }
    return true;
}

bool AppController::verificationEventIsCurrent(const QString &flowId) const
{
    if (!m_verificationAccountId.isEmpty() && m_client
        && m_client->currentUserId() != m_verificationAccountId)
        return false;
    if (m_verificationState == QLatin1String("done")
        || m_verificationState == QLatin1String("cancelled")
        || m_verificationState.startsWith(QLatin1String("failed")))
        return false;
    if (flowId.isEmpty()) {
        if (!m_verificationTargetUserId.isEmpty() || m_verificationOpId != 0)
            return false;
        return m_verificationFlowId.isEmpty();
    }
    return flowId == m_verificationFlowId
        && !m_verificationDirection.isEmpty();
}

#ifdef ENABLE_RUST_SDK_BACKEND
bool AppController::hasCurrentUserVerificationStart()
{
    if (!m_pendingUserVerificationStart)
        return false;
    auto *rust = qobject_cast<RustSdkMatrixClient *>(m_client.get());
    const auto &start = *m_pendingUserVerificationStart;
    if (!rust || start.client.data() != rust
        || start.accountId != rust->currentUserId()
        || start.generation != rust->verificationSessionGeneration()) {
        m_pendingUserVerificationStart.reset();
        return false;
    }
    return true;
}
#endif

QString AppController::verificationTerminalText() const
{
    if (m_verificationState != QLatin1String("cancelled")
        && !m_verificationState.startsWith(QLatin1String("failed")))
        return {};
    const QString category = m_verificationState == QLatin1String("cancelled")
        ? m_verificationCancelReason : m_verificationFailureCategory;
    if (category == QLatin1String("mismatch"))
        return tr("The security check did not match, so nothing was verified. "
                  "Someone may be intercepting the connection: do not trust it "
                  "until you know why.");
    if (category == QLatin1String("timeout"))
        return tr("Verification timed out. Start it again to try once more.");
    if (category == QLatin1String("cancelled_remote"))
        return tr("The other session cancelled the verification. Start it "
                  "again when both sessions are ready.");
    if (category == QLatin1String("cancelled_local"))
        return tr("You cancelled the verification. Start it again when both "
                  "sessions are ready.");
    if (category == QLatin1String("unsupported"))
        return tr("This verification method is not supported by one of the "
                  "sessions. Try another session.");
    if (category == QLatin1String("own_identity_missing"))
        return tr("This session has no cross-signing identity yet, so it "
                  "cannot verify another session. Set up cross-signing, then "
                  "try again.");
    if (category == QLatin1String("user_identity_missing"))
        return tr("This person has no cross-signing identity yet. Ask them to "
                  "set up cross-signing before trying again.");
    if (category == QLatin1String("network"))
        return tr("Lightning could not reach the server to complete "
                  "verification. Check your connection and try again.");
    if (category == QLatin1String("user_identity_missing"))
        return tr("That account has no cross-signing identity to verify "
                  "yet. They need to set up cross-signing first.");
    if (m_verificationState == QLatin1String("cancelled"))
        return tr("Verification cancelled.");
    return tr("Verification failed. Start it again, or try another session.");
}

bool AppController::sessionVerificationNeeded() const
{
    return m_client && m_client->isLoggedIn()
        && m_cryptoHealth && m_cryptoHealth->cryptoSupported()
        && m_sessionTrustState == QLatin1String("Not verified");
}

bool AppController::sessionVerificationWarning() const
{
    return sessionVerificationNeeded() && m_settings
        && !m_settings->verificationWarningDismissed();
}

void AppController::dismissVerificationWarning()
{
    if (m_settings)
        m_settings->setVerificationWarningDismissed(true);
}

bool AppController::initialSyncDone() const
{
    return m_client && m_client->initialSyncDone();
}

bool AppController::systemDarkMode() const
{
    if (auto *hints = QGuiApplication::styleHints())
        return hints->colorScheme() == Qt::ColorScheme::Dark;
    return false;
}

QString AppController::syncModeLabel() const
{
    if (!m_client || m_backend != RustBackend) return {};
    const QString mode = m_client->syncMode();
    if (mode == QLatin1String("sliding_sync")) return tr("Modern room list");
    if (mode == QLatin1String("classic_fallback")) return tr("Compatibility mode");
    if (mode == QLatin1String("probing")) return tr("Checking server support…");
    return {};
}

QString AppController::rustDeviceIdRedacted() const
{
#ifdef ENABLE_RUST_SDK_BACKEND
    if (m_backend != RustBackend || !m_client)
        return {};
    auto *rust = qobject_cast<const RustSdkMatrixClient *>(m_client.get());
    if (!rust) return {};
    const QString id = rust->currentDeviceId().trimmed();
    if (id.isEmpty()) return {};
    if (id.size() <= 8) return id;
    return id.left(4) + QLatin1String("...") + id.right(4);
#else
    return {};
#endif
}

bool AppController::applyRecoveryInterruptedState(const QString &state)
{
    static const QString prefix = QStringLiteral("recovery_reconcile:");
    if (!state.startsWith(prefix))
        return false;
    const QStringList parts = state.split(QLatin1Char(':'));
    if (parts.size() != 5)
        return true;
    const QString verdict = parts.at(1);
    static const QStringList known = {
        QStringLiteral("unknown"),
        QStringLiteral("no_change"),
        QStringLiteral("needs_retry"),
        QStringLiteral("key_not_acknowledged"),
        QStringLiteral("reconciled"),
        QStringLiteral("partly_applied"),
    };
    if (!known.contains(verdict))
        return true;
    const bool cleared = verdict == QLatin1String("reconciled")
        || verdict == QLatin1String("no_change");
    m_recoveryInterruptedState = cleared ? QString() : verdict;
    m_recoveryInterruptedSessionVerified = parts.at(2) == QLatin1String("1");
    m_recoveryInterruptedBackupUsable = parts.at(3) == QLatin1String("1");
    Q_EMIT recoveryInterruptedChanged();
    return true;
}

void AppController::clearRecoveryInterruptedNotice()
{
    const bool shown = !m_recoveryInterruptedState.isEmpty()
        || m_recoveryInterruptedSessionVerified
        || m_recoveryInterruptedBackupUsable;
    if (!shown)
        return;
    m_recoveryInterruptedState.clear();
    m_recoveryInterruptedSessionVerified = false;
    m_recoveryInterruptedBackupUsable = false;
    Q_EMIT recoveryInterruptedChanged();
}

void AppController::requestRecoverFromBackup(const QString &recoveryKey)
{
#ifdef ENABLE_RUST_SDK_BACKEND
    if (m_backend != RustBackend || !m_client) {
        Q_EMIT recoveryStateChanged(QStringLiteral("failed"),
            tr("Recovery is only available on the Rust backend."));
        return;
    }
    if (recoveryKey.trimmed().isEmpty()) {
        Q_EMIT recoveryStateChanged(QStringLiteral("failed"),
            tr("Recovery key is empty."));
        return;
    }
    auto *rust = qobject_cast<RustSdkMatrixClient *>(m_client.get());
    if (!rust) {
        Q_EMIT recoveryStateChanged(QStringLiteral("failed"),
            tr("Rust backend not available."));
        return;
    }
    Q_EMIT recoveryStateChanged(QStringLiteral("attempted"), QString());
    rust->recoverFromBackup(recoveryKey);
#else
    Q_UNUSED(recoveryKey);
    Q_EMIT recoveryStateChanged(QStringLiteral("failed"),
        tr("This build has no Rust SDK backend."));
#endif
}

int AppController::statusErrorExpiryMs(int length)
{
    return std::clamp(4000 + 60 * length, 8000, 30000);
}

void AppController::setStatusErrorExpiryMsForTest(int ms)
{
    m_statusErrorExpiryForTestMs = ms;
}

bool AppController::statusErrorIsRunningCallNotice() const
{
    const bool callRunning = m_groupCall->active() || m_calls->sessionLive();
    return callRunning && !m_callStatusNotice.isEmpty()
        && m_statusError == m_callStatusNotice;
}

void AppController::armStatusErrorExpiry(quint64 seq)
{
    const int ms = m_statusErrorExpiryForTestMs > 0
        ? m_statusErrorExpiryForTestMs
        : statusErrorExpiryMs(int(m_statusError.size()));
    QTimer::singleShot(ms, this, [this, seq] {
        if (seq != m_statusErrorSeq)
            return;
        if (statusErrorIsRunningCallNotice())
            armStatusErrorExpiry(seq);
        else
            clearStatusError(false);
    });
}

void AppController::clearStatusError(bool keepCallNotice)
{
    if (m_statusError.isEmpty())
        return;
    if (keepCallNotice && statusErrorIsRunningCallNotice())
        return;
    Q_EMIT errorReported(QString());
}

void AppController::dismissStatusError()
{
    clearStatusError(false);
}

void AppController::closeCurrentRoomNoLongerIn(const QString &roomId)
{
    if (roomId.isEmpty())
        return;
    if (m_voicePlayback && m_voicePlayback->active()
        && m_voicePlayback->roomId() == roomId)
        m_voicePlayback->stop();
    if (m_groupCall && m_groupCall->active()
        && m_groupCall->roomId() == roomId)
        m_groupCall->leave();
    if (m_calls && m_calls->activeRoomId() == roomId) {
        if (m_calls->state() == CallController::State::Ringing)
            m_calls->rejectIncoming();
        else
            m_calls->hangup();
    }
    if (m_panes && m_panes->paneForRoom(roomId)) {
        m_panes->refreshAvailability();
    } else if (m_currentRoomId == roomId) {
        qCInfo(lcApp) << "open room closed: no longer joined or invited";
#ifdef ENABLE_RUST_SDK_BACKEND
        if (auto *rust = qobject_cast<RustSdkMatrixClient *>(m_client.get()))
            rust->closeRoomTimeline();
#endif
        setCurrentRoomId(QString());
    }
    if (m_roomInfo->roomId() == roomId)
        m_roomInfo->setRoomId(QString());
}

void AppController::applyFocusedPaneGlobals()
{
    ConversationPane *pane = focusedPane();
    if (!pane)
        return;
    const QString roomId = pane->roomId();
#ifdef LIGHTNING_ENABLE_LOCAL_AI
    if (m_summaries) {
        m_summaries->setTimelineModel(pane->timeline());
        m_summaries->setThreadController(pane->thread());
        m_summaries->setPaginationController(pane->pagination());
    }
#endif
    if (m_currentRoomId == roomId)
        return;
#ifdef LIGHTNING_ENABLE_LOCAL_AI
    if (m_summaries)
        m_summaries->dismiss();
#endif
    syncFocusedPaneFlags();
    applyRoomGlobals(roomId);
}

void AppController::syncFocusedPaneFlags()
{
    ConversationPane *pane = focusedPane();
    if (!pane || !m_panes)
        return;
    const bool atLatest = m_panes->paneAtLatest(pane->paneId());
    if (m_activeRoomAtLatest != atLatest) {
        m_activeRoomAtLatest = atLatest;
        Q_EMIT activeRoomAtLatestChanged();
    }
    const bool hydrating = m_panes->paneHydrating(pane->paneId());
    if (m_activeRoomHydrating != hydrating) {
        m_activeRoomHydrating = hydrating;
        Q_EMIT activeRoomHydratingChanged();
    }
}

void AppController::applyRoomGlobals(const QString &roomId)
{
    const QString previousRoom = m_currentRoomId;
    m_currentRoomId = roomId;
    retireDateJumps();
    ++m_currentRoomOpenSerial;
    if (roomId != m_startupComposerFocusRoom)
        m_startupComposerFocusRoom.clear();
    if (!roomId.isEmpty()) {
        m_restoreRoomId.clear();
        if (!m_accountSwitching)
            m_quickSwitcher->noteVisited(roomId);
        if (m_settings && m_client && !m_accountSwitching && !m_screenshotDemo) {
            const QString uid = m_client->currentUserId();
            m_settings->setLastOpenedRoom(uid, roomId);
            const QString scope =
                m_spaces ? m_spaces->activeSpaceId() : QString();
            // Only a room the Space actually lists can be its remembered one.
            if (!m_reopeningRestoredRoom
                && (scope.isEmpty() || m_spaces->includesRoom(scope, roomId)))
                m_settings->setLastOpenedRoomInScope(uid, scope, roomId);
        }
    }
    if (!m_roomHistoryNavigating)
        m_roomHistory.visit(roomId);
    if (!roomId.isEmpty() && !m_accountSwitching) {
        m_roomTabs->captureAnchor(previousRoom);
        const bool newTab = std::exchange(m_roomTabsOpenInNewTab, false);
        if (m_roomTabs->noteRoomOpened(roomId, newTab,
                                        !m_workspaceRestoringRoom))
            scheduleRoomTabsRestore(roomId);
    }
    if (!roomId.isEmpty() && m_client) {
        const RoomInfo info = m_client->roomInfo(roomId);
        m_currentRoomListed =
            !info.id.isEmpty() && info.membership != RoomInfo::Left;
    } else {
        m_currentRoomListed = false;
    }
    lightning::switchtrace::abandonRoomInteractive();
    if (!roomId.isEmpty())
        lightning::switchtrace::stepBegin(lightning::switchtrace::Step::S11);
    m_eventContext->handleCurrentRoomChanged(roomId);
    m_playback->stopAll();
    m_voicePlayback->reclaimAudibility();
    m_mediaBridge->dropQueuedSpeculative();
    m_stickers->setActiveRoomId(roomId);
    m_roomUpgrade->setRoomId(roomId);
    if (!roomId.isEmpty()) {
        m_rtc->refresh(roomId);
        const QVariantMap room = m_roomList->findRoom(roomId);
        const bool known =
            room.value(QStringLiteral("encryptionKnown")).toBool();
        if (known) {
            m_rtc->setRoomEncrypted(
                roomId, room.value(QStringLiteral("encrypted")).toBool());
        }
    }
    m_threads->setActiveRoom(roomId);
    m_roomList->setPinnedRoomId(roomId);
    if (m_spaceChannels)
        m_spaceChannels->setOpenRoomId(roomId);
    bool membersRequested = false;
    if (!roomId.isEmpty() && m_client
        && !m_memberHydratedRooms.contains(roomId)) {
        if (m_client->requestRoomMembers(roomId) != 0) {
            m_memberHydratedRooms.insert(roomId);
            membersRequested = true;
        }
    }
    m_rtc->setCurrentRoom(roomId, membersRequested);
    if (!roomId.isEmpty() && m_client) {
        constexpr int kEagerBridgeMemberCeiling = 500;
        bool isSpace = false;
        int loadedMembers = 0;
        for (const auto &info : m_client->rooms()) {
            if (info.id != roomId)
                continue;
            isSpace = info.isSpace;
            loadedMembers = static_cast<int>(info.members.size());
            break;
        }
        if (!isSpace) {
            requestRoomBridgeInfo(roomId,
                                  loadedMembers <= kEagerBridgeMemberCeiling);
        }
    }
    Q_EMIT currentRoomIdChanged();
}

bool AppController::roomTabsRestoringAnchor() const
{
    return m_workspaceReadHold;
}

int AppController::roomTabsAnchorRestoresForTest() const
{
    return m_roomTabs ? m_roomTabs->anchorRestoresForTest() : 0;
}

bool AppController::openRoomInNewTab(const QString &roomId)
{
    if (!m_settings || !m_settings->roomTabsEnabled() || m_screenshotDemo
        || !m_roomTabs || roomId.isEmpty()) {
        return false;
    }
    if (!m_roomTabs->canOpenInNewTab(roomId)) {
        Q_EMIT errorReported(
            tr("All tab slots are in use. Close a tab before opening another."));
        return false;
    }
    m_roomTabsOpenInNewTab = true;
    openRoom(roomId);
    if (m_roomTabsOpenInNewTab) {
        // setCurrentRoomId() was a no-op for the room already showing.
        m_roomTabsOpenInNewTab = false;
        if (m_roomTabs->noteRoomOpened(roomId, true))
            scheduleRoomTabsRestore(roomId);
    }
    return true;
}

void AppController::activateRoomTab(int index, const QString &roomId,
                                    const QString &thread,
                                    const QString &anchor,
                                    bool threadPanel)
{
    Q_UNUSED(index);
    if (roomId.isEmpty() || !m_settings || !m_settings->roomTabsEnabled())
        return;
    ConversationPane *pane = focusedPane();
    if (roomId == m_currentRoomId && pane) {
        m_roomTabs->setThread(roomId, thread, threadPanel);
        if (threadPanel && !thread.isEmpty())
            showThread(roomId, thread);
        else if (!threadPanel && pane->thread()->active()
                 && pane->thread()->roomId() == roomId)
            pane->thread()->close();
        if (!anchor.isEmpty() && pane->timeline()->roomId() == roomId) {
            m_workspaceRestoreRoom = roomId;
            m_workspaceRestoreAnchor = anchor;
            m_workspaceJumpPending = true;
            m_workspaceJumpIssued = true;
            m_roomTabs->noteAnchorRestoreForTest();
            noteWorkspaceReadHold(true);
            pane->pagination()->jumpToEvent(anchor);
        }
        return;
    }
    m_roomTabsOpenInNewTab = false;
    openRoom(roomId);
}

void AppController::scheduleRoomTabsRestore(const QString &roomId)
{
    if (!m_roomTabs || !m_settings
        || !m_settings->roomTabsEnabled() || roomId.isEmpty())
        return;
    const lightning::WorkspaceState::Tab tab = m_roomTabs->activeTab();
    if (tab.room != roomId)
        return;
    m_workspaceRestoreRoom = roomId;
    m_workspaceRestoreAnchor = tab.anchor;
    m_workspaceRestoreThread = tab.thread;
    m_workspaceRestorePanel = tab.threadPanel;
    m_workspaceJumpPending = false;
    m_workspaceJumpIssued = false;
    noteWorkspaceReadHold(false);
}

void AppController::finishWorkspaceAnchorRestore(bool located)
{
    if (!m_workspaceJumpPending)
        return;
    m_workspaceJumpPending = false;
    m_workspaceJumpIssued = false;
    m_workspaceRestoreAnchor.clear();
    if (located) {
        noteWorkspaceReadHold(false);
        return;
    }
    Q_EMIT roomTabsRestoreFailed();
    noteWorkspaceReadHold(false);
    Q_EMIT errorReported(
        tr("That message is no longer available; showing the latest "
           "messages."));
}

void AppController::noteWorkspaceReadHold(bool hold)
{
    if (m_workspaceReadHold == hold)
        return;
    m_workspaceReadHold = hold;
    Q_EMIT roomTabsRestoreChanged();
}

void AppController::pruneWorkspaceAfterInitialSync()
{
    if (!m_roomTabs || m_workspacePrunedAfterSync || !m_client
        || !m_client->initialSyncDone() || !m_settings
        || !m_settings->roomTabsEnabled()) {
        return;
    }
    m_workspacePrunedAfterSync = true;
    QSet<QString> joined;
    for (const RoomInfo &room : m_client->rooms()) {
        if (room.membership == RoomInfo::Joined)
            joined.insert(room.id);
    }
    m_roomTabs->pruneUnjoined(
        [&joined](const QString &roomId) { return joined.contains(roomId); });
}

void AppController::syncRoomTabThread()
{
    if (!m_roomTabs || !m_roomTabs->enabled() || m_accountSwitching)
        return;
    ConversationPane *pane = focusedPane();
    if (!pane)
        return;
    ThreadController *thread = pane->thread();
    if (thread->active() && !thread->roomId().isEmpty()) {
        m_lastThreadRoom = thread->roomId();
        m_roomTabs->setThread(thread->roomId(), thread->rootEventId(), true);
    } else if (!m_lastThreadRoom.isEmpty()
               && pane->roomId() == m_lastThreadRoom) {
        m_roomTabs->setThread(m_lastThreadRoom, {}, false);
        m_lastThreadRoom.clear();
    }
}

ConversationPane *AppController::createDetachedPaneForTest()
{
    auto pane = std::make_unique<ConversationPane>(this);
    TimelineModel *timeline = pane->timeline();
    timeline->setClient(m_client.get());
    timeline->setProfileResolver(m_userProfiles.get());
    pane->composer()->setClient(m_client.get());
    pane->composer()->setDraftStore(m_draftStore.get());
    pane->composer()->attachments()->setStagedImages(&m_stagedImages);
    pane->mentionSuggestions()->setClient(m_client.get());
    pane->thread()->setClient(m_client.get());
    pane->thread()->setDraftStore(m_draftStore.get());
    pane->thread()->attachments()->setStagedImages(&m_stagedImages);
    if (m_resourcePolicy) {
        pane->composer()->attachments()->setWorkPermits(m_resourcePolicy->workPermits());
        pane->thread()->attachments()->setWorkPermits(m_resourcePolicy->workPermits());
    }
    pane->richComposerBridge()->setThread(pane->thread());
    pane->pagination()->setAnchorStore(m_primaryAnchorStore.get());
    pane->pagination()->setClient(m_client.get());
    pane->pagination()->setTimelineModel(timeline);
    pane->pagination()->setAnchorPersistence(anchorPersistenceEnabled());
    pane->readReceipts()->setClient(m_client.get());
    pane->readReceipts()->setTimelineModel(timeline);
    pane->pinned()->setClient(m_client.get());
    pane->roomPolls()->setClient(m_client.get());
    pane->openRoomPermissions()->setClient(m_client.get());
    pane->timelineScroll()->setWheelSpeedValue(m_settings->timelineWheelSpeed());
    pane->threadScroll()->setWheelSpeedValue(m_settings->timelineWheelSpeed());
    m_testPanes.push_back(std::move(pane));
    return m_testPanes.back().get();
}

void AppController::onFocusedPaneChanged()
{
    ConversationPane *previous = m_lastFocusedPane;
    ConversationPane *pane = focusedPane();
    if (previous && previous != pane && previous->thread())
        previous->thread()->closeList();
    m_lastFocusedPane = pane;
    if (m_workspaceLoading)
        return;
    syncFocusedPaneFlags();
    applyFocusedPaneGlobals();
    syncRoomTabThread();
#ifdef ENABLE_RUST_SDK_BACKEND
    if (m_backend == RustBackend && m_currentScreen == MainScreen && m_panes
        && m_panes->visiblePaneCount() == 1
        && m_panes->isPaneVisible(focusedPane()->paneId())
        && focusedPane()->availability() == ConversationPane::Available
        && !m_currentRoomId.isEmpty()) {
        if (auto *rust = qobject_cast<RustSdkMatrixClient *>(m_client.get());
            rust && !rust->openRoomViews().contains(m_currentRoomId))
            rust->openRoomTimeline(m_currentRoomId);
    }
#endif
    Q_EMIT focusedPaneChanged();
}

void AppController::setCurrentRoomId(const QString &roomId)
{
    ConversationPane *pane = focusedPane();
    if (m_currentRoomId == roomId && pane && pane->roomId() == roomId)
        return;
    if (m_roomTabs && m_roomTabs->enabled() && !m_currentRoomId.isEmpty()
        && m_currentRoomId != roomId) {
        m_roomTabs->captureAnchor(m_currentRoomId);
    }
    if (roomId.isEmpty()) {
        if (m_panes && pane)
            m_panes->setPaneTarget(pane->paneId(), QString(), QString());
        else
            primaryPane()->setTarget(QString());
        applyFocusedPaneGlobals();
        return;
    }
    if (m_panes && m_workspaces && pane) {
        ConversationPane *shown = m_panes->paneForRoom(roomId);
        if (shown && shown != pane) {
            m_panes->focusPane(shown->paneId());
            return;
        }
        if (pane->roomId() != roomId) {
            const QString previousRoom = m_currentRoomId;
            m_currentRoomId = roomId;
            m_workspaces->retargetFocused(roomId);
            if (pane->roomId() != roomId) {
                m_currentRoomId = previousRoom;
                return;
            }
            syncFocusedPaneFlags();
            applyRoomGlobals(roomId);
        } else {
            applyFocusedPaneGlobals();
        }
        return;
    }
    primaryPane()->setTarget(roomId);
    applyFocusedPaneGlobals();
}

void AppController::showLogin()
{
    if (m_auth->logoutPending() && m_client->isLoggedIn()) {
        qCInfo(lcApp) << "add account refused: a sign-out is in progress";
        return;
    }
    retireMatrixLinkNavigation();
    if (m_client->isLoggedIn())
        m_addAccountReturnTo = m_settings->activeAccountUserId();
    clearQueuedAccountSwitch("add-account");
    if (m_groupCall && m_client->isLoggedIn())
        m_groupCall->leave();
    primaryPane()->composer()->setRoomId({});
    setCurrentScreen(LoginScreen);
}
bool AppController::showMain()
{
    // An add-account browser sign-in left behind: its loopback listener and
    // the server's page stay live for up to fifteen minutes, and finishing it
    // later would replace the session the user went back to. Cancelled first;
    // the backend answers synchronously with loginFailed, whose handler is
    // told not to start the return-to restore this function makes below.
    if (m_auth && m_auth->browserLoginInProgress()) {
        qCInfo(lcApp) << "leaving the sign-in screen: cancelling the browser "
                         "sign-in still waiting";
        m_abandoningBrowserSignIn = true;
        m_auth->cancelBrowserLogin();
        m_abandoningBrowserSignIn = false;
    }
    if (!m_client->isLoggedIn() && !m_accountSwitching) {
        const QString returnTo = std::exchange(m_addAccountReturnTo, QString{});
        if (!returnTo.isEmpty() && m_settings->hasSavedAccount(returnTo))
            m_settings->setActiveAccountUserId(returnTo);
        if (m_settings->hasSession()) {
            const quint64 failuresBefore = m_loginFailures;
            m_client->restoreSession();
            if (m_loginFailures != failuresBefore) {
                qCInfo(lcApp) << "back to the app: the restore failed at once "
                                 "— staying on the sign-in screen";
                m_backgroundRestore = false;
                return false;
            }
        }
    }
    m_addAccountReturnTo.clear();
    m_backgroundRestore = false;
    Q_EMIT errorReported(QString{});
    primaryPane()->composer()->setRoomId(m_currentRoomId);
    setCurrentScreen(MainScreen);
    return true;
}
void AppController::showSettings()
{
    primaryPane()->composer()->setRoomId({});
    if (primaryPane()->thread()) {
        primaryPane()->thread()->close();
        primaryPane()->thread()->closeList();
    }
    if (m_eventContext)
        m_eventContext->close();
    setCurrentScreen(SettingsScreen);
}

void AppController::openArchiveViewer()
{
    Q_EMIT archiveViewerRequested();
}

QString AppController::exportArchiveRoomText(const QUrl &fileUrl,
                                             bool allowPlaintext)
{
    if (!m_archiveOpen || !m_archiveOpen->opened() || !m_archiveModel)
        return tr("No archive is open.");
    if (!allowPlaintext)
        return tr("Plaintext export was not confirmed.");
    if (!fileUrl.isValid() || !fileUrl.isLocalFile())
        return tr("Choose a file on this computer.");

    const qint64 roomOrdinal = m_archiveModel->currentRoom();

    QString roomName;
    QString roomId;
    for (const QVariant &room : m_archiveModel->rooms()) {
        const QVariantMap map = room.toMap();
        if (map.value(QStringLiteral("ordinal")).toLongLong() == roomOrdinal) {
            roomName = map.value(QStringLiteral("name")).toString();
            roomId = map.value(QStringLiteral("room_id")).toString();
            break;
        }
    }

    QList<TimelineEvent> events;
    int undecryptableCount = 0;
    bool exhausted = false;
    constexpr qint64 kExportPageSize = 200;
    qint64 offset = 0;
    while (true) {
        const QVariantList rows =
            m_archiveModel->roomPage(roomOrdinal, offset, kExportPageSize);
        if (rows.isEmpty()) {
            exhausted = true;
            break;
        }
        for (const QVariant &value : rows) {
            const QVariantMap row = value.toMap();
            TimelineEvent event;
            event.eventId = row.value(QStringLiteral("event_id")).toString();
            event.roomId = roomId;
            event.sender = row.value(QStringLiteral("sender")).toString();
            event.senderDisplayName =
                row.value(QStringLiteral("display_name")).toString();
            const qint64 timestampMs =
                row.value(QStringLiteral("timestamp")).toLongLong();
            if (timestampMs > 0)
                event.timestamp =
                    QDateTime::fromMSecsSinceEpoch(timestampMs, Qt::UTC);
            event.body = row.value(QStringLiteral("body")).toString();
            event.redacted =
                row.value(QStringLiteral("redacted")).toBool();
            event.undecryptable =
                row.value(QStringLiteral("undecryptable")).toBool();
            if (event.undecryptable)
                ++undecryptableCount;
            events.append(event);
        }
        offset += rows.size();
        if (rows.size() < kExportPageSize) {
            exhausted = true;
            break;
        }
    }
    const QVariantMap coverage = m_archiveModel->roomCoverage(roomOrdinal);
    const bool complete = exhausted
        && coverage.value(QStringLiteral("complete")).toBool();

    roomexport::Options options;
    options.roomName = roomName;
    options.roomId = roomId;
    options.encrypted = true;
    options.allowEncryptedPlaintext = true;
    options.scope = QStringLiteral("archive-room");
    options.rangeDescription =
        QStringLiteral("all archived messages in this room");
    options.termination = complete ? QStringLiteral("start") : QString();
    options.reachesStartOfRoom = complete;
    options.undecryptableCount = undecryptableCount;
    const QString text = roomexport::renderPlainText(events, options);

    const QString path = fileUrl.toLocalFile();
    const bool targetExisted = QFileInfo::exists(path);
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text))
        return tr("Could not write that file.");
    if (!targetExisted
        && !file.setPermissions(QFileDevice::ReadOwner
                                | QFileDevice::WriteOwner))
        return tr("Could not write that file.");
    const QByteArray encoded = text.toUtf8();
    if (file.write(encoded) != encoded.size() || !file.commit())
        return tr("Could not write that file.");
    return {};
}

void AppController::showSettingsSection(const QString &section)
{
    m_requestedSettingsSection = section;
    showSettings();
    Q_EMIT settingsSectionRequested(section);
}

QString AppController::takeRequestedSettingsSection()
{
    const QString section = m_requestedSettingsSection;
    m_requestedSettingsSection.clear();
    return section;
}

void AppController::requestSettingsSearchFocus()
{
    m_settingsSearchFocusRequested = true;
    showSettings();
    Q_EMIT settingsSearchFocusRequested();
}

bool AppController::takeSettingsSearchFocusRequested()
{
    const bool requested = m_settingsSearchFocusRequested;
    m_settingsSearchFocusRequested = false;
    return requested;
}

QUrl AppController::defaultFileDialogFolder() const
{
    for (const auto location : { QStandardPaths::PicturesLocation,
                                 QStandardPaths::DocumentsLocation,
                                 QStandardPaths::HomeLocation }) {
        const QString dir = QStandardPaths::writableLocation(location);
        if (!dir.isEmpty() && QFileInfo::exists(dir))
            return QUrl::fromLocalFile(dir);
    }
    return {};
}

namespace {
const auto kDefaultIconResource =
    ":/qt/qml/MatrixClient/data/icons/hicolor/256x256/apps/lightning.png";
}

QString AppController::appIconSource() const
{
    if (m_settings && m_settings->customAppIconEnabled()) {
        const QString file = matrix::app_data::customAppIconFile();
        if (!file.isEmpty() && QFileInfo::exists(file)) {
            return QUrl::fromLocalFile(file).toString()
                   + QStringLiteral("?v=")
                   + QString::number(m_appIconRevision);
        }
    }
    return QLatin1String("qrc") + QLatin1String(kDefaultIconResource);
}

void AppController::applyAppIcon()
{
    if (m_settings && m_settings->customAppIconEnabled()) {
        const QString file = matrix::app_data::customAppIconFile();
        if (!file.isEmpty() && QFileInfo::exists(file)) {
            const QIcon icon(file);
            if (!icon.isNull()) {
                QGuiApplication::setWindowIcon(icon);
                return;
            }
        }
        qCWarning(lcApp) << "custom app icon enabled but unreadable;"
                         << "showing the default icon";
    }
    QGuiApplication::setWindowIcon(QIcon::fromTheme(
        QStringLiteral("lightning"),
        QIcon(QLatin1String(kDefaultIconResource))));
}

QString AppController::setCustomAppIconFromFile(const QUrl &fileUrl)
{
    if (!m_settings || !fileUrl.isLocalFile())
        return tr("Choose a local image file.");
    QFile in(fileUrl.toLocalFile());
    if (!in.open(QIODevice::ReadOnly))
        return tr("The image could not be read.");
    if (in.size() > appicon::kMaxInputBytes)
        return tr("The image is too large — 32 MiB at most.");
    const QByteArray bytes = in.read(appicon::kMaxInputBytes + 1);
    if (bytes.size() > appicon::kMaxInputBytes)
        return tr("The image is too large — 32 MiB at most.");
    const appicon::NormalizeResult normalized = appicon::normalizeIconBytes(bytes);
    if (!normalized.ok) {
        if (normalized.category == QLatin1String("too_large_bytes"))
            return tr("The image is too large — 32 MiB at most.");
        if (normalized.category == QLatin1String("too_large_dimensions"))
            return tr("The image is too large — %1×%1 at most.").arg(appicon::kMaxSquareEdge);
        if (normalized.category == QLatin1String("too_small"))
            return tr("The image is too small — 16×16 at least.");
        return tr("Choose a PNG, JPEG, WebP, BMP or GIF image.");
    }
    const QString target = matrix::app_data::customAppIconFile();
    if (target.isEmpty())
        return tr("Application data storage is unavailable.");
    if (!QDir().mkpath(QFileInfo(target).absolutePath()))
        return tr("The icon could not be saved.");
    QSaveFile out(target);
    if (!out.open(QIODevice::WriteOnly))
        return tr("The icon could not be saved.");
    if (!normalized.image.save(&out, "PNG") || !out.commit())
        return tr("The icon could not be saved.");
    QFile::setPermissions(target,
                          QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    ++m_appIconRevision;
    m_settings->setCustomAppIconEnabled(true);
    applyAppIcon();
    Q_EMIT appIconChanged();
    qCInfo(lcApp) << "custom app icon set";
    return {};
}

bool AppController::windowGeometryIsReachable(const QRect &geometry)
{
    if (geometry.isEmpty())
        return false;
    const QRect grabBand(geometry.x(), geometry.y(), geometry.width(), 32);
    for (const QScreen *screen : QGuiApplication::screens()) {
        if (screen && screen->availableGeometry().intersects(grabBand))
            return true;
    }
    return false;
}

QRect AppController::fitWindowGeometry(const QRect &geometry)
{
    QList<QRect> areas;
    for (const QScreen *screen : QGuiApplication::screens()) {
        if (screen)
            areas.append(screen->availableGeometry());
    }
    return fitWindowGeometry(geometry, areas);
}

QRect AppController::fitWindowGeometry(const QRect &geometry,
                                       const QList<QRect> &screenAreas)
{
    if (geometry.isEmpty())
        return {};
    const QRect grabBand(geometry.x(), geometry.y(), geometry.width(), 32);
    QRect area;
    qint64 best = 0;
    for (const QRect &candidate : screenAreas) {
        const QRect overlap = candidate.intersected(grabBand);
        const qint64 size = qint64(overlap.width()) * overlap.height();
        if (!overlap.isEmpty() && size > best) {
            best = size;
            area = candidate;
        }
    }
    if (area.isEmpty())
        return geometry;
    constexpr int kMinWidth = 640;
    constexpr int kMinHeight = 420;
    const int width =
        std::max(std::min(geometry.width(), area.width()), kMinWidth);
    const int height =
        std::max(std::min(geometry.height(), area.height()), kMinHeight);
    const auto fit = [](int pos, int length, int start, int span) {
        if (length >= span)
            return start;
        return std::clamp(pos, start, start + span - length);
    };
    return QRect(fit(geometry.x(), width, area.x(), area.width()),
                 fit(geometry.y(), height, area.y(), area.height()),
                 width, height);
}

// Centres inside one screen's availableGeometry, taking origin and size from
// the same rect: under fractional scaling QScreen reports origins in native
// pixels and sizes in logical ones, and Screen.desktopAvailableWidth spans the
// whole virtual desktop. The result is checked against the real screens; an
// empty rect leaves placement to the window manager.
QRect AppController::centredWindowRect(int width, int height)
{
    if (width <= 0 || height <= 0)
        return {};
    const QScreen *screen = QGuiApplication::primaryScreen();
    if (!screen)
        return {};
    const QRect available = screen->availableGeometry();
    if (available.isEmpty())
        return {};
    const QRect candidate(available.x() + (available.width() - width) / 2,
                          available.y() + (available.height() - height) / 2,
                          width, height);
    return windowGeometryIsReachable(candidate) ? candidate : QRect{};
}

void AppController::noteWindowPlacement(const QString &how, int x, int y,
                                        int width, int height) const
{
    QStringList screens;
    for (const QScreen *screen : QGuiApplication::screens()) {
        if (!screen)
            continue;
        const QRect available = screen->availableGeometry();
        screens << QStringLiteral("%1[%2,%3 %4x%5]")
                       .arg(screen->name())
                       .arg(available.x()).arg(available.y())
                       .arg(available.width()).arg(available.height());
    }
    const QRect stored =
        m_settings ? m_settings->initialWindowGeometry() : QRect{};
    qCInfo(lcApp).nospace()
        << "window placement " << how
        << " applied=[" << x << "," << y << " " << width << "x" << height
        << "] stored=[" << stored.x() << "," << stored.y() << " "
        << stored.width() << "x" << stored.height()
        << "] restorable=" << !m_restorableWindowGeometry.isEmpty()
        << " screens=" << screens.join(QLatin1Char(' '));
}

void AppController::resetCustomAppIcon()
{
    const QString target = matrix::app_data::customAppIconFile();
    if (!target.isEmpty() && QFileInfo::exists(target))
        QFile::remove(target);
    if (m_settings)
        m_settings->setCustomAppIconEnabled(false);
    ++m_appIconRevision;
    applyAppIcon();
    Q_EMIT appIconChanged();
    qCInfo(lcApp) << "custom app icon reset to default";
}

void AppController::applyControlPalette(const QVariantMap &roles)
{
    QPalette pal = QGuiApplication::palette();
    const auto set = [&](QPalette::ColorRole role, const char *key) {
        const QVariant v = roles.value(QString::fromLatin1(key));
        if (v.isValid())
            pal.setColor(role, v.value<QColor>());
    };
    const auto setDisabled = [&](QPalette::ColorRole role, const char *key) {
        const QVariant v = roles.value(QString::fromLatin1(key));
        if (v.isValid())
            pal.setColor(QPalette::Disabled, role, v.value<QColor>());
    };
    set(QPalette::Window, "window");
    set(QPalette::WindowText, "windowText");
    set(QPalette::Base, "base");
    set(QPalette::AlternateBase, "alternateBase");
    set(QPalette::Text, "text");
    set(QPalette::Button, "button");
    set(QPalette::ButtonText, "buttonText");
    set(QPalette::Highlight, "highlight");
    set(QPalette::HighlightedText, "highlightedText");
    set(QPalette::PlaceholderText, "placeholderText");
    set(QPalette::ToolTipBase, "toolTipBase");
    set(QPalette::ToolTipText, "toolTipText");
    set(QPalette::Light, "light");
    set(QPalette::Midlight, "midlight");
    set(QPalette::Mid, "mid");
    set(QPalette::Dark, "dark");
    set(QPalette::BrightText, "brightText");
    set(QPalette::Link, "link");
    setDisabled(QPalette::Text, "disabledText");
    setDisabled(QPalette::ButtonText, "disabledButtonText");
    setDisabled(QPalette::WindowText, "disabledWindowText");
    QGuiApplication::setPalette(pal);
}

bool AppController::callAcceptOffered(const QString &roomId,
                                      bool rtcLane) const
{
    if (m_appLock && m_appLock->locked())
        return false;
    if (roomId.isEmpty())
        return false;
    if (!rtcLane) {
        return m_calls && m_calls->mediaBackendAvailable();
    }
    if (!m_rtc || !m_groupCall)
        return false;
    if (!m_rtc->joinBlockReason(roomId).isEmpty())
        return false;
    return !(m_groupCall->active() && m_groupCall->roomId() == roomId);
}

void AppController::handleLiveEvent(const QString &composedRoomId,
                                    const TimelineEvent &event)
{
    if (MatrixClient::isContextTimelineId(composedRoomId))
        return;
    // Map a thread copy to its real room rather than dropping it: the live
    // room timeline hides threaded events. The composite id never leaves
    // this scope.
    const bool fromThread = MatrixClient::isThreadTimelineId(composedRoomId);
    const QString roomId = fromThread
        ? MatrixClient::threadTimelineRoomId(composedRoomId)
        : composedRoomId;
    if (roomId.isEmpty())
        return;
    // A backlog copy is never delivered, so it must not shadow a live copy.
    if (!event.eventId.isEmpty()
        && (event.backlog ? m_notifiedEventIds.contains(event.eventId)
                          : !m_notifiedEventIds.insert(event.eventId)))
        return;
    if (m_presence && event.sender != m_client->currentUserId())
        m_presence->noteActivity(event.sender);
    if (event.sender == m_client->currentUserId())
        m_followUps->noteOwnMessage(roomId, event.replyToEventId,
            event.threadRootId.isEmpty() && fromThread
                ? MatrixClient::threadTimelineRootId(composedRoomId)
                : event.threadRootId);
    NotificationManager::Context context =
        notificationContextFor(roomId, event, fromThread);
    if (m_sessionPool)
        context.accountLabel =
            liveAccountLabel(m_settings->activeAccountUserId());
    if (m_automation && event.sender != m_client->currentUserId()
        && !context.senderIsIgnored && !event.undecryptable
        && !event.redacted
        && (event.type == TimelineEvent::TextMessage
            || event.type == TimelineEvent::Emote
            || event.type == TimelineEvent::Notice)) {
        const QString rootId = event.threadRootId.isEmpty() && fromThread
            ? MatrixClient::threadTimelineRootId(composedRoomId)
            : event.threadRootId;
        m_automation->observe(roomId, event.eventId, rootId, event.body);
    }
    const auto bare = [&event](const QString &name) {
        return name.isEmpty() || name == event.sender;
    };
    if (m_userProfiles && context.initialSyncComplete
        && context.notificationsEnabled
        && bare(event.senderDisplayName) && bare(context.senderMemberName)
        && !m_userProfiles->profile(event.sender).known
        && NotificationManager::decide(event, context).notify)
        m_userProfiles->request(event.sender);
    m_notifications->processEvent(event, context);
    if (!context.senderIsIgnored)
        m_activity->ingest(event, context.roomName);
}

NotificationManager::Context AppController::notificationContextFor(
    const QString &roomId, const TimelineEvent &event, bool fromThread) const
{
    lightning::notifications::NotificationContextInputs in;
    const QString uid = m_settings->activeAccountUserId();
    in.selfUserId = m_client->currentUserId();
    in.roomId = roomId;
    const RoomInfo info = m_client->roomInfo(roomId);
    in.roomInfoName = info.name;
    in.roomIsDirect = info.isDirect;
    const QVariantMap notifyRoomRow = m_roomList->findRoom(roomId);
    in.avatarMxc = notifyRoomRow.value(QStringLiteral("avatarUrl")).toString();
    in.avatarColorKey =
        notifyRoomRow.value(QStringLiteral("identityColorKey")).toString();
    in.themeId = int(m_settings->theme());
    in.roomMode = m_settings->roomNotificationModeFor(uid, roomId);
    in.localModeUnsynced =
        m_settings->roomNotificationModeDecidesLocallyFor(uid, roomId);
    in.previewMode = noticePreviewFor(roomId);
    in.notificationsEnabled = m_settings->notificationsEnabled();
    in.eventId = event.eventId;
    in.eventThreadRootId = event.threadRootId;
    in.fromThread = fromThread;
    in.currentRoomId = m_currentRoomId;
    in.roomsVisibleAtLatest =
        m_panes ? m_panes->visibleRoomsAtLatest() : QStringList{};
    in.activeRoomHydrating = m_activeRoomHydrating;
    in.threadPanelPresent = focusedPane()->thread() != nullptr;
    in.threadPanelRootId = focusedPane()->thread() ? focusedPane()->thread()->rootEventId() : QString();
    in.threadPanelAtLatest = focusedPane()->thread() && focusedPane()->thread()->viewerAtLatest();
    in.initialSyncComplete = m_client->initialSyncDone();
    in.soundMode = m_settings->notificationSound();
    in.senderIsIgnored = m_moderation && m_moderation->isIgnored(event.sender);
    in.senderMuted = m_settings->isSenderMutedFor(uid, event.sender);
    in.senderMemberName = m_client->displayNameFor(roomId, event.sender);
    in.senderProfileName =
        m_userProfiles ? m_userProfiles->profile(event.sender).displayName
                       : QString();
    return lightning::notifications::NotificationContextBuilder::build(in);
}

int AppController::noticePreviewFor(const QString &roomId) const
{
    if (!m_settings || (m_appLock && m_appLock->locked()))
        return notices::kPreviewPrivate;
    const RoomInfo info =
        (m_client && !roomId.isEmpty()) ? m_client->roomInfo(roomId)
                                        : RoomInfo{};
    const bool known = !info.id.isEmpty();
    return m_settings->effectiveNotificationPreview(
        known && info.encrypted, known && info.encryptionKnown);
}

bool AppController::masterMuteIsOn() const
{
    return m_pushRules && m_pushRules->masterMuteKnown()
        && m_pushRules->masterMute();
}

void AppController::registerMainWindow(QObject *window)
{
    auto *quick = qobject_cast<QQuickWindow *>(window);
    if (!quick || quick == m_mainWindow)
        return;
    if (m_mainWindow) {
        m_mainWindow->removeEventFilter(this);
        disconnect(m_mainWindow, nullptr, this, nullptr);
    }
    m_mainWindow = quick;
    if (m_panes)
        m_panes->setRenderWindow(quick);
    quick->installEventFilter(this);
    connect(quick, &QWindow::activeChanged, this,
            &AppController::refreshMainWindowState);
    connect(quick, &QWindow::visibilityChanged, this,
            [this](QWindow::Visibility) {
                refreshMainWindowState();
                refreshAnimationsSuspended();
            });
    refreshMainWindowState();
    refreshAnimationsSuspended();
}

QQuickWindow *AppController::mainWindow()
{
    if (!m_mainWindow) {
        const auto windows = QGuiApplication::topLevelWindows();
        for (QWindow *candidate : windows) {
            if (candidate->inherits("QQuickApplicationWindow")) {
                registerMainWindow(candidate);
                break;
            }
        }
    }
    return m_mainWindow.data();
}

bool AppController::focusBelongsToMainWindow(const QWindow *main,
                                             const QWindow *focus)
{
    // Not QWindow::isActive(): for a window with no parent that is
    // isAncestorOf(focusWindow, IncludeTransients), and Qt makes the main
    // window the TRANSIENT PARENT of a QML Window declared inside it (the
    // full-screen call window in CallStage.qml; only the picture-in-picture
    // window opts out with transientParent: null). So a focused full-screen
    // call counted as the user reading the room hidden behind it.
    //
    // Walk from the focus window towards its ancestors instead. Reaching the
    // main window means focus is on it or on something it opened: a Popup or
    // Menu with popupType Window (QQuickPopupWindow), a native dialog or
    // menu. Meeting any other Qt Quick window first means focus is in a
    // window of its own, transient child of the main window or not.
    for (const QWindow *w = focus; w; w = w->parent(QWindow::IncludeTransients)) {
        if (w == main)
            return true;
        if (qobject_cast<const QQuickWindow *>(w)
            && !w->inherits("QQuickPopupWindow"))
            return false;
    }
    return false;
}

void AppController::refreshMainWindowState()
{
    refreshAnimationsSuspended();
    if (!primaryPane()->readReceipts())
        return;
    QQuickWindow *window = mainWindow();
    bool active = false;
    bool hidden = false;
    if (window) {
        const QWindow::Visibility visibility = window->visibility();
        hidden = visibility == QWindow::Hidden || !window->isVisible();
        active = notices::mainWindowCountsAsActive(
            focusBelongsToMainWindow(window, QGuiApplication::focusWindow()),
            visibility == QWindow::Minimized, hidden);
        hidden = hidden || visibility == QWindow::Minimized;
    } else if (auto *guiApp =
                   qobject_cast<QGuiApplication *>(QCoreApplication::instance())) {
        active = guiApp->applicationState() == Qt::ApplicationActive;
    }
    if (m_resourcePolicy) {
        m_resourcePolicy->setWindowActive(active);
        m_resourcePolicy->setWindowHidden(hidden);
    }
    applyWindowActiveToPanes(active);
}

void AppController::applyWindowActiveToPanes(bool active)
{
    m_windowActive = active;
    if (!m_panes)
        return;
    for (ConversationPane *pane : m_panes->panes()) {
        if (pane && pane->readReceipts())
            pane->readReceipts()->setWindowActive(active);
    }
}

void AppController::alertMainWindow()
{
    QQuickWindow *window = mainWindow();
    if (!window
        || (focusBelongsToMainWindow(window, QGuiApplication::focusWindow())
            && window->visibility() != QWindow::Minimized))
        return;
    // Not on Wayland: Qt turns alert() into an xdg-activation request there,
    // so every message would raise and focus the window (GitHub #49).
    if (!notices::windowAlertAllowed(QGuiApplication::platformName()))
        return;
    window->alert(0);
}

void AppController::activateMainWindowForNotificationClick()
{
    if (!notices::clickNeedsAlertActivation(QGuiApplication::platformName(),
                                            m_notifications
                                                && m_notifications->lastClickHadActivationToken()))
        return;
    if (QQuickWindow *window = mainWindow())
        window->alert(0);
}

void AppController::noteRtcSessionForRing(const QString &roomId)
{
    if (!m_calls || !m_rtc || roomId.isEmpty())
        return;
    if (m_calls->state() != CallController::State::Ringing
        || !m_calls->rtcRing() || m_calls->activeRoomId() != roomId)
        return;
    qint64 ownElsewhereJoinedAtMs = 0;
    const QVariantList participants = m_rtc->participants(roomId, 0);
    for (const QVariant &entry : participants) {
        const QVariantMap p = entry.toMap();
        if (p.value(QStringLiteral("ownUser")).toBool()
            && !p.value(QStringLiteral("ownDevice")).toBool()) {
            ownElsewhereJoinedAtMs = std::max(
                ownElsewhereJoinedAtMs,
                std::max<qint64>(
                    1, p.value(QStringLiteral("joinedAtMs")).toLongLong()));
        }
    }
    // Never a 0 from a read that cannot know (failed, store-only, not read
    // yet): that would end a live ring as missed.
    m_calls->noteRtcSession(roomId, ownElsewhereJoinedAtMs,
                            m_rtc->authoritativeParticipantCount(roomId));
}

void AppController::routeNotificationOpen(const QString &roomId,
                                          const QString &eventId,
                                          const QString &threadRootId)
{
    if (m_appLock && m_appLock->locked()) {
        m_appLock->setPendingActivation(m_settings->activeAccountUserId(),
                                        roomId, eventId, threadRootId);
        Q_EMIT trayShowRequested();
        return;
    }
    // A notification click must open the room, not merely select it: only
    // openRoom() starts the live SDK timeline, and openRoom() skips that once
    // currentRoomId already matches.
    //
    // Reduce a thread composite id rather than refusing it: the Activity
    // Centre emits unreduced composites, which must never reach a protocol
    // call, and openRoomTimeline() closes the current timeline before it
    // discovers an unparsable id.
    const bool composite = MatrixClient::isThreadTimelineId(roomId);
    const QString target =
        composite ? MatrixClient::threadTimelineRoomId(roomId) : roomId;
    const QString root =
        (composite && threadRootId.isEmpty())
            ? MatrixClient::threadTimelineRootId(roomId)
            : threadRootId;
    if (!target.isEmpty() && m_client) {
        const RoomInfo info = m_client->roomInfo(target);
        if (info.id.isEmpty()
            || (info.membership != RoomInfo::Joined
                && info.membership != RoomInfo::Invited)) {
            qCInfo(lcApp) << "notification open refused: not a joined room"
                          << "known=" << !info.id.isEmpty();
            Q_EMIT notificationOpenRequested(QString(), QString(), QString());
            Q_EMIT errorReported(
                tr("You are no longer in that room, so it cannot be opened."));
            return;
        }
    }
    if (!target.isEmpty())
        openRoom(target);
    Q_EMIT notificationOpenRequested(target, eventId, root);
}

void AppController::openRoom(const QString &roomId)
{
    // An already-open backend view is not reopened below (that would restart
    // the SDK subscription); a pane restored before its view opened still gets one.
    setCurrentRoomId(roomId);
    if (m_currentScreen == SettingsScreen)
        setCurrentScreen(MainScreen);
#ifdef ENABLE_RUST_SDK_BACKEND
    ConversationPane *pane = focusedPane();
    if (m_backend == RustBackend && !roomId.isEmpty()
        && pane && pane->roomId() == roomId && pane->isVisible()
        && pane->threadRootId().isEmpty()
        && pane->availability() == ConversationPane::Available) {
        if (auto *rust = qobject_cast<RustSdkMatrixClient *>(m_client.get());
            rust && !rust->openRoomViews().contains(roomId)) {
            if (m_panes && m_panes->rowCount() > 1)
                rust->openRoomView(roomId);
            else
                rust->openRoomTimeline(roomId);
        }
    }
#endif
}

void AppController::openSpaceHome(const QString &spaceId)
{
    clearRestoreRoom();
    if (m_roomTabs && !m_currentRoomId.isEmpty())
        m_roomTabs->captureAnchor(m_currentRoomId);
    if (!m_currentRoomId.isEmpty()) {
#ifdef ENABLE_RUST_SDK_BACKEND
        if (auto *rust = qobject_cast<RustSdkMatrixClient *>(m_client.get()))
            rust->closeRoomTimeline();
#endif
        m_roomInfo->setRoomId(QString());
    }
    if (m_spaces)
        m_spaces->setActiveSpaceId(spaceId);
    if (!m_currentRoomId.isEmpty())
        setCurrentRoomId(QString());
}

void AppController::openSpace(const QString &spaceId)
{
    if (!m_spaces)
        return;
    if (m_spaces->activeSpaceId() == spaceId) {
        // The active tile pressed again keeps today's behaviour: an overview
        // for Home and real Spaces, nothing for the pseudo selections.
        if (spaceId.isEmpty() || SpaceManager::isRealSpaceId(spaceId))
            openSpaceHome(spaceId);
        return;
    }
    m_spaces->setActiveSpaceId(spaceId);
    const QString remembered =
        m_settings && m_client && !m_accountSwitching && !m_screenshotDemo
            ? m_settings->lastOpenedRoomInScope(m_client->currentUserId(),
                                                spaceId)
            : QString();
    if (!remembered.isEmpty()
        && (spaceId.isEmpty() || m_spaces->includesRoom(spaceId, remembered))) {
        const RoomInfo info = m_client->roomInfo(remembered);
        if (!info.id.isEmpty() && info.membership == RoomInfo::Joined) {
            openRoom(remembered);
            return;
        }
    }
    if (SpaceManager::isRealSpaceId(spaceId))
        openSpaceHome(spaceId);
}

void AppController::setSpaceMuted(const QString &spaceId, bool mute)
{
    if (!m_spaces || spaceId.isEmpty() || !spaceId.startsWith(QLatin1Char('!')))
        return;
    const QStringList rooms = m_spaces->roomsInSpace(spaceId);
    if (rooms.isEmpty())
        return;
    const int requested = mute ? 2 : 3;
    QSettings store;
    int restored = 0;
    for (const QString &roomId : rooms) {
        const int current = m_settings->roomNotificationMode(roomId);
        const int mode = mute ? requested
                              : spaceUnmuteMode(store, roomId, current,
                                                &restored);
        if (mute)
            recordSpaceMutePrior(store, roomId, current);
        const bool needsServerRule = mute
            && m_settings->roomNotificationModeDeviceOnly(roomId);
        if (mode < 0 || (current == mode && !needsServerRule))
            continue;
        setRoomNotificationMode(roomId, mode);
    }
    qCInfo(lcApp) << "space notification mode applied rooms=" << rooms.size()
                  << "muted=" << mute << "restored=" << restored;
}

// Muting a Space replaces each room's own push rules with one mute override
// (matrix-sdk deletes the room's other custom rules), so the mode the room
// held is recorded before and put back on unmute: a "Mentions & keywords"
// room used to come back as the account default. Kept under the account's
// own settings group, which sign-out and account removal drop whole; without
// a saved account nothing is recorded and unmute follows the default.
QString AppController::spaceMutePriorKey(const QString &roomId) const
{
    const QString uid = m_settings->activeAccountUserId();
    if (uid.isEmpty() || !m_settings->hasSavedAccount(uid))
        return {};
    const QString slug = matrix::app_data::safeUserSlug(uid);
    if (slug.isEmpty())
        return {};
    return QStringLiteral("accounts/") + slug
        + QStringLiteral("/notifications/space-mute-prior/") + roomId;
}

void AppController::recordSpaceMutePrior(QSettings &store,
                                         const QString &roomId,
                                         int current) const
{
    const QString key = spaceMutePriorKey(roomId);
    if (key.isEmpty())
        return;
    if (current == 2 && store.contains(key))
        return;
    int prior = current;
    if (!m_settings->hasStoredRoomNotificationMode(roomId))
        prior = m_notificationModeServerSeen.value(roomId, -1) == 0 ? 0 : 3;
    store.setValue(key, prior);
}

int AppController::spaceUnmuteMode(QSettings &store, const QString &roomId,
                                   int current, int *restored) const
{
    const QString key = spaceMutePriorKey(roomId);
    const QVariant prior = key.isEmpty() ? QVariant() : store.value(key);
    if (!key.isEmpty())
        store.remove(key);
    if (current != 2)
        return -1;
    bool ok = false;
    const int mode = prior.toInt(&ok);
    if (!prior.isValid() || !ok || mode < 0 || mode > 3)
        return 3;
    ++*restored;
    return mode;
}

bool AppController::spaceIsMuted(const QString &spaceId) const
{
    if (!m_spaces || spaceId.isEmpty())
        return false;
    const QStringList rooms = m_spaces->roomsInSpace(spaceId);
    if (rooms.isEmpty())
        return false;
    for (const QString &roomId : rooms) {
        if (m_settings->roomNotificationMode(roomId) != 2)
            return false;
    }
    return true;
}

void AppController::markSpaceRead(const QString &spaceId)
{
    if (!m_spaces || !m_roomList || spaceId.isEmpty()
        || !spaceId.startsWith(QLatin1Char('!'))) {
        return;
    }
    const QStringList rooms = m_spaces->roomsInSpace(spaceId);
    QStringList targets;
    if (m_client) {
        for (const QString &roomId : rooms) {
            if (notices::roomWantsMarkRead(m_client->roomInfo(roomId)))
                targets.append(roomId);
        }
    }
    for (const QString &roomId : targets)
        m_roomList->markRoomRead(roomId);
    qCInfo(lcApp) << "space marked read rooms=" << targets.size()
                  << "of" << rooms.size();
}

quint64 AppController::jumpToDate(qint64 timestampMs)
{
    if (!m_client || m_currentRoomId.isEmpty() || timestampMs <= 0)
        return 0;
    // Capture the room so a late answer cannot move a different room's
    // timeline; the op id is unique per request, not per room.
    const QString roomId = m_currentRoomId;
    const quint64 opId = m_dateJumpLookupForTest
        ? m_dateJumpLookupForTest(roomId, timestampMs)
        : m_client->eventAtTimestamp(roomId, timestampMs);
    if (opId == 0)
        return 0;
    // A retry is a new read; the old answer no longer moves this view.
    const QList<quint64> previous = m_pendingDateJumps.keys();
    for (quint64 old : previous) {
        if (m_dateJumpPending.supersedeRead(old))
            m_pendingDateJumps.remove(old);
    }
    matrix::pending::Timing timing;
    timing.mode = matrix::pending::Timing::Mode::Read;
    if (m_dateJumpPending.begin(
            opId, m_currentRoomOpenSerial, timing,
            matrix::operations::Context{QStringLiteral("date_jump"), roomId})
        != matrix::pending::Admission::Accepted) {
        return 0;
    }
    if (!m_dateJumpPending.accept(opId)) {
        m_dateJumpPending.refuse(opId);
        return 0;
    }
    m_pendingDateJumps.insert(opId, roomId);
    if (!m_dateJumpSweep.isActive())
        m_dateJumpSweep.start();
    return opId;
}

void AppController::sweepDateJumps()
{
    const QList<matrix::pending::Expired> expired = m_dateJumpPending.expire();
    for (const matrix::pending::Expired &entry : expired) {
        if (entry.context.kind != QLatin1String("date_jump"))
            continue;
        m_pendingDateJumps.remove(entry.opId);
        Q_EMIT jumpToDateFinished(entry.opId, false,
                                  QStringLiteral("timeout"));
    }
    if (m_dateJumpPending.pending() == 0)
        m_dateJumpSweep.stop();
}

void AppController::retireDateJumps()
{
    const QList<quint64> ops = m_pendingDateJumps.keys();
    m_pendingDateJumps.clear();
    m_dateJumpPending.retireLifecycle(m_currentRoomOpenSerial);
    m_dateJumpSweep.stop();
    for (quint64 op : ops)
        Q_EMIT jumpToDateFinished(op, false, QStringLiteral("stale"));
}

void AppController::setDateJumpLookupForTest(
    std::function<quint64(const QString &, qint64)> lookup)
{
    m_dateJumpLookupForTest = std::move(lookup);
}

void AppController::setDateJumpClockForTest(std::function<qint64()> clock)
{
    m_dateJumpPending.setClock(std::move(clock));
}

void AppController::expireDateJumpsForTest()
{
    sweepDateJumps();
}

int AppController::exportableMessageCount() const
{
    if (!primaryPane()->timeline())
        return 0;
    return roomexport::exportableCount(primaryPane()->timeline()->events());
}

namespace {
roomexport::Format exportFormatFor(const QString &format)
{
    if (format.compare(QLatin1String("json"), Qt::CaseInsensitive) == 0)
        return roomexport::Format::Json;
    if (format.compare(QLatin1String("html"), Qt::CaseInsensitive) == 0)
        return roomexport::Format::Html;
    return roomexport::Format::PlainText;
}
}

roomexport::Options AppController::exportOptions() const
{
    roomexport::Options options;
    options.roomId = m_currentRoomId;
    const RoomInfo info = m_client ? m_client->roomInfo(m_currentRoomId)
                                   : RoomInfo{};
    options.roomName = info.name;
    options.exportedBy = m_client ? m_client->currentUserId() : QString();
    // Unknown encryption fails closed: treated as encrypted, so text is
    // withheld unless the user explicitly asked for it.
    options.encrypted = !info.encryptionKnown || info.encrypted;
    options.use24HourClock =
        m_settings && m_settings->clockFormat() == 2;
    return options;
}

QString AppController::suggestedExportFileName(const QString &format) const
{
    return roomexport::suggestedFileName(exportOptions(),
                                         exportFormatFor(format));
}

QString AppController::startRoomExport(const QUrl &fileUrl,
                                       const QString &format,
                                       const QString &range, int count,
                                       const QString &fromDate,
                                       const QString &toDate,
                                       bool includeAttachments,
                                       int sizeLimitMb,
                                       bool includeEncryptedText)
{
    if (m_currentRoomId.isEmpty())
        return tr("No room is open.");
    if (!fileUrl.isValid() || !fileUrl.isLocalFile())
        return tr("Choose a file on this computer.");

    RoomExportController::Job job;
    job.roomId = m_currentRoomId;
    job.filePath = fileUrl.toLocalFile();
    job.format = exportFormatFor(format);
    job.options = exportOptions();
    job.options.allowEncryptedPlaintext = includeEncryptedText;

    if (job.format == roomexport::Format::Html && includeAttachments) {
        if (sizeLimitMb < 1 || sizeLimitMb > 2000)
            return tr("Enter a size limit from 1 to 2000 MB.");
        job.options.includeAttachments = true;
        job.options.attachmentBudgetBytes =
            qint64(sizeLimitMb) * 1024 * 1024;
    }

    if (range == QLatin1String("latest")) {
        if (count < 1 || count > 100000)
            return tr("Enter a number of messages from 1 to 100,000.");
        job.range = RoomExportController::Range::Latest;
        job.limit = count;
    } else if (range == QLatin1String("all")) {
        job.range = RoomExportController::Range::All;
    } else if (range == QLatin1String("dates")) {
        const QString from = fromDate.trimmed();
        const QString to = toDate.trimmed();
        const QDate fromDay =
            QDate::fromString(from, QStringLiteral("yyyy-MM-dd"));
        const QDate toDay = QDate::fromString(to, QStringLiteral("yyyy-MM-dd"));
        const bool fromOk = from.isEmpty() || fromDay.isValid();
        const bool toOk = to.isEmpty() || toDay.isValid();
        if ((from.isEmpty() && to.isEmpty()) || !fromOk || !toOk
            || (fromDay.isValid() && toDay.isValid() && fromDay > toDay)) {
            return tr("Use real dates in YYYY-MM-DD format, with From not "
                      "after To.");
        }
        job.range = RoomExportController::Range::Between;
        job.fromMs = fromDay.isValid()
            ? fromDay.startOfDay().toMSecsSinceEpoch() : 0;
        job.toMs = toDay.isValid()
            ? toDay.endOfDay().toMSecsSinceEpoch() : 0;
        job.fromText = from;
        job.toText = to;
    } else {
        if (!primaryPane()->timeline())
            return tr("No room is open.");
        job.range = RoomExportController::Range::Loaded;
        job.loadedEvents = primaryPane()->timeline()->events();
    }
    return m_roomExport->start(job);
}

QString AppController::startArchiveExport(const QUrl &fileUrl,
                                          const QString &passphrase,
                                          bool includeMedia,
                                          int mediaBudgetMb,
                                          bool overwriteConsent,
                                          bool allRooms,
                                          const QVariantList &selectedRoomIds,
                                          int rangeMode,
                                          int limit)
{
    if (!m_archiveExport || !m_client)
        return tr("This account cannot write an offline archive yet.");
    if (!fileUrl.isValid() || !fileUrl.isLocalFile())
        return tr("Choose a file on this computer.");
    if (passphrase.isEmpty())
        return tr("Choose an archive passphrase.");
    if (includeMedia && (mediaBudgetMb < 1 || mediaBudgetMb > 2048))
        return tr("Enter a media budget from 1 to 2048 MB.");

    ArchiveExportController::ExportRequest request;
    request.accountId = m_accounts ? m_accounts->activeUserId() : QString();
    request.includeMedia = includeMedia;
    request.mediaBudgetBytes = qint64(mediaBudgetMb) * 1024 * 1024;
    request.targetPath = fileUrl.toLocalFile();
    request.overwriteConsent = overwriteConsent;
    request.passphrase = passphrase;
    request.rangeMode = rangeMode;
    request.limit = limit;
    if (rangeMode == 0 && (limit < 1 || limit > 100000))
        return tr("Enter a number of messages from 1 to 100,000.");

    QList<QPair<QString, QString>> scope;
    if (!archivebackup::selectArchiveRooms(m_client->rooms(), allRooms,
                                           selectedRoomIds, &scope))
        return tr("One of the selected rooms is no longer available.");
    for (const auto &entry : scope)
        request.rooms.append({ entry.first, entry.second });
    if (request.rooms.isEmpty())
        return tr("Choose at least one room to include.");

    QString snapshotError;
    if (!backup::snapshotTarget(request.targetPath, &request.expectedTarget,
                                &snapshotError))
        return tr("Could not check that file. Nothing was saved.");
    request.expectedTargetSet = true;
    return m_archiveExport->startExport(request);
}

void AppController::openLobby()
{
    const QString active = m_spaces ? m_spaces->activeSpaceId() : QString();
    openSpaceHome(active.startsWith(QLatin1Char('!')) ? active : QString());
}

bool AppController::navigateBack()
{
    if (m_currentScreen != MainScreen)
        return false;
    if (!m_currentRoomId.isEmpty())
        return false;
    if (m_spaces && !m_spaces->activeSpaceId().isEmpty()) {
        openSpaceHome(QString());
        return true;
    }
    return false;
}

bool AppController::roomHistoryNavigationAllowed() const
{
    return m_currentScreen == MainScreen && !m_accountSwitching && m_client
           && m_client->isLoggedIn() && !(m_auth && m_auth->logoutPending());
}

bool AppController::stepRoomHistory(bool forward)
{
    if (!roomHistoryNavigationAllowed())
        return false;
    const auto openable = [this](const QString &roomId) {
        const RoomInfo info = m_client->roomInfo(roomId);
        return !info.id.isEmpty() && info.membership != RoomInfo::Left;
    };
    const auto place = forward ? m_roomHistory.forwardPlace(openable)
                               : m_roomHistory.backPlace(openable);
    if (place.roomId.isEmpty())
        return false;
    if (m_spaces && !m_spaces->activeSpaceId().isEmpty()
        && !m_spaces->includesRoom(m_spaces->activeSpaceId(), place.roomId))
        m_spaces->setActiveSpaceId(QString());
    const QScopedValueRollback moving(m_roomHistoryNavigating, true);
    if (primaryPane()->thread()->active())
        primaryPane()->thread()->close();
    openRoom(place.roomId);
    if (place.kind == lightning::RoomHistory::Place::Thread)
        showThread(place.roomId, place.rootEventId);
    else if (place.kind == lightning::RoomHistory::Place::SearchResult)
        pagination()->jumpToEvent(place.eventId);
    return true;
}

void AppController::recordSearchResult(const QString &roomId,
                                       const QString &eventId)
{
    if (!m_roomHistoryNavigating && roomId == m_currentRoomId
        && !roomId.isEmpty() && !eventId.isEmpty())
        m_roomHistory.visitSearchResult(roomId, eventId);
}

bool AppController::navigateRoomBack()
{
    return stepRoomHistory(false);
}

bool AppController::navigateRoomForward()
{
    return stepRoomHistory(true);
}

bool AppController::switchToAdjacentAccount(bool backward)
{
    if (!m_settings || !m_accounts || (m_auth && m_auth->logoutPending()))
        return false;
    const QString current = m_queuedSwitchTarget.isEmpty()
        ? m_settings->activeAccountUserId() : m_queuedSwitchTarget;
    QStringList ids;
    for (const QString &id : m_settings->savedAccountUserIds()) {
        if (id == current || !m_accounts->needsSignIn(id))
            ids.append(id);
    }
    if (ids.size() < 2)
        return false;
    const qsizetype n = ids.size();
    const qsizetype here = ids.indexOf(current);
    const qsizetype next = here < 0 ? (backward ? n - 1 : 0)
                                    : (here + (backward ? n - 1 : 1)) % n;
    switchToAccount(ids.at(next));
    return true;
}

bool AppController::openAdjacentRoom(bool backward, bool unreadOnly)
{
    if (!roomHistoryNavigationAllowed() || !m_settings)
        return false;
    const QAbstractItemModel *model = m_settings->roomNavigationLayout() == 1
        ? static_cast<const QAbstractItemModel *>(m_spaceChannels.get())
        : m_roomList.get();
    if (!model)
        return false;
    const QHash<int, QByteArray> names = model->roleNames();
    const auto role = [&names](const char *name) { return names.key(name, -1); };
    const int idRole = role("roomId");
    const int membershipRole = role("membership");
    const int kindRole = role("kind");
    const int inviteRole = role("isInvite");
    const int spaceRole = role("isSpace");
    const int unreadRole = role("hasUnread");
    QStringList rooms;
    QList<int> rows;
    for (int row = 0; row < model->rowCount(); ++row) {
        const QModelIndex at = model->index(row, 0);
        const auto is = [&at](int r, const QVariant &want) {
            return r < 0 || at.data(r) == want;
        };
        if (!is(membershipRole, QStringLiteral("joined"))
            || !is(kindRole, QStringLiteral("room")) || !is(inviteRole, false)
            || !is(spaceRole, false))
            continue;
        const QString id = at.data(idRole).toString();
        if (unreadOnly && id != m_currentRoomId && !at.data(unreadRole).toBool())
            continue;
        if (!id.isEmpty()) {
            rooms.append(id);
            rows.append(row);
        }
    }
    if (rooms.isEmpty())
        return false;
    const qsizetype here = rooms.indexOf(m_currentRoomId);
    const qsizetype n = rooms.size();
    const qsizetype next = here < 0 ? (backward ? n - 1 : 0)
                                    : (here + (backward ? n - 1 : 1)) % n;
    if (rooms.at(next) == m_currentRoomId)
        return false;
    openRoom(rooms.at(next));
    Q_EMIT roomCycled(rows.at(next));
    return true;
}

bool AppController::navigateRoomHistoryFromKeyboard(QQuickItem *within,
                                                    bool forward)
{
    if (!roomHistoryNavigationAllowed() || hasOpenPopup(within))
        return false;
    return stepRoomHistory(forward);
}

bool AppController::hasOpenPopup(QQuickItem *within) const
{
    return lightning::MouseNavigationFilter::windowHasOpenPopup(
        within ? within->window() : nullptr);
}

void AppController::installSettingsNavigation(QQuickItem *within)
{
    m_settingsNavigation = within;
    if (QCoreApplication::instance())
        QCoreApplication::instance()->installEventFilter(this);
}

void AppController::installMouseNavigation(QQuickItem *within)
{
    if (!within)
        return;
    QQuickWindow *window = within->window();
    if (!window) {
        QPointer<QQuickItem> item(within);
        auto pending = std::make_shared<QMetaObject::Connection>();
        *pending = connect(within, &QQuickItem::windowChanged, this,
                           [this, item, pending](QQuickWindow *w) {
            if (!w || !item)
                return;
            disconnect(*pending);
            installMouseNavigation(item);
        });
        return;
    }
    if (m_mouseNavigation && m_mouseNavigation->window() == window)
        return;
    delete m_mouseNavigation;
    m_mouseNavigation = new lightning::MouseNavigationFilter(
        window,
        [this] { return roomHistoryNavigationAllowed(); },
        [this](lightning::MouseNavigationFilter::Direction direction) {
            return stepRoomHistory(
                direction == lightning::MouseNavigationFilter::Direction::Forward);
        },
        this);
}

bool AppController::dismissPopupForEscape(QQuickItem *within)
{
    QQuickWindow *window = within ? within->window() : nullptr;
    if (!window || !window->contentItem())
        return false;
    QQuickItem *overlay = nullptr;
    const auto top = window->contentItem()->childItems();
    for (QQuickItem *child : top) {
        if (child->inherits("QQuickOverlay")) {
            overlay = child;
            break;
        }
    }
    if (!overlay)
        return false;
    QList<QQuickItem *> stack = overlay->childItems();
    std::reverse(stack.begin(), stack.end());
    std::stable_sort(stack.begin(), stack.end(),
                     [](const QQuickItem *a, const QQuickItem *b) {
                         return a->z() > b->z();
                     });
    constexpr int kCloseOnEscape = 0x10;
    for (QQuickItem *item : std::as_const(stack)) {
        QObject *popup = item->parent();
        if (!item->isVisible() || !popup || !popup->inherits("QQuickPopup")
            || popup->inherits("QQuickToolTip")
            || !popup->property("visible").toBool())
            continue;
        const bool escapable =
            (popup->property("closePolicy").toInt() & kCloseOnEscape) != 0;
        if (escapable) {
            if (popup->inherits("QQuickDialog"))
                QMetaObject::invokeMethod(popup, "reject");
            else
                QMetaObject::invokeMethod(popup, "close");
            return true;
        }
        if (popup->property("modal").toBool())
            return true;
    }
    return false;
}

void AppController::requestComposerFocus(const QString &roomId)
{
    if (roomId.isEmpty() || roomId != m_currentRoomId)
        return;
    Q_EMIT composerFocusRequested(roomId);
}

void AppController::consumeStartupComposerFocus(const QString &roomId)
{
    if (m_startupComposerFocusRoom == roomId)
        m_startupComposerFocusRoom.clear();
}

void AppController::redriveStartupComposerFocus()
{
    if (m_startupComposerFocusRoom.isEmpty()
            || m_currentScreen != MainScreen
            || m_currentRoomId != m_startupComposerFocusRoom)
        return;
    Q_EMIT startupComposerFocusRequested(m_startupComposerFocusRoom);
}

void AppController::scheduleStartupComposerFocus()
{
    if (m_startupComposerFocusRoom.isEmpty())
        return;
    QTimer::singleShot(0, this, [this] { redriveStartupComposerFocus(); });
}

bool AppController::trimHistoryAndJumpToLive()
{
#ifdef ENABLE_RUST_SDK_BACKEND
    if (!historyTrimAllowed(
            m_backend == RustBackend, m_client && !m_currentRoomId.isEmpty(),
            primaryPane()->pagination() && primaryPane()->pagination()->busy(),
            primaryPane()->thread() && (primaryPane()->thread()->active() || primaryPane()->thread()->listOpen()),
            primaryPane()->timeline() ? primaryPane()->timeline()->rowCount() : 0,
            historyTrimRowThreshold())) {
        return false;
    }
    auto *rust = qobject_cast<RustSdkMatrixClient *>(m_client.get());
    if (!rust)
        return false;
    qCInfo(lcApp) << "jump-to-live history trim rows="
                  << primaryPane()->timeline()->rowCount();
    return rust->reloadRoomTimelineAtLive(m_currentRoomId);
#else
    return false;
#endif
}

static QObject *firstOpenPopup()
{
    for (QWindow *w : QGuiApplication::topLevelWindows()) {
        auto *window = qobject_cast<QQuickWindow *>(w);
        if (!window || !window->contentItem())
            continue;
        for (QQuickItem *top : window->contentItem()->childItems()) {
            if (!top->inherits("QQuickOverlay"))
                continue;
            for (QQuickItem *item : top->childItems()) {
                QObject *popup = item->parent();
                if (item->isVisible() && popup && popup->inherits("QQuickPopup")
                    && !popup->inherits("QQuickToolTip"))
                    return popup;
            }
        }
    }
    return nullptr;
}

static bool anyPopupOpen()
{
    return firstOpenPopup() != nullptr;
}

void AppController::armIdleLiveTrim()
{
    if (!m_idleLiveTrimTimer.isActive() && primaryPane()->timeline()
        && primaryPane()->timeline()->rowCount() > historyTrimRowThreshold()) {
        m_idleLiveTrimTimer.start(int(kIdleLiveTrimQuietMs));
        if (qEnvironmentVariableIsSet("LIGHTNING_SCROLL_TRACE"))
            qCInfo(lcApp) << "idle live-edge trim armed rows=" << primaryPane()->timeline()->rowCount();
    }
}

void AppController::onIdleLiveTrimTimeout()
{
    if (!m_inputIdleMs || !primaryPane()->readReceipts())
        return;
    const qint64 idle = m_inputIdleMs();
    const bool following = primaryPane()->readReceipts()->nearBottom();
    const bool blocked = m_idleTrimBlocked || anyPopupOpen();
    static const bool trace = qEnvironmentVariableIsSet("LIGHTNING_SCROLL_TRACE");
    if (trace) {
        QObject *popup = firstOpenPopup();
        qCInfo(lcApp) << "idle live-edge trim check following=" << following
                      << "idleMs=" << idle << "windowActive=" << m_timelineWindowActive
                      << "paneBlocked=" << m_idleTrimBlocked << "popup="
                      << (popup ? popup->metaObject()->className() : "-")
                      << (popup ? popup->objectName() : QString())
                      << "switching=" << m_accountSwitching
                      << "rows=" << (primaryPane()->timeline() ? primaryPane()->timeline()->rowCount() : -1)
                      << "paginationBusy=" << (primaryPane()->pagination() && primaryPane()->pagination()->busy())
                      << "threadOpen=" << (primaryPane()->thread() && (primaryPane()->thread()->active() || primaryPane()->thread()->listOpen()));
    }
    if (!idleLiveTrimDue(following, idle, m_timelineWindowActive, blocked,
                         m_accountSwitching)) {
        // Only a short quiet period is worth waiting out; anything else waits
        // for the next row to re-arm the timer.
        if (idleLiveTrimDue(following, kIdleLiveTrimQuietMs,
                            m_timelineWindowActive, blocked,
                            m_accountSwitching))
            m_idleLiveTrimTimer.start(int(kIdleLiveTrimQuietMs - idle));
        return;
    }
    if (trimHistoryAndJumpToLive()) {
        qCInfo(lcApp) << "idle live-edge trim idleMs=" << idle;
        if (primaryPane()->pagination())
            primaryPane()->pagination()->saveFollowingLatest(m_currentRoomId);
        Q_EMIT idleLiveHistoryTrimmed();
    } else if (trace) {
        qCInfo(lcApp) << "idle live-edge trim refused by historyTrimAllowed";
    }
}

void AppController::retryDecryptionInCurrentRoom()
{
#ifdef ENABLE_RUST_SDK_BACKEND
    if (m_backend != RustBackend || !m_client || m_currentRoomId.isEmpty())
        return;
    if (auto *rust = qobject_cast<RustSdkMatrixClient *>(m_client.get()))
        rust->retryDecryption(m_currentRoomId);
#endif
}

void AppController::reloadCurrentRoomTimeline(int limit)
{
#ifdef ENABLE_RUST_SDK_BACKEND
    if (m_backend != RustBackend || !m_client || m_currentRoomId.isEmpty())
        return;
    Q_UNUSED(limit);
    if (auto *rust = qobject_cast<RustSdkMatrixClient *>(m_client.get()))
        rust->openRoomTimeline(m_currentRoomId);
#else
    Q_UNUSED(limit);
#endif
}

quint64 AppController::copyImageToClipboard(const QString &mediaKey)
{
    if (mediaKey.isEmpty() || !m_mediaBridge)
        return 0;
    const quint64 requestId = ++m_nextCopyRequestId;
    m_pendingCopyRequests.insert(mediaKey, requestId);
    m_mediaBridge->fetchFullForStar(mediaKey);
    return requestId;
}

void AppController::copyImageBytesToClipboard(const QList<quint64> &requestIds,
                                              bool ok,
                                              const QByteArray &bytes,
                                              const QString &category)
{
    const auto report = [this, &requestIds](bool succeeded,
                                            const QString &message) {
        for (quint64 requestId : requestIds)
            Q_EMIT copyImageFinished(succeeded, message, requestId);
    };
    if (!ok || bytes.isEmpty()) {
        report(false, tr("Couldn't load the image (%1).").arg(category));
        return;
    }
    // Identify by magic bytes, never a claimed MIME, so SVG never reaches the
    // clipboard.
    const QString identified = lightning::imagefmt::sniffRasterMime(bytes);
    if (identified.isEmpty()) {
        report(false, tr("This isn't a copyable image."));
        return;
    }
    QByteArray decodeBytes = bytes;
    QBuffer decodeBuffer(&decodeBytes);
    decodeBuffer.open(QIODevice::ReadOnly);
    QImageReader reader(&decodeBuffer);
    reader.setAutoTransform(true);
    // Qt's Wayland clipboard serves every image/* flavour from the decoded image when there is
    // one, so a photo too large to decode in full goes out as its original bytes alone.
    const bool decodeInFull =
        imagemeta::decodeSizeWithinBudget(reader, QSize(), qint64(64) << 20)
        == reader.size();
    const QImage image = decodeInFull ? reader.read() : QImage();
    if (decodeInFull && image.isNull()) {
        report(false, tr("Couldn't decode the image."));
        return;
    }
    auto *guiApp =
        qobject_cast<QGuiApplication *>(QCoreApplication::instance());
    if (!guiApp) {
        report(false, tr("Clipboard unavailable."));
        return;
    }
    auto *mime = new QMimeData;
    if (!image.isNull())
        mime->setImageData(image);
    mime->setData(identified, bytes);
    guiApp->clipboard()->setMimeData(mime);
    noteClipboardCopy();
    report(true, QString());
}

void AppController::starChatGif(const QString &mediaKey)
{
    if (mediaKey.isEmpty())
        return;
    m_pendingStarKeys.insert(mediaKey);
    m_mediaBridge->fetchFullForStar(mediaKey);
}

bool AppController::isChatGifStarred(const QString &mediaKey) const
{
    if (mediaKey.isEmpty())
        return false;
    if (m_gif->starredStore()->isStarredThisSession(mediaKey))
        return true;
    if (!m_gif->starredStore()->isOpen() || m_gif->starredStore()->count() == 0)
        return false;
    const QString hash = m_mediaBridge->cachedFullContentHash(mediaKey);
    if (hash.isEmpty())
        return false;
    return m_gif->starredStore()->hasHash(hash);
}

void AppController::unstarChatGif(const QString &mediaKey)
{
    if (mediaKey.isEmpty())
        return;
    if (m_gif->starredStore()->isStarredThisSession(mediaKey)) {
        m_gif->starredStore()->unstarByMediaKey(mediaKey);
        return;
    }
    if (!m_gif->starredStore()->isOpen() || m_gif->starredStore()->count() == 0)
        return;
    const QString hash = m_mediaBridge->cachedFullContentHash(mediaKey);
    if (!hash.isEmpty())
        m_gif->starredStore()->unstar(hash);
}

void AppController::acceptVerification()
{
#ifdef ENABLE_RUST_SDK_BACKEND
    if (m_backend != RustBackend || !m_client || m_verificationFlowId.isEmpty())
        return;
    if (auto *rust = qobject_cast<RustSdkMatrixClient *>(m_client.get()))
        rust->acceptVerification(m_verificationFlowId);
#endif
}

void AppController::confirmVerification()
{
#ifdef ENABLE_RUST_SDK_BACKEND
    if (m_backend != RustBackend || !m_client || m_verificationFlowId.isEmpty())
        return;
    if (m_verificationState != QLatin1String("sas_ready"))
        return;
    m_verificationState = QStringLiteral("confirming");
    Q_EMIT verificationStateChanged();
    if (auto *rust = qobject_cast<RustSdkMatrixClient *>(m_client.get()))
        rust->confirmVerification(m_verificationFlowId);
#endif
}

void AppController::mismatchVerification()
{
#ifdef ENABLE_RUST_SDK_BACKEND
    if (m_backend != RustBackend || !m_client || m_verificationFlowId.isEmpty())
        return;
    if (auto *rust = qobject_cast<RustSdkMatrixClient *>(m_client.get()))
        rust->mismatchVerification(m_verificationFlowId);
#endif
}

#ifdef LIGHTNING_ENABLE_SCREENSHOT_DEMO
namespace {
const QString kDemoVerificationFlowId = QStringLiteral("demo-verification");
}

void AppController::stageDemoVerification(const QString &otherDevice,
                                          const QVariantList &emojis)
{
    if (!m_screenshotDemoActive)
        return;
    if (emojis.isEmpty()) {
        if (m_verificationFlowId != kDemoVerificationFlowId)
            return;
        m_verificationFlowId.clear();
        m_verificationState.clear();
        m_verificationEmojis.clear();
        m_verificationAccountId.clear();
        m_verificationDirection.clear();
        m_verificationStartAttempt = 0;
        m_verificationFailureCategory.clear();
        Q_EMIT verificationStateChanged();
        return;
    }
    m_verificationFlowId = kDemoVerificationFlowId;
    m_verificationOtherUser = m_client ? m_client->currentUserId() : QString();
    m_verificationOtherDevice = otherDevice;
    m_verificationIsSelf = true;
    m_verificationDirection = QStringLiteral("outgoing");
    m_verificationStartAttempt = 0;
    m_verificationEmojis = emojis;
    m_verificationDecimals.clear();
    m_verificationState = QStringLiteral("sas_ready");
    Q_EMIT verificationStateChanged();
}
#endif

void AppController::cancelVerification()
{
#ifdef LIGHTNING_ENABLE_SCREENSHOT_DEMO
    if (m_verificationFlowId == kDemoVerificationFlowId) {
        stageDemoVerification(QString(), {});
        return;
    }
#endif
#ifdef ENABLE_RUST_SDK_BACKEND
    if (m_backend != RustBackend || !m_client)
        return;
    const bool terminal = m_verificationState == QLatin1String("done")
        || m_verificationState == QLatin1String("cancelled")
        || m_verificationState.startsWith(QLatin1String("failed"));
    if (!terminal && !m_verificationState.isEmpty()
        && !m_verificationFlowId.isEmpty()) {
        const QString flowId = m_verificationFlowId;
        if (auto *rust = qobject_cast<RustSdkMatrixClient *>(m_client.get()))
            rust->cancelVerification(flowId);
        // The SDK may answer synchronously; keep its terminal state.
        if (m_verificationFlowId != flowId
            || m_verificationState == QLatin1String("done")
            || m_verificationState == QLatin1String("cancelled")
            || m_verificationState.startsWith(QLatin1String("failed")))
            return;
        m_verificationCancelReason = QStringLiteral("cancelled_local");
        m_verificationFailureCategory.clear();
        m_verificationStartAttempt = 0;
        m_verificationState = QStringLiteral("cancelled");
        clearVerificationQr();
        Q_EMIT verificationStateChanged();
        return;
    }
    if (!m_verificationFlowId.isEmpty() || m_verificationStartAttempt != 0) {
        if (auto *rust = qobject_cast<RustSdkMatrixClient *>(m_client.get()))
            rust->cancelVerification(m_verificationFlowId);
    } else if (m_verificationState.isEmpty()) {
        return;
    } else if (m_verificationState == QLatin1String("starting")
               && hasCurrentUserVerificationStart()
               && m_pendingUserVerificationStart->opId == m_verificationOpId) {
        m_pendingUserVerificationStart->cancelled = true;
    }
    m_verificationFlowId.clear();
    m_verificationState.clear();
    m_verificationAccountId.clear();
    m_verificationDirection.clear();
    m_verificationStartAttempt = 0;
    m_verificationTargetUserId.clear();
    m_verificationTargetDisplayName.clear();
    m_verificationOpId = 0;
    m_verificationCancelReason.clear();
    m_verificationFailureCategory.clear();
    m_verificationEmojis.clear();
    m_verificationDecimals.clear();
    clearVerificationQr();
    Q_EMIT verificationStateChanged();
#endif
}

void AppController::confirmQrVerification()
{
#ifdef ENABLE_RUST_SDK_BACKEND
    if (m_backend != RustBackend || !m_client || m_verificationFlowId.isEmpty())
        return;
    if (!m_verificationQrScanned || m_verificationQrConfirming)
        return;
    m_verificationQrConfirming = true;
    Q_EMIT verificationStateChanged();
    if (auto *rust = qobject_cast<RustSdkMatrixClient *>(m_client.get()))
        rust->confirmQrVerification(m_verificationFlowId);
#endif
}

void AppController::clearVerificationQr()
{
    m_qrCodeStore.clear();
    m_verificationQrToken.clear();
    m_verificationQrScanned = false;
    m_verificationQrConfirming = false;
}

void AppController::startOwnVerification()
{
#ifdef ENABLE_RUST_SDK_BACKEND
    if (m_backend != RustBackend || !m_client) {
        Q_EMIT errorReported(tr(
            "Verification is only available on the Rust backend."));
        return;
    }
    if (hasCurrentUserVerificationStart()
        || (verificationActive()
            && m_verificationState != QLatin1String("done")
            && m_verificationState != QLatin1String("cancelled")
            && !m_verificationState.startsWith(QLatin1String("failed")))) {
        Q_EMIT errorReported(tr("A verification is already in progress."));
        return;
    }
    m_verificationFlowId.clear();
    m_verificationTargetUserId.clear();
    m_verificationTargetDisplayName.clear();
    m_verificationOpId = 0;
    m_verificationAccountId = m_client->currentUserId();
    m_verificationDirection = QStringLiteral("outgoing");
    const quint64 attempt = ++m_verificationStartSerial;
    m_verificationStartAttempt = attempt;
    m_verificationCancelReason.clear();
    m_verificationFailureCategory.clear();
    m_verificationEmojis.clear();
    m_verificationDecimals.clear();
    clearVerificationQr();
    m_verificationState = QStringLiteral("starting");
    Q_EMIT verificationStateChanged();
    if (m_verificationStartAttempt != attempt)
        return;
    if (auto *rust = qobject_cast<RustSdkMatrixClient *>(m_client.get()))
        rust->startOwnVerification(attempt);
#endif
}

void AppController::beginUserVerification(const QString &userId,
                                          const QString &displayName)
{
#ifdef ENABLE_RUST_SDK_BACKEND
    if (m_backend != RustBackend || !m_client) {
        Q_EMIT errorReported(tr(
            "Verification is only available on the Rust backend."));
        return;
    }
    if (hasCurrentUserVerificationStart()
        || ((!m_verificationFlowId.isEmpty()
             || m_verificationState == QLatin1String("starting"))
            && m_verificationState != QLatin1String("done")
            && m_verificationState != QLatin1String("cancelled")
            && !m_verificationState.startsWith(QLatin1String("failed")))) {
        Q_EMIT errorReported(tr("A verification is already in progress."));
        return;
    }
    const QString target = userId.trimmed();
    if (target.isEmpty() || target == m_client->currentUserId()) {
        Q_EMIT errorReported(tr("Choose another person to verify."));
        return;
    }
    m_verificationFlowId.clear();
    m_verificationTargetUserId = target;
    m_verificationTargetDisplayName =
        matrix::presentable_name::sanitized(displayName);
    m_verificationOtherUser = target;
    m_verificationOtherDevice.clear();
    m_verificationIsSelf = false;
    m_verificationAccountId = m_client->currentUserId();
    m_verificationDirection = QStringLiteral("outgoing");
    m_verificationRole = QStringLiteral("other_user");
    m_verificationOpId = newVerificationOperationId();
    m_verificationState = QStringLiteral("confirm_target");
    m_verificationCancelReason.clear();
    m_verificationFailureCategory.clear();
    m_verificationEmojis.clear();
    m_verificationDecimals.clear();
    clearVerificationQr();
    Q_EMIT verificationStateChanged();
#else
    Q_UNUSED(userId);
    Q_UNUSED(displayName);
    Q_EMIT errorReported(tr(
        "Verification is only available on the Rust backend."));
#endif
}

void AppController::startUserVerification()
{
#ifdef ENABLE_RUST_SDK_BACKEND
    if (m_backend != RustBackend || !m_client)
        return;
    if (m_verificationState != QLatin1String("confirm_target")
        || hasCurrentUserVerificationStart())
        return;
    if (m_verificationTargetUserId.isEmpty() || m_verificationOpId == 0)
        return;
    if (m_client->currentUserId() != m_verificationAccountId) {
        m_verificationFlowId.clear();
        m_verificationState = QStringLiteral("failed");
        m_verificationFailureCategory = QStringLiteral("unknown");
        m_verificationOpId = 0;
        Q_EMIT verificationStateChanged();
        return;
    }
    auto *rust = qobject_cast<RustSdkMatrixClient *>(m_client.get());
    if (!rust)
        return;
    const QString target = m_verificationTargetUserId;
    const quint64 opId = m_verificationOpId;
    // Rust can supersede an unsettled start; keep one owner even if the UI closes.
    m_pendingUserVerificationStart = PendingUserVerificationStart{
        rust, m_verificationAccountId, target,
        rust->verificationSessionGeneration(), rust->verificationLifecycle(), opId};
    m_verificationState = QStringLiteral("starting");
    Q_EMIT verificationStateChanged();
    if (!hasCurrentUserVerificationStart()
        || m_pendingUserVerificationStart->opId != opId)
        return;
    if (m_pendingUserVerificationStart->cancelled
        || m_verificationState != QLatin1String("starting")) {
        m_pendingUserVerificationStart.reset();
        return;
    }
    m_pendingUserVerificationStart->lifecycle = rust->verificationLifecycle();
    rust->startUserVerification(target, opId);
#endif
}

bool AppController::openSendPolicyRecovery(const QString &accountUserId,
                                           const QString &category,
                                           const QStringList &userIds)
{
    const QString active = m_accounts ? m_accounts->activeUserId() : QString{};
    if (accountUserId.isEmpty() || accountUserId != active)
        return false;
    if (category == QLatin1String("cross_signing_missing")
        || category == QLatin1String("own_session_unverified")
        || category == QLatin1String("cross_verification_required")) {
        startOwnVerification();
        return true;
    }
    return (category == QLatin1String("verified_identity_changed")
            || category == QLatin1String("verified_user_unsigned_device"))
        && !userIds.isEmpty();
}

void AppController::refreshSessionTrustState()
{
#ifdef ENABLE_RUST_SDK_BACKEND
    if (m_backend != RustBackend || !m_client) return;
    if (auto *rust = qobject_cast<RustSdkMatrixClient *>(m_client.get())) {
        rust->refreshOwnDeviceStatus();
        requestOwnDeviceKeyCheck();
        m_cryptoQueryGeneration = m_cryptoHealth->generation();
        rust->queryCryptoHealth();
    }
#endif
}

void AppController::requestOwnDeviceKeyCheck()
{
#ifdef ENABLE_RUST_SDK_BACKEND
    if (m_backend != RustBackend || !m_client)
        return;
    auto *rust = qobject_cast<RustSdkMatrixClient *>(m_client.get());
    if (!rust)
        return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (!m_ownDeviceKeyWatch.checkDue(now))
        return;
    m_ownDeviceKeyWatch.noteDispatched(now);
    rust->checkOwnIdentityKey();
#endif
}

void AppController::applyOwnDeviceKeyAgreement(
    matrix::crypto::KeyAgreement agreement)
{
    if (!m_ownDeviceKeyWatch.apply(agreement))
        return;
    if (m_ownDeviceKeyWatch.broken()) {
        m_ownDeviceKeyTimer.stop();
    } else if (m_client && m_client->isLoggedIn()
               && !m_ownDeviceKeyTimer.isActive()) {
        m_ownDeviceKeyTimer.start();
    }
    Q_EMIT encryptionIdentityBrokenChanged();
}

void AppController::requestEncryptionKeys()
{
#ifdef ENABLE_RUST_SDK_BACKEND
    if (m_backend != RustBackend || !m_client) {
        Q_EMIT errorReported(tr(
            "Key requests are only available on the Rust backend."));
        return;
    }
    if (auto *rust = qobject_cast<RustSdkMatrixClient *>(m_client.get())) {
        m_cryptoBootstrap->rearmAfterManualRequest();
        rust->requestMissingSecrets();
    }
#else
    Q_EMIT errorReported(tr(
        "Key requests are only available on the Rust backend."));
#endif
}

void AppController::setActiveRoomAtLatest(bool atLatest)
{
    if (m_panes && focusedPane())
        m_panes->setPaneAtLatest(focusedPane()->paneId(), atLatest);
    if (m_activeRoomAtLatest == atLatest)
        return;
    m_activeRoomAtLatest = atLatest;
    Q_EMIT activeRoomAtLatestChanged();
}

void AppController::setActiveRoomHydrating(bool hydrating)
{
    if (m_panes && focusedPane())
        m_panes->setPaneHydrating(focusedPane()->paneId(), hydrating);
    if (m_activeRoomHydrating == hydrating)
        return;
    m_activeRoomHydrating = hydrating;
    Q_EMIT activeRoomHydratingChanged();
    if (!hydrating && !m_currentRoomId.isEmpty()
        && lightning::switchtrace::active() && m_currentScreen == MainScreen) {
        QQuickWindow *window = mainWindow();
        if (window && window->isActive())
            lightning::switchtrace::markRoomInteractive();
    }
}

void AppController::armSwitchTraceFirstFrame()
{
    disarmSwitchTraceFirstFrame();
    if (!m_roomList)
        return;
    const auto onRows = [this] {
        if (!lightning::switchtrace::active()) {
            disarmSwitchTraceFirstFrame();
            return;
        }
        if (m_roomList->rowCount() <= 0 || m_switchTraceFrameConnection)
            return;
        QQuickWindow *window = mainWindow();
        if (!window)
            return;
        QObject::disconnect(m_switchTraceRowsConnection);
        QObject::disconnect(m_switchTraceResetConnection);
        m_switchTraceFrameConnection = connect(
            window, &QQuickWindow::frameSwapped, this, [this] {
                disarmSwitchTraceFirstFrame();
                lightning::switchtrace::markFirstFrame();
            });
    };
    m_switchTraceRowsConnection =
        connect(m_roomList.get(), &QAbstractItemModel::rowsInserted, this, onRows);
    m_switchTraceResetConnection =
        connect(m_roomList.get(), &QAbstractItemModel::modelReset, this, onRows);
}

void AppController::disarmSwitchTraceFirstFrame()
{
    QObject::disconnect(m_switchTraceRowsConnection);
    QObject::disconnect(m_switchTraceResetConnection);
    QObject::disconnect(m_switchTraceFrameConnection);
    m_switchTraceRowsConnection = {};
    m_switchTraceResetConnection = {};
    m_switchTraceFrameConnection = {};
}

void AppController::renameSessionDevice(const QString &deviceId,
                                        const QString &name)
{
    if (!m_client || deviceId.isEmpty() || m_sessionDeviceRenameOp != 0)
        return;
    const QString trimmed = name.trimmed();
    if (trimmed.isEmpty())
        return;
    const quint64 opId = m_client->renameDevice(deviceId, trimmed);
    m_sessionDeviceRenameError =
        opId == 0 ? tr("Renaming sessions is not available here.") : QString();
    m_sessionDeviceRenameOp = opId;
    Q_EMIT sessionDevicesChanged();
}

void AppController::refreshSessionDevices()
{
    if (!m_client)
        return;
    if (!m_crypto->noteOwnDeviceTrustListRequest())
        return;
    m_sessionDevicesLoading = true;
    m_sessionDevicesFailed = false;
    Q_EMIT sessionDevicesChanged();
#ifdef ENABLE_RUST_SDK_BACKEND
    if (m_backend == RustBackend) {
        if (auto *rust = qobject_cast<RustSdkMatrixClient *>(m_client.get())) {
            rust->requestDeviceList();
            return;
        }
    }
#endif
    m_sessionDevicesLoading = false;
    Q_EMIT sessionDevicesChanged();
}

void AppController::refreshCryptoHealth()
{
#ifdef ENABLE_RUST_SDK_BACKEND
    if (m_backend == RustBackend && m_client) {
        if (auto *rust = qobject_cast<RustSdkMatrixClient *>(m_client.get())) {
            m_cryptoQueryGeneration = m_cryptoHealth->generation();
            rust->queryCryptoHealth();
            return;
        }
    }
#endif
}

void AppController::importRoomKeys(const QUrl &fileUrl, const QString &passphrase)
{
#ifdef ENABLE_RUST_SDK_BACKEND
    if (m_standaloneImportOp != 0)
        return;
    if (m_backend != RustBackend || !m_client) {
        m_roomKeyImportState = QStringLiteral("failed");
        m_roomKeyImportMessage = tr(
            "Room-key import is only available on the Rust backend.");
        m_roomKeyImportRunning = false;
        Q_EMIT roomKeyImportStateChanged();
        return;
    }
    if (!fileUrl.isValid() || !fileUrl.isLocalFile() || fileUrl.isEmpty()) {
        m_roomKeyImportState = QStringLiteral("failed");
        m_roomKeyImportMessage = tr(
            "Lightning could not read the selected file.");
        m_roomKeyImportRunning = false;
        Q_EMIT roomKeyImportStateChanged();
        return;
    }
    const QString path = fileUrl.toLocalFile();
    if (path.isEmpty()) {
        m_roomKeyImportState = QStringLiteral("failed");
        m_roomKeyImportMessage = tr(
            "Lightning could not read the selected file.");
        m_roomKeyImportRunning = false;
        Q_EMIT roomKeyImportStateChanged();
        return;
    }
    const quint64 op = m_portableKeyImporter
        ? m_portableKeyImporter->startStandaloneImport(path, passphrase)
        : 0;
    m_standaloneImportOp = op;
    if (op == 0) {
        m_roomKeyImportState = QStringLiteral("failed");
        m_roomKeyImportRunning = false;
        m_roomKeyImportMessage = m_portableKeyImporter
                && !m_portableKeyImporter->idle()
            ? tr("A room-key import is already in progress.")
            : tr("Not signed in.");
        Q_EMIT roomKeyImportStateChanged();
    }
    // The passphrase is never copied to a member.
    Q_UNUSED(passphrase);
#else
    Q_UNUSED(fileUrl);
    Q_UNUSED(passphrase);
#endif
}

void AppController::resetLocalRustStore()
{
#ifdef ENABLE_RUST_SDK_BACKEND
    if (m_backend != RustBackend) {
        Q_EMIT localRustStoreResetResult(false,
            tr("Reset is only available on the Rust backend."));
        return;
    }
    const QString homeserver = m_client && !m_client->homeserverUrl().isEmpty()
        ? m_client->homeserverUrl()
        : (m_settings ? m_settings->homeserverUrl() : QString{});
    const QString userId = m_client && !m_client->currentUserId().isEmpty()
        ? m_client->currentUserId()
        : (m_settings ? m_settings->userId() : QString{});
    if (homeserver.isEmpty() || userId.isEmpty()) {
        Q_EMIT localRustStoreResetResult(false,
            tr("Enter a valid homeserver and Matrix user ID before resetting "
               "the local Lightning session."));
        return;
    }

    if (m_client && m_client->isLoggedIn()) {
        m_resetResultPending = true;
        m_auth->logout();
    } else {
        resetLocalRustSession(homeserver, userId);
    }
#else
    Q_EMIT localRustStoreResetResult(false,
        tr("This build has no Rust SDK backend."));
#endif
}

void AppController::resetLocalRustSession(const QString &homeserver,
                                          const QString &user)
{
#ifdef ENABLE_RUST_SDK_BACKEND
    if (m_backend != RustBackend || !m_client) {
        Q_EMIT localRustStoreResetResult(false,
            tr("Reset is only available on the Rust backend."));
        return;
    }

    matrix::app_data::AccountIdentity identity;
    if (!matrix::app_data::resolveAccountIdentity(
            homeserver, user, &identity)) {
        Q_EMIT localRustStoreResetResult(false,
            tr("Enter a valid homeserver and Matrix user ID before resetting "
               "the local Lightning session."));
        return;
    }

    auto *rust = qobject_cast<RustSdkMatrixClient *>(m_client.get());
    QString message;
    const bool ok = rust && rust->resetLocalSession(identity, &message);
    if (ok) {
        setLocalRustResetRequired(false);
        clearLocalSessionFailure();
        m_auth->clearLastError();
        Q_EMIT errorReported(QString{});
    }
    Q_EMIT localRustStoreResetResult(ok, message.isEmpty()
        ? tr("Lightning could not completely reset the local session for this "
             "account. Check the application logs and filesystem permissions, "
             "then try again.")
        : message);
#else
    Q_UNUSED(homeserver);
    Q_UNUSED(user);
    Q_EMIT localRustStoreResetResult(false,
        tr("This build has no Rust SDK backend."));
#endif
}

void AppController::setLocalSessionFailure(const QString &reasonCode,
                                           const QString &userId,
                                           const QString &homeserver_)
{
    QString homeserver = homeserver_;
    if (!userId.isEmpty() && m_settings) {
        const QString recorded = m_settings->accountRecord(userId)
                                     .value(QStringLiteral("homeserver"))
                                     .toString();
        if (!recorded.isEmpty())
            homeserver = recorded;
    }
    if (!reasonCode.isEmpty()) {
        m_localSessionRaiseInFlight = true;
        const quint64 serial = ++m_localSessionRaiseSerial;
        QTimer::singleShot(0, this, [this, serial] {
            if (serial == m_localSessionRaiseSerial)
                m_localSessionRaiseInFlight = false;
        });
    }
    if (m_localSessionFailureReason == reasonCode
        && m_localSessionFailureUserId == userId
        && m_localSessionFailureHomeserver == homeserver) {
        return;
    }
    if (reasonCode != QLatin1String("removal_incomplete")) {
        m_removalRetryIdentity = {};
        m_removalLeftovers.clear();
    }
    m_localSessionFailureReason = reasonCode;
    m_localSessionFailureUserId = userId;
    m_localSessionFailureHomeserver = homeserver;
    Q_EMIT localSessionFailureChanged();
}

bool AppController::signInErrorExplainedByCard() const
{
    return !m_cardExplainedError.isEmpty() && m_auth
           && m_auth->lastError() == m_cardExplainedError;
}

bool AppController::localResetHelpsFor(const QString &reasonCode) const
{
    return matrix::rust_session::suggestsLocalResetForCode(reasonCode);
}

void AppController::refreshKeyringUnavailable()
{
    bool unavailable = false;
    if (!m_screenshotDemo && m_settings) {
        QStringList ask = m_settings->savedAccountUserIds();
        // A native store's answer is the backend's, and a read in a locked
        // keyring may raise its one unlock prompt: one read is enough.
        if (!m_settings->secretMissesAreInconclusive() && !ask.isEmpty()) {
            const QString active = m_settings->activeAccountUserId();
            ask = QStringList{active.isEmpty() ? ask.first() : active};
        }
        for (const QString &uid : std::as_const(ask)) {
            if (m_settings->accessTokenFor(uid).isEmpty()
                && m_settings->secretBackendUnavailable()) {
                unavailable = true;
                break;
            }
        }
    }
    setKeyringUnavailable(unavailable);
}

void AppController::setKeyringUnavailable(bool unavailable)
{
    if (unavailable == m_keyringUnavailable)
        return;
    m_keyringUnavailable = unavailable;
    qCInfo(lcApp) << (unavailable
                          ? "keyring cannot answer for a saved sign-in"
                          : "keyring answers for every saved sign-in")
                  << "backend=" << m_settings->secretBackendName();
    Q_EMIT keyringUnavailableChanged();
}

void AppController::explainUnrestoredLaunch()
{
    const QString active = m_settings->activeAccountUserId();
    if (active.isEmpty()) {
        refreshKeyringUnavailable();
        return;
    }
    setKeyringUnavailable(m_settings->secretBackendUnavailable());
    if (!m_keyringUnavailable)
        noteKeyringLostSession(active);
}

void AppController::noteKeyringLostSession(const QString &userId)
{
    if (m_settings->keyringItemsDeclinedForOtherInstall(userId)) {
        setLocalSessionFailure(
            QStringLiteral("keyring_other_install"), userId,
            m_settings->accountRecord(userId).value(QStringLiteral("homeserver")).toString());
        return;
    }
    if (!m_settings->secretsWrittenHereForRecordedDevice(userId))
        return;
    qCWarning(lcApp) << "the secret store no longer returns a sign-in this "
                        "install saved; the store stays, nothing is reset"
                     << "slug=" << matrix::app_data::safeUserSlug(userId)
                     << "backend=" << m_settings->secretBackendName();
    setLocalSessionFailure(
        QStringLiteral("keyring_lost_session"), userId,
        m_settings->accountRecord(userId).value(QStringLiteral("homeserver")).toString());
}

bool AppController::retryKeyring()
{
    if (m_screenshotDemo || !m_settings)
        return false;
    const bool standIn = !m_secretStore
        || m_secretStore->missesAreInconclusive()
        || !m_secretStore->isAvailable();
    if (standIn) {
        std::unique_ptr<SecretStore> candidate =
            makeSecretStore(m_secretStoreFactory, this);
        if (candidate && candidate->isAvailable()
            && !candidate->missesAreInconclusive()) {
            qCInfo(lcApp) << "secret store answers again; replacing the stand-in"
                          << "backend=" << candidate->backendName();
            m_settings->setSecretStore(candidate.get());
            if (m_secretStore)
                m_retiredSecretStores.push_back(std::move(m_secretStore));
            m_secretStore = std::move(candidate);
        }
    }
    if (m_secretStore)
        m_secretStore->allowUnlockPrompt();
    refreshKeyringUnavailable();
    if (m_keyringUnavailable) {
        Q_EMIT errorReported(
            tr("Lightning can't read this device's saved sign-ins right now — "
               "the system keyring is locked or unavailable. Unlock it and "
               "try again."));
        return false;
    }
    Q_EMIT errorReported(QString{});
    if (m_currentScreen == LoginScreen && !m_client->isLoggedIn()
        && !m_accountSwitching && !(m_auth && m_auth->isLoggingIn())) {
        if (m_settings->hasSession()) {
            setCurrentScreen(BootScreen);
            if (!m_client->restoreSession())
                setCurrentScreen(LoginScreen);
            Q_EMIT rustDeviceIdChanged();
        } else if (m_localSessionFailureReason
                   == QLatin1String("keyring_lost_session")) {
            Q_EMIT errorReported(
                tr("The keyring still does not return this account's saved "
                   "sign-in."));
        } else if (m_settings->activeAccountUserId().isEmpty()) {
            bool anyUnreadable = false;
            if (!continueWithSavedAccount(m_keyringRetrySkipUserId,
                                          &anyUnreadable)
                && anyUnreadable) {
                setKeyringUnavailable(true);
                Q_EMIT errorReported(
                    tr("Lightning can't read this device's saved sign-ins "
                       "right now — the system keyring is locked or "
                       "unavailable. Unlock it and try again."));
                return false;
            }
        }
    }
    return true;
}

void AppController::repairLocalSession()
{
#ifdef ENABLE_RUST_SDK_BACKEND
    if (!m_localSessionFailureReason.isEmpty()
        && !matrix::rust_session::suggestsLocalResetForCode(
               m_localSessionFailureReason)) {
        qCWarning(lcApp) << "refusing destructive repair for a reason a reset "
                            "cannot fix"
                         << "reason=" << m_localSessionFailureReason;
        Q_EMIT localRustStoreResetResult(false, tr(
            "Clearing this device's local data would not fix this, and it "
            "would destroy encryption keys you still need."));
        return;
    }

    QString homeserver = m_localSessionFailureHomeserver;
    QString user = m_localSessionFailureUserId;
    if (user.isEmpty()) {
        resetLocalRustStore();
        return;
    }
    if (homeserver.isEmpty())
        homeserver = m_settings->homeserverUrl();
    resetLocalRustSession(homeserver, user);
#else
    Q_EMIT localRustStoreResetResult(false,
        tr("This build has no Rust SDK backend."));
#endif
}

QString AppController::sessionDiagnosticsText() const
{
    const QByteArray salt = matrix::app_diagnostics::newReportSalt();
    const auto hashIdentifier = [&salt](const QString &value) {
        return matrix::app_diagnostics::hashIdentifier(value, salt);
    };
    matrix::app_diagnostics::Report r;

    r.appVersion = QCoreApplication::applicationVersion();
    r.qtVersion = QString::fromLatin1(qVersion());
    r.backendName = backendName();
#ifdef QT_DEBUG
    r.buildType = QStringLiteral("debug");
#else
    r.buildType = QStringLiteral("release");
#endif
#ifdef ENABLE_RUST_SDK_BACKEND
    if (auto *rust = qobject_cast<RustSdkMatrixClient *>(m_client.get())) {
        r.rustSdkVersion = rust->rustBackendVersion();
        matrix::app_diagnostics::applyHandleTrustPolicy(rust->trustSnapshot(), r);
    }
#endif

    r.osProduct = QSysInfo::prettyProductName();
    r.kernelVersion = QSysInfo::kernelVersion();
    r.desktopSession = qEnvironmentVariable("XDG_CURRENT_DESKTOP");
    r.sessionType = qEnvironmentVariable("XDG_SESSION_TYPE");

    if (m_settings) {
        r.secretStoreState =
            (m_settings->secretBackendUnavailable() || m_keyringUnavailable)
            ? QStringLiteral("locked_or_unavailable")
            : QStringLiteral("available");
        r.secretStoreMissesInconclusive =
            m_settings->secretMissesAreInconclusive();
        const QStringList ids = m_settings->savedAccountUserIds();
        r.accountCount = int(ids.size());
        for (const QString &uid : ids)
            r.accountHashes.append(hashIdentifier(uid));
        r.activeAccountHash = hashIdentifier(m_settings->activeAccountUserId());
        r.strictTrustConfigured =
            m_settings->strictDeviceTrust() ? QStringLiteral("on")
                                           : QStringLiteral("off");
        if (auto *secrets = m_settings->secretStore()) {
            r.secretStoreBackend = secrets->backendName();
            r.secretStoreSecure = secrets->isSecure();
        }
    }
    r.storeLayoutVersion = QStringLiteral("per-account-root/v1");
    if (m_client)
        r.mediaCacheMode = m_client->mediaKeepState();
    for (const auto &record
         : lightning::accounts::StoreOwnershipRegistry::process().records()) {
        if (record.state
            == lightning::accounts::StoreOwnershipRegistry::State::Retiring)
            ++r.storeHandlesRetiring;
        else
            ++r.storeHandlesLive;
        if (record.closeUnconfirmed)
            ++r.storeCloseUnconfirmed;
    }

    r.connectionStatus = m_connectionStatus;
    r.syncMode = syncModeLabel();
    r.loginStage = m_auth ? m_auth->loginStage() : QString{};
    r.initialSyncDone = initialSyncDone();
    r.localSessionFailureReason = m_localSessionFailureReason;
    r.localSessionFailureAccountHash =
        hashIdentifier(m_localSessionFailureUserId);

    r.sessionTrustState = m_sessionTrustState;
    r.verificationState = m_verificationState;
    if (m_cryptoHealth) {
        r.crossSigningAvailable = m_cryptoHealth->crossSigningAvailable();
        r.keyBackupUsable = m_cryptoHealth->keyBackupUsable();
        r.cryptoStatusSummary = m_cryptoHealth->statusSummary();
    }

    const QVariantMap homeserver =
        m_about && m_about->homeserverState() == QLatin1String("ready")
            ? m_about->homeserver() : QVariantMap();
    const bool homeserverAnswered = !homeserver.isEmpty();
    QStringList versions;
    for (const QVariant &v : homeserver.value(QStringLiteral("versions")).toList())
        versions.append(v.toString());
    const auto addCapability =
        [&r, &versions, homeserverAnswered](
            const QString &id, const QString &label, bool implemented,
            bool enabled, bool experimental, bool platformSupported,
            const QString &verification = QStringLiteral("automated-only")) {
            const matrix::app_diagnostics::CapabilityServerEvidence server =
                matrix::app_diagnostics::capabilityServerEvidence(
                    id, versions, homeserverAnswered);
            matrix::app_diagnostics::CapabilityEvidence e;
            e.id = id;
            e.label = label;
            e.implemented = implemented;
            e.enabled = enabled;
            e.experimental = experimental;
            e.platformSupported = platformSupported;
            e.serverRequired = server.required;
            e.serverChecked = server.checked;
            e.serverSupported = server.supported;
            e.verification = verification;
            r.capabilities.append(e);
        };
#ifdef HAVE_LIGHTNING_WEBRTC
    const bool webRtcBuilt = true;
#else
    const bool webRtcBuilt = false;
#endif
    const bool threads = m_client && m_client->supportsThreadTimelines()
        && m_client->supportsThreadList();
    addCapability(QStringLiteral("threads"), tr("Threads"), threads, threads,
                  false, true);
    const bool polls = m_client && m_client->supportsPolls();
    addCapability(QStringLiteral("polls"), tr("Polls"), polls, polls, false,
                  true);
    const bool settingsSync = m_client && m_client->supportsSettingsSync();
    addCapability(QStringLiteral("settings-sync"), tr("Settings sync"),
                  settingsSync, settingsSync, false, true);
    const bool calls = m_client && webRtcBuilt && m_client->supportsMatrixRtc()
        && m_client->supportsSfu();
    addCapability(QStringLiteral("calls"), tr("Voice and video calls"), calls,
                  calls, false, webRtcBuilt);
    const bool localSearch = m_client && m_client->supportsLocalSearch();
    addCapability(QStringLiteral("search"), tr("Local message search"),
                  localSearch, localSearch, false, true);
    const bool gifs = m_client && m_client->supportsGifProvider();
    addCapability(QStringLiteral("gifs"), tr("GIF search and sending"), gifs,
                  gifs, false, true, QStringLiteral("not-tested"));
    const bool profileBios = m_client && m_client->supportsProfileBios();
    addCapability(QStringLiteral("profile-bios"), tr("Profile bios"),
                  profileBios, profileBios, false, true,
                  QStringLiteral("not-tested"));
    return matrix::app_diagnostics::renderReport(r);
}

QString AppController::logExportDiagnostics() const
{
    QString out;
    out += QStringLiteral("Lightning log export: diagnostics\n");
    out += QStringLiteral("generated_utc: %1\n")
               .arg(QDateTime::currentDateTimeUtc().toString(Qt::ISODate));
    out += lightning::logexport::buildInfo();
    out += QStringLiteral("package: %1\n")
               .arg(lightning::update::installTypeId(
                   lightning::update::detectInstallType()));
    out += QStringLiteral("os: %1\n").arg(QSysInfo::prettyProductName());
    out += QStringLiteral("kernel: %1 %2\n")
               .arg(QSysInfo::kernelType(), QSysInfo::kernelVersion());
    out += QStringLiteral("cpu_arch: %1\n").arg(QSysInfo::currentCpuArchitecture());
    out += QStringLiteral("desktop: %1\n")
               .arg(qEnvironmentVariable("XDG_CURRENT_DESKTOP"));
    out += QStringLiteral("session_type: %1\n")
               .arg(qEnvironmentVariable("XDG_SESSION_TYPE"));
    out += QStringLiteral("qt_platform_plugin: %1\n")
               .arg(QGuiApplication::platformName());
    out += QStringLiteral("qt_runtime: %1\nqt_build: %2\n")
               .arg(QString::fromLatin1(qVersion()),
                    QStringLiteral(QT_VERSION_STR));
#ifdef HAVE_LIGHTNING_WEBRTC
    out += QStringLiteral("call_media_engine_built_in: yes\n");
    if (qEnvironmentVariableIsSet("LIGHTNING_DISABLE_WEBRTC")) {
        out += QStringLiteral("call_media_engine: disabled by environment\n");
    } else {
        QString whyOneToOne;
        const bool oneToOne = GstCallMediaBackend::runtimeAvailable(&whyOneToOne);
        QString whySfu;
        const bool sfu = SfuMediaEngine::runtimeAvailable(&whySfu);
        out += QStringLiteral("gstreamer: %1\n").arg(lightning::gst::versionString());
        out += QStringLiteral("call_engine_1to1: %1\n")
                   .arg(oneToOne ? QStringLiteral("available")
                                 : QStringLiteral("unavailable (%1)").arg(whyOneToOne));
        out += QStringLiteral("call_engine_group: %1\n")
                   .arg(sfu ? QStringLiteral("available")
                            : QStringLiteral("unavailable (%1)").arg(whySfu));
        out += QStringLiteral("camera_compressed_chain: %1\n")
                   .arg(SfuMediaEngine::jpegCameraChainAvailable()
                            ? QStringLiteral("available")
                            : QStringLiteral("unavailable"));
    }
#else
    out += QStringLiteral("call_media_engine_built_in: no\n");
#endif
    out += QStringLiteral("\n");
    out += sessionDiagnosticsText();
    return out;
}

QStringList AppController::logExportLiterals() const
{
    QStringList out;
    out << qEnvironmentVariable("USER") << qEnvironmentVariable("USERNAME")
        << qEnvironmentVariable("LOGNAME") << QDir::home().dirName()
        << QDir::homePath() << QSysInfo::machineHostName();
    if (m_settings) {
        for (const QString &uid : m_settings->savedAccountUserIds()) {
            out << uid << matrix::app_data::safeUserSlug(uid);
            const int colon = uid.indexOf(QLatin1Char(':'));
            if (uid.startsWith(QLatin1Char('@')) && colon > 1)
                out << uid.mid(1, colon - 1);
        }
        out << m_settings->activeAccountUserId();
    }
    out.removeAll(QString());
    return out;
}

void AppController::copySessionDiagnostics()
{
    if (auto *clipboard = QGuiApplication::clipboard())
        clipboard->setText(sessionDiagnosticsText());
    noteClipboardCopy();
}

void AppController::noteClipboardCopy()
{
    if (m_appLock)
        m_appLock->rememberClipboardHash(clipboardContentHash());
}

void AppController::closeTransientPopupsForLock(QObject *window)
{
    m_lockHiddenPopups.clear();
    if (!window)
        return;
    const QList<QObject *> objects = window->findChildren<QObject *>();
    for (QObject *object : objects) {
        if (!object->inherits("QQuickPopup")
            || !object->property("visible").toBool())
            continue;
        if (object->property("lockPreserveDraft").toBool()) {
            object->setProperty("lockHidden", true);
            object->setProperty("visible", false);
            m_lockHiddenPopups.append(object);
        } else {
            QMetaObject::invokeMethod(object, "close", Qt::DirectConnection);
        }
    }
}

void AppController::reopenTransientPopupsAfterUnlock()
{
    for (const QPointer<QObject> &object : std::as_const(m_lockHiddenPopups)) {
        if (!object)
            continue;
        const QVariant requestActive = object->property("lockRequestActive");
        if (requestActive.isValid() && !requestActive.toBool()) {
            object->setProperty("lockHidden", false);
            continue;
        }
        object->setProperty("visible", true);
        object->setProperty("lockHidden", false);
    }
    m_lockHiddenPopups.clear();
}

void AppController::setLocalRustResetRequired(bool required)
{
    if (m_localRustResetRequired == required)
        return;
    m_localRustResetRequired = required;
    Q_EMIT localRustResetRequiredChanged();
}

void AppController::setCurrentScreen(Screen s)
{
    if (m_currentScreen == s)
        return;
    qCInfo(lcApp) << "screen change" << int(m_currentScreen) << "->" << int(s)
                  << "(0=Login, 1=Main, 2=Settings, 3=Boot)";
    const Screen previous = m_currentScreen;
    m_currentScreen = s;
    if (m_panes)
        m_panes->setScreenVisibility(
            s == MainScreen || (s == SettingsScreen && previous == MainScreen),
            s == SettingsScreen);
    Q_EMIT currentScreenChanged();
    if (s == MainScreen)
        scheduleStartupComposerFocus();
}

void AppController::setConnectionStatus(const QString &s)
{
    if (m_connectionStatus == s)
        return;
    m_connectionStatus = s;
    Q_EMIT connectionStatusChanged();
}

void AppController::armRestoreRoom(const QString &roomId)
{
    m_restoreComposerFocus = false;
    if (roomId.isEmpty())
        return;
    m_restoreRoomId = roomId;
    // An account switch already has its own screen and focus; only a launch
    // restore hands the keyboard to the composer.
    m_restoreComposerFocus = !m_accountSwitching && !m_screenshotDemo;
    QTimer::singleShot(m_restoreWindowMs, this, [this, roomId] {
        if (m_restoreRoomId == roomId)
            clearRestoreRoom();
    });
}

void AppController::clearRestoreRoom()
{
    m_restoreRoomId.clear();
    m_restoreComposerFocus = false;
}

void AppController::onLoginSucceeded()
{
    retireMatrixLinkNavigation();
    lightning::switchtrace::markLoginSucceeded();
    const lightning::switchtrace::StepScope traceS10(
        lightning::switchtrace::Step::S10);
    if (lightning::switchtrace::active())
        armSwitchTraceFirstFrame();
    const QString uid = m_auth->currentUserId();
    if (m_settings) {
        bool effective = m_settings->strictDeviceTrust();
#ifdef ENABLE_RUST_SDK_BACKEND
        if (m_backend == RustBackend) {
            if (const auto *rust =
                    qobject_cast<const RustSdkMatrixClient *>(m_client.get()))
                effective = rust->strictDeviceTrustEffective();
        }
#endif
        m_strictDeviceTrustEffective = effective;
        // Replacing a handle can change the getter even when the cache matches.
        Q_EMIT strictDeviceTrustPolicyChanged();
    }
    qCInfo(lcApp) << "login succeeded slug="
                  << matrix::app_data::safeUserSlug(uid)
                  << "switching=" << m_accountSwitching
                  << "— switching to main + starting sync";
    const bool accountChanged =
        !m_lastSessionUserId.isEmpty() && m_lastSessionUserId != uid;
    m_sessionAccountRoot.clear();
    m_lastSessionUserId = uid;
#ifdef LIGHTNING_ENABLE_LOCAL_AI
    if (m_ai)
        m_ai->setAccount(m_appLock && m_appLock->locked() ? QString{} : uid);
#endif
    m_sessionAccountRoot = accountRootFor(uid);
    adoptLegacyAccountFiles(uid, m_sessionAccountRoot);
    refreshTrayAccountLabel();
    if (accountChanged) {
        clearCrossAccountCaches();
        ++m_callCaptionAccountEpoch;
        m_callCaptionWasActive = false;
        updateCallCaptionContext();
        setCurrentRoomId(QString{});
        if (m_roomInfo)
            m_roomInfo->setRoomId(QString{});
        if (m_shortcuts)
            m_shortcuts->reload();
        if (m_moderation)
            m_moderation->resetForAccountChange();
#ifdef LIGHTNING_ENABLE_LOCAL_AI
        if (m_summaries)
            m_summaries->resetForAccountChange();
        m_aiSourceContent.clear();
        if (m_ai)
            m_ai->clearAll();
        if (m_summaries)
            m_summaries->resetForAccountChange();
#endif
        if (m_pushRules)
            m_pushRules->resetForAccountChange();
        if (m_roomClosure)
            m_roomClosure->resetForAccountChange();
        if (m_spaceModeration)
            m_spaceModeration->resetForAccountChange();
        if (m_mediaBridge) {
            QTimer::singleShot(0, this, [this, uid] {
                if (!m_mediaBridge || !m_settings
                    || m_settings->activeAccountUserId() != uid)
                    return;
                m_mediaBridge->retryAvatar(
                    m_settings->accountRecord(uid)
                        .value(QStringLiteral("avatarUrl")).toString());
            });
        }
    }
    // Scoped by the active account, which this path sets only below.
    if (m_settings && !uid.isEmpty()
        && m_settings->activeAccountUserId() != uid)
        m_settings->setActiveAccountUserId(uid);
    if (m_mediaVisibility)
        m_mediaVisibility->reloadForAccount();
    refreshStoreProtectionState();
#ifdef LIGHTNING_ENABLE_LOCAL_AI
    updateAiAdmission();
#endif
    if (m_notifications)
        m_notifications->setAccountUserId(uid);
    m_gif->openStarredStoreFor(
        matrix::app_data::starredGifsDir(m_sessionAccountRoot));
    m_bridgeLabels.openFor(
        matrix::app_data::bridgeLabelsFile(m_sessionAccountRoot));
    m_reminders->openFor(matrix::app_data::remindersFile(m_sessionAccountRoot));
    m_messageExpiry->openFor(
        uid, matrix::app_data::messageExpiryFile(m_sessionAccountRoot));
    m_followUps->openFor(matrix::app_data::followUpsFile(m_sessionAccountRoot));
    m_messageSearch->openSavedSearches(
        matrix::app_data::savedSearchesFile(m_sessionAccountRoot));
    m_savedMessages->openMetaStore(
        matrix::app_data::savedMessageMetaFile(m_sessionAccountRoot));
    m_meetingNotes->openFor(
        matrix::app_data::meetingNotesFile(m_sessionAccountRoot));
    m_roomKnowledge->setClient(m_client.get());
    m_roomKnowledge->openFor(
        matrix::app_data::roomKnowledgeFile(m_sessionAccountRoot));
    m_playback->openMediaBookmarksFor(
        matrix::app_data::mediaBookmarksFile(m_sessionAccountRoot));
    m_automation->openFor(
        matrix::app_data::automationRulesFile(m_sessionAccountRoot));
    m_savedMessages->setReadStatePath(
        matrix::app_data::readingShelfFile(m_sessionAccountRoot));
    if (m_roomList) {
        const auto remembered = m_bridgeLabels.positiveLabels();
        for (auto it = remembered.constBegin(); it != remembered.constEnd();
             ++it) {
            m_roomList->setAdvertisedBridge(it.key(), it.value().networkId,
                                            it.value().label);
        }
        qCInfo(lcApp) << "bridge badges restored from disk count="
                      << remembered.size();
    }
    m_accounts->setActiveUser(uid);
    m_accounts->clearSessionRevoked(uid);
    clearRestoreRoom();
    ConversationPane *focusBeforeLoad = focusedPane();
    m_workspaceLoading = true;
    if (m_workspaces)
        m_workspaces->loadForAccount(uid);
    m_workspaceLoading = false;
    m_lastFocusedPane = focusedPane();
    if (focusedPane() != focusBeforeLoad)
        Q_EMIT focusedPaneChanged();
    m_workspacePrunedAfterSync = false;
    m_lastThreadRoom.clear();
    m_workspaceRestoreRoom.clear();
    m_workspaceJumpPending = false;
    m_workspaceJumpIssued = false;
    noteWorkspaceReadHold(false);
    const QString lastRoom = m_settings->lastOpenedRoom(uid);
    if (m_settings->roomTabsEnabled() && !m_screenshotDemo)
        m_roomTabs->startAccount(uid, lastRoom);
    else
        m_roomTabs->endAccount();
    if (!m_auth->lastSignInWasInteractive() && !m_screenshotDemo && m_settings
        && m_currentRoomId.isEmpty()) {
        QString target = m_workspaces ? m_workspaces->focusedRoom() : QString();
        if (m_settings->roomTabsEnabled()) {
            const lightning::WorkspaceState::Tab active =
                m_roomTabs->activeTab();
            if (!active.room.isEmpty())
                target = active.room;
        }
        if (target.isEmpty())
            target = lastRoom;
        armRestoreRoom(target);
    } else if (m_settings->roomTabsEnabled()
               && !m_currentRoomId.isEmpty()) {
        m_roomTabs->noteRoomOpened(m_currentRoomId, false);
        scheduleRoomTabsRestore(m_currentRoomId);
    }
    pruneWorkspaceAfterInitialSync();
    setLocalRustResetRequired(false);
    clearLocalSessionFailure();
    m_switchFallbackUserId.clear();
    setAccountSwitching(false);
    m_client->startSync();
    m_client->fetchUserProfile(uid);
    m_ownProfileRefreshMs = QDateTime::currentMSecsSinceEpoch();
    m_messageSearch->offerIndexAllAfterSignIn(
        uid, m_auth->lastSignInWasInteractive() && !m_screenshotDemo);
    if (m_backgroundRestore && uid == m_addAccountReturnTo) {
        m_backgroundRestore = false;
        Q_EMIT loggedInChanged();
        return;
    }
    m_backgroundRestore = false;
    m_addAccountReturnTo.clear();
    Q_EMIT errorReported(QString{});
    setCurrentScreen(MainScreen);
    if (focusedPane() && m_currentRoomId != focusedPane()->roomId())
        onFocusedPaneChanged();
    Q_EMIT loggedInChanged();
}

bool AppController::closeHidesWindow(bool quitIntended) const
{
    return closebehavior::closeHidesWindow(
        closebehavior::kIsMac, m_settings && m_settings->closeToTray(),
        m_trayAvailable && m_tray.enabled(), quitIntended);
}

bool AppController::activationRestoresWindow(bool hiddenByClose,
                                             bool windowHidden) const
{
    return closebehavior::activationRestoresWindow(
        closebehavior::kIsMac, hiddenByClose, windowHidden);
}

bool AppController::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == m_mainWindow && event->type() == QEvent::Expose) {
        // Observed after delivery: an Expose can change isExposed().
        QTimer::singleShot(0, this,
                           &AppController::refreshAnimationsSuspended);
    }
    if (m_settingsNavigation && m_settingsNavigation->isVisible()
        && watched == m_settingsNavigation->window()
        && (event->type() == QEvent::ShortcutOverride || event->type() == QEvent::KeyPress)
        && m_settingsNavigation->property("dialogShortcutsEnabled").toBool()
        && !hasOpenPopup(m_settingsNavigation)) {
        auto *focused = m_settingsNavigation->window()->activeFocusItem();
        bool inside = false;
        for (auto *item = focused; item; item = item->parentItem()) {
            if (item == m_settingsNavigation) {
                inside = true;
                break;
            }
        }
        if (inside && focused
            && !focused->objectName().startsWith(QStringLiteral("shortcutCaptureSink_"))) {
            const auto *key = static_cast<QKeyEvent *>(event);
            const bool editingSelectedText = (key->matches(QKeySequence::Copy)
                                               || key->matches(QKeySequence::Cut))
                && !focused->property("selectedText").toString().isEmpty();
            const QString action = m_shortcuts->settingsActionForKey(
                key->key(), int(key->modifiers()), editingSelectedText);
            if (!action.isEmpty()) {
                event->accept();
                if (event->type() == QEvent::KeyPress)
                    Q_EMIT settingsDialogActionRequested(action);
                return true;
            }
        }
    }
#ifdef Q_OS_MACOS
    if (event->type() == QEvent::Quit && watched == QCoreApplication::instance()
        && event->spontaneous()) {
        Q_EMIT applicationQuitIntended();
    }
#endif
    return QObject::eventFilter(watched, event);
}

void AppController::refreshTrayAvailability()
{
    const bool available = TrayIcon::platformSupportsTray();
    if (available == m_trayAvailable)
        return;
    m_trayAvailable = available;
    Q_EMIT trayAvailableChanged();
}

void AppController::refreshTrayState()
{
    refreshTrayAvailability();
    applyTrayState();
}

void AppController::applyTrayState()
{
#ifdef HAVE_QT_DBUS
    constexpr bool kTrayCarriesNotifications = false;
#else
    constexpr bool kTrayCarriesNotifications = true;
#endif
    const bool wanted = m_settings
        && (m_settings->closeToTray()
            || (kTrayCarriesNotifications && m_settings->notificationsEnabled()));
    m_tray.setEnabled(wanted && m_trayAvailable);
    if (m_tray.enabled()) {
        refreshTrayAccountLabel();
        refreshTrayUnread();
    }
}

void AppController::refreshTrayAccountLabel()
{
    if (!m_tray.enabled())
        return;
    if (m_appLock && m_appLock->locked()) {
        m_tray.setAccountLabel(QString());
        return;
    }
    const QString displayName = m_accounts && !m_lastSessionUserId.isEmpty()
        ? m_accounts->account(m_lastSessionUserId)
              .value(QStringLiteral("displayName")).toString()
        : QString();
    m_tray.setAccountLabel(
        notices::trayAccountLabel(m_lastSessionUserId, displayName));
}

void AppController::refreshTrayUnread()
{
    if (!m_client)
        return;
    const QString liveForeground =
        m_sessionPool ? m_settings->activeAccountUserId() : QString();
    const roomunread::Summary unread = roomunread::summarize(
        m_client->rooms(),
        [this](const QString &id) {
            return m_settings ? m_settings->roomUnreadPolicy(id)
                              : roomunread::kModeAllMessages;
        },
        [this, &liveForeground](const RoomInfo &room, bool roomUnread) {
            if (m_notifications)
                m_notifications->observeRoomUnread(room.id, roomUnread);
            if (m_notifications && !liveForeground.isEmpty())
                m_notifications->observeRoomUnreadFor(liveForeground, room.id,
                                                      roomUnread);
        });
    if (m_accountActivity && m_settings && !liveForeground.isEmpty()
        && m_client->isLoggedIn() && m_client->initialSyncDone()) {
        AccountActivityModel::Summary retained;
        for (const RoomInfo &room : m_client->rooms()) {
            if (room.membership == RoomInfo::Invited) {
                ++retained.invites;
                continue;
            }
            if (room.membership != RoomInfo::Joined || room.isSpace
                || !roomunread::rawUnread(room))
                continue;
            const int mode = m_settings->roomUnreadPolicyFor(liveForeground, room.id);
            if (!roomunread::countsAsUnread(room, mode))
                continue;
            ++retained.unreadRooms;
            retained.mentions += roomunread::mentionCount(room, mode);
        }
        m_accountActivity->setRetainedSummary(liveForeground, retained);
    }
    int total = unread.total;
    bool anyUnread = unread.any;
    if (m_accountActivity) {
        const AccountActivityModel::Totals others =
            m_accountActivity->totalsExcluding(
                m_settings->activeAccountUserId());
        total += others.mentions;
        anyUnread = anyUnread || others.accountsWithActivity > 0;
    }
    if (m_tray.enabled())
        m_tray.setUnread(total, anyUnread);
    if (total != m_lastBadgeNumber) {
        m_lastBadgeNumber = total;
        if (auto *guiApp =
                qobject_cast<QGuiApplication *>(QCoreApplication::instance()))
            lightning::setApplicationBadge(*guiApp, qint64(std::max(0, total)));
    }
}

void AppController::onLoggedOut()
{
    retireMatrixLinkNavigation();
    dropStoreProtectionState();
    if (!m_accountSwitching) {
        ++m_paneLifecycleGeneration;
        if (m_workspaces) {
            m_workspaces->flushNow();
            m_workspaces->clearForAccountSwitch();
        }
    }
    m_currentRoomId.clear();
    m_externalMatrixLink.clear();
    retireDateJumps();
    ++m_currentRoomOpenSerial;
    m_currentRoomListed = false;
    m_memberHydratedRooms.clear();
    m_bridgeReadRooms.clear();
    m_bridgeSaveTimer.stop();
    m_bridgeLabels.flush();
    m_bridgeLabels.close();
    m_voicePlayback->clearSession();
    clearSharedPlaybackInvitation();
    resetVoicePrefetch();
    m_playback->stopAll();
    m_playback->forgetResumePositions();
    m_stagedImages.clear();
    m_imageCrop.clearSession();
    if (!m_accountSwitching) {
        m_roomTabs->endAccount();
        m_lastThreadRoom.clear();
        m_workspaceRestoreRoom.clear();
        m_workspaceJumpPending = false;
        m_workspaceJumpIssued = false;
        noteWorkspaceReadHold(false);
    }
    primaryPane()->setTarget(QString(), {}, false);
    Q_EMIT currentRoomIdChanged();
    if (m_accountSwitching) {
        if (m_appLock && !m_pendingRemovalUserId.isEmpty())
            m_appLock->accountRemovalFinished(m_pendingRemovalUserId, false);
        m_pendingRemovalUserId.clear();
        m_pendingRemovalIdentity = {};
        m_pendingRemovalResolved = false;
        m_pendingRemovalAwaitBackendCleanup = false;
        m_pendingRemovalKeyringBackend.clear();
        return;
    }
    if (m_revokedDetach) {
        return;
    }
    clearQueuedAccountSwitch("sign-out");
    if (primaryPane()->pagination() && !m_lastSessionUserId.isEmpty())
        primaryPane()->pagination()->forgetAccount(m_lastSessionUserId);
    if (m_stickers && !m_lastSessionUserId.isEmpty())
        m_stickers->forgetAccount(m_lastSessionUserId);
    if (!m_lastSessionUserId.isEmpty()) {
        removeSignedOutAccountFiles(m_lastSessionUserId);
        signOutAccountResidue(m_lastSessionUserId);
    }
    QString removalRefusedUserId;
    if (m_pendingRemovalUserId.isEmpty()
        || m_pendingRemovalAwaitBackendCleanup) {
        // A Rust foreground removal reports its own file and credential
        // outcome in localSessionCleanupFinished(); do not delete twice.
    } else {
        const QString target = m_pendingRemovalUserId;
        const bool resolved = m_pendingRemovalResolved;
        const matrix::app_data::AccountIdentity identity =
            m_pendingRemovalIdentity;
        const QString keyringBackend = m_pendingRemovalKeyringBackend;
        m_pendingRemovalUserId.clear();
        m_pendingRemovalIdentity = {};
        m_pendingRemovalResolved = false;
        m_pendingRemovalKeyringBackend.clear();
        if (m_lastSessionUserId.isEmpty() || m_lastSessionUserId == target) {
            bool refused = false;
            bool cleanupOk = false;
            if (resolved) {
                cleanupOk = removeAccountLocalState(identity, &refused,
                                                    keyringBackend)
                    && !refused;
            } else {
                qCWarning(lcApp) << "account removal completed without a "
                                    "resolvable local layout — record and "
                                    "secrets only";
            }
            if (refused) {
                // Nothing was deleted: the record that names the store stays
                // with it (§6), and a later removal finishes the job.
                m_settings->clearPendingSignOut(target);
                removalRefusedUserId = target;
                if (m_sessionPool) {
                    noteLiveAccountsStep(QStringLiteral("removal:refused"),
                                         target);
                    reopenLiveAccountActivity(target);
                }
                if (m_appLock)
                    m_appLock->accountRemovalFinished(target, false);
            } else {
                const bool credentialsOk = m_accounts->removeAccount(target);
                cleanupOk = cleanupOk && credentialsOk;
                if (m_appLock)
                    m_appLock->accountRemovalFinished(target, cleanupOk,
                                                     !cleanupOk);
                if (cleanupOk) {
                    m_settings->clearPendingSignOut(target);
                    m_settings->clearAppLockCleanupIdentity(target);
                }
            }
        } else {
            qCWarning(lcApp)
                << "pending account removal abandoned: the session that "
                   "ended is not the account that was being removed";
            if (m_appLock)
                m_appLock->accountRemovalFinished(target, false);
        }
    }
    m_accounts->clearActiveUser();
    if (m_accountActivity) {
        if (!m_lastSessionUserId.isEmpty())
            m_accountActivity->setRetainedSummary(m_lastSessionUserId,
                                                  AccountActivityModel::Summary{});
    }
    m_lastSessionUserId.clear();
    m_sessionAccountRoot.clear();
    refreshTrayAccountLabel();
    m_addAccountReturnTo.clear();
    m_backgroundRestore = false;
    Q_EMIT errorReported(QString{});
    if (!removalRefusedUserId.isEmpty()) {
        Q_EMIT errorReported(
            tr("Removal did not finish: the account's data is still in use. "
               "Nothing was deleted."));
    }
    setConnectionStatus(tr("Not connected"));
    m_keyringRetrySkipUserId = removalRefusedUserId;
    bool anyUnreadable = false;
    if (continueWithSavedAccount(removalRefusedUserId, &anyUnreadable))
        return;
    if (anyUnreadable) {
        // The login screen's keyring notice carries Try again.
        setKeyringUnavailable(true);
        Q_EMIT errorReported(
            tr("Lightning can't read this device's saved sign-ins right now — "
               "the system keyring is locked or unavailable. Unlock it and "
               "try again."));
    }
    setCurrentScreen(LoginScreen);
    Q_EMIT loggedInChanged();
}

bool AppController::continueWithSavedAccount(const QString &skipUserId,
                                             bool *anyUnreadable)
{
    const QStringList remaining = m_settings->savedAccountUserIds();
    // An empty token read is not evidence an account is gone: with a locked
    // keyring every account reads tokenless.
    for (auto it = remaining.crbegin(); it != remaining.crend(); ++it) {
        if (*it == skipUserId)
            continue;
        switch (signInStateFor(*it)) {
        case SignInState::Usable:
            switchToAccount(*it);
            return true;
        case SignInState::Unreadable:
            *anyUnreadable = true;
            break;
        case SignInState::Gone:
        case SignInState::KeyringLost:
            break;
        }
    }
    return false;
}

void AppController::setAccountSwitching(bool switching)
{
    if (m_accountSwitching == switching)
        return;
    m_accountSwitching = switching;
    if (switching)
        m_idleLiveTrimTimer.stop();
    Q_EMIT accountSwitchingChanged();
    if (!switching && m_pendingMatrixLink && !m_pendingMatrixLink->choosing)
        QMetaObject::invokeMethod(this, [this] { dispatchMatrixLink(); },
                                  Qt::QueuedConnection);
    if (!switching && !m_queuedSwitchTarget.isEmpty()) {
        const QString next = std::exchange(m_queuedSwitchTarget, QString{});
        const quint64 epoch = m_queuedSwitchEpoch;
        const auto action = std::exchange(m_queuedAccountAction, std::nullopt);
        QTimer::singleShot(0, this, [this, next, epoch, action] {
            if (epoch != m_queuedSwitchEpoch)
                return;
            if (action)
                dispatchAccountAction(*action);
            else
                switchToAccount(next);
        });
    }
}

void AppController::clearQueuedAccountSwitch(const char *reason)
{
    ++m_queuedSwitchEpoch;
    m_queuedAccountAction.reset();
    if (m_queuedSwitchTarget.isEmpty())
        return;
    qCInfo(lcApp) << "queued account switch dropped reason=" << reason;
    m_queuedSwitchTarget.clear();
}

void AppController::resetSessionNotificationState()
{
    m_callNoticeGeneration.clear();
    m_notificationModeRetryReads.clear();
    m_notificationModeWritesInFlight.clear();
    m_notificationModeServerSeen.clear();
    m_notificationModeSentModes.clear();
    m_retryNotificationModesWhenSynced = false;
    m_notifiedEventIds.clear();
    m_ringLimiter.clear();
    m_joinedRoomIds.clear();
    m_callVideoIntent.clear();
    clearCallResults();
    m_verificationNoticeKey.clear();
    m_verificationNotifiedFlow.clear();
    m_activitySeeded = false;
    m_activitySeedAttempts = 0;
    m_activitySeedRetryTimer.stop();
    if (m_notificationTroubleshooter)
        m_notificationTroubleshooter->reset();
}

void AppController::clearCrossAccountCaches()
{
    dropStoreProtectionState();
    const lightning::switchtrace::StepScope traceS6(
        lightning::switchtrace::Step::S6);
    m_voicePlayback->clearSession();
    clearSharedPlaybackInvitation();
    m_playback->stopAll();
    m_playback->forgetResumePositions();
    resetVoicePrefetch();
    m_mediaBridge->clear();
    if (m_downloads) {
        m_downloads->clear();
        // Cache clearing runs after the active account moved; restore the new
        // account's interrupted downloads now, not on the next launch.
        m_downloads->restoreForCurrentAccount();
    }
    // MediaBridge::clear() drops in-flight requests without a terminal
    // emission, so the claim sets would otherwise strand their keys.
    m_pendingStarKeys.clear();
    m_pendingCopyRequests.clear();
    m_notifications->clearPendingFor(QString());
    m_notifications->setAccountUserId(QString());
    m_inviteNotices.clear();
    m_inviteNoticeTimer.stop();
    m_activity->clear();
    m_outbox->clear();
    if (m_spaces)
        m_spaces->abandonPendingChildOps();
    resetSessionNotificationState();
    m_roomHistory.clear();
    m_roomTabs->endAccount();
    m_lastThreadRoom.clear();
    m_workspaceRestoreRoom.clear();
    m_workspaceJumpPending = false;
    m_workspaceJumpIssued = false;
    noteWorkspaceReadHold(false);
    if (m_draftStore)
        m_draftStore->clearMemoryDrafts();
    primaryPane()->composer()->discardAllAttachments();
    if (primaryPane()->thread())
        primaryPane()->thread()->discardAllAttachments();
    m_sessionDevices.clear();
    m_sessionDevicesLoading = false;
    m_sessionDevicesFailed = false;
    Q_EMIT sessionDevicesChanged();
    m_crypto->retireOwnDeviceTrust();
    m_handoffTrustFetchKey.clear();
    retireOwnDisplayNameWrite();
    retireOwnAvatarWrite();
#ifdef ENABLE_RUST_SDK_BACKEND
    m_pendingUserVerificationStart.reset();
#endif
    m_verificationFlowId.clear();
    m_verificationOtherUser.clear();
    m_verificationOtherDevice.clear();
    m_verificationTargetUserId.clear();
    m_verificationTargetDisplayName.clear();
    m_verificationOpId = 0;
    m_verificationIsSelf = false;
    m_verificationRole.clear();
    m_verificationAccountId.clear();
    m_verificationDirection.clear();
    m_verificationStartAttempt = 0;
    m_verificationCancelReason.clear();
    m_verificationFailureCategory.clear();
    m_verificationState.clear();
    m_verificationEmojis.clear();
    m_verificationDecimals.clear();
    clearVerificationQr();
    Q_EMIT verificationStateChanged();
    m_sessionTrustState = QStringLiteral("Unknown");
    m_ownVerificationState.clear();
    m_sessionDeviceId.clear();
    m_ownIdentityAvailable = false;
    m_crossSigningAvailable = false;
    m_ownDeviceKeyTimer.stop();
    const bool wasKeyFaultLatched = m_ownDeviceKeyWatch.broken();
    m_ownDeviceKeyWatch.reset();
    if (wasKeyFaultLatched)
        Q_EMIT encryptionIdentityBrokenChanged();
    m_roomKeyImportState.clear();
    m_roomKeyImportImported = 0;
    m_roomKeyImportTotal = 0;
    m_roomKeyImportAffected = 0;
    m_roomKeyImportMessage.clear();
    m_roomKeyImportRunning = false;
    m_roomKeyImportAffectedRoomIds.clear();
    Q_EMIT securityStateChanged();
    Q_EMIT roomKeyImportStateChanged();
    m_roomList->clearProfileCaches();
}

bool AppController::canEditOwnDisplayName() const
{
    return m_client && m_client->isLoggedIn()
           && m_client->supportsOwnProfileEditing();
}

int AppController::displayNameLength(const QString &name) const
{
    // Counts Unicode code points, the unit the Rust bound and the server use;
    // QString::size() would count an emoji's surrogate pair twice.
    int points = 0;
    for (qsizetype i = 0; i < name.size();) {
        const bool pair = name.at(i).isHighSurrogate() && i + 1 < name.size()
                          && name.at(i + 1).isLowSurrogate();
        i += pair ? 2 : 1;
        ++points;
    }
    return points;
}

QVariantList AppController::pollVoters(const QString &roomId,
                                       const QString &threadRootId,
                                       const QString &pollEventId) const
{
    return pollVoterRows(m_client.get(), roomId, threadRootId, pollEventId);
}

QVariantList AppController::pollVoterRows(MatrixClient *client,
                                          const QString &roomId,
                                          const QString &threadRootId,
                                          const QString &pollEventId)
{
    QVariantList out;
    if (!client || roomId.isEmpty() || pollEventId.isEmpty())
        return out;
    const QString lookup = threadRootId.isEmpty()
        ? roomId : MatrixClient::threadTimelineId(roomId, threadRootId);
    QStringList order;
    QStringList texts;
    bool found = false;
    bool ended = false;
    bool disclosed = false;
    for (const TimelineEvent &event : client->timeline(lookup)) {
        if (event.eventId != pollEventId || event.type != TimelineEvent::Poll)
            continue;
        found = true;
        ended = event.pollEnded;
        disclosed = event.pollKind == QLatin1String("disclosed");
        for (const PollAnswer &answer : event.pollAnswers) {
            order.append(answer.id);
            texts.append(answer.text);
        }
        break;
    }
    if (!found || !PollDecision::votersVisible(ended, disclosed))
        return out;
    const QVariantMap byAnswer = client->pollVoters(roomId, threadRootId, pollEventId);
    if (order.isEmpty()) {
        order = byAnswer.keys();
        order.sort();
    }
    for (int i = 0; i < order.size(); ++i) {
        const QString id = order.at(i);
        QVariantList voters;
        const QVariantList ids = byAnswer.value(id).toList();
        for (const QVariant &value : ids) {
            const QString userId = value.toString();
            voters.append(QVariantMap{
                {QStringLiteral("userId"), userId},
                {QStringLiteral("name"), client->displayNameFor(roomId, userId)},
            });
        }
        out.append(QVariantMap{
            {QStringLiteral("answerId"), id},
            {QStringLiteral("answerText"), i < texts.size() ? texts.at(i) : id},
            {QStringLiteral("voters"), voters},
        });
    }
    return out;
}

QString AppController::cachedOwnDisplayName() const
{
    if (!m_accounts || !m_client)
        return {};
    const QString uid = m_client->currentUserId();
    if (uid.isEmpty())
        return {};
    return m_accounts->account(uid)
        .value(QStringLiteral("displayName"))
        .toString();
}

QString AppController::ownDisplayNameUnavailableReason() const
{
    if (!m_client || !m_client->isLoggedIn())
        return tr("Not signed in.");
    if (!m_client->supportsOwnProfileEditing())
        return tr("This backend cannot change your display name.");
    return {};
}

bool AppController::canEditOwnAvatar() const
{
    return m_client && m_client->supportsOwnProfileEditing();
}

bool AppController::submitOwnAvatar(const QUrl &fileUrl)
{
    if (m_avatarOp != 0)
        return false;
    if (!canEditOwnAvatar()) {
        m_avatarError = tr("This account cannot change its picture here.");
        Q_EMIT ownAvatarStateChanged();
        return false;
    }
    const QString path = fileUrl.isLocalFile() ? fileUrl.toLocalFile()
                                               : QString{};
    if (path.isEmpty()) {
        m_avatarError = tr("That image could not be read.");
        Q_EMIT ownAvatarStateChanged();
        return false;
    }
    m_avatarOp = ++m_avatarOpCounter;
    m_avatarError.clear();
    Q_EMIT ownAvatarStateChanged();
    m_client->setOwnAvatar(path, m_avatarOp);
    return true;
}

bool AppController::clearOwnAvatar()
{
    if (m_avatarOp != 0)
        return false;
    if (!canEditOwnAvatar()) {
        m_avatarError = tr("This account cannot change its picture here.");
        Q_EMIT ownAvatarStateChanged();
        return false;
    }
    m_avatarOp = ++m_avatarOpCounter;
    m_avatarError.clear();
    Q_EMIT ownAvatarStateChanged();
    m_client->clearOwnAvatar(m_avatarOp);
    return true;
}

void AppController::dismissOwnAvatarError()
{
    if (m_avatarError.isEmpty())
        return;
    m_avatarError.clear();
    Q_EMIT ownAvatarStateChanged();
}

bool AppController::dispatchOwnDisplayName(const QString &name)
{
    m_displayNameOp = ++m_displayNameOpCounter;
    m_displayNameError.clear();
    Q_EMIT ownDisplayNameStateChanged();
    m_client->setOwnDisplayName(name, m_displayNameOp);
    return true;
}

bool AppController::submitOwnDisplayName(const QString &name)
{
    if (m_displayNameOp != 0)
        return false;
    const QString unavailable = ownDisplayNameUnavailableReason();
    if (!unavailable.isEmpty()) {
        m_displayNameError = unavailable;
        Q_EMIT ownDisplayNameStateChanged();
        return false;
    }
    const QString wanted = name.trimmed();
    if (wanted.isEmpty()) {
        m_displayNameError =
            tr("Enter a name, or use Clear to remove your display name.");
        Q_EMIT ownDisplayNameStateChanged();
        return false;
    }
    if (displayNameLength(wanted) > ownDisplayNameMaxLength()) {
        m_displayNameError = tr("Display names are limited to %1 characters.")
                                 .arg(ownDisplayNameMaxLength());
        Q_EMIT ownDisplayNameStateChanged();
        return false;
    }
    if (wanted == cachedOwnDisplayName()) {
        if (!m_displayNameError.isEmpty()) {
            m_displayNameError.clear();
            Q_EMIT ownDisplayNameStateChanged();
        }
        return false;
    }
    return dispatchOwnDisplayName(wanted);
}

bool AppController::clearOwnDisplayName()
{
    if (m_displayNameOp != 0)
        return false;
    const QString unavailable = ownDisplayNameUnavailableReason();
    if (!unavailable.isEmpty()) {
        m_displayNameError = unavailable;
        Q_EMIT ownDisplayNameStateChanged();
        return false;
    }
    return dispatchOwnDisplayName(QString{});
}

void AppController::retireOwnDisplayNameWrite()
{
    if (m_displayNameOp == 0 && m_displayNameError.isEmpty())
        return;
    m_displayNameOp = 0;
    m_displayNameError.clear();
    Q_EMIT ownDisplayNameStateChanged();
}

void AppController::retireOwnAvatarWrite()
{
    if (m_avatarOp == 0 && m_avatarError.isEmpty())
        return;
    m_avatarOp = 0;
    m_avatarError.clear();
    Q_EMIT ownAvatarStateChanged();
}

void AppController::dismissOwnDisplayNameError()
{
    if (m_displayNameError.isEmpty())
        return;
    m_displayNameError.clear();
    Q_EMIT ownDisplayNameStateChanged();
}

void AppController::endRevokedSession(const QString &userId)
{
    const QString running = m_client->currentUserId();
    if (!m_client->isLoggedIn() || userId.isEmpty() || userId != running)
        return;
    qCInfo(lcApp) << "session revoked by the server — ending it locally"
                  << "slug=" << matrix::app_data::safeUserSlug(running)
                  << "screen=" << int(m_currentScreen);
    if (m_groupCall)
        m_groupCall->leave();
    setCurrentRoomId(QString{});
    m_roomHistory.clear();
    m_roomTabs->endAccount();
    m_lastThreadRoom.clear();
    m_workspaceRestoreRoom.clear();
    m_workspaceJumpPending = false;
    m_workspaceJumpIssued = false;
    noteWorkspaceReadHold(false);
    m_roomInfo->setRoomId(QString{});
    primaryPane()->composer()->setRoomId({});
    // A local end only: no server logout (the server already ended it), and
    // the record, token, crypto store and every per-account file stay.
    m_revokedDetach = true;
    const bool detached = m_client->detachSession();
    m_revokedDetach = false;
    if (!detached) {
        qCWarning(lcApp) << "revoked session not detached: a sign-out is "
                            "still in flight";
        return;
    }
    if (m_addAccountReturnTo == running)
        m_addAccountReturnTo.clear();
    Q_EMIT errorReported(QString{});
    setCurrentScreen(LoginScreen);
    Q_EMIT loggedInChanged();
}

void AppController::processInviteNotices()
{
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    for (const QString &roomId : m_inviteNotices.takeResolved(now)) {
        m_activity->inviteResolved(roomId);
        m_notifications->closeRoomNotifications(roomId);
    }
    const bool rulesKnown = m_pushRules && m_pushRules->loaded();
    const int inviteRule = m_pushRules ? m_pushRules->eventInvites() : -1;
    const bool allowed = notices::inviteNoticeAllowed(
        m_settings->notificationsEnabled(), rulesKnown,
        m_pushRules && m_pushRules->masterMute(), inviteRule);
    for (const QString &roomId : m_inviteNotices.takeDue(now)) {
        const RoomInfo room = m_client->roomInfo(roomId);
        if (room.membership != RoomInfo::Invited
            || !NotificationManager::shouldNotifyInvite(true, false, allowed))
            continue;
        const int preview = noticePreviewFor(room.id);
        const QString inviter = room.inviterUserId.isEmpty()
            ? QString()
            : CallController::presentableCallerName(room.inviterUserId,
                                                    room.inviterDisplayName);
        m_notifications->showGeneric(
            tr("Room invitation"),
            notices::inviteBody(preview, inviter, room.name, room.isDirect),
            room.id,
            notices::showsInviteAvatar(preview,
                                       m_accountPrefs->inviteAvatarsAllowed())
                ? m_roomList->findRoom(room.id)
                      .value(QStringLiteral("avatarUrl")).toString()
                : QString(),
            notices::inviteSound(m_settings->notificationSound(), rulesKnown,
                                 inviteRule));
    }
    const qint64 wait = m_inviteNotices.nextDueInMs(now);
    if (wait < 0)
        m_inviteNoticeTimer.stop();
    else
        m_inviteNoticeTimer.start(int(std::min<qint64>(wait, 60000)));
}

void AppController::switchToAccount(const QString &userId)
{
    switchToAccountImpl(userId, nullptr);
}

void AppController::switchToAccountImpl(const QString &userId,
                                        const ParkedOpen *action)
{
    const QString target = userId.trimmed();
    if (target.isEmpty())
        return;
    if (m_pendingMatrixLink
        && (m_pendingMatrixLink->choosing
            || m_pendingMatrixLink->userId != target))
        clearPendingMatrixLink();
    lightning::switchtrace::noteIntent(target);
    if (m_accountSwitching) {
        if (action)
            m_queuedAccountAction = *action;
        else
            m_queuedAccountAction.reset();
        m_queuedSwitchTarget = target;
        qCInfo(lcApp) << "account switch queued behind the running one"
                      << "to=" << matrix::app_data::safeUserSlug(target);
        return;
    }
    // A sign-out waiting for its call to be left acts on the client's
    // current session when it runs: switching now would sign out, and delete
    // the store of, the account switched to.
    if (m_auth->logoutPending()) {
        qCInfo(lcApp) << "account switch refused: a sign-out is in progress";
        return;
    }
    if (target == m_settings->activeAccountUserId() && m_client->isLoggedIn())
        return;
    if (!m_settings->hasSavedAccount(target)) {
        Q_EMIT errorReported(tr("That account is not signed in on this device."));
        return;
    }
    retireMatrixLinkNavigation();
    if (m_sessionPool
        && beginLiveAccountSwitch(target, action ? action->request : 0))
        return;
    const bool adopting = std::exchange(m_adoptTarget, QString{}) == target
        && m_sessionPool && m_client->supportsLiveAdoption()
        && m_sessionPool->canAdopt(target);
    namespace trace = lightning::switchtrace;
    if (trace::enabled())
        trace::begin(m_settings->activeAccountUserId(), target,
                     adopting ? trace::Path::Adopt : trace::Path::Cold);
    const SignInState signIn = adopting ? SignInState::Usable : [&] {
        const trace::StepScope traceS1(trace::Step::S1);
        return signInStateFor(target);
    }();
    if (signIn != SignInState::Usable)
        trace::finish(trace::Outcome::Refused);
    switch (signIn) {
    case SignInState::Usable:
        break;
    case SignInState::Gone:
        Q_EMIT errorReported(
            tr("That account's sign-in has expired. Sign in to it again."));
        return;
    case SignInState::KeyringLost:
        // Not "expired": the server session is most likely alive. The login
        // screen's card explains, and a password sign-in continues as the
        // same device (RustSdkMatrixClient::login()), keeping its keys.
        if (!m_client->isLoggedIn())
            noteKeyringLostSession(target);
        Q_EMIT errorReported(
            tr("Your system keyring no longer returns that account's saved "
               "sign-in. Nothing was deleted: sign in to it again to continue "
               "on this device."));
        return;
    case SignInState::Unreadable:
        Q_EMIT errorReported(
            tr("Lightning can't read this device's saved sign-ins right now — "
               "the system keyring is locked or unavailable. Unlock it and "
               "try again."));
        return;
    }

    qCInfo(lcApp) << "account switch begin"
                  << "from=" << matrix::app_data::safeUserSlug(
                         m_settings->activeAccountUserId())
                  << "to=" << matrix::app_data::safeUserSlug(target);
    setAccountSwitching(true);
    m_switchFallbackUserId =
        m_client->isLoggedIn() ? m_settings->activeAccountUserId() : QString{};
    ++m_paneLifecycleGeneration;
    if (m_workspaces) {
        m_workspaces->flushNow();
        m_workspaces->clearForAccountSwitch();
    }

    trace::stepBegin(trace::Step::S2);
    if (m_groupCall)
        m_groupCall->leave();
    if (m_roomTabs) {
        if (!m_currentRoomId.isEmpty())
            m_roomTabs->captureAnchor(m_currentRoomId);
        m_roomTabs->saveNow();
    }

    setCurrentRoomId(QString{});
    m_roomInfo->setRoomId(QString{});
    trace::stepEnd(trace::Step::S2);

    bool withdrewForSwitch = false;
    if (m_presence)
        m_presence->withdrawActivityLine(&withdrewForSwitch);

    trace::stepBegin(trace::Step::S3);
    const bool detachRefused =
        m_client->isLoggedIn() && !m_client->detachSession();
    trace::stepEnd(trace::Step::S3);
    if (detachRefused) {
        if (m_presence && withdrewForSwitch)
            m_presence->restoreActivityLine();
        trace::finish(trace::Outcome::Refused);
        m_switchFallbackUserId.clear();
        setAccountSwitching(false);
        Q_EMIT errorReported(tr("Could not switch accounts right now. If a "
                                "sign-out is in progress, try again in a "
                                "moment."));
        return;
    }
    if (m_groupCall)
        m_groupCall->abandonOutstandingMembershipWrites();

    std::optional<lightning::accounts::LiveSessionTicket> adoption;
    if (m_sessionPool && adopting)
        adoption = m_sessionPool->takeForAdoption(target);
    // Adoption moves the epoch, as a release does (onLiveSwitchReleased).
    if (adoption && m_parkedOpen && m_parkedOpen->userId == target)
        m_parkedOpen->epoch = m_sessionPool->epochFor(target);

    trace::stepBegin(trace::Step::S4);
    m_settings->setActiveAccountUserId(target);
    trace::stepEnd(trace::Step::S4);
    if (m_recoveryCenter)
        m_recoveryCenter->resetForAccount(m_settings->activeAccountUserId());
    clearCrossAccountCaches();
    if (m_shortcuts)
        m_shortcuts->reload();
    if (m_mediaVisibility)
        m_mediaVisibility->reloadForAccount();
    bool adopted = false;
    if (m_sessionPool && adoption) {
        noteLiveAccountsStep(QStringLiteral("switch:adopt"), target);
        adopted = m_client->adoptLiveSession(*adoption);
        if (!adopted)
            noteLiveAccountsStep(QStringLiteral("switch:adopt-fallback"), target);
    } else if (m_sessionPool && adopting) {
        noteLiveAccountsStep(QStringLiteral("switch:adopt-refused"), target);
    }
    if (!adopted && !m_client->restoreSession()) {
        qCWarning(lcApp) << "account switch restore failed"
                         << "slug=" << matrix::app_data::safeUserSlug(target);
        failAccountSwitch(tr("Could not activate the selected account."));
        return;
    }
}

AppController::SignInState
AppController::signInStateFor(const QString &userId) const
{
    // The mock backend holds no real credentials — its accounts restore from
    // the registry — so classifying one by a token read would report every
    // mock account as signed out.
    if (m_backend == MockBackend)
        return SignInState::Usable;
    if (m_settings && !m_settings->accessTokenFor(userId).isEmpty())
        return SignInState::Usable;
    if (m_accounts && m_accounts->needsSignIn(userId)) {
        return m_settings->secretsWrittenHereForRecordedDevice(userId)
                   ? SignInState::KeyringLost
                   : SignInState::Gone;
    }
    return SignInState::Unreadable;
}

void AppController::failAccountSwitch(const QString &message)
{
    if (m_sessionPool)
        cancelParkedOpenFor(m_settings->activeAccountUserId());
    lightning::switchtrace::finish(lightning::switchtrace::Outcome::Failed);
    const QString fallback = m_switchFallbackUserId;
    m_switchFallbackUserId.clear();
    if (!message.isEmpty())
        Q_EMIT errorReported(message);
    if (!fallback.isEmpty() && m_settings->hasSavedAccount(fallback)) {
        qCInfo(lcApp) << "account switch falling back"
                      << "slug=" << matrix::app_data::safeUserSlug(fallback);
        if (m_sessionPool && m_sessionPool->holdsSignIn(fallback)) {
            noteLiveAccountsStep(QStringLiteral("switch:fallback-release"),
                                 fallback);
            m_liveFallbackTarget = fallback;
            QPointer<AppController> self(this);
            m_liveFallbackTicket = m_sessionPool->releaseForForeground(
                fallback,
                [self, fallback](
                    lightning::accounts::SessionPool::ReleaseResult result) {
                    if (self)
                        self->finishFallbackRelease(fallback, int(result));
                });
            return;
        }
        m_settings->setActiveAccountUserId(fallback);
        if (m_recoveryCenter)
            m_recoveryCenter->resetForAccount(m_settings->activeAccountUserId());
        clearCrossAccountCaches();
        if (m_client->restoreSession())
            return;
    }
    setAccountSwitching(false);
    setCurrentScreen(LoginScreen);
    Q_EMIT loggedInChanged();
}

void AppController::signOutAccountResidue(const QString &userId)
{
    if (m_accountAvatars) {
        const bool existed = m_accountAvatars->hasStored(userId);
        const bool removed = existed && m_accountAvatars->forget(userId);
        if (existed && !removed) {
            qCWarning(lcApp) << "account avatar sign-out cleanup FAILED slug="
                             << matrix::app_data::safeUserSlug(userId);
        } else {
            qCInfo(lcApp) << "account avatar sign-out cleanup"
                          << "slug=" << matrix::app_data::safeUserSlug(userId)
                          << "outcome=" << (removed ? "deleted" : "absent");
        }
    }
    QStringList roots{accountRootFor(userId)};
    const QString canonical = matrix::app_data::accountRoot(userId);
    if (!roots.contains(canonical))
        roots.append(canonical);
    for (const QString &root : std::as_const(roots)) {
        if (root.isEmpty())
            continue;
        const auto outcome = matrix::app_data::removeAccountRootIfEmpty(root);
        if (outcome == matrix::app_data::EmptyDirRemoval::Failed) {
            qCWarning(lcApp) << "account directory sign-out cleanup FAILED slug="
                             << matrix::app_data::safeUserSlug(userId);
        } else {
            qCInfo(lcApp) << "account directory sign-out cleanup"
                          << "slug=" << matrix::app_data::safeUserSlug(userId)
                          << "outcome="
                          << matrix::app_data::emptyDirRemovalName(outcome);
        }
    }
}

QString AppController::accountRootFor(const QString &userId) const
{
    matrix::app_data::AccountIdentity identity;
    if (m_settings->resolveSavedIdentity(userId, &identity))
        return identity.accountRoot;
    if (userId == m_lastSessionUserId && !m_sessionAccountRoot.isEmpty())
        return m_sessionAccountRoot;
    return resolveRemovalIdentity(userId, &identity)
        ? identity.accountRoot
        : matrix::app_data::accountRoot(userId);
}

// The root derived from the user id, where these files used to live; empty
// when it is the recorded root or another saved account's recorded root.
QString AppController::legacyAccountRoot(const QString &userId,
                                         const QString &recordedRoot) const
{
    const QString derived = matrix::app_data::accountRoot(userId);
    if (derived.isEmpty() || recordedRoot.isEmpty() || derived == recordedRoot
        || m_settings->isRecordedRootOfAnotherAccount(userId, derived))
        return {};
    return derived;
}

void AppController::refreshQuietHours()
{
    const auto schedule = quietScheduleOf(*m_settings);
    if (schedule.enabled && !m_quietHoursTimer.isActive())
        m_quietHoursTimer.start();
    else if (!schedule.enabled)
        m_quietHoursTimer.stop();
    const bool active =
        quiethours::activeAt(schedule, QDateTime::currentDateTime());
    if (active == m_quietHoursActive)
        return;
    m_quietHoursActive = active;
    Q_EMIT quietHoursActiveChanged();
    if (!active)
        m_notifications->releaseHeld(QStringLiteral("quiet"));
}

namespace {
using AccountFileFn = QString (*)(const QString &);
constexpr AccountFileFn kAccountFiles[] = {
    &matrix::app_data::bridgeLabelsFile,
    &matrix::app_data::starredGifsDir,
    &matrix::app_data::scrollPositionsFile,
    &matrix::app_data::personalBackgroundsDir,
    &matrix::app_data::remindersFile,
    &matrix::app_data::messageExpiryFile,
    &matrix::app_data::followUpsFile,
    &matrix::app_data::savedSearchesFile,
    &matrix::app_data::savedMessageMetaFile,
    &matrix::app_data::meetingNotesFile,
    &matrix::app_data::mediaBookmarksFile,
    &matrix::app_data::roomKnowledgeFile,
    &matrix::app_data::readingShelfFile,
    &matrix::app_data::automationRulesFile,
};
}

void AppController::adoptLegacyAccountFiles(const QString &userId,
                                            const QString &root)
{
    const QString legacy = legacyAccountRoot(userId, root);
    if (legacy.isEmpty())
        return;
    for (const AccountFileFn path : kAccountFiles) {
        const auto outcome =
            matrix::app_data::adoptLegacyEntry(path(legacy), path(root));
        if (outcome == matrix::app_data::LegacyMove::Absent)
            continue;
        qCInfo(lcApp) << "account file moved to the recorded root"
                      << "slug=" << matrix::app_data::safeUserSlug(userId)
                      << "outcome=" << matrix::app_data::legacyMoveName(outcome);
    }
}

void AppController::removeSignedOutAccountFiles(const QString &userId)
{
    m_gif->closeStarredStore(); // never delete a directory still "open"
    m_reminders->close();
    m_messageExpiry->close();
    m_followUps->close();
    m_messageSearch->closeSavedSearches();
    m_savedMessages->closeMetaStore();
    m_meetingNotes->close();
    m_roomKnowledge->close();
    m_playback->closeMediaBookmarks();
    m_automation->close();
    m_savedMessages->setReadStatePath({});
    const QString recorded = accountRootFor(userId);
    int deleted = 0;
    int failed = 0;
    for (const QString &root :
         {recorded, legacyAccountRoot(userId, recorded)}) {
        if (root.isEmpty())
            continue;
        for (const AccountFileFn path : kAccountFiles) {
            const QString target = path(root);
            const QFileInfo info(target);
            const bool existed = info.exists() || info.isSymLink();
            bool removed = true;
            if (path == &matrix::app_data::bridgeLabelsFile) {
                removed = BridgeLabelStore::removeStore(target);
            } else if (path == &matrix::app_data::messageExpiryFile) {
                // A scoped removal never recurses into this path.
                switch (MessageExpiryStore::removeStore(root, target)) {
                case StoreRemoval::Deleted:
                    ++deleted;
                    continue;
                case StoreRemoval::Absent:
                    continue;
                case StoreRemoval::Refused:
                case StoreRemoval::Failed:
                    ++failed;
                    continue;
                }
            } else if (!existed) {
                continue;
            } else if (info.isDir() && !info.isSymLink()) {
                removed = QDir(target).removeRecursively();
            } else {
                removed = QFile::remove(target);
            }
            if (!removed)
                ++failed;
            else if (existed)
                ++deleted;
        }
    }
    if (failed > 0) {
        qCWarning(lcApp) << "account files sign-out cleanup FAILED slug="
                         << matrix::app_data::safeUserSlug(userId)
                         << "failed=" << failed;
    } else {
        qCInfo(lcApp) << "account files sign-out cleanup"
                      << "slug=" << matrix::app_data::safeUserSlug(userId)
                      << "outcome=" << (deleted > 0 ? "deleted" : "absent")
                      << "count=" << deleted;
    }
}

bool AppController::resolveRemovalIdentity(
    const QString &userId, matrix::app_data::AccountIdentity *identity) const
{
    if (!identity)
        return false;
    *identity = {};
    // Resolve from the saved record, which binds the store slug this account
    // actually uses; re-deriving it from the user id could miss a divergent
    // store and leave keys on disk while reporting success.
    if (m_settings->resolveSavedIdentity(userId, identity))
        return true;
    const QString hs = m_settings->accountRecord(userId)
                           .value(QStringLiteral("homeserver")).toString();
    return matrix::app_data::resolveAccountIdentity(hs, userId, identity);
}

bool AppController::removeAccountLocalState(
    const matrix::app_data::AccountIdentity &identity, bool *refused,
    const QString &keyringBackend)
{
    // Retiring a Rust client is asynchronous, so its SQLite store may still be
    // open. Wait for the close before deleting, or key material can survive a
    // removal that reports success.
#ifdef ENABLE_RUST_SDK_BACKEND
    RustSdkMatrixClient::waitForRustRetirement(
        RustSdkMatrixClient::kStoreCloseBudgetMs);
#endif
    return removeAccountLocalStateFiles(identity, refused, keyringBackend);
}

bool AppController::removeAccountLocalStateFiles(
    const matrix::app_data::AccountIdentity &identity, bool *refused,
    const QString &keyringBackend)
{
    if (refused)
        *refused = false;
    if (!identity.rustStorePath.isEmpty()) {
        const auto verdict =
            lightning::accounts::StoreOwnershipRegistry::process()
                .claimForDeletion(identity.rustStorePath);
        using Verdict = std::remove_cv_t<decltype(verdict)>;
        if (verdict != Verdict::Granted) {
            qCWarning(lcApp) << "removing account local state REFUSED: its store"
                             << "is still in use slug=" << identity.slug
                             << "verdict="
                             << lightning::accounts::StoreOwnershipRegistry::
                                    verdictName(verdict);
            if (refused)
                *refused = true;
            return false;
        }
    }
    // The claim is granted: write the replay journal before the first delete,
    // so a failure from here on still names the store and keyring to finish.
    if (m_settings)
        m_settings->recordPendingSignOut(identity, keyringBackend, true);
    const QString expiryFile =
        matrix::app_data::messageExpiryFile(identity.accountRoot);
    if (m_messageExpiry && m_messageExpiry->filePath() == expiryFile)
        m_messageExpiry->close();
    const StoreRemoval expiryOutcome =
        MessageExpiryStore::removeStore(identity.accountRoot, expiryFile);
    if (expiryOutcome == StoreRemoval::Refused
        || expiryOutcome == StoreRemoval::Failed) {
        qCWarning(lcApp) << "removing account remove-later store FAILED"
                         << "slug=" << identity.slug
                         << "outcome="
                         << (expiryOutcome == StoreRemoval::Refused
                                 ? "refused"
                                 : "failed");
        if (refused)
            *refused = true;
        return false;
    }
    const auto removed = matrix::app_data::removeAccountRustState(identity);
    if (m_accountAvatars)
        m_accountAvatars->forget(identity.userId);

    const QString starredDir =
        matrix::app_data::starredGifsDir(identity.accountRoot);
    if (m_gif->starredStore()->currentDirectory() == starredDir)
        m_gif->closeStarredStore();
    const QString bridgeFile =
        matrix::app_data::bridgeLabelsFile(identity.accountRoot);
    if (!bridgeFile.isEmpty() && m_bridgeLabels.filePath() == bridgeFile) {
        m_bridgeSaveTimer.stop();
        m_bridgeLabels.close();
    }
    if (m_reminders->filePath()
        == matrix::app_data::remindersFile(identity.accountRoot))
        m_reminders->close();
    if (m_followUps->filePath()
        == matrix::app_data::followUpsFile(identity.accountRoot))
        m_followUps->close();
    if (m_messageSearch->savedSearchesPath()
        == matrix::app_data::savedSearchesFile(identity.accountRoot))
        m_messageSearch->closeSavedSearches();
    if (m_savedMessages->metaStorePath()
        == matrix::app_data::savedMessageMetaFile(identity.accountRoot))
        m_savedMessages->closeMetaStore();
    if (m_meetingNotes->filePath()
        == matrix::app_data::meetingNotesFile(identity.accountRoot))
        m_meetingNotes->close();
    if (m_playback->mediaBookmarksPath()
        == matrix::app_data::mediaBookmarksFile(identity.accountRoot))
        m_playback->closeMediaBookmarks();
    if (m_roomKnowledge->filePath()
        == matrix::app_data::roomKnowledgeFile(identity.accountRoot))
        m_roomKnowledge->close();
    if (!BridgeLabelStore::removeStore(bridgeFile)) {
        qCWarning(lcApp) << "removing account bridge badge store FAILED"
                         << "slug=" << identity.slug;
    }
    const auto starredOutcome = matrix::app_data::removeAppDataDir(starredDir);
    if (starredOutcome == matrix::app_data::DirRemoval::Failed) {
        qCWarning(lcApp) << "removing account starred-GIF store FAILED"
                         << "slug=" << identity.slug;
    } else {
        qCInfo(lcApp) << "removed account starred-GIF store"
                      << "slug=" << identity.slug
                      << "outcome="
                      << (starredOutcome
                                  == matrix::app_data::DirRemoval::Deleted
                              ? "deleted"
                              : "absent");
    }

    // A divergent store slug means two directories: the recorded one holding
    // the SDK store and the canonical one where CacheStore::openFor() puts
    // cache.sqlite. Both must go, but never a root another account owns.
    QStringList roots;
    const auto addRoot = [&](const QString &root) {
        if (root.isEmpty() || roots.contains(root))
            return;
        if (m_settings->isRecordedRootOfAnotherAccount(identity.userId, root))
            return;
        roots.append(root);
    };
    addRoot(identity.accountRoot);
    addRoot(matrix::app_data::accountRoot(identity.userId));
    int rootsDeleted = 0;
    int rootsFailed = 0;
    if (!m_accountRootCleanupFailureForTest) {
        for (const QString &root : roots) {
            switch (matrix::app_data::removeAppDataDir(root)) {
            case matrix::app_data::DirRemoval::Deleted: ++rootsDeleted; break;
            case matrix::app_data::DirRemoval::Absent: break;
            case matrix::app_data::DirRemoval::Failed: ++rootsFailed; break;
            }
        }
    } else {
        rootsFailed = roots.size();
    }
    // Absent, deleted and failed are distinct outcomes; a failure leaves the
    // account's data on disk after the user asked for it to be gone.
    if (rootsFailed > 0) {
        qCWarning(lcApp) << "removing account local state FAILED for"
                         << rootsFailed << "root(s)"
                         << "slug=" << identity.slug;
    }
    qCInfo(lcApp) << "removed account local state"
                  << "slug=" << identity.slug
                  << "roots=" << roots.size()
                  << "roots_deleted=" << rootsDeleted
                  << "roots_failed=" << rootsFailed
                  << "rust_removed_anything=" << removed.removedAnything()
                  << "rust_deleted=" << removed.deleted
                  << "failed=" << removed.failed;
    return rootsFailed == 0 && removed.failed == 0;
}

void AppController::recordPendingRemovalIdentity(
    const matrix::app_data::AccountIdentity &identity)
{
    if (!m_settings || !identity.isValid())
        return;
    if (m_appLock && (m_appLock->resetInProgress()
                      || m_appLock->hasPendingCleanup(identity.userId))) {
        m_settings->recordAppLockCleanupIdentity(identity);
    }
}

bool AppController::retryPendingRemovalCleanup(const QString &userId)
{
    if (!m_settings || userId.isEmpty() || !m_accounts)
        return false;
    matrix::app_data::AccountIdentity identity;
    bool resolved = false;
    for (const auto &candidate : m_settings->appLockCleanupIdentities()) {
        if (candidate.userId == userId) {
            identity = candidate;
            resolved = true;
            break;
        }
    }
    if (!resolved) {
        for (const auto &candidate : m_settings->pendingSignOuts()) {
            if (candidate.userId == userId) {
                identity = candidate;
                resolved = true;
                break;
            }
        }
    }
    if (!resolved && m_removalRetryIdentity.isValid()
        && m_removalRetryIdentity.userId == userId) {
        identity = m_removalRetryIdentity;
        resolved = true;
    }
    if (!resolved)
        return false;

    QString backend = m_settings->appLockCleanupBackend(userId);
    if (backend.isEmpty())
        backend = m_settings->pendingSignOutBackend(userId);
    bool refused = false;
    const bool filesOk = removeAccountLocalState(identity, &refused, backend)
        && !refused;
    const bool credentialsOk = m_accounts->removeAccount(userId, backend);
    if (filesOk && credentialsOk) {
        m_settings->clearPendingSignOut(userId);
        if (m_removalRetryIdentity.userId == userId) {
            m_removalRetryIdentity = {};
            m_removalLeftovers.clear();
            clearLocalSessionFailure();
        }
        // Keep the lock-owned identity until the controller has recorded the
        // outcome; a crash before that acknowledgement can still confirm it.
        QMetaObject::invokeMethod(this, [this, userId] {
            if (!m_appLock || !m_appLock->hasPendingCleanup(userId))
                m_settings->clearAppLockCleanupIdentity(userId);
        }, Qt::QueuedConnection);
        return true;
    }
    m_removalRetryIdentity = identity;
    m_removalLeftovers = accountRemovalLeftoversFor(identity);
    setLocalSessionFailure(QStringLiteral("removal_incomplete"), userId,
                           identity.homeserver);
    Q_EMIT localSessionFailureChanged();
    return false;
}

void AppController::finishPendingBackendRemoval(bool ok)
{
    const QString target = m_pendingRemovalUserId;
    const matrix::app_data::AccountIdentity identity = m_pendingRemovalIdentity;
    const bool resolved = m_pendingRemovalResolved;
    const QString keyringBackend = m_pendingRemovalKeyringBackend;
    m_pendingRemovalUserId.clear();
    m_pendingRemovalIdentity = {};
    m_pendingRemovalResolved = false;
    m_pendingRemovalAwaitBackendCleanup = false;
    m_pendingRemovalKeyringBackend.clear();
    bool cleanupOk = ok;
    bool refused = false;
    // The backend owns the Rust store and the credentials; finish the guarded
    // account-root remainder here, without touching the secrets a second time.
    if (cleanupOk && resolved) {
        cleanupOk = removeAccountLocalStateFiles(identity, &refused,
                                                keyringBackend)
            && !refused;
    }
    if (refused)
        m_settings->clearPendingSignOut(target);
    if (m_appLock)
        m_appLock->accountRemovalFinished(target, cleanupOk, !cleanupOk);
    if (cleanupOk) {
        m_settings->clearPendingSignOut(target);
        m_settings->clearAppLockCleanupIdentity(target);
    }
}

void AppController::removeAccount(const QString &userId)
{
    const QString target = userId.trimmed();
    if (m_pendingMatrixLink
        && (m_pendingMatrixLink->choosing
            || m_pendingMatrixLink->userId == target))
        clearPendingMatrixLink();
    if (!target.isEmpty() && target == m_queuedSwitchTarget)
        clearQueuedAccountSwitch("removed-target");
    if (target.isEmpty() || m_accountSwitching) {
        if (!target.isEmpty() && m_appLock)
            m_appLock->accountRemovalFinished(target, false);
        return;
    }
    if (m_auth->logoutPending()) {
        qCInfo(lcApp) << "removal refused: a sign-out is in progress";
        if (m_appLock)
            m_appLock->accountRemovalFinished(target, false);
        return;
    }
    if (!m_settings->hasSavedAccount(target)) {
        if (m_appLock)
            m_appLock->accountRemovalFinished(target, false);
        return;
    }
    if (m_matrixLinkNavigation && m_matrixLinkNavigation->userId == target)
        retireMatrixLinkNavigation();
    if (primaryPane()->pagination())
        primaryPane()->pagination()->forgetAccount(target);
    if (m_stickers)
        m_stickers->forgetAccount(target);
    if (m_sessionPool && target != m_settings->activeAccountUserId()) {
        removeLiveBackgroundAccount(target);
        return;
    }
    // Its sign-in is in a keyring that cannot be read now: removing the
    // account would delete the record and leave a live token in the keyring,
    // with nothing left that could ever remove it. A signed-in account reads
    // its token, so this never blocks the ordinary sign-out. Only while a
    // store exists and says it cannot answer: with no secret store wired at
    // all (never in production) there is no keyring to leave anything in.
    if (m_settings->secretStore()
        && m_settings->accessTokenFor(target).isEmpty()
        && m_settings->secretBackendUnavailable()) {
        qCWarning(lcApp) << "removal refused: the secret store cannot be read"
                         << "slug=" << matrix::app_data::safeUserSlug(target);
        Q_EMIT errorReported(
            tr("This account can't be removed while the system keyring can't "
               "be read: its saved sign-in is there and would be left behind. "
               "Unlock the keyring, or start it, and try again."));
        if (m_appLock)
            m_appLock->accountRemovalFinished(target, false);
        return;
    }

    if (m_sessionPool) {
        noteLiveAccountsStep(QStringLiteral("removal:not-live"), target);
        cancelParkedOpenFor(target);
        m_notifications->clearPendingFor(target);
        m_accountActivity->removeAccount(target);
    }
    const bool isActive = target == m_settings->activeAccountUserId();
    if (isActive && m_client->isLoggedIn()) {
        matrix::app_data::AccountIdentity identity;
        m_pendingRemovalResolved = resolveRemovalIdentity(target, &identity);
        m_pendingRemovalIdentity = identity;
        m_pendingRemovalUserId = target;
        m_pendingRemovalKeyringBackend =
            m_settings->keyringBackendFor(target);
#ifdef ENABLE_RUST_SDK_BACKEND
        m_pendingRemovalAwaitBackendCleanup =
            qobject_cast<RustSdkMatrixClient *>(m_client.get()) != nullptr;
#else
        m_pendingRemovalAwaitBackendCleanup = false;
#endif
        if (m_pendingRemovalResolved) {
            recordPendingRemovalIdentity(identity);
            // One journal for the whole removal: the backend keeps it through
            // sign-out and the controller keeps it through root cleanup.
            m_settings->recordPendingSignOut(
                identity, m_pendingRemovalKeyringBackend, true);
        } else {
            qCWarning(lcApp) << "removal could not resolve an account layout"
                             << "slug=" << matrix::app_data::safeUserSlug(target);
        }
        m_auth->logout();
        if (!m_pendingRemovalResolved) {
            // The Rust backend resolves and records the store it actually
            // opened; keep that authoritative identity for the lock retry.
            for (const auto &recorded : m_settings->pendingSignOuts()) {
                if (recorded.userId == target) {
                    if (m_appLock && (m_appLock->resetInProgress()
                                      || m_appLock->hasPendingCleanup(target)))
                        m_settings->recordAppLockCleanupIdentity(recorded);
                    break;
                }
            }
        }
        return;
    }

    matrix::app_data::AccountIdentity identity;
    bool filesRemoved = false;
    bool cleanupOk = false;
    if (resolveRemovalIdentity(target, &identity)) {
        recordPendingRemovalIdentity(identity);
        bool refused = false;
        filesRemoved = removeAccountLocalState(identity, &refused);
        cleanupOk = filesRemoved && !refused;
        if (refused) {
            // A refused store is not an authorised interrupted sign-out:
            // drop the replay journal, keep the record and the lock identity.
            m_settings->clearPendingSignOut(target);
            if (m_sessionPool) {
                noteLiveAccountsStep(QStringLiteral("removal:refused"), target);
                reopenLiveAccountActivity(target);
            }
            Q_EMIT errorReported(
                tr("Removal did not finish: the account's data is still in "
                   "use. Nothing was deleted."));
            if (m_appLock)
                m_appLock->accountRemovalFinished(target, false);
            return;
        }
    } else {
        qCWarning(lcApp) << "removal could not resolve an account layout"
                         << "slug=" << matrix::app_data::safeUserSlug(target);
    }
    const bool credentialsOk = m_accounts->removeAccount(target);
    cleanupOk = cleanupOk && credentialsOk;
    if (m_appLock)
        m_appLock->accountRemovalFinished(target, cleanupOk, !cleanupOk);
    if (cleanupOk) {
        m_settings->clearPendingSignOut(target);
        m_settings->clearAppLockCleanupIdentity(target);
    }
    if (isActive) {
        if (m_recoveryCenter)
            m_recoveryCenter->resetForAccount(QString());
        m_lastSessionUserId.clear();
        m_sessionAccountRoot.clear();
        refreshTrayAccountLabel();
        setConnectionStatus(tr("Not connected"));
    }
    if (m_localSessionFailureUserId == target && !m_settings->hasSavedAccount(target)) {
        setLocalRustResetRequired(false);
        m_auth->clearLastError();
        if (cleanupOk) {
            m_removalRetryIdentity = {};
            m_removalLeftovers.clear();
            clearLocalSessionFailure();
        } else if (identity.isValid()) {
            m_removalRetryIdentity = identity;
            m_removalLeftovers = accountRemovalLeftoversFor(identity);
            setLocalSessionFailure(QStringLiteral("removal_incomplete"), target,
                                   identity.homeserver);
            Q_EMIT localSessionFailureChanged();
        }
    }
}

QStringList AppController::accountRemovalLeftoversFor(
    const matrix::app_data::AccountIdentity &identity) const
{
    QStringList found;
    for (const auto &artefact :
         matrix::app_data::accountCleanupInventory(identity)) {
        if (artefact.exists && !found.contains(artefact.path))
            found.append(artefact.path);
    }
    QStringList out;
    for (const QString &path : found) {
        bool hasChild = false;
        for (const QString &other : found) {
            if (other.startsWith(path + QLatin1Char('/'))) {
                hasChild = true;
                break;
            }
        }
        if (!hasChild)
            out.append(path);
    }
    for (const QString &path : { identity.rustStorePath, identity.accountRoot,
                                 matrix::app_data::accountRoot(identity.userId) }) {
        bool covered = false;
        for (const QString &kept : out) {
            if (path == kept || path.startsWith(kept + QLatin1Char('/'))
                || kept.startsWith(path + QLatin1Char('/')))
                covered = true;
        }
        if (!path.isEmpty() && !covered && QFileInfo::exists(path))
            out.append(path);
    }
    return out;
}

void AppController::retryAccountRemoval()
{
    if (m_localSessionFailureReason != QLatin1String("removal_incomplete")
        || !m_removalRetryIdentity.isValid()) {
        return;
    }
    const auto identity = m_removalRetryIdentity;
    // The card tells the user they can sign in again. If they did, or are
    // doing so now, those files are the NEW session's: never delete them.
    if (m_settings->hasSavedAccount(identity.userId) || m_auth->isLoggingIn()) {
        qCInfo(lcApp) << "removal retry skipped: the account is signing in or saved again"
                      << "slug=" << matrix::app_data::safeUserSlug(identity.userId);
        return;
    }
    const QString backend = m_settings->pendingSignOutBackend(identity.userId);
    const bool complete = removeAccountLocalState(identity, nullptr, backend);
    m_removalLeftovers = accountRemovalLeftoversFor(identity);
    if (complete && m_removalLeftovers.isEmpty()) {
        m_settings->clearPendingSignOut(identity.userId);
        m_removalRetryIdentity = {};
        clearLocalSessionFailure();
        m_auth->clearLastError();
        return;
    }
    Q_EMIT localSessionFailureChanged();
}

QString AppController::emojiFontFamily() const
{
    return FontManager::emojiFamily();
}

QFont AppController::textFontWithEmoji(const QString &family, int pixelSize,
                                       bool italic) const
{
    QFont font;
    if (pixelSize > 0)
        font.setPixelSize(pixelSize);
    font.setItalic(italic);
    QStringList families;
    if (!family.isEmpty())
        families << family;
    const QString emoji = emojiFontFamily();
    if (!emoji.isEmpty())
        families << emoji;
    if (families.isEmpty())
        return font;
    font.setFamilies(families);
    return font;
}

QString AppController::foldForSearch(const QString &text) const
{
    return textfold::foldForSearch(text);
}

void AppController::setSoftwareRenderer(bool software)
{
    if (m_softwareRenderer == software)
        return;
    m_softwareRenderer = software;
    Q_EMIT softwareRendererChanged();
}

namespace {
const QString kSoftwareNoticeDismissedKey =
    QStringLiteral("ui/softwareRendererNoticeDismissedVersion");
}

void AppController::setGlRenderer(const QString &glRenderer)
{
    QSettings store;
    const bool show = lightning::shouldShowSoftwareRendererNotice(
        glRenderer, qEnvironmentVariable("QT_QUICK_BACKEND"),
        qEnvironmentVariable("QSG_RHI_BACKEND"),
        store.value(kSoftwareNoticeDismissedKey).toString(),
        QCoreApplication::applicationVersion());
    if (show) {
        const bool appImage = lightning::update::detectInstallType()
            == lightning::update::InstallType::LinuxAppImage;
        const bool nixos =
            lightning::isNixOsProductType(QSysInfo::productType());
        m_softwareRendererNoticeContext = lightning::softwareRendererContextId(
            lightning::softwareRendererContext(appImage, nixos));
    }
    if (m_softwareRendererNoticeVisible == show)
        return;
    m_softwareRendererNoticeVisible = show;
    Q_EMIT softwareRendererNoticeVisibleChanged();
}

void AppController::dismissSoftwareRendererNotice()
{
    QSettings store;
    store.setValue(kSoftwareNoticeDismissedKey,
                   QCoreApplication::applicationVersion());
    store.sync();
    if (!m_softwareRendererNoticeVisible)
        return;
    m_softwareRendererNoticeVisible = false;
    Q_EMIT softwareRendererNoticeVisibleChanged();
}

namespace {
#ifdef ENABLE_RUST_SDK_BACKEND
static_assert(RustSdkMatrixClient::kStoreCloseBudgetMs == 15000,
              "keep m_liveAccountsQuitBudgetMs equal to the store-close budget");
#endif

QString raiseOpenFileLimit()
{
#ifdef Q_OS_UNIX
    struct rlimit limit {};
    if (getrlimit(RLIMIT_NOFILE, &limit) != 0)
        return QStringLiteral("unreadable");
    rlim_t wanted = limit.rlim_max;
    if (wanted == RLIM_INFINITY)
        wanted = 65536;
#ifdef Q_OS_MACOS
    if (wanted > rlim_t(OPEN_MAX))
        wanted = rlim_t(OPEN_MAX);
#endif
    if (limit.rlim_cur != RLIM_INFINITY && limit.rlim_cur >= wanted)
        return QStringLiteral("unchanged soft=%1")
            .arg(qulonglong(limit.rlim_cur));
    if (limit.rlim_cur == RLIM_INFINITY)
        return QStringLiteral("unchanged soft=unlimited");
    const rlim_t before = limit.rlim_cur;
    limit.rlim_cur = wanted;
    if (setrlimit(RLIMIT_NOFILE, &limit) != 0)
        return QStringLiteral("refused soft=%1").arg(qulonglong(before));
    return QStringLiteral("raised from=%1 to=%2")
        .arg(qulonglong(before))
        .arg(qulonglong(wanted));
#else
    return QStringLiteral("not applicable");
#endif
}

constexpr int kMaxLiveAccountsSteps = 256;
}

int AppController::maxLiveAccounts() const
{
    return SettingsManager::kMaxLiveAccounts;
}

int AppController::maxPinnedAccounts() const
{
    return SettingsManager::kMaxPinnedAccounts;
}

QString AppController::setAccountKeepRunning(const QString &userId, bool on)
{
    const QString uid = userId.trimmed();
    const QString capRefusal =
        tr("Up to %1 accounts can keep running. Turn one off first.")
            .arg(SettingsManager::kMaxPinnedAccounts);
    const QString noRecord = tr("That account is not signed in on this device.");
    if (m_sessionPool) {
        using Pin = lightning::accounts::SessionPool::PinResult;
        switch (m_sessionPool->setKeepRunning(uid, on)) {
        case Pin::Ok:
            return QString();
        case Pin::RefusedCap:
            return capRefusal;
        case Pin::RefusedNoRecord:
            return noRecord;
        }
        return QString();
    }
    using Keep = SettingsManager::KeepRunningResult;
    switch (m_settings->setKeepRunningFor(uid, on)) {
    case Keep::Ok:
    case Keep::Unchanged:
        return QString();
    case Keep::RefusedCap:
        return capRefusal;
    case Keep::RefusedNoRecord:
        return noRecord;
    }
    return QString();
}

void AppController::noteLiveAccountsStep(const QString &step,
                                         const QString &userId)
{
    m_liveAccountsSteps.append(userId.isEmpty()
                                   ? step
                                   : step + QLatin1Char(' ') + userId);
    while (m_liveAccountsSteps.size() > kMaxLiveAccountsSteps)
        m_liveAccountsSteps.removeFirst();
    qCInfo(lcApp) << "live accounts" << step << "acct="
                  << matrix::app_data::safeUserSlug(userId);
}

// Shutdown ordering is traced with live accounts off too; it is not Labs behaviour.
void AppController::noteShutdownStep(const QString &step)
{
    m_liveAccountsSteps.append(step);
    while (m_liveAccountsSteps.size() > kMaxLiveAccountsSteps)
        m_liveAccountsSteps.removeFirst();
    qCInfo(lcApp) << "shutdown" << step;
}

QString AppController::liveAccountLabel(const QString &userId) const
{
    const QString name = m_settings->accountRecord(userId)
                             .value(QStringLiteral("displayName"))
                             .toString()
                             .trimmed();
    if (!name.isEmpty())
        return name;
    if (userId.startsWith(QLatin1Char('@'))) {
        const qsizetype colon = userId.indexOf(QLatin1Char(':'));
        const QString local =
            colon > 1 ? userId.mid(1, colon - 1) : userId.mid(1);
        if (!local.isEmpty())
            return local;
    }
    return userId;
}

void AppController::applyLiveAccountsLabs()
{
    if (m_liveAccountsStopping || m_shuttingDown || m_liveAccountsQuitBegun)
        return;
    const bool wanted = m_liveAccountsLabsAvailable
        && m_settings->labsConcurrentAccounts()
        && lightning::accounts::rustBridgeApi().available();
    if (wanted && !m_sessionPool)
        startLiveAccounts();
    else if (!wanted && m_sessionPool)
        stopLiveAccounts();
}

void AppController::startLiveAccounts()
{
    namespace la = lightning::accounts;
    noteLiveAccountsStep(QStringLiteral("labs:on"), QString());
    m_liveAccountsMemoryPressure = false;
    SecretStore *const guiSecretStore = m_settings->secretStore();
    m_accountActivity = std::make_unique<AccountActivityModel>(this);
    m_unifiedInbox = new UnifiedInboxModel(m_accountActivity.get());
    m_accountList = std::make_unique<AccountListModel>(
        m_settings.get(), m_accounts.get(), m_accountActivity.get(),
        [this](const QString &uid) {
            return m_revocationProofs.hardFor(uid).has_value()
                || m_revocationProofs.softFor(uid).has_value();
        },
        this);
    la::SessionPool::Deps deps;
    deps.settings = m_settings.get();
    deps.accounts = m_accounts.get();
    deps.notifications = m_notifications.get();
    deps.activity = m_accountActivity.get();
    deps.inbox = m_unifiedInbox;
    deps.proofs = &m_revocationProofs;
    deps.guiSecretStore = guiSecretStore;
    deps.secretStoreFactory = [factory = m_secretStoreFactory] {
        return makeSecretStore(factory, nullptr);
    };
    deps.networkRouteJsonForSignIn = [settings = m_settings.get(), store = guiSecretStore](
                                         const QString &homeserver, const QString &userId) {
        return matrix::network_route::rustJsonForSignIn(settings, store, homeserver, userId);
    };
    deps.appStartMs = m_appStartWallMs;
    m_sessionPool = std::make_unique<la::SessionPool>(std::move(deps), this);
    la::SessionPool *pool = m_sessionPool.get();
    m_unifiedInbox->setEpochSource(
        [guard = QPointer<la::SessionPool>(pool)](const QString &uid) {
            return guard ? guard->epochFor(uid) : ~quint64(0);
        });
    const auto allowSignInProbes = [this] {
        if (m_accountList)
            m_accountList->setSignInProbesAllowed(m_auth->isLoggedIn() && !m_keyringUnavailable);
    };
    allowSignInProbes();
    connect(m_auth.get(), &AuthManager::isLoggedInChanged, pool, allowSignInProbes);
    connect(this, &AppController::keyringUnavailableChanged, pool, allowSignInProbes);
    m_accountList->setSignInProbe(
        [guard = QPointer<la::SessionPool>(pool)](const QString &uid,
                                                  std::function<void(bool)> done) {
            if (guard)
                guard->probeSignIn(uid, std::move(done));
        });
#ifdef ENABLE_RUST_SDK_BACKEND
    if (auto *rust = qobject_cast<RustSdkMatrixClient *>(m_client.get()))
        rust->setLiveAccountsLabs(true);
#endif
    m_notifications->setLiveAccountsMode(true);
    qCInfo(lcApp) << "live accounts open-file limit:" << raiseOpenFileLimit();

    connect(pool, &la::SessionPool::liveHostCountChanged, this,
            [this](int) { refreshLiveAccountCount(); });
    connect(pool, &la::SessionPool::admissionPressureChanged, this,
            [this](bool pressure) {
        if (m_liveAccountsMemoryPressure == pressure)
            return;
        m_liveAccountsMemoryPressure = pressure;
        Q_EMIT liveAccountsMemoryPressureChanged();
    });
    connect(pool, &la::SessionPool::hostSignInExpired, this,
            &AppController::onHostSignInExpired);
    connect(pool, &la::SessionPool::hostNeedsAttention, this,
            [](const QString &uid, int liveState) {
        qCInfo(lcApp) << "background account needs attention acct="
                      << matrix::app_data::safeUserSlug(uid)
                      << "state=" << liveState;
    });
    connect(m_accountActivity.get(), &AccountActivityModel::totalsChanged, this,
            [this] { m_trayUnreadCoalesce.start(); });
    connect(m_settings.get(), &SettingsManager::accountsChanged, pool, [this] {
        if (!m_accountActivity)
            return;
        for (const QString &uid : m_settings->savedAccountUserIds()) {
            if (m_accountActivity->isRemoved(uid) && !m_liveRemovals.contains(uid)
                && uid != m_pendingRemovalUserId)
                reopenLiveAccountActivity(uid);
        }
    });
    connect(m_settings.get(), &SettingsManager::sessionChanged, pool,
            [this] { feedLiveAccountsForeground(); });
    connect(this, &AppController::loggedInChanged, pool,
            [this] { refreshLiveAccountCount(); });
    connect(m_client.get(), &MatrixClient::initialSyncDoneChanged, pool,
            [this] {
        if (m_sessionPool && m_client->isLoggedIn()
            && m_client->initialSyncDone())
            m_sessionPool->noteForegroundInitialSyncDone();
    });
    connect(m_client.get(), &MatrixClient::connectionStateChanged, pool,
            [this](MatrixClient::ConnectionState state) {
        if (m_sessionPool && state == MatrixClient::Syncing)
            m_sessionPool->noteForegroundHomeserverReachable(
                m_client->homeserverUrl());
    });
    const auto tryParkedOpenLater = [this] {
        if (m_parkedOpen) {
            QMetaObject::invokeMethod(this, [this] { tryFireParkedOpen(); },
                                      Qt::QueuedConnection);
        }
    };
    connect(m_client.get(), &MatrixClient::roomsChanged, pool,
            tryParkedOpenLater);
    connect(m_auth.get(), &AuthManager::loginSucceeded, pool,
            tryParkedOpenLater);

    feedLiveAccountsForeground();
    if (m_client->isLoggedIn() && m_client->initialSyncDone())
        pool->noteForegroundInitialSyncDone();
    pool->start();
    refreshLiveAccountCount();
    Q_EMIT liveAccountsActiveChanged();
}

void AppController::stopLiveAccounts()
{
    if (!m_sessionPool || m_liveAccountsStopping)
        return;
    m_liveAccountsStopping = true;
    noteLiveAccountsStep(QStringLiteral("labs:off"), QString());
    m_accountActionRequest = 0;
    m_parkedOpen.reset();
    m_claimedOpen.reset();
    if (m_parkedOpenTimer)
        m_parkedOpenTimer->stop();
    cancelLiveSwitchRelease();
    m_liveSwitchReleased.clear();
    if (m_liveFallbackTicket != 0)
        m_sessionPool->cancelRelease(m_liveFallbackTicket);
    m_liveFallbackTicket = 0;
    m_liveFallbackTarget.clear();
    QPointer<AppController> self(this);
    m_sessionPool->shutdownAsync([self] {
        if (!self || !self->m_sessionPool)
            return;
        AppController *app = self.data();
        // Called by the pool: it is deleted on a later turn, never inside
        // its own callback. The models go after it (it points at one).
        auto *pool = app->m_sessionPool.release();
        pool->disconnect(app);
        pool->deleteLater();
        app->m_retiredLivePool = pool;
        auto *list = app->m_accountList.release();
        auto *activity = app->m_accountActivity.release();
        app->m_unifiedInbox = nullptr;
        app->m_retiredAccountList = list;
        app->m_retiredAccountActivity = activity;
        app->m_notifications->setLiveAccountsMode(false);
        app->m_liveRemovals.clear();
        app->m_liveAccountsForeground.clear();
        app->m_liveAccountsStopping = false;
        app->m_liveAccountCount = 0;
        if (app->m_liveAccountsMemoryPressure) {
            app->m_liveAccountsMemoryPressure = false;
            Q_EMIT app->liveAccountsMemoryPressureChanged();
        }
        app->noteLiveAccountsStep(QStringLiteral("labs:off-done"), QString());
        Q_EMIT app->liveAccountsActiveChanged();
        Q_EMIT app->liveAccountCountChanged();
        list->deleteLater();
        activity->deleteLater();
        app->m_trayUnreadCoalesce.start();
        app->applyLiveAccountsLabs();
    });
}

void AppController::feedLiveAccountsForeground()
{
    if (!m_sessionPool)
        return;
    const QString active = m_settings->activeAccountUserId();
    if (active == m_liveAccountsForeground)
        return;
    const QString previous = std::exchange(m_liveAccountsForeground, active);
    if (!previous.isEmpty() && m_settings->hasSavedAccount(previous))
        m_settings->setLastLiveAtFor(previous,
                                     QDateTime::currentMSecsSinceEpoch());
    noteLiveAccountsStep(QStringLiteral("foreground"), active);
    m_sessionPool->setForegroundUserId(active);
    m_accountActivity->setActiveUserId(active);
    m_trayUnreadCoalesce.start();
    refreshLiveAccountCount();
}

void AppController::refreshLiveAccountCount()
{
    if (!m_sessionPool)
        return;
    const int count = (m_client && m_client->isLoggedIn() ? 1 : 0)
        + m_sessionPool->liveHostCount();
    m_notifications->setAccountLabelsShown(count > 1);
    if (count == m_liveAccountCount)
        return;
    m_liveAccountCount = count;
    Q_EMIT liveAccountCountChanged();
}

bool AppController::beginLiveAccountSwitch(const QString &target,
                                           quint64 actionRequest)
{
    namespace la = lightning::accounts;
    if (m_liveSwitchReleased == target) {
        m_liveSwitchReleased.clear();
        return false;
    }
    m_liveSwitchReleased.clear();
    if (!m_liveSwitchTarget.isEmpty()) {
        if (m_liveSwitchTarget == target) {
            // A manual switch is not contingent on a notification's lifetime.
            if (m_liveSwitchActionRequest != 0)
                m_liveSwitchActionRequest = actionRequest;
            return true;
        }
        cancelLiveSwitchRelease();
    }
    if (m_liveRemovals.contains(target)) {
        noteLiveAccountsStep(QStringLiteral("switch:refused-removing"), target);
        Q_EMIT errorReported(
            tr("That account is being removed from this device."));
        endLiveSwitchWithoutSession();
        return true;
    }
    if (m_client->supportsLiveAdoption() && m_sessionPool->canAdopt(target)) {
        noteLiveAccountsStep(QStringLiteral("switch:warm"), target);
        m_adoptTarget = target;
        return false;
    }
    // A host, or a keyring write of its sign-in still running: freed first,
    // so today's switch never reads the keyring under that write (§18 round
    // 3, R3-1).
    if (!m_sessionPool->holdsSignIn(target))
        return false;
    noteLiveAccountsStep(QStringLiteral("switch:release"), target);
    m_liveSwitchTarget = target;
    m_liveSwitchActionRequest = actionRequest;
    QPointer<AppController> self(this);
    m_liveSwitchTicket = m_sessionPool->releaseForForeground(
        target, [self, target](la::SessionPool::ReleaseResult result) {
            if (self)
                self->onLiveSwitchReleased(target, int(result));
        });
    return true;
}

void AppController::onLiveSwitchReleased(const QString &target, int result)
{
    using Release = lightning::accounts::SessionPool::ReleaseResult;
    if (!m_sessionPool || m_liveSwitchTarget != target)
        return;
    m_liveSwitchTicket = 0;
    m_liveSwitchTarget.clear();
    const quint64 actionRequest = std::exchange(m_liveSwitchActionRequest, 0);
    if (m_shuttingDown || m_liveAccountsQuitBegun)
        return;
    // A release can finish after the navigation that requested it expired.
    if (actionRequest != 0
        && (actionRequest != m_accountActionRequest || !m_parkedOpen
            || m_parkedOpen->request != actionRequest
            || m_parkedOpen->userId != target)) {
        abandonLiveRelease(target);
        if (!m_parkedOpen)
            endLiveSwitchWithoutSession();
        return;
    }
    if (m_pendingMatrixLink && m_pendingMatrixLink->userId == target) {
        const quint64 request = m_pendingMatrixLink->request;
        QMetaObject::invokeMethod(this, [this, request] {
            if (m_pendingMatrixLink && m_pendingMatrixLink->request == request)
                dispatchMatrixLink();
        }, Qt::QueuedConnection);
    }
    switch (Release(result)) {
    case Release::Free:
        noteLiveAccountsStep(QStringLiteral("switch:free"), target);
        if (m_parkedOpen && m_parkedOpen->userId == target)
            m_parkedOpen->epoch = m_sessionPool->epochFor(target);
        m_liveSwitchReleased = target;
        if (actionRequest != 0) {
            const ParkedOpen action = *m_parkedOpen;
            dispatchAccountAction(action);
        } else {
            switchToAccount(target);
        }
        m_liveSwitchReleased.clear();
        if (m_sessionPool && !m_accountSwitching
            && m_settings->activeAccountUserId() != target) {
            cancelParkedOpenFor(target);
            abandonLiveRelease(target);
            endLiveSwitchWithoutSession();
        }
        if (auto *queue = notificationActionQueue(this))
            queue->pumpNow();
        return;
    case Release::StoreBusy:
        noteLiveAccountsStep(QStringLiteral("switch:store-busy"), target);
        cancelParkedOpenFor(target);
        m_sessionPool->abandonRelease(target);
        if (m_sessionPool->liveState(target) == AccountActivityModel::StoreBusy) {
            Q_EMIT errorReported(
                tr("That account's data did not close. Restart Lightning to "
                   "open it."));
        } else {
            Q_EMIT errorReported(
                tr("That account is still closing. Try again in a moment."));
        }
        endLiveSwitchWithoutSession();
        if (auto *queue = notificationActionQueue(this))
            queue->pumpNow();
        return;
    case Release::Cancelled:
        noteLiveAccountsStep(QStringLiteral("switch:cancelled"), target);
        cancelParkedOpenFor(target);
        endLiveSwitchWithoutSession();
        if (auto *queue = notificationActionQueue(this))
            queue->pumpNow();
        return;
    }
}

void AppController::cancelLiveSwitchRelease()
{
    // The ticket and target are forgotten BEFORE the cancel: the pool answers
    // Cancelled synchronously, and onLiveSwitchReleased() must read that as
    // superseded (a newer click, a removal, Labs off) rather than as this
    // switch failing, which ended on the login screen while logged out and
    // flashed it under the newer click (§18 round 2, L-b).
    const quint64 ticket = std::exchange(m_liveSwitchTicket, 0);
    const quint64 actionRequest = std::exchange(m_liveSwitchActionRequest, 0);
    const QString target = std::exchange(m_liveSwitchTarget, QString{});
    if (actionRequest != 0 && m_parkedOpen
        && m_parkedOpen->request == actionRequest)
        cancelParkedOpenFor(target);
    if (!target.isEmpty() && m_pendingMatrixLink
        && m_pendingMatrixLink->userId == target)
        clearPendingMatrixLink();
    if (ticket != 0 && m_sessionPool)
        m_sessionPool->cancelRelease(ticket);
    if (!target.isEmpty()) {
        if (auto *queue = notificationActionQueue(this))
            queue->failFor(target);
    }
}

void AppController::endLiveSwitchWithoutSession()
{
    if (m_shuttingDown || m_liveAccountsQuitBegun || m_accountSwitching
        || m_client->isLoggedIn())
        return;
    noteLiveAccountsStep(QStringLiteral("switch:to-login"), QString());
    setCurrentScreen(LoginScreen);
    Q_EMIT loggedInChanged();
}

void AppController::abandonLiveRelease(const QString &userId)
{
    if (!m_sessionPool)
        return;
    noteLiveAccountsStep(QStringLiteral("switch:abandoned"), userId);
    m_sessionPool->abandonRelease(userId);
}

void AppController::finishFallbackRelease(const QString &fallback, int result)
{
    using Release = lightning::accounts::SessionPool::ReleaseResult;
    if (m_liveFallbackTarget != fallback)
        return;
    m_liveFallbackTicket = 0;
    m_liveFallbackTarget.clear();
    if (m_shuttingDown || m_liveAccountsQuitBegun)
        return;
    if (Release(result) == Release::Free && m_settings->hasSavedAccount(fallback)) {
        noteLiveAccountsStep(QStringLiteral("switch:fallback-free"), fallback);
        m_settings->setActiveAccountUserId(fallback);
        if (m_recoveryCenter)
            m_recoveryCenter->resetForAccount(m_settings->activeAccountUserId());
        clearCrossAccountCaches();
        if (m_client->restoreSession())
            return;
    } else {
        noteLiveAccountsStep(QStringLiteral("switch:fallback-refused"),
                             fallback);
        if (Release(result) == Release::StoreBusy) {
            Q_EMIT errorReported(
                tr("That account is still closing. Try again in a moment."));
        }
    }
    setAccountSwitching(false);
    setCurrentScreen(LoginScreen);
    Q_EMIT loggedInChanged();
}

bool AppController::claimCrossAccountOpen(const QString &accountUserId,
                                          const QString &roomId,
                                          const QString &eventId,
                                          const QString &threadRootId)
{
    // A thread reply is parked by its real room, never the composite id.
    QString targetRoom = roomId;
    QString targetRoot = threadRootId;
    if (MatrixClient::isThreadTimelineId(roomId)) {
        targetRoom = MatrixClient::threadTimelineRoomId(roomId);
        if (targetRoot.isEmpty())
            targetRoot = MatrixClient::threadTimelineRootId(roomId);
    }
    if (m_parkedOpen)
        cancelParkedOpenFor(m_parkedOpen->userId);
    const quint64 request = ++m_accountActionSerial;
    m_accountActionRequest = request;
    ParkedOpen action{ accountUserId, targetRoom, eventId, targetRoot,
                       m_sessionPool->epochFor(accountUserId), request };
    m_parkedOpen = action;
    if (!targetRoom.isEmpty()) {
        if (!m_parkedOpenTimer) {
            m_parkedOpenTimer = std::make_unique<QTimer>();
            m_parkedOpenTimer->setSingleShot(true);
            connect(m_parkedOpenTimer.get(), &QTimer::timeout, this, [this] {
                if (!m_parkedOpen)
                    return;
                const ParkedOpen open = *m_parkedOpen;
                qCInfo(lcApp) << "notification open for another account "
                                 "expired before its rooms arrived acct="
                              << matrix::app_data::safeUserSlug(open.userId);
                noteLiveAccountsStep(QStringLiteral("open:expired"),
                                     open.userId);
                if (m_accountActionRequest == open.request)
                    m_accountActionRequest = 0;
                m_parkedOpen.reset();
                // Only the account still in front hears about its own failure;
                // a stale or superseded request leaves the foreground alone.
                if (m_sessionPool && m_client && m_client->isLoggedIn()
                    && !m_accountSwitching
                    && m_client->currentUserId() == open.userId
                    && m_settings->activeAccountUserId() == open.userId
                    && m_sessionPool->epochFor(open.userId) == open.epoch) {
                    Q_EMIT errorReported(
                        tr("That room could not be opened. It may no longer "
                           "be available to that account."));
                }
            });
        }
        m_parkedOpenTimer->start(m_parkedOpenTimeoutMs);
        noteLiveAccountsStep(QStringLiteral("open:parked"), accountUserId);
    }
    Q_EMIT notificationOpenRequested(QString(), QString(), QString());
    QMetaObject::invokeMethod(this, [this, action] {
        dispatchAccountAction(action);
    }, Qt::QueuedConnection);
    return true;
}

void AppController::dispatchAccountAction(const ParkedOpen &action)
{
    // A newer action replaced this one, or its account was cancelled/removed.
    if (!m_sessionPool || action.request == 0
        || action.request != m_accountActionRequest)
        return;
    if (!m_parkedOpen || m_parkedOpen->request != action.request)
        return;
    switchToAccountImpl(action.userId, &action);
    if (m_accountSwitching || m_liveSwitchTarget == action.userId)
        return;
    if (!m_client->isLoggedIn()
        || m_client->currentUserId() != action.userId
        || m_settings->activeAccountUserId() != action.userId) {
        cancelParkedOpenFor(action.userId);
        return;
    }
    tryFireParkedOpen();
}

bool AppController::openUnifiedInboxEntry(const QString &accountUserId,
                                          const QString &roomId,
                                          const QString &eventId,
                                          const QString &threadRootId)
{
    if (accountUserId.isEmpty() || roomId.isEmpty()
        || (accountUserId == m_settings->activeAccountUserId()
            && !m_accountSwitching && m_client->isLoggedIn()
            && accountUserId == m_client->currentUserId()))
        return false;
    const bool removed = m_liveRemovals.contains(accountUserId)
        || (m_accountActivity && m_accountActivity->isRemoved(accountUserId));
    if (removed) {
        // A refused click is still handled: the row must not fall back to the
        // foreground account.
        if (m_settings->hasSavedAccount(accountUserId))
            return false;
        Q_EMIT errorReported(
            tr("That account is not signed in on this device."));
        return true;
    }
    qCInfo(lcApp) << "unified inbox open for another account acct="
                  << matrix::app_data::safeUserSlug(accountUserId);
    const bool claimed =
        claimAccountBoundOpen(accountUserId, roomId, eventId, threadRootId);
    // No notification click follows this one for the claim to swallow.
    m_claimedOpen.reset();
    return claimed;
}

void AppController::setParkedOpenForTest(const QString &userId,
                                         const QString &roomId,
                                         const QString &eventId,
                                         const QString &threadRootId,
                                         quint64 epoch)
{
    const quint64 request = ++m_accountActionSerial;
    m_accountActionRequest = request;
    m_parkedOpen = ParkedOpen{ userId, roomId, eventId, threadRootId, epoch,
                               request };
}

void AppController::tryFireParkedOpen()
{
    if (!m_parkedOpen || !m_sessionPool)
        return;
    const ParkedOpen open = *m_parkedOpen;
    if (m_accountSwitching || !m_client->isLoggedIn()
        || m_client->currentUserId() != open.userId
        || m_settings->activeAccountUserId() != open.userId)
        return;
    if (m_sessionPool->epochFor(open.userId) != open.epoch) {
        noteLiveAccountsStep(QStringLiteral("open:stale"), open.userId);
        cancelParkedOpenFor(open.userId);
        return;
    }
    if (!open.roomId.isEmpty()
        && m_client->roomInfo(open.roomId).id.isEmpty())
        return;
    if (m_accountActionRequest == open.request)
        m_accountActionRequest = 0;
    m_parkedOpen.reset();
    if (m_parkedOpenTimer)
        m_parkedOpenTimer->stop();
    if (open.roomId.isEmpty())
        return;
    noteLiveAccountsStep(QStringLiteral("open:fired"), open.userId);
    routeNotificationOpen(open.roomId, open.eventId, open.threadRootId);
}

void AppController::cancelParkedOpenFor(const QString &accountUserId)
{
    if (!m_parkedOpen || m_parkedOpen->userId != accountUserId)
        return;
    if (m_accountActionRequest == m_parkedOpen->request)
        m_accountActionRequest = 0;
    m_parkedOpen.reset();
    if (m_parkedOpenTimer)
        m_parkedOpenTimer->stop();
    noteLiveAccountsStep(QStringLiteral("open:cancelled"), accountUserId);
}

void AppController::removeLiveBackgroundAccount(const QString &userId)
{
    if (m_liveRemovals.contains(userId)) {
        if (m_appLock)
            m_appLock->accountRemovalFinished(userId, false);
        return;
    }
    if (m_pendingMatrixLink
        && (m_pendingMatrixLink->choosing
            || m_pendingMatrixLink->userId == userId))
        clearPendingMatrixLink();
    // As today's removal: a keyring that cannot answer would keep the
    // sign-in it holds after the record goes. Asked of the settings file
    // only; a live background account is never read from here.
    if (m_settings->secretStore() && m_settings->secretBackendUnavailable()) {
        qCWarning(lcApp) << "removal refused: the secret store cannot be read"
                         << "slug=" << matrix::app_data::safeUserSlug(userId);
        Q_EMIT errorReported(
            tr("This account can't be removed while the system keyring can't "
               "be read: its saved sign-in is there and would be left behind. "
               "Unlock the keyring, or start it, and try again."));
        if (m_appLock)
            m_appLock->accountRemovalFinished(userId, false);
        return;
    }
    m_liveRemovals.insert(userId);
    noteLiveAccountsStep(QStringLiteral("removal:1-forget"), userId);
    if (m_liveSwitchTarget == userId)
        cancelLiveSwitchRelease();
    cancelParkedOpenFor(userId);
    m_notifications->clearPendingFor(userId);
    m_accountActivity->removeAccount(userId);
    matrix::app_data::AccountIdentity identity;
    const bool resolved = resolveRemovalIdentity(userId, &identity);
    noteLiveAccountsStep(QStringLiteral("removal:2-identity"), userId);
    if (resolved)
        recordPendingRemovalIdentity(identity);
    else
        qCWarning(lcApp) << "removal could not resolve an account layout"
                         << "slug=" << matrix::app_data::safeUserSlug(userId);
    noteLiveAccountsStep(QStringLiteral("removal:3-retire"), userId);
    const QString expectedDeviceId = m_settings->accountRecord(userId)
                                         .value(QStringLiteral("deviceId"))
                                         .toString();
    QPointer<AppController> self(this);
    m_sessionPool->retireForRemoval(
        userId,
        [self, userId, identity, resolved,
         expectedDeviceId](lightning::accounts::SessionPool::RemovalResult result) {
            if (self)
                self->finishLiveBackgroundRemoval(userId, identity, resolved,
                                                  result.storeFree,
                                                  int(result.serverSignOut),
                                                  expectedDeviceId);
        });
}

void AppController::finishLiveBackgroundRemoval(
    const QString &userId, const matrix::app_data::AccountIdentity &identity,
    bool resolved, bool storeFree, int serverSignOut,
    const QString &expectedDeviceId)
{
    using SignOut = lightning::accounts::SessionPool::ServerSignOut;
    m_liveRemovals.remove(userId);
    const SignOut signOut = SignOut(serverSignOut);
    const char *signOutName = "not-live";
    switch (signOut) {
    case SignOut::Ok: signOutName = "ok"; break;
    case SignOut::AlreadyInvalid: signOutName = "already-invalid"; break;
    case SignOut::Failed: signOutName = "failed"; break;
    case SignOut::TimedOut: signOutName = "timed-out"; break;
    case SignOut::NotLive: signOutName = "not-live"; break;
    }
    qCInfo(lcApp) << "live account removal: released store_free=" << storeFree
                  << "server_sign_out=" << signOutName
                  << "slug=" << matrix::app_data::safeUserSlug(userId);
    if (!storeFree) {
        m_settings->clearPendingSignOut(userId);
        noteLiveAccountsStep(QStringLiteral("removal:4-still-held"), userId);
        reopenLiveAccountActivity(userId);
        Q_EMIT errorReported(
            tr("Removal did not finish: the account's data is still in use. "
               "Nothing was deleted."));
        if (m_appLock)
            m_appLock->accountRemovalFinished(userId, false);
        return;
    }
    bool superseded = userId == m_settings->activeAccountUserId();
    if (!superseded && resolved) {
        matrix::app_data::AccountIdentity now;
        superseded = !m_settings->resolveSavedIdentity(userId, &now)
            || now.homeserver != identity.homeserver
            || now.rustStorePath != identity.rustStorePath
            || now.effectiveStoreSlug() != identity.effectiveStoreSlug();
    }
    if (!superseded && !expectedDeviceId.isEmpty())
        superseded = m_settings->accountRecord(userId)
                         .value(QStringLiteral("deviceId"))
                         .toString()
                     != expectedDeviceId;
    if (superseded) {
        m_settings->clearPendingSignOut(userId);
        noteLiveAccountsStep(QStringLiteral("removal:re-signed-in"), userId);
        reopenLiveAccountActivity(userId);
        Q_EMIT errorReported(
            tr("Removal did not finish: the account's data is still in use. "
               "Nothing was deleted."));
        if (m_appLock)
            m_appLock->accountRemovalFinished(userId, false);
        return;
    }
    noteLiveAccountsStep(QStringLiteral("removal:4-released"), userId);
    // (5) Its local state, only if the store registry agrees the store is
    // free (removeAccountLocalStateFiles() asks claimForDeletion() before it
    // deletes anything); a refusal deletes nothing and keeps the record.
    bool cleanupOk = false;
    if (resolved) {
        bool refused = false;
        cleanupOk = removeAccountLocalStateFiles(identity, &refused)
            && !refused;
        if (refused) {
            m_settings->clearPendingSignOut(userId);
            noteLiveAccountsStep(QStringLiteral("removal:5-refused"), userId);
            reopenLiveAccountActivity(userId);
            Q_EMIT errorReported(
                tr("Removal did not finish: the account's data is still in "
                   "use. Nothing was deleted."));
            if (m_appLock)
                m_appLock->accountRemovalFinished(userId, false);
            return;
        }
        noteLiveAccountsStep(QStringLiteral("removal:5-delete"), userId);
    }
    noteLiveAccountsStep(QStringLiteral("removal:6-record"), userId);
    const bool credentialsOk = m_accounts->removeAccount(userId);
    cleanupOk = cleanupOk && credentialsOk;
    if (m_appLock)
        m_appLock->accountRemovalFinished(userId, cleanupOk, !cleanupOk);
    if (cleanupOk) {
        m_settings->clearPendingSignOut(userId);
        m_settings->clearAppLockCleanupIdentity(userId);
    }
    if (m_localSessionFailureUserId == userId && !m_settings->hasSavedAccount(userId)) {
        setLocalRustResetRequired(false);
        m_auth->clearLastError();
        if (cleanupOk) {
            m_removalRetryIdentity = {};
            m_removalLeftovers.clear();
            clearLocalSessionFailure();
        } else if (identity.isValid()) {
            m_removalRetryIdentity = identity;
            m_removalLeftovers = accountRemovalLeftoversFor(identity);
            setLocalSessionFailure(QStringLiteral("removal_incomplete"), userId,
                                   identity.homeserver);
            Q_EMIT localSessionFailureChanged();
        }
    }
    if (signOut == SignOut::Failed || signOut == SignOut::TimedOut) {
        Q_EMIT errorReported(
            tr("The account was removed from this device, but signing it out "
               "on the server did not finish. It may still be listed among "
               "your sessions on other devices."));
    }
}

void AppController::reopenLiveAccountActivity(const QString &userId)
{
    if (!m_sessionPool || !m_accountActivity
        || !m_accountActivity->isRemoved(userId))
        return;
    m_accountActivity->reopenAccount(userId, m_sessionPool->epochFor(userId));
    noteLiveAccountsStep(QStringLiteral("activity:reopened"), userId);
}

void AppController::onHostSignInExpired(const QString &userId)
{
    noteLiveAccountsStep(QStringLiteral("revoked"), userId);
    cancelParkedOpenFor(userId);
    if (!m_settings->notificationsEnabled())
        return;
    const QString label =
        QChar(0x2068) + liveAccountLabel(userId) + QChar(0x2069);
    m_notifications->showGeneric(
        tr("Sign-in expired · %1").arg(label),
        tr("Sign in to this account again to keep receiving its messages."),
        QString(), QString(),false,
        QStringLiteral("signin-expired:") + userId, userId);
}
