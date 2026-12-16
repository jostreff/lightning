//! An idle sync saves the same sync/next-batch token again; that must not
//! append frames to the store WALs.

use std::{
    fs,
    path::{Path, PathBuf},
};

use matrix_sdk::{
    SqliteCryptoStore, SqliteEventCacheStore, SqliteStateStore,
    deserialized_responses::TimelineEvent,
    linked_chunk::{ChunkIdentifier, LinkedChunkId, Position, Update},
    ruma::{
        event_id,
        events::AnySyncTimelineEvent,
        room_id,
        serde::Raw,
    },
};
use matrix_sdk_base::{
    StateChanges, StateStore, StateStoreDataKey, StateStoreDataValue,
    crypto::store::{CryptoStore, types::Changes},
    event_cache::store::EventCacheStore,
};
use serde_json::json;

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

fn wal_event(body: &str) -> TimelineEvent {
    let raw = Raw::<AnySyncTimelineEvent>::from_json_string(
        json!({
            "type": "m.room.message",
            "event_id": "$wal-event:localhost",
            "sender": "@alice:localhost",
            "origin_server_ts": 1_700_000_000_000u64,
            "content": { "msgtype": "m.text", "body": body }
        })
        .to_string(),
    )
    .unwrap();
    TimelineEvent::from_plaintext(raw)
}

fn ev_wal_len(dir: &Path) -> u64 {
    wal_len(dir, "matrix-sdk-event-cache.sqlite3")
}

/// A sent event is stored by the send queue and met again on its sync echo;
/// replacing the stored row with itself must not append WAL frames.
#[tokio::test]
async fn event_cache_identical_replace_does_not_grow_wal() {
    let dir = store_dir("eventcache-replace");
    let store =
        SqliteEventCacheStore::open(&dir, None).await.expect("event cache store opens");
    let room = room_id!("!wal-room:localhost").to_owned();
    let event = wal_event("hello");

    store
        .handle_linked_chunk_updates(
            LinkedChunkId::Room(&room),
            vec![
                Update::NewItemsChunk {
                    previous: None,
                    new: ChunkIdentifier::new(0),
                    next: None,
                },
                Update::PushItems {
                    at: Position::new(ChunkIdentifier::new(0), 0),
                    items: vec![event.clone()],
                },
            ],
        )
        .await
        .unwrap();
    let before = ev_wal_len(&dir);
    assert!(before > 0, "the first push left nothing in the WAL");

    for _ in 0..3 {
        store
            .handle_linked_chunk_updates(
                LinkedChunkId::Room(&room),
                vec![Update::ReplaceItem {
                    at: Position::new(ChunkIdentifier::new(0), 0),
                    item: event.clone(),
                }],
            )
            .await
            .unwrap();
    }
    assert_eq!(
        ev_wal_len(&dir),
        before,
        "replacing the stored row with itself appended to the WAL",
    );

    let edited = wal_event("edited body");
    store
        .handle_linked_chunk_updates(
            LinkedChunkId::Room(&room),
            vec![Update::ReplaceItem {
                at: Position::new(ChunkIdentifier::new(0), 0),
                item: edited,
            }],
        )
        .await
        .unwrap();
    let stored = store
        .find_event(&room, event_id!("$wal-event:localhost"))
        .await
        .unwrap()
        .expect("the event is stored");
    assert!(
        stored.raw().json().get().contains("edited body"),
        "a changed replace did not reach the store: {}",
        stored.raw().json().get(),
    );
    assert!(ev_wal_len(&dir) > before, "a changed replace did not reach the WAL");

    store.close().await.unwrap();
    drop(store);
    let _ = fs::remove_dir_all(&dir);
}

/// Out-of-band saves of an already-stored event (the echo path again) must
/// not append WAL frames when nothing changed.
#[tokio::test]
async fn event_cache_identical_save_event_does_not_grow_wal() {
    let dir = store_dir("eventcache-save");
    let store =
        SqliteEventCacheStore::open(&dir, None).await.expect("event cache store opens");
    let room = room_id!("!wal-room:localhost").to_owned();
    let event = wal_event("hello");

    store.save_event(&room, event.clone()).await.unwrap();
    let before = ev_wal_len(&dir);
    assert!(before > 0, "the first save left nothing in the WAL");

    for _ in 0..3 {
        store.save_event(&room, event.clone()).await.unwrap();
    }
    assert_eq!(
        ev_wal_len(&dir),
        before,
        "re-saving the unchanged event appended to the WAL",
    );

    store.save_event(&room, wal_event("edited body")).await.unwrap();
    let stored = store
        .find_event(&room, event_id!("$wal-event:localhost"))
        .await
        .unwrap()
        .expect("the event is stored");
    assert!(
        stored.raw().json().get().contains("edited body"),
        "a changed save did not reach the store: {}",
        stored.raw().json().get(),
    );
    assert!(ev_wal_len(&dir) > before, "a changed save did not reach the WAL");

    store.close().await.unwrap();
    drop(store);
    let _ = fs::remove_dir_all(&dir);
}
