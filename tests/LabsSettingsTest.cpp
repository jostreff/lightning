
#include "app/SettingsManager.h"
#include "settings/SettingsPortable.h"
#include "storage/AppDataPaths.h"
#include "storage/SecretStore.h"

#include <QDir>
#include <QFile>
#include <QHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QScopeGuard>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

using namespace settingsport;

class CountingSecretStore final : public SecretStore
{
    Q_OBJECT

public:
    explicit CountingSecretStore(QObject *parent = nullptr) : SecretStore(parent) {}

    bool shared = false;
    QString kind;
    mutable int reads = 0;
    int writes = 0;

    bool isSecure() const override { return true; }
    bool isAvailable() const override { return true; }
    QString backendName() const override { return QStringLiteral("test"); }
    bool isSharedBetweenInstalls() const override { return shared; }
    QString backendKind() const override { return kind; }

    bool storeSecret(const QString &userId, const QString &key, const QString &value) override
    {
        ++writes;
        m_values.insert(userId + QLatin1Char('/') + key, value);
        return true;
    }
    QString readSecret(const QString &userId, const QString &key) const override
    {
        ++reads;
        return m_values.value(userId + QLatin1Char('/') + key);
    }
    QString readLegacySecret(const QString &, const QString &) const override
    {
        ++reads;
        return {};
    }
    bool deleteSecret(const QString &userId, const QString &key) override
    {
        ++writes;
        m_values.remove(userId + QLatin1Char('/') + key);
        return true;
    }
    bool clearAccountSecrets(const QString &userId) override
    {
        ++writes;
        const QString prefix = userId + QLatin1Char('/');
        for (auto it = m_values.begin(); it != m_values.end();) {
            if (it.key().startsWith(prefix))
                it = m_values.erase(it);
            else
                ++it;
        }
        return true;
    }
    QString lastError() const override { return {}; }

private:
    QHash<QString, QString> m_values;
};

#define QCOMPARE_PIN(expr, want) \
    QCOMPARE(int(expr), int(SettingsManager::KeepRunningResult::want))

namespace {

const QString kHs = QStringLiteral("https://one.example");

QString uidN(int n)
{
    return QStringLiteral("@user%1:one.example").arg(n, 2, 10, QLatin1Char('0'));
}

void save(SettingsManager &s, const QString &uid, const QString &device = QStringLiteral("DEV"))
{
    s.saveSession(kHs, uid, device, QStringLiteral("token-fixture-") + uid);
}

QString accountKeyOf(const QString &uid, const char *sub)
{
    return QStringLiteral("accounts/") + matrix::app_data::safeUserSlug(uid) + QLatin1Char('/')
        + QLatin1String(sub);
}

QByteArray fileBytes(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

}

class LabsSettingsTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(QStringLiteral("LabsSettingsTest"));
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, m_configHome.path());
    }

    void init()
    {
        QSettings settings;
        settings.clear();
        settings.sync();
    }

    void liveAccountsAreOnUntilTurnedOff()
    {
        SettingsManager s;
        QCOMPARE(s.labsConcurrentAccounts(), true);
        QSettings raw;
        QVERIFY(!raw.contains(QStringLiteral("labs/concurrentAccounts")));
        raw.setValue(QStringLiteral("labs/concurrentAccounts"), QStringLiteral("garbage"));
        QVERIFY(s.labsConcurrentAccounts());
        raw.setValue(QStringLiteral("labs/concurrentAccounts"), QStringLiteral("false"));
        QVERIFY(!s.labsConcurrentAccounts());
        raw.setValue(QStringLiteral("labs/concurrentAccounts"), false);
        QVERIFY(!s.labsConcurrentAccounts());
        raw.setValue(QStringLiteral("labs/concurrentAccounts"), true);
        QVERIFY(s.labsConcurrentAccounts());
    }

    void theWarmSlotIsOnByDefault()
    {
        SettingsManager s;
        QCOMPARE(s.labsConcurrentAccountsWarmSlot(), true);
        QSettings raw;
        raw.setValue(QStringLiteral("labs/concurrentAccountsWarmSlot"), QStringLiteral("garbage"));
        QCOMPARE(s.labsConcurrentAccountsWarmSlot(), true);
        raw.setValue(QStringLiteral("labs/concurrentAccountsWarmSlot"), QStringLiteral("false"));
        QCOMPARE(s.labsConcurrentAccountsWarmSlot(), false);
        raw.setValue(QStringLiteral("labs/concurrentAccountsWarmSlot"), false);
        QCOMPARE(s.labsConcurrentAccountsWarmSlot(), false);
    }

    void theSwitchesNotifyOnlyOnARealChange()
    {
        SettingsManager s;
        QSignalSpy on(&s, &SettingsManager::labsConcurrentAccountsChanged);
        QSignalSpy warm(&s, &SettingsManager::labsConcurrentAccountsWarmSlotChanged);
        s.setLabsConcurrentAccounts(true);
        QCOMPARE(on.count(), 0);
        s.setLabsConcurrentAccounts(false);
        s.setLabsConcurrentAccounts(false);
        QCOMPARE(on.count(), 1);
        QVERIFY(!s.labsConcurrentAccounts());
        s.setLabsConcurrentAccounts(true);
        QCOMPARE(on.count(), 2);
        s.setLabsConcurrentAccountsWarmSlot(true);
        QCOMPARE(warm.count(), 0);
        s.setLabsConcurrentAccountsWarmSlot(false);
        s.setLabsConcurrentAccountsWarmSlot(false);
        QCOMPARE(warm.count(), 1);
        QVERIFY(!s.labsConcurrentAccountsWarmSlot());
    }

    void theSwitchesNeverLeaveTheMachine()
    {
        for (const char *n : { "labsConcurrentAccounts", "labsConcurrentAccountsWarmSlot" }) {
            QVERIFY2(!find(QString::fromLatin1(n)), n);
            QVERIFY2(!names(Sync).contains(QString::fromLatin1(n)), n);
            QVERIFY2(!names(Export).contains(QString::fromLatin1(n)), n);
        }

        QJsonObject entry;
        entry.insert(QStringLiteral("v"), true);
        entry.insert(QStringLiteral("t"), 1.0);
        QJsonObject settings;
        settings.insert(QStringLiteral("labsConcurrentAccounts"), entry);
        QJsonObject blob;
        blob.insert(QStringLiteral("version"), 1);
        blob.insert(QStringLiteral("settings"), settings);
        const ParsedBlob p = parseBlob(blob, true);
        QVERIFY(!p.entries.contains(QStringLiteral("labsConcurrentAccounts")));
        QVariantMap local;
        local.insert(QStringLiteral("labsConcurrentAccounts"), false);
        const MergeResult m = merge(p, local, State(), 1000);
        QVERIFY(!m.applyLocal.contains(QStringLiteral("labsConcurrentAccounts")));

        SettingsManager s;
        s.setLabsConcurrentAccounts(false);
        s.setLabsConcurrentAccounts(true);
        s.setLabsConcurrentAccountsWarmSlot(false);
        Document d;
        d.settings = readProperties(&s, Export);
        QVERIFY(!d.settings.contains(QStringLiteral("labsConcurrentAccounts")));
        QVERIFY(!d.settings.contains(QStringLiteral("labsConcurrentAccountsWarmSlot")));
        QJsonObject forged;
        forged.insert(QStringLiteral("format"), QStringLiteral("lightning-settings"));
        forged.insert(QStringLiteral("version"), 1);
        forged.insert(QStringLiteral("settings"),
                      QJsonObject{{QStringLiteral("labsConcurrentAccounts"), false},
                                  {QStringLiteral("labsConcurrentAccountsWarmSlot"), true}});
        const ParseResult r = parseDocument(QJsonDocument(forged).toJson());
        QVERIFY(r.ok);
        QVERIFY(r.unknown.contains(QStringLiteral("labsConcurrentAccounts")));
        QVERIFY(!r.doc.settings.contains(QStringLiteral("labsConcurrentAccounts")));
        QVERIFY(writeProperties(&s, r.doc.settings).isEmpty());
        QVERIFY(s.labsConcurrentAccounts());
        QVERIFY(!s.labsConcurrentAccountsWarmSlot());
    }

    void perAccountKeysNeverLeaveTheMachine()
    {
        CountingSecretStore store;
        SettingsManager s;
        s.setSecretStore(&store);
        save(s, uidN(1));
        QCOMPARE_PIN(s.setKeepRunningFor(uidN(1), true), Ok);
        s.setLastLiveAtFor(uidN(1), 1760000000000);
        Document d;
        d.settings = readProperties(&s, Export);
        const QByteArray bytes = buildDocument(d, QStringLiteral("x"));
        for (const char *needle : { "keepRunning", "lastLiveAt", "1760000000000", "user01" })
            QVERIFY2(!bytes.contains(needle), needle);
    }

    void theFifthPinIsRefusedAndNothingIsStored()
    {
        CountingSecretStore store;
        SettingsManager s;
        s.setSecretStore(&store);
        for (int i = 1; i <= 6; ++i)
            save(s, uidN(i));
        s.setActiveAccountUserId(uidN(1));
        QCOMPARE(SettingsManager::kMaxPinnedAccounts, 4);
        QCOMPARE(SettingsManager::kMaxLiveAccounts, 5);

        for (int i : { 4, 1, 3, 2 })
            QCOMPARE_PIN(s.setKeepRunningFor(uidN(i), true), Ok);
        QCOMPARE_PIN(s.setKeepRunningFor(uidN(5), true), RefusedCap);
        QVERIFY(!s.keepRunningFor(uidN(5)));
        QVERIFY(!QSettings().contains(accountKeyOf(uidN(5), "keepRunning")));
        QStringList expected;
        for (const QString &uid : s.savedAccountUserIds()) {
            if (uid != uidN(5) && uid != uidN(6))
                expected.append(uid);
        }
        QCOMPARE(s.keepRunningUserIds(), expected);

        QCOMPARE_PIN(s.setKeepRunningFor(uidN(2), true), Unchanged);
        QCOMPARE_PIN(s.setKeepRunningFor(uidN(6), false), Unchanged);
        QCOMPARE_PIN(s.setKeepRunningFor(uidN(3), false), Ok);
        QCOMPARE_PIN(s.setKeepRunningFor(uidN(5), true), Ok);
        QCOMPARE(s.keepRunningUserIds().size(), 4);

        QCOMPARE_PIN(s.setKeepRunningFor(QStringLiteral("@nobody:one.example"), true), RefusedNoRecord);
        QVERIFY(!s.keepRunningFor(QStringLiteral("@nobody:one.example")));
        QCOMPARE_PIN(s.setKeepRunningFor(QString(), true), RefusedNoRecord);
    }

    void aPinSignalsOnlyItself()
    {
        CountingSecretStore store;
        SettingsManager s;
        s.setSecretStore(&store);
        save(s, uidN(1));
        QSignalSpy pin(&s, &SettingsManager::keepRunningChanged);
        QSignalSpy accounts(&s, &SettingsManager::accountsChanged);
        QSignalSpy session(&s, &SettingsManager::sessionChanged);
        s.setKeepRunningFor(uidN(1), true);
        s.setKeepRunningFor(uidN(1), true);
        s.setLastLiveAtFor(uidN(1), 42);
        s.setKeepRunningFor(uidN(1), false);
        QCOMPARE(pin.count(), 2);
        QCOMPARE(pin.at(0).at(0).toString(), uidN(1));
        QCOMPARE(accounts.count(), 0);
        QCOMPARE(session.count(), 0);
    }

    void pinsAndTimesAreWrittenWithoutAFlush()
    {
        CountingSecretStore store;
        const QString path = QSettings().fileName();
        {
            SettingsManager s;
            s.setSecretStore(&store);
            save(s, uidN(1));
            QVERIFY(!fileBytes(path).contains("keepRunning"));
            s.setKeepRunningFor(uidN(1), true);
            s.setLastLiveAtFor(uidN(1), 1760000000123);
            const QByteArray bytes = fileBytes(path);
            QVERIFY(!bytes.isEmpty());
            QVERIFY(!bytes.contains("keepRunning"));
            QVERIFY(!bytes.contains("lastLiveAt"));
        }
        QSettings().sync();
        const QByteArray after = fileBytes(path);
        QVERIFY(after.contains("keepRunning"));
        QVERIFY(after.contains("lastLiveAt"));
    }

    void perAccountKeysGoWithTheRecord()
    {
        CountingSecretStore store;
        SettingsManager s;
        s.setSecretStore(&store);
        save(s, uidN(1));
        save(s, uidN(2));
        s.setKeepRunningFor(uidN(1), true);
        s.setLastLiveAtFor(uidN(1), 99);
        QVERIFY(s.clearSessionForAccount(uidN(1)));
        QVERIFY(!s.keepRunningFor(uidN(1)));
        QCOMPARE(s.lastLiveAtFor(uidN(1)), qint64(0));
        for (const QString &k : QSettings().allKeys()) {
            QVERIFY2(!k.endsWith(QLatin1String("/keepRunning")), qPrintable(k));
            QVERIFY2(!k.endsWith(QLatin1String("/lastLiveAt")), qPrintable(k));
        }
        save(s, uidN(1));
        QVERIFY(!s.keepRunningFor(uidN(1)));
        QCOMPARE(s.lastLiveAtFor(uidN(1)), qint64(0));
        QVERIFY(s.keepRunningUserIds().isEmpty());
    }

    void theLastOpenedRoomIsPerAccountAndGoesWithTheRecord()
    {
        CountingSecretStore store;
        SettingsManager s;
        s.setSecretStore(&store);
        save(s, uidN(1));
        save(s, uidN(2));
        QVERIFY(s.lastOpenedRoom(uidN(1)).isEmpty());
        s.setLastOpenedRoom(uidN(1), QStringLiteral("!one:x"));
        s.setLastOpenedRoom(uidN(2), QStringLiteral("!two:x"));
        QCOMPARE(s.lastOpenedRoom(uidN(1)), QStringLiteral("!one:x"));
        QCOMPARE(s.lastOpenedRoom(uidN(2)), QStringLiteral("!two:x"));
        s.setLastOpenedRoom(QStringLiteral("@nobody:one.example"),
                            QStringLiteral("!ghost:x"));
        QVERIFY(s.lastOpenedRoom(QStringLiteral("@nobody:one.example")).isEmpty());
        for (const QString &k : QSettings().allKeys())
            QVERIFY2(!k.contains(QLatin1String("!ghost")), qPrintable(k));
        QVERIFY(s.clearSessionForAccount(uidN(1)));
        QVERIFY(s.lastOpenedRoom(uidN(1)).isEmpty());
        for (const QString &k : QSettings().allKeys())
            QVERIFY2(!QSettings().value(k).toString().contains(QLatin1String("!one:x")),
                     qPrintable(k));
        QCOMPARE(s.lastOpenedRoom(uidN(2)), QStringLiteral("!two:x"));
        s.setLastOpenedRoom(uidN(2), QString());
        QVERIFY(s.lastOpenedRoom(uidN(2)).isEmpty());
    }

    void switchingRoomsDoesNotRewriteTheSettingsFilePerSwitch()
    {
        CountingSecretStore store;
        SettingsManager s;
        s.setSecretStore(&store);
        save(s, uidN(1));
        s.flushPendingWrites();
        const QString path = QSettings().fileName();
        const QByteArray before = fileBytes(path);
        QVERIFY(!before.isEmpty());
        for (int i = 0; i < 200; ++i) {
            const QString room = QStringLiteral("!room%1:x").arg(i % 2);
            s.setLastOpenedRoom(uidN(1), room);
            s.setLastOpenedRoomInScope(uidN(1), QStringLiteral("!team:x"), room);
        }
        QCOMPARE(s.lastOpenedRoom(uidN(1)), QStringLiteral("!room1:x"));
        QCOMPARE(s.lastOpenedRoomInScope(uidN(1), QStringLiteral("!team:x")),
                 QStringLiteral("!room1:x"));
        QCOMPARE(fileBytes(path), before);
        s.flushPendingWrites();
        QVERIFY(fileBytes(path).contains("room1"));
    }

    void switchingRoomsAtGuiCadenceRewritesSettingsFileRarely()
    {
        CountingSecretStore store;
        SettingsManager s;
        s.setSecretStore(&store);
        save(s, uidN(1));
        s.flushPendingWrites();
        const QString path = QSettings().fileName();
        QByteArray last = fileBytes(path);
        QVERIFY(!last.isEmpty());
        int writes = 0;
        for (int i = 0; i < 40; ++i) {
            s.setLastOpenedRoom(uidN(1), QStringLiteral("!room%1:x").arg(i % 2));
            if (fileBytes(path) != last) {
                ++writes;
                last = fileBytes(path);
            }
            QTest::qWait(50);
            if (fileBytes(path) != last) {
                ++writes;
                last = fileBytes(path);
            }
        }
        QCOMPARE(s.lastOpenedRoom(uidN(1)), QStringLiteral("!room1:x"));
        QVERIFY2(writes <= 3, qPrintable(QStringLiteral("writes=%1").arg(writes)));
        QTest::qWait(1500);
        QVERIFY(fileBytes(path).contains("room1"));
    }

    void workspaceJsonIsPerAccountOptInAndGoesWithTheRecord()
    {
        CountingSecretStore store;
        SettingsManager s;
        s.setSecretStore(&store);
        save(s, uidN(1));
        save(s, uidN(2));
        QVERIFY(!s.roomTabsEnabled());
        QSignalSpy enabled(&s, &SettingsManager::roomTabsEnabledChanged);
        s.setRoomTabsEnabled(true);
        QCOMPARE(enabled.count(), 1);
        QVERIFY(s.roomTabsEnabled());
        s.setRoomTabsEnabled(true);
        QCOMPARE(enabled.count(), 1);

        QVERIFY(s.workspaceJson(uidN(1)).isEmpty());
        const QString one = QStringLiteral(
            "{\"v\":1,\"tabs\":[{\"room\":\"!one:x\"}],\"active\":0}");
        const QString two = QStringLiteral(
            "{\"v\":1,\"tabs\":[{\"room\":\"!two:x\"}],\"active\":0}");
        s.setWorkspaceJson(uidN(1), one);
        s.setWorkspaceJson(uidN(2), two);
        QCOMPARE(s.workspaceJson(uidN(1)), one);
        QCOMPARE(s.workspaceJson(uidN(2)), two);
        s.setWorkspaceJson(QStringLiteral("@nobody:one.example"), one);
        QVERIFY(s.workspaceJson(QStringLiteral("@nobody:one.example")).isEmpty());

        QVERIFY(s.clearSessionForAccount(uidN(1)));
        QVERIFY(s.workspaceJson(uidN(1)).isEmpty());
        for (const QString &k : QSettings().allKeys())
            QVERIFY2(!QSettings().value(k).toString().contains(
                         QStringLiteral("!one:x")),
                     qPrintable(k));
        QCOMPARE(s.workspaceJson(uidN(2)), two);
        s.setWorkspaceJson(uidN(2), {});
        QVERIFY(s.workspaceJson(uidN(2)).isEmpty());
    }

    void lastOpenedRoomsArePerScopeAndPerAccount()
    {
        CountingSecretStore store;
        SettingsManager s;
        s.setSecretStore(&store);
        save(s, uidN(1));
        save(s, uidN(2));
        const QString home = QString();
        const QString team = QStringLiteral("!team:x");
        QVERIFY(s.lastOpenedRoomInScope(uidN(1), home).isEmpty());
        s.setLastOpenedRoomInScope(uidN(1), home, QStringLiteral("!home:x"));
        s.setLastOpenedRoomInScope(uidN(1), team, QStringLiteral("!in-team:x"));
        s.setLastOpenedRoomInScope(uidN(2), team, QStringLiteral("!other:x"));
        QCOMPARE(s.lastOpenedRoomInScope(uidN(1), home), QStringLiteral("!home:x"));
        QCOMPARE(s.lastOpenedRoomInScope(uidN(1), team),
                 QStringLiteral("!in-team:x"));
        QCOMPARE(s.lastOpenedRoomInScope(uidN(2), team),
                 QStringLiteral("!other:x"));
        // A fresh store reads the same values: the map is persisted, not
        // in-memory only.
        SettingsManager again;
        again.setSecretStore(&store);
        QCOMPARE(again.lastOpenedRoomInScope(uidN(1), team),
                 QStringLiteral("!in-team:x"));
        s.setLastOpenedRoomInScope(uidN(1), team, QString());
        QVERIFY(s.lastOpenedRoomInScope(uidN(1), team).isEmpty());
        QCOMPARE(s.lastOpenedRoomInScope(uidN(1), home), QStringLiteral("!home:x"));
        s.setLastOpenedRoomInScope(QStringLiteral("@nobody:one.example"),
                                   team, QStringLiteral("!ghost:x"));
        QVERIFY(s.lastOpenedRoomInScope(QStringLiteral("@nobody:one.example"),
                                        team).isEmpty());
        QVERIFY(!QSettings().contains(accountKeyOf(
            QStringLiteral("@nobody:one.example"), "lastRoomByScope")));
        QVERIFY(s.clearSessionForAccount(uidN(1)));
        QVERIFY(s.lastOpenedRoomInScope(uidN(1), home).isEmpty());
        QVERIFY(!QSettings().contains(accountKeyOf(uidN(1), "lastRoomByScope")));
        QVERIFY(QSettings().contains(accountKeyOf(uidN(2), "lastRoomByScope")));
        QCOMPARE(s.lastOpenedRoomInScope(uidN(2), team),
                 QStringLiteral("!other:x"));
    }

    void lastLiveAtReadsZeroUnlessSane()
    {
        CountingSecretStore store;
        SettingsManager s;
        s.setSecretStore(&store);
        save(s, uidN(1));
        QCOMPARE(s.lastLiveAtFor(uidN(1)), qint64(0));
        s.setLastLiveAtFor(uidN(1), 1760000000000);
        QCOMPARE(s.lastLiveAtFor(uidN(1)), qint64(1760000000000));
        s.setLastLiveAtFor(uidN(1), -5);
        QCOMPARE(s.lastLiveAtFor(uidN(1)), qint64(0));
        QVERIFY(!QSettings().contains(accountKeyOf(uidN(1), "lastLiveAt")));
        QSettings().setValue(accountKeyOf(uidN(1), "lastLiveAt"), QStringLiteral("soon"));
        QCOMPARE(s.lastLiveAtFor(uidN(1)), qint64(0));
        s.setLastLiveAtFor(QStringLiteral("@nobody:one.example"), 5);
        QCOMPARE(s.lastLiveAtFor(QStringLiteral("@nobody:one.example")), qint64(0));
        QVERIFY(!QSettings().contains(accountKeyOf(QStringLiteral("@nobody:one.example"),
                                                   "lastLiveAt")));
    }

    void theLocalRuleSetIsThePredicateForThatAccount()
    {
        CountingSecretStore store;
        SettingsManager s;
        s.setSecretStore(&store);
        const QString a = uidN(1), b = uidN(2);
        save(s, a);
        save(s, b);
        QSettings raw;
        raw.setValue(QStringLiteral("notifications/room-mode/!legacy:x"), 2);
        raw.setValue(QStringLiteral("notifications/room-mode/!legacyAll:x"), 0);
        raw.setValue(QStringLiteral("notifications/room-mode/!shadow:x"), 1);

        s.setActiveAccountUserId(a);
        s.setRoomNotificationModeUnsynced(QStringLiteral("!a1:x"), true, 0);
        s.setRoomNotificationMode(QStringLiteral("!a2:x"), 1);
        s.setRoomNotificationMode(QStringLiteral("!shadow:x"), 1);
        s.setActiveAccountUserId(b);
        s.setRoomNotificationModeUnsynced(QStringLiteral("!b1:x"), true, 1);

        const QStringList forA = s.locallyDecidedNotificationRoomsFor(a);
        QCOMPARE(forA, (QStringList{ QStringLiteral("!a1:x"), QStringLiteral("!legacy:x") }));
        s.setActiveAccountUserId(a);
        const QStringList forB = s.locallyDecidedNotificationRoomsFor(b);
        QCOMPARE(forB, (QStringList{ QStringLiteral("!b1:x"), QStringLiteral("!legacy:x"),
                                     QStringLiteral("!shadow:x") }));
        QCOMPARE(s.locallyDecidedNotificationRoomsFor(a), forA);

        const QStringList every = { QStringLiteral("!a1:x"), QStringLiteral("!a2:x"),
                                    QStringLiteral("!b1:x"), QStringLiteral("!legacy:x"),
                                    QStringLiteral("!legacyAll:x"), QStringLiteral("!shadow:x") };
        for (const QString &uid : { a, b }) {
            const QStringList set = s.locallyDecidedNotificationRoomsFor(uid);
            for (const QString &room : every)
                QVERIFY2(set.contains(room) == s.roomNotificationModeDecidesLocallyFor(uid, room),
                         qPrintable(uid + QLatin1Char(' ') + room));
        }
        QVERIFY(s.locallyDecidedNotificationRoomsFor(QStringLiteral("@nobody:one.example")).isEmpty());
        QVERIFY(s.locallyDecidedNotificationRoomsFor(QString()).isEmpty());
    }

    void anUnsharedStoreIsDirectlyReadable()
    {
        CountingSecretStore store;
        SettingsManager s;
        QVERIFY(!s.keyringItemsDirectlyReadableFor(uidN(1)));
        s.setSecretStore(&store);
        save(s, uidN(1));
        const int reads = store.reads;
        QVERIFY(s.keyringItemsDirectlyReadableFor(uidN(1)));
        QVERIFY(!s.keyringItemsDirectlyReadableFor(QStringLiteral("@nobody:one.example")));
        QCOMPARE(store.reads, reads);
    }

    void aSharedStoreIsReadableOnlyForCurrentItems()
    {
        CountingSecretStore store;
        store.shared = true;
        SettingsManager s;
        s.setSecretStore(&store);
        const QString uid = uidN(1);
        save(s, uid, QStringLiteral("DEVNOW"));
        const int reads = store.reads;
        const int writes = store.writes;
        QSettings raw;
        QCOMPARE(raw.value(accountKeyOf(uid, "keyringItems")).toString(), QStringLiteral("own"));
        QVERIFY(s.keyringItemsDirectlyReadableFor(uid));

        raw.setValue(accountKeyOf(uid, "keyringItems"), QStringLiteral("adopted-unverified"));
        QVERIFY(s.keyringItemsAdoptedUnverified(uid));
        QVERIFY(!s.keyringItemsDirectlyReadableFor(uid));

        raw.setValue(accountKeyOf(uid, "keyringItems"), QStringLiteral("declined-other-install"));
        QVERIFY(s.keyringItemsDeclinedForOtherInstall(uid));
        QVERIFY(!s.keyringItemsAdoptedUnverified(uid));
        QVERIFY(!s.keyringItemsDirectlyReadableFor(uid));

        raw.setValue(accountKeyOf(uid, "keyringItems"), QStringLiteral("own"));
        QVERIFY(s.keyringItemsDirectlyReadableFor(uid));
        raw.setValue(accountKeyOf(uid, "keyringDevice"), QStringLiteral("DEVBEFORE"));
        QVERIFY(!s.keyringItemsDirectlyReadableFor(uid));

        raw.remove(accountKeyOf(uid, "keyringItems"));
        raw.remove(accountKeyOf(uid, "keyringDevice"));
        QVERIFY(!s.keyringItemsDirectlyReadableFor(uid));

        QCOMPARE(store.reads, reads);
        QCOMPARE(store.writes, writes);
    }

    void tokensWrittenElsewhereRecordTheBackend()
    {
        CountingSecretStore store;
        store.kind = QStringLiteral("file");
        SettingsManager s;
        s.setSecretStore(&store);
        save(s, uidN(1));
        store.kind = QStringLiteral("service");
        const int reads = store.reads;
        const int writes = store.writes;
        s.noteSessionTokensWrittenElsewhere(uidN(1));
        QCOMPARE(s.keyringBackendFor(uidN(1)), QStringLiteral("service"));
        QCOMPARE(store.reads, reads);
        QCOMPARE(store.writes, writes);
    }

    void flagOffWritesNoLabsKey()
    {
        CountingSecretStore store;
        {
            SettingsManager s;
            s.setSecretStore(&store);
            save(s, uidN(1));
            save(s, uidN(2));
            s.setActiveAccountUserId(uidN(1));
            s.updateAccountProfile(uidN(1), QStringLiteral("One"), QString());
            s.setRoomNotificationMode(QStringLiteral("!r:x"), 2);
            QVERIFY(s.labsConcurrentAccounts());
            QVERIFY(s.labsConcurrentAccountsWarmSlot());
            QVERIFY(!s.keepRunningFor(uidN(1)));
            QVERIFY(s.keepRunningUserIds().isEmpty());
            QCOMPARE(s.lastLiveAtFor(uidN(1)), qint64(0));
            s.locallyDecidedNotificationRoomsFor(uidN(1));
            s.keyringItemsDirectlyReadableFor(uidN(1));
            QVERIFY(s.clearSessionForAccount(uidN(2)));

            const QVariantMap exported = readProperties(&s, Export);
            QVERIFY(!exported.contains(QStringLiteral("labsConcurrentAccounts")));
            QVERIFY(!exported.contains(QStringLiteral("labsConcurrentAccountsWarmSlot")));
            int labsFields = 0;
            for (const Field &f : fields()) {
                if (f.group == QLatin1String("Labs") || f.name.startsWith(QLatin1String("labs")))
                    ++labsFields;
            }
            QCOMPARE(labsFields, 0);
        }
        QSettings raw;
        raw.sync();
        for (const QString &k : raw.allKeys()) {
            QVERIFY2(!k.startsWith(QLatin1String("labs/")), qPrintable(k));
            QVERIFY2(!k.endsWith(QLatin1String("/keepRunning")), qPrintable(k));
            QVERIFY2(!k.endsWith(QLatin1String("/lastLiveAt")), qPrintable(k));
        }
        SettingsManager again;
        again.setSecretStore(&store);
        const QStringList recordKeys = again.accountRecord(uidN(1)).keys();
        QCOMPARE(recordKeys, (QStringList{ "addedAt", "avatarUrl", "deviceId", "displayName",
                                           "homeserver", "userId" }));
        again.setKeepRunningFor(uidN(1), true);
        again.setLastLiveAtFor(uidN(1), 7);
        QCOMPARE(again.accountRecord(uidN(1)).keys(), recordKeys);
    }

    void workspacesJsonIsPerAccountAndGoesWithTheAccountRecord()
    {
        CountingSecretStore store;
        SettingsManager s;
        s.setSecretStore(&store);
        save(s, uidN(1));
        save(s, uidN(2));
        const QByteArray one =
            R"({"v":1,"active":"w1","workspaces":[{"id":"w1","name":"One","focus":"p1","panes":[{"id":"p1","room":"!one:x","thread":"","threadPanel":false,"size":1.0}]}]})";
        const QByteArray two =
            R"({"v":1,"active":"w2","workspaces":[{"id":"w2","name":"Two","focus":"p1","panes":[{"id":"p1","room":"!two:x","thread":"","threadPanel":false,"size":1.0}]}]})";
        QVERIFY(s.workspacesJson(uidN(1)).isEmpty());
        QVERIFY(s.workspacesJson(uidN(2)).isEmpty());
        QVERIFY(s.setWorkspacesJson(uidN(1), one));
        QVERIFY(s.setWorkspacesJson(uidN(2), two));
        QCOMPARE(s.workspacesJson(uidN(1)), one);
        QCOMPARE(s.workspacesJson(uidN(2)), two);

        const QString ghost = QStringLiteral("@nobody:one.example");
        QVERIFY(!s.setWorkspacesJson(ghost, one));
        QVERIFY(s.workspacesJson(ghost).isEmpty());
        QVERIFY(!QSettings().contains(accountKeyOf(ghost, "workspaces")));

        QVERIFY(!s.setWorkspacesJson(uidN(1), QByteArray(32 * 1024 + 1, 'x')));
        QCOMPARE(s.workspacesJson(uidN(1)), one);
        QVERIFY(!s.setWorkspacesJson(uidN(1), QByteArray()));
        QCOMPARE(s.workspacesJson(uidN(1)), one);

        QVERIFY(s.clearSessionForAccount(uidN(1)));
        QVERIFY(s.workspacesJson(uidN(1)).isEmpty());
        QVERIFY(!QSettings().contains(accountKeyOf(uidN(1), "workspaces")));
        QCOMPARE(s.workspacesJson(uidN(2)), two);
        for (const QString &k : QSettings().allKeys())
            QVERIFY2(!QSettings().value(k).toString().contains(QLatin1String("!one:x")),
                     qPrintable(k));
    }

    void workspacesAreNotInTheExportableSchema()
    {
        QVERIFY(!find(QStringLiteral("workspaces")));
        QVERIFY(!names(Export).contains(QStringLiteral("workspaces")));
        QVERIFY(!names(Sync).contains(QStringLiteral("workspaces")));

        CountingSecretStore store;
        SettingsManager s;
        s.setSecretStore(&store);
        save(s, uidN(1));
        const QByteArray json =
            R"({"v":1,"active":"w1","workspaces":[{"id":"w1","name":"One","focus":"p1","panes":[{"id":"p1","room":"!one:x","thread":"","threadPanel":false,"size":1.0}]}]})";
        QVERIFY(s.setWorkspacesJson(uidN(1), json));
        QVERIFY(!readProperties(&s, Export).contains(QStringLiteral("workspaces")));
        QVERIFY(!readSettings(&s, Export).contains(QStringLiteral("workspaces")));
        QVERIFY(!readSettings(&s, Sync).contains(QStringLiteral("workspaces")));
    }

    void workspacesWriteFailureIsSurfaced()
    {
        CountingSecretStore store;
        const QString path = QSettings().fileName();
        const QByteArray one =
            R"({"v":1,"active":"w1","workspaces":[{"id":"w1","name":"One","focus":"p1","panes":[{"id":"p1","room":"!one:x","thread":"","threadPanel":false,"size":1.0}]}]})";
        const QByteArray two =
            R"({"v":1,"active":"w1","workspaces":[{"id":"w1","name":"Two","focus":"p1","panes":[{"id":"p1","room":"!two:x","thread":"","threadPanel":false,"size":1.0}]}]})";
        {
            SettingsManager s;
            s.setSecretStore(&store);
            save(s, uidN(1));
            QVERIFY(s.setWorkspacesJson(uidN(1), one));
            QFile file(path);
            QVERIFY(file.open(QIODevice::ReadOnly));
            const QByteArray saved = file.readAll();
            file.close();
            QVERIFY(!saved.isEmpty());
            QVERIFY(QFile::remove(path));
            QVERIFY(QDir().mkpath(path));
            const auto putBack = qScopeGuard([&] {
                QDir().rmdir(path);
                QFile restored(path);
                if (restored.open(QIODevice::WriteOnly))
                    restored.write(saved);
            });
            QVERIFY(!s.setWorkspacesJson(uidN(1), two));
            QCOMPARE(s.workspacesJson(uidN(1)), one);
        }
        SettingsManager restarted;
        restarted.setSecretStore(&store);
        QCOMPARE(restarted.workspacesJson(uidN(1)), one);
    }

    void protectFreshStoresIsOffUnlessSwitchedOn()
    {
        SettingsManager s;
        QCOMPARE(s.labsProtectFreshStores(), false);
        QSettings raw;
        QVERIFY(!raw.contains(QStringLiteral("labs/protectFreshStores")));
        raw.setValue(QStringLiteral("labs/protectFreshStores"), QStringLiteral("garbage"));
        QCOMPARE(s.labsProtectFreshStores(), false);
        raw.setValue(QStringLiteral("labs/protectFreshStores"), QStringLiteral("true"));
        QCOMPARE(s.labsProtectFreshStores(), true);
        raw.setValue(QStringLiteral("labs/protectFreshStores"), QStringLiteral("false"));
        QCOMPARE(s.labsProtectFreshStores(), false);
        raw.setValue(QStringLiteral("labs/protectFreshStores"), true);
        QCOMPARE(s.labsProtectFreshStores(), true);
        raw.setValue(QStringLiteral("labs/protectFreshStores"), false);
        QCOMPARE(s.labsProtectFreshStores(), false);
    }

    void protectFreshStoresSwitchNotifiesOnlyOnARealChange()
    {
        SettingsManager s;
        QSignalSpy on(&s, &SettingsManager::labsProtectFreshStoresChanged);
        s.setLabsProtectFreshStores(false);
        QCOMPARE(on.count(), 0);
        QVERIFY(!QSettings().contains(QStringLiteral("labs/protectFreshStores")));
        s.setLabsProtectFreshStores(true);
        s.setLabsProtectFreshStores(true);
        QCOMPARE(on.count(), 1);
        QVERIFY(s.labsProtectFreshStores());
        QCOMPARE(QSettings().value(QStringLiteral("labs/protectFreshStores")).toBool(), true);
        s.setLabsProtectFreshStores(false);
        QCOMPARE(on.count(), 2);
        QVERIFY(!s.labsProtectFreshStores());
    }

    void protectFreshStoresNeverLeavesTheMachine()
    {
        QVERIFY(!find(QStringLiteral("labsProtectFreshStores")));
        QVERIFY(!names(Sync).contains(QStringLiteral("labsProtectFreshStores")));
        QVERIFY(!names(Export).contains(QStringLiteral("labsProtectFreshStores")));

        SettingsManager s;
        s.setLabsProtectFreshStores(true);
        QVERIFY(!readProperties(&s, Export).contains(QStringLiteral("labsProtectFreshStores")));
        QVERIFY(!readSettings(&s, Sync).contains(QStringLiteral("labsProtectFreshStores")));
        s.setLabsProtectFreshStores(false);

        QJsonObject forged;
        forged.insert(QStringLiteral("format"), QStringLiteral("lightning-settings"));
        forged.insert(QStringLiteral("version"), 1);
        forged.insert(QStringLiteral("settings"),
                      QJsonObject{{QStringLiteral("labsProtectFreshStores"), true}});
        const ParseResult r = parseDocument(QJsonDocument(forged).toJson());
        QVERIFY(r.ok);
        QVERIFY(r.unknown.contains(QStringLiteral("labsProtectFreshStores")));
        QVERIFY(!r.doc.settings.contains(QStringLiteral("labsProtectFreshStores")));
        QVERIFY(writeProperties(&s, r.doc.settings).isEmpty());
        QVERIFY(!s.labsProtectFreshStores());
    }

    void requestedFlagDoesNotProveProtection()
    {
        CountingSecretStore store;
        SettingsManager s;
        s.setSecretStore(&store);
        save(s, uidN(1));
        save(s, uidN(2));
        s.setLabsProtectFreshStores(true);

        s.setActiveAccountUserId(uidN(1));
        QCOMPARE(SettingsManager::computedStoreProtectionStatus(
                     QStringLiteral("unprotected")),
                 QStringLiteral("unprotected"));
        QCOMPARE(SettingsManager::computedStoreProtectionStatus(
                     QStringLiteral("partial")),
                 QStringLiteral("partial"));
        QCOMPARE(SettingsManager::computedStoreProtectionStatus(
                     QStringLiteral("locked")),
                 QStringLiteral("locked"));
        QCOMPARE(SettingsManager::computedStoreProtectionStatus(
                     QStringLiteral("needs_inspection")),
                 QStringLiteral("needs_inspection"));
        QCOMPARE(SettingsManager::computedStoreProtectionStatus(QString()),
                 QStringLiteral("unsupported"));
        QCOMPARE(SettingsManager::computedStoreProtectionStatus(
                     QStringLiteral("fresh")),
                 QStringLiteral("unsupported"));
        QCOMPARE(SettingsManager::computedStoreProtectionStatus(QStringLiteral(
                     "protected_with_plaintext_copy")),
                 QStringLiteral("protected_with_plaintext_copy"));

        s.setActiveAccountUserId(uidN(2));
        QCOMPARE(SettingsManager::computedStoreProtectionStatus(
                     QStringLiteral("unprotected")),
                 QStringLiteral("unprotected"));

        s.setLabsProtectFreshStores(false);
        QCOMPARE(SettingsManager::computedStoreProtectionStatus(
                     QStringLiteral("protected")),
                 QStringLiteral("protected"));
        QCOMPARE(SettingsManager::computedStoreProtectionStatus(
                     QStringLiteral("unprotected")),
                 QStringLiteral("unprotected"));
    }

    void storeProtectionCapabilityNeedsSecureStoreOrPassphrasePath()
    {
        QVERIFY(SettingsManager::storeProtectionCapabilityAvailable(true, true, false));
        QVERIFY(SettingsManager::storeProtectionCapabilityAvailable(true, true, true));
        QVERIFY(SettingsManager::storeProtectionCapabilityAvailable(true, false, true));
        QVERIFY(!SettingsManager::storeProtectionCapabilityAvailable(true, false, false));
        QVERIFY(!SettingsManager::storeProtectionCapabilityAvailable(false, true, true));
        QVERIFY(!SettingsManager::storeProtectionCapabilityAvailable(false, false, false));
    }

private:
    QTemporaryDir m_configHome;
};

QTEST_GUILESS_MAIN(LabsSettingsTest)
#include "LabsSettingsTest.moc"
