//! Explicit other-user verification starts.
//!
//! The SDK creates a DM, re-invites a departed peer and sends the request
//! inside `UserIdentity::request_verification_with_methods`. This module only
//! runs that side effect for the explicit user action, and keeps the intended
//! target, account lifecycle and operation identity attached to the flow.

use std::sync::atomic::Ordering;
use std::sync::Arc;

use matrix_sdk::encryption::verification::VerificationRequestState;
use matrix_sdk::ruma::{OwnedUserId, UserId};
use serde_json::{json, Value};

use crate::timeline::TimelineRegistry;
use crate::{
    advertised_verification_methods, cancel_flow_best_effort, classify_identity_lookup_error,
    classify_verification_error, classify_verification_request_error, drive_ready_request,
    flow_slots_are_live, peer_wait_terminal_event, request_cancel_category, EventQueueRef,
    FlowSlotGuard, RustClient, VerificationClaim, VerificationFailureCategory,
    SHUTDOWN_FLOW_CANCEL_MS, VERIFICATION_PEER_TICKS, VERIFICATION_POLL_MS,
};

pub(crate) const OTHER_USER_FLOW_TAG: &str = "outgoing-other-user";

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum StartRefusal {
    InvalidArguments,
    InvalidUser,
    OwnAccount,
    NotLoggedIn,
    StaleLifecycle,
    Busy,
    Storage,
}

impl StartRefusal {
    pub(crate) fn detail(self) -> &'static str {
        match self {
            Self::InvalidArguments => "invalid_arguments",
            Self::InvalidUser => "invalid user id",
            Self::OwnAccount => "cannot verify the signed-in account as another user",
            Self::NotLoggedIn => "Rust SDK session is not logged in.",
            Self::StaleLifecycle => "stale lifecycle",
            Self::Busy => "A verification is already in progress.",
            Self::Storage => "storage",
        }
    }
}

pub(crate) fn parse_target(raw: &str, own: &UserId) -> Result<OwnedUserId, StartRefusal> {
    let target = UserId::parse(raw).map_err(|_| StartRefusal::InvalidUser)?;
    if target == own {
        return Err(StartRefusal::OwnAccount);
    }
    Ok(target)
}

fn started_event(
    target: &UserId,
    flow_id: &str,
    other_user: &UserId,
    lifecycle: u64,
    op_id: u64,
) -> Value {
    json!({
        "type": "verification_request_started",
        "flow_id": flow_id,
        "lifecycle": lifecycle,
        "other_user_id": other_user.as_str(),
        "is_self_verification": false,
        "op_id": op_id,
        "target_user_id": target.as_str(),
        "flow_tag": OTHER_USER_FLOW_TAG,
    })
}

fn failed_event(
    target: &UserId,
    category: VerificationFailureCategory,
    lifecycle: u64,
    op_id: u64,
) -> Value {
    json!({
        "type": "verification_failed",
        "flow_id": "",
        "lifecycle": lifecycle,
        "category": category.as_str(),
        "op_id": op_id,
        "target_user_id": target.as_str(),
        "flow_tag": OTHER_USER_FLOW_TAG,
    })
}

struct StartOutcome {
    timelines: Arc<TimelineRegistry>,
    lifecycle: u64,
    events: EventQueueRef,
    target: OwnedUserId,
    op_id: u64,
    finished: bool,
}

impl StartOutcome {
    fn fail(&mut self, category: VerificationFailureCategory) {
        if self.finished {
            return;
        }
        self.finished = true;
        if self.timelines.lifecycle_current(self.lifecycle) {
            crate::enqueue(
                &self.events,
                failed_event(&self.target, category, self.lifecycle, self.op_id),
            );
        }
    }
}

impl Drop for StartOutcome {
    fn drop(&mut self) {
        self.fail(VerificationFailureCategory::Unknown);
    }
}

pub(crate) fn start(
    bridge: &RustClient,
    raw_target: &str,
    expected_lifecycle: u64,
    op_id: u64,
) -> Result<(), String> {
    if op_id == 0 {
        return Err(StartRefusal::InvalidArguments.detail().to_owned());
    }
    let Some(client) = bridge.client.lock().ok().and_then(|guard| guard.clone()) else {
        return Err(StartRefusal::NotLoggedIn.detail().to_owned());
    };
    let Some(own) = client.user_id().map(ToOwned::to_owned) else {
        return Err(StartRefusal::NotLoggedIn.detail().to_owned());
    };
    let target = parse_target(raw_target, &own).map_err(|refusal| refusal.detail().to_owned())?;

    let lifecycle = bridge.timelines.lifecycle();
    if expected_lifecycle != lifecycle {
        return Err(StartRefusal::StaleLifecycle.detail().to_owned());
    }
    let mut tasks = bridge.verification_tasks.lock()
        .map_err(|_| StartRefusal::Storage.detail().to_owned())?;
    let starts = Arc::clone(&bridge.verification_start);
    let Some(attempt) = starts.begin(&bridge.events, || {
        flow_slots_are_live(
            &bridge.active_request,
            &bridge.active_sas,
            &bridge.active_qr,
        )
    }) else {
        return Err(StartRefusal::Busy.detail().to_owned());
    };

    let timelines = Arc::clone(&bridge.timelines);
    let events = Arc::clone(&bridge.events);
    let request_slot = Arc::clone(&bridge.active_request);
    let sas_slot = Arc::clone(&bridge.active_sas);
    let qr_slot = Arc::clone(&bridge.active_qr);
    let nudges = Arc::clone(&bridge.recovery_nudges);
    let shutdown = Arc::clone(&bridge.verification_shutdown);
    let mut outcome = StartOutcome {
        timelines: Arc::clone(&timelines),
        lifecycle,
        events: Arc::clone(&events),
        target: target.clone(),
        op_id,
        finished: false,
    };
    tasks.retain(|task| !task.is_finished());
    tasks.push(bridge.runtime.spawn(async move {
        if !timelines.lifecycle_current(lifecycle) {
            return;
        }
        if starts.attempt.load(Ordering::SeqCst) != attempt {
            outcome.fail(VerificationFailureCategory::CancelledLocal);
            return;
        }

        let identity = match client.encryption().get_user_identity(&target).await {
            Ok(Some(identity)) => Some(identity),
            Ok(None) => match client.encryption().request_user_identity(&target).await {
                Ok(identity) => identity,
                Err(err) => {
                    outcome.fail(classify_verification_error(&err));
                    return;
                }
            },
            Err(err) => {
                outcome.fail(classify_identity_lookup_error(&err));
                return;
            }
        };
        let Some(identity) = identity else {
            outcome.fail(VerificationFailureCategory::UserIdentityMissing);
            return;
        };
        if !timelines.lifecycle_current(lifecycle) {
            return;
        }
        if starts.attempt.load(Ordering::SeqCst) != attempt {
            outcome.fail(VerificationFailureCategory::CancelledLocal);
            return;
        }
        if identity.user_id() != &*target {
            outcome.fail(VerificationFailureCategory::Unknown);
            return;
        }

        let request = match identity
            .request_verification_with_methods(advertised_verification_methods())
            .await
        {
            Ok(request) => request,
            Err(err) => {
                outcome.fail(classify_verification_request_error(&err));
                return;
            }
        };
        if !timelines.lifecycle_current(lifecycle) {
            let _ = request.cancel().await;
            return;
        }
        if request.other_user_id() != &*target || request.is_self_verification() {
            let _ = request.cancel().await;
            outcome.fail(VerificationFailureCategory::Unknown);
            return;
        }

        let flow_id = request.flow_id().to_string();
        let other_user = request.other_user_id().to_owned();
        let claimed = starts.claim(
            attempt,
            &request_slot,
            |slot| {
                slot.as_ref().map_or(true, |request| {
                    request.is_cancelled() || request.is_done() || request.is_passive()
                })
            },
            request.clone(),
        );
        match claimed {
            VerificationClaim::Claimed => {}
            VerificationClaim::Stale => {
                let _ = request.cancel().await;
                return;
            }
            VerificationClaim::Occupied => {
                let _ = request.cancel().await;
                outcome.fail(VerificationFailureCategory::Unknown);
                return;
            }
        }
        let _slots = FlowSlotGuard::new(
            Arc::clone(&request_slot),
            Arc::clone(&sas_slot),
            Arc::clone(&qr_slot),
            flow_id.clone(),
        );

        if !starts.publish(
            attempt,
            &timelines,
            lifecycle,
            &events,
            started_event(&target, &flow_id, &other_user, lifecycle, op_id),
        ) {
            let _ = request.cancel().await;
            return;
        }
        outcome.finished = true;

        let mut ready = false;
        for _ in 0..VERIFICATION_PEER_TICKS {
            if shutdown.load(Ordering::SeqCst) {
                cancel_flow_best_effort(
                    None,
                    None,
                    Some(&request),
                    std::time::Duration::from_millis(SHUTDOWN_FLOW_CANCEL_MS),
                )
                .await;
                return;
            }
            tokio::time::sleep(std::time::Duration::from_millis(VERIFICATION_POLL_MS)).await;
            if !timelines.lifecycle_current(lifecycle) {
                let _ = request.cancel().await;
                return;
            }
            match request.state() {
                VerificationRequestState::Ready { .. }
                | VerificationRequestState::Transitioned { .. } => {
                    ready = true;
                    break;
                }
                VerificationRequestState::Done | VerificationRequestState::Cancelled(_) => break,
                VerificationRequestState::Created { .. }
                | VerificationRequestState::Requested { .. } => {}
            }
        }
        if !ready {
            let was_cancelled = request.is_cancelled();
            if !was_cancelled && !request.is_done() {
                let _ = request.cancel().await;
            }
            let category = if was_cancelled {
                request_cancel_category(&request)
            } else {
                VerificationFailureCategory::Timeout
            };
            starts.publish(
                attempt,
                &timelines,
                lifecycle,
                &events,
                peer_wait_terminal_event(
                    &flow_id, lifecycle, category, 0, request.we_started(),
                ),
            );
            return;
        }

        if !starts.publish(
            attempt,
            &timelines,
            lifecycle,
            &events,
            json!({
                "type": "verification_ready",
                "flow_id": flow_id.clone(),
                "lifecycle": lifecycle,
                "op_id": op_id,
                "target_user_id": target.as_str(),
                "flow_tag": OTHER_USER_FLOW_TAG,
            }),
        ) {
            let _ = request.cancel().await;
            return;
        }

        drive_ready_request(
            &client, &request, &flow_id, lifecycle, &events, &sas_slot, &qr_slot, &nudges,
            &shutdown,
        )
        .await;
    }));
    Ok(())
}

#[cfg(test)]
mod tests {
    use std::ffi::{c_char, c_void, CStr, CString};
    use std::path::PathBuf;
    use std::sync::{Arc, Barrier, Condvar, Mutex};
    use std::time::{Duration, Instant};

    use matrix_sdk::ruma::{
        event_id, events::room::member::RoomMemberEvent, room_id, serde::Raw, user_id, DeviceId,
        UserId,
    };
    use matrix_sdk::test_utils::mocks::MatrixMockServer;
    use matrix_sdk::Client;
    use serde_json::{json, Value};

    use super::{parse_target, StartRefusal, OTHER_USER_FLOW_TAG};
    use crate::RustClient;

    fn runtime() -> tokio::runtime::Runtime {
        tokio::runtime::Builder::new_multi_thread()
            .enable_all()
            .build()
            .expect("runtime")
    }

    fn bridge_with(client: Client) -> RustClient {
        let bridge = RustClient::new(PathBuf::new()).expect("bridge");
        *bridge.client.lock().expect("client slot") = Some(client);
        bridge
    }

    unsafe fn take(ptr: *mut c_char) -> String {
        if ptr.is_null() {
            return String::new();
        }
        let text = unsafe { CStr::from_ptr(ptr) }
            .to_string_lossy()
            .into_owned();
        unsafe { crate::mx_rust_free_cstring(ptr) };
        text
    }

    unsafe fn start(bridge: &RustClient, target: &str, lifecycle: u64, op_id: u64) -> String {
        let target = CString::new(target).expect("target");
        let raw = unsafe {
            crate::mx_rust_start_user_verification(
                bridge as *const RustClient as *mut c_void,
                target.as_ptr(),
                lifecycle,
                op_id,
            )
        };
        unsafe { take(raw) }
    }

    fn wait_for_event(
        bridge: &RustClient,
        predicate: impl Fn(&Value) -> bool,
        budget: Duration,
    ) -> Value {
        let deadline = Instant::now() + budget;
        let mut seen = Vec::new();
        loop {
            if let Some(raw) = bridge.events.lock().expect("events").pop_front() {
                let event: Value = serde_json::from_str(&raw).expect("json");
                if predicate(&event) {
                    return event;
                }
                seen.push(event);
                continue;
            }
            assert!(
                Instant::now() < deadline,
                "no matching event; seen {seen:?}"
            );
            std::thread::sleep(Duration::from_millis(10));
        }
    }

    fn request_lines(runtime: &tokio::runtime::Runtime, server: &MatrixMockServer) -> Vec<String> {
        runtime
            .block_on(server.server().received_requests())
            .expect("requests")
            .iter()
            .map(|request| format!("{} {}", request.method, request.url.path()))
            .collect()
    }

    fn finish_starts(bridge: &RustClient) {
        let tasks = std::mem::take(&mut *bridge.verification_tasks.lock().unwrap());
        let joined = bridge.runtime.block_on(async {
            tokio::time::timeout(
                Duration::from_secs(30), futures_util::future::join_all(tasks),
            )
            .await
            .expect("verification starts finished")
        });
        assert!(joined.iter().all(Result::is_ok));
    }

    fn drain_events(bridge: &RustClient) -> Vec<Value> {
        let mut events = Vec::new();
        for queue in [&bridge.events, &bridge.command_events] {
            events.extend(queue.lock().unwrap().drain(..).map(|raw| {
                serde_json::from_str::<Value>(&raw).unwrap()
            }));
        }
        events
    }

    fn assert_one_failure(events: &[Value], op_id: u64) {
        let terminals: Vec<_> = events.iter().filter(|event| {
            event["op_id"].as_u64() == Some(op_id)
                && matches!(event["type"].as_str(), Some(
                    "verification_failed" | "verification_request_started" | "op_outcome"
                ))
        }).collect();
        assert_eq!(terminals.len(), 1, "operation {op_id}: {events:?}");
        assert_eq!(terminals[0]["type"], "verification_failed");
        assert_eq!(terminals[0]["target_user_id"], "@missing:example.org");
    }

    #[test]
    fn overlapping_starts_each_receive_a_correlated_outcome() {
        let runtime = runtime();
        let (_server, alice, _bob) = runtime.block_on(server_with_signing_alice_and_bob());
        let bridge = bridge_with(alice);
        let ready = Arc::new(Barrier::new(3));
        let release = Arc::new((Mutex::new(false), Condvar::new()));
        let mut blockers = Vec::new();
        for _ in 0..2 {
            let ready = Arc::clone(&ready);
            let release = Arc::clone(&release);
            blockers.push(bridge.runtime.spawn(async move {
                ready.wait();
                let (lock, wake) = &*release;
                let mut released = lock.lock().unwrap();
                while !*released {
                    released = wake.wait(released).unwrap();
                }
            }));
        }
        ready.wait();
        let lifecycle = bridge.timelines.lifecycle();
        let first = unsafe { start(&bridge, "@missing:example.org", lifecycle, 71) };
        let second = unsafe { start(&bridge, "@missing:example.org", lifecycle, 72) };
        *release.0.lock().unwrap() = true;
        release.1.notify_all();
        bridge.runtime.block_on(futures_util::future::join_all(blockers));
        assert!(first.is_empty(), "{first}");
        assert!(second.is_empty(), "{second}");
        finish_starts(&bridge);
        let events = drain_events(&bridge);
        assert_one_failure(&events, 71);
        assert_one_failure(&events, 72);
        assert_eq!(events.iter().find(|event| event["op_id"] == 71).unwrap()["category"],
                   "cancelled_local");
    }

    #[test]
    fn an_abandoned_start_does_not_claim_confirmed_cancellation() {
        let bridge = RustClient::new(PathBuf::new()).unwrap();
        drop(super::StartOutcome {
            timelines: Arc::clone(&bridge.timelines),
            lifecycle: bridge.timelines.lifecycle(),
            events: Arc::clone(&bridge.events),
            target: user_id!("@missing:example.org").to_owned(),
            op_id: 73,
            finished: false,
        });
        let events = drain_events(&bridge);
        assert_one_failure(&events, 73);
        assert_eq!(events[0]["category"], "unknown");
    }

    #[test]
    fn a_new_start_preserves_earlier_correlated_failures() {
        let runtime = runtime();
        let (_server, alice, _bob) = runtime.block_on(server_with_signing_alice_and_bob());
        let bridge = bridge_with(alice);
        let lifecycle = bridge.timelines.lifecycle();
        for op_id in [81, 82] {
            let reply = unsafe { start(&bridge, "@missing:example.org", lifecycle, op_id) };
            assert!(reply.is_empty(), "{reply}");
            finish_starts(&bridge);
        }
        let events = drain_events(&bridge);
        assert_one_failure(&events, 81);
        assert_one_failure(&events, 82);
    }

    #[test]
    fn an_unavailable_verification_pool_refuses_the_start() {
        let runtime = runtime();
        let (_server, alice, _bob) = runtime.block_on(server_with_signing_alice_and_bob());
        let bridge = bridge_with(alice);
        let _ = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
            let _tasks = bridge.verification_tasks.lock().unwrap();
            panic!("poison the verification task pool");
        }));
        let reply = unsafe { start(
            &bridge, "@missing:example.org", bridge.timelines.lifecycle(), 91,
        ) };
        assert!(reply.contains("storage"), "{reply}");
        assert!(drain_events(&bridge).is_empty());
    }

    async fn crypto_client(server: &MatrixMockServer, user: &str, device: &str) -> Client {
        let user = UserId::parse(user).expect("user id");
        let device: &DeviceId = device.into();
        server
            .client_builder_for_crypto_end_to_end(&user, device)
            .build()
            .await
    }

    async fn server_with_signing_alice_and_bob() -> (MatrixMockServer, Client, Client) {
        let server = MatrixMockServer::new().await;
        server.mock_crypto_endpoints_preset().await;
        server.mock_versions().ok().mount().await;
        server
            .mock_room_state_encryption()
            .expect_any_access_token()
            .plain()
            .mount()
            .await;
        let alice = crypto_client(&server, "@alice:example.org", "ALICE").await;
        let bob = crypto_client(&server, "@bob:example.org", "BOB").await;
        alice
            .encryption()
            .bootstrap_cross_signing(None)
            .await
            .expect("alice signing");
        bob.encryption()
            .bootstrap_cross_signing(None)
            .await
            .expect("bob signing");
        (server, alice, bob)
    }

    fn member_event(user: &UserId, room: &matrix_sdk::ruma::RoomId) -> Raw<RoomMemberEvent> {
        Raw::new(&json!({
            "type": "m.room.member",
            "state_key": user.as_str(),
            "sender": user.as_str(),
            "content": {"membership": "join"},
            "event_id": format!("$join-{}", user.localpart()),
            "origin_server_ts": 1,
            "room_id": room.as_str(),
        }))
        .expect("raw member")
        .cast_unchecked()
    }

    async fn existing_dm(
        server: &MatrixMockServer,
        alice: &Client,
        bob: &UserId,
        active_peer: bool,
    ) -> matrix_sdk::ruma::OwnedRoomId {
        let room = room_id!("!SVkFJHzfwvuaIEawgC:localhost").to_owned();
        server.sync_joined_room(alice, &room).await;
        let mut direct = serde_json::Map::new();
        direct.insert(bob.to_string(), json!([room.as_str()]));
        server
            .mock_sync()
            .ok_and_run(alice, |builder| {
                builder.add_custom_global_account_data(json!({
                    "type": "m.direct",
                    "content": direct,
                }));
            })
            .await;
        let mut members = vec![member_event(alice.user_id().expect("alice"), &room)];
        if active_peer {
            members.push(member_event(bob, &room));
        }
        server.mock_get_members().ok(members).mount().await;
        room
    }

    #[test]
    fn target_validation_rejects_invalid_and_own_ids() {
        let own = user_id!("@alice:example.org");
        assert!(parse_target("@bob:example.org", own).is_ok());
        assert_eq!(
            parse_target("@alice:example.org", own),
            Err(StartRefusal::OwnAccount)
        );
        assert_eq!(
            parse_target("not-a-user", own),
            Err(StartRefusal::InvalidUser)
        );
    }

    #[test]
    fn absent_dm_creates_one_dm_for_the_intended_user() {
        let runtime = runtime();
        let (server, alice, bob) = runtime.block_on(server_with_signing_alice_and_bob());
        let bob_id = bob.user_id().expect("bob").to_owned();
        runtime.block_on(async {
            server
                .mock_create_room()
                .expect_any_access_token()
                .ok()
                .mount()
                .await;
            server
                .mock_room_send()
                .ok(event_id!("$verification"))
                .mount()
                .await;
        });

        let bridge = bridge_with(alice);
        let lifecycle = bridge.timelines.lifecycle();
        let reply = unsafe { start(&bridge, bob_id.as_str(), lifecycle, 42) };
        assert!(reply.is_empty(), "start dispatch: {reply}");

        let started = wait_for_event(
            &bridge,
            |event| {
                matches!(
                    event["type"].as_str(),
                    Some("verification_request_started" | "verification_failed")
                )
            },
            Duration::from_secs(30),
        );
        assert_eq!(
            started["type"],
            "verification_request_started",
            "start failed: {started}; requests: {:?}",
            request_lines(&runtime, &server)
        );
        assert_eq!(started["flow_tag"], OTHER_USER_FLOW_TAG);
        assert_eq!(started["target_user_id"], bob_id.as_str());
        assert_eq!(started["other_user_id"], bob_id.as_str());
        assert_eq!(started["is_self_verification"], false);
        assert_eq!(started["op_id"], 42);
        assert_eq!(started["lifecycle"], lifecycle);

        let requests = runtime
            .block_on(server.server().received_requests())
            .expect("requests");
        let create: Vec<_> = requests
            .iter()
            .filter(|request| request.url.path().ends_with("/createRoom"))
            .collect();
        assert_eq!(create.len(), 1, "unexpected createRoom count");
        let body: Value = serde_json::from_slice(&create[0].body).expect("create body");
        assert_eq!(body["invite"], json!([bob_id.as_str()]));
        assert_eq!(body["is_direct"], true);
        let sends = requests
            .iter()
            .filter(|request| request.url.path().contains("/send/m.room.message/"))
            .count();
        assert_eq!(sends, 1, "unexpected room message count");
        let invites = requests
            .iter()
            .filter(|request| request.url.path().ends_with("/invite"))
            .count();
        assert_eq!(invites, 0, "a new DM must not also invite separately");
        let to_device = requests
            .iter()
            .filter(|request| request.url.path().contains("/sendToDevice/"))
            .count();
        assert_eq!(
            to_device, 0,
            "the own-device path was used for another user"
        );
    }

    #[test]
    fn existing_dm_reuses_the_room_and_targets_the_intended_user() {
        let runtime = runtime();
        let (server, alice, bob) = runtime.block_on(server_with_signing_alice_and_bob());
        let bob_id = bob.user_id().expect("bob").to_owned();
        let room = runtime.block_on(existing_dm(&server, &alice, &bob_id, true));
        runtime.block_on(async {
            server
                .mock_room_send()
                .ok(event_id!("$verification"))
                .mount()
                .await;
        });

        let bridge = bridge_with(alice);
        let lifecycle = bridge.timelines.lifecycle();
        let reply = unsafe { start(&bridge, bob_id.as_str(), lifecycle, 7) };
        assert!(reply.is_empty(), "start dispatch: {reply}");
        let started = wait_for_event(
            &bridge,
            |event| {
                matches!(
                    event["type"].as_str(),
                    Some("verification_request_started" | "verification_failed")
                )
            },
            Duration::from_secs(30),
        );
        assert_eq!(
            started["type"],
            "verification_request_started",
            "start failed: {started}; requests: {:?}",
            request_lines(&runtime, &server)
        );
        assert_eq!(started["flow_tag"], OTHER_USER_FLOW_TAG);
        assert_eq!(started["target_user_id"], bob_id.as_str());

        let requests = runtime
            .block_on(server.server().received_requests())
            .expect("requests");
        assert_eq!(
            requests
                .iter()
                .filter(|request| request.url.path().ends_with("/createRoom"))
                .count(),
            0,
            "an existing DM was recreated"
        );
        assert_eq!(
            requests
                .iter()
                .filter(|request| request.url.path().ends_with("/invite"))
                .count(),
            0,
            "an active peer was invited again"
        );
        let sends: Vec<_> = requests
            .iter()
            .filter(|request| request.url.path().contains("/send/m.room.message/"))
            .collect();
        assert_eq!(sends.len(), 1, "unexpected room message count");
        let prefix = format!(
            "/_matrix/client/v3/rooms/{}/send/m.room.message/",
            room.as_str()
        );
        assert!(
            sends[0].url.path().starts_with(prefix.as_str()),
            "the request went to another room: {}",
            sends[0].url.path()
        );
    }

    #[test]
    fn removed_peer_is_reinvited_before_the_request() {
        let runtime = runtime();
        let (server, alice, bob) = runtime.block_on(server_with_signing_alice_and_bob());
        let bob_id = bob.user_id().expect("bob").to_owned();
        let room = runtime.block_on(existing_dm(&server, &alice, &bob_id, false));
        runtime.block_on(async {
            server.mock_invite_user_by_id().ok().mount().await;
            server
                .mock_room_send()
                .ok(event_id!("$verification"))
                .mount()
                .await;
        });

        let bridge = bridge_with(alice);
        let lifecycle = bridge.timelines.lifecycle();
        let reply = unsafe { start(&bridge, bob_id.as_str(), lifecycle, 9) };
        assert!(reply.is_empty(), "start dispatch: {reply}");
        let started = wait_for_event(
            &bridge,
            |event| {
                matches!(
                    event["type"].as_str(),
                    Some("verification_request_started" | "verification_failed")
                )
            },
            Duration::from_secs(30),
        );
        assert_eq!(
            started["type"],
            "verification_request_started",
            "start failed: {started}; requests: {:?}",
            request_lines(&runtime, &server)
        );
        assert_eq!(started["target_user_id"], bob_id.as_str());

        let requests = runtime
            .block_on(server.server().received_requests())
            .expect("requests");
        let invites: Vec<_> = requests
            .iter()
            .filter(|request| request.url.path().ends_with("/invite"))
            .collect();
        assert_eq!(invites.len(), 1, "a removed peer was not invited once");
        let body: Value = serde_json::from_slice(&invites[0].body).expect("invite body");
        assert_eq!(body["user_id"], bob_id.as_str());
        assert_eq!(
            requests
                .iter()
                .filter(|request| request.url.path().ends_with("/createRoom"))
                .count(),
            0,
            "an existing DM was recreated"
        );
        assert_eq!(
            requests
                .iter()
                .filter(|request| request.url.path().contains("/send/m.room.message/"))
                .count(),
            1,
            "unexpected room message count"
        );
        let _ = room;
    }

    #[test]
    fn own_identity_is_refused_without_any_request() {
        let runtime = runtime();
        let (server, alice) = runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            server.mock_crypto_endpoints_preset().await;
            server.mock_versions().ok().mount().await;
            let alice = crypto_client(&server, "@alice:example.org", "ALICE").await;
            alice
                .encryption()
                .bootstrap_cross_signing(None)
                .await
                .expect("signing");
            (server, alice)
        });
        let alice_id = alice.user_id().expect("alice").to_string();
        let bridge = bridge_with(alice);
        let lifecycle = bridge.timelines.lifecycle();
        let reply = unsafe { start(&bridge, &alice_id, lifecycle, 3) };
        assert!(
            reply.contains("cannot verify the signed-in account"),
            "own id was not refused: {reply}"
        );

        std::thread::sleep(Duration::from_millis(100));
        assert!(
            bridge
                .events
                .lock()
                .expect("events")
                .iter()
                .all(|raw| !raw.contains("verification_request_started")),
            "a refused own id produced a flow"
        );
        let requests = runtime
            .block_on(server.server().received_requests())
            .expect("requests");
        for needle in [
            "/createRoom",
            "/invite",
            "/send/m.room.message/",
            "/sendToDevice/",
        ] {
            assert_eq!(
                requests
                    .iter()
                    .filter(|request| request.url.path().contains(needle))
                    .count(),
                0,
                "a refused own id reached {needle}"
            );
        }
    }

    #[test]
    fn missing_target_identity_is_a_fixed_failure() {
        let runtime = runtime();
        let (server, alice) = runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            server.mock_crypto_endpoints_preset().await;
            server.mock_versions().ok().mount().await;
            let alice = crypto_client(&server, "@alice:example.org", "ALICE").await;
            alice
                .encryption()
                .bootstrap_cross_signing(None)
                .await
                .expect("signing");
            (server, alice)
        });
        let bob = user_id!("@bob:example.org");
        let bridge = bridge_with(alice);
        let lifecycle = bridge.timelines.lifecycle();
        let reply = unsafe { start(&bridge, bob.as_str(), lifecycle, 11) };
        assert!(reply.is_empty(), "start dispatch: {reply}");
        let failure = wait_for_event(
            &bridge,
            |event| event["type"] == "verification_failed",
            Duration::from_secs(30),
        );
        assert_eq!(failure["category"], "user_identity_missing");
        assert_eq!(failure["flow_id"], "");
        assert_eq!(failure["op_id"], 11);
        assert_eq!(failure["target_user_id"], bob.as_str());
        assert!(
            !failure.as_object().expect("object").contains_key("message"),
            "raw SDK prose leaked: {failure}"
        );

        let requests = runtime
            .block_on(server.server().received_requests())
            .expect("requests");
        for needle in [
            "/createRoom",
            "/invite",
            "/send/m.room.message/",
            "/sendToDevice/",
        ] {
            assert_eq!(
                requests
                    .iter()
                    .filter(|request| request.url.path().contains(needle))
                    .count(),
                0,
                "a missing identity still reached {needle}"
            );
        }
    }

    #[test]
    fn stale_lifecycle_is_refused_without_any_request() {
        let runtime = runtime();
        let (server, alice) = runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            server.mock_crypto_endpoints_preset().await;
            server.mock_versions().ok().mount().await;
            let alice = crypto_client(&server, "@alice:example.org", "ALICE").await;
            alice
                .encryption()
                .bootstrap_cross_signing(None)
                .await
                .expect("signing");
            (server, alice)
        });
        let bridge = bridge_with(alice);
        let old_lifecycle = bridge.timelines.lifecycle();
        bridge.timelines.advance_lifecycle();
        let reply = unsafe { start(&bridge, "@bob:example.org", old_lifecycle, 13) };
        assert!(reply.contains("stale lifecycle"), "not refused: {reply}");
        std::thread::sleep(Duration::from_millis(100));
        assert!(
            bridge
                .events
                .lock()
                .expect("events")
                .iter()
                .all(|raw| !raw.contains("verification_")),
            "a stale lifecycle produced a verification event"
        );
        let requests = runtime
            .block_on(server.server().received_requests())
            .expect("requests");
        for needle in [
            "/createRoom",
            "/invite",
            "/send/m.room.message/",
            "/sendToDevice/",
        ] {
            assert_eq!(
                requests
                    .iter()
                    .filter(|request| request.url.path().contains(needle))
                    .count(),
                0,
                "a stale lifecycle reached {needle}"
            );
        }
    }
}
