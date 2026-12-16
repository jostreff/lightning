
#include "auth/AuthManager.h"
#include "matrix/MockMatrixClient.h"

#include <QAccessible>
#include <QFont>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlExpression>
#include <QQmlProperty>
#include <QRectF>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QtTest>

#include <functional>
#include <utility>

namespace {

class DiscoveringClient : public MockMatrixClient
{
    Q_OBJECT
public:
    bool supportsOAuthLogin() const override { return true; }
    bool supportsSsoLogin() const override { return true; }
    void discoverAuthMethods(const QString &homeserver) override
    {
        discoveries.append(homeserver);
    }
    void requestSsoProviders(const QString &homeserver) override
    {
        providerRequests.append(homeserver);
    }
    void beginOAuthLogin(const QString &homeserver) override
    {
        oauthStarts.append(homeserver);
        oauthInFlight = true;
    }
    void beginOAuthSignUp(const QString &homeserver) override
    {
        signUps.append(homeserver);
        oauthInFlight = true;
    }
    void beginSsoLogin(const QString &homeserver, const QString &idpId) override
    {
        ssoStarts.append(homeserver + QLatin1Char('|') + idpId);
        ssoInFlight = true;
    }
    void cancelOAuthLogin() override
    {
        ++oauthCancels;
        if (std::exchange(oauthInFlight, false))
            Q_EMIT loginFailed(QStringLiteral("Sign-in was cancelled."));
    }
    void cancelSsoLogin() override
    {
        ++ssoCancels;
        if (std::exchange(ssoInFlight, false))
            Q_EMIT loginFailed(QStringLiteral("Sign-in was cancelled."));
    }
    void login(const QString &, const QString &user, const QString &) override
    {
        logins.append(user);
    }

    void answer(const QString &homeserver, bool password, bool oauth, bool sso,
                bool reachable = true,
                const QString &resolved = QString(),
                bool canCreate = false, const QString &account = QString(),
                const QString &routeFailure = QString())
    {
        Q_EMIT authDiscoveryDetails(homeserver, {
            { QStringLiteral("reachable"), reachable },
            { QStringLiteral("resolvedHomeserver"), resolved },
            { QStringLiteral("oauthCanCreate"), canCreate },
            { QStringLiteral("accountManagementUrl"), account },
            { QStringLiteral("routeFailure"), routeFailure },
        });
        Q_EMIT authMethodsDiscovered(homeserver, password, oauth, sso);
    }
    void providers(const QString &homeserver, const QVariantList &list)
    {
        Q_EMIT ssoProvidersReceived(homeserver, true, list);
    }
    void launchFails()
    {
        Q_EMIT browserLaunchFailed();
        if (oauthInFlight)
            Q_EMIT oauthBrowserUrlReady(QStringLiteral("http://example.org/authorize"));
        else if (ssoInFlight)
            Q_EMIT ssoBrowserUrlReady(QStringLiteral("http://example.org/sso"));
    }
    void refuseBrowserSignInForSlugCollision()
    {
        oauthInFlight = false;
        Q_EMIT loginFailed(QStringLiteral(
            "This account's local storage name collides with a different "
            "account already saved on this device. Remove that account "
            "first if you want to sign in with this one."));
    }

    bool oauthInFlight = false;
    bool ssoInFlight = false;
    int oauthCancels = 0;
    int ssoCancels = 0;
    QStringList logins;
    QStringList discoveries;
    QStringList providerRequests;
    QStringList oauthStarts;
    QStringList signUps;
    QStringList ssoStarts;
};

class FakeSettings : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QString loginHomeserverPrefill MEMBER prefill NOTIFY prefillChanged)
    Q_PROPERTY(int settingsReadProblem MEMBER readProblem NOTIFY readProblemChanged)
public:
    QString prefill = QStringLiteral("https://example.org");
    int readProblem = 0;
Q_SIGNALS:
    void prefillChanged();
    void readProblemChanged();
};

class FakeNetworkRouteController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool available READ available CONSTANT)
    Q_PROPERTY(QVariantMap route READ route NOTIFY changed)
    Q_PROPERTY(QVariantMap pendingRoute READ pendingRoute NOTIFY changed)
    Q_PROPERTY(bool pendingConfigured READ pendingConfigured NOTIFY changed)
public:
    bool available() const { return false; }
    QVariantMap route() const { return {{QStringLiteral("kind"), QStringLiteral("none")}}; }
    QVariantMap pending() const { return m_pending; }
    QVariantMap pendingRoute() const { return m_pending; }
    bool pendingConfigured() const { return m_configured; }

    Q_INVOKABLE QString save(const QString &, const QString &, int, const QString &,
                             const QString &, bool)
    {
        return QStringLiteral("no_account");
    }
    Q_INVOKABLE QString savePending(const QString &kind, const QString &host, int port,
                                    const QString &username, const QString &password,
                                    bool replacePassword)
    {
        savedPending = {kind, host, QString::number(port), username,
                        QString::number(replacePassword ? 1 : 0)};
        m_pending = {{QStringLiteral("kind"), kind},
                     {QStringLiteral("host"), host},
                     {QStringLiteral("port"), port},
                     {QStringLiteral("username"), username},
                     {QStringLiteral("hasPassword"), !password.isEmpty()}};
        m_configured = kind != QLatin1String("none");
        Q_EMIT changed();
        return {};
    }
    Q_INVOKABLE QString clear()
    {
        return save(QString(), QString(), 0, QString(), QString(), false);
    }
    Q_INVOKABLE QString clearPending()
    {
        return savePending(QStringLiteral("none"), QString(), 0, QString(), QString(), false);
    }

    QStringList savedPending;
    QVariantMap m_pending{{QStringLiteral("kind"), QStringLiteral("none")}};
    bool m_configured = false;
Q_SIGNALS:
    void changed();
};

class FakeAccounts : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QString activeUserId MEMBER activeUserId NOTIFY activeUserIdChanged)
    Q_PROPERTY(bool hasActiveAccount READ hasActiveAccount CONSTANT)
    Q_PROPERTY(QVariantList accounts MEMBER accountList)
public:
    void setActiveUserId(const QString &userId)
    {
        if (activeUserId == userId)
            return;
        activeUserId = userId;
        Q_EMIT activeUserIdChanged();
    }
    bool hasActiveAccount() const { return false; }

    QString activeUserId;
    QVariantList accountList;
Q_SIGNALS:
    void activeUserIdChanged();
};

class FakeApp : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QObject *auth READ authObject CONSTANT)
    Q_PROPERTY(QObject *networkRoute READ networkRouteObject CONSTANT)
    Q_PROPERTY(QObject *settings READ settingsObject CONSTANT)
    Q_PROPERTY(QObject *accounts READ accountsObject CONSTANT)
    Q_PROPERTY(QString backendName READ backendName CONSTANT)
    Q_PROPERTY(bool loggedIn READ loggedIn CONSTANT)
    Q_PROPERTY(bool liveAccountsActive READ liveAccountsActive NOTIFY
                   liveAccountsActiveChanged)
    Q_PROPERTY(QString localSessionFailureReasonCode MEMBER failureReason
                   NOTIFY localSessionFailureChanged)
    Q_PROPERTY(QString localSessionFailureUserId MEMBER failureUserId
                   NOTIFY localSessionFailureChanged)
    Q_PROPERTY(QString localSessionFailureHomeserver MEMBER failureHomeserver
                   NOTIFY localSessionFailureChanged)
    Q_PROPERTY(QStringList accountRemovalLeftovers MEMBER leftovers
                   NOTIFY localSessionFailureChanged)
    Q_PROPERTY(bool signInErrorExplainedByCard MEMBER explainedByCard
                   NOTIFY localSessionFailureChanged)
public:
    explicit FakeApp(AuthManager *auth) : m_auth(auth) {}
    QObject *authObject() const { return m_auth; }
    QObject *networkRouteObject() { return &networkRoute; }
    QObject *settingsObject() { return &settings; }
    QObject *accountsObject() { return &accountsStub; }
    QString backendName() const { return QStringLiteral("rust"); }
    bool loggedIn() const { return false; }
    bool liveAccountsActive() const { return m_liveAccountsActive; }
    void setLiveAccountsActive(bool on)
    {
        if (m_liveAccountsActive == on)
            return;
        m_liveAccountsActive = on;
        Q_EMIT liveAccountsActiveChanged();
    }
    QString empty() const { return {}; }

    Q_INVOKABLE bool localResetHelpsFor(const QString &) const { return false; }
    Q_INVOKABLE bool showMain()
    {
        ++mainShown;
        if (m_auth->browserLoginInProgress())
            m_auth->cancelBrowserLogin();
        return true;
    }
    Q_INVOKABLE void switchToAccount(const QString &userId) { switched.append(userId); }
    Q_INVOKABLE void repairLocalSession() {}
    Q_INVOKABLE void removeAccount(const QString &userId) { removed.append(userId); }
    Q_INVOKABLE void retryAccountRemoval() { ++retries; }

    void fail(const QString &reason, const QString &userId, const QString &homeserver)
    {
        failureReason = reason;
        failureUserId = userId;
        failureHomeserver = homeserver;
        Q_EMIT localSessionFailureChanged();
    }
    Q_INVOKABLE void copySessionDiagnostics() {}

    FakeSettings settings;
    FakeNetworkRouteController networkRoute;
    FakeAccounts accountsStub;
    QString failureReason;
    QString failureUserId;
    QString failureHomeserver;
    QStringList switched;
    QStringList removed;
    QStringList leftovers;
    bool explainedByCard = true;
    bool m_liveAccountsActive = false;
    int retries = 0;
    int mainShown = 0;

Q_SIGNALS:
    void localSessionFailureChanged();
    void liveAccountsActiveChanged();
    void localRustStoreResetResult(bool ok, const QString &message);

private:
    AuthManager *m_auth;
};

QVariantMap provider(const QString &id, const QString &name, const QString &brand)
{
    return { { QStringLiteral("id"), id }, { QStringLiteral("name"), name },
             { QStringLiteral("icon"), QString() }, { QStringLiteral("brand"), brand } };
}

const QString kServer = QStringLiteral("https://example.org");

}

class LoginScreenQmlTest : public QObject
{
    Q_OBJECT

    DiscoveringClient *m_client = nullptr;
    AuthManager *m_auth = nullptr;
    FakeApp *m_app = nullptr;
    QQmlApplicationEngine *m_engine = nullptr;
    QQuickWindow *m_window = nullptr;
    QQuickItem *m_root = nullptr;
    QStringList m_warnings;

    QQuickItem *find(const QString &name) const
    {
        std::function<QQuickItem *(QQuickItem *)> walk = [&](QQuickItem *node) -> QQuickItem * {
            if (node->objectName() == name)
                return node;
            for (QQuickItem *child : node->childItems()) {
                if (QQuickItem *hit = walk(child))
                    return hit;
            }
            return nullptr;
        };
        return walk(m_root);
    }
    QList<QQuickItem *> findAll(const QString &name) const
    {
        QList<QQuickItem *> out;
        std::function<void(QQuickItem *)> walk = [&](QQuickItem *node) {
            if (node->objectName() == name)
                out.append(node);
            for (QQuickItem *child : node->childItems())
                walk(child);
        };
        walk(m_root);
        return out;
    }
    bool shown(const QString &name) const
    {
        QQuickItem *item = find(name);
        return item && item->isVisible();
    }
    bool effectivelyVisible(QQuickItem *item) const
    {
        if (!item)
            return false;
        for (QQuickItem *p = item; p; p = p->parentItem()) {
            if (!p->isVisible())
                return false;
        }
        return true;
    }
    QQuickItem *visibleTextItem(const QString &wanted) const
    {
        std::function<QQuickItem *(QQuickItem *)> walk = [&](QQuickItem *node) -> QQuickItem * {
            if (node->property("text").toString() == wanted
                    && effectivelyVisible(node))
                return node;
            for (QQuickItem *child : node->childItems()) {
                if (QQuickItem *hit = walk(child))
                    return hit;
            }
            return nullptr;
        };
        return walk(m_root);
    }
    QString text(const QString &name) const
    {
        QQuickItem *item = find(name);
        return item ? item->property("text").toString() : QString();
    }
    QString accessibleName(QQuickItem *item) const
    {
        return QQmlProperty(item, QStringLiteral("Accessible.name"),
                            qmlContext(item)).read().toString();
    }
    void click(const QString &name)
    {
        QQuickItem *item = find(name);
        QVERIFY2(item, qPrintable(name));
        QVERIFY2(QMetaObject::invokeMethod(item, "clicked"), qPrintable(name));
    }

    QPointF placed(QQuickItem *item)
    {
        QCoreApplication::processEvents();
        (void)m_window->grabWindow();
        return item->mapToScene(QPointF(0, 0));
    }

    void typeServer(const QString &server)
    {
        QQuickItem *field = find(QStringLiteral("homeserverField"));
        QVERIFY(field);
        if (!field->isVisible())
            click(QStringLiteral("serverChangeButton"));
        field->setProperty("text", server);
        QMetaObject::invokeMethod(field, "accepted");
        QMetaObject::invokeMethod(field, "editingFinished");
        QCoreApplication::processEvents();
    }

    void loadScreen()
    {
        m_engine = new QQmlApplicationEngine;
        connect(m_engine, &QQmlEngine::warnings, this,
                [this](const QList<QQmlError> &warnings) {
                    for (const QQmlError &w : warnings)
                        m_warnings.append(w.toString());
                });
        m_engine->rootContext()->setContextProperty(QStringLiteral("app"), m_app);
        if (m_rtl) {
            QQmlComponent component(m_engine);
            component.setData(
                "import QtQuick\nimport MatrixClient\n"
                "LoginScreen { LayoutMirroring.enabled: true; "
                "LayoutMirroring.childrenInherit: true }",
                QUrl(QStringLiteral("file:///rtl.qml")));
            m_root = qobject_cast<QQuickItem *>(component.create(m_engine->rootContext()));
            QVERIFY2(m_root, qPrintable(component.errorString()));
        } else {
        QSignalSpy created(m_engine, &QQmlApplicationEngine::objectCreated);
        m_engine->loadFromModule(QStringLiteral("MatrixClient"), QStringLiteral("LoginScreen"));
        if (created.isEmpty())
            QVERIFY(created.wait(8000));
        m_root = qobject_cast<QQuickItem *>(created.at(0).at(0).value<QObject *>());
        }
        QVERIFY2(m_root, "LoginScreen.qml failed to load; the warning above names why");
        m_window = new QQuickWindow;
        m_window->resize(900, 900);
        m_root->setParentItem(m_window->contentItem());
        m_root->setSize(QSizeF(900, 900));
        m_window->show();
        QVERIFY(QTest::qWaitForWindowExposed(m_window));
        m_window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(m_window));
    }

    bool m_rtl = false;

    void unloadScreen()
    {
        delete m_window;
        m_window = nullptr;
        m_root = nullptr;
        delete m_engine;
        m_engine = nullptr;
        m_client->discoveries.clear();
    }

private slots:
    void initTestCase()
    {
        QVERIFY2(QFontDatabase::addApplicationFont(
                     QStringLiteral(":/qt/qml/MatrixClient/data/fonts/"
                                    "Manrope[wght].ttf")) >= 0,
                 "the bundled Manrope face is not available");
        QFont uiFont(QStringLiteral("Manrope"));
        uiFont.setPixelSize(14);
        QGuiApplication::setFont(uiFont);
    }

    void init()
    {
        m_warnings.clear();
        m_client = new DiscoveringClient;
        m_auth = new AuthManager(m_client);
        m_app = new FakeApp(m_auth);
        loadScreen();
        if (QTest::currentTestFailed())
            return;
        QCOMPARE(m_client->discoveries, QStringList{ kServer });
    }

    void cleanup()
    {
        delete m_window;
        m_window = nullptr;
        m_root = nullptr;
        delete m_engine;
        delete m_app;
        delete m_auth;
        delete m_client;
    }

    void aServerWithItsOwnPageShowsOnlyThatWayIn()
    {
        QVERIFY(shown(QStringLiteral("homeserverField")));
        QCOMPARE(text(QStringLiteral("serverStatusLabel")), QStringLiteral("Checking…"));
        m_client->answer(kServer, true, true, true, true,
                         QStringLiteral("https://matrix-client.example.org/"), true,
                         QStringLiteral("https://account.example.org/account/"));
        QCoreApplication::processEvents();

        QVERIFY(shown(QStringLiteral("serverSummary")));
        QVERIFY(!shown(QStringLiteral("homeserverField")));
        QCOMPARE(text(QStringLiteral("serverNameLabel")), QStringLiteral("example.org"));
        QCOMPARE(text(QStringLiteral("serverStatusLabel")), QStringLiteral("Found"));
        QVERIFY(!shown(QStringLiteral("serverNotEncryptedChip")));

        QVERIFY(shown(QStringLiteral("browserLoginButton")));
        QCOMPARE(text(QStringLiteral("browserLoginButton")),
                 QStringLiteral("Continue with example.org"));
        QCOMPARE(find(QStringLiteral("browserLoginButton"))->property("kind").toString(),
                 QStringLiteral("primary"));
        QVERIFY(!shown(QStringLiteral("passwordForm")));
        QVERIFY(!shown(QStringLiteral("ssoLoginButton")));
        QVERIFY(!shown(QStringLiteral("ssoProviderGrid")));
        QVERIFY(shown(QStringLiteral("createAccountButton")));
        QVERIFY(shown(QStringLiteral("forgotPasswordButton")));
        QVERIFY(m_client->providerRequests.isEmpty());

        click(QStringLiteral("createAccountButton"));
        QCOMPARE(m_client->signUps, QStringList{ kServer });
        QVERIFY(m_client->oauthStarts.isEmpty());
        QVERIFY(shown(QStringLiteral("browserLoginCancelButton")));
        QVERIFY(!shown(QStringLiteral("browserLoginButton")));
        QVERIFY(!shown(QStringLiteral("accountLinks")));
    }

    void aPasswordServerWithProvidersShowsBothWithRealLogos()
    {
        m_client->answer(kServer, true, false, true, true, QStringLiteral("https://example.org/"));
        QTRY_COMPARE(m_client->providerRequests, QStringList{ kServer });
        m_client->providers(kServer, {
            provider(QStringLiteral("oidc-google"), QStringLiteral("Google"), QStringLiteral("google")),
            provider(QStringLiteral("oidc-gitlab"), QStringLiteral("GitLab"), QStringLiteral("gitlab")),
            provider(QStringLiteral("oidc-kc"), QStringLiteral("Keycloak"),
                     QStringLiteral("constructor")),
            provider(QStringLiteral("oidc-proto"), QStringLiteral("Example"),
                     QStringLiteral("__proto__")),
        });
        QCoreApplication::processEvents();

        QVERIFY(shown(QStringLiteral("passwordForm")));
        QVERIFY(shown(QStringLiteral("userField")));
        QVERIFY(shown(QStringLiteral("passField")));
        QVERIFY(!shown(QStringLiteral("browserLoginButton")));
        QCOMPARE(text(QStringLiteral("loginAlternativesDivider")),
                 QStringLiteral("Or continue with"));
        QVERIFY(shown(QStringLiteral("ssoProviderGrid")));
        QVERIFY(!shown(QStringLiteral("ssoLoginButton")));

        const QStringList names = { QStringLiteral("Google"), QStringLiteral("GitLab"),
                                    QStringLiteral("Keycloak"), QStringLiteral("Example") };
        const QStringList brands = { QStringLiteral("google"), QStringLiteral("gitlab"),
                                     QStringLiteral("generic"), QStringLiteral("generic") };
        for (int i = 0; i < names.size(); ++i) {
            QQuickItem *button = find(QStringLiteral("ssoProviderButton%1").arg(i));
            QVERIFY(button && button->isVisible());
            QCOMPARE(button->property("text").toString(), names.at(i));
            QQuickItem *logo = nullptr;
            for (QQuickItem *child : button->childItems())
                if (child->objectName() == QLatin1String("providerLogo"))
                    logo = child;
            QVERIFY2(logo, qPrintable(names.at(i)));
            QVERIFY(logo->isVisible());
            QCOMPARE(logo->property("shownBrand").toString(), brands.at(i));
        }
        QVERIFY(!shown(QStringLiteral("accountLinks")));

        click(QStringLiteral("ssoProviderButton1"));
        QCOMPARE(m_client->ssoStarts, QStringList{ kServer + QStringLiteral("|oidc-gitlab") });
        QVERIFY(!shown(QStringLiteral("passwordForm")));
        QVERIFY(shown(QStringLiteral("browserLoginCancelButton")));
        m_client->launchFails();
        QTRY_VERIFY(!m_auth->browserLoginInProgress());
        QVERIFY(!shown(QStringLiteral("browserLoginCancelButton")));
        QVERIFY(shown(QStringLiteral("passwordForm")));
        QVERIFY(shown(QStringLiteral("loginErrorLabel")));
        QVERIFY(!shown(QStringLiteral("loginErrorLabelNoForm")));
        QVERIFY(text(QStringLiteral("loginErrorLabel")).contains(QStringLiteral("browser")));
    }

    void aBrowserThatWillNotOpenLeavesTheUsernameFocused()
    {
        m_client->answer(kServer, true, true, false, true, QStringLiteral("https://example.org/"));
        QCoreApplication::processEvents();
        QVERIFY(shown(QStringLiteral("browserLoginButton")));
        click(QStringLiteral("browserLoginButton"));
        m_client->launchFails();
        QTRY_VERIFY(!m_auth->browserLoginInProgress());
        QTRY_VERIFY(shown(QStringLiteral("passwordForm")));
        QQuickItem *user = find(QStringLiteral("userField"));
        QVERIFY(user);
        QTRY_VERIFY(user->hasActiveFocus());
    }

    void aPasswordOnlyServerShowsNoBrowserSignIn()
    {
        m_client->answer(kServer, true, false, false, true,
                         QStringLiteral("https://example.org/"));
        QTRY_VERIFY(shown(QStringLiteral("passwordForm")));
        QCOMPARE(text(QStringLiteral("serverStatusLabel")), QStringLiteral("Found"));
        QVERIFY(!shown(QStringLiteral("browserLoginButton")));
        QVERIFY(!shown(QStringLiteral("ssoLoginButton")));
        QVERIFY(!shown(QStringLiteral("ssoProviderGrid")));
        QVERIFY(!shown(QStringLiteral("browserLoginRetryButton")));
        QVERIFY(!shown(QStringLiteral("browserLoginRetryButtonNoForm")));
    }

    void aFailedBrowserSignInBeforeThePageOffersRetry()
    {
        m_client->answer(kServer, true, true, false, true,
                         QStringLiteral("https://example.org/"));
        QTRY_VERIFY(shown(QStringLiteral("browserLoginButton")));
        click(QStringLiteral("browserLoginButton"));
        QCOMPARE(m_client->oauthStarts, QStringList{ kServer });
        QVERIFY(m_auth->browserLoginInProgress());

        Q_EMIT m_client->loginFailed(QStringLiteral(
            "Lightning couldn't reach the server to start sign-in in your "
            "browser. Check your connection and the server address, then try again."));
        QTRY_VERIFY(!m_auth->browserLoginInProgress());
        QVERIFY(m_auth->browserLoginRetryable());
        QTRY_VERIFY(shown(QStringLiteral("browserLoginRetryButtonNoForm")));
        QVERIFY(!shown(QStringLiteral("passwordForm")));
        QVERIFY(!shown(QStringLiteral("browserLoginRetryButton")));
        QVERIFY(text(QStringLiteral("loginErrorLabelNoForm"))
                    .contains(QStringLiteral("couldn't reach")));

        click(QStringLiteral("browserLoginRetryButtonNoForm"));
        QCOMPARE(m_client->oauthStarts.size(), 2);
        QVERIFY(m_auth->browserLoginInProgress());
        QVERIFY(!m_auth->browserLoginRetryable());
    }

    void aForcedRediscoveryWithdrawsTheBrowserRetry()
    {
        m_client->answer(kServer, true, true, false, true,
                         QStringLiteral("https://example.org/"));
        QTRY_VERIFY(shown(QStringLiteral("browserLoginButton")));
        click(QStringLiteral("browserLoginButton"));
        QCOMPARE(m_client->oauthStarts, QStringList{ kServer });

        Q_EMIT m_client->loginFailed(QStringLiteral(
            "Lightning couldn't reach the server to start sign-in in your "
            "browser. Check your connection and the server address, then try again."));
        QTRY_VERIFY(!m_auth->browserLoginInProgress());
        QVERIFY(m_auth->browserLoginRetryable());
        QTRY_VERIFY(shown(QStringLiteral("browserLoginRetryButtonNoForm")));

        m_auth->discoverAuthMethods(kServer, true);
        QCoreApplication::processEvents();
        QCOMPARE(m_auth->discoveryState(), QStringLiteral("probing"));
        QVERIFY(!m_auth->browserLoginRetryable());
        QVERIFY(!shown(QStringLiteral("browserLoginRetryButtonNoForm")));
    }

    void aFailedSsoSignInBeforeThePageOffersRetry()
    {
        m_client->answer(kServer, false, false, true, true,
                         QStringLiteral("https://example.org/"));
        QTRY_VERIFY(shown(QStringLiteral("ssoLoginButton")));
        QVERIFY(!shown(QStringLiteral("passwordForm")));
        QVERIFY(!shown(QStringLiteral("browserLoginButton")));
        click(QStringLiteral("ssoLoginButton"));
        QCOMPARE(m_client->ssoStarts, QStringList{ kServer + QStringLiteral("|") });
        QVERIFY(m_auth->browserLoginInProgress());

        Q_EMIT m_client->loginFailed(QStringLiteral(
            "Lightning couldn't reach the server to start sign-in in your "
            "browser. Check your connection and the server address, then try again."));
        QTRY_VERIFY(!m_auth->browserLoginInProgress());
        QVERIFY(m_auth->browserLoginRetryable());
        QTRY_VERIFY(shown(QStringLiteral("browserLoginRetryButtonNoForm")));
        QVERIFY(text(QStringLiteral("loginErrorLabelNoForm"))
                    .contains(QStringLiteral("couldn't reach")));

        click(QStringLiteral("browserLoginRetryButtonNoForm"));
        QCOMPARE(m_client->ssoStarts.size(), 2);
        QVERIFY(m_auth->browserLoginInProgress());
    }

    void aBrowserThatWillNotOpenOffersRetryFromThePasswordForm()
    {
        m_client->answer(kServer, true, true, false, true,
                         QStringLiteral("https://example.org/"));
        QTRY_VERIFY(shown(QStringLiteral("browserLoginButton")));
        click(QStringLiteral("browserLoginButton"));
        m_client->launchFails();
        QTRY_VERIFY(!m_auth->browserLoginInProgress());
        QTRY_VERIFY(shown(QStringLiteral("passwordForm")));
        QTRY_VERIFY(shown(QStringLiteral("browserLoginRetryButton")));
        QVERIFY(!shown(QStringLiteral("browserLoginRetryButtonNoForm")));
        QVERIFY(text(QStringLiteral("loginErrorLabel")).contains(QStringLiteral("browser")));

        click(QStringLiteral("browserLoginRetryButton"));
        QCOMPARE(m_client->oauthStarts.size(), 2);
        QVERIFY(m_auth->browserLoginInProgress());
    }

    void editingTheServerWipesATypedPassword()
    {
        m_client->answer(kServer, true, false, false);
        QCoreApplication::processEvents();
        QQuickItem *pass = find(QStringLiteral("passField"));
        QVERIFY(pass);
        QMetaObject::invokeMethod(pass, "forceActiveFocus");
        for (const char c : QByteArray("hunter2"))
            QTest::keyClick(m_window, c);
        QCOMPARE(pass->property("text").toString(), QStringLiteral("hunter2"));
        click(QStringLiteral("serverChangeButton"));
        QQuickItem *field = find(QStringLiteral("homeserverField"));
        QTRY_VERIFY(field->hasActiveFocus());
        QTest::keyClick(m_window, Qt::Key_X);
        QCOMPARE(pass->property("text").toString(), QString());
    }

    void enterOnAnUnchangedServerKeepsThePasswordForm()
    {
        m_client->answer(kServer, true, true, false, true,
                         QStringLiteral("https://example.org/"));
        QCoreApplication::processEvents();
        click(QStringLiteral("passwordInsteadButton"));
        QTRY_VERIFY(shown(QStringLiteral("passwordForm")));
        click(QStringLiteral("serverChangeButton"));
        QQuickItem *field = find(QStringLiteral("homeserverField"));
        QTRY_VERIFY(field->hasActiveFocus());
        QMetaObject::invokeMethod(field, "accepted");
        QCoreApplication::processEvents();
        QVERIFY(shown(QStringLiteral("passwordForm")));
        QVERIFY(!shown(QStringLiteral("browserLoginButton")));
        QCOMPARE(m_auth->discoveryState(), QStringLiteral("done"));
    }

    void typingANewServerClearsTheOldAnswer()
    {
        m_client->answer(kServer, true, true, false, true,
                         QStringLiteral("https://example.org/"));
        QCoreApplication::processEvents();
        QCOMPARE(text(QStringLiteral("serverStatusLabel")), QStringLiteral("Found"));
        QVERIFY(text(QStringLiteral("browserLoginButton")).contains(QStringLiteral("example")));
        click(QStringLiteral("serverChangeButton"));
        QQuickItem *field = find(QStringLiteral("homeserverField"));
        QTRY_VERIFY(field->hasActiveFocus());
        QTest::keyClick(m_window, Qt::Key_X);
        QVERIFY2(text(QStringLiteral("serverStatusLabel")) != QStringLiteral("Found"),
                 qPrintable(text(QStringLiteral("serverStatusLabel"))));
        QCOMPARE(text(QStringLiteral("browserLoginButton")), QStringLiteral("Continue"));
    }

    void aFailedSignInFocusesThePasswordWithoutSelectingItAndHasAnIcon()
    {
        m_client->answer(kServer, true, false, false, true,
                         QStringLiteral("https://example.org/"));
        QCoreApplication::processEvents();
        QQuickItem *user = find(QStringLiteral("userField"));
        QQuickItem *pass = find(QStringLiteral("passField"));
        user->setProperty("text", QStringLiteral("alice"));
        pass->setProperty("text", QStringLiteral("wrong"));
        click(QStringLiteral("loginSubmitButton"));
        Q_EMIT m_client->loginFailed(QStringLiteral("Wrong username or password."));
        QCoreApplication::processEvents();
        QTRY_VERIFY(pass->hasActiveFocus());
        QVERIFY(pass->property("selectedText").toString().isEmpty());
        QCOMPARE(pass->property("text").toString(), QStringLiteral("wrong"));
        QVERIFY(shown(QStringLiteral("loginErrorIcon")));
    }

    void mirroredThePasswordTextClearsTheRevealToggle()
    {
        unloadScreen();
        m_rtl = true;
        loadScreen();
        m_rtl = false;
        if (QTest::currentTestFailed())
            return;
        m_client->answer(kServer, true, false, false, true,
                         QStringLiteral("https://example.org/"));
        QCoreApplication::processEvents();
        QQuickItem *pass = find(QStringLiteral("passField"));
        QQuickItem *eye = find(QStringLiteral("passwordRevealToggle"));
        QVERIFY(pass && eye);
        (void)placed(pass);
        QVERIFY2(eye->x() < pass->width() / 2, "the toggle is not at the left");
        QVERIFY2(pass->property("leftPadding").toDouble() >= eye->x() + eye->width(),
                 qPrintable(QStringLiteral("text starts under the toggle: leftPadding %1 mirrored %2 eye x %3 w %4")
                                .arg(pass->property("leftPadding").toDouble())
                                .arg(true)
                                .arg(eye->x()).arg(eye->width())));
    }

    void theFormHasMiddleClickAutoscroll()
    {
        QQuickItem *scroller = find(QStringLiteral("loginMiddleClickScroller"));
        QVERIFY(scroller);
        QCOMPARE(scroller->property("view").value<QObject *>(),
                 static_cast<QObject *>(find(QStringLiteral("loginFlick"))));
    }

    void tabKeepsTheFocusedControlInView()
    {
        m_client->answer(kServer, true, false, false);
        QCoreApplication::processEvents();
        m_window->resize(640, 360);
        m_root->setSize(QSizeF(640, 360));
        QCoreApplication::processEvents();
        QQuickItem *flick = find(QStringLiteral("loginFlick"));
        QVERIFY(flick);
        QVERIFY2(flick->property("contentHeight").toReal() > flick->height() + 40,
                 "the form must overflow for this to mean anything");
        QQuickItem *user = find(QStringLiteral("userField"));
        QMetaObject::invokeMethod(user, "forceActiveFocus");
        bool scrolled = false;
        for (int i = 0; i < 6; ++i) {
            QTest::keyClick(m_window, Qt::Key_Tab);
            QCoreApplication::processEvents();
            QQuickItem *item = m_window->activeFocusItem();
            if (!item)
                continue;
            bool inside = false;
            for (QQuickItem *p = item; p; p = p->parentItem())
                inside = inside || p == flick;
            if (!inside)
                continue;
            const QPointF at = item->mapToScene(QPointF(0, 0));
            QVERIFY2(at.y() >= flick->mapToScene(QPointF(0, 0)).y() - 1
                         && at.y() + item->height()
                                <= flick->mapToScene(QPointF(0, flick->height())).y() + 1,
                     qPrintable(QStringLiteral("focus item %1 out of view at y=%2 after tab %3")
                                    .arg(item->objectName()).arg(at.y()).arg(i)));
            scrolled = scrolled || flick->property("contentY").toReal() > 0;
        }
        QVERIFY(scrolled);
    }

    void aSingleSignOnServerHasNoPasswordForm()
    {
        m_client->answer(kServer, false, false, true, true, QStringLiteral("https://example.org/"));
        QTRY_COMPARE(m_client->providerRequests, QStringList{ kServer });
        m_client->providers(kServer, { provider(QStringLiteral("oidc-salsa"),
                                                QStringLiteral("Salsa"), QString()) });
        QCoreApplication::processEvents();

        QVERIFY(!shown(QStringLiteral("passwordForm")));
        QQuickItem *button = find(QStringLiteral("ssoProviderButton0"));
        QVERIFY(button && button->isVisible());
        QCOMPARE(button->property("text").toString(), QStringLiteral("Continue with Salsa"));
        QCOMPARE(button->property("kind").toString(), QStringLiteral("primary"));
        QVERIFY(text(QStringLiteral("ssoLoginHint")).contains(QStringLiteral("Salsa")));
    }

    void anUnreachableServerSaysSoAndOffersARetry()
    {
        m_client->answer(kServer, false, false, false, false);
        QCoreApplication::processEvents();
        QCOMPARE(text(QStringLiteral("serverStatusLabel")),
                 QStringLiteral("Can't reach this server. Check the address."));
        QVERIFY(shown(QStringLiteral("homeserverField")));
        QVERIFY(shown(QStringLiteral("serverRetryButton")));
        QVERIFY(!shown(QStringLiteral("passwordForm")));
        QVERIFY(!shown(QStringLiteral("browserLoginButton")));

        click(QStringLiteral("serverRetryButton"));
        QCOMPARE(m_client->discoveries.size(), 2);
        QCOMPARE(text(QStringLiteral("serverStatusLabel")), QStringLiteral("Checking…"));
    }

    void aProxyThatCannotBeReachedSaysSoAtDiscovery()
    {
        m_client->answer(kServer, false, false, false, false, QString(), false, QString(),
                         QStringLiteral("proxy_unreachable"));
        QCoreApplication::processEvents();
        QCOMPARE(m_auth->discoveryProblem(), QStringLiteral("proxy_unreachable"));
        QVERIFY2(text(QStringLiteral("serverStatusLabel"))
                     .startsWith(QStringLiteral("Can't reach the proxy.")),
                 qPrintable(text(QStringLiteral("serverStatusLabel"))));
        QVERIFY(shown(QStringLiteral("serverRetryButton")));
        QVERIFY(!shown(QStringLiteral("passwordForm")));
    }

    void theSignInScreenOffersAProxyBeforeAnyAccountExists()
    {
        m_client->answer(kServer, true, false, false);
        QCoreApplication::processEvents();
        QVERIFY(shown(QStringLiteral("loginNetworkRouteButton")));
        QVERIFY(!effectivelyVisible(find(QStringLiteral("loginNetworkRouteSettings"))));

        click(QStringLiteral("loginNetworkRouteButton"));
        QCoreApplication::processEvents();
        QQuickItem *editor = find(QStringLiteral("loginNetworkRouteSettings"));
        QVERIFY(editor && effectivelyVisible(editor));
        QCOMPARE(editor->property("pendingMode").toBool(), true);

        QQuickItem *host = find(QStringLiteral("networkRouteHostField"));
        QQuickItem *port = find(QStringLiteral("networkRoutePortField"));
        QVERIFY(host && port);
        host->setProperty("text", QStringLiteral("127.0.0.1"));
        port->setProperty("text", QStringLiteral("1080"));
        QQuickItem *kind = find(QStringLiteral("networkRouteKindCombo"));
        QVERIFY(kind);
        kind->setProperty("currentIndex", 2);
        QCoreApplication::processEvents();

        QQuickItem *save = find(QStringLiteral("networkRouteSaveButton"));
        QVERIFY(save);
        QCOMPARE(save->property("enabled").toBool(), true);
        click(QStringLiteral("networkRouteSaveButton"));
        QCoreApplication::processEvents();

        QCOMPARE(m_app->networkRoute.savedPending,
                 QStringList({QStringLiteral("socks5"), QStringLiteral("127.0.0.1"),
                              QStringLiteral("1080"), QString(), QStringLiteral("0")}));
        // Saving re-checks the server through the new proxy.
        QCOMPARE(m_client->discoveries.size(), 2);
        QCOMPARE(m_client->discoveries.last(), kServer);
    }

    void aForcedRecheckWhileProbingRunsWhenTheProbeAnswers()
    {
        // init() already started the first probe for kServer.
        QCOMPARE(m_client->discoveries.size(), 1);
        m_auth->discoverAuthMethods(kServer, true);
        QCOMPARE(m_client->discoveries.size(), 1);

        m_client->answer(kServer, true, false, false);
        QCoreApplication::processEvents();
        QCOMPARE(m_client->discoveries.size(), 2);
        QCOMPARE(m_client->discoveries.last(), kServer);

        m_client->answer(kServer, true, false, false);
        QCoreApplication::processEvents();
        QCOMPARE(m_client->discoveries.size(), 2);
    }

    void textThatIsNotAnAddressIsNotAsked()
    {
        m_client->answer(kServer, true, false, false);
        QCoreApplication::processEvents();
        typeServer(QStringLiteral("alice:secret@example.org"));
        QCOMPARE(m_client->discoveries.size(), 1);
        QCOMPARE(text(QStringLiteral("serverStatusLabel")),
                 QStringLiteral("That is not a server address. Enter one like matrix.org."));
        QVERIFY(!shown(QStringLiteral("serverRetryButton")));
        QVERIFY(!shown(QStringLiteral("passwordForm")));
    }

    void thePlainHttpWarningFollowsTheResolvedUrl()
    {
        m_client->answer(kServer, true, false, false, true,
                         QStringLiteral("http://192.168.1.20:8008/"));
        QCoreApplication::processEvents();
        QVERIFY(shown(QStringLiteral("serverNotEncryptedChip")));
        QVERIFY(shown(QStringLiteral("passwordForm")));

        typeServer(QStringLiteral("http://localhost:8008"));
        m_client->answer(QStringLiteral("http://localhost:8008"), true, false, false, true,
                         QStringLiteral("http://localhost:8008/"));
        QCoreApplication::processEvents();
        QTRY_VERIFY(shown(QStringLiteral("serverSummary")));
        QVERIFY(!shown(QStringLiteral("serverNotEncryptedChip")));
        QCOMPARE(text(QStringLiteral("serverNameLabel")), QStringLiteral("http://localhost:8008"));
    }

    void changeEditsTheServerAndEscapeKeepsIt()
    {
        m_client->answer(kServer, true, false, false);
        QCoreApplication::processEvents();
        QVERIFY(shown(QStringLiteral("serverSummary")));
        QQuickItem *field = find(QStringLiteral("homeserverField"));
        const QPointF fieldAt = placed(field);
        const QPointF userAt = placed(find(QStringLiteral("userField")));
        QVERIFY2(userAt.y() > fieldAt.y(), "the form was read before it was laid out");

        click(QStringLiteral("serverChangeButton"));
        QVERIFY(field->isVisible());
        QTRY_VERIFY(field->hasActiveFocus());
        field->setProperty("text", QStringLiteral("somewhere.else"));
        QTest::keyClick(m_window, Qt::Key_Escape);
        QTRY_VERIFY(shown(QStringLiteral("serverSummary")));
        QCOMPARE(field->property("text").toString(), kServer);
        QCOMPARE(m_client->discoveries.size(), 1);
        QCOMPARE(placed(field), fieldAt);
        QCOMPARE(placed(find(QStringLiteral("userField"))), userAt);
    }

    void theFieldsStayPutWhenTheWaysChange()
    {
        QQuickItem *field = find(QStringLiteral("homeserverField"));
        const QPointF before = placed(field);
        m_client->answer(kServer, true, false, true);
        QTRY_COMPARE(m_client->providerRequests, QStringList{ kServer });
        m_client->providers(kServer, {
            provider(QStringLiteral("a"), QStringLiteral("A"), QString()),
            provider(QStringLiteral("b"), QStringLiteral("B"), QString()),
            provider(QStringLiteral("c"), QStringLiteral("C"), QString()),
        });
        QCoreApplication::processEvents();
        const QPointF userAt = placed(find(QStringLiteral("userField")));
        QVERIFY2(userAt.y() > before.y(), "the form was read before it was laid out");
        QCOMPARE(placed(find(QStringLiteral("serverSummary"))), before);

        typeServer(QStringLiteral("other.example"));
        QCOMPARE(placed(field), before);
        m_client->answer(QStringLiteral("https://other.example"), true, false, false);
        QCoreApplication::processEvents();
        QTRY_VERIFY(shown(QStringLiteral("userField")));
        QCOMPARE(placed(find(QStringLiteral("userField"))), userAt);
    }

    void aBlockingSessionOffersOpenAndRemove()
    {
        const QString dave = QStringLiteral("@dave:example.org");
        m_app->fail(QStringLiteral("existing_store_requires_restore"), dave, kServer);
        QCoreApplication::processEvents();
        QVERIFY(shown(QStringLiteral("loginRepairCard")));
        QVERIFY(text(QStringLiteral("loginRepairBody")).contains(dave));
        QVERIFY(shown(QStringLiteral("loginRepairOpenAccount")));
        QVERIFY(shown(QStringLiteral("loginRepairRemoveAccount")));
        QVERIFY(!shown(QStringLiteral("loginRepairPrimaryAction")));

        click(QStringLiteral("loginRepairOpenAccount"));
        QCOMPARE(m_app->switched, QStringList{ dave });

        click(QStringLiteral("loginRepairRemoveAccount"));
        QObject *dialog = m_window->contentItem()->findChild<QObject *>(
            QStringLiteral("loginRepairConfirmDialog"));
        if (!dialog)
            dialog = m_root->findChild<QObject *>(QStringLiteral("loginRepairConfirmDialog"));
        QVERIFY(dialog);
        QTRY_VERIFY(dialog->property("visible").toBool());
        QQuickItem *confirm = nullptr;
        std::function<void(QQuickItem *)> walk = [&](QQuickItem *node) {
            if (node->objectName() == QLatin1String("loginRepairConfirmAction"))
                confirm = node;
            for (QQuickItem *child : node->childItems())
                walk(child);
        };
        walk(m_window->contentItem());
        QVERIFY(confirm);
        QVERIFY(QMetaObject::invokeMethod(confirm, "clicked"));
        QCOMPARE(m_app->removed, QStringList{ dave });
    }

    void removeDialogWording_data()
    {
        QTest::addColumn<bool>("live");
        QTest::addColumn<QString>("active");
        QTest::addColumn<bool>("serverText");
        const QString dave = QStringLiteral("@dave:example.org");
        QTest::newRow("pool-background") << true << QStringLiteral("@erin:example.org") << true;
        QTest::newRow("labs-off") << false << QStringLiteral("@erin:example.org") << false;
        QTest::newRow("pool-active") << true << dave << false;
        QTest::newRow("pool-no-active") << true << QString() << true;
    }

    void removeDialogWording()
    {
        QFETCH(bool, live);
        QFETCH(QString, active);
        QFETCH(bool, serverText);
        const QString dave = QStringLiteral("@dave:example.org");
        m_app->setLiveAccountsActive(live);
        m_app->accountsStub.setActiveUserId(active);
        m_app->fail(QStringLiteral("existing_store_requires_restore"), dave, kServer);
        QCoreApplication::processEvents();
        QVERIFY(shown(QStringLiteral("loginRepairCard")));

        click(QStringLiteral("loginRepairRemoveAccount"));
        QObject *dialog = m_window->contentItem()->findChild<QObject *>(
            QStringLiteral("loginRepairConfirmDialog"));
        if (!dialog)
            dialog = m_root->findChild<QObject *>(QStringLiteral("loginRepairConfirmDialog"));
        QVERIFY(dialog);
        QTRY_VERIFY(dialog->property("visible").toBool());
        QObject *bodyItem = dialog->findChild<QObject *>(
            QStringLiteral("loginRepairConfirmBody"));
        QVERIFY(bodyItem);
        const QString body = bodyItem->property("text").toString();
        QVERIFY(QMetaObject::invokeMethod(dialog, "close"));
        QCoreApplication::processEvents();
        m_app->setLiveAccountsActive(false);
        m_app->accountsStub.setActiveUserId(QString());
        if (serverText) {
            QVERIFY2(body.contains(QStringLiteral("signed out on the server")),
                     qPrintable(body));
            QVERIFY2(!body.contains(QStringLiteral("computer only")), qPrintable(body));
        } else {
            QVERIFY2(body.contains(QStringLiteral("computer only")), qPrintable(body));
            QVERIFY2(!body.contains(QStringLiteral("signed out on the server")),
                     qPrintable(body));
        }
        QVERIFY(body.contains(dave));
    }

    void aPartlyFailedRemovalSaysWhatIsLeftAndRetries()
    {
        const QString dave = QStringLiteral("@dave:example.org");
        m_app->leftovers = { QStringLiteral("/data/dave_example.org/matrix-rust-sdk-store") };
        m_app->fail(QStringLiteral("removal_incomplete"), dave, kServer);
        QCoreApplication::processEvents();
        QVERIFY(shown(QStringLiteral("loginRepairCard")));
        QVERIFY(text(QStringLiteral("loginRepairBody")).contains(dave));
        QVERIFY(text(QStringLiteral("loginRepairBody"))
                    .contains(QStringLiteral("matrix-rust-sdk-store")));
        QVERIFY(shown(QStringLiteral("loginRepairRetryRemoval")));
        QVERIFY(!shown(QStringLiteral("loginRepairOpenAccount")));
        QVERIFY(!shown(QStringLiteral("loginRepairRemoveAccount")));
        QVERIFY(!shown(QStringLiteral("loginRepairPrimaryAction")));
        click(QStringLiteral("loginRepairRetryRemoval"));
        QCOMPARE(m_app->retries, 1);
    }

    void aRepairCardIsScrolledIntoView()
    {
        m_root->setSize(QSizeF(900, 520));
        m_client->answer(kServer, true, false, false);
        QCoreApplication::processEvents();
        QVERIFY(shown(QStringLiteral("passwordForm")));

        m_app->fail(QStringLiteral("access_token_revoked"),
                    QStringLiteral("@henry:example.org"), kServer);
        QQuickItem *card = find(QStringLiteral("loginRepairCard"));
        QQuickItem *flick = find(QStringLiteral("loginFlick"));
        QQuickItem *remove = find(QStringLiteral("loginRepairRemoveAccount"));
        QVERIFY(card && flick && remove);
        QTRY_VERIFY(card->isVisible() && card->height() > 0);
        const auto cardBottom = [&] {
            return card->mapToItem(flick, QPointF(0, card->height())).y()
                + flick->property("contentY").toReal();
        };
        QTRY_VERIFY2(cardBottom() > flick->height(),
                     qPrintable(QStringLiteral("card bottom %1 fits in %2: nothing to test")
                                    .arg(cardBottom()).arg(flick->height())));

        QTRY_VERIFY2(flick->property("contentY").toReal() > 0, "the view never scrolled");
        const QPointF centre = remove->mapToItem(
            flick, QPointF(remove->width() / 2, remove->height() / 2));
        QVERIFY2(centre.y() > 0 && centre.y() < flick->height(),
                 qPrintable(QStringLiteral("Remove is at %1 in a view %2 high")
                                .arg(centre.y()).arg(flick->height())));
    }

    void aRepairCardThatGoesAwayLeavesNoScrollBehind()
    {
        m_root->setSize(QSizeF(900, 520));
        m_client->answer(kServer, true, false, false);
        QCoreApplication::processEvents();
        m_app->fail(QStringLiteral("access_token_revoked"),
                    QStringLiteral("@henry:example.org"), kServer);
        QQuickItem *flick = find(QStringLiteral("loginFlick"));
        QVERIFY(flick);
        QTRY_VERIFY2(flick->property("contentY").toReal() > 0, "the view never scrolled");

        m_app->fail(QString(), QString(), QString());
        QQuickItem *card = find(QStringLiteral("loginRepairCard"));
        QTRY_VERIFY(!card || !card->isVisible());
        const auto maxY = [&] {
            return qMax<qreal>(0, flick->property("contentHeight").toReal()
                                      - flick->height());
        };
        QTRY_VERIFY2(flick->property("contentY").toReal() <= maxY() + 0.5,
                     qPrintable(QStringLiteral("contentY %1 is past the end %2")
                                    .arg(flick->property("contentY").toReal())
                                    .arg(maxY())));
    }

    void aFailureKnownBeforeTheScreenOpensUsesTheFailedAccountsServer()
    {
        const QString failedUser = QStringLiteral("@mizerd:matrix.org");
        const QString failedServer = QStringLiteral("https://matrix.org");
        const QString lastUsed = QStringLiteral("https://matrix.smetonis.example");
        unloadScreen();
        m_app->settings.prefill = lastUsed;
        m_app->fail(QStringLiteral("access_token_revoked"), failedUser, failedServer);
        loadScreen();
        QVERIFY(!QTest::currentTestFailed());
        QCoreApplication::processEvents();

        QCOMPARE(text(QStringLiteral("homeserverField")), failedServer);
        QCOMPARE(text(QStringLiteral("userField")), failedUser);
        QVERIFY(!m_client->discoveries.isEmpty());
        QCOMPARE(m_client->discoveries.last(), failedServer);
        QVERIFY2(!m_client->discoveries.contains(lastUsed),
                 qPrintable(m_client->discoveries.join(QLatin1Char(','))));

        m_client->answer(failedServer, true, true, false, true,
                         QStringLiteral("https://matrix-client.matrix.org/"));
        QCoreApplication::processEvents();
        QTRY_VERIFY(shown(QStringLiteral("browserLoginButton")));
        QVERIFY(!shown(QStringLiteral("passwordForm")));
        QVERIFY(shown(QStringLiteral("loginRepairCard")));
        click(QStringLiteral("browserLoginButton"));
        QCOMPARE(m_client->oauthStarts.size(), 1);
        QVERIFY2(m_client->oauthStarts.first().contains(QStringLiteral("matrix.org")),
                 qPrintable(m_client->oauthStarts.first()));
        QVERIFY(!m_client->oauthStarts.first().contains(QStringLiteral("smetonis")));
    }

    void withoutAFailureTheScreenStillOpensOnTheLastUsedServer()
    {
        const QString lastUsed = QStringLiteral("https://matrix.smetonis.example");
        unloadScreen();
        m_app->settings.prefill = lastUsed;
        loadScreen();
        QVERIFY(!QTest::currentTestFailed());
        QCoreApplication::processEvents();
        QCOMPARE(text(QStringLiteral("homeserverField")), lastUsed);
        QCOMPARE(m_client->discoveries, QStringList{ lastUsed });
    }

    void thePasswordFieldLinesUpWithTheUsernameAndHoldsItsToggle()
    {
        m_client->answer(kServer, true, false, false, true,
                         QStringLiteral("https://example.org/"));
        QTRY_VERIFY(shown(QStringLiteral("passwordForm")));
        QQuickItem *user = find(QStringLiteral("userField"));
        QQuickItem *pass = find(QStringLiteral("passField"));
        QQuickItem *toggle = find(QStringLiteral("passwordRevealToggle"));
        QVERIFY(user);
        QVERIFY(pass);
        QVERIFY(toggle);
        QVERIFY(toggle->isVisible());

        const QPointF userAt = placed(user);
        const QPointF passAt = placed(pass);
        QVERIFY2(qAbs(userAt.x() - passAt.x()) < 0.5
                     && qAbs(user->width() - pass->width()) < 0.5,
                 qPrintable(QStringLiteral(
                     "username %1+%2 vs password %3+%4: the two fields of the "
                     "form do not line up")
                     .arg(userAt.x()).arg(user->width())
                     .arg(passAt.x()).arg(pass->width())));

        const QRectF fieldRect(passAt, QSizeF(pass->width(), pass->height()));
        const QRectF toggleRect(toggle->mapToScene(QPointF(0, 0)),
                                QSizeF(toggle->width(), toggle->height()));
        QVERIFY2(fieldRect.contains(toggleRect),
                 qPrintable(QStringLiteral(
                     "the show-password toggle (%1,%2 %3x%4) is not inside the "
                     "password field (%5,%6 %7x%8)")
                     .arg(toggleRect.x()).arg(toggleRect.y())
                     .arg(toggleRect.width()).arg(toggleRect.height())
                     .arg(fieldRect.x()).arg(fieldRect.y())
                     .arg(fieldRect.width()).arg(fieldRect.height())));
        const qreal textRight = passAt.x() + pass->width()
                                - pass->property("rightPadding").toReal();
        QVERIFY2(textRight <= toggleRect.left() + 0.5,
                 qPrintable(QStringLiteral(
                     "typed text runs to x=%1, under the toggle at x=%2")
                     .arg(textRight).arg(toggleRect.left())));
    }

    void aServerWithItsOwnPageKeepsThePasswordOneClickAway()
    {
        m_client->answer(kServer, true, true, false, true,
                         QStringLiteral("https://example.org/"));
        QCoreApplication::processEvents();
        QVERIFY(shown(QStringLiteral("browserLoginButton")));
        QVERIFY(!shown(QStringLiteral("passwordForm")));
        QVERIFY(shown(QStringLiteral("passwordInsteadButton")));
        QCOMPARE(find(QStringLiteral("passwordInsteadButton"))->property("kind").toString(),
                 QStringLiteral("secondary"));

        click(QStringLiteral("passwordInsteadButton"));
        QTRY_VERIFY(shown(QStringLiteral("passwordForm")));
        QVERIFY(!shown(QStringLiteral("browserLoginButton")));
        QVERIFY(shown(QStringLiteral("browserInsteadButton")));
        QTRY_VERIFY(find(QStringLiteral("userField"))->hasActiveFocus());

        click(QStringLiteral("browserInsteadButton"));
        QTRY_VERIFY(shown(QStringLiteral("browserLoginButton")));
        QVERIFY(!shown(QStringLiteral("passwordForm")));

        click(QStringLiteral("passwordInsteadButton"));
        QTRY_VERIFY(shown(QStringLiteral("passwordForm")));
        typeServer(QStringLiteral("other.example"));
        m_client->answer(QStringLiteral("https://other.example"), true, true, false);
        QCoreApplication::processEvents();
        QTRY_VERIFY(shown(QStringLiteral("browserLoginButton")));
        QVERIFY(!shown(QStringLiteral("passwordForm")));

        typeServer(QStringLiteral("third.example"));
        m_client->answer(QStringLiteral("https://third.example"), false, true, false);
        QCoreApplication::processEvents();
        QTRY_VERIFY(shown(QStringLiteral("browserLoginButton")));
        QVERIFY(!shown(QStringLiteral("passwordInsteadButton")));
    }

    void aRefusedSignInPageFallsBackToThePasswordForm()
    {
        m_client->answer(kServer, true, true, false, true,
                         QStringLiteral("http://example.org/"));
        QCoreApplication::processEvents();
        click(QStringLiteral("browserLoginButton"));
        QCOMPARE(m_client->oauthStarts, QStringList{ kServer });
        QVERIFY(shown(QStringLiteral("browserLoginWaitingLabel")));

        m_client->launchFails();
        QTRY_VERIFY(!m_auth->browserLoginInProgress());
        QVERIFY(!shown(QStringLiteral("browserLoginWaitingLabel")));
        QVERIFY(!shown(QStringLiteral("browserLoginCancelButton")));
        QVERIFY(shown(QStringLiteral("passwordForm")));
        QVERIFY(!shown(QStringLiteral("browserLoginButton")));
        QVERIFY(!shown(QStringLiteral("browserInsteadButton")));
        QVERIFY(shown(QStringLiteral("loginErrorLabel")));
        QVERIFY(!shown(QStringLiteral("loginErrorLabelNoForm")));
        QVERIFY2(text(QStringLiteral("loginErrorLabel")).contains(QStringLiteral("password")),
                 qPrintable(text(QStringLiteral("loginErrorLabel"))));

        typeServer(QStringLiteral("other.example"));
        m_client->answer(QStringLiteral("https://other.example"), false, true, false);
        QCoreApplication::processEvents();
        QTRY_VERIFY(shown(QStringLiteral("browserLoginButton")));
        click(QStringLiteral("browserLoginButton"));
        m_client->launchFails();
        QTRY_VERIFY(!m_auth->browserLoginInProgress());
        QVERIFY(shown(QStringLiteral("browserLoginButton")));
        QVERIFY(!shown(QStringLiteral("browserLoginWaitingLabel")));
        QVERIFY(shown(QStringLiteral("loginErrorLabelNoForm")));
        QVERIFY(!text(QStringLiteral("loginErrorLabelNoForm")).contains(QStringLiteral("another way")));
    }

    void anUnsupportedServerSaysThereIsNoWayIn()
    {
        m_client->answer(kServer, false, false, false, true);
        QCoreApplication::processEvents();
        QVERIFY(shown(QStringLiteral("serverStatusLabel")));
        QCOMPARE(text(QStringLiteral("serverStatusLabel")),
                 QStringLiteral("This server has no sign-in method Lightning supports."));
        QQuickItem *status = find(QStringLiteral("serverStatusLabel"));
        QVERIFY(status);
        QCOMPARE(accessibleName(status), text(QStringLiteral("serverStatusLabel")));
        QVERIFY(shown(QStringLiteral("homeserverField")));
        QVERIFY(!shown(QStringLiteral("browserLoginButton")));
        QVERIFY(!shown(QStringLiteral("passwordForm")));
        QVERIFY(!shown(QStringLiteral("ssoLoginButton")));
        QVERIFY(!shown(QStringLiteral("serverRetryButton")));
    }

    void aLockedKeyringStopsTheBrowserSignInAndLeavesTheWayInEnabled()
    {
        m_auth->setKeyringReady([] { return false; });
        m_client->answer(kServer, false, true, false, true,
                         QStringLiteral("https://example.org/"));
        QCoreApplication::processEvents();
        QQuickItem *start = find(QStringLiteral("browserLoginButton"));
        QVERIFY(start && start->isVisible());
        click(QStringLiteral("browserLoginButton"));

        QVERIFY(m_client->oauthStarts.isEmpty());
        QVERIFY(!m_auth->browserLoginInProgress());
        QVERIFY2(m_auth->lastError().contains(QStringLiteral("keyring")),
                 qPrintable(m_auth->lastError()));
        QVERIFY(shown(QStringLiteral("loginErrorLabelNoForm")));
        const QString keyringMessage = text(QStringLiteral("loginErrorLabelNoForm"));
        QVERIFY2(keyringMessage.contains(QStringLiteral("Unlock it")),
                 qPrintable(keyringMessage));
        QVERIFY2(keyringMessage.contains(QStringLiteral("try again")),
                 qPrintable(keyringMessage));
        QQuickItem *error = find(QStringLiteral("loginErrorLabelNoForm"));
        QVERIFY(error);
        QCOMPARE(accessibleName(error), keyringMessage);
        QVERIFY(!shown(QStringLiteral("passwordInsteadButton")));
        QVERIFY(start->isVisible());
        QVERIFY(start->isEnabled());
        QCOMPARE(accessibleName(start), text(QStringLiteral("browserLoginButton")));

        m_auth->setKeyringReady([] { return true; });
        click(QStringLiteral("browserLoginButton"));
        QCOMPARE(m_client->oauthStarts.size(), 1);
        QTRY_VERIFY(m_auth->browserLoginInProgress());
    }

    void aSlugCollisionAfterTheBrowserSaysTheOtherAccountMustBeRemoved()
    {
        m_client->answer(kServer, false, true, false, true,
                         QStringLiteral("https://example.org/"));
        QCoreApplication::processEvents();
        click(QStringLiteral("browserLoginButton"));
        QVERIFY(m_auth->browserLoginInProgress());
        QVERIFY(shown(QStringLiteral("browserLoginWaitingLabel")));

        m_client->refuseBrowserSignInForSlugCollision();
        QTRY_VERIFY(!m_auth->browserLoginInProgress());
        QVERIFY(!shown(QStringLiteral("browserLoginWaitingLabel")));
        QVERIFY(shown(QStringLiteral("loginErrorLabelNoForm")));

        const QString message = text(QStringLiteral("loginErrorLabelNoForm"));
        QCOMPARE(message, m_auth->lastError());
        QVERIFY2(message.contains(QStringLiteral("local storage name collides")),
                 qPrintable(message));
        QVERIFY2(message.contains(QStringLiteral("already saved on this device")),
                 qPrintable(message));
        QVERIFY2(message.contains(QStringLiteral("Remove that account first")),
                 qPrintable(message));

        QQuickItem *error = find(QStringLiteral("loginErrorLabelNoForm"));
        QVERIFY(error);
        QCOMPARE(error->property("textFormat").toInt(), int(Qt::PlainText));
        QCOMPARE(QQmlProperty(error, QStringLiteral("Accessible.role"),
                              qmlContext(error)).read().toInt(),
                 int(QAccessible::AlertMessage));
        QCOMPARE(accessibleName(error), message);
        QVERIFY(!shown(QStringLiteral("loginRepairCard")));

        QQuickItem *retry = find(QStringLiteral("browserLoginButton"));
        QVERIFY(retry && retry->isVisible() && retry->isEnabled());
        QVERIFY(!shown(QStringLiteral("passwordInsteadButton")));
        QCOMPARE(m_client->oauthStarts.size(), 1);
    }

    void cancellingTheBrowserSignInSaysSoAndRetryStartsOneAttempt()
    {
        m_client->answer(kServer, false, true, false, true,
                         QStringLiteral("https://example.org/"));
        QCoreApplication::processEvents();
        click(QStringLiteral("browserLoginButton"));
        QCOMPARE(m_client->oauthStarts.size(), 1);
        QVERIFY(shown(QStringLiteral("browserLoginWaitingLabel")));
        QQuickItem *cancel = find(QStringLiteral("browserLoginCancelButton"));
        QVERIFY(cancel && cancel->isVisible() && cancel->isEnabled());
        QCOMPARE(accessibleName(cancel), QStringLiteral("Cancel browser sign-in"));

        click(QStringLiteral("browserLoginCancelButton"));
        QTRY_VERIFY(!m_auth->browserLoginInProgress());
        QCOMPARE(m_client->oauthCancels, 1);
        QVERIFY(!shown(QStringLiteral("browserLoginWaitingLabel")));
        QVERIFY(shown(QStringLiteral("loginErrorLabelNoForm")));
        QVERIFY2(text(QStringLiteral("loginErrorLabelNoForm"))
                     .contains(QStringLiteral("cancelled")),
                 qPrintable(text(QStringLiteral("loginErrorLabelNoForm"))));
        QQuickItem *error = find(QStringLiteral("loginErrorLabelNoForm"));
        QVERIFY(error);
        QCOMPARE(accessibleName(error), text(QStringLiteral("loginErrorLabelNoForm")));
        QQuickItem *retry = find(QStringLiteral("browserLoginButton"));
        QVERIFY(retry && retry->isVisible() && retry->isEnabled());

        click(QStringLiteral("browserLoginButton"));
        QCOMPARE(m_client->oauthStarts.size(), 2);
        QCOMPARE(m_client->oauthCancels, 1);
        QTRY_VERIFY(m_auth->browserLoginInProgress());
    }

    void escapeCancelsTheWaitingBrowserSignIn()
    {
        m_client->answer(kServer, false, true, false, true,
                         QStringLiteral("https://example.org/"));
        QCoreApplication::processEvents();
        click(QStringLiteral("browserLoginButton"));
        QVERIFY(m_auth->browserLoginInProgress());

        QTest::keyClick(m_window, Qt::Key_Escape);
        QTRY_VERIFY(!m_auth->browserLoginInProgress());
        QCOMPARE(m_client->oauthCancels, 1);
        QVERIFY(!shown(QStringLiteral("browserLoginWaitingLabel")));
        QVERIFY(shown(QStringLiteral("browserLoginButton")));
        QVERIFY(shown(QStringLiteral("loginErrorLabelNoForm")));
        QVERIFY2(text(QStringLiteral("loginErrorLabelNoForm"))
                     .contains(QStringLiteral("cancelled")),
                 qPrintable(text(QStringLiteral("loginErrorLabelNoForm"))));
        QQuickItem *error = find(QStringLiteral("loginErrorLabelNoForm"));
        QVERIFY(error);
        QCOMPARE(accessibleName(error), text(QStringLiteral("loginErrorLabelNoForm")));
    }

    void tabReachesTheBrowserSignInCancelAndTheRetry()
    {
        m_client->answer(kServer, false, true, false, true,
                         QStringLiteral("https://example.org/"));
        QCoreApplication::processEvents();
        QQuickItem *start = find(QStringLiteral("browserLoginButton"));
        QVERIFY(start);
        start->forceActiveFocus();
        QTRY_VERIFY(start->hasActiveFocus());
        click(QStringLiteral("browserLoginButton"));
        QVERIFY(m_auth->browserLoginInProgress());

        QQuickItem *cancel = find(QStringLiteral("browserLoginCancelButton"));
        QVERIFY(cancel && cancel->isVisible() && cancel->isEnabled());
        bool reached = m_window->activeFocusItem() == cancel;
        for (int i = 0; i < 12 && !reached; ++i) {
            QTest::keyClick(m_window, Qt::Key_Tab);
            QCoreApplication::processEvents();
            reached = m_window->activeFocusItem() == cancel;
        }
        QVERIFY2(reached, qPrintable(QStringLiteral("Tab never reached the cancel button; focus is %1")
                                        .arg(m_window->activeFocusItem()
                                             ? m_window->activeFocusItem()->objectName()
                                             : QStringLiteral("<none>"))));

        QTest::keyClick(m_window, Qt::Key_Return);
        QTRY_VERIFY(!m_auth->browserLoginInProgress());
        QCOMPARE(m_client->oauthCancels, 1);

        QQuickItem *retry = find(QStringLiteral("browserLoginButton"));
        QQuickItem *beforeRetry = find(QStringLiteral("serverChangeButton"));
        QVERIFY(retry && beforeRetry && retry->isVisible() && retry->isEnabled());
        QVERIFY(beforeRetry->isVisible() && beforeRetry->isEnabled());
        beforeRetry->forceActiveFocus();
        QTRY_VERIFY(beforeRetry->hasActiveFocus());
        reached = m_window->activeFocusItem() == retry;
        for (int i = 0; i < 12 && !reached; ++i) {
            QTest::keyClick(m_window, Qt::Key_Tab);
            QCoreApplication::processEvents();
            reached = m_window->activeFocusItem() == retry;
        }
        QVERIFY2(reached,
                 qPrintable(QStringLiteral("Tab never reached the retry button; focus is %1")
                                .arg(m_window->activeFocusItem()
                                     ? m_window->activeFocusItem()->objectName()
                                     : QStringLiteral("<none>"))));
        QTest::keyClick(m_window, Qt::Key_Return);
        QTRY_COMPARE(m_client->oauthStarts.size(), 2);
    }

    void tabReachesTheBrowserSignInButton()
    {
        m_client->answer(kServer, false, true, false, true,
                         QStringLiteral("https://example.org/"));
        QCoreApplication::processEvents();
        QQuickItem *before = find(QStringLiteral("serverChangeButton"));
        QQuickItem *button = find(QStringLiteral("browserLoginButton"));
        QVERIFY(before && button && button->isVisible() && button->isEnabled());
        before->forceActiveFocus();
        QTRY_VERIFY(before->hasActiveFocus());

        bool reached = m_window->activeFocusItem() == button;
        for (int i = 0; i < 12 && !reached; ++i) {
            QTest::keyClick(m_window, Qt::Key_Tab);
            QCoreApplication::processEvents();
            reached = m_window->activeFocusItem() == button;
        }
        QVERIFY2(reached, qPrintable(QStringLiteral("Tab never reached the browser button; focus is %1")
                                        .arg(m_window->activeFocusItem()
                                             ? m_window->activeFocusItem()->objectName()
                                             : QStringLiteral("<none>"))));
    }

    void tabReachesThePasswordSignInButton()
    {
        m_client->answer(kServer, true, false, false, true,
                         QStringLiteral("https://example.org/"));
        QCoreApplication::processEvents();
        QVERIFY(shown(QStringLiteral("passwordForm")));
        QQuickItem *before = find(QStringLiteral("passField"));
        QQuickItem *submit = find(QStringLiteral("loginSubmitButton"));
        QVERIFY(before && submit && submit->isVisible() && submit->isEnabled());
        before->forceActiveFocus();
        QTRY_VERIFY(before->hasActiveFocus());

        bool reached = m_window->activeFocusItem() == submit;
        for (int i = 0; i < 12 && !reached; ++i) {
            QTest::keyClick(m_window, Qt::Key_Tab);
            QCoreApplication::processEvents();
            reached = m_window->activeFocusItem() == submit;
        }
        QVERIFY2(reached, qPrintable(QStringLiteral("Tab never reached the sign-in button; focus is %1")
                                        .arg(m_window->activeFocusItem()
                                             ? m_window->activeFocusItem()->objectName()
                                             : QStringLiteral("<none>"))));
    }

    void theWaitingMessageFitsItsColumnAtNarrowWidthAndLargeText()
    {
        QQmlExpression scale(qmlContext(m_root), nullptr,
                             QStringLiteral("AppTheme.textScale = 1.5"));
        scale.evaluate();
        QVERIFY2(!scale.hasError(), qPrintable(scale.error().toString()));
        m_window->resize(360, 640);
        m_root->setSize(QSizeF(360, 640));
        m_client->answer(kServer, false, true, false, true,
                         QStringLiteral("https://example.org/"));
        QCoreApplication::processEvents();
        QQuickItem *start = find(QStringLiteral("browserLoginButton"));
        QVERIFY(start && start->isVisible() && start->width() > 0 && start->height() > 0);
        (void)placed(start);
        QQuickItem *windowContent = m_window->contentItem();
        QVERIFY(windowContent);
        const QRectF startRect(start->mapToItem(windowContent, QPointF(0, 0)),
                               QSizeF(start->width(), start->height()));
        QVERIFY2(startRect.left() >= -0.5 && startRect.top() >= -0.5
                     && startRect.right() <= windowContent->width() + 0.5
                     && startRect.bottom() <= windowContent->height() + 0.5,
                 qPrintable(QStringLiteral("the browser button is %1..%2 x %3..%4 in a %5x%6 window")
                                .arg(startRect.left()).arg(startRect.right())
                                .arg(startRect.top()).arg(startRect.bottom())
                                .arg(windowContent->width()).arg(windowContent->height())));
        click(QStringLiteral("browserLoginButton"));
        QVERIFY(m_auth->browserLoginInProgress());

        QQuickItem *description = find(QStringLiteral("browserLoginWaitingLabel"));
        QVERIFY(description);
        QQuickItem *column = description->parentItem();
        QVERIFY(column);
        QQuickItem *headline = visibleTextItem(QStringLiteral("Waiting for your browser…"));
        QVERIFY2(headline, "the waiting headline is not visible");
        QQuickItem *row = headline->parentItem();
        QVERIFY(row);
        (void)placed(headline);
        QTRY_VERIFY(column->width() > 0 && row->width() > 0);
        QQmlExpression applied(qmlContext(m_root), nullptr,
                               QStringLiteral("AppTheme.textScale"));
        QCOMPARE(applied.evaluate().toReal(), 1.5);

        QVERIFY2(row->width() <= column->width() + 0.5,
                 qPrintable(QStringLiteral("the waiting row is %1 px in a %2 px column")
                                .arg(row->width()).arg(column->width())));
        QVERIFY2(headline->width() <= column->width() - 24 + 0.5,
                 qPrintable(QStringLiteral("the waiting message is %1 px beside the "
                                           "indicator in a %2 px column")
                                .arg(headline->width()).arg(column->width())));
        QVERIFY2(headline->property("contentWidth").toReal() <= headline->width() + 0.5,
                 qPrintable(QStringLiteral("the waiting message needs %1 px in %2 px")
                                .arg(headline->property("contentWidth").toReal())
                                .arg(headline->width())));
        const QPointF headlineRight =
            headline->mapToItem(column, QPointF(headline->width(), 0));
        QVERIFY2(headlineRight.x() <= column->width() + 0.5,
                 qPrintable(QStringLiteral("the waiting message ends at %1 px in a %2 px column")
                                .arg(headlineRight.x()).arg(column->width())));

        QQuickItem *cancel = find(QStringLiteral("browserLoginCancelButton"));
        QVERIFY(cancel && effectivelyVisible(cancel));
        (void)placed(cancel);
        const QRectF cancelRect(cancel->mapToItem(windowContent, QPointF(0, 0)),
                                QSizeF(cancel->width(), cancel->height()));
        QVERIFY2(cancelRect.left() >= -0.5 && cancelRect.top() >= -0.5
                     && cancelRect.right() <= windowContent->width() + 0.5
                     && cancelRect.bottom() <= windowContent->height() + 0.5,
                 qPrintable(QStringLiteral("the cancel button is %1..%2 x %3..%4 in a %5x%6 window")
                                .arg(cancelRect.left()).arg(cancelRect.right())
                                .arg(cancelRect.top()).arg(cancelRect.bottom())
                                .arg(windowContent->width()).arg(windowContent->height())));
        const QPointF cancelLeft = cancel->mapToItem(column, QPointF(0, 0));
        QVERIFY2(cancelLeft.x() >= -0.5
                     && cancelLeft.x() + cancel->width() <= column->width() + 0.5,
                 qPrintable(QStringLiteral("the cancel button is at %1..%2 in a %3 px column")
                                .arg(cancelLeft.x())
                                .arg(cancelLeft.x() + cancel->width())
                                .arg(column->width())));
    }

    void aPasswordSignInCanBeCancelled()
    {
        m_client->answer(kServer, true, false, false, true,
                         QStringLiteral("https://example.org/"));
        QCoreApplication::processEvents();
        find(QStringLiteral("userField"))->setProperty("text", QStringLiteral("bob"));
        find(QStringLiteral("passField"))->setProperty("text", QStringLiteral("pw"));
        QVERIFY(!shown(QStringLiteral("passwordLoginCancelButton")));
        click(QStringLiteral("loginSubmitButton"));
        QCOMPARE(m_client->logins, QStringList{ QStringLiteral("bob") });
        QVERIFY(m_auth->isLoggingIn());
        QVERIFY(shown(QStringLiteral("passwordLoginCancelButton")));
        QVERIFY(!find(QStringLiteral("serverChangeButton"))->isEnabled());

        QTest::keyClick(m_window, Qt::Key_Escape);
        QTRY_VERIFY(!m_auth->isLoggingIn());
        QVERIFY(!shown(QStringLiteral("passwordLoginCancelButton")));
        QVERIFY(find(QStringLiteral("serverChangeButton"))->isEnabled());
        QVERIFY(find(QStringLiteral("loginSubmitButton"))->isEnabled());
        QVERIFY2(text(QStringLiteral("loginErrorLabel"))
                     .startsWith(QStringLiteral("Stopped waiting for the server.")),
                 qPrintable(text(QStringLiteral("loginErrorLabel"))));

        Q_EMIT m_client->loginFailed(QStringLiteral("Can't reach the server."));
        click(QStringLiteral("loginSubmitButton"));
        QCOMPARE(m_client->logins.size(), 2);
        click(QStringLiteral("passwordLoginCancelButton"));
        QVERIFY(!m_auth->isLoggingIn());
    }

    void aRateLimitedSignInShowsTheRetryWaitWithCancel()
    {
        m_client->answer(kServer, true, false, false, true,
                         QStringLiteral("https://example.org/"));
        QCoreApplication::processEvents();
        find(QStringLiteral("userField"))->setProperty("text", QStringLiteral("bob"));
        find(QStringLiteral("passField"))->setProperty("text", QStringLiteral("pw"));
        click(QStringLiteral("loginSubmitButton"));
        QVERIFY(m_auth->isLoggingIn());
        QVERIFY(!shown(QStringLiteral("loginRateLimitLabel")));

        Q_EMIT m_client->loginRateLimited(9000);
        QTRY_VERIFY(shown(QStringLiteral("loginRateLimitLabel")));
        QVERIFY2(text(QStringLiteral("loginRateLimitLabel"))
                     .contains(QStringLiteral("retrying in 9 s")),
                 qPrintable(text(QStringLiteral("loginRateLimitLabel"))));
        QVERIFY(shown(QStringLiteral("passwordLoginCancelButton")));

        click(QStringLiteral("passwordLoginCancelButton"));
        QVERIFY(!m_auth->isLoggingIn());
        QVERIFY(!shown(QStringLiteral("loginRateLimitLabel")));
        QVERIFY2(text(QStringLiteral("loginErrorLabel"))
                     .startsWith(QStringLiteral("Stopped waiting for the server.")),
                 qPrintable(text(QStringLiteral("loginErrorLabel"))));
    }

    void aRateLimitedBrowserSignInShowsTheRetryWait()
    {
        m_client->answer(kServer, false, true, false, true,
                         QStringLiteral("https://example.org/"));
        QCoreApplication::processEvents();
        click(QStringLiteral("browserLoginButton"));
        QVERIFY(m_auth->browserLoginInProgress());
        QVERIFY(!shown(QStringLiteral("oauthRateLimitLabel")));

        Q_EMIT m_client->loginRateLimited(9000);
        QTRY_VERIFY(shown(QStringLiteral("oauthRateLimitLabel")));
        QVERIFY2(text(QStringLiteral("oauthRateLimitLabel"))
                     .contains(QStringLiteral("retrying in 9 s")),
                 qPrintable(text(QStringLiteral("oauthRateLimitLabel"))));
        QVERIFY(shown(QStringLiteral("browserLoginCancelButton")));
    }

    void editingAFieldClearsTheError()
    {
        m_client->answer(kServer, true, false, false, true,
                         QStringLiteral("https://example.org/"));
        QCoreApplication::processEvents();
        const auto failOnce = [this] {
            click(QStringLiteral("loginSubmitButton"));
            Q_EMIT m_client->loginFailed(QStringLiteral("Enter your username."));
            QCoreApplication::processEvents();
            QVERIFY(shown(QStringLiteral("loginErrorLabel")));
        };
        for (const char *name : { "userField", "passField" }) {
            failOnce();
            if (QTest::currentTestFailed())
                return;
            QQuickItem *field = find(QLatin1String(name));
            QVERIFY(field);
            field->forceActiveFocus();
            QTRY_VERIFY(field->hasActiveFocus());
            QTest::keyClick(m_window, Qt::Key_X);
            QVERIFY2(m_auth->lastError().isEmpty(), name);
            QVERIFY2(!shown(QStringLiteral("loginErrorLabel")), name);
        }
    }

    void enterAsksAnAnsweredServerAgain()
    {
        m_client->answer(kServer, true, false, false);
        QCoreApplication::processEvents();
        QCOMPARE(m_client->discoveries.size(), 1);
        typeServer(kServer);
        QCOMPARE(m_client->discoveries, QStringList({ kServer, kServer }));
        m_client->answer(kServer, true, false, false);
        QCoreApplication::processEvents();
        QTRY_VERIFY(shown(QStringLiteral("serverSummary")));

        click(QStringLiteral("serverChangeButton"));
        QQuickItem *field = find(QStringLiteral("homeserverField"));
        QMetaObject::invokeMethod(field, "editingFinished");
        QCOMPARE(m_client->discoveries.size(), 2);
    }

    void enterAfterTheDebounceAnsweredDoesNotAskAgain()
    {
        m_client->answer(kServer, true, false, false);
        QCoreApplication::processEvents();
        QTRY_VERIFY(shown(QStringLiteral("serverSummary")));
        click(QStringLiteral("serverChangeButton"));
        QQuickItem *field = find(QStringLiteral("homeserverField"));
        QVERIFY(field);
        QTRY_VERIFY(field->hasActiveFocus());
        for (const char c : QByteArrayLiteral("other.example"))
            QTest::keyClick(m_window, c);
        QCOMPARE(field->property("text").toString(), QStringLiteral("other.example"));
        QTRY_COMPARE(m_client->discoveries.size(), 2);
        const QString other = m_client->discoveries.last();
        m_client->answer(other, true, false, false);
        QCoreApplication::processEvents();
        QCOMPARE(m_auth->discoveryState(), QStringLiteral("done"));

        QTest::keyClick(m_window, Qt::Key_Return);
        QCoreApplication::processEvents();
        QCOMPARE(m_client->discoveries.size(), 2);
        QCOMPARE(m_auth->discoveryState(), QStringLiteral("done"));
        QTRY_VERIFY(shown(QStringLiteral("passwordForm")));
    }

    void backDuringABrowserSignInLeavesNoError()
    {
        m_client->answer(kServer, true, true, false);
        QCoreApplication::processEvents();
        click(QStringLiteral("browserLoginButton"));
        QVERIFY(m_auth->browserLoginInProgress());
        click(QStringLiteral("backToAppButton"));
        QCOMPARE(m_app->mainShown, 1);
        QVERIFY(!m_auth->browserLoginInProgress());
        QCOMPARE(m_auth->lastError(), QString());
        Q_EMIT m_client->loginSucceeded(QStringLiteral("@alice:example.org"));
        QCOMPARE(m_auth->lastError(), QString());
    }

    void unreadableSettingsAreSaid()
    {
        QVERIFY(!shown(QStringLiteral("settingsReadProblemNotice")));
        m_app->settings.readProblem = 1;
        Q_EMIT m_app->settings.readProblemChanged();
        QTRY_VERIFY(shown(QStringLiteral("settingsReadProblemNotice")));
        QVERIFY(text(QStringLiteral("settingsReadProblemText"))
                    .contains(QStringLiteral("couldn't read its saved settings")));
        m_app->settings.readProblem = 0;
        Q_EMIT m_app->settings.readProblemChanged();
        QTRY_VERIFY(!shown(QStringLiteral("settingsReadProblemNotice")));
    }

    void accountDataNoAccountListsIsNotCalledUnreadable()
    {
        m_app->settings.readProblem = 2;
        Q_EMIT m_app->settings.readProblemChanged();
        QTRY_VERIFY(shown(QStringLiteral("settingsReadProblemNotice")));
        const QString said = text(QStringLiteral("settingsReadProblemText"));
        QVERIFY2(!said.contains(QStringLiteral("couldn't read")), qPrintable(said));
        QVERIFY2(said.contains(QStringLiteral("doesn't list")), qPrintable(said));
        m_app->settings.readProblem = 0;
        Q_EMIT m_app->settings.readProblemChanged();
        QTRY_VERIFY(!shown(QStringLiteral("settingsReadProblemNotice")));
    }

    void noQmlWarnings()
    {
        m_client->answer(kServer, true, true, true, true, QStringLiteral("https://example.org/"), true,
                         QStringLiteral("https://account.example.org/"));
        QCoreApplication::processEvents();
        QCOMPARE(m_warnings, QStringList{});
    }
};

QTEST_MAIN(LoginScreenQmlTest)
#include "LoginScreenQmlTest.moc"
