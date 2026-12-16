use super::*;
use matrix_sdk::ruma::{api::client::sync::sync_events::msc4186 as v5, room_id, serde::Raw, RoomId};
use matrix_sdk::test_utils::mocks::MatrixMockServer;
use matrix_sdk_base::crypto::{olm::EncryptionSettings, OlmMachine};
use matrix_sdk_base::RequestedRequiredStates;
use std::time::{Duration, Instant};

const ROOM: &str = "!forged:localhost";
const ALICE: &str = "@alice:localhost";
const BOB: &str = "@bob:localhost";
const ME: &str = "@example:localhost";

type Queue = Arc<Mutex<VecDeque<String>>>;

fn room() -> &'static RoomId {
    room_id!("!forged:localhost")
}

fn message(sender: &str, id: &str, body: &str, ts: u64) -> serde_json::Value {
    json!({"type": "m.room.message", "event_id": id, "sender": sender, "origin_server_ts": ts,
        "content": {"msgtype": "m.text", "body": body}})
}

fn edit(sender: &str, id: &str, target: &str, body: &str, ts: u64) -> serde_json::Value {
    let mut value = message(sender, id, &format!("* {body}"), ts);
    value["content"]["m.mentions"] = json!({"user_ids": [ME]});
    value["content"]["m.new_content"] =
        json!({"msgtype": "m.text", "body": body, "m.mentions": {"user_ids": [ME]}});
    value["content"]["m.relates_to"] = json!({"rel_type": "m.replace", "event_id": target});
    value
}

async fn sync(client: &Client, events: Vec<serde_json::Value>, pos: &str) {
    let mut response = v5::Response::new(pos.to_owned());
    let mut entry = v5::response::Room::default();
    entry.timeline = events
        .into_iter()
        .map(|v| Raw::from_json_string(v.to_string()).unwrap())
        .collect();
    response.rooms.insert(room().to_owned(), entry);
    client
        .process_sliding_sync_test_helper(&response, &RequestedRequiredStates::default())
        .await
        .unwrap();
}

async fn cached(client: &Client, id: &str) -> matrix_sdk::deserialized_responses::TimelineEvent {
    let (cache, _handles) = crate::sdk_room_cache(&client.get_room(room()).unwrap()).await.unwrap();
    let id = EventId::parse(id).unwrap();
    let deadline = Instant::now() + Duration::from_secs(5);
    loop {
        if let Some(event) = cache.find_event(&id).await.unwrap() {
            return event;
        }
        assert!(Instant::now() < deadline, "{id} never reached the event cache");
        tokio::time::sleep(Duration::from_millis(5)).await;
    }
}

fn install(client: &Client) -> Queue {
    let events: Queue = Arc::new(Mutex::new(VecDeque::new()));
    let timelines = Arc::new(crate::timeline::TimelineRegistry::new(
        Arc::clone(&events)));
    install_event_handlers(
        client,
        Arc::clone(&events),
        timelines,
        Arc::new(Mutex::new(None)),
        Arc::new(Mutex::new(None)),
        Arc::new(Mutex::new(None)),
        Arc::new(crate::VerificationStartGate::default()),
        Arc::new(syncnotify::SyncNotify::default()),
    );
    events
}

/// Every forwarded timeline event, once `barrier` (synced after the event
/// under test) has been forwarded.
async fn forwarded(events: &Queue, barrier: &str) -> Vec<serde_json::Value> {
    let rows = || -> Vec<serde_json::Value> {
        events
            .lock()
            .unwrap()
            .iter()
            .map(|raw| serde_json::from_str::<serde_json::Value>(raw).unwrap())
            .filter(|e| e["type"] == "timeline_event")
            .map(|e| e["event"].clone())
            .collect()
    };
    let deadline = Instant::now() + Duration::from_secs(5);
    while !rows().iter().any(|e| e["event_id"] == barrier) {
        assert!(Instant::now() < deadline, "{barrier} was never forwarded");
        tokio::time::sleep(Duration::from_millis(10)).await;
    }
    tokio::time::sleep(Duration::from_millis(200)).await;
    rows()
}

fn edits_of<'a>(rows: &'a [serde_json::Value], target: &str) -> Vec<&'a serde_json::Value> {
    rows.iter().filter(|e| e["replaces_event_id"] == target).collect()
}

async fn seal(alice: &OlmMachine, mut event: serde_json::Value) -> serde_json::Value {
    let content = Raw::from_json_string(event["content"].to_string()).unwrap();
    let sealed = alice.encrypt_room_event_raw(room(), "m.room.message", &content).await.unwrap();
    event["type"] = json!("m.room.encrypted");
    event["content"] = serde_json::from_str(sealed.content.json().get()).unwrap();
    event
}

/// A client holding Alice's room key, and Alice's machine to seal more.
async fn encrypted_room(server: &MatrixMockServer) -> (Client, OlmMachine) {
    use matrix_sdk::ruma::{device_id, user_id};
    let client = server.client_builder().build().await;
    client.encryption().wait_for_e2ee_initialization_tasks().await;
    let alice = OlmMachine::new(user_id!("@alice:localhost"), device_id!("FIRST")).await;
    alice.share_room_key(room(), std::iter::empty(), EncryptionSettings::default()).await.unwrap();
    let keys = alice.store().export_room_keys(|_| true).await.unwrap();
    {
        let machine = client.olm_machine_for_testing().await;
        machine.as_ref().unwrap().store().import_exported_room_keys(keys, |_, _| {}).await.unwrap();
    }
    (client, alice)
}

async fn plain_room(server: &MatrixMockServer) -> Client {
    let client = server.client_builder().build().await;
    client
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_plaintext_edit_of_an_encrypted_message_never_reaches_the_notification_path() {
    let server = MatrixMockServer::new().await;
    let (client, alice) = encrypted_room(&server).await;
    let events = install(&client);
    let original = seal(&alice, message(ALICE, "$original", "original words", 1000)).await;
    sync(&client, vec![original], "1").await;
    assert!(cached(&client, "$original").await.encryption_info().is_some());
    sync(&client, vec![edit(ALICE, "$forged", "$original", "FORGED words", 2000),
        message(ALICE, "$barrier", "barrier", 3000)], "2").await;
    let rows = forwarded(&events, "$barrier").await;
    let original = rows.iter().find(|e| e["event_id"] == "$original").expect("original forwarded");
    assert_eq!((original["body"].as_str(), original["is_encrypted"].as_bool()),
        (Some("original words"), Some(true)));
    assert!(edits_of(&rows, "$original").is_empty(), "forged edit forwarded: {rows:?}");
    assert!(!rows.iter().any(|e| e.to_string().contains("FORGED")));
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn an_encrypted_edit_of_an_encrypted_message_still_reaches_the_notification_path() {
    let server = MatrixMockServer::new().await;
    let (client, alice) = encrypted_room(&server).await;
    let events = install(&client);
    let original = seal(&alice, message(ALICE, "$original", "original words", 1000)).await;
    sync(&client, vec![original], "1").await;
    cached(&client, "$original").await;
    let fixed = seal(&alice, edit(ALICE, "$fixed", "$original", "fixed words", 2000)).await;
    sync(&client, vec![fixed, message(ALICE, "$barrier", "barrier", 3000)], "2").await;
    let rows = forwarded(&events, "$barrier").await;
    let edits = edits_of(&rows, "$original");
    assert_eq!(edits.len(), 1, "{rows:?}");
    assert_eq!(edits[0]["new_body"], "fixed words");
    assert_eq!(edits[0]["mentions_me"], true);
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_strangers_edit_never_reaches_the_notification_path() {
    let server = MatrixMockServer::new().await;
    let client = plain_room(&server).await;
    let events = install(&client);
    sync(&client, vec![message(ALICE, "$o", "alice's words", 1000)], "1").await;
    cached(&client, "$o").await;
    sync(&client, vec![edit(BOB, "$e", "$o", "bob's words", 2000),
        message(ALICE, "$barrier", "barrier", 3000)], "2").await;
    let rows = forwarded(&events, "$barrier").await;
    assert!(edits_of(&rows, "$o").is_empty(), "stranger's edit forwarded: {rows:?}");
    assert!(!rows.iter().any(|e| e["event_id"] == "$e"));
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn the_senders_own_edit_still_reaches_the_notification_path() {
    let server = MatrixMockServer::new().await;
    let client = plain_room(&server).await;
    let events = install(&client);
    sync(&client, vec![message(ALICE, "$o", "alice's words", 1000)], "1").await;
    cached(&client, "$o").await;
    sync(&client, vec![edit(ALICE, "$e", "$o", "alice's new words", 2000),
        message(ALICE, "$barrier", "barrier", 3000)], "2").await;
    let rows = forwarded(&events, "$barrier").await;
    let edits = edits_of(&rows, "$o");
    assert_eq!(edits.len(), 1, "{rows:?}");
    assert_eq!(edits[0]["new_body"], "alice's new words");
    assert_eq!(edits[0]["mentions_me"], true);
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn an_edit_of_a_redacted_message_never_reaches_the_notification_path() {
    let server = MatrixMockServer::new().await;
    let client = plain_room(&server).await;
    let events = install(&client);
    let redaction = json!({"type": "m.room.redaction", "event_id": "$r", "sender": ALICE,
        "origin_server_ts": 1500, "redacts": "$o", "content": {"redacts": "$o"}});
    sync(&client, vec![message(ALICE, "$o", "alice's words", 1000), redaction], "1").await;
    let deadline = Instant::now() + Duration::from_secs(5);
    while cached(&client, "$o").await.raw().get_field::<serde_json::Value>("unsigned").ok().flatten()
        .is_none_or(|u| u.get("redacted_because").is_none())
    {
        assert!(Instant::now() < deadline, "the redaction never reached the cache");
        tokio::time::sleep(Duration::from_millis(10)).await;
    }
    sync(&client, vec![edit(ALICE, "$e", "$o", "back from the dead", 2000),
        message(ALICE, "$barrier", "barrier", 3000)], "2").await;
    let rows = forwarded(&events, "$barrier").await;
    assert!(edits_of(&rows, "$o").is_empty(), "edit of a redacted message forwarded: {rows:?}");
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_fetched_plaintext_edit_of_an_encrypted_message_is_dropped() {
    let server = MatrixMockServer::new().await;
    let (client, alice) = encrypted_room(&server).await;
    let original = seal(&alice, message(ALICE, "$original", "original words", 1000)).await;
    let fixed = seal(&alice, edit(ALICE, "$fixed", "$original", "fixed words", 2500)).await;
    sync(&client, vec![original, edit(ALICE, "$forged", "$original", "FORGED words", 2000), fixed],
        "1").await;
    cached(&client, "$original").await;
    let room = client.get_room(room()).unwrap();
    let verdicts = push_verdict::SyncVerdicts::default();
    let forged = held_event_json(&room, &cached(&client, "$forged").await, true, &verdicts).await;
    assert!(forged.is_none(), "forged edit forwarded: {forged:?}");
    let fixed = held_event_json(&room, &cached(&client, "$fixed").await, true, &verdicts)
        .await
        .expect("the owner's encrypted edit");
    assert_eq!(fixed["new_body"], "fixed words");
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_plaintext_edit_of_an_encrypted_message_is_not_seeded_into_activity() {
    use matrix_sdk::ruma::api::client::push::get_notifications::v3::Notification;
    use matrix_sdk::ruma::MilliSecondsSinceUnixEpoch;
    let server = MatrixMockServer::new().await;
    let (client, alice) = encrypted_room(&server).await;
    let original = seal(&alice, message(ALICE, "$original", "original words", 1000)).await;
    sync(&client, vec![original], "1").await;
    cached(&client, "$original").await;
    let notification = |event: serde_json::Value| {
        Notification::new(
            vec![],
            Raw::from_json_string(event.to_string()).unwrap(),
            false,
            room().to_owned(),
            MilliSecondsSinceUnixEpoch(2000u32.into()),
        )
    };
    let entries = crate::rooms::activity_seed_entries(
        &client,
        vec![
            notification(edit(ALICE, "$forged", "$original", "FORGED words", 2000)),
            notification(message(ALICE, "$plain", "hi @example", 2100)),
        ],
        ME,
    )
    .await;
    let ids: Vec<&str> = entries.iter().map(|e| e["event_id"].as_str().unwrap()).collect();
    assert_eq!(ids, ["$plain"]);
}

#[test]
fn without_the_original_only_an_encrypted_edit_or_a_plain_rooms_is_admitted() {
    let raw = Raw::from_json_string(edit(ALICE, "$e", "$o", "words", 2000).to_string()).unwrap();
    assert!(!replacement_admitted_against(None, &raw, None, false));
    assert!(replacement_admitted_against(None, &raw, None, true));
    let sealed = json!({"type": "m.room.encrypted", "event_id": "$o", "sender": ALICE,
        "origin_server_ts": 1000, "content": {"algorithm": "m.megolm.v1.aes-sha2"}});
    let sealed = matrix_sdk::deserialized_responses::TimelineEvent::from_plaintext(
        Raw::from_json_string(sealed.to_string()).unwrap());
    assert!(!replacement_admitted_against(Some(&sealed), &raw, None, true));
}

fn messages_page(events: &[serde_json::Value]) -> matrix_sdk::test_utils::mocks::RoomMessagesResponseTemplate {
    matrix_sdk::test_utils::mocks::RoomMessagesResponseTemplate::default().events(
        events
            .iter()
            .map(|v| serde_json::from_value::<Raw<matrix_sdk::ruma::events::AnyTimelineEvent>>(v.clone()).unwrap())
            .collect::<Vec<_>>(),
    )
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn the_unread_fetch_pages_past_thirty_events_to_a_mention() {
    let server = MatrixMockServer::new().await;
    let (client, alice) = encrypted_room(&server).await;
    sync(&client, vec![seal(&alice, message(ALICE, "$live", "newest", 9000)).await], "1").await;
    let mut newest_first = Vec::new();
    for i in (0..36u64).rev() {
        let mut event = message(ALICE, &format!("$g{i}"), "gap line", 2000 + i);
        if i == 2 {
            event["content"]["m.mentions"] = json!({"user_ids": [ME]});
        }
        newest_first.push(seal(&alice, event).await);
    }
    newest_first.push(message(ME, "$mine", "my last words", 1000));
    server.mock_room_messages().match_limit(30)
        .ok(messages_page(&newest_first[..30]).end_token("p1")).mount().await;
    server.mock_room_messages().match_from("p1").ok(messages_page(&newest_first[30..])).mount().await;

    let room = client.get_room(room()).unwrap();
    let tail = unread_gap_events(&room, 0, &|| true).await;
    let ids: Vec<String> = tail.iter().map(|e| e.event_id().unwrap().to_string()).collect();
    assert_eq!(ids.len(), 36, "{ids:?}");
    assert_eq!((ids[0].as_str(), ids[35].as_str()), ("$g0", "$g35"));
    let verdicts = push_verdict::SyncVerdicts::default();
    let mention = held_event_json(&room, &tail[2], true, &verdicts).await.expect("the mention");
    assert_eq!((mention["event_id"].as_str(), mention["mentions_me"].as_bool()), (Some("$g2"), Some(true)));
    assert_eq!(mention["is_decrypted"], true);

    let recent = unread_gap_events(&room, 2020 + syncnotify::TIMESTAMP_ALLOWANCE_MS,
                                   &|| true).await;
    assert_eq!(recent.len(), 16);
    assert_eq!(recent[0].event_id().unwrap().as_str(), "$g20");
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn the_gap_past_two_hundred_events_is_fetched() {
    let server = MatrixMockServer::new().await;
    let client = plain_room(&server).await;
    let mut response = v5::Response::new("1".to_owned());
    let mut entry = v5::response::Room::default();
    entry.timeline = vec![Raw::from_json_string(
        message(ALICE, "$live", "newest", 9000).to_string(),
    ).unwrap()];
    entry.unread_notifications.notification_count = Some(240u32.into());
    response.rooms.insert(room().to_owned(), entry);
    client
        .process_sliding_sync_test_helper(&response, &RequestedRequiredStates::default())
        .await
        .unwrap();

    let mut newest_first = Vec::new();
    for i in (0..240u64).rev() {
        let mut event = message(ALICE, &format!("$g{i}"), "gap line", 2000 + i);
        if i == 10 {
            event["content"]["m.mentions"] = json!({"user_ids": [ME]});
        }
        newest_first.push(event);
    }
    newest_first.push(message(ME, "$mine", "my last words", 1000));
    server.mock_room_messages().match_limit(30)
        .ok(messages_page(&newest_first[..30]).end_token("p1")).mount().await;
    server.mock_room_messages().match_from("p1")
        .ok(messages_page(&newest_first[30..115]).end_token("p2")).mount().await;
    server.mock_room_messages().match_from("p2")
        .ok(messages_page(&newest_first[115..200]).end_token("p3")).mount().await;
    server.mock_room_messages().match_from("p3")
        .ok(messages_page(&newest_first[200..])).mount().await;

    let room = client.get_room(room()).unwrap();
    let tail = unread_gap_events(&room, 0, &|| true).await;
    let ids: Vec<String> = tail.iter().map(|e| e.event_id().unwrap().to_string()).collect();
    assert_eq!(ids.len(), 240);
    assert_eq!(
        (ids[0].as_str(), ids[10].as_str(), ids[239].as_str()),
        ("$g0", "$g10", "$g239")
    );
    let verdicts = push_verdict::SyncVerdicts::default();
    let mention = held_event_json(&room, &tail[10], true, &verdicts).await.expect("the deep mention");
    assert_eq!((mention["event_id"].as_str(), mention["mentions_me"].as_bool()), (Some("$g10"), Some(true)));
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn the_first_page_stop_does_not_hide_a_deeper_mention() {
    let server = MatrixMockServer::new().await;
    let client = plain_room(&server).await;
    let mut response = v5::Response::new("1".to_owned());
    let mut entry = v5::response::Room::default();
    entry.timeline = vec![Raw::from_json_string(
        message(ALICE, "$live", "newest", 9000).to_string(),
    ).unwrap()];
    entry.unread_notifications.notification_count = Some(1u32.into());
    response.rooms.insert(room().to_owned(), entry);
    client
        .process_sliding_sync_test_helper(&response, &RequestedRequiredStates::default())
        .await
        .unwrap();

    let mut newest_first = Vec::new();
    for i in (0..60u64).rev() {
        let mut event = message(ALICE, &format!("$g{i}"), "gap line", 2000 + i);
        if i == 15 {
            event["content"]["m.mentions"] = json!({"user_ids": [ME]});
        }
        newest_first.push(event);
    }
    newest_first.push(message(ME, "$mine", "my last words", 1000));
    server.mock_room_messages().match_limit(30)
        .ok(messages_page(&newest_first[..30]).end_token("p1")).mount().await;
    server.mock_room_messages().match_from("p1")
        .ok(messages_page(&newest_first[30..])).mount().await;

    let room = client.get_room(room()).unwrap();
    let tail = unread_gap_events(&room, 0, &|| true).await;
    let ids: Vec<String> = tail.iter().map(|e| e.event_id().unwrap().to_string()).collect();
    assert_eq!(ids.len(), 60);
    assert_eq!(ids[15].as_str(), "$g15");
    let verdicts = push_verdict::SyncVerdicts::default();
    let mention = held_event_json(&room, &tail[15], true, &verdicts).await.expect("the mention past the first page");
    assert_eq!((mention["event_id"].as_str(), mention["mentions_me"].as_bool()), (Some("$g15"), Some(true)));
}

async fn sync_limited(client: &Client, room: &RoomId, event: serde_json::Value, pos: &str, limited: bool) {
    let mut response = v5::Response::new(pos.to_owned());
    let mut entry = v5::response::Room::default();
    entry.timeline = vec![Raw::from_json_string(event.to_string()).unwrap()];
    entry.limited = limited;
    response.rooms.insert(room.to_owned(), entry);
    client
        .process_sliding_sync_test_helper(&response, &RequestedRequiredStates::default())
        .await
        .unwrap();
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_limited_sync_reports_a_gap_only_when_it_may_hide_unread_events() {
    let server = MatrixMockServer::new().await;
    let client = plain_room(&server).await;
    let events: Queue = Arc::new(Mutex::new(VecDeque::new()));
    let notify = Arc::new(syncnotify::SyncNotify::default());
    let timelines = Arc::new(timeline::TimelineRegistry::new(Arc::clone(&events)));
    let watch = spawn_unread_gap_watch(&client, &events, &notify, &timelines, tokio::runtime::Handle::current());
    let gaps = || -> Vec<String> {
        events
            .lock()
            .unwrap()
            .iter()
            .map(|raw| serde_json::from_str::<serde_json::Value>(raw).unwrap())
            .filter(|row| row["type"] == "room_gap")
            .map(|row| row["room_id"].as_str().unwrap().to_owned())
            .collect()
    };
    sync_limited(&client, room_id!("!own:localhost"), message(ME, "$b", "my own", 2000), "1", true).await;
    sync_limited(&client, room_id!("!whole:localhost"), message(ALICE, "$c", "no gap", 3000), "2", false).await;
    sync_limited(&client, room(), message(ALICE, "$a", "after a gap", 1000), "3", true).await;
    sync_limited(&client, room(), message(ALICE, "$d", "the same gap, still arriving", 4000), "4", true).await;
    let done = || events.lock().unwrap().iter().filter(|raw| raw.contains("unread_fetch_done")).count();
    let deadline = Instant::now() + Duration::from_secs(40);
    while done() == 0 {
        assert!(Instant::now() < deadline, "the gap was never fetched");
        tokio::time::sleep(Duration::from_millis(20)).await;
    }
    tokio::time::sleep(Duration::from_millis(500)).await;
    assert_eq!(gaps(), [ROOM]);
    assert_eq!(done(), 1);
    watch.abort();
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_forged_mention_edit_inside_the_gap_is_not_fetched_as_evidence() {
    let server = MatrixMockServer::new().await;
    let (client, alice) = encrypted_room(&server).await;
    sync(&client, vec![seal(&alice, message(ALICE, "$live", "newest", 9000)).await], "1").await;
    let mut real = message(ALICE, "$real", "a real mention", 4000);
    real["content"]["m.mentions"] = json!({"user_ids": [ME]});
    let page = vec![
        seal(&alice, real).await,
        edit(ALICE, "$forged", "$original", "FORGED words", 3000),
        seal(&alice, message(ALICE, "$original", "original words", 2000)).await,
        message(ME, "$mine", "my last words", 1000),
    ];
    server.mock_room_messages().ok(messages_page(&page)).mount().await;

    let events: Queue = Arc::new(Mutex::new(VecDeque::new()));
    let room = client.get_room(room()).unwrap();
    let notify = syncnotify::SyncNotify::default();
    enqueue_unread_gap_events(&room, 0, &events, &notify, 0, &|| true, false).await;
    let rows: Vec<serde_json::Value> =
        events.lock().unwrap().iter().map(|raw| serde_json::from_str(raw).unwrap()).collect();
    assert!(!rows.iter().any(|row| row.to_string().contains("FORGED")), "{rows:?}");
    let (done, fetched) = rows.split_last().expect("the fetch reported its end");
    assert_eq!((done["type"].as_str(), done["room_id"].as_str()), (Some("unread_fetch_done"), Some(ROOM)));
    let ids: Vec<&str> = fetched.iter().map(|row| row["event"]["event_id"].as_str().unwrap()).collect();
    assert_eq!(ids, ["$original", "$real"]);
    for row in fetched {
        assert_eq!((row["type"].as_str(), row["event"]["fetched"].as_bool(), row["event"]["backlog"].as_bool()),
            (Some("timeline_event"), Some(true), Some(true)));
    }
    assert_eq!(fetched[1]["event"]["mentions_me"], true);
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn dropped_room_updates_sweep_the_rooms_that_hold_unread_events() {
    let server = MatrixMockServer::new().await;
    let client = plain_room(&server).await;
    let mut response = v5::Response::new("1".to_owned());
    let mut unread = v5::response::Room::default();
    unread.timeline = vec![Raw::from_json_string(message(ALICE, "$a", "unseen", 1000).to_string()).unwrap()];
    unread.unread_notifications.notification_count = Some(3u32.into());
    response.rooms.insert(room().to_owned(), unread);
    let mut muted = v5::response::Room::default();
    muted.timeline = vec![Raw::from_json_string(message(ALICE, "$m", "unseen", 1500).to_string()).unwrap()];
    muted.unread_notifications.notification_count = Some(3u32.into());
    response.rooms.insert(room_id!("!muted:localhost").to_owned(), muted);
    response.extensions.account_data.global.push(
        Raw::from_json_string(
            json!({"type": "m.push_rules", "content": {"global": {"override": [{
                "rule_id": "!muted:localhost", "default": false, "enabled": true, "actions": [],
                "conditions": [{"kind": "event_match", "key": "room_id", "pattern": "!muted:localhost"}],
            }]}}})
            .to_string(),
        )
        .unwrap(),
    );
    let mut read = v5::response::Room::default();
    read.timeline = vec![Raw::from_json_string(message(ME, "$b", "my own", 2000).to_string()).unwrap()];
    response.rooms.insert(room_id!("!read:localhost").to_owned(), read);
    client
        .process_sliding_sync_test_helper(&response, &RequestedRequiredStates::default())
        .await
        .unwrap();

    let muted = client.get_room(room_id!("!muted:localhost")).unwrap();
    assert!(may_hold_unread(&muted), "the muted room must be skipped for its mute, not for being read");

    let (updates, receiver) = tokio::sync::broadcast::channel(1);
    for _ in 0..3 {
        updates.send(matrix_sdk::sync::RoomUpdates::default()).unwrap();
    }
    let events: Queue = Arc::new(Mutex::new(VecDeque::new()));
    let notify = Arc::new(syncnotify::SyncNotify::default());
    let watch = spawn_unread_gap_watch_on(&client, &events, receiver, notify, 0, || true, tokio::runtime::Handle::current());
    let rows = || -> Vec<serde_json::Value> {
        events.lock().unwrap().iter().map(|raw| serde_json::from_str(raw).unwrap()).collect()
    };
    let deadline = Instant::now() + Duration::from_secs(40);
    while !rows().iter().any(|row| row["type"] == "unread_fetch_done") {
        assert!(Instant::now() < deadline, "the lag was never swept: {:?}", rows());
        tokio::time::sleep(Duration::from_millis(20)).await;
    }
    tokio::time::sleep(Duration::from_millis(500)).await;
    let rows = rows();
    let gaps: Vec<&str> = rows.iter().filter(|row| row["type"] == "room_gap")
        .map(|row| row["room_id"].as_str().unwrap()).collect();
    assert_eq!(gaps, [ROOM]);
    let traces: Vec<&str> = rows.iter().filter(|row| row["type"] == "rust_trace")
        .map(|row| row["line"].as_str().unwrap()).collect();
    assert_eq!(traces, ["room updates lagged, dropped 2: sweeping unread rooms"]);
    watch.abort();
    drop(updates);
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn stopping_the_watch_persists_the_newest_mark() {
    let server = MatrixMockServer::new().await;
    let client = plain_room(&server).await;
    let seeded = push_verdict::now_ms();
    let _ = client
        .state_store()
        .set_custom_value_no_read(LAST_ROOM_UPDATE_KEY, seeded.to_string().into_bytes())
        .await;
    let (updates, receiver) = tokio::sync::broadcast::channel(4);
    let events: Queue = Arc::new(Mutex::new(VecDeque::new()));
    let notify = Arc::new(syncnotify::SyncNotify::default());
    let watch = spawn_unread_gap_watch_on(&client, &events, receiver, notify, 0, || true, tokio::runtime::Handle::current());
    tokio::time::sleep(Duration::from_millis(50)).await;
    updates.send(matrix_sdk::sync::RoomUpdates::default()).unwrap();
    tokio::time::sleep(Duration::from_millis(500)).await;
    watch.abort();
    let deadline = Instant::now() + Duration::from_secs(5);
    loop {
        let value = client
            .state_store()
            .get_custom_value(LAST_ROOM_UPDATE_KEY)
            .await
            .ok()
            .flatten()
            .and_then(|bytes| String::from_utf8(bytes).ok())
            .and_then(|text| text.parse::<u64>().ok());
        if let Some(value) = value {
            if value > seeded {
                assert!(value <= push_verdict::now_ms() + 1_000);
                break;
            }
        }
        assert!(
            Instant::now() < deadline,
            "stopping the watch did not persist a newer mark (seeded {seeded}, got {value:?})"
        );
        tokio::time::sleep(Duration::from_millis(10)).await;
    }
    drop(updates);
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn the_watch_mark_survives_dropping_the_watch_runtime() {
    let server = MatrixMockServer::new().await;
    let client = plain_room(&server).await;
    let seeded = push_verdict::now_ms();
    let _ = client
        .state_store()
        .set_custom_value_no_read(LAST_ROOM_UPDATE_KEY, seeded.to_string().into_bytes())
        .await;
    let (updates, receiver) = tokio::sync::broadcast::channel(4);
    let events: Queue = Arc::new(Mutex::new(VecDeque::new()));
    let notify = Arc::new(syncnotify::SyncNotify::default());
    let persist_handle = tokio::runtime::Handle::current();
    let watch_client = client.clone();
    let helper = std::thread::spawn(move || {
        let runtime = tokio::runtime::Builder::new_current_thread()
            .enable_all()
            .build()
            .expect("watch runtime");
        runtime.block_on(async move {
            let watch = spawn_unread_gap_watch_on(
                &watch_client, &events, receiver, notify, 0, || true, persist_handle,
            );
            tokio::time::sleep(Duration::from_millis(50)).await;
            let _ = updates.send(matrix_sdk::sync::RoomUpdates::default());
            tokio::time::sleep(Duration::from_millis(500)).await;
            watch.abort();
        });
        drop(runtime);
    });
    tokio::task::spawn_blocking(move || {
        let _ = helper.join();
    })
    .await
    .expect("helper join task");
    let deadline = Instant::now() + Duration::from_secs(5);
    loop {
        let value = client
            .state_store()
            .get_custom_value(LAST_ROOM_UPDATE_KEY)
            .await
            .ok()
            .flatten()
            .and_then(|bytes| String::from_utf8(bytes).ok())
            .and_then(|text| text.parse::<u64>().ok());
        if let Some(value) = value {
            if value > seeded {
                assert!(value <= push_verdict::now_ms() + 1_000);
                break;
            }
        }
        assert!(
            Instant::now() < deadline,
            "the mark did not survive dropping the watch runtime (seeded {seeded}, got {value:?})"
        );
        tokio::time::sleep(Duration::from_millis(10)).await;
    }
}

#[tokio::test(flavor = "multi_thread", worker_threads = 4)]
async fn a_background_client_fetches_a_mention_hidden_in_a_limited_sync_gap() {
    let _labs = crate::labs::LabsTestGuard::enabled();
    let server = MatrixMockServer::new().await;
    server.mock_crypto_endpoints_preset().await;
    let (client, alice) = encrypted_room(&server).await;
    let now = push_verdict::now_ms();
    sync(&client, vec![seal(&alice, message(ALICE, "$live", "newest", now)).await], "1").await;
    cached(&client, "$live").await;
    let mut hidden = message(ALICE, "$mention", "hidden mention", now - 1000);
    hidden["content"]["m.mentions"] = json!({"user_ids": [ME]});
    let page = vec![
        seal(&alice, hidden).await,
        message(ME, "$mine", "my last words", now - 2000),
    ];
    server.mock_room_messages().ok(messages_page(&page)).mount().await;
    {
        use wiremock::{
            matchers::{method, path},
            Mock, ResponseTemplate,
        };
        Mock::given(method("GET"))
            .and(path("/_matrix/client/v3/sync"))
            .respond_with(|_request: &wiremock::Request| {
                std::thread::sleep(Duration::from_millis(200));
                ResponseTemplate::new(200).set_body_json(json!({"next_batch": "s-bg"}))
            })
            .mount(server.server())
            .await;
    }

    let events: Queue = Arc::new(Mutex::new(VecDeque::new()));
    let commands: Queue = Arc::new(Mutex::new(VecDeque::new()));
    let profile = crate::labs::parse_profile(
        &json!({
            "v": 1, "slot": "t0",
            "require_account": {"user_id": ME, "device_id": "TESTDEVICE"},
            "strict_trust": false, "receipt_privacy": 2, "index_all_hold": 0,
            "floor_ms": 0, "local_rule_rooms": [], "max_blocking_threads": 8,
            "sqlite": "low_memory", "retry_limit": 3, "max_retry_time_ms": 30000,
            "watch_cap": 3
        })
        .to_string(),
    )
    .unwrap();
    let state = Arc::new(crate::bgsession::BgState::new(
        profile,
        Arc::new(Mutex::new(None)),
        &events,
        &commands,
    ));
    crate::bgsession::register(&events, &commands, &state);

    let (cancel_tx, cancel_rx) = tokio::sync::oneshot::channel();
    let timelines = Arc::new(timeline::TimelineRegistry::new(Arc::clone(&events)));
    let verification_live: VerificationLive = Arc::new(|| false);
    let run = tokio::spawn(run_authoritative_sync(
        client.clone(),
        Arc::clone(&events),
        Arc::new(Mutex::new(None)),
        Arc::new(Mutex::new(Default::default())),
        Arc::new(indexall::Control::new(std::path::Path::new(""))),
        Arc::new(std::sync::atomic::AtomicBool::new(false)),
        Arc::new(Mutex::new(SyncMode::Probing)),
        Arc::new(Mutex::new(None)),
        Arc::new(Mutex::new(None)),
        Arc::new(Mutex::new(Default::default())),
        timelines,
        Arc::new(std::sync::atomic::AtomicBool::new(false)),
        Arc::new(Mutex::new(None)),
        verification_live,
        Arc::new(syncnotify::SyncNotify::default()),
        Arc::new(Mutex::new(crate::sticky::StickyStore::new(0))),
        0,
        0,
        crate::labs::TrustPolicy::default(),
        tokio::runtime::Handle::current(),
        cancel_rx,
    ));
    tokio::time::sleep(Duration::from_millis(300)).await;
    for i in 0..5u64 {
        sync_limited(
            &client,
            room(),
            message(ALICE, &format!("$after{i}"), "after a gap", now + i * 1000),
            &format!("inj{i}"),
            true,
        )
        .await;
        tokio::time::sleep(Duration::from_millis(300)).await;
    }
    let rows = |events: &Queue| -> Vec<serde_json::Value> {
        events
            .lock()
            .unwrap()
            .iter()
            .map(|raw| serde_json::from_str(raw).unwrap())
            .collect()
    };
    let deadline = Instant::now() + Duration::from_secs(40);
    let mention = loop {
        let found = rows(&events).into_iter().find(|row| {
            row["type"] == "timeline_event" && row["event"]["event_id"] == "$mention"
        });
        if found.is_some() {
            break found.unwrap();
        }
        assert!(Instant::now() < deadline, "the hidden mention was never fetched: {:?}", rows(&events));
        tokio::time::sleep(Duration::from_millis(100)).await;
    };
    assert_eq!(mention["room_id"], ROOM);
    assert_eq!(mention["event"]["mentions_me"], true);
    assert_eq!(mention["event"]["fetched"], true);
    let _ = cancel_tx.send(());
    let _ = tokio::time::timeout(Duration::from_secs(10), run).await;
    crate::bgsession::unregister(&events, &commands);
}
