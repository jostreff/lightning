#include "storage/StoreKeyCustody.h"

#include "storage/SecretStore.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QRandomGenerator>

namespace matrix::store_key {

namespace {

void scrub(QByteArray &bytes)
{
    bytes.fill('\0');
    bytes.clear();
}

void scrub(QString &text)
{
    text.fill(QLatin1Char('0'));
    text.clear();
}

QByteArray decode(const QString &value)
{
    if (value.size() != kKeyBytes * 2)
        return {};
    for (const QChar c : value) {
        const bool hex = (c >= QLatin1Char('0') && c <= QLatin1Char('9'))
                         || (c >= QLatin1Char('a') && c <= QLatin1Char('f'));
        if (!hex)
            return {};
    }
    QByteArray raw = value.toLatin1();
    QByteArray key = QByteArray::fromHex(raw);
    scrub(raw);
    return key;
}

const char *nameFor(StoreKeyKind kind)
{
    switch (kind) {
    case StoreKeyKind::State: return "stateStoreKey";
    case StoreKeyKind::EventCache: return "eventCacheStoreKey";
    case StoreKeyKind::Crypto: return "cryptoStoreKey";
    case StoreKeyKind::Media: return "mediaStoreKey";
    case StoreKeyKind::Search: return "searchStoreKey";
    }
    return nullptr;
}

bool known(StoreKeyKind kind)
{
    return nameFor(kind) != nullptr;
}

}

AccountProtection classifyProtectionMarker(const QByteArray &markerJson,
                                           const QString &accountRecordId)
{
    if (markerJson.isEmpty() || accountRecordId.trimmed().isEmpty())
        return AccountProtection::Unknown;
    QJsonParseError error;
    const QJsonDocument document = QJsonDocument::fromJson(markerJson, &error);
    if (error.error != QJsonParseError::NoError || !document.isObject())
        return AccountProtection::Unknown;
    const QJsonObject marker = document.object();
    if (marker.value(QStringLiteral("layout_version")).toInt(-1) != 1)
        return AccountProtection::Unknown;
    if (marker.value(QStringLiteral("account_record_id")).toString()
        != accountRecordId)
        return AccountProtection::Unknown;
    const QJsonValue storesValue = marker.value(QStringLiteral("stores"));
    if (!storesValue.isObject())
        return AccountProtection::Unknown;
    bool anyProtected = false;
    const QJsonObject stores = storesValue.toObject();
    if (stores.begin() == stores.end())
        return AccountProtection::Unknown;
    for (auto it = stores.begin(); it != stores.end(); ++it) {
        if (!it.value().isObject())
            return AccountProtection::Unknown;
        const QString mode =
            it.value().toObject().value(QStringLiteral("mode")).toString();
        if (mode == QLatin1String("plain"))
            continue;
        if (mode == QLatin1String("sdk-values-v1")
            || mode == QLatin1String("sqlcipher-v4-v1")) {
            anyProtected = true;
            continue;
        }
        return AccountProtection::Unknown;
    }
    return anyProtected ? AccountProtection::Protected
                        : AccountProtection::Unprotected;
}

SearchKeyDecision decideSearchKey(const AccountBinding &account,
                                  const Resolution &search,
                                  bool credentialBackendAvailable,
                                  AccountProtection protection)
{
    SearchKeyDecision out;
    out.state = ResolutionState::Locked;
    if (!account.isBound() || protection == AccountProtection::Unknown
        || !credentialBackendAvailable)
        return out;
    const bool present =
        search.state == ResolutionState::Present
        && search.key.size() == kKeyBytes;
    if (search.state == ResolutionState::Present && !present) {
        out.state = ResolutionState::Corrupt;
        return out;
    }
    if (present) {
        out.state = ResolutionState::Present;
        out.key = search.key;
        return out;
    }
    if (protection == AccountProtection::Protected)
        return out;
    out.state = search.state == ResolutionState::AbsentConfirmed
        ? ResolutionState::AbsentConfirmed
        : ResolutionState::Locked;
    return out;
}

int searchKeyFfiState(const SearchKeyDecision &decision)
{
    switch (decision.state) {
    case ResolutionState::Present: return 1;
    case ResolutionState::AbsentConfirmed: return 0;
    case ResolutionState::Locked:
    case ResolutionState::Unreadable:
    case ResolutionState::Corrupt:
    case ResolutionState::Unsupported:
        break;
    }
    return 2;
}

const char *secretName(StoreKeyKind kind)
{
    return nameFor(kind);
}

const char *describe(ResolutionState state)
{
    switch (state) {
    case ResolutionState::Present: return "present";
    case ResolutionState::AbsentConfirmed: return "absent";
    case ResolutionState::Locked: return "locked";
    case ResolutionState::Unreadable: return "unreadable";
    case ResolutionState::Corrupt: return "corrupt";
    case ResolutionState::Unsupported: return "unsupported";
    }
    return "unreadable";
}

Resolution read(SecretStore *store, const AccountBinding &account,
                StoreKeyKind kind)
{
    Resolution out;
    if (!known(kind) || !account.isBound()) {
        out.state = ResolutionState::Unsupported;
        return out;
    }
    if (!store || !store->isAvailable())
        return out;

    QString value =
        store->readSecret(account.secretOwner, QLatin1String(nameFor(kind)));
    if (value.isEmpty()) {
        // Probing a miss is what separates a locked keyring from an error;
        // an unlocked store answers without prompting.
        if (!store->unlockedForWriting()) {
            out.state = ResolutionState::Locked;
            return out;
        }
        if (store->lastReadFailed())
            return out;
        const bool vouched = !store->missesAreInconclusive();
        out.state = vouched ? ResolutionState::AbsentConfirmed
                            : ResolutionState::Unreadable;
        return out;
    }

    if (store->lastReadFailed()) {
        scrub(value);
        return out;
    }
    QByteArray key = decode(value);
    scrub(value);
    if (key.size() != kKeyBytes) {
        out.state = ResolutionState::Corrupt;
        return out;
    }
    out.state = ResolutionState::Present;
    out.key = key;
    scrub(key);
    return out;
}

Resolution readOrAdopt(SecretStore *store, const AccountBinding &account,
                       const AccountBinding &alternate, StoreKeyKind kind)
{
    Resolution out = read(store, account, kind);
    if (out.state != ResolutionState::AbsentConfirmed)
        return out;
    if (!alternate.isBound() || alternate.secretOwner == account.secretOwner)
        return out;
    Resolution held = read(store, alternate, kind);
    if (held.state != ResolutionState::Present)
        return out;
    QByteArray hex = held.key.toHex();
    QString encoded = QString::fromLatin1(hex);
    scrub(hex);
    const bool stored = store && store->isAvailable()
        && store->storeSecret(account.secretOwner,
                              QLatin1String(nameFor(kind)), encoded);
    scrub(encoded);
    if (!stored) {
        scrub(held.key);
        return out;
    }
    Resolution confirmed = read(store, account, kind);
    const bool same = confirmed.state == ResolutionState::Present
                      && confirmed.key == held.key;
    scrub(held.key);
    if (!same)
        return out;
    confirmed.adopted = true;
    // The alternate copy is dropped only once this owner holds the same key.
    store->deleteSecret(alternate.secretOwner, QLatin1String(nameFor(kind)));
    return confirmed;
}

int adoptKeys(SecretStore *store, const AccountBinding &from,
              const AccountBinding &to)
{
    if (!from.isBound() || !to.isBound()
        || from.secretOwner == to.secretOwner)
        return 0;
    int adopted = 0;
    const StoreKeyKind kinds[] = {
        StoreKeyKind::State, StoreKeyKind::EventCache, StoreKeyKind::Crypto,
        StoreKeyKind::Media, StoreKeyKind::Search,
    };
    for (const StoreKeyKind kind : kinds) {
        if (readOrAdopt(store, to, from, kind).adopted)
            ++adopted;
    }
    return adopted;
}

bool canCustodyNewKeys(SecretStore *store)
{
    return store && store->isAvailable() && store->unlockedForWriting()
        && !store->missesAreInconclusive() && store->isSecure();
}

Resolution resolve(SecretStore *store, const AccountBinding &account,
                   StoreKeyKind kind, bool freshOwnership)
{
    Resolution out = read(store, account, kind);
    if (out.state != ResolutionState::AbsentConfirmed || !freshOwnership)
        return out;

    if (!store || !store->isAvailable()) {
        out.state = ResolutionState::Unreadable;
        return out;
    }
    if (!store->unlockedForWriting()) {
        out.state = ResolutionState::Locked;
        return out;
    }
    if (store->missesAreInconclusive()) {
        out.state = ResolutionState::Unreadable;
        return out;
    }
    if (!store->isSecure() && kind != StoreKeyKind::Media) {
        out.state = ResolutionState::Unsupported;
        return out;
    }

    QByteArray key(kKeyBytes, Qt::Uninitialized);
    QRandomGenerator::system()->generate(key.begin(), key.end());
    QByteArray hex = key.toHex();
    QString encoded = QString::fromLatin1(hex);
    scrub(hex);
    const bool stored =
        store->storeSecret(account.secretOwner, QLatin1String(nameFor(kind)),
                           encoded);
    // A key that was not kept would encrypt a store nothing can open at the
    // next start, so it is used only after the exact bytes come back.
    QString back = stored
        ? store->readSecret(account.secretOwner,
                            QLatin1String(nameFor(kind)))
        : QString();
    const bool answered = stored && !store->lastReadFailed();
    const bool confirmed = answered && back == encoded;
    scrub(back);
    scrub(encoded);
    if (confirmed) {
        out.state = ResolutionState::Present;
        out.created = true;
        out.key = key;
    } else if (answered) {
        out.state = ResolutionState::Corrupt;
    } else {
        out.state = ResolutionState::Unreadable;
    }
    scrub(key);
    return out;
}

}
