// At-rest store protection from the C++ side: a request is never proof, the
// typed keys are delivered on the handle, and the account-store inventory the
// privacy sweep scans includes the SDK store and its siblings.

#include "storage/AppDataPaths.h"
#include "storage/SecretStore.h"
#include "storage/StoreKeyCustody.h"

#include <QDir>
#include <QFileInfo>
#include <QScopeGuard>
#include <QSet>
#include <QTemporaryDir>
#include <QtTest>

#ifdef ENABLE_RUST_SDK_BACKEND
#include "matrix_rust.h"
#endif

namespace stk = matrix::store_key;

namespace {

#ifdef ENABLE_RUST_SDK_BACKEND
QString take(char *raw)
{
    if (!raw)
        return {};
    const QString value = QString::fromUtf8(raw);
    mx_rust_free_cstring(raw);
    return value;
}
#endif

QByteArray keyBytes(unsigned char seed)
{
    QByteArray key(stk::kKeyBytes, Qt::Uninitialized);
    for (int i = 0; i < key.size(); ++i)
        key[i] = static_cast<char>(seed + i);
    return key;
}

bool hasStoreBytes(const QString &dir)
{
    const QStringList names = QDir(dir).entryList(QDir::Files | QDir::NoDotAndDotDot);
    for (const QString &name : names) {
        if (name.endsWith(QLatin1String(".sqlite3"))
            || name.endsWith(QLatin1String(".sqlite3-wal"))
            || name.endsWith(QLatin1String(".sqlite3-shm")))
            return true;
    }
    return false;
}

}

class StoreProtectionTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void aProtectionRequestIsNotProof();
    void typedStoreKeysAreDeliveredOrRecordedAbsent();
    void aSearchKeyIsDeliveredWithItsOwnState();
    void everyStoreKindHasADistinctSecretName();
    void theAccountInventoryCoversTheStoreAndItsSiblings();
    void onlyACustodyCapableStoreCanCreateNewKeys();
};

void StoreProtectionTest::aProtectionRequestIsNotProof()
{
#ifdef ENABLE_RUST_SDK_BACKEND
    QTemporaryDir store;
    QVERIFY(store.isValid());
    const QByteArray path = store.path().toUtf8();
    void *handle = mx_rust_create(path.constData());
    QVERIFY(handle);
    const auto cleanup = qScopeGuard([&] { mx_rust_destroy(handle); });

    QCOMPARE(take(mx_rust_store_protection_state(handle)),
             QStringLiteral("unprotected"));
    QCOMPARE(take(mx_rust_set_store_protection(handle, 1, "acct-protected")),
             QString());
    QCOMPARE(take(mx_rust_store_protection_plan(handle)), QStringLiteral("fresh"));
    QCOMPARE(take(mx_rust_store_protection_state(handle)),
             QStringLiteral("unprotected"));
    QVERIFY2(!hasStoreBytes(store.path()),
             "a requested preference created store bytes before any key was proven");
#else
    QSKIP("needs the Rust backend");
#endif
}

void StoreProtectionTest::typedStoreKeysAreDeliveredOrRecordedAbsent()
{
#ifdef ENABLE_RUST_SDK_BACKEND
    QTemporaryDir store;
    QVERIFY(store.isValid());
    const QByteArray path = store.path().toUtf8();
    void *handle = mx_rust_create(path.constData());
    QVERIFY(handle);
    const auto cleanup = qScopeGuard([&] { mx_rust_destroy(handle); });

    const QByteArray key = keyBytes(0x11);
    for (unsigned int kind = 0; kind < 3; ++kind) {
        QCOMPARE(take(mx_rust_set_store_key(
                     handle, kind,
                     reinterpret_cast<const unsigned char *>(key.constData()),
                     static_cast<unsigned long long>(key.size()))),
                 QString());
    }
    QVERIFY(take(mx_rust_set_store_key(handle, 9, nullptr, 0))
                .contains(QStringLiteral("unknown store key kind")));
    // A short key is recorded as absence; it must never be accepted as a key.
    QCOMPARE(take(mx_rust_set_store_key(
                 handle, 1,
                 reinterpret_cast<const unsigned char *>(key.constData()), 31)),
             QString());
#else
    QSKIP("needs the Rust backend");
#endif
}

void StoreProtectionTest::aSearchKeyIsDeliveredWithItsOwnState()
{
#ifdef ENABLE_RUST_SDK_BACKEND
    QTemporaryDir store;
    QVERIFY(store.isValid());
    const QByteArray path = store.path().toUtf8();
    void *handle = mx_rust_create(path.constData());
    QVERIFY(handle);
    const auto cleanup = qScopeGuard([&] { mx_rust_destroy(handle); });

    const QByteArray key = keyBytes(0x55);
    QCOMPARE(take(mx_rust_set_search_store_key(
                 handle, reinterpret_cast<const unsigned char *>(key.constData()),
                 static_cast<unsigned long long>(key.size()), 1)),
             QString());
    QVERIFY(take(mx_rust_set_search_store_key(handle, nullptr, 0, 7))
                .contains(QStringLiteral("unknown search key state")));
    // A protected account without a key must lock search, not leave it plain.
    const QString shortKey = take(mx_rust_set_search_store_key(
        handle, reinterpret_cast<const unsigned char *>(key.constData()), 31, 1));
    QVERIFY(shortKey.contains(QStringLiteral("search is locked")));
#else
    QSKIP("needs the Rust backend");
#endif
}

void StoreProtectionTest::everyStoreKindHasADistinctSecretName()
{
    const stk::StoreKeyKind kinds[] = {
        stk::StoreKeyKind::State,
        stk::StoreKeyKind::EventCache,
        stk::StoreKeyKind::Crypto,
        stk::StoreKeyKind::Media,
        stk::StoreKeyKind::Search,
    };
    QSet<QString> names;
    for (const stk::StoreKeyKind kind : kinds) {
        const QString name = QString::fromLatin1(stk::secretName(kind));
        QVERIFY2(!name.isEmpty(), "a store kind has no secret name");
        QVERIFY2(!names.contains(name), qPrintable(name + QStringLiteral(" is shared")));
        names.insert(name);
    }
    QVERIFY(names.contains(QStringLiteral("searchStoreKey")));
}

void StoreProtectionTest::theAccountInventoryCoversTheStoreAndItsSiblings()
{
    QTemporaryDir data;
    QVERIFY(data.isValid());
    const QByteArray previous = qgetenv("XDG_DATA_HOME");
    qputenv("XDG_DATA_HOME", data.path().toUtf8());
    const auto restore = qScopeGuard([&] {
        if (previous.isNull())
            qunsetenv("XDG_DATA_HOME");
        else
            qputenv("XDG_DATA_HOME", previous);
    });

    const QString user = QStringLiteral("@alice:example.org");
    const QString root = matrix::app_data::accountRoot(user);
    const QString store = matrix::app_data::rustSdkStorePath(user);
    QVERIFY(root.startsWith(data.path()));
    QVERIFY(store.startsWith(root + QLatin1Char('/')));
    QVERIFY(QDir().mkpath(store));
    QVERIFY(QDir().mkpath(root + QStringLiteral("/lightning-media-store")));
    QVERIFY(QDir().mkpath(root + QStringLiteral("/scratch")));

    const QStringList found =
        matrix::app_data::findRustStoresIn(matrix::app_data::primaryRoot());
    QVERIFY2(found.contains(store),
             "the inventory does not find the account's SDK store");
    QVERIFY(matrix::app_data::allRoots().contains(matrix::app_data::primaryRoot()));
}

void StoreProtectionTest::onlyACustodyCapableStoreCanCreateNewKeys()
{
    struct FakeStore final : public SecretStore
    {
        bool secure = true;
        bool available = true;
        bool unlocked = true;
        bool inconclusive = false;
        bool isSecure() const override { return secure; }
        bool isAvailable() const override { return available; }
        QString backendName() const override { return QStringLiteral("fake"); }
        bool storeSecret(const QString &, const QString &, const QString &) override
        {
            return true;
        }
        QString readSecret(const QString &, const QString &) const override
        {
            return {};
        }
        bool deleteSecret(const QString &, const QString &) override { return true; }
        bool clearAccountSecrets(const QString &) override { return true; }
        QString lastError() const override { return {}; }
        bool unlockedForWriting() override { return unlocked; }
        bool missesAreInconclusive() const override { return inconclusive; }
    };

    QVERIFY(!stk::canCustodyNewKeys(nullptr));
    FakeStore capable;
    QVERIFY(stk::canCustodyNewKeys(&capable));
    capable.secure = false;
    QVERIFY2(!stk::canCustodyNewKeys(&capable),
             "an insecure stand-in must not be trusted with new store keys");
    capable.secure = true;
    capable.inconclusive = true;
    QVERIFY2(!stk::canCustodyNewKeys(&capable),
             "a stand-in whose misses are inconclusive cannot create keys");
    capable.inconclusive = false;
    capable.unlocked = false;
    QVERIFY(!stk::canCustodyNewKeys(&capable));
    capable.unlocked = true;
    capable.available = false;
    QVERIFY(!stk::canCustodyNewKeys(&capable));
}

QTEST_GUILESS_MAIN(StoreProtectionTest)
#include "StoreProtectionTest.moc"
