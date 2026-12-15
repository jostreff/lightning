//! The account's SDK media store, encrypted at rest with a per-account key.
//!
//! matrix-sdk keeps two things in its media store: media it was asked to
//! cache, and, through its send queue, every attachment the user sends. The
//! send queue writes the original file BEFORE the upload and keeps it after
//! (`send_queue/upload.rs`, `cache_media` and
//! `update_media_cache_keys_after_upload`), encrypted rooms included. Opened
//! as `sqlite_store(path, None)` opened it, all of that sat on disk unencrypted.
//!
//! Here the media store is opened on its own, in `lightning-media-store/`
//! beside the durable stores in the account store directory (cachelayout.rs), with a 32-byte
//! key that C++ keeps in the OS keyring (src/matrix/MediaStoreKey.cpp) and
//! hands over per handle (`mx_rust_set_media_store_key`).
//!
//! State, event-cache and crypto stores use their own keys only for an account
//! that is genuinely fresh and has store protection enabled
//! (`plan_account`). Existing plaintext accounts keep opening without a key:
//! applying a value cipher to them in place would strand their account pickle
//! (docs/security-audit-2026-09-02.md), and the protection marker records
//! which mode an account was opened with.
//!
//! Without a key this session (keyring locked or unreadable, a first sign-in,
//! a key that could not be written) the media store is in memory: nothing is
//! kept and nothing reaches disk. It is never opened as a plaintext file,
//! with one exception: the old plaintext store is used again while it still
//! holds an attachment the send queue has not uploaded, because deleting it
//! would lose that attachment. Nothing deletes such a store on age: a pinned
//! row nobody has touched for ABANDONED_AFTER is still only copy. A file that
//! is not a readable database is preserved in place.
//!
//! If both the account-store and cache locations hold a media store and
//! cachelayout's marker does not prove which owns it, neither is opened: both
//! are preserved and the session keeps media in memory.
//!
//! A key that no longer matches the store on disk (its record was deleted,
//! so C++ made a new one) cannot open it. The store is preserved in place for
//! the key it belongs to and this session keeps media in memory; it is never
//! re-keyed or deleted. Which key a store belongs to is recorded beside it as
//! a one-way identifier (`key_id`), so "this store is not for this key" is a
//! fact, not an inference from a failed open. Account removal is the only
//! path that deletes the account's media store.

use std::collections::{BTreeMap, HashMap};
use std::fs;
use std::io::{self, Write};
use std::path::{Path, PathBuf};
use std::sync::{Arc, Mutex, OnceLock};
use std::time::{Duration, SystemTime};

use matrix_sdk::config::StoreConfig;
use matrix_sdk::cross_process_lock::CrossProcessLockConfig;
use matrix_sdk::{
    SqliteCryptoStore, SqliteEventCacheStore, SqliteMediaStore, SqliteStateStore,
    SqliteStoreConfig,
};
use matrix_sdk_base::media::store::MemoryMediaStore;
use sha2::{Digest, Sha256};

use crate::storeclose::StoreProbe;
use crate::storecrypt::{ProtectionMarker, Refuse, StoreKind, StoreMode, StoreRecord, MARKER_VERSION};

pub(crate) const DIR_NAME: &str = "lightning-media-store";
const KEY_ID_FILE: &str = "lightning-key-id";
pub(crate) const MEDIA_DB: &str = "matrix-sdk-media.sqlite3";
const STATE_DATABASE_NAME: &str = "matrix-sdk-state.sqlite3";
const LEGACY_SIDECARS: [&str; 2] = ["matrix-sdk-media.sqlite3-wal", "matrix-sdk-media.sqlite3-shm"];
pub(crate) const ABANDONED_AFTER: Duration = Duration::from_secs(7 * 24 * 60 * 60);

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum Active {
    Legacy,
    Encrypted { admits_encrypted: bool },
    Memory,
    TemporarilyUnavailable,
    KeyMismatchPreserved,
    UnreadablePreserved,
    LayoutBlocked,
}

impl Active {
    pub(crate) fn persists(self) -> bool {
        matches!(self, Active::Legacy | Active::Encrypted { .. })
    }

    pub(crate) fn admits_encrypted(self) -> bool {
        matches!(self, Active::Encrypted { admits_encrypted: true })
    }

    pub(crate) fn state_name(self) -> &'static str {
        match self {
            Active::Encrypted { admits_encrypted: true } => "encrypted_admits",
            Active::Encrypted { admits_encrypted: false } => "encrypted",
            Active::Legacy => "migration_pending",
            Active::Memory => "memory",
            Active::TemporarilyUnavailable => "temporarily_unavailable",
            Active::KeyMismatchPreserved => "key_mismatch_preserved",
            Active::UnreadablePreserved => "unreadable_preserved",
            Active::LayoutBlocked => "layout_blocked",
        }
    }
}

#[derive(Clone)]
pub(crate) struct KeyBytes(pub(crate) [u8; 32]);

impl Drop for KeyBytes {
    fn drop(&mut self) {
        for byte in self.0.iter_mut() {
            // Volatile, so the zeroing of a dying buffer is not optimised away.
            unsafe { std::ptr::write_volatile(byte, 0) };
        }
    }
}

struct Entry {
    owner: usize,
    key: Option<KeyBytes>,
    admits_encrypted: bool,
    active: Active,
}

fn registry() -> &'static Mutex<HashMap<PathBuf, Entry>> {
    static REGISTRY: OnceLock<Mutex<HashMap<PathBuf, Entry>>> = OnceLock::new();
    REGISTRY.get_or_init(|| Mutex::new(HashMap::new()))
}

pub(crate) fn set_key(
    owner: usize,
    store_path: &Path,
    key: Option<KeyBytes>,
    admits_encrypted: bool,
) {
    let admits_encrypted = admits_encrypted && key.is_some();
    if let Ok(mut map) = registry().lock() {
        map.insert(
            store_path.to_path_buf(),
            Entry { owner, key, admits_encrypted, active: Active::Memory },
        );
    }
}

pub(crate) fn forget(owner: usize, store_path: &Path) {
    if let Ok(mut map) = registry().lock() {
        if map.get(store_path).is_some_and(|entry| entry.owner == owner) {
            map.remove(store_path);
        }
    }
}

pub(crate) fn owner_for(store_path: &Path) -> Option<usize> {
    registry()
        .lock()
        .ok()
        .and_then(|map| map.get(store_path).map(|entry| entry.owner))
}

fn key_for(store_path: &Path) -> (Option<KeyBytes>, bool) {
    registry()
        .lock()
        .ok()
        .and_then(|map| {
            map.get(store_path)
                .map(|entry| (entry.key.clone(), entry.admits_encrypted))
        })
        .unwrap_or((None, false))
}

fn record_active(store_path: &Path, active: Active) {
    if let Ok(mut map) = registry().lock() {
        if let Some(entry) = map.get_mut(store_path) {
            entry.active = active;
        }
    }
}

pub(crate) fn active(store_path: &Path) -> Active {
    registry()
        .lock()
        .ok()
        .and_then(|map| map.get(store_path).map(|entry| entry.active))
        .unwrap_or(Active::Memory)
}

pub(crate) const PROTECTION_UNPROTECTED: &str = "unprotected";
pub(crate) const PROTECTION_PARTIAL: &str = "partial";
pub(crate) const PROTECTION_INSPECTION: &str = "needs_inspection";
pub(crate) const PROTECTION_LOCKED: &str = "locked";
pub(crate) const PROTECTION_FRESH: &str = "fresh";
pub(crate) const PROTECTION_EXISTING: &str = "existing";
pub(crate) const PROTECTION_PROTECTED: &str = "protected";
pub(crate) const PROTECTION_REFUSED: &str = "refused";
pub(crate) const PROTECTION_WITH_PLAINTEXT_COPY: &str = "protected_with_plaintext_copy";

#[derive(Clone)]
struct Protection {
    owner: usize,
    requested: bool,
    account_record_id: String,
    keys: BTreeMap<StoreKind, KeyBytes>,
    file_keys: BTreeMap<StoreKind, KeyBytes>,
    state: &'static str,
}

fn protection_registry() -> &'static Mutex<HashMap<PathBuf, Protection>> {
    static REGISTRY: OnceLock<Mutex<HashMap<PathBuf, Protection>>> = OnceLock::new();
    REGISTRY.get_or_init(|| Mutex::new(HashMap::new()))
}

fn empty_protection(owner: usize) -> Protection {
    Protection {
        owner,
        requested: false,
        account_record_id: String::new(),
        keys: BTreeMap::new(),
        file_keys: BTreeMap::new(),
        state: PROTECTION_UNPROTECTED,
    }
}

pub(crate) fn set_protection(
    owner: usize,
    store_path: &Path,
    requested: bool,
    account_record_id: &str,
) {
    if let Ok(mut map) = protection_registry().lock() {
        let entry = map.entry(store_path.to_path_buf()).or_insert_with(|| empty_protection(owner));
        entry.owner = owner;
        entry.requested = requested;
        entry.account_record_id = account_record_id.to_owned();
    }
}

pub(crate) fn set_protection_key(
    owner: usize,
    store_path: &Path,
    kind: StoreKind,
    key: Option<KeyBytes>,
) {
    if let Ok(mut map) = protection_registry().lock() {
        let entry = map.entry(store_path.to_path_buf()).or_insert_with(|| empty_protection(owner));
        entry.owner = owner;
        match key {
            Some(key) => {
                entry.keys.insert(kind, key);
            }
            None => {
                entry.keys.remove(&kind);
            }
        }
    }
}

pub(crate) fn set_store_connection_key(
    owner: usize,
    store_path: &Path,
    kind: StoreKind,
    key: Option<KeyBytes>,
) {
    if let Ok(mut map) = protection_registry().lock() {
        let entry = map.entry(store_path.to_path_buf()).or_insert_with(|| empty_protection(owner));
        entry.owner = owner;
        match key {
            Some(key) => {
                entry.file_keys.insert(kind, key);
            }
            None => {
                entry.file_keys.remove(&kind);
            }
        }
    }
}

pub(crate) fn forget_protection(owner: usize, store_path: &Path) {
    if let Ok(mut map) = protection_registry().lock() {
        if map.get(store_path).is_some_and(|entry| entry.owner == owner) {
            map.remove(store_path);
        }
    }
}

fn protection_snapshot(store_path: &Path) -> Protection {
    protection_registry()
        .lock()
        .ok()
        .and_then(|map| map.get(store_path).cloned())
        .unwrap_or_else(|| empty_protection(0))
}

fn set_protection_state(store_path: &Path, state: &'static str) {
    if let Ok(mut map) = protection_registry().lock() {
        let entry = map
            .entry(store_path.to_path_buf())
            .or_insert_with(|| empty_protection(0));
        entry.state = state;
    }
}

const SUPPORTED_GENERATION: &str = "gen-1";
const LAYOUT_FILE: &str = "lightning-store-layout";

#[derive(Clone, Copy)]
struct LayoutProbe {
    state: crate::storecrypt::DiskState,
    event_cache: crate::storecrypt::DiskState,
    crypto: crate::storecrypt::DiskState,
    media: crate::storecrypt::DiskState,
    search: crate::storecrypt::DiskState,
    ambiguous: bool,
    media_ambiguous: bool,
    recorded_ownership: bool,
}

impl LayoutProbe {
    fn empty() -> Self {
        Self {
            state: crate::storecrypt::DiskState::Empty,
            event_cache: crate::storecrypt::DiskState::Empty,
            crypto: crate::storecrypt::DiskState::Empty,
            media: crate::storecrypt::DiskState::Empty,
            search: crate::storecrypt::DiskState::Empty,
            ambiguous: false,
            media_ambiguous: false,
            recorded_ownership: false,
        }
    }

    fn disk(&self, kind: StoreKind) -> crate::storecrypt::DiskState {
        match kind {
            StoreKind::State => self.state,
            StoreKind::EventCache => self.event_cache,
            StoreKind::Crypto => self.crypto,
            StoreKind::Media => self.media,
            StoreKind::Search => self.search,
        }
    }

    fn all_stores_empty(&self) -> bool {
        StoreKind::ALL.iter().all(|kind| self.disk(*kind).is_empty())
    }
}

fn path_exists(path: &Path) -> Result<bool, ()> {
    match fs::symlink_metadata(path) {
        Ok(_) => Ok(true),
        Err(err) if err.kind() == io::ErrorKind::NotFound => Ok(false),
        Err(_) => Err(()),
    }
}

fn sidecar_exists(db: &Path) -> Result<bool, ()> {
    let mut any = false;
    for suffix in ["-wal", "-shm", "-journal"] {
        let mut name = db.as_os_str().to_owned();
        name.push(suffix);
        any |= path_exists(Path::new(&name))?;
    }
    Ok(any)
}

fn probe_db_placements(paths: &[PathBuf]) -> Result<(crate::storecrypt::DiskState, bool), ()> {
    let mut mains = 0;
    let mut sidecars = false;
    let mut placements_with_artifact = 0;
    for db in paths {
        let main = path_exists(db)?;
        let side = sidecar_exists(db)?;
        if main {
            mains += 1;
        }
        if main || side {
            placements_with_artifact += 1;
        }
        sidecars |= side;
    }
    let disk = if mains > 0 {
        crate::storecrypt::DiskState::Database
    } else if sidecars {
        crate::storecrypt::DiskState::SidecarOnly
    } else {
        crate::storecrypt::DiskState::Empty
    };
    Ok((disk, placements_with_artifact > 1))
}

fn probe_media(store_path: &Path) -> Result<(crate::storecrypt::DiskState, bool), ()> {
    let cache = store_path.join(crate::cachelayout::CACHE_DIR);
    let keyed = [store_path.join(DIR_NAME), cache.join(DIR_NAME)];
    let legacy = [store_path.join(MEDIA_DB), cache.join(MEDIA_DB)];
    let mut keyed_present = 0;
    let mut legacy_main = 0;
    let mut legacy_sidecar = false;
    for dir in &keyed {
        if path_exists(dir)? {
            keyed_present += 1;
        }
    }
    for db in &legacy {
        if path_exists(db)? {
            legacy_main += 1;
        }
        legacy_sidecar |= sidecar_exists(db)?;
    }
    let disk = if keyed_present > 0 || legacy_main > 0 {
        crate::storecrypt::DiskState::Database
    } else if legacy_sidecar {
        crate::storecrypt::DiskState::SidecarOnly
    } else {
        crate::storecrypt::DiskState::Empty
    };
    Ok((disk, keyed_present > 1 || legacy_main > 1))
}

fn probe_layout(store_path: &Path) -> Result<LayoutProbe, ()> {
    let cache = store_path.join(crate::cachelayout::CACHE_DIR);
    let (state, _) = probe_db_placements(&[store_path.join(STATE_DATABASE_NAME)])?;
    let (crypto, _) = probe_db_placements(&[store_path.join(CRYPTO_DATABASE_NAME)])?;
    let (event_cache, event_ambiguous) = probe_db_placements(&[
        store_path.join(crate::cachelayout::EVENT_CACHE_DB),
        cache.join(crate::cachelayout::EVENT_CACHE_DB),
    ])?;
    let (media, media_ambiguous) = probe_media(store_path)?;
    let (search, search_ambiguous) =
        probe_db_placements(&[store_path.join(crate::localsearch::INDEX_FILE)])?;
    let recorded_ownership = path_exists(&store_path.join(LAYOUT_FILE))?;
    Ok(LayoutProbe {
        state,
        event_cache,
        crypto,
        media,
        search,
        ambiguous: event_ambiguous || search_ambiguous,
        media_ambiguous,
        recorded_ownership,
    })
}

/// Read-only: a keyed SDK database has a `cipher` row even when its marker is
/// missing, so it must never be mistaken for a pre-feature plaintext store.
fn has_keyed_cipher(path: &Path) -> Result<bool, ()> {
    if !path_exists(path)? {
        return Ok(false);
    }
    let conn = rusqlite::Connection::open_with_flags(
        path,
        rusqlite::OpenFlags::SQLITE_OPEN_READ_ONLY | rusqlite::OpenFlags::SQLITE_OPEN_NO_MUTEX,
    )
    .map_err(|_| ())?;
    let has_kv: Result<bool, _> = conn.query_row(
        "SELECT EXISTS(SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = 'kv')",
        [],
        |row| row.get(0),
    );
    match has_kv {
        Ok(true) => {}
        _ => return Err(()),
    }
    let has_cipher: Result<bool, _> = conn.query_row(
        "SELECT EXISTS(SELECT 1 FROM kv WHERE key = 'cipher')",
        [],
        |row| row.get(0),
    );
    has_cipher.map_err(|_| ())
}

fn sdk_database_paths(store_path: &Path) -> [PathBuf; 4] {
    [
        store_path.join(STATE_DATABASE_NAME),
        store_path.join(CRYPTO_DATABASE_NAME),
        store_path.join(crate::cachelayout::EVENT_CACHE_DB),
        store_path.join(crate::cachelayout::CACHE_DIR).join(crate::cachelayout::EVENT_CACHE_DB),
    ]
}

fn recorded_account_id(store_path: &Path, snapshot: &Protection) -> Option<String> {
    if !snapshot.account_record_id.is_empty() {
        return Some(snapshot.account_record_id.clone());
    }
    let name = store_path.parent()?.file_name()?.to_str()?;
    if name.is_empty() || name.len() > 128 || name.chars().any(char::is_control) {
        return None;
    }
    Some(name.to_owned())
}

fn validate_marker_identity(
    store_path: &Path,
    marker: &ProtectionMarker,
    recorded: Option<&str>,
) -> Result<(), &'static str> {
    if marker.active_generation != SUPPORTED_GENERATION {
        let journal_ok = crate::storemigrate::load_journal(store_path)
            .ok()
            .flatten()
            .is_some_and(|journal| {
                journal.account_record_id == marker.account_record_id
                    && match crate::storemigrate::restart_action(
                        Some(&journal),
                        &marker.active_generation,
                    ) {
                        Ok(crate::storemigrate::Restart::Authoritative { generation })
                        | Ok(crate::storemigrate::Restart::CleanupPending { generation, .. }) => {
                            generation == marker.active_generation
                        }
                        Err(_) => false,
                    }
            });
        if !journal_ok {
            return Err("its protection generation is not supported");
        }
    }
    match recorded {
        Some(id) if id == marker.account_record_id => Ok(()),
        Some(_) => Err("its protection record belongs to another account"),
        None => Err("its protection record cannot be matched to this account"),
    }
}

fn validate_marker_modes(marker: &ProtectionMarker) -> Result<(), &'static str> {
    let mut plain = 0;
    let mut sdk_keyed = 0;
    let mut file_keyed = 0;
    for kind in [StoreKind::State, StoreKind::EventCache, StoreKind::Crypto] {
        let record = marker.record(kind).ok_or("its protection record is incomplete")?;
        match record.mode {
            StoreMode::Plain => plain += 1,
            StoreMode::SdkValuesV1 => sdk_keyed += 1,
            StoreMode::SqlcipherV4V1 => file_keyed += 1,
        }
    }
    let uniform = (plain == 3) || (sdk_keyed == 3) || (file_keyed == 3);
    if !uniform {
        return Err("its protection record mixes plain and keyed stores");
    }
    if let Some(search) = marker.record(StoreKind::Search) {
        if matches!(search.mode, StoreMode::SdkValuesV1) {
            return Err("protected search is not supported yet");
        }
    }
    if let Some(media) = marker.record(StoreKind::Media) {
        if matches!(media.mode, StoreMode::SqlcipherV4V1) {
            return Err("SQLCipher stores are not supported yet");
        }
    }
    Ok(())
}

fn structural_plan(
    marker: crate::storecrypt::MarkerState<'_>,
    kind: StoreKind,
    disk: crate::storecrypt::DiskState,
) -> crate::storecrypt::OpenPlan {
    let custody = match marker {
        crate::storecrypt::MarkerState::Present(marker) => {
            match marker.record(kind).and_then(|record| record.key_id.clone()) {
                Some(key_id) => crate::storecrypt::KeyCustody::Present { key_id },
                None => crate::storecrypt::KeyCustody::AbsentConfirmed,
            }
        }
        _ => crate::storecrypt::KeyCustody::AbsentConfirmed,
    };
    crate::storecrypt::plan_open(marker, kind, &custody, disk)
}

enum Route {
    Plain,
    Fresh,
    Keyed(ProtectionMarker),
    Refuse(&'static str),
}

fn classify_account(
    store_path: &Path,
    recorded: Option<&str>,
    protect_requested: bool,
) -> (Route, LayoutProbe) {
    let stored = read_marker(store_path);
    let probe = match probe_layout(store_path) {
        Ok(probe) => probe,
        Err(()) => return (Route::Refuse("its store layout cannot be inspected"), LayoutProbe::empty()),
    };
    let journal = crate::storemigrate::load_journal(store_path).ok().flatten();
    if let Some(journal) = &journal {
        if journal.phase.activates() {
            let refused = match &stored {
                StoredMarker::Present(marker) => {
                    marker.active_generation != journal.to_generation
                }
                StoredMarker::Absent => true,
                StoredMarker::Refuse(_) => false,
            };
            if refused {
                return (
                    Route::Refuse("its generation has already been superseded"),
                    probe,
                );
            }
        }
    }
    if matches!(stored, StoredMarker::Absent) && !protect_requested {
        if probe.ambiguous {
            return (Route::Refuse("its store layout is ambiguous"), probe);
        }
        for db in sdk_database_paths(store_path) {
            match has_keyed_cipher(&db) {
                Ok(true) => {
                    return (Route::Refuse("a keyed store has no protection record"), probe)
                }
                Ok(false) => {}
                Err(()) => {
                    return (Route::Refuse("its store layout cannot be inspected"), probe)
                }
            }
        }
        return (Route::Plain, probe);
    }
    let marker = match stored {
        StoredMarker::Refuse(Refuse::MalformedMarker) => {
            return (Route::Refuse("its protection record is malformed"), probe)
        }
        StoredMarker::Refuse(_) => {
            return (Route::Refuse("its protection record is not supported"), probe)
        }
        StoredMarker::Present(marker) => marker,
        StoredMarker::Absent => {
            if probe.ambiguous || probe.media_ambiguous {
                return (Route::Refuse("its store layout is ambiguous"), probe);
            }
            if probe.all_stores_empty() && !probe.recorded_ownership {
                return (Route::Fresh, probe);
            }
            // The crypto database carries the account identity; a plaintext
            // store with only it is the background-restore fixture the Labs
            // precheck accepts. State may be absent until the client builds.
            if probe.crypto != crate::storecrypt::DiskState::Database
                || probe.state == crate::storecrypt::DiskState::SidecarOnly
                || probe.event_cache == crate::storecrypt::DiskState::SidecarOnly
                || probe.media == crate::storecrypt::DiskState::SidecarOnly
                || probe.search == crate::storecrypt::DiskState::SidecarOnly
            {
                return (Route::Refuse("its store layout needs inspection"), probe);
            }
            for db in sdk_database_paths(store_path) {
                match has_keyed_cipher(&db) {
                    Ok(true) => {
                        return (
                            Route::Refuse("a keyed store has no protection record"),
                            probe,
                        )
                    }
                    Ok(false) => {}
                    Err(()) => {
                        return (Route::Refuse("its store layout cannot be inspected"), probe)
                    }
                }
            }
            return (Route::Plain, probe);
        }
    };
    if let Err(reason) = validate_marker_identity(store_path, &marker, recorded) {
        return (Route::Refuse(reason), probe);
    }
    if let Err(reason) = validate_marker_modes(&marker) {
        return (Route::Refuse(reason), probe);
    }
    if probe.ambiguous || probe.media_ambiguous {
        return (Route::Refuse("its store layout is ambiguous"), probe);
    }
    let state = structural_plan(crate::storecrypt::MarkerState::Present(&marker), StoreKind::State, probe.state);
    let event_cache = structural_plan(
        crate::storecrypt::MarkerState::Present(&marker),
        StoreKind::EventCache,
        probe.event_cache,
    );
    let crypto = structural_plan(
        crate::storecrypt::MarkerState::Present(&marker),
        StoreKind::Crypto,
        probe.crypto,
    );
    use crate::storecrypt::OpenPlan;
    let all_file_keyed = matches!(state, OpenPlan::OpenFileKeyed)
        && matches!(event_cache, OpenPlan::OpenFileKeyed)
        && matches!(crypto, OpenPlan::OpenFileKeyed);
    if all_file_keyed {
        let event_cache_db = if path_exists(&store_path.join(crate::cachelayout::EVENT_CACHE_DB))
            .unwrap_or(false)
        {
            store_path.join(crate::cachelayout::EVENT_CACHE_DB)
        } else {
            store_path
                .join(crate::cachelayout::CACHE_DIR)
                .join(crate::cachelayout::EVENT_CACHE_DB)
        };
        for db in [
            store_path.join(STATE_DATABASE_NAME),
            store_path.join(CRYPTO_DATABASE_NAME),
            event_cache_db,
        ] {
            let Ok(mut header) = std::fs::File::open(&db) else {
                return (Route::Refuse("a protected store is missing or not readable"), probe);
            };
            use std::io::Read as _;
            let mut bytes = [0u8; 16];
            if header.read_exact(&mut bytes).is_err() || &bytes == b"SQLite format 3\0" {
                return (Route::Refuse("a protected store is missing or not readable"), probe);
            }
        }
        return (Route::Keyed(marker), probe);
    }
    if matches!(state, OpenPlan::OpenFileKeyed)
        || matches!(event_cache, OpenPlan::OpenFileKeyed)
        || matches!(crypto, OpenPlan::OpenFileKeyed)
    {
        return (Route::Refuse("its protection record mixes plain and keyed stores"), probe);
    }
    // The event cache is recreatable cache: when its recorded keyed database
    // is wholly absent (a cache reset at the file level, or the layout
    // migration dropping a damaged copy in a run that then failed), it is
    // recreated under the recorded key instead of stranding state and
    // crypto. A present-but-plain or sidecar-only cache still refuses.
    let event_recreatable = probe.event_cache.is_empty()
        && matches!(
            marker.record(StoreKind::EventCache).map(|record| record.mode),
            Some(StoreMode::SdkValuesV1)
        );
    if matches!(state, OpenPlan::NeedsInspection | OpenPlan::Refuse(_) | OpenPlan::CreateFresh)
        || (!event_recreatable
            && matches!(
                event_cache,
                OpenPlan::NeedsInspection | OpenPlan::Refuse(_) | OpenPlan::CreateFresh
            ))
        || matches!(
            crypto,
            OpenPlan::NeedsInspection | OpenPlan::Refuse(_) | OpenPlan::CreateFresh
        )
    {
        return (Route::Refuse("a protected store is missing or not readable"), probe);
    }
    let all_plain = matches!(state, OpenPlan::OpenPlain)
        && matches!(event_cache, OpenPlan::OpenPlain)
        && matches!(crypto, OpenPlan::OpenPlain);
    let all_keyed = matches!(state, OpenPlan::OpenSdkKeyed)
        && matches!(crypto, OpenPlan::OpenSdkKeyed)
        && (matches!(event_cache, OpenPlan::OpenSdkKeyed) || event_recreatable);
    if all_plain {
        (Route::Plain, probe)
    } else if all_keyed {
        let mut flags = [false; 4];
        for (index, db) in sdk_database_paths(store_path).into_iter().enumerate() {
            match has_keyed_cipher(&db) {
                Ok(keyed) => flags[index] = keyed,
                Err(()) => {
                    return (Route::Refuse("its store layout cannot be inspected"), probe)
                }
            }
        }
        // A marker cannot authorize creating a cipher in a missing or plain
        // state or crypto database. A wholly absent event cache is the one
        // exception: it is recreated under its recorded key.
        let expected = if event_recreatable { 2 } else { 3 };
        if !flags[0] || !flags[1] || flags.iter().filter(|keyed| **keyed).count() != expected {
            return (Route::Refuse("a protected store is missing or not readable"), probe);
        }
        (Route::Keyed(marker), probe)
    } else {
        (Route::Refuse("its protection record mixes plain and keyed stores"), probe)
    }
}

/// What the next open would do, before any key is created. Read-only.
pub(crate) fn protection_plan(store_path: &Path) -> &'static str {
    let snapshot = protection_snapshot(store_path);
    let recorded = recorded_account_id(store_path, &snapshot);
    match classify_account(store_path, recorded.as_deref(), snapshot.requested).0 {
        Route::Plain => PROTECTION_EXISTING,
        Route::Fresh => PROTECTION_FRESH,
        Route::Keyed(_) => PROTECTION_PROTECTED,
        Route::Refuse(_) => PROTECTION_REFUSED,
    }
}

pub(crate) fn protection_state(store_path: &Path) -> &'static str {
    protection_registry()
        .lock()
        .ok()
        .and_then(|map| map.get(store_path).map(|entry| entry.state))
        .unwrap_or(PROTECTION_UNPROTECTED)
}

fn plaintext_rollback_pending(store_path: &Path) -> bool {
    let journal = crate::storemigrate::load_journal(store_path).ok().flatten();
    let Some(journal) = journal else { return false };
    if journal.from_generation != crate::storemigrate::LEGACY_GENERATION {
        return false;
    }
    let routing = crate::storemigrate::restart_action(
        Some(&journal),
        &journal.to_generation,
    );
    if !matches!(
        routing,
        Ok(crate::storemigrate::Restart::Authoritative { .. })
            | Ok(crate::storemigrate::Restart::CleanupPending { .. })
    ) {
        return false;
    }
    let mut candidates = Vec::new();
    if store_path
        .parent()
        .and_then(|parent| parent.file_name())
        .is_some_and(|name| name == "generations")
    {
        if let Some(grandparent) = store_path.parent().and_then(|parent| parent.parent()) {
            candidates.push(grandparent.to_path_buf());
        }
    } else {
        candidates.push(store_path.to_path_buf());
    }
    candidates.iter().any(|root| {
        let cache = root.join(crate::cachelayout::CACHE_DIR);
        root.join(STATE_DATABASE_NAME).is_file()
            || root.join(CRYPTO_DATABASE_NAME).is_file()
            || root.join(crate::cachelayout::EVENT_CACHE_DB).is_file()
            || cache.join(crate::cachelayout::EVENT_CACHE_DB).is_file()
            || root.join(MEDIA_DB).is_file()
            || cache.join(MEDIA_DB).is_file()
            || root.join(crate::localsearch::INDEX_FILE).is_file()
    })
}

fn protection_refusal(reason: &str) -> String {
    format!("the account's protected storage cannot be opened: {reason}")
}

fn media_key_id(store_path: &Path) -> Option<String> {
    key_for(store_path).0.map(|key| key_id(&key.0))
}

fn marker_path(root: &Path) -> PathBuf {
    root.join(crate::storecrypt::MARKER_FILE)
}

enum StoredMarker {
    Absent,
    Present(ProtectionMarker),
    Refuse(Refuse),
}

fn read_marker(root: &Path) -> StoredMarker {
    match fs::read(marker_path(root)) {
        Ok(bytes) => match crate::storecrypt::parse_marker(&bytes) {
            Ok(marker) => StoredMarker::Present(marker),
            Err(cause) => StoredMarker::Refuse(cause),
        },
        Err(err) if err.kind() == io::ErrorKind::NotFound => StoredMarker::Absent,
        Err(_) => StoredMarker::Refuse(Refuse::MalformedMarker),
    }
}

/// Write the marker beside a store it describes after its protected databases
/// open, so a marker never claims a store that was not established.
fn write_marker_atomic(root: &Path, marker: &ProtectionMarker) -> io::Result<()> {
    let text = marker
        .to_json_pretty()
        .map_err(|_| io::Error::new(io::ErrorKind::InvalidData, "invalid protection marker"))?;
    fs::create_dir_all(root)?;
    let tmp = root.join(format!("{}.tmp", crate::storecrypt::MARKER_FILE));
    {
        let mut options = fs::OpenOptions::new();
        options.write(true).create(true).truncate(true);
        #[cfg(unix)]
        {
            use std::os::unix::fs::OpenOptionsExt;
            options.mode(0o600);
        }
        let mut file = options.open(&tmp)?;
        file.write_all(text.as_bytes())?;
        file.sync_all()?;
    }
    fs::rename(&tmp, marker_path(root))
}

/// Drop the empty databases this call just created when the marker cannot be
/// written, so the next start is not left with keyed bytes and no record.
fn remove_fresh_databases(store_path: &Path, placement: &crate::cachelayout::Placement) {
    let mut databases = vec![
        store_path.join(STATE_DATABASE_NAME),
        store_path.join(CRYPTO_DATABASE_NAME),
        placement.event_cache.join(crate::cachelayout::EVENT_CACHE_DB),
    ];
    for db in databases.drain(..) {
        let _ = fs::remove_file(&db);
        for suffix in ["-wal", "-shm", "-journal"] {
            let mut name = db.as_os_str().to_owned();
            name.push(suffix);
            let _ = fs::remove_file(Path::new(&name));
        }
    }
}

/// A key fingerprint for one store kind: never the key, and distinct across
/// kinds even if two stores were given the same bytes.
pub(crate) fn store_key_id(kind: StoreKind, key: &[u8; 32]) -> String {
    let mut hasher = Sha256::new();
    hasher.update(b"lightning store key id v1\0");
    hasher.update(kind.name().as_bytes());
    hasher.update(b"\0");
    hasher.update(key);
    hasher.finalize()[..16].iter().map(|byte| format!("{byte:02x}")).collect()
}

enum AccountPlan {
    Plain,
    Fresh { marker: ProtectionMarker, keys: BTreeMap<StoreKind, KeyBytes> },
    Keyed { marker: ProtectionMarker, keys: BTreeMap<StoreKind, KeyBytes> },
}

fn fresh_marker(
    account_record_id: &str,
    keys: &BTreeMap<StoreKind, KeyBytes>,
    media: Option<String>,
) -> Result<ProtectionMarker, String> {
    let mut stores = BTreeMap::new();
    for kind in [StoreKind::State, StoreKind::EventCache, StoreKind::Crypto] {
        let key = keys
            .get(&kind)
            .ok_or_else(|| protection_refusal("a store key is unavailable"))?;
        stores.insert(
            kind.name().to_owned(),
            StoreRecord {
                mode: StoreMode::SdkValuesV1,
                key_id: Some(store_key_id(kind, &key.0)),
            },
        );
    }
    stores.insert(
        StoreKind::Media.name().to_owned(),
        match media {
            Some(key_id) => StoreRecord { mode: StoreMode::SdkValuesV1, key_id: Some(key_id) },
            None => StoreRecord { mode: StoreMode::Plain, key_id: None },
        },
    );
    // Search stays plain until the SQLCipher gate: the account reports partial
    // protection rather than claiming the index is encrypted.
    stores.insert(
        StoreKind::Search.name().to_owned(),
        StoreRecord { mode: StoreMode::Plain, key_id: None },
    );
    let marker = ProtectionMarker {
        account_record_id: account_record_id.to_owned(),
        active_generation: SUPPORTED_GENERATION.to_owned(),
        layout_version: MARKER_VERSION,
        stores,
    };
    marker
        .to_json_pretty()
        .map_err(|_| protection_refusal("the store protection record is invalid"))?;
    Ok(marker)
}

fn validate_keyed_marker(
    store_path: &Path,
    marker: &ProtectionMarker,
    keys: &BTreeMap<StoreKind, KeyBytes>,
) -> Result<(), String> {
    let snapshot = protection_snapshot(store_path);
    for kind in [StoreKind::State, StoreKind::EventCache, StoreKind::Crypto] {
        let record = marker
            .record(kind)
            .ok_or_else(|| protection_refusal("the store protection record is incomplete"))?;
        let delivered = match record.mode {
            StoreMode::Plain => None,
            StoreMode::SdkValuesV1 => Some(keys.get(&kind)),
            StoreMode::SqlcipherV4V1 => Some(snapshot.file_keys.get(&kind)),
        };
        if let Some(delivered) = delivered {
            let key = delivered.ok_or_else(|| {
                set_protection_state(store_path, PROTECTION_LOCKED);
                protection_refusal(
                    "the store key is unavailable; unlock this device's credential store and open the account again — the protected files were not changed",
                )
            })?;
            let expected = store_key_id(kind, &key.0);
            if record.key_id.as_deref() != Some(expected.as_str()) {
                set_protection_state(store_path, PROTECTION_INSPECTION);
                return Err(protection_refusal(
                    "the store key does not match the protection record; unlock this device's credential store with the correct profile and open the account again — the protected files were not changed",
                ));
            }
        }
    }
    if let Some(media) = marker.record(StoreKind::Media) {
        if matches!(media.mode, StoreMode::SdkValuesV1) {
            let Some(key) = key_for(store_path).0 else {
                set_protection_state(store_path, PROTECTION_LOCKED);
                return Err(protection_refusal(
                    "the media store key is unavailable; unlock this device's credential store and open the account again — the protected files were not changed",
                ));
            };
            if media.key_id.as_deref() != Some(key_id(&key.0).as_str()) {
                set_protection_state(store_path, PROTECTION_INSPECTION);
                return Err(protection_refusal(
                    "the media store key does not match the protection record; unlock this device's credential store with the correct profile and open the account again — the protected files were not changed",
                ));
            }
        }
    }
    Ok(())
}

fn plan_account(store_path: &Path) -> Result<(AccountPlan, LayoutProbe), String> {
    let snapshot = protection_snapshot(store_path);
    let recorded = recorded_account_id(store_path, &snapshot);
    let (route, probe) = classify_account(store_path, recorded.as_deref(), snapshot.requested);
    match route {
        Route::Plain => Ok((AccountPlan::Plain, probe)),
        Route::Refuse(reason) => {
            set_protection_state(store_path, PROTECTION_INSPECTION);
            Err(protection_refusal(reason))
        }
        Route::Keyed(marker) => {
            validate_keyed_marker(store_path, &marker, &snapshot.keys)?;
            Ok((AccountPlan::Keyed { marker, keys: snapshot.keys }, probe))
        }
        Route::Fresh => {
            if !snapshot.requested {
                return Ok((AccountPlan::Plain, probe));
            }
            let mut keys = BTreeMap::new();
            for kind in [StoreKind::State, StoreKind::EventCache, StoreKind::Crypto] {
                if structural_plan(crate::storecrypt::MarkerState::Absent, kind, probe.disk(kind))
                    != crate::storecrypt::OpenPlan::CreateFresh
                {
                    set_protection_state(store_path, PROTECTION_INSPECTION);
                    return Err(protection_refusal("its store layout needs inspection"));
                }
                let key = snapshot.keys.get(&kind).cloned().ok_or_else(|| {
                    set_protection_state(store_path, PROTECTION_LOCKED);
                    protection_refusal("a store key was not delivered")
                })?;
                keys.insert(kind, key);
            }
            let Some(account) = recorded else {
                set_protection_state(store_path, PROTECTION_INSPECTION);
                return Err(protection_refusal("its account record is unavailable"));
            };
            let marker = fresh_marker(&account, &keys, media_key_id(store_path))?;
            Ok((AccountPlan::Fresh { marker, keys }, probe))
        }
    }
}

fn store_config_for(
    kind: StoreKind,
    store_path: &Path,
    placement: &crate::cachelayout::Placement,
    probe: &LayoutProbe,
    plan: &AccountPlan,
    low_memory: bool,
) -> Result<SqliteStoreConfig, String> {
    let path: &Path = match kind {
        StoreKind::EventCache => placement.event_cache.as_path(),
        _ => store_path,
    };
    let base = crate::labs::sqlite_config(path, low_memory);
    let (marker_state, keys) = match plan {
        AccountPlan::Plain => return Ok(base),
        AccountPlan::Fresh { keys, .. } => {
            let key = keys.get(&kind).ok_or_else(|| {
                set_protection_state(store_path, PROTECTION_LOCKED);
                protection_refusal("a store key was not delivered")
            })?;
            return Ok(base.key(Some(&key.0)));
        }
        AccountPlan::Keyed { marker, keys } => {
            (crate::storecrypt::MarkerState::Present(marker), keys)
        }
    };
    let snapshot = protection_snapshot(store_path);
    let file_keyed = matches!(
        marker_state,
        crate::storecrypt::MarkerState::Present(marker)
            if marker.record(kind).is_some_and(|record| record.mode == StoreMode::SqlcipherV4V1)
    );
    let custody_key = if file_keyed {
        snapshot.file_keys.get(&kind)
    } else {
        keys.get(&kind)
    };
    let custody = match custody_key {
        Some(key) => crate::storecrypt::KeyCustody::Present { key_id: store_key_id(kind, &key.0) },
        None => crate::storecrypt::KeyCustody::Locked,
    };
    // A wholly absent event cache under a keyed record is recreated with the
    // recorded key (validated against the marker in plan_account), keeping
    // the recorded protection mode instead of opening plain or refusing.
    let recorded_mode = match &marker_state {
        crate::storecrypt::MarkerState::Present(present) => {
            present.record(kind).map(|record| record.mode)
        }
        _ => None,
    };
    if kind == StoreKind::EventCache
        && probe.event_cache.is_empty()
        && matches!(recorded_mode, Some(StoreMode::SdkValuesV1))
    {
        let Some(key) = keys.get(&kind) else {
            set_protection_state(store_path, PROTECTION_LOCKED);
            return Err(protection_refusal("a store key was not delivered"));
        };
        return Ok(base.key(Some(&key.0)));
    }
    match crate::storecrypt::plan_open(marker_state, kind, &custody, probe.disk(kind)) {
        crate::storecrypt::OpenPlan::OpenPlain => Ok(base),
        crate::storecrypt::OpenPlan::OpenSdkKeyed => {
            let Some(key) = keys.get(&kind) else {
                set_protection_state(store_path, PROTECTION_LOCKED);
                return Err(protection_refusal("a store key was not delivered"));
            };
            Ok(base.key(Some(&key.0)))
        }
        crate::storecrypt::OpenPlan::CreateFresh => {
            set_protection_state(store_path, PROTECTION_INSPECTION);
            Err(protection_refusal("a protected store is missing"))
        }
        crate::storecrypt::OpenPlan::OpenFileKeyed => {
            let Some(file_key) = snapshot.file_keys.get(&kind) else {
                set_protection_state(store_path, PROTECTION_LOCKED);
                return Err(protection_refusal("a store key was not delivered"));
            };
            let mut config = base.connection_key(Some(&file_key.0));
            if let Some(value_key) = keys.get(&kind) {
                config = config.key(Some(&value_key.0));
            }
            Ok(config)
        }
        crate::storecrypt::OpenPlan::NeedsInspection => {
            set_protection_state(store_path, PROTECTION_INSPECTION);
            Err(protection_refusal("its store layout needs inspection"))
        }
        crate::storecrypt::OpenPlan::Refuse(cause) => {
            let state = match cause {
                Refuse::KeyUnavailable => PROTECTION_LOCKED,
                _ => PROTECTION_INSPECTION,
            };
            set_protection_state(store_path, state);
            Err(protection_refusal(
                "a store key does not match the protection record; unlock this device's credential store with the correct profile and open the account again — the protected files were not changed",
            ))
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum Legacy {
    Absent,
    Leftovers,
    Idle,
    Abandoned,
    Damaged,
    Pending,
    Unknown,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum OnDisk {
    Nothing,
    Matches,
    Differs,
    Unmarked,
    Unreadable,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum Plan {
    /// The keyed store is usable; `drop_legacy` only ever removes an old
    /// plaintext store with no pinned row.
    Ready { drop_legacy: bool },
    /// A pinned plaintext store, whatever its age: use it for this session.
    MigrationPending,
    /// No key this session; the stores are left untouched for a later start.
    TemporarilyUnavailable { drop_legacy: bool },
    /// The keyed store belongs to another key: preserve it, stay in memory.
    KeyMismatchPreserved { drop_legacy: bool },
    /// Bytes exist but cannot be read: preserve them, stay in memory.
    UnreadablePreserved { drop_legacy: bool },
}

impl Plan {
    /// The only removal any decision authorises: an old plaintext store whose
    /// media table has no pinned row. A preserved store never sets this.
    fn drop_legacy(self) -> bool {
        match self {
            Plan::Ready { drop_legacy }
            | Plan::TemporarilyUnavailable { drop_legacy }
            | Plan::KeyMismatchPreserved { drop_legacy }
            | Plan::UnreadablePreserved { drop_legacy } => drop_legacy,
            Plan::MigrationPending => false,
        }
    }
}

pub(crate) fn plan(legacy: Legacy, have_key: bool, disk: OnDisk) -> Plan {
    let drop_legacy = matches!(legacy, Legacy::Idle);
    match legacy {
        // Age is not evidence that the send queue abandoned a pin.
        Legacy::Pending | Legacy::Abandoned | Legacy::Unknown => return Plan::MigrationPending,
        Legacy::Absent | Legacy::Idle | Legacy::Damaged | Legacy::Leftovers => {}
    }
    if !have_key {
        return match legacy {
            // Unreadable legacy bytes may be the only copy; a readable keyed
            // store does not make them disposable.
            Legacy::Damaged | Legacy::Leftovers => {
                Plan::UnreadablePreserved { drop_legacy: false }
            }
            _ => Plan::TemporarilyUnavailable { drop_legacy },
        };
    }
    match disk {
        OnDisk::Nothing | OnDisk::Matches => Plan::Ready { drop_legacy },
        OnDisk::Differs => Plan::KeyMismatchPreserved { drop_legacy },
        OnDisk::Unmarked | OnDisk::Unreadable => Plan::UnreadablePreserved { drop_legacy },
    }
}

pub(crate) fn key_id(key: &[u8; 32]) -> String {
    let mut hasher = Sha256::new();
    hasher.update(b"lightning media store key id v1\0");
    hasher.update(key);
    hasher.finalize()[..16].iter().map(|byte| format!("{byte:02x}")).collect()
}

/// The marker `ensure_marked` writes: 16 bytes of key id as 32 hex digits.
fn well_formed_key_id(text: &str) -> bool {
    text.len() == 32 && text.bytes().all(|byte| byte.is_ascii_hexdigit())
}

fn failed(err: &rusqlite::Error) -> Legacy {
    match err.sqlite_error_code() {
        Some(rusqlite::ErrorCode::NotADatabase | rusqlite::ErrorCode::DatabaseCorrupt) => {
            Legacy::Damaged
        }
        _ => Legacy::Unknown,
    }
}

pub(crate) fn legacy_state(store_path: &Path, now: SystemTime) -> Legacy {
    let db = store_path.join(MEDIA_DB);
    match fs::symlink_metadata(&db) {
        Err(err) if err.kind() == io::ErrorKind::NotFound => {
            let leftovers = LEGACY_SIDECARS
                .iter()
                .any(|name| fs::symlink_metadata(store_path.join(name)).is_ok());
            return if leftovers { Legacy::Leftovers } else { Legacy::Absent };
        }
        Err(_) => return Legacy::Unknown,
        Ok(meta) if !meta.is_file() => return Legacy::Unknown,
        Ok(_) => {}
    }
    let conn = match rusqlite::Connection::open_with_flags(
        &db,
        rusqlite::OpenFlags::SQLITE_OPEN_READ_WRITE | rusqlite::OpenFlags::SQLITE_OPEN_NO_MUTEX,
    ) {
        Ok(conn) => conn,
        Err(err) => return failed(&err),
    };
    let has_table: rusqlite::Result<bool> = conn.query_row(
        "SELECT EXISTS(SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = 'media')",
        [],
        |row| row.get(0),
    );
    match has_table {
        Ok(true) => {}
        Ok(false) => return Legacy::Idle,
        Err(err) => return failed(&err),
    }
    // `ignore_policy` is set only by the send queue, for a file and its
    // thumbnail until their upload finishes (IgnoreMediaRetentionPolicy::Yes
    // in send_queue/upload.rs), and cleared when it does. `last_access` is
    // seconds since the epoch, refreshed on every read and write of the row.
    let cutoff = now
        .checked_sub(ABANDONED_AFTER)
        .and_then(|at| at.duration_since(SystemTime::UNIX_EPOCH).ok())
        .map_or(0, |since| since.as_secs() as i64);
    let fresh: rusqlite::Result<bool> = conn.query_row(
        "SELECT EXISTS(SELECT 1 FROM media WHERE ignore_policy AND last_access >= ?1)",
        [cutoff],
        |row| row.get(0),
    );
    match fresh {
        Ok(true) => return Legacy::Pending,
        Ok(false) => {}
        Err(err) => return failed(&err),
    }
    let stale: rusqlite::Result<bool> = conn.query_row(
        "SELECT EXISTS(SELECT 1 FROM media WHERE ignore_policy)",
        [],
        |row| row.get(0),
    );
    match stale {
        Ok(true) => Legacy::Abandoned,
        Ok(false) => Legacy::Idle,
        Err(err) => failed(&err),
    }
}

fn remove_if_present(path: &Path) -> bool {
    match fs::remove_file(path) {
        Ok(()) => true,
        Err(err) => err.kind() == io::ErrorKind::NotFound,
    }
}

/// Delete the old plaintext store. The database first: once it is gone its
/// -wal/-shm are inert, and nothing here opens that name again, so a sidecar
/// that outlives a crash is removed at the next start and never replayed.
/// False when anything is left.
pub(crate) fn remove_legacy(store_path: &Path) -> bool {
    if !remove_if_present(&store_path.join(MEDIA_DB)) {
        return false;
    }
    let mut all = true;
    for name in LEGACY_SIDECARS {
        if !remove_if_present(&store_path.join(name)) {
            all = false;
        }
    }
    all
}

pub(crate) fn on_disk(dir: &Path, key: &[u8; 32]) -> OnDisk {
    match fs::read_to_string(dir.join(KEY_ID_FILE)) {
        Ok(text) => {
            let text = text.trim();
            if !well_formed_key_id(text) {
                // A marker this store did not write cannot prove a mismatch.
                return OnDisk::Unreadable;
            }
            if text == key_id(key) {
                OnDisk::Matches
            } else {
                OnDisk::Differs
            }
        }
        Err(err) if err.kind() == io::ErrorKind::NotFound => match fs::read_dir(dir) {
            Ok(mut entries) => {
                if entries.next().is_some() {
                    OnDisk::Unmarked
                } else {
                    OnDisk::Nothing
                }
            }
            Err(err) if err.kind() == io::ErrorKind::NotFound => OnDisk::Nothing,
            Err(_) => OnDisk::Unreadable,
        },
        Err(_) => OnDisk::Unreadable,
    }
}

/// Record which key the store belongs to, before the store is created, so a
/// store never exists without its record. Written to a temporary file and
/// renamed, so the record is whole or absent.
fn ensure_marked(dir: &Path, key: &[u8; 32]) -> io::Result<()> {
    fs::create_dir_all(dir)?;
    restrict(dir, 0o700);
    let path = dir.join(KEY_ID_FILE);
    let id = key_id(key);
    if fs::read_to_string(&path).is_ok_and(|text| text.trim() == id) {
        return Ok(());
    }
    let tmp = dir.join(format!("{KEY_ID_FILE}.tmp"));
    {
        let mut options = fs::OpenOptions::new();
        options.write(true).create(true).truncate(true);
        #[cfg(unix)]
        {
            use std::os::unix::fs::OpenOptionsExt;
            options.mode(0o600);
        }
        let mut file = options.open(&tmp)?;
        file.write_all(id.as_bytes())?;
        file.sync_all()?;
    }
    fs::rename(&tmp, &path)
}

#[cfg(unix)]
fn restrict(path: &Path, mode: u32) {
    use std::os::unix::fs::PermissionsExt;
    let _ = fs::set_permissions(path, fs::Permissions::from_mode(mode));
}

#[cfg(not(unix))]
fn restrict(_path: &Path, _mode: u32) {}

/// 0700 on the directory and 0600 on its files: the SDK creates the database
/// files at the process umask.
pub(crate) fn restrict_tree(dir: &Path) {
    restrict(dir, 0o700);
    if let Ok(entries) = fs::read_dir(dir) {
        for entry in entries.flatten() {
            if entry.file_type().is_ok_and(|kind| kind.is_file()) {
                restrict(&entry.path(), 0o600);
            }
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum Prepared {
    Legacy,
    UnknownLegacy,
    Memory,
    Encrypted,
    TemporarilyUnavailable,
    KeyMismatchPreserved,
    UnreadablePreserved,
    LayoutBlocked,
}

fn prepare(
    store_path: &Path,
    media_parent: &Path,
    key: Option<&[u8; 32]>,
    media_blocked: bool,
) -> Prepared {
    prepare_in(store_path, media_parent, key, media_blocked, preserve_caches_for_audit())
}

pub(crate) fn preserve_caches_for_audit() -> bool {
    std::env::var_os("LIGHTNING_IO_AUDIT_PRESERVE_CACHES")
        .is_some_and(|value| value == "1")
}

#[cfg(test)]
fn prepare_preserving_caches(
    store_path: &Path,
    key: Option<&[u8; 32]>,
    preserve_caches: bool,
) -> Prepared {
    prepare_in(store_path, store_path, key, false, preserve_caches)
}

fn prepare_in(
    store_path: &Path,
    media_parent: &Path,
    key: Option<&[u8; 32]>,
    media_blocked: bool,
    preserve_caches: bool,
) -> Prepared {
    // Serialised: a restore whose first build timed out starts a second while
    // the first one's blocking half may still be running.
    static PREPARE: Mutex<()> = Mutex::new(());
    let _serial = PREPARE.lock().unwrap_or_else(|poisoned| poisoned.into_inner());

    if media_blocked {
        eprintln!(
            "lightning: media store: its location is ambiguous or could not be \
             read; any existing copies are preserved and media is kept in \
             memory only"
        );
        return Prepared::LayoutBlocked;
    }

    let legacy = legacy_state(store_path, SystemTime::now());
    let dir = media_parent.join(DIR_NAME);
    let disk = key.map_or(OnDisk::Nothing, |key| on_disk(&dir, key));
    let decided = plan(legacy, key.is_some(), disk);
    if decided.drop_legacy() && !preserve_caches {
        if remove_legacy(store_path) {
            eprintln!(
                "lightning: media store: removed an idle old unencrypted media \
                 cache that held no unsent attachment"
            );
        } else {
            eprintln!(
                "lightning: media store: the old unencrypted media cache could \
                 not be removed; retrying at the next start"
            );
        }
    }
    match decided {
        Plan::MigrationPending => {
            if legacy == Legacy::Unknown {
                eprintln!(
                    "lightning: media store: the old unencrypted media cache \
                     could not be read; it is preserved and tried for this session"
                );
                Prepared::UnknownLegacy
            } else {
                eprintln!(
                    "lightning: media store: the old unencrypted media cache still \
                     holds an attachment that has not been uploaded; it is preserved \
                     and used for this session"
                );
                Prepared::Legacy
            }
        }
        Plan::KeyMismatchPreserved { .. } => {
            eprintln!(
                "lightning: media store: the encrypted media cache belongs to a \
                 different key; it is preserved and media is kept in memory only"
            );
            Prepared::KeyMismatchPreserved
        }
        Plan::UnreadablePreserved { .. } => {
            eprintln!(
                "lightning: media store: the media cache could not be read; it \
                 is preserved and media is kept in memory only"
            );
            Prepared::UnreadablePreserved
        }
        Plan::TemporarilyUnavailable { .. } => {
            eprintln!(
                "lightning: media store: no usable key this session; media is \
                 kept in memory only"
            );
            Prepared::TemporarilyUnavailable
        }
        Plan::Ready { .. } => {
            let Some(key) = key else {
                return Prepared::Memory;
            };
            if ensure_marked(&dir, key).is_err() {
                eprintln!(
                    "lightning: media store: its directory could not be prepared; \
                     media is kept in memory only"
                );
                return Prepared::Memory;
            }
            Prepared::Encrypted
        }
    }
}

fn build_error(err: impl std::fmt::Display) -> String {
    crate::format_matrix_error("failed to build Matrix Rust SDK client", err)
}

pub(crate) enum OpenedMedia {
    Sqlite(SqliteMediaStore),
    Memory,
}

#[cfg(test)]
pub(crate) async fn open_media(
    store_path: &Path,
    plain: &SqliteStoreConfig,
) -> Result<(OpenedMedia, Active), String> {
    open_media_in(store_path, store_path, false, plain).await
}

pub(crate) async fn open_media_in(
    store_path: &Path,
    media_parent: &Path,
    media_blocked: bool,
    plain: &SqliteStoreConfig,
) -> Result<(OpenedMedia, Active), String> {
    let (key, admits_encrypted) = key_for(store_path);
    let prepared = {
        let path = store_path.to_path_buf();
        let parent = media_parent.to_path_buf();
        let key = key.clone();
        tokio::task::spawn_blocking(move || {
            prepare(&path, &parent, key.as_ref().map(|key| &key.0), media_blocked)
        })
        .await
        .unwrap_or(Prepared::Memory)
    };
    let opened = match (prepared, key) {
        (Prepared::Legacy, _) => {
            let store = SqliteMediaStore::open_with_config(plain).await.map_err(build_error)?;
            (OpenedMedia::Sqlite(store), Active::Legacy)
        }
        (Prepared::UnknownLegacy, _) => {
            match SqliteMediaStore::open_with_config(plain).await {
                Ok(store) => (OpenedMedia::Sqlite(store), Active::Legacy),
                Err(_) => {
                    eprintln!(
                        "lightning: media store: the old unencrypted media cache \
                         could not be opened; it is preserved and media is kept in \
                         memory only this session"
                    );
                    (OpenedMedia::Memory, Active::UnreadablePreserved)
                }
            }
        }
        (Prepared::Encrypted, Some(key)) => {
            let dir = media_parent.join(DIR_NAME);
            let low_memory =
                crate::labs::open_context().is_some_and(|context| context.low_memory_sqlite);
            let config = crate::labs::sqlite_config(&dir, low_memory).key(Some(&key.0));
            match SqliteMediaStore::open_with_config(&config).await {
                Ok(store) => {
                    restrict_tree(&dir);
                    (OpenedMedia::Sqlite(store), Active::Encrypted { admits_encrypted })
                }
                Err(_) => {
                    // Left in place: a key that matches its record and still
                    // does not open may be a passing I/O failure.
                    eprintln!(
                        "lightning: media store: the encrypted media cache could \
                         not be opened; it is preserved and media is kept in \
                         memory only this session"
                    );
                    (OpenedMedia::Memory, Active::UnreadablePreserved)
                }
            }
        }
        (Prepared::TemporarilyUnavailable, _) => {
            (OpenedMedia::Memory, Active::TemporarilyUnavailable)
        }
        (Prepared::KeyMismatchPreserved, _) => {
            (OpenedMedia::Memory, Active::KeyMismatchPreserved)
        }
        (Prepared::UnreadablePreserved, _) => {
            (OpenedMedia::Memory, Active::UnreadablePreserved)
        }
        (Prepared::LayoutBlocked, _) => (OpenedMedia::Memory, Active::LayoutBlocked),
        _ => (OpenedMedia::Memory, Active::Memory),
    };
    Ok(opened)
}

pub(crate) async fn open_account_stores(
    store_path: &Path,
    lock_config: CrossProcessLockConfig,
) -> Result<(StoreConfig, StoreProbe), String> {
    let may_change = crate::storelocking::profile_lock_held() && !preserve_caches_for_audit();
    open_account_stores_with(store_path, lock_config, may_change).await
}

pub(crate) async fn open_account_stores_with(
    store_path: &Path,
    lock_config: CrossProcessLockConfig,
    may_move_caches: bool,
) -> Result<(StoreConfig, StoreProbe), String> {
    let context = crate::labs::open_context().filter(|_| crate::labs::store_guards_active());
    let required = context.as_ref().and_then(|context| context.require_account.clone());
    if required.is_some() {
        crypto_file_precheck(store_path)?;
    }
    // Classify before the reservation or cache preparation can create or move files.
    let initial_plan = plan_account(store_path)?;
    let reservation = match &context {
        Some(context) => Some(reserve_store(store_path, context.serial, required.is_some())?),
        None => None,
    };
    let (account_plan, layout_probe) = match &reservation {
        Some(_) => plan_account(store_path)?,
        None => initial_plan,
    };
    let low_memory = context.as_ref().is_some_and(|context| context.low_memory_sqlite);
    let placement = {
        let path = store_path.to_path_buf();
        let may_move_caches = may_move_caches && !layout_probe.media_ambiguous;
        tokio::task::spawn_blocking(move || crate::cachelayout::prepare(&path, may_move_caches))
            .await
            .map_err(build_error)?
    };
    let media_plain = crate::labs::sqlite_config(store_path, low_memory);
    let state_config = store_config_for(
        StoreKind::State,
        store_path,
        &placement,
        &layout_probe,
        &account_plan,
        low_memory,
    )?;
    let event_config = store_config_for(
        StoreKind::EventCache,
        store_path,
        &placement,
        &layout_probe,
        &account_plan,
        low_memory,
    )?;
    let crypto_config = store_config_for(
        StoreKind::Crypto,
        store_path,
        &placement,
        &layout_probe,
        &account_plan,
        low_memory,
    )?;
    if matches!(&account_plan, AccountPlan::Keyed { .. } | AccountPlan::Fresh { .. }) {
        // Until the keyed stores open, anything that fails is inspection, not
        // a reason to recreate a plaintext store.
        set_protection_state(store_path, PROTECTION_INSPECTION);
    }
    let state = Arc::new(
        SqliteStateStore::open_with_config(&state_config).await.map_err(build_error)?,
    );
    let event_cache = Arc::new(
        SqliteEventCacheStore::open_with_config(&event_config).await.map_err(build_error)?,
    );
    let crypto = Arc::new(
        SqliteCryptoStore::open_with_config(&crypto_config).await.map_err(build_error)?,
    );
    if let Some((user_id, device_id)) = &required {
        crypto_account_precheck(&crypto, user_id, device_id).await?;
    }
    let (media, active) = open_media_in(
        store_path,
        &placement.media_store,
        placement.media_blocked || layout_probe.media_ambiguous,
        &media_plain,
    )
    .await?;
    record_active(store_path, active);
    match &account_plan {
        AccountPlan::Plain => set_protection_state(store_path, PROTECTION_UNPROTECTED),
        // State, event cache and crypto are keyed, but search is still plain,
        // so the account is never reported as fully protected.
        AccountPlan::Keyed { .. } => {
            if plaintext_rollback_pending(store_path) {
                set_protection_state(store_path, PROTECTION_WITH_PLAINTEXT_COPY);
            } else {
                set_protection_state(store_path, PROTECTION_PARTIAL);
            }
        }
        AccountPlan::Fresh { marker, .. } => {
            if write_marker_atomic(store_path, marker).is_err() {
                remove_fresh_databases(store_path, &placement);
                set_protection_state(store_path, PROTECTION_INSPECTION);
                return Err(protection_refusal("its protection record could not be written"));
            }
            set_protection_state(store_path, PROTECTION_PARTIAL);
        }
    }
    let kept = placement.kept_files.join(crate::mediafiles::DIR_NAME);
    let _ = tokio::task::spawn_blocking(move || {
        crate::mediafiles::trim(
            &kept,
            crate::mediafiles::MAX_TOTAL_BYTES,
            crate::mediafiles::MAX_AGE,
            std::time::SystemTime::now(),
        )
    })
    .await;
    let cache_dir = store_path.join(crate::cachelayout::CACHE_DIR);
    if placement.event_cache == cache_dir {
        restrict_tree(&cache_dir);
    }
    let mut probe = StoreProbe::default();
    probe.set_owner(owner_for(store_path));
    if let Some(reservation) = reservation {
        probe.hold_reservation(reservation);
    }
    probe.store("state", &state);
    probe.store("event_cache", &event_cache);
    probe.store("crypto", &crypto);
    let store_config = StoreConfig::new(lock_config).state_store(state);
    let store_config = if crate::ectrace::enabled() {
        store_config.event_cache_store(Arc::new(crate::ectrace::Counted::new(
            event_cache,
            crate::ectrace::global(),
        )))
    } else {
        store_config.event_cache_store(event_cache)
    };
    let store_config = store_config.crypto_store(crypto);
    Ok(match media {
        OpenedMedia::Sqlite(store) => {
            let store = Arc::new(store);
            probe.store("media", &store);
            (store_config.media_store(store), probe)
        }
        OpenedMedia::Memory => (store_config.media_store(MemoryMediaStore::new()), probe),
    })
}

/// The crypto store's file name (matrix-sdk-sqlite 0.20 `crypto_store.rs`).
pub(crate) const CRYPTO_DATABASE_NAME: &str = "matrix-sdk-crypto.sqlite3";

fn reserve_store(
    store_path: &Path,
    serial: u64,
    existing_only: bool,
) -> Result<crate::storeclose::Reservation, String> {
    if existing_only {
        // `metadata`, not `symlink_metadata`: a store directory that is itself
        // a symlink (moved to another disk) is the same store a foreground
        // open accepts, and `path_id` canonicalizes it anyway (review
        // 2026-10-16, WP1-R N1).
        if !std::fs::metadata(store_path).is_ok_and(|meta| meta.is_dir()) {
            return Err(crate::labs::refuse_store(crate::labs::REFUSAL_CRYPTO_MISSING));
        }
    } else {
        std::fs::create_dir_all(store_path).map_err(build_error)?;
    }
    let id = crate::storeclose::path_id(store_path).map_err(build_error)?;
    crate::storeclose::reserve(id, serial)
        .map_err(|_| crate::labs::refuse_store(crate::labs::REFUSAL_STORE_IN_USE))
}

pub(crate) fn crypto_file_precheck(store_path: &Path) -> Result<(), String> {
    match std::fs::symlink_metadata(store_path.join(CRYPTO_DATABASE_NAME)) {
        Ok(meta) if meta.file_type().is_file() && meta.len() > 0 => Ok(()),
        _ => Err(crate::labs::refuse_store(crate::labs::REFUSAL_CRYPTO_MISSING)),
    }
}

async fn crypto_account_precheck(
    crypto: &SqliteCryptoStore,
    user_id: &str,
    device_id: &str,
) -> Result<(), String> {
    use matrix_sdk_base::crypto::store::CryptoStore;
    let account = crypto.load_account().await.map_err(build_error)?;
    match account {
        Some(account)
            if account.user_id().as_str() == user_id
                && account.device_id().as_str() == device_id =>
        {
            Ok(())
        }
        _ => Err(crate::labs::refuse_store(crate::labs::REFUSAL_CRYPTO_MISMATCH)),
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) struct StandbyExpectations {
    pub user_id: String,
    pub device_id: String,
    pub cross_signing_complete: bool,
    pub megolm_session_count: usize,
    pub tracked_session_fingerprints: Vec<String>,
    pub queue_transactions: BTreeMap<String, Vec<String>>,
    pub media_digests: Vec<String>,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) enum VerifyError {
    Files(crate::storemigrate::VerifyRefuse),
    MissingStoreKind(StoreKind),
    OfflineOpenFailed(&'static str),
    IdentityMismatch,
    CrossSigningMismatch,
    SessionMismatch,
    QueueMismatch(String),
    MediaMismatch,
}

impl VerifyError {
    pub(crate) fn category(&self) -> &'static str {
        match self {
            VerifyError::Files(refuse) => refuse.category(),
            VerifyError::MissingStoreKind(_) => "missing_store",
            VerifyError::OfflineOpenFailed(_) => "offline_open_failed",
            VerifyError::IdentityMismatch => "identity_mismatch",
            VerifyError::CrossSigningMismatch => "cross_signing_mismatch",
            VerifyError::SessionMismatch => "session_mismatch",
            VerifyError::QueueMismatch(_) => "queue_mismatch",
            VerifyError::MediaMismatch => "media_mismatch",
        }
    }
}

fn short_fingerprint(parts: &[String]) -> String {
    let mut hasher = Sha256::new();
    for part in parts {
        hasher.update(part.as_bytes());
        hasher.update(b"\0");
    }
    hasher.finalize()[..16].iter().map(|byte| format!("{byte:02x}")).collect()
}

fn full_digest(bytes: &[u8]) -> String {
    Sha256::digest(bytes).iter().map(|byte| format!("{byte:02x}")).collect()
}

const VERIFY_MEDIA_OWNER: usize = 987_654_321;

pub(crate) async fn capture_expectations(
    client: &matrix_sdk::Client,
    rooms: &[&matrix_sdk::ruma::RoomId],
) -> Result<StandbyExpectations, String> {
    use matrix_sdk_base::crypto::store::CryptoStore;
    use matrix_sdk_base::media::store::MediaStore as _;
    use matrix_sdk_base::store::QueuedRequestKind;
    use matrix_sdk_base::StateStore as _;

    let user_id = client.user_id().ok_or("capture: no user")?.to_string();
    let device_id = client.device_id().ok_or("capture: no device")?.to_string();
    let machine_guard = client.olm_machine_for_testing().await;
    let machine = machine_guard.as_ref().ok_or("capture: no olm machine")?;
    let crypto = machine.store();
    let cross_signing_complete = machine.cross_signing_status().await.is_complete();
    let megolm_session_count = crypto.export_room_keys(|_| true).await.map_err(build_error)?.len();
    let mut fingerprints = Vec::new();
    for tracked in crypto.load_tracked_users().await.map_err(build_error)? {
        let devices = crypto.get_user_devices(&tracked.user_id).await.map_err(build_error)?;
        for device in devices.values() {
            if let Some(curve) = device.curve25519_key() {
                let sessions = crypto.get_sessions(&curve.to_base64()).await.map_err(build_error)?;
                for session in sessions.unwrap_or_default() {
                    fingerprints.push(short_fingerprint(&[session.session_id.to_string()]));
                }
            }
        }
    }
    fingerprints.sort();
    fingerprints.dedup();
    let mut queue_transactions = BTreeMap::new();
    let mut media_digests = Vec::new();
    for room_id in rooms {
        let requests = client
            .state_store()
            .load_send_queue_requests(room_id)
            .await
            .map_err(build_error)?;
        let mut txids: Vec<String> = requests.iter().map(|r| r.transaction_id.to_string()).collect();
        txids.sort();
        queue_transactions.insert(room_id.to_string(), txids);
        for request in &requests {
            if let QueuedRequestKind::MediaUpload { cache_key, .. } = &request.kind {
                let content = client
                    .media_store()
                    .lock()
                    .await
                    .map_err(|_| "capture: media lock")?
                    .get_media_content(cache_key)
                    .await
                    .map_err(build_error)?;
                if let Some(bytes) = content {
                    media_digests.push(full_digest(&bytes));
                }
            }
        }
    }
    media_digests.sort();
    Ok(StandbyExpectations {
        user_id,
        device_id,
        cross_signing_complete,
        megolm_session_count,
        tracked_session_fingerprints: fingerprints,
        queue_transactions,
        media_digests,
    })
}

pub(crate) async fn verify_staged(
    source_root: &Path,
    destination_root: &Path,
    report: &crate::storemigrate::CopyReport,
    connection_keys: &BTreeMap<StoreKind, [u8; 32]>,
    value_keys: &BTreeMap<StoreKind, [u8; 32]>,
    media_key: Option<KeyBytes>,
    expected: &StandbyExpectations,
) -> Result<(), VerifyError> {
    use matrix_sdk::authentication::matrix::MatrixSession;
    use matrix_sdk::ruma::RoomId;
    use matrix_sdk::store::RoomLoadSettings;
    use matrix_sdk_base::crypto::store::CryptoStore;
    use matrix_sdk_base::media::store::MediaStore as _;
    use matrix_sdk_base::store::QueuedRequestKind;
    use matrix_sdk_base::StateStore as _;
    use matrix_sdk::{SessionMeta, SessionTokens};

    crate::storemigrate::verify_files(source_root, destination_root, report, connection_keys)
        .map_err(VerifyError::Files)?;
    for kind in [StoreKind::State, StoreKind::Crypto, StoreKind::EventCache] {
        if !report.items.iter().any(|item| item.kind == Some(kind)) {
            return Err(VerifyError::MissingStoreKind(kind));
        }
        if !connection_keys.contains_key(&kind) {
            return Err(VerifyError::MissingStoreKind(kind));
        }
    }
    if !cfg!(feature = "sqlcipher") {
        return Err(VerifyError::OfflineOpenFailed("sqlcipher unavailable"));
    }
    let config_for = |kind: StoreKind| {
        let mut config = SqliteStoreConfig::new(destination_root)
            .connection_key(Some(&connection_keys[&kind]));
        if let Some(value) = value_keys.get(&kind) {
            config = config.key(Some(value));
        }
        config
    };
    let state = Arc::new(
        SqliteStateStore::open_with_config(&config_for(StoreKind::State))
            .await
            .map_err(|_| VerifyError::OfflineOpenFailed("state"))?,
    );
    let event_cache = Arc::new(
        SqliteEventCacheStore::open_with_config(&config_for(StoreKind::EventCache))
            .await
            .map_err(|_| VerifyError::OfflineOpenFailed("event cache"))?,
    );
    let crypto = Arc::new(
        SqliteCryptoStore::open_with_config(&config_for(StoreKind::Crypto))
            .await
            .map_err(|_| VerifyError::OfflineOpenFailed("crypto"))?,
    );
    crypto_account_precheck(&crypto, &expected.user_id, &expected.device_id)
        .await
        .map_err(|_| VerifyError::IdentityMismatch)?;
    if let Some(key) = &media_key {
        set_key(VERIFY_MEDIA_OWNER, destination_root, Some(key.clone()), true);
    }
    let plain = crate::labs::sqlite_config(destination_root, false);
    let (media, _) = open_media_in(destination_root, destination_root, false, &plain)
        .await
        .map_err(|_| VerifyError::OfflineOpenFailed("media"))?;
    let store_config = StoreConfig::new(CrossProcessLockConfig::SingleProcess)
        .state_store(state)
        .event_cache_store(event_cache)
        .crypto_store(crypto);
    let store_config = match media {
        OpenedMedia::Sqlite(store) => store_config.media_store(Arc::new(store)),
        OpenedMedia::Memory => {
            if expected.media_digests.is_empty() {
                store_config.media_store(MemoryMediaStore::new())
            } else {
                forget(VERIFY_MEDIA_OWNER, destination_root);
                return Err(VerifyError::MediaMismatch);
            }
        }
    };
    let client = matrix_sdk::Client::builder()
        .homeserver_url("http://127.0.0.1:9")
        .store_config(store_config)
        .build()
        .await
        .map_err(|_| VerifyError::OfflineOpenFailed("client"))?;
    let user_id = matrix_sdk::ruma::UserId::parse(&expected.user_id)
        .map_err(|_| VerifyError::OfflineOpenFailed("identity"))?;
    let device_id = matrix_sdk::ruma::OwnedDeviceId::from(expected.device_id.as_str());
    client
        .matrix_auth()
        .restore_session(
            MatrixSession {
                meta: SessionMeta { user_id: user_id.clone(), device_id: device_id.clone() },
                tokens: SessionTokens { access_token: "migration-verify".to_owned(), refresh_token: None },
            },
            RoomLoadSettings::default(),
        )
        .await
        .map_err(|_| VerifyError::IdentityMismatch)?;
    if client.user_id() != Some(&user_id) || client.device_id() != Some(&*device_id) {
        forget(VERIFY_MEDIA_OWNER, destination_root);
        return Err(VerifyError::IdentityMismatch);
    }
    let machine_guard = client.olm_machine_for_testing().await;
    let Some(machine) = machine_guard.as_ref() else {
        forget(VERIFY_MEDIA_OWNER, destination_root);
        return Err(VerifyError::CrossSigningMismatch);
    };
    if machine.cross_signing_status().await.is_complete() != expected.cross_signing_complete {
        forget(VERIFY_MEDIA_OWNER, destination_root);
        return Err(VerifyError::CrossSigningMismatch);
    }
    let crypto = machine.store();
    let megolm_count = crypto
        .export_room_keys(|_| true)
        .await
        .map_err(|_| VerifyError::SessionMismatch)?
        .len();
    if megolm_count != expected.megolm_session_count {
        forget(VERIFY_MEDIA_OWNER, destination_root);
        return Err(VerifyError::SessionMismatch);
    }
    let mut fingerprints = Vec::new();
    for tracked in crypto.load_tracked_users().await.map_err(|_| VerifyError::SessionMismatch)? {
        let devices = crypto
            .get_user_devices(&tracked.user_id)
            .await
            .map_err(|_| VerifyError::SessionMismatch)?;
        for device in devices.values() {
            if let Some(curve) = device.curve25519_key() {
                let sessions = crypto
                    .get_sessions(&curve.to_base64())
                    .await
                    .map_err(|_| VerifyError::SessionMismatch)?;
                for session in sessions.unwrap_or_default() {
                    fingerprints.push(short_fingerprint(&[session.session_id.to_string()]));
                }
            }
        }
    }
    fingerprints.sort();
    fingerprints.dedup();
    if fingerprints != expected.tracked_session_fingerprints {
        forget(VERIFY_MEDIA_OWNER, destination_root);
        return Err(VerifyError::SessionMismatch);
    }
    let mut media_digests = Vec::new();
    for (room, expected_txids) in &expected.queue_transactions {
        let room_id = RoomId::parse(room).map_err(|_| VerifyError::QueueMismatch(room.clone()))?;
        let requests = client
            .state_store()
            .load_send_queue_requests(&room_id)
            .await
            .map_err(|_| VerifyError::QueueMismatch(room.clone()))?;
        let mut txids: Vec<String> =
            requests.iter().map(|r| r.transaction_id.to_string()).collect();
        txids.sort();
        if txids != *expected_txids {
            forget(VERIFY_MEDIA_OWNER, destination_root);
            return Err(VerifyError::QueueMismatch(room.clone()));
        }
        for request in &requests {
            if let QueuedRequestKind::MediaUpload { cache_key, .. } = &request.kind {
                let content = client
                    .media_store()
                    .lock()
                    .await
                    .map_err(|_| VerifyError::MediaMismatch)?
                    .get_media_content(cache_key)
                    .await
                    .map_err(|_| VerifyError::MediaMismatch)?;
                match content {
                    Some(bytes) => media_digests.push(full_digest(&bytes)),
                    None => {
                        forget(VERIFY_MEDIA_OWNER, destination_root);
                        return Err(VerifyError::MediaMismatch);
                    }
                }
            }
        }
    }
    media_digests.sort();
    forget(VERIFY_MEDIA_OWNER, destination_root);
    if media_digests != expected.media_digests {
        return Err(VerifyError::MediaMismatch);
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    use matrix_sdk::media::{MediaFormat, MediaRequestParameters};
    use matrix_sdk::ruma::events::room::MediaSource;
    use matrix_sdk::ruma::OwnedMxcUri;
    use matrix_sdk_base::crypto::store::CryptoStore;
    use matrix_sdk_base::media::store::{IgnoreMediaRetentionPolicy, MediaStore};

    fn unique_scratch(prefix: &str, tag: &str) -> PathBuf {
        static COUNTER: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(0);
        let n = COUNTER.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
        let stamp = SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap()
            .as_nanos();
        let path = std::env::temp_dir().join(format!(
            "lightning-{prefix}-{tag}-{}-{n}-{stamp}",
            std::process::id()
        ));
        let _ = fs::remove_dir_all(&path);
        fs::create_dir_all(&path).expect("test store dir");
        path
    }

    struct Store(PathBuf);

    impl Store {
        fn new(tag: &str) -> Self {
            Store(unique_scratch("mediastore", tag))
        }
    }

    impl Drop for Store {
        fn drop(&mut self) {
            let _ = fs::remove_dir_all(&self.0);
        }
    }

    const KEY_A: [u8; 32] = [0xA5; 32];
    const KEY_B: [u8; 32] = [0x5A; 32];
    const KEY_STATE: [u8; 32] = [0x11; 32];
    const KEY_EVENT: [u8; 32] = [0x22; 32];
    const KEY_CRYPTO: [u8; 32] = [0x33; 32];
    const KEY_MEDIA: [u8; 32] = [0x44; 32];
    const KEY_SEARCH: [u8; 32] = [0x55; 32];
    const MARKER: &[u8] = b"LIGHTNING-PLAINTEXT-MARKER-4f1c";
    const URI: &str = "mxc://example.org/MarkerMediaId";

    fn request(uri: &str) -> MediaRequestParameters {
        MediaRequestParameters {
            source: MediaSource::Plain(OwnedMxcUri::from(uri)),
            format: MediaFormat::File,
        }
    }

    fn bytes_of_every_file(dir: &Path) -> Vec<u8> {
        let mut all = Vec::new();
        for entry in fs::read_dir(dir).unwrap().flatten() {
            let Ok(kind) = entry.file_type() else { continue };
            if !kind.is_file() {
                continue;
            }
            match fs::read(entry.path()) {
                Ok(bytes) => all.extend(bytes),
                Err(err) if err.kind() == io::ErrorKind::NotFound => {}
                Err(err) => panic!("cannot read {}: {err}", entry.path().display()),
            }
        }
        all
    }

    fn contains(haystack: &[u8], needle: &[u8]) -> bool {
        haystack.windows(needle.len()).any(|window| window == needle)
    }

    #[test]
    fn an_unsent_attachment_keeps_the_old_store_one_more_session() {
        for have_key in [false, true] {
            for disk in [OnDisk::Nothing, OnDisk::Matches, OnDisk::Differs] {
                assert_eq!(plan(Legacy::Pending, have_key, disk), Plan::MigrationPending);
                assert_eq!(plan(Legacy::Unknown, have_key, disk), Plan::MigrationPending);
            }
        }
    }

    /// The old expectation dropped a stale or unreadable plaintext store. Age
    /// is not evidence that the send queue abandoned a pin, and unreadable
    /// bytes may still be the only copy, so both are preserved now.
    #[test]
    fn an_abandoned_or_damaged_old_store_is_preserved() {
        for have_key in [false, true] {
            assert_eq!(
                plan(Legacy::Abandoned, have_key, OnDisk::Nothing),
                Plan::MigrationPending
            );
            assert!(!plan(Legacy::Damaged, have_key, OnDisk::Nothing).drop_legacy());
        }
        assert_eq!(
            plan(Legacy::Damaged, false, OnDisk::Nothing),
            Plan::UnreadablePreserved { drop_legacy: false }
        );
        // A readable keyed store is used while the damaged file is kept.
        assert_eq!(
            plan(Legacy::Damaged, true, OnDisk::Nothing),
            Plan::Ready { drop_legacy: false }
        );
    }

    #[test]
    fn without_a_key_the_encrypted_store_is_never_touched() {
        for disk in [
            OnDisk::Nothing,
            OnDisk::Matches,
            OnDisk::Differs,
            OnDisk::Unmarked,
            OnDisk::Unreadable,
        ] {
            assert_eq!(
                plan(Legacy::Absent, false, disk),
                Plan::TemporarilyUnavailable { drop_legacy: false }
            );
        }
    }

    /// The old expectation wiped a store marked for another key. It is now
    /// preserved for the key it belongs to; this session stays in memory.
    #[test]
    fn a_store_for_this_key_is_opened_and_one_for_another_is_preserved() {
        assert_eq!(
            plan(Legacy::Absent, true, OnDisk::Nothing),
            Plan::Ready { drop_legacy: false }
        );
        assert_eq!(
            plan(Legacy::Absent, true, OnDisk::Matches),
            Plan::Ready { drop_legacy: false }
        );
        assert_eq!(
            plan(Legacy::Absent, true, OnDisk::Differs),
            Plan::KeyMismatchPreserved { drop_legacy: false }
        );
        assert_eq!(
            plan(Legacy::Absent, true, OnDisk::Unmarked),
            Plan::UnreadablePreserved { drop_legacy: false }
        );
        assert_eq!(
            plan(Legacy::Absent, true, OnDisk::Unreadable),
            Plan::UnreadablePreserved { drop_legacy: false }
        );
    }

    #[test]
    fn an_idle_old_store_is_dropped_with_or_without_a_key() {
        assert_eq!(
            plan(Legacy::Idle, true, OnDisk::Nothing),
            Plan::Ready { drop_legacy: true }
        );
        assert_eq!(
            plan(Legacy::Idle, false, OnDisk::Nothing),
            Plan::TemporarilyUnavailable { drop_legacy: true }
        );
        assert_eq!(
            plan(Legacy::Leftovers, false, OnDisk::Nothing),
            Plan::UnreadablePreserved { drop_legacy: false }
        );
    }

    #[test]
    fn the_key_id_identifies_a_key_without_revealing_it() {
        assert_eq!(key_id(&KEY_A), key_id(&KEY_A));
        assert_ne!(key_id(&KEY_A), key_id(&KEY_B));
        assert_eq!(key_id(&KEY_A).len(), 32);
    }

    #[test]
    fn a_retiring_handle_cannot_drop_its_successors_key() {
        let path = PathBuf::from("/nonexistent/lightning-mediastore-registry");
        set_key(1, &path, Some(KeyBytes(KEY_A)), true);
        set_key(2, &path, Some(KeyBytes(KEY_B)), true);
        forget(1, &path);
        let (key, admits) = key_for(&path);
        assert_eq!(key.map(|key| key.0), Some(KEY_B));
        assert!(admits);
        forget(2, &path);
        assert!(key_for(&path).0.is_none());
        assert_eq!(active(&path), Active::Memory);
        set_key(3, &path, None, true);
        assert!(!key_for(&path).1);
        forget(3, &path);
    }

    async fn plaintext_store_with(store: &Path, pending: bool) {
        let legacy = SqliteMediaStore::open_with_config(&SqliteStoreConfig::new(store))
            .await
            .unwrap();
        let policy = if pending {
            IgnoreMediaRetentionPolicy::Yes
        } else {
            IgnoreMediaRetentionPolicy::No
        };
        legacy.add_media_content(&request(URI), MARKER.to_vec(), policy).await.unwrap();
        legacy.close().await.unwrap();
    }

    #[tokio::test]
    async fn audit_preserves_idle_legacy_and_mismatched_encrypted_caches() {
        let store = Store::new("audit-preserve");
        plaintext_store_with(&store.0, false).await;
        let legacy_before = fs::read(store.0.join(MEDIA_DB)).unwrap();
        assert_eq!(
            prepare_preserving_caches(&store.0, None, true),
            Prepared::TemporarilyUnavailable
        );
        assert_eq!(fs::read(store.0.join(MEDIA_DB)).unwrap(), legacy_before);

        let dir = store.0.join(DIR_NAME);
        ensure_marked(&dir, &KEY_A).unwrap();
        fs::write(dir.join(MEDIA_DB), MARKER).unwrap();
        let key_id_before = fs::read(dir.join(KEY_ID_FILE)).unwrap();
        assert_eq!(
            prepare_preserving_caches(&store.0, Some(&KEY_B), true),
            Prepared::KeyMismatchPreserved
        );
        assert_eq!(fs::read(dir.join(MEDIA_DB)).unwrap(), MARKER);
        assert_eq!(fs::read(dir.join(KEY_ID_FILE)).unwrap(), key_id_before);
        assert_eq!(fs::read(store.0.join(MEDIA_DB)).unwrap(), legacy_before);
    }

    fn age_pins(store: &Path, days: u64) {
        let at = SystemTime::now() - Duration::from_secs(days * 24 * 60 * 60);
        let secs = at.duration_since(SystemTime::UNIX_EPOCH).unwrap().as_secs() as i64;
        let conn = rusqlite::Connection::open(store.join(MEDIA_DB)).unwrap();
        conn.execute("UPDATE media SET last_access = ?1 WHERE ignore_policy", [secs]).unwrap();
    }

    #[tokio::test]
    async fn the_old_store_is_read_for_unsent_attachments() {
        let store = Store::new("legacy-state");
        let now = SystemTime::now();
        assert_eq!(legacy_state(&store.0, now), Legacy::Absent);
        plaintext_store_with(&store.0, false).await;
        assert_eq!(legacy_state(&store.0, now), Legacy::Idle);
        plaintext_store_with(&store.0, true).await;
        assert_eq!(legacy_state(&store.0, now), Legacy::Pending);
        age_pins(&store.0, 6);
        assert_eq!(legacy_state(&store.0, now), Legacy::Pending);
        age_pins(&store.0, 8);
        assert_eq!(legacy_state(&store.0, now), Legacy::Abandoned);
        fs::write(store.0.join(MEDIA_DB), vec![b'x'; 4096]).unwrap();
        for sidecar in LEGACY_SIDECARS {
            let _ = fs::remove_file(store.0.join(sidecar));
        }
        assert_eq!(legacy_state(&store.0, now), Legacy::Damaged);
        fs::write(store.0.join(MEDIA_DB), b"").unwrap();
        assert_eq!(legacy_state(&store.0, now), Legacy::Idle);
        fs::remove_file(store.0.join(MEDIA_DB)).unwrap();
        fs::write(store.0.join(LEGACY_SIDECARS[0]), b"x").unwrap();
        assert_eq!(legacy_state(&store.0, now), Legacy::Leftovers);
        assert!(remove_legacy(&store.0));
        assert_eq!(legacy_state(&store.0, now), Legacy::Absent);
        assert!(remove_legacy(&store.0));
    }

    /// The old expectation deleted a pinned store after seven idle days. That
    /// is the only copy of an unsent attachment, so the store is used again
    /// and kept whatever its age.
    #[tokio::test]
    async fn stale_pinned_legacy_item_is_preserved() {
        let store = Store::new("stale-pin");
        plaintext_store_with(&store.0, true).await;
        age_pins(&store.0, 8);
        assert_eq!(legacy_state(&store.0, SystemTime::now()), Legacy::Abandoned);
        set_key(15, &store.0, Some(KeyBytes(KEY_A)), true);
        let plain = SqliteStoreConfig::new(&store.0);
        let (media, active) = open_media(&store.0, &plain).await.unwrap();
        assert_eq!(active, Active::Legacy);
        assert_eq!(active.state_name(), "migration_pending");
        let OpenedMedia::Sqlite(media) = media else { panic!("the preserved store was not opened") };
        assert_eq!(
            media.get_media_content(&request(URI)).await.unwrap().as_deref(),
            Some(MARKER)
        );
        assert!(contains(&bytes_of_every_file(&store.0), MARKER));
        forget(15, &store.0);
    }

    /// The old expectation deleted a file that was not a readable database.
    /// It may still hold an unsent payload, so it is preserved in place.
    #[tokio::test]
    async fn an_old_store_that_is_not_a_database_is_preserved() {
        let store = Store::new("damaged");
        fs::write(store.0.join(MEDIA_DB), vec![b'x'; 4096]).unwrap();
        set_key(16, &store.0, None, false);
        let plain = SqliteStoreConfig::new(&store.0);
        let (media, active) = open_media(&store.0, &plain).await.unwrap();
        assert_eq!(active, Active::UnreadablePreserved);
        assert_eq!(active.state_name(), "unreadable_preserved");
        assert!(matches!(media, OpenedMedia::Memory));
        assert!(store.0.join(MEDIA_DB).exists(), "the unreadable store was deleted");
        forget(16, &store.0);
    }

    #[tokio::test]
    async fn an_idle_old_store_is_deleted_when_the_encrypted_store_opens() {
        let store = Store::new("migrate");
        plaintext_store_with(&store.0, false).await;
        assert!(contains(&bytes_of_every_file(&store.0), MARKER));
        set_key(10, &store.0, Some(KeyBytes(KEY_A)), true);
        let plain = SqliteStoreConfig::new(&store.0);
        let (_media, active) = open_media(&store.0, &plain).await.unwrap();
        assert_eq!(active, Active::Encrypted { admits_encrypted: true });
        assert!(!store.0.join(MEDIA_DB).exists());
        assert!(!contains(&bytes_of_every_file(&store.0), MARKER));
        forget(10, &store.0);
    }

    #[tokio::test]
    async fn an_unsent_attachment_survives_the_upgrade() {
        let store = Store::new("pending");
        plaintext_store_with(&store.0, true).await;
        set_key(11, &store.0, Some(KeyBytes(KEY_A)), true);
        let plain = SqliteStoreConfig::new(&store.0);
        let (media, active) = open_media(&store.0, &plain).await.unwrap();
        assert_eq!(active, Active::Legacy);
        let OpenedMedia::Sqlite(media) = media else { panic!("the old store was not opened") };
        assert_eq!(media.get_media_content(&request(URI)).await.unwrap().as_deref(), Some(MARKER));
        assert!(!store.0.join(DIR_NAME).exists(), "the encrypted store was created early");
        forget(11, &store.0);
    }

    #[tokio::test]
    async fn a_locked_keyring_keeps_a_fresh_unsent_attachment_available() {
        let store = Store::new("pending-no-key");
        plaintext_store_with(&store.0, true).await;
        set_key(18, &store.0, None, false);
        let plain = SqliteStoreConfig::new(&store.0);
        let (media, active) = open_media(&store.0, &plain).await.unwrap();
        assert_eq!(active, Active::Legacy);
        let OpenedMedia::Sqlite(media) = media else { panic!("the old store was not opened") };
        assert_eq!(media.get_media_content(&request(URI)).await.unwrap().as_deref(), Some(MARKER));
        assert!(!store.0.join(DIR_NAME).exists(), "an encrypted store was created without a key");
        forget(18, &store.0);
    }

    #[tokio::test]
    async fn media_is_encrypted_at_rest_and_survives_a_restart() {
        let store = Store::new("at-rest");
        let plain = SqliteStoreConfig::new(&store.0);
        set_key(12, &store.0, Some(KeyBytes(KEY_A)), true);
        {
            let (media, _) = open_media(&store.0, &plain).await.unwrap();
            let OpenedMedia::Sqlite(media) = media else { panic!("not opened on disk") };
            media
                .add_media_content(&request(URI), MARKER.to_vec(), IgnoreMediaRetentionPolicy::Yes)
                .await
                .unwrap();
        }
        let dir = store.0.join(DIR_NAME);
        let on_disk_bytes = bytes_of_every_file(&dir);
        assert!(!on_disk_bytes.is_empty());
        assert!(!contains(&on_disk_bytes, MARKER), "media reached disk in plaintext");
        assert!(!contains(&on_disk_bytes, URI.as_bytes()), "the media's URI reached disk");
        assert!(!store.0.join(MEDIA_DB).exists(), "a plaintext store was created");

        let (media, _) = open_media(&store.0, &plain).await.unwrap();
        let OpenedMedia::Sqlite(media) = media else { panic!("not reopened") };
        assert_eq!(media.get_media_content(&request(URI)).await.unwrap().as_deref(), Some(MARKER));
        forget(12, &store.0);
    }

    /// The old expectation wiped and re-keyed a store whose key record was
    /// gone. It still holds only-copy bytes for the old key, so a new key
    /// preserves it and this session stays in memory; the old key can read it.
    #[tokio::test]
    async fn key_mismatch_preserves_old_store() {
        let store = Store::new("rekey");
        let plain = SqliteStoreConfig::new(&store.0);
        set_key(13, &store.0, Some(KeyBytes(KEY_A)), true);
        {
            let (media, _) = open_media(&store.0, &plain).await.unwrap();
            let OpenedMedia::Sqlite(media) = media else { panic!("not opened") };
            media
                .add_media_content(&request(URI), MARKER.to_vec(), IgnoreMediaRetentionPolicy::Yes)
                .await
                .unwrap();
            media.close().await.unwrap();
        }
        let dir = store.0.join(DIR_NAME);
        let key_id_before = fs::read(dir.join(KEY_ID_FILE)).unwrap();

        set_key(13, &store.0, Some(KeyBytes(KEY_B)), true);
        let (media, active) = open_media(&store.0, &plain).await.unwrap();
        assert_eq!(active, Active::KeyMismatchPreserved);
        assert_eq!(active.state_name(), "key_mismatch_preserved");
        assert!(matches!(media, OpenedMedia::Memory));
        assert_eq!(fs::read(dir.join(KEY_ID_FILE)).unwrap(), key_id_before);
        assert!(dir.join(MEDIA_DB).is_file(), "the mismatched store was removed");
        let on_disk_bytes = bytes_of_every_file(&dir);
        assert!(!contains(&on_disk_bytes, MARKER), "media reached disk in plaintext");
        assert!(!contains(&on_disk_bytes, URI.as_bytes()), "the media's URI reached disk");
        assert_eq!(on_disk(&dir, &KEY_A), OnDisk::Matches);

        set_key(13, &store.0, Some(KeyBytes(KEY_A)), true);
        let (media, active) = open_media(&store.0, &plain).await.unwrap();
        assert_eq!(active, Active::Encrypted { admits_encrypted: true });
        let OpenedMedia::Sqlite(media) = media else { panic!("the preserved store did not reopen") };
        assert_eq!(
            media.get_media_content(&request(URI)).await.unwrap().as_deref(),
            Some(MARKER)
        );
        forget(13, &store.0);
    }

    #[tokio::test]
    async fn the_keyed_store_keeps_a_large_payload() {
        use crate::rooms::{
            media_retention_policy, MEDIA_STORE_ENCODED_MAX_BYTES, MEDIA_STORE_MAX_FILE_BYTES,
        };
        let store = Store::new("large");
        let plain = SqliteStoreConfig::new(&store.0);
        set_key(17, &store.0, Some(KeyBytes(KEY_A)), true);
        let (media, active) = open_media(&store.0, &plain).await.unwrap();
        assert!(
            matches!(active, Active::Encrypted { .. }),
            "the keyed media store opened unencrypted"
        );
        let OpenedMedia::Sqlite(media) = media else { panic!("not opened on disk") };
        media.set_media_retention_policy(media_retention_policy()).await.unwrap();
        let size: usize = 40 * 1024 * 1024;
        let payload: Vec<u8> = (0..size).map(|i| (i % 251) as u8).collect();
        let started = std::time::Instant::now();
        media
            .add_media_content(&request(URI), payload.clone(), IgnoreMediaRetentionPolicy::No)
            .await
            .unwrap();
        let wrote = started.elapsed();
        let started = std::time::Instant::now();
        let kept = media.get_media_content(&request(URI)).await.unwrap();
        let read = started.elapsed();
        assert!(kept.is_some(), "the keyed store refused a 40 MiB payload");
        assert!(kept.as_deref() == Some(payload.as_slice()), "the payload did not read back whole");
        drop(media);
        let conn = rusqlite::Connection::open(store.0.join(DIR_NAME).join(MEDIA_DB)).unwrap();
        let encoded: i64 = conn
            .query_row("SELECT length(data) FROM media", [], |row| row.get(0))
            .unwrap();
        let ratio = encoded as f64 / size as f64;
        eprintln!(
            "keyed media store: {size} plaintext bytes encode to {encoded} ({ratio:.4}x); \
             write {wrote:?}, read {read:?}"
        );
        // 0.20's store-encryption encodes values as raw MessagePack ciphertext,
        // not the previous base64 form, so encryption adds only a few bytes.
        assert!((1.0..1.01).contains(&ratio), "encoded/plain ratio {ratio}");
        let at_cap = (MEDIA_STORE_MAX_FILE_BYTES as f64 * ratio) as u64;
        assert!(
            at_cap + 512 * 1024 <= MEDIA_STORE_ENCODED_MAX_BYTES,
            "{at_cap} encoded bytes at the cap against a policy of {MEDIA_STORE_ENCODED_MAX_BYTES}",
        );
        forget(17, &store.0);
    }

    #[tokio::test]
    #[ignore = "benchmark: run with --release --ignored --nocapture"]
    async fn the_keyed_store_speed_at_40_and_100_mib() {
        use crate::rooms::media_retention_policy;
        for (n, mib) in [(40usize, 40usize), (100, 100)] {
            let store = Store::new(&format!("speed-{n}"));
            let plain = SqliteStoreConfig::new(&store.0);
            set_key(30 + n, &store.0, Some(KeyBytes(KEY_A)), true);
            let (media, _) = open_media(&store.0, &plain).await.unwrap();
            let OpenedMedia::Sqlite(media) = media else { panic!("not opened on disk") };
            media.set_media_retention_policy(media_retention_policy()).await.unwrap();
            let size = mib * 1024 * 1024;
            let payload: Vec<u8> = (0..size).map(|i| (i % 251) as u8).collect();
            let started = std::time::Instant::now();
            media
                .add_media_content(&request(URI), payload.clone(), IgnoreMediaRetentionPolicy::No)
                .await
                .unwrap();
            let wrote = started.elapsed();
            let started = std::time::Instant::now();
            let kept = media.get_media_content(&request(URI)).await.unwrap();
            let read = started.elapsed();
            assert!(kept.as_deref() == Some(payload.as_slice()), "{mib} MiB did not read back whole");
            eprintln!(
                "keyed media store {mib} MiB: write {wrote:?} ({:.1} MiB/s), read {read:?} ({:.1} MiB/s)",
                mib as f64 / wrote.as_secs_f64(),
                mib as f64 / read.as_secs_f64(),
            );
            drop(media);
            forget(30 + n, &store.0);
        }
    }

    #[tokio::test]
    async fn without_a_key_nothing_is_written_and_nothing_is_deleted() {
        let store = Store::new("no-key");
        let plain = SqliteStoreConfig::new(&store.0);
        set_key(14, &store.0, Some(KeyBytes(KEY_A)), false);
        {
            let (media, active) = open_media(&store.0, &plain).await.unwrap();
            assert_eq!(active, Active::Encrypted { admits_encrypted: false });
            let OpenedMedia::Sqlite(media) = media else { panic!("not opened") };
            media
                .add_media_content(&request(URI), MARKER.to_vec(), IgnoreMediaRetentionPolicy::Yes)
                .await
                .unwrap();
        }
        let dir = store.0.join(DIR_NAME);
        set_key(14, &store.0, None, false);
        let (media, active) = open_media(&store.0, &plain).await.unwrap();
        assert_eq!(active, Active::TemporarilyUnavailable);
        assert_eq!(active.state_name(), "temporarily_unavailable");
        assert!(matches!(media, OpenedMedia::Memory));
        assert!(!store.0.join(MEDIA_DB).exists(), "fell back to a plaintext file");
        assert_eq!(on_disk(&dir, &KEY_A), OnDisk::Matches, "the key record was touched");
        assert!(dir.join(MEDIA_DB).exists(), "the encrypted store was deleted");
        set_key(14, &store.0, Some(KeyBytes(KEY_A)), false);
        let (media, active) = open_media(&store.0, &plain).await.unwrap();
        assert_eq!(active, Active::Encrypted { admits_encrypted: false });
        let OpenedMedia::Sqlite(media) = media else { panic!("the preserved store did not reopen") };
        assert_eq!(
            media.get_media_content(&request(URI)).await.unwrap().as_deref(),
            Some(MARKER),
            "the keyless session discarded the pending payload",
        );
        forget(14, &store.0);
    }

    #[tokio::test]
    async fn rel_s03_a_conflicting_media_layout_is_reported_as_blocked_and_preserves_both() {
        let store = Store::new("layout-blocked");
        set_key(19, &store.0, Some(KeyBytes(KEY_A)), true);
        let root = store.0.join(DIR_NAME);
        let cache = store.0.join(crate::cachelayout::CACHE_DIR).join(DIR_NAME);
        for dir in [&root, &cache] {
            ensure_marked(dir, &KEY_A).unwrap();
            fs::write(dir.join(MEDIA_DB), MARKER).unwrap();
        }
        let root_before = fs::read(root.join(MEDIA_DB)).unwrap();
        let cache_before = fs::read(cache.join(MEDIA_DB)).unwrap();

        let (config, probe) = open_in(&store.0, None).await.expect("open");
        assert_eq!(active(&store.0), Active::LayoutBlocked);
        assert_eq!(active(&store.0).state_name(), "layout_blocked");
        drop((config, probe));

        assert!(root.is_dir() && cache.is_dir(), "a media store was deleted");
        assert_eq!(fs::read(root.join(MEDIA_DB)).unwrap(), root_before);
        assert_eq!(fs::read(cache.join(MEDIA_DB)).unwrap(), cache_before);
        forget(19, &store.0);
    }

    fn context(serial: u64, require: Option<(&str, &str)>) -> Arc<crate::labs::OpenContext> {
        Arc::new(crate::labs::OpenContext {
            serial,
            require_account: require.map(|(u, d)| (u.to_owned(), d.to_owned())),
            low_memory_sqlite: true,
            ..Default::default()
        })
    }

    async fn open_in(
        store: &Path,
        context: Option<Arc<crate::labs::OpenContext>>,
    ) -> Result<(StoreConfig, StoreProbe), String> {
        crate::labs::scope_open(
            context,
            open_account_stores_with(store, CrossProcessLockConfig::SingleProcess, true),
        )
        .await
    }

    async fn plant_account(store: &Path, user: &str, device: &str) {
        let crypto = SqliteCryptoStore::open_with_config(&SqliteStoreConfig::new(store))
            .await
            .unwrap();
        let user: matrix_sdk::ruma::OwnedUserId = user.try_into().unwrap();
        let device: matrix_sdk::ruma::OwnedDeviceId = device.into();
        let machine = matrix_sdk_base::crypto::OlmMachineBuilder::new(&user, &device)
            .with_crypto_store(crypto)
            .build()
            .await
            .unwrap();
        drop(machine);
    }

    fn entries(dir: &Path) -> Vec<String> {
        let mut names: Vec<String> = fs::read_dir(dir)
            .unwrap()
            .map(|e| e.unwrap().file_name().to_string_lossy().into_owned())
            .collect();
        names.sort();
        names
    }

    #[tokio::test]
    async fn a_missing_crypto_store_is_refused_and_nothing_is_created() {
        let _labs = crate::labs::LabsTestGuard::enabled();
        let store = Store::new("labs-missing");
        let ctx = context(501, Some(("@u:hs", "DEV")));
        let err = open_in(&store.0, Some(Arc::clone(&ctx))).await.err().expect("refused");
        assert_eq!(ctx.refusal(), Some(crate::labs::REFUSAL_CRYPTO_MISSING), "{err}");
        assert!(!err.contains("crypto_account_missing"), "a marker in the text: {err}");
        assert!(entries(&store.0).is_empty(), "the refused open created {:?}", entries(&store.0));
        assert!(!crate::cachelayout::recorded_durable(&store.0));
        fs::write(store.0.join(CRYPTO_DATABASE_NAME), b"").unwrap();
        let ctx = context(501, Some(("@u:hs", "DEV")));
        open_in(&store.0, Some(Arc::clone(&ctx))).await.err().unwrap();
        assert_eq!(ctx.refusal(), Some(crate::labs::REFUSAL_CRYPTO_MISSING));
        assert_eq!(fs::metadata(store.0.join(CRYPTO_DATABASE_NAME)).unwrap().len(), 0);
        assert!(!crate::storeclose::any_held_id(&crate::storeclose::path_id(&store.0).unwrap()),
                "a refused open keeps no reservation");
    }

    #[tokio::test]
    async fn a_missing_store_directory_is_refused_and_not_created() {
        let _labs = crate::labs::LabsTestGuard::enabled();
        let parent = Store::new("labs-nodir");
        let missing = parent.0.join("never-created");
        let ctx = context(503, Some(("@u:hs", "DEV")));
        open_in(&missing, Some(Arc::clone(&ctx))).await.err().expect("refused");
        assert_eq!(ctx.refusal(), Some(crate::labs::REFUSAL_CRYPTO_MISSING));
        assert!(!missing.exists(), "the refused open created the store directory");
        assert!(entries(&parent.0).is_empty(), "{:?}", entries(&parent.0));
    }

    #[cfg(unix)]
    #[tokio::test]
    async fn a_symlinked_store_directory_opens_in_the_background() {
        let _labs = crate::labs::LabsTestGuard::enabled();
        let store = Store::new("labs-symlinked");
        plant_account(&store.0, "@u:hs", "DEV").await;
        let links = Store::new("labs-symlinked-link");
        let link = links.0.join("store");
        std::os::unix::fs::symlink(&store.0, &link).unwrap();
        let ctx = context(504, Some(("@u:hs", "DEV")));
        let opened = open_in(&link, Some(Arc::clone(&ctx))).await;
        assert_eq!(ctx.refusal(), None, "{:?}", opened.as_ref().err());
        assert!(opened.is_ok());
    }

    #[tokio::test]
    async fn only_the_recorded_identity_passes_the_precheck() {
        let _labs = crate::labs::LabsTestGuard::enabled();
        let store = Store::new("labs-identity");
        plant_account(&store.0, "@u:hs", "DEV").await;
        for (user, device) in [("@u:hs", "OTHER"), ("@v:hs", "DEV")] {
            let ctx = context(502, Some((user, device)));
            open_in(&store.0, Some(Arc::clone(&ctx))).await.err().unwrap();
            assert_eq!(ctx.refusal(), Some(crate::labs::REFUSAL_CRYPTO_MISMATCH),
                       "{user} {device}");
        }
        let ctx = context(502, Some(("@u:hs", "DEV")));
        let (config, probe) = open_in(&store.0, Some(Arc::clone(&ctx)))
            .await
            .expect("the recorded identity opens");
        assert_eq!(ctx.refusal(), None);
        drop((config, probe));
    }

    #[tokio::test]
    async fn a_store_reserved_by_another_serial_is_refused_before_any_file_is_touched() {
        let _labs = crate::labs::LabsTestGuard::enabled();
        let store = Store::new("labs-reserved");
        let held = crate::storeclose::reserve(crate::storeclose::path_id(&store.0).unwrap(), 601)
            .unwrap();
        let ctx = context(602, None);
        open_in(&store.0, Some(Arc::clone(&ctx))).await.err().unwrap();
        assert_eq!(ctx.refusal(), Some(crate::labs::REFUSAL_STORE_IN_USE));
        assert!(entries(&store.0).is_empty(), "{:?}", entries(&store.0));
        assert!(!crate::cachelayout::recorded_durable(&store.0), "cachelayout ran for the loser");
        let (config, mut probe) = open_in(&store.0, Some(context(601, None))).await.expect("holder");
        drop(held);
        let id = crate::storeclose::path_id(&store.0).unwrap();
        assert!(crate::storeclose::any_held_id(&id), "the open build's reservation");
        assert!(crate::storeclose::reserve(id.clone(), 603).is_err());
        drop(config);
        drop(std::mem::take(&mut probe));
        assert!(!crate::storeclose::any_held_id(&id), "a build dropped before register releases it");
    }

    #[tokio::test]
    async fn with_labs_off_no_reservation_or_precheck_runs() {
        let _labs = crate::labs::LabsTestGuard::off();
        let store = Store::new("labs-off");
        let before = crate::storeclose::reserve_calls();
        let (config, probe) = open_in(&store.0, Some(context(701, Some(("@u:hs", "DEV")))))
            .await
            .expect("today's open");
        assert_eq!(crate::storeclose::reserve_calls(), before, "reserve was called with Labs off");
        let id = crate::storeclose::path_id(&store.0).unwrap();
        assert!(!crate::storeclose::any_held_id(&id), "an unregistered flag-off build holds nothing");
        drop((config, probe));
        let (config, probe) = open_in(&store.0, None).await.expect("no context");
        assert_eq!(crate::storeclose::reserve_calls(), before);
        drop((config, probe));
    }

    #[tokio::test]
    async fn opening_the_stores_drops_expired_kept_files() {
        let _labs = crate::labs::LabsTestGuard::off();
        let store = Store::new("kept-expiry");
        let (config, probe) = open_in(&store.0, None).await.expect("first open");
        drop((config, probe));
        let dir = crate::cachelayout::placement_of(&store.0)
            .kept_files
            .join(crate::mediafiles::DIR_NAME);
        fs::create_dir_all(&dir).unwrap();
        let stale = dir.join(crate::mediafiles::entry_name("mxc://hs/stale"));
        let fresh = dir.join(crate::mediafiles::entry_name("mxc://hs/fresh"));
        fs::write(&stale, b"old").unwrap();
        fs::write(&fresh, b"new").unwrap();
        fs::OpenOptions::new()
            .write(true)
            .open(&stale)
            .unwrap()
            .set_modified(
                std::time::SystemTime::now() - crate::mediafiles::MAX_AGE
                    - std::time::Duration::from_secs(86_400),
            )
            .unwrap();
        let (config, probe) = open_in(&store.0, None).await.expect("second open");
        drop((config, probe));
        assert!(!stale.exists(), "an expired kept file survived the open");
        assert!(fresh.exists());
    }

    mod rel_s01 {
        use super::*;

        #[tokio::test]
        async fn queued_attachment_pin_survives_sdk_clean() {
            let store = Store::new("rel-s01-pin-clean");
            let plain = SqliteStoreConfig::new(&store.0);
            set_key(18, &store.0, Some(KeyBytes(KEY_A)), true);
            let queued = "mxc://example.org/NotUploadedYet";
            let received = "mxc://example.org/DownloadedEarlier";
            let (media, _) = open_media(&store.0, &plain).await.unwrap();
            let OpenedMedia::Sqlite(media) = media else { panic!("not opened on disk") };
            media
                .set_media_retention_policy(
                    crate::rooms::media_retention_policy().with_cleanup_frequency(None),
                )
                .await
                .unwrap();
            media
                .add_media_content(
                    &request(queued),
                    MARKER.to_vec(),
                    IgnoreMediaRetentionPolicy::Yes,
                )
                .await
                .unwrap();
            media
                .add_media_content(
                    &request(received),
                    b"downloaded bytes".to_vec(),
                    IgnoreMediaRetentionPolicy::No,
                )
                .await
                .unwrap();
            let empty = matrix_sdk::media::MediaRetentionPolicy::empty()
                .with_max_cache_size(Some(0))
                .with_max_file_size(Some(0));
            assert!(media.set_media_retention_policy(empty).await.is_ok());
            assert!(media.clean().await.is_ok());
            assert!(media
                .set_media_retention_policy(crate::rooms::media_retention_policy())
                .await
                .is_ok());
            assert_eq!(
                media.get_media_content(&request(queued)).await.unwrap().as_deref(),
                Some(MARKER),
                "the SDK clean dropped an attachment the send queue pinned"
            );
            assert_eq!(
                media.get_media_content(&request(received)).await.unwrap(),
                None,
                "an unpinned item survived, so this fixture proves nothing about pins"
            );
            drop(media);

            let (media, _) = open_media(&store.0, &plain).await.unwrap();
            let OpenedMedia::Sqlite(media) = media else { panic!("not reopened") };
            assert_eq!(
                media.get_media_content(&request(queued)).await.unwrap().as_deref(),
                Some(MARKER),
                "the pinned attachment did not survive a restart"
            );
            drop(media);
            forget(18, &store.0);
        }
    }

    mod rel_s02 {
        use super::*;

        const LEGACY: [Legacy; 7] = [
            Legacy::Absent,
            Legacy::Leftovers,
            Legacy::Idle,
            Legacy::Abandoned,
            Legacy::Damaged,
            Legacy::Pending,
            Legacy::Unknown,
        ];
        const DISK: [OnDisk; 5] = [
            OnDisk::Nothing,
            OnDisk::Matches,
            OnDisk::Differs,
            OnDisk::Unmarked,
            OnDisk::Unreadable,
        ];

        fn may_hold_pinned(legacy: Legacy) -> bool {
            matches!(
                legacy,
                Legacy::Leftovers
                    | Legacy::Abandoned
                    | Legacy::Damaged
                    | Legacy::Pending
                    | Legacy::Unknown
            )
        }

        #[test]
        fn preservation_plan_table() {
            for legacy in LEGACY {
                for have_key in [false, true] {
                    for disk in DISK {
                        let decided = plan(legacy, have_key, disk);
                        let what = format!("{legacy:?} key={have_key} disk={disk:?}");
                        // Account removal is the only path that deletes pinned
                        // media; it is outside this decision.
                        if may_hold_pinned(legacy) {
                            assert!(!decided.drop_legacy(), "{what}");
                        }
                        if !have_key {
                            assert!(
                                !matches!(decided, Plan::KeyMismatchPreserved { .. }),
                                "a keyless session is not a mismatch: {what}"
                            );
                        }
                        if matches!(disk, OnDisk::Differs | OnDisk::Unmarked) {
                            assert!(
                                !matches!(decided, Plan::Ready { .. }),
                                "another key's store was treated as ready: {what}"
                            );
                        }
                        if have_key
                            && disk == OnDisk::Unmarked
                            && !matches!(
                                legacy,
                                Legacy::Pending | Legacy::Abandoned | Legacy::Unknown
                            )
                        {
                            assert!(
                                matches!(decided, Plan::UnreadablePreserved { .. }),
                                "an unmarked store was called a confirmed mismatch: {what}"
                            );
                        }
                        if have_key
                            && disk == OnDisk::Differs
                            && !matches!(
                                legacy,
                                Legacy::Pending | Legacy::Abandoned | Legacy::Unknown
                            )
                        {
                            assert!(
                                matches!(decided, Plan::KeyMismatchPreserved { .. }),
                                "{what}"
                            );
                        }
                        if legacy == Legacy::Idle {
                            assert!(decided.drop_legacy(), "an idle store kept a pin: {what}");
                        }
                        if legacy == Legacy::Absent {
                            assert!(!decided.drop_legacy(), "{what}");
                        }
                    }
                }
            }
            assert_eq!(
                plan(Legacy::Absent, true, OnDisk::Matches),
                Plan::Ready { drop_legacy: false }
            );
            assert_eq!(
                plan(Legacy::Pending, true, OnDisk::Nothing),
                Plan::MigrationPending
            );
            assert_eq!(
                plan(Legacy::Absent, false, OnDisk::Nothing),
                Plan::TemporarilyUnavailable { drop_legacy: false }
            );
            assert_eq!(
                plan(Legacy::Absent, true, OnDisk::Differs),
                Plan::KeyMismatchPreserved { drop_legacy: false }
            );
            assert_eq!(
                plan(Legacy::Absent, true, OnDisk::Unreadable),
                Plan::UnreadablePreserved { drop_legacy: false }
            );
        }

        #[test]
        fn locked_keyring_is_temporary_not_mismatch() {
            // A locked keyring and a missing access token both reach this
            // decision as "no key this session"; C++ keeps those two apart.
            // A confirmed key removal leaves a different key on disk, which is
            // the only mismatch. None of them deletes bytes.
            for disk in DISK {
                let decided = plan(Legacy::Absent, false, disk);
                assert_eq!(
                    decided,
                    Plan::TemporarilyUnavailable { drop_legacy: false },
                    "{disk:?}"
                );
            }
            for legacy in [Legacy::Abandoned, Legacy::Damaged] {
                let decided = plan(legacy, false, OnDisk::Differs);
                assert!(!decided.drop_legacy(), "{legacy:?}");
                assert!(
                    !matches!(decided, Plan::KeyMismatchPreserved { .. }),
                    "{legacy:?}"
                );
            }
            assert_eq!(
                plan(Legacy::Absent, true, OnDisk::Differs),
                Plan::KeyMismatchPreserved { drop_legacy: false }
            );
            assert_eq!(
                plan(Legacy::Absent, true, OnDisk::Unmarked),
                Plan::UnreadablePreserved { drop_legacy: false }
            );
        }

        #[tokio::test]
        async fn matching_marker_but_unreadable_database_is_preserved() {
            let store = Store::new("rel-s02-unreadable-keyed");
            let plain = SqliteStoreConfig::new(&store.0);
            set_key(42, &store.0, Some(KeyBytes(KEY_A)), true);
            let dir = store.0.join(DIR_NAME);
            ensure_marked(&dir, &KEY_A).unwrap();
            let garbage = vec![b'x'; 4096];
            fs::write(dir.join(MEDIA_DB), &garbage).unwrap();
            let key_id_before = fs::read(dir.join(KEY_ID_FILE)).unwrap();

            let (media, active) = open_media(&store.0, &plain).await.unwrap();
            assert_eq!(active, Active::UnreadablePreserved);
            assert_eq!(active.state_name(), "unreadable_preserved");
            assert!(matches!(media, OpenedMedia::Memory));
            assert_eq!(fs::read(dir.join(MEDIA_DB)).unwrap(), garbage);
            assert_eq!(fs::read(dir.join(KEY_ID_FILE)).unwrap(), key_id_before);
            assert_eq!(on_disk(&dir, &KEY_A), OnDisk::Matches);
            forget(42, &store.0);
        }

        #[test]
        fn malformed_markers_are_unreadable_not_mismatches() {
            let store = Store::new("rel-s02-marker-format");
            let dir = store.0.join(DIR_NAME);
            ensure_marked(&dir, &KEY_A).unwrap();
            fs::write(dir.join(MEDIA_DB), b"x").unwrap();
            let malformed = [
                String::new(),
                "0".to_owned(),
                "a".repeat(31),
                "a".repeat(33),
                "z".repeat(32),
                "0011".to_owned(),
            ];
            for marker in &malformed {
                fs::write(dir.join(KEY_ID_FILE), marker).unwrap();
                assert_eq!(on_disk(&dir, &KEY_A), OnDisk::Unreadable, "{marker:?}");
            }
            fs::write(dir.join(KEY_ID_FILE), key_id(&KEY_A)).unwrap();
            assert_eq!(on_disk(&dir, &KEY_A), OnDisk::Matches);
            fs::write(dir.join(KEY_ID_FILE), key_id(&KEY_B)).unwrap();
            assert_eq!(on_disk(&dir, &KEY_A), OnDisk::Differs);
        }

        #[tokio::test]
        async fn invalid_marker_is_preserved_and_falls_back_to_memory() {
            let markers = [
                ("empty", String::new()),
                ("truncated", "a".repeat(31)),
                ("malformed", "z".repeat(32)),
            ];
            for (index, (name, marker)) in markers.iter().enumerate() {
                let store = Store::new(&format!("rel-s02-invalid-marker-{name}"));
                let plain = SqliteStoreConfig::new(&store.0);
                let owner = 50 + index;
                set_key(owner, &store.0, Some(KeyBytes(KEY_A)), true);
                {
                    let (media, _) = open_media(&store.0, &plain).await.unwrap();
                    let OpenedMedia::Sqlite(media) = media else { panic!("not opened") };
                    media
                        .add_media_content(
                            &request(URI),
                            MARKER.to_vec(),
                            IgnoreMediaRetentionPolicy::Yes,
                        )
                        .await
                        .unwrap();
                }
                let dir = store.0.join(DIR_NAME);
                fs::write(dir.join(KEY_ID_FILE), marker).unwrap();
                let marker_bytes = fs::read(dir.join(KEY_ID_FILE)).unwrap();
                assert!(fs::metadata(dir.join(MEDIA_DB)).unwrap().len() > 0);

                let (media, active) = open_media(&store.0, &plain).await.unwrap();
                assert_eq!(active, Active::UnreadablePreserved, "{name}");
                assert_eq!(active.state_name(), "unreadable_preserved", "{name}");
                assert!(matches!(media, OpenedMedia::Memory), "{name}");
                assert_eq!(fs::read(dir.join(KEY_ID_FILE)).unwrap(), marker_bytes, "{name}");
                assert!(dir.join(MEDIA_DB).is_file(), "{name}: the store was removed");

                fs::write(dir.join(KEY_ID_FILE), key_id(&KEY_A)).unwrap();
                let (media, active) = open_media(&store.0, &plain).await.unwrap();
                assert_eq!(active, Active::Encrypted { admits_encrypted: true }, "{name}");
                let OpenedMedia::Sqlite(media) = media else { panic!("{name}: not reopened") };
                assert_eq!(
                    media.get_media_content(&request(URI)).await.unwrap().as_deref(),
                    Some(MARKER),
                    "{name}"
                );
                forget(owner, &store.0);
            }
        }

        #[tokio::test]
        async fn unknown_legacy_that_cannot_open_falls_back_to_memory() {
            let store = Store::new("rel-s02-unknown-legacy");
            let legacy = store.0.join(MEDIA_DB);
            fs::create_dir(&legacy).unwrap();
            fs::write(legacy.join("marker"), MARKER).unwrap();
            set_key(43, &store.0, Some(KeyBytes(KEY_A)), true);
            let plain = SqliteStoreConfig::new(&store.0);
            assert_eq!(legacy_state(&store.0, SystemTime::now()), Legacy::Unknown);

            let (media, active) = open_media(&store.0, &plain).await.unwrap();
            assert_eq!(active, Active::UnreadablePreserved);
            assert_eq!(active.state_name(), "unreadable_preserved");
            assert!(matches!(media, OpenedMedia::Memory));
            assert!(legacy.is_dir(), "the unknown legacy path was replaced or removed");
            assert_eq!(fs::read(legacy.join("marker")).unwrap(), MARKER);
            assert!(!store.0.join(DIR_NAME).exists(), "an encrypted store was created");
            forget(43, &store.0);
        }
    }

    mod rel_s05 {
        use super::*;

        #[tokio::test]
        async fn an_unreadable_legacy_store_is_preserved_and_the_session_stays_in_memory() {
            let store = Store::new("rel-s05-unreadable-legacy");
            let db = store.0.join(MEDIA_DB);
            fs::create_dir(&db).unwrap();
            fs::write(db.join("sealed"), MARKER).unwrap();
            set_key(951, &store.0, Some(KeyBytes(KEY_A)), true);
            let plain = SqliteStoreConfig::new(&store.0);
            let (media, active) = open_media(&store.0, &plain).await.expect("the account opens");
            assert_eq!(active, Active::UnreadablePreserved);
            assert_eq!(active.state_name(), "unreadable_preserved");
            assert!(!active.persists(), "an unreadable store was reported as kept");
            assert!(matches!(media, OpenedMedia::Memory));
            assert!(db.is_dir(), "the unreadable store was deleted");
            assert_eq!(fs::read(db.join("sealed")).unwrap(), MARKER);
            forget(951, &store.0);
        }

        #[tokio::test]
        async fn a_locked_legacy_store_is_preserved_and_the_session_stays_in_memory() {
            let store = Store::new("rel-s05-locked-legacy");
            plaintext_store_with(&store.0, true).await;
            let writer = rusqlite::Connection::open(store.0.join(MEDIA_DB)).unwrap();
            writer.execute_batch("PRAGMA locking_mode = EXCLUSIVE; BEGIN EXCLUSIVE;").unwrap();
            set_key(952, &store.0, Some(KeyBytes(KEY_A)), true);
            let plain = SqliteStoreConfig::new(&store.0);
            let (media, active) = open_media(&store.0, &plain).await.expect("the account opens");
            assert_eq!(active, Active::UnreadablePreserved);
            assert_eq!(active.state_name(), "unreadable_preserved");
            assert!(!active.persists());
            assert!(matches!(media, OpenedMedia::Memory));
            assert!(store.0.join(MEDIA_DB).is_file(), "the locked store was deleted");
            assert!(contains(&bytes_of_every_file(&store.0), MARKER), "the pending bytes were lost");
            drop(media);
            drop(writer);
            let (media, active) = open_media(&store.0, &plain).await.unwrap();
            assert_eq!(active, Active::Legacy);
            let OpenedMedia::Sqlite(media) = media else { panic!("the preserved store did not reopen") };
            assert_eq!(
                media.get_media_content(&request(URI)).await.unwrap().as_deref(),
                Some(MARKER)
            );
            forget(952, &store.0);
        }

        #[tokio::test]
        async fn a_pending_plaintext_store_is_never_reported_as_encrypted() {
            let store = Store::new("rel-s05-legacy-not-encrypted");
            plaintext_store_with(&store.0, true).await;
            set_key(953, &store.0, Some(KeyBytes(KEY_A)), true);
            let plain = SqliteStoreConfig::new(&store.0);
            let (media, active) = open_media(&store.0, &plain).await.unwrap();
            assert_eq!(active, Active::Legacy);
            assert_eq!(active.state_name(), "migration_pending");
            assert!(!active.admits_encrypted());
            assert!(!active.state_name().starts_with("encrypted"));
            let OpenedMedia::Sqlite(media) = media else { panic!("the pending store was not opened") };
            assert_eq!(
                media.get_media_content(&request(URI)).await.unwrap().as_deref(),
                Some(MARKER)
            );
            forget(953, &store.0);
        }
    }
    fn protect_store(owner: usize, store: &Path) {
        set_protection(owner, store, true, "acct-protected");
        set_protection_key(owner, store, StoreKind::State, Some(KeyBytes(KEY_STATE)));
        set_protection_key(owner, store, StoreKind::EventCache, Some(KeyBytes(KEY_EVENT)));
        set_protection_key(owner, store, StoreKind::Crypto, Some(KeyBytes(KEY_CRYPTO)));
        set_key(owner, store, Some(KeyBytes(KEY_MEDIA)), false);
    }

    fn marker_of(store: &Path) -> ProtectionMarker {
        match read_marker(store) {
            StoredMarker::Present(marker) => marker,
            _ => panic!("no readable protection marker"),
        }
    }

    fn cipher_row(path: &Path) -> Option<Vec<u8>> {
        let conn = rusqlite::Connection::open_with_flags(
            path,
            rusqlite::OpenFlags::SQLITE_OPEN_READ_ONLY,
        )
        .ok()?;
        conn.query_row("SELECT value FROM kv WHERE key = 'cipher'", [], |row| {
            row.get::<_, Vec<u8>>(0)
        })
        .ok()
    }

    fn keyed_crypto_config(store: &Path, key: &[u8; 32]) -> SqliteStoreConfig {
        crate::labs::sqlite_config(store, false).key(Some(key))
    }

    async fn plant_keyed_account(store: &Path, key: &[u8; 32]) {
        let crypto = SqliteCryptoStore::open_with_config(&keyed_crypto_config(store, key))
            .await
            .expect("open keyed crypto store");
        let user: matrix_sdk::ruma::OwnedUserId = "@u:hs".try_into().unwrap();
        let device: matrix_sdk::ruma::OwnedDeviceId = "DEV".into();
        let machine = matrix_sdk_base::crypto::OlmMachineBuilder::new(&user, &device)
            .with_crypto_store(crypto)
            .build()
            .await
            .expect("plant account");
        drop(machine);
    }

    fn all_keyed_marker(account: &str, generation: &str) -> ProtectionMarker {
        let mut keys = BTreeMap::new();
        keys.insert(StoreKind::State, KeyBytes(KEY_STATE));
        keys.insert(StoreKind::EventCache, KeyBytes(KEY_EVENT));
        keys.insert(StoreKind::Crypto, KeyBytes(KEY_CRYPTO));
        let mut marker = fresh_marker(account, &keys, Some(key_id(&KEY_MEDIA)))
            .expect("a structurally valid marker");
        marker.active_generation = generation.to_owned();
        marker
    }

    fn forget_store(owner: usize, store: &Path) {
        forget_protection(owner, store);
        forget(owner, store);
    }

    #[tokio::test]
    async fn a_fresh_protected_account_opens_keyed_and_reopens_the_same_device() {
        let store = Store::new("protected-fresh");
        protect_store(701, &store.0);
        assert_eq!(protection_plan(&store.0), PROTECTION_FRESH);

        let (config, probe) = open_in(&store.0, None).await.expect("fresh keyed open");
        drop((config, probe));
        assert_eq!(protection_state(&store.0), PROTECTION_PARTIAL);

        let marker = marker_of(&store.0);
        assert_eq!(marker.account_record_id, "acct-protected");
        for (kind, key) in [
            (StoreKind::State, KEY_STATE),
            (StoreKind::EventCache, KEY_EVENT),
            (StoreKind::Crypto, KEY_CRYPTO),
        ] {
            let record = marker.record(kind).expect("keyed record");
            assert_eq!(record.mode, StoreMode::SdkValuesV1, "{kind:?}");
            let expected = store_key_id(kind, &key);
            assert_eq!(record.key_id.as_deref(), Some(expected.as_str()), "{kind:?}");
        }
        assert_eq!(marker.record(StoreKind::Search).unwrap().mode, StoreMode::Plain);
        let ids: Vec<&str> = [StoreKind::State, StoreKind::EventCache, StoreKind::Crypto]
            .iter()
            .map(|kind| marker.record(*kind).unwrap().key_id.as_deref().unwrap())
            .collect();
        assert_eq!(ids.len(), 3);
        assert_ne!(ids[0], ids[1]);
        assert_ne!(ids[1], ids[2]);
        assert_ne!(ids[0], ids[2]);

        plant_keyed_account(&store.0, &KEY_CRYPTO).await;
        let _labs = crate::labs::LabsTestGuard::enabled();
        let ctx = context(702, Some(("@u:hs", "DEV")));
        let (config, probe) = open_in(&store.0, Some(Arc::clone(&ctx)))
            .await
            .expect("the recorded device reopens keyed");
        assert_eq!(ctx.refusal(), None);
        drop((config, probe));

        let plain = SqliteCryptoStore::open_with_config(&SqliteStoreConfig::new(&store.0))
            .await
            .expect("a plain open of the keyed file still opens the pool");
        assert!(
            plain.load_account().await.ok().flatten().is_none(),
            "the keyed crypto account was readable without its key"
        );
        drop(plain);

        forget_protection(701, &store.0);
        forget(701, &store.0);
    }

    #[tokio::test]
    async fn a_wrong_or_missing_key_refuses_without_touching_the_keyed_store() {
        let store = Store::new("protected-wrong-key");
        protect_store(711, &store.0);
        let (config, probe) = open_in(&store.0, None).await.expect("fresh keyed open");
        drop((config, probe));
        plant_keyed_account(&store.0, &KEY_CRYPTO).await;

        let crypto_db = store.0.join(CRYPTO_DATABASE_NAME);
        let cipher_before = cipher_row(&crypto_db).expect("keyed store has a cipher row");
        let marker_file = marker_path(&store.0);
        let marker_before = fs::read(&marker_file).expect("marker bytes");

        set_protection_key(711, &store.0, StoreKind::Crypto, Some(KeyBytes(KEY_B)));
        open_in(&store.0, None).await.err().expect("a wrong key must refuse");
        assert_eq!(
            cipher_row(&crypto_db).as_ref(),
            Some(&cipher_before),
            "a refused open wrote a new cipher"
        );
        assert_eq!(fs::read(&marker_file).unwrap(), marker_before, "the marker changed");
        assert!(matches!(
            read_marker(&store.0),
            StoredMarker::Present(_)
        ));
        assert_ne!(protection_state(&store.0), PROTECTION_PARTIAL);

        set_protection_key(711, &store.0, StoreKind::Crypto, None);
        open_in(&store.0, None).await.err().expect("a missing key must refuse");
        assert_eq!(
            cipher_row(&crypto_db).as_ref(),
            Some(&cipher_before),
            "the missing-key refusal wrote a new cipher"
        );
        assert_eq!(protection_state(&store.0), PROTECTION_LOCKED);

        // The record and the identity survived both refusals unchanged.
        let plain = SqliteCryptoStore::open_with_config(&keyed_crypto_config(&store.0, &KEY_CRYPTO))
            .await
            .expect("the recorded key still opens");
        let account = plain.load_account().await.unwrap().expect("account still present");
        assert_eq!(account.device_id().as_str(), "DEV");
        drop(plain);

        set_protection_key(711, &store.0, StoreKind::Crypto, Some(KeyBytes(KEY_CRYPTO)));
        let (config, probe) = open_in(&store.0, None).await.expect("the recorded key reopens");
        drop((config, probe));
        assert_eq!(protection_state(&store.0), PROTECTION_PARTIAL);

        forget_protection(711, &store.0);
        forget(711, &store.0);
    }

    async fn plant_queued_request(store: &Path) -> matrix_sdk::ruma::OwnedTransactionId {
        use matrix_sdk::ruma::{
            events::{room::message::RoomMessageEventContent, AnyMessageLikeEventContent},
            serde::Raw, MilliSecondsSinceUnixEpoch, OwnedRoomId, TransactionId,
        };
        use matrix_sdk::store::SerializableEventContent;
        use matrix_sdk_base::store::StateStore;

        let state = SqliteStateStore::open_with_config(&keyed_state_config(store, &KEY_STATE))
            .await
            .expect("open keyed state store");
        let room_id: OwnedRoomId = "!room:hs".try_into().unwrap();
        let transaction_id = TransactionId::new();
        let content =
            AnyMessageLikeEventContent::RoomMessage(RoomMessageEventContent::text_plain("queued"));
        let serializable =
            SerializableEventContent::from_raw(Raw::new(&content).unwrap(), "m.room.message".to_owned());
        state
            .save_send_queue_request(
                &room_id,
                transaction_id.clone(),
                MilliSecondsSinceUnixEpoch::now(),
                serializable.into(),
                0,
            )
            .await
            .expect("plant a queued request");
        transaction_id
    }

    fn keyed_state_config(store: &Path, key: &[u8; 32]) -> SqliteStoreConfig {
        crate::labs::sqlite_config(store, false).key(Some(key))
    }

    fn remove_event_cache_files(store: &Path) {
        for base in [
            store.join(crate::cachelayout::EVENT_CACHE_DB),
            store.join(crate::cachelayout::CACHE_DIR).join(crate::cachelayout::EVENT_CACHE_DB),
        ] {
            let _ = fs::remove_file(&base);
            for suffix in ["-wal", "-shm", "-journal"] {
                let mut name = base.as_os_str().to_owned();
                name.push(suffix);
                let _ = fs::remove_file(Path::new(&name));
            }
        }
    }

    fn event_cache_present(store: &Path) -> bool {
        store.join(crate::cachelayout::EVENT_CACHE_DB).exists()
            || store
                .join(crate::cachelayout::CACHE_DIR)
                .join(crate::cachelayout::EVENT_CACHE_DB)
                .exists()
    }

    #[tokio::test]
    async fn a_reset_event_cache_reopens_keyed_without_stranding_the_account() {
        use matrix_sdk_base::store::StateStore;

        let store = Store::new("protected-event-reset");
        protect_store(761, &store.0);
        let (config, probe) = open_in(&store.0, None).await.expect("fresh keyed open");
        drop((config, probe));
        plant_keyed_account(&store.0, &KEY_CRYPTO).await;
        let transaction_id = plant_queued_request(&store.0).await;

        let marker_file = marker_path(&store.0);
        let marker_before = fs::read(&marker_file).expect("marker bytes");
        let state_db = store.0.join(STATE_DATABASE_NAME);
        let state_cipher_before = cipher_row(&state_db).expect("keyed state cipher");

        // A cache reset at the file level: the event-cache database and its
        // sidecars are gone from both placements, everything else stays.
        remove_event_cache_files(&store.0);
        assert!(!event_cache_present(&store.0));

        // With a wrong event-cache key the recreation must refuse and must
        // not create a database under any other key.
        set_protection_key(761, &store.0, StoreKind::EventCache, Some(KeyBytes(KEY_B)));
        open_in(&store.0, None).await.err().expect("a wrong event-cache key must refuse");
        assert!(
            !event_cache_present(&store.0),
            "the refused recreation created an event-cache database"
        );

        set_protection_key(761, &store.0, StoreKind::EventCache, Some(KeyBytes(KEY_EVENT)));
        let (config, probe) = open_in(&store.0, None)
            .await
            .expect("the recorded key recreates the event cache");
        drop((config, probe));
        assert_eq!(protection_state(&store.0), PROTECTION_PARTIAL);
        assert_eq!(fs::read(&marker_file).unwrap(), marker_before, "the marker changed");
        assert!(event_cache_present(&store.0), "no event cache was recreated");
        let recreated = store
            .0
            .join(crate::cachelayout::CACHE_DIR)
            .join(crate::cachelayout::EVENT_CACHE_DB);
        let recreated = if recreated.exists() {
            recreated
        } else {
            store.0.join(crate::cachelayout::EVENT_CACHE_DB)
        };
        assert!(
            cipher_row(&recreated).is_some(),
            "the recreated event cache is not keyed"
        );

        // The crypto identity is unchanged: the same device still opens.
        let crypto = SqliteCryptoStore::open_with_config(&keyed_crypto_config(&store.0, &KEY_CRYPTO))
            .await
            .expect("open keyed crypto store");
        let account = crypto.load_account().await.unwrap().expect("account still present");
        assert_eq!(account.device_id().as_str(), "DEV");
        drop(crypto);

        // The queued send kept its transaction id in the untouched state store.
        assert_eq!(
            cipher_row(&state_db).as_ref(),
            Some(&state_cipher_before),
            "the state store was re-keyed"
        );
        let state = SqliteStateStore::open_with_config(&keyed_state_config(&store.0, &KEY_STATE))
            .await
            .expect("open keyed state store");
        let room_id: matrix_sdk::ruma::OwnedRoomId = "!room:hs".try_into().unwrap();
        let requests = state
            .load_send_queue_requests(&room_id)
            .await
            .expect("load queued requests");
        assert!(
            requests.iter().any(|request| request.transaction_id == transaction_id),
            "the queued transaction id did not survive the event-cache reset"
        );
        drop(state);

        forget_protection(761, &store.0);
        forget(761, &store.0);
    }

    #[tokio::test]
    async fn store_keys_are_independent_per_kind() {
        let store = Store::new("protected-swapped-keys");
        protect_store(721, &store.0);
        let (config, probe) = open_in(&store.0, None).await.expect("fresh keyed open");
        drop((config, probe));
        let marker_before = fs::read(marker_path(&store.0)).unwrap();

        set_protection_key(721, &store.0, StoreKind::State, Some(KeyBytes(KEY_CRYPTO)));
        set_protection_key(721, &store.0, StoreKind::Crypto, Some(KeyBytes(KEY_STATE)));
        open_in(&store.0, None)
            .await
            .err()
            .expect("a key from another kind must refuse");
        assert_eq!(
            fs::read(marker_path(&store.0)).unwrap(),
            marker_before
        );

        forget_protection(721, &store.0);
        forget(721, &store.0);
    }

    #[tokio::test]
    async fn a_fresh_protected_store_without_delivered_keys_creates_nothing() {
        let store = Store::new("protected-no-key");
        set_protection(731, &store.0, true, "acct-protected");
        set_protection_key(731, &store.0, StoreKind::State, Some(KeyBytes(KEY_STATE)));

        open_in(&store.0, None).await.err().expect("missing keys must refuse");
        assert!(!marker_path(&store.0).exists(), "a marker was written");
        assert!(!store.0.join(STATE_DATABASE_NAME).exists(), "a plaintext state store was created");
        assert!(!store.0.join(CRYPTO_DATABASE_NAME).exists(), "a plaintext crypto store was created");
        assert_eq!(protection_state(&store.0), PROTECTION_LOCKED);

        forget_protection(731, &store.0);
        forget(731, &store.0);
    }

    #[tokio::test]
    async fn an_existing_plaintext_account_stays_plain_when_protection_is_requested() {
        let store = Store::new("protected-existing");
        let (config, probe) = open_in(&store.0, None).await.expect("plain seed");
        drop((config, probe));
        plant_account(&store.0, "@u:hs", "DEV").await;
        protect_store(741, &store.0);
        assert_eq!(protection_plan(&store.0), PROTECTION_EXISTING);

        let (config, probe) = open_in(&store.0, None).await.expect("existing account opens");
        drop((config, probe));
        assert!(!marker_path(&store.0).exists(),
                "a marker was written for an existing plaintext account");
        assert_eq!(protection_state(&store.0), PROTECTION_UNPROTECTED);
        assert!(
            cipher_row(&store.0.join(STATE_DATABASE_NAME)).is_none(),
            "the existing plaintext state store gained a cipher"
        );

        let plain = SqliteCryptoStore::open_with_config(&SqliteStoreConfig::new(&store.0))
            .await
            .expect("plain crypto store still opens");
        let account = plain.load_account().await.unwrap().expect("plain account still readable");
        assert_eq!(account.user_id().as_str(), "@u:hs");
        assert_eq!(account.device_id().as_str(), "DEV");
        drop(plain);

        forget_store(741, &store.0);
    }

    #[tokio::test]
    async fn a_legacy_wal_only_store_is_preserved_not_claimed_fresh() {
        let store = Store::new("protected-wal-only");
        let wal = store.0.join(format!("{STATE_DATABASE_NAME}-wal"));
        fs::write(&wal, MARKER).unwrap();
        protect_store(751, &store.0);
        assert_eq!(protection_plan(&store.0), PROTECTION_REFUSED);

        open_in(&store.0, None).await.err().expect("a lone WAL must refuse");
        assert_eq!(fs::read(&wal).unwrap(), MARKER, "the WAL bytes changed");
        assert!(!store.0.join(STATE_DATABASE_NAME).exists(), "a state database was created");
        assert!(!store.0.join(CRYPTO_DATABASE_NAME).exists(), "a crypto database was created");
        assert!(!marker_path(&store.0).exists(), "a marker was written");

        forget_store(751, &store.0);
    }

    #[tokio::test]
    async fn an_existing_nested_media_or_search_store_is_not_claimed_fresh() {
        let media = Store::new("protected-nested-media");
        let media_dir = media.0.join(crate::cachelayout::CACHE_DIR).join(DIR_NAME);
        fs::create_dir_all(&media_dir).unwrap();
        let media_db = media_dir.join(MEDIA_DB);
        fs::write(&media_db, MARKER).unwrap();
        protect_store(752, &media.0);
        assert_eq!(protection_plan(&media.0), PROTECTION_REFUSED);
        open_in(&media.0, None).await.err().expect("nested media must refuse");
        assert_eq!(fs::read(&media_db).unwrap(), MARKER, "the nested media bytes changed");
        assert!(!media.0.join(STATE_DATABASE_NAME).exists());
        assert!(!media.0.join(CRYPTO_DATABASE_NAME).exists());
        assert!(!marker_path(&media.0).exists());
        forget_store(752, &media.0);

        let search = Store::new("protected-search");
        let index = search.0.join(crate::localsearch::INDEX_FILE);
        fs::write(&index, MARKER).unwrap();
        protect_store(753, &search.0);
        assert_eq!(protection_plan(&search.0), PROTECTION_REFUSED);
        open_in(&search.0, None).await.err().expect("an existing search index must refuse");
        assert_eq!(fs::read(&index).unwrap(), MARKER, "the search bytes changed");
        assert!(!search.0.join(STATE_DATABASE_NAME).exists());
        assert!(!search.0.join(CRYPTO_DATABASE_NAME).exists());
        assert!(!marker_path(&search.0).exists());
        forget_store(753, &search.0);
    }

    #[tokio::test]
    async fn a_foreign_account_marker_is_refused_before_any_store_is_touched() {
        let store = Store::new("protected-foreign-marker");
        let marker = all_keyed_marker("another-account", SUPPORTED_GENERATION);
        write_marker_atomic(&store.0, &marker).unwrap();
        let marker_before = fs::read(marker_path(&store.0)).unwrap();
        protect_store(754, &store.0);
        assert_eq!(protection_plan(&store.0), PROTECTION_REFUSED);

        open_in(&store.0, None).await.err().expect("a foreign marker must refuse");
        assert_eq!(fs::read(marker_path(&store.0)).unwrap(), marker_before);
        assert!(!store.0.join(STATE_DATABASE_NAME).exists());
        assert!(!store.0.join(CRYPTO_DATABASE_NAME).exists());
        assert!(!store.0
            .join(crate::cachelayout::CACHE_DIR)
            .join(crate::cachelayout::EVENT_CACHE_DB)
            .exists());
        forget_store(754, &store.0);
    }

    #[tokio::test]
    async fn an_unsupported_generation_marker_is_refused_before_any_store_is_touched() {
        let store = Store::new("protected-generation");
        let marker = all_keyed_marker("acct-protected", "gen-2");
        write_marker_atomic(&store.0, &marker).unwrap();
        let marker_before = fs::read(marker_path(&store.0)).unwrap();
        protect_store(755, &store.0);
        assert_eq!(protection_plan(&store.0), PROTECTION_REFUSED);

        open_in(&store.0, None).await.err().expect("an unsupported generation must refuse");
        assert_eq!(fs::read(marker_path(&store.0)).unwrap(), marker_before);
        assert!(!store.0.join(STATE_DATABASE_NAME).exists());
        assert!(!store.0.join(CRYPTO_DATABASE_NAME).exists());
        forget_store(755, &store.0);
    }

    #[tokio::test]
    async fn a_keyed_store_without_a_marker_is_never_opened_plain() {
        let store = Store::new("protected-marker-lost");
        protect_store(756, &store.0);
        let (config, probe) = open_in(&store.0, None).await.expect("fresh keyed open");
        drop((config, probe));
        let state_db = store.0.join(STATE_DATABASE_NAME);
        let cipher_before = cipher_row(&state_db).expect("the keyed state store has a cipher");
        fs::remove_file(marker_path(&store.0)).unwrap();

        assert_eq!(protection_plan(&store.0), PROTECTION_REFUSED);
        open_in(&store.0, None)
            .await
            .err()
            .expect("keyed bytes without a marker must refuse");
        assert!(!marker_path(&store.0).exists(), "a marker was invented");
        assert_eq!(cipher_row(&state_db).as_ref(), Some(&cipher_before));
        assert!(fs::metadata(&state_db).unwrap().len() > 0, "the keyed store was rewritten");

        // The protection preference being off must not turn the keyed bytes
        // into a plaintext open either.
        set_protection(756, &store.0, false, "acct-protected");
        assert_eq!(protection_plan(&store.0), PROTECTION_REFUSED);
        open_in(&store.0, None)
            .await
            .err()
            .expect("keyed bytes must refuse with the preference off");
        assert_eq!(cipher_row(&state_db).as_ref(), Some(&cipher_before));

        forget_store(756, &store.0);
    }

    #[tokio::test]
    async fn both_event_cache_placements_are_ambiguous_and_preserved() {
        let store = Store::new("protected-ambiguous-cache");
        let nested = store.0.join(crate::cachelayout::CACHE_DIR);
        fs::create_dir_all(&nested).unwrap();
        let databases = [
            store.0.join(crate::cachelayout::EVENT_CACHE_DB),
            nested.join(crate::cachelayout::EVENT_CACHE_DB),
        ];
        let before: [_; 2] = std::array::from_fn(|index| {
            let db = rusqlite::Connection::open(&databases[index]).unwrap();
            db.execute("CREATE TABLE fixture (placement INTEGER)", [])
                .unwrap();
            db.execute("INSERT INTO fixture VALUES (?1)", [index as i64])
                .unwrap();
            db.close().unwrap();
            fs::read(&databases[index]).unwrap()
        });
        protect_store(757, &store.0);

        for requested in [true, false] {
            set_protection(757, &store.0, requested, "acct-protected");
            assert_eq!(protection_plan(&store.0), PROTECTION_REFUSED);
            let error = open_in(&store.0, None)
                .await
                .err()
                .expect("both event-cache placements must refuse");
            assert_eq!(error, protection_refusal("its store layout is ambiguous"));
            for (path, expected) in databases.iter().zip(&before) {
                assert!(fs::read(path).unwrap() == *expected, "{} changed", path.display());
            }
            assert!(!marker_path(&store.0).exists());
        }

        forget_store(757, &store.0);
    }

    #[tokio::test]
    async fn a_marked_account_never_recreates_a_sidecar_only_store() {
        for kind in [StoreKind::State, StoreKind::EventCache, StoreKind::Crypto] {
            let store = Store::new(&format!("protected-sidecar-{}", kind.name()));
            protect_store(759, &store.0);
            let (config, probe) = open_in(&store.0, None).await.expect("keyed seed");
            drop((config, probe));
            let db = match kind {
                StoreKind::State => store.0.join(STATE_DATABASE_NAME),
                StoreKind::Crypto => store.0.join(CRYPTO_DATABASE_NAME),
                _ => crate::cachelayout::placement_of(&store.0)
                    .event_cache.join(crate::cachelayout::EVENT_CACHE_DB),
            };
            let marker_before = fs::read(marker_path(&store.0)).unwrap();
            fs::remove_file(&db).unwrap();
            let mut journal = db.as_os_str().to_owned();
            journal.push("-journal");
            let journal = PathBuf::from(journal);
            fs::write(&journal, MARKER).unwrap();

            assert_eq!(protection_plan(&store.0), PROTECTION_REFUSED, "{kind:?}");
            open_in(&store.0, None).await.err().expect("a missing keyed database must refuse");
            assert!(!db.exists(), "{kind:?} was recreated");
            assert_eq!(fs::read(&journal).unwrap(), MARKER);
            assert_eq!(fs::read(marker_path(&store.0)).unwrap(), marker_before);
            forget_store(759, &store.0);
        }
    }

    #[tokio::test]
    async fn a_keyed_marker_cannot_convert_existing_plain_databases() {
        let store = Store::new("protected-plain-bytes");
        let (config, probe) = open_in(&store.0, None).await.expect("plain seed");
        drop((config, probe));
        plant_account(&store.0, "@u:hs", "DEV").await;
        protect_store(760, &store.0);
        let marker = all_keyed_marker("acct-protected", SUPPORTED_GENERATION);
        write_marker_atomic(&store.0, &marker).unwrap();
        let marker_before = fs::read(marker_path(&store.0)).unwrap();
        let state_before = fs::read(store.0.join(STATE_DATABASE_NAME)).unwrap();

        assert_eq!(protection_plan(&store.0), PROTECTION_REFUSED);
        open_in(&store.0, None).await.err().expect("plain bytes must not receive a cipher");
        assert_eq!(fs::read(marker_path(&store.0)).unwrap(), marker_before);
        assert_eq!(fs::read(store.0.join(STATE_DATABASE_NAME)).unwrap(), state_before);
        let event_dir = crate::cachelayout::placement_of(&store.0).event_cache;
        for db in [
            store.0.join(STATE_DATABASE_NAME),
            store.0.join(CRYPTO_DATABASE_NAME),
            event_dir.join(crate::cachelayout::EVENT_CACHE_DB),
        ] {
            assert!(cipher_row(&db).is_none());
        }
        let crypto = SqliteCryptoStore::open_with_config(&SqliteStoreConfig::new(&store.0))
            .await.expect("original plaintext account");
        let account = crypto.load_account().await.unwrap().expect("original identity");
        assert_eq!(account.device_id().as_str(), "DEV");
        assert_eq!(account.user_id().as_str(), "@u:hs");
        drop(crypto);
        forget_store(760, &store.0);
    }

    #[tokio::test]
    async fn unreadable_probes_do_not_fall_through_to_plaintext_with_protection_off() {
        for name in [STATE_DATABASE_NAME, crate::cachelayout::CACHE_DIR] {
            let store = Store::new(&format!("unreadable-unprotected-{name}"));
            let path = store.0.join(name);
            fs::write(&path, MARKER).unwrap();
            assert_eq!(protection_plan(&store.0), PROTECTION_REFUSED);
            open_in(&store.0, None).await.err().expect("unreadable layout must refuse");
            assert_eq!(fs::read(&path).unwrap(), MARKER);
            assert!(!store.0.join(CRYPTO_DATABASE_NAME).exists());
            assert!(!store.0.join(crate::cachelayout::EVENT_CACHE_DB).exists());
            assert!(!marker_path(&store.0).exists());
        }
    }

    #[tokio::test]
    async fn a_recorded_layout_without_databases_is_not_claimed_fresh() {
        let store = Store::new("protected-prior-ownership");
        fs::write(store.0.join(LAYOUT_FILE), b"split-cache-v1").unwrap();
        let layout_before = fs::read(store.0.join(LAYOUT_FILE)).unwrap();
        protect_store(758, &store.0);
        assert_eq!(protection_plan(&store.0), PROTECTION_REFUSED);

        open_in(&store.0, None)
            .await
            .err()
            .expect("recorded prior ownership must refuse");
        assert_eq!(fs::read(store.0.join(LAYOUT_FILE)).unwrap(), layout_before);
        assert!(!store.0.join(STATE_DATABASE_NAME).exists());
        assert!(!store.0.join(CRYPTO_DATABASE_NAME).exists());
        assert!(!marker_path(&store.0).exists());

        forget_store(758, &store.0);
    }

    #[tokio::test]
    async fn a_staged_generation_verifies_offline_and_each_mutation_fails_its_invariant() {
        use matrix_sdk::ruma::{device_id, room_id, user_id};
        use matrix_sdk::test_utils::mocks::MatrixMockServer;
        use matrix_sdk_base::crypto::{CollectStrategy, EncryptionSettings};
        use serde_json::json;

        if !cfg!(feature = "sqlcipher") {
            return;
        }
        fn scratch(tag: &str) -> PathBuf {
            unique_scratch("verify", tag)
        }
        async fn close_client(client: &matrix_sdk::Client) {
            client.state_store().close().await.unwrap();
            client.event_cache_store().close().await.unwrap();
            client.media_store().close().await.unwrap();
            let machine = client.olm_machine_for_testing().await;
            if let Some(machine) = machine.as_ref() {
                machine.store().close().await.unwrap();
            }
        }

        let source = scratch("source");
        let room_id = room_id!("!verify:localhost");
        let peer_user = user_id!("@bob:example.org");
        let peer_device = device_id!("B0B0B0B0B");
        let server = MatrixMockServer::new().await;
        server.mock_crypto_endpoints_preset().await;
        let source_config = SqliteStoreConfig::new(&source);
        let client = server
            .client_builder_for_crypto_end_to_end(user_id!("@alice:example.org"), device_id!("4L1C3"))
            .on_builder(|builder| {
                builder.sqlite_store_with_config_and_cache_path(source_config, None::<PathBuf>)
            })
            .build()
            .await;
        let peer = server
            .client_builder_for_crypto_end_to_end(peer_user, peer_device)
            .build()
            .await;
        server.exchange_e2ee_identities(&client, &peer).await;
        client.encryption().wait_for_e2ee_initialization_tasks().await;
        let room = server.sync_joined_room(&client, room_id).await;
        {
            let machine_guard = client.olm_machine_for_testing().await;
            let machine = machine_guard.as_ref().expect("olm machine");
            machine.store().save_tracked_users(&[(peer_user, true)]).await.unwrap();
            machine
                .share_room_key(room_id, std::iter::empty(), EncryptionSettings::default())
                .await
                .unwrap();
            let content: matrix_sdk::ruma::serde::Raw<matrix_sdk::ruma::events::AnyMessageLikeEventContent> =
                matrix_sdk::ruma::serde::Raw::from_json_string(
                    json!({ "msgtype": "m.text", "body": "verify" }).to_string(),
                )
                .unwrap();
            machine.encrypt_room_event_raw(room_id, "m.room.message", &content).await.unwrap();
            if let Some((transaction_id, request)) =
                machine.get_missing_sessions(std::iter::once(peer_user)).await.unwrap()
            {
                let response = client.send(request).await.unwrap();
                machine.mark_request_as_sent(&transaction_id, &response).await.unwrap();
            }
            let peer_data = machine.get_device(peer_user, peer_device, None).await.unwrap().expect("peer device");
            let (requests, withheld) = machine
                .encrypt_content_for_devices(
                    vec![(*peer_data).clone()],
                    "m.test",
                    &json!({ "body": "verify" }),
                    CollectStrategy::AllDevices,
                )
                .await
                .unwrap();
            assert!(withheld.is_empty() && !requests.is_empty());
            machine.bootstrap_cross_signing(false).await.unwrap();
        }
        {
            let queue = room.send_queue();
            queue.set_enabled(false);
            queue
                .send_attachment(
                    "verify.bin",
                    mime::APPLICATION_OCTET_STREAM,
                    b"verify-attachment-bytes".to_vec(),
                    matrix_sdk::attachment::AttachmentConfig::new(),
                )
                .await
                .unwrap();
        }
        let expected = capture_expectations(&client, &[room_id]).await.unwrap();
        assert!(!expected.queue_transactions[room_id.as_str()].is_empty());
        assert!(!expected.media_digests.is_empty());
        assert!(!expected.tracked_session_fingerprints.is_empty());
        assert!(expected.cross_signing_complete);
        close_client(&client).await;
        drop(room);
        drop(client);
        drop(peer);

        // A second account whose stores must never verify as this one.
        let other = scratch("other");
        let other_server = MatrixMockServer::new().await;
        other_server.mock_crypto_endpoints_preset().await;
        let other_config = SqliteStoreConfig::new(&other);
        let other_client = other_server
            .client_builder_for_crypto_end_to_end(user_id!("@carol:example.org"), device_id!("CA401"))
            .on_builder(|builder| {
                builder.sqlite_store_with_config_and_cache_path(other_config, None::<PathBuf>)
            })
            .build()
            .await;
        let other_peer = other_server
            .client_builder_for_crypto_end_to_end(peer_user, peer_device)
            .build()
            .await;
        other_server.exchange_e2ee_identities(&other_client, &other_peer).await;
        other_client.encryption().wait_for_e2ee_initialization_tasks().await;
        close_client(&other_client).await;
        drop(other_client);
        drop(other_peer);

        // The mock servers are gone: verification below can make no request
        // that succeeds, and its homeserver port is closed besides.
        drop(server);
        drop(other_server);

        let shared = [0x61u8; 32];
        let mut keys = BTreeMap::new();
        for kind in StoreKind::ALL {
            keys.insert(kind, shared);
        }
        let dest_root = || source.join(crate::storemigrate::GENERATIONS_DIR).join("gen-2");
        let make_copy = || {
            let _ = fs::remove_dir_all(dest_root());
            let mut report =
                crate::storemigrate::copy_generation(&source, "gen-2", &keys, &BTreeMap::new())
                    .unwrap();
            report
        };
        let swap_with_other = |report: &mut crate::storemigrate::CopyReport, db: &str| {
            let staged = scratch("swap-staged");
            let err = matrix_sdk_sqlite::copy_plain_database_to_encrypted(
                &other.join(db),
                &staged.join(db),
                &matrix_sdk_sqlite::ConnectionKey::new(&shared),
            );
            err.unwrap();
            fs::copy(staged.join(db), dest_root().join(db)).unwrap();
            let bytes = fs::read(dest_root().join(db)).unwrap();
            let digest = full_digest(&bytes);
            for item in &mut report.items {
                if item.rel == db {
                    item.bytes = bytes.len() as u64;
                    item.sha256 = digest.clone();
                }
            }
            let _ = fs::remove_dir_all(&staged);
        };

        let report = make_copy();
        verify_staged(&source, &dest_root(), &report, &keys, &BTreeMap::new(), None, &expected)
            .await
            .expect("the copied generation verifies offline");

        let mut report = make_copy();
        {
            let media = dest_root().join(MEDIA_DB);
            let mut bytes = fs::read(&media).unwrap();
            bytes[20] ^= 0xff;
            fs::write(&media, bytes).unwrap();
        }
        assert_eq!(
            verify_staged(&source, &dest_root(), &report, &keys, &BTreeMap::new(), None, &expected)
                .await
                .unwrap_err(),
            VerifyError::Files(crate::storemigrate::VerifyRefuse::AttachmentMismatch(
                MEDIA_DB.to_owned()
            ))
        );

        let mut report = make_copy();
        swap_with_other(&mut report, CRYPTO_DATABASE_NAME);
        assert_eq!(
            verify_staged(&source, &dest_root(), &report, &keys, &BTreeMap::new(), None, &expected)
                .await
                .unwrap_err(),
            VerifyError::IdentityMismatch
        );

        let mut report = make_copy();
        swap_with_other(&mut report, STATE_DATABASE_NAME);
        assert_eq!(
            verify_staged(&source, &dest_root(), &report, &keys, &BTreeMap::new(), None, &expected)
                .await
                .unwrap_err(),
            VerifyError::QueueMismatch(room_id.to_string())
        );

        let report = make_copy();
        let mut wrong_keys = keys.clone();
        wrong_keys.insert(StoreKind::State, [0x62; 32]);
        assert_eq!(
            verify_staged(&source, &dest_root(), &report, &wrong_keys, &BTreeMap::new(), None, &expected)
                .await
                .unwrap_err()
                .category(),
            "integrity_failed"
        );

        let _ = fs::remove_dir_all(&source);
        let _ = fs::remove_dir_all(&other);
    }

    #[tokio::test]
    async fn an_activated_generation_opens_through_the_normal_builder_path() {
        if !cfg!(feature = "sqlcipher") {
            return;
        }
        let root = Store::new("activated-open");
        let dest = root.0.join(crate::storemigrate::GENERATIONS_DIR).join("gen-2");
        fs::create_dir_all(&dest).unwrap();
        let account = "acct-activated";
        let file_key = [0x81u8; 32];
        for db in [STATE_DATABASE_NAME, CRYPTO_DATABASE_NAME, crate::cachelayout::EVENT_CACHE_DB] {
            let plain = root.0.join(format!("plain-{db}"));
            {
                let conn = rusqlite::Connection::open(&plain).unwrap();
                conn.execute_batch("CREATE TABLE probe(v);").unwrap();
            }
            matrix_sdk_sqlite::copy_plain_database_to_encrypted(
                &plain,
                &dest.join(db),
                &matrix_sdk_sqlite::ConnectionKey::new(&file_key),
            )
            .unwrap();
            fs::remove_file(&plain).unwrap();
        }
        let mut stores = BTreeMap::new();
        for kind in [StoreKind::State, StoreKind::EventCache, StoreKind::Crypto] {
            stores.insert(
                kind.name().to_owned(),
                StoreRecord {
                    mode: StoreMode::SqlcipherV4V1,
                    key_id: Some(store_key_id(kind, &file_key)),
                },
            );
        }
        stores.insert(
            StoreKind::Media.name().to_owned(),
            StoreRecord {
                mode: StoreMode::SdkValuesV1,
                key_id: Some(key_id(&KEY_MEDIA)),
            },
        );
        let marker = ProtectionMarker {
            account_record_id: account.to_owned(),
            active_generation: "gen-2".to_owned(),
            layout_version: MARKER_VERSION,
            stores,
        };
        write_marker_atomic(&dest, &marker).unwrap();
        let journal = crate::storemigrate::Journal {
            version: crate::storemigrate::JOURNAL_VERSION,
            account_record_id: account.to_owned(),
            operation_id: "op-1".to_owned(),
            from_generation: "gen-1".to_owned(),
            to_generation: "gen-2".to_owned(),
            phase: crate::storemigrate::Phase::Activated,
            key_record_fingerprint: Some("00112233445566778899aabbccddeeff".to_owned()),
        };
        crate::storemigrate::write_journal(&dest, &journal).unwrap();

        set_protection(761, &dest, true, account);
        set_key(761, &dest, Some(KeyBytes(KEY_MEDIA)), false);
        for kind in [StoreKind::State, StoreKind::EventCache, StoreKind::Crypto] {
            set_store_connection_key(761, &dest, kind, Some(KeyBytes(file_key)));
        }
        assert_eq!(protection_plan(&dest), PROTECTION_PROTECTED);
        let (config, probe) = open_in(&dest, None)
            .await
            .expect("the activated generation opens with its file keys");
        drop((config, probe));
        assert_eq!(protection_state(&dest), PROTECTION_PARTIAL);

        // Without the journal the same gen-2 marker still refuses.
        fs::remove_file(dest.join(crate::storemigrate::JOURNAL_FILE)).unwrap();
        assert_eq!(protection_plan(&dest), PROTECTION_REFUSED);
        forget_store(761, &dest);
    }

    fn plain_marker(account: &str, generation: &str) -> ProtectionMarker {
        let mut stores = BTreeMap::new();
        for kind in StoreKind::ALL {
            stores.insert(
                kind.name().to_owned(),
                StoreRecord { mode: StoreMode::Plain, key_id: None },
            );
        }
        ProtectionMarker {
            account_record_id: account.to_owned(),
            active_generation: generation.to_owned(),
            layout_version: MARKER_VERSION,
            stores,
        }
    }

    fn journal_at(phase: crate::storemigrate::Phase) -> crate::storemigrate::Journal {
        crate::storemigrate::Journal {
            version: crate::storemigrate::JOURNAL_VERSION,
            account_record_id: "acct-protected".to_owned(),
            operation_id: "op-1".to_owned(),
            from_generation: "gen-1".to_owned(),
            to_generation: "gen-2".to_owned(),
            phase,
            key_record_fingerprint: Some("00112233445566778899aabbccddeeff".to_owned()),
        }
    }

    fn tree_snapshot(root: &Path) -> Vec<(String, Vec<u8>)> {
        let mut out = Vec::new();
        let mut stack = vec![root.to_path_buf()];
        while let Some(dir) = stack.pop() {
            for entry in fs::read_dir(&dir).unwrap() {
                let entry = entry.unwrap();
                let path = entry.path();
                let kind = entry.file_type().unwrap();
                if kind.is_dir() {
                    stack.push(path);
                } else if kind.is_file() {
                    let rel = path.strip_prefix(root).unwrap().to_string_lossy().into_owned();
                    out.push((rel, fs::read(&path).unwrap()));
                }
            }
        }
        out.sort();
        out
    }

    async fn seed_existing_plaintext(store: &Path) {
        let (config, probe) = open_in(store, None).await.expect("plain seed");
        drop((config, probe));
        plant_account(store, "@u:hs", "DEV").await;
    }

    #[tokio::test]
    async fn an_activated_journal_refuses_a_gen1_plain_marker_and_touches_nothing() {
        let store = Store::new("activated-gen1-marker");
        seed_existing_plaintext(&store.0).await;
        protect_store(781, &store.0);
        write_marker_atomic(&store.0, &plain_marker("acct-protected", "gen-1")).unwrap();
        crate::storemigrate::write_journal(
            &store.0,
            &journal_at(crate::storemigrate::Phase::Activated),
        )
        .unwrap();
        let before = tree_snapshot(&store.0);
        assert_eq!(protection_plan(&store.0), PROTECTION_REFUSED);
        open_in(&store.0, None)
            .await
            .err()
            .expect("an activated journal must refuse the stale gen-1 marker");
        assert_eq!(tree_snapshot(&store.0), before);
        forget_store(781, &store.0);
    }

    #[tokio::test]
    async fn an_activated_journal_refuses_an_absent_marker_and_touches_nothing() {
        let store = Store::new("activated-absent-marker");
        seed_existing_plaintext(&store.0).await;
        protect_store(782, &store.0);
        crate::storemigrate::write_journal(
            &store.0,
            &journal_at(crate::storemigrate::Phase::Activated),
        )
        .unwrap();
        let before = tree_snapshot(&store.0);
        assert_eq!(protection_plan(&store.0), PROTECTION_REFUSED);
        open_in(&store.0, None)
            .await
            .err()
            .expect("an activated journal must refuse the stale plaintext store");
        assert_eq!(tree_snapshot(&store.0), before);
        forget_store(782, &store.0);
    }

    #[tokio::test]
    async fn a_verified_journal_still_opens_the_old_generation() {
        let store = Store::new("verified-journal-opens-old");
        seed_existing_plaintext(&store.0).await;
        protect_store(783, &store.0);
        write_marker_atomic(&store.0, &plain_marker("acct-protected", "gen-1")).unwrap();
        crate::storemigrate::write_journal(
            &store.0,
            &journal_at(crate::storemigrate::Phase::Verified),
        )
        .unwrap();
        let marker_before = fs::read(marker_path(&store.0)).unwrap();
        let journal_before = fs::read(store.0.join(crate::storemigrate::JOURNAL_FILE)).unwrap();
        assert_eq!(protection_plan(&store.0), PROTECTION_EXISTING);
        let (config, probe) = open_in(&store.0, None)
            .await
            .expect("a pre-activation journal opens the old generation");
        drop((config, probe));
        assert_eq!(fs::read(marker_path(&store.0)).unwrap(), marker_before);
        assert_eq!(
            fs::read(store.0.join(crate::storemigrate::JOURNAL_FILE)).unwrap(),
            journal_before
        );
        forget_store(783, &store.0);
    }

    #[tokio::test]
    async fn a_plaintext_copy_left_in_the_cache_placement_blocks_the_protected_label() {
        if !cfg!(feature = "sqlcipher") {
            return;
        }
        let root = Store::new("activated-cache-copy");
        let dest = root.0.join(crate::storemigrate::GENERATIONS_DIR).join("gen-2");
        fs::create_dir_all(&dest).unwrap();
        let account = "acct-activated";
        let file_key = [0x81u8; 32];
        for db in [STATE_DATABASE_NAME, CRYPTO_DATABASE_NAME, crate::cachelayout::EVENT_CACHE_DB] {
            let plain = root.0.join(format!("plain-{db}"));
            {
                let conn = rusqlite::Connection::open(&plain).unwrap();
                conn.execute_batch("CREATE TABLE probe(v);").unwrap();
            }
            matrix_sdk_sqlite::copy_plain_database_to_encrypted(
                &plain,
                &dest.join(db),
                &matrix_sdk_sqlite::ConnectionKey::new(&file_key),
            )
            .unwrap();
            fs::remove_file(&plain).unwrap();
        }
        let mut stores = BTreeMap::new();
        for kind in [StoreKind::State, StoreKind::EventCache, StoreKind::Crypto] {
            stores.insert(
                kind.name().to_owned(),
                StoreRecord {
                    mode: StoreMode::SqlcipherV4V1,
                    key_id: Some(store_key_id(kind, &file_key)),
                },
            );
        }
        stores.insert(
            StoreKind::Media.name().to_owned(),
            StoreRecord {
                mode: StoreMode::SdkValuesV1,
                key_id: Some(key_id(&KEY_MEDIA)),
            },
        );
        let marker = ProtectionMarker {
            account_record_id: account.to_owned(),
            active_generation: "gen-2".to_owned(),
            layout_version: MARKER_VERSION,
            stores,
        };
        write_marker_atomic(&dest, &marker).unwrap();
        let journal = crate::storemigrate::Journal {
            version: crate::storemigrate::JOURNAL_VERSION,
            account_record_id: account.to_owned(),
            operation_id: "op-1".to_owned(),
            from_generation: "gen-1".to_owned(),
            to_generation: "gen-2".to_owned(),
            phase: crate::storemigrate::Phase::Activated,
            key_record_fingerprint: Some("00112233445566778899aabbccddeeff".to_owned()),
        };
        crate::storemigrate::write_journal(&dest, &journal).unwrap();
        let legacy_cache = root.0.join(crate::cachelayout::CACHE_DIR);
        fs::create_dir_all(&legacy_cache).unwrap();
        let stale = legacy_cache.join(crate::cachelayout::EVENT_CACHE_DB);
        fs::write(&stale, b"stale-plaintext-copy").unwrap();

        set_protection(784, &dest, true, account);
        set_key(784, &dest, Some(KeyBytes(KEY_MEDIA)), false);
        for kind in [StoreKind::State, StoreKind::EventCache, StoreKind::Crypto] {
            set_store_connection_key(784, &dest, kind, Some(KeyBytes(file_key)));
        }
        assert_eq!(protection_plan(&dest), PROTECTION_PROTECTED);
        let (config, probe) = open_in(&dest, None)
            .await
            .expect("the activated generation opens with its file keys");
        drop((config, probe));
        assert_eq!(protection_state(&dest), PROTECTION_WITH_PLAINTEXT_COPY);

        fs::remove_file(&stale).unwrap();
        let (config, probe) = open_in(&dest, None)
            .await
            .expect("the activated generation reopens");
        drop((config, probe));
        assert_eq!(protection_state(&dest), PROTECTION_PARTIAL);
        forget_store(784, &dest);
    }

    #[tokio::test]
    async fn a_full_migration_rehearsal_preserves_identity_queue_and_cleanup() {
        use matrix_sdk::ruma::{device_id, room_id, user_id};
        use matrix_sdk::test_utils::mocks::MatrixMockServer;
        use matrix_sdk_base::crypto::{CollectStrategy, EncryptionSettings};
        use serde_json::json;

        if !cfg!(feature = "sqlcipher") {
            return;
        }
        fn scratch(tag: &str) -> PathBuf {
            unique_scratch("rehearse", tag)
        }
        async fn close_client(client: &matrix_sdk::Client) {
            client.state_store().close().await.unwrap();
            client.event_cache_store().close().await.unwrap();
            client.media_store().close().await.unwrap();
            let machine = client.olm_machine_for_testing().await;
            if let Some(machine) = machine.as_ref() {
                machine.store().close().await.unwrap();
            }
        }

        let source = scratch("source");
        let account = "alice-record";
        let room_id = room_id!("!rehearse:localhost");
        let peer_user = user_id!("@bob:example.org");
        let peer_device = device_id!("B0B0B0B0B");
        let server = MatrixMockServer::new().await;
        server.mock_crypto_endpoints_preset().await;
        let source_config = SqliteStoreConfig::new(&source);
        let client = server
            .client_builder_for_crypto_end_to_end(user_id!("@alice:example.org"), device_id!("4L1C3"))
            .on_builder(|builder| {
                builder.sqlite_store_with_config_and_cache_path(source_config, None::<PathBuf>)
            })
            .build()
            .await;
        let peer = server
            .client_builder_for_crypto_end_to_end(peer_user, peer_device)
            .build()
            .await;
        server.exchange_e2ee_identities(&client, &peer).await;
        client.encryption().wait_for_e2ee_initialization_tasks().await;
        let room = server.sync_joined_room(&client, room_id).await;
        {
            let machine_guard = client.olm_machine_for_testing().await;
            let machine = machine_guard.as_ref().expect("olm machine");
            machine.store().save_tracked_users(&[(peer_user, true)]).await.unwrap();
            machine
                .share_room_key(room_id, std::iter::empty(), EncryptionSettings::default())
                .await
                .unwrap();
            let content: matrix_sdk::ruma::serde::Raw<matrix_sdk::ruma::events::AnyMessageLikeEventContent> =
                matrix_sdk::ruma::serde::Raw::from_json_string(
                    json!({ "msgtype": "m.text", "body": "rehearse" }).to_string(),
                )
                .unwrap();
            machine.encrypt_room_event_raw(room_id, "m.room.message", &content).await.unwrap();
            if let Some((transaction_id, request)) =
                machine.get_missing_sessions(std::iter::once(peer_user)).await.unwrap()
            {
                let response = client.send(request).await.unwrap();
                machine.mark_request_as_sent(&transaction_id, &response).await.unwrap();
            }
            let peer_data = machine.get_device(peer_user, peer_device, None).await.unwrap().expect("peer device");
            let (requests, withheld) = machine
                .encrypt_content_for_devices(
                    vec![(*peer_data).clone()],
                    "m.test",
                    &json!({ "body": "rehearse" }),
                    CollectStrategy::AllDevices,
                )
                .await
                .unwrap();
            assert!(withheld.is_empty() && !requests.is_empty());
            machine.bootstrap_cross_signing(false).await.unwrap();
        }
        {
            let queue = room.send_queue();
            queue.set_enabled(false);
            queue
                .send_attachment(
                    "rehearse.bin",
                    mime::APPLICATION_OCTET_STREAM,
                    b"rehearse-attachment-bytes".to_vec(),
                    matrix_sdk::attachment::AttachmentConfig::new(),
                )
                .await
                .unwrap();
        }
        let expected = capture_expectations(&client, &[room_id]).await.unwrap();
        assert!(!expected.queue_transactions[room_id.as_str()].is_empty());
        assert!(!expected.media_digests.is_empty());

        let mut admission = crate::storemigrate::MaintenanceAdmission::new();
        admission.begin().unwrap();
        assert_eq!(
            admission.admit(crate::storemigrate::WorkKind::Send, "txn-new"),
            Err(crate::storemigrate::RefuseWork::Maintenance)
        );
        close_client(&client).await;
        drop(room);
        drop(client);
        drop(peer);
        drop(server);

        let shared = [0x91u8; 32];
        let mut keys = BTreeMap::new();
        for kind in StoreKind::ALL {
            keys.insert(kind, shared);
        }
        let mut modes = BTreeMap::new();
        modes.insert(StoreKind::Media, StoreMode::SdkValuesV1);
        let mut journal = crate::storemigrate::Journal::begin(account, "op-1", "gen-1", "gen-2")
            .unwrap();
        journal
            .apply(
                "op-1",
                crate::storemigrate::Event::RecordKeyFingerprint(store_key_id(
                    StoreKind::State,
                    &shared,
                )),
            )
            .unwrap();
        let report = crate::storemigrate::copy_generation(&source, "gen-2", &keys, &modes).unwrap();
        journal.apply("op-1", crate::storemigrate::Event::Copied).unwrap();
        crate::storemigrate::write_journal(&source, &journal).unwrap();
        let dest = source.join(crate::storemigrate::GENERATIONS_DIR).join("gen-2");
        verify_staged(&source, &dest, &report, &keys, &BTreeMap::new(), None, &expected)
            .await
            .expect("the staged copy verifies offline");
        journal.apply("op-1", crate::storemigrate::Event::Verified).unwrap();
        crate::storemigrate::write_journal(&source, &journal).unwrap();
        assert!(admission.abort());
        assert_eq!(
            crate::storemigrate::activate(&source, &mut journal, "op-1", &report, &keys, None),
            Ok(crate::storemigrate::Phase::Activated)
        );

        set_protection(771, &dest, true, account);
        assert!(
            open_in(&dest, None).await.is_err(),
            "a migrated store opens without its delivered keys"
        );
        set_store_connection_key(771, &dest, StoreKind::State, Some(KeyBytes([0x92; 32])));
        assert!(open_in(&dest, None).await.is_err(), "a wrong file key opens the state store");
        for kind in [StoreKind::State, StoreKind::EventCache, StoreKind::Crypto] {
            set_store_connection_key(771, &dest, kind, Some(KeyBytes(shared)));
        }
        let (config, probe) = open_in(&dest, None)
            .await
            .expect("the activated generation reopens through the normal open path");
        drop(probe);
        let restored = matrix_sdk::Client::builder()
            .homeserver_url("http://127.0.0.1:9")
            .store_config(config)
            .build()
            .await
            .unwrap();
        restored
            .matrix_auth()
            .restore_session(
                matrix_sdk::authentication::matrix::MatrixSession {
                    meta: matrix_sdk::SessionMeta {
                        user_id: user_id!("@alice:example.org").to_owned(),
                        device_id: device_id!("4L1C3").to_owned(),
                    },
                    tokens: matrix_sdk::SessionTokens {
                        access_token: "rehearse".to_owned(),
                        refresh_token: None,
                    },
                },
                matrix_sdk::store::RoomLoadSettings::default(),
            )
            .await
            .unwrap();
        let after = capture_expectations(&restored, &[room_id]).await.unwrap();
        close_client(&restored).await;
        drop(restored);
        assert_eq!(after.user_id, expected.user_id);
        assert_eq!(after.device_id, expected.device_id);
        assert_eq!(after.cross_signing_complete, expected.cross_signing_complete);
        assert_eq!(after.megolm_session_count, expected.megolm_session_count);
        assert_eq!(after.tracked_session_fingerprints, expected.tracked_session_fingerprints);
        assert_eq!(after.queue_transactions, expected.queue_transactions);
        assert_eq!(after.media_digests, expected.media_digests);

        let rels: Vec<String> = report.items.iter().map(|item| item.rel.clone()).collect();
        let cleanup =
            crate::storemigrate::cleanup_retired(&source, &mut journal, "op-1", &rels).unwrap();
        assert_eq!(cleanup.outcome, crate::storemigrate::CleanupOutcome::Removed);
        assert_eq!(journal.phase, crate::storemigrate::Phase::Complete);
        assert!(!source.join(STATE_DATABASE_NAME).exists(), "the legacy plaintext state remains");
        assert!(dest.join(STATE_DATABASE_NAME).is_file(), "cleanup touched the active generation");
        assert!(source.join(crate::storecrypt::MARKER_FILE).is_file());
        forget_store(771, &dest);
        let _ = fs::remove_dir_all(&source);
    }

}
