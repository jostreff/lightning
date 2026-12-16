
use std::collections::HashSet;
use std::io::Read;
use std::path::Path;

use rusqlite::{params, Connection, OptionalExtension};

pub(crate) const INDEX_FILE: &str = "lightning-search.sqlite3";

pub(crate) const MAX_ROWS: i64 = 250_000;

pub(crate) const MIN_QUERY_CHARS: usize = 3;

#[derive(Debug, Clone, PartialEq)]
pub(crate) struct Hit {
    pub event_id: String,
    pub room_id: String,
    pub sender: String,
    pub sender_name: String,
    pub body: String,
    pub msgtype: String,
    pub ts: i64,
    pub filename: String,
    pub edit_id: String,
}

const MAX_FILENAME_BYTES: usize = 255;

fn is_attachment_msgtype(msgtype: &str) -> bool {
    matches!(msgtype, "m.image" | "m.video" | "m.audio" | "m.file")
}

/// Bidirectional controls (embeddings/overrides U+202A-202E, isolates
/// U+2066-2069): not `Cc`, but they let `evil\u{202E}gpj.exe` display as
/// `evilexe.jpg`, in a line shown next to a result.
fn is_bidi_control(c: char) -> bool {
    matches!(c, '\u{202A}'..='\u{202E}' | '\u{2066}'..='\u{2069}')
}

/// A file name as stored: control and bidi-control characters removed, trimmed,
/// bounded to [`MAX_FILENAME_BYTES`] bytes. Only the NAME is kept; never a URL,
/// a key or any other media metadata.
fn clean_filename(raw: &str) -> String {
    let mut out = String::new();
    for c in raw.chars().filter(|c| !c.is_control() && !is_bidi_control(*c)) {
        if out.len() + c.len_utf8() > MAX_FILENAME_BYTES {
            break;
        }
        out.push(c);
    }
    out.trim().to_owned()
}

const SCHEMA_VERSION: i64 = 1;

#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub(crate) struct IndexStats {
    pub messages: i64,
    pub rooms: i64,
}

pub(crate) fn match_expression(query: &str) -> String {
    // Not folded here: `remove_diacritics 2` on the trigram table folds the
    // query too, and a second implementation could drift.
    format!("\"{}\"", query.trim().replace('"', "\"\""))
}

/// True when a query is long enough for trigram to match. Counted in
/// characters: three Chinese characters are nine bytes and a valid query.
pub(crate) fn query_is_long_enough(query: &str) -> bool {
    query.trim().chars().count() >= MIN_QUERY_CHARS
}

pub(crate) struct SearchIndex {
    conn: Connection,
    generation: std::sync::atomic::AtomicU64,
    unpruned: std::sync::atomic::AtomicUsize,
    protected: bool,
    rebuilt: bool,
    rebuild_state: RebuildState,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum RebuildState {
    NotNeeded,
    PendingSource,
    Rebuilding,
    Failed,
    Ready,
}

impl RebuildState {
    pub(crate) fn name(self) -> &'static str {
        match self {
            Self::NotNeeded => "not_needed",
            Self::PendingSource => "pending_source",
            Self::Rebuilding => "rebuilding",
            Self::Failed => "failed",
            Self::Ready => "ready",
        }
    }

    fn from_name(name: &str) -> Option<Self> {
        match name {
            "not_needed" => Some(Self::NotNeeded),
            "pending_source" => Some(Self::PendingSource),
            "rebuilding" => Some(Self::Rebuilding),
            "failed" => Some(Self::Failed),
            "ready" => Some(Self::Ready),
            _ => None,
        }
    }
}

/// Rows written between two eviction checks; `prune` counts the whole table.
const PRUNE_EVERY: usize = 500;
/// Redacted event ids remembered so a late writer cannot index them again.
const MAX_REDACTED: i64 = 50_000;

static GENERATIONS: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(1);

fn next_generation() -> u64 {
    GENERATIONS.fetch_add(1, std::sync::atomic::Ordering::Relaxed)
}

const SQLITE_HEADER: &[u8; 16] = b"SQLite format 3\0";
pub(crate) const SEARCH_KEY_BYTES: usize = 32;

const REBUILD_FILE: &str = "lightning-search.sqlite3.rebuild";
const BACKUP_FILE: &str = "lightning-search.sqlite3.plaintext";
pub(crate) const REBUILD_STATUS_FILE: &str = "lightning-search-rebuild.json";
const REBUILD_STATUS_VERSION: u32 = 1;
const MAX_REBUILD_STATUS_BYTES: usize = 4096;

/// A SQLCipher key. Zeroed when dropped, so a replaced handle does not leave
/// the account's search key in freed memory.
pub(crate) struct SearchKey(pub(crate) [u8; SEARCH_KEY_BYTES]);

impl Drop for SearchKey {
    fn drop(&mut self) {
        for byte in self.0.iter_mut() {
            unsafe { std::ptr::write_volatile(byte, 0) };
        }
    }
}

/// What this handle may do with its search index. A protected account whose
/// key cannot be read is `Locked`: opening or creating the plaintext index is
/// never an acceptable fallback.
pub(crate) enum SearchAccess {
    Plain,
    Keyed(SearchKey),
    Locked,
}

impl Default for SearchAccess {
    fn default() -> Self {
        Self::Plain
    }
}

pub(crate) const FAIL_BEFORE_COPY: u8 = 1;
pub(crate) const FAIL_BEFORE_ACTIVATION: u8 = 2;
pub(crate) const FAIL_AFTER_BACKUP: u8 = 3;
pub(crate) const FAIL_AFTER_ACTIVATION: u8 = 4;
pub(crate) const FAIL_LEAVE_STAGING: u8 = 5;

#[cfg(test)]
std::thread_local! {
    static REBUILD_FAILPOINT: std::cell::Cell<u8> = const { std::cell::Cell::new(0) };
}

#[cfg(test)]
pub(crate) fn set_rebuild_failpoint(point: u8) {
    REBUILD_FAILPOINT.with(|value| value.set(point));
}

#[cfg(test)]
fn fail_at(point: u8) -> bool {
    REBUILD_FAILPOINT.with(|value| value.get()) == point
}

#[cfg(not(test))]
fn fail_at(_point: u8) -> bool {
    false
}

fn cipher_version(conn: &Connection) -> Option<String> {
    conn.query_row("PRAGMA cipher_version", [], |r| r.get::<_, String>(0))
        .optional()
        .ok()
        .flatten()
        .filter(|version| !version.trim().is_empty())
}

fn apply_key(conn: &Connection, key: &SearchKey) -> Result<(), String> {
    if !cfg!(feature = "sqlcipher") {
        return Err("this build has no SQLCipher support for the search index".to_owned());
    }
    const HEX: &[u8; 16] = b"0123456789abcdef";
    let mut sql = Vec::with_capacity(key.0.len() * 2 + 32);
    sql.extend_from_slice(b"PRAGMA key = \"x'");
    for &byte in key.0.iter() {
        sql.push(HEX[usize::from(byte >> 4)]);
        sql.push(HEX[usize::from(byte & 0x0f)]);
    }
    sql.extend_from_slice(b"'\";");
    let result = conn.execute_batch(
        std::str::from_utf8(&sql).map_err(|_| "invalid search key literal".to_owned())?,
    );
    for byte in sql.iter_mut() {
        unsafe { std::ptr::write_volatile(byte, 0) };
    }
    result.map_err(|_| "cannot key the search index".to_owned())?;
    if cipher_version(conn).is_none() {
        return Err("this build has no SQLCipher support for the search index".to_owned());
    }
    Ok(())
}

fn is_plaintext_sqlite(path: &Path) -> Result<bool, String> {
    let mut file = match std::fs::File::open(path) {
        Ok(file) => file,
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => return Ok(false),
        Err(e) => return Err(format!("cannot inspect the search index: {e}")),
    };
    let mut header = [0u8; 16];
    match file.read_exact(&mut header) {
        Ok(()) => Ok(&header == SQLITE_HEADER),
        Err(e) if e.kind() == std::io::ErrorKind::UnexpectedEof => Ok(false),
        Err(e) => Err(format!("cannot inspect the search index: {e}")),
    }
}

fn path_exists(path: &Path) -> bool {
    std::fs::metadata(path).map(|meta| meta.len() > 0).unwrap_or(false)
}

fn sibling(path: &Path, suffix: &str) -> std::path::PathBuf {
    path.with_file_name(format!(
        "{}{suffix}",
        path.file_name().and_then(|n| n.to_str()).unwrap_or(INDEX_FILE)
    ))
}

fn remove_db_files(path: &Path) -> Result<(), String> {
    for suffix in ["", "-wal", "-shm", "-journal"] {
        let file = sibling(path, suffix);
        match std::fs::remove_file(&file) {
            Ok(()) => {}
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => {}
            Err(e) => return Err(format!("cannot replace the old search index: {e}")),
        }
    }
    Ok(())
}

fn remove_index_files(path: &Path) -> Result<(), String> {
    remove_db_files(path)
}

fn remove_sidecars(path: &Path) {
    for suffix in ["-wal", "-shm"] {
        let _ = std::fs::remove_file(sibling(path, suffix));
    }
}

fn move_db_files(from: &Path, to: &Path) -> Result<(), String> {
    move_db_parts(from, to, ["", "-wal", "-shm", "-journal"])
}

// Restore the main file last: a second interruption must still leave the
// backup main visible so recovery retries any remaining sidecar moves.
fn restore_db_files(from: &Path, to: &Path) -> Result<(), String> {
    move_db_parts(from, to, ["-wal", "-shm", "-journal", ""])
}

fn move_db_parts(from: &Path, to: &Path, suffixes: [&str; 4]) -> Result<(), String> {
    for suffix in suffixes {
        let source = sibling(from, suffix);
        let target = sibling(to, suffix);
        match std::fs::rename(&source, &target) {
            Ok(()) => {}
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => {}
            Err(e) => return Err(format!("cannot move the search index aside: {e}")),
        }
    }
    Ok(())
}

fn write_rebuild_status(
    store_dir: &Path,
    state: RebuildState,
    messages: i64,
    redacted: i64,
) -> Result<(), String> {
    let payload = serde_json::json!({
        "version": REBUILD_STATUS_VERSION,
        "state": state.name(),
        "messages": messages,
        "redacted": redacted,
    });
    let bytes = serde_json::to_vec(&payload)
        .map_err(|e| format!("cannot serialize search rebuild status: {e}"))?;
    if bytes.len() > MAX_REBUILD_STATUS_BYTES {
        return Err("search rebuild status exceeds its size limit".to_owned());
    }
    let path = store_dir.join(REBUILD_STATUS_FILE);
    let tmp = store_dir.join(format!("{REBUILD_STATUS_FILE}.tmp"));
    std::fs::write(&tmp, bytes)
        .map_err(|e| format!("cannot write search rebuild status: {e}"))?;
    std::fs::rename(tmp, path)
        .map_err(|e| format!("cannot replace search rebuild status: {e}"))
}

/// The persisted rebuild state from a previous process, if it is readable and
/// from a version this build understands.
pub(crate) fn read_rebuild_status(store_dir: &Path) -> Option<RebuildState> {
    let path = store_dir.join(REBUILD_STATUS_FILE);
    let file = std::fs::File::open(&path).ok()?;
    let mut bytes = Vec::new();
    file.take(MAX_REBUILD_STATUS_BYTES as u64 + 1).read_to_end(&mut bytes).ok()?;
    if bytes.len() > MAX_REBUILD_STATUS_BYTES {
        return None;
    }
    let value: serde_json::Value = serde_json::from_slice(&bytes).ok()?;
    if value.get("version")?.as_u64()? != u64::from(REBUILD_STATUS_VERSION) {
        return None;
    }
    RebuildState::from_name(value.get("state")?.as_str()?)
}

fn recover_interrupted_rebuild(store_dir: &Path) -> Result<(), String> {
    let main = store_dir.join(INDEX_FILE);
    let staging = store_dir.join(REBUILD_FILE);
    let backup = store_dir.join(BACKUP_FILE);
    // A staging database was never authoritative; the old main must survive.
    remove_db_files(&staging)?;
    // A backup without a main means activation was interrupted after the old
    // index moved aside. Restore it before any keyed open.
    if std::fs::metadata(&backup).is_ok() && !path_exists(&main) {
        restore_db_files(&backup, &main)?;
    }
    if path_exists(&main) && !is_plaintext_sqlite(&main)? {
        remove_db_files(&backup)?;
    }
    // A process that stopped mid-rebuild cannot leave a ready or rebuilding
    // status behind; the next successful open writes `ready` itself.
    if read_rebuild_status(store_dir) == Some(RebuildState::Rebuilding) {
        write_rebuild_status(store_dir, RebuildState::Failed, 0, 0)?;
    }
    Ok(())
}

impl SearchIndex {
    pub(crate) fn open_in(store_dir: &Path) -> Result<Self, String> {
        Self::open_with(store_dir, &SearchAccess::Plain, false)
    }

    /// The key is applied before the first schema query. A plaintext index is a
    /// derived projection: it is replaced only by a staged, validated build
    /// while the old file remains readable until activation. An encrypted index
    /// is never replaced because a key is missing or wrong.
    pub(crate) fn open_with(
        store_dir: &Path,
        access: &SearchAccess,
        sdk_source_available: bool,
    ) -> Result<Self, String> {
        Self::open_with_control(store_dir, access, sdk_source_available, Some(&|| {}), &|| false)
    }

    pub(crate) fn open_with_control(
        store_dir: &Path,
        access: &SearchAccess,
        sdk_source_available: bool,
        rebuilding: Option<&dyn Fn()>,
        stopped: &dyn Fn() -> bool,
    ) -> Result<Self, String> {
        if stopped() {
            return Err("the search index is closed for this session".to_owned());
        }
        let path = store_dir.join(INDEX_FILE);
        match access {
            SearchAccess::Locked => {
                recover_interrupted_rebuild(store_dir)?;
                Err("the search index is locked: its key is unavailable".to_owned())
            }
            SearchAccess::Plain => {
                recover_interrupted_rebuild(store_dir)?;
                if std::fs::metadata(&path).map(|m| m.len() > 0).unwrap_or(false)
                    && !is_plaintext_sqlite(&path)?
                {
                    return Err(
                        "the search index is encrypted and its key is unavailable".to_owned()
                    );
                }
                let conn = Connection::open(&path)
                    .map_err(|e| format!("cannot open the search index: {e}"))?;
                Self::from_connection(conn)
            }
            SearchAccess::Keyed(key) => {
                recover_interrupted_rebuild(store_dir)?;
                Self::open_keyed(store_dir, key, sdk_source_available, rebuilding, stopped)
            }
        }
    }

    fn open_keyed(
        store_dir: &Path,
        key: &SearchKey,
        sdk_source_available: bool,
        rebuilding: Option<&dyn Fn()>,
        stopped: &dyn Fn() -> bool,
    ) -> Result<Self, String> {
        let path = store_dir.join(INDEX_FILE);
        let backup = store_dir.join(BACKUP_FILE);
        if path_exists(&path) {
            if is_plaintext_sqlite(&path)? {
                if !sdk_source_available {
                    write_rebuild_status(store_dir, RebuildState::PendingSource, 0, 0)?;
                    return Err(
                        "the search index needs an encrypted rebuild, but its SDK source is not available"
                            .to_owned(),
                    );
                }
                let rebuilding = rebuilding.ok_or_else(||
                    "the search index needs an encrypted rebuild".to_owned())?;
                return Self::rebuild_keyed(store_dir, key, rebuilding, stopped);
            }
            let conn = Connection::open(&path)
                .map_err(|e| format!("cannot open the search index: {e}"))?;
            apply_key(&conn, key)?;
            if conn
                .query_row("SELECT count(*) FROM sqlite_master", [], |r| r.get::<_, i64>(0))
                .is_ok()
            {
                let mut index = Self::from_connection(conn)?;
                index.protected = true;
                index.rebuild_state = RebuildState::Ready;
                // An earlier process may have stopped after activation or failed
                // a later step; the keyed index now open is the authority.
                // Do not report ready while the old plaintext generation remains.
                remove_db_files(&backup)?;
                if read_rebuild_status(store_dir) != Some(RebuildState::Ready) {
                    let stats = index.stats()?;
                    write_rebuild_status(
                        store_dir,
                        RebuildState::Ready,
                        stats.messages,
                        index.redacted_count(),
                    )?;
                }
                return Ok(index);
            }
            return Err(
                "the search index could not be opened with its key (wrong key or unsupported format)"
                    .to_owned(),
            );
        }
        // No main file: a fresh keyed index. A stale backup from an interrupted
        // activation is not authoritative without its main file.
        remove_db_files(&backup)?;
        let conn = Connection::open(&path)
            .map_err(|e| format!("cannot recreate the search index: {e}"))?;
        apply_key(&conn, key)?;
        let mut index = Self::from_connection(conn)?;
        index.protected = true;
        index.rebuild_state = RebuildState::Ready;
        write_rebuild_status(store_dir, RebuildState::Ready, 0, 0)?;
        Ok(index)
    }

    fn rebuild_keyed(
        store_dir: &Path, key: &SearchKey, rebuilding: &dyn Fn(),
        stopped: &dyn Fn() -> bool,
    ) -> Result<Self, String> {
        let source_path = store_dir.join(INDEX_FILE);
        let staging_path = store_dir.join(REBUILD_FILE);
        let backup_path = store_dir.join(BACKUP_FILE);
        write_rebuild_status(store_dir, RebuildState::Rebuilding, 0, 0)?;
        rebuilding();

        let fail = |state: RebuildState, message: &str, staging: &Path| {
            let _ = remove_db_files(staging);
            match write_rebuild_status(store_dir, state, 0, 0) {
                Ok(()) => message.to_owned(),
                Err(e) => format!("{message}; {e}"),
            }
        };
        if stopped() {
            return Err(fail(RebuildState::Failed, "search rebuild cancelled", &staging_path));
        }
        remove_db_files(&staging_path)
            .map_err(|e| fail(RebuildState::Failed, &e, &staging_path))?;

        let conn = Connection::open(&staging_path)
            .map_err(|e| fail(RebuildState::Failed, &format!("cannot stage the encrypted search index: {e}"), &staging_path))?;
        apply_key(&conn, key).map_err(|e| fail(RebuildState::Failed, &e, &staging_path))?;
        let staging = Self::from_connection(conn)
            .map_err(|e| fail(RebuildState::Failed, &e, &staging_path))?;
        if fail_at(FAIL_BEFORE_COPY) {
            drop(staging);
            return Err(fail(
                RebuildState::Failed,
                "the encrypted search rebuild failed before copying",
                &staging_path,
            ));
        }

        // Read-write so a hot journal beside the old index can be recovered before copying.
        let source = Connection::open_with_flags(
            &source_path,
            rusqlite::OpenFlags::SQLITE_OPEN_READ_WRITE,
        )
        .map_err(|e| fail(RebuildState::Failed, &format!("cannot read the old search index: {e}"), &staging_path))?;
        let copied = (|| -> Result<(i64, i64), String> {
            let tx = staging.conn.unchecked_transaction()
                .map_err(|e| format!("cannot start the encrypted search rebuild: {e}"))?;
            let counts = staging.copy_plaintext(&source, stopped)?;
            if stopped() { return Err("search rebuild cancelled".to_owned()); }
            tx.commit().map_err(|e| format!("cannot commit the encrypted search rebuild: {e}"))?;
            Ok(counts)
        })();
        let counts = match copied {
            Ok(counts) => counts,
            Err(e) => {
                drop(source);
                drop(staging);
                return Err(fail(RebuildState::Failed, &e, &staging_path));
            }
        };
        drop(source);
        if fail_at(FAIL_LEAVE_STAGING) {
            // Simulates a process stop with a complete staging file and no activation.
            return Err(
                "the encrypted search rebuild was interrupted before activation".to_owned(),
            );
        }
        if fail_at(FAIL_BEFORE_ACTIVATION) {
            drop(staging);
            return Err(fail(
                RebuildState::Failed,
                "the encrypted search rebuild failed before activation",
                &staging_path,
            ));
        }

        if stopped() {
            drop(staging);
            return Err(fail(RebuildState::Failed, "search rebuild cancelled", &staging_path));
        }
        let checkpoint = staging.conn.query_row(
            "PRAGMA wal_checkpoint(TRUNCATE)", [], |row| row.get::<_, i64>(0));
        drop(staging);
        if !matches!(checkpoint, Ok(0)) {
            return Err(fail(RebuildState::Failed,
                "cannot checkpoint the staged search index", &staging_path));
        }
        remove_sidecars(&staging_path);
        if stopped() {
            return Err(fail(RebuildState::Failed, "search rebuild cancelled", &staging_path));
        }

        remove_db_files(&backup_path)
            .map_err(|e| fail(RebuildState::Failed, &e, &staging_path))?;
        if let Err(e) = move_db_files(&source_path, &backup_path) {
            let _ = restore_db_files(&backup_path, &source_path);
            return Err(fail(RebuildState::Failed, &e, &staging_path));
        }
        if fail_at(FAIL_AFTER_BACKUP) {
            let _ = restore_db_files(&backup_path, &source_path);
            return Err(fail(
                RebuildState::Failed,
                "the encrypted search rebuild failed after moving the old index aside",
                &staging_path,
            ));
        }
        std::fs::rename(&staging_path, &source_path).map_err(|e| {
            let _ = restore_db_files(&backup_path, &source_path);
            fail(
                RebuildState::Failed,
                &format!("cannot activate the encrypted search index: {e}"),
                &staging_path,
            )
        })?;
        if fail_at(FAIL_AFTER_ACTIVATION) {
            let _ = remove_db_files(&source_path);
            let _ = restore_db_files(&backup_path, &source_path);
            return Err(fail(
                RebuildState::Failed,
                "the encrypted search rebuild failed after activation",
                &staging_path,
            ));
        }

        let conn = Connection::open(&source_path)
            .map_err(|e| fail(RebuildState::Failed, &format!("cannot reopen the encrypted search index: {e}"), &staging_path))?;
        apply_key(&conn, key).map_err(|e| fail(RebuildState::Failed, &e, &staging_path))?;
        let mut index = Self::from_connection(conn)
            .map_err(|e| fail(RebuildState::Failed, &e, &staging_path))?;
        let stats = index.stats().map_err(|e| fail(RebuildState::Failed, &e, &staging_path))?;
        let redacted: i64 = index.conn.query_row("SELECT count(*) FROM redacted", [], |r| r.get(0))
            .map_err(|e| fail(RebuildState::Failed, &e.to_string(), &staging_path))?;
        if stats.messages != counts.0 || redacted != counts.1 {
            drop(index);
            let _ = remove_db_files(&source_path);
            let _ = restore_db_files(&backup_path, &source_path);
            return Err(fail(
                RebuildState::Failed,
                "the encrypted search rebuild lost messages or redactions",
                &staging_path,
            ));
        }
        remove_db_files(&backup_path)
            .map_err(|e| fail(RebuildState::Failed, &e, &staging_path))?;
        write_rebuild_status(store_dir, RebuildState::Ready, stats.messages, counts.1)?;
        index.protected = true;
        index.rebuilt = true;
        index.rebuild_state = RebuildState::Ready;
        Ok(index)
    }

    fn copy_plaintext(&self, source: &Connection, stopped: &dyn Fn() -> bool)
        -> Result<(i64, i64), String> {
        let columns = [
            "id",
            "event_id",
            "room_id",
            "sender",
            "sender_name",
            "body",
            "msgtype",
            "ts",
            "filename",
            "edit_id",
            "edit_ts",
        ];
        let mut present = HashSet::new();
        {
            let mut stmt = source
                .prepare("SELECT name FROM pragma_table_info('messages')")
                .map_err(|e| format!("cannot inspect the old search index: {e}"))?;
            let rows = stmt
                .query_map([], |row| row.get::<_, String>(0))
                .map_err(|e| format!("cannot inspect the old search index: {e}"))?;
            for row in rows {
                present.insert(row.map_err(|e| format!("cannot inspect the old search index: {e}"))?);
            }
        }
        let select = columns
            .iter()
            .map(|column| {
                if present.contains(*column) {
                    (*column).to_owned()
                } else {
                    "NULL".to_owned()
                }
            })
            .collect::<Vec<_>>()
            .join(",");
        let source_messages: i64 = source
            .query_row("SELECT count(*) FROM messages", [], |row| row.get(0))
            .map_err(|e| format!("cannot read the old search index: {e}"))?;
        let sql = format!(
            "INSERT INTO messages({}) VALUES (?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11)",
            columns.join(",")
        );
        let mut insert = self
            .conn
            .prepare(&sql)
            .map_err(|e| format!("cannot stage the old search rows: {e}"))?;
        {
            let mut select_stmt = source
                .prepare(&format!("SELECT {select} FROM messages ORDER BY id"))
                .map_err(|e| format!("cannot read the old search index: {e}"))?;
            let mut rows = select_stmt
                .query([])
                .map_err(|e| format!("cannot read the old search index: {e}"))?;
            while let Some(row) = rows
                .next()
                .map_err(|e| format!("cannot read the old search index: {e}"))?
            {
                if stopped() {
                    return Err("search rebuild cancelled".to_owned());
                }
                let values = (0..columns.len())
                    .map(|index| row.get::<_, rusqlite::types::Value>(index))
                    .collect::<Result<Vec<_>, _>>()
                    .map_err(|e| format!("cannot read the old search index: {e}"))?;
                insert
                    .execute(rusqlite::params_from_iter(values))
                    .map_err(|e| format!("cannot stage the old search rows: {e}"))?;
            }
        }
        let source_redacted: i64 = if source
            .query_row(
                "SELECT count(*) FROM sqlite_master WHERE type='table' AND name='redacted'",
                [],
                |row| row.get::<_, i64>(0),
            )
            .map_err(|e| format!("cannot inspect the old redaction list: {e}"))?
            > 0
        {
            let mut stmt = source
                .prepare("SELECT event_id FROM redacted")
                .map_err(|e| format!("cannot read the old redaction list: {e}"))?;
            let rows = stmt
                .query_map([], |row| row.get::<_, String>(0))
                .map_err(|e| format!("cannot read the old redaction list: {e}"))?;
            let mut insert_redacted = self
                .conn
                .prepare("INSERT OR IGNORE INTO redacted(event_id) VALUES (?1)")
                .map_err(|e| format!("cannot stage the old redaction list: {e}"))?;
            let mut count = 0;
            for row in rows {
                if stopped() {
                    return Err("search rebuild cancelled".to_owned());
                }
                insert_redacted
                    .execute(params![row.map_err(|e| format!("cannot read the old redaction list: {e}"))?])
                    .map_err(|e| format!("cannot stage the old redaction list: {e}"))?;
                count += 1;
            }
            count
        } else {
            0
        };
        if stopped() { return Err("search rebuild cancelled".to_owned()); }
        self.conn
            .execute_batch("INSERT INTO messages_fts(messages_fts) VALUES('integrity-check');")
            .map_err(|e| format!("the staged search index failed its integrity check: {e}"))?;
        let staged_messages = self.stats()?.messages;
        if staged_messages != source_messages {
            return Err(format!(
                "the staged search index has {staged_messages} messages, expected {source_messages}"
            ));
        }
        let staged_redacted: i64 = self
            .conn
            .query_row("SELECT count(*) FROM redacted", [], |row| row.get(0))
            .map_err(|e| format!("cannot count the staged redaction list: {e}"))?;
        if staged_redacted != source_redacted {
            return Err(format!(
                "the staged search index has {staged_redacted} redactions, expected {source_redacted}"
            ));
        }
        Ok((staged_messages, staged_redacted))
    }

    #[cfg(test)]
    pub(crate) fn open_in_memory() -> Result<Self, String> {
        let conn = Connection::open_in_memory().map_err(|e| e.to_string())?;
        Self::from_connection(conn)
    }

    #[cfg(test)]
    pub(crate) fn checkpoint_for_test(&self) {
        let busy: i64 = self
            .conn
            .query_row("PRAGMA wal_checkpoint(TRUNCATE)", [], |row| row.get(0))
            .expect("search fixture checkpoint");
        assert_eq!(busy, 0, "search fixture checkpoint must finish");
    }

    fn from_connection(conn: Connection) -> Result<Self, String> {
        let index = Self {
            conn,
            generation: std::sync::atomic::AtomicU64::new(next_generation()),
            unpruned: std::sync::atomic::AtomicUsize::new(0),
            protected: false,
            rebuilt: false,
            rebuild_state: RebuildState::NotNeeded,
        };
        index.ensure_schema()?;
        index
            .conn
            .execute_batch(
                "CREATE TABLE IF NOT EXISTS redacted(event_id TEXT PRIMARY KEY) WITHOUT ROWID;",
            )
            .map_err(|e| format!("cannot create the redaction list: {e}"))?;
        Ok(index)
    }

    fn ensure_schema(&self) -> Result<(), String> {
        // WAL so indexing writes do not block search reads; NORMAL synchronous,
        // since losing an index tail on power loss only costs a re-index.
        // journal_size_limit: without one the WAL file keeps its high-water
        // size for good (measured: 4 MiB beside a 143 KiB index), and one big
        // room batch from "index all rooms" grows it past that, since nothing
        // checkpoints inside a transaction. Truncated back to 1 MiB after a
        // checkpoint instead.
        self.conn
            .execute_batch(
                "PRAGMA journal_mode=WAL;
                 PRAGMA synchronous=NORMAL;
                 PRAGMA journal_size_limit=1048576;

                 CREATE TABLE IF NOT EXISTS messages(
                     id            INTEGER PRIMARY KEY,
                     event_id      TEXT NOT NULL UNIQUE,
                     room_id       TEXT NOT NULL,
                     sender        TEXT NOT NULL,
                     sender_name   TEXT NOT NULL DEFAULT '',
                     body          TEXT NOT NULL DEFAULT '',
                     msgtype       TEXT NOT NULL DEFAULT '',
                     ts            INTEGER NOT NULL
                     -- `filename`, `edit_id` and `edit_ts` are added by migrate(): an index
                     -- made before them has neither, and ALTER TABLE ADD COLUMN
                     -- is the one change that costs it nothing.
                 );
                 CREATE INDEX IF NOT EXISTS messages_room_ts
                     ON messages(room_id, ts DESC);
                 CREATE INDEX IF NOT EXISTS messages_ts ON messages(ts);

                 -- EXTERNAL CONTENT: the FTS table stores only the index and
                 -- reads the text from `messages`, so the folded copies are
                 -- not held twice. content_rowid ties them together.
                 -- THE TOKENIZER FOLDS, so nothing here stores a second
                 -- folded copy of the text. Measured, not assumed:
                 -- trigramCanFoldDiacriticsItself pins that
                 -- `remove_diacritics 2` on a trigram table makes both the
                 -- stored text and the QUERY case- and accent-insensitive, so
                 -- `koln` and `KÖLN` both find `Köln`. Carrying folded columns
                 -- as well would spend a fifth of the database on a duplicate
                 -- and add a way for the two copies to disagree.
                 CREATE VIRTUAL TABLE IF NOT EXISTS messages_fts USING fts5(
                     body,
                     sender_name,
                     content='messages',
                     content_rowid='id',
                     tokenize='trigram remove_diacritics 2'
                 );

                 -- External content means FTS5 does NOT see writes to the
                 -- content table on its own; these triggers are the contract.
                 CREATE TRIGGER IF NOT EXISTS messages_ai AFTER INSERT ON messages BEGIN
                     INSERT INTO messages_fts(rowid, body, sender_name)
                     VALUES (new.id, new.body, new.sender_name);
                 END;
                 CREATE TRIGGER IF NOT EXISTS messages_ad AFTER DELETE ON messages BEGIN
                     INSERT INTO messages_fts(messages_fts, rowid, body, sender_name)
                     VALUES ('delete', old.id, old.body, old.sender_name);
                 END;
                 -- messages_au is (re)created by migrate(), with a WHEN clause.",
            )
            .map_err(|e| format!("cannot prepare the search index: {e}"))?;
        self.migrate()
    }

    fn migrate(&self) -> Result<(), String> {
        self.conn
            .execute_batch("BEGIN IMMEDIATE;")
            .map_err(|e| format!("cannot migrate the search index: {e}"))?;
        match self.migrate_steps() {
            Ok(()) => self
                .conn
                .execute_batch("COMMIT;")
                .map_err(|e| format!("cannot migrate the search index: {e}")),
            Err(e) => {
                let _ = self.conn.execute_batch("ROLLBACK;");
                Err(e)
            }
        }
    }

    fn migrate_steps(&self) -> Result<(), String> {
        let version: i64 = self
            .conn
            .query_row("PRAGMA user_version", [], |r| r.get(0))
            .map_err(|e| format!("cannot read the search index version: {e}"))?;
        let fail = |e: rusqlite::Error| format!("cannot migrate the search index: {e}");
        for (column, kind) in [("filename", "TEXT"), ("edit_id", "TEXT"), ("edit_ts", "INTEGER")] {
            let present: bool = self
                .conn
                .prepare("SELECT 1 FROM pragma_table_info('messages') WHERE name = ?1")
                .and_then(|mut stmt| stmt.exists([column]))
                .map_err(|e| format!("cannot inspect the search index: {e}"))?;
            if !present {
                self.conn
                    .execute_batch(&format!("ALTER TABLE messages ADD COLUMN {column} {kind};"))
                    .map_err(fail)?;
            }
        }
        if version < SCHEMA_VERSION {
            self.conn
                .execute_batch("DROP TRIGGER IF EXISTS messages_au;")
                .map_err(fail)?;
        }
        self.conn
            .execute_batch(
                "CREATE TRIGGER IF NOT EXISTS messages_au AFTER UPDATE ON messages
                 WHEN old.body IS NOT new.body OR old.sender_name IS NOT new.sender_name
                 BEGIN
                     INSERT INTO messages_fts(messages_fts, rowid, body, sender_name)
                     VALUES ('delete', old.id, old.body, old.sender_name);
                     INSERT INTO messages_fts(rowid, body, sender_name)
                     VALUES (new.id, new.body, new.sender_name);
                 END;

                 -- File names: external content again, rows only for non-empty
                 -- names, so the 'delete' command always names what was stored.
                 -- Redacting an edit looks rows up by `edit_id`. Partial, so it
                 -- holds only rows that were edited, and it is empty when
                 -- created: no write burst.
                 CREATE INDEX IF NOT EXISTS messages_edit_id
                     ON messages(edit_id) WHERE edit_id IS NOT NULL;
                 CREATE VIRTUAL TABLE IF NOT EXISTS messages_fn_fts USING fts5(
                     filename,
                     content='messages',
                     content_rowid='id',
                     tokenize='trigram remove_diacritics 2'
                 );
                 CREATE TRIGGER IF NOT EXISTS messages_fn_ai AFTER INSERT ON messages
                 BEGIN
                     INSERT INTO messages_fn_fts(rowid, filename)
                     SELECT new.id, new.filename WHERE ifnull(new.filename, '') <> '';
                 END;
                 CREATE TRIGGER IF NOT EXISTS messages_fn_ad AFTER DELETE ON messages
                 BEGIN
                     INSERT INTO messages_fn_fts(messages_fn_fts, rowid, filename)
                     SELECT 'delete', old.id, old.filename WHERE ifnull(old.filename, '') <> '';
                 END;
                 CREATE TRIGGER IF NOT EXISTS messages_fn_au AFTER UPDATE ON messages
                 WHEN old.filename IS NOT new.filename
                 BEGIN
                     INSERT INTO messages_fn_fts(messages_fn_fts, rowid, filename)
                     SELECT 'delete', old.id, old.filename WHERE ifnull(old.filename, '') <> '';
                     INSERT INTO messages_fn_fts(rowid, filename)
                     SELECT new.id, new.filename WHERE ifnull(new.filename, '') <> '';
                 END;",
            )
            .map_err(fail)?;
        if version < SCHEMA_VERSION {
            self.conn
                .execute_batch(&format!("PRAGMA user_version = {SCHEMA_VERSION};"))
                .map_err(fail)?;
        }
        Ok(())
    }

    pub(crate) fn upsert(
        &self,
        event_id: &str,
        room_id: &str,
        sender: &str,
        sender_name: &str,
        body: &str,
        msgtype: &str,
        ts: i64,
    ) -> Result<bool, String> {
        if self.redacted_among(&[event_id.to_owned()])?.contains(event_id) {
            return Ok(false);
        }
        self.upsert_named(event_id, room_id, sender, sender_name, body, msgtype, ts, None)
    }

    pub(crate) fn upsert_named(
        &self,
        event_id: &str,
        room_id: &str,
        sender: &str,
        sender_name: &str,
        body: &str,
        msgtype: &str,
        ts: i64,
        filename: Option<&str>,
    ) -> Result<bool, String> {
        let filename = filename.map(clean_filename);
        if event_id.is_empty() || room_id.is_empty() {
            return Ok(false);
        }
        if body.trim().is_empty() {
            return Ok(false);
        }
        self.conn
            .execute(
                "INSERT INTO messages
                    (event_id, room_id, sender, sender_name, body, msgtype, ts, filename)
                 VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8)
                 ON CONFLICT(event_id) DO UPDATE SET
                     body        = excluded.body,
                     sender_name = excluded.sender_name,
                     msgtype     = excluded.msgtype,
                     filename    = COALESCE(excluded.filename, messages.filename)
                 WHERE messages.body IS NOT excluded.body
                    OR messages.sender_name IS NOT excluded.sender_name
                    OR messages.msgtype IS NOT excluded.msgtype
                    OR (excluded.filename IS NOT NULL
                        AND messages.filename IS NOT excluded.filename)",
                params![
                    event_id,
                    room_id,
                    sender,
                    sender_name,
                    body,
                    msgtype,
                    ts,
                    filename,
                ],
            )
            .map(|changed| changed != 0)
            .map_err(|e| format!("cannot index a message: {e}"))
    }

    pub(crate) fn stale_filename_ids(
        &self,
        event_ids: &[String],
    ) -> Result<HashSet<String>, String> {
        let mut out = HashSet::new();
        for slice in event_ids.chunks(500) {
            if slice.is_empty() {
                continue;
            }
            let placeholders = std::iter::repeat("?")
                .take(slice.len())
                .collect::<Vec<_>>()
                .join(",");
            let sql = format!(
                "SELECT event_id FROM messages
                 WHERE filename IS NULL
                   AND msgtype IN ('m.image','m.video','m.audio','m.file')
                   AND event_id IN ({placeholders})"
            );
            let mut stmt = self.conn.prepare(&sql).map_err(|e| e.to_string())?;
            let rows = stmt
                .query_map(rusqlite::params_from_iter(slice.iter()), |r| {
                    r.get::<_, String>(0)
                })
                .map_err(|e| e.to_string())?;
            for row in rows {
                out.insert(row.map_err(|e| e.to_string())?);
            }
        }
        Ok(out)
    }

    pub(crate) fn fill_filename(&self, event_id: &str, filename: &str) -> Result<bool, String> {
        self.conn
            .execute(
                "UPDATE messages SET filename = ?2 WHERE event_id = ?1 AND filename IS NULL",
                params![event_id, clean_filename(filename)],
            )
            .map(|changed| changed != 0)
            .map_err(|e| format!("cannot record a file name: {e}"))
    }

    fn original_of(&self, event_id: &str) -> Result<Option<Original>, String> {
        self.conn
            .query_row(
                "SELECT room_id, sender, edit_ts, edit_id FROM messages WHERE event_id = ?1",
                params![event_id],
                |r| {
                    Ok(Original {
                        room_id: r.get(0)?,
                        sender: r.get(1)?,
                        edit_ts: r.get(2)?,
                        edit_id: r.get(3)?,
                    })
                },
            )
            .optional()
            .map_err(|e| e.to_string())
    }

    fn set_edit(&self, event_id: &str, edit_id: Option<&str>, edit_ts: i64) -> Result<bool, String> {
        self.conn
            .execute(
                "UPDATE messages SET edit_id = ?2, edit_ts = ?3
                 WHERE event_id = ?1 AND (edit_id IS NOT ?2 OR edit_ts IS NOT ?3)",
                params![event_id, edit_id, edit_ts],
            )
            .map(|changed| changed != 0)
            .map_err(|e| format!("cannot record an edit: {e}"))
    }

    /// Returns the messages whose shown edit this was; their rows are gone
    /// and only the event cache can say what they read before that edit.
    pub(crate) fn remove_event(&self, event_id: &str) -> Result<Vec<String>, String> {
        self.note_redacted(event_id)?;
        self.conn
            .execute("DELETE FROM messages WHERE event_id = ?1", params![event_id])
            .map_err(|e| format!("cannot remove a message from the index: {e}"))?;
        let mut stmt = self
            .conn
            .prepare("DELETE FROM messages WHERE edit_id = ?1 RETURNING event_id")
            .map_err(|e| e.to_string())?;
        let edited = stmt
            .query_map(params![event_id], |r| r.get::<_, String>(0))
            .and_then(|rows| rows.collect::<Result<Vec<_>, _>>())
            .map_err(|e| format!("cannot remove an edited message from the index: {e}"))?;
        Ok(edited)
    }

    /// Every writer checks this list, so a redaction processed before the
    /// message it redacts still wins.
    fn note_redacted(&self, event_id: &str) -> Result<(), String> {
        let added = self
            .conn
            .execute("INSERT OR IGNORE INTO redacted(event_id) VALUES (?1)", params![event_id])
            .map_err(|e| format!("cannot record a redaction: {e}"))?;
        if added > 0 {
            // A WITHOUT ROWID LIMIT scans in event_id order, so the new row
            // must be excluded or a low-sorting id deletes its own tombstone.
            let _ = self.conn.execute(
                "DELETE FROM redacted WHERE event_id IN (
                     SELECT event_id FROM redacted WHERE event_id <> ?1
                     ORDER BY event_id LIMIT max(0, (SELECT count(*) FROM redacted) - ?2))",
                params![event_id, MAX_REDACTED],
            );
        }
        Ok(())
    }

    pub(crate) fn redacted_among(&self, event_ids: &[String]) -> Result<HashSet<String>, String> {
        let mut out = HashSet::new();
        for slice in event_ids.chunks(500) {
            if slice.is_empty() {
                continue;
            }
            let placeholders = vec!["?"; slice.len()].join(",");
            let sql = format!("SELECT event_id FROM redacted WHERE event_id IN ({placeholders})");
            let mut stmt = self.conn.prepare(&sql).map_err(|e| e.to_string())?;
            let rows = stmt
                .query_map(rusqlite::params_from_iter(slice.iter()), |r| r.get::<_, String>(0))
                .map_err(|e| e.to_string())?;
            for row in rows {
                out.insert(row.map_err(|e| e.to_string())?);
            }
        }
        Ok(out)
    }

    /// Evicts past the row cap once enough has been written since the last check.
    pub(crate) fn maybe_prune(&self, written: usize) {
        let before = self.unpruned.fetch_add(written, std::sync::atomic::Ordering::Relaxed);
        if before + written >= PRUNE_EVERY {
            self.unpruned.store(0, std::sync::atomic::Ordering::Relaxed);
            let _ = self.prune();
        }
    }

    pub(crate) fn remove_room(&self, room_id: &str) -> Result<(), String> {
        self.conn
            .execute("DELETE FROM messages WHERE room_id = ?1", params![room_id])
            .map_err(|e| format!("cannot clear a room from the index: {e}"))?;
        Ok(())
    }

    pub(crate) fn has_room(&self, room_id: &str) -> Result<bool, String> {
        let found: Option<i64> = self
            .conn
            .query_row(
                "SELECT 1 FROM messages WHERE room_id = ?1 LIMIT 1",
                params![room_id],
                |r| r.get(0),
            )
            .optional()
            .map_err(|e| e.to_string())?;
        Ok(found.is_some())
    }

    pub(crate) fn generation(&self) -> u64 {
        self.generation.load(std::sync::atomic::Ordering::Relaxed)
    }

    pub(crate) fn protected(&self) -> bool {
        self.protected
    }

    pub(crate) fn rebuilt(&self) -> bool {
        self.rebuilt
    }

    pub(crate) fn rebuild_state(&self) -> RebuildState {
        self.rebuild_state
    }

    pub(crate) fn clear(&self) -> Result<(), String> {
        self.generation
            .store(next_generation(), std::sync::atomic::Ordering::Relaxed);
        self.conn
            .execute_batch("DELETE FROM messages;")
            .map_err(|e| format!("cannot clear the search index: {e}"))?;
        Ok(())
    }

    pub(crate) fn prune(&self) -> Result<i64, String> {
        let total: i64 = self
            .conn
            .query_row("SELECT count(*) FROM messages", [], |r| r.get(0))
            .map_err(|e| e.to_string())?;
        if total <= MAX_ROWS {
            return Ok(0);
        }
        let excess = total - MAX_ROWS;
        let removed = self
            .conn
            .execute(
                "DELETE FROM messages WHERE id IN (
                     SELECT id FROM messages ORDER BY ts ASC LIMIT ?1)",
                params![excess],
            )
            .map_err(|e| format!("cannot prune the search index: {e}"))?;
        Ok(removed as i64)
    }

    pub(crate) fn room_count(&self, room: &str) -> Result<i64, String> {
        self.conn.query_row("SELECT count(*) FROM messages WHERE room_id = ?1", [room], |r| r.get(0))
            .map_err(|e| e.to_string())
    }

    pub(crate) fn stats(&self) -> Result<IndexStats, String> {
        let messages: i64 = self
            .conn
            .query_row("SELECT count(*) FROM messages", [], |r| r.get(0))
            .map_err(|e| e.to_string())?;
        let rooms: i64 = self
            .conn
            .query_row("SELECT count(DISTINCT room_id) FROM messages", [], |r| r.get(0))
            .map_err(|e| e.to_string())?;
        Ok(IndexStats { messages, rooms })
    }

    fn redacted_count(&self) -> i64 {
        self.conn
            .query_row("SELECT count(*) FROM redacted", [], |r| r.get(0))
            .unwrap_or(0)
    }

    #[cfg(test)]
    pub(crate) fn contains(&self, event_id: &str) -> Result<bool, String> {
        let found: Option<i64> = self
            .conn
            .query_row(
                "SELECT id FROM messages WHERE event_id = ?1",
                params![event_id],
                |r| r.get(0),
            )
            .optional()
            .map_err(|e| e.to_string())?;
        Ok(found.is_some())
    }

    pub(crate) fn known(&self, event_ids: &[String]) -> Result<HashSet<String>, String> {
        let mut out = HashSet::new();
        if event_ids.is_empty() {
            return Ok(out);
        }
        for slice in event_ids.chunks(500) {
            let placeholders = std::iter::repeat("?")
                .take(slice.len())
                .collect::<Vec<_>>()
                .join(",");
            let sql = format!(
                "SELECT event_id FROM messages WHERE event_id IN ({placeholders})"
            );
            let mut stmt = self.conn.prepare(&sql).map_err(|e| e.to_string())?;
            let rows = stmt
                .query_map(rusqlite::params_from_iter(slice.iter()), |r| {
                    r.get::<_, String>(0)
                })
                .map_err(|e| e.to_string())?;
            for row in rows {
                out.insert(row.map_err(|e| e.to_string())?);
            }
        }
        Ok(out)
    }

    pub(crate) fn search(
        &self,
        query: &str,
        room_id: &str,
        limit: i64,
        offset: i64,
    ) -> Result<Vec<Hit>, String> {
        if !query_is_long_enough(query) {
            return Ok(Vec::new());
        }
        let expression = match_expression(query);
        let limit = limit.clamp(1, 500);
        let offset = offset.max(0);

        let sql = if room_id.is_empty() {
            "SELECT m.event_id, m.room_id, m.sender, m.sender_name, m.body,
                    m.msgtype, m.ts, ifnull(m.filename, ''),
                    ifnull(m.edit_id, '')
             FROM messages m
             WHERE (m.id IN (SELECT rowid FROM messages_fts WHERE messages_fts MATCH ?1)
                 OR m.id IN (SELECT rowid FROM messages_fn_fts WHERE messages_fn_fts MATCH ?1))
             ORDER BY m.ts DESC
             LIMIT ?2 OFFSET ?3"
        } else {
            "SELECT m.event_id, m.room_id, m.sender, m.sender_name, m.body,
                    m.msgtype, m.ts, ifnull(m.filename, ''),
                    ifnull(m.edit_id, '')
             FROM messages m
             WHERE (m.id IN (SELECT rowid FROM messages_fts WHERE messages_fts MATCH ?1)
                 OR m.id IN (SELECT rowid FROM messages_fn_fts WHERE messages_fn_fts MATCH ?1))
               AND m.room_id = ?4
             ORDER BY m.ts DESC
             LIMIT ?2 OFFSET ?3"
        };

        let mut stmt = self.conn.prepare(sql).map_err(|e| e.to_string())?;
        let map = |row: &rusqlite::Row<'_>| -> rusqlite::Result<Hit> {
            Ok(Hit {
                event_id: row.get(0)?,
                room_id: row.get(1)?,
                sender: row.get(2)?,
                sender_name: row.get(3)?,
                body: row.get(4)?,
                msgtype: row.get(5)?,
                ts: row.get(6)?,
                filename: row.get(7)?,
                edit_id: row.get(8)?,
            })
        };
        let rows = if room_id.is_empty() {
            stmt.query_map(params![expression, limit, offset], map)
        } else {
            stmt.query_map(params![expression, limit, offset, room_id], map)
        }
        .map_err(|e| format!("search failed: {e}"))?;

        let mut hits = Vec::new();
        for row in rows {
            hits.push(row.map_err(|e| e.to_string())?);
        }
        Ok(hits)
    }
}

use matrix_sdk::room::Room;

const DEEP_PAGE_SIZE: u16 = 100;

struct Original {
    room_id: String,
    sender: String,
    /// `None` for rows written before it was recorded, which any valid edit
    /// may then replace once.
    edit_ts: Option<i64>,
    edit_id: Option<String>,
}

#[derive(Clone)]
struct Indexable {
    event_id: String,
    sender: String,
    body: String,
    msgtype: String,
    ts: i64,
    filename: Option<String>,
    edit_id: Option<String>,
}

fn indexable_from(raw: &serde_json::Value) -> Option<Indexable> {
    let event_id = raw.get("event_id")?.as_str()?.to_owned();
    let sender = raw.get("sender")?.as_str()?.to_owned();
    if raw.get("type")?.as_str()? != "m.room.message" || raw.get("state_key").is_some() {
        return None;
    }
    // A redacted event is never indexable. The live handler removes the row
    // when the redaction arrives, but a sweep re-reads the cache and would put
    // it back. The cache marks redactions with `unsigned.redacted_because`,
    // which is the reliable marker (an empty content alone is not).
    if raw
        .get("unsigned")
        .and_then(|unsigned| unsigned.get("redacted_because"))
        .is_some()
    {
        return None;
    }
    let content = raw.get("content")?;

    let is_replacement = crate::replacement::is_replacement(raw);
    let own_id = event_id.clone();
    let (target_id, body_source, ts) = if is_replacement {
        let replacement = crate::replacement::parse(raw)
            .filter(|r| crate::replacement::complete_message(r.new_content))?;
        (replacement.target.to_owned(), replacement.new_content, i64::try_from(replacement.ts).ok()?)
    } else {
        (event_id, content, raw.get("origin_server_ts")?.as_i64()?)
    };

    let msgtype = body_source
        .get("msgtype")
        .and_then(|v| v.as_str())
        .unwrap_or("")
        .to_owned();
    let raw_body = body_source.get("body").and_then(|v| v.as_str())?;
    // The quoted original is not part of this message; indexing it would make
    // a reply findable by words it never said.
    let body = if matches!(msgtype.as_str(), "m.text" | "m.notice" | "m.emote") {
        crate::timeline::strip_reply_fallback(raw_body).to_owned()
    } else {
        raw_body.to_owned()
    };
    if body.trim().is_empty() {
        return None;
    }
    // A replacement's `m.new_content` is the whole message, so an edit to text
    // drops the old file name too.
    let filename = match body_source.get("filename").and_then(|v| v.as_str()) {
        Some(name) if is_attachment_msgtype(&msgtype) => {
            let cleaned = clean_filename(name);
            Some(if cleaned == clean_filename(&body) { String::new() } else { cleaned })
        }
        _ => Some(String::new()),
    };
    let edit_id = if is_replacement { Some(own_id) } else { None };
    Some(Indexable { event_id: target_id, sender, body, msgtype, ts, filename, edit_id })
}

pub(crate) async fn deep_index_room(
    room: &Room,
    index: &std::sync::Arc<std::sync::Mutex<Option<SearchIndex>>>,
    gate: &crate::indexall::ManualGate,
    max_pages: u16,
) -> Result<(u16, bool, usize), DeepError> {
    let outcome = deep_index_room_gated(room, index, gate, max_pages).await?;
    if outcome.busy {
        return Err(DeepError::busy());
    }
    if outcome.interrupted {
        return Err(DeepError::plain("indexing cancelled".to_owned()));
    }
    Ok((outcome.pages, outcome.reached_start && outcome.undecryptable == 0, outcome.written))
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum Gate {
    Go,
    Wait,
    Stop,
}

pub(crate) trait PageGate: Sync {
    fn gate(&self) -> Gate;
    fn receipts(&self) -> Option<&crate::indexall::Control> { None }
    fn session_active(&self) -> bool { true }
    fn page_gap(&self) -> std::time::Duration {
        std::time::Duration::ZERO
    }
    fn on_page(&self, _so_far: &DeepOutcome) {}
}

#[cfg(test)]
pub(crate) struct StopOnly<'a>(pub &'a std::sync::atomic::AtomicBool);

#[cfg(test)]
impl PageGate for StopOnly<'_> {
    fn gate(&self) -> Gate {
        if self.0.load(std::sync::atomic::Ordering::Relaxed) {
            Gate::Stop
        } else {
            Gate::Go
        }
    }
}

#[derive(Debug, Default, Clone, PartialEq, Eq)]
pub(crate) struct DeepOutcome {
    pub pages: u16,
    pub reached_start: bool,
    pub oldest_ms: Option<i64>,
    pub written: usize,
    pub undecryptable: usize,
    pub interrupted: bool,
    /// Another walk of the same room holds its receipt; nothing was fetched.
    pub busy: bool,
    /// Megolm sessions behind `undecryptable`; `None` once more than
    /// `MAX_TRACKED_UTD_SESSIONS` were seen, i.e. any room key may help.
    pub utd_sessions: Option<std::collections::BTreeSet<String>>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) struct DeepError {
    pub message: String,
    pub rate_limited: bool,
    pub retry_after_ms: Option<u64>,
    /// The local index refused a write: not the server, and not cleared.
    pub storage: bool,
    /// Another walk of the same room is running; nothing was attempted.
    pub busy: bool,
}

impl DeepError {
    fn plain(message: String) -> Self {
        Self { message, rate_limited: false, retry_after_ms: None, storage: false, busy: false }
    }

    fn busy() -> Self {
        Self { busy: true, ..Self::plain("room scan already running".to_owned()) }
    }

    fn storage() -> Self {
        Self { storage: true, ..Self::plain("the local search index could not be written".to_owned()) }
    }

    fn from_pagination(error: &matrix_sdk::event_cache::EventCacheError) -> Self {
        use matrix_sdk::event_cache::EventCacheError;
        use matrix_sdk::ruma::api::error::{ErrorKind, LimitExceededErrorData};
        let mut out = Self::plain(format!("pagination failed: {error}"));
        if let EventCacheError::PaginationError(inner) = error {
            if let Some(ErrorKind::LimitExceeded(LimitExceededErrorData {
                retry_after, ..
            })) = inner.client_api_error_kind()
            {
                out.rate_limited = true;
                out.retry_after_ms = retry_after
                    .as_ref()
                    .and_then(crate::presence::retry_after_to_ms);
            }
        }
        out
    }
}

const GATE_POLL_MS: u64 = 250;

async fn stopped<G: PageGate>(gate: &G) {
    loop {
        if gate.gate() == Gate::Stop {
            return;
        }
        tokio::time::sleep(std::time::Duration::from_millis(GATE_POLL_MS)).await;
    }
}

async fn paced<G: PageGate>(gate: &G, gap: std::time::Duration) -> bool {
    let poll = std::time::Duration::from_millis(GATE_POLL_MS);
    let mut left = gap;
    while !left.is_zero() {
        if gate.gate() == Gate::Stop {
            return false;
        }
        let step = left.min(poll);
        tokio::time::sleep(step).await;
        left -= step;
    }
    loop {
        match gate.gate() {
            Gate::Go => return true,
            Gate::Stop => return false,
            Gate::Wait => tokio::time::sleep(poll).await,
        }
    }
}

pub(crate) fn current_generation(
    index: &std::sync::Arc<std::sync::Mutex<Option<SearchIndex>>>,
) -> u64 {
    index
        .lock()
        .ok()
        .and_then(|guard| guard.as_ref().map(SearchIndex::generation))
        .unwrap_or(0)
}

/// Write one collected batch under the index mutex, never across an await.
/// `None` when the index was cleared (or replaced) since `generation` was
/// captured: the batch was collected for an index that no longer exists, and
/// writing it would refill what the user just cleared. The check and the
/// write share the one lock `clear` takes.
fn write_locked(
    index: &std::sync::Arc<std::sync::Mutex<Option<SearchIndex>>>,
    generation: u64,
    room_id: &str,
    batch: &RoomBatch,
) -> Written {
    let Ok(mut guard) = index.lock() else { return Written::Cleared };
    let Some(ix) = guard.as_mut() else { return Written::Cleared };
    if ix.generation() != generation {
        return Written::Cleared;
    }
    match write_batch(ix, room_id, batch) {
        Ok(n) => Written::Rows(n),
        Err(StoreFault) => Written::Failed,
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum Written {
    /// Committed; 0 is a valid page whose messages were all indexed already.
    Rows(usize),
    Cleared,
    /// Rolled back: the batch is not in the index and must be written again.
    Failed,
}

impl Written {
    fn rows(self) -> Option<usize> {
        match self {
            Written::Rows(n) => Some(n),
            Written::Cleared | Written::Failed => None,
        }
    }
}

const MAX_TRACKED_UNDECRYPTABLE: usize = 10_000;

/// Events paged or synced into a room nobody has open stay in its in-memory
/// chunk for the whole session; matrix-sdk shrinks it back only when its LAST
/// subscriber drops. Returns how many events the chunk held.
async fn shrink_guard(
    room_cache: &matrix_sdk::event_cache::RoomEventCache,
) -> (usize, Option<matrix_sdk::event_cache::Subscriber<matrix_sdk::event_cache::RoomEventCacheUpdate>>) {
    match room_cache.subscribe().await {
        Ok((events, subscriber)) => (events.len(), Some(subscriber)),
        Err(_) => (0, None),
    }
}

pub(crate) async fn deep_index_room_gated<G: PageGate>(
    room: &Room,
    index: &std::sync::Arc<std::sync::Mutex<Option<SearchIndex>>>,
    gate: &G,
    max_pages: u16,
) -> Result<DeepOutcome, DeepError> {
    use crate::indexall::ScanState;
    let generation = current_generation(index);
    let room_id = room.room_id().as_str();
    let mut outcome = DeepOutcome { utd_sessions: Some(Default::default()), ..Default::default() };
    if gate.gate() == Gate::Stop {
        outcome.interrupted = true;
        return Ok(outcome);
    }
    let receipt = if let Some(control) = gate.receipts() {
        let Some(serial) = control.start_scan(room_id) else {
            outcome.interrupted = true;
            outcome.busy = true;
            return Ok(outcome);
        };
        Some((control, serial))
    } else {
        None
    };
    let _release = receipt.map(|(control, serial)| ScanRelease { control, room: room_id, serial });
    let result = walk_pages(room, index, generation, gate, max_pages, &mut outcome, receipt).await;
    if let Some((control, serial)) = receipt {
        let state = match &result {
            Err(error) if error.storage => ScanState::StorageFailed,
            Err(_) => ScanState::FetchFailed,
            Ok(()) if outcome.interrupted => ScanState::Interrupted,
            Ok(()) if outcome.undecryptable > 0 => ScanState::WaitingForKeys,
            Ok(()) if outcome.reached_start => ScanState::Covered,
            Ok(()) => ScanState::Capped,
        };
        if !gate.session_active() {
            control.abandon_scan(room_id, serial);
            outcome.interrupted = true;
            return Ok(outcome);
        }
        match control.finish_scan(room_id, serial, &outcome, state) {
            crate::indexall::Finish::Committed => {}
            crate::indexall::Finish::Stale => {
                outcome.interrupted = true;
                return Ok(outcome);
            }
            crate::indexall::Finish::PersistFailed => return Err(DeepError::storage()),
        }
    }
    result.map(|()| outcome)
}

/// Frees the room's scan slot if the walk is dropped mid-await; a no-op after `finish_scan`.
struct ScanRelease<'a> {
    control: &'a crate::indexall::Control,
    room: &'a str,
    serial: u64,
}

impl Drop for ScanRelease<'_> {
    fn drop(&mut self) {
        self.control.abandon_scan(self.room, self.serial);
    }
}

async fn walk_pages<G: PageGate>(
    room: &Room,
    index: &std::sync::Arc<std::sync::Mutex<Option<SearchIndex>>>,
    generation: u64,
    gate: &G,
    max_pages: u16,
    outcome: &mut DeepOutcome,
    receipt: Option<(&crate::indexall::Control, u64)>,
) -> Result<(), DeepError> {
    let (room_cache, _drop_handles) = crate::sdk_room_cache(&room)
        .await
        .map_err(|e| DeepError::plain(format!("no event cache for the room: {e}")))?;
    let (_, _shrink_on_drop) = shrink_guard(&room_cache).await;
    let room_id = room.room_id().as_str();

    let mut undecryptable = HashSet::new();
    let batch = collect_from(room, &room_cache).await.map_err(DeepError::plain)?;
    let mut commit = |batch: &RoomBatch, outcome: &mut DeepOutcome| -> Result<(), DeepError> {
        match write_locked(index, generation, room_id, batch) {
            Written::Rows(n) => outcome.written += n,
            Written::Cleared => {
                outcome.interrupted = true;
                return Ok(());
            }
            Written::Failed => return Err(DeepError::storage()),
        }
        if let Some(ts) = batch.ordinary.iter().map(|event| event.ts).min() {
            outcome.oldest_ms = Some(outcome.oldest_ms.map_or(ts, |old| old.min(ts)));
        }
        note_undecryptable(&mut undecryptable, &mut outcome.utd_sessions, batch);
        outcome.undecryptable = undecryptable.len();
        Ok(())
    };
    commit(&batch, outcome)?;
    if outcome.interrupted {
        return Ok(());
    }
    let pagination = room_cache.pagination();
    for page in 0..max_pages {
        let gap = if page == 0 { std::time::Duration::ZERO } else { gate.page_gap() };
        if !paced(gate, gap).await {
            outcome.interrupted = true;
            break;
        }
        let fetched = tokio::select! {
            result = pagination.run_backwards_once(DEEP_PAGE_SIZE) => Some(result),
            _ = stopped(gate) => None,
        };
        let Some(result) = fetched else {
            outcome.interrupted = true;
            break;
        };
        let page_outcome = result.map_err(|e| DeepError::from_pagination(&e))?;
        let batch = collect_from(room, &room_cache).await.map_err(DeepError::plain)?;
        commit(&batch, outcome)?;
        if outcome.interrupted {
            break;
        }
        outcome.pages += 1;
        if let Some((control, serial)) = receipt {
            control.scan_page(room_id, serial, outcome);
        }
        gate.on_page(outcome);
        if page_outcome.reached_start {
            outcome.reached_start = true;
            break;
        }
    }
    Ok(())
}

pub(crate) const MAX_TRACKED_UTD_SESSIONS: usize = 16;

fn note_undecryptable(
    seen: &mut HashSet<String>,
    sessions: &mut Option<std::collections::BTreeSet<String>>,
    batch: &RoomBatch,
) {
    for (id, session) in &batch.undecryptable {
        if let Some(set) = sessions.as_mut() {
            set.insert(session.clone());
            if session.is_empty() || set.len() > MAX_TRACKED_UTD_SESSIONS {
                *sessions = None;
            }
        }
        if seen.len() < MAX_TRACKED_UNDECRYPTABLE {
            seen.insert(id.clone());
        }
    }
}

fn is_undecryptable(raw: &serde_json::Value) -> bool {
    raw.get("type").and_then(|t| t.as_str()) == Some("m.room.encrypted")
}

pub(crate) const SWEEP_ROOM_BATCH: usize = 40;

pub(crate) const DEEP_MAX_PAGES: u16 = 50;

static SWEEP_CURSORS: std::sync::Mutex<Option<std::collections::HashMap<String, usize>>> =
    std::sync::Mutex::new(None);

fn sweep_cursor(account: &str) -> usize {
    SWEEP_CURSORS
        .lock()
        .ok()
        .and_then(|g| g.as_ref().and_then(|m| m.get(account).copied()))
        .unwrap_or(0)
}

fn set_sweep_cursor(account: &str, value: usize) {
    if let Ok(mut g) = SWEEP_CURSORS.lock() {
        g.get_or_insert_with(Default::default).insert(account.to_owned(), value);
    }
}

pub(crate) fn sweep_window<T: Clone>(all: Vec<T>, start: usize, batch: usize) -> Vec<T> {
    if all.len() <= batch {
        return all;
    }
    let from = start % all.len();
    all.iter().cycle().skip(from).take(batch).cloned().collect()
}

/// Pages a sweep may fetch to close the gaps of rooms with new messages.
pub(crate) const SWEEP_CATCH_UP_PAGES: u16 = 20;
const SWEEP_CATCH_UP_PAGES_PER_ROOM: u16 = 3;
const SWEEP_CATCH_UP_PAGE_SIZE: u16 = 50;

static SWEEP_LAST_MS: std::sync::Mutex<Option<std::collections::HashMap<String, u64>>> =
    std::sync::Mutex::new(None);

/// Rooms active since the previous sweep (every room, on the first sweep),
/// newest first, then the
/// round-robin window over the rest; `batch` rooms in all. The second value is
/// how far the round-robin cursor moved.
pub(crate) fn sweep_order<T: Clone>(
    all: Vec<(T, u64)>,
    since_ms: u64,
    start: usize,
    batch: usize,
) -> (Vec<T>, usize) {
    // The first sweep has nothing to compare with: newest rooms first.
    let (mut recent, rest): (Vec<_>, Vec<_>) =
        all.into_iter().partition(|(_, stamp)| since_ms == 0 || *stamp >= since_ms);
    recent.sort_by(|a, b| b.1.cmp(&a.1));
    recent.truncate(batch);
    let left = batch - recent.len();
    let window: Vec<T> = if left == 0 {
        Vec::new()
    } else {
        sweep_window(rest.into_iter().map(|(room, _)| room).collect(), start, left)
    };
    let moved = window.len();
    (recent.into_iter().map(|(room, _)| room).chain(window).collect(), moved)
}

pub(crate) async fn sweep(
    client: &matrix_sdk::Client,
    index: &std::sync::Arc<std::sync::Mutex<Option<SearchIndex>>>,
    stop: &std::sync::atomic::AtomicBool,
) -> (usize, usize, usize) {
    let mut rooms_done = 0usize;
    let mut written = 0usize;
    let mut held = 0usize;
    let generation = current_generation(index);
    let mut joined = client.joined_rooms();
    joined.sort_by(|a, b| a.room_id().cmp(b.room_id()));
    let account = client.user_id().map(|u| u.to_string()).unwrap_or_default();
    let start = sweep_cursor(&account);
    let now = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| u64::try_from(d.as_millis()).unwrap_or(u64::MAX))
        .unwrap_or(0);
    let since = SWEEP_LAST_MS
        .lock()
        .ok()
        .and_then(|mut g| g.get_or_insert_with(Default::default).insert(account.clone(), now))
        .unwrap_or(0);
    let stamped = joined
        .into_iter()
        .map(|room| {
            let stamp = room.latest_event_timestamp().map(|ts| u64::from(ts.get())).unwrap_or(0);
            (room, stamp)
        })
        .collect();
    let (order, moved) = sweep_order(stamped, since, start, SWEEP_ROOM_BATCH);
    let mut budget = SWEEP_CATCH_UP_PAGES;
    for room in order {
        if stop.load(std::sync::atomic::Ordering::Relaxed) {
            break;
        }
        rooms_done += 1;
        match sweep_room(&room, index, generation, stop, &mut budget, &mut held).await {
            Some(n) => written += n,
            None => break,
        }
    }
    set_sweep_cursor(&account, start.wrapping_add(moved));
    (rooms_done, written, held)
}

/// Index what the event cache holds for one room. When an already-indexed
/// room shows new messages, page backwards too: the room list syncs one event
/// per room (`timeline_limit` 1), so anything else that arrived in the same
/// sync, or while the client was away, sits behind a gap that only pagination
/// fills. `None` when the index was cleared under the sweep.
async fn sweep_room(
    room: &Room,
    index: &std::sync::Arc<std::sync::Mutex<Option<SearchIndex>>>,
    generation: u64,
    stop: &std::sync::atomic::AtomicBool,
    budget: &mut u16,
    held: &mut usize,
) -> Option<usize> {
    let room_id = room.room_id().as_str();
    let Ok((room_cache, _drop_handles)) = crate::sdk_room_cache(&room).await else {
        return Some(0);
    };
    let (in_memory, _shrink_on_drop) = shrink_guard(&room_cache).await;
    *held += in_memory;
    let Ok(batch) = collect_from(room, &room_cache).await else {
        return Some(0);
    };
    let mut seen: HashSet<String> = batch.ordinary.iter().map(|c| c.event_id.clone()).collect();
    let (indexed_before, fresh) = {
        let guard = index.lock().ok()?;
        let ix = guard.as_ref()?;
        let ids: Vec<String> = seen.iter().cloned().collect();
        let known = ix.known(&ids).unwrap_or_default();
        (ix.has_room(room_id).unwrap_or(false), ids.len() > known.len())
    };
    let mut written = write_locked(index, generation, room_id, &batch).rows()?;
    if !indexed_before || !fresh {
        return Some(written);
    }
    let pagination = room_cache.pagination();
    for _ in 0..SWEEP_CATCH_UP_PAGES_PER_ROOM {
        if *budget == 0 || stop.load(std::sync::atomic::Ordering::Relaxed) {
            break;
        }
        *budget -= 1;
        let Ok(page) = pagination.run_backwards_once(SWEEP_CATCH_UP_PAGE_SIZE).await else {
            break;
        };
        let Ok(batch) = collect_from(room, &room_cache).await else {
            break;
        };
        let new_ids: Vec<String> = batch
            .ordinary
            .iter()
            .map(|c| c.event_id.clone())
            .filter(|id| !seen.contains(id))
            .collect();
        let all_known = {
            let guard = index.lock().ok()?;
            let ix = guard.as_ref()?;
            !new_ids.is_empty() && ix.known(&new_ids).unwrap_or_default().len() == new_ids.len()
        };
        seen.extend(new_ids);
        written += write_locked(index, generation, room_id, &batch).rows()?;
        // A page made only of messages indexed earlier means the gap is closed.
        if all_known || page.reached_start {
            break;
        }
    }
    Some(written)
}

pub(crate) struct RoomBatch {
    ordinary: Vec<Indexable>,
    edits: Vec<Indexable>,
    names: std::collections::HashMap<String, String>,
    /// (event id, megolm session id)
    undecryptable: Vec<(String, String)>,
    /// Redacted here: targets of redaction events, and events already redacted.
    redactions: Vec<String>,
}

#[cfg(test)]
#[path = "sweep_gap_tests.rs"]
mod sweep_gap_tests;

#[cfg(test)]
mod search_resource_gate;

pub(crate) async fn collect_from(
    room: &Room,
    room_cache: &matrix_sdk::event_cache::RoomEventCache,
) -> Result<RoomBatch, String> {
    let events = room_cache
        .events()
        .await
        .map_err(|e| format!("cannot read the event cache: {e}"))?;
    Ok(batch_from(room, events.iter().filter_map(with_encryption)).await)
}

fn with_encryption(event: &matrix_sdk::deserialized_responses::TimelineEvent) -> Option<(serde_json::Value, bool)> {
    let value = event.raw().deserialize_as::<serde_json::Value>().ok()?;
    Some((value, event.encryption_info().is_some()))
}

/// Each raw event comes with whether it was encrypted.
async fn batch_from(room: &Room, raws: impl Iterator<Item = (serde_json::Value, bool)>) -> RoomBatch {
    // shortcut: a room-level gate, since the index does not record whether an
    // original was encrypted; a plaintext edit of pre-encryption history is lost.
    // Unknown counts as encrypted, so a plaintext edit waits for a later sweep.
    let room_encrypted = !matches!(
        room.encryption_state(),
        matrix_sdk::EncryptionState::NotEncrypted
    );
    let mut ordinary = Vec::new();
    let mut edits = Vec::new();
    let mut names: std::collections::HashMap<String, String> =
        std::collections::HashMap::new();
    let mut undecryptable = Vec::new();
    let mut redactions = Vec::new();
    for (raw, encrypted) in raws {
        if raw.get("unsigned").and_then(|u| u.get("redacted_because")).is_some() {
            if let Some(id) = raw.get("event_id").and_then(|v| v.as_str()) {
                redactions.push(id.to_owned());
            }
            continue;
        }
        if raw.get("type").and_then(|t| t.as_str()) == Some("m.room.redaction") {
            // `redacts` moved from the event into its content in room v11.
            let target = raw
                .get("redacts")
                .or_else(|| raw.get("content").and_then(|c| c.get("redacts")))
                .and_then(|v| v.as_str());
            if let Some(target) = target {
                redactions.push(target.to_owned());
            }
            continue;
        }
        if is_undecryptable(&raw) {
            if let Some(id) = raw.get("event_id").and_then(|v| v.as_str()) {
                let session = raw
                    .get("content")
                    .and_then(|c| c.get("session_id"))
                    .and_then(|v| v.as_str())
                    .unwrap_or_default();
                undecryptable.push((id.to_owned(), session.to_owned()));
            }
            continue;
        }
        let is_replacement = crate::replacement::is_replacement(&raw);
        if is_replacement && !crate::replacement::encryption_permits(encrypted, room_encrypted) {
            continue;
        }
        if let Some(item) = indexable_from(&raw) {
            if !names.contains_key(&item.sender) {
                let resolved = match matrix_sdk::ruma::UserId::parse(&item.sender) {
                    Ok(user) => room
                        .get_member_no_sync(&user)
                        .await
                        .ok()
                        .flatten()
                        .and_then(|m| m.display_name().map(|d| d.to_owned()))
                        .unwrap_or_default(),
                    Err(_) => String::new(),
                };
                names.insert(item.sender.clone(), resolved);
            }
            if is_replacement {
                edits.push(item);
            } else {
                ordinary.push(item);
            }
        }
    }
    RoomBatch { ordinary, edits, names, undecryptable, redactions }
}

const GAP_PAGES: u16 = 3;
const GAP_PAGE_SIZE: u16 = 50;
const GAP_QUEUE_MAX: usize = 200;
const GAP_PACE_MS: u64 = 500;
const GAP_HOLD_POLL_MS: u64 = 500;
const GAP_SETTLE_MS: u64 = 2000;

// A room is paged only once its limited syncs stop: each page writes to the
// event-cache store the SDK's sync listener needs, and a listener that falls
// 32 updates behind clears every room's cache.
pub(crate) fn gap_settle() -> std::time::Duration {
    static SETTLE: std::sync::OnceLock<u64> = std::sync::OnceLock::new();
    std::time::Duration::from_millis(*SETTLE.get_or_init(|| {
        std::env::var("LIGHTNING_GAP_FILL_SETTLE_MS")
            .ok()
            .and_then(|v| v.trim().parse().ok())
            .unwrap_or(GAP_SETTLE_MS)
    }))
}

/// What the gap filler must wait for: the start-up delay, and the same call
/// and scroll holds as index-all.
pub(crate) struct GapGate {
    pub start_delay: std::time::Duration,
    pub held: std::sync::Arc<dyn Fn() -> bool + Send + Sync>,
    pub stop: std::sync::Arc<std::sync::atomic::AtomicBool>,
}

#[derive(Default)]
struct GapQueue {
    order: std::collections::VecDeque<String>,
    /// Newest `prev_batch` per room, the index generation it was seen in, and when.
    tokens: std::collections::HashMap<String, (String, u64, std::time::Instant)>,
}

enum GapNext {
    Ready(String, String, u64),
    Wait(std::time::Duration),
    Empty,
}

impl GapQueue {
    fn push(&mut self, room_id: String, token: String, generation: u64) {
        if !self.tokens.contains_key(&room_id) {
            if self.order.len() >= GAP_QUEUE_MAX {
                return;
            }
            self.order.push_back(room_id.clone());
        }
        self.tokens.insert(room_id, (token, generation, std::time::Instant::now()));
    }

    fn pop(&mut self, settle: std::time::Duration) -> GapNext {
        let mut wait: Option<std::time::Duration> = None;
        for at in 0..self.order.len() {
            let Some((_, _, seen)) = self.tokens.get(&self.order[at]) else { continue };
            let age = seen.elapsed();
            if age >= settle {
                let Some(room_id) = self.order.remove(at) else { break };
                let Some((token, generation, _)) = self.tokens.remove(&room_id) else { break };
                return GapNext::Ready(room_id, token, generation);
            }
            let left = settle - age;
            wait = Some(wait.map_or(left, |w| w.min(left)));
        }
        wait.map_or(GapNext::Empty, GapNext::Wait)
    }
}

/// Fill the gap a limited sync leaves in an already-indexed room: the room
/// list syncs one event per room, so the rest of a burst, or what arrived while
/// the client was away, is never delivered at all. Pages backwards from the
/// sync's `prev_batch` through `/messages` (which stores the events in the
/// event-cache store but leaves the room's linked chunk, and so any open
/// timeline, alone) until a page holds a message indexed before.
pub(crate) fn spawn_gap_filler(
    client: &matrix_sdk::Client,
    index: &std::sync::Arc<std::sync::Mutex<Option<SearchIndex>>>,
    gate: GapGate,
    events: &std::sync::Arc<std::sync::Mutex<std::collections::VecDeque<String>>>,
) -> tokio::task::JoinHandle<()> {
    let events = std::sync::Arc::clone(events);
    let client = client.clone();
    let index = std::sync::Arc::clone(index);
    let mut updates = client.subscribe_to_all_room_updates();
    let queue: std::sync::Arc<std::sync::Mutex<GapQueue>> = Default::default();
    let wake = std::sync::Arc::new(tokio::sync::Notify::new());
    let worker_queue = std::sync::Arc::clone(&queue);
    let worker_wake = std::sync::Arc::clone(&wake);
    let worker_index = std::sync::Arc::clone(&index);
    let worker_client = client.clone();
    let worker = tokio::spawn(async move {
        let stopped = || gate.stop.load(std::sync::atomic::Ordering::Relaxed);
        tokio::time::sleep(gate.start_delay).await;
        loop {
            if stopped() {
                return;
            }
            if (gate.held)() {
                tokio::time::sleep(std::time::Duration::from_millis(GAP_HOLD_POLL_MS)).await;
                continue;
            }
            let next = worker_queue
                .lock()
                .map(|mut q| q.pop(gap_settle()))
                .unwrap_or(GapNext::Empty);
            let (room_id, token, generation) = match next {
                GapNext::Ready(room_id, token, generation) => (room_id, token, generation),
                GapNext::Wait(left) => {
                    tokio::time::sleep(left).await;
                    continue;
                }
                GapNext::Empty => {
                    worker_wake.notified().await;
                    continue;
                }
            };
            let (outcome, written) =
                fill_gap(&worker_client, &worker_index, &room_id, &token, generation, &gate.stop)
                    .await;
            if written > 0 || outcome == "request_failed" || outcome == "store_failed" {
                let stats = worker_index
                    .lock()
                    .ok()
                    .and_then(|g| g.as_ref().and_then(|ix| ix.stats().ok()))
                    .unwrap_or_default();
                // Counts only; C++ logs it and refreshes a live local search.
                crate::enqueue(&events, serde_json::json!({
                    "type": "search_index_swept", "op_id": 0, "source": "gap",
                    "outcome": outcome, "rooms": 1, "written": written,
                    "messages": stats.messages, "indexed_rooms": stats.rooms,
                }));
            }
            tokio::time::sleep(std::time::Duration::from_millis(GAP_PACE_MS)).await;
        }
    });
    tokio::spawn(async move {
        let _worker = AbortOnDrop(worker.abort_handle());
        loop {
            let rooms = match updates.recv().await {
                Ok(rooms) => rooms,
                Err(tokio::sync::broadcast::error::RecvError::Lagged(_)) => continue,
                Err(tokio::sync::broadcast::error::RecvError::Closed) => return,
            };
            let generation = current_generation(&index);
            let mut queued = false;
            if let Ok(mut q) = queue.lock() {
                for (room_id, update) in rooms.joined {
                    if let (true, Some(token)) = (update.timeline.limited, update.timeline.prev_batch) {
                        q.push(room_id.to_string(), token, generation);
                        queued = true;
                    }
                }
            }
            if queued {
                wake.notify_one();
            }
        }
    })
}

struct AbortOnDrop(tokio::task::AbortHandle);

impl Drop for AbortOnDrop {
    fn drop(&mut self) {
        self.0.abort();
    }
}

async fn fill_gap(
    client: &matrix_sdk::Client,
    index: &std::sync::Arc<std::sync::Mutex<Option<SearchIndex>>>,
    room_id: &str,
    token: &str,
    generation: u64,
    stop: &std::sync::atomic::AtomicBool,
) -> (&'static str, usize) {
    let Ok(parsed) = matrix_sdk::ruma::RoomId::parse(room_id) else { return ("gone", 0) };
    let Some(room) = client.get_room(&parsed) else { return ("gone", 0) };
    if !matches!(room.state(), matrix_sdk::RoomState::Joined) {
        return ("gone", 0);
    }
    let indexed = index
        .lock()
        .ok()
        .and_then(|g| g.as_ref().map(|ix| ix.has_room(room_id).unwrap_or(false)))
        .unwrap_or(false);
    if !indexed {
        return ("not_indexed", 0);
    }
    let mut written = 0;
    let mut outcome = "pages_exhausted";
    let mut from = Some(token.to_owned());
    // A backward page can hold an edit whose original is on a later page.
    let mut carried: Vec<Indexable> = Vec::new();
    let mut carried_names: std::collections::HashMap<String, String> = Default::default();
    for _ in 0..GAP_PAGES {
        if stop.load(std::sync::atomic::Ordering::Relaxed) {
            break;
        }
        let mut options = matrix_sdk::room::MessagesOptions::backward().from(from.as_deref());
        options.limit = GAP_PAGE_SIZE.into();
        let Ok(page) = room.messages(options).await else {
            outcome = "request_failed";
            break;
        };
        let raws: Vec<(serde_json::Value, bool)> =
            page.chunk.iter().filter_map(with_encryption).collect();
        let mut batch = batch_from(&room, raws.into_iter()).await;
        batch.edits.extend(carried.iter().cloned());
        carried = batch.edits.clone();
        for (sender, name) in &carried_names {
            batch.names.entry(sender.clone()).or_insert_with(|| name.clone());
        }
        carried_names = batch.names.clone();
        let ids: Vec<String> = batch.ordinary.iter().map(|c| c.event_id.clone()).collect();
        let reached_indexed = {
            let Ok(guard) = index.lock() else { break };
            let Some(ix) = guard.as_ref() else { break };
            !ix.known(&ids).unwrap_or_default().is_empty()
        };
        written += match write_locked(index, generation, room_id, &batch) {
            Written::Rows(n) => n,
            Written::Cleared => {
                outcome = "cleared";
                break;
            }
            Written::Failed => {
                outcome = "store_failed";
                break;
            }
        };
        if reached_indexed || page.end.is_none() {
            outcome = "closed";
            break;
        }
        from = page.end;
    }
    (outcome, written)
}

/// Index each message as sync delivers it, decrypted ones included. The
/// sweep alone saw only what the event cache still held when its turn came.
pub(crate) fn register_live_index_handler(
    client: &matrix_sdk::Client,
    index: &std::sync::Arc<std::sync::Mutex<Option<SearchIndex>>>,
) -> matrix_sdk::event_handler::EventHandlerDropGuard {
    let index = std::sync::Arc::clone(index);
    let handle = client.add_event_handler(
        move |_ev: matrix_sdk::ruma::events::room::message::OriginalSyncRoomMessageEvent,
              room: Room,
              raw: matrix_sdk::event_handler::RawEvent,
              encryption: Option<matrix_sdk::deserialized_responses::EncryptionInfo>| {
            let index = std::sync::Arc::clone(&index);
            async move {
                if !matches!(room.state(), matrix_sdk::RoomState::Joined) {
                    return;
                }
                let Ok(mut value) = serde_json::from_str::<serde_json::Value>(raw.get()) else {
                    return;
                };
                if value.get("room_id").is_none() {
                    value["room_id"] = serde_json::json!(room.room_id().as_str());
                }
                // Awaited, not spawned: the SDK runs handlers event by event, so a
                // redaction or edit later in the same sync lands after this row.
                let generation = current_generation(&index);
                let batch = batch_from(&room, std::iter::once((value, encryption.is_some()))).await;
                let room_id = room.room_id().to_string();
                let _ = tokio::task::spawn_blocking(move || {
                    write_locked(&index, generation, &room_id, &batch)
                })
                .await;
            }
        },
    );
    client.event_handler_drop_guard(handle)
}

/// A local SQLite refusal; the whole batch was rolled back.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) struct StoreFault;

pub(crate) fn write_batch(
    index: &SearchIndex,
    room_id: &str,
    batch: &RoomBatch,
) -> Result<usize, StoreFault> {
    let tx = index.conn.unchecked_transaction().map_err(|_| StoreFault)?;
    let written = write_batch_rows(index, room_id, batch).map_err(|_| StoreFault)?;
    tx.commit().map_err(|_| StoreFault)?;
    Ok(written)
}

fn edit_key(edit: &Indexable) -> (u64, &str) {
    (edit.ts.max(0) as u64, edit.edit_id.as_deref().unwrap_or(""))
}

fn write_batch_rows(index: &SearchIndex, room_id: &str, batch: &RoomBatch) -> Result<usize, String> {
    for id in &batch.redactions {
        index.remove_event(id)?;
    }
    let ids: Vec<String> = batch.ordinary.iter().map(|c| c.event_id.clone()).collect();
    let mut edit_ids: Vec<String> = batch.edits.iter().map(|e| e.event_id.clone()).collect();
    edit_ids.extend(batch.edits.iter().filter_map(|e| e.edit_id.clone()));
    let redacted = index.redacted_among(&[ids.clone(), edit_ids].concat())?;
    let known = index.known(&ids)?;
    let stale = index.stale_filename_ids(&ids)?;
    let mut written = 0usize;
    for item in &batch.ordinary {
        if redacted.contains(&item.event_id) {
            continue;
        }
        if known.contains(&item.event_id) {
            if stale.contains(&item.event_id) {
                if let Some(name) = &item.filename {
                    if index.fill_filename(&item.event_id, name)? {
                        written += 1;
                    }
                }
            }
            continue;
        }
        let display = batch.names.get(&item.sender).cloned().unwrap_or_default();
        if index.upsert_named(
            &item.event_id,
            room_id,
            &item.sender,
            &display,
            &item.body,
            &item.msgtype,
            item.ts,
            item.filename.as_deref(),
        )? {
            written += 1;
        }
    }
    // Invalid edits are discarded BEFORE the winner is chosen, so a stranger's
    // later edit cannot displace the owner's. The original is read from the
    // index, where the pass above has just put it if it was new; an edit of an
    // event not there is skipped, never inserted under the editor's name.
    // Rows written before `edit_ts` existed have no recorded winner, so the
    // first valid edit after the upgrade replaces them once and records it.
    let mut order: Vec<&str> = Vec::new();
    let mut final_edits: std::collections::HashMap<&str, &Indexable> =
        std::collections::HashMap::new();
    let mut originals: std::collections::HashMap<&str, Option<Original>> =
        std::collections::HashMap::new();
    for edit in &batch.edits {
        let target = edit.event_id.as_str();
        if redacted.contains(target)
            || edit.edit_id.as_ref().is_some_and(|id| redacted.contains(id))
        {
            continue;
        }
        let original = match originals.entry(target) {
            std::collections::hash_map::Entry::Occupied(held) => held.into_mut(),
            std::collections::hash_map::Entry::Vacant(slot) => slot.insert(index.original_of(target)?),
        };
        let Some(original) = original else { continue };
        // Both are m.room.message: indexable_from admits no other type.
        if original.room_id != room_id
            || !crate::replacement::may_replace(
                &edit.sender,
                "m.room.message",
                &original.sender,
                "m.room.message",
            )
        {
            continue;
        }
        let applied = original
            .edit_ts
            .map(|ts| (ts.max(0) as u64, original.edit_id.as_deref().unwrap_or("")));
        if applied.is_some_and(|applied| !crate::replacement::supersedes(edit_key(edit), applied)) {
            continue;
        }
        if final_edits
            .get(target)
            .is_none_or(|best| crate::replacement::supersedes(edit_key(edit), edit_key(best)))
            && final_edits.insert(target, edit).is_none()
        {
            order.push(target);
        }
    }
    for target in order {
        let edit = final_edits[target];
        // A legacy row re-meeting the edit it already shows only learns its time.
        let already_shown = originals[target].as_ref().is_some_and(|o| {
            o.edit_ts.is_none() && o.edit_id.is_some() && o.edit_id == edit.edit_id
        });
        if !already_shown {
            let display = batch.names.get(&edit.sender).cloned().unwrap_or_default();
            let changed = index.upsert_named(
                target,
                room_id,
                &edit.sender,
                &display,
                &edit.body,
                &edit.msgtype,
                edit.ts,
                edit.filename.as_deref(),
            )?;
            written += usize::from(changed);
        }
        index.set_edit(target, edit.edit_id.as_deref(), edit.ts)?;
    }
    index.maybe_prune(written);
    Ok(written)
}

pub(crate) fn register_redaction_handler(
    client: &matrix_sdk::Client,
    index: &std::sync::Arc<std::sync::Mutex<Option<SearchIndex>>>,
    open: &std::sync::Arc<std::sync::Mutex<crate::SearchOpenState>>,
    stop: &std::sync::Arc<std::sync::atomic::AtomicBool>,
) -> matrix_sdk::event_handler::EventHandlerDropGuard {
    let index = std::sync::Arc::clone(index);
    let open = std::sync::Arc::clone(open);
    let stop = std::sync::Arc::clone(stop);
    let handle = client.add_event_handler(
        move |ev: matrix_sdk::ruma::events::room::redaction::SyncRoomRedactionEvent, room: Room| {
            let index = std::sync::Arc::clone(&index);
            let open = std::sync::Arc::clone(&open);
            let stop = std::sync::Arc::clone(&stop);
            async move {
                // `redacts` moved from the event to its content between room versions;
                // both are read.
                let Some(redacts) = ev
                    .as_original()
                    .and_then(|original| original.redacts.as_ref())
                    .or_else(|| {
                        ev.as_original()
                            .and_then(|original| original.content.redacts.as_ref())
                    })
                else {
                    return;
                };
                let target = redacts.to_string();
                let Ok((generation, edited)) = crate::forget_search_index_parts(
                    &open, &index, &stop, crate::SearchForget::Event(target)) else {
                    return;
                };
                for original in edited {
                    reindex_from_cache(&room, &index, generation, &original).await;
                }
            }
        },
    );
    client.event_handler_drop_guard(handle)
}

/// Re-derives one message from the original and the edits the event cache
/// holds; the redacted edit is skipped through the redaction list. If the
/// original is not in the cache the row stays out until a sweep finds it.
async fn reindex_from_cache(
    room: &Room,
    index: &std::sync::Arc<std::sync::Mutex<Option<SearchIndex>>>,
    generation: u64,
    original: &str,
) {
    let Ok(event_id) = matrix_sdk::ruma::EventId::parse(original) else { return };
    let Ok((room_cache, _drop_handles)) = crate::sdk_room_cache(&room).await else { return };
    let Ok(Some((event, edits))) = room_cache
        .find_event_with_relations(
            &event_id,
            Some(vec![matrix_sdk::ruma::events::relation::RelationType::Replacement]),
        )
        .await
    else {
        return;
    };
    let raws = std::iter::once(&event).chain(edits.iter()).filter_map(with_encryption);
    let batch = batch_from(room, raws).await;
    let room_id = room.room_id().to_string();
    let index = std::sync::Arc::clone(index);
    let _ = tokio::task::spawn_blocking(move || write_locked(&index, generation, &room_id, &batch))
        .await;
}

#[cfg(test)]
mod tests {
    use super::*;

    fn write_batch_ok(ix: &SearchIndex, room_id: &str, batch: &RoomBatch) -> usize {
        write_batch(ix, room_id, batch).expect("index write")
    }

    fn index() -> SearchIndex {
        SearchIndex::open_in_memory().unwrap()
    }

    fn add(ix: &SearchIndex, id: &str, room: &str, body: &str, ts: i64) {
        ix.upsert(id, room, "@a:x", "Ann", body, "m.text", ts).unwrap();
    }

    #[test]
    fn fts5_is_compiled_in() {
        let ix = index();
        add(&ix, "$1", "!r:x", "the quick brown fox", 1000);
        assert_eq!(ix.search("quick", "", 10, 0).unwrap().len(), 1);
    }

    #[test]
    fn local_search_dispatch_does_not_run_the_query_on_the_caller() {
        use std::ffi::{CStr, CString};
        use std::time::{Duration, Instant};

        fn take(ptr: *mut std::ffi::c_char) -> String {
            if ptr.is_null() {
                return String::new();
            }
            let text = unsafe { CStr::from_ptr(ptr) }.to_string_lossy().into_owned();
            unsafe { crate::mx_rust_free_cstring(ptr) };
            text
        }

        let dir = std::env::temp_dir().join(format!(
            "lightning-local-search-dispatch-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let store = CString::new(dir.to_string_lossy().as_ref()).unwrap();
        let handle = unsafe { crate::mx_rust_create(store.as_ptr()) };
        assert!(!handle.is_null(), "bridge handle");
        let bridge = unsafe { &*(handle as *const crate::RustClient) };

        crate::ensure_search_index(bridge).unwrap();
        {
            // Bodies big enough that fetching and serialising the answer
            // takes milliseconds, not microseconds (measured: 60k short
            // rows search in well under a millisecond).
            let filler = "x".repeat(200_000);
            let rows: Vec<Indexable> = (0..300).map(|n| Indexable {
                event_id: format!("$e{n}"),
                sender: "@a:x".into(),
                body: format!("commonword message number {n} {filler}"),
                msgtype: "m.text".into(),
                ts: 1_700_000_000_000 + n as i64,
                filename: None,
                edit_id: None,
            }).collect();
            let mut guard = bridge.search_index.lock().unwrap();
            let ix = guard.as_mut().unwrap();
            write_batch(ix, "!r:x", &edits_batch(rows, vec![])).unwrap();
        }

        // The query the dispatch must not run inline, measured directly.
        let direct = {
            let guard = bridge.search_index.lock().unwrap();
            let ix = guard.as_ref().unwrap();
            let started = Instant::now();
            let hits = ix.search("commonword", "", 500, 0).unwrap();
            assert_eq!(hits.len(), 300);
            started.elapsed()
        };
        assert!(
            direct > Duration::from_millis(5),
            "the seeded query is too cheap to judge dispatch by: {direct:?}"
        );

        let query = CString::new("commonword").unwrap();
        let room = CString::new("").unwrap();
        let started = Instant::now();
        let err = take(unsafe {
            crate::mx_rust_local_search(handle, query.as_ptr(), room.as_ptr(), 500, 0, 8101)
        });
        let dispatch = started.elapsed();
        assert!(err.is_empty(), "a valid search was refused: {err}");
        assert!(
            dispatch < direct / 2 && dispatch < Duration::from_millis(10),
            "dispatch waited {dispatch:?} for a query that itself takes {direct:?}"
        );

        let deadline = Instant::now() + Duration::from_secs(20);
        let mut found = None;
        while Instant::now() < deadline {
            let raw = take(unsafe { crate::mx_rust_poll_command_event(handle) });
            if raw.is_empty() {
                std::thread::sleep(Duration::from_millis(5));
                continue;
            }
            if let Ok(value) = serde_json::from_str::<serde_json::Value>(&raw) {
                if value["type"] == "local_search_result" && value["op_id"] == 8101 {
                    found = Some(value);
                    break;
                }
            }
        }
        let found = found.expect("local search terminal never arrived");
        assert_eq!(found["ok"], true);
        assert_eq!(found["results"].as_array().map(Vec::len), Some(300));

        let _ = take(unsafe { crate::mx_rust_shutdown_tasks(handle) });
        unsafe { crate::mx_rust_destroy(handle) };
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn substrings_match_in_every_script() {
        let ix = index();
        add(&ix, "$1", "!r:x", "这是一个测试消息", 1000);
        add(&ix, "$2", "!r:x", "hello world", 2000);
        add(&ix, "$3", "!r:x", "привет мир", 3000);
        add(&ix, "$4", "!r:x", "مرحبا بالعالم", 4000);
        assert_eq!(ix.search("一个测", "", 10, 0).unwrap().len(), 1);
        assert_eq!(ix.search("ell", "", 10, 0).unwrap().len(), 1);
        assert_eq!(ix.search("ривет", "", 10, 0).unwrap().len(), 1);
        assert_eq!(ix.search("العا", "", 10, 0).unwrap().len(), 1);
    }

    #[test]
    fn a_query_shorter_than_three_characters_is_refused_not_silently_empty() {
        let ix = index();
        add(&ix, "$1", "!r:x", "ok then", 1000);
        assert!(!query_is_long_enough("ok"));
        assert!(!query_is_long_enough(" a "));
        assert!(!query_is_long_enough("ok "));
        assert!(query_is_long_enough(" okay "));
        assert!(query_is_long_enough("测试消"));
        assert_eq!("测试消".len(), 9);
        assert_eq!(ix.search("ok", "", 10, 0).unwrap().len(), 0);
    }

    #[test]
    fn folding_makes_accents_and_case_irrelevant() {
        let ix = index();
        add(&ix, "$1", "!r:x", "Köln im Sommer", 1000);
        add(&ix, "$2", "!r:x", "CAFÉ au lait", 2000);
        assert_eq!(ix.search("koln", "", 10, 0).unwrap().len(), 1);
        assert_eq!(ix.search("KÖLN", "", 10, 0).unwrap().len(), 1);
        assert_eq!(ix.search("cafe", "", 10, 0).unwrap().len(), 1);
    }

    #[test]
    fn raw_and_percent_encoded_permalinks_are_both_searchable() {
        let ix = index();
        let target = "$_J2BBDdfMoHcekYn_bkaTUY32QfBwG4taTCFtLEfRD8";
        add(&ix, "$raw", "!r:x",
            "see https://matrix.to/#!r:x/$_J2BBDdfMoHcekYn_bkaTUY32QfBwG4taTCFtLEfRD8", 1000);
        add(&ix, "$encoded", "!r:x",
            "see https://matrix.to/#/%21r%3Ax/%24_J2BBDdfMoHcekYn_bkaTUY32QfBwG4taTCFtLEfRD8", 2000);
        add(&ix, "$formattedOnly", "!r:x", "see this message", 3000);
        let raw_hits = ix.search(target, "", 10, 0).unwrap();
        assert!(raw_hits.iter().any(|h| h.event_id == "$raw"), "raw permalink form");
        let encoded_hits =
            ix.search("%24_J2BBDdfMoHcekYn_bkaTUY32QfBwG4taTCFtLEfRD8", "", 10, 0).unwrap();
        assert!(encoded_hits.iter().any(|h| h.event_id == "$encoded"), "percent-encoded form");
        assert!(!raw_hits.iter().any(|h| h.event_id == "$formattedOnly"));
        assert!(!encoded_hits.iter().any(|h| h.event_id == "$formattedOnly"));
    }

    #[test]
    fn ftsOperatorsTypedByAUserAreCharactersNotOperators() {
        let ix = index();
        add(&ix, "$1", "!r:x", "deploy AND release notes", 1000);
        add(&ix, "$2", "!r:x", "deploy only", 2000);
        let hits = ix.search("deploy AND release", "", 10, 0).unwrap();
        assert_eq!(hits.len(), 1);
        assert_eq!(hits[0].event_id, "$1");
    }

    #[test]
    fn aQuotationMarkIsASearchTermNotASyntaxError() {
        let ix = index();
        add(&ix, "$1", "!r:x", "he said \"hello\" loudly", 1000);
        let hits = ix.search("said \"hello\"", "", 10, 0).unwrap();
        assert_eq!(hits.len(), 1);
        assert!(ix.search("\"\"\"", "", 10, 0).is_ok());
        assert!(ix.search("a*b(c)", "", 10, 0).is_ok());
    }

    #[test]
    fn anEditReplacesTheOldWordingRatherThanAddingToIt() {
        let ix = index();
        add(&ix, "$1", "!r:x", "the meeting is on tuesday", 1000);
        assert_eq!(ix.search("tuesday", "", 10, 0).unwrap().len(), 1);
        add(&ix, "$1", "!r:x", "the meeting is on wednesday", 1000);
        assert_eq!(ix.stats().unwrap().messages, 1);
        assert_eq!(ix.search("wednesday", "", 10, 0).unwrap().len(), 1);
        assert_eq!(
            ix.search("tuesday", "", 10, 0).unwrap().len(),
            0,
            "the pre-edit wording is still findable"
        );
    }

    #[test]
    fn aRedactionRemovesTheMessageFromTheIndex() {
        let ix = index();
        add(&ix, "$1", "!r:x", "something regrettable", 1000);
        ix.remove_event("$1").unwrap();
        assert_eq!(ix.search("regrettable", "", 10, 0).unwrap().len(), 0);
        assert_eq!(ix.stats().unwrap().messages, 0);
        assert!(ix.remove_event("$nope").is_ok());
    }

    #[test]
    fn aRoomScopeNarrowsAndForgettingARoomClearsIt() {
        let ix = index();
        add(&ix, "$1", "!a:x", "shared word", 1000);
        add(&ix, "$2", "!b:x", "shared word", 2000);
        assert_eq!(ix.search("shared", "", 10, 0).unwrap().len(), 2);
        assert_eq!(ix.search("shared", "!a:x", 10, 0).unwrap().len(), 1);
        ix.remove_room("!a:x").unwrap();
        assert_eq!(ix.search("shared", "", 10, 0).unwrap().len(), 1);
        assert_eq!(ix.stats().unwrap().rooms, 1);
    }

    #[test]
    fn resultsAreNewestFirstAndPageable() {
        let ix = index();
        for i in 1..=5 {
            add(&ix, &format!("${i}"), "!r:x", "paging sample", i * 1000);
        }
        let page1 = ix.search("paging", "", 2, 0).unwrap();
        assert_eq!(page1.len(), 2);
        assert_eq!(page1[0].event_id, "$5");
        assert_eq!(page1[1].event_id, "$4");
        let page2 = ix.search("paging", "", 2, 2).unwrap();
        assert_eq!(page2[0].event_id, "$3");
        assert!(ix.search("paging", "", 100_000, 0).unwrap().len() <= 5);
        assert!(ix.search("paging", "", 0, -5).is_ok());
    }

    #[test]
    fn emptyBodiesAndBlankIdsAreNotIndexed() {
        let ix = index();
        ix.upsert("$1", "!r:x", "@a:x", "Ann", "   ", "m.text", 1).unwrap();
        ix.upsert("", "!r:x", "@a:x", "Ann", "text", "m.text", 1).unwrap();
        ix.upsert("$2", "", "@a:x", "Ann", "text", "m.text", 1).unwrap();
        assert_eq!(ix.stats().unwrap().messages, 0);
    }

    #[test]
    fn aRoomBatchIsWrittenInOneCommit() {
        use std::os::raw::{c_int, c_void};
        use std::sync::atomic::{AtomicUsize, Ordering};
        unsafe extern "C" fn count_commit(arg: *mut c_void) -> c_int {
            (*(arg as *const AtomicUsize)).fetch_add(1, Ordering::SeqCst);
            0
        }
        let ix = index();
        let commits = Box::new(AtomicUsize::new(0));
        let commits_ptr = &*commits as *const AtomicUsize as *mut c_void;
        unsafe {
            rusqlite::ffi::sqlite3_commit_hook(ix.conn.handle(), Some(count_commit), commits_ptr);
        }
        let ordinary: Vec<Indexable> = (0..40)
            .map(|i| Indexable {
                event_id: format!("$m{i}"),
                sender: "@a:x".into(),
                body: format!("message number {i} about the quick brown fox"),
                msgtype: "m.text".into(),
                ts: 1000 + i,
                filename: None,
                edit_id: None,
            })
            .collect();
        let batch = RoomBatch {
            ordinary,
            edits: vec![],
            names: std::collections::HashMap::from([("@a:x".into(), "Ann".into())]),
            undecryptable: vec![],
            redactions: vec![],
        };
        assert_eq!(write_batch_ok(&ix, "!r:x", &batch), 40);
        assert_eq!(commits.load(Ordering::SeqCst), 1, "one commit per room batch");
        assert!(ix.conn.is_autocommit());
        assert_eq!(ix.stats().unwrap().messages, 40);
        assert_eq!(ix.search("quick", "", 100, 0).unwrap().len(), 40);
        assert_eq!(write_batch_ok(&ix, "!r:x", &batch), 0);
        unsafe {
            rusqlite::ffi::sqlite3_commit_hook(ix.conn.handle(), None, std::ptr::null_mut());
        }
        drop(commits);
    }

    #[test]
    fn theIndexWalHasASizeLimit() {
        let ix = index();
        let limit: i64 = ix.conn.query_row("PRAGMA journal_size_limit", [], |r| r.get(0)).unwrap();
        assert_eq!(limit, 1024 * 1024);
    }

    #[test]
    fn identicalUpsertsDoNotRewriteTheFtsIndex() {
        let ix = index();
        add(&ix, "$same", "!r:x", "unchanged wording", 1000);
        let before = ix.conn.total_changes();
        add(&ix, "$same", "!r:x", "unchanged wording", 1000);
        assert_eq!(ix.conn.total_changes(), before);
        assert_eq!(ix.search("unchanged", "", 10, 0).unwrap().len(), 1);
    }

    #[test]
    fn cachedEditHistoryDoesNotRewriteTheFtsIndex() {
        let ix = index();
        let item = |body: &str, ts| Indexable {
            event_id: "$edited".into(), sender: "@a:x".into(),
            body: body.into(), msgtype: "m.text".into(), ts, filename: None, edit_id: None,
        };
        let batch = RoomBatch {
            ordinary: vec![item("original wording", 1000)],
            edits: vec![item("intermediate wording", 2000), item("final wording", 3000)],
            names: std::collections::HashMap::from([("@a:x".into(), "Ann".into())]),
            undecryptable: vec![],
            redactions: vec![],
        };
        write_batch_ok(&ix, "!r:x", &batch);
        let before = ix.conn.total_changes();
        write_batch_ok(&ix, "!r:x", &batch);
        assert_eq!(ix.conn.total_changes(), before);
        assert_eq!(ix.search("final", "", 10, 0).unwrap().len(), 1);
        assert!(ix.search("intermediate", "", 10, 0).unwrap().is_empty());
        let timestamp: i64 = ix.conn.query_row(
            "SELECT ts FROM messages WHERE event_id = '$edited'", [], |r| r.get(0),
        ).unwrap();
        assert_eq!(timestamp, 1000);
    }

    #[test]
    fn coalescingEditsKeepsTheOriginalFallbackMetadata() {
        let ix = index();
        ix.upsert("$orig", "!r:x", "@first:x", "First", "first wording", "m.text", 1000)
            .unwrap();
        let edit = |body: &str, ts, edit_id: &str| Indexable {
            event_id: "$orig".into(), sender: "@first:x".into(), body: body.into(),
            msgtype: "m.notice".into(), ts, filename: None, edit_id: Some(edit_id.into()),
        };
        let batch = RoomBatch {
            ordinary: vec![],
            edits: vec![edit("intermediate wording", 1500, "$e1"), edit("final wording", 2000, "$e2")],
            names: std::collections::HashMap::from([("@first:x".into(), "Latest name".into())]),
            undecryptable: vec![],
            redactions: vec![],
        };
        assert_eq!(write_batch_ok(&ix, "!r:x", &batch), 1);
        let hit = ix.search("final", "", 10, 0).unwrap().remove(0);
        assert_eq!(hit.sender, "@first:x");
        assert_eq!(hit.ts, 1000);
        assert_eq!(hit.sender_name, "Latest name");
        assert_eq!(hit.msgtype, "m.notice");
        assert!(ix.search("intermediate", "", 10, 0).unwrap().is_empty());
        assert_eq!(write_batch_ok(&ix, "!r:x", &batch), 0);
    }

    #[test]
    fn an_edit_by_anyone_but_the_original_sender_is_ignored() {
        let ix = index();
        let original = Indexable {
            event_id: "$img".into(), sender: "@alice:x".into(), body: "alices caption".into(),
            msgtype: "m.image".into(), ts: 1000, filename: Some("alice-photo.png".into()),
            edit_id: None,
        };
        let evil_edit = |target: &str, id: &str| Indexable {
            event_id: target.into(), sender: "@evil:x".into(), body: "pwned wording".into(),
            msgtype: "m.image".into(), ts: 2000, filename: Some("pwned.png".into()),
            edit_id: Some(id.into()),
        };
        let batch = RoomBatch {
            ordinary: vec![original],
            edits: vec![evil_edit("$img", "$ev1")],
            names: std::collections::HashMap::new(),
            undecryptable: vec![],
            redactions: vec![],
        };
        write_batch_ok(&ix, "!r:x", &batch);
        assert_eq!(ix.search("alices caption", "", 10, 0).unwrap().len(), 1);
        assert_eq!(ix.search("alice-photo", "", 10, 0).unwrap().len(), 1);
        assert!(ix.search("pwned", "", 10, 0).unwrap().is_empty());
        let later = RoomBatch {
            ordinary: vec![],
            edits: vec![evil_edit("$img", "$ev2")],
            names: std::collections::HashMap::new(),
            undecryptable: vec![],
            redactions: vec![],
        };
        assert_eq!(write_batch_ok(&ix, "!r:x", &later), 0);
        assert!(ix.search("pwned", "", 10, 0).unwrap().is_empty());
        let orphan = RoomBatch {
            ordinary: vec![],
            edits: vec![evil_edit("$never-seen", "$ev3")],
            names: std::collections::HashMap::new(),
            undecryptable: vec![],
            redactions: vec![],
        };
        assert_eq!(write_batch_ok(&ix, "!r:x", &orphan), 0);
        assert!(!ix.contains("$never-seen").unwrap());
        assert_eq!(ix.stats().unwrap().messages, 1);
        let mut own = evil_edit("$img", "$own");
        own.sender = "@alice:x".into();
        let batch = RoomBatch {
            ordinary: vec![],
            edits: vec![own],
            names: std::collections::HashMap::new(),
            undecryptable: vec![],
            redactions: vec![],
        };
        assert_eq!(write_batch_ok(&ix, "!r:x", &batch), 1);
        assert_eq!(ix.search("pwned.png", "", 10, 0).unwrap().len(), 1);
    }

    #[test]
    fn a_strangers_later_edit_does_not_displace_the_owners_edit() {
        let ix = index();
        ix.upsert("$m", "!r:x", "@alice:x", "Alice", "original", "m.text", 1).unwrap();
        let edit = |sender: &str, body: &str, id: &str| Indexable {
            event_id: "$m".into(), sender: sender.into(), body: body.into(),
            msgtype: "m.text".into(), ts: 2, filename: None, edit_id: Some(id.into()),
        };
        let batch = RoomBatch {
            ordinary: vec![],
            edits: vec![edit("@alice:x", "alices real edit", "$e1"), edit("@evil:x", "evil wording", "$e2")],
            names: std::collections::HashMap::new(),
            undecryptable: vec![],
            redactions: vec![],
        };
        write_batch_ok(&ix, "!r:x", &batch);
        assert_eq!(ix.search("alices real edit", "", 10, 0).unwrap().len(), 1);
        assert!(ix.search("evil wording", "", 10, 0).unwrap().is_empty());
        assert!(ix.search("original", "", 10, 0).unwrap().is_empty());
    }

    #[test]
    fn redacting_an_edit_is_served_by_the_edit_id_index() {
        let ix = index();
        let plan: Vec<String> = ix
            .conn
            .prepare("EXPLAIN QUERY PLAN DELETE FROM messages WHERE edit_id = ?1 AND edit_id IS NOT NULL")
            .unwrap()
            .query_map(["$e"], |r| r.get::<_, String>(3))
            .unwrap()
            .map(Result::unwrap)
            .collect();
        assert!(plan.iter().any(|d| d.contains("messages_edit_id")), "scan: {plan:?}");
    }

    #[test]
    fn redacting_an_edit_takes_its_text_and_file_name_out_of_the_index() {
        let ix = index();
        ix.upsert_named("$img", "!r:x", "@a:x", "Ann", "original caption", "m.image", 1, Some("orig.png"))
            .unwrap();
        let batch = RoomBatch {
            ordinary: vec![],
            edits: vec![Indexable {
                event_id: "$img".into(), sender: "@a:x".into(), body: "regrettable edit".into(),
                msgtype: "m.image".into(), ts: 2, filename: Some("regrettable.png".into()),
                edit_id: Some("$edit".into()),
            }],
            names: std::collections::HashMap::new(),
            undecryptable: vec![],
            redactions: vec![],
        };
        write_batch_ok(&ix, "!r:x", &batch);
        assert_eq!(ix.search("regrettable", "", 10, 0).unwrap().len(), 1);
        ix.remove_event("$edit").unwrap();
        assert!(ix.search("regrettable", "", 10, 0).unwrap().is_empty());
        assert!(!ix.contains("$img").unwrap());
        ix.upsert_named("$other", "!r:x", "@a:x", "Ann", "keepme text", "m.text", 3, None).unwrap();
        ix.remove_event("$unrelated").unwrap();
        assert!(ix.contains("$other").unwrap());
    }

    #[test]
    fn a_redaction_added_at_the_cap_is_not_evicted_by_its_own_pruning() {
        let ix = index();
        ix.conn.execute_batch("BEGIN").unwrap();
        {
            let mut insert = ix
                .conn
                .prepare("INSERT INTO redacted(event_id) VALUES (?1)")
                .unwrap();
            for n in 0..MAX_REDACTED {
                insert.execute(params![format!("$z{n:06}")]).unwrap();
            }
        }
        ix.conn.execute_batch("COMMIT").unwrap();

        // Sorts before every filled id, so an unordered LIMIT deletes it first.
        let fresh = "$0fresh";
        ix.remove_event(fresh).unwrap();
        assert!(
            ix.redacted_among(&[fresh.to_owned()]).unwrap().contains(fresh),
            "a fresh redaction was evicted by its own pruning"
        );
        let rows: i64 = ix
            .conn
            .query_row("SELECT count(*) FROM redacted", [], |r| r.get(0))
            .unwrap();
        assert_eq!(rows, MAX_REDACTED, "the redaction list left its bound");
    }

    #[test]
    fn migration_replaces_the_old_trigger_and_clear_removes_file_names() {
        let conn = Connection::open_in_memory().unwrap();
        conn.execute_batch(LEGACY_SCHEMA).unwrap();
        let ix = SearchIndex::from_connection(conn).unwrap();
        let sql: String = ix
            .conn
            .query_row("SELECT sql FROM sqlite_master WHERE name = 'messages_au'", [], |r| r.get(0))
            .unwrap();
        assert!(sql.contains("WHEN old.body IS NOT new.body"), "the old unconditional trigger survived: {sql}");
        ix.upsert_named("$img2", "!r:x", "@a:x", "Ann", "some caption", "m.image", 5, Some("keep.png")).unwrap();
        let fingerprint = body_fts_fingerprint(&ix);
        ix.fill_filename("$img", "late.png").unwrap();
        assert_eq!(ix.search("late.png", "", 10, 0).unwrap().len(), 1);
        assert_eq!(body_fts_fingerprint(&ix), fingerprint);
        ix.clear().unwrap();
        assert!(ix.search("keep.png", "", 10, 0).unwrap().is_empty());
        assert!(ix.search("late.png", "", 10, 0).unwrap().is_empty());
        let rows: i64 = ix.conn.query_row("SELECT count(*) FROM messages", [], |r| r.get(0)).unwrap();
        assert_eq!(rows, 0);
        let left: i64 = ix
            .conn
            .query_row(
                "SELECT count(*) FROM messages_fn_fts WHERE messages_fn_fts MATCH '\"keep\"'",
                [],
                |r| r.get(0),
            )
            .unwrap();
        assert_eq!(left, 0);
    }

    #[test]
    fn a_migration_that_cannot_complete_leaves_the_old_schema_and_no_open_transaction() {
        let conn = Connection::open_in_memory().unwrap();
        conn.execute_batch(LEGACY_SCHEMA).unwrap();
        let ix = SearchIndex {
            conn,
            generation: std::sync::atomic::AtomicU64::new(1),
            unpruned: std::sync::atomic::AtomicUsize::new(0),
            protected: false,
            rebuilt: false,
            rebuild_state: RebuildState::NotNeeded,
        };
        ix.conn.execute_batch("PRAGMA query_only = ON;").unwrap();
        assert!(ix.migrate().is_err());
        ix.conn.execute_batch("PRAGMA query_only = OFF;").unwrap();
        assert!(ix.conn.is_autocommit(), "a transaction was left open");
        let version: i64 = ix.conn.query_row("PRAGMA user_version", [], |r| r.get(0)).unwrap();
        assert_eq!(version, 0);
        let has: bool = ix
            .conn
            .prepare("SELECT 1 FROM pragma_table_info('messages') WHERE name = 'filename'")
            .unwrap()
            .exists([])
            .unwrap();
        assert!(!has);
        ix.migrate().unwrap();
        assert!(ix.conn.is_autocommit());
    }

    #[test]
    fn theSenderIsSearchableToo() {
        let ix = index();
        ix.upsert("$1", "!r:x", "@bob:x", "Roberta", "lunch", "m.text", 1)
            .unwrap();
        assert_eq!(ix.search("Roberta", "", 10, 0).unwrap().len(), 1);
        assert_eq!(ix.search("robert", "", 10, 0).unwrap().len(), 1);
    }

    #[test]
    fn pruningEvictsTheOldestAndKeepsTheNewest() {
        let ix = index();
        for i in 1..=10 {
            add(&ix, &format!("${i}"), "!r:x", "bounded sample", i * 1000);
        }
        let removed = ix
            .conn
            .execute(
                "DELETE FROM messages WHERE id IN (
                     SELECT id FROM messages ORDER BY ts ASC LIMIT 4)",
                [],
            )
            .unwrap();
        assert_eq!(removed, 4);
        let left = ix.search("bounded", "", 10, 0).unwrap();
        assert_eq!(left.len(), 6);
        assert_eq!(left[0].event_id, "$10");
        assert_eq!(
            left.last().unwrap().event_id,
            "$5",
            "eviction took the newest instead of the oldest"
        );
        assert_eq!(ix.prune().unwrap(), 0);
    }

    #[test]
    fn knownAnswersInBulkSoABackfillNeedNotWriteToFindOut() {
        let ix = index();
        add(&ix, "$1", "!r:x", "already there", 1000);
        add(&ix, "$2", "!r:x", "also there", 2000);
        let ids: Vec<String> = (1..=4).map(|i| format!("${i}")).collect();
        let known = ix.known(&ids).unwrap();
        assert_eq!(known.len(), 2);
        assert!(known.contains("$1") && known.contains("$2"));
        assert!(ix.contains("$1").unwrap());
        assert!(!ix.contains("$9").unwrap());
        assert!(ix.known(&[]).unwrap().is_empty());
        let many: Vec<String> = (0..1500).map(|i| format!("$x{i}")).collect();
        assert!(ix.known(&many).unwrap().is_empty());
    }

    #[test]
    fn clearingLeavesAUsableEmptyIndex() {
        let ix = index();
        add(&ix, "$1", "!r:x", "before the clear", 1000);
        ix.clear().unwrap();
        assert_eq!(ix.stats().unwrap(), IndexStats { messages: 0, rooms: 0 });
        add(&ix, "$2", "!r:x", "after the clear", 2000);
        assert_eq!(ix.search("after", "", 10, 0).unwrap().len(), 1);
    }

    fn raw(json: serde_json::Value) -> serde_json::Value {
        json
    }

    #[test]
    fn onlyRoomMessagesWithTextAreIndexed() {
        assert!(indexable_from(&raw(serde_json::json!({
            "event_id": "$1", "sender": "@a:x", "origin_server_ts": 1,
            "type": "m.room.member",
            "content": {"membership": "join", "displayname": "Ann"}
        })))
        .is_none());
        assert!(indexable_from(&raw(serde_json::json!({
            "event_id": "$2", "sender": "@a:x", "origin_server_ts": 1,
            "type": "m.reaction",
            "content": {"m.relates_to": {"key": "👍"}}
        })))
        .is_none());
        assert!(indexable_from(&raw(serde_json::json!({
            "event_id": "$3", "sender": "@a:x", "origin_server_ts": 1,
            "type": "m.room.message", "content": {}
        })))
        .is_none());
        assert!(indexable_from(&raw(serde_json::json!({
            "event_id": "$4", "sender": "@a:x", "origin_server_ts": 1,
            "type": "m.room.message",
            "content": {"msgtype": "m.text", "body": "   "}
        })))
        .is_none());

        let ok = indexable_from(&raw(serde_json::json!({
            "event_id": "$5", "sender": "@a:x", "origin_server_ts": 42,
            "type": "m.room.message",
            "content": {"msgtype": "m.text", "body": "a real message"}
        })))
        .expect("an ordinary text message was not indexable");
        assert_eq!(ok.event_id, "$5");
        assert_eq!(ok.body, "a real message");
        assert_eq!(ok.msgtype, "m.text");
        assert_eq!(ok.ts, 42);
    }

    #[test]
    fn anUndecryptableEventIsCountedAndNeverIndexed() {
        let utd = raw(serde_json::json!({
            "event_id": "$u", "sender": "@a:x", "origin_server_ts": 3,
            "type": "m.room.encrypted",
            "content": {"algorithm": "m.megolm.v1.aes-sha2",
                        "ciphertext": "AwgAEpAB", "session_id": "s"}
        }));
        assert!(is_undecryptable(&utd));
        assert!(indexable_from(&utd).is_none(), "ciphertext was indexed");
        let decrypted = raw(serde_json::json!({
            "event_id": "$d", "sender": "@a:x", "origin_server_ts": 4,
            "type": "m.room.message",
            "content": {"msgtype": "m.text", "body": "readable"}
        }));
        assert!(!is_undecryptable(&decrypted));

        let mut seen = HashSet::new();
        let batch = RoomBatch {
            ordinary: Vec::new(),
            edits: Vec::new(),
            names: std::collections::HashMap::new(),
            undecryptable: vec![("$u".to_owned(), "s1".to_owned()), ("$v".to_owned(), "s2".to_owned())],
            redactions: vec![],
        };
        let mut sessions = Some(Default::default());
        note_undecryptable(&mut seen, &mut sessions, &batch);
        note_undecryptable(&mut seen, &mut sessions, &batch);
        assert_eq!(seen.len(), 2);
        assert_eq!(sessions.unwrap().into_iter().collect::<Vec<_>>(), ["s1", "s2"]);

        let many = RoomBatch {
            undecryptable: (0..=MAX_TRACKED_UTD_SESSIONS)
                .map(|i| (format!("$e{i}"), format!("s{i}")))
                .collect(),
            ..batch
        };
        let mut sessions = Some(Default::default());
        note_undecryptable(&mut seen, &mut sessions, &many);
        assert_eq!(sessions, None, "past the cap any key must be allowed to wake the room");
    }

    #[test]
    fn aBatchCollectedBeforeAClearIsNeverWrittenAfterIt() {
        let index = std::sync::Arc::new(std::sync::Mutex::new(Some(
            SearchIndex::open_in_memory().unwrap(),
        )));
        let batch = RoomBatch {
            ordinary: vec![Indexable {
                event_id: "$late".to_owned(),
                sender: "@a:x".to_owned(),
                body: "collected before the clear".to_owned(),
                msgtype: "m.text".to_owned(),
                ts: 1,
                filename: None, edit_id: None,
            }],
            edits: Vec::new(),
            names: std::collections::HashMap::new(),
            undecryptable: Vec::new(),
            redactions: vec![],
        };
        let before = current_generation(&index);
        assert_ne!(before, 0);
        assert_eq!(write_locked(&index, before, "!r:x", &batch), Written::Rows(1));

        let generation = current_generation(&index);
        index.lock().unwrap().as_ref().unwrap().clear().unwrap();
        assert_eq!(
            write_locked(&index, generation, "!r:x", &batch),
            Written::Cleared,
            "a batch collected before the clear was written after it"
        );
        let stats = index.lock().unwrap().as_ref().unwrap().stats().unwrap();
        assert_eq!(stats.messages, 0, "the cleared index was refilled");

        let fresh = current_generation(&index);
        assert_eq!(write_locked(&index, fresh, "!r:x", &batch), Written::Rows(1));
        let closed = std::sync::Arc::new(std::sync::Mutex::new(None));
        assert_eq!(current_generation(&closed), 0);
        assert_eq!(write_locked(&closed, 0, "!r:x", &batch), Written::Cleared);
        assert_ne!(SearchIndex::open_in_memory().unwrap().generation(), fresh);
    }

    #[test]
    fn anAttachmentIsIndexedByItsFilename() {
        let item = indexable_from(&raw(serde_json::json!({
            "event_id": "$f", "sender": "@a:x", "origin_server_ts": 7,
            "type": "m.room.message",
            "content": {"msgtype": "m.file", "body": "quarterly-report.pdf",
                        "url": "mxc://x/y"}
        })))
        .expect("an attachment was not indexable");
        assert_eq!(item.body, "quarterly-report.pdf");
        assert_eq!(item.msgtype, "m.file");
    }

    #[test]
    fn anEditIsAttributedToTheEventItReplaces() {
        let item = indexable_from(&raw(serde_json::json!({
            "event_id": "$edit", "sender": "@a:x", "origin_server_ts": 99,
            "type": "m.room.message",
            "content": {
                "msgtype": "m.text",
                "body": "* corrected wording",
                "m.new_content": {"msgtype": "m.text", "body": "corrected wording"},
                "m.relates_to": {"rel_type": "m.replace", "event_id": "$original"}
            }
        })))
        .expect("an edit was not indexable");
        assert_eq!(
            item.event_id, "$original",
            "the edit was indexed under its own id, so the original keeps its \
             old text and the edit appears as a second message"
        );
        assert_eq!(item.body, "corrected wording");
        assert!(!item.body.starts_with('*'), "the fallback text was indexed");
    }

    #[test]
    fn aReplyIsAnOrdinaryMessageNotAnEdit() {
        let item = indexable_from(&raw(serde_json::json!({
            "event_id": "$reply", "sender": "@a:x", "origin_server_ts": 5,
            "type": "m.room.message",
            "content": {
                "msgtype": "m.text", "body": "agreed",
                "m.relates_to": {"m.in_reply_to": {"event_id": "$original"}}
            }
        })))
        .expect("a reply was not indexable");
        assert_eq!(item.event_id, "$reply");
        assert_eq!(item.body, "agreed");
    }

    #[test]
    fn aMalformedEventIsSkippedRatherThanPanicking()
    {
        for value in [
            serde_json::json!({}),
            serde_json::json!({"event_id": "$1"}),
            serde_json::json!({"event_id": 5, "sender": "@a:x",
                               "origin_server_ts": 1, "type": "m.room.message"}),
            serde_json::json!({"event_id": "$1", "sender": "@a:x",
                               "origin_server_ts": "not a number",
                               "type": "m.room.message",
                               "content": {"body": "x"}}),
            serde_json::json!({"event_id": "$1", "sender": "@a:x",
                               "origin_server_ts": 1, "type": "m.room.message",
                               "content": {"body": 12345}}),
            serde_json::json!({"event_id": "$1", "sender": "@a:x",
                               "origin_server_ts": 1, "type": "m.room.message",
                               "content": {"body": "* x",
                                           "m.relates_to": {"rel_type": "m.replace"}}}),
        ] {
            assert!(indexable_from(&value).is_none(), "{value}");
        }
    }

    #[test]
    fn trigramCanFoldDiacriticsItself() {
        let db = Connection::open_in_memory().unwrap();
        let created = db.execute_batch(
            "CREATE VIRTUAL TABLE t USING fts5(body, tokenize='trigram remove_diacritics 2');
             INSERT INTO t(body) VALUES ('Köln Café');",
        );
        assert!(created.is_ok(), "rejected: {created:?}");
        let koln: i64 = db
            .query_row("SELECT count(*) FROM t WHERE t MATCH '\"koln\"'", [], |r| r.get(0))
            .unwrap();
        let upper: i64 = db
            .query_row("SELECT count(*) FROM t WHERE t MATCH '\"KÖLN\"'", [], |r| r.get(0))
            .unwrap();
        let version: String = db
            .query_row("SELECT sqlite_version()", [], |r| r.get(0))
            .unwrap();
        println!("MEASURED sqlite={version} koln={koln} KOLN={upper}");
        assert_eq!(koln, 1, "trigram remove_diacritics did not fold");
        assert_eq!(upper, 1, "trigram is not case-insensitive");
    }

    fn captioned_image(event_id: &str, caption: &str, filename: &str) -> serde_json::Value {
        serde_json::json!({
            "type": "m.room.message", "event_id": event_id, "sender": "@a:x",
            "origin_server_ts": 5000i64,
            "content": {
                "msgtype": "m.image", "body": caption, "filename": filename,
                "url": "mxc://example.org/never-stored",
                "info": { "mimetype": "image/png", "size": 7 },
            },
        })
    }

    #[test]
    fn a_captioned_image_is_found_by_its_file_name() {
        let ix = index();
        let item = indexable_from(&captioned_image("$img", "look at the sunset", "IMG_2041_sunset.png"))
            .unwrap();
        assert_eq!(item.filename.as_deref(), Some("IMG_2041_sunset.png"));
        let batch = RoomBatch {
            ordinary: vec![item],
            edits: vec![],
            names: std::collections::HashMap::new(),
            undecryptable: vec![],
            redactions: vec![],
        };
        assert_eq!(write_batch_ok(&ix, "!r:x", &batch), 1);
        let by_name = ix.search("IMG_2041", "", 10, 0).unwrap();
        assert_eq!(by_name.len(), 1);
        assert_eq!(by_name[0].event_id, "$img");
        assert_eq!(by_name[0].filename, "IMG_2041_sunset.png");
        assert_eq!(ix.search("img_2041_SUNSET", "", 10, 0).unwrap().len(), 1);
        assert_eq!(ix.search("sunset", "", 10, 0).unwrap().len(), 1);
        assert!(ix.search("IMG_2041", "!other:x", 10, 0).unwrap().is_empty());
    }

    #[test]
    fn only_the_file_name_is_added_to_what_is_stored() {
        let ix = index();
        let batch = RoomBatch {
            ordinary: vec![indexable_from(&captioned_image("$i", "cap", "report.pdf")).unwrap()],
            edits: vec![],
            names: std::collections::HashMap::new(),
            undecryptable: vec![],
            redactions: vec![],
        };
        write_batch_ok(&ix, "!r:x", &batch);
        assert!(ix.search("never-stored", "", 10, 0).unwrap().is_empty());
        assert!(ix.search("image/png", "", 10, 0).unwrap().is_empty());
        let columns: Vec<String> = ix
            .conn
            .prepare("SELECT name FROM pragma_table_info('messages') ORDER BY cid")
            .unwrap()
            .query_map([], |r| r.get(0))
            .unwrap()
            .map(Result::unwrap)
            .collect();
        assert_eq!(
            columns,
            ["id", "event_id", "room_id", "sender", "sender_name", "body", "msgtype", "ts", "filename", "edit_id", "edit_ts"]
        );
    }

    #[test]
    fn a_name_equal_to_the_body_is_not_stored_twice_and_a_text_message_has_none() {
        let same = indexable_from(&captioned_image("$a", "plain.png", "plain.png")).unwrap();
        assert_eq!(same.filename.as_deref(), Some(""));
        let no_name = serde_json::json!({
            "type": "m.room.message", "event_id": "$b", "sender": "@a:x",
            "origin_server_ts": 1i64,
            "content": { "msgtype": "m.file", "body": "old-style.zip", "url": "mxc://x/y" },
        });
        assert_eq!(indexable_from(&no_name).unwrap().filename.as_deref(), Some(""));
        let text = serde_json::json!({
            "type": "m.room.message", "event_id": "$c", "sender": "@a:x",
            "origin_server_ts": 1i64,
            "content": { "msgtype": "m.text", "body": "hello", "filename": "x.png" },
        });
        assert_eq!(indexable_from(&text).unwrap().filename.as_deref(), Some(""));
        let long = "n".repeat(10_000);
        let bounded = indexable_from(&captioned_image("$d", "cap", &format!("{long}\n\u{7}"))).unwrap();
        let bounded = bounded.filename.unwrap();
        assert_eq!(bounded.len(), MAX_FILENAME_BYTES);
        let wide = "é".repeat(200);
        let cut = clean_filename(&wide);
        assert!(cut.len() <= MAX_FILENAME_BYTES);
        assert_eq!(cut.chars().count(), MAX_FILENAME_BYTES / 2);
        assert_eq!(clean_filename("evil\u{202E}gpj.exe\u{2066}"), "evilgpj.exe");
        let disguised = indexable_from(&captioned_image("$e", "plain.png", "plain\u{202E}.png")).unwrap();
        assert_eq!(disguised.filename.as_deref(), Some(""));
    }

    #[test]
    fn a_redaction_removes_the_file_name_too() {
        let ix = index();
        ix.upsert_named("$img", "!r:x", "@a:x", "Ann", "caption", "m.image", 1, Some("secret-plans.pdf"))
            .unwrap();
        assert_eq!(ix.search("secret-plans", "", 10, 0).unwrap().len(), 1);
        ix.remove_event("$img").unwrap();
        assert!(ix.search("secret-plans", "", 10, 0).unwrap().is_empty());
        let leftovers: i64 = ix
            .conn
            .query_row(
                "SELECT count(*) FROM messages_fn_fts WHERE messages_fn_fts MATCH '\"secret-plans\"'",
                [],
                |r| r.get(0),
            )
            .unwrap();
        assert_eq!(leftovers, 0);
        ix.upsert_named("$2", "!r:x", "@a:x", "Ann", "c", "m.file", 1, Some("ledger.xlsx")).unwrap();
        ix.remove_room("!r:x").unwrap();
        assert!(ix.search("ledger", "", 10, 0).unwrap().is_empty());
    }

    #[test]
    fn editing_a_caption_keeps_the_name_and_a_new_name_replaces_it() {
        let ix = index();
        ix.upsert_named("$i", "!r:x", "@a:x", "Ann", "first caption", "m.image", 1, Some("old-name.png"))
            .unwrap();
        ix.upsert_named("$i", "!r:x", "@a:x", "Ann", "second caption", "m.image", 1, None).unwrap();
        assert_eq!(ix.search("old-name", "", 10, 0).unwrap().len(), 1);
        assert_eq!(ix.search("second caption", "", 10, 0).unwrap().len(), 1);
        ix.upsert_named("$i", "!r:x", "@a:x", "Ann", "second caption", "m.image", 1, Some("new-name.png"))
            .unwrap();
        assert!(ix.search("old-name", "", 10, 0).unwrap().is_empty());
        assert_eq!(ix.search("new-name", "", 10, 0).unwrap().len(), 1);
    }

    fn body_fts_fingerprint(ix: &SearchIndex) -> (i64, i64, i64, i64) {
        let data: (i64, i64) = ix
            .conn
            .query_row("SELECT count(*), total(length(block)) FROM messages_fts_data", [], |r| {
                Ok((r.get(0)?, r.get::<_, f64>(1)? as i64))
            })
            .unwrap();
        let sizes: (i64, i64) = ix
            .conn
            .query_row("SELECT count(*), total(length(sz)) FROM messages_fts_docsize", [], |r| {
                Ok((r.get(0)?, r.get::<_, f64>(1)? as i64))
            })
            .unwrap();
        (data.0, data.1, sizes.0, sizes.1)
    }

    const LEGACY_SCHEMA: &str = "
        CREATE TABLE messages(
            id INTEGER PRIMARY KEY, event_id TEXT NOT NULL UNIQUE, room_id TEXT NOT NULL,
            sender TEXT NOT NULL, sender_name TEXT NOT NULL DEFAULT '',
            body TEXT NOT NULL DEFAULT '', msgtype TEXT NOT NULL DEFAULT '', ts INTEGER NOT NULL);
        CREATE INDEX messages_room_ts ON messages(room_id, ts DESC);
        CREATE INDEX messages_ts ON messages(ts);
        CREATE VIRTUAL TABLE messages_fts USING fts5(body, sender_name,
            content='messages', content_rowid='id', tokenize='trigram remove_diacritics 2');
        CREATE TRIGGER messages_ai AFTER INSERT ON messages BEGIN
            INSERT INTO messages_fts(rowid, body, sender_name) VALUES (new.id, new.body, new.sender_name);
        END;
        CREATE TRIGGER messages_ad AFTER DELETE ON messages BEGIN
            INSERT INTO messages_fts(messages_fts, rowid, body, sender_name)
            VALUES ('delete', old.id, old.body, old.sender_name);
        END;
        CREATE TRIGGER messages_au AFTER UPDATE ON messages BEGIN
            INSERT INTO messages_fts(messages_fts, rowid, body, sender_name)
            VALUES ('delete', old.id, old.body, old.sender_name);
            INSERT INTO messages_fts(rowid, body, sender_name) VALUES (new.id, new.body, new.sender_name);
        END;
        INSERT INTO messages(event_id, room_id, sender, sender_name, body, msgtype, ts)
            VALUES ('$text', '!r:x', '@a:x', 'Ann', 'an ordinary sentence', 'm.text', 10),
                   ('$img', '!r:x', '@a:x', 'Ann', 'caption of the picture', 'm.image', 20);
        INSERT INTO messages(event_id, room_id, sender, sender_name, body, msgtype, ts)
            VALUES ('$third', '!r:x', '@a:x', 'Ann', 'a third message', 'm.text', 30);
        INSERT INTO messages(event_id, room_id, sender, sender_name, body, msgtype, ts)
            VALUES ('$fourth', '!r:x', '@a:x', 'Ann', 'a fourth message', 'm.text', 40);";

    #[test]
    fn an_index_from_before_file_names_migrates_without_rewriting_anything() {
        let conn = Connection::open_in_memory().unwrap();
        conn.execute_batch(LEGACY_SCHEMA).unwrap();
        let version: i64 = conn.query_row("PRAGMA user_version", [], |r| r.get(0)).unwrap();
        assert_eq!(version, 0);
        let ix_before = SearchIndex {
            conn,
            generation: std::sync::atomic::AtomicU64::new(1),
            unpruned: std::sync::atomic::AtomicUsize::new(0),
            protected: false,
            rebuilt: false,
            rebuild_state: RebuildState::NotNeeded,
        };
        let fingerprint_before = body_fts_fingerprint(&ix_before);
        let changes_before = ix_before.conn.total_changes();
        let SearchIndex { conn, .. } = ix_before;

        let ix = SearchIndex::from_connection(conn).unwrap();

        assert_eq!(body_fts_fingerprint(&ix), fingerprint_before);
        assert_eq!(ix.conn.total_changes() - changes_before, 3);
        let version: i64 = ix.conn.query_row("PRAGMA user_version", [], |r| r.get(0)).unwrap();
        assert_eq!(version, SCHEMA_VERSION);
        assert_eq!(ix.stats().unwrap().messages, 4);
        assert_eq!(ix.search("ordinary", "", 10, 0).unwrap().len(), 1);
        assert_eq!(ix.search("picture", "", 10, 0).unwrap().len(), 1);
        let stale = ix
            .stale_filename_ids(&["$text".to_owned(), "$img".to_owned()])
            .unwrap();
        assert_eq!(stale, HashSet::from(["$img".to_owned()]));
    }

    #[test]
    fn the_migration_is_idempotent_and_survives_an_interrupted_run() {
        let conn = Connection::open_in_memory().unwrap();
        conn.execute_batch(LEGACY_SCHEMA).unwrap();
        let ix = SearchIndex::from_connection(conn).unwrap();
        let before = ix.conn.total_changes();
        ix.ensure_schema().unwrap();
        ix.ensure_schema().unwrap();
        assert_eq!(ix.conn.total_changes(), before);
        ix.conn.execute_batch("PRAGMA user_version = 0;").unwrap();
        ix.ensure_schema().unwrap();
        let version: i64 = ix.conn.query_row("PRAGMA user_version", [], |r| r.get(0)).unwrap();
        assert_eq!(version, SCHEMA_VERSION);
        assert_eq!(ix.search("ordinary", "", 10, 0).unwrap().len(), 1);
    }

    #[test]
    fn an_edit_recorded_before_edit_times_were_kept_is_replaced_once_then_ordered() {
        let conn = Connection::open_in_memory().unwrap();
        conn.execute_batch(LEGACY_SCHEMA).unwrap();
        conn.execute_batch(
            "ALTER TABLE messages ADD COLUMN edit_id TEXT;
             UPDATE messages SET body = 'legacy edit', edit_id = '$old' WHERE event_id = '$text';",
        )
        .unwrap();
        let ix = SearchIndex::from_connection(conn).unwrap();
        let edit = |id: &str, body: &str, ts| edit_of("$text", id, "@a:x", body, ts);
        write_batch_ok(&ix, "!r:x", &edits_batch(vec![], vec![edit("$new", "recorded wording", 5000)]));
        assert_eq!(body_of(&ix, "$text"), "recorded wording");
        write_batch_ok(&ix, "!r:x", &edits_batch(vec![], vec![edit("$older", "stale wording", 4000)]));
        assert_eq!(body_of(&ix, "$text"), "recorded wording");
    }

    #[test]
    fn a_legacy_row_meeting_its_own_edit_only_records_the_time() {
        let conn = Connection::open_in_memory().unwrap();
        conn.execute_batch(LEGACY_SCHEMA).unwrap();
        conn.execute_batch(
            "ALTER TABLE messages ADD COLUMN edit_id TEXT;
             UPDATE messages SET body = 'legacy edit', edit_id = '$old' WHERE event_id = '$text';",
        )
        .unwrap();
        let ix = SearchIndex::from_connection(conn).unwrap();
        let fingerprint = body_fts_fingerprint(&ix);
        let edit = |id: &str, body: &str, ts| edit_of("$text", id, "@a:x", body, ts);
        assert_eq!(write_batch_ok(&ix, "!r:x", &edits_batch(vec![], vec![edit("$old", "legacy edit", 4500)])), 0);
        assert_eq!(body_fts_fingerprint(&ix), fingerprint, "re-reading the shown edit rewrote FTS");
        let name: String = ix.conn
            .query_row("SELECT sender_name FROM messages WHERE event_id = '$text'", [], |r| r.get(0))
            .unwrap();
        assert_eq!(name, "Ann");
        write_batch_ok(&ix, "!r:x", &edits_batch(vec![], vec![edit("$older", "stale wording", 3000)]));
        assert_eq!(body_of(&ix, "$text"), "legacy edit");
    }

    #[test]
    fn a_migrated_attachment_is_backfilled_once_by_the_ordinary_sweep() {
        let conn = Connection::open_in_memory().unwrap();
        conn.execute_batch(LEGACY_SCHEMA).unwrap();
        let ix = SearchIndex::from_connection(conn).unwrap();
        assert!(ix.search("holiday-photo", "", 10, 0).unwrap().is_empty());

        let batch = RoomBatch {
            ordinary: vec![
                indexable_from(&captioned_image("$img", "caption of the picture", "holiday-photo.jpg"))
                    .unwrap(),
                indexable_from(&serde_json::json!({
                    "type": "m.room.message", "event_id": "$text", "sender": "@a:x",
                    "origin_server_ts": 10i64,
                    "content": { "msgtype": "m.text", "body": "an ordinary sentence" },
                })).unwrap(),
            ],
            edits: vec![],
            names: std::collections::HashMap::new(),
            undecryptable: vec![],
            redactions: vec![],
        };
        ix.conn
            .execute("UPDATE messages SET body = 'edited caption' WHERE event_id = '$img'", [])
            .unwrap();
        assert_eq!(write_batch_ok(&ix, "!r:x", &batch), 1);
        assert_eq!(ix.search("holiday-photo", "", 10, 0).unwrap().len(), 1);
        assert_eq!(ix.search("edited caption", "", 10, 0).unwrap().len(), 1, "the edit was overwritten");
        let before = ix.conn.total_changes();
        assert_eq!(write_batch_ok(&ix, "!r:x", &batch), 0);
        assert_eq!(ix.conn.total_changes(), before);
    }

    #[test]
    fn unicode61WouldHaveMadeChineseUnsearchable() {
        let db = Connection::open_in_memory().unwrap();
        db.execute_batch(
            "CREATE VIRTUAL TABLE t USING fts5(body,
                 tokenize='unicode61 remove_diacritics 2');
             INSERT INTO t(body) VALUES ('这是一个测试消息');",
        )
        .unwrap();
        let hits: i64 = db
            .query_row("SELECT count(*) FROM t WHERE t MATCH '测试'", [], |r| {
                r.get(0)
            })
            .unwrap();
        assert_eq!(hits, 0, "unicode61 segmented CJK after all");
    }

    #[test]
    fn aRedactionSeenBeforeItsMessageStillWins() {
        let ix = index();
        ix.remove_event("$gone").unwrap();
        let batch = RoomBatch {
            ordinary: vec![indexable_from(&serde_json::json!({
                "type": "m.room.message", "event_id": "$gone", "sender": "@a:x",
                "origin_server_ts": 10i64,
                "content": { "msgtype": "m.text", "body": "words that were redacted" },
            }))
            .unwrap()],
            edits: vec![],
            names: std::collections::HashMap::new(),
            undecryptable: vec![],
            redactions: vec![],
        };
        assert_eq!(write_batch_ok(&ix, "!r:x", &batch), 0);
        assert!(ix.search("redacted", "", 10, 0).unwrap().is_empty());
    }

    fn temp_index_dir(tag: &str) -> std::path::PathBuf {
        use std::sync::atomic::{AtomicUsize, Ordering};
        static NEXT: AtomicUsize = AtomicUsize::new(0);
        let dir = std::env::temp_dir().join(format!(
            "lightning-localsearch-{tag}-{}-{}",
            std::process::id(),
            NEXT.fetch_add(1, Ordering::Relaxed)
        ));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        dir
    }

    #[test]
    fn a_redaction_survives_reopening_the_index() {
        let dir = temp_index_dir("restart");
        let id = "$restart-secret";
        {
            let ix = SearchIndex::open_in(&dir).unwrap();
            ix.upsert(id, "!r:x", "@a:x", "Ann", "secret before restart", "m.text", 1000)
                .unwrap();
            ix.remove_event(id).unwrap();
        }
        let ix = SearchIndex::open_in(&dir).unwrap();
        assert!(
            ix.search("secret", "", 10, 0).unwrap().is_empty(),
            "a redacted row came back with the reopened index"
        );
        let batch = RoomBatch {
            ordinary: vec![Indexable {
                event_id: id.to_owned(),
                sender: "@a:x".to_owned(),
                body: "secret before restart".to_owned(),
                msgtype: "m.text".to_owned(),
                ts: 1000,
                filename: None,
                edit_id: None,
            }],
            edits: vec![],
            names: std::collections::HashMap::new(),
            undecryptable: vec![],
            redactions: vec![],
        };
        assert_eq!(write_batch_ok(&ix, "!r:x", &batch), 0);
        assert!(
            ix.search("secret", "", 10, 0).unwrap().is_empty(),
            "a stale sweep reindexed a redacted row after restart"
        );
        drop(ix);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn a_replacement_after_its_predecessors_redaction_wins() {
        let ix = index();
        let original = Indexable {
            edit_id: None,
            ..edit_of("$o", "$o", "@a:x", "original wording", 1000)
        };
        write_batch_ok(
            &ix,
            "!r:x",
            &edits_batch(vec![original.clone()], vec![edit_of("$o", "$e1", "@a:x", "regretted", 2000)]),
        );
        assert_eq!(body_of(&ix, "$o"), "regretted");

        ix.remove_event("$e1").unwrap();
        write_batch_ok(
            &ix,
            "!r:x",
            &edits_batch(vec![original], vec![edit_of("$o", "$e2", "@a:x", "replacement", 3000)]),
        );
        assert_eq!(body_of(&ix, "$o"), "replacement");
        assert!(ix.search("regretted", "", 10, 0).unwrap().is_empty());
    }

    #[test]
    fn a_duplicate_redaction_removes_nothing_else() {
        let ix = index();
        add(&ix, "$gone", "!r:x", "redacted words", 1000);
        add(&ix, "$kept", "!r:x", "kept words", 2000);
        ix.remove_event("$gone").unwrap();
        ix.remove_event("$gone").unwrap();
        assert!(ix.search("redacted", "", 10, 0).unwrap().is_empty());
        assert_eq!(ix.search("kept", "", 10, 0).unwrap().len(), 1);
        let tombstones: i64 = ix
            .conn
            .query_row("SELECT count(*) FROM redacted", [], |r| r.get(0))
            .unwrap();
        assert_eq!(tombstones, 1);
    }

    #[test]
    fn an_evicted_tombstone_still_yields_to_the_cached_redacted_marker() {
        let ix = index();
        ix.conn.execute_batch("BEGIN").unwrap();
        {
            let mut insert = ix
                .conn
                .prepare("INSERT INTO redacted(event_id) VALUES (?1)")
                .unwrap();
            for n in 0..MAX_REDACTED {
                insert.execute(params![format!("$zz{n:06}")]).unwrap();
            }
        }
        ix.conn.execute_batch("COMMIT").unwrap();

        let evicted = "$mid";
        ix.remove_event(evicted).unwrap();
        assert!(ix.redacted_among(&[evicted.to_owned()]).unwrap().contains(evicted));

        ix.remove_event("$zzzz-new").unwrap();
        assert!(
            !ix.redacted_among(&[evicted.to_owned()]).unwrap().contains(evicted),
            "the tombstone list was assumed to keep every id"
        );
        let raw = serde_json::json!({
            "event_id": evicted, "sender": "@a:x", "origin_server_ts": 10i64,
            "type": "m.room.message",
            "content": {"msgtype": "m.text", "body": "words that were redacted"},
            "unsigned": {"redacted_because": {"type": "m.room.redaction"}}
        });
        assert!(
            indexable_from(&raw).is_none(),
            "the SDK's redacted marker must still keep the event out"
        );
    }

    fn edit_of(target: &str, id: &str, sender: &str, body: &str, ts: i64) -> Indexable {
        Indexable {
            event_id: target.into(), sender: sender.into(), body: body.into(),
            msgtype: "m.text".into(), ts, filename: None, edit_id: Some(id.into()),
        }
    }

    fn edits_batch(ordinary: Vec<Indexable>, edits: Vec<Indexable>) -> RoomBatch {
        RoomBatch {
            ordinary, edits, names: std::collections::HashMap::new(),
            undecryptable: vec![], redactions: vec![],
        }
    }

    fn body_of(ix: &SearchIndex, id: &str) -> String {
        ix.conn
            .query_row("SELECT body FROM messages WHERE event_id = ?1", [id], |r| r.get(0))
            .unwrap()
    }

    #[test]
    fn a_backward_page_keeps_the_newest_edit_not_the_last_one_seen() {
        let ix = index();
        let original = Indexable { edit_id: None, ..edit_of("$o", "$o", "@a:x", "original wording", 1000) };
        let batch = edits_batch(
            vec![original],
            vec![
                edit_of("$o", "$e2", "@a:x", "final wording", 3000),
                edit_of("$o", "$e1", "@a:x", "obsolete wording", 2000),
            ],
        );
        write_batch_ok(&ix, "!r:x", &batch);
        assert_eq!(body_of(&ix, "$o"), "final wording");
        let hit = ix.search("final wording", "", 10, 0).unwrap().remove(0);
        assert_eq!(hit.edit_id, "$e2", "the shown revision id must reach the result");
        let before = ix.conn.total_changes();
        write_batch_ok(&ix, "!r:x", &batch);
        assert_eq!(ix.conn.total_changes(), before, "a repeat sweep wrote again");
        let ts: i64 = ix.conn
            .query_row("SELECT ts FROM messages WHERE event_id = '$o'", [], |r| r.get(0))
            .unwrap();
        assert_eq!(ts, 1000, "search order must stay on the original's time");
    }

    #[test]
    fn a_stale_sweep_cannot_restore_an_older_edit() {
        let ix = index();
        ix.upsert("$o", "!r:x", "@a:x", "Ann", "original wording", "m.text", 1000).unwrap();
        write_batch_ok(&ix, "!r:x", &edits_batch(vec![], vec![edit_of("$o", "$e2", "@a:x", "final wording", 3000)]));
        assert_eq!(
            write_batch_ok(&ix, "!r:x", &edits_batch(vec![], vec![edit_of("$o", "$e1", "@a:x", "obsolete wording", 2000)])),
            0
        );
        assert_eq!(body_of(&ix, "$o"), "final wording");
    }

    #[test]
    fn equal_edit_times_go_to_the_greatest_event_id_in_either_order() {
        for reversed in [false, true] {
            let ix = index();
            ix.upsert("$o", "!r:x", "@a:x", "Ann", "original wording", "m.text", 1000).unwrap();
            let mut edits = vec![
                edit_of("$o", "$b", "@a:x", "bee wording", 2000),
                edit_of("$o", "$a", "@a:x", "ay wording", 2000),
            ];
            if reversed {
                edits.reverse();
            }
            write_batch_ok(&ix, "!r:x", &edits_batch(vec![], edits));
            assert_eq!(body_of(&ix, "$o"), "bee wording", "reversed={reversed}");
        }
    }

    #[test]
    fn redacting_the_winning_edit_falls_back_to_the_previous_valid_one() {
        let ix = index();
        let original = Indexable { edit_id: None, ..edit_of("$o", "$o", "@a:x", "original wording", 1000) };
        let batch = edits_batch(
            vec![original],
            vec![
                edit_of("$o", "$e1", "@a:x", "earlier wording", 2000),
                edit_of("$o", "$e2", "@a:x", "regretted wording", 3000),
            ],
        );
        write_batch_ok(&ix, "!r:x", &batch);
        ix.remove_event("$e2").unwrap();
        write_batch_ok(&ix, "!r:x", &batch);
        assert_eq!(body_of(&ix, "$o"), "earlier wording");
        assert!(ix.search("regretted", "", 10, 0).unwrap().is_empty());
    }

    #[test]
    fn an_edit_sent_in_another_room_leaves_the_original_alone() {
        let ix = index();
        ix.upsert("$o", "!a:x", "@a:x", "Ann", "original wording", "m.text", 1000).unwrap();
        write_batch_ok(&ix, "!b:x", &edits_batch(vec![], vec![edit_of("$o", "$e", "@a:x", "cross room wording", 2000)]));
        assert_eq!(body_of(&ix, "$o"), "original wording");
        let room: String = ix.conn
            .query_row("SELECT room_id FROM messages WHERE event_id = '$o'", [], |r| r.get(0))
            .unwrap();
        assert_eq!(room, "!a:x");
    }

    #[test]
    fn a_replacement_without_new_content_or_a_state_event_is_not_indexable() {
        let no_new_content = serde_json::json!({
            "type": "m.room.message", "event_id": "$e", "sender": "@a:x", "origin_server_ts": 2,
            "content": {"msgtype": "m.text", "body": "* fallback wording",
                        "m.relates_to": {"rel_type": "m.replace", "event_id": "$o"}}
        });
        assert!(indexable_from(&no_new_content).is_none());
        let state = serde_json::json!({
            "type": "m.room.message", "event_id": "$s", "sender": "@a:x", "origin_server_ts": 2,
            "state_key": "", "content": {"msgtype": "m.text", "body": "state wording"}
        });
        assert!(indexable_from(&state).is_none());
    }

    #[test]
    fn an_edit_may_change_the_msgtype() {
        let ix = index();
        ix.upsert("$o", "!r:x", "@a:x", "Ann", "waves", "m.text", 1000).unwrap();
        let edit = indexable_from(&serde_json::json!({
            "type": "m.room.message", "event_id": "$e", "sender": "@a:x", "origin_server_ts": 2000,
            "content": {"msgtype": "m.emote", "body": "* waves hello",
                        "m.new_content": {"msgtype": "m.emote", "body": "waves hello"},
                        "m.relates_to": {"rel_type": "m.replace", "event_id": "$o"}}
        }))
        .unwrap();
        assert_eq!(write_batch_ok(&ix, "!r:x", &edits_batch(vec![], vec![edit])), 1);
        let hit = ix.search("waves hello", "", 10, 0).unwrap().remove(0);
        assert_eq!(hit.msgtype, "m.emote");
    }

    #[test]
    fn theSweepWindowMovesOnAndCoversEveryRoom() {
        let rooms: Vec<usize> = (0..100).collect();
        assert_eq!(sweep_window(rooms.clone(), 0, 40).len(), 40);
        assert_eq!(sweep_window(rooms.clone(), 0, 40)[0], 0);
        assert_eq!(sweep_window(rooms.clone(), 40, 40)[0], 40);
        let mut seen = std::collections::HashSet::new();
        let mut start = 0;
        for _ in 0..3 {
            let w = sweep_window(rooms.clone(), start, 40);
            start += w.len();
            seen.extend(w);
        }
        assert_eq!(seen.len(), 100);
        assert_eq!(sweep_window(rooms.clone(), 90, 40)[10], 0);
        set_sweep_cursor("@a:x", 40);
        assert_eq!(sweep_cursor("@a:x"), 40);
        assert_eq!(sweep_cursor("@b:x"), 0);
        set_sweep_cursor("@b:x", 7);
        assert_eq!(sweep_cursor("@a:x"), 40);
        assert_eq!(sweep_window(vec![1, 2, 3], 7, 40), vec![1, 2, 3]);
    }

    fn shared_index() -> std::sync::Arc<std::sync::Mutex<Option<SearchIndex>>> {
        std::sync::Arc::new(std::sync::Mutex::new(Some(SearchIndex::open_in_memory().unwrap())))
    }

    fn row(id: &str, body: &str) -> Indexable {
        Indexable {
            event_id: id.into(), sender: "@a:x".into(), body: body.into(),
            msgtype: "m.text".into(), ts: 1000, filename: None, edit_id: None,
        }
    }

    fn with_ix<T>(index: &std::sync::Arc<std::sync::Mutex<Option<SearchIndex>>>, f: impl FnOnce(&SearchIndex) -> T) -> T {
        f(index.lock().unwrap().as_ref().unwrap())
    }

    #[test]
    fn a_refused_row_write_fails_the_batch_and_a_retry_after_repair_indexes_it() {
        let index = shared_index();
        let generation = current_generation(&index);
        let batch = edits_batch(vec![row("$1", "needle one"), row("$2", "needle two")], vec![]);
        with_ix(&index, |ix| ix.conn.execute_batch("PRAGMA query_only = ON").unwrap());
        assert_eq!(write_locked(&index, generation, "!r:x", &batch), Written::Failed);
        with_ix(&index, |ix| ix.conn.execute_batch("PRAGMA query_only = OFF").unwrap());
        assert_eq!(with_ix(&index, |ix| ix.stats().unwrap().messages), 0);
        assert_eq!(write_locked(&index, generation, "!r:x", &batch), Written::Rows(2));
        assert_eq!(with_ix(&index, |ix| ix.search("needle", "", 10, 0).unwrap().len()), 2);
        assert_eq!(
            write_locked(&index, generation, "!r:x", &batch),
            Written::Rows(0),
            "a page of messages indexed already is a valid zero"
        );
    }

    #[test]
    fn a_refused_commit_fails_the_batch_rather_than_reporting_zero_rows() {
        use std::os::raw::{c_int, c_void};
        unsafe extern "C" fn refuse(_: *mut c_void) -> c_int {
            1
        }
        let index = shared_index();
        let generation = current_generation(&index);
        let batch = edits_batch(vec![row("$1", "needle one")], vec![]);
        with_ix(&index, |ix| unsafe {
            rusqlite::ffi::sqlite3_commit_hook(ix.conn.handle(), Some(refuse), std::ptr::null_mut());
        });
        assert_eq!(write_locked(&index, generation, "!r:x", &batch), Written::Failed);
        with_ix(&index, |ix| unsafe {
            rusqlite::ffi::sqlite3_commit_hook(ix.conn.handle(), None, std::ptr::null_mut());
        });
        assert_eq!(with_ix(&index, |ix| ix.stats().unwrap().messages), 0);
        assert_eq!(write_locked(&index, generation, "!r:x", &batch), Written::Rows(1));
    }

    #[test]
    fn a_refused_redaction_fails_the_batch_and_the_clear_still_wins() {
        let index = shared_index();
        let generation = current_generation(&index);
        assert_eq!(
            write_locked(&index, generation, "!r:x", &edits_batch(vec![row("$1", "needle")], vec![])),
            Written::Rows(1)
        );
        let mut redaction = edits_batch(vec![], vec![]);
        redaction.redactions = vec!["$1".into()];
        with_ix(&index, |ix| ix.conn.execute_batch("PRAGMA query_only = ON").unwrap());
        assert_eq!(write_locked(&index, generation, "!r:x", &redaction), Written::Failed);
        with_ix(&index, |ix| ix.conn.execute_batch("PRAGMA query_only = OFF").unwrap());
        assert_eq!(write_locked(&index, generation, "!r:x", &redaction), Written::Rows(0));
        assert!(with_ix(&index, |ix| ix.search("needle", "", 10, 0).unwrap().is_empty()));
        with_ix(&index, |ix| ix.clear().unwrap());
        assert_eq!(write_locked(&index, generation, "!r:x", &redaction), Written::Cleared);
    }
}

#[cfg(test)]
mod sqlcipher_spike {
    use super::*;
    use matrix_sdk::{SqliteStateStore, SqliteStoreConfig};
    use matrix_sdk_base::{StateStore, StateStoreDataKey, StateStoreDataValue};
    use std::fs;
    use std::path::{Path, PathBuf};
    use std::sync::atomic::{AtomicU64, Ordering};

    static NEXT: AtomicU64 = AtomicU64::new(0);

    // Keyed cases require the SQLCipher provider.
    fn enabled() -> bool {
        cfg!(feature = "sqlcipher")
    }

    fn scratch(tag: &str) -> PathBuf {
        let dir = std::env::temp_dir().join(format!(
            "lightning-sqlcipher-{tag}-{}-{}",
            std::process::id(),
            NEXT.fetch_add(1, Ordering::Relaxed)
        ));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).expect("scratch directory");
        dir
    }

    fn fixed_key(byte: u8) -> [u8; 32] {
        [byte; 32]
    }

    fn key_literal(key: &[u8; 32]) -> String {
        let hex: String = key.iter().map(|b| format!("{b:02x}")).collect();
        format!("x'{hex}'")
    }

    fn cipher_version(conn: &Connection) -> Option<String> {
        conn.query_row("PRAGMA cipher_version", [], |r| r.get::<_, String>(0))
            .optional()
            .expect("cipher_version query")
    }

    fn open_keyed(path: &Path, key: &[u8; 32]) -> Result<SearchIndex, String> {
        let conn = Connection::open(path).map_err(|e| e.to_string())?;
        conn.pragma_update(None, "key", key_literal(key))
            .map_err(|e| e.to_string())?;
        // The first schema read is where a wrong key or a plaintext file fails.
        conn.query_row("SELECT count(*) FROM sqlite_master", [], |r| r.get::<_, i64>(0))
            .map_err(|e| e.to_string())?;
        SearchIndex::from_connection(conn)
    }

    fn read(path: &Path) -> Vec<u8> {
        fs::read(path).unwrap_or_default()
    }

    fn contains(haystack: &[u8], needle: &[u8]) -> bool {
        haystack.windows(needle.len()).any(|window| window == needle)
    }

    #[test]
    fn sqlcipher_is_the_linked_sqlite_provider() {
        if !enabled() {
            return;
        }
        // cipher_provider exists only once a key has created the codec context.
        let conn = Connection::open_in_memory().unwrap();
        conn.pragma_update(None, "key", key_literal(&fixed_key(1))).unwrap();
        let version = cipher_version(&conn).expect("SQLCipher is not linked");
        assert!(version.starts_with("4."), "unexpected SQLCipher version {version}");
        let provider: String = conn
            .query_row("PRAGMA cipher_provider", [], |r| r.get(0))
            .expect("cipher_provider");
        assert_eq!(provider, "openssl");
        let sqlite: String = conn
            .query_row("SELECT sqlite_version()", [], |r| r.get(0))
            .unwrap();
        assert_eq!(sqlite, "3.53.4");
        let fts5: i64 = conn
            .query_row("SELECT sqlite_compileoption_used('ENABLE_FTS5')", [], |r| r.get(0))
            .unwrap();
        assert_eq!(fts5, 1, "the selected amalgamation has no FTS5");
    }

    #[tokio::test]
    async fn an_existing_plain_sdk_database_still_opens_unkeyed() {
        let dir = scratch("plain-sdk");
        let path = dir.join("matrix-sdk-state.sqlite3");
        let config = SqliteStoreConfig::new(&dir);
        {
            let store = SqliteStateStore::open_with_config(&config).await.unwrap();
            store
                .set_kv_data(
                    StateStoreDataKey::OneTimeKeyAlreadyUploaded,
                    StateStoreDataValue::OneTimeKeyAlreadyUploaded,
                )
                .await
                .unwrap();
        }
        assert!(read(&path).starts_with(b"SQLite format 3\0"));
        let store = SqliteStateStore::open_with_config(&config).await.unwrap();
        let value = store
            .get_kv_data(StateStoreDataKey::OneTimeKeyAlreadyUploaded)
            .await
            .unwrap();
        assert!(matches!(value, Some(StateStoreDataValue::OneTimeKeyAlreadyUploaded)));
        drop(store);
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn a_plain_search_index_still_opens_unkeyed() {
        let dir = scratch("plain-index");
        {
            let ix = SearchIndex::open_in(&dir).expect("plain index");
            ix.upsert("$1", "!r:x", "@a:x", "Ann", "hello world", "m.text", 1000).unwrap();
        }
        assert!(read(&dir.join(INDEX_FILE)).starts_with(b"SQLite format 3\0"));
        let ix = SearchIndex::open_in(&dir).expect("reopen plain index");
        assert_eq!(ix.search("hello", "", 10, 0).unwrap().len(), 1);
        drop(ix);
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn a_key_cannot_convert_an_existing_plain_database_in_place() {
        if !enabled() {
            return;
        }
        let dir = scratch("plain-reject");
        let path = dir.join("state.sqlite3");
        {
            let conn = Connection::open(&path).unwrap();
            conn.execute_batch("CREATE TABLE t(v TEXT); INSERT INTO t VALUES('original');")
                .unwrap();
        }
        let before = read(&path);
        let conn = Connection::open(&path).unwrap();
        conn.pragma_update(None, "key", key_literal(&fixed_key(7))).unwrap();
        assert!(
            conn.query_row("SELECT v FROM t", [], |r| r.get::<_, String>(0)).is_err(),
            "a plaintext database accepted a SQLCipher key"
        );
        drop(conn);
        assert_eq!(read(&path), before, "a failed keyed open changed the plaintext database");
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn a_keyed_index_runs_the_trigram_schema_and_refuses_the_wrong_key() {
        if !enabled() {
            return;
        }
        let dir = scratch("keyed");
        let path = dir.join(INDEX_FILE);
        let secret = fixed_key(0x42);
        let marker = "SQLCIPHER-SPIKE-PLAINTEXT-MARKER-4c1f";
        let wal = dir.join(format!("{INDEX_FILE}-wal"));
        let mut during = Vec::new();
        {
            let ix = open_keyed(&path, &secret).expect("keyed open");
            let journal: String =
                ix.conn.query_row("PRAGMA journal_mode", [], |r| r.get(0)).unwrap();
            assert_eq!(journal.to_ascii_lowercase(), "wal");
            let body = format!("这是一个测试消息 quick brown {marker}");
            ix.upsert("$1", "!r:x", "@a:x", "Ann", &body, "m.text", 1000).unwrap();
            ix.upsert("$2", "!r:x", "@a:x", "Ann", "rinse and repeat", "m.text", 2000).unwrap();
            assert_eq!(ix.search("一个测", "", 10, 0).unwrap().len(), 1);
            assert_eq!(ix.search("quick", "", 10, 0).unwrap().len(), 1);
            ix.remove_event("$2").unwrap();
            assert!(ix.search("rinse", "", 10, 0).unwrap().is_empty());
            assert!(ix.redacted_among(&["$2".to_string()]).unwrap().contains("$2"));
            during.push(read(&path));
            during.push(read(&wal));
        }
        for file in &during {
            assert!(
                !file.starts_with(b"SQLite format 3\0"),
                "keyed database kept a plaintext SQLite header"
            );
            assert!(
                !contains(file, marker.as_bytes()),
                "plaintext message body found in the keyed database or WAL"
            );
        }
        assert!(!read(&path).starts_with(b"SQLite format 3\0"));
        {
            let ix = open_keyed(&path, &secret).expect("reopen with the correct key");
            assert_eq!(ix.search("quick", "", 10, 0).unwrap().len(), 1);
            assert_eq!(ix.room_count("!r:x").unwrap(), 1);
        }
        let before = read(&path);
        assert!(
            open_keyed(&path, &fixed_key(0x43)).is_err(),
            "a wrong key opened the keyed index"
        );
        assert_eq!(read(&path), before, "a wrong-key open modified the keyed index");
        let _ = fs::remove_dir_all(&dir);
    }
}

#[cfg(test)]
mod search_key_tests {
    use super::*;
    use std::path::{Path, PathBuf};
    use std::sync::atomic::{AtomicUsize, Ordering};

    fn enabled() -> bool {
        cfg!(feature = "sqlcipher")
    }

    fn key(byte: u8) -> SearchKey {
        SearchKey([byte; SEARCH_KEY_BYTES])
    }

    fn scratch(tag: &str) -> PathBuf {
        static NEXT: AtomicUsize = AtomicUsize::new(0);
        let dir = std::env::temp_dir().join(format!(
            "lightning-search-key-{tag}-{}-{}",
            std::process::id(),
            NEXT.fetch_add(1, Ordering::Relaxed)
        ));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        dir
    }

    fn search_files(dir: &Path) -> Vec<Vec<u8>> {
        [INDEX_FILE, REBUILD_FILE, BACKUP_FILE]
            .into_iter()
            .flat_map(|name| ["", "-wal", "-shm", "-journal"].into_iter()
                .map(move |suffix| dir.join(format!("{name}{suffix}"))))
            .filter_map(|path| std::fs::read(path).ok())
            .collect()
    }


    fn contains(haystack: &[u8], needle: &[u8]) -> bool {
        haystack.windows(needle.len()).any(|window| window == needle)
    }

    fn add(ix: &SearchIndex, id: &str, body: &str) {
        ix.upsert(id, "!r:x", "@a:x", "Ann", body, "m.text", 1000).unwrap();
    }

    fn status(dir: &Path) -> String {
        std::fs::read_to_string(dir.join(REBUILD_STATUS_FILE)).unwrap_or_default()
    }

    static CONVERSION_LOCK: std::sync::Mutex<()> = std::sync::Mutex::new(());

    struct ResetFailpoint;

    impl Drop for ResetFailpoint {
        fn drop(&mut self) {
            set_rebuild_failpoint(0);
        }
    }

    #[test]
    fn the_runtime_provider_check_rejects_a_keyed_open_without_sqlcipher() {
        let dir = scratch("capability");
        let result = SearchIndex::open_with(&dir, &SearchAccess::Keyed(key(9)), true);
        if enabled() {
            let ix = result.expect("the default build must provide SQLCipher");
            assert!(ix.protected());
        } else {
            assert!(result.is_err(), "a build without SQLCipher opened a keyed index");
            assert!(
                !is_plaintext_sqlite(&dir.join(INDEX_FILE)).unwrap(),
                "the refused keyed open left a plaintext index"
            );
        }
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn a_keyed_index_round_trips_unicode_and_redaction_across_reopen() {
        if !enabled() {
            return;
        }
        let dir = scratch("roundtrip");
        let id = "$late-redacted";
        {
            let ix = SearchIndex::open_with(&dir, &SearchAccess::Keyed(key(0x42)), true).unwrap();
            assert!(ix.protected());
            add(&ix, "$unicode", "这是一个测试消息 quick brown fox");
            add(&ix, id, "secret before redaction");
            assert_eq!(ix.search("一个测", "", 10, 0).unwrap().len(), 1);
            assert_eq!(ix.search("quick", "", 10, 0).unwrap().len(), 1);
            ix.remove_event(id).unwrap();
            assert!(ix.search("secret", "", 10, 0).unwrap().is_empty());
        }
        let ix = SearchIndex::open_with(&dir, &SearchAccess::Keyed(key(0x42)), true).unwrap();
        assert_eq!(ix.search("quick", "", 10, 0).unwrap().len(), 1);
        assert!(ix.search("secret", "", 10, 0).unwrap().is_empty());
        assert!(ix.redacted_among(&[id.to_owned()]).unwrap().contains(id));
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn keyed_results_match_the_plaintext_index_on_identical_data() {
        if !enabled() {
            return;
        }
        let plain_dir = scratch("parity-plain");
        let keyed_dir = scratch("parity-keyed");
        let plain = SearchIndex::open_in(&plain_dir).unwrap();
        let keyed = SearchIndex::open_with(&keyed_dir, &SearchAccess::Keyed(key(0x31)), true).unwrap();
        let rows = [
            ("$1", "!a:x", "the quick brown fox", 1000),
            ("$2", "!a:x", "这是一个测试消息", 2000),
            ("$3", "!b:x", "Köln im Sommer", 3000),
            ("$4", "!b:x", "regrettable wording", 4000),
        ];
        for (id, room, body, ts) in rows {
            for ix in [&plain, &keyed] {
                ix.upsert(id, room, "@a:x", "Ann", body, "m.text", ts).unwrap();
            }
        }
        for ix in [&plain, &keyed] {
            ix.remove_event("$4").unwrap();
            ix.upsert("$5", "!b:x", "@a:x", "Ann", "quick again", "m.text", 5000).unwrap();
        }
        for query in ["quick", "一个测", "koln", "regrettable"] {
            let a: Vec<String> = plain
                .search(query, "", 10, 0)
                .unwrap()
                .into_iter()
                .map(|hit| hit.event_id)
                .collect();
            let b: Vec<String> = keyed
                .search(query, "", 10, 0)
                .unwrap()
                .into_iter()
                .map(|hit| hit.event_id)
                .collect();
            assert_eq!(a, b, "keyed search differs from plaintext for {query}");
        }
        assert_eq!(plain.stats().unwrap().messages, keyed.stats().unwrap().messages);
        let _ = std::fs::remove_dir_all(&plain_dir);
        let _ = std::fs::remove_dir_all(&keyed_dir);
    }

    #[test]
    fn a_late_index_write_cannot_revive_a_redacted_message() {
        if !enabled() {
            return;
        }
        let dir = scratch("late-redaction");
        let ix = SearchIndex::open_with(&dir, &SearchAccess::Keyed(key(0x44)), true).unwrap();
        let id = "$stale";
        add(&ix, id, "regrettable wording");
        ix.remove_event(id).unwrap();
        let batch = RoomBatch {
            ordinary: vec![Indexable {
                event_id: id.to_owned(),
                sender: "@a:x".to_owned(),
                body: "regrettable wording".to_owned(),
                msgtype: "m.text".to_owned(),
                ts: 1000,
                filename: None,
                edit_id: None,
            }],
            edits: vec![],
            names: Default::default(),
            undecryptable: vec![],
            redactions: vec![],
        };
        assert_eq!(write_batch(&ix, "!r:x", &batch).unwrap(), 0);
        assert!(ix.search("regrettable", "", 10, 0).unwrap().is_empty());
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn a_wrong_or_missing_key_never_opens_or_rewrites_the_encrypted_index() {
        if !enabled() {
            return;
        }
        let dir = scratch("wrong-key");
        {
            let ix = SearchIndex::open_with(&dir, &SearchAccess::Keyed(key(0x51)), true).unwrap();
            add(&ix, "$1", "keyed only");
        }
        let before = std::fs::read(dir.join(INDEX_FILE)).unwrap();
        let wrong = SearchIndex::open_with(&dir, &SearchAccess::Keyed(key(0x52)), true);
        assert!(wrong.is_err(), "a wrong key opened the encrypted index");
        assert_eq!(std::fs::read(dir.join(INDEX_FILE)).unwrap(), before);
        let plain = SearchIndex::open_with(&dir, &SearchAccess::Plain, false);
        assert!(plain.is_err(), "a keyless open accepted an encrypted index");
        assert_eq!(std::fs::read(dir.join(INDEX_FILE)).unwrap(), before);
        assert!(SearchIndex::open_with(&dir, &SearchAccess::Locked, false).is_err());
        assert_eq!(std::fs::read(dir.join(INDEX_FILE)).unwrap(), before);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn a_protected_account_without_its_key_creates_no_plaintext_index() {
        let dir = scratch("locked-empty");
        assert!(SearchIndex::open_with(&dir, &SearchAccess::Locked, false).is_err());
        assert!(!dir.join(INDEX_FILE).exists(), "a locked search created an index");
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn a_plaintext_index_is_a_disposable_projection_not_a_fallback() {
        if !enabled() {
            return;
        }
        let _guard = CONVERSION_LOCK.lock().unwrap();
        let dir = scratch("replacement");
        let sentinel = b"SEARCH-PLAINTEXT-SENTINEL-4c1f";
        {
            let ix = SearchIndex::open_in(&dir).unwrap();
            assert!(!ix.protected());
            add(&ix, "$old", "SEARCH-PLAINTEXT-SENTINEL-4c1f old wording");
        }
        assert!(
            search_files(&dir).iter().any(|file| contains(file, sentinel)),
            "the plaintext control does not expose its sentinel"
        );
        let durable = dir.join("matrix-sdk-state.sqlite3");
        std::fs::write(&durable, b"authoritative store bytes").unwrap();

        let ix = SearchIndex::open_with(&dir, &SearchAccess::Keyed(key(0x61)), true).unwrap();
        assert!(ix.protected());
        assert!(ix.rebuilt(), "the plaintext index was not replaced");
        assert_eq!(ix.stats().unwrap().messages, 1);
        assert_eq!(ix.search("wording", "", 10, 0).unwrap().len(), 1);
        drop(ix);

        assert_eq!(std::fs::read(&durable).unwrap(), b"authoritative store bytes");
        for file in search_files(&dir) {
            assert!(!file.starts_with(SQLITE_HEADER), "replacement is plaintext SQLite");
            assert!(!contains(&file, sentinel), "old plaintext survived in the keyed index");
        }
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn store_at_rest_cleanup_removes_every_plaintext_sidecar() {
        let dir = scratch("cleanup-sidecars");
        let path = dir.join(INDEX_FILE);
        for suffix in ["", "-wal", "-shm", "-journal"] {
            std::fs::write(dir.join(format!("{INDEX_FILE}{suffix}")), b"plaintext sidecar")
                .unwrap();
        }
        remove_db_files(&path).expect("the disposable index cleanup runs");
        for suffix in ["", "-wal", "-shm", "-journal"] {
            assert!(
                !dir.join(format!("{INDEX_FILE}{suffix}")).exists(),
                "the plaintext sidecar {suffix:?} survived the cleanup"
            );
        }
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn store_at_rest_removes_a_stray_plaintext_journal() {
        if !enabled() {
            return;
        }
        let dir = scratch("stray-journal");
        {
            let ix = SearchIndex::open_in(&dir).unwrap();
            add(&ix, "$old", "plaintext body replaced by the keyed index");
        }
        let sentinel = b"SEARCH-PLAINTEXT-JOURNAL-SENTINEL-8d2a";
        let journal = dir.join(format!("{INDEX_FILE}-journal"));
        std::fs::write(&journal, sentinel).unwrap();
        assert!(
            search_files(&dir).iter().any(|file| contains(file, sentinel)),
            "the plaintext journal control does not expose its sentinel"
        );

        let ix = SearchIndex::open_with(&dir, &SearchAccess::Keyed(key(0x81)), true).unwrap();
        add(&ix, "$new", "keyed body");
        drop(ix);

        assert!(!journal.exists(), "a stray plaintext journal survived the keyed replacement");
        assert!(
            !search_files(&dir).iter().any(|file| contains(file, sentinel)),
            "plaintext from the old journal survived in the keyed index"
        );
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn a_plaintext_index_survives_while_its_key_is_unavailable() {
        let dir = scratch("preserve-plain");
        {
            let ix = SearchIndex::open_in(&dir).unwrap();
            add(&ix, "$old", "keep this plaintext only while locked");
        }
        let before = std::fs::read(dir.join(INDEX_FILE)).unwrap();
        assert!(SearchIndex::open_with(&dir, &SearchAccess::Locked, false).is_err());
        assert_eq!(std::fs::read(dir.join(INDEX_FILE)).unwrap(), before);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn a_missing_sdk_source_preserves_the_plaintext_projection() {
        if !enabled() {
            return;
        }
        let _guard = CONVERSION_LOCK.lock().unwrap();
        let dir = scratch("pending-source");
        let sentinel = b"PENDING-SOURCE-SENTINEL-8d2a";
        {
            let ix = SearchIndex::open_in(&dir).unwrap();
            add(&ix, "$old", "PENDING-SOURCE-SENTINEL-8d2a old wording");
        }
        let before = std::fs::read(dir.join(INDEX_FILE)).unwrap();
        let err = SearchIndex::open_with(&dir, &SearchAccess::Keyed(key(0x81)), false)
            .err()
            .expect("a pending rebuild must not open");
        assert!(err.contains("source"), "unexpected error: {err}");
        assert_eq!(std::fs::read(dir.join(INDEX_FILE)).unwrap(), before,
                   "a pending rebuild changed the plaintext index");
        assert!(status(&dir).contains("pending_source"), "status: {}", status(&dir));

        let ix = SearchIndex::open_with(&dir, &SearchAccess::Keyed(key(0x81)), true).unwrap();
        assert!(ix.rebuilt());
        assert_eq!(ix.search("wording", "", 10, 0).unwrap().len(), 1);
        assert!(status(&dir).contains("ready"), "status: {}", status(&dir));
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn a_staged_conversion_retains_results_coverage_and_redactions() {
        if !enabled() {
            return;
        }
        let _guard = CONVERSION_LOCK.lock().unwrap();
        let dir = scratch("staged-conversion");
        let coverage = dir.join("lightning-index-all.json");
        std::fs::write(&coverage, b"coverage-and-progress").unwrap();
        let durable = dir.join("matrix-sdk-state.sqlite3");
        std::fs::write(&durable, b"authoritative store bytes").unwrap();
        {
            let ix = SearchIndex::open_in(&dir).unwrap();
            add(&ix, "$keep", "这是一个测试消息 quick brown fox");
            add(&ix, "$gone", "regrettable wording");
            ix.remove_event("$gone").unwrap();
        }
        let ix = SearchIndex::open_with(&dir, &SearchAccess::Keyed(key(0x82)), true).unwrap();
        assert!(ix.rebuilt());
        assert_eq!(ix.search("一个测", "", 10, 0).unwrap().len(), 1);
        assert_eq!(ix.search("quick", "", 10, 0).unwrap().len(), 1);
        assert!(ix.search("regrettable", "", 10, 0).unwrap().is_empty());
        assert!(ix.redacted_among(&["$gone".to_owned()]).unwrap().contains("$gone"));
        assert_eq!(ix.stats().unwrap().messages, 1);
        drop(ix);
        assert_eq!(std::fs::read(&coverage).unwrap(), b"coverage-and-progress");
        assert_eq!(std::fs::read(&durable).unwrap(), b"authoritative store bytes");
        for file in search_files(&dir) {
            assert!(!file.starts_with(SQLITE_HEADER), "converted index is plaintext");
            assert!(!contains(&file, b"regrettable"), "redacted wording survived the rebuild");
        }
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn a_rebuild_failure_before_activation_preserves_the_old_projection() {
        if !enabled() {
            return;
        }
        let _guard = CONVERSION_LOCK.lock().unwrap();
        let _reset = ResetFailpoint;
        let dir = scratch("failed-before-activation");
        {
            let ix = SearchIndex::open_in(&dir).unwrap();
            add(&ix, "$old", "plaintext body that must survive the failure");
        }
        let before = std::fs::read(dir.join(INDEX_FILE)).unwrap();
        set_rebuild_failpoint(FAIL_BEFORE_ACTIVATION);
        let err = SearchIndex::open_with(&dir, &SearchAccess::Keyed(key(0x83)), true)
            .err()
            .expect("a failed rebuild must not open");
        assert!(err.contains("before activation"), "unexpected error: {err}");
        assert_eq!(std::fs::read(dir.join(INDEX_FILE)).unwrap(), before,
                   "the failed rebuild changed the old index");
        assert!(status(&dir).contains("failed"), "status: {}", status(&dir));
        assert!(dir.join(REBUILD_STATUS_FILE).exists());
        assert!(!dir.join(REBUILD_FILE).exists(), "a failed rebuild left staging behind");

        set_rebuild_failpoint(0);
        let ix = SearchIndex::open_with(&dir, &SearchAccess::Keyed(key(0x83)), true).unwrap();
        assert!(ix.rebuilt());
        assert_eq!(ix.search("survive", "", 10, 0).unwrap().len(), 1);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn an_activation_interruption_restores_the_old_projection() {
        if !enabled() {
            return;
        }
        let _guard = CONVERSION_LOCK.lock().unwrap();
        let _reset = ResetFailpoint;
        for point in [FAIL_AFTER_BACKUP, FAIL_AFTER_ACTIVATION] {
            let dir = scratch("activation-interrupted");
            {
                let ix = SearchIndex::open_in(&dir).unwrap();
                add(&ix, "$old", "plaintext after an activation interruption");
            }
            let before = std::fs::read(dir.join(INDEX_FILE)).unwrap();
            set_rebuild_failpoint(point);
            let err = SearchIndex::open_with(&dir, &SearchAccess::Keyed(key(0x84)), true)
                .err()
                .expect("an interrupted activation must not open");
            assert!(err.contains("after"), "unexpected error: {err}");
            assert_eq!(std::fs::read(dir.join(INDEX_FILE)).unwrap(), before,
                       "the old index was not restored");
            assert!(is_plaintext_sqlite(&dir.join(INDEX_FILE)).unwrap());
            set_rebuild_failpoint(0);
            let ix = SearchIndex::open_with(&dir, &SearchAccess::Keyed(key(0x84)), true).unwrap();
            assert!(ix.rebuilt());
            assert_eq!(ix.search("interruption", "", 10, 0).unwrap().len(), 1);
            let _ = std::fs::remove_dir_all(&dir);
        }
    }

    #[test]
    fn a_process_stop_during_rebuild_reopens_and_converts_the_old_rows() {
        if !enabled() {
            return;
        }
        let _guard = CONVERSION_LOCK.lock().unwrap();
        let _reset = ResetFailpoint;
        let dir = scratch("interrupted-boundary");
        let sentinel = b"INTERRUPTED-BOUNDARY-SENTINEL-2f4c";
        {
            let ix = SearchIndex::open_in(&dir).unwrap();
            add(&ix, "$old", "INTERRUPTED-BOUNDARY-SENTINEL-2f4c old wording");
        }
        let before = std::fs::read(dir.join(INDEX_FILE)).unwrap();
        set_rebuild_failpoint(FAIL_LEAVE_STAGING);
        let err = SearchIndex::open_with(&dir, &SearchAccess::Keyed(key(0x85)), true)
            .err()
            .expect("an interrupted rebuild must not open");
        assert!(err.contains("interrupted"), "unexpected error: {err}");
        assert_eq!(std::fs::read(dir.join(INDEX_FILE)).unwrap(), before,
                   "the interrupted rebuild changed the old index");
        assert!(dir.join(REBUILD_FILE).exists(), "the simulation left no staging file");
        assert!(status(&dir).contains("rebuilding"), "status: {}", status(&dir));
        assert!(SearchIndex::open_with(&dir, &SearchAccess::Locked, false).is_err());
        assert!(!dir.join(REBUILD_FILE).exists(), "a restart left staging behind");
        assert!(status(&dir).contains("failed"), "status: {}", status(&dir));
        assert_eq!(read_rebuild_status(&dir), Some(RebuildState::Failed));
        assert!(!status(&dir).contains("ready"), "status: {}", status(&dir));
        set_rebuild_failpoint(0);
        let ix = SearchIndex::open_with(&dir, &SearchAccess::Keyed(key(0x85)), true).unwrap();
        assert!(ix.rebuilt());
        assert_eq!(ix.search("wording", "", 10, 0).unwrap().len(), 1);
        drop(ix);
        assert!(status(&dir).contains("ready"), "status: {}", status(&dir));
        for file in search_files(&dir) {
            assert!(!contains(&file, sentinel), "old plaintext survived the recovered rebuild");
            assert!(!file.starts_with(SQLITE_HEADER));
        }
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn an_interrupted_restore_keeps_the_backup_main_until_sidecars_are_restored() {
        let dir = scratch("restore-order");
        let main = dir.join(INDEX_FILE);
        let backup = dir.join(BACKUP_FILE);
        std::fs::write(&backup, b"old main").unwrap();
        std::fs::write(sibling(&backup, "-wal"), b"old wal").unwrap();
        std::fs::create_dir(sibling(&main, "-wal")).unwrap();
        assert!(restore_db_files(&backup, &main).is_err());
        assert!(backup.exists());
        assert!(!main.exists());
        std::fs::remove_dir(sibling(&main, "-wal")).unwrap();
        recover_interrupted_rebuild(&dir).unwrap();
        assert_eq!(std::fs::read(&main).unwrap(), b"old main");
        assert_eq!(std::fs::read(sibling(&main, "-wal")).unwrap(), b"old wal");
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn a_locked_restart_does_not_report_an_abandoned_rebuild_as_running() {
        let dir = scratch("locked-stale-rebuild");
        write_rebuild_status(&dir, RebuildState::Rebuilding, 0, 0).unwrap();
        assert!(SearchIndex::open_with(&dir, &SearchAccess::Locked, false).is_err());
        assert_eq!(read_rebuild_status(&dir), Some(RebuildState::Failed));
        assert!(!dir.join(INDEX_FILE).exists());
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn a_rebuild_cannot_start_without_persisting_its_status() {
        let _guard = CONVERSION_LOCK.lock().unwrap();
        let dir = scratch("status-write-failure");
        {
            let ix = SearchIndex::open_in(&dir).unwrap();
            add(&ix, "$old", "keep this old projection");
        }
        let before = std::fs::read(dir.join(INDEX_FILE)).unwrap();
        let tmp = dir.join(format!("{REBUILD_STATUS_FILE}.tmp"));
        std::fs::create_dir(&tmp).unwrap();
        let err = SearchIndex::open_with(&dir, &SearchAccess::Keyed(key(0x87)), true)
            .err().expect("a rebuild with an unwritable status must not start");
        assert!(err.contains("cannot write search rebuild status"), "{err}");
        assert_eq!(std::fs::read(dir.join(INDEX_FILE)).unwrap(), before);
        assert!(!dir.join(REBUILD_FILE).exists());
        assert!(!dir.join(BACKUP_FILE).exists());
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn keyed_reopen_cannot_report_ready_with_an_unremovable_plaintext_backup() {
        if !enabled() {
            return;
        }
        let dir = scratch("backup-cleanup");
        {
            let ix = SearchIndex::open_with(&dir, &SearchAccess::Keyed(key(0x86)), true).unwrap();
            add(&ix, "$keep", "a completed encrypted index");
        }
        let backup = dir.join(BACKUP_FILE);
        std::fs::create_dir(&backup).unwrap();
        assert!(SearchIndex::open_with(&dir, &SearchAccess::Keyed(key(0x86)), true).is_err());
        std::fs::remove_dir(&backup).unwrap();
        let ix = SearchIndex::open_with(&dir, &SearchAccess::Keyed(key(0x86)), true).unwrap();
        assert_eq!(ix.search("completed", "", 10, 0).unwrap().len(), 1);
        drop(ix);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn a_locked_reopen_removes_the_plaintext_backup_of_an_encrypted_index() {
        if !enabled() {
            return;
        }
        let dir = scratch("locked-backup-cleanup");
        {
            let ix = SearchIndex::open_with(&dir, &SearchAccess::Keyed(key(0x88)), true).unwrap();
            add(&ix, "$keep", "a completed encrypted index");
        }
        let main = dir.join(INDEX_FILE);
        let before = std::fs::read(&main).unwrap();
        let backup = dir.join(BACKUP_FILE);
        std::fs::write(&backup, b"SQLite format 3\0plaintext sentinel").unwrap();
        write_rebuild_status(&dir, RebuildState::Rebuilding, 0, 0).unwrap();
        assert!(SearchIndex::open_with(&dir, &SearchAccess::Locked, false).is_err());
        assert!(!backup.exists(), "the plaintext backup survived a locked reopen");
        assert_eq!(std::fs::read(&main).unwrap(), before);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn a_stale_rebuilding_status_becomes_ready_when_the_keyed_index_opens() {
        if !enabled() {
            return;
        }
        let dir = scratch("stale-rebuilding");
        {
            let ix = SearchIndex::open_with(&dir, &SearchAccess::Keyed(key(0x86)), true).unwrap();
            add(&ix, "$keep", "a completed encrypted index");
        }
        write_rebuild_status(&dir, RebuildState::Rebuilding, 0, 0).unwrap();
        assert_eq!(read_rebuild_status(&dir), Some(RebuildState::Rebuilding));
        {
            let ix = SearchIndex::open_with(&dir, &SearchAccess::Keyed(key(0x86)), true).unwrap();
            assert!(!ix.rebuilt(), "an existing keyed index must not be rebuilt again");
            assert_eq!(ix.search("completed", "", 10, 0).unwrap().len(), 1);
        }
        assert_eq!(read_rebuild_status(&dir), Some(RebuildState::Ready));
        let _ = std::fs::remove_dir_all(&dir);
    }
}
