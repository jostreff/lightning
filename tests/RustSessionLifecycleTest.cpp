#include "matrix/LoginFailureText.h"
#include "matrix/RustSessionPolicy.h"
#include "matrix/SessionLifecycleGuard.h"

#include <QFile>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QtTest>

class RustSessionLifecycleTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void signOutInvalidatesOldCallbacks();
    void newLoginGetsNewGeneration();
    void adoptionIsANewGenerationWithoutSignOut();
    void unknownTokenSemanticsFollowGeneration();
    void passwordLoginStorePolicy();
    void oauthLoginStorePolicy();
    void oauthReauthorizationKeepsItsOwnStore();
    void restoreStorePolicy();
    void mismatchClassifierIsNarrow();
    void aSignInTheKeyringLostIsNeverAResetAndResumesOnlyItsOwnAccount();
    void aPasswordSignInFailureNeverShowsTheBackendsMessage();
    void aBrowserSignInFailureBeforeThePageNeverShowsTheBackendsMessage();
    void theEventDrainStopsWithTheHandleItPolls();
    void aSignOutIsRecordedBeforeTheServerLogoutAndFinishedAtTheNextStart();

private:
    matrix::app_data::AccountIdentity identity(const QString &user) const;
    QTemporaryDir m_dataHome;
};

void RustSessionLifecycleTest::initTestCase()
{
    QVERIFY(m_dataHome.isValid());
    qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
}

matrix::app_data::AccountIdentity RustSessionLifecycleTest::identity(
    const QString &user) const
{
    matrix::app_data::AccountIdentity out;
    const bool ok = matrix::app_data::resolveAccountIdentity(
        QStringLiteral("https://matrix.example"), user, &out);
    Q_ASSERT(ok);
    return out;
}

void RustSessionLifecycleTest::signOutInvalidatesOldCallbacks()
{
    SessionLifecycleGuard guard;
    const quint64 old = guard.beginSession();
    QVERIFY(guard.acceptsActive(old));

    const quint64 signedOut = guard.beginSignOut(old);
    QVERIFY(signedOut > old);
    QVERIFY(!guard.acceptsActive(old));
    QVERIFY(guard.acceptsShutdownCompletion(old));

    QVERIFY(!guard.acceptsActive(old));
    guard.finishSignOut();
    QVERIFY(!guard.acceptsShutdownCompletion(old));
}

void RustSessionLifecycleTest::newLoginGetsNewGeneration()
{
    SessionLifecycleGuard guard;
    const quint64 first = guard.beginSession();
    guard.beginSignOut(first);
    guard.finishSignOut();
    const quint64 second = guard.beginSession();
    QVERIFY(second > first);
    QVERIFY(!guard.acceptsActive(first));
    QVERIFY(guard.acceptsActive(second));
}

void RustSessionLifecycleTest::adoptionIsANewGenerationWithoutSignOut()
{
    SessionLifecycleGuard guard;
    const quint64 background = guard.beginSession();
    QVERIFY(guard.acceptsActive(background));

    const quint64 adopted = guard.beginSession();
    QVERIFY(adopted > background);
    QVERIFY(!guard.acceptsActive(background));
    QVERIFY(guard.acceptsActive(adopted));
    QVERIFY(!guard.signingOut());
}

void RustSessionLifecycleTest::unknownTokenSemanticsFollowGeneration()
{
    const QString error = QStringLiteral(
        "[401 / M_UNKNOWN_TOKEN] Invalid access token passed");
    QVERIFY(matrix::rust_session::isUnknownToken(error));

    SessionLifecycleGuard guard;
    const quint64 active = guard.beginSession();
    QVERIFY(guard.acceptsActive(active));
    guard.beginSignOut(active);
    QVERIFY(!guard.acceptsActive(active));
}

void RustSessionLifecycleTest::passwordLoginStorePolicy()
{
    const auto target = identity(QStringLiteral("alice"));
    using Reason = matrix::rust_session::StoreBlockReason;

    QCOMPARE(matrix::rust_session::passwordLoginBlockReason(
                 target, false, false, {}),
             Reason::None);
    QCOMPARE(matrix::rust_session::passwordLoginBlockReason(
                 target, false, true, QStringLiteral("DEVICE")),
             Reason::None);
    QCOMPARE(matrix::rust_session::passwordLoginBlockReason(
                 target, true, false, {}),
             Reason::MissingSessionMetadata);
    QCOMPARE(matrix::rust_session::passwordLoginBlockReason(
                 target, true, true, {}),
             Reason::MissingDeviceId);
    QCOMPARE(matrix::rust_session::passwordLoginBlockReason(
                 target, true, true, QStringLiteral("DEVICE")),
             Reason::ExistingStoreNeedsRestore);
}

void RustSessionLifecycleTest::oauthLoginStorePolicy()
{
    using matrix::rust_session::oauthLoginBlockReason;
    using matrix::rust_session::StoreBlockReason;

    const auto target = identity(QStringLiteral("@alice:matrix.example"));

    QCOMPARE(oauthLoginBlockReason(target,false,
false, QString{},
                                   QStringLiteral("NEWDEVICE")),
             StoreBlockReason::None);

    QCOMPARE(oauthLoginBlockReason(target, true, false, QString{},
                                   QStringLiteral("NEWDEVICE")),
             StoreBlockReason::MissingSessionMetadata);

    QCOMPARE(oauthLoginBlockReason(target, true, true, QString{},
                                   QStringLiteral("NEWDEVICE")),
             StoreBlockReason::MissingDeviceId);

    QCOMPARE(oauthLoginBlockReason(target, true, true,
                                   QStringLiteral("OLDDEVICE"), QString{}),
             StoreBlockReason::MissingDeviceId);
    QCOMPARE(oauthLoginBlockReason(target, true, true,
                                   QStringLiteral("OLDDEVICE"),
                                   QStringLiteral("   ")),
             StoreBlockReason::MissingDeviceId);

    QCOMPARE(oauthLoginBlockReason(target, true, true,
                                   QStringLiteral("OLDDEVICE"),
                                   QStringLiteral("NEWDEVICE")),
             StoreBlockReason::ExistingStoreNeedsRestore);

    QCOMPARE(oauthLoginBlockReason(target, true, true,
                                   QStringLiteral("ABCDEF"),
                                   QStringLiteral("abcdef")),
             StoreBlockReason::ExistingStoreNeedsRestore);
}

void RustSessionLifecycleTest::oauthReauthorizationKeepsItsOwnStore()
{
    using matrix::rust_session::oauthLoginBlockReason;
    using matrix::rust_session::StoreBlockReason;

    const auto target = identity(QStringLiteral("@alice:matrix.example"));

    QCOMPARE(oauthLoginBlockReason(target,true,
true,
                                   QStringLiteral("SAMEDEVICE"),
                                   QStringLiteral("SAMEDEVICE")),
             StoreBlockReason::None);

    QCOMPARE(oauthLoginBlockReason(target, true, true,
                                   QStringLiteral("  SAMEDEVICE  "),
                                   QStringLiteral("SAMEDEVICE")),
             StoreBlockReason::None);

    QVERIFY(!matrix::rust_session::suggestsLocalReset(
        StoreBlockReason::ExistingStoreNeedsRestore));
    QVERIFY(matrix::rust_session::suggestsLocalReset(
        StoreBlockReason::MissingSessionMetadata));
    QVERIFY(matrix::rust_session::suggestsLocalReset(
        StoreBlockReason::InvalidSavedIdentity));
}

void RustSessionLifecycleTest::restoreStorePolicy()
{
    const auto target = identity(QStringLiteral("alice"));
    using Reason = matrix::rust_session::StoreBlockReason;
    QCOMPARE(matrix::rust_session::restoreBlockReason(target, true, {}),
             Reason::MissingDeviceId);
    QCOMPARE(matrix::rust_session::restoreBlockReason(
                 target, false, QStringLiteral("DEVICE")),
             Reason::MissingStoreForSavedSession);
    QCOMPARE(matrix::rust_session::restoreBlockReason(
                 target, true, QStringLiteral("DEVICE")),
             Reason::None);
}

void RustSessionLifecycleTest::mismatchClassifierIsNarrow()
{
    QVERIFY(matrix::rust_session::isStoreOwnershipMismatch(QStringLiteral(
        "the store doesn't match the account in the constructor")));
    QVERIFY(matrix::rust_session::isStoreOwnershipMismatch(QStringLiteral(
        "account in the store doesn't match the restored session")));
    QVERIFY(matrix::rust_session::isStoreOwnershipMismatch(QStringLiteral(
        "This local Lightning Rust SDK store belongs to a different Matrix "
        "session or device.")));
    QVERIFY(!matrix::rust_session::isStoreOwnershipMismatch(QStringLiteral(
        "Matrix Rust SDK login failed: invalid password")));
    QVERIFY(!matrix::rust_session::isStoreOwnershipMismatch(QStringLiteral(
        "Matrix Rust SDK login failed: network unavailable")));
}

void RustSessionLifecycleTest::aSignInTheKeyringLostIsNeverAResetAndResumesOnlyItsOwnAccount()
{
    using matrix::rust_session::lostSignInDeviceMayResume;
    using Reason = matrix::rust_session::StoreBlockReason;
    QVERIFY(!matrix::rust_session::suggestsLocalReset(Reason::KeyringLostSession));
    QCOMPARE(matrix::rust_session::diagnosticName(Reason::KeyringLostSession),
             QStringLiteral("keyring_lost_session"));
    QVERIFY(!matrix::rust_session::suggestsLocalResetForCode(
        QStringLiteral("keyring_lost_session")));

    const QString user = QStringLiteral("@kai:example.org");
    const QString server = QStringLiteral("https://example.org");
    const QString device = QStringLiteral("KAIDEVICE");
    QVERIFY(lostSignInDeviceMayResume(user, server, user, server, device, false));
    QVERIFY(!lostSignInDeviceMayResume(user, QStringLiteral("https://evil.example"),
                                       user, server, device, false));
    QVERIFY(!lostSignInDeviceMayResume(QStringLiteral("@Kai:example.org"), server,
                                       user, server, device, false));
    QVERIFY(!lostSignInDeviceMayResume(user, server, user, server, device, true));
    QVERIFY(!lostSignInDeviceMayResume(user, server, user, server, QString(), false));
    QVERIFY(!lostSignInDeviceMayResume(user, server, user, server,
                                       QStringLiteral("  "), false));
    QVERIFY(!lostSignInDeviceMayResume(QString(), server, user, server, device, false));
}

void RustSessionLifecycleTest::aPasswordSignInFailureNeverShowsTheBackendsMessage()
{
    using matrix::login_failure::passwordText;
    const QString backend = QStringLiteral(
        "Matrix Rust SDK login failed: the server returned an error: "
        "[404 / M_NOT_FOUND] This account does not exist.");
    const auto leaks = [&](const QString &text) {
        return text.contains(QLatin1String("Matrix Rust SDK"))
            || text.contains(QLatin1String("This account does not exist"))
            || text.contains(QLatin1String("the server returned"));
    };

    const QString notFound = passwordText(QStringLiteral("http_404_M_NOT_FOUND"), backend);
    QVERIFY2(!leaks(notFound), qPrintable(notFound));
    QVERIFY2(notFound.contains(QLatin1String("@name:example.org")), qPrintable(notFound));
    QCOMPARE(passwordText(QStringLiteral("http_403_M_FORBIDDEN"), backend),
             QStringLiteral("Wrong username or password."));
    QCOMPARE(passwordText(QStringLiteral("http_429_rate_limited"), backend),
             QStringLiteral("Too many attempts. Wait a minute and try again."));
    QCOMPARE(passwordText(QStringLiteral("http_429_no_errcode"), backend),
             QStringLiteral("Too many attempts. Wait a minute and try again."));
    QCOMPARE(passwordText(QStringLiteral("cancelled"), backend),
             QStringLiteral("Stopped waiting for the server. If it still completes this "
                            "sign-in, the account may open on its own."));
    QCOMPARE(passwordText(QStringLiteral("connect"), backend),
             QStringLiteral("Can't reach the server. Check your connection and try again."));

    const QString slow = passwordText(QStringLiteral("timeout"), backend);
    QVERIFY2(slow.contains(QLatin1String("taking too long")), qPrintable(slow));
    QVERIFY(!slow.contains(QLatin1String("Can't reach")));

    const QString other = passwordText(QStringLiteral("http_500_M_UNKNOWN"), backend);
    QVERIFY2(!leaks(other), qPrintable(other));
    QVERIFY2(other.contains(QLatin1String("(http_500_M_UNKNOWN)")), qPrintable(other));
    const QString unreachable = passwordText(
        QStringLiteral("client_build_failed"),
        QStringLiteral("failed to build Matrix Rust SDK client: error sending "
                       "request for url (http://127.0.0.1:18115/.well-known/matrix/client)"));
    QVERIFY2(unreachable.startsWith(QLatin1String("Can't reach a Matrix server")),
             qPrintable(unreachable));
    QVERIFY(!unreachable.contains(QLatin1String("127.0.0.1")));
    const QString build = passwordText(
        QStringLiteral("client_build_failed"),
        QStringLiteral("failed to build Matrix Rust SDK client: Error from the SQLite store"));
    QVERIFY2(!build.contains(QLatin1String("SQLite")) && !leaks(build), qPrintable(build));
    const QString protectedStore = passwordText(
        QStringLiteral("client_build_failed"),
        QStringLiteral("the account's protected storage cannot be opened: "
                       "a store key was not delivered"));
    QVERIFY2(protectedStore.contains(QLatin1String("protected local storage")),
             qPrintable(protectedStore));
    QVERIFY2(protectedStore.contains(QLatin1String("store key was not delivered")),
             qPrintable(protectedStore));
    QVERIFY2(!protectedStore.contains(QLatin1String("Check your details")),
             qPrintable(protectedStore));
    QVERIFY(!protectedStore.contains(QLatin1String("server address")));
    QVERIFY2(passwordText(QStringLiteral("proxy_unreachable"), backend)
                 .startsWith(QStringLiteral("Can't reach the proxy.")),
             qPrintable(passwordText(QStringLiteral("proxy_unreachable"), backend)));
    QVERIFY2(passwordText(QStringLiteral("proxy_auth_failed"), backend)
                 .contains(QStringLiteral("refused")),
             qPrintable(passwordText(QStringLiteral("proxy_auth_failed"), backend)));
    QVERIFY2(passwordText(QStringLiteral("server_unreachable_via_proxy"), backend)
                 .contains(QStringLiteral("through the proxy")),
             qPrintable(passwordText(QStringLiteral("server_unreachable_via_proxy"), backend)));
    QVERIFY2(passwordText(QStringLiteral("route_unavailable"), backend)
                 .contains(QStringLiteral("did not connect directly")),
             qPrintable(passwordText(QStringLiteral("route_unavailable"), backend)));
    QCOMPARE(passwordText(QStringLiteral("client_build_failed"),
                          QStringLiteral("network route unavailable: x")),
             passwordText(QStringLiteral("route_unavailable"), backend));
    const QString odd = passwordText(QStringLiteral("token=syl_abc <b>"), backend);
    QVERIFY2(!odd.contains(QLatin1String("syl_abc")) && !leaks(odd), qPrintable(odd));
    QVERIFY(!leaks(passwordText(QString(), backend)));
}

void RustSessionLifecycleTest::aBrowserSignInFailureBeforeThePageNeverShowsTheBackendsMessage()
{
    using matrix::login_failure::browserText;
    const QString backend = QStringLiteral(
        "Matrix OAuth authorization request failed: client registration "
        "failed: Request failed");
    const auto leaks = [&](const QString &text) {
        return text.contains(QLatin1String("Matrix OAuth"))
            || text.contains(QLatin1String("registration failed"))
            || text.contains(QLatin1String("Request failed"));
    };

    const QString refused = browserText(QStringLiteral("registration_connect"), backend);
    QVERIFY2(!leaks(refused), qPrintable(refused));
    QVERIFY2(refused.contains(QLatin1String("browser"))
                 && refused.contains(QLatin1String("try again")),
             qPrintable(refused));
    QVERIFY2(!browserText(QStringLiteral("connect"), backend).contains(
                 QLatin1String("too long")),
             "a refused connection read as a timeout");
    const QString slow = browserText(QStringLiteral("registration_timeout"), backend);
    QVERIFY2(slow.contains(QLatin1String("too long")) && !leaks(slow), qPrintable(slow));
    QVERIFY2(!browserText(QStringLiteral("timeout"), backend).contains(
                 QLatin1String("couldn't reach")),
             "a timeout read as a refused connection");

    for (const QString &reason : { QStringLiteral("registration_not_supported"),
                                   QStringLiteral("discovery_not_supported"),
                                   QStringLiteral("discovery_failed"),
                                   QStringLiteral("registration_bad_json"),
                                   QStringLiteral("registration_invalid_client_metadata"),
                                   QStringLiteral("other") }) {
        const QString text = browserText(reason, backend);
        QVERIFY2(!leaks(text), qPrintable(reason + QLatin1String(": ") + text));
        QVERIFY2(text.contains(QLatin1String("browser sign-in")), qPrintable(text));
    }

    const QString plain = QStringLiteral("This server does not create accounts from Lightning.");
    QCOMPARE(browserText(QStringLiteral("prompt_create_unsupported"), plain), plain);
    QVERIFY2(browserText(QStringLiteral("proxy_unreachable"), backend)
                 .startsWith(QStringLiteral("Can't reach the proxy.")),
             "a proxy failure lost its proxy words");
    const QString unreachable = browserText(
        QStringLiteral("client_build_failed"),
        QStringLiteral("failed to build Matrix Rust SDK client: error sending "
                       "request for url (http://10.0.0.9:18009/.well-known/matrix/client)"));
    QVERIFY2(unreachable.startsWith(QLatin1String("Can't reach a Matrix server")),
             qPrintable(unreachable));
    QVERIFY(!unreachable.contains(QLatin1String("10.0.0.9")));
    QVERIFY(browserText(QStringLiteral("client_build_failed"),
                        QStringLiteral("network route unavailable: x"))
                == browserText(QStringLiteral("route_unavailable"), backend));
}

void RustSessionLifecycleTest::theEventDrainStopsWithTheHandleItPolls()
{
    QFile file(QStringLiteral(QT_TESTCASE_SOURCEDIR "/src/matrix/RustSdkMatrixClient.cpp"));
    QVERIFY2(file.open(QIODevice::ReadOnly | QIODevice::Text),
             qPrintable(file.errorString()));
    const QString source = QString::fromUtf8(file.readAll());
    const qsizetype start = source.indexOf(
        QLatin1String("void RustSdkMatrixClient::pollRustEvents()"));
    QVERIFY(start >= 0);
    const qsizetype drain = source.indexOf(
        QLatin1String("void RustSdkMatrixClient::drainSdkEvents("), start);
    QVERIFY(drain > start);
    const qsizetype end = source.indexOf(QLatin1String("\nvoid RustSdkMatrixClient::"), drain + 1);
    QVERIFY(end > start);
    const QString body = source.mid(start, end - start);

    const QStringList polls = { QStringLiteral("mx_rust_poll_command_event(m_rustHandle)"),
                                QStringLiteral("mx_rust_poll_event(m_rustHandle)") };
    for (int i = 0; i < polls.size(); ++i) {
        const qsizetype from = body.indexOf(polls.at(i));
        QVERIFY2(from >= 0, qPrintable(polls.at(i)));
        const qsizetype to = i + 1 < polls.size() ? body.indexOf(polls.at(i + 1)) : body.size();
        QVERIFY(to > from);
        const QString loop = body.mid(from, to - from);
        QVERIFY2(loop.contains(QLatin1String("rustPollFailed(raw)")),
                 qPrintable(polls.at(i) + QStringLiteral(": an \"error:\" answer is not ended")));
        QVERIFY2(loop.contains(QRegularExpression(QStringLiteral(
                     "!m_rustHandle\\s*\\|\\|\\s*m_handleGeneration\\s*!=\\s*eventGeneration"))),
                 qPrintable(polls.at(i) + QStringLiteral(": keeps polling a released handle")));
    }
}

void RustSessionLifecycleTest::aSignOutIsRecordedBeforeTheServerLogoutAndFinishedAtTheNextStart()
{
    QFile file(QStringLiteral(QT_TESTCASE_SOURCEDIR "/src/matrix/RustSdkMatrixClient.cpp"));
    QVERIFY2(file.open(QIODevice::ReadOnly | QIODevice::Text),
             qPrintable(file.errorString()));
    const QString source = QString::fromUtf8(file.readAll());
    const auto body = [&](const QString &signature) {
        const qsizetype start = source.indexOf(signature);
        if (start < 0)
            return QString();
        const qsizetype end =
            source.indexOf(QLatin1String("\nvoid RustSdkMatrixClient::"), start + 1);
        const qsizetype otherEnd =
            source.indexOf(QLatin1String("\nRustSdkMatrixClient::"), start + 1);
        qsizetype stop = end < 0 ? source.size() : end;
        if (otherEnd > 0 && otherEnd < stop)
            stop = otherEnd;
        return source.mid(start, stop - start);
    };

    const QString logout = body(QStringLiteral("void RustSdkMatrixClient::logout()"));
    QVERIFY(!logout.isEmpty());
    const qsizetype recorded = logout.indexOf(QLatin1String("recordPendingSignOut("));
    QVERIFY2(recorded >= 0, "logout() never records the pending sign-out");
    for (const char *call : { "mx_rust_logout(", "mx_rust_oauth_logout(", "finishSignOut(" }) {
        const qsizetype at = logout.indexOf(QLatin1String(call));
        QVERIFY2(at > recorded, call);
    }

    const QString finish = body(QStringLiteral("void RustSdkMatrixClient::finishSignOut("));
    QVERIFY(!finish.isEmpty());
    const qsizetype removal = finish.indexOf(QLatin1String("removeAccountRustState(identity)"));
    const qsizetype cleared = finish.indexOf(QLatin1String("clearPendingSignOut("));
    QVERIFY(removal >= 0);
    QVERIFY2(cleared > removal, "the marker must outlive a store that was not removed");
    QVERIFY(finish.mid(removal, cleared - removal)
                .contains(QLatin1String("files.ok() && sessionOk")));

    const QString interrupted =
        body(QStringLiteral("void finishInterruptedSignOuts(SettingsManager *settings)"));
    QVERIFY(!interrupted.isEmpty());
    const qsizetype startupSession = interrupted.indexOf(QLatin1String("clearSessionForAccount("));
    const qsizetype startupRemoval = interrupted.indexOf(QLatin1String("removeAccountRustState(identity)"));
    const qsizetype startupCleared = interrupted.indexOf(QLatin1String("clearPendingSignOut("));
    QVERIFY(startupSession >= 0 && startupRemoval >= 0);
    QVERIFY2(startupCleared > startupSession && startupCleared > startupRemoval,
             "the startup completion clears the marker before both halves ran");
    QVERIFY2(interrupted.mid(startupRemoval, startupCleared - startupRemoval)
                 .contains(QLatin1String("files.ok() && sessionOk")),
             "the startup completion forgets a sign-out whose secrets are still at rest");

    const QString constructor = body(QStringLiteral(
        "RustSdkMatrixClient::RustSdkMatrixClient(SettingsManager *settings"));
    QVERIFY2(constructor.contains(QLatin1String("finishInterruptedSignOuts(m_settings)")),
             "an interrupted sign-out is never finished at the next start");
}

QTEST_MAIN(RustSessionLifecycleTest)
#include "RustSessionLifecycleTest.moc"
