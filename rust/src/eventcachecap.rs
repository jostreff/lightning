// Age cap for the SDK event cache: rooms not opened within the retention
// window have their cached events cleared after the first sync, then the
// store is vacuumed. Keys live in the crypto store, so clearing loses none.
use std::sync::atomic::{AtomicU32, Ordering};

use matrix_sdk::Client;
use matrix_sdk_base::event_cache::store::EventCacheStore;

use crate::timeline::TimelineRegistry;

pub(crate) const DEFAULT_RETENTION_DAYS: u32 = 30;
pub(crate) const MAX_RETENTION_DAYS: u32 = 3650;
const DAY_MS: u64 = 24 * 60 * 60 * 1000;
const LAST_OPENED_PREFIX: &[u8] = b"lightning.event_cache.last_opened.v1.";
const SEEDED_AT_KEY: &[u8] = b"lightning.event_cache.last_opened.seeded.v1";
const VACUUM_BUDGET: std::time::Duration = std::time::Duration::from_secs(90);

static RETENTION_DAYS: AtomicU32 = AtomicU32::new(DEFAULT_RETENTION_DAYS);

pub(crate) fn set_retention_days(days: i32) {
    let days = days.clamp(1, MAX_RETENTION_DAYS as i32) as u32;
    RETENTION_DAYS.store(days, Ordering::SeqCst);
}

pub(crate) fn retention_days() -> u32 {
    RETENTION_DAYS.load(Ordering::SeqCst)
}

fn last_opened_key(room_id: &str) -> Vec<u8> {
    let mut key = LAST_OPENED_PREFIX.to_vec();
    key.extend_from_slice(room_id.as_bytes());
    key
}

pub(crate) fn record_room_opened(
    handle: &tokio::runtime::Handle,
    client: &Client,
    room_id: &str,
) {
    if room_id.is_empty() {
        return;
    }
    let key = last_opened_key(room_id);
    let value = crate::push_verdict::now_ms().to_string().into_bytes();
    let client = client.clone();
    handle.spawn(async move {
        let _ = client
            .state_store()
            .set_custom_value_no_read(&key, value)
            .await;
    });
}

#[derive(Debug, Default, Clone, Copy, PartialEq, Eq)]
pub(crate) struct TrimReport {
    pub cleared: usize,
    pub failed: usize,
    pub vacuumed: bool,
}

pub(crate) async fn trim_after_first_sync(
    client: &Client,
    timelines: &TimelineRegistry,
) -> TrimReport {
    trim_with(client, timelines, crate::push_verdict::now_ms(), retention_days()).await
}

async fn trim_with(
    client: &Client,
    timelines: &TimelineRegistry,
    now_ms: u64,
    days: u32,
) -> TrimReport {
    let mut report = TrimReport::default();
    if days == 0 {
        return report;
    }
    let cutoff = now_ms.saturating_sub(u64::from(days) * DAY_MS);
    let Some(protected) = timelines.protected_event_cache_room_ids() else {
        return TrimReport::default();
    };
    let store = client.state_store();
    // Rooms opened before this cap existed have no record: they date from the
    // first sweep, so history of unknown age gets the full window once.
    let seeded_ms = match store.get_custom_value(SEEDED_AT_KEY).await {
        Ok(Some(bytes)) => std::str::from_utf8(&bytes)
            .ok()
            .and_then(|text| text.parse::<u64>().ok())
            .unwrap_or(now_ms),
        Ok(None) => {
            let _ = store
                .set_custom_value_no_read(SEEDED_AT_KEY, now_ms.to_string().into_bytes())
                .await;
            now_ms
        }
        Err(_) => now_ms,
    };
    for room in client.rooms() {
        let room_id = room.room_id();
        let id = room_id.as_str();
        if protected.contains(id) {
            continue;
        }
        let key = last_opened_key(id);
        let opened_ms = match store.get_custom_value(&key).await {
            Ok(Some(bytes)) => std::str::from_utf8(&bytes)
                .ok()
                .and_then(|text| text.parse::<u64>().ok())
                .unwrap_or(seeded_ms),
            Ok(None) => seeded_ms,
            Err(_) => {
                report.failed += 1;
                continue;
            }
        };
        if opened_ms <= cutoff {
            // Re-check so a room opened while this sweep runs is kept.
            match timelines.protected_event_cache_room_ids() {
                Some(ids) if ids.contains(id) => continue,
                Some(_) => {}
                None => return TrimReport::default(),
            }
            let cleared = match client.event_cache() {
                Some(cache) => cache.clear_room(room_id).await.is_ok(),
                None => false,
            };
            if cleared {
                report.cleared += 1;
            } else {
                report.failed += 1;
            }
        }
    }
    if report.cleared > 0 {
        if let Ok(guard) = client.event_cache_store().lock().await {
            if let Some(clean) = guard.as_clean() {
                report.vacuumed = matches!(
                    tokio::time::timeout(VACUUM_BUDGET, clean.optimize()).await,
                    Ok(Ok(()))
                );
            }
        }
    }
    report
}

#[cfg(test)]
mod tests {
    use std::collections::VecDeque;
    use std::sync::{Arc, Mutex};

    use matrix_sdk::deserialized_responses::TimelineEvent;
    use matrix_sdk::linked_chunk::{ChunkIdentifier, LinkedChunkId, Position, Update};
    use matrix_sdk::ruma::serde::Raw;
    use matrix_sdk::ruma::{room_id, OwnedRoomId, OwnedUserId};
    use matrix_sdk::test_utils::mocks::MatrixMockServer;
    use serde_json::json;

    use super::{last_opened_key, record_room_opened, trim_with, DEFAULT_RETENTION_DAYS};
    use crate::timeline::TimelineRegistry;

    fn temp_store(name: &str) -> std::path::PathBuf {
        let dir = std::env::temp_dir().join(format!(
            "lightning-{name}-{}-{}",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .map(|d| d.as_nanos())
                .unwrap_or(0)
        ));
        std::fs::create_dir_all(&dir).expect("store dir");
        dir
    }

    fn message_event(id: &str, body: &str) -> TimelineEvent {
        TimelineEvent::from_plaintext(
            Raw::from_json_string(
                json!({
                    "type": "m.room.message",
                    "event_id": id,
                    "sender": "@a:localhost",
                    "origin_server_ts": 1_700_000_000_000u64,
                    "content": { "msgtype": "m.text", "body": body }
                })
                .to_string(),
            )
            .expect("raw event"),
        )
    }

    async fn seed_events(
        client: &matrix_sdk::Client,
        room: &OwnedRoomId,
        count: usize,
        body_len: usize,
    ) {
        let body = "x".repeat(body_len);
        let items: Vec<TimelineEvent> = (0..count)
            .map(|n| message_event(&format!("$seed-{n}:localhost"), &body))
            .collect();
        client
            .event_cache_store()
            .lock()
            .await
            .expect("event cache lock")
            .as_clean()
            .expect("a clean event cache store")
            .handle_linked_chunk_updates(
                LinkedChunkId::Room(room),
                vec![
                    Update::NewItemsChunk {
                        previous: None,
                        new: ChunkIdentifier::new(0),
                        next: None,
                    },
                    Update::PushItems {
                        at: Position::new(ChunkIdentifier::new(0), 0),
                        items,
                    },
                ],
            )
            .await
            .expect("seed the event cache");
    }

    async fn cached_count(client: &matrix_sdk::Client, room: &OwnedRoomId) -> usize {
        let room = client.get_room(room).expect("room in the state store");
        let (cache, _handles) = crate::sdk_room_cache(&room).await.expect("room cache");
        cache.events().await.map(|events| events.len()).unwrap_or(0)
    }

    #[test]
    fn retention_days_clamp_to_the_supported_range() {
        super::set_retention_days(0);
        assert_eq!(super::retention_days(), 1);
        super::set_retention_days(-3);
        assert_eq!(super::retention_days(), 1);
        super::set_retention_days(999_999);
        assert_eq!(super::retention_days(), super::MAX_RETENTION_DAYS);
        super::set_retention_days(30);
        assert_eq!(super::retention_days(), DEFAULT_RETENTION_DAYS);
    }

    #[tokio::test]
    async fn recording_an_open_persists_the_room_timestamp() {
        let server = MatrixMockServer::new().await;
        let client = server
            .client_builder()
            .logged_in_with_token(
                "token".into(),
                "@me:localhost".parse::<OwnedUserId>().unwrap(),
                matrix_sdk::ruma::owned_device_id!("DEVICE"),
            )
            .build()
            .await;
        let room: OwnedRoomId = room_id!("!opened:localhost").to_owned();
        let handle = tokio::runtime::Handle::current();
        record_room_opened(&handle, &client, room.as_str());
        let key = last_opened_key(room.as_str());
        let mut stored = None;
        for _ in 0..100 {
            stored = client
                .state_store()
                .get_custom_value(&key)
                .await
                .expect("read back");
            if stored.is_some() {
                break;
            }
            tokio::task::yield_now().await;
        }
        let stored = stored.expect("the open was recorded");
        let stamp: u64 = std::str::from_utf8(&stored)
            .expect("utf8")
            .parse()
            .expect("millis");
        assert!(stamp > 0, "unexpected stamp {stamp}");
    }

    #[tokio::test]
    async fn trim_clears_stale_room_keeps_open_and_recent_and_shrinks_the_store() {
        let server = MatrixMockServer::new().await;
        let dir = temp_store("eventcachecap-trim");
        let client = server
            .client_builder()
            .on_builder(|builder| builder.sqlite_store(dir.clone(), None))
            .logged_in_with_token(
                "token".into(),
                "@me:localhost".parse::<OwnedUserId>().unwrap(),
                matrix_sdk::ruma::owned_device_id!("DEVICE"),
            )
            .build()
            .await;

        let stale: OwnedRoomId = room_id!("!stale:localhost").to_owned();
        let fresh: OwnedRoomId = room_id!("!fresh:localhost").to_owned();
        let open: OwnedRoomId = room_id!("!open:localhost").to_owned();
        let threaded: OwnedRoomId = room_id!("!threaded:localhost").to_owned();

        seed_events(&client, &stale, 400, 1200).await;
        seed_events(&client, &fresh, 5, 32).await;
        seed_events(&client, &open, 5, 32).await;
        seed_events(&client, &threaded, 5, 32).await;
        for room in [&stale, &fresh, &open, &threaded] {
            server.sync_joined_room(&client, &**room).await;
        }

        let day_ms = 24 * 60 * 60 * 1000u64;
        let now_ms = 1_800_000_000_000u64;
        let store = client.state_store();
        for (room, opened_ms) in [
            (&stale, now_ms - 31 * day_ms),
            (&fresh, now_ms - day_ms),
            (&open, now_ms - 31 * day_ms),
            (&threaded, now_ms - 31 * day_ms),
        ] {
            store
                .set_custom_value(
                    &last_opened_key(room.as_str()),
                    opened_ms.to_string().into_bytes(),
                )
                .await
                .expect("seed last-opened");
        }

        let timelines = Arc::new(TimelineRegistry::new(Arc::new(Mutex::new(
            VecDeque::<String>::new(),
        ))));
        timelines.set_active_room_for_test(open.as_str());
        timelines.set_active_thread_for_test(threaded.as_str(), "$root:localhost");

        let before = crate::aboutinfo::event_cache_disk_bytes(&dir);
        let report = trim_with(&client, &timelines, now_ms, DEFAULT_RETENTION_DAYS).await;
        let after = crate::aboutinfo::event_cache_disk_bytes(&dir);
        println!("event cache trim: before={before} after={after} report={report:?}");

        assert_eq!(report.cleared, 1, "only the stale room is cleared: {report:?}");
        assert!(report.vacuumed, "the store was vacuumed: {report:?}");
        assert_eq!(cached_count(&client, &stale).await, 0, "stale rows remain");
        assert!(cached_count(&client, &fresh).await > 0, "recent room was cleared");
        assert!(cached_count(&client, &open).await > 0, "open room was cleared");
        assert!(
            cached_count(&client, &threaded).await > 0,
            "stale room with an open thread panel was cleared"
        );
        assert!(before > 100_000, "seeded store unexpectedly small: {before}");
        assert!(
            after < before,
            "store did not shrink after clear+vacuum: before={before} after={after}"
        );
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[tokio::test]
    async fn trim_aborts_without_clearing_when_a_registry_lock_is_poisoned() {
        let server = MatrixMockServer::new().await;
        let client = server
            .client_builder()
            .logged_in_with_token(
                "token".into(),
                "@me:localhost".parse::<OwnedUserId>().unwrap(),
                matrix_sdk::ruma::owned_device_id!("DEVICE"),
            )
            .build()
            .await;
        let stale: OwnedRoomId = room_id!("!stale:localhost").to_owned();
        seed_events(&client, &stale, 3, 32).await;
        server.sync_joined_room(&client, &stale).await;
        let day_ms = 24 * 60 * 60 * 1000u64;
        let now_ms = 1_800_000_000_000u64;
        client
            .state_store()
            .set_custom_value(
                &last_opened_key(stale.as_str()),
                (now_ms - 31 * day_ms).to_string().into_bytes(),
            )
            .await
            .expect("seed last-opened");

        let timelines = Arc::new(TimelineRegistry::new(Arc::new(Mutex::new(
            VecDeque::<String>::new(),
        ))));
        timelines.poison_views_for_test();

        let report = trim_with(&client, &timelines, now_ms, DEFAULT_RETENTION_DAYS).await;
        assert_eq!(
            report,
            super::TrimReport::default(),
            "an unreadable registry must abort the sweep: {report:?}"
        );
        assert!(
            cached_count(&client, &stale).await > 0,
            "a room was cleared while protection was unknown"
        );
    }
}
