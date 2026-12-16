//! Room poll list for the room-info Polls tab: poll starts from the SDK
//! event cache plus a bounded backward `/messages` scan (never the live
//! timeline), tallied from each poll's reference relations.

use std::collections::{BTreeMap, HashMap};
use std::sync::Arc;
use std::time::Duration;

use matrix_sdk::{
    room::{IncludeRelations, MessagesOptions, RelationsOptions},
    ruma::{
        api::Direction,
        events::{
            poll::start::PollStartEventContent, relation::RelationType,
            AnySyncMessageLikeEvent, AnySyncTimelineEvent, SyncMessageLikeEvent,
        },
        serde::Raw,
        EventId, OwnedEventId, OwnedUserId, UInt, UserId,
    },
    Room,
};
use serde_json::json;

use crate::rooms::{joined_room, require_client};
use crate::{enqueue, RustClient};

const UNSTABLE_START_TYPE: &str = "org.matrix.msc3381.poll.start";
const PAGE_LIMIT: u32 = 100;
const RELATION_PAGES: usize = 16;
const MAX_POLLS: usize = 300;
const DAY_MS: u64 = 86_400_000;

#[derive(Clone, Debug)]
pub(crate) struct ParsedStart {
    pub event_id: OwnedEventId,
    pub sender: OwnedUserId,
    pub ts: u64,
    pub question: String,
    pub answers: Vec<String>,
    pub max_selections: u64,
    pub thread_root_id: String,
}

fn field<T: serde::de::DeserializeOwned>(
    raw: &Raw<AnySyncTimelineEvent>,
    name: &str,
) -> Option<T> {
    raw.get_field(name).ok().flatten()
}

pub(crate) fn parse_poll_start(
    raw: &Raw<AnySyncTimelineEvent>,
) -> Option<ParsedStart> {
    if crate::timeline::is_redacted(raw) {
        return None;
    }
    let kind: String = field(raw, "type")?;
    let event_id: OwnedEventId = field(raw, "event_id")?;
    let sender: OwnedUserId = field(raw, "sender")?;
    let ts: u64 = field(raw, "origin_server_ts")?;
    if kind == crate::stablepoll::START_TYPE {
        let content: PollStartEventContent = crate::stablepoll::parse_start(raw)?;
        let parsed = crate::stable_poll_start(&content)?;
        return Some(ParsedStart {
            event_id,
            sender,
            ts,
            question: parsed.question,
            answers: content
                .poll
                .answers
                .iter()
                .map(|answer| answer.id.clone())
                .collect(),
            max_selections: u64::from(content.poll.max_selections),
            thread_root_id: parsed.thread_root_id,
        });
    }
    if kind != UNSTABLE_START_TYPE {
        return None;
    }
    let event: AnySyncTimelineEvent = raw.deserialize().ok()?;
    let AnySyncTimelineEvent::MessageLike(AnySyncMessageLikeEvent::UnstablePollStart(
        SyncMessageLikeEvent::Original(poll),
    )) = &event
    else {
        return None;
    };
    let parsed = crate::unstable_poll_start(&poll.content)?;
    let content: serde_json::Value = field(raw, "content")?;
    let block = content.get("org.matrix.msc3381.poll.start")?;
    let answers: Vec<String> = block
        .get("answers")
        .and_then(|answers| answers.as_array())
        .map(|answers| {
            answers
                .iter()
                .filter_map(|answer| {
                    answer.get("id").and_then(|id| id.as_str()).map(ToOwned::to_owned)
                })
                .collect()
        })
        .unwrap_or_default();
    if answers.is_empty() {
        return None;
    }
    Some(ParsedStart {
        event_id,
        sender,
        ts,
        question: parsed.question,
        answers,
        max_selections: block
            .get("max_selections")
            .and_then(|value| value.as_u64())
            .unwrap_or(1),
        thread_root_id: parsed.thread_root_id,
    })
}

pub(crate) fn tally(
    start: &ParsedStart,
    relations: &[crate::stablepoll::Relating],
    may_end: impl Fn(&UserId) -> bool,
    own: &UserId,
) -> (usize, bool, bool) {
    let end = relations
        .iter()
        .filter(|relation| {
            relation.selections.is_none() && may_end(&relation.sender)
        })
        .map(|relation| u64::from(relation.ts.0))
        .min();
    let max_selections = start.max_selections.max(1) as usize;
    let mut latest: BTreeMap<String, Vec<String>> = BTreeMap::new();
    let mut ordered: Vec<&crate::stablepoll::Relating> = relations
        .iter()
        .filter(|relation| relation.selections.is_some())
        .collect();
    ordered.sort_by_key(|relation| u64::from(relation.ts.0));
    for relation in ordered {
        let ts = u64::from(relation.ts.0);
        if end.is_some_and(|end_ts| ts > end_ts) {
            continue;
        }
        latest.insert(
            relation.sender.to_string(),
            relation.selections.clone().unwrap_or_default(),
        );
    }
    let valid = |selections: &[String]| {
        !selections.is_empty()
            && selections.len() <= max_selections
            && selections
                .iter()
                .all(|id| start.answers.iter().any(|answer| answer == id))
    };
    let mut voters = 0usize;
    let mut you_voted = false;
    for (user, selections) in &latest {
        if valid(selections) {
            voters += 1;
            if user == own.as_str() {
                you_voted = true;
            }
        }
    }
    (voters, you_voted, end.is_some())
}

fn enqueue_failure(
    events: &crate::EventQueueRef,
    lifecycle: u64,
    room_id: &str,
    op_id: u64,
    window_days: u32,
    category: &str,
) {
    enqueue(events, json!({
        "type": "room_polls",
        "op_id": op_id,
        "lifecycle": lifecycle,
        "room_id": room_id,
        "ok": false,
        "category": category,
        "entries": [],
        "window_days": window_days,
        "has_more": false,
    }));
}

async fn poll_relations(
    room: &Room,
    poll_id: &EventId,
) -> Result<Vec<crate::stablepoll::Relating>, String> {
    let mut relations = Vec::new();
    let mut from = None;
    for _ in 0..RELATION_PAGES {
        let options = RelationsOptions {
            from,
            dir: Direction::Backward,
            limit: Some(UInt::from(PAGE_LIMIT)),
            include_relations: IncludeRelations::RelationsOfType(
                RelationType::Reference,
            ),
            recurse: true,
        };
        let page = room
            .relations(poll_id.to_owned(), options)
            .await
            .map_err(|err| {
                crate::rooms::classify_room_error(&err.to_string()).to_owned()
            })?;
        for relation in &page.chunk {
            let raw = relation.raw();
            if crate::timeline::is_redacted(raw)
                || crate::stablepoll::relation_target(raw).as_deref()
                    != Some(poll_id.as_str())
            {
                continue;
            }
            if let Some(relating) = crate::stablepoll::relating(raw) {
                relations.push(relating);
            }
        }
        from = page.next_batch_token;
        if from.is_none() {
            break;
        }
    }
    Ok(relations)
}

// The timeline menu's rule: only the poll's creator may end it.
fn can_end_poll(creator: &UserId, own: Option<&UserId>, ended: bool) -> bool {
    !ended && own.is_some_and(|own| own == creator)
}

fn has_more_polls(
    budget_exhausted: bool,
    budget_can_grow: bool,
    error: bool,
    stopped_covered_with_end: bool,
    saw_pre_cutoff_poll: bool,
) -> bool {
    (budget_exhausted && budget_can_grow)
        || error
        || stopped_covered_with_end
        || saw_pre_cutoff_poll
}

fn window_cutoff(window_days: u32) -> u64 {
    let now_ms = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|elapsed| elapsed.as_millis() as u64)
        .unwrap_or(0);
    now_ms.saturating_sub(u64::from(window_days.max(1)) * DAY_MS)
}

const SCAN_PAGE_CAP: usize = 240;

fn scan_pages(window_days: u32) -> usize {
    let blocks = (u64::from(window_days.max(1)) + 29) / 30;
    ((blocks * 40) as usize).min(SCAN_PAGE_CAP)
}

pub(crate) fn fetch_room_polls(
    bridge: &RustClient,
    room_id: String,
    window_days: u32,
    op_id: u64,
) -> Result<(), String> {
    let client = require_client(bridge)?;
    let room = joined_room(&client, &room_id)?;
    let own_id = client.user_id().map(ToOwned::to_owned);
    let events = Arc::clone(&bridge.events);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    let window_days = window_days.max(1);
    bridge.spawn_room_action(async move {
        let cutoff = window_cutoff(window_days);
        let mut saw_pre_cutoff_poll = false;
        let mut starts: HashMap<String, ParsedStart> = HashMap::new();
        if let Ok((cache, _drop_handles)) = crate::sdk_room_cache(&room).await {
            if let Ok(cached) = cache.events().await {
                for event in &cached {
                    if let Some(start) = parse_poll_start(event.raw()) {
                        if start.ts >= cutoff {
                            starts.insert(start.event_id.to_string(), start);
                        } else {
                            saw_pre_cutoff_poll = true;
                        }
                    }
                }
            }
        }

        let mut error_category: Option<String> = None;
        let mut stopped_covered_with_end = false;
        let mut broke = false;
        let mut from: Option<String> = None;
        let mut covered = false;
        for _ in 0..scan_pages(window_days) {
            if !timelines.lifecycle_current(lifecycle) {
                return;
            }
            let mut options = MessagesOptions::backward();
            options.limit = UInt::from(PAGE_LIMIT);
            options.from = from.clone();
            let page = tokio::time::timeout(
                Duration::from_secs(20),
                room.messages(options),
            )
            .await;
            let page = match page {
                Ok(Ok(page)) => page,
                Ok(Err(err)) => {
                    error_category = Some(
                        crate::rooms::classify_room_error(&err.to_string())
                            .to_owned(),
                    );
                    broke = true;
                    break;
                }
                Err(_) => {
                    error_category = Some("network".to_owned());
                    broke = true;
                    break;
                }
            };
            let mut oldest: Option<u64> = None;
            for event in &page.chunk {
                let Ok(value) = serde_json::from_str::<serde_json::Value>(
                    event.raw().json().get(),
                ) else {
                    continue;
                };
                let Ok(raw) = Raw::<AnySyncTimelineEvent>::from_json_string(
                    value.to_string(),
                ) else {
                    continue;
                };
                if let Some(start) = parse_poll_start(&raw) {
                    oldest = Some(oldest.map_or(start.ts, |oldest: u64| {
                        oldest.min(start.ts)
                    }));
                    if start.ts >= cutoff {
                        starts
                            .entry(start.event_id.to_string())
                            .or_insert(start);
                    } else {
                        saw_pre_cutoff_poll = true;
                    }
                }
                if let Some(ts) = value
                    .get("origin_server_ts")
                    .and_then(|ts| ts.as_u64())
                {
                    oldest = Some(oldest.map_or(ts, |oldest: u64| oldest.min(ts)));
                }
            }
            if oldest.is_some_and(|oldest| oldest < cutoff) {
                covered = true;
            }
            match page.end {
                Some(end) if !page.chunk.is_empty() => {
                    from = Some(end);
                    if covered {
                        stopped_covered_with_end = true;
                        broke = true;
                        break;
                    }
                }
                _ => {
                    covered = true;
                    broke = true;
                    break;
                }
            }
        }
        if let Some(category) = &error_category {
            if timelines.lifecycle_current(lifecycle) {
                enqueue_failure(
                    &events,
                    lifecycle,
                    &room_id,
                    op_id,
                    window_days,
                    category,
                );
            }
            return;
        }
        let has_more = has_more_polls(
            !broke,
            scan_pages(window_days) < SCAN_PAGE_CAP,
            false,
            stopped_covered_with_end,
            saw_pre_cutoff_poll,
        );

        let mut ordered: Vec<ParsedStart> = starts.into_values().collect();
        ordered.sort_by(|a, b| {
            b.ts.cmp(&a.ts)
                .then(b.event_id.as_str().cmp(a.event_id.as_str()))
        });
        ordered.truncate(MAX_POLLS);

        let levels = room.power_levels().await.ok();
        let mut entries = Vec::with_capacity(ordered.len());
        for start in &ordered {
            if !timelines.lifecycle_current(lifecycle) {
                return;
            }
            let relations = match poll_relations(&room, &start.event_id).await {
                Ok(relations) => relations,
                Err(category) => {
                    if timelines.lifecycle_current(lifecycle) {
                        enqueue_failure(
                            &events,
                            lifecycle,
                            &room_id,
                            op_id,
                            window_days,
                            &category,
                        );
                    }
                    return;
                }
            };
            let creator = start.sender.clone();
            let (total_voters, you_voted, ended) = match own_id.as_deref() {
                Some(own) => tally(&start, &relations, |user| {
                    crate::timeline::end_is_authorized(
                        &creator,
                        user,
                        levels.as_ref(),
                    )
                }, own),
                None => (0, false, false),
            };
            let can_end_poll =
                can_end_poll(&creator, own_id.as_deref(), ended);
            let member = room
                .get_member_no_sync(&start.sender)
                .await
                .ok()
                .flatten();
            entries.push(json!({
                "event_id": start.event_id.to_string(),
                "question": crate::pinned::one_line(&start.question),
                "sender": start.sender.to_string(),
                "sender_display_name": member
                    .as_ref()
                    .and_then(|m| m.display_name().map(|s| s.to_owned()))
                    .unwrap_or_default(),
                "sender_avatar_url": member
                    .as_ref()
                    .and_then(|m| m.avatar_url().map(|a| a.to_string()))
                    .unwrap_or_default(),
                "timestamp_ms": start.ts,
                "ended": ended,
                "total_voters": total_voters,
                "you_voted": you_voted,
                "can_end_poll": can_end_poll,
                "in_thread": !start.thread_root_id.is_empty(),
                "thread_root_id": start.thread_root_id,
            }));
        }

        if !timelines.lifecycle_current(lifecycle) {
            return;
        }
        enqueue(&events, json!({
            "type": "room_polls",
            "op_id": op_id,
            "lifecycle": lifecycle,
            "room_id": room_id,
            "ok": true,
            "window_days": window_days,
            "has_more": has_more,
            "entries": entries,
        }));
    });
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    fn raw(value: serde_json::Value) -> Raw<AnySyncTimelineEvent> {
        Raw::from_json_string(value.to_string()).unwrap()
    }

    fn stable_start(thread: bool) -> serde_json::Value {
        let mut content = json!({
            "m.text": [{"body": "Lunch?"}],
            "m.poll": {"kind": "m.disclosed", "max_selections": 1,
                "question": {"m.text": [{"body": "Lunch?"}]},
                "answers": [{"m.id": "a", "m.text": [{"body": "Pizza"}]},
                            {"m.id": "b", "m.text": [{"body": "Soup"}]}]}});
        if thread {
            content["m.relates_to"] =
                json!({"rel_type": "m.thread", "event_id": "$root"});
        }
        json!({"type": "m.poll.start", "event_id": "$poll", "sender": "@alice:x",
            "origin_server_ts": 1000, "content": content})
    }

    fn parsed(value: serde_json::Value) -> ParsedStart {
        parse_poll_start(&raw(value)).expect("poll start parses")
    }

    #[test]
    fn stable_and_unstable_starts_parse_with_answers() {
        let stable = parsed(stable_start(false));
        assert_eq!(stable.question, "Lunch?");
        assert_eq!(stable.answers, vec!["a", "b"]);
        assert!(stable.thread_root_id.is_empty());

        let unstable = json!({
            "type": "org.matrix.msc3381.poll.start", "event_id": "$upoll",
            "sender": "@alice:x", "origin_server_ts": 2000,
            "content": {
                "org.matrix.msc1767.text": "Tea?",
                "org.matrix.msc3381.poll.start": {
                    "kind": "org.matrix.msc3381.poll.disclosed",
                    "max_selections": 2,
                    "question": {"org.matrix.msc1767.text": "Tea?"},
                    "answers": [{"id": "a", "org.matrix.msc1767.text": "Tea"},
                                {"id": "b", "org.matrix.msc1767.text": "Coffee"}]}}});
        let unstable = parsed(unstable);
        assert_eq!(unstable.question, "Tea?");
        assert_eq!(unstable.answers, vec!["a", "b"]);
        assert_eq!(unstable.max_selections, 2);
    }

    #[test]
    fn a_threaded_stable_start_is_marked_in_thread() {
        let start = parsed(stable_start(true));
        assert_eq!(start.thread_root_id, "$root");
    }

    #[test]
    fn encrypted_and_redacted_starts_are_skipped() {
        let encrypted = json!({
            "type": "m.room.encrypted", "event_id": "$e", "sender": "@a:x",
            "origin_server_ts": 1000,
            "content": {"algorithm": "m.megolm.v1.aes-sha2",
                        "ciphertext": "x", "sender_key": "k",
                        "device_id": "D", "session_id": "s"}});
        assert!(parse_poll_start(&raw(encrypted)).is_none());

        let mut redacted = stable_start(false);
        redacted["unsigned"] = json!({"redacted_because": {
            "type": "m.room.redaction", "event_id": "$r", "sender": "@a:x",
            "origin_server_ts": 3000, "redacts": "$poll",
            "content": {"redacts": "$poll"}}});
        assert!(parse_poll_start(&raw(redacted)).is_none());
    }

    fn relating(sender: &str, ts: u64, selections: Option<&[&str]>) -> crate::stablepoll::Relating {
        crate::stablepoll::Relating {
            sender: UserId::parse(sender).unwrap().to_owned(),
            ts: matrix_sdk::ruma::MilliSecondsSinceUnixEpoch((ts as u32).into()),
            selections: selections.map(|list| {
                list.iter().map(|id| (*id).to_owned()).collect()
            }),
        }
    }

    #[test]
    fn tally_counts_latest_valid_votes_and_only_authorized_ends() {
        let start = parsed(stable_start(false));
        let own = UserId::parse("@me:x").unwrap();
        let relations = vec![
            relating("@bob:x", 2000, Some(&["a"])),
            relating("@me:x", 2100, Some(&["b"])),
            relating("@bob:x", 2200, Some(&["zzz"])),
            relating("@carol:x", 2300, Some(&["a"])),
            relating("@mallory:x", 2400, None),
        ];
        let (voters, you_voted, ended) =
            tally(&start, &relations, |user| user.as_str() == "@alice:x", &own);
        assert_eq!(voters, 2, "bob's spoiled latest vote counts for nothing");
        assert!(you_voted);
        assert!(!ended, "a stranger's end does not close the poll");

        let (voters, _, ended) =
            tally(&start, &relations, |user| user.as_str() == "@mallory:x", &own);
        assert!(ended);
        assert_eq!(voters, 2);
    }

    #[test]
    fn votes_after_an_authorized_end_are_dropped() {
        let start = parsed(stable_start(false));
        let own = UserId::parse("@me:x").unwrap();
        let relations = vec![
            relating("@bob:x", 2000, Some(&["a"])),
            relating("@alice:x", 2500, None),
            relating("@carol:x", 3000, Some(&["b"])),
        ];
        let (voters, _, ended) =
            tally(&start, &relations, |user| user.as_str() == "@alice:x", &own);
        assert!(ended);
        assert_eq!(voters, 1);
    }

    #[test]
    fn has_more_covers_each_stop_reason() {
        // Covered the window while older history remains.
        assert!(has_more_polls(false, true, false, true, false));
        // Room start reached, but a poll older than the window was seen.
        assert!(has_more_polls(false, true, false, false, true));
        // Room start reached and no older poll exists.
        assert!(!has_more_polls(false, true, false, false, false));
        assert!(has_more_polls(true, true, false, false, false));
        assert!(has_more_polls(false, true, true, false, false));
        // Budget exhausted below the cap: a wider window scans further.
        assert!(has_more_polls(
            true,
            scan_pages(30) < SCAN_PAGE_CAP,
            false,
            false,
            false
        ));
        // Budget exhausted at the capped window: widening cannot grow it.
        assert!(!has_more_polls(
            true,
            scan_pages(180) < SCAN_PAGE_CAP,
            false,
            false,
            false
        ));
    }

    #[test]
    fn only_the_creator_of_an_active_poll_may_end_it() {
        let creator = UserId::parse("@alice:x").unwrap();
        let moderator = UserId::parse("@mod:x").unwrap();
        let stranger = UserId::parse("@bob:x").unwrap();
        assert!(can_end_poll(&creator, Some(&creator), false));
        assert!(!can_end_poll(&creator, Some(&creator), true));
        assert!(!can_end_poll(&creator, Some(&moderator), false));
        assert!(!can_end_poll(&creator, Some(&stranger), false));
        assert!(!can_end_poll(&creator, None, false));
    }

    #[test]
    fn the_scan_budget_grows_with_the_window() {
        assert_eq!(scan_pages(30), 40);
        assert_eq!(scan_pages(60), 80);
        assert_eq!(scan_pages(900), 240);
        assert!(window_cutoff(30) < window_cutoff(1));
    }

    fn test_bridge() -> crate::RustClient {
        crate::RustClient::new(std::path::PathBuf::new()).expect("bridge")
    }

    fn bridge_with_joined_room(
        bridge: &crate::RustClient,
    ) -> (matrix_sdk::test_utils::mocks::MatrixMockServer, String) {
        use matrix_sdk::ruma::room_id;
        bridge.runtime.block_on(async {
            let server = matrix_sdk::test_utils::mocks::MatrixMockServer::new().await;
            let client = server.client_builder().build().await;
            let room = server
                .sync_joined_room(&client, room_id!("!polls:localhost"))
                .await;
            let room_id = room.room_id().to_owned();
            *bridge.client.lock().expect("client slot") = Some(client);
            (server, room_id.to_string())
        })
    }

    fn drain_room_polls(bridge: &crate::RustClient, op_id: u64) -> serde_json::Value {
        bridge.runtime.block_on(async {
            let deadline =
                tokio::time::Instant::now() + std::time::Duration::from_secs(15);
            loop {
                let found = {
                    let mut queue = bridge.events.lock().expect("events");
                    let index = queue.iter().position(|line| {
                        serde_json::from_str::<serde_json::Value>(line)
                            .map(|value| {
                                value["type"] == "room_polls"
                                    && value["op_id"] == op_id
                            })
                            .unwrap_or(false)
                    });
                    index.map(|index| {
                        let line = queue.remove(index).expect("queued event");
                        serde_json::from_str(&line).expect("event json")
                    })
                };
                if let Some(event) = found {
                    return event;
                }
                assert!(
                    tokio::time::Instant::now() < deadline,
                    "no room_polls event arrived"
                );
                tokio::time::sleep(std::time::Duration::from_millis(10)).await;
            }
        })
    }

    #[test]
    fn messages_failure_is_an_error_snapshot_not_an_empty_list() {
        let bridge = test_bridge();
        let (server, room_id) = bridge_with_joined_room(&bridge);
        bridge.runtime.block_on(async {
            server.mock_room_messages().error500().mount().await;
        });

        fetch_room_polls(&bridge, room_id, 30, 9101).expect("fetch accepted");
        let event = drain_room_polls(&bridge, 9101);
        assert_eq!(event["ok"], json!(false), "event: {event}");
        assert!(
            event["category"].as_str().is_some_and(|category| !category.is_empty()),
            "category must be set: {event}"
        );
        assert_eq!(event["entries"].as_array().map(Vec::len), Some(0));
        assert_eq!(event["has_more"], json!(false));
    }

    #[test]
    fn relations_failure_is_an_error_snapshot_not_a_zero_tally() {
        use matrix_sdk::ruma::events::AnyTimelineEvent;
        use matrix_sdk::test_utils::mocks::RoomMessagesResponseTemplate;

        let bridge = test_bridge();
        let (server, room_id) = bridge_with_joined_room(&bridge);
        let now_ms = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .expect("clock")
            .as_millis() as u64;
        let poll = json!({
            "type": "m.poll.start", "event_id": "$poll", "room_id": room_id,
            "sender": "@alice:localhost", "origin_server_ts": now_ms - 60_000,
            "content": {
                "m.text": [{"body": "Lunch?"}],
                "m.poll": {"kind": "m.disclosed", "max_selections": 1,
                    "question": {"m.text": [{"body": "Lunch?"}]},
                    "answers": [{"m.id": "a", "m.text": [{"body": "Pizza"}]},
                                {"m.id": "b", "m.text": [{"body": "Soup"}]}]}}});
        let chunk: Raw<AnyTimelineEvent> = serde_json::from_value(poll).unwrap();
        bridge.runtime.block_on(async {
            server
                .mock_room_messages()
                .ok(RoomMessagesResponseTemplate::default().events(vec![chunk]))
                .mount()
                .await;
            server.mock_room_relations().error500().mount().await;
        });

        fetch_room_polls(&bridge, room_id, 30, 9102).expect("fetch accepted");
        let event = drain_room_polls(&bridge, 9102);
        assert_eq!(event["ok"], json!(false), "event: {event}");
        assert!(
            event["category"].as_str().is_some_and(|category| !category.is_empty()),
            "category must be set: {event}"
        );
    }
}
