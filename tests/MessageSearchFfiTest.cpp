// The search FFI family's start contract: a synchronous refusal is reported by
// a zero op id, never by a positive id whose terminal event never comes.

#include "app/SettingsManager.h"

#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#ifdef ENABLE_RUST_SDK_BACKEND
#include "matrix/RustSdkMatrixClient.h"
#include "matrix_rust.h"
#endif

namespace {
#ifdef ENABLE_RUST_SDK_BACKEND
QString takeRust(char *raw)
{
    if (!raw)
        return {};
    const QString value = QString::fromUtf8(raw);
    mx_rust_free_cstring(raw);
    return value;
}
#endif
}

class MessageSearchFfiTest : public QObject
{
    Q_OBJECT

private slots:
    void aRefusedIndexReadReturnsZeroAndNoTerminal()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        QTemporaryDir store;
        QVERIFY(store.isValid());
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        client.m_rustHandle = mx_rust_create(store.path().toUtf8().constData());
        QVERIFY(client.m_rustHandle);
        const auto cleanup = qScopeGuard([&] {
            mx_rust_destroy(client.m_rustHandle);
            client.m_rustHandle = nullptr;
        });

        takeRust(mx_rust_shutdown_tasks(client.m_rustHandle));

        QSignalSpy search(&client, &MatrixClient::localSearchFinished);
        QSignalSpy stats(&client, &MatrixClient::searchIndexStatsReceived);
        QSignalSpy swept(&client, &MatrixClient::searchIndexSwept);
        QCOMPARE(client.localSearch(QStringLiteral("quarterly deployment"),
                                    QString(), 10, 0), 0ull);
        QCOMPARE(client.searchIndexStats(), 0ull);
        QCOMPARE(client.sweepSearchIndex(), 0ull);
        client.pollRustEvents();
        QCOMPARE(search.count(), 0);
        QCOMPARE(stats.count(), 0);
        QCOMPARE(swept.count(), 0);
        QCOMPARE(client.m_operations.pending(), 0);
#endif
    }

    void anAcceptedLocalSearchSettlesOnceWithItsOpId()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        QTemporaryDir store;
        QVERIFY(store.isValid());
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        client.m_rustHandle = mx_rust_create(store.path().toUtf8().constData());
        QVERIFY(client.m_rustHandle);
        const auto cleanup = qScopeGuard([&] {
            mx_rust_destroy(client.m_rustHandle);
            client.m_rustHandle = nullptr;
        });
        client.m_handleGeneration = client.m_lifecycle.beginSession();

        QSignalSpy search(&client, &MatrixClient::localSearchFinished);
        const quint64 opId = client.localSearch(
            QStringLiteral("quarterly deployment"), QString(), 10, 0);
        QVERIFY(opId != 0);
        for (int i = 0; i < 200 && search.count() == 0; ++i) {
            client.pollRustEvents();
            QTest::qWait(5);
        }
        QCOMPARE(search.count(), 1);
        QCOMPARE(search.first().at(0).value<quint64>(), opId);
#endif
    }
};

QTEST_MAIN(MessageSearchFfiTest)
#include "MessageSearchFfiTest.moc"
