use super::*;
use matrix_sdk::ruma::room_id;
use std::ffi::{CStr, CString, c_void};
use std::io::{Read as _, Write as _};
use std::net::{TcpListener, TcpStream};
use std::path::PathBuf;
use std::sync::atomic::{AtomicU64, Ordering as AtomicOrdering};
use std::time::{Duration, Instant};

const ME: &str = "@example:localhost";
const ALICE: &str = "@alice:localhost";

fn msg(id: &str, ts: u64) -> serde_json::Value {
    json!({"type":"m.room.message","event_id":id,"sender":ALICE,"origin_server_ts":ts,
        "content":{"msgtype":"m.text","body":id}})
}

fn receipt(event_id: &str, thread: Option<&str>) -> serde_json::Value {
    let mut entry = json!({"ts": 1});
    if let Some(t) = thread {
        entry["thread_id"] = json!(t);
    }
    json!({"type":"m.receipt","content":{event_id:{"m.read":{ME: entry}}}})
}

struct Srv {
    bodies: Arc<Mutex<VecDeque<String>>>,
    addr: String,
    refused_receipts: Arc<Mutex<std::collections::HashSet<String>>>,
    receipt_reqs: Arc<Mutex<Vec<String>>>,
}

fn read_request(stream: &mut TcpStream) -> String {
    let mut buf = Vec::new();
    let mut chunk = [0u8; 4096];
    let head_end = loop {
        let n = stream.read(&mut chunk).unwrap_or(0);
        if n == 0 {
            return String::new();
        }
        buf.extend_from_slice(&chunk[..n]);
        if let Some(pos) = buf.windows(4).position(|w| w == b"\r\n\r\n") {
            break pos + 4;
        }
    };
    let head = String::from_utf8_lossy(&buf[..head_end]).to_string();
    let length = head
        .lines()
        .find_map(|line| {
            line.to_ascii_lowercase()
                .strip_prefix("content-length:")
                .map(|v| v.trim().parse::<usize>().unwrap_or(0))
        })
        .unwrap_or(0);
    while buf.len() < head_end + length {
        let n = stream.read(&mut chunk).unwrap_or(0);
        if n == 0 {
            break;
        }
        buf.extend_from_slice(&chunk[..n]);
    }
    let first = head.lines().next().unwrap_or("").to_owned();
    let body = String::from_utf8_lossy(&buf[head_end..(head_end + length).min(buf.len())])
        .into_owned();
    format!("{first}\n{body}")
}

fn respond(stream: &mut TcpStream, status: &str, payload: &str) {
    let response = format!(
        "HTTP/1.1 {status}\r\nContent-Type: application/json\r\nConnection: close\r\nContent-Length: {}\r\n\r\n{}",
        payload.len(),
        payload
    );
    let _ = stream.write_all(response.as_bytes());
    let _ = stream.flush();
}

fn serve() -> Srv {
    let bodies: Arc<Mutex<VecDeque<String>>> = Arc::new(Mutex::new(VecDeque::new()));
    let refused_receipts = Arc::new(Mutex::new(std::collections::HashSet::new()));
    let receipt_reqs: Arc<Mutex<Vec<String>>> = Arc::new(Mutex::new(Vec::new()));
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let addr = listener.local_addr().unwrap().to_string();
    let queue = Arc::clone(&bodies);
    let refused = Arc::clone(&refused_receipts);
    let recorded = Arc::clone(&receipt_reqs);
    std::thread::spawn(move || {
        for stream in listener.incoming() {
            let Ok(mut stream) = stream else { break };
            let queue = Arc::clone(&queue);
            let refused = Arc::clone(&refused);
            let recorded = Arc::clone(&recorded);
            std::thread::spawn(move || {
                let line = read_request(&mut stream);
                let target = line.split_whitespace().nth(1).unwrap_or("").to_owned();
                let path = target.split('?').next().unwrap_or("").to_owned();
                if path.contains("/receipt/") || path.ends_with("/read_markers") {
                    recorded.lock().unwrap().push(line.clone());
                }
                if path == "/_matrix/client/versions" {
                    respond(&mut stream, "200 OK",
                            r#"{"versions":["v1.1","v1.11"],"unstable_features":{}}"#);
                } else if path.ends_with("/sync") {
                    let body = queue.lock().unwrap().pop_front()
                        .unwrap_or_else(|| r#"{"next_batch":"idle"}"#.to_owned());
                    respond(&mut stream, "200 OK", &body);
                } else if path.contains("/receipt/") {
                    let event = path.rsplit('/').next().unwrap_or("")
                        .replace("%24", "$").replace("%21", "!");
                    if refused.lock().unwrap().contains(&event) {
                        respond(&mut stream, "403 Forbidden",
                                r#"{"errcode":"M_FORBIDDEN","error":"refused"}"#);
                    } else {
                        respond(&mut stream, "200 OK", "{}");
                    }
                } else if path.ends_with("/read_markers") {
                    respond(&mut stream, "200 OK", "{}");
                } else {
                    respond(&mut stream, "404 Not Found",
                            r#"{"errcode":"M_UNRECOGNIZED","error":"not served"}"#);
                }
            });
        }
    });
    Srv { bodies, addr, refused_receipts, receipt_reqs }
}

async fn sync_with_server_counts(client: &Client, srv: &Srv,
                                   events: Vec<serde_json::Value>,
                                   rcpt: Option<serde_json::Value>, pos: &str,
                                   counts: Option<(u64, u64)>) {
    let mut room = json!({"timeline":{"events":events,"limited":false,"prev_batch":format!("p{pos}")},
        "state":{"events":[]},"ephemeral":{"events":[]},"account_data":{"events":[]}});
    if let Some(r) = rcpt {
        room["ephemeral"]["events"] = json!([r]);
    }
    if let Some((notification_count, highlight_count)) = counts {
        room["unread_notifications"] = json!({
            "notification_count": notification_count,
            "highlight_count": highlight_count,
        });
    }
    let body = json!({"next_batch": format!("s{pos}"), "rooms":{"join":{ "!unread:localhost": room }}});
    srv.bodies.lock().unwrap().push_back(body.to_string());
    if let Err(e) = client.sync_once(matrix_sdk::config::SyncSettings::default()).await {
        eprintln!("sync {pos}: {e}");
    }
}

async fn sync(client: &Client, srv: &Srv, events: Vec<serde_json::Value>,
              rcpt: Option<serde_json::Value>, pos: &str) {
    sync_with_server_counts(client, srv, events, rcpt, pos, None).await;
}

async fn wait_for_newest_cached(client: &Client, event_id: &str) {
    let room = client.get_room(room_id!("!unread:localhost")).unwrap();
    let deadline = Instant::now() + Duration::from_millis(1500);
    while Instant::now() < deadline {
        if crate::newest_cached_event_id(&room).await
            .is_some_and(|newest| newest.as_str() == event_id)
        {
            return;
        }
        tokio::time::sleep(Duration::from_millis(25)).await;
    }
    panic!("event {event_id} never reached the cache");
}

async fn settled_unread(client: &Client) -> u64 {
    let Some(room) = client.get_room(room_id!("!unread:localhost")) else { return 999 };
    let deadline = Instant::now() + Duration::from_millis(1500);
    let mut last = room.num_unread_messages();
    let mut stable_since = Instant::now();
    while Instant::now() < deadline {
        tokio::time::sleep(Duration::from_millis(25)).await;
        let now = room.num_unread_messages();
        if now != last {
            last = now;
            stable_since = Instant::now();
        } else if stable_since.elapsed() > Duration::from_millis(300) {
            break;
        }
    }
    last
}

async fn client() -> (Srv, Client) {
    let srv = serve();
    let client = Client::builder()
        .homeserver_url(format!("http://{}", srv.addr))
        .with_threading_support(matrix_sdk::ThreadingSupport::Enabled { with_subscriptions: false })
        .build()
        .await
        .unwrap();
    client
        .matrix_auth()
        .restore_session(
            matrix_sdk::authentication::matrix::MatrixSession {
                meta: matrix_sdk::SessionMeta {
                    user_id: matrix_sdk::ruma::OwnedUserId::try_from(ME).unwrap(),
                    device_id: matrix_sdk::ruma::OwnedDeviceId::from("PROBE"),
                },
                tokens: matrix_sdk::SessionTokens {
                    access_token: "t".to_owned(),
                    refresh_token: None,
                },
            },
            matrix_sdk::store::RoomLoadSettings::default(),
        )
        .await
        .unwrap();
    (srv, client)
}

static NEXT_BRIDGE: AtomicU64 = AtomicU64::new(0);

struct Bridge {
    handle: usize,
    dir: PathBuf,
}

impl Bridge {
    fn handle(&self) -> *mut c_void {
        self.handle as *mut c_void
    }
}

impl Drop for Bridge {
    fn drop(&mut self) {
        unsafe { crate::mx_rust_destroy(self.handle()) };
        let _ = std::fs::remove_dir_all(&self.dir);
    }
}

fn bridge(client: &Client) -> Bridge {
    let dir = std::env::temp_dir().join(format!(
        "lightning-unread-bridge-{}-{}",
        std::process::id(),
        NEXT_BRIDGE.fetch_add(1, AtomicOrdering::Relaxed),
    ));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).expect("store dir");
    let store = CString::new(dir.to_string_lossy().as_ref()).expect("store path");
    let handle = crate::mx_rust_create(store.as_ptr());
    assert!(!handle.is_null(), "bridge handle");
    let state = unsafe { &*(handle as *const crate::RustClient) };
    *state.client.lock().unwrap() = Some(client.clone());
    Bridge { handle: handle as usize, dir }
}

fn take_string(ptr: *mut std::ffi::c_char) -> String {
    if ptr.is_null() {
        return String::new();
    }
    let text = unsafe { CStr::from_ptr(ptr) }.to_string_lossy().into_owned();
    unsafe { crate::mx_rust_free_cstring(ptr) };
    text
}

async fn wait_for_queued(bridge: &Bridge, kind: &str) -> serde_json::Value {
    let state = unsafe { &*(bridge.handle() as *const crate::RustClient) };
    let deadline = Instant::now() + Duration::from_millis(3000);
    while Instant::now() < deadline {
        let queued: Vec<String> = state.events.lock().unwrap().drain(..).collect();
        for raw in queued {
            let value: serde_json::Value = serde_json::from_str(&raw).expect("queued JSON");
            if value["type"] == kind {
                return value;
            }
        }
        tokio::time::sleep(Duration::from_millis(10)).await;
    }
    panic!("no {kind} event was queued");
}

async fn wait_thread_item(bridge: &Bridge, root: &str, event_id: &str) {
    let state = unsafe { &*(bridge.handle() as *const crate::RustClient) };
    let deadline = Instant::now() + Duration::from_secs(10);
    loop {
        let ready = match state.timelines.thread_timeline_for("!unread:localhost", root) {
            Some((timeline, _, _)) => timeline.items().await.iter().any(|item| {
                item.as_event()
                    .and_then(|event| event.event_id())
                    .is_some_and(|id| id.to_string() == event_id)
            }),
            None => false,
        };
        if ready {
            return;
        }
        assert!(Instant::now() < deadline, "thread timeline never showed {event_id}");
        tokio::time::sleep(Duration::from_millis(25)).await;
    }
}

fn thread_reply(id: &str, sender: &str, ts: u64) -> serde_json::Value {
    json!({"type":"m.room.message","event_id":id,"sender":sender,
        "origin_server_ts":ts,"content":{"msgtype":"m.text","body":id,
        "m.relates_to":{"rel_type":"m.thread","event_id":"$root",
            "is_falling_back":true,"m.in_reply_to":{"event_id":"$root"}}}})
}

async fn latest_visible(client: &Client) -> Option<String> {
    let room = client.get_room(room_id!("!unread:localhost")).unwrap();
    let timeline = TimelineBuilder::new(&room)
        .event_filter(lightning_event_filter)
        .with_focus(TimelineFocus::Live { hide_threaded_events: true })
        .build()
        .await
        .unwrap();
    tokio::time::sleep(Duration::from_millis(200)).await;
    timeline
        .items()
        .await
        .iter()
        .rev()
        .find_map(|item| item.as_event()?.event_id().map(|e| e.to_string()))
}

async fn read_then_receipt_where_lightning_puts_it(after: Vec<serde_json::Value>) -> u64 {
    let (srv, client) = client().await;
    let start = json!({"type":"org.matrix.msc3381.poll.start","event_id":"$poll","sender":ALICE,
        "origin_server_ts":1,"content":{"org.matrix.msc1767.text":"q",
        "org.matrix.msc3381.poll.start":{"kind":"org.matrix.msc3381.poll.disclosed",
            "max_selections":1,"question":{"org.matrix.msc1767.text":"q"},
            "answers":[{"id":"a","org.matrix.msc1767.text":"a"},
                       {"id":"b","org.matrix.msc1767.text":"b"}]}}});
    sync(&client, &srv, vec![start, msg("$m2", 2)], Some(receipt("$m2", Some("main"))), "1").await;
    assert_eq!(settled_unread(&client).await, 0, "the room starts read");
    sync(&client, &srv, after, None, "2").await;
    let row = latest_visible(&client).await.expect("a visible row");
    assert_eq!(row, "$m2", "the new event drew a row of its own");
    let room = client.get_room(room_id!("!unread:localhost")).unwrap();
    let target = crate::in_room_receipt_target(
        &room, matrix_sdk::ruma::OwnedEventId::try_from(row).unwrap()).await;
    sync(&client, &srv, vec![], Some(receipt(target.as_str(), Some("main"))), "3").await;
    settled_unread(&client).await
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn our_receipt_on_the_newest_event_refreshes_the_row_cleared_before_the_sync() {
    let (srv, client) = client().await;
    sync_with_server_counts(&client, &srv, vec![msg("$m1", 1), msg("$m2", 2)],
                            None, "1", Some((2, 0))).await;
    wait_for_newest_cached(&client, "$m2").await;
    let room = client.get_room(room_id!("!unread:localhost")).unwrap();
    let before = crate::room_payload(&room).await;
    assert_eq!(before["unread_count"], 2, "the server's count is shown at first: {before}");

    let target = matrix_sdk::ruma::EventId::parse("$m2").unwrap();
    let (after, cleared) = crate::room_payload_after_receipt(&room, &*target, false).await;
    assert!(cleared, "the receipt names the newest cached event");
    assert_eq!(after["unread_count"], 0, "the row follows our receipt: {after}");
    assert_eq!(after["highlight_count"], 0, "{after}");
    assert_eq!(after["has_unread_messages"], false, "{after}");
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn an_older_receipt_does_not_clear_a_row_with_a_newer_event() {
    let (srv, client) = client().await;
    sync_with_server_counts(&client, &srv, vec![msg("$m1", 1), msg("$m2", 2)],
                            None, "1", Some((2, 0))).await;
    wait_for_newest_cached(&client, "$m2").await;
    let room = client.get_room(room_id!("!unread:localhost")).unwrap();
    let target = matrix_sdk::ruma::EventId::parse("$m1").unwrap();
    let (after, cleared) = crate::room_payload_after_receipt(&room, &*target, false).await;
    assert!(!cleared, "the newest event is not covered");
    assert_eq!(after["unread_count"], 2, "the unseen message keeps its badge: {after}");
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn an_ended_poll_after_the_newest_row_does_not_leave_the_room_unread() {
    let end = json!({"type":"org.matrix.msc3381.poll.end","event_id":"$end","sender":ALICE,
        "origin_server_ts":3,"content":{"org.matrix.msc1767.text":"ended",
        "m.relates_to":{"rel_type":"m.reference","event_id":"$poll"}}});
    assert_eq!(read_then_receipt_where_lightning_puts_it(vec![end]).await, 0);
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_stable_poll_is_a_row_and_its_receipt_reads_the_room() {
    let (srv, client) = client().await;
    sync(&client, &srv, vec![msg("$m2", 2)], Some(receipt("$m2", Some("main"))), "1").await;
    assert_eq!(settled_unread(&client).await, 0, "the room starts read");
    let start = json!({"type":"m.poll.start","event_id":"$ps","sender":ALICE,
        "origin_server_ts":3,"content":{"m.text":[{"body":"q"}],
        "m.poll":{"kind":"m.disclosed","max_selections":1,"question":{"m.text":[{"body":"q"}]},
        "answers":[{"m.id":"a","m.text":[{"body":"a"}]},{"m.id":"b","m.text":[{"body":"b"}]}]}}});
    sync(&client, &srv, vec![start], None, "2").await;
    let row = latest_visible(&client).await.expect("a visible row");
    assert_eq!(row, "$ps", "a stable poll draws a row of its own");
    let room = client.get_room(room_id!("!unread:localhost")).unwrap();
    let target = crate::in_room_receipt_target(
        &room, matrix_sdk::ruma::OwnedEventId::try_from(row).unwrap()).await;
    assert_eq!(target.as_str(), "$ps");
    sync(&client, &srv, vec![], Some(receipt(target.as_str(), Some("main"))), "3").await;
    assert_eq!(settled_unread(&client).await, 0);
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_stable_poll_start_no_row_shows_does_not_leave_the_room_unread() {
    let edit = json!({"type":"m.poll.start","event_id":"$pe","sender":ALICE,
        "origin_server_ts":3,"content":{"m.text":[{"body":"q2"}],
        "m.relates_to":{"rel_type":"m.replace","event_id":"$old"},
        "m.new_content":{"m.text":[{"body":"q2"}],
            "m.poll":{"kind":"m.disclosed","max_selections":1,"question":{"m.text":[{"body":"q2"}]},
            "answers":[{"m.id":"a","m.text":[{"body":"a"}]},{"m.id":"b","m.text":[{"body":"b"}]}]}},
        "m.poll":{"kind":"m.disclosed","max_selections":1,"question":{"m.text":[{"body":"q2"}]},
        "answers":[{"m.id":"a","m.text":[{"body":"a"}]},{"m.id":"b","m.text":[{"body":"b"}]}]}}});
    assert_eq!(read_then_receipt_where_lightning_puts_it(vec![edit]).await, 0);
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn an_accepted_receipt_through_the_bridge_enqueues_a_cleared_row() {
    let (srv, client) = client().await;
    sync_with_server_counts(&client, &srv, vec![msg("$m1", 1), msg("$m2", 2)],
                            None, "1", Some((2, 0))).await;
    wait_for_newest_cached(&client, "$m2").await;
    let bridge = bridge(&client);
    let room = CString::new("!unread:localhost").unwrap();
    let event = CString::new("$m2").unwrap();
    let result = unsafe {
        crate::mx_rust_send_read_receipt(bridge.handle(), room.as_ptr(), event.as_ptr())
    };
    assert_eq!(take_string(result), "");

    let refreshed = wait_for_queued(&bridge, "room_refreshed").await;
    assert_eq!(refreshed["room"]["unread_count"], 0, "{refreshed}");
    assert_eq!(refreshed["room"]["highlight_count"], 0, "{refreshed}");
    assert_eq!(refreshed["room"]["has_unread_messages"], false, "{refreshed}");
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_refused_moved_receipt_keeps_the_row_for_the_accepted_original() {
    let (srv, client) = client().await;
    let reaction = json!({"type":"m.reaction","event_id":"$react","sender":ALICE,
        "origin_server_ts":3,"content":{"m.relates_to":
            {"rel_type":"m.annotation","event_id":"$m2","key":"x"}}});
    sync_with_server_counts(&client, &srv, vec![msg("$m1", 1), msg("$m2", 2), reaction],
                            None, "1", Some((2, 0))).await;
    wait_for_newest_cached(&client, "$react").await;
    srv.refused_receipts.lock().unwrap().insert("$react".to_owned());
    let bridge = bridge(&client);
    let room = CString::new("!unread:localhost").unwrap();
    let event = CString::new("$m2").unwrap();
    let result = unsafe {
        crate::mx_rust_send_read_receipt(bridge.handle(), room.as_ptr(), event.as_ptr())
    };
    assert_eq!(take_string(result), "");

    let refreshed = wait_for_queued(&bridge, "room_refreshed").await;
    assert_eq!(refreshed["room"]["unread_count"], 2,
               "the moved $react receipt was refused, the accepted $m2 does not cover it: {refreshed}");
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn mark_room_read_sends_a_receipt_and_enqueues_a_cleared_row() {
    let (srv, client) = client().await;
    sync_with_server_counts(&client, &srv, vec![msg("$m1", 1), msg("$m2", 2)],
                            None, "1", Some((2, 0))).await;
    wait_for_newest_cached(&client, "$m2").await;
    let bridge = bridge(&client);
    let room = CString::new("!unread:localhost").unwrap();
    let result = unsafe { crate::mx_rust_mark_room_read(bridge.handle(), room.as_ptr()) };
    assert_eq!(take_string(result), "");

    let refreshed = wait_for_queued(&bridge, "room_refreshed").await;
    assert_eq!(refreshed["room"]["unread_count"], 0, "{refreshed}");
    assert_eq!(refreshed["room"]["has_unread_messages"], false, "{refreshed}");
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn thread_mark_read_sends_a_threaded_receipt_at_the_latest_reply() {
    let (srv, client) = client().await;
    let reply = json!({"type":"m.room.message","event_id":"$reply","sender":ALICE,
        "origin_server_ts":2,"content":{"msgtype":"m.text","body":"r",
        "m.relates_to":{"rel_type":"m.thread","event_id":"$root",
            "is_falling_back":true,"m.in_reply_to":{"event_id":"$root"}}}});
    sync(&client, &srv, vec![msg("$root", 1), reply], None, "1").await;
    wait_for_newest_cached(&client, "$reply").await;
    let bridge = bridge(&client);
    let room = CString::new("!unread:localhost").unwrap();
    let root = CString::new("$root").unwrap();
    let opened = unsafe {
        crate::mx_rust_thread_view_open(bridge.handle(), room.as_ptr(), root.as_ptr())
    };
    assert_eq!(take_string(opened), "");
    let state = unsafe { &*(bridge.handle() as *const crate::RustClient) };
    let deadline = Instant::now() + Duration::from_secs(10);
    loop {
        let ready = match state.timelines.thread_timeline_for("!unread:localhost", "$root") {
            Some((timeline, _, _)) => timeline.items().await.iter().any(|item| {
                item.as_event()
                    .and_then(|event| event.event_id())
                    .is_some_and(|id| id.to_string() == "$reply")
            }),
            None => false,
        };
        if ready {
            break;
        }
        assert!(Instant::now() < deadline, "thread timeline never showed the reply");
        tokio::time::sleep(Duration::from_millis(25)).await;
    }
    let result = unsafe {
        crate::mx_rust_thread_mark_read(bridge.handle(), room.as_ptr(), root.as_ptr(), 77)
    };
    assert_eq!(take_string(result), "");

    let advanced = wait_for_queued(&bridge, "thread_read_marker_advanced").await;
    assert_eq!(advanced["op_id"], 77);
    assert_eq!(advanced["thread_root_id"], "$root");

    let reqs = srv.receipt_reqs.lock().unwrap().clone();
    assert!(!reqs.is_empty(), "no receipt request reached the server");
    for req in &reqs {
        if req.contains("/read_markers") {
            assert!(!req.contains("$reply") && !req.contains("%24reply"),
                    "room read-marker at the reply: {req}");
            continue;
        }
        assert!(req.contains("/receipt/m.read/"), "unexpected receipt request: {req}");
        assert!(req.contains("$reply") || req.contains("%24reply"),
                "receipt not at the latest reply: {req}");
        assert!(req.contains("\"thread_id\"") && req.contains("$root"),
                "receipt must carry thread_id == root: {req}");
    }
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn thread_mark_read_never_targets_our_own_latest_reply() {
    let (srv, client) = client().await;
    sync(&client, &srv,
         vec![msg("$root", 1), thread_reply("$reply", ALICE, 2), thread_reply("$mine", ME, 3)],
         None, "1").await;
    wait_for_newest_cached(&client, "$mine").await;
    let bridge = bridge(&client);
    let room = CString::new("!unread:localhost").unwrap();
    let root = CString::new("$root").unwrap();
    let opened = unsafe {
        crate::mx_rust_thread_view_open(bridge.handle(), room.as_ptr(), root.as_ptr())
    };
    assert_eq!(take_string(opened), "");
    wait_thread_item(&bridge, "$root", "$mine").await;
    let result = unsafe {
        crate::mx_rust_thread_mark_read(bridge.handle(), room.as_ptr(), root.as_ptr(), 78)
    };
    assert_eq!(take_string(result), "");
    let advanced = wait_for_queued(&bridge, "thread_read_marker_advanced").await;
    assert_eq!(advanced["op_id"], 78);

    let reqs = srv.receipt_reqs.lock().unwrap().clone();
    for req in &reqs {
        assert!(!req.contains("/receipt/m.read/%24mine") && !req.contains("/receipt/m.read/$mine"),
                "receipt must not target our own event: {req}");
        if req.contains("/receipt/") {
            assert!(req.contains("\"thread_id\"") && req.contains("$root"),
                    "receipt must stay threaded: {req}");
        }
    }
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn thread_mark_read_sends_nothing_when_the_thread_is_already_read() {
    let (srv, client) = client().await;
    sync(&client, &srv, vec![msg("$root", 1), thread_reply("$reply", ALICE, 2)],
         Some(receipt("$reply", Some("$root"))), "1").await;
    wait_for_newest_cached(&client, "$reply").await;
    let bridge = bridge(&client);
    let room = CString::new("!unread:localhost").unwrap();
    let root = CString::new("$root").unwrap();
    let opened = unsafe {
        crate::mx_rust_thread_view_open(bridge.handle(), room.as_ptr(), root.as_ptr())
    };
    assert_eq!(take_string(opened), "");
    wait_thread_item(&bridge, "$root", "$reply").await;
    let result = unsafe {
        crate::mx_rust_thread_mark_read(bridge.handle(), room.as_ptr(), root.as_ptr(), 79)
    };
    assert_eq!(take_string(result), "");
    let advanced = wait_for_queued(&bridge, "thread_read_marker_advanced").await;
    assert_eq!(advanced["op_id"], 79);

    let reqs = srv.receipt_reqs.lock().unwrap().clone();
    let receipt_reqs: Vec<&String> = reqs.iter().filter(|req| req.contains("/receipt/")).collect();
    assert!(receipt_reqs.is_empty(),
            "an already-covered threaded receipt must not be resent: {receipt_reqs:?}");
}
