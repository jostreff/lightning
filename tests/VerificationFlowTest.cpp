
#include "app/AppController.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <QSignalBlocker>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#ifdef ENABLE_RUST_SDK_BACKEND
#include "matrix/RustSdkMatrixClient.h"
#endif

class VerificationFlowTest : public QObject
{
    Q_OBJECT

#ifdef ENABLE_RUST_SDK_BACKEND
private:
    static RustSdkMatrixClient *rustClient(AppController &app)
    {
        return app.findChild<RustSdkMatrixClient *>();
    }

    static QVariantList sampleEmojis()
    {
        QVariantList emojis;
        QVariantMap emoji;
        emoji.insert(QStringLiteral("symbol"), QStringLiteral("E"));
        emoji.insert(QStringLiteral("description"), QStringLiteral("Emoji"));
        emojis.append(emoji);
        return emojis;
    }

    // A synthetic, well-formed module grid, never a real QR payload:
    // matrix-sdk's QrVerification cannot be constructed from a test.
    static constexpr int kModules = 21;
    static QByteArray sampleGrid()
    {
        const int stride = (kModules + 7) / 8;
        return QByteArray(stride * kModules, '\x55');
    }

    static void reachQrReady(AppController &app, RustSdkMatrixClient *rust,
                             const QString &flowId)
    {
        Q_EMIT rust->verificationRequestStarted(
            flowId, QStringLiteral("@self:example.org"), true);
        Q_EMIT rust->verificationReady(flowId);
        QCOMPARE(app.verificationState(), QStringLiteral("ready"));
        Q_EMIT rust->verificationQrReady(flowId, kModules, sampleGrid());
        QVERIFY(app.verificationQrAvailable());
    }

    static void reachSasReady(AppController &app, RustSdkMatrixClient *rust,
                              const QString &flowId)
    {
        Q_EMIT rust->verificationRequestStarted(
            flowId, QStringLiteral("@self:example.org"), true);
        QCOMPARE(app.verificationState(),
                 QStringLiteral("waiting_for_other_session"));
        Q_EMIT rust->verificationSasReady(flowId, sampleEmojis(),
                                          QVariantList{});
        QCOMPARE(app.verificationState(), QStringLiteral("sas_ready"));
        QCOMPARE(app.verificationFlowId(), flowId);
    }

    static void failVerification(RustSdkMatrixClient *rust,
                                 const QString &flowId,
                                 const QString &category,
                                 int weStarted = 1, quint64 attempt = 0)
    {
        Q_EMIT rust->verificationFailed(flowId, category, attempt, weStarted);
    }

    static void cancelVerification(RustSdkMatrixClient *rust,
                                   const QString &flowId,
                                   const QString &category,
                                   int weStarted = 1, quint64 attempt = 0)
    {
        Q_EMIT rust->verificationCancelled(flowId, category, attempt, weStarted);
    }

    static void startOtherWithoutSdkResponse(AppController &app,
                                             RustSdkMatrixClient *rust)
    {
        if (!rust->m_lifecycle.acceptsActive(rust->m_handleGeneration))
            rust->m_handleGeneration = rust->m_lifecycle.beginSession();
        rust->m_rustLifecycle = 1;
        const QSignalBlocker blocker(rust);
        app.startUserVerification();
        QCOMPARE(app.verificationState(), QStringLiteral("starting"));
    }

    static QJsonObject otherStartedEvent(const QString &flowId,
                                         const QString &target, quint64 opId)
    {
        return QJsonObject{
            {QStringLiteral("type"), QStringLiteral("verification_request_started")},
            {QStringLiteral("flow_id"), flowId},
            {QStringLiteral("other_user_id"), target},
            {QStringLiteral("target_user_id"), target},
            {QStringLiteral("is_self_verification"), false},
            {QStringLiteral("flow_tag"), QStringLiteral("outgoing-other-user")},
            {QStringLiteral("lifecycle"), 1},
            {QStringLiteral("op_id"), static_cast<qint64>(opId)},
        };
    }

    static QJsonObject otherStartFailedEvent(const QString &target, quint64 opId)
    {
        return QJsonObject{
            {QStringLiteral("type"), QStringLiteral("verification_failed")},
            {QStringLiteral("flow_id"), QString()},
            {QStringLiteral("category"), QStringLiteral("network")},
            {QStringLiteral("target_user_id"), target},
            {QStringLiteral("flow_tag"), QStringLiteral("outgoing-other-user")},
            {QStringLiteral("lifecycle"), 1},
            {QStringLiteral("op_id"), static_cast<qint64>(opId)},
        };
    }

    static void reachOutgoingOther(AppController &app,
                                   RustSdkMatrixClient *rust,
                                   const QString &flowId,
                                   const QString &target)
    {
        app.beginUserVerification(target, QStringLiteral("Robin"));
        QCOMPARE(app.verificationState(),
                 QStringLiteral("confirm_target"));
        const quint64 op = app.verificationOperationIdForTest();
        QVERIFY(op != 0);
        startOtherWithoutSdkResponse(app, rust);
        Q_EMIT rust->verificationUserRequestStarted(
            flowId, target, 1, op, target);
        QCOMPARE(app.verificationState(),
                 QStringLiteral("waiting_for_other_session"));
    }
#endif

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        QVERIFY(m_dataHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
        QCoreApplication::setOrganizationName(
            QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("verification-flow-test"));
    }

    void init()
    {
        QSettings settings;
        settings.clear();
        settings.sync();
    }

    void confirmIsSynchronousAndAdvancesThroughPeerWaitToDone()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("SAS verification exists on the Rust backend only.");
#else
        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);
        reachSasReady(app, rust, QStringLiteral("flow-1"));

        QSignalSpy changed(&app, &AppController::verificationStateChanged);
        app.confirmVerification();
        QCOMPARE(changed.count(), 1);
        QCOMPARE(app.verificationState(), QStringLiteral("confirming"));
        QVERIFY(app.verificationActive());

        Q_EMIT rust->verificationSasConfirmed(QStringLiteral("flow-1"));
        QCOMPARE(app.verificationState(), QStringLiteral("waiting_for_peer"));

        Q_EMIT rust->verificationDone(QStringLiteral("flow-1"));
        QCOMPARE(app.verificationState(), QStringLiteral("done"));
#endif
    }

    void incomingRequestAdvancesThroughReadyToTheEmojiScreen()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("SAS verification exists on the Rust backend only.");
#else
        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);

        Q_EMIT rust->verificationRequestReceived(
            QStringLiteral("flow-in-1"), QStringLiteral("@self:example.org"),
            QStringLiteral("PHONEDEV"), true, false);
        QCOMPARE(app.verificationState(), QStringLiteral("requested"));
        QCOMPARE(app.verificationFlowId(), QStringLiteral("flow-in-1"));
        QCOMPARE(app.verificationOtherDevice(), QStringLiteral("PHONEDEV"));

        QSignalSpy changed(&app, &AppController::verificationStateChanged);
        app.acceptVerification();
        QCOMPARE(changed.count(), 0);
        QCOMPARE(app.verificationState(), QStringLiteral("requested"));

        Q_EMIT rust->verificationReady(QStringLiteral("flow-in-1"));
        QCOMPARE(changed.count(), 1);
        QCOMPARE(app.verificationState(), QStringLiteral("ready"));
        QVERIFY(app.verificationActive());
        QVERIFY(app.verificationEmojis().isEmpty());

        Q_EMIT rust->verificationSasReady(QStringLiteral("flow-in-1"),
                                          sampleEmojis(), QVariantList{});
        QCOMPARE(app.verificationState(), QStringLiteral("sas_ready"));
        QCOMPARE(app.verificationEmojis().size(), 1);
#endif
    }

    void readyOnlyAdvancesPreEmojiStatesAndIsFlowScoped()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("SAS verification exists on the Rust backend only.");
#else
        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);
        reachSasReady(app, rust, QStringLiteral("flow-in-2"));

        Q_EMIT rust->verificationReady(QStringLiteral("flow-in-2"));
        QCOMPARE(app.verificationState(), QStringLiteral("sas_ready"));

        app.confirmVerification();
        QCOMPARE(app.verificationState(), QStringLiteral("confirming"));
        Q_EMIT rust->verificationReady(QStringLiteral("flow-in-2"));
        QCOMPARE(app.verificationState(), QStringLiteral("confirming"));

        Q_EMIT rust->verificationReady(QStringLiteral("other-flow"));
        QCOMPARE(app.verificationState(), QStringLiteral("confirming"));
        QCOMPARE(app.verificationFlowId(), QStringLiteral("flow-in-2"));

        Q_EMIT rust->verificationDone(QStringLiteral("flow-in-2"));
        QCOMPARE(app.verificationState(), QStringLiteral("done"));
        Q_EMIT rust->verificationReady(QStringLiteral("flow-in-2"));
        QCOMPARE(app.verificationState(), QStringLiteral("done"));
#endif
    }

    void stallsExitReadyIntoAVisibleTerminalState()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("SAS verification exists on the Rust backend only.");
#else
        {
            AppController app(AppController::RustBackend);
            auto *rust = rustClient(app);
            QVERIFY(rust);
            Q_EMIT rust->verificationRequestReceived(
                QStringLiteral("flow-in-3"),
                QStringLiteral("@self:example.org"),
                QStringLiteral("PHONEDEV"), true, false);
            Q_EMIT rust->verificationReady(QStringLiteral("flow-in-3"));
            QCOMPARE(app.verificationState(), QStringLiteral("ready"));

            failVerification(rust, QStringLiteral("flow-in-3"),
                             QStringLiteral("timeout"), 0);
            QCOMPARE(app.verificationState(), QStringLiteral("failed"));
            QCOMPARE(app.property("verificationFailureCategory").toString(),
                     QStringLiteral("timeout"));
            QVERIFY(app.property("verificationTerminalText").toString()
                        .contains(QStringLiteral("timed out")));
        }
        {
            AppController app(AppController::RustBackend);
            auto *rust = rustClient(app);
            QVERIFY(rust);
            Q_EMIT rust->verificationRequestReceived(
                QStringLiteral("flow-in-4"),
                QStringLiteral("@self:example.org"),
                QStringLiteral("PHONEDEV"), true, false);
            Q_EMIT rust->verificationReady(QStringLiteral("flow-in-4"));
            cancelVerification(rust, QStringLiteral("flow-in-4"),
                               QStringLiteral("cancelled_local"), 0);
            QCOMPARE(app.verificationState(), QStringLiteral("cancelled"));
            QVERIFY(app.verificationState() != QStringLiteral("ready"));
        }
#endif
    }

    void confirmOutsideSasReadyIsNoOp()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("SAS verification exists on the Rust backend only.");
#else
        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);

        Q_EMIT rust->verificationRequestStarted(
            QStringLiteral("flow-2"), QStringLiteral("@self:example.org"),
            true);
        QSignalSpy changed(&app, &AppController::verificationStateChanged);
        app.confirmVerification();
        QCOMPARE(changed.count(), 0);
        QCOMPARE(app.verificationState(),
                 QStringLiteral("waiting_for_other_session"));

        Q_EMIT rust->verificationSasReady(QStringLiteral("flow-2"),
                                          sampleEmojis(), QVariantList{});
        app.confirmVerification();
        QCOMPARE(app.verificationState(), QStringLiteral("confirming"));
        changed.clear();
        app.confirmVerification();
        QCOMPARE(changed.count(), 0);
        QCOMPARE(app.verificationState(), QStringLiteral("confirming"));
        Q_EMIT rust->verificationSasConfirmed(QStringLiteral("flow-2"));
        changed.clear();
        app.confirmVerification();
        QCOMPARE(changed.count(), 0);
        QCOMPARE(app.verificationState(), QStringLiteral("waiting_for_peer"));

        Q_EMIT rust->verificationDone(QStringLiteral("flow-2"));
        changed.clear();
        app.confirmVerification();
        QCOMPARE(changed.count(), 0);
        QCOMPARE(app.verificationState(), QStringLiteral("done"));
#endif
    }

    void staleOrUnknownFlowEventsDoNotMutateState()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("SAS verification exists on the Rust backend only.");
#else
        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);
        reachSasReady(app, rust, QStringLiteral("flow-3"));

        Q_EMIT rust->verificationSasConfirmed(QStringLiteral("flow-3"));
        QCOMPARE(app.verificationState(), QStringLiteral("sas_ready"));

        app.confirmVerification();
        QCOMPARE(app.verificationState(), QStringLiteral("confirming"));

        Q_EMIT rust->verificationSasConfirmed(QStringLiteral("other-flow"));
        QCOMPARE(app.verificationState(), QStringLiteral("confirming"));
        Q_EMIT rust->verificationDone(QStringLiteral("other-flow"));
        QCOMPARE(app.verificationState(), QStringLiteral("confirming"));
        cancelVerification(rust, QStringLiteral("other-flow"),
                           QStringLiteral("cancelled_remote"));
        QCOMPARE(app.verificationState(), QStringLiteral("confirming"));
        QCOMPARE(app.verificationFlowId(), QStringLiteral("flow-3"));

        Q_EMIT rust->verificationDone(QStringLiteral("flow-3"));
        QCOMPARE(app.verificationState(), QStringLiteral("done"));
        Q_EMIT rust->verificationSasConfirmed(QStringLiteral("flow-3"));
        QCOMPARE(app.verificationState(), QStringLiteral("done"));
#endif
    }

    void cancelAndFailureTerminateTheIntermediateStates()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("SAS verification exists on the Rust backend only.");
#else
        {
            AppController app(AppController::RustBackend);
            auto *rust = rustClient(app);
            QVERIFY(rust);
            reachSasReady(app, rust, QStringLiteral("flow-4"));
            app.confirmVerification();
            QCOMPARE(app.verificationState(), QStringLiteral("confirming"));
            cancelVerification(rust, QStringLiteral("flow-4"),
                               QStringLiteral("cancelled_remote"));
            QCOMPARE(app.verificationState(), QStringLiteral("cancelled"));
        }
        {
            AppController app(AppController::RustBackend);
            auto *rust = rustClient(app);
            QVERIFY(rust);
            reachSasReady(app, rust, QStringLiteral("flow-5"));
            app.confirmVerification();
            Q_EMIT rust->verificationSasConfirmed(QStringLiteral("flow-5"));
            QCOMPARE(app.verificationState(),
                     QStringLiteral("waiting_for_peer"));
            failVerification(rust, QStringLiteral("flow-5"),
                             QStringLiteral("unknown"));
            QCOMPARE(app.verificationState(), QStringLiteral("failed"));
        }
        {
            AppController app(AppController::RustBackend);
            auto *rust = rustClient(app);
            QVERIFY(rust);
            reachSasReady(app, rust, QStringLiteral("flow-6"));
            app.confirmVerification();
            Q_EMIT rust->verificationSasConfirmed(QStringLiteral("flow-6"));
            app.cancelVerification();
            QCOMPARE(app.verificationState(), QStringLiteral("cancelled"));
            QCOMPARE(app.verificationCancelReason(),
                     QStringLiteral("cancelled_local"));
            QVERIFY(app.verificationTerminalText()
                        .contains(QStringLiteral("You cancelled")));
            app.cancelVerification();
            QVERIFY(!app.verificationActive());
            QCOMPARE(app.verificationState(), QString());
        }
#endif
    }

    void localCancelLeavesCancelledLocalTerminalUntilDismissed()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("SAS verification exists on the Rust backend only.");
#else
        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);
        QStringList cancelled;
        rust->m_cancelVerificationForTest = [&cancelled](const QString &flowId) {
            cancelled.append(flowId);
            return QString();
        };
        Q_EMIT rust->verificationRequestStarted(
            QStringLiteral("flow-local-cancel"),
            QStringLiteral("@self:example.org"), true);
        QCOMPARE(app.verificationState(),
                 QStringLiteral("waiting_for_other_session"));

        app.cancelVerification();
        QCOMPARE(cancelled, QStringList{QStringLiteral("flow-local-cancel")});
        QCOMPARE(app.verificationState(), QStringLiteral("cancelled"));
        QCOMPARE(app.verificationCancelReason(),
                 QStringLiteral("cancelled_local"));
        QVERIFY(app.verificationTerminalText()
                    .contains(QStringLiteral("You cancelled")));
        QVERIFY(app.verificationActive());

        cancelVerification(rust, QStringLiteral("flow-local-cancel"),
                           QStringLiteral("cancelled_local"));
        QCOMPARE(app.verificationState(), QStringLiteral("cancelled"));
        QCOMPARE(app.verificationCancelReason(),
                 QStringLiteral("cancelled_local"));

        app.cancelVerification();
        QVERIFY(!app.verificationActive());
        QCOMPARE(app.verificationState(), QString());
        QVERIFY(app.verificationTerminalText().isEmpty());
#endif
    }

    void preFlowFailureBelongsToTheActiveStartAttempt()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("SAS verification exists on the Rust backend only.");
#else
        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);
        QSignalSpy failures(rust, &RustSdkMatrixClient::verificationFailed);

        app.startOwnVerification();
        QCOMPARE(failures.count(), 1);
        const quint64 attempt = failures.first().at(2).toULongLong();
        QVERIFY(attempt != 0);
        QCOMPARE(failures.first().at(3).toInt(), 1);
        QCOMPARE(app.verificationState(), QStringLiteral("failed"));
        QCOMPARE(app.property("verificationFailureCategory").toString(),
                 QStringLiteral("own_identity_missing"));
        QVERIFY(app.property("verificationTerminalText").toString()
                    .contains(QStringLiteral("cross-signing")));

        app.cancelVerification();
        QCOMPARE(app.verificationState(), QString());

        failVerification(rust, QString(), QStringLiteral("network"), 1, attempt);
        QCOMPARE(app.verificationState(), QString());
        QCOMPARE(app.property("verificationFailureCategory").toString(),
                 QString());
        QVERIFY(app.property("verificationTerminalText").toString().isEmpty());

        {
            const QSignalBlocker blockSynchronousRefusal(rust);
            app.startOwnVerification();
        }
        const quint64 retry = attempt + 1;
        QVERIFY(retry != 0 && retry != attempt);
        QCOMPARE(app.verificationState(), QStringLiteral("starting"));

        QMetaObject::invokeMethod(rust, [rust, attempt] {
            failVerification(rust, QString(), QStringLiteral("network"), 1, attempt);
        }, Qt::QueuedConnection);
        QCoreApplication::sendPostedEvents(rust, QEvent::MetaCall);
        QCOMPARE(app.verificationState(), QStringLiteral("starting"));
        QVERIFY(app.property("verificationFailureCategory").toString().isEmpty());
        QVERIFY(app.property("verificationTerminalText").toString().isEmpty());

        failVerification(rust, QString(), QStringLiteral("network"), 1, retry);
        QCOMPARE(app.verificationState(), QStringLiteral("failed"));
        QCOMPARE(app.property("verificationFailureCategory").toString(),
                 QStringLiteral("network"));
        const QString text = app.property("verificationTerminalText").toString();
        QVERIFY(text.contains(QStringLiteral("connection")));
        QVERIFY(!text.contains(QStringLiteral("cross-signing")));

        app.cancelVerification();
        QCOMPARE(app.verificationState(), QString());
        QVERIFY(!app.verificationActive());
#endif
    }

    void aPendingStartCannotBeReplacedByAnotherStart()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("SAS verification exists on the Rust backend only.");
#else
        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);
        QSignalSpy failures(rust, &RustSdkMatrixClient::verificationFailed);
        app.startOwnVerification();
        QCOMPARE(failures.count(), 1);
        const quint64 attempt = failures.first().at(2).toULongLong() + 1;
        app.cancelVerification();
        failures.clear();

        {
            const QSignalBlocker blockSynchronousRefusal(rust);
            app.startOwnVerification();
        }
        QCOMPARE(app.verificationState(), QStringLiteral("starting"));
        QVERIFY(app.verificationFlowId().isEmpty());

        QSignalSpy errors(&app, &AppController::errorReported);
        QSignalSpy changed(&app, &AppController::verificationStateChanged);
        app.startOwnVerification();
        QCOMPARE(errors.count(), 1);
        QCOMPARE(changed.count(), 0);
        QCOMPARE(failures.count(), 0);
        QCOMPARE(app.verificationState(), QStringLiteral("starting"));
        QVERIFY(app.verificationActive());

        failVerification(rust, QString(), QStringLiteral("network"), -1, attempt);
        QCOMPARE(app.verificationState(), QStringLiteral("starting"));
        QVERIFY(app.verificationTerminalText().isEmpty());
        rust->handleRustEventForTest(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("verification_failed")},
            {QStringLiteral("category"), QStringLiteral("network")},
            {QStringLiteral("attempt"), QJsonValue(double(attempt) + 0.5)},
            {QStringLiteral("we_started"), true},
        });
        QCOMPARE(app.verificationState(), QStringLiteral("starting"));
        QVERIFY(app.verificationTerminalText().isEmpty());

        rust->handleRustEventForTest(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("verification_request_started")},
            {QStringLiteral("attempt"), QJsonValue(qint64(attempt))},
            {QStringLiteral("flow_id"), QStringLiteral("flow-pending")},
            {QStringLiteral("other_user_id"), QStringLiteral("@self:example.org")},
            {QStringLiteral("is_self_verification"), true},
        });
        QCOMPARE(app.verificationState(), QStringLiteral("waiting_for_other_session"));
        QCOMPARE(app.verificationFlowId(), QStringLiteral("flow-pending"));
        failVerification(rust, QStringLiteral("flow-pending"), QStringLiteral("network"));
        QCOMPARE(app.verificationState(), QStringLiteral("failed"));
        QVERIFY(app.verificationTerminalText().contains(QStringLiteral("connection")));
#endif
    }

    void aStartDismissedDuringStateNotificationIsNeverDispatched()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("SAS verification exists on the Rust backend only.");
#else
        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);
        QSignalSpy failures(rust, &RustSdkMatrixClient::verificationFailed);
        const auto dismiss = connect(&app, &AppController::verificationStateChanged,
                                     &app, [&app] {
            if (app.verificationState() == QLatin1String("starting"))
                app.cancelVerification();
        });
        app.startOwnVerification();
        QCOMPARE(failures.count(), 0);
        QVERIFY(app.verificationState().isEmpty());
        QVERIFY(!app.verificationActive());
        QVERIFY(app.verificationTerminalText().isEmpty());

        QObject::disconnect(dismiss);
        app.startOwnVerification();
        QCOMPARE(failures.count(), 1);
        QVERIFY(failures.first().at(2).toULongLong() != 0);
        QCOMPARE(app.verificationState(), QStringLiteral("failed"));
#endif
    }

    void aStaleStartCompletionCannotRestoreItsTerminalOwner()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("SAS verification exists on the Rust backend only.");
#else
        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);
        QSignalSpy failures(rust, &RustSdkMatrixClient::verificationFailed);
        app.startOwnVerification();
        QCOMPARE(failures.count(), 1);
        quint64 nextAttempt = failures.first().at(2).toULongLong();
        app.cancelVerification();
        const auto startPending = [&] {
            const QSignalBlocker blockSynchronousRefusal(rust);
            app.startOwnVerification();
            return ++nextAttempt;
        };
        const auto deliverStarted = [rust](quint64 attempt, const QString &flowId) {
            const QJsonObject event{
                {QStringLiteral("type"), QStringLiteral("verification_request_started")},
                {QStringLiteral("attempt"), QJsonValue(qint64(attempt))},
                {QStringLiteral("flow_id"), flowId},
                {QStringLiteral("other_user_id"), QStringLiteral("@self:example.org")},
                {QStringLiteral("is_self_verification"), true},
            };
            QMetaObject::invokeMethod(rust, [rust, event] {
                rust->handleRustEventForTest(event);
            }, Qt::QueuedConnection);
            QCoreApplication::sendPostedEvents(rust, QEvent::MetaCall);
        };
        const QString oldFlow = QStringLiteral("flow-dismissed");
        const quint64 first = startPending();
        QVERIFY(first != 0);
        app.cancelVerification();
        deliverStarted(first, oldFlow);
        failVerification(rust, oldFlow, QStringLiteral("network"));
        QVERIFY(app.verificationState().isEmpty());
        QVERIFY(app.property("verificationTerminalText").toString().isEmpty());

        const quint64 retry = startPending();
        QVERIFY(retry != first);
        deliverStarted(first, oldFlow);
        QCOMPARE(app.verificationState(), QStringLiteral("starting"));
        QVERIFY(app.verificationFlowId().isEmpty());

        rust->handleRustEventForTest(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("verification_request_received")},
            {QStringLiteral("flow_id"), QStringLiteral("flow-replacement")},
            {QStringLiteral("we_started"), false},
        });
        deliverStarted(retry, QStringLiteral("flow-superseded"));
        QCOMPARE(app.verificationState(), QStringLiteral("requested"));
        QCOMPARE(app.verificationFlowId(), QStringLiteral("flow-replacement"));

        app.cancelVerification();
        const quint64 current = startPending();
        deliverStarted(current, QStringLiteral("flow-current"));
        QCOMPARE(app.verificationState(), QStringLiteral("waiting_for_other_session"));
        failVerification(rust, QStringLiteral("flow-current"), QStringLiteral("network"));
        QCOMPARE(app.verificationState(), QStringLiteral("failed"));
        QVERIFY(app.property("verificationTerminalText").toString()
                    .contains(QStringLiteral("connection")));
#endif
    }

    void ownStartFailureStaysVisibleAfterAnOtherUserFlow()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("SAS verification exists on the Rust backend only.");
#else
        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);
        reachOutgoingOther(app, rust, QStringLiteral("flow-prior-other"),
                           QStringLiteral("@bob:example.org"));
        app.cancelVerification();
        QCOMPARE(app.verificationState(), QStringLiteral("cancelled"));
        QCOMPARE(app.verificationCancelReason(),
                 QStringLiteral("cancelled_local"));

        app.startOwnVerification();
        QCOMPARE(app.verificationState(), QStringLiteral("failed"));
        QCOMPARE(app.property("verificationFailureCategory").toString(),
                 QStringLiteral("own_identity_missing"));
#endif
    }

    void mismatchNeedsAFlowAndNeverPromotesStateItself()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("SAS verification exists on the Rust backend only.");
#else
        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);

        QSignalSpy changed(&app, &AppController::verificationStateChanged);
        app.mismatchVerification();
        QCOMPARE(changed.count(), 0);
        QCOMPARE(app.verificationState(), QString());

        reachSasReady(app, rust, QStringLiteral("flow-mismatch"));
        changed.clear();
        app.mismatchVerification();
        QCOMPARE(changed.count(), 0);
        QCOMPARE(app.verificationState(), QStringLiteral("sas_ready"));

        cancelVerification(rust, QStringLiteral("flow-mismatch"),
                           QStringLiteral("mismatch"));
        QCOMPARE(app.verificationState(), QStringLiteral("cancelled"));
#endif
    }

    void startingASecondFlowIsRefusedAndLeavesTheLiveOneIntact()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("SAS verification exists on the Rust backend only.");
#else
        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);
        reachSasReady(app, rust, QStringLiteral("flow-live"));

        QSignalSpy errors(&app, &AppController::errorReported);
        QSignalSpy changed(&app, &AppController::verificationStateChanged);
        app.startOwnVerification();

        QCOMPARE(errors.count(), 1);
        QCOMPARE(changed.count(), 0);
        QCOMPARE(app.verificationState(), QStringLiteral("sas_ready"));
        QCOMPARE(app.verificationFlowId(), QStringLiteral("flow-live"));
        QCOMPARE(app.verificationEmojis().size(), 1);
#endif
    }

    void aTerminalFlowNeverBlocksTheNextAttempt()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("SAS verification exists on the Rust backend only.");
#else
        const QList<QString> terminal{QStringLiteral("done"),
                                      QStringLiteral("cancelled"),
                                      QStringLiteral("failed")};
        for (const QString &kind : terminal) {
            AppController app(AppController::RustBackend);
            auto *rust = rustClient(app);
            QVERIFY(rust);
            reachSasReady(app, rust, QStringLiteral("flow-term"));
            if (kind == QLatin1String("done"))
                Q_EMIT rust->verificationDone(QStringLiteral("flow-term"));
            else if (kind == QLatin1String("cancelled"))
                cancelVerification(rust, QStringLiteral("flow-term"),
                                   QStringLiteral("cancelled_remote"));
            else
                failVerification(rust, QStringLiteral("flow-term"),
                                 QStringLiteral("unknown"));

            QSignalSpy errors(&app, &AppController::errorReported);
            app.startOwnVerification();

            QCOMPARE(errors.count(), 0);
            QVERIFY2(app.verificationState().startsWith(
                         QStringLiteral("failed")),
                     qPrintable(QStringLiteral("state=%1 after %2")
                                    .arg(app.verificationState(), kind)));
            QVERIFY(app.verificationFlowId().isEmpty());
            QVERIFY(app.verificationEmojis().isEmpty());
        }
#endif
    }

    void aSecondIncomingRequestReplacesTheFlowWithoutMixingState()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("SAS verification exists on the Rust backend only.");
#else
        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);
        reachSasReady(app, rust, QStringLiteral("flow-first"));
        QCOMPARE(app.verificationEmojis().size(), 1);

        Q_EMIT rust->verificationRequestReceived(
            QStringLiteral("flow-second"), QStringLiteral("@self:example.org"),
            QStringLiteral("OTHERDEV"), true, false);
        QCOMPARE(app.verificationState(), QStringLiteral("requested"));
        QCOMPARE(app.verificationFlowId(), QStringLiteral("flow-second"));
        QCOMPARE(app.verificationOtherDevice(), QStringLiteral("OTHERDEV"));
        QVERIFY(app.verificationEmojis().isEmpty());

        Q_EMIT rust->verificationSasReady(QStringLiteral("flow-first"),
                                          sampleEmojis(), QVariantList{});
        QCOMPARE(app.verificationState(), QStringLiteral("requested"));
        Q_EMIT rust->verificationDone(QStringLiteral("flow-first"));
        QCOMPARE(app.verificationState(), QStringLiteral("requested"));
        QCOMPARE(app.verificationFlowId(), QStringLiteral("flow-second"));
#endif
    }

    void everyCancellationReasonTerminatesTheFlow()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("SAS verification exists on the Rust backend only.");
#else
        const QList<QString> reasons{
            QStringLiteral("cancelled"),
            QStringLiteral("timed_out_waiting_for_peer"),
            QStringLiteral("User"),
            QStringLiteral("MismatchedSas"),
        };
        for (const QString &reason : reasons) {
            AppController app(AppController::RustBackend);
            auto *rust = rustClient(app);
            QVERIFY(rust);
            Q_EMIT rust->verificationRequestStarted(
                QStringLiteral("flow-cancel"),
                QStringLiteral("@self:example.org"), true);
            QCOMPARE(app.verificationState(),
                     QStringLiteral("waiting_for_other_session"));

            cancelVerification(rust, QStringLiteral("flow-cancel"), reason);
            QVERIFY2(app.verificationState() == QLatin1String("cancelled"),
                     qPrintable(QStringLiteral("state=%1 for reason=%2")
                                    .arg(app.verificationState(), reason)));
        }
#endif
    }

    void outOfOrderReportsNeverStrandOrRewindTheFlow()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("SAS verification exists on the Rust backend only.");
#else
        {
            AppController app(AppController::RustBackend);
            auto *rust = rustClient(app);
            QVERIFY(rust);
            Q_EMIT rust->verificationRequestStarted(
                QStringLiteral("flow-ooo1"),
                QStringLiteral("@self:example.org"), true);
            Q_EMIT rust->verificationSasReady(QStringLiteral("flow-ooo1"),
                                              sampleEmojis(), QVariantList{});
            QCOMPARE(app.verificationState(), QStringLiteral("sas_ready"));
            Q_EMIT rust->verificationReady(QStringLiteral("flow-ooo1"));
            QCOMPARE(app.verificationState(), QStringLiteral("sas_ready"));
        }
        {
            AppController app(AppController::RustBackend);
            auto *rust = rustClient(app);
            QVERIFY(rust);
            Q_EMIT rust->verificationRequestStarted(
                QStringLiteral("flow-ooo2"),
                QStringLiteral("@self:example.org"), true);
            Q_EMIT rust->verificationDone(QStringLiteral("flow-ooo2"));
            QCOMPARE(app.verificationState(), QStringLiteral("done"));
            QVERIFY(app.verificationEmojis().isEmpty());
        }
        {
            AppController app(AppController::RustBackend);
            auto *rust = rustClient(app);
            QVERIFY(rust);
            reachSasReady(app, rust, QStringLiteral("flow-ooo3"));
            Q_EMIT rust->verificationDone(QStringLiteral("flow-ooo3"));
            QCOMPARE(app.verificationState(), QStringLiteral("done"));
            Q_EMIT rust->verificationDone(QStringLiteral("flow-ooo3"));
            QCOMPARE(app.verificationState(), QStringLiteral("done"));
            cancelVerification(rust, QStringLiteral("flow-ooo3"),
                               QStringLiteral("cancelled_remote"));
            QCOMPARE(app.verificationState(), QStringLiteral("done"));
            failVerification(rust, QStringLiteral("flow-ooo3"),
                             QStringLiteral("network"));
            QCOMPARE(app.verificationState(), QStringLiteral("done"));
        }
#endif
    }

    void qrIsShownThenScannedThenConfirmedThroughToDone()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("Verification exists on the Rust backend only.");
#else
        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);
        reachQrReady(app, rust, QStringLiteral("flow-qr-1"));

        QCOMPARE(app.verificationState(), QStringLiteral("ready"));
        QVERIFY(!app.verificationQrScanned());
        QVERIFY(!app.verificationQrConfirming());
        const QString url = app.verificationQrImage();
        QVERIFY(url.startsWith(QStringLiteral("image://lightning-qr/")));
        QVERIFY(!url.contains(QStringLiteral("flow-qr-1")));

        QSignalSpy changed(&app, &AppController::verificationStateChanged);
        app.confirmQrVerification();
        QCOMPARE(changed.count(), 0);
        QVERIFY(!app.verificationQrConfirming());

        Q_EMIT rust->verificationQrScanned(QStringLiteral("flow-qr-1"));
        QVERIFY(app.verificationQrScanned());
        QVERIFY(!app.verificationQrConfirming());

        changed.clear();
        app.confirmQrVerification();
        QCOMPARE(changed.count(), 1);
        QVERIFY(app.verificationQrConfirming());
        QVERIFY(app.verificationState() != QLatin1String("done"));

        changed.clear();
        app.confirmQrVerification();
        QCOMPARE(changed.count(), 0);

        Q_EMIT rust->verificationQrConfirmed(QStringLiteral("flow-qr-1"));
        QVERIFY(app.verificationQrConfirming());
        QVERIFY(app.verificationState() != QLatin1String("done"));

        Q_EMIT rust->verificationDone(QStringLiteral("flow-qr-1"));
        QCOMPARE(app.verificationState(), QStringLiteral("done"));
        QVERIFY(!app.verificationQrAvailable());
        QVERIFY(app.verificationQrImage().isEmpty());
#endif
    }

    void aDismissedQrFallsBackToTheSasFlowCleanly()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("Verification exists on the Rust backend only.");
#else
        for (const QString &reason : {QStringLiteral("peer_started_sas"),
                                      QStringLiteral("not_scanned")}) {
            AppController app(AppController::RustBackend);
            auto *rust = rustClient(app);
            QVERIFY(rust);
            reachQrReady(app, rust, QStringLiteral("flow-qr-fb"));

            Q_EMIT rust->verificationQrDismissed(
                QStringLiteral("flow-qr-fb"), reason);
            QVERIFY2(!app.verificationQrAvailable(), qPrintable(reason));
            QVERIFY(app.verificationQrImage().isEmpty());
            QCOMPARE(app.verificationState(), QStringLiteral("ready"));
            QCOMPARE(app.verificationFlowId(), QStringLiteral("flow-qr-fb"));

            Q_EMIT rust->verificationSasReady(QStringLiteral("flow-qr-fb"),
                                              sampleEmojis(), QVariantList{});
            QCOMPARE(app.verificationState(), QStringLiteral("sas_ready"));
            app.confirmVerification();
            QCOMPARE(app.verificationState(), QStringLiteral("confirming"));
            Q_EMIT rust->verificationDone(QStringLiteral("flow-qr-fb"));
            QCOMPARE(app.verificationState(), QStringLiteral("done"));
        }
#endif
    }

    void everyTerminalStateRetiresTheQrCode()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("Verification exists on the Rust backend only.");
#else
        const QList<QString> kinds{QStringLiteral("done"),
                                   QStringLiteral("cancelled"),
                                   QStringLiteral("failed"),
                                   QStringLiteral("local-cancel")};
        for (const QString &kind : kinds) {
            AppController app(AppController::RustBackend);
            auto *rust = rustClient(app);
            QVERIFY(rust);
            reachQrReady(app, rust, QStringLiteral("flow-qr-term"));
            Q_EMIT rust->verificationQrScanned(QStringLiteral("flow-qr-term"));
            QVERIFY(app.verificationQrScanned());

            if (kind == QLatin1String("done"))
                Q_EMIT rust->verificationDone(QStringLiteral("flow-qr-term"));
            else if (kind == QLatin1String("cancelled"))
                cancelVerification(rust, QStringLiteral("flow-qr-term"),
                                   QStringLiteral("cancelled_remote"));
            else if (kind == QLatin1String("failed"))
                failVerification(rust, QStringLiteral("flow-qr-term"),
                                 QStringLiteral("network"));
            else
                app.cancelVerification();

            QVERIFY2(!app.verificationQrAvailable(), qPrintable(kind));
            QVERIFY2(!app.verificationQrScanned(), qPrintable(kind));
            QVERIFY2(!app.verificationQrConfirming(), qPrintable(kind));
            QVERIFY2(app.verificationQrImage().isEmpty(), qPrintable(kind));
        }
#endif
    }

    void qrEventsAreFlowScopedAndCannotResurrectAFinishedFlow()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("Verification exists on the Rust backend only.");
#else
        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);
        reachQrReady(app, rust, QStringLiteral("flow-qr-scope"));
        const QString mine = app.verificationQrImage();

        Q_EMIT rust->verificationQrReady(QStringLiteral("other-flow"),
                                         kModules, sampleGrid());
        QCOMPARE(app.verificationQrImage(), mine);
        Q_EMIT rust->verificationQrScanned(QStringLiteral("other-flow"));
        QVERIFY(!app.verificationQrScanned());
        Q_EMIT rust->verificationQrConfirmed(QStringLiteral("other-flow"));
        QVERIFY(!app.verificationQrConfirming());
        Q_EMIT rust->verificationQrDismissed(QStringLiteral("other-flow"),
                                             QStringLiteral("not_scanned"));
        QCOMPARE(app.verificationQrImage(), mine);

        Q_EMIT rust->verificationDone(QStringLiteral("flow-qr-scope"));
        QCOMPARE(app.verificationState(), QStringLiteral("done"));
        Q_EMIT rust->verificationQrReady(QStringLiteral("flow-qr-scope"),
                                         kModules, sampleGrid());
        QVERIFY(!app.verificationQrAvailable());
        Q_EMIT rust->verificationQrScanned(QStringLiteral("flow-qr-scope"));
        QVERIFY(!app.verificationQrScanned());
#endif
    }

    void aMalformedGridIsRefusedAndLeavesNoCodeOnScreen()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("Verification exists on the Rust backend only.");
#else
        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);
        Q_EMIT rust->verificationRequestStarted(
            QStringLiteral("flow-qr-bad"), QStringLiteral("@self:example.org"),
            true);
        Q_EMIT rust->verificationReady(QStringLiteral("flow-qr-bad"));

        Q_EMIT rust->verificationQrReady(QStringLiteral("flow-qr-bad"),
                                         kModules, QByteArray(4, '\0'));
        QVERIFY(!app.verificationQrAvailable());
        Q_EMIT rust->verificationQrReady(QStringLiteral("flow-qr-bad"), 0,
                                         QByteArray());
        QVERIFY(!app.verificationQrAvailable());
        QCOMPARE(app.verificationState(), QStringLiteral("ready"));
        Q_EMIT rust->verificationSasReady(QStringLiteral("flow-qr-bad"),
                                          sampleEmojis(), QVariantList{});
        QCOMPARE(app.verificationState(), QStringLiteral("sas_ready"));
#endif
    }

    void anewFlowNeverInheritsThePreviousCode()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("Verification exists on the Rust backend only.");
#else
        {
            AppController app(AppController::RustBackend);
            auto *rust = rustClient(app);
            QVERIFY(rust);
            reachQrReady(app, rust, QStringLiteral("flow-qr-old"));
            Q_EMIT rust->verificationRequestReceived(
                QStringLiteral("flow-qr-new"),
                QStringLiteral("@self:example.org"),
                QStringLiteral("OTHERDEV"), true, false);
            QCOMPARE(app.verificationState(), QStringLiteral("requested"));
            QVERIFY(!app.verificationQrAvailable());
        }
        {
            AppController app(AppController::RustBackend);
            auto *rust = rustClient(app);
            QVERIFY(rust);
            reachQrReady(app, rust, QStringLiteral("flow-qr-old2"));
            Q_EMIT rust->verificationRequestStarted(
                QStringLiteral("flow-qr-new2"),
                QStringLiteral("@self:example.org"), true);
            QVERIFY(!app.verificationQrAvailable());
        }
#endif
    }

    void logoutClearsTheDisplayedQrCode()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("Verification exists on the Rust backend only.");
#else
        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);
        reachQrReady(app, rust, QStringLiteral("flow-qr-out"));
        Q_EMIT rust->verificationQrScanned(QStringLiteral("flow-qr-out"));
        QVERIFY(app.verificationQrScanned());

        Q_EMIT rust->loggedOut();
        QVERIFY(!app.verificationQrAvailable());
        QVERIFY(!app.verificationQrScanned());
        QVERIFY(app.verificationQrImage().isEmpty());

        Q_EMIT rust->verificationQrReady(QStringLiteral("flow-qr-out"),
                                         kModules, sampleGrid());
        QVERIFY(!app.verificationQrAvailable());
#endif
    }

    void logoutClearsTheVerificationStateCache()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("SAS verification exists on the Rust backend only.");
#else
        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);
        reachSasReady(app, rust, QStringLiteral("flow-7"));
        app.confirmVerification();
        Q_EMIT rust->verificationSasConfirmed(QStringLiteral("flow-7"));
        QCOMPARE(app.verificationState(), QStringLiteral("waiting_for_peer"));

        Q_EMIT rust->loggedOut();
        QVERIFY(!app.verificationActive());
        QCOMPARE(app.verificationState(), QString());
        QCOMPARE(app.verificationFlowId(), QString());
        QVERIFY(app.verificationEmojis().isEmpty());

        Q_EMIT rust->verificationSasConfirmed(QStringLiteral("flow-7"));
        Q_EMIT rust->verificationDone(QStringLiteral("flow-7"));
        QCOMPARE(app.verificationState(), QString());
#endif
    }

    // B079: the SDK's cancel message is classified so a SAS mismatch reads
    // as a security warning rather than "cancelled". The real messages are
    // the Debug form of matrix-sdk-crypto's CancelInfo::reason().
    void theCancelReasonIsClassifiedFromTheSdksOwnWords()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("SAS verification exists on the Rust backend only.");
#else
        const QList<QPair<QString, QString>> cases{
            {QStringLiteral("mismatch"), QStringLiteral("mismatch")},
            {QStringLiteral("timeout"), QStringLiteral("timeout")},
            {QStringLiteral("cancelled_remote"),
             QStringLiteral("cancelled_remote")},
            {QStringLiteral("cancelled_local"),
             QStringLiteral("cancelled_local")},
            {QStringLiteral("unsupported"), QStringLiteral("unsupported")},
            {QStringLiteral("network"), QStringLiteral("network")},
            {QStringLiteral("\"The SAS did not match.\""),
             QStringLiteral("unknown")},
            {QString(), QStringLiteral("unknown")},
        };
        for (const auto &[input, expected] : cases) {
            AppController app(AppController::RustBackend);
            auto *rust = rustClient(app);
            QVERIFY(rust);
            Q_EMIT rust->verificationRequestStarted(
                QStringLiteral("flow-b079"),
                QStringLiteral("@self:example.org"), true);
            cancelVerification(rust, QStringLiteral("flow-b079"), input);
            QCOMPARE(app.verificationState(), QStringLiteral("cancelled"));
            QVERIFY2(app.verificationCancelReason() == expected,
                     qPrintable(QStringLiteral("input=%1 reason=%2")
                                    .arg(input, app.verificationCancelReason())));
            const QString text =
                app.property("verificationTerminalText").toString();
            QVERIFY2(!text.isEmpty(), qPrintable(input));
            QVERIFY2(!text.contains(QStringLiteral("SAS did not match")),
                     qPrintable(text));
        }
#endif
    }

    void theSessionTrustLabelFollowsTheSdksVerificationState()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("Session trust exists on the Rust backend only.");
#else
        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);
        const QString dev = QStringLiteral("DEV");
        const auto snapshot = [&](bool identity, bool crossSigned) {
            Q_EMIT rust->ownDeviceStatusUpdated(dev, identity, false, crossSigned,
                                                identity, identity, identity);
        };
        const auto sdk = [&](const char *state) {
            Q_EMIT rust->cryptoBootstrapEvent(QStringLiteral("verification_state"),
                                              QString::fromLatin1(state), 0, 0);
        };

        snapshot(false, false);
        QCOMPARE(app.sessionTrustState(), QStringLiteral("Cross-signing unavailable"));

        sdk("unknown");
        snapshot(false, false);
        QCOMPARE(app.sessionTrustState(), QStringLiteral("Not verified"));
        snapshot(true, false);
        QCOMPARE(app.sessionTrustState(), QStringLiteral("Not verified"));
        snapshot(true, true);
        QCOMPARE(app.sessionTrustState(), QStringLiteral("Unknown"));

        sdk("verified");
        snapshot(true, false);
        QCOMPARE(app.sessionTrustState(), QStringLiteral("Not verified"));
        snapshot(true, true);
        QCOMPARE(app.sessionTrustState(), QStringLiteral("Verified"));

        sdk("unverified");
        snapshot(true, true);
        QCOMPARE(app.sessionTrustState(), QStringLiteral("Not verified"));
        snapshot(false, false);
        QCOMPARE(app.sessionTrustState(), QStringLiteral("Cross-signing unavailable"));

        Q_EMIT rust->loggedOut();
        snapshot(true, true);
        QCOMPARE(app.sessionTrustState(), QStringLiteral("Verified"));
#endif
    }

    void aFreshAccountWithoutCrossSigningIsNotVerifiedNotUnknown()
    {
        QCOMPARE(AppController::sessionTrustStateFor(
                     QStringLiteral("unknown"), false, false),
                 QStringLiteral("Not verified"));
        QCOMPARE(AppController::sessionTrustStateFor(
                     QStringLiteral("unknown"), true, false),
                 QStringLiteral("Not verified"));
        QCOMPARE(AppController::sessionTrustStateFor(
                     QStringLiteral("unknown"), true, true),
                 QStringLiteral("Unknown"));
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("Session trust exists on the Rust backend only.");
#else
        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);
        Q_EMIT rust->cryptoBootstrapEvent(QStringLiteral("verification_state"),
                                          QStringLiteral("unknown"), 0, 0);
        Q_EMIT rust->ownDeviceStatusUpdated(
            QStringLiteral("DEV"), false, false, false, false, false, false);
        QCOMPARE(app.sessionTrustState(), QStringLiteral("Not verified"));
#endif
    }

    void aMismatchAndTheVerifiedSideReachTheCard()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("SAS verification exists on the Rust backend only.");
#else
        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);

        reachSasReady(app, rust, QStringLiteral("flow-b079"));
        cancelVerification(rust, QStringLiteral("flow-b079"),
                           QStringLiteral("mismatch"));
        QCOMPARE(app.verificationState(), QStringLiteral("cancelled"));
        QCOMPARE(app.verificationCancelReason(), QStringLiteral("mismatch"));

        app.cancelVerification();
        reachOutgoingOther(app, rust, QStringLiteral("flow-b079-2"),
                           QStringLiteral("@bob:example.org"));
        QCOMPARE(app.verificationRole(), QStringLiteral("other_user"));
        cancelVerification(rust, QStringLiteral("flow-b079-2"),
                           QStringLiteral("cancelled_remote"));
        QCOMPARE(app.verificationCancelReason(),
                 QStringLiteral("cancelled_remote"));

        app.cancelVerification();
        Q_EMIT rust->verificationRequestReceived(
            QStringLiteral("flow-b079-3"), QStringLiteral("@self:example.org"),
            QStringLiteral("DEVICE"), true, false);
        QCOMPARE(app.verificationRole(), QString());
#endif
    }

    void assignedFlowTerminalMustMatchProducerDirection()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("SAS verification exists on the Rust backend only.");
#else
        {
            AppController app(AppController::RustBackend);
            auto *rust = rustClient(app);
            QVERIFY(rust);
            reachSasReady(app, rust, QStringLiteral("flow-dir-out"));

            failVerification(rust, QStringLiteral("flow-dir-out"),
                             QStringLiteral("network"), 0);
            QCOMPARE(app.verificationState(), QStringLiteral("sas_ready"));
            cancelVerification(rust, QStringLiteral("flow-dir-out"),
                               QStringLiteral("mismatch"), 0);
            QCOMPARE(app.verificationState(), QStringLiteral("sas_ready"));

            failVerification(rust, QStringLiteral("flow-dir-out"),
                             QStringLiteral("network"), 1);
            QCOMPARE(app.verificationState(), QStringLiteral("failed"));
        }
        {
            AppController app(AppController::RustBackend);
            auto *rust = rustClient(app);
            QVERIFY(rust);
            Q_EMIT rust->verificationRequestReceived(
                QStringLiteral("flow-dir-in"), QStringLiteral("@b:example.org"),
                QStringLiteral("DEV"), true, false);

            failVerification(rust, QStringLiteral("flow-dir-in"),
                             QStringLiteral("timeout"), 1);
            QCOMPARE(app.verificationState(), QStringLiteral("requested"));

            cancelVerification(rust, QStringLiteral("flow-dir-in"),
                               QStringLiteral("cancelled_remote"), 0);
            QCOMPARE(app.verificationState(), QStringLiteral("cancelled"));
            QCOMPARE(app.verificationCancelReason(),
                     QStringLiteral("cancelled_remote"));
        }
#endif
    }

    void asynchronousTerminalsRequireAnExplicitProducerDirection()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("SAS verification exists on the Rust backend only.");
#else
        for (const bool weStarted : {true, false}) {
            for (const bool cancelled : {false, true}) {
                AppController app(AppController::RustBackend);
                auto *rust = rustClient(app);
                QVERIFY(rust);
                const QString flow = QStringLiteral("flow-direction");
                if (weStarted) {
                    reachSasReady(app, rust, flow);
                } else {
                    Q_EMIT rust->verificationRequestReceived(
                        flow, QStringLiteral("@self:example.org"),
                        QStringLiteral("DEV"), true, false);
                }
                const QString state = app.verificationState();
                QSignalSpy failures(rust, &RustSdkMatrixClient::verificationFailed);
                QSignalSpy cancellations(rust, &RustSdkMatrixClient::verificationCancelled);
                QJsonObject event{
                    {QStringLiteral("type"), cancelled
                         ? QStringLiteral("verification_cancelled")
                         : QStringLiteral("verification_failed")},
                    {QStringLiteral("flow_id"), flow},
                    {QStringLiteral("category"), QStringLiteral("network")},
                    {QStringLiteral("attempt"), 0},
                };
                rust->handleRustEventForTest(event);
                QCOMPARE(app.verificationState(), state);
                QVERIFY(app.verificationTerminalText().isEmpty());

                event.insert(QStringLiteral("we_started"), QStringLiteral("false"));
                rust->handleRustEventForTest(event);
                QCOMPARE(app.verificationState(), state);
                QVERIFY(app.verificationTerminalText().isEmpty());
                QCOMPARE(failures.count(), 0);
                QCOMPARE(cancellations.count(), 0);

                event.insert(QStringLiteral("we_started"), weStarted);
                rust->handleRustEventForTest(event);
                QCOMPARE(app.verificationState(), cancelled
                             ? QStringLiteral("cancelled") : QStringLiteral("failed"));
                QCOMPARE(failures.count(), cancelled ? 0 : 1);
                QCOMPARE(cancellations.count(), cancelled ? 1 : 0);
                QVERIFY(app.verificationTerminalText().contains(QStringLiteral("connection")));
            }
        }
#endif
    }

    void perCategoryFailureCopyIsActionableAndNeverEchoesSdkText()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("SAS verification exists on the Rust backend only.");
#else
        struct Case {
            QString category;
            QString marker;
        };
        const QList<Case> cases{
            {QStringLiteral("own_identity_missing"),
             QStringLiteral("cross-signing")},
            {QStringLiteral("user_identity_missing"),
             QStringLiteral("Ask them to set up cross-signing")},
            {QStringLiteral("network"), QStringLiteral("connection")},
            {QStringLiteral("cancelled_remote"),
             QStringLiteral("other session")},
            {QStringLiteral("cancelled_local"),
             QStringLiteral("You cancelled")},
            {QStringLiteral("unsupported"), QStringLiteral("not supported")},
            {QStringLiteral("mismatch"), QStringLiteral("security check")},
            {QStringLiteral("timeout"), QStringLiteral("timed out")},
            {QStringLiteral("unknown"), QStringLiteral("Verification failed")},
        };
        for (const Case &c : cases) {
            AppController app(AppController::RustBackend);
            auto *rust = rustClient(app);
            QVERIFY(rust);
            reachSasReady(app, rust, QStringLiteral("flow-cat"));

            failVerification(rust, QStringLiteral("flow-cat"), c.category);
            QCOMPARE(app.verificationState(), QStringLiteral("failed"));
            QCOMPARE(app.property("verificationFailureCategory").toString(),
                     c.category);
            const QString text =
                app.property("verificationTerminalText").toString();
            QVERIFY2(!text.isEmpty(), qPrintable(c.category));
            QVERIFY2(text.contains(c.marker, Qt::CaseInsensitive),
                     qPrintable(QStringLiteral("%1 -> %2")
                                    .arg(c.category, text)));
        }

        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);
        reachSasReady(app, rust, QStringLiteral("flow-cat-hostile"));
        const QString hostile =
            QStringLiteral("<b>SDK_SECRET</b> token=abc https://evil.example/");
        failVerification(rust, QStringLiteral("flow-cat-hostile"), hostile);
        QCOMPARE(app.verificationState(), QStringLiteral("failed"));
        QCOMPARE(app.property("verificationFailureCategory").toString(),
                 QStringLiteral("unknown"));
        const QString text =
            app.property("verificationTerminalText").toString();
        QVERIFY(!text.isEmpty());
        QVERIFY(!text.contains(QStringLiteral("SDK_SECRET")));
        QVERIFY(!text.contains(QStringLiteral("<b>")));
        QVERIFY(!text.contains(QStringLiteral("token=abc")));
#endif
    }

    void outgoingStartNeedsAnExplicitTargetAndKeepsIncomingOtherUser()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("Verification exists on the Rust backend only.");
#else
        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);

        // A start event for another account that no action asked for must not
        // become a live flow.
        Q_EMIT rust->verificationRequestStarted(
            QStringLiteral("flow-unsolicited"),
            QStringLiteral("@bob:example.org"), false);
        QCOMPARE(app.verificationState(), QString());
        QVERIFY(!app.verificationActive());
        QCOMPARE(app.verificationFlowId(), QString());

        // An incoming request from another account still asks the user.
        Q_EMIT rust->verificationRequestReceived(
            QStringLiteral("flow-incoming"),
            QStringLiteral("@bob:example.org"),
            QStringLiteral("BOBDEV"), false, false);
        QCOMPARE(app.verificationState(), QStringLiteral("requested"));
        QCOMPARE(app.verificationRole(), QStringLiteral("other_user"));
        QCOMPARE(app.verificationOtherUser(),
                 QStringLiteral("@bob:example.org"));
#endif
    }

    void outgoingOtherUserConsentCapturesTheTargetBeforeStart()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("Verification exists on the Rust backend only.");
#else
        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);

        app.beginUserVerification(
            QStringLiteral("@bob:example.org"),
            QStringLiteral("  Bob\u202E  "));
        QCOMPARE(app.verificationState(), QStringLiteral("confirm_target"));
        QCOMPARE(app.verificationTargetUserId(),
                 QStringLiteral("@bob:example.org"));
        QCOMPARE(app.verificationTargetDisplayName(), QStringLiteral("Bob"));
        QCOMPARE(app.verificationRole(), QStringLiteral("other_user"));
        QVERIFY(!app.verificationActive());
        QVERIFY(app.verificationFlowId().isEmpty());
        const quint64 op = app.verificationOperationIdForTest();
        QVERIFY(op != 0);

        Q_EMIT rust->verificationUserRequestStarted(
            QStringLiteral("flow-op"), QStringLiteral("@bob:example.org"),
            1, op + 1, QStringLiteral("@bob:example.org"));
        QCOMPARE(app.verificationState(), QStringLiteral("confirm_target"));

        Q_EMIT rust->verificationUserRequestStarted(
            QStringLiteral("flow-target"), QStringLiteral("@bob:example.org"),
            1, op, QStringLiteral("@carol:example.org"));
        QCOMPARE(app.verificationState(), QStringLiteral("confirm_target"));

        Q_EMIT rust->verificationUserRequestStarted(
            QStringLiteral("flow-peer"), QStringLiteral("@carol:example.org"),
            1, op, QStringLiteral("@bob:example.org"));
        QCOMPARE(app.verificationState(), QStringLiteral("confirm_target"));

        Q_EMIT rust->verificationUserRequestStarted(
            QStringLiteral("flow-before-consent"), QStringLiteral("@bob:example.org"),
            1, op, QStringLiteral("@bob:example.org"));
        QCOMPARE(app.verificationState(), QStringLiteral("confirm_target"));

        startOtherWithoutSdkResponse(app, rust);
        Q_EMIT rust->verificationUserRequestStarted(
            QStringLiteral("flow-ok"), QStringLiteral("@bob:example.org"),
            1, op, QStringLiteral("@bob:example.org"));
        QCOMPARE(app.verificationState(),
                 QStringLiteral("waiting_for_other_session"));
        QCOMPARE(app.verificationFlowId(), QStringLiteral("flow-ok"));
        QCOMPARE(app.verificationOtherUser(),
                 QStringLiteral("@bob:example.org"));
        QCOMPARE(app.verificationRole(), QStringLiteral("other_user"));
        QVERIFY(app.verificationActive());
#endif
    }

    void outgoingOperationIdsSurviveTheJsonBridge()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("Verification exists on the Rust backend only.");
#else
        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);
        QSignalSpy started(rust,
                          &RustSdkMatrixClient::verificationUserRequestStarted);
        for (int attempt = 0; attempt < 128; ++attempt) {
            app.beginUserVerification(QStringLiteral("@bob:example.org"),
                                      QStringLiteral("Bob"));
            const quint64 op = app.verificationOperationIdForTest();
            QVERIFY(op != 0);
            startOtherWithoutSdkResponse(app, rust);
            const QByteArray event = QByteArrayLiteral(
                "{\"type\":\"verification_request_started\","
                "\"flow_id\":\"flow-json\",\"lifecycle\":1,"
                "\"other_user_id\":\"@bob:example.org\","
                "\"is_self_verification\":false,"
                "\"target_user_id\":\"@bob:example.org\",\"op_id\":")
                + QByteArray::number(op) + '}';
            const QJsonDocument doc = QJsonDocument::fromJson(event);
            QVERIFY(doc.isObject());
            rust->handleRustEventForTest(doc.object());
            QCOMPARE(started.size(), 1);
            QCOMPARE(started.first().at(3).toULongLong(), op);
            QCOMPARE(app.verificationState(),
                     QStringLiteral("waiting_for_other_session"));
            app.cancelVerification();
            started.clear();
        }
#endif
    }

    void anOutgoingStartKeepsItsTargetUntilItSettles()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("Verification exists on the Rust backend only.");
#else
        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);
        app.beginUserVerification(QStringLiteral("@bob:example.org"),
                                  QStringLiteral("Bob"));
        const quint64 op = app.verificationOperationIdForTest();
        startOtherWithoutSdkResponse(app, rust);
        QSignalSpy errors(&app, &AppController::errorReported);

        app.beginUserVerification(QStringLiteral("@carol:example.org"),
                                  QStringLiteral("Carol"));
        app.startOwnVerification();
        QCOMPARE(errors.size(), 2);
        QCOMPARE(app.verificationState(), QStringLiteral("starting"));
        QCOMPARE(app.verificationTargetUserId(), QStringLiteral("@bob:example.org"));
        QCOMPARE(app.verificationOperationIdForTest(), op);
        Q_EMIT rust->verificationUserRequestStarted(
            QStringLiteral("flow-original"), QStringLiteral("@bob:example.org"),
            1, op, QStringLiteral("@bob:example.org"));
        QCOMPARE(app.verificationFlowId(), QStringLiteral("flow-original"));
#endif
    }

    void outgoingOtherUserStartFailureIsBoundToTheCapturedOperation()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("Verification exists on the Rust backend only.");
#else
        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);

        app.beginUserVerification(QStringLiteral("@bob:example.org"),
                                  QStringLiteral("Bob"));
        const quint64 oldOp = app.verificationOperationIdForTest();
        QVERIFY(oldOp != 0);
        app.cancelVerification();
        QCOMPARE(app.verificationState(), QString());

        app.beginUserVerification(QStringLiteral("@carol:example.org"),
                                  QStringLiteral("Carol"));
        const quint64 op = app.verificationOperationIdForTest();
        QVERIFY(op != 0);
        QVERIFY(op != oldOp);

        Q_EMIT rust->verificationUserRequestStartFailed(
            QStringLiteral("@bob:example.org"), oldOp,
            QStringLiteral("network"), 1);
        QCOMPARE(app.verificationState(), QStringLiteral("confirm_target"));

        app.startUserVerification();
        QCOMPARE(app.verificationState(), QStringLiteral("failed"));
        QCOMPARE(app.property("verificationFailureCategory").toString(),
                 QStringLiteral("own_identity_missing"));
        QCOMPARE(app.verificationTargetUserId(),
                 QStringLiteral("@carol:example.org"));
        QVERIFY(!app.verificationActive());

        // Bare failures cannot close an outgoing other-user consent/failure.
        failVerification(rust, QString(), QStringLiteral("network"), -1);
        QCOMPARE(app.property("verificationFailureCategory").toString(),
                 QStringLiteral("own_identity_missing"));
#endif
    }

    void outgoingOtherUserCompletionAndLateCancelStayScoped()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("Verification exists on the Rust backend only.");
#else
        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);
        QSignalSpy peerCompleted(&app,
                                 &AppController::verificationPeerCompleted);

        reachOutgoingOther(app, rust, QStringLiteral("flow-out-old"),
                           QStringLiteral("@bob:example.org"));
        Q_EMIT rust->verificationDone(QStringLiteral("flow-out-old"));
        QCOMPARE(app.verificationState(), QStringLiteral("done"));
        QCOMPARE(peerCompleted.count(), 1);
        QCOMPARE(peerCompleted.first().at(0).toString(),
                 QStringLiteral("@bob:example.org"));

        app.beginUserVerification(QStringLiteral("@carol:example.org"),
                                  QStringLiteral("Carol"));
        QCOMPARE(app.verificationState(), QStringLiteral("confirm_target"));
        Q_EMIT rust->verificationDone(QStringLiteral("flow-out-old"));
        cancelVerification(rust, QStringLiteral("flow-out-old"),
                           QStringLiteral("cancelled_remote"));
        failVerification(rust, QStringLiteral("flow-out-old"),
                         QStringLiteral("network"));
        QCOMPARE(app.verificationState(), QStringLiteral("confirm_target"));
        QCOMPARE(app.verificationTargetUserId(),
                 QStringLiteral("@carol:example.org"));
        QCOMPARE(peerCompleted.count(), 1);

        const quint64 op = app.verificationOperationIdForTest();
        startOtherWithoutSdkResponse(app, rust);
        Q_EMIT rust->verificationUserRequestStarted(
            QStringLiteral("flow-out-new"),
            QStringLiteral("@carol:example.org"), 1, op,
            QStringLiteral("@carol:example.org"));
        QCOMPARE(app.verificationState(),
                 QStringLiteral("waiting_for_other_session"));
        Q_EMIT rust->verificationDone(QStringLiteral("flow-out-old"));
        QCOMPARE(app.verificationState(),
                 QStringLiteral("waiting_for_other_session"));
        Q_EMIT rust->verificationDone(QStringLiteral("flow-out-new"));
        QCOMPARE(app.verificationState(), QStringLiteral("done"));
        QCOMPARE(peerCompleted.count(), 2);
        QCOMPARE(peerCompleted.last().at(0).toString(),
                 QStringLiteral("@carol:example.org"));
#endif
    }

    void anOutgoingOtherUserTerminalMustMatchItsProducerDirection()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("Verification exists on the Rust backend only.");
#else
        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);
        const QString flow = QStringLiteral("flow-outgoing");
        reachOutgoingOther(app, rust, flow, QStringLiteral("@bob:example.org"));

        QJsonObject terminal{
            {QStringLiteral("type"), QStringLiteral("verification_cancelled")},
            {QStringLiteral("flow_id"), flow},
            {QStringLiteral("category"), QStringLiteral("cancelled_remote")},
            {QStringLiteral("we_started"), false},
        };
        rust->handleRustEventForTest(terminal);
        QCOMPARE(app.verificationState(), QStringLiteral("waiting_for_other_session"));
        QVERIFY(app.verificationTerminalText().isEmpty());

        terminal[QStringLiteral("we_started")] = true;
        rust->handleRustEventForTest(terminal);
        QCOMPARE(app.verificationState(), QStringLiteral("cancelled"));
        QCOMPARE(app.verificationCancelReason(), QStringLiteral("cancelled_remote"));
#endif
    }

    void cancelledPendingOtherUserStartCancelsTheReturnedFlow_data()
    {
        QTest::addColumn<bool>("newerFlow");
        QTest::addColumn<bool>("refused");
        QTest::newRow("dismissed") << false << false;
        QTest::newRow("newer-incoming") << true << false;
        QTest::newRow("sdk-refusal") << false << true;
    }

    void cancelledPendingOtherUserStartCancelsTheReturnedFlow()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("Verification exists on the Rust backend only.");
#else
        QFETCH(bool, newerFlow);
        QFETCH(bool, refused);
        QStringList cancelled;
        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);
        rust->m_userId = QStringLiteral("@self:example.org");
        rust->m_cancelVerificationForTest = [&](const QString &flowId) {
            cancelled.append(flowId);
            return refused ? QStringLiteral("error: network") : QString();
        };
        const QString target = QStringLiteral("@bob:example.org");
        const QString flowId = QStringLiteral("flow-cancelled-start");
        app.beginUserVerification(target, QStringLiteral("Bob"));
        const quint64 op = app.verificationOperationIdForTest();
        QVERIFY(op != 0);
        startOtherWithoutSdkResponse(app, rust);
        app.cancelVerification();
        QVERIFY(app.verificationState().isEmpty());
        QVERIFY(!app.verificationActive());
        QVERIFY(app.verificationTargetUserId().isEmpty());
        QVERIFY(cancelled.isEmpty());

        if (newerFlow) {
            Q_EMIT rust->verificationRequestReceived(
                QStringLiteral("flow-new"), QStringLiteral("@carol:example.org"),
                QStringLiteral("CAROLDEV"), false, false);
            QCOMPARE(app.verificationState(), QStringLiteral("requested"));
        }
        const QString state = app.verificationState();
        const QString currentFlow = app.verificationFlowId();
        const QString currentPeer = app.verificationOtherUser();
        QSignalSpy changed(&app, &AppController::verificationStateChanged);
        QSignalSpy completed(&app, &AppController::verificationPeerCompleted);
        const QJsonObject started = otherStartedEvent(flowId, target, op);
        for (const auto &field : {QStringLiteral("op_id"),
                                  QStringLiteral("lifecycle"),
                                  QStringLiteral("target_user_id"),
                                  QStringLiteral("other_user_id"),
                                  QStringLiteral("flow_id")}) {
            QJsonObject mismatched = started;
            if (field == QLatin1String("op_id"))
                mismatched[field] = qint64(op == 1 ? 2 : 1);
            else if (field == QLatin1String("lifecycle"))
                mismatched[field] = 2;
            else if (field == QLatin1String("flow_id"))
                mismatched[field] = QString();
            else
                mismatched[field] = QStringLiteral("@someone-else:example.org");
            rust->handleRustEventForTest(mismatched);
        }
        QVERIFY(cancelled.isEmpty());
        QCOMPARE(changed.size(), 0);

        rust->handleRustEventForTest(started);
        QCOMPARE(cancelled, QStringList{flowId});
        rust->handleRustEventForTest(started);
        Q_EMIT rust->verificationReady(flowId);
        Q_EMIT rust->verificationSasReady(flowId, sampleEmojis(), QVariantList{});
        Q_EMIT rust->verificationDone(flowId);
        cancelVerification(rust, flowId, QStringLiteral("cancelled_local"));
        QCOMPARE(cancelled, QStringList{flowId});
        QCOMPARE(changed.size(), 0);
        QCOMPARE(completed.size(), 0);
        QCOMPARE(app.verificationState(), state);
        QCOMPARE(app.verificationFlowId(), currentFlow);
        QCOMPARE(app.verificationOtherUser(), currentPeer);
        QVERIFY(app.verificationTargetUserId().isEmpty());

        if (!newerFlow) {
            reachOutgoingOther(app, rust, QStringLiteral("flow-new"),
                               QStringLiteral("@carol:example.org"));
            rust->handleRustEventForTest(started);
            QCOMPARE(cancelled, QStringList{flowId});
            QCOMPARE(app.verificationFlowId(), QStringLiteral("flow-new"));
            QCOMPARE(app.verificationState(),
                     QStringLiteral("waiting_for_other_session"));
        }
#endif
    }

    void cancelledPendingOtherUserStartFailureReleasesOwnership()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("Verification exists on the Rust backend only.");
#else
        QStringList cancelled;
        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);
        rust->m_userId = QStringLiteral("@self:example.org");
        rust->m_cancelVerificationForTest = [&](const QString &flowId) {
            cancelled.append(flowId);
            return QString();
        };
        const QString target = QStringLiteral("@bob:example.org");
        const QString nextTarget = QStringLiteral("@carol:example.org");
        app.beginUserVerification(target, QStringLiteral("Bob"));
        const quint64 op = app.verificationOperationIdForTest();
        QVERIFY(op != 0);
        startOtherWithoutSdkResponse(app, rust);
        app.cancelVerification();
        QVERIFY(app.verificationState().isEmpty());
        QSignalSpy changed(&app, &AppController::verificationStateChanged);
        QSignalSpy errors(&app, &AppController::errorReported);
        app.startOwnVerification();
        QVERIFY(app.verificationState().isEmpty());
        const QJsonObject failed = otherStartFailedEvent(target, op);
        for (const auto &field : {QStringLiteral("op_id"),
                                  QStringLiteral("lifecycle"),
                                  QStringLiteral("target_user_id")}) {
            QJsonObject mismatched = failed;
            if (field == QLatin1String("op_id"))
                mismatched[field] = qint64(op == 1 ? 2 : 1);
            else if (field == QLatin1String("lifecycle"))
                mismatched[field] = 2;
            else
                mismatched[field] = nextTarget;
            rust->handleRustEventForTest(mismatched);
            app.beginUserVerification(nextTarget, QStringLiteral("Carol"));
            QVERIFY(app.verificationState().isEmpty());
        }
        QCOMPARE(errors.size(), 4);
        rust->handleRustEventForTest(failed);
        QCOMPARE(changed.size(), 0);
        QVERIFY(app.verificationState().isEmpty());
        QVERIFY(app.verificationFailureCategory().isEmpty());
        QVERIFY(cancelled.isEmpty());

        reachOutgoingOther(app, rust, QStringLiteral("flow-new"), nextTarget);
        rust->handleRustEventForTest(failed);
        rust->handleRustEventForTest(otherStartedEvent(
            QStringLiteral("flow-old"), target, op));
        QVERIFY(cancelled.isEmpty());
        QCOMPARE(app.verificationFlowId(), QStringLiteral("flow-new"));
        QCOMPARE(app.verificationState(), QStringLiteral("waiting_for_other_session"));
#endif
    }

    void cancelledPendingOtherUserStartRejectsReplacedSessions_data()
    {
        QTest::addColumn<bool>("newGeneration");
        QTest::addColumn<bool>("newAccount");
        QTest::addColumn<bool>("logout");
        QTest::newRow("same-account-new-generation") << true << false << false;
        QTest::newRow("different-account") << false << true << false;
        QTest::newRow("different-account-new-generation") << true << true << false;
        QTest::newRow("logout") << false << false << true;
    }

    void cancelledPendingOtherUserStartRejectsReplacedSessions()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("Verification exists on the Rust backend only.");
#else
        QFETCH(bool, newGeneration);
        QFETCH(bool, newAccount);
        QFETCH(bool, logout);
        QStringList cancelled;
        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);
        rust->m_userId = QStringLiteral("@self:example.org");
        rust->m_cancelVerificationForTest = [&](const QString &flowId) {
            cancelled.append(flowId);
            return QString();
        };
        const QString target = QStringLiteral("@bob:example.org");
        app.beginUserVerification(target, QStringLiteral("Bob"));
        const quint64 op = app.verificationOperationIdForTest();
        QVERIFY(op != 0);
        startOtherWithoutSdkResponse(app, rust);
        const quint64 generation = rust->m_lifecycle.activeGeneration();
        app.cancelVerification();
        QVERIFY(app.verificationState().isEmpty());

        if (newGeneration)
            rust->m_handleGeneration = rust->m_lifecycle.beginSession();
        if (newAccount)
            rust->m_userId = QStringLiteral("@replacement:example.org");
        if (logout)
            Q_EMIT rust->loggedOut();
        const QJsonObject started = otherStartedEvent(
            QStringLiteral("flow-old"), target, op);
        rust->handleRustEvent(started, generation);
        rust->handleRustEventForTest(started);
        QVERIFY(cancelled.isEmpty());
        QVERIFY(app.verificationState().isEmpty());
        QVERIFY(!app.verificationActive());

        reachOutgoingOther(app, rust, QStringLiteral("flow-new"), target);
        rust->handleRustEventForTest(started);
        rust->handleRustEventForTest(otherStartFailedEvent(target, op));
        QVERIFY(cancelled.isEmpty());
        QCOMPARE(app.verificationFlowId(), QStringLiteral("flow-new"));
        QCOMPARE(app.verificationState(), QStringLiteral("waiting_for_other_session"));
#endif
    }

    void cancellingBeforeDispatchDoesNotRetainAStart()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("Verification exists on the Rust backend only.");
#else
        QStringList cancelled;
        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);
        rust->m_userId = QStringLiteral("@self:example.org");
        rust->m_cancelVerificationForTest = [&](const QString &flowId) {
            cancelled.append(flowId);
            return QString();
        };
        const QString target = QStringLiteral("@bob:example.org");
        app.beginUserVerification(target, QStringLiteral("Bob"));
        const quint64 consentOp = app.verificationOperationIdForTest();
        app.cancelVerification();
        rust->handleRustEventForTest(otherStartedEvent(
            QStringLiteral("flow-no-consent"), target, consentOp));
        QVERIFY(cancelled.isEmpty());
        QVERIFY(app.verificationState().isEmpty());

        app.beginUserVerification(target, QStringLiteral("Bob"));
        const quint64 startOp = app.verificationOperationIdForTest();
        QSignalSpy failed(rust, &RustSdkMatrixClient::verificationUserRequestStartFailed);
        const auto connection = connect(&app, &AppController::verificationStateChanged,
                                        &app, [&app] {
            if (app.verificationState() == QLatin1String("starting"))
                app.cancelVerification();
        });
        app.startUserVerification();
        disconnect(connection);
        QCOMPARE(failed.size(), 0);
        QVERIFY(app.verificationState().isEmpty());
        rust->handleRustEventForTest(otherStartedEvent(
            QStringLiteral("flow-before-dispatch"), target, startOp));
        QVERIFY(cancelled.isEmpty());
        reachOutgoingOther(app, rust, QStringLiteral("flow-new"), target);
#endif
    }

    void outgoingCompletionRequiresACurrentNonterminalFlow()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("Verification exists on the Rust backend only.");
#else
        for (const QString &terminal : {QStringLiteral("done"),
                                        QStringLiteral("cancelled"),
                                        QStringLiteral("failed"),
                                        QStringLiteral("account-changed")}) {
            AppController app(AppController::RustBackend);
            auto *rust = rustClient(app);
            QVERIFY(rust);
            rust->m_userId = QStringLiteral("@self:example.org");
            reachOutgoingOther(app, rust, QStringLiteral("flow-terminal"),
                               QStringLiteral("@bob:example.org"));
            QSignalSpy completed(&app, &AppController::verificationPeerCompleted);
            if (terminal == QLatin1String("done"))
                Q_EMIT rust->verificationDone(QStringLiteral("flow-terminal"));
            else if (terminal == QLatin1String("cancelled"))
                cancelVerification(rust, QStringLiteral("flow-terminal"),
                                   QStringLiteral("cancelled_remote"));
            else if (terminal == QLatin1String("failed"))
                failVerification(rust, QStringLiteral("flow-terminal"),
                                 QStringLiteral("network"));
            else
                rust->m_userId = QStringLiteral("@another:example.org");
            const QString state = app.verificationState();
            const qsizetype completions = completed.size();

            Q_EMIT rust->verificationSasReady(
                QStringLiteral("flow-terminal"), sampleEmojis(), QVariantList{});
            Q_EMIT rust->verificationDone(QStringLiteral("flow-terminal"));
            QCOMPARE(app.verificationState(), state);
            QCOMPARE(completed.size(), completions);
        }
#endif
    }

    void bridgeRoutesOtherUserStartsAndFailuresSeparately()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("Verification exists on the Rust backend only.");
#else
        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);
        QSignalSpy started(rust,
                           &RustSdkMatrixClient::verificationUserRequestStarted);
        QSignalSpy legacy(rust,
                          &RustSdkMatrixClient::verificationRequestStarted);
        QSignalSpy startFailed(
            rust, &RustSdkMatrixClient::verificationUserRequestStartFailed);

        rust->handleRustEventForTest(QJsonObject{
            {QStringLiteral("type"),
             QStringLiteral("verification_request_started")},
            {QStringLiteral("flow_id"), QStringLiteral("flow-route")},
            {QStringLiteral("lifecycle"), 7},
            {QStringLiteral("other_user_id"),
             QStringLiteral("@bob:example.org")},
            {QStringLiteral("is_self_verification"), false},
            {QStringLiteral("op_id"), 99},
            {QStringLiteral("target_user_id"),
             QStringLiteral("@bob:example.org")},
            {QStringLiteral("flow_tag"),
             QStringLiteral("outgoing-other-user")},
        });
        QCOMPARE(started.count(), 1);
        QCOMPARE(legacy.count(), 0);
        QCOMPARE(started.first().at(2).toULongLong(), quint64(7));
        QCOMPARE(started.first().at(3).toULongLong(), quint64(99));
        QCOMPARE(started.first().at(4).toString(),
                 QStringLiteral("@bob:example.org"));
        QCOMPARE(rust->m_rustLifecycle, quint64(7));

        rust->handleRustEventForTest(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("verification_failed")},
            {QStringLiteral("flow_id"), QString()},
            {QStringLiteral("lifecycle"), 7},
            {QStringLiteral("category"),
             QStringLiteral("user_identity_missing")},
            {QStringLiteral("op_id"), 99},
            {QStringLiteral("target_user_id"),
             QStringLiteral("@bob:example.org")},
            {QStringLiteral("flow_tag"),
             QStringLiteral("outgoing-other-user")},
        });
        QCOMPARE(startFailed.count(), 1);
        QCOMPARE(startFailed.first().at(1).toULongLong(), quint64(99));
        QCOMPARE(startFailed.first().at(2).toString(),
                 QStringLiteral("user_identity_missing"));
        QCOMPARE(startFailed.first().at(3).toULongLong(), quint64(7));
        QCOMPARE(app.verificationState(), QString());
#endif
    }

    void oldFlowTerminalCannotOverwriteANewFlow()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("SAS verification exists on the Rust backend only.");
#else
        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);

        Q_EMIT rust->verificationRequestReceived(
            QStringLiteral("flow-old"), QStringLiteral("@self:example.org"),
            QStringLiteral("OLDDEV"), true, false);
        Q_EMIT rust->verificationRequestReceived(
            QStringLiteral("flow-new"), QStringLiteral("@self:example.org"),
            QStringLiteral("NEWDEV"), true, false);
        QCOMPARE(app.verificationState(), QStringLiteral("requested"));
        QCOMPARE(app.verificationFlowId(), QStringLiteral("flow-new"));

        failVerification(rust, QStringLiteral("flow-old"),
                         QStringLiteral("network"), 0);
        QCOMPARE(app.verificationState(), QStringLiteral("requested"));
        QCOMPARE(app.verificationFlowId(), QStringLiteral("flow-new"));
        QCOMPARE(app.property("verificationFailureCategory").toString(),
                 QString());

        cancelVerification(rust, QStringLiteral("flow-old"),
                           QStringLiteral("mismatch"), 0);
        QCOMPARE(app.verificationState(), QStringLiteral("requested"));
        QCOMPARE(app.verificationCancelReason(), QString());

        failVerification(rust, QString(), QStringLiteral("network"), 1, 1);
        QCOMPARE(app.verificationState(), QStringLiteral("requested"));
        QCOMPARE(app.verificationFlowId(), QStringLiteral("flow-new"));

        Q_EMIT rust->verificationDone(QStringLiteral("flow-old"));
        QCOMPARE(app.verificationState(), QStringLiteral("requested"));

        cancelVerification(rust, QStringLiteral("flow-new"),
                           QStringLiteral("cancelled_remote"), 0);
        QCOMPARE(app.verificationState(), QStringLiteral("cancelled"));
        QCOMPARE(app.verificationCancelReason(),
                 QStringLiteral("cancelled_remote"));
        QVERIFY(app.property("verificationTerminalText").toString()
                    .contains(QStringLiteral("other session")));
#endif
    }

    void aTerminalCannotChangeAVerificationOwnedByAnotherAccount()
    {
#ifdef ENABLE_RUST_SDK_BACKEND
        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);
        const QString flow = QStringLiteral("flow-account");
        rust->m_userId = QStringLiteral("@alice:example.org");
        reachSasReady(app, rust, flow);
        const QString state = app.verificationState();
        QCOMPARE(app.m_verificationAccountId, rust->m_userId);

        rust->m_userId = QStringLiteral("@bob:example.org");
        failVerification(rust, flow, QStringLiteral("network"));
        QCOMPARE(app.verificationState(), state);
        QVERIFY(app.verificationTerminalText().isEmpty());
        QVERIFY(app.property("verificationFailureCategory").toString().isEmpty());
#endif
    }

    void anAccountSwitchClearsThePendingVerificationOwner()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("SAS verification exists on the Rust backend only.");
#else
        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);

        {
            const QSignalBlocker blockSynchronousRefusal(rust);
            app.startOwnVerification();
        }
        QVERIFY(app.verificationActive());
        QCOMPARE(app.verificationState(), QStringLiteral("starting"));

        app.clearCrossAccountCaches();
        QVERIFY(!app.verificationActive());
        QVERIFY(app.verificationState().isEmpty());
        QVERIFY(app.property("verificationTerminalText").toString().isEmpty());

        QSignalSpy errors(&app, &AppController::errorReported);
        QSignalSpy failures(rust, &RustSdkMatrixClient::verificationFailed);
        app.startOwnVerification();
        QCOMPARE(errors.count(), 0);
        QCOMPARE(failures.count(), 1);
        QCOMPARE(app.verificationState(), QStringLiteral("failed"));
        app.cancelVerification();
#endif
    }

    void bridgeDiscardsRawSdkProseInVerificationEvents()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("SAS verification exists on the Rust backend only.");
#else
        AppController app(AppController::RustBackend);
        auto *rust = rustClient(app);
        QVERIFY(rust);
        Q_EMIT rust->verificationRequestStarted(
            QStringLiteral("flow-hostile"),
            QStringLiteral("@self:example.org"), true);

        QSignalSpy failed(rust, &RustSdkMatrixClient::verificationFailed);
        rust->handleRustEventForTest(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("verification_failed")},
            {QStringLiteral("flow_id"), QStringLiteral("flow-hostile")},
            {QStringLiteral("category"), QStringLiteral("network")},
            {QStringLiteral("attempt"), 123},
            {QStringLiteral("we_started"), true},
            {QStringLiteral("message"),
             QStringLiteral("<b>SDK_SECRET</b> token=abc")},
        });

        QCOMPARE(failed.count(), 1);
        QCOMPARE(failed.first().at(1).toString(), QStringLiteral("network"));
        QCOMPARE(failed.first().at(2).toULongLong(), quint64(123));
        QCOMPARE(failed.first().at(3).toInt(), 1);
        QCOMPARE(app.verificationState(), QStringLiteral("failed"));
        QCOMPARE(app.property("verificationFailureCategory").toString(),
                 QStringLiteral("network"));
        const QString text =
            app.property("verificationTerminalText").toString();
        QVERIFY(!text.contains(QStringLiteral("SDK_SECRET")));
        QVERIFY(!text.contains(QStringLiteral("token=abc")));
        QVERIFY(text.contains(QStringLiteral("connection"), Qt::CaseInsensitive));
#endif
    }

private:
    QTemporaryDir m_configHome;
    QTemporaryDir m_dataHome;
};

QTEST_GUILESS_MAIN(VerificationFlowTest)
#include "VerificationFlowTest.moc"
