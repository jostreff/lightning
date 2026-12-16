
use std::time::Duration;

use matrix_sdk::Client;
use tokio::sync::broadcast::error::RecvError;

const MAX_AUTO_ATTEMPTS: u32 = 8;

#[derive(Clone, Copy, Debug)]
pub(crate) struct RecoveryPolicy {
    pub base: Duration,
    pub ceiling: Duration,
    pub forget_after: Duration,
}

impl RecoveryPolicy {
    pub(crate) const fn production() -> Self {
        Self {
            base: Duration::from_secs(2),
            ceiling: Duration::from_secs(60),
            forget_after: Duration::from_secs(300),
        }
    }

    pub(crate) fn delay(&self, attempt: u32) -> Duration {
        let factor = 1u32 << attempt.min(10);
        self.base.saturating_mul(factor).min(self.ceiling)
    }
}

fn redact(id: &str) -> String {
    use sha2::{Digest, Sha256};
    let digest = Sha256::digest(id.as_bytes());
    let hex: String = digest.iter().take(4).map(|b| format!("{b:02x}")).collect();
    format!("{}{hex}", id.chars().next().unwrap_or('?'))
}

fn category(error: &matrix_sdk::Error) -> &'static str {
    crate::rooms::classify_send_error(error)
}

pub(crate) fn spawn(client: Client, policy: RecoveryPolicy) {
    let mut errors = client.send_queue().subscribe_errors();
    tokio::spawn(async move {
        let mut state: std::collections::HashMap<
            matrix_sdk::ruma::OwnedRoomId,
            (u32, std::time::Instant),
        > = std::collections::HashMap::new();
        loop {
            let error = match tokio::time::timeout(Duration::from_secs(60), errors.recv()).await {
                Err(_) => {
                    if !client.is_active() {
                        return;
                    }
                    continue;
                }
                Ok(Ok(error)) => error,
                Ok(Err(RecvError::Lagged(_))) => continue,
                Ok(Err(RecvError::Closed)) => return,
            };
            let room = redact(error.room_id.as_str());
            if !error.is_recoverable {
                // 0.20 wedges this request and keeps the room queue behind it;
                // re-enabling cannot advance later sends. Retry unwedges this
                // item, Cancel removes it, and only then do queued sends move.
                eprintln!(
                    "lightning.send_queue: room={room} unrecoverable category={} \
(request wedged); later sends wait for Retry/Cancel",
                    category(&error.error)
                );
                continue;
            }
            let now = std::time::Instant::now();
            let entry = state.entry(error.room_id.clone()).or_insert((0, now));
            if now.duration_since(entry.1) > policy.forget_after {
                entry.0 = 0;
            }
            entry.1 = now;
            let attempt = entry.0;
            if attempt >= MAX_AUTO_ATTEMPTS {
                eprintln!(
                    "lightning.send_queue: room={room} recoverable category={} \
giving up automatic re-enable after {attempt} attempts; Retry is offered",
                    category(&error.error)
                );
                continue;
            }
            entry.0 += 1;
            let delay = policy.delay(attempt);
            eprintln!(
                "lightning.send_queue: room={room} recoverable category={} \
queue disabled; re-enabling in {} ms (attempt {})",
                category(&error.error),
                delay.as_millis(),
                attempt + 1
            );
            let client = client.clone();
            let room_id = error.room_id.clone();
            tokio::spawn(async move {
                tokio::time::sleep(delay).await;
                if let Some(room) = client.get_room(&room_id) {
                    room.send_queue().set_enabled(true);
                }
            });
        }
    });
}

pub(crate) enum QueuedSend {
    // None when a lagged subscription saw the request leave the queue
    // without its SentEvent.
    Sent(Option<matrix_sdk::ruma::OwnedEventId>),
    Failed(String),
    // Still queued after the wait: the room's timeline shows it.
    Unresolved,
}

fn handle_names(handle: &matrix_sdk::send_queue::SendHandle, txn: &matrix_sdk::ruma::TransactionId) -> bool {
    handle.transaction_id() == txn
}

pub(crate) fn handle_transaction_id(
    handle: &matrix_sdk::send_queue::SendHandle,
) -> Option<matrix_sdk::ruma::OwnedTransactionId> {
    Some(handle.transaction_id().to_owned())
}

fn is_ours(
    echo: &matrix_sdk::send_queue::LocalEcho,
    handle: &matrix_sdk::send_queue::SendHandle,
) -> bool {
    // By transaction id alone: an edit of the queued echo rewrites its content.
    matches!(echo.content, matrix_sdk::send_queue::LocalEchoContent::Event { .. })
        && handle_names(handle, &echo.transaction_id)
}

enum AfterLag {
    Gone,
    Wedged(String),
    Queued(matrix_sdk::ruma::OwnedTransactionId),
}

// Lost updates are recovered from the queue's own snapshot: absent means sent.
fn after_lag(
    echoes: &[matrix_sdk::send_queue::LocalEcho],
    handle: &matrix_sdk::send_queue::SendHandle,
) -> AfterLag {
    let Some(echo) = echoes.iter().find(|echo| is_ours(echo, handle)) else {
        return AfterLag::Gone;
    };
    match &echo.content {
        matrix_sdk::send_queue::LocalEchoContent::Event { send_error: Some(error), .. } => {
            AfterLag::Wedged(error.to_string())
        }
        _ => AfterLag::Queued(echo.transaction_id.clone()),
    }
}

/// Sends through the room's send queue rather than `Room::send`, so a
/// timeline opened while the request is in flight carries the local echo
/// and reconciles it, instead of the message vanishing until sync. A failure
/// removes the request, so "failed" still means nothing will be sent.
pub(crate) async fn send_queued(
    room: &matrix_sdk::Room,
    content: matrix_sdk::ruma::events::AnyMessageLikeEventContent,
    wait: Duration,
) -> QueuedSend {
    let queue = room.send_queue();
    // Overrides the recovery back-off for this room; a paused queue would
    // otherwise hold a message the user just sent until the next retry.
    queue.set_enabled(true);
    let Ok((_, updates)) = queue.subscribe().await else {
        return QueuedSend::Failed("the send queue is unavailable".to_owned());
    };
    let handle = match queue.send(content).await {
        Ok(handle) => handle,
        Err(err) => return QueuedSend::Failed(err.to_string()),
    };
    await_queued(&queue, updates, handle, wait).await
}

pub(crate) enum Acked {
    Sent,
    Failed(String),
    // Unanswered and could not be withdrawn: it may have been sent.
    Pending,
}

/// Queues `content` with a subscription taken first, as `await_queued` needs.
pub(crate) async fn enqueue_watched(
    room: &matrix_sdk::Room,
    content: matrix_sdk::ruma::events::AnyMessageLikeEventContent,
) -> (
    Option<tokio::sync::broadcast::Receiver<matrix_sdk::send_queue::RoomSendQueueUpdate>>,
    Option<matrix_sdk::send_queue::SendHandle>,
) {
    let queue = room.send_queue();
    queue.set_enabled(true);
    let updates = queue.subscribe().await.ok().map(|(_, updates)| updates);
    (updates, queue.send(content).await.ok())
}

/// `await_queued`, except that an unanswered request is withdrawn (removed,
/// or redacted once it lands if already in flight); only one that could not
/// be withdrawn is `Pending`.
pub(crate) async fn settle_acked(
    queue: &matrix_sdk::send_queue::RoomSendQueue,
    updates: tokio::sync::broadcast::Receiver<matrix_sdk::send_queue::RoomSendQueueUpdate>,
    handle: matrix_sdk::send_queue::SendHandle,
    wait: Duration,
) -> Acked {
    match await_queued(queue, updates, handle.clone(), wait).await {
        QueuedSend::Sent(_) => Acked::Sent,
        QueuedSend::Failed(reason) => Acked::Failed(reason),
        QueuedSend::Unresolved => abort_or_pending(handle).await,
    }
}

/// `await_queued` with an unanswered request left in the queue: it may still
/// be sent, so the outcome is uncertain rather than withdrawn or redacted.
pub(crate) async fn observe_acked(
    queue: &matrix_sdk::send_queue::RoomSendQueue,
    updates: tokio::sync::broadcast::Receiver<matrix_sdk::send_queue::RoomSendQueueUpdate>,
    handle: matrix_sdk::send_queue::SendHandle,
    wait: Duration,
) -> Acked {
    match await_queued(queue, updates, handle, wait).await {
        QueuedSend::Sent(_) => Acked::Sent,
        QueuedSend::Failed(reason) => Acked::Failed(reason),
        QueuedSend::Unresolved => Acked::Pending,
    }
}

pub(crate) async fn abort_or_pending(handle: matrix_sdk::send_queue::SendHandle) -> Acked {
    match handle.abort().await {
        Ok(true) => Acked::Failed("cancelled".to_owned()),
        _ => Acked::Pending,
    }
}

#[derive(Debug, PartialEq)]
pub(crate) enum CancelOutcome {
    Aborted,
    TooLate(Option<matrix_sdk::ruma::OwnedEventId>),
    Failed,
}

pub(crate) const CANCEL_IN_FLIGHT_WAIT: Duration = Duration::from_secs(60);

/// Cancels a local echo at the user's request without ever scheduling a
/// redaction. A queued request is removed and reported aborted. An in-flight
/// event's HTTP future is aborted, but the server may already have accepted
/// it: only a `SentEvent` is definitive, its cancellation stays unknown.
pub(crate) async fn cancel_unsent(
    room: &matrix_sdk::Room,
    handle: matrix_sdk::send_queue::SendHandle,
    txn: &matrix_sdk::ruma::TransactionId,
    wait: Duration,
) -> CancelOutcome {
    use matrix_sdk::send_queue::SendAbortOutcome;
    let Ok((_, updates)) = room.send_queue().subscribe().await else {
        return CancelOutcome::Failed;
    };
    let in_flight = match handle.abort_if_unsent().await {
        Ok(SendAbortOutcome::RemovedQueued) => false,
        Ok(SendAbortOutcome::AbortedInFlight) => true,
        Ok(SendAbortOutcome::NotFound) => return CancelOutcome::TooLate(None),
        Err(_) => return CancelOutcome::Failed,
    };

    match await_in_flight(updates, txn, wait).await {
        InFlight::Sent(event_id) => CancelOutcome::TooLate(Some(event_id)),
        InFlight::Cancelled if in_flight => CancelOutcome::TooLate(None),
        InFlight::Cancelled => CancelOutcome::Aborted,
        InFlight::Failed => match handle.abort_if_unsent().await {
            Ok(SendAbortOutcome::NotFound) | Err(_) => CancelOutcome::TooLate(None),
            Ok(_) => CancelOutcome::Aborted,
        },
        InFlight::Unknown => CancelOutcome::TooLate(None),
    }
}

enum InFlight {
    Sent(matrix_sdk::ruma::OwnedEventId),
    Cancelled,
    Failed,
    Unknown,
}

async fn await_in_flight(
    mut updates: tokio::sync::broadcast::Receiver<matrix_sdk::send_queue::RoomSendQueueUpdate>,
    txn: &matrix_sdk::ruma::TransactionId,
    wait: Duration,
) -> InFlight {
    use matrix_sdk::send_queue::RoomSendQueueUpdate;
    let deadline = tokio::time::Instant::now() + wait;
    loop {
        match tokio::time::timeout_at(deadline, updates.recv()).await {
            Ok(Ok(RoomSendQueueUpdate::SentEvent { transaction_id, event_id }))
                if &*transaction_id == txn =>
            {
                return InFlight::Sent(event_id);
            }
            Ok(Ok(RoomSendQueueUpdate::CancelledLocalEvent { transaction_id }))
                if &*transaction_id == txn =>
            {
                return InFlight::Cancelled;
            }
            Ok(Ok(RoomSendQueueUpdate::SendError { transaction_id, .. }))
                if &*transaction_id == txn =>
            {
                return InFlight::Failed;
            }
            Ok(Ok(_)) | Ok(Err(RecvError::Lagged(_))) => {}
            Ok(Err(RecvError::Closed)) | Err(_) => return InFlight::Unknown,
        }
    }
}

/// Waits for the server's answer to one queued request; `updates` must have
/// been subscribed before the request was queued.
pub(crate) async fn await_queued(
    queue: &matrix_sdk::send_queue::RoomSendQueue,
    mut updates: tokio::sync::broadcast::Receiver<matrix_sdk::send_queue::RoomSendQueueUpdate>,
    handle: matrix_sdk::send_queue::SendHandle,
    wait: Duration,
) -> QueuedSend {
    use matrix_sdk::send_queue::RoomSendQueueUpdate;
    let failed = |reason: String| {
        let handle = handle.clone();
        async move {
            let _ = handle.abort().await;
            QueuedSend::Failed(reason)
        }
    };
    let deadline = tokio::time::Instant::now() + wait;
    let mut txn: Option<matrix_sdk::ruma::OwnedTransactionId> = None;
    loop {
        let update = match tokio::time::timeout_at(deadline, updates.recv()).await {
            Ok(Ok(update)) => update,
            Ok(Err(RecvError::Lagged(_))) => {
                let Ok((echoes, fresh)) = queue.subscribe().await else {
                    return QueuedSend::Unresolved;
                };
                updates = fresh;
                match after_lag(&echoes, &handle) {
                    AfterLag::Gone => return QueuedSend::Sent(None),
                    AfterLag::Wedged(reason) => return failed(reason).await,
                    AfterLag::Queued(id) => txn = Some(id),
                }
                continue;
            }
            Ok(Err(RecvError::Closed)) | Err(_) => return QueuedSend::Unresolved,
        };
        let ours = |id: &matrix_sdk::ruma::OwnedTransactionId| txn.as_ref() == Some(id);
        match update {
            RoomSendQueueUpdate::NewLocalEvent(echo) if txn.is_none() => {
                if is_ours(&echo, &handle) {
                    txn = Some(echo.transaction_id);
                }
            }
            RoomSendQueueUpdate::SentEvent { transaction_id, event_id } if ours(&transaction_id) => {
                return QueuedSend::Sent(Some(event_id));
            }
            RoomSendQueueUpdate::SendError { transaction_id, error, is_recoverable: false }
                if ours(&transaction_id) =>
            {
                return failed(error.to_string()).await;
            }
            RoomSendQueueUpdate::CancelledLocalEvent { transaction_id } if ours(&transaction_id) => {
                return QueuedSend::Failed("cancelled".to_owned());
            }
            _ => {}
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use matrix_sdk::{
        ruma::{event_id, events::room::message::RoomMessageEventContent, room_id},
        send_queue::RoomSendQueueUpdate,
        test_utils::mocks::MatrixMockServer,
    };

    #[test]
    fn a_policy_refusal_logs_its_category_not_other() {
        let wedge = matrix_sdk::Error::SendQueueWedgeError(Box::new(
            matrix_sdk::QueueWedgeError::CrossVerificationRequired,
        ));
        assert_eq!(category(&wedge), "cross_verification_required");

        let olm = matrix_sdk::Error::OlmError(Box::new(
            matrix_sdk_base::crypto::OlmError::SessionRecipientCollectionError(
                matrix_sdk_base::crypto::SessionRecipientCollectionError::CrossSigningNotSetup,
            ),
        ));
        assert_eq!(category(&olm), "cross_signing_missing");

        let unsupported = matrix_sdk::Error::OlmError(Box::new(
            matrix_sdk_base::crypto::OlmError::EventError(
                matrix_sdk_base::crypto::EventError::UnsupportedAlgorithm,
            ),
        ));
        assert_eq!(category(&unsupported), "unsupported_encryption");

        let rebuilt = matrix_sdk::Error::SendQueueWedgeError(Box::new(
            matrix_sdk::QueueWedgeError::GenericApiError {
                msg: "the Encrypted message has been encrypted with a unsupported \
                      algorithm."
                    .to_owned(),
            },
        ));
        assert_eq!(category(&rebuilt), "unsupported_encryption");
    }

    #[test]
    fn the_delay_doubles_and_is_capped() {
        let p = RecoveryPolicy::production();
        assert_eq!(p.delay(0), Duration::from_secs(2));
        assert_eq!(p.delay(2), Duration::from_secs(8));
        assert_eq!(p.delay(20), Duration::from_secs(60));
    }

    #[derive(Clone, Copy, PartialEq)]
    enum Failure {
        Recoverable,
        Wedged,
    }

    async fn delivered_without_user_action(failure: Failure, recover: bool) -> bool {
        let server = MatrixMockServer::new().await;
        let client = server.client_builder().build().await;
        let room_id = room_id!("!stuck:localhost");
        let room = server.sync_joined_room(&client, room_id).await;
        if recover {
            spawn(
                client.clone(),
                RecoveryPolicy {
                    base: Duration::from_millis(100),
                    ceiling: Duration::from_millis(400),
                    forget_after: Duration::from_secs(60),
                },
            );
        }
        server.mock_room_state_encryption().plain().mount().await;
        match failure {
            Failure::Recoverable => {
                server.mock_room_send().error500().up_to_n_times(8).mount().await;
            }
            Failure::Wedged => {
                server.mock_room_send().error_too_large().up_to_n_times(1).mount().await;
            }
        }

        // Mounted second: wiremock tries mocks in mount order, so this answers
        // once the failures above are spent.
        server.mock_room_send().ok(event_id!("$sent")).mount().await;
        let queue = room.send_queue();
        let (_, mut updates) = queue.subscribe().await.unwrap();
        queue.send(RoomMessageEventContent::text_plain("a").into()).await.unwrap();
        queue.send(RoomMessageEventContent::text_plain("b").into()).await.unwrap();

        let window = Duration::from_secs(if recover { 20 } else { 6 });
        let deadline = tokio::time::Instant::now() + window;
        let mut sent = 0;
        let mut errors = 0;
        while let Ok(Ok(update)) = tokio::time::timeout_at(deadline, updates.recv()).await {
            match update {
                RoomSendQueueUpdate::SendError { is_recoverable, .. } => {
                    errors += 1;
                    assert_eq!(is_recoverable, failure == Failure::Recoverable);
                }
                RoomSendQueueUpdate::SentEvent { .. } => {
                    sent += 1;
                    let want = if failure == Failure::Wedged { 1 } else { 2 };
                    if sent == want {
                        assert!(errors >= 1, "the mock should have failed at least once");
                        return true;
                    }
                }
                _ => {}
            }
        }
        if failure == Failure::Wedged {
            let echoes = client.send_queue().local_echoes().await.unwrap();
            let first = echoes
                .get(room_id)
                .and_then(|echoes| echoes.first())
                .expect("the wedged event is still queued");
            assert!(
                matches!(
                    first.content,
                    matrix_sdk::send_queue::LocalEchoContent::Event {
                        send_error: Some(_),
                        ..
                    }
                ),
                "the first item did not actually wedge"
            );
            assert!(errors >= 1, "the mock never produced the unrecoverable error");
        }
        false
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn a_timeline_opened_mid_send_keeps_the_message_and_reconciles_it() {
        use matrix_sdk_ui::timeline::RoomExt;
        let server = MatrixMockServer::new().await;
        let client = server.client_builder().build().await;
        let room_id = room_id!("!mid:localhost");
        let room = server.sync_joined_room(&client, room_id).await;
        server.mock_room_state_encryption().plain().mount().await;
        server
            .mock_room_send()
            .with_delay(Duration::from_millis(800)).ok(event_id!("$sent"))
            .mount()
            .await;

        let sending = {
            let room = room.clone();
            tokio::spawn(async move {
                send_queued(
                    &room,
                    RoomMessageEventContent::text_plain("hello").into(),
                    Duration::from_secs(10),
                )
                .await
            })
        };
        tokio::time::sleep(Duration::from_millis(200)).await;
        let timeline = room.timeline().await.unwrap();
        let mut echoed = false;
        for _ in 0..10 {
            echoed = timeline.items().await.iter().any(|item| {
                item.as_event().is_some_and(|ev| {
                    ev.is_local_echo()
                        && ev.content().as_message().is_some_and(|m| m.body() == "hello")
                })
            });
            if echoed {
                break;
            }
            tokio::time::sleep(Duration::from_millis(30)).await;
        }
        assert!(echoed, "a timeline opened mid-send does not show the message being sent");
        match sending.await.unwrap() {
            QueuedSend::Sent(id) => assert_eq!(id.as_deref(), Some(event_id!("$sent"))),
            _ => panic!("the queued send did not report the server's event id"),
        }
    }

    async fn local_echo(
        timeline: &matrix_sdk_ui::Timeline,
        body: &str,
    ) -> Option<(matrix_sdk::send_queue::SendHandle, matrix_sdk::ruma::OwnedTransactionId)> {
        for _ in 0..50 {
            let found = timeline.items().await.iter().find_map(|item| {
                let ev = item.as_event()?;
                if !ev.content().as_message().is_some_and(|m| m.body() == body) {
                    return None;
                }
                Some((ev.local_echo_send_handle()?, ev.transaction_id()?.to_owned()))
            });
            if found.is_some() {
                return found;
            }
            tokio::time::sleep(Duration::from_millis(20)).await;
        }
        None
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn a_cancelled_queued_send_is_aborted_and_never_reaches_the_server() {
        use matrix_sdk_ui::timeline::RoomExt;
        let server = MatrixMockServer::new().await;
        let client = server.client_builder().build().await;
        let room = server.sync_joined_room(&client, room_id!("!abort:localhost")).await;
        server.mock_room_state_encryption().plain().mount().await;
        server.mock_room_send().ok(event_id!("$leaked")).expect(0).mount().await;
        let timeline = room.timeline().await.unwrap();
        let queue = room.send_queue();
        queue.set_enabled(false);
        queue.send(RoomMessageEventContent::text_plain("stop").into()).await.unwrap();
        let (handle, txn) = local_echo(&timeline, "stop").await.expect("no local echo");

        let outcome = cancel_unsent(&room, handle, &txn, Duration::from_secs(2)).await;
        assert_eq!(outcome, CancelOutcome::Aborted);
        let mut gone = false;
        for _ in 0..50 {
            gone = !timeline.items().await.iter().any(|item| {
                item.as_event().is_some_and(|ev| ev.transaction_id() == Some(&*txn))
            });
            if gone {
                break;
            }
            tokio::time::sleep(Duration::from_millis(20)).await;
        }
        assert!(gone, "an aborted send still has a row");
        queue.set_enabled(true);
        tokio::time::sleep(Duration::from_millis(300)).await;
        assert!(queue.subscribe().await.unwrap().0.is_empty());
        server.server().verify().await;
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn a_cancel_of_an_in_flight_send_aborts_it_and_never_redacts() {
        use matrix_sdk_ui::timeline::RoomExt;
        let server = MatrixMockServer::new().await;
        let client = server.client_builder().build().await;
        let room = server.sync_joined_room(&client, room_id!("!late:localhost")).await;
        server.mock_room_state_encryption().plain().mount().await;
        server
            .mock_room_send()
            .with_delay(Duration::from_millis(1200)).ok(event_id!("$late"))
            .mount()
            .await;
        server.mock_room_redact().ok(event_id!("$redaction")).expect(0).mount().await;
        let timeline = room.timeline().await.unwrap();
        let queue = room.send_queue();
        queue.set_enabled(true);
        let (_, mut updates) = queue.subscribe().await.unwrap();
        queue.send(RoomMessageEventContent::text_plain("oops").into()).await.unwrap();
        let (handle, txn) = local_echo(&timeline, "oops").await.expect("no local echo");
        tokio::time::timeout(Duration::from_secs(10), async {
            loop {
                if server.server().received_requests().await.unwrap().iter()
                    .any(|request| request.url.path().ends_with(txn.as_str()))
                {
                    break;
                }
                tokio::time::sleep(Duration::from_millis(10)).await;
            }
        }).await.expect("send was not dispatched");

        let outcome = cancel_unsent(&room, handle, &txn, Duration::from_secs(10)).await;
        assert_eq!(outcome, CancelOutcome::TooLate(None));
        // No SentEvent may follow the cancellation.
        tokio::time::sleep(Duration::from_millis(1500)).await;
        let mut sent_seen = false;
        while let Ok(Ok(update)) =
            tokio::time::timeout(Duration::from_millis(200), updates.recv()).await
        {
            if matches!(update, RoomSendQueueUpdate::SentEvent { .. }) {
                sent_seen = true;
            }
        }
        assert!(!sent_seen, "a cancelled in-flight send was reported sent");
        assert!(queue.subscribe().await.unwrap().0.is_empty());
        let mut gone = false;
        for _ in 0..50 {
            gone = !timeline.items().await.iter().any(|item| {
                item.as_event().is_some_and(|ev| ev.transaction_id() == Some(&*txn))
            });
            if gone {
                break;
            }
            tokio::time::sleep(Duration::from_millis(20)).await;
        }
        assert!(gone, "an aborted in-flight send still has a row");
        server.server().verify().await;
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn a_refused_send_reports_failure() {
        let server = MatrixMockServer::new().await;
        let client = server.client_builder().build().await;
        let room_id = room_id!("!refused:localhost");
        let room = server.sync_joined_room(&client, room_id).await;
        server.mock_room_state_encryption().plain().mount().await;
        server.mock_room_send().error_too_large().mount().await;
        let outcome = send_queued(
            &room,
            RoomMessageEventContent::text_plain("x").into(),
            Duration::from_secs(10),
        )
        .await;
        assert!(matches!(outcome, QueuedSend::Failed(_)));
        assert!(
            room.send_queue().subscribe().await.unwrap().0.is_empty(),
            "a failed send stays queued and could still go out later"
        );
    }

    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn a_strict_send_from_an_unverified_session_is_refused_before_any_event() {
        use matrix_sdk::ruma::{device_id, user_id};
        use matrix_sdk_base::crypto::CollectStrategy;

        let server = MatrixMockServer::new().await;
        server.mock_crypto_endpoints_preset().await;
        server
            .mock_send_to_device()
            .expect_any_access_token()
            .ok()
            .mount()
            .await;
        let alice = user_id!("@alice:localhost");
        let device = device_id!("ALICEDEVICE");
        let client = server
            .client_builder_for_crypto_end_to_end(alice, device)
            .on_builder(|builder| {
                builder.with_room_key_recipient_strategy(CollectStrategy::IdentityBasedStrategy)
            })
            .build()
            .await;
        server
            .mock_room_state_encryption()
            .expect_any_access_token()
            .encrypted()
            .mount()
            .await;
        let room = server.sync_joined_room(&client, room_id!("!strict:localhost")).await;
        let member = |user_id: &str, event_id: &str| {
            matrix_sdk::ruma::serde::Raw::<
                matrix_sdk::ruma::events::room::member::RoomMemberEvent,
            >::from_json_string(
                serde_json::json!({
                    "type": "m.room.member",
                    "state_key": user_id,
                    "sender": user_id,
                    "room_id": "!strict:localhost",
                    "event_id": event_id,
                    "origin_server_ts": 1_700_000_000_000_u64,
                    "unsigned": { "age": 0 },
                    "content": { "membership": "join", "displayname": user_id },
                })
                .to_string(),
            )
            .expect("member raw")
        };
        server
            .mock_get_members()
            .ok(vec![
                member("@alice:localhost", "$member-alice"),
                member("@bob:localhost", "$member-bob"),
            ])
            .mount()
            .await;
        server
            .mock_room_send()
            .ok(event_id!("$strict-sent"))
            .expect(0)
            .mount()
            .await;

        let mut errors = client.send_queue().subscribe_errors();
        room.send_queue()
            .send(RoomMessageEventContent::text_plain("strict").into())
            .await
            .unwrap();
        let room_id = room.room_id().to_owned();
        let error = tokio::time::timeout(Duration::from_secs(10), async {
            loop {
                let error = errors.recv().await.expect("send error channel closed");
                if error.room_id == room_id {
                    break error;
                }
            }
        })
        .await
        .expect("the strict send was never refused");
        assert!(!error.is_recoverable, "the refusal wedged instead of disabling the queue");
        assert_eq!(category(&error.error), "cross_verification_required");
        server.server().verify().await;
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn a_send_handle_names_its_transaction_id() {
        let server = MatrixMockServer::new().await;
        let client = server.client_builder().build().await;
        let room = server.sync_joined_room(&client, room_id!("!dbg:localhost")).await;
        server.mock_room_state_encryption().plain().mount().await;
        let queue = room.send_queue();
        queue.set_enabled(false);
        let (_, mut updates) = queue.subscribe().await.unwrap();
        let handle = queue.send(RoomMessageEventContent::text_plain("d").into()).await.unwrap();
        let RoomSendQueueUpdate::NewLocalEvent(echo) = updates.recv().await.unwrap() else {
            panic!("no local echo");
        };
        assert!(
            handle_names(&handle, &echo.transaction_id),
            "SendHandle's transaction id changed: {handle:?}"
        );
        assert_eq!(
            handle_transaction_id(&handle),
            Some(echo.transaction_id.clone()),
            "the accessor transaction id must match the local echo"
        );
        assert!(!handle_names(&handle, matrix_sdk::ruma::TransactionId::new().as_ref()));
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn a_lagged_watcher_reads_its_outcome_from_the_queue() {
        let server = MatrixMockServer::new().await;
        let client = server.client_builder().build().await;
        let room = server.sync_joined_room(&client, room_id!("!lag:localhost")).await;
        server.mock_room_state_encryption().plain().mount().await;
        server.mock_room_send().error_too_large().mount().await;
        let queue = room.send_queue();
        queue.set_enabled(false);
        let (_, mut updates) = queue.subscribe().await.unwrap();
        let handle = queue.send(RoomMessageEventContent::text_plain("ours").into()).await.unwrap();
        let other = queue.send(RoomMessageEventContent::text_plain("other").into()).await.unwrap();
        let echoes = queue.subscribe().await.unwrap().0;
        let (AfterLag::Queued(mine), AfterLag::Queued(theirs)) =
            (after_lag(&echoes, &handle), after_lag(&echoes, &other))
        else {
            panic!("a queued send read as gone");
        };
        assert_ne!(mine, theirs, "two sends matched the same queued echo");
        assert!(matches!(after_lag(&[], &handle), AfterLag::Gone));

        assert!(handle.edit(RoomMessageEventContent::text_plain("edited").into()).await.unwrap());
        let echoes = queue.subscribe().await.unwrap().0;
        assert!(
            matches!(after_lag(&echoes, &handle), AfterLag::Queued(_)),
            "an edited, still-queued echo read as sent"
        );
        other.abort().await.unwrap();

        queue.set_enabled(true);
        let deadline = tokio::time::Instant::now() + Duration::from_secs(6);
        while let Ok(Ok(update)) = tokio::time::timeout_at(deadline, updates.recv()).await {
            if matches!(update, RoomSendQueueUpdate::SendError { is_recoverable: false, .. }) {
                break;
            }
        }
        let echoes = queue.subscribe().await.unwrap().0;
        assert!(matches!(after_lag(&echoes, &handle), AfterLag::Wedged(_)));
    }

    async fn settled(room: &matrix_sdk::Room, wait: Duration) -> Acked {
        let (updates, handle) =
            enqueue_watched(room, RoomMessageEventContent::text_plain("fwd").into()).await;
        settle_acked(&room.send_queue(), updates.unwrap(), handle.unwrap(), wait).await
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn an_acked_send_reports_the_servers_acceptance() {
        let server = MatrixMockServer::new().await;
        let client = server.client_builder().build().await;
        let room = server.sync_joined_room(&client, room_id!("!ack:localhost")).await;
        server.mock_room_state_encryption().plain().mount().await;
        server.mock_room_send().ok(event_id!("$acked")).mount().await;
        assert!(matches!(settled(&room, Duration::from_secs(10)).await, Acked::Sent));
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn an_acked_send_the_server_refuses_is_a_failure_and_leaves_the_queue() {
        let server = MatrixMockServer::new().await;
        let client = server.client_builder().build().await;
        let room = server.sync_joined_room(&client, room_id!("!nack:localhost")).await;
        server.mock_room_state_encryption().plain().mount().await;
        server.mock_room_send().error_too_large().mount().await;
        assert!(matches!(settled(&room, Duration::from_secs(10)).await, Acked::Failed(_)));
        assert!(room.send_queue().subscribe().await.unwrap().0.is_empty());
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn an_unanswered_acked_send_still_queued_is_withdrawn_and_failed() {
        let server = MatrixMockServer::new().await;
        let client = server.client_builder().build().await;
        let room = server.sync_joined_room(&client, room_id!("!parked:localhost")).await;
        server.mock_room_state_encryption().plain().mount().await;
        let queue = room.send_queue();
        queue.set_enabled(false);
        let (_, updates) = queue.subscribe().await.unwrap();
        let handle = queue.send(RoomMessageEventContent::text_plain("p").into()).await.unwrap();
        let outcome = settle_acked(&queue, updates, handle, Duration::from_millis(300)).await;
        assert!(matches!(outcome, Acked::Failed(_)));
        assert!(
            queue.subscribe().await.unwrap().0.is_empty(),
            "a send reported as failed is still queued and could go out after a retry"
        );
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn an_unanswered_acked_send_already_in_flight_is_withdrawn_and_failed() {
        let server = MatrixMockServer::new().await;
        let client = server.client_builder().build().await;
        let room = server.sync_joined_room(&client, room_id!("!slow:localhost")).await;
        server.mock_room_state_encryption().plain().mount().await;
        server
            .mock_room_send()
            .with_delay(Duration::from_secs(3)).ok(event_id!("$late"))
            .mount()
            .await;
        assert!(matches!(settled(&room, Duration::from_millis(500)).await, Acked::Failed(_)));
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn a_send_that_cannot_be_withdrawn_is_pending_not_failed() {
        let server = MatrixMockServer::new().await;
        let client = server.client_builder().build().await;
        let room = server.sync_joined_room(&client, room_id!("!gone:localhost")).await;
        server.mock_room_state_encryption().plain().mount().await;
        server.mock_room_send().ok(event_id!("$out")).mount().await;
        let (updates, handle) =
            enqueue_watched(&room, RoomMessageEventContent::text_plain("out").into()).await;
        let handle = handle.unwrap();
        let outcome = await_queued(
            &room.send_queue(), updates.unwrap(), handle.clone(), Duration::from_secs(10),
        )
        .await;
        assert!(matches!(outcome, QueuedSend::Sent(_)));
        assert!(matches!(abort_or_pending(handle).await, Acked::Pending));
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn a_recoverable_send_error_is_retried_without_a_new_send() {
        assert!(delivered_without_user_action(Failure::Recoverable, true).await);
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn a_message_queued_behind_a_wedged_one_waits_for_the_user() {
        // 0.20 keeps the room's queue blocked by the wedged request, preserving
        // order; only Retry/Cancel releases the messages behind it.
        assert!(!delivered_without_user_action(Failure::Wedged, true).await);
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn without_the_listener_a_recoverable_error_parks_the_queue() {
        assert!(!delivered_without_user_action(Failure::Recoverable, false).await);
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn without_the_listener_a_wedged_message_parks_the_queue() {
        assert!(!delivered_without_user_action(Failure::Wedged, false).await);
    }
}
