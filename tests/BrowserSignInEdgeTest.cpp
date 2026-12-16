
#include "auth/OAuthCallbackServer.h"
#include "matrix/NetworkRoute.h"
#include "matrix/RustSdkMatrixClient.h"
#include "app/AppController.h"
#include "app/SettingsManager.h"
#include "auth/AuthManager.h"
#include "storage/AppDataPaths.h"
#include "storage/InMemorySecretStore.h"

#include <QDesktopServices>
#include <QDir>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSettings>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <QUrlQuery>
#include <QtTest/QtTest>

#include <chrono>

namespace {
class DiscoveryHomeserver : public QObject
{
    Q_OBJECT
public:
    bool offerSso = false;
    bool offerOAuthMetadata = false;
    bool oauthRegistrationRedirects = false;
    bool oauthHttpLoopback = false;
    int registrations = 0;
    bool refuseTokenLogin = false;
    int loginDelayMs = 0;
    int logouts = 0;
    int tokenLogins = 0;
    QString expectedLoginToken;
    QString loginToken;
    QString loginUserId = QStringLiteral("@sso:example.org");
    QString loginDeviceId = QStringLiteral("SSODEVICE");

    quint16 listen(const QHostAddress &address = QHostAddress::LocalHost)
    {
        connect(&m_server, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket *socket = m_server.nextPendingConnection()) {
                connect(socket, &QTcpSocket::readyRead, this,
                        [this, socket] { serve(socket); });
                connect(socket, &QTcpSocket::disconnected, socket,
                        &QObject::deleteLater);
            }
        });
        return m_server.listen(address, 0) ? m_server.serverPort() : 0;
    }

private:
    void reply(QTcpSocket *socket, int code, const QByteArray &body)
    {
        socket->write("HTTP/1.1 " + QByteArray::number(code) + " X\r\n"
                      "Content-Type: application/json\r\n"
                      "Content-Length: " + QByteArray::number(body.size())
                      + "\r\n\r\n" + body);
    }

    void serve(QTcpSocket *socket)
    {
        QByteArray &buffer = m_buffers[socket];
        buffer += socket->readAll();
        for (;;) {
            const qsizetype headerEnd = buffer.indexOf("\r\n\r\n");
            if (headerEnd < 0)
                return;
            qsizetype length = 0;
            const QList<QByteArray> lines = buffer.left(headerEnd).split('\n');
            for (const QByteArray &raw : lines) {
                const QByteArray line = raw.trimmed().toLower();
                if (line.startsWith("content-length:"))
                    length = line.mid(15).trimmed().toLongLong();
            }
            if (buffer.size() < headerEnd + 4 + length)
                return;
            const QByteArray path =
                lines.value(0).trimmed().split(' ').value(1).split('?').value(0);
            const QByteArray body = buffer.mid(headerEnd + 4, length);
            buffer.remove(0, headerEnd + 4 + length);
            if (path == "/register" && oauthRegistrationRedirects) {
                socket->write("HTTP/1.1 302 Found\r\n"
                              "Location: https://127.0.0.1:1/\r\n"
                              "Content-Length: 0\r\n"
                              "Connection: close\r\n\r\n");
            } else if (path == "/register" && oauthHttpLoopback) {
                ++registrations;
                const QJsonObject request =
                    QJsonDocument::fromJson(body).object();
                const QJsonValue redirectUris =
                    request.value(QStringLiteral("redirect_uris"));
                const QJsonObject response{
                    { QStringLiteral("client_id"),
                      QStringLiteral("lightning-test-client") },
                    { QStringLiteral("client_secret"),
                      QStringLiteral("lightning-test-secret") },
                    { QStringLiteral("client_id_issued_at"), 1700000000 },
                    { QStringLiteral("registration_access_token"),
                      QStringLiteral("lightning-test-reg-token") },
                    { QStringLiteral("client_name"),
                      request.value(QStringLiteral("client_name")).toString(
                          QStringLiteral("Lightning")) },
                    { QStringLiteral("client_uri"),
                      QStringLiteral("https://www.lightning-matrix.org") },
                    { QStringLiteral("redirect_uris"),
                      redirectUris.isArray() ? redirectUris
                                             : QJsonValue(QJsonArray{}) },
                    { QStringLiteral("token_endpoint_auth_method"),
                      request.value(QStringLiteral("token_endpoint_auth_method"))
                          .toString(QStringLiteral("none")) },
                    { QStringLiteral("grant_types"),
                      request.contains(QStringLiteral("grant_types"))
                          ? request.value(QStringLiteral("grant_types"))
                          : QJsonValue(QJsonArray{
                                QStringLiteral("authorization_code"),
                                QStringLiteral("refresh_token") }) },
                    { QStringLiteral("response_types"),
                      request.contains(QStringLiteral("response_types"))
                          ? request.value(QStringLiteral("response_types"))
                          : QJsonValue(QJsonArray{ QStringLiteral("code") }) },
                };
                reply(socket, 201,
                      QJsonDocument(response).toJson(QJsonDocument::Compact));
            } else if (path.endsWith("/auth_metadata") && offerOAuthMetadata) {
                const QString base =
                    oauthHttpLoopback
                        ? QStringLiteral("http://127.0.0.1:%1")
                              .arg(m_server.serverPort())
                        : QStringLiteral("https://127.0.0.1:1");
                const QString registrationEndpoint =
                    oauthHttpLoopback
                        ? base + QStringLiteral("/register")
                        : oauthRegistrationRedirects
                              ? QStringLiteral("http://127.0.0.1:%1/register")
                                    .arg(m_server.serverPort())
                              : QStringLiteral("https://127.0.0.1:1/register");
                const QJsonObject metadata{
                    { QStringLiteral("issuer"), base + QLatin1Char('/') },
                    { QStringLiteral("authorization_endpoint"),
                      base + QStringLiteral("/authorize") },
                    { QStringLiteral("token_endpoint"),
                      base + QStringLiteral("/token") },
                    { QStringLiteral("registration_endpoint"), registrationEndpoint },
                    { QStringLiteral("revocation_endpoint"),
                      base + QStringLiteral("/revoke") },
                    { QStringLiteral("response_types_supported"), QJsonArray{ QStringLiteral("code") } },
                    { QStringLiteral("response_modes_supported"),
                      QJsonArray{ QStringLiteral("query"), QStringLiteral("fragment") } },
                    { QStringLiteral("grant_types_supported"),
                      QJsonArray{ QStringLiteral("authorization_code"),
                                   QStringLiteral("refresh_token") } },
                    { QStringLiteral("code_challenge_methods_supported"),
                      QJsonArray{ QStringLiteral("S256") } },
                };
                reply(socket, 200, QJsonDocument(metadata).toJson(QJsonDocument::Compact));
            } else if (path == "/_matrix/client/versions") {
                reply(socket, 200, R"({"versions":["v1.1","v1.11"],"unstable_features":{}})");
            } else if (path == "/_matrix/client/v3/login") {
                const QJsonObject request = QJsonDocument::fromJson(body).object();
                if (request.value(QStringLiteral("type")).toString()
                    == QLatin1String("m.login.token")) {
                    ++tokenLogins;
                    loginToken = request.value(QStringLiteral("token")).toString();
                    if (refuseTokenLogin
                        || (!expectedLoginToken.isEmpty()
                            && loginToken != expectedLoginToken)) {
                        reply(socket, 401,
                              R"({"errcode":"M_UNKNOWN_TOKEN","error":"Invalid login token"})");
                    } else {
                        const QJsonObject session{
                            { QStringLiteral("user_id"), loginUserId },
                            { QStringLiteral("access_token"), QStringLiteral("sso-access") },
                            { QStringLiteral("device_id"), loginDeviceId },
                            { QStringLiteral("refresh_token"), QStringLiteral("sso-refresh") },
                        };
                        reply(socket, 200,
                              QJsonDocument(session).toJson(QJsonDocument::Compact));
                    }
                } else if (offerSso) {
                    QTimer::singleShot(loginDelayMs, socket, [this, socket] {
                        reply(socket, 200, R"({"flows":[{"type":"m.login.password"},)"
                                           R"({"type":"m.login.sso","identity_providers":)"
                                           R"([{"id":"oidc-example","name":"Example"}]}]})");
                    });
                } else {
                    reply(socket, 200, R"({"flows":[{"type":"m.login.password"}]})");
                }
            } else if (path == "/_matrix/client/v3/logout") {
                ++logouts;
                reply(socket, 200, "{}");
            } else {
                reply(socket, 404, R"({"errcode":"M_UNRECOGNIZED","error":"not here"})");
            }
        }
    }

    QTcpServer m_server;
    QHash<QTcpSocket *, QByteArray> m_buffers;
};

bool deliverCallback(const QString &redirectUri, const QString &query)
{
    const QUrl url(redirectUri);
    QTcpSocket socket;
    socket.connectToHost(QHostAddress::LocalHost,
                         static_cast<quint16>(url.port()));
    if (!socket.waitForConnected(3000))
        return false;
    const QByteArray request = "GET " + (url.path() + query).toUtf8()
        + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
    socket.write(request);
    if (!socket.waitForBytesWritten(3000))
        return false;
    socket.close();
    return true;
}

class MarkerWatchingSecrets : public InMemorySecretStore
{
public:
    bool storeSecret(const QString &, const QString &, const QString &) override
    {
        ++writes;
        markerSeen = markerSeen || QSettings().contains(markerKey);
        return false;
    }

    QString markerKey;
    int writes = 0;
    bool markerSeen = false;
};

class CountingSecrets : public InMemorySecretStore
{
public:
    bool storeSecret(const QString &user, const QString &key,
                     const QString &value) override
    {
        ++writes;
        return InMemorySecretStore::storeSecret(user, key, value);
    }
    int writes = 0;
};

class UrlCapture : public QObject
{
    Q_OBJECT
public:
    QList<QUrl> urls;

public Q_SLOTS:
    void open(const QUrl &url) { urls.append(url); }
};
}

class BrowserSignInEdgeTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_home.isValid());
        qputenv("XDG_CONFIG_HOME", (m_home.path() + QStringLiteral("/config")).toUtf8());
        qputenv("XDG_DATA_HOME", (m_home.path() + QStringLiteral("/data")).toUtf8());
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(QStringLiteral("browser-sign-in-edge-test"));
    }

    void cleanup()
    {
        QDesktopServices::unsetUrlHandler(QStringLiteral("http"));
        QDesktopServices::unsetUrlHandler(QStringLiteral("https"));
    }

    void aStoppedAttemptsDeadlineNeverCountsInTheNextOne()
    {
        OAuthCallbackServer server;
        server.setRequestDeadline(std::chrono::milliseconds(1));
        QVERIFY(server.listen());
        QTcpSocket silent;
        silent.connectToHost(server.serverAddress(), QUrl(server.redirectUri()).port());
        QTRY_COMPARE_WITH_TIMEOUT(server.pendingConnectionCount(), 1, 5000);
        QThread::msleep(30);
        server.stop();
        QVERIFY(server.listen());
        QCoreApplication::processEvents();
        QCoreApplication::processEvents();
        QTest::ignoreMessage(
            QtInfoMsg,
            QRegularExpression(QStringLiteral(
                "sign-in callback listener closed outcome= stopped connections= 0 "
                "not-the-callback= 0 refused= 0 closed-silent= 0")));
        server.stop();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }

    void aDiscoveryStartedFromTheAnswerToTheLastOneIsAnswered()
    {
        DiscoveryHomeserver homeserver;
        const quint16 port = homeserver.listen();
        QVERIFY(port != 0);
        const QString hs = QStringLiteral("http://127.0.0.1:%1").arg(port);

        InMemorySecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        RustSdkMatrixClient client(&settings);
        QSignalSpy discovered(&client, &MatrixClient::authMethodsDiscovered);
        bool askedAgain = false;
        connect(&client, &MatrixClient::authMethodsDiscovered, this,
                [&](const QString &) {
                    if (askedAgain)
                        return;
                    askedAgain = true;
                    client.discoverAuthMethods(hs);
                });
        client.discoverAuthMethods(hs);
        QTRY_VERIFY_WITH_TIMEOUT(discovered.size() >= 1, 30000);
        QVERIFY(askedAgain);
        QTRY_VERIFY2_WITH_TIMEOUT(discovered.size() >= 2, "the second discovery was never answered",
                                  30000);
        for (const QList<QVariant> &answer : std::as_const(discovered))
            QVERIFY(answer.at(1).toBool());
    }

    void aPasswordServerWithUnreachableOAuthEndpointsOffersNoBrowserLogin()
    {
        DiscoveryHomeserver homeserver;
        homeserver.offerOAuthMetadata = true;
        const quint16 port = homeserver.listen();
        QVERIFY(port != 0);
        const QString hs = QStringLiteral("http://127.0.0.1:%1").arg(port);

        InMemorySecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        RustSdkMatrixClient client(&settings);
        AuthManager auth(&client);
        auth.discoverAuthMethods(hs);
        QTRY_VERIFY_WITH_TIMEOUT(auth.discoveryState() == QLatin1String("done"), 30000);
        QVERIFY(auth.serverOffersPassword());
        QVERIFY2(!auth.serverOffersBrowserLogin(),
                 "metadata naming unreachable endpoints still offered browser sign-in");
        QVERIFY(!auth.serverOffersSso());
        QVERIFY(!auth.serverCanCreateAccount());
    }

    void aRedirectingRegistrationEndpointStillCountsAsReachable()
    {
        DiscoveryHomeserver homeserver;
        homeserver.offerOAuthMetadata = true;
        homeserver.oauthRegistrationRedirects = true;
        const quint16 port = homeserver.listen();
        QVERIFY(port != 0);
        const QString hs = QStringLiteral("http://127.0.0.1:%1").arg(port);

        InMemorySecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        RustSdkMatrixClient client(&settings);
        AuthManager auth(&client);
        auth.discoverAuthMethods(hs);
        QTRY_VERIFY_WITH_TIMEOUT(auth.discoveryState() == QLatin1String("done"), 30000);
        QVERIFY(auth.serverOffersPassword());
        QVERIFY2(auth.serverOffersBrowserLogin(),
                 "a 302 registration endpoint was followed to its unreachable "
                 "Location instead of counting as reachable");
    }

    void aBrowserSignInStoppedAtRegistrationShowsPlainWords()
    {
        DiscoveryHomeserver homeserver;
        homeserver.offerOAuthMetadata = true;
        const quint16 port = homeserver.listen();
        QVERIFY(port != 0);
        const QString hs = QStringLiteral("http://127.0.0.1:%1").arg(port);

        InMemorySecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        RustSdkMatrixClient client(&settings);
        AuthManager auth(&client);
        auth.beginBrowserLogin(hs);
        QVERIFY(auth.browserLoginInProgress());
        QTRY_VERIFY_WITH_TIMEOUT(!auth.browserLoginInProgress(), 30000);
        QVERIFY2(!auth.lastError().contains(
                     QStringLiteral("Matrix OAuth authorization request failed")),
                 qPrintable(auth.lastError()));
        QVERIFY2(auth.lastError().contains(QStringLiteral("browser")),
                 qPrintable(auth.lastError()));
        QVERIFY(auth.browserLoginRetryable());
    }

    void theNamedSsoProvidersSurviveASignInStartedBeforeTheyArrive()
    {
        DiscoveryHomeserver homeserver;
        homeserver.offerSso = true;
        homeserver.loginDelayMs = 1500;
        const quint16 port = homeserver.listen();
        QVERIFY(port != 0);
        const QString hs = QStringLiteral("http://127.0.0.1:%1").arg(port);

        InMemorySecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        RustSdkMatrixClient client(&settings);
        QSignalSpy providers(&client, &MatrixClient::ssoProvidersReceived);
        client.requestSsoProviders(hs);
        client.beginSsoLogin(hs, QString());
        QTRY_VERIFY2_WITH_TIMEOUT(!providers.isEmpty(),
                                  "the providers' answer was lost to the sign-in", 30000);
        QVERIFY(providers.first().at(1).toBool());
        const QVariantList named = providers.first().at(2).toList();
        QCOMPARE(named.size(), 1);
        QCOMPARE(named.first().toMap().value(QStringLiteral("id")).toString(),
                 QStringLiteral("oidc-example"));
        client.cancelSsoLogin();
    }

    void aRefusedBrowserSignInIsEndedAtTheServer()
    {
        DiscoveryHomeserver homeserver;
        const quint16 port = homeserver.listen();
        QVERIFY(port != 0);
        const QString hs = QStringLiteral("http://127.0.0.1:%1").arg(port);

        InMemorySecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        const QString kai = QStringLiteral("@kai:example.org");
        settings.saveSession(hs, kai, QStringLiteral("OLDDEVICE"),
                             QStringLiteral("old-access"));
        matrix::app_data::AccountIdentity identity;
        QVERIFY(matrix::app_data::resolveAccountIdentity(hs, kai, &identity));
        QVERIFY(QDir().mkpath(identity.rustStorePath));

        RustSdkMatrixClient client(&settings);
        QVERIFY(client.ensureOAuthBootstrapHandle(hs));
        client.m_ssoHomeserver = hs;
        QSignalSpy failed(&client, &MatrixClient::loginFailed);
        client.completeSsoLogin(kai, QStringLiteral("NEWDEVICE"),
                                QStringLiteral("new-access"), QString());
        QVERIFY(!failed.isEmpty());
        QCOMPARE(settings.accountRecord(kai).value(QStringLiteral("deviceId")).toString(),
                 QStringLiteral("OLDDEVICE"));
        QTRY_COMPARE_WITH_TIMEOUT(homeserver.logouts, 1, 30000);
        QTRY_VERIFY_WITH_TIMEOUT(!client.m_revokeHandle, 10000);
    }

    void aBrowserSignInMarksItsStoreUnfinishedBeforeTheKeyringIsAsked()
    {
        DiscoveryHomeserver homeserver;
        const quint16 port = homeserver.listen();
        QVERIFY(port != 0);
        const QString hs = QStringLiteral("http://127.0.0.1:%1").arg(port);
        const QString mira = QStringLiteral("@mira:example.org");
        matrix::app_data::AccountIdentity identity;
        QVERIFY(matrix::app_data::resolveAccountIdentity(hs, mira, &identity));

        MarkerWatchingSecrets secrets;
        secrets.markerKey = QStringLiteral("pendingSignIn/") + identity.slug
            + QStringLiteral("/storePath");
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        RustSdkMatrixClient client(&settings);
        QVERIFY(client.ensureOAuthBootstrapHandle(hs));
        client.m_ssoHomeserver = hs;
        QSignalSpy failed(&client, &MatrixClient::loginFailed);
        client.completeSsoLogin(mira, QStringLiteral("NEWDEVICE"),
                                QStringLiteral("new-access"), QString());
        QVERIFY(!failed.isEmpty());
        QVERIFY(secrets.writes > 0);
        QVERIFY2(secrets.markerSeen,
                 "the store existed with no record and no pending sign-in marker");
        QTRY_COMPARE_WITH_TIMEOUT(homeserver.logouts, 1, 30000);
        QTRY_VERIFY_WITH_TIMEOUT(!client.m_revokeHandle, 10000);
    }

    void aRefusedSignInPageEndsTheAttemptInsteadOfWaiting()
    {
        DiscoveryHomeserver homeserver;
        homeserver.offerSso = true;
        // 127.0.0.2 is outside the loopback exception (127.0.0.1/::1/localhost).
        const quint16 port = homeserver.listen(QHostAddress::AnyIPv4);
        QVERIFY(port != 0);
        const QString hs = QStringLiteral("http://127.0.0.2:%1").arg(port);

        InMemorySecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        RustSdkMatrixClient client(&settings);
        AuthManager auth(&client);
        QSignalSpy refused(&client, &MatrixClient::browserLaunchFailed);
        QSignalSpy failed(&auth, &AuthManager::loginFailed);
        QStringList stages;
        connect(&auth, &AuthManager::loginStageChanged, this,
                [&] { stages.append(auth.loginStage()); });

        auth.beginSsoLogin(hs, QString());
        QVERIFY(auth.browserLoginInProgress());
        QTRY_VERIFY_WITH_TIMEOUT(!refused.isEmpty(), 30000);
        QTRY_VERIFY2_WITH_TIMEOUT(!auth.browserLoginInProgress(),
                                  "the refused attempt was left waiting", 5000);
        QVERIFY(!auth.isLoggingIn());
        QVERIFY2(!stages.contains(QStringLiteral("waiting_for_browser")),
                 qPrintable(stages.join(QLatin1Char(','))));
        QCOMPARE(auth.loginStage(), QStringLiteral("idle"));
        QCOMPARE(failed.count(), 1);
        QVERIFY2(auth.lastError().contains(QStringLiteral("sign-in page")),
                 qPrintable(auth.lastError()));
        QVERIFY(auth.browserLoginUnavailable());
    }

    void anHttpLoopbackOAuthIssuerReachesTheBrowser()
    {
        DiscoveryHomeserver homeserver;
        homeserver.offerOAuthMetadata = true;
        homeserver.oauthHttpLoopback = true;
        const quint16 port = homeserver.listen();
        QVERIFY(port != 0);
        const QString hs = QStringLiteral("http://127.0.0.1:%1").arg(port);

        UrlCapture browser;
        QDesktopServices::setUrlHandler(QStringLiteral("http"), &browser, "open");
        QDesktopServices::setUrlHandler(QStringLiteral("https"), &browser, "open");

        InMemorySecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        RustSdkMatrixClient client(&settings);
        AuthManager auth(&client);
        QSignalSpy launchFailed(&client, &MatrixClient::browserLaunchFailed);

        auth.beginBrowserLogin(hs);
        QVERIFY(auth.browserLoginInProgress());
        QTRY_VERIFY2_WITH_TIMEOUT(!browser.urls.isEmpty(),
                                  "the http loopback authorization page never reached "
                                  "the browser", 30000);
        QTRY_VERIFY_WITH_TIMEOUT(auth.loginStage() == QLatin1String("waiting_for_browser"),
                                 30000);
        QVERIFY(auth.browserLoginInProgress());
        QCOMPARE(launchFailed.count(), 0);
        QVERIFY(homeserver.registrations >= 1);
        const QUrl launched = browser.urls.first();
        QCOMPARE(launched.scheme(), QStringLiteral("http"));
        QCOMPARE(launched.host(), QStringLiteral("127.0.0.1"));
        QCOMPARE(quint16(launched.port()), port);
        QCOMPARE(launched.path(), QStringLiteral("/authorize"));
        const QUrlQuery query(launched);
        QCOMPARE(query.queryItemValue(QStringLiteral("client_id")),
                 QStringLiteral("lightning-test-client"));
        QVERIFY2(query.hasQueryItem(QStringLiteral("redirect_uri")),
                 qPrintable(launched.toString()));

        auth.cancelBrowserLogin();
        QDesktopServices::unsetUrlHandler(QStringLiteral("http"));
        QDesktopServices::unsetUrlHandler(QStringLiteral("https"));
    }

    void anHttpLoopbackSsoPageReachesTheBrowser()
    {
        DiscoveryHomeserver homeserver;
        homeserver.offerSso = true;
        const quint16 port = homeserver.listen();
        QVERIFY(port != 0);
        const QString hs = QStringLiteral("http://127.0.0.1:%1").arg(port);

        UrlCapture browser;
        QDesktopServices::setUrlHandler(QStringLiteral("http"), &browser, "open");
        QDesktopServices::setUrlHandler(QStringLiteral("https"), &browser, "open");

        InMemorySecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        RustSdkMatrixClient client(&settings);
        AuthManager auth(&client);
        QSignalSpy launchFailed(&client, &MatrixClient::browserLaunchFailed);

        auth.beginSsoLogin(hs, QString());
        QVERIFY(auth.browserLoginInProgress());
        QTRY_VERIFY2_WITH_TIMEOUT(!browser.urls.isEmpty(),
                                  "the http loopback SSO page never reached the "
                                  "browser", 30000);
        QTRY_VERIFY_WITH_TIMEOUT(auth.loginStage() == QLatin1String("waiting_for_browser"),
                                 30000);
        QVERIFY(auth.browserLoginInProgress());
        QCOMPARE(launchFailed.count(), 0);
        const QUrl launched = browser.urls.first();
        QCOMPARE(launched.scheme(), QStringLiteral("http"));
        QCOMPARE(launched.host(), QStringLiteral("127.0.0.1"));
        QCOMPARE(quint16(launched.port()), port);
        QVERIFY2(launched.path().contains(QStringLiteral("/login/sso/redirect")),
                 qPrintable(launched.toString()));

        auth.cancelBrowserLogin();
        QDesktopServices::unsetUrlHandler(QStringLiteral("http"));
        QDesktopServices::unsetUrlHandler(QStringLiteral("https"));
    }

    void anSsoLoginTokenReachesTheServerDecodedAndTheSessionIsSaved()
    {
        DiscoveryHomeserver homeserver;
        homeserver.expectedLoginToken = QStringLiteral("abc+def%ghi");
        homeserver.loginUserId = QStringLiteral("@sso-ok:example.org");
        const quint16 port = homeserver.listen();
        QVERIFY(port != 0);
        const QString hs = QStringLiteral("http://127.0.0.1:%1").arg(port);

        InMemorySecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        RustSdkMatrixClient client(&settings);
        QSignalSpy urlReady(&client, &MatrixClient::ssoBrowserUrlReady);
        QSignalSpy succeeded(&client, &MatrixClient::loginSucceeded);
        QSignalSpy failed(&client, &MatrixClient::loginFailed);

        client.beginSsoLogin(hs, QString());
        QTRY_VERIFY2_WITH_TIMEOUT(!urlReady.isEmpty(),
                                  "the SSO page was never announced", 30000);
        const QUrl ssoUrl(urlReady.first().at(0).toString());
        const QString redirect =
            QUrlQuery(ssoUrl).queryItemValue(QStringLiteral("redirectUrl"),
                                             QUrl::FullyDecoded);
        QVERIFY2(!redirect.isEmpty(), qPrintable(ssoUrl.toString()));
        QVERIFY(deliverCallback(redirect,
                                QStringLiteral("?loginToken=abc%2Bdef%25ghi")));

        QTRY_VERIFY2_WITH_TIMEOUT(!failed.isEmpty() || !succeeded.isEmpty(),
                                  "the SSO callback was never answered", 30000);
        QCOMPARE(failed.count(), 0);
        QCOMPARE(homeserver.tokenLogins, 1);
        QCOMPARE(homeserver.loginToken, homeserver.expectedLoginToken);
        QCOMPARE(settings.authTypeFor(homeserver.loginUserId), QStringLiteral("sso"));
        QVERIFY(!settings.isOAuthAccount(homeserver.loginUserId));
        QVERIFY(settings.hasSavedAccount(homeserver.loginUserId));
        QCOMPARE(settings.accessTokenFor(homeserver.loginUserId),
                 QStringLiteral("sso-access"));
        QCOMPARE(settings.refreshTokenFor(homeserver.loginUserId),
                 QStringLiteral("sso-refresh"));
        QCOMPARE(settings.accountRecord(homeserver.loginUserId)
                     .value(QStringLiteral("deviceId")).toString(),
                 homeserver.loginDeviceId);
    }

    // The first browser sign-in leaves its adopted Rust handle alive. A
    // pending route configured afterwards must route a second browser
    // sign-in for the same account and device even though building its
    // handle releases the first: the release must not eat the pending flag.
    void aSecondBrowserSignInIsRoutedThroughThePendingProxyLeftByTheFirst()
    {
        DiscoveryHomeserver homeserver;
        homeserver.loginUserId = QStringLiteral("@sso-routed:example.org");
        const quint16 port = homeserver.listen();
        QVERIFY(port != 0);
        const QString hs = QStringLiteral("http://127.0.0.1:%1").arg(port);

        InMemorySecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        RustSdkMatrixClient client(&settings);
        QSignalSpy urlReady(&client, &MatrixClient::ssoBrowserUrlReady);
        QSignalSpy succeeded(&client, &MatrixClient::loginSucceeded);
        QSignalSpy failed(&client, &MatrixClient::loginFailed);

        client.beginSsoLogin(hs, QString());
        QTRY_VERIFY_WITH_TIMEOUT(!urlReady.isEmpty(), 30000);
        const QUrl ssoUrl(urlReady.first().at(0).toString());
        const QString redirect =
            QUrlQuery(ssoUrl).queryItemValue(QStringLiteral("redirectUrl"),
                                              QUrl::FullyDecoded);
        QVERIFY(!redirect.isEmpty());
        QVERIFY(deliverCallback(redirect, QStringLiteral("?loginToken=tok-one")));
        QTRY_VERIFY_WITH_TIMEOUT(!failed.isEmpty() || !succeeded.isEmpty(), 30000);
        QCOMPARE(failed.count(), 0);
        QCOMPARE(succeeded.count(), 1);

        QTcpServer probe;
        QVERIFY(probe.listen(QHostAddress::LocalHost, 0));
        const quint16 deadPort = probe.serverPort();
        probe.close();
        matrix::network_route::Route pending;
        pending.kind = matrix::network_route::Kind::Http;
        pending.host = QStringLiteral("127.0.0.1");
        pending.port = deadPort;
        QCOMPARE(matrix::network_route::savePending(
                     &settings, &secrets, pending,
                     matrix::network_route::PasswordChange::Keep, {}),
                 QString());

        QVERIFY(client.ensureOAuthBootstrapHandle(hs));
        client.m_ssoHomeserver = hs;
        client.completeSsoLogin(homeserver.loginUserId, homeserver.loginDeviceId,
                                QStringLiteral("sso-access"),
                                QStringLiteral("sso-refresh"));
        QVERIFY2(client.networkRouteActive(),
                 "the second browser sign-in's handle was built without the pending route");
        QTRY_VERIFY_WITH_TIMEOUT(!failed.isEmpty() || succeeded.count() >= 2, 30000);
    }

    void anExpiredSsoLoginTokenFailsAndSavesNothing()
    {
        DiscoveryHomeserver homeserver;
        homeserver.refuseTokenLogin = true;
        homeserver.expectedLoginToken = QStringLiteral("expired-token");
        homeserver.loginUserId = QStringLiteral("@sso-expired:example.org");
        const quint16 port = homeserver.listen();
        QVERIFY(port != 0);
        const QString hs = QStringLiteral("http://127.0.0.1:%1").arg(port);

        InMemorySecretStore secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        RustSdkMatrixClient client(&settings);
        QSignalSpy urlReady(&client, &MatrixClient::ssoBrowserUrlReady);
        QSignalSpy succeeded(&client, &MatrixClient::loginSucceeded);
        QSignalSpy failed(&client, &MatrixClient::loginFailed);

        client.beginSsoLogin(hs, QString());
        QTRY_VERIFY2_WITH_TIMEOUT(!urlReady.isEmpty(),
                                  "the SSO page was never announced", 30000);
        const QUrl ssoUrl(urlReady.first().at(0).toString());
        const QString redirect =
            QUrlQuery(ssoUrl).queryItemValue(QStringLiteral("redirectUrl"),
                                             QUrl::FullyDecoded);
        QVERIFY2(!redirect.isEmpty(), qPrintable(ssoUrl.toString()));
        QVERIFY(deliverCallback(redirect, QStringLiteral("?loginToken=expired-token")));

        QTRY_VERIFY2_WITH_TIMEOUT(!failed.isEmpty() || !succeeded.isEmpty(),
                                  "the expired SSO token was never answered", 30000);
        QCOMPARE(succeeded.count(), 0);
        QCOMPARE(failed.count(), 1);
        QVERIFY2(failed.first().at(0).toString().contains(
                     QStringLiteral("could not be completed")),
                 qPrintable(failed.first().at(0).toString()));
        QCOMPARE(homeserver.tokenLogins, 1);
        QCOMPARE(homeserver.loginToken, homeserver.expectedLoginToken);
        QVERIFY(client.currentUserId().isEmpty());
        QVERIFY(!settings.hasSavedAccount(homeserver.loginUserId));
        QVERIFY(settings.activeAccountUserId() != homeserver.loginUserId);
    }

    void aCancelledBrowserSignInBeforeTheCallbackLeavesNothingBehind()
    {
        DiscoveryHomeserver homeserver;
        homeserver.offerSso = true;
        const quint16 port = homeserver.listen();
        QVERIFY(port != 0);
        const QString hs = QStringLiteral("http://127.0.0.1:%1").arg(port);
        const QStringList rootsBefore =
            QDir(matrix::app_data::primaryRoot())
                .entryList(QDir::Dirs | QDir::NoDotAndDotDot);

        CountingSecrets secrets;
        SettingsManager settings;
        settings.setSecretStore(&secrets);
        RustSdkMatrixClient client(&settings);
        QSignalSpy failed(&client, &MatrixClient::loginFailed);

        client.beginSsoLogin(hs, QString());
        QVERIFY(client.m_ssoInFlight);
        QVERIFY(client.m_ssoCallback);
        QVERIFY(client.m_ssoCallback->isListening());
        const QString redirect = client.m_ssoCallback->redirectUri();
        QVERIFY(!redirect.isEmpty());

        client.cancelSsoLogin();

        QCOMPARE(failed.count(), 1);
        QVERIFY2(failed.last().at(0).toString().contains(QStringLiteral("cancelled")),
                 qPrintable(failed.last().at(0).toString()));
        QVERIFY(!client.m_ssoInFlight);
        QVERIFY2(!client.m_ssoCallback,
                 "the callback listener outlived the cancelled attempt");
        QCOMPARE(secrets.writes, 0);
        QVERIFY(!settings.hasSession());
        QCOMPARE(QDir(matrix::app_data::primaryRoot())
                     .entryList(QDir::Dirs | QDir::NoDotAndDotDot),
                 rootsBefore);

        QTcpServer probe;
        QVERIFY2(probe.listen(QHostAddress::LocalHost, quint16(QUrl(redirect).port())),
                 "the cancelled attempt still holds its loopback port");
    }

    void leavingTheSignInScreenCancelsTheBrowserSignIn()
    {
        DiscoveryHomeserver homeserver;
        const quint16 port = homeserver.listen();
        QVERIFY(port != 0);
        const QString hs = QStringLiteral("http://127.0.0.1:%1").arg(port);
        QCoreApplication::setApplicationName(QStringLiteral("browser-sign-in-abandon"));
        AppController app(AppController::RustBackend, false,
                          [](QObject *parent) -> std::unique_ptr<SecretStore> {
                              return std::make_unique<InMemorySecretStore>(parent);
                          });
        app.showLogin();
        app.auth()->beginSsoLogin(hs, QString());
        QVERIFY(app.auth()->browserLoginInProgress());
        app.showMain();
        QVERIFY(!app.auth()->browserLoginInProgress());
        QCOMPARE(app.currentScreen(), AppController::MainScreen);
    }

private:
    QTemporaryDir m_home;
};

QTEST_MAIN(BrowserSignInEdgeTest)
#include "BrowserSignInEdgeTest.moc"
