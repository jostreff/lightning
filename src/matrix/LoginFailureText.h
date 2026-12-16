#pragma once

#include <QCoreApplication>
#include <QString>

namespace matrix::login_failure {

inline bool isReasonToken(const QString &reason)
{
    if (reason.isEmpty() || reason.size() > 64)
        return false;
    for (const QChar c : reason) {
        if (!(c.isLetterOrNumber() && c.unicode() < 0x80) && c != QLatin1Char('_')
            && c != QLatin1Char('.') && c != QLatin1Char('-'))
            return false;
    }
    return true;
}

inline bool isProxyReason(const QString &reason)
{
    return reason == QLatin1String("proxy_unreachable")
        || reason == QLatin1String("proxy_auth_failed")
        || reason == QLatin1String("server_unreachable_via_proxy")
        || reason == QLatin1String("route_unavailable");
}

// Words for a failure the sign-in's proxy route caused. The client says only
// which of the four happened, never the proxy's address or sign-in.
inline QString proxyText(const QString &reason)
{
    if (reason == QLatin1String("proxy_unreachable"))
        return QCoreApplication::translate(
            "RustSdkMatrixClient",
            "Can't reach the proxy. Check that the proxy is running and that "
            "its address and port are right, then try again.");
    if (reason == QLatin1String("proxy_auth_failed"))
        return QCoreApplication::translate(
            "RustSdkMatrixClient",
            "The proxy refused its user name or password. Check the proxy's "
            "sign-in details, then try again.");
    if (reason == QLatin1String("server_unreachable_via_proxy"))
        return QCoreApplication::translate(
            "RustSdkMatrixClient",
            "Can't reach the server through the proxy. The proxy answered, "
            "but the server didn't. Check the server address, then try again.");
    return QCoreApplication::translate(
        "RustSdkMatrixClient",
        "This sign-in's proxy can't be used — its password couldn't be read, "
        "or its settings are invalid — so Lightning did not connect directly. "
        "Check the proxy settings, then try again.");
}

inline bool isTransportReason(const QString &reason)
{
    return reason == QLatin1String("connect") || reason == QLatin1String("network")
        || reason == QLatin1String("timeout")
        || reason.endsWith(QLatin1String("_connect"))
        || reason.endsWith(QLatin1String("_network"))
        || reason.endsWith(QLatin1String("_timeout"));
}

// Words for a browser sign-in that failed before any page opened. Never the
// backend's message, which is the SDK error text (registration included).
inline QString browserText(const QString &reason, const QString &message)
{
    if (isProxyReason(reason))
        return proxyText(reason);
    if (reason == QLatin1String("prompt_create_unsupported") && !message.isEmpty())
        return message;
    if (reason == QLatin1String("client_build_failed")) {
        if (message.contains(QLatin1String("network route unavailable")))
            return proxyText(QStringLiteral("route_unavailable"));
        if (message.contains(QLatin1String("error sending request"))
            || message.contains(QLatin1String(".well-known")))
            return QCoreApplication::translate(
                "RustSdkMatrixClient",
                "Can't reach a Matrix server at that address. Check the address and "
                "your connection, and try again.");
    } else if (reason.endsWith(QLatin1String("_timeout"))
               || reason == QLatin1String("timeout")) {
        return QCoreApplication::translate(
            "RustSdkMatrixClient",
            "The server took too long to answer while Lightning was starting "
            "browser sign-in. Try again in a moment.");
    } else if (isTransportReason(reason)) {
        return QCoreApplication::translate(
            "RustSdkMatrixClient",
            "Lightning couldn't reach the server to start sign-in in your "
            "browser. Check your connection and the server address, then try again.");
    } else if (reason == QLatin1String("registration_not_supported")
               || reason == QLatin1String("discovery_not_supported")
               || reason == QLatin1String("discovery_failed")
               || reason == QLatin1String("registration_bad_json")
               || reason == QLatin1String("not_registered")) {
        return QCoreApplication::translate(
            "RustSdkMatrixClient",
            "Lightning couldn't start browser sign-in: this server doesn't "
            "offer one it can use.");
    }
    return QCoreApplication::translate(
        "RustSdkMatrixClient",
        "Lightning couldn't start browser sign-in. Try again.");
}

// Words for a password sign-in's failure. Never the backend's message, which
// is "Matrix Rust SDK login failed: <SDK error>" and quotes the server's own
// text; the caller logs it instead. `message` is read for one distinction
// only: a client that could not be built because the server could not be
// reached or discovered.
inline QString passwordText(const QString &reason, const QString &message)
{
    // Literal per call so lupdate finds each string. The context is the one
    // these strings had in RustSdkMatrixClient.cpp, so their translations
    // still match.
    if (isProxyReason(reason))
        return proxyText(reason);
    if (reason == QLatin1String("cancelled"))
        return QCoreApplication::translate(
            "RustSdkMatrixClient",
            "Stopped waiting for the server. If it still completes this "
            "sign-in, the account may open on its own.");
    if (reason.endsWith(QLatin1String("_M_FORBIDDEN")))
        return QCoreApplication::translate("RustSdkMatrixClient",
                                           "Wrong username or password.");
    if (reason.endsWith(QLatin1String("_M_NOT_FOUND")))
        return QCoreApplication::translate(
            "RustSdkMatrixClient",
            "There is no account with that username on this server. Check the "
            "username, or sign in with your full Matrix ID, like "
            "@name:example.org.");
    if (reason.contains(QLatin1String("M_LIMIT_EXCEEDED"))
        || reason.contains(QLatin1String("http_429")))
        return QCoreApplication::translate(
            "RustSdkMatrixClient", "Too many attempts. Wait a minute and try again.");
    if (reason.contains(QLatin1String("M_USER_DEACTIVATED")))
        return QCoreApplication::translate("RustSdkMatrixClient",
                                           "This account has been deactivated.");
    if (reason == QLatin1String("timeout"))
        return QCoreApplication::translate(
            "RustSdkMatrixClient",
            "The server is taking too long to answer. Try again in a moment, or "
            "check the server address.");
    if (reason == QLatin1String("connect") || reason == QLatin1String("network"))
        return QCoreApplication::translate(
            "RustSdkMatrixClient",
            "Can't reach the server. Check your connection and try again.");
    if (reason == QLatin1String("client_build_failed")
        && message.contains(QLatin1String("network route unavailable")))
        return proxyText(QStringLiteral("route_unavailable"));
    if (reason == QLatin1String("client_build_failed")
        && (message.contains(QLatin1String("protected storage cannot be opened"))
            || message.contains(QLatin1String("store key was not delivered"))))
        return QCoreApplication::translate(
            "RustSdkMatrixClient",
            "Your sign-in details were not the problem: this account's "
            "protected local storage could not be opened because its store "
            "key was not delivered. Protected storage needs a secure "
            "credential store (or an unlocked passphrase vault); turn off "
            "\u201CProtect storage for new accounts\u201D in Settings \u203A Labs, "
            "or sign in where a secure credential store is available, then "
            "try again.");
    if (reason == QLatin1String("client_build_failed")
        && (message.contains(QLatin1String("error sending request"))
            || message.contains(QLatin1String(".well-known"))))
        return QCoreApplication::translate(
            "RustSdkMatrixClient",
            "Can't reach a Matrix server at that address. Check the address and "
            "your connection, and try again.");
    if (isReasonToken(reason))
        return QCoreApplication::translate(
                   "RustSdkMatrixClient",
                   "Sign-in failed (%1). Check your details and the server "
                   "address, then try again.")
            .arg(reason);
    return QCoreApplication::translate(
        "RustSdkMatrixClient",
        "Sign-in failed. Check your details and the server address, then try "
        "again.");
}

}
