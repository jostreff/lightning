# Encrypted local storage

Frozen design record for protected local storage (D7, D8, D9, D10 and the
storage half of D12). It binds the implementation cards that follow; it is not
a claim that any of it is implemented.

- Baseline: `83f8265249933cbd0f3e926763d617dfc6bae27a` (reconciled
  `next-0.11`, 2026-11-29).
- SDK: matrix-sdk / matrix-sdk-base / matrix-sdk-ui / matrix-sdk-sqlite
  `0.18.0`; matrix-sdk is patched at
  `rust/patched/matrix-sdk-0.18.0-lightning`, matrix-sdk-sqlite is the
  registry crate with Cargo.lock checksum
  `a49133429271005745f8d5a05362d2ba6567274777250236799927ca30dc0670`.
- SQLite: `rusqlite 0.37.0` (checksum
  `165ca6e57b20e1351573e3729b958bc62f0e48025386970b6e4d29e7a7e71f3f`) on
  `libsqlite3-sys 0.35.0` (checksum
  `133c182a6a2c87864fe97778797e46c7e999672690dc9fa3ee8e241aa4a9c13f`),
  `bundled-sqlite`; the amalgamation is linked statically and includes FTS5.
- SQLCipher and age are **not** dependencies at the baseline SHA. `rust/patched/`
  contains matrix-sdk only at that baseline. PJ-EHM-08 records the reviewed
  SQLCipher proposal in section 6.1. PJ-EHM-12 pins the age envelope dependency
  to `age 0.12.1` in section 11.
- Store inventory source: the `rel-1`…`rel-4` ownership inventory as of
  `c48e2a3449d436d45fe7e741875bf0fd612ccbea` (`oc/rel-4`), which is not on the
  baseline. The rows below are the inventory those cards publish as
  `docs/storage-ownership.md`; they are reconciled against the baseline source
  where the layouts differ.

## 1. Decisions

| Decision | Choice | Evidence at the baseline | Rejected alternative |
|---|---|---|---|
| D7 storage is experimental | Off by default. The Labs switch only enables the capability; it does not migrate accounts, and each account reports its own computed state. | `docs/feature-contracts.md`, "Local message search": encrypting the store remains an open decision; existing stores are plaintext. | Treating every install as protected because the preference exists. |
| Fresh state, crypto and event-cache stores | Native SDK value encryption, one independent key per store kind, through `SqliteStoreConfig::key`. | `rust/src/mediastore.rs:open_account_stores_with` currently opens state and crypto with `crate::labs::sqlite_config(store_path, …)` and the event cache with the same helper, all without a key. `matrix-sdk-sqlite 0.18.0` exposes `SqliteStoreConfig::key(Option<&[u8; 32]>)`. | One passphrase through `ClientBuilder::sqlite_store(path, passphrase)`: one config covers state, event cache and crypto, and a missing cipher row is minted fresh (`docs/security-audit-2026-09-02.md`). It also covers the media store in that API, which Lightning opens separately. |
| Existing state, crypto, event-cache and search stores | Whole-database SQLCipher copy into a new generation, retaining the identical SDK rows and schema. | SQLCipher documents copying a plaintext database into an encrypted one; matrix-sdk-sqlite 0.18.0 has no connection initializer (section 7). | Applying `.key()` to an existing database. `get_or_create_store_cipher` in `matrix-sdk-sqlite-0.18.0/src/utils.rs` creates and stores a new cipher when the `cipher` row is absent; it does not rewrite the existing values, so the SDK cannot decode them with the new cipher. |
| Existing crypto state | Reuse the native database bytes. Never enumerate, serialize or rewrite crypto state from Lightning. | `CryptoStore` in matrix-sdk-crypto 0.18.0 exposes `get_sessions(sender_key)` and `get_custom_value(key)` without complete namespace enumerators. | Copying the `CryptoStore` trait into a Lightning adapter: a missed namespace silently drops keys. A partial trait copy is forbidden. |
| Media | Keep the existing per-account `mediaStoreKey` and its `sdk-values-v1` format; the same bytes survive the key-custody refactor. | `src/matrix/MediaStoreKey.cpp:resolve`; `rust/src/mediastore.rs:open_media_in` calls `.key(Some(&key.0))`; `lightning-key-id` records a domain-separated fingerprint. | Rotating the media key because the provider or account path changed. |
| Local search | SQLCipher whole-file encryption after the resource and packaging gates pass; otherwise search stays plaintext and the account says so. | `rust/src/localsearch.rs:SearchIndex::open_in` opens `lightning-search.sqlite3` with `rusqlite::Connection::open`, ordinary SQLite, FTS5 trigram and WAL. | Letting an unavailable search key silently write the plaintext index under a "Protected" label. |
| Key custody | Secure OS keyring by default; explicit passphrase vault as the keyringless alternative. | `src/storage/SecretStore.cpp:createDefault`: libsecret on Linux, WinCred on Windows, macOS Keychain, portable file in portable mode, plaintext QSettings fallback when no native backend exists. | Calling the portable file or the QSettings fallback protected storage. `PortableSecretStore` keeps `secrets.key` beside `secrets.dat`; possession of the folder is possession of the session. |
| Existing-user migration | One account-scoped generation switch with old data kept as read-only rollback material. No forced re-login, store recreation, key rotation or new device. | `StoreProbe`, reservations and `wait_released` can prove owners closed; a timed-out shutdown is not proof (`rust/src/storeclose.rs`). | Sign-out/re-login, deleting the store, or rotating the device to obtain a clean keyed store. |
| Secure erase | No secure-erase promise. Cleanup is best-effort deletion with an explicit remaining-plaintext result. | Filesystem snapshots, copy-on-write filesystems, SSDs and backups can retain copies. | Claiming deletion removes every copy. |

### 1.1 Baseline reconciliation (spec §1–§5)

The domain specification was written against `28dcd3ae`; this table records what
the later baseline `83f82652` actually contains, so no implementation card
inherits a stale claim.

| Spec claim | Baseline result at `83f82652` |
|---|---|
| §1 the rel-* chain owns layout, pending media and queue projection | Confirmed in the storage-chain inventory; `docs/storage-ownership.md` is not on this baseline, so the inventory is reproduced here from `c48e2a34`. |
| §2 state, event-cache and crypto stores open without SDK value-encryption keys; media opens separately | Confirmed: `rust/src/mediastore.rs:open_account_stores_with` and `open_media_in`. |
| §2 existing custody distinguishes absent from unreadable and confirms a saved key before use | Confirmed in `src/matrix/MediaStoreKey.cpp:read/resolve`; only `Present`/`Absent`/`Unreadable` exist today, so the new six-state custody is an extension, not a rewrite. |
| §2 `PortableSecretStore` has no user-passphrase barrier | Confirmed: adjacent key file; `isSecure()` false. |
| §2 search index is ordinary SQLite FTS5/WAL | Confirmed: `rust/src/localsearch.rs:SearchIndex::open_in`. |
| §2 `.key()` on a plaintext SDK database is not migration | Confirmed: matrix-sdk-sqlite 0.18.0 `get_or_create_store_cipher` mints a new cipher when none exists. |
| §2 a complete generic `CryptoStore`-trait copy is not established | Confirmed: no complete namespace enumerators in matrix-sdk-crypto 0.18.0. |
| §2 store lifecycle guards can prove closure | Confirmed: `StoreProbe`, reservations and `wait_released`; a timeout is not proof. |
| §3 seven computed account states and the marker contract | Not present; adopted here, plus the marker's `NeedsInspection` for ambiguous ownership. Today the visible storage state is limited to the media-store state string (including `layout_blocked`). |
| §4 `StoreKeyKind`, `KeyCustody` and `lightning-store-protection.json` | Not present; adopted here. Existing media key remains the same bytes. |
| §5 fresh SDK-keyed stores, SQLCipher search and whole-database migration | Not present. Search is plain SQLite; state/crypto/event-cache have no key; the SDK SQLite pool has no connection initializer (section 7). All are gates, not implemented behaviour. |

Backup export, ZIP bounds, log export and room-export findings from §2 belong to
the D12 backup cards and are out of scope here.

## 2. Threat model

Protected storage reduces disclosure from a copied closed profile, a stolen
disk or a backup of the account directory. It changes no Matrix protocol
behaviour.

**Protected at rest.** With every store check passing, an attacker who copies
the account directory without the account's store keys cannot read message
bodies, event-cache plaintext, media bytes, search rows or the SDK's crypto
state. The marker alone is never proof: the opened store and the account
identity must validate too.

**Not protected, and must be said in the UI.**

- A running, unlocked process. While the account is active its store keys may
  remain in memory. Locking the app does not claim they disappeared unless the
  clients and stores have actually closed. Qt implicit copies are minimised and
  scrubbed where the application owns the buffer; complete zeroization of every
  copy is not claimed.
- A malicious OS user, root, debugger, clipboard, screenshot, crash dump or
  swap capture.
- Plaintext rollback copies. Until the old generation is cleaned up after
  validation and one successful restart, the previous plaintext bytes remain
  readable. No automatic cleanup may run on a store it cannot classify.
- Incomplete or old backups, filesystem snapshots and copy-on-write history,
  including copies made before migration.
- Separately exported or downloaded files, the recovery bundle and archive
  files (their own contracts), logs a user chooses to share, plaintext
  settings, drafts, account-root payloads and pre-send voice scratch listed in
  section 8.
- Directory and file names, sizes, timestamps and request timing, which remain
  visible.
- Media kept as plaintext by design: `cache/lightning-media-files/` holds
  re-fetchable files, never media from an encrypted room.

**SDK value encryption is not whole-file encryption.** `SqliteStoreConfig::key`
encrypts stored values through the SDK's store cipher; table names, schema,
row counts, timestamps and file size remain visible, and a missing cipher row
is created anew. SQLCipher encrypts database pages, including schema and
indexes, after its key pragma runs on every connection; it does not read or
rewrite SDK values. The two layers are recorded as different modes and must
never be treated as interchangeable. In particular:

- Never pass a SQLCipher key to the SDK value-cipher method and call the store
  protected by the other layer.
- Never apply the SDK `.key()` method to an existing plaintext database as
  migration.
- Never apply a SQLCipher key to a store whose marker records
  `sdk-values-v1`, or the reverse.

## 3. Account states

The table below is the single ordered decision procedure. Evaluate it from top to
bottom and stop at the first matching condition; later rows are not consulted.
The inputs are the protection marker, key-custody resolution, a read-only
classification of the recognized layout, and the actual store-open results. The
state is never derived from the Labs preference. The labels are design strings,
not shipped translations.

| Order | Computed state | UI label | Condition | Residual disclosure | Action |
|---|---|---|---|---|---|
| 1 | `NeedsInspection` | Storage needs inspection | Ownership classification is ambiguous or inconsistent, or a protected database cannot be opened while its required-key custody is valid: an unrecognized store set, both media locations without an authoritative marker, conflicting generation/mode records, a malformed marker beside data, multiple candidate roots, a read-only probe that cannot decide, `Present` custody with a failed open or wrong key id, `Corrupt`, or `Unsupported`. | Unknown. Nothing may be created, recreated, re-keyed, moved or cleaned until classified. | Preserve and inspect; restore the marker or key from a backup; no create, no cache clean, no key creation. |
| 2 | `Locked` | Locked | Ownership is recognized and at least one protected store exists, but its required key is unavailable: `Locked`, `Unreadable`, or `AbsentConfirmed` beside existing protected bytes. Applies even when a plaintext residual is also present. | The protected stores are unreadable, not missing. Any plaintext residual remains readable. No bytes were changed. A confirmed-absent key is not a missing account. | Unlock, or restore the key from a backup (Unlock with passphrase when a vault exists); never create a replacement key; recompute after. |
| 3 | `Protecting` | Protecting… | A protection or migration operation is in progress and the destination is not active. | The old or plaintext generation is still authoritative until activation. | Cancel before activation; keep the account in use. |
| 4 | `MigrationBlocked` | Protection cannot migrate this account | Ownership is recognized; at least one existing plaintext store needs migration, and the preflight, connection hook or provider is unavailable or failed; no protection operation is currently running. | Name every plaintext store that remains; all are unchanged. | Keep using the account; retry after an update; never sign in again. |
| 5 | `Unprotected` | Not protected | Ownership is recognized; no store is protected, and a key held by the insecure QSettings fallback or the portable file does not count. Includes a recognized pre-feature account whose protection marker is absent. Migration is not currently blocked and no protection operation is running. | All of this account's stores are readable by anyone who copies the directory. | Protect storage. |
| 6 | `PartialProtection` | Partly protected | Ownership is recognized; at least one store is protected and at least one residual is unprotected: an unprotected state/crypto/event-cache/media store, an active legacy plaintext media store, or search disabled with an old plaintext index. | Name every plaintext store and residual, including legacy media and search. | Protect storage, or finish cleanup. |
| 7 | `ProtectedWithPlaintextRollbackCopy` | Protected — old plaintext copy retained | All selected stores are protected and active; the only remaining plaintext is a retained sibling copy from an old generation or an interrupted migration. | The old plaintext bytes remain readable and must never resume network sends. | Finish cleanup. |
| 8 | `Protected` | Protected | All five store checks pass; no active legacy plaintext media exists, no sibling plaintext copy is retained, and search is either protected or disabled with no old plaintext index. | Unlocked process, OS, swap/crash, old backups and snapshots, exported files and metadata remain exposed. | Change passphrase; protection details. |

D8: no state, including `MigrationBlocked`, `Locked` or `NeedsInspection`, tells
the user to log in again. The account, device and queued work stay in place.

D10: a system without a secure keyring gets the passphrase vault route.
`Unprotected` and `Locked` both offer `Unlock with passphrase` when a vault
exists; `Unprotected` offers `Protect storage` (which creates the vault) when
none does. The UI recommends the OS keyring where one is available. A locked or
unavailable keyring is never shown as a missing account and never triggers
deletion.

### 3.1 Decision inputs and outcome order

| Term | Meaning in the ordered procedure |
|---|---|
| Ambiguous ownership or unopenable protected data | The recognized account identity or store set cannot be reconciled read-only, or a protected store cannot be opened with valid, corrupt or unsupported custody. This is rule 1, ahead of every key or state fact. |
| Locked custody | The protected stores exist but their keyring/vault is unavailable. This is rule 2, ahead of progress, migration and protection facts. |
| Ongoing protection | A protection or migration operation is writing a not-yet-active destination. This is rule 3. |
| Blocked migration | A recognized plaintext store needs migration and the reviewed route is unavailable or failed. This is rule 4, ahead of `Unprotected`. |
| Wholly unprotected | A recognized layout has no protected store. This is rule 5. |
| Mixed protection | At least one store is protected and at least one residual is plaintext. This is rule 6. |
| Retained rollback copy | Every selected store is protected, but an old plaintext sibling is retained. This is rule 7, immediately before full protection. |
| Full protection | All five checks pass and none of the residuals above exists. This is rule 8. |

**Custody resolutions for a required key.** A key is required when an existing
protected store needs it. Only `AbsentConfirmed` on a genuinely fresh store
permits creation; every other resolution is preserve-only, creates no key and
never triggers a re-login.

| Required-key custody | Meaning | First matching rule |
|---|---|---|
| `Present` | The key is available. If the protected database opens, continue with rules 3–8; if the open fails or the store's key id disagrees, rule 1 `NeedsInspection`. | 3–8 on success; 1 on a failed open |
| `AbsentConfirmed` | The provider answered that no key exists. On a genuinely fresh store this is the only creation case; beside existing protected bytes it is rule 2, never a reason to mint a replacement. | Fresh: creation permitted; existing bytes: 2 `Locked` |
| `Locked` | The keyring or vault is locked, so the key cannot be read. | 2 `Locked` |
| `Unreadable` | The provider failed to answer or the key bytes could not be read. | 2 `Locked` |
| `Corrupt` | The stored key bytes are malformed or fail their integrity check. | 1 `NeedsInspection` |
| `Unsupported` | The key type, provider or mode is not supported by this build. | 1 `NeedsInspection` |

### 3.2 Worked outcomes

| Situation | Order match | State and exact label | Action | Preservation and behaviour |
|---|---|---|---|---|
| Queued/unsent attachment in the legacy plaintext media DB, with a keyed media DB beside it | 6 | `PartialProtection` — "Partly protected" | "Protect storage, or finish cleanup" | Use the legacy store for the pinned rows so the upload can finish. The keyed store is preserved but not used for those rows; neither is deleted or re-keyed. After the pin clears the legacy store is idle and may be cleaned only under the reviewed retention/cleanup rules with disclosure. At `83f82652` a pin untouched for 7 days is deleted; rel-2 preserves it, and migration is not authorized on the baseline. |
| Disabled search with an old plaintext `lightning-search.sqlite3` present | 6 | `PartialProtection` — "Partly protected" | "Protect storage, or finish cleanup" | Preserve the index; do not silently delete it to claim `Protected`. Offer an explicit clear/reindex or the SQLCipher path, and name search as plaintext until then. |
| Disabled search with no old plaintext index | 8 | `Protected` — "Protected" | "Change passphrase; protection details" | The search check passes only with the UI saying search is disabled. If an old index appears later, recompute and drop to rule 6. |
| Recognized all-plaintext layout, no protection marker | 5 | `Unprotected` — "Not protected" | "Protect storage" | Preserve the existing session, every store and queued work. No key is created until the user starts protection. This is not `NeedsInspection`; the migration route is offered. |
| The same recognized all-plaintext layout after a failed preflight | 4 | `MigrationBlocked` — "Protection cannot migrate this account" | "Keep using the account; retry after an update. Never sign in again." | Preserve the existing session, every plaintext store and queued work. No key is created or recreated, and no cleanup, re-login, database recreation or key rotation runs. |
| Locked protected layout with a plaintext residual (for example protected state/crypto/event-cache, a pinned legacy plaintext media DB and a plaintext search index) | 2 | `Locked` — "Locked" | "Unlock, or Unlock with passphrase" | Preserve every protected store and the plaintext residual. The protected stores are unreadable but untouched; the residual remains readable and is not cleaned or re-keyed while locked. No key creation or recreation. Recompute after unlock; if the residual remains, the result is rule 6. |
| `AbsentConfirmed` key beside existing protected bytes | 2 | `Locked` — "Locked" | "Restore the key from a backup; do not create a new key; never sign in again." | Preserve the protected stores and any plaintext residual untouched. Do not mint a replacement key, recreate a database, clean a store or start a re-login. The account remains; it is not a missing account. Recompute only after a key restore or provider change. |
| `Corrupt` key for a required protected store | 1 | `NeedsInspection` — "Storage needs inspection" | "Preserve and inspect; restore the key from a backup; no create, no cache clean, no key creation." | Preserve the protected stores and any plaintext residual. Do not create or recreate a key, re-key, recreate a database, clean a store or start a re-login. The store cannot be opened until the key is restored or reviewed. |
| Protected database fails to open with valid `Present` custody | 1 | `NeedsInspection` — "Storage needs inspection" | "Preserve the store; retry read-only; restore from a backup; no create, no cache clean, no key creation." | Preserve the store and every sibling copy untouched. Do not recreate, delete, re-key or clean it, and do not start a re-login. A failed open is not evidence that the key or store is disposable. |
| Retained old generation after activation | 7 | `ProtectedWithPlaintextRollbackCopy` — "Protected — old plaintext copy retained" | "Finish cleanup" | Keep the old generation read-only and never send from it. Clean up only after validation and one successful restart; report remaining plaintext on failure. No automatic rollback after new writes. |
| All five checks pass with no residual | 8 | `Protected` — "Protected" | "Change passphrase; protection details" | No plaintext sibling, no active legacy media and no old search index. Unlocked process, OS, swap/crash, backups/snapshots, exported files and metadata remain the disclosed residuals. |

### 3.3 Downstream state acceptance checks

- The state test asserts exactly one outcome from the ordered procedure, plus
  the exact label, action and named residual. A table row or code path that
  produces two states for one input fails.
- Ambiguous ownership returns `NeedsInspection` even when the provider is locked
  or some stores would otherwise be protected. It performs no key creation,
  recreation, re-keying, move or cleanup.
- A locked protected layout with a plaintext residual returns `Locked`, not
  `PartialProtection` or `Protected`. Both the protected stores and the
  plaintext residual are preserved; no cleanup or key operation runs while
  locked.
- A recognized all-plaintext layout with no marker returns `Unprotected`, not
  `NeedsInspection` or `MigrationBlocked`. It preserves session, stores and
  queued work, and creates no key until the user starts protection.
- The same layout after a failed preflight returns `MigrationBlocked`, not
  `Unprotected`. It preserves session, stores and queued work, with no key
  creation, recreation, cleanup, re-login or device rotation.
- Mixed protection returns `PartialProtection` and names each plaintext store,
  including active legacy media and an old search index.
- A retained sibling plaintext copy returns
  `ProtectedWithPlaintextRollbackCopy`, never `Protected`; the old generation
  is read-only and never sends.
- Full protection returns `Protected` only when all five checks pass and no
  residual from rules 1–7 exists. Disabled search counts only with no old
  plaintext index.
- All six custody resolutions map to exactly one rule: `Present` proceeds on a
  successful open, `AbsentConfirmed` creates only on a genuinely fresh store,
  `AbsentConfirmed` beside existing protected bytes plus `Locked`/`Unreadable`
  return `Locked`, and `Corrupt`/`Unsupported` plus a failed open with `Present`
  return `NeedsInspection`.
- An `AbsentConfirmed` key beside existing protected bytes is preserve-only: the
  test asserts no key write, no database recreation, no cleanup and no re-login,
  and that the account remains listed.
- A `Corrupt` or `Unsupported` key and a protected database that fails to open
  with valid custody are preserve-only: no automatic provisioning, no key
  creation or re-keying, no cleanup and no re-login.
- Mutation cases must fail when a custody resolution is misrouted: treating an
  absent key beside protected bytes as fresh must not create; treating a corrupt
  key or failed open as `Unprotected` must not expose or delete the store.
- Mutation cases must fail when the order changes: swapping rules 4 and 5 must
  break the failed-preflight case; moving rule 2 after rule 6 must break the
  locked-plus-residual case; and removing the preservation prerequisite must
  fail the legacy-media case rather than silently delete the only attachment
  copy.

## 4. Key custody and marker

### 4.1 Key kinds

`StoreKeyKind = State | EventCache | Crypto | Media | Search`. Each kind has an
independent 32-byte cryptographically random key and a stable secret name.
`Media` keeps the existing `mediaStoreKey` bytes; changing the provider or
account directory must not rotate it.

`KeyCustody` resolves exactly one of `Present`, `AbsentConfirmed`, `Locked`,
`Unreadable`, `Corrupt` or `Unsupported`. Only `AbsentConfirmed` on a genuinely
fresh store permits creation. A newly created key is written, read back and
validated before any database is created; a key that was not kept cannot
encrypt a store nothing can open at the next start. Existing code already
distinguishes absent, unreadable and a confirmed write in
`src/matrix/MediaStoreKey.cpp:read/resolve`; those distinctions are preserved
and extended, not collapsed.

For a required key (an existing protected store needs it), the six resolutions
feed the ordered procedure in section 3: `Present` continues to rules 3–8 when
the store opens and is rule 1 on a failed open or key-id mismatch;
`AbsentConfirmed` is creation only on a genuinely fresh store and rule 2
`Locked` beside existing protected bytes; `Locked` and `Unreadable` are rule 2;
`Corrupt` and `Unsupported` are rule 1. None of the non-fresh resolutions may
mint, replace or re-key a key, recreate a database, clean a store or trigger a
re-login. A failed open with valid custody is preserve-only inspection, never a
reason to provision.

### 4.2 Providers

- Default: the platform keyring already used by `SecretStore::createDefault` —
  libsecret/Secret Service on Linux, Windows Credential Manager, macOS
  Keychain.
- Keyringless: an explicit **Unlock with passphrase** vault. Candidate
  implementation is the maintained `age` Rust library at `0.12.1` in native
  passphrase mode (`age::scrypt`), streaming API, plugins and SSH identities
  disabled. The dependency card pins the exact release, source/lock hashes and
  licence before coding; nothing here installs it.
- Forbidden as protected custody: `PortableSecretStore` (key beside the
  ciphertext) and `InsecureFallbackSecretStore` (plaintext QSettings). They may
  keep serving their current compatibility role, but a store whose only key is
  there is not `Protected`.

The vault is one authenticated age file holding a versioned allow-listed
account-secret document: the account's store keys and any token/refresh
credentials moved from the existing insecure backend. Its filename uses the
recorded opaque account storage identifier. The document binds the account
record id, homeserver, user id, device id and key ids; a vault copied to another
account fails the binding. Never leave a protected store's unlock key next to it
in an unencrypted file. A locked vault does not make the account disappear.

Bounds: one passphrase operation at a time, off the GUI thread; 4 MiB maximum
vault document; reject an attacker-supplied work factor before derivation;
target 256 MiB peak scratch and 2 seconds on the declared minimum machine, or
report the measured overrun for review rather than silently weakening the
default. No automatic unlock from a saved plaintext passphrase.

Changing a passphrase rewraps the same document; it never rotates Matrix
identities or database keys. Keyring-to-vault and vault-to-keyring migration
writes the destination, reads it back, validates every binding and key, and only
then records the new provider. Failure keeps the original provider and data; a
pending provider migration survives restart and never deletes the only readable
credentials.

### 4.3 Marker

`lightning-store-protection.json`, schema version 1, contains only
`account_record_id`, `active_generation`, `layout_version`, and per store
`{mode, key_id}`. Modes are `plain`, `sdk-values-v1` or `sqlcipher-v4-v1`;
media keeps `sdk-values-v1`. Key ids are fixed domain-separated fingerprints,
never keys or raw account ids (the same shape as
`rust/src/mediastore.rs:key_id`). No absolute paths are stored; generation
directories are validated relative to the recorded account root. Unknown
version/mode combinations are refused without writes.

The marker is routing metadata, not proof of authenticity. A missing marker is
not by itself a reason to inspect or repair. The read-only classifier recognizes
a pre-feature account from the recorded account identity, the known plaintext
store set and one media location consistent with the recorded layout. That
account is `Unprotected` (or `MigrationBlocked` when migration is unavailable):
its existing session, stores and queued work are preserved, no key is created,
no database is recreated and no cleanup runs. `NeedsInspection` is reserved for
ownership that is genuinely ambiguous or inconsistent — an unrecognized store
set, both media locations without an authoritative marker, conflicting
generation/mode records, a malformed marker beside data, or multiple candidate
roots. In either case, no wrong key, absent key, unsupported mode or malformed
marker is allowed to create, recreate or delete a store. No retry path calls
cache cleanup before classifying ownership. The fresh-account path writes and
confirms keys before creating any protected database.

Search protection is decided per handle, not by the SDK store marker, whose
search record stays plain. `applySearchStoreKey` classifies the account from
the protection plan and marker, creates the Search secret only for a proven
fresh owner (a confirmed miss plus an available secure store), reads it
otherwise, and `decideSearchKey` admits plaintext only for an unprotected
account with a confirmed miss; a protected account without a usable key is
locked. The bridge stores plain, keyed or locked access before the first
search. A keyed open stages the encrypted rebuild beside the plaintext
projection, validates it and activates it by rename with the plaintext kept
as a backup until activation; without an SDK source the rebuild stays
pending and the plaintext index is not converted. Interrupted rebuilds are
recovered on the next open and their state is persisted for the UI. Search
statistics report the established protection and rebuild state; the SDK
account state stays partial rather than claiming full protection.

### 4.4 No secret-bearing QML state

Keys, tokens and decrypted credentials stay in the C++/Rust secret holders. QML
may own a masked passphrase field for one operation, as the existing room-key
export does, and clears it after submit or cancel. QML receives no derived key,
token or decrypted credential object, and no secret is bound to a persistent
setting, report or model property. There is one canonical account-root mapping:
`matrix::app_data::AccountIdentity` and its recorded `storeSlug`/`accountRoot`,
read by open, restore, logout, reset, removal and the orphan check. A store path
is never re-derived from a typed login name.

## 5. Store modes

**Fresh accounts.** A fresh account means no database, sidecar, pending
migration or prior recorded store ownership at that location. State, crypto and
event cache are opened with the documented `SqliteStoreConfig::key`,
independently per store; media retains its existing cipher; search uses the
reviewed SQLCipher path. The Labs preference selects the requested protection,
and the per-account computed state reports what actually happened.

**Existing accounts.** Whole-database SQLCipher copy (section 7), preserving
the native value-cipher mode: state, crypto and event cache remain without an
SDK value cipher because they were plaintext; media keeps its SDK value cipher;
search moves from plain SQLite to SQLCipher. No existing plaintext value-cipher
database is switched on in place.

## 6. Search: SQLCipher contract and resource gate

Search is the `rust/src/localsearch.rs` FTS5 trigram index. It uses one SQLite
provider across `rusqlite` and the SDK dependencies; `cargo tree -e features`,
package linkage and offline source manifests must agree. Two incompatible
`libsqlite3-sys` providers, or a second SQLite in a package, fail the gate.

A/B benchmark on the same runner and flags, with 100,000 messages, 100 rooms,
trigram mixed scripts, index creation, 100 queries, prune/redaction, reopen and
concurrent read/write. Capture warm/cold runs, p50/p95 wall time, CPU time, peak
RSS, database/WAL bytes and package bytes. Proposed gates, reviewable and not
measurements:

- p95 query/reopen no more than 1.5× the unencrypted baseline plus 20 ms for
  tiny baselines;
- indexing CPU no more than 1.5×;
- steady peak RSS increase no more than max(32 MiB, 20%);
- no growing idle allocation over 30 minutes;
- native package delta no more than 15 MiB.

A failing gate means investigate/tune once with evidence or leave the feature
blocked. It never means silently relaxing the gate or declaring the plaintext
index protected.

### 6.1 Provider decision (PJ-EHM-08)

**Choice.** One SQLite provider: `libsqlite3-sys 0.35.0` built as SQLCipher
4.6.1 (community) on SQLite 3.46.1, with OpenSSL linked statically from
`openssl-src 300.6.1+3.6.3`. It is selected by the default-on `sqlcipher` crate
feature, which enables `rusqlite/bundled-sqlcipher-vendored-openssl`:

| Crate | Version | Lock checksum | Licence |
|---|---|---|---|
| `libsqlite3-sys` | 0.35.0 | `133c182a6a2c87864fe97778797e46c7e999672690dc9fa3ee8e241aa4a9c13f` | MIT |
| `rusqlite` | 0.37.0 | `165ca6e57b20e1351573e3729b958bc62f0e48025386970b6e4d29e7a7e71f3f` | MIT |
| SQLCipher amalgamation (inside `libsqlite3-sys`) | 4.6.1 community on SQLite 3.46.1 | same crate | BSD-style (Zetetic); SQLite public domain |
| `openssl-sys` | 0.9.118 | `19c413d6ec9ebaf5e1c829d355cb3e9f783778d700f135be0921d52fce3c60ae` | MIT |
| `openssl-src` | 300.6.1+3.6.3 | `46eb8fb9fb3b61ce1c0f8a026c4c1a0714d3a9e138e7fbde78753ce2babc3846` | MIT/Apache-2.0; OpenSSL 3.6.3 Apache-2.0 |

`libsqlite3-sys 0.35.0` is the version `rusqlite 0.37.0` and
`matrix-sdk-sqlite 0.18.0` already resolve; a newer `libsqlite3-sys` would
require a newer `rusqlite` and therefore a different SDK, which this card does
not authorize. The vendored OpenSSL avoids a runtime `libcrypto` dependency and
keeps the C++ link line unchanged.

**Link graph.** `matrix-client-rust` and `matrix-sdk-sqlite 0.18.0` both depend
on `rusqlite 0.37.0`; Cargo unifies their features onto one
`libsqlite3-sys 0.35.0`. `matrix-sdk` still enables `bundled-sqlite`
(`rusqlite/bundled`), the `sqlcipher` feature adds `bundled-sqlcipher` and
`bundled-sqlcipher-vendored-openssl`, and Cargo builds that crate once with the
union. `libsqlite3-sys` then compiles `sqlcipher/sqlite3.c` with
`SQLITE_HAS_CODEC`, `SQLITE_ENABLE_FTS5` and `SQLITE_TEMP_STORE=2`, and links
the static OpenSSL built by `openssl-src`. `CMakeLists.txt` still finds no
system SQLite.

**Rejected alternatives.**

- `bundled-sqlcipher` with the host OpenSSL: adds a runtime `libcrypto`
  dependency and a final C++ link flag; the package would have to ship or
  resolve OpenSSL on every lane. **Windows is the exception**: its package
  already ships and links the MinGW `libcrypto` DLL, and a vendored copy
  collided with that import library at link time and embedded build-tree
  `OPENSSLDIR`/`ENGINESDIR` paths, so Windows builds `sqlcipher` without the
  `vendored-openssl` feature (`cmake/ThirdPartyDeepFilterNet.cmake`).
- A second `libsqlite3-sys` version or a second SQLite in the package: two
  providers in one process, the failure the acceptance criteria exclude.
- Upgrading `rusqlite`/the SDK to reach a newer SQLCipher: an unrelated
  dependency upgrade, outside this card.
- Applying `SqliteStoreConfig::key` or SQLCipher `PRAGMA key` to an existing
  plaintext SDK database: not migration; the provider can only open an existing
  plaintext file unkeyed. A keyed open of plaintext bytes must fail without
  rewriting them.
- SDK value encryption as a substitute: it is a different layer; section 2
  keeps the modes distinct.

**Evidence.** The Linux x86-64 runner (NixOS, matrix-sdk 0.18.0) passes
`localsearch::sqlcipher_spike`:

- `sqlcipher_is_the_linked_sqlite_provider` reads `PRAGMA cipher_version`
  (`4.6.1 community`), `PRAGMA cipher_provider` (`openssl`),
  `sqlite_version()` (`3.46.1`) and `sqlite_compileoption_used('ENABLE_FTS5')`
  from the linked library, so the test binds the binary, not Cargo metadata.
- `an_existing_plain_sdk_database_still_opens_unkeyed` writes through the SDK
  state store and reads the saved value after reopening it unkeyed;
  `a_plain_search_index_still_opens_unkeyed` does the same for the real
  `SearchIndex` file. Both keep the `SQLite format 3` header.
- `a_key_cannot_convert_an_existing_plain_database_in_place` proves a keyed
  open of plaintext bytes fails and leaves the bytes unchanged.
- `a_keyed_index_runs_the_trigram_schema_and_refuses_the_wrong_key` opens a
  keyed connection before the first schema query, runs the real
  `ensure_schema`/`upsert`/redaction path in WAL, searches Unicode trigram text,
  finds no plaintext marker in the main file or WAL, reopens with the correct
  key, and rejects a wrong key without modifying the file.

The package byte delta and the packaged build smoke in section 6.2 are
historical records at `1956c79d`/`e66a4040` from a seeded `searchStoreKey`
test fixture, not the production key-creation path and not measurements of
the current SHA. The focused runner does not execute the Windows or macOS
package lanes.

**Platform status.** Linux x86-64 is proved by the runner above. Windows and
macOS remain **blocked** for a package claim: the vendored OpenSSL path is
expected to compile with MSVC and Apple clang, but neither lane was built, so
neither may be reported as supported. An untested lane stays blocked for
migration availability.

**Feature off.** Without `sqlcipher`, the crate builds the unchanged plain
bundled SQLite amalgamation. The two unkeyed cases in
`localsearch::sqlcipher_spike` exercise it, and the keyed cases are bypassed. The default
set enables `sqlcipher`; disabling it is the escape hatch if a lane cannot build
the vendored crypto. The plain configuration is not a second provider: it is
the same single `libsqlite3-sys` crate with the SQLCipher feature set removed.

### 6.2 Measured resource and package gate (PJ-EHM-18)

Source SHA `7b5287f0` (branch `oc/pj-ehm-18`), pipeline `3180487694`,
gitlab.com `saas-linux-2xlarge-amd64` runner (NixOS), job test-rust
`18843325939`. The Rust code measured here is unchanged by the follow-up
C++ test fix. Build:
`cmake -S . -B build-test -G Ninja -DENABLE_RUST_SDK_BACKEND=ON
-DCMAKE_CXX_FLAGS=-g0 -DCMAKE_C_FLAGS=-g0
-DCMAKE_EXE_LINKER_FLAGS=-Wl,--strip-debug -DCMAKE_JOB_POOLS=lk=12
-DCMAKE_JOB_POOL_LINK=lk`,
`cargo test --manifest-path rust/Cargo.toml -j32 -- --ignored
search_resource_gate --nocapture`, `CARGO_INCREMENTAL=0`, sccache/ccache and
a pull-only cargo cache. Fixture: 100,000 messages, 100 rooms, six scripts,
100 trigram queries per phase, room deletion, redaction, `prune()` under the
cap, reopen, a concurrent reader/writer and 30 one-second idle samples per
mode. Cold is the first build after the directory is created; warm is the same
rows rebuilt in the same process after the directory is deleted and recreated;
neither is an incremental update. The 100 individual query durations per phase
are retained; the seven reopen observations and 30 idle observations per mode
are represented by aggregate statistics, not individual samples. Index
creation wall time and indexing CPU are single-sample indicators, not
distributions. No exclusion was reported. Recorded values:
`tests/fixtures/store-encryption/search-resource-gate-7b5287f0.json`.

| Metric | Plain | SQLCipher | Ratio or delta |
|---|---:|---:|---:|
| Index creation, cold (wall, 1 sample) | 29,882 ms | 29,953 ms | 1.00× |
| Index creation, warm (wall, 1 sample) | 28,533 ms | 30,204 ms | 1.06× |
| Indexing CPU, cold (1 sample) | 27,580 ms | 29,300 ms | 1.06× |
| Indexing CPU, warm (1 sample) | 27,940 ms | 29,510 ms | 1.06× |
| Peak RSS, cold | 83,693,568 B | 89,587,712 B | +5.62 MiB (+7.0%) |
| Peak RSS, warm | 93,913,088 B | 93,913,088 B | 0 |
| Query cold p50 / p95, 100 samples | 64.5 / 105.5 ms | 117.5 / 159.4 ms | p50 1.82×, p95 1.51× |
| Query warm p50 / p95, 100 samples | 63.5 / 104.8 ms | 116.9 / 159.7 ms | p50 1.84×, p95 1.52× |
| Reopen p50, 7 samples | 1.156 ms | 1.481 ms | 1.28× |
| Reopen p95, 7 samples | 1.197 ms | 1.496 ms | 1.25× |
| First search after reopen p95 | 105.8 ms | 159.4 ms | 1.51× |
| Database bytes | 57,106,432 | 61,251,584 | +4.15 MB (+7.3%) |
| WAL bytes during bulk load | 57,511,112 | 61,680,552 | +4.17 MB |
| Post-workload rows / WAL | 101,000 / 0 | 101,000 / 0 | equal after deletion and concurrent write |
| Idle RSS, 30 s in-process, 30 samples | 0 | 0 | within 4 MiB |

Gates from section 6, applied to those paired samples:

| Gate | Limit | Measured | Result |
|---|---|---|---|
| Query p95, cold (1 sample build context; 100 samples) | 1.5× matching plain phase + 20 ms (178.3 ms) | 159.4 ms | pass |
| Query p95, warm (100 samples) | 1.5× matching plain phase + 20 ms (177.2 ms) | 159.7 ms | pass |
| Reopen p95 (7 samples) | 1.5× plain + 20 ms (21.80 ms) | 1.50 ms | pass |
| Indexing CPU, cold (single sample) | 1.5× plain (41.37 s) | 29.30 s | pass |
| Indexing CPU, warm (single sample) | 1.5× plain (41.91 s) | 29.51 s | pass |
| Peak RSS increase, cold (single sample) | max(32 MiB, 20%) (117.2 MB total) | +5.62 MiB (89.59 MB total) | pass |
| Peak RSS increase, warm (single sample) | max(32 MiB, 20%) (127.5 MB total) | 0 (93.91 MB total) | pass |
| Idle RSS, 30 s in-process (30 samples) | no growth over 4 MiB | 0 plain, 0 keyed | pass |
| Idle RSS, packaged flatpak, 30 min (historical, `1956c79d`) | no growing allocation | 504,544 → 506,632 KiB (+2.04 MiB, 0.41%) | historical, not this SHA |
| Native package delta (historical, `1956c79d`) | 15 MiB | +23,672 B (0.023 MiB) | historical, not this SHA |

The earlier `search-resource-gate-0694ee72.json` and
`search-resource-gate-5dc8c404.json` are retained as historical records. They
are not used for this gate.

The historical flatpak gate compared two artifacts from the same lane: the default build
at `1956c79d` (57,648,440 B) and a plain-provider build at `e66a4040`
(`default = ["deepfilternet"]`, 57,624,768 B). The installed binary delta is
41,344 B. The default binary contains `PRAGMA cipher_version`; the baseline does
not. Qt 6.11.2, GStreamer 1.26.11, runtime `org.kde.Platform/x86_64/6.11`.

Historical packaged checks on the `1956c79d` flatpak with a private Secret
Service (a test fixture with a seeded `searchStoreKey`, not the production
key-creation path and not integrated evidence for this SHA):

- Correct key: the seeded `searchStoreKey` made the existing plaintext index
  rebuild as SQLCipher; the main file has no `SQLite format 3` header and the
  search dialog uses the Indexed tab.
- Wrong key: search reported "The search could not be completed", the log
  showed SQLCipher HMAC failures and `the search index could not be opened with
  its key`, and the database sha256 stayed
  `9c7d850e7df73e15377feffdf491537a1ea02b08f8044d985c906c486bcfc451` with no
  new WAL.
- Existing unencrypted SDK account: the first launch created the plaintext
  state/crypto/event-cache/media stores; a restart restored the account and its
  rooms without a login form.
- GUI: search while scrolling the room list and a room produced no GUI stall
  above the 250 ms tracer threshold after startup. Startup itself recorded
  stalls of 452 ms, 894 ms (`rust-poll-drain`) and 326 ms.

Windows, macOS, and the Debian/Ubuntu/RPM/AppImage/snap lanes are **NOT
TESTED** for this measurement and stay blocked for protected-storage
availability. These numbers apply only to the SHA and runner above. Package
linkage, packaged restore/key-refusal and the 30-minute packaged idle gate
were not run on this SHA and stay NOT TESTED; the production key-creation
path is covered by the fresh-protected-account test in the suite, not by a
packaged run. Protected-search availability remains blocked until the
package gates are verified.


## 7. Existing-store migration: journal, copy, verification and activation implemented; live driver not wired

The route is whole-database encryption with identical SDK rows and schema,
using SQLCipher's documented plaintext-to-encrypted copy inside a schema-agnostic
adapter. The pinned crate extension now proves that the required connection hook
can be narrow, typed and tested. The migration transaction now exists in
`rust/src/storemigrate.rs` (journal, quiesce admission, adapter copy,
offline verification, activation, inventoried cleanup) with the Privacy UI
state machine in `StoreProtectionController`, but the production driver that
would run it from the dialog is not wired yet: the dialog's backend reports
`driver_unavailable` instead of moving a journal. Until that driver lands
and is live-tested on packaged builds, no migrated account exists in the
field and section 7.4 records only the deterministic rehearsal.

### 7.1 Connection-key hook

**Choice.** `rust/patched/matrix-sdk-sqlite-0.18.0-lightning/` is crates.io
`matrix-sdk-sqlite` 0.18.0 (SHA-256
`a49133429271005745f8d5a05362d2ba6567274777250236799927ca30dc0670`,
Apache-2.0) plus two additive changes. `SqliteStoreConfig::connection_key`
stores a typed `ConnectionKey`; `connection::Manager::create` applies it with
`PRAGMA key` before the connection's first schema query, and every store retains
the key for `reopen_connections`, so pooled, recycled and reopened connections
are all covered for state, crypto, event cache and media.

The connection key is separate from `SqliteStoreConfig::key`/`passphrase`, which
keep encrypting individual SDK values. `matrix-sdk` 0.18.0 already exposes
`ClientBuilder::sqlite_store_with_config_and_cache_path(SqliteStoreConfig, _)`,
so the opt-in reaches every store without patching `matrix-sdk`.

The initializer verifies `PRAGMA cipher_version` after the key and refuses to
run when the linked SQLite is not SQLCipher, so a missing provider cannot fall
through to a plaintext database. A wrong or missing key fails at the first
schema query and leaves the file bytes unchanged; a keyed open cannot convert a
plaintext database in place. `reopen_connections` receives the retained key
rather than rebuilding a keyless `Manager::new`.

### 7.2 Generic copy adapter

`migration::copy_plain_database_to_encrypted(source, destination, key)` copies a
closed plaintext file through SQLCipher's `sqlcipher_export`, without reading or
writing any SDK table by name. It:

- refuses a missing source, an existing destination (including a dangling
  symlink), and a source with a non-empty `-wal` (an open main file alone is
  never copied);
- atomically reserves the destination with `create_new` (owner-only on Unix)
  before exporting, so only the invocation that created the output may clean
  it; an existing entry is preserved untouched;
- copies `page_size` and `auto_vacuum` before the export and `user_version` /
  `application_id` after it, because `sqlcipher_export` does not carry them;
- reopens the finished file with the key and checks `PRAGMA integrity_check`,
  the metadata and the absence of a plaintext SQLite header;
- deletes only the partial destination it reserved on failure.

The adapter is generic: it accepts any plaintext SQLite file and makes no claim
about the rows, so it does not become a crypto-store copy or a serializer.

### 7.3 Evidence and limits

`rust/src/store_hook_spike.rs` runs on the Linux x86-64 runner and asserts:
every pooled connection and a close/reopen are keyed; a 16-way concurrent read
over an 8-connection pool succeeds; wrong and missing keys fail without changing
the file; one unkeyed pool connection fails deterministically; a keyed open of
plaintext is refused; the copy refuses an open WAL, preserves metadata and
integrity, leaves no plaintext marker, refuses a dangling destination symlink
and cleans only an output it reserved.

The SDK preservation fixture seeds and then observes, through public SDK APIs
only (no crypto table access, no pickle serialization):

- a nonempty custom crypto-store value;
- a persisted Olm session to a peer `OlmMachine`; after the copy the restored
  machine reuses the same session id to encrypt again, so a replacement
  session is detected;
- cross-signing private keys and their exported secret seeds;
- a tracked user and its persisted device (curve key);
- a Megolm room-key session;
- a real queued attachment upload: the media-upload transaction id, the
  dependent `FinishUpload` link to the event transaction id, the cached media
  key, and the cached bytes.

The destination client is opened offline from the copied keyed stores with the
same session and no sync, upload or request loop. `check_preserved` compares
every category and `omitting_each_preserved_category_is_detected` mutates each
one in turn to prove the fixture assertions are not vacuous. The fixture is the
gate for dependent migration cards: they remain blocked until this proof passes
and the patch is reviewed. The SDK value cipher is tested independently of the
connection key, including rejection of a wrong value key.

**Limits.** Linux x86-64 is proved; Windows and macOS package lanes remain
blocked as in section 6.1. The search index is the separate `rusqlite` path from
section 6, not this SDK hook. No real account is migrated, no migration journal
or activation pointer exists, and no live restart is exercised by this card.
The remaining migration transaction below is not implemented.

**Rejected alternatives.** A generic `CryptoStore`-trait copy is still rejected:
the trait exposes `get_sessions(sender_key)` and `get_custom_value(key)` without
complete namespace enumerators. Applying `SqliteStoreConfig::key` to an existing
plaintext SDK database encrypts values only and cannot rewrite the file. Patching
`matrix-sdk` itself is unnecessary because its builder already accepts
`SqliteStoreConfig`. No schema surgery, SQL against individual crypto tables,
pickle edits or partial trait copy is introduced.

**Prohibited in Lightning at every stage:**

- no schema surgery, SQL against individual crypto tables, custom serialization
  of cryptographic objects, direct pickle edits, or partial `CryptoStore`-trait
  copy;
- no connection initialization that can be bypassed by a pool recycle or a
  reopen;
- no fallback that opens, recreates or deletes a store when the hook, key or
  provider is unavailable;
- no automatic re-login, database recreation, key rotation or new Matrix device
  to escape a failed migration.

If a later platform cannot build or review the hook, that platform stays
`MigrationBlocked` with concrete evidence. The account remains usable, and the
failure does not become data loss, a forced re-login or a permanent product
deferral. Until the migration transaction and its live restart are implemented
and approved, the product reports `MigrationBlocked` rather than claiming
protection.

**Migration transaction (when unblocked).**

1. **Preservation prerequisite, before any preflight.** The build must not run
   account retention, key-mismatch or layout-migration cleanup that can delete,
   re-key or move a copy of user data. At `83f82652`,
   `mediastore::prepare` deletes an idle, abandoned (pinned but untouched for
   7 days), damaged or lone-sidecar legacy plaintext media store and wipes a
   keyed media store on a key mismatch or missing key id; `cachelayout`'s
   media-store move removes the cache copy and renames the root copy when both
   exist. Either the rel-2/rel-3 preservation behaviour (`c48e2a34`) or an
   equivalent account-scoped preservation mode must be in force and proved by
   tests before migration preflight. Migration is not authorized on the
   `83f82652` cleanup behaviour.
2. Quiesce the account's call, export/import, send/upload and UI operation
   owners through their existing lifecycle contracts; do not silently cancel a
   call. Pause new work; in-flight sends settle or show indeterminate before the
   snapshot. Preserve local-echo transaction ids and upload jobs.
3. Acquire the existing exclusive profile/account store lock and prove
   `StoreProbe` release. A timeout aborts before copying.
4. **Read-only classification probe.** Classify the recognized layout and both
   generations without mutating either: no `cachelayout::prepare`/`migrate`
   (its `resolve` caller records placement and the migration path moves
   directories), no `mediastore::prepare`/`clean`, no key creation, no marker
   write, no rename, and no SQLite open that can write (the baseline
   `legacy_state` opens `READ_WRITE`, so it is not a probe). Read file metadata
   and SQLite read-only. Record: recognized pre-feature vs ambiguous ownership;
   legacy media `Pending`/`Abandoned`/`Idle`/`Damaged`/`Leftovers`; keyed media
   `Matches`/`Differs`/`Unmarked`/`Unreadable`; both media locations; marker
   present/absent/malformed; search plain/protected; sibling plaintext
   generations. Ambiguous or inconsistent ownership is `NeedsInspection`;
   unavailable migration is `MigrationBlocked`. In both cases the existing
   session and stores are preserved and nothing is created, recreated,
   re-keyed or cleaned.
5. Preflight keys, provider/account binding, free space and same-filesystem
   staging. The estimate is advisory; every write still handles ENOSPC. Never
   remove a store file to make room.
6. Copy the whole account store set into a new generation with the reviewed
   adapter, preserving each store's value-cipher mode and the media key. Do not
   toggle the SDK value cipher on old plaintext values. Checkpoint/close every
   WAL through supported connection handling; copying an open main database
   alone is forbidden.
7. Verify the destination offline with the same user/device identity: account
   and cross-signing identity, secrets, selected decryptions, session behaviour,
   room state, pending transaction ids and attachment digests, plus generic
   integrity/schema checks as supporting evidence only. No sync, upload or
   request loop during verification.
8. Journal `Planned → Copied → Verified → Activated → CleanupPending → Complete`,
   recording only relative generation identifiers, public fingerprints and
   phase, flushed to file and parent. One durable `active_generation` pointer
   activates all stores together; never rename state/crypto/event stores into a
   mixed generation.
9. Before activation, cancellation or crash uses the old generation. After
   activation, the old generation is read-only rollback material and must never
   resume network sends. Automatic rollback after new writes is forbidden.
   Failure after activation opens the new generation in maintenance/recovery,
   not a sign-out and not stale data.
10. Original plaintext bytes are retained until destination validation and one
    successful restart, then offered for explicit cleanup. While retained, the
    state is `ProtectedWithPlaintextRollbackCopy`. Cleanup failure reports the
    remaining plaintext. No secure erase.

### 7.4 Migration rehearsal evidence (PJ-EHM-25)

Deterministic, no-network rehearsal (`custody` chain tests): a two-device
encrypted fixture with a queued offline attachment is quiesced, copied
through the adapter into `gen-2`, verified offline (identity, cross-signing,
session fingerprints, queue transaction IDs and attachment digests all
compared), activated, reopened through the normal store open path with the
file keys delivered after the fact, and the inventoried legacy files are
then removed with the journal reaching `Complete`. Reopening without the
delivered keys, or with a wrong file key, refuses.

Integrated storage-tree sentinel sweep
(`storemigrate::tests::the_storage_tree_sentinel_sweep_leaves_only_the_documented_media_copy`):
after legacy cleanup the account-root sweep leaves exactly the documented
plaintext media copy, and after the non-legacy retired generation is removed
it is empty. Green at `6828bf8a74600a136482b834f4b03086c2474f92`, pipeline
`3188465379` (cargo `storemigrate` 27 passed, 0 failed, 0 ignored; ctest
`store-migration|store-protection` 5/5). This changes no NOT TESTED row and
enables no Protected claim.

Still **NOT TESTED** live: a packaged build migrating a real account on a
real homeserver (OS-keyring and keyringless-vault routes), exactly-once
delivery of the queued attachment after reconnect, and restart unlock on a
real desktop session. No live row is claimed by the rehearsal above.

## 8. Persistent store inventory

Every row comes from the storage chain's ownership inventory (rel-1
established it; `c48e2a34` is the snapshot above). "Only copy" means the data
can exist nowhere else. All rows exist on every supported desktop lane (section
9); the migration/SQLCipher pieces remain gated per platform. Pre-send voice
scratch is split out of the generic scratch row because it can be the only copy
before the send queue takes it.

| Store / path | Creator | Key owner | Mode now | Target mode | Cleanup route(s) | Only copy | Account removal | Source anchor |
|---|---|---|---|---|---|---|---|---|
| `matrix-sdk-state.sqlite3` (+`-wal`, `-shm`), including `send_queue_events` and `dependent_send_queue_events` | matrix-sdk-sqlite through `mediastore::open_account_stores` | none now; `StoreKeyKind::State` after PJ-EHM-02 | plain (no store cipher) | `sdk-values-v1` fresh / `sqlcipher-v4-v1` migrated | SDK close only; no periodic delete | yes: unsent request content and queue metadata, but no attachment bytes | yes | `rust/src/mediastore.rs:open_account_stores_with` |
| `matrix-sdk-crypto.sqlite3` (+`-wal`, `-shm`) | matrix-sdk-sqlite through `mediastore::open_account_stores` | none now; `StoreKeyKind::Crypto` after PJ-EHM-02 | plain | `sdk-values-v1` fresh / `sqlcipher-v4-v1` migrated | SDK close only; no periodic delete | yes: Olm account and Megolm sessions cannot be fetched again | yes | `rust/src/mediastore.rs:open_account_stores_with` |
| `cache/` and `cache/CACHEDIR.TAG` | `cachelayout::create_cache_dir` | none | plain directory tag | unchanged | A tag-aware backup/cleaner may delete the tree; `cachelayout` removes it only when a failed migration left it empty. At the baseline the media store is under `cache/` for split installs; rel-3 moves it outside, so a tag-aware cleaner must not assume the whole tree is disposable | mixed at baseline: the media store beneath it can hold the only copy of an unuploaded attachment; after rel-3 it holds only cache data and re-fetchable kept media files | yes | `rust/src/cachelayout.rs:create_cache_dir` |
| `cache/matrix-sdk-event-cache.sqlite3` (+`-wal`, `-shm`, `-journal`) | matrix-sdk-sqlite, placed by `cachelayout` | none now; `StoreKeyKind::EventCache` after PJ-EHM-02 | plain | `sdk-values-v1` fresh / `sqlcipher-v4-v1` migrated | `cachelayout::migrate_event_cache` drops damaged/stale copies; SDK event-cache clear; account removal. Older/unsplit installs keep it at the store root until that migration | no: refetched from the homeserver (encrypted rooms need the crypto store) | yes | `rust/src/cachelayout.rs:migrate_event_cache` |
| `lightning-media-store/`: `matrix-sdk-media.sqlite3` (+`-wal`, `-shm`) and `lightning-key-id`. At the baseline, and on installs migrated by older builds, it lives at `cache/lightning-media-store/`; rel-3 moves it to the account-store root under `durable-media-v2`. | `mediastore::ensure_marked` and matrix-sdk-sqlite | the C++ `mediaStoreKey` secret (32 bytes, per account), handed over by `mx_rust_set_media_store_key`; `StoreKeyKind::Media` keeps those bytes | `sdk-values-v1` | `sdk-values-v1` | At `c48e2a34`: SDK `clean()` under the retention policy (pinned rows survive); preserved in place when the key is missing, unreadable or belongs to another key; account removal. `cachelayout::migrate_media_out_of_cache` moves only when the destination is absent and preserves both on an ambiguous layout. At `83f82652`: a keyed store whose key differs or is unmarked is wiped, and the old plaintext store is deleted unless a fresh pin keeps it; migration is not authorized on that behaviour (section 8.0) | **mixed**: yes for an attachment the send queue has not uploaded, no for received media | yes | `rust/src/cachelayout.rs:migrate_media_out_of_cache`, `rust/src/mediastore.rs:prepare`, `src/matrix/MediaStoreKey.cpp:resolve` |
| `cache/lightning-media-files/` | `mediafiles::write` | none (plaintext; never from an encrypted room) | plain | plain | `mediafiles::trim` on every open (60 days unused, 1 GiB total); `rooms::clear_kept_media` through `mediafiles::clear`; account removal | no: refetched from the homeserver | yes | `rust/src/mediafiles.rs:write` |
| Legacy plaintext `matrix-sdk-media.sqlite3` (+`-wal`, `-shm`) in the store directory | the old SDK media store | none | plain | plain until migrated or cleaned | At `c48e2a34`: `mediastore::legacy_state`/`plan` keeps and uses the store while it holds a pinned row, whatever its `last_access`; removes only a readable idle store with no pinned row; preserves damaged files and lone sidecars; account removal. At `83f82652`: a pinned row untouched for 7 days is `Abandoned` and the store is deleted; damaged and sidecar-only stores are also deleted; a fresh pin keeps it. Migration must use the preservation behaviour (section 8.0) | **mixed**: yes while it holds a pin for an unuploaded attachment | yes | `rust/src/mediastore.rs:legacy_state`, `rust/src/mediastore.rs:plan` |
| `lightning-search.sqlite3` (+`-wal`, `-shm`) | `localsearch` | none now; `StoreKeyKind::Search` after PJ-EHM-02 | plain FTS5/WAL | `sqlcipher-v4-v1` when section 6 passes; otherwise plain and search-disabled is disclosed | rebuilt from the local timeline; explicit clear; account removal. Disabled search with an old plaintext index is a `PartialProtection` residual and must not be silently deleted to claim `Protected` (section 3.2) | no: derived from events the client already has | yes | `rust/src/localsearch.rs:INDEX_FILE` |
| `lightning-index-all.json` | `indexall` | none | plain | plain | progress file, rewritten; account removal | no | yes | `rust/src/indexall.rs:PROGRESS_FILE` |
| `lightning-homeserver-url`, `lightning-store-layout` | `lib.rs`, `cachelayout::write_atomically` | none | plain | plain | written atomically; `lightning-store-layout` is `durable-media-v2` after the media-store move, otherwise an older value or absent; account removal | no | yes | `rust/src/lib.rs:resolved_homeserver_path`, `rust/src/cachelayout.rs:write_atomically` |
| `lightning-stripped-*/`, stripped image copies under the queued entry's original filename | `ImageSendPrep::nextSub` / `run` through `ScratchFile` | none | plain | plain | `ImageSendPrep::finished`/`discard`, destructor `releaseAll`, `portable::cleanStaleTempDirs` at next start, OS temp cleaner | **mixed**: the only copy of the stripped rendition, never the user's original; removal before dispatch loses that queued send | no: session scratch, not account-scoped | `src/media/ImageSendPrep.cpp:nextSub` |
| `lightning-animated-*/` and the `lightning-*` scratch directories under `mediaScratchRoot()`: crop, SVG raster/send, sticker republish | `MediaBridge`, `PlayableFileWriter`, `ImageCropper`, `SvgRasterJob`, `StickerPackManager` | none | plain | plain | per-owner release, `portable::cleanStaleTempDirs` at next start, OS temp cleaner | no: decrypted previews and conversions of media fetched again | no | `src/storage/PortableMode.cpp:mediaScratchRoot` |
| `lightning-voice-XXXXXX/voice-N.ext` under `mediaScratchRoot()`, the pre-send recording | `VoiceRecorder::ensureRecorder`/`startNow`, held live through `portable::holdScratchDirLive` | none | plain | plain | `VoiceRecorder::~VoiceRecorder` releases the scratch dir; QML discard calls `AppController::discardPreparedVoice`; `portable::cleanStaleTempDirs` at next start; OS temp cleaner. A successful send does not delete it itself: the SDK send queue copies the bytes into the pinned media store before upload, after which that store is authoritative and the scratch file is redundant plaintext until cleanup | **mixed/yes**: between `ready`/`recovered` and the send-queue copy it can be the only copy of the take; after the copy it is redundant. Not re-fetchable media and not a durable draft: an exit or crash before send can lose the take | no: session scratch, not account-scoped | `src/media/VoiceRecorder.cpp:ensureRecorder`, `startNow`, `finishWithWaveform`; `src/app/AppController.cpp:discardPreparedVoice`; `rust/src/rooms.rs:send_voice_path`; `src/storage/PortableMode.cpp:mediaScratchRoot` |
| Unprefixed `QTemporaryDir` in the system temp directory, `.gif` preview files | `GifPreviewCache::store` | none | plain | plain | deleted with the cache/process; not covered by `cleanStaleTempDirs` | no | no | `src/gif/GifPreviewCache.cpp:store` |

### 8.0 Cleanup by source SHA

The media decisions differ between the baseline and `c48e2a34`; this table is
the reconciliation the migration cards must obey. "Preserve" means no key
creation, no re-keying, no rename and no deletion.

| Decision | `83f82652` | `c48e2a34` | Migration consequence |
|---|---|---|---|
| Legacy plaintext media with a fresh pinned row (within 7 days) | Keep and use for the session | Keep and use | Preserve; use legacy for the queued send |
| Legacy plaintext media with a pinned row older than 7 days | `Abandoned`: deleted | Keep and use, whatever its age | Do not migrate on the baseline; require rel-2 preservation first |
| Legacy plaintext media with no pinned row (idle) | Deleted | Deleted, only when readable and no pinned row | Delete only after the read-only probe proves idle; never on a guess |
| Legacy plaintext media damaged, or only `-wal`/`-shm` | Deleted | Preserved | Preserve; classify `Damaged`/`Leftovers`; media may still come from the keyed store |
| Keyed media store for another key, unmarked or unreadable | `Differs`/`Unmarked` wipes the directory; `Unreadable` uses memory | Preserved in place; media stays in memory | Preserve and stay in memory; never re-key |
| Both media locations (account store and `cache/`) | `cachelayout::migrate_dir` removes the cache copy and renames the root copy into `cache/` | `layout_blocked`: neither opened, both preserved | Use the read-only probe; never call the layout migration to classify |
| Old plaintext search index with search disabled | Plain; no automatic cleanup | Plain; no automatic cleanup | Never delete it to claim `Protected`; `PartialProtection` until cleared or encrypted |
| Sibling plaintext generation retained after activation | Not present | Not present (design target) | Preserve read-only; `ProtectedWithPlaintextRollbackCopy` until cleanup |

**Mixed media is not disposable.** The current media store and the legacy
plaintext media store can each hold the only copy of an attachment the send
queue has not uploaded. In the target, neither may be deleted by a layout
migration, a cache cleaner, a key mismatch or a rollback cleanup; only account
removal is destructive, and the ambiguous two-location case opens neither.
At `83f82652` this is not true yet: the baseline deletes abandoned, damaged and
lone-sidecar legacy stores, wipes a keyed store for another key, and its layout
move removes one of two media copies. A queued attachment in the legacy store
beside a keyed store uses the legacy store for that session and preserves both;
it is `PartialProtection`, not `Protected`. Migration is not authorized until
the preservation prerequisite (section 8.0 and step 1 of section 7) is in force.
Media is admitted to the keyed store only under a key held by a secure provider
(or the passphrase vault), never the insecure fallback or the portable file.

**Pre-send voice scratch is not re-fetchable media.** A recorded take lives in
`lightning-voice-XXXXXX/voice-N.ext` until the user sends or discards it. The
recorder hands the path to QML on `ready`/`recovered`; QML holds it as the
pending voice preview and either calls `discardPreparedVoice` or sends it. A
send copies the bytes into the pinned media store before upload, after which the
media store is the authoritative copy; the scratch file is then redundant
plaintext until its directory is released or stale-cleaned. Before that copy it
can be the only copy of the take. It is not a durable draft: a normal exit
releases the scratch directory and `cleanStaleTempDirs` removes stale scratch at
the next start, so a crash or exit before send can lose the take. It must not be
classified as re-fetchable media or as a protected store.

### 8.1 Owners outside the rel-1 SDK-store inventory

| Owner | Where | Key owner | Mode now | Cleanup | Only copy | Account removal | Source anchor |
|---|---|---|---|---|---|---|---|
| Account secrets: `accessToken`, `refreshToken`, OAuth client id, `mediaStoreKey`, future `StoreKeyKind` keys | Platform keyring, `secrets/secrets.key`+`secrets.dat` in portable mode, or insecure QSettings | the provider itself | OS keyring / portable file / plain QSettings | provider delete on account removal and explicit sign-out | yes: losing the only readable copy loses the device | yes | `src/storage/SecretStore.cpp:createDefault`, `src/storage/PortableSecretStore.h`, `src/storage/InsecureFallbackSecretStore.h` |
| QSettings store: account records, active account, preferences, room drafts, legacy token keys | Platform QSettings location (INI/registry) | none | plaintext | the account record and its draft subtree plus secrets are removed by account removal; app-wide preferences remain | mixed: drafts are the only copy of unposted text | account record yes; app preferences no | `src/app/SettingsManager.cpp`, `src/main.cpp` |
| Account-root JSON payloads: `bridge-labels.json`, `scroll-positions.json`, `reminders.json`, `follow-ups.json`, `saved-searches.json`, `saved-message-meta.json`, `meeting-notes.json`, `media-bookmarks.json`, `room-knowledge.json` | Account root beside `matrix-rust-sdk-store/` | none | plaintext | the account-removal controller closes each store, deletes the root recursively and treats a failure as a failed removal | mixed: meeting notes/saved searches can be the only copy | yes | `src/storage/AppDataPaths.cpp`, `src/app/AppController.cpp:removeAccountLocalStateFiles` |
| Personal backgrounds (`backgrounds/`) and `starred-gifs/` | Account root | none | plaintext | `removePersonalBackgrounds`, `removeAppDataDir`; account removal | mixed: a user-supplied background can be the only copy | yes | `src/storage/AppDataPaths.cpp`, `src/app/AppController.cpp` |
| Account avatars | App-local data | none | plaintext | `AccountAvatarStore::forget`; re-fetchable | no | yes | `src/app/AccountAvatarStore.cpp` |
| Exported room-key files, recovery bundles, archives, downloads | User-chosen paths | the export passphrase (SDK key export) / archive passphrase | separate formats | user-managed; not touched by account removal | yes for the exported file | no | backup cards (D12), not this file |

The vault (section 4.2) is the one protected home for the first row's secrets
when no OS keyring is usable. Drafts, settings and account-root payloads are
outside the protected store set and remain a documented residual; this design
does not silently claim them.

## 9. Supported platforms

Protected storage is intended for every supported desktop lane, but each
capability is supported on a platform only after that lane has evidence.

| Platform lane | Present at baseline | Protected storage status |
|---|---|---|
| Linux: Flathub Flatpak, Debian 13 `.deb`, Ubuntu 26.04 `.deb`, Fedora/openSUSE `.rpm`, AppImage, snap | yes | keyring via libsecret/Secret Service. Historical Flatpak amd64 evidence covers keyed search, wrong-key refusal, existing-account restoration and the byte gate at the source SHAs in section 6.2; the integrated port is NOT TESTED and remains gated; Debian/Ubuntu/RPM/AppImage/snap remain **NOT TESTED** for these claims. Migration is still gated by section 7. |
| Windows x86-64, Windows 10 or later (MSI, Setup EXE, portable ZIP) | yes | keyring via Windows Credential Manager; a portable ZIP install uses the portable secret file, so protected storage needs the passphrase vault. No Windows package was built for section 6.2, so SQLCipher packaging and ACLs remain **NOT TESTED** and the lane stays blocked. |
| macOS 26 or newer, Apple Silicon | yes, download-only | keyring via macOS Keychain; no macOS package was built for section 6.2, so SQLCipher packaging remains **NOT TESTED** and the lane stays blocked. macOS remains NOT LIVE-TESTED for stored-data behaviour (`CLAUDE.md` §16). |
| Ubuntu Touch | no | Deferred by D21; no preparation. |

An untested platform stays blocked for migration availability; it is never
assumed from another platform's result.

## 10. Open gates and evidence status

| Gate | Owner | Status at this SHA | Blocks |
|---|---|---|---|
| SQLCipher-capable provider selection, single SQLite provider, FTS5 parity, package linkage and byte delta per platform | PJ-EHM-08 | Provider, FTS5 parity and Linux linkage proved (section 6.1); flatpak amd64 package delta and smoke historical at `1956c79d`/`e66a4040` (seeded `searchStoreKey` fixture, not measurements of this SHA, section 6.2); Windows/macOS and the other Linux formats remain blocked; Opus review pending | search encryption, migration, any package claim |
| Search A/B resource measurement against the section 6 thresholds | PJ-EHM-18 | Measured pass at `7b5287f0` (Linux test build, section 6.2); earlier passes and the package byte delta/smoke at `1956c79d`/`e66a4040` (seeded fixture) are historical records, not measurements of this SHA. Integrated package linkage/restore evidence missing; other lanes NOT TESTED | enabling SQLCipher search on any lane |
| Preservation prerequisite: rel-2/rel-3 (or an equivalent account-scoped mode) must stop destructive legacy/key-mismatch/layout cleanup before preflight | rel-2, rel-3, migration cards | BASELINE BEHAVIOUR IS DESTRUCTIVE; not in force at `83f82652` | every existing-store migration card |
| Upstream-compatible connection hook and generic whole-database copy in the pinned SDK SQLite crate, with reviewed patch/licence/provenance and negative tests | PJ-EHM-09 | Hook, Linux copy adapter and the SDK preservation fixture (custom value, Olm session, cross-signing secrets, tracked user/device, Megolm, queued attachment upload/dependent link/cached bytes) proved in `rust/src/store_hook_spike.rs`; Opus review of the patch pending; Windows/macOS lanes unproved | dependent existing-store migration cards until this proof and review pass |
| `age` release pin, source/lock hashes, licence and KDF bounds for the passphrase vault | PJ-EHM-12 | PINNED: `age 0.12.1`, see section 11; envelope module and tests landed | keyringless protected path (the pin itself does not unlock anything until the dependent cards wire it up) |
| Keyring and keyringless existing-account migration on packaged builds | PJ-EHM-25 | NOT RUN live; deterministic rehearsal only (section 7.4) and the production driver is not yet wired to the dialog backend | any live support claim |
| Typed key custody (`StoreKeyKind`, six resolution states, confirmed write/read-back) | PJ-EHM-02 | Landed in the integrated base at `6b702285f9cdc64b69748c0a576f65ebcbfa3de8` (`StoreKeyCustody`, mediastore suites); not re-measured by this chain | fresh protected stores, vault keys |
| Protection marker and open-plan state machine | PJ-EHM-03 | Landed in the integrated base at `eed40681ab3612aadcbc37bc8789aea57d651d44` (`storecrypt`); journal-routed generations accepted only with an activating journal | every computed state and refusal path |
| Fresh-store native key wiring | PJ-EHM-04 | Landed in the integrated base at `1d8bf30accd3ba672c86b356ed17cb6bc8527b89` for fresh accounts; search remains separately gated | fresh protected accounts |
| Migration journal, interruption tests, downgrade refusal, platform matrix | migration cards PJ-EHM-19..24 | Journal, quiesce, copy, offline verify, activation and cleanup implemented with Rust+C++ focused suites on this branch (section 7.4); live/platform rows remain NOT TESTED | claiming D8 migration complete |
| Live GUI/live account evidence for every state and the keyringless restart | dependent feature cards | NOT RUN | calling any flow shipped |

A failing or unproven gate leaves the existing account usable and the affected
platform/capability blocked. It is never reported as solved, and it never turns
into a forced re-login or a destructive fallback.

## 11. Secret envelope codec (PJ-EHM-12)

This is the reviewed dependency and interface decision the vault and archive
cards build on. Nothing in this section claims a working vault, archive or UI.

### 11.1 Pinned implementation

| Field | Value |
|---|---|
| Crate | `age` (the age-encryption.org library, not the CLI) |
| Version | `=0.12.1` (exact; the only version accepted by `rust/Cargo.toml`) |
| Source | crates.io `.crate` `https://static.crates.io/crates/age/age-0.12.1.crate` |
| Archive SHA-256 | `fd290633c2482479f70f6d1d96ae0e9f52c6a26cd5859edd47ee1fe33fc89f26` |
| Licence | `MIT OR Apache-2.0` |
| MSRV | 1.74; the repository builds with a newer toolchain |
| Features enabled | none (`default-features = false`, no features requested) |
| Excluded by that choice | `ssh`, `plugin`, `armor`, `async`, `cli-common`, `unstable`; no shell-out, plugin process or SSH key helper is reachable |
| Linkage | pure Rust, static Rust standard library; no new C/C++ or system library, no `pkg-config`, no build script that downloads |
| Stability | the crate documents itself as pre-1.0 beta; it is pinned exactly and its wire format is the stable age v1 C2SP specification, not the crate API |

`cargo-sources.json` is regenerated from `rust/Cargo.lock` with the pinned
generator, so every transitive crate the Flathub build vendors carries its
crates.io SHA-256 there. There are 51 new registry crates (582 total packages
in `rust/Cargo.lock`, 579 registry entries in `cargo-sources.json`); the
transitive set is the one Cargo resolves for `age 0.12.1` with no features,
preferring versions already in Lightning's lock and otherwise the versions in
the age release's own `Cargo.lock` (`kem 0.3.0-pre.0` is the only release the
`0.3.0-pre` requirement matches). No crate in the new set is a git dependency,
a path dependency outside the repository or a vendor blob.

The reviewed read anchors are `https://docs.rs/age/0.12.1/age/` and
`age::scrypt::Identity`; `Decryptor`, `Encryptor`, `scrypt::Recipient` and
`scrypt::Identity` are used as published. Lightning does not implement a KDF,
AEAD, nonce, chunk framing or password hash.

### 11.2 Application binding (inside the ciphertext)

The plaintext of every envelope starts with one ASCII line:

```
lightning-secret-envelope/1 <purpose> <account-record-id>\n
```

`purpose` is `vault` or `archive`; the version is the `1`; the account record
identifier is 1-128 characters from `[A-Za-z0-9._:@-]`. The rest of the
plaintext is the caller's document. The age wire format is untouched: no
custom header stanza, no extra recipient and no format extension. A vault
document opened with the archive binding (or another account's binding, or
another envelope version) is refused after decryption of the binding line and
before any payload is written.

This is a binding check, not an authenticator: age's authenticated stream is
what detects modification, and the binding only decides whether that
authenticated document belongs to the caller. It keeps the vault and archive
passphrases and documents separate even though both use one codec.

### 11.3 Bounds and failure classification

| Bound | Value | Enforcement |
|---|---|---|
| Maximum accepted scrypt work factor | `log_n = 18` (256 MiB scratch at `r = 8`) | `scrypt::Identity::set_max_work_factor` rejects a higher stanza **before** running scrypt; the error is `ExcessiveWork` |
| Work factor written | `log_n = 17` (128 MiB) | fixed `scrypt::Recipient::set_work_factor`, always within the accepted ceiling; re-benchmark on the declared minimum machine before changing it |
| Header size | 16 KiB | Lightning reads newline-delimited header lines under a `take` limit before handing the header to `age`; larger input is `HeaderTooLarge` |
| Binding line | 200 bytes | read byte-wise under the same limit; longer or malformed input is `MalformedBinding` |
| Payload | streamed | no plaintext or ciphertext body is buffered by the codec; callers enforce the 4 MiB vault / archive caps |

Typed errors distinguish `NotAnAgeFile`, `NotPassphraseEncrypted`,
`WrongPassphrase`, `ExcessiveWork`, `Tampered`, `Truncated`,
`HeaderTooLarge`, `MalformedBinding`, `UnsupportedVersion`, `BindingMismatch`,
`Io` and `Encrypt`. The passphrase is a `secrecy::SecretString` owned by the
age recipient/identity and zeroized on drop. Reading to end requires the
final authenticated age chunk; a shortened or altered final chunk is an
authentication failure (`Tampered`), never a short success. `Truncated` is
reserved for a header or binding line that ends before it is complete.

### 11.4 Rejected alternatives

| Alternative | Why rejected |
|---|---|
| Shelling out to the `age`/`rage` CLI | command discovery, passphrase-on-terminal handling and a second process boundary; the library is the same maintained implementation without them |
| `age` SSH, plugin, armor, async or CLI features | not needed for a binary passphrase file, and each widens the attack surface (key helpers, plugin processes, shell lookup) |
| The `rage` crate or `rage`'s format layer | a CLI application crate, not the library interface this repository needs |
| OpenSSL/`gpg`/`libsodium` plus a hand-written envelope | custom KDF/AEAD/nonce policy is forbidden by the specification and CLAUDE.md section 6 |
| Reusing `PortableSecretStore` or the keyring `secrets.dat` | those are adjacent-key stores with no user-passphrase barrier; the vault needs the passphrase to be the only unlock |
| Shipping an unpinned `age = "0.12"` | a transitive or patch release could change the reviewed bytes without a lock review |

### 11.5 Verification

`rust/src/secretenvelope.rs` carries the module tests (registered by Cargo,
run by the Rust test job with the `secretenvelope` filter):

| Case | Expected |
|---|---|
| library round trip | payload returned unchanged |
| wrong passphrase | `WrongPassphrase` |
| flipped ciphertext bit | `Tampered` |
| truncated final byte | `Tampered` (age treats a shortened final chunk as an authentication failure) |
| work factor rewritten from 17 to 19 | `ExcessiveWork`, before scrypt runs |
| vault binding used for an archive (or another account) | `BindingMismatch` |
| separate vault/archive passphrases | neither decrypts with the other's passphrase |
| header above 16 KiB | `HeaderTooLarge` |
| non-age input | `NotAnAgeFile` |
| fixture from the official Go implementation | decrypts to the committed payload |

The interoperability fixture `rust/src/testdata/age-v1.3.2-scrypt.age` was
produced by the official independent implementation **`age v1.3.2`**
(`age-v1.3.2-linux-amd64.tar.gz`, SHA-256
`cbe24006683f8eb669266162894b9a522a1af52f2665fbc63a4bb032ed26ac10`,
GitHub release asset). Fixture SHA-256 is
`a207677eff254408b8c3f6deefbf96a0ceba2be6fd3aa070dba8c9c1e9638aa4`; it uses
scrypt `log_n = 18`, the test passphrase, and the vault/account binding above.
The Rust `age` library produces and consumes the same age v1 format, so one
fixture proves the cross-implementation contract without a second codec.

All of the above is unit-level codec evidence. A live vault unlock, passphrase
change, archive write/read, GUI and packaged-platform behaviour remain NOT RUN
until the dependent cards deliver them.
