//! An idle sync saves the same sync/next-batch token again; that must not
//! append frames to the store WALs.

use std::{
    fs,
    path::{Path, PathBuf},
};

use matrix_sdk::{SqliteCryptoStore, SqliteStateStore};
use matrix_sdk_base::{
    StateChanges, StateStore, StateStoreDataKey, StateStoreDataValue,
    crypto::store::{CryptoStore, types::Changes},
};

fn store_dir(tag: &str) -> PathBuf {
    let dir =
        std::env::temp_dir().join(format!("lightning-idle-wal-{tag}-{}", std::process::id()));
    let _ = fs::remove_dir_all(&dir);
    fs::create_dir_all(&dir).unwrap();
    dir
}

fn wal_len(dir: &Path, database: &str) -> u64 {
    fs::metadata(dir.join(format!("{database}-wal"))).map(|meta| meta.len()).unwrap_or(0)
}

#[tokio::test]
async fn state_store_identical_sync_token_save_does_not_grow_wal() {
    let dir = store_dir("state");
    let store = SqliteStateStore::open(&dir, None).await.expect("state store opens");

    let mut changes = StateChanges::default();
    changes.sync_token = Some("idle-token-1".to_owned());
    store.save_changes(&changes).await.unwrap();
    let before = wal_len(&dir, "matrix-sdk-state.sqlite3");
    assert!(before > 0, "the first token save left nothing in the WAL");

    for _ in 0..4 {
        store.save_changes(&changes).await.unwrap();
    }
    assert_eq!(
        wal_len(&dir, "matrix-sdk-state.sqlite3"),
        before,
        "re-saving the unchanged sync token appended to the WAL",
    );

    let mut changed = StateChanges::default();
    changed.sync_token = Some("idle-token-2".to_owned());
    store.save_changes(&changed).await.unwrap();
    let stored = store.get_kv_data(StateStoreDataKey::SyncToken).await.unwrap();
    assert!(
        matches!(stored, Some(StateStoreDataValue::SyncToken(ref token)) if token.as_str() == "idle-token-2"),
        "a changed sync token was not stored: {stored:?}",
    );
    assert!(
        wal_len(&dir, "matrix-sdk-state.sqlite3") > before,
        "a changed sync token did not reach the WAL",
    );

    store.close().await.unwrap();
    drop(store);
    let _ = fs::remove_dir_all(&dir);
}

#[tokio::test]
async fn crypto_store_identical_next_batch_token_save_does_not_grow_wal() {
    let dir = store_dir("crypto");
    let store = SqliteCryptoStore::open(&dir, None).await.expect("crypto store opens");

    let changes =
        Changes { next_batch_token: Some("idle-token-1".to_owned()), ..Default::default() };
    store.save_changes(changes).await.unwrap();
    let before = wal_len(&dir, "matrix-sdk-crypto.sqlite3");
    assert!(before > 0, "the first token save left nothing in the WAL");

    for _ in 0..4 {
        let changes =
            Changes { next_batch_token: Some("idle-token-1".to_owned()), ..Default::default() };
        store.save_changes(changes).await.unwrap();
    }
    assert_eq!(
        wal_len(&dir, "matrix-sdk-crypto.sqlite3"),
        before,
        "re-saving the unchanged next-batch token appended to the WAL",
    );

    let changed =
        Changes { next_batch_token: Some("idle-token-2".to_owned()), ..Default::default() };
    store.save_changes(changed).await.unwrap();
    assert_eq!(
        store.next_batch_token().await.unwrap().as_deref(),
        Some("idle-token-2"),
        "a changed next-batch token was not stored",
    );
    assert!(
        wal_len(&dir, "matrix-sdk-crypto.sqlite3") > before,
        "a changed next-batch token did not reach the WAL",
    );

    store.close().await.unwrap();
    drop(store);
    let _ = fs::remove_dir_all(&dir);
}
