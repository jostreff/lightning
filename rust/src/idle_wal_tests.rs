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
    linked_chunk::ChunkContent,
};
use serde_json::json;

use std::collections::BTreeMap;
use std::time::{Duration, Instant};

use matrix_sdk::{
    ruma::api::client::sync::sync_events::msc4186 as v5,
    test_utils::mocks::MatrixMockServer,
};
use matrix_sdk_base::RequestedRequiredStates;
use matrix_sdk_ui::timeline::{TimelineBuilder, TimelineFocus};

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

/// The persisted token only advances when a to-device event arrived.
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
fn wal_event(id: &str, body: &str) -> TimelineEvent {
    let raw = Raw::<AnySyncTimelineEvent>::from_json_string(
        json!({
            "type": "m.room.message",
            "event_id": id,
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
    let event = wal_event("$wal-event:localhost", "hello");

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

    let edited = wal_event("$wal-event:localhost", "edited body");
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
    let event = wal_event("$wal-event:localhost", "hello");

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

    store.save_event(&room, wal_event("$wal-event:localhost", "edited body")).await.unwrap();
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

async fn chunk_event_ids(
    store: &SqliteEventCacheStore,
    room: &matrix_sdk::ruma::OwnedRoomId,
) -> Vec<String> {
    let mut ids = Vec::new();
    for chunk in store.load_all_chunks(LinkedChunkId::Room(room)).await.unwrap() {
        if let ChunkContent::Items(events) = chunk.content {
            ids.extend(events.iter().filter_map(|event| event.event_id().map(|id| id.to_string())));
        }
    }
    ids
}

/// An event saved out of band (pinned) and then pushed into a chunk inserts
/// only its chunk row; the stored event row is not rewritten.
#[tokio::test]
async fn event_cache_push_of_stored_event_only_inserts_the_chunk_row() {
    let dir = store_dir("eventcache-push-stored");
    let store =
        SqliteEventCacheStore::open(&dir, None).await.expect("event cache store opens");
    let room = room_id!("!wal-room:localhost").to_owned();
    let stored = wal_event("$wal-pinned:localhost", "hello");

    store.save_event(&room, stored.clone()).await.unwrap();
    let after_save = ev_wal_len(&dir);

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
                    items: vec![stored.clone()],
                },
            ],
        )
        .await
        .unwrap();
    let identical_growth = ev_wal_len(&dir) - after_save;
    assert_eq!(
        chunk_event_ids(&store, &room).await,
        vec!["$wal-pinned:localhost".to_owned()],
        "the pushed stored event is not loadable from its chunk",
    );

    let before_fresh = ev_wal_len(&dir);
    store
        .handle_linked_chunk_updates(
            LinkedChunkId::Room(&room),
            vec![Update::PushItems {
                at: Position::new(ChunkIdentifier::new(0), 1),
                items: vec![wal_event("$wal-fresh:localhost", "fresh")],
            }],
        )
        .await
        .unwrap();
    let fresh_growth = ev_wal_len(&dir) - before_fresh;
    assert!(
        identical_growth < fresh_growth,
        "pushing the stored event rewrote its row: identical growth \
         {identical_growth} bytes >= fresh-event growth {fresh_growth} bytes",
    );

    store.close().await.unwrap();
    drop(store);
    let _ = fs::remove_dir_all(&dir);
}

/// Replacing a chunk item with a different, already-stored event repoints
/// the chunk row without rewriting that event's row.
#[tokio::test]
async fn event_cache_replace_with_other_event_repoints_the_chunk() {
    let dir = store_dir("eventcache-repoint");
    let store =
        SqliteEventCacheStore::open(&dir, None).await.expect("event cache store opens");
    let room = room_id!("!wal-room:localhost").to_owned();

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
                    items: vec![wal_event("$wal-first:localhost", "first")],
                },
            ],
        )
        .await
        .unwrap();
    let stored = wal_event("$wal-second:localhost", "second");
    store.save_event(&room, stored.clone()).await.unwrap();

    let before_fresh = ev_wal_len(&dir);
    store
        .handle_linked_chunk_updates(
            LinkedChunkId::Room(&room),
            vec![Update::ReplaceItem {
                at: Position::new(ChunkIdentifier::new(0), 0),
                item: wal_event("$wal-third:localhost", "third"),
            }],
        )
        .await
        .unwrap();
    let fresh_growth = ev_wal_len(&dir) - before_fresh;
    assert_eq!(
        chunk_event_ids(&store, &room).await,
        vec!["$wal-third:localhost".to_owned()],
        "replacing with a fresh event did not repoint the chunk",
    );

    let before_stored = ev_wal_len(&dir);
    store
        .handle_linked_chunk_updates(
            LinkedChunkId::Room(&room),
            vec![Update::ReplaceItem {
                at: Position::new(ChunkIdentifier::new(0), 0),
                item: stored,
            }],
        )
        .await
        .unwrap();
    let stored_growth = ev_wal_len(&dir) - before_stored;
    assert_eq!(
        chunk_event_ids(&store, &room).await,
        vec!["$wal-second:localhost".to_owned()],
        "replacing with the stored event did not repoint the chunk",
    );
    assert!(
        stored_growth < fresh_growth,
        "repointing to the stored event rewrote its row: stored-event growth \
         {stored_growth} bytes >= fresh-event growth {fresh_growth} bytes",
    );

    store.close().await.unwrap();
    drop(store);
    let _ = fs::remove_dir_all(&dir);
}

fn store_sizes(dir: &Path) -> BTreeMap<String, u64> {
    let mut sizes = BTreeMap::new();
    let mut stack = vec![dir.to_path_buf()];
    while let Some(d) = stack.pop() {
        let Ok(entries) = fs::read_dir(&d) else { continue };
        for entry in entries.flatten() {
            let path = entry.path();
            if path.is_dir() {
                stack.push(path);
                continue;
            }
            let name = path.file_name().unwrap().to_string_lossy().into_owned();
            let Some(db) = name.strip_suffix(".sqlite3") else { continue };
            let wal = fs::metadata(path.with_file_name(format!("{db}.sqlite3-wal")))
                .map(|meta| meta.len())
                .unwrap_or(0);
            sizes.insert(
                db.to_owned(),
                fs::metadata(&path).map(|meta| meta.len()).unwrap_or(0) + wal,
            );
        }
    }
    sizes
}

async fn settled_sizes(dir: &Path) -> BTreeMap<String, u64> {
    let mut prev = store_sizes(dir);
    for _ in 0..20 {
        tokio::time::sleep(Duration::from_millis(150)).await;
        let now = store_sizes(dir);
        if now == prev {
            return now;
        }
        prev = now;
    }
    prev
}

fn size_growth(before: &BTreeMap<String, u64>, after: &BTreeMap<String, u64>) -> BTreeMap<String, u64> {
    after
        .iter()
        .map(|(name, size)| {
            (name.clone(), size.saturating_sub(before.get(name).copied().unwrap_or(0)))
        })
        .collect()
}

/// The send queue stores a sent event, then its sync echo (same id and body,
/// server timestamp, `unsigned.age`) meets it as an own-only duplicate:
/// that echo must not rewrite the stores.
#[tokio::test]
async fn an_own_send_echo_does_not_rewrite_the_stores() {
    let dir = store_dir("echo-wal");
    let server = MatrixMockServer::new().await;
    let client = server
        .client_builder()
        .on_builder(|builder| {
            builder.sqlite_store(&dir, None).with_threading_support(
                matrix_sdk::ThreadingSupport::Enabled { with_subscriptions: false },
            )
        })
        .build()
        .await;
    let room_id = room_id!("!wal-echo:localhost").to_owned();
    let room = server.sync_joined_room(&client, &room_id).await;

    let mut response = v5::Response::new("s1".to_owned());
    let mut sync_room = v5::response::Room::default();
    sync_room.timeline = vec![Raw::<AnySyncTimelineEvent>::from_json_string(
        json!({
            "type": "m.room.message",
            "event_id": "$history:localhost",
            "sender": "@alice:localhost",
            "origin_server_ts": 1_000u64,
            "content": { "msgtype": "m.text", "body": "history" }
        })
        .to_string(),
    )
    .unwrap()];
    response.rooms.insert(room_id.clone(), sync_room);
    client
        .process_sliding_sync_test_helper(&response, &RequestedRequiredStates::default())
        .await
        .unwrap();

    let (cache, _handles) = crate::sdk_room_cache(&room).await.unwrap();
    let history_id = event_id!("$history:localhost");
    let deadline = Instant::now() + Duration::from_secs(10);
    while cache.find_event(history_id).await.unwrap().is_none() {
        assert!(Instant::now() < deadline, "the history never reached the cache");
        tokio::time::sleep(Duration::from_millis(10)).await;
    }

    let baseline = settled_sizes(&dir).await;
    let timeline = TimelineBuilder::new(&room)
        .event_filter(crate::timeline::lightning_event_filter)
        .with_focus(TimelineFocus::Live { hide_threaded_events: true })
        .build()
        .await
        .unwrap();
    server.mock_room_state_encryption().plain().mount().await;
    server
        .mock_room_send()
        .ok(event_id!("$sent:localhost"))
        .mount()
        .await;
    timeline.room().send_queue().set_enabled(true);
    timeline
        .send(matrix_sdk::ruma::events::AnyMessageLikeEventContent::RoomMessage(
            matrix_sdk::ruma::events::room::message::RoomMessageEventContent::text_plain(
                "t300send-echo",
            ),
        ))
        .await
        .expect("the send is accepted");
    let sent_id = event_id!("$sent:localhost");
    let deadline = Instant::now() + Duration::from_secs(10);
    while cache.find_event(sent_id).await.unwrap().is_none() {
        assert!(Instant::now() < deadline, "the sent event never reached the cache");
        tokio::time::sleep(Duration::from_millis(10)).await;
    }
    let after_send = settled_sizes(&dir).await;
    let send_growth = size_growth(&baseline, &after_send);

    let own = client.user_id().expect("logged in").to_string();
    let mut response = v5::Response::new("echo-after-send".to_owned());
    let mut sync_room = v5::response::Room::default();
    sync_room.timeline = vec![Raw::<AnySyncTimelineEvent>::from_json_string(
        json!({
            "type": "m.room.message",
            "event_id": "$sent:localhost",
            "sender": own,
            "origin_server_ts": 9_000_000u64,
            "content": { "msgtype": "m.text", "body": "t300send-echo" },
            "unsigned": { "age": 42 }
        })
        .to_string(),
    )
    .unwrap()];
    response.rooms.insert(room_id.clone(), sync_room);
    client
        .process_sliding_sync_test_helper(&response, &RequestedRequiredStates::default())
        .await
        .unwrap();

    let after_echo = settled_sizes(&dir).await;
    let echo_growth = size_growth(&after_send, &after_echo);
    let echo_event_growth = echo_growth
        .iter()
        .filter(|(name, _)| name.contains("event-cache"))
        .map(|(_, growth)| *growth)
        .sum::<u64>();
    let echo_total_growth: u64 = echo_growth.values().sum();
    eprintln!(
        "own-send echo WAL growth: send phase {send_growth:?}; echo phase {echo_growth:?}"
    );
    assert!(
        echo_event_growth < 8 * 1024,
        "the own echo rewrote the event cache: per-store echo growth {echo_growth:?} \
         (send phase {send_growth:?})",
    );
    assert!(
        echo_total_growth < 96 * 1024,
        "the own echo rewrote the stores: per-store echo growth {echo_growth:?} \
         (send phase {send_growth:?})",
    );
    assert!(
        cache.find_event(sent_id).await.unwrap().is_some(),
        "the sent event left the cache after its echo",
    );

    drop(timeline);
    drop(client);
    let _ = fs::remove_dir_all(&dir);
}
