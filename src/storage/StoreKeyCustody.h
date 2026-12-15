#pragma once

#include <QByteArray>
#include <QString>

class SecretStore;

namespace matrix::store_key {

enum class StoreKeyKind { State, EventCache, Crypto, Media, Search };

// Exactly one outcome for one key, so a locked or damaged provider is never
// mistaken for a fresh store.
enum class ResolutionState {
    Present,
    AbsentConfirmed,
    Locked,
    Unreadable,
    Corrupt,
    Unsupported,
};

inline constexpr int kKeyBytes = 32;

// The recorded account, not a typed login: accountRecordId is the stored store
// slug and secretOwner the recorded canonical id the provider indexes by.
struct AccountBinding {
    QString accountRecordId;
    QString secretOwner;

    bool isBound() const
    {
        return !accountRecordId.trimmed().isEmpty()
               && !secretOwner.trimmed().isEmpty();
    }
};

struct Resolution {
    ResolutionState state = ResolutionState::Unreadable;
    bool created = false;
    // The key was held under another owner id and now also under this one.
    bool adopted = false;
    QByteArray key;
};

// What the account's recorded protection says. Unknown includes a malformed
// marker, a marker for another account, or an unrecognised mode: never treat
// that as permission to write plaintext.
enum class AccountProtection { Unprotected, Protected, Unknown };

// The search key the bridge must deliver. `AbsentConfirmed` is the only state
// that maps to a plaintext index, and only for an Unprotected account.
struct SearchKeyDecision {
    ResolutionState state = ResolutionState::Locked;
    QByteArray key;
};

AccountProtection classifyProtectionMarker(const QByteArray &markerJson,
                                           const QString &accountRecordId);

// Pure: the caller supplies the account classification, the typed Search key
// read and whether the credential backend answered at all. No key is ever
// returned for Unknown, an unbound owner, a protected account or a failed
// backend.
SearchKeyDecision decideSearchKey(const AccountBinding &account,
                                  const Resolution &search,
                                  bool credentialBackendAvailable,
                                  AccountProtection protection);

// The state mx_rust_set_search_store_key takes: 0 plaintext, 1 keyed, 2 locked.
int searchKeyFfiState(const SearchKeyDecision &decision);

const char *secretName(StoreKeyKind kind);

const char *describe(ResolutionState state);

Resolution read(SecretStore *store, const AccountBinding &account,
                StoreKeyKind kind);

// Whether `store` could create and keep a new key now; the preconditions
// resolve() applies, stated once so a sign-in can refuse before it starts.
bool canCustodyNewKeys(SecretStore *store);

// Read under `account`; only on a confirmed miss, read under `alternate` and,
// when that key is present, store it under `account` and verify the read-back
// before dropping the alternate copy. Any other state is returned untouched:
// a locked or unreadable provider is never converted into an adoption.
Resolution readOrAdopt(SecretStore *store, const AccountBinding &account,
                       const AccountBinding &alternate, StoreKeyKind kind);

// Adopt every kind held under `from` into `to` (each kind independently, so
// one kind already under `to` never blocks the others). Returns the count
// adopted; keys already under `to` are left alone.
int adoptKeys(SecretStore *store, const AccountBinding &from,
              const AccountBinding &to);

// freshOwnership is the caller's proof that no store of this kind exists yet.
// It is necessary, never sufficient: only a confirmed miss can create.
Resolution resolve(SecretStore *store, const AccountBinding &account,
                   StoreKeyKind kind, bool freshOwnership);

}
