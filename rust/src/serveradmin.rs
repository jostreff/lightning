
use std::collections::HashMap;
use std::sync::Arc;

use matrix_sdk::ruma::{
    api::client::config::{get_global_account_data, set_global_account_data},
    events::{macros::EventContent, GlobalAccountDataEvent, GlobalAccountDataEventType},
    serde::Raw,
    OwnedUserId, RoomId, UserId,
};
use matrix_sdk::{event_handler::EventHandlerHandle, Client, RoomState};
use serde::{Deserialize, Serialize};
use matrix_sdk_base::RoomInfoNotableUpdateReasons;
use serde_json::json;

use crate::rooms::require_client;
use crate::{enqueue, RustClient};

const ADMIN_REQUEST_TIMEOUT: std::time::Duration = std::time::Duration::from_secs(30);
const ADMIN_DELETE_POLL: std::time::Duration = std::time::Duration::from_secs(2);
const ADMIN_DELETE_FOLLOW: std::time::Duration = std::time::Duration::from_secs(600);
const ADMIN_BODY_CAP: usize = 65_536;
const PENDING_ADMIN_DELETE_RECORD_ATTEMPTS: usize = 3;

pub(crate) async fn mark_deleted_room_left(
    room: &matrix_sdk::BaseRoom,
) -> Result<(), matrix_sdk::StoreError> {
    if matches!(room.state(), RoomState::Left | RoomState::Banned) {
        return Ok(());
    }
    room.update_and_save_room_info(|mut info| {
        info.mark_as_left();
        info.mark_state_partially_synced();
        info.mark_members_missing();
        (info, RoomInfoNotableUpdateReasons::MEMBERSHIP)
    })
    .await
}

pub(crate) const DELETED_ROOMS_TYPE: &str = "org.lightning_matrix.deleted_rooms";
const DELETED_ROOMS_CAP: usize = 100;

#[derive(Clone, Debug, Default, Deserialize, Serialize, EventContent)]
#[ruma_event(type = "org.lightning_matrix.deleted_rooms", kind = GlobalAccountData)]
pub(crate) struct DeletedRoomsEventContent {
    #[serde(default)]
    pub rooms: Vec<String>,
}

pub(crate) fn merge_deleted_rooms(existing: &[String], room_id: &str) -> Vec<String> {
    let mut out: Vec<String> = existing.iter().filter(|r| r.as_str() != room_id).cloned().collect();
    out.push(room_id.to_owned());
    if out.len() > DELETED_ROOMS_CAP {
        out.drain(..out.len() - DELETED_ROOMS_CAP);
    }
    out
}

// Outer `None` is a failed read, `Some(None)` a 404: the two must not be
// merged the same way, or a failed read would overwrite the stored list.
async fn fetch_global_account_data(client: &Client, event_type: &str) -> Option<Option<String>> {
    let own = client.user_id().map(ToOwned::to_owned)?;
    let get = get_global_account_data::v3::Request::new(
        own,
        GlobalAccountDataEventType::from(event_type),
    );
    match client.send(get).with_request_config(account_data_config()).await {
        Ok(r) => Some(Some(r.account_data.json().get().to_owned())),
        Err(err) if err.as_client_api_error().is_some_and(|e| e.status_code.as_u16() == 404) => {
            Some(None)
        }
        Err(_) => None,
    }
}

async fn put_global_account_data(
    client: &Client,
    event_type: &str,
    content: &impl Serialize,
) -> bool {
    let Some(own) = client.user_id().map(ToOwned::to_owned) else { return false };
    let Ok(raw) = Raw::new(content) else { return false };
    let request = set_global_account_data::v3::Request::new_raw(
        own,
        GlobalAccountDataEventType::from(event_type),
        raw.cast_unchecked(),
    );
    client.send(request).with_request_config(account_data_config()).await.is_ok()
}

async fn record_deleted_room(client: &Client, room_id: &str) -> bool {
    let existing: Vec<String> = match fetch_global_account_data(client, DELETED_ROOMS_TYPE).await {
        Some(None) => Vec::new(),
        Some(Some(raw)) => {
            // A blob that does not parse is a failed read, not an empty list:
            // overwriting it would silently drop every room it recorded.
            match serde_json::from_str::<DeletedRoomsEventContent>(&raw) {
                Ok(c) => c.rooms,
                Err(_) => return false,
            }
        }
        None => return false,
    };
    let content = DeletedRoomsEventContent { rooms: merge_deleted_rooms(&existing, room_id) };
    put_global_account_data(client, DELETED_ROOMS_TYPE, &content).await
}

pub(crate) const PENDING_ADMIN_DELETES_TYPE: &str = "org.lightning_matrix.pending_admin_deletes";
const PENDING_ADMIN_DELETES_CAP: usize = 100;

#[derive(Clone, Debug, Default, Deserialize, Serialize, PartialEq, Eq)]
pub(crate) struct PendingAdminDelete {
    pub room_id: String,
    pub delete_id: String,
}

#[derive(Clone, Debug, Default, Deserialize, Serialize, EventContent)]
#[ruma_event(type = "org.lightning_matrix.pending_admin_deletes", kind = GlobalAccountData)]
pub(crate) struct PendingAdminDeletesEventContent {
    #[serde(default)]
    pub pending: Vec<PendingAdminDelete>,
}

pub(crate) fn merge_pending_admin_delete(
    existing: &[PendingAdminDelete],
    entry: &PendingAdminDelete,
) -> Vec<PendingAdminDelete> {
    let mut out: Vec<PendingAdminDelete> =
        existing.iter().filter(|p| *p != entry).cloned().collect();
    out.push(entry.clone());
    if out.len() > PENDING_ADMIN_DELETES_CAP {
        out.drain(..out.len() - PENDING_ADMIN_DELETES_CAP);
    }
    out
}

pub(crate) fn remove_pending_admin_delete(
    existing: &[PendingAdminDelete],
    room_id: &str,
    delete_id: &str,
) -> Vec<PendingAdminDelete> {
    existing
        .iter()
        .filter(|p| !(p.room_id == room_id && p.delete_id == delete_id))
        .cloned()
        .collect()
}

async fn fetch_pending_admin_deletes(client: &Client) -> Option<Vec<PendingAdminDelete>> {
    match fetch_global_account_data(client, PENDING_ADMIN_DELETES_TYPE).await {
        Some(None) => Some(Vec::new()),
        // As in `record_deleted_room`: unparseable is a failed read.
        Some(Some(raw)) => {
            serde_json::from_str::<PendingAdminDeletesEventContent>(&raw).ok().map(|c| c.pending)
        }
        None => None,
    }
}

// Account data is read-modify-write: serialize this process's updates per
// user so a follow task and the resume loop cannot clobber each other's
// entries (different logged-in accounts never contend).
fn pending_admin_deletes_lock(user_id: &UserId) -> Arc<tokio::sync::Mutex<()>> {
    static LOCKS: std::sync::OnceLock<
        std::sync::Mutex<HashMap<OwnedUserId, Arc<tokio::sync::Mutex<()>>>>,
    > = std::sync::OnceLock::new();
    let locks = LOCKS.get_or_init(|| std::sync::Mutex::new(HashMap::new()));
    locks
        .lock()
        .unwrap()
        .entry(user_id.to_owned())
        .or_insert_with(|| Arc::new(tokio::sync::Mutex::new(())))
        .clone()
}

fn pending_admin_delete_changed() -> &'static tokio::sync::Notify {
    static CHANGED: std::sync::OnceLock<tokio::sync::Notify> = std::sync::OnceLock::new();
    CHANGED.get_or_init(tokio::sync::Notify::new)
}

async fn record_pending_admin_delete(client: &Client, room_id: &str, delete_id: &str) -> bool {
    let Some(own) = client.user_id().map(ToOwned::to_owned) else { return false };
    let lock = pending_admin_deletes_lock(&own);
    let _guard = lock.lock().await;
    let Some(existing) = fetch_pending_admin_deletes(client).await else { return false };
    let entry = PendingAdminDelete { room_id: room_id.to_owned(), delete_id: delete_id.to_owned() };
    let pending = merge_pending_admin_delete(&existing, &entry);
    let content = PendingAdminDeletesEventContent { pending };
    if put_global_account_data(client, PENDING_ADMIN_DELETES_TYPE, &content).await {
        pending_admin_delete_changed().notify_waiters();
        true
    } else {
        false
    }
}

async fn clear_pending_admin_delete(client: &Client, room_id: &str, delete_id: &str) {
    let Some(own) = client.user_id().map(ToOwned::to_owned) else { return };
    let lock = pending_admin_deletes_lock(&own);
    let _guard = lock.lock().await;
    let Some(existing) = fetch_pending_admin_deletes(client).await else { return };
    let pending = remove_pending_admin_delete(&existing, room_id, delete_id);
    if pending.len() == existing.len() {
        return;
    }
    let content = PendingAdminDeletesEventContent { pending };
    let _ = put_global_account_data(client, PENDING_ADMIN_DELETES_TYPE, &content).await;
}

fn account_data_config() -> matrix_sdk::config::RequestConfig {
    matrix_sdk::config::RequestConfig::new().disable_retry().timeout(ADMIN_REQUEST_TIMEOUT)
}

fn held_listed(
    get_room: &impl Fn(&RoomId) -> Option<matrix_sdk::BaseRoom>,
    listed: &[String],
) -> Vec<matrix_sdk::BaseRoom> {
    listed
        .iter()
        .filter_map(|id| RoomId::parse(id).ok())
        .filter_map(|rid| get_room(&rid))
        .filter(|room| room.state() == RoomState::Joined)
        .collect()
}

/// Mark every held listed room left UNLESS the server still lists it in
/// `GET /joined_rooms`. The list is never cleared (it is capped, not pruned),
/// and a room deleted without `block` can be joined again under the same id:
/// without this check that room would be hidden again on every delivery, on
/// every session.
async fn apply_deleted_rooms(
    held: &[matrix_sdk::BaseRoom],
    server_joined: &std::collections::HashSet<String>,
) -> bool {
    let mut changed = false;
    for room in held {
        if server_joined.contains(room.room_id().as_str()) {
            continue;
        }
        if mark_deleted_room_left(room).await.is_ok() {
            changed = true;
        }
    }
    changed
}

async fn server_joined_rooms(client: &Client) -> Option<std::collections::HashSet<String>> {
    let response = client
        .send(matrix_sdk::ruma::api::client::membership::joined_rooms::v3::Request::new())
        .with_request_config(account_data_config())
        .await
        .ok()?;
    Some(response.joined_rooms.iter().map(ToString::to_string).collect())
}

pub(crate) fn install_deleted_room_handler(
    client: &Client,
    events: crate::EventQueueRef,
) -> EventHandlerHandle {
    client.add_event_handler(
        move |ev: GlobalAccountDataEvent<DeletedRoomsEventContent>, client: Client| {
            let events = Arc::clone(&events);
            let listed = ev.content.rooms.clone();
            async move {
                let held = held_listed(&|id| client.get_room(id).map(|r| (*r).clone()), &listed);
                if held.is_empty() {
                    return;
                }
                // SDK event handlers run inside sync processing: a network
                // round trip here would stall the sync loop, so hand it off.
                // The request is bounded (ADMIN_REQUEST_TIMEOUT). `is_active()`
                // is a best-effort check, not a lifecycle token: the work only
                // marks rooms left in the store this client holds.
                tokio::spawn(async move {
                    let Some(server_joined) = server_joined_rooms(&client).await else { return };
                    if !client.is_active() {
                        return;
                    }
                    if apply_deleted_rooms(&held, &server_joined).await {
                        crate::enqueue_rooms(&events, &client).await;
                    }
                });
            }
        },
    )
}

/// `base` plus `segments`, each percent-encoded as one path segment, so an id
/// cannot add or escape a segment. The url crate drops a "." or ".." segment
/// rather than encode it, so those are refused. Pure and unit-tested.
fn admin_url(base: &url::Url, segments: &[&str]) -> Result<String, String> {
    if segments.iter().any(|s| s.is_empty() || *s == "." || *s == "..") {
        return Err("invalid path segment".to_owned());
    }
    let mut url = base.clone();
    url.set_query(None);
    url.set_fragment(None);
    url.path_segments_mut()
        .map_err(|_| "homeserver url cannot carry a path".to_owned())?
        .pop_if_empty()
        .extend(segments);
    Ok(url.to_string())
}

fn admin_answer(status: u16, body: &str) -> (bool, &'static str) {
    if status == 200 {
        let admin = serde_json::from_str::<serde_json::Value>(body)
            .ok()
            .and_then(|v| v.get("admin").and_then(|a| a.as_bool()))
            == Some(true);
        return if admin { (true, "") } else { (false, "not_admin") };
    }
    if status == 403 {
        return (false, "not_admin");
    }
    (false, "unavailable")
}

fn delete_started(status: u16, body: Option<&str>) -> Result<String, &'static str> {
    match status {
        200 => body
            .and_then(|body| serde_json::from_str::<serde_json::Value>(body).ok())
            .and_then(|v| v.get("delete_id").and_then(|d| d.as_str()).map(str::to_owned))
            .filter(|id| {
                !id.is_empty()
                    && id.len() <= 255
                    && id.chars().all(|c| c.is_ascii_alphanumeric() || c == '-' || c == '_')
            })
            .ok_or("unknown"),
        401 => Err("unauthorized"),
        403 => Err("forbidden"),
        400 => Err("invalid"),
        404 | 405 => Err("unrecognized"),
        429 => Err("rate_limited"),
        502..=504 => Err("unknown"),
        _ => Err("network"),
    }
}

fn delete_status(body: &str) -> Option<(&'static str, usize, usize)> {
    let v: serde_json::Value = serde_json::from_str(body).ok()?;
    let status = match v.get("status")?.as_str()? {
        "scheduled" => "scheduled",
        "active" => "active",
        "complete" => "complete",
        "failed" => "failed",
        _ => return None,
    };
    let count = |key: &str| {
        v.get("shutdown_room")
            .and_then(|s| s.get(key))
            .and_then(|a| a.as_array())
            .map(|a| a.len())
            .unwrap_or(0)
    };
    Some((status, count("kicked_users"), count("failed_to_kick_users")))
}

/// `Some(true)` once the server finished the delete, `Some(false)` when it
/// gave up, `None` while it is still working.
fn delete_outcome(status: &str) -> Option<bool> {
    match status {
        "complete" => Some(true),
        "failed" => Some(false),
        _ => None,
    }
}

async fn poll_admin_delete_once(
    client: &matrix_sdk::Client,
    delete_id: &str,
) -> Option<(&'static str, usize, usize)> {
    let url = admin_url(
        &client.homeserver(),
        &["_synapse", "admin", "v2", "rooms", "delete_status", delete_id],
    )
    .ok()?;
    let request = client.http_client().raw().get(url).timeout(ADMIN_REQUEST_TIMEOUT);
    match send(client, request).await {
        Ok((200, Some(body))) => delete_status(&body),
        _ => None,
    }
}

// Record before clearing the pending entry: a crash in between re-settles
// idempotently; clearing first could lose the record for good. A failed
// mark/record likewise leaves the entry, so the resume loop retries it.
async fn settle_admin_delete(client: &Client, room_id: &str, delete_id: &str, deleted: bool) {
    if deleted {
        let marked = match RoomId::parse(room_id).ok().and_then(|id| client.get_room(&id)) {
            Some(room) => match mark_deleted_room_left(&room).await {
                Ok(()) => true,
                Err(err) => {
                    eprintln!("lightning: admin delete: could not mark the room left: {err}");
                    false
                }
            },
            // Conclusively absent locally: nothing left to mark.
            None => true,
        };
        if !marked || !record_deleted_room(client, room_id).await {
            return;
        }
    }
    clear_pending_admin_delete(client, room_id, delete_id).await;
}

#[derive(Debug, PartialEq, Eq)]
enum FollowOutcome {
    Complete { removed: usize, failed: usize },
    Failed { removed: usize, failed: usize },
    TimedOut { heard: bool },
    Aborted,
}

async fn follow_admin_delete<F, Fut>(
    window: std::time::Duration,
    poll: std::time::Duration,
    mut abort: impl FnMut() -> bool,
    mut fetch: F,
    mut on_status: impl FnMut(&str),
) -> FollowOutcome
where
    F: FnMut() -> Fut,
    Fut: std::future::Future<Output = Option<(&'static str, usize, usize)>>,
{
    let until = tokio::time::Instant::now() + window;
    let mut last = "";
    let mut heard = false;
    loop {
        if abort() {
            return FollowOutcome::Aborted;
        }
        if let Some((status, removed, failed)) = fetch().await {
            heard = true;
            if status != last {
                last = status;
                on_status(status);
            }
            match delete_outcome(status) {
                Some(true) => return FollowOutcome::Complete { removed, failed },
                Some(false) => return FollowOutcome::Failed { removed, failed },
                None => {}
            }
        }
        if tokio::time::Instant::now() >= until {
            return FollowOutcome::TimedOut { heard };
        }
        tokio::time::sleep(poll).await;
    }
}

async fn resume_pending_admin_deletes<F, Fut, S, SFut>(
    pending: &[PendingAdminDelete],
    mut poll: F,
    mut settle: S,
) -> usize
where
    F: FnMut(&PendingAdminDelete) -> Fut,
    Fut: std::future::Future<Output = Option<(bool, usize, usize)>>,
    S: FnMut(&PendingAdminDelete, bool) -> SFut,
    SFut: std::future::Future<Output = ()>,
{
    let mut finished = 0;
    for entry in pending {
        if let Some((deleted, _, _)) = poll(entry).await {
            settle(entry, deleted).await;
            finished += 1;
        }
    }
    finished
}

const PENDING_ADMIN_DELETE_RESUME_POLL: std::time::Duration =
    std::time::Duration::from_secs(10);
const PENDING_ADMIN_DELETE_IDLE_POLL: std::time::Duration =
    std::time::Duration::from_secs(300);

#[derive(Debug, PartialEq, Eq)]
struct PendingResumePass {
    fetched: usize,
    finished: usize,
}

// One production resume pass: fetch the pending list, poll each entry once,
// settle the terminal ones. `None` is a failed fetch (the caller retries on
// the short cadence rather than guessing the list is empty).
async fn resume_pending_admin_deletes_first_pass(
    client: &Client,
    events: &crate::EventQueueRef,
) -> Option<PendingResumePass> {
    let pending = fetch_pending_admin_deletes(client).await?;
    let fetched = pending.len();
    let poll_client = client.clone();
    let settle_client = client.clone();
    let finished = resume_pending_admin_deletes(
        &pending,
        move |entry: &PendingAdminDelete| {
            let c = poll_client.clone();
            let id = entry.delete_id.clone();
            async move {
                poll_admin_delete_once(&c, &id)
                    .await
                    .and_then(|(s, r, f)| delete_outcome(s).map(|d| (d, r, f)))
            }
        },
        move |entry: &PendingAdminDelete, deleted: bool| {
            let c = settle_client.clone();
            let room_id = entry.room_id.clone();
            let delete_id = entry.delete_id.clone();
            async move { settle_admin_delete(&c, &room_id, &delete_id, deleted).await }
        },
    )
    .await;
    if finished > 0 {
        crate::enqueue_rooms(events, client).await;
    }
    Some(PendingResumePass { fetched, finished })
}

pub(crate) async fn run_pending_admin_deletes(client: Client, events: crate::EventQueueRef) {
    loop {
        // Never return: the sync select ends sync when a branch completes.
        if !client.is_active() {
            tokio::time::sleep(PENDING_ADMIN_DELETE_RESUME_POLL).await;
            continue;
        }
        // Register the wake-up before fetching, so a delete recorded while
        // the fetch is in flight is not slept through for the idle interval.
        let notified = pending_admin_delete_changed().notified();
        tokio::pin!(notified);
        let _ = notified.as_mut().enable();
        match resume_pending_admin_deletes_first_pass(&client, &events).await {
            Some(pass) if pass.fetched == 0 => {
                tokio::select! {
                    _ = &mut notified => {}
                    _ = tokio::time::sleep(PENDING_ADMIN_DELETE_IDLE_POLL) => {}
                }
            }
            _ => tokio::time::sleep(PENDING_ADMIN_DELETE_RESUME_POLL).await,
        }
    }
}

fn transport_category(connect: bool) -> &'static str {
    if connect { "network" } else { "unknown" }
}

async fn send(
    client: &matrix_sdk::Client,
    request: reqwest::RequestBuilder,
) -> Result<(u16, Option<String>), &'static str> {
    let token = client.access_token().ok_or("network")?;
    let response = request
        .header(reqwest::header::AUTHORIZATION, format!("Bearer {token}"))
        .send()
        .await
        .map_err(|err| transport_category(err.is_connect()))?;
    let status = response.status().as_u16();
    let mut response = response;
    let mut bytes: Vec<u8> = Vec::new();
    loop {
        match response.chunk().await {
            Ok(Some(chunk)) => {
                if bytes.len() + chunk.len() > ADMIN_BODY_CAP {
                    return Ok((status, None));
                }
                bytes.extend_from_slice(&chunk);
            }
            Ok(None) => break,
            Err(_) => return Ok((status, None)),
        }
    }
    Ok((status, Some(String::from_utf8_lossy(&bytes).into_owned())))
}

pub(crate) fn server_admin_status(bridge: &RustClient, op_id: u64) -> Result<(), String> {
    let client = require_client(bridge)?;
    let own = client
        .user_id()
        .map(|u| u.to_string())
        .ok_or_else(|| "no active Matrix session".to_owned())?;
    let url = admin_url(
        &client.homeserver(),
        &["_synapse", "admin", "v1", "users", own.as_str(), "admin"],
    )?;
    let events = Arc::clone(&bridge.events);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    bridge.spawn_room_action(async move {
        let request = client.http_client().raw().get(url).timeout(ADMIN_REQUEST_TIMEOUT);
        let (admin, detail) = match send(&client, request).await {
            Ok((200, None)) => (false, "unavailable"),
            Ok((status, body)) => admin_answer(status, body.as_deref().unwrap_or("")),
            Err(_) => (false, "unavailable"),
        };
        if !timelines.lifecycle_current(lifecycle) {
            return;
        }
        enqueue(&events, json!({
            "type": "server_admin_status",
            "op_id": op_id,
            "lifecycle": lifecycle,
            "admin": admin,
            "detail": detail,
        }));
    });
    Ok(())
}

pub(crate) fn admin_delete_room(
    bridge: &RustClient,
    room_id: String,
    block: bool,
    op_id: u64,
) -> Result<(), String> {
    let client = require_client(bridge)?;
    let parsed = RoomId::parse(&room_id).map_err(|_| "invalid room id".to_owned())?;
    let base = client.homeserver();
    let delete_url = admin_url(&base, &["_synapse", "admin", "v2", "rooms", parsed.as_str()])?;
    let body = serde_json::to_vec(&json!({ "block": block, "purge": true }))
        .map_err(|_| "invalid request".to_owned())?;
    let events = Arc::clone(&bridge.events);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    bridge.spawn_room_action(async move {
        let result = |status: &str, ok: bool, removed: usize, failed: usize, category: &str| {
            json!({
                "type": "admin_room_delete_result",
                "op_id": op_id,
                "lifecycle": lifecycle,
                "room_id": room_id,
                "status": status,
                "ok": ok,
                "removed": removed,
                "failed_to_remove": failed,
                "category": category,
            })
        };
        let request = client
            .http_client().raw()
            .delete(delete_url)
            .timeout(ADMIN_REQUEST_TIMEOUT)
            .header(reqwest::header::CONTENT_TYPE, "application/json")
            .body(body);
        let started = match send(&client, request).await {
            Ok((status, body)) => delete_started(status, body.as_deref()),
            Err(category) => Err(category),
        };
        let delete_id = match started {
            Ok(id) => id,
            Err(category) => {
                // No answer to the DELETE itself: whether the server started
                // it is not known, and must not read as "failed".
                let status = if category == "unknown" { "unknown" } else { "failed" };
                if timelines.lifecycle_current(lifecycle) {
                    enqueue(&events, result(status, false, 0, 0, category));
                }
                return;
            }
        };
        let Ok(_status_url) = admin_url(
            &base,
            &["_synapse", "admin", "v2", "rooms", "delete_status", delete_id.as_str()],
        ) else {
            if timelines.lifecycle_current(lifecycle) {
                enqueue(&events, result("following", false, 0, 0, ""));
            }
            return;
        };
        // Persist before following: a delete that outlives the window (or
        // this session) is resumed from this entry instead of dropped.
        let mut persisted_pending = false;
        for _ in 0..PENDING_ADMIN_DELETE_RECORD_ATTEMPTS {
            if record_pending_admin_delete(&client, &room_id, &delete_id).await {
                persisted_pending = true;
                break;
            }
            tokio::time::sleep(ADMIN_DELETE_POLL).await;
        }
        if !persisted_pending {
            eprintln!(
                "lightning: admin delete: could not persist the pending delete for {room_id}"
            );
        }
        let fetch_client = client.clone();
        let fetch_delete_id = delete_id.clone();
        let progress_events = Arc::clone(&events);
        let progress_timelines = Arc::clone(&timelines);
        let progress_room_id = room_id.clone();
        let outcome = follow_admin_delete(
            ADMIN_DELETE_FOLLOW,
            ADMIN_DELETE_POLL,
            || !timelines.lifecycle_current(lifecycle),
            move || {
                let c = fetch_client.clone();
                let id = fetch_delete_id.clone();
                async move { poll_admin_delete_once(&c, &id).await }
            },
            move |status: &str| {
                if progress_timelines.lifecycle_current(lifecycle) {
                    enqueue(&progress_events, json!({
                        "type": "admin_room_delete_progress",
                        "op_id": op_id,
                        "lifecycle": lifecycle,
                        "room_id": progress_room_id,
                        "status": status,
                    }));
                }
            },
        )
        .await;
        let (deleted, removed, failed, terminal_status) = match outcome {
            FollowOutcome::Complete { removed, failed } => (true, removed, failed, "complete"),
            FollowOutcome::Failed { removed, failed } => (false, removed, failed, "failed"),
            FollowOutcome::TimedOut { heard } => {
                // The pending entry stays: the resume loop settles it once
                // the server answers complete/failed.
                if timelines.lifecycle_current(lifecycle) {
                    let timed_out = if heard {
                        result("following", false, 0, 0, "")
                    } else {
                        result("unknown", false, 0, 0, "unknown")
                    };
                    enqueue(&events, timed_out);
                }
                return;
            }
            FollowOutcome::Aborted => return,
        };
        if timelines.lifecycle_current(lifecycle) {
            settle_admin_delete(&client, &room_id, &delete_id, deleted).await;
            let category = if deleted { "" } else { "server" };
            enqueue(&events, result(terminal_status, deleted, removed, failed, category));
            crate::enqueue_rooms(&events, &client).await;
        }
    });
    Ok(())
}

#[cfg(test)]
mod tests {
    #[test]
    fn deleted_rooms_merge_dedups_caps_and_keeps_newest_last() {
        let a = vec!["!a:x".to_owned(), "!b:x".to_owned()];
        assert_eq!(merge_deleted_rooms(&a, "!c:x"), ["!a:x", "!b:x", "!c:x"]);
        assert_eq!(merge_deleted_rooms(&a, "!a:x"), ["!b:x", "!a:x"]);
        let many: Vec<String> = (0..DELETED_ROOMS_CAP).map(|i| format!("!r{i}:x")).collect();
        let out = merge_deleted_rooms(&many, "!new:x");
        assert_eq!(out.len(), DELETED_ROOMS_CAP);
        assert_eq!(out.first().map(String::as_str), Some("!r1:x"));
        assert_eq!(out.last().map(String::as_str), Some("!new:x"));
    }

    use super::*;

    #[test]
    fn admin_urls_keep_each_id_in_one_segment() {
        let base = url::Url::parse("https://matrix.example.org/").unwrap();
        assert_eq!(
            admin_url(&base, &["_synapse", "admin", "v2", "rooms", "!abc:example.org"]).unwrap(),
            "https://matrix.example.org/_synapse/admin/v2/rooms/!abc:example.org"
        );
        let hostile =
            admin_url(&base, &["_synapse", "admin", "v2", "rooms", "!a/../../x?y#z"]).unwrap();
        assert!(hostile.starts_with("https://matrix.example.org/_synapse/admin/v2/rooms/"));
        assert!(!hostile.contains("/../"));
        assert!(!hostile.contains('?'));
        assert!(!hostile.contains('#'));
        assert!(admin_url(&base, &["_synapse", ".."]).is_err());
        assert!(admin_url(&base, &["_synapse", "."]).is_err());
        assert!(admin_url(&base, &["_synapse", ""]).is_err());
        let prefixed = url::Url::parse("https://example.org/matrix/").unwrap();
        assert_eq!(
            admin_url(&prefixed, &["_synapse", "admin"]).unwrap(),
            "https://example.org/matrix/_synapse/admin"
        );
    }

    #[test]
    fn only_an_explicit_true_is_an_administrator() {
        assert_eq!(admin_answer(200, r#"{"admin": true}"#), (true, ""));
        assert_eq!(admin_answer(200, r#"{"admin": false}"#), (false, "not_admin"));
        assert_eq!(admin_answer(200, r#"{"admin": "true"}"#), (false, "not_admin"));
        assert_eq!(admin_answer(200, r#"{"admin": 1}"#), (false, "not_admin"));
        assert_eq!(admin_answer(200, "not json"), (false, "not_admin"));
        assert_eq!(
            admin_answer(403, r#"{"errcode":"M_FORBIDDEN","error":"You are not a server admin"}"#),
            (false, "not_admin")
        );
        assert_eq!(admin_answer(404, ""), (false, "unavailable"));
        assert_eq!(admin_answer(400, ""), (false, "unavailable"));
        assert_eq!(admin_answer(500, r#"{"admin": true}"#), (false, "unavailable"));
    }

    #[test]
    fn only_a_refused_connection_is_a_plain_network_failure() {
        assert_eq!(transport_category(true), "network");
        assert_eq!(transport_category(false), "unknown");
    }

    #[test]
    fn a_delete_starts_only_with_a_delete_id() {
        assert_eq!(delete_started(200, Some(r#"{"delete_id":"abc"}"#)), Ok("abc".to_owned()));
        assert_eq!(delete_started(200, Some(r#"{"delete_id":""}"#)), Err("unknown"));
        assert_eq!(delete_started(200, Some("{}")), Err("unknown"));
        assert_eq!(delete_started(200, Some(r#"{"delete_id":".."}"#)), Err("unknown"));
        assert_eq!(delete_started(200, Some(r#"{"delete_id":"a/b"}"#)), Err("unknown"));
        assert_eq!(delete_started(200, None), Err("unknown"));
        assert_eq!(delete_started(400, None), Err("invalid"));
        assert_eq!(delete_started(502, None), Err("unknown"));
        assert_eq!(delete_started(503, Some("")), Err("unknown"));
        assert_eq!(delete_started(504, None), Err("unknown"));
        assert_eq!(delete_started(500, None), Err("network"));
        assert_eq!(delete_started(401, Some("")), Err("unauthorized"));
        assert_eq!(delete_started(403, Some("")), Err("forbidden"));
        assert_eq!(delete_started(404, Some("")), Err("unrecognized"));
        assert_eq!(delete_started(429, Some("")), Err("rate_limited"));
    }

    #[tokio::test]
    async fn a_deleted_room_is_left_in_the_local_store() {
        use matrix_sdk::cross_process_lock::CrossProcessLockConfig;
        use matrix_sdk::ruma::UserId;
        use matrix_sdk_base::store::{RoomLoadSettings, StoreConfig};
        use matrix_sdk_base::{
            BaseClient, DmRoomDefinition, RoomStateFilter, SessionMeta, StateStore,
            ThreadingSupport,
        };

        let client = BaseClient::new(
            StoreConfig::new(CrossProcessLockConfig::multi_process("lightning-test")),
            ThreadingSupport::Disabled,
            DmRoomDefinition::default(),
        );
        client
            .activate(
                SessionMeta {
                    user_id: UserId::parse("@admin:example.org").unwrap(),
                    device_id: "DEVICE".into(),
                },
                RoomLoadSettings::default(),
                None,
            )
            .await
            .expect("activate");
        let gone = RoomId::parse("!gone:example.org").unwrap();
        let kept = RoomId::parse("!kept:example.org").unwrap();
        let room = client.get_or_create_room(&gone, RoomState::Joined);
        client.get_or_create_room(&kept, RoomState::Joined);
        assert_eq!(client.rooms_filtered(RoomStateFilter::JOINED).len(), 2);

        mark_deleted_room_left(&room).await.expect("marked left");

        assert_eq!(room.state(), RoomState::Left);
        let joined: Vec<_> = client
            .rooms_filtered(RoomStateFilter::JOINED)
            .iter()
            .map(|r| r.room_id().to_owned())
            .collect();
        assert_eq!(joined, vec![kept.clone()]);
        let stored = client
            .state_store()
            .get_room_infos(&RoomLoadSettings::default())
            .await
            .expect("room infos");
        let info = stored
            .iter()
            .find(|i| i.room_id() == &*gone)
            .expect("stored");
        assert_eq!(info.state(), RoomState::Left);
        mark_deleted_room_left(&room).await.expect("again");
        assert_eq!(room.state(), RoomState::Left);

        let other = RoomId::parse("!other:example.org").unwrap();
        let other_room = client.get_or_create_room(&other, RoomState::Joined);
        let back = RoomId::parse("!back:example.org").unwrap();
        let back_room = client.get_or_create_room(&back, RoomState::Joined);
        let listed = vec![
            "!other:example.org".to_owned(),
            "!back:example.org".to_owned(),
            "!nope:example.org".to_owned(),
            "junk".to_owned(),
        ];
        let held = held_listed(&|id| client.get_room(id), &listed);
        assert_eq!(held.len(), 2);
        let server_joined: std::collections::HashSet<String> =
            ["!back:example.org", "!kept:example.org"].iter().map(|s| (*s).to_owned()).collect();
        assert!(apply_deleted_rooms(&held, &server_joined).await);
        assert_eq!(other_room.state(), RoomState::Left);
        assert_eq!(back_room.state(), RoomState::Joined);
        assert_eq!(client.get_room(&kept).unwrap().state(), RoomState::Joined);
        let held = held_listed(&|id| client.get_room(id), &listed);
        assert_eq!(held.len(), 1);
        assert!(!apply_deleted_rooms(&held, &server_joined).await);
    }

    #[test]
    fn delete_status_reads_synapses_four_states() {
        let complete = r#"{"status":"complete","delete_id":"x","room_id":"!r:s",
            "shutdown_room":{"kicked_users":["@a:s","@b:s"],"failed_to_kick_users":["@c:s"],
            "local_aliases":[],"new_room_id":null}}"#;
        assert_eq!(delete_status(complete), Some(("complete", 2, 1)));
        assert_eq!(delete_status(r#"{"status":"active"}"#), Some(("active", 0, 0)));
        assert_eq!(delete_status(r#"{"status":"scheduled"}"#), Some(("scheduled", 0, 0)));
        assert_eq!(delete_status(r#"{"status":"failed","error":"x"}"#), Some(("failed", 0, 0)));
        assert_eq!(delete_status(r#"{"status":"purging"}"#), None);
        assert_eq!(delete_status("[]"), None);
    }

    #[test]
    fn only_complete_and_failed_end_a_delete() {
        assert_eq!(delete_outcome("complete"), Some(true));
        assert_eq!(delete_outcome("failed"), Some(false));
        assert_eq!(delete_outcome("active"), None);
        assert_eq!(delete_outcome("scheduled"), None);
    }

    #[test]
    fn pending_admin_deletes_merge_dedups_caps_and_remove_matches_the_pair() {
        let a = PendingAdminDelete { room_id: "!a:x".into(), delete_id: "d1".into() };
        let b = PendingAdminDelete { room_id: "!b:x".into(), delete_id: "d2".into() };
        assert_eq!(merge_pending_admin_delete(&[], &a), vec![a.clone()]);
        assert_eq!(
            merge_pending_admin_delete(&[a.clone(), b.clone()], &a),
            vec![b.clone(), a.clone()]
        );
        assert_eq!(
            remove_pending_admin_delete(&[a.clone(), b.clone()], "!a:x", "d1"),
            vec![b.clone()]
        );
        assert_eq!(
            remove_pending_admin_delete(&[a.clone()], "!a:x", "other"),
            vec![a.clone()]
        );
        let many: Vec<PendingAdminDelete> = (0..PENDING_ADMIN_DELETES_CAP)
            .map(|i| PendingAdminDelete {
                room_id: format!("!r{i}:x"),
                delete_id: format!("d{i}"),
            })
            .collect();
        let out = merge_pending_admin_delete(&many, &a);
        assert_eq!(out.len(), PENDING_ADMIN_DELETES_CAP);
        assert_eq!(out.last(), Some(&a));
    }

    struct DeleteStatusResponder {
        polls: Arc<std::sync::atomic::AtomicUsize>,
        complete: Arc<std::sync::atomic::AtomicBool>,
    }

    impl wiremock::Respond for DeleteStatusResponder {
        fn respond(&self, _request: &wiremock::Request) -> wiremock::ResponseTemplate {
            use std::sync::atomic::Ordering;
            self.polls.fetch_add(1, Ordering::SeqCst);
            if self.complete.load(Ordering::SeqCst) {
                wiremock::ResponseTemplate::new(200).set_body_json(json!({
                    "status": "complete",
                    "shutdown_room": {
                        "kicked_users": ["@a:example.org"],
                        "failed_to_kick_users": [],
                    },
                }))
            } else {
                wiremock::ResponseTemplate::new(200).set_body_json(json!({"status": "active"}))
            }
        }
    }

    struct AccountDataResponder {
        data: Arc<std::sync::Mutex<std::collections::BTreeMap<String, String>>>,
        failing_puts: Arc<std::sync::Mutex<std::collections::HashSet<String>>>,
    }

    impl wiremock::Respond for AccountDataResponder {
        fn respond(&self, request: &wiremock::Request) -> wiremock::ResponseTemplate {
            let event_type =
                request.url.path().rsplit('/').next().unwrap_or_default().to_owned();
            if request.method.as_str() == "GET" {
                match self.data.lock().unwrap().get(&event_type) {
                    Some(raw) => {
                        wiremock::ResponseTemplate::new(200)
                            .set_body_raw(raw.clone(), "application/json")
                    }
                    None => wiremock::ResponseTemplate::new(404).set_body_json(json!({
                        "errcode": "M_NOT_FOUND",
                        "error": "not found",
                    })),
                }
            } else if request.method.as_str() == "PUT" {
                if self.failing_puts.lock().unwrap().contains(&event_type) {
                    return wiremock::ResponseTemplate::new(500).set_body_json(json!({
                        "errcode": "M_UNKNOWN",
                        "error": "injected failure",
                    }));
                }
                let body = String::from_utf8_lossy(&request.body).into_owned();
                self.data.lock().unwrap().insert(event_type, body);
                wiremock::ResponseTemplate::new(200).set_body_json(json!({}))
            } else {
                wiremock::ResponseTemplate::new(404)
            }
        }
    }

    async fn mount_account_data_fake(
        server: &matrix_sdk::test_utils::mocks::MatrixMockServer,
        data: Arc<std::sync::Mutex<std::collections::BTreeMap<String, String>>>,
        failing_puts: Arc<std::sync::Mutex<std::collections::HashSet<String>>>,
    ) {
        use wiremock::{
            Mock,
            matchers::{method, path_regex},
        };
        for verb in ["GET", "PUT"] {
            Mock::given(method(verb))
                .and(path_regex(r".*/account_data/[^/]+$"))
                .respond_with(AccountDataResponder {
                    data: Arc::clone(&data),
                    failing_puts: Arc::clone(&failing_puts),
                })
                .mount(server.server())
                .await;
        }
    }

    async fn mount_delete_status(
        server: &matrix_sdk::test_utils::mocks::MatrixMockServer,
        responder: DeleteStatusResponder,
    ) {
        use wiremock::{
            Mock,
            matchers::{method, path_regex},
        };
        Mock::given(method("GET"))
            .and(path_regex(r".*/delete_status/[^/]+$"))
            .respond_with(responder)
            .mount(server.server())
            .await;
    }

    async fn joined_room(client: &matrix_sdk::Client, room_id: &RoomId) {
        use matrix_sdk::ruma::api::client::sync::sync_events::msc4186 as v5;
        use matrix_sdk_base::RequestedRequiredStates;
        let mut response = v5::Response::new("pos-1".to_owned());
        response.rooms.insert(room_id.to_owned(), v5::response::Room::default());
        client
            .process_sliding_sync_test_helper(&response, &RequestedRequiredStates::default())
            .await
            .expect("sync processed");
        assert_eq!(client.get_room(room_id).unwrap().state(), RoomState::Joined);
    }

    #[tokio::test]
    async fn a_delete_finishing_after_the_follow_window_is_still_settled() {
        use matrix_sdk::test_utils::mocks::MatrixMockServer;
        use matrix_sdk_base::store::RoomLoadSettings;
        use matrix_sdk_base::StateStore;
        use std::collections::BTreeMap;
        use std::collections::VecDeque;
        use std::sync::atomic::{AtomicBool, AtomicUsize};
        use std::time::Duration;

        let server = MatrixMockServer::new().await;
        let client = server.client_builder().build().await;
        let gone = matrix_sdk::ruma::room_id!("!gone:example.org");
        joined_room(&client, gone).await;

        let user = client.user_id().expect("mock user").clone();
        let data: Arc<std::sync::Mutex<BTreeMap<String, serde_json::Value>>> =
            Arc::new(std::sync::Mutex::new(BTreeMap::new()));
        server.mock_global_account_data(&user, Arc::clone(&data), |_, _| {}).await;

        let complete = Arc::new(AtomicBool::new(false));
        let polls = Arc::new(AtomicUsize::new(0));
        mount_delete_status(
            &server,
            DeleteStatusResponder {
                polls: Arc::clone(&polls),
                complete: Arc::clone(&complete),
            },
        )
        .await;

        let events: crate::EventQueueRef =
            Arc::new(std::sync::Mutex::new(VecDeque::new()));
        // No pending work: a first pass must not poll any delete_status.
        let pass = resume_pending_admin_deletes_first_pass(&client, &events)
            .await
            .expect("empty pass");
        assert_eq!(pass.fetched, 0);
        assert_eq!(polls.load(std::sync::atomic::Ordering::SeqCst), 0);

        assert!(record_pending_admin_delete(&client, gone.as_str(), "del-1").await);
        let entry = PendingAdminDelete {
            room_id: gone.as_str().to_owned(),
            delete_id: "del-1".to_owned(),
        };
        assert_eq!(fetch_pending_admin_deletes(&client).await, Some(vec![entry.clone()]));

        // The follow window expires while the server still says active: the
        // pre-fix code returned here with the room Joined and nothing
        // recorded or persisted.
        let follow_client = client.clone();
        let outcome = follow_admin_delete(
            Duration::from_millis(40),
            Duration::from_millis(10),
            || false,
            move || {
                let c = follow_client.clone();
                async move { poll_admin_delete_once(&c, "del-1").await }
            },
            |_| {},
        )
        .await;
        assert_eq!(outcome, FollowOutcome::TimedOut { heard: true });
        assert_eq!(client.get_room(gone).unwrap().state(), RoomState::Joined);
        assert_eq!(fetch_pending_admin_deletes(&client).await, Some(vec![entry]));

        complete.store(true, std::sync::atomic::Ordering::SeqCst);
        let pass = resume_pending_admin_deletes_first_pass(&client, &events)
            .await
            .expect("resume pass");
        assert_eq!(pass, PendingResumePass { fetched: 1, finished: 1 });

        assert_eq!(client.get_room(gone).unwrap().state(), RoomState::Left);
        let stored = client
            .state_store()
            .get_room_infos(&RoomLoadSettings::default())
            .await
            .expect("room infos");
        let info =
            stored.iter().find(|i| i.room_id().as_str() == gone.as_str()).expect("stored");
        assert_eq!(info.state(), RoomState::Left);
        let raw = fetch_global_account_data(&client, DELETED_ROOMS_TYPE)
            .await
            .expect("read ok")
            .expect("deleted rooms present");
        let deleted: DeletedRoomsEventContent =
            serde_json::from_str(&raw).expect("deleted rooms parse");
        assert_eq!(deleted.rooms, vec!["!gone:example.org".to_owned()]);
        assert_eq!(fetch_pending_admin_deletes(&client).await, Some(Vec::new()));
    }

    #[tokio::test]
    async fn a_failed_deleted_record_leaves_the_pending_entry_for_retry() {
        use matrix_sdk::test_utils::mocks::MatrixMockServer;
        use std::collections::{BTreeMap, HashSet};

        let server = MatrixMockServer::new().await;
        let client = server.client_builder().build().await;
        let gone = matrix_sdk::ruma::room_id!("!gone:example.org");
        joined_room(&client, gone).await;

        let data = Arc::new(std::sync::Mutex::new(BTreeMap::<String, String>::new()));
        let failing_puts = Arc::new(std::sync::Mutex::new(HashSet::<String>::new()));
        mount_account_data_fake(&server, Arc::clone(&data), Arc::clone(&failing_puts)).await;

        assert!(record_pending_admin_delete(&client, gone.as_str(), "del-1").await);
        let entry = PendingAdminDelete {
            room_id: gone.as_str().to_owned(),
            delete_id: "del-1".to_owned(),
        };

        failing_puts.lock().unwrap().insert(DELETED_ROOMS_TYPE.to_owned());
        settle_admin_delete(&client, gone.as_str(), "del-1", true).await;
        assert_eq!(fetch_pending_admin_deletes(&client).await, Some(vec![entry]));
        assert_eq!(
            fetch_global_account_data(&client, DELETED_ROOMS_TYPE).await,
            Some(None)
        );

        failing_puts.lock().unwrap().clear();
        settle_admin_delete(&client, gone.as_str(), "del-1", true).await;
        assert_eq!(fetch_pending_admin_deletes(&client).await, Some(Vec::new()));
        let raw = fetch_global_account_data(&client, DELETED_ROOMS_TYPE)
            .await
            .expect("read ok")
            .expect("deleted rooms present");
        let deleted: DeletedRoomsEventContent =
            serde_json::from_str(&raw).expect("deleted rooms parse");
        assert_eq!(deleted.rooms, vec!["!gone:example.org".to_owned()]);
        assert_eq!(client.get_room(gone).unwrap().state(), RoomState::Left);
    }

    #[tokio::test]
    async fn malformed_account_data_is_a_failed_read_and_is_never_overwritten() {
        use matrix_sdk::test_utils::mocks::MatrixMockServer;
        use std::collections::{BTreeMap, HashSet};

        let server = MatrixMockServer::new().await;
        let client = server.client_builder().build().await;
        let data = Arc::new(std::sync::Mutex::new(BTreeMap::<String, String>::new()));
        let failing_puts = Arc::new(std::sync::Mutex::new(HashSet::<String>::new()));
        mount_account_data_fake(&server, Arc::clone(&data), Arc::clone(&failing_puts)).await;
        {
            let mut held = data.lock().unwrap();
            held.insert(PENDING_ADMIN_DELETES_TYPE.to_owned(), "not json".to_owned());
            held.insert(DELETED_ROOMS_TYPE.to_owned(), "{broken".to_owned());
        }

        assert_eq!(fetch_pending_admin_deletes(&client).await, None);
        assert!(!record_pending_admin_delete(&client, "!gone:example.org", "del-1").await);
        assert!(!record_deleted_room(&client, "!gone:example.org").await);

        let held = data.lock().unwrap();
        assert_eq!(held[PENDING_ADMIN_DELETES_TYPE], "not json");
        assert_eq!(held[DELETED_ROOMS_TYPE], "{broken");
    }

    #[tokio::test]
    async fn pending_admin_deletes_persist_and_clear_through_account_data() {
        use matrix_sdk::test_utils::mocks::MatrixMockServer;
        use std::collections::BTreeMap;

        let server = MatrixMockServer::new().await;
        let client = server.client_builder().build().await;
        let user = client.user_id().expect("mock user").clone();
        let data: Arc<std::sync::Mutex<BTreeMap<String, serde_json::Value>>> =
            Arc::new(std::sync::Mutex::new(BTreeMap::new()));
        server.mock_global_account_data(&user, Arc::clone(&data), |_, _| {}).await;

        assert_eq!(fetch_pending_admin_deletes(&client).await, Some(Vec::new()));
        let entry = PendingAdminDelete {
            room_id: "!gone:example.org".into(),
            delete_id: "del-1".into(),
        };
        assert!(record_pending_admin_delete(&client, "!gone:example.org", "del-1").await);
        assert_eq!(
            fetch_pending_admin_deletes(&client).await,
            Some(vec![entry.clone()])
        );
        assert!(record_pending_admin_delete(&client, "!gone:example.org", "del-1").await);
        assert_eq!(
            fetch_pending_admin_deletes(&client).await,
            Some(vec![entry.clone()])
        );

        assert!(record_deleted_room(&client, "!gone:example.org").await);
        let raw = fetch_global_account_data(&client, DELETED_ROOMS_TYPE)
            .await
            .expect("read ok")
            .expect("deleted rooms present");
        let deleted: DeletedRoomsEventContent =
            serde_json::from_str(&raw).expect("deleted rooms parse");
        assert_eq!(deleted.rooms, vec!["!gone:example.org".to_owned()]);

        clear_pending_admin_delete(&client, "!gone:example.org", "del-1").await;
        assert_eq!(fetch_pending_admin_deletes(&client).await, Some(Vec::new()));
    }
}
