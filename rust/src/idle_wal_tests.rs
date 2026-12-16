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

/// An empty sync response still carries a fresh next-batch token from the
/// server; persisting it rewrites the kv page every poll for nothing. The
/// token only advances (in the store) when a to-device event arrived.
#[tokio::test]
async fn empty_syncs_do_not_advance_the_persisted_next_batch_token() {
    use std::{collections::BTreeMap, sync::Arc};

    use matrix_sdk::ruma::{
        OwnedDeviceId, OwnedUserId, UInt,
        api::client::sync::sync_events::DeviceLists,
        events::AnyToDeviceEvent,
        serde::Raw,
    };
    use matrix_sdk_base::crypto::{
        DecryptionSettings, EncryptionSyncChanges, OlmMachineBuilder, TrustRequirement,
    };

    let dir = store_dir("machine");
    let store =
        Arc::new(SqliteCryptoStore::open(&dir, None).await.expect("crypto store opens"));
    let user_id = OwnedUserId::try_from("@idle:example.org").expect("user id");
    let device_id = OwnedDeviceId::from("IDLEWAL01");
    let machine = OlmMachineBuilder::new(&user_id, &device_id)
        .with_crypto_store(Arc::clone(&store))
        .build()
        .await
        .expect("olm machine");

    let settings = DecryptionSettings {
        sender_device_trust_requirement: TrustRequirement::Untrusted,
    };
    let dummy_event: Raw<AnyToDeviceEvent> =
        Raw::from_json_string(r#"{"type":"m.lightning.idle_test","content":{}}"#.to_owned())
            .expect("event");
    let changed = DeviceLists::default();
    let counts: BTreeMap<matrix_sdk::ruma::OneTimeKeyAlgorithm, UInt> = BTreeMap::new();

    let sync = |events: Vec<Raw<AnyToDeviceEvent>>, token: &str| {
        EncryptionSyncChanges {
            to_device_events: events,
            changed_devices: &changed,
            one_time_keys_counts: &counts,
            unused_fallback_keys: None,
            next_batch_token: Some(token.to_owned()),
        }
    };

    machine
        .receive_sync_changes(sync(vec![dummy_event.clone()], "tok1"), &settings)
        .await
        .expect("first sync");
    assert_eq!(
        store.next_batch_token().await.unwrap().as_deref(),
        Some("tok1"),
        "a sync carrying a to-device event did not persist its token",
    );
    let before = wal_len(&dir, "matrix-sdk-crypto.sqlite3");
    assert!(before > 0, "the first token save left nothing in the WAL");

    for token in ["tok2", "tok3", "tok4", "tok5"] {
        machine.receive_sync_changes(sync(vec![], token), &settings).await.expect("empty sync");
    }
    assert_eq!(
        store.next_batch_token().await.unwrap().as_deref(),
        Some("tok1"),
        "an empty sync advanced the persisted next-batch token",
    );
    assert_eq!(
        wal_len(&dir, "matrix-sdk-crypto.sqlite3"),
        before,
        "empty syncs appended to the WAL",
    );

    machine
        .receive_sync_changes(sync(vec![dummy_event], "tok6"), &settings)
        .await
        .expect("sync with an event");
    assert_eq!(
        store.next_batch_token().await.unwrap().as_deref(),
        Some("tok6"),
        "a sync carrying a to-device event did not persist its token",
    );

    drop(machine);
    store.close().await.unwrap();
    drop(store);
    let _ = fs::remove_dir_all(&dir);
}
