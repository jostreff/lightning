// Startup latency sweep (offscreen, mock): timings logged as STARTUP-PERF;
// assertions structural (async page load, no timeline teardown on hide/show).
#include <QtTest/QtTest>

#include <QElapsedTimer>
#include <QPointer>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickWindow>
#include <QScopeGuard>
#include <QSignalSpy>

#include "accounts/RustBridgeApi.h"
#include "app/AppController.h"
#include "app/SettingsManager.h"
#include "matrix/MockMatrixClient.h"
#include "support/LabsQmlFixture.h"
#include "storage/SecretStore.h"

namespace {

struct SharedKeyring {
    QHash<QString, QString> items;
};

class SharedStore final : public SecretStore
{
    Q_OBJECT
public:
    SharedStore(SharedKeyring *keyring, QObject *parent)
        : SecretStore(parent), m_keyring(keyring) {}
    bool isSecure() const override { return true; }
    bool isAvailable() const override { return true; }
    QString backendName() const override { return QStringLiteral("shared fake"); }
    bool storeSecret(const QString &userId, const QString &key,
                     const QString &value) override
    {
        m_keyring->items.insert(userId + QLatin1Char('/') + key, value);
        return true;
    }
    QString readSecret(const QString &userId, const QString &key) const override
    {
        return m_keyring->items.value(userId + QLatin1Char('/') + key);
    }
    bool deleteSecret(const QString &userId, const QString &key) override
    {
        m_keyring->items.remove(userId + QLatin1Char('/') + key);
        return true;
    }
    bool clearAccountSecrets(const QString &userId) override
    {
        const QString prefix = userId + QLatin1Char('/');
        for (auto it = m_keyring->items.begin(); it != m_keyring->items.end();) {
            if (it.key().startsWith(prefix))
                it = m_keyring->items.erase(it);
            else
                ++it;
        }
        return true;
    }
    QString lastError() const override { return {}; }
private:
    SharedKeyring *m_keyring;
};

AppController::SecretStoreFactory sharedFactory(SharedKeyring *keyring)
{
    return [keyring](QObject *parent) -> std::unique_ptr<SecretStore> {
        return std::make_unique<SharedStore>(keyring, parent);
    };
}

void seedAccount(SharedKeyring *keyring, const QString &userId)
{
    SharedStore store(keyring, nullptr);
    SettingsManager settings;
    settings.setSecretStore(&store);
    settings.saveSession(QStringLiteral("https://mock.local"), userId,
                         QStringLiteral("MOCKDEV"), QStringLiteral("mock-token"));
}

QQuickWindow *loadMainWindow(QQmlApplicationEngine &engine, AppController &app)
{
    engine.rootContext()->setContextProperty("app", &app);
    QSignalSpy createdSpy(&engine, &QQmlApplicationEngine::objectCreated);
    engine.loadFromModule(QStringLiteral("MatrixClient"), QStringLiteral("Main"));
    if (createdSpy.isEmpty() && !createdSpy.wait(10000))
        return nullptr;
    return qobject_cast<QQuickWindow *>(createdSpy.at(0).at(0).value<QObject *>());
}

QQuickItem *findItem(QQuickItem *parent, const QString &name)
{
    if (!parent)
        return nullptr;
    if (parent->objectName() == name)
        return parent;
    for (QQuickItem *child : parent->childItems()) {
        if (QQuickItem *hit = findItem(child, name))
            return hit;
    }
    return nullptr;
}

bool composerHasFocus(QQuickWindow *window)
{
    QQuickItem *composer = findItem(window->contentItem(),
                                    QStringLiteral("messageComposer"));
    if (!composer)
        return false;
    for (QQuickItem *it = window->activeFocusItem(); it; it = it->parentItem()) {
        if (it == composer)
            return true;
    }
    return false;
}

// Pumps the event loop until the window is exposed and visible, or timeout.
qint64 waitSettled(QQuickWindow *window, int timeoutMs)
{
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < timeoutMs) {
        if (window->isVisible() && window->isExposed())
            return timer.elapsed();
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QTest::qWait(5);
    }
    return timer.elapsed();
}

} // namespace

class StartupPerfTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        QVERIFY(m_dataHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(QStringLiteral("startup-perf-test"));
    }

    void init()
    {
        QSettings settings;
        settings.clear();
        settings.sync();
        qunsetenv("LIGHTNING_MOCK_RESTORE_DELAY_MS");
        qunsetenv("LIGHTNING_MOCK_FAIL_RESTORE");
    }

    void cleanup()
    {
        qunsetenv("LIGHTNING_MOCK_RESTORE_DELAY_MS");
        qunsetenv("LIGHTNING_MOCK_FAIL_RESTORE");
    }

    // Cold start with one saved account: ctor + Boot -> Main settle, then
    // tray hide/show and minimise/unminimise must not rebuild the page or
    // the room timeline.
    void oneAccountRestoreAndTrayCycle()
    {
        SharedKeyring keyring;
        seedAccount(&keyring, QStringLiteral("@alice:mock.local"));
        qputenv("LIGHTNING_MOCK_RESTORE_DELAY_MS", "400");

        QElapsedTimer ctorTimer;
        ctorTimer.start();
        AppController app(AppController::MockBackend, false, sharedFactory(&keyring));
        const qint64 ctorMs = ctorTimer.elapsed();
        qInfo("STARTUP-PERF ctor1_ms=%lld screen=%d",
              static_cast<long long>(ctorMs), int(app.currentScreen()));
        QCOMPARE(app.currentScreen(), AppController::BootScreen);
        QVERIFY2(ctorMs < 10000, "ctor guard");

        QPointer<QQuickItem> pageLoader;

        QQmlApplicationEngine engine;
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this,
                [&warnings](const QList<QQmlError> &errors) {
            for (const auto &e : errors)
                warnings << e.toString();
        });

        QElapsedTimer loadTimer;
        loadTimer.start();
        QQuickWindow *window = loadMainWindow(engine, app);
        QVERIFY(window != nullptr);
        const qint64 loadMs = loadTimer.elapsed();
        qInfo("STARTUP-PERF window_create_ms=%lld",
              static_cast<long long>(loadMs));
        QTRY_VERIFY(pageLoader = window->findChild<QQuickItem *>(
                        QStringLiteral("pageLoader")));
        QVERIFY(pageLoader != nullptr);

        QElapsedTimer switchTimer;
        switchTimer.start();
        QTRY_COMPARE_WITH_TIMEOUT(app.currentScreen(),
                                  AppController::MainScreen, 10000);
        QTRY_VERIFY_WITH_TIMEOUT(pageLoader->property("item").value<QQuickItem *>() != nullptr,
                                 10000);
        const qint64 bootToMainMs = switchTimer.elapsed();
        qInfo("STARTUP-PERF boot_to_main_settled_ms=%lld",
              static_cast<long long>(bootToMainMs));
        QVERIFY2(bootToMainMs < 10000, "boot->main guard");

        // Structural: a page switch must not instantiate the new page inside
        // the showLogin/showMain call (async Loader leaves item null until
        // incubation runs on a later event-loop turn).
        app.showLogin();
        QCOMPARE(app.currentScreen(), AppController::LoginScreen);
        QVERIFY(pageLoader->property("item").value<QObject *>() == nullptr);
        QTRY_VERIFY_WITH_TIMEOUT(
            pageLoader->property("item").value<QObject *>() != nullptr, 10000);

        QVERIFY(app.showMain());
        QCOMPARE(app.currentScreen(), AppController::MainScreen);
        QVERIFY(pageLoader->property("item").value<QObject *>() == nullptr);
        QTRY_VERIFY_WITH_TIMEOUT(
            pageLoader->property("item").value<QObject *>() != nullptr, 10000);

        const qint64 firstFrameMs = waitSettled(window, 10000);
        qInfo("STARTUP-PERF first_settled_frame_ms=%lld",
              static_cast<long long>(firstFrameMs));
        QVERIFY(window->isVisible());
        QVERIFY(window->isExposed());

        auto *mock = qobject_cast<MockMatrixClient *>(app.findChild<MatrixClient *>());
        QVERIFY(mock != nullptr);
        QObject *pageItem = pageLoader->property("item").value<QObject *>();
        QVERIFY(pageItem != nullptr);
        const int viewOpens0 = mock->roomViewOpensForTest();
        const int timelineCloses0 = mock->roomTimelineClosesForTest();
        const int restoreCalls0 = mock->restoreCallsForTest();

        window->hide();
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        QVERIFY(!window->isVisible());
        QElapsedTimer trayTimer;
        trayTimer.start();
        QVERIFY(QMetaObject::invokeMethod(&app, "trayShowRequested"));
        QTRY_VERIFY_WITH_TIMEOUT(window->isVisible(), 5000);
        QVERIFY(QMetaObject::invokeMethod(window, "raiseIntoView"));
        const qint64 trayMs = trayTimer.elapsed() + waitSettled(window, 10000);
        qInfo("STARTUP-PERF tray_restore_settled_ms=%lld",
              static_cast<long long>(trayMs));
        QVERIFY2(trayMs < 5000, "tray restore guard (50ms budget x100)");
        QCOMPARE(pageLoader->property("item").value<QObject *>(), pageItem);
        QCOMPARE(mock->roomViewOpensForTest(), viewOpens0);
        QCOMPARE(mock->roomTimelineClosesForTest(), timelineCloses0);
        QCOMPARE(mock->restoreCallsForTest(), restoreCalls0);

        window->setVisibility(QWindow::Minimized);
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        QElapsedTimer unminTimer;
        unminTimer.start();
        QVERIFY(QMetaObject::invokeMethod(&app, "trayShowRequested"));
        QTRY_VERIFY_WITH_TIMEOUT(window->visibility() != QWindow::Minimized, 5000);
        QVERIFY(QMetaObject::invokeMethod(window, "raiseIntoView"));
        const qint64 unminMs = unminTimer.elapsed() + waitSettled(window, 10000);
        qInfo("STARTUP-PERF unminimise_settled_ms=%lld",
              static_cast<long long>(unminMs));
        QCOMPARE(pageLoader->property("item").value<QObject *>(), pageItem);
        QCOMPARE(mock->roomTimelineClosesForTest(), timelineCloses0);

        const QStringList bindingLoops = warnings.filter(
            QStringLiteral("Binding loop"), Qt::CaseInsensitive);
        QVERIFY2(bindingLoops.isEmpty(),
                 qPrintable(bindingLoops.join(QStringLiteral("; "))));
        if (pageLoader)
            disconnect(pageLoader.data(), nullptr, this, nullptr);
        window->close();
    }

    // The launch-focus emission fires before any window exists (async page
    // still incubating / not yet created); loading Main afterwards must
    // re-drive it so the restored room's composer still gains focus.
    void restoredRoomComposerFocusSurvivesLateWindow()
    {
        const QString room = QStringLiteral("!general:mock.local");
        SharedKeyring keyring;
        seedAccount(&keyring, QStringLiteral("@alice:mock.local"));
        {
            SettingsManager settings;
            settings.setLastOpenedRoom(QStringLiteral("@alice:mock.local"), room);
        }
        qputenv("LIGHTNING_MOCK_RESTORE_DELAY_MS", "400");
        AppController app(AppController::MockBackend, false, sharedFactory(&keyring));
        qunsetenv("LIGHTNING_MOCK_RESTORE_DELAY_MS");
        QCOMPARE(app.currentScreen(), AppController::BootScreen);

        QTRY_COMPARE_WITH_TIMEOUT(app.currentScreen(),
                                  AppController::MainScreen, 10000);
        QTRY_COMPARE_WITH_TIMEOUT(app.currentRoomId(), room, 10000);
        QTest::qWait(100);

        QQmlApplicationEngine engine;
        QQuickWindow *window = loadMainWindow(engine, app);
        QVERIFY(window != nullptr);
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));
        QTRY_VERIFY_WITH_TIMEOUT(composerHasFocus(window), 10000);
        window->close();
    }

    // Session restore with three saved accounts (Labs live accounts on):
    // background starts must not block the foreground restore to Main.
    void threeAccountsRestoreCtor()
    {
        labsqml::InertRustBridge bridge;
        lightning::accounts::setRustBridgeApiForTest(&bridge);
        const auto unset = qScopeGuard([] {
            lightning::accounts::setRustBridgeApiForTest(nullptr);
        });

        SharedKeyring keyring;
        seedAccount(&keyring, QStringLiteral("@bob:mock.local"));
        seedAccount(&keyring, QStringLiteral("@carol:mock.local"));
        seedAccount(&keyring, QStringLiteral("@alice:mock.local"));
        SettingsManager().setLabsConcurrentAccounts(true);
        qputenv("LIGHTNING_MOCK_RESTORE_DELAY_MS", "400");

        QElapsedTimer ctorTimer;
        ctorTimer.start();
        AppController app(AppController::MockBackend, false, sharedFactory(&keyring));
        const qint64 ctorMs = ctorTimer.elapsed();
        qInfo("STARTUP-PERF ctor3_ms=%lld screen=%d live=%d",
              static_cast<long long>(ctorMs), int(app.currentScreen()),
              int(app.liveAccountsActive()));
        QVERIFY2(ctorMs < 10000, "ctor3 guard");
        QVERIFY(app.liveAccountsActive());
        for (const QString &uid : { QStringLiteral("@bob:mock.local"),
                                    QStringLiteral("@carol:mock.local"),
                                    QStringLiteral("@alice:mock.local") })
            QVERIFY2(app.settings()->hasSavedAccount(uid),
                     qPrintable(QStringLiteral("missing saved account %1").arg(uid)));

        QElapsedTimer restoreTimer;
        restoreTimer.start();
        QTRY_COMPARE_WITH_TIMEOUT(app.currentScreen(),
                                  AppController::MainScreen, 10000);
        qInfo("STARTUP-PERF restore3_to_main_ms=%lld",
              static_cast<long long>(restoreTimer.elapsed()));
        QVERIFY(app.loggedIn());
    }

private:
    QTemporaryDir m_configHome;
    QTemporaryDir m_dataHome;
};

QTEST_MAIN(StartupPerfTest)
#include "StartupPerfTest.moc"
