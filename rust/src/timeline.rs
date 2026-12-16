//! Live SDK timeline registry.
//!
//! Owns the `matrix_sdk_ui::Timeline` for the open room. One subscription
//! at a time: opening a room advances the room generation, cancels the
//! previous subscription task, drops the previous `Timeline`, and forwards
//! the new one's snapshot and `VectorDiff` stream to C++ as JSON.
//!
//! Never serializes key material, ciphertext or raw decrypted event JSON.

use std::{
    collections::{HashMap, HashSet, VecDeque},
    sync::{
        atomic::{AtomicBool, AtomicU64, Ordering},
        Arc, Mutex, RwLock,
    },
};

use futures_util::StreamExt;
use matrix_sdk::{
    attachment::{AttachmentInfo, Thumbnail},
    room::edit::EditedContent,
    ruma::{
        api::client::receipt::create_receipt::v3::ReceiptType,
        events::{
            poll::{
                start::PollKind,
                unstable_end::UnstablePollEndEventContent,
                unstable_response::UnstablePollResponseEventContent,
                unstable_start::{
                    NewUnstablePollStartEventContent, UnstablePollAnswer,
                    UnstablePollAnswers, UnstablePollStartContentBlock,
                    UnstablePollStartEventContent,
                },
            },
            receipt::Receipt,
            rtc::notification::CallIntent,
            room::{
                message::{
                    FormattedBody, MessageFormat, MessageType,
                    RoomMessageEventContent,
                    RoomMessageEventContentWithoutRelation, TextMessageEventContent,
                },
                MediaSource,
            },
            AnyMessageLikeEventContent, Mentions, MessageLikeEventType,
        },
        EventId, OwnedDeviceId, OwnedEventId, OwnedRoomId, OwnedTransactionId, OwnedUserId, RoomId,
        TransactionId, UserId,
    },
    Client,
};
use matrix_sdk::ruma::{events::AnySyncTimelineEvent, room_version_rules::RoomVersionRules};
use matrix_sdk::send_queue::RoomSendQueueUpdate;
use matrix_sdk_ui::{
    eyeball_im::{Vector, VectorDiff},
    timeline::{
        default_event_filter,
        thread_list_service::{ThreadListItem, ThreadListItemEvent, ThreadListService},
        AttachmentConfig, AttachmentSource, EncryptedMessage, EventSendState,
        EventTimelineItem, MsgLikeKind, PollResult, Timeline, TimelineBuilder,
        TimelineDetails, TimelineEventFocusThreadMode, TimelineEventItemId, TimelineFocus, TimelineItem,
        TimelineItemContent, TimelineItemKind, TimelineReadReceiptTracking,
        VirtualTimelineItem,
    },
};
use serde_json::json;

use crate::enqueue;
use crate::warm_rooms::SubscriptionSet;
use matrix_sdk_ui::room_list_service::RoomListService;

// A blocking filesystem read may survive cancellation of its Tokio future.
// Closing this per-handle gate waits for such reads and excludes queued readers.
#[derive(Clone, Default)]
struct AttachmentReads(Arc<RwLock<bool>>);

impl AttachmentReads {
    fn with_open<T>(&self, read: impl FnOnce() -> T) -> Option<T> {
        let closed = self.0.read().unwrap_or_else(|e| e.into_inner());
        if *closed {
            return None;
        }
        let result = read();
        drop(closed);
        Some(result)
    }

    async fn read(&self, path: std::path::PathBuf) -> Option<Vec<u8>> {
        let reads = self.clone();
        tokio::task::spawn_blocking(move || {
            reads.with_open(|| std::fs::read(path).ok()).flatten()
        })
        .await
        .ok()
        .flatten()
    }

    fn close(&self) {
        *self.0.write().unwrap_or_else(|e| e.into_inner()) = true;
    }
}

/// What an outgoing attachment send starts from. The SDK derives a File
/// source's name from the path unless an explicit outgoing name was supplied.
/// Resolve both file forms under the retirement gate before giving the SDK data.
pub(crate) enum OutgoingSource {
    Plain(AttachmentSource),
    FileNamed {
        path: std::path::PathBuf,
        filename: String,
    },
}

impl From<AttachmentSource> for OutgoingSource {
    fn from(source: AttachmentSource) -> Self {
        Self::Plain(source)
    }
}

impl OutgoingSource {
    async fn resolve(self, reads: &AttachmentReads) -> Option<AttachmentSource> {
        let (path, filename) = match self {
            Self::Plain(AttachmentSource::File(path)) => {
                let filename = path.file_name()?.to_str()?.to_owned();
                (path, filename)
            }
            Self::Plain(source) => return Some(source),
            Self::FileNamed { path, filename } => (path, filename),
        };
        let bytes = reads.read(path).await?;
        Some(AttachmentSource::Data { bytes, filename })
    }

    /// Resolves and sends on the timeline. Out of line so the callers' async
    /// blocks hold one named future instead of two inlined ones — a generator
    /// layout with both inlined overflowed rustc's depth limit. Unwedges here,
    /// immediately before the queue-backed send.
    ///
    /// Returns the queue's transaction id only once it has accepted the
    /// payload; the caller releases its own copy on that, not on delivery.
    async fn send_on(
        self,
        timeline: &Timeline,
        reads: &AttachmentReads,
        mime: mime::Mime,
        mut config: AttachmentConfig,
    ) -> Option<OwnedTransactionId> {
        let source = self.resolve(reads).await?;
        let transaction_id = config
            .txn_id
            .get_or_insert_with(TransactionId::new)
            .clone();
        unwedge_send_queue(timeline);
        timeline
            .send_attachment(source, mime, config)
            .use_send_queue()
            .await
            .ok()
            .map(|()| transaction_id)
    }
}

/// Build an m.mentions payload from MXID strings. Invalid ids are dropped.
///
/// ALWAYS returns a value, and an empty one is not the same as none: an
/// outgoing event that carries `"m.mentions": {}` tells every receiving server
/// it uses intentional mentions (MSC3952, spec v1.7), while one WITHOUT the key
/// is still matched by the legacy `.m.rule.contains_display_name`,
/// `.m.rule.contains_user_name` and `.m.rule.roomnotif` body rules. So "ask Max
/// about it" would highlight anyone named Max, a typed "@room" would ping the
/// room, and because `contains_display_name` precedes `.m.rule.suppress_edits`
/// every `* ...` edit would ping them again. Element and Element X always send
/// the key. `add_mentions` must be called before any relation-adding method
/// (reply / replacement), so ruma's `make_replacement` can carry the new
/// content's mentions into `m.new_content` and only NEW ones to the top level.
pub(crate) fn mentions_from_ids(ids: Vec<String>) -> Mentions {
    // "@room" travels in the same list as user ids. It can never collide with
    // a user (a Matrix id needs a domain), and it keeps one FFI signature for
    // "who does this message mention".
    let mut room = false;
    let mut users: Vec<OwnedUserId> = Vec::new();
    for id in ids {
        if id == ROOM_MENTION_SENTINEL {
            room = true;
            continue;
        }
        if let Ok(user) = UserId::parse(&id) {
            users.push(user);
        }
    }
    let mut mentions = Mentions::with_user_ids(users);
    mentions.room = room;
    mentions
}

pub(crate) fn outgoing_content(
    body: &str,
    spec: &SendBodySpec,
    mention_user_ids: Vec<String>,
) -> RoomMessageEventContent {
    composed_content(body, spec).add_mentions(mentions_from_ids(mention_user_ids))
}

pub(crate) fn outgoing_content_without_relation(
    body: &str,
    spec: &SendBodySpec,
    mention_user_ids: Vec<String>,
) -> RoomMessageEventContentWithoutRelation {
    composed_content_without_relation(body, spec)
        .add_mentions(mentions_from_ids(mention_user_ids))
}

pub(crate) const ROOM_MENTION_SENTINEL: &str = "@room";

pub const PAGINATION_BATCH: u16 = 20;

pub(crate) static FILTER_OFFERED: AtomicU64 = AtomicU64::new(0);
pub(crate) static FILTER_DROP_SDK: AtomicU64 = AtomicU64::new(0);
pub(crate) static FILTER_DROP_RTC: AtomicU64 = AtomicU64::new(0);

/// The event filter every timeline uses: the SDK defaults, minus MatrixRTC
/// membership state. A call re-publishes one membership event per
/// participant per minute, so call rooms carry thousands; as rows they made
/// such rooms slow to open and scroll, and nothing on screen needs them (the
/// call UI reads membership from room state).
pub(crate) fn lightning_event_filter(
    event: &AnySyncTimelineEvent,
    rules: &RoomVersionRules,
) -> bool {
    FILTER_OFFERED.fetch_add(1, Ordering::Relaxed);
    if is_rtc_membership_event(event) {
        FILTER_DROP_RTC.fetch_add(1, Ordering::Relaxed);
        return false;
    }
    if !shown_by_filter(event, rules, SHOW_HIDDEN_EVENTS.load(Ordering::Relaxed)) {
        FILTER_DROP_SDK.fetch_add(1, Ordering::Relaxed);
        return false;
    }
    true
}

pub(crate) fn shown_by_lightning_filter(
    event: &AnySyncTimelineEvent,
    rules: &RoomVersionRules,
) -> bool {
    shown_by_filter(event, rules, SHOW_HIDDEN_EVENTS.load(Ordering::Relaxed))
}

/// "Show hidden events": read by every timeline built after it changes.
static SHOW_HIDDEN_EVENTS: AtomicBool = AtomicBool::new(false);

pub(crate) fn set_show_hidden_events(on: bool) {
    SHOW_HIDDEN_EVENTS.store(on, Ordering::Relaxed);
}

/// MatrixRTC membership stays out even with hidden events shown: a busy call
/// room carries thousands. Reactions, edits and redactions are folded into
/// their targets by the SDK whatever the filter says, so they never become rows.
pub(crate) fn shown_by_filter(
    event: &AnySyncTimelineEvent,
    rules: &RoomVersionRules,
    show_hidden: bool,
) -> bool {
    if is_rtc_membership_event(event) || is_poll_response_or_end(event) {
        return false;
    }
    if crate::stablepoll::is_threaded_start(event) {
        return false;
    }
    if let AnySyncTimelineEvent::MessageLike(message_like) = event {
        if message_like.event_type() == MessageLikeEventType::Reaction {
            return false;
        }
    }
    default_event_filter(event, rules)
        || is_visible_room_message(event)
        || crate::stablepoll::is_start(event)
        || (show_hidden && is_unredacted_message_like(event))
}

/// Encrypted announcements reach the filter still encrypted; the C++ model hides those.
fn is_ignored_call_announcement(event: &AnySyncTimelineEvent, own_user: &UserId) -> bool {
    let kind = match event {
        AnySyncTimelineEvent::MessageLike(msg) => msg.event_type().to_string(),
        AnySyncTimelineEvent::State(state) => state.event_type().to_string(),
    };
    matches!(
        kind.as_str(),
        "m.call" | "m.call.video" | "m.call.invite" | "m.rtc.notification"
            | "org.matrix.msc4075.rtc.notification"
    ) && crate::previewbackfill::is_ignored(own_user, event.sender())
}

pub(crate) fn lightning_timeline_builder(room: &matrix_sdk::Room) -> TimelineBuilder {
    let own_user_id = room.own_user_id().to_owned();
    TimelineBuilder::new(room).event_filter(move |event, rules| {
        !is_ignored_call_announcement(event, &own_user_id)
            && lightning_event_filter(event, rules)
    })
}

fn is_poll_response_or_end(event: &AnySyncTimelineEvent) -> bool {
    use matrix_sdk::ruma::events::AnySyncMessageLikeEvent;
    matches!(
        event,
        AnySyncTimelineEvent::MessageLike(
            AnySyncMessageLikeEvent::PollResponse(_)
                | AnySyncMessageLikeEvent::PollEnd(_)
                | AnySyncMessageLikeEvent::UnstablePollResponse(_)
                | AnySyncMessageLikeEvent::UnstablePollEnd(_)
        )
    )
}

fn is_unredacted_message_like(event: &AnySyncTimelineEvent) -> bool {
    matches!(event, AnySyncTimelineEvent::MessageLike(m) if m.original_content().is_some())
}

/// Every `m.room.message` that is not an edit, whatever its msgtype.
///
/// matrix-sdk-ui's default filter keeps a fixed list of msgtypes and drops
/// the rest without a trace (GitHub #30: a message Element showed was simply
/// absent here). That covered MSC4274 galleries (including Sable's unstable
/// `dm.filament.gallery`), which it keeps only with its own `unstable-msc4274`
/// feature, and every custom msgtype a bot, bridge or other client sends.
/// The spec says a client that does not know a msgtype must show its `body`,
/// which is what Element does and what `fill_message_content`'s fallback arm
/// renders. Admitted under the same rule the default filter applies to known
/// msgtypes: an `m.replace` is folded into its target, never a row.
fn is_visible_room_message(event: &AnySyncTimelineEvent) -> bool {
    use matrix_sdk::ruma::events::{
        room::message::Relation, AnySyncMessageLikeEvent, SyncMessageLikeEvent,
    };
    let AnySyncTimelineEvent::MessageLike(AnySyncMessageLikeEvent::RoomMessage(
        SyncMessageLikeEvent::Original(message),
    )) = event
    else {
        return false;
    };
    !matches!(message.content.relates_to, Some(Relation::Replacement(_)))
}

pub(crate) fn is_rtc_membership_event(event: &AnySyncTimelineEvent) -> bool {
    let AnySyncTimelineEvent::State(state) = event else {
        return false;
    };
    matches!(
        state.event_type().to_string().as_str(),
        "org.matrix.msc3401.call.member"
            | "org.matrix.msc4143.rtc.member"
            | "m.call.member"
            | "m.rtc.member"
    )
}

#[deprecated(note = "size against SHUTDOWN_WORST_CASE_MS in lib.rs instead")]
#[allow(dead_code)]
pub const SHUTDOWN_JOIN_TIMEOUT_SECS: u64 = 15;

pub(crate) fn parse_reply_target(id: &str) -> Result<Option<OwnedEventId>, String> {
    let id = id.trim();
    if id.is_empty() {
        return Ok(None);
    }
    EventId::parse(id)
        .map(Some)
        .map_err(|_| "Invalid reply target event id.".to_owned())
}

pub(crate) fn live_location_body(description: Option<&str>) -> &str {
    description.unwrap_or_default()
}

pub(crate) fn thread_receipt_type(privacy: i32) -> ReceiptType {
    match privacy {
        1 | 2 => ReceiptType::ReadPrivate,
        _ => ReceiptType::Read,
    }
}

pub(crate) fn caption_content(caption: &str) -> Option<TextMessageEventContent> {
    let caption = caption.trim();
    (!caption.is_empty()).then(|| TextMessageEventContent::plain(caption))
}

fn room_boundary_before(c: char) -> bool {
    !(c.is_alphanumeric()
        || matches!(c, '@' | '_' | '-' | '.' | '/'))
}

/// A word keeps "@room" inside it; '.' and ':' only do when a domain or port
/// follows, so "@room." ends the mention but "@room.example" does not.
fn room_boundary_after(body: &str, at: usize) -> bool {
    match body[at..].chars().next() {
        None => true,
        Some(c) if c.is_alphanumeric() || matches!(c, '_' | '-') => false,
        Some(c) if matches!(c, '.' | ':') => body[at + c.len_utf8()..]
            .chars()
            .next()
            .map_or(true, |next| !next.is_alphanumeric()),
        Some(_) => true,
    }
}

fn inside_markdown_code(body: &str, at: usize) -> bool {
    let line_start = body[..at].rfind('\n').map_or(0, |i| i + 1);
    let fences = body[..line_start]
        .lines()
        .filter(|line| line.trim_start().starts_with("```"))
        .count();
    if fences % 2 == 1 {
        return true;
    }
    let mut ticks = 0;
    let mut chars = body[line_start..at].chars();
    while let Some(c) = chars.next() {
        if c == '\\' {
            chars.next();
            continue;
        }
        if c == '`' {
            ticks += 1;
        }
    }
    ticks % 2 == 1
}

fn inside_markdown_link(body: &str, at: usize) -> bool {
    let positions: Vec<(usize, char)> = body.char_indices().collect();
    for (idx, (pos, c)) in positions.iter().enumerate() {
        if *c != '[' || (*pos > 0 && body[..*pos].ends_with('\\')) {
            continue;
        }
        let mut j = idx + 1;
        while j < positions.len() {
            match positions[j].1 {
                '\\' => j += 2,
                ']' => break,
                _ => j += 1,
            }
        }
        if j >= positions.len() {
            continue;
        }
        let close = positions[j].0;
        let open_paren = close + 1;
        if !body[open_paren..].starts_with('(') {
            continue;
        }
        if let Some(end) = body[open_paren + 1..].find(')') {
            let end = open_paren + 1 + end + 1;
            if at >= *pos && at < end {
                return true;
            }
        }
    }
    false
}

/// A standalone "@room" in a body, as the room's own push rules match it:
/// word boundaries on both sides, inside neither code nor a link.
pub(crate) fn typed_room_mention(body: &str) -> bool {
    const NEEDLE: &str = "@room";
    let mut from = 0;
    while let Some(rel) = body[from..].find(NEEDLE) {
        let at = from + rel;
        from = at + NEEDLE.len();
        if let Some(c) = body[..at].chars().next_back() {
            if !room_boundary_before(c) {
                continue;
            }
        }
        if !room_boundary_after(body, at + NEEDLE.len()) {
            continue;
        }
        if inside_markdown_code(body, at) || inside_markdown_link(body, at) {
            continue;
        }
        return true;
    }
    false
}

/// Captions carry their own mentions payload; the attachment paths have no
/// mention id list, so the room flag is derived from the caption text.
pub(crate) fn caption_mentions(
    caption: &str,
    room_mention_allowed: bool,
) -> Mentions {
    let mut mentions = Mentions::new();
    if room_mention_allowed && typed_room_mention(caption) {
        mentions.room = true;
    }
    mentions
}

pub(crate) fn attachment_config(
    info: Option<AttachmentInfo>,
    thumbnail: Option<Thumbnail>,
    caption: Option<String>,
    in_reply_to: Option<OwnedEventId>,
    mentions: Mentions,
) -> AttachmentConfig {
    AttachmentConfig {
        txn_id: None,
        info,
        thumbnail,
        caption: caption_content(caption.as_deref().unwrap_or("")),
        mentions: Some(mentions),
        in_reply_to,
        extra_content: None,
    }
}

/// Re-enable a room's send queue before handing it anything new.
///
/// matrix-sdk disables a room's queue after any send error, and the sync
/// recovery edges only fire when sync recovers, so a send-only failure
/// (429 or 5xx on /send, upload timeout) would leave the room wedged.
/// Composing a new message unwedges it.
///
/// Cheap: `RoomSendQueue::set_enabled` is an atomic store plus a notify
/// (unlike the client-wide `SendQueue::set_enabled`, which queries SQLite).
/// Safe: unrecoverable failures are persisted as wedged and skipped, so
/// nothing already rejected is resent. Not needed for redaction, since
/// Lightning uses `Room::redact`, which bypasses the queue.
fn unwedge_send_queue(timeline: &Timeline) {
    timeline.room().send_queue().set_enabled(true);
}

pub const SHUTDOWN_ABORTED_JOIN_MS: u64 = 250;

type EventQueue = Arc<Mutex<VecDeque<String>>>;

const ROOM_VIEW_LIFECYCLE_EVENTS: [&str; 3] =
    ["timeline_reset", "timeline_error", "timeline_closed"];
const THREAD_VIEW_LIFECYCLE_EVENTS: [&str; 3] =
    ["thread_reset", "thread_error", "thread_closed"];

fn discard_previous_view_events(events: &EventQueue, room: &str, root: Option<&str>) {
    let kinds = if root.is_some() {
        THREAD_VIEW_LIFECYCLE_EVENTS
    } else {
        ROOM_VIEW_LIFECYCLE_EVENTS
    };
    let tags = kinds.map(|kind| format!("\"type\":\"{kind}\""));
    if let Ok(mut queue) = events.lock() {
        queue.retain(|raw| {
            if !tags.iter().any(|tag| raw.contains(tag.as_str())) {
                return true;
            }
            let Ok(event) = serde_json::from_str::<serde_json::Value>(raw) else { return true };
            event["room_id"].as_str() != Some(room)
                || !event["type"].as_str().is_some_and(|kind| kinds.contains(&kind))
                || root.is_some_and(|root| event["thread_root_id"].as_str() != Some(root))
        });
    }
}

const SEND_STEP_TIMEOUT: std::time::Duration = std::time::Duration::from_secs(30);

async fn bounded<T>(step: impl std::future::Future<Output = T>) -> Option<T> {
    tokio::time::timeout(SEND_STEP_TIMEOUT, step).await.ok()
}

type SendJob = std::pin::Pin<Box<dyn std::future::Future<Output = ()> + Send>>;

struct SendLane {
    id: u64,
    jobs: VecDeque<SendJob>,
}

fn send_lane_key(room_id: &str, thread_root_id: &str) -> String {
    format!("{room_id}\u{1f}{thread_root_id}")
}

/// Media sources captured while serializing timeline items, for the media
/// bridge. `MediaSource::Encrypted` embeds content keys, so these stay in
/// this Rust-side map and never cross the FFI. Keyed by event id (or SDK
/// unique id for local echoes); lives as long as the room's timeline.
pub struct StoredMedia {
    pub source: MediaSource,
    pub thumbnail: Option<MediaSource>,
    pub filename: String,
    pub mimetype: Option<String>,
    pub declared_size: Option<u64>,
}

const REACTION_GUARD_TIMEOUT_SECS: u64 = 30;

const MEDIA_SOURCE_CAP: usize = 4096;

const EXPORT_MEDIA_CAP: usize = 50_000;

#[derive(Default)]
struct EncryptedRoomMedia {
    /// Media key -> room that supplied it, until that room's view is retired.
    pending: HashMap<String, String>,
    private: HashSet<String>,
    public: HashSet<String>,
    overflowed: bool,
    lost: bool,
}

pub(crate) enum MediaPrivacy {
    Private,
    Public,
    /// Remembered for this room but not retired yet; the caller checks it.
    UnknownRoom(String),
    /// No provenance, or provenance was evicted: treat as private.
    Unknown,
}

struct MediaRegistry {
    entries: HashMap<String, (StoredMedia, u64)>,
    order: VecDeque<(u64, String)>,
    clock: u64,
    cap: usize,
}

impl MediaRegistry {
    fn with_cap(cap: usize) -> Self {
        Self {
            entries: HashMap::new(),
            order: VecDeque::new(),
            clock: 0,
            cap: cap.max(1),
        }
    }

    fn stamp(&mut self, key: &str) -> u64 {
        if self.order.len() >= self.cap.saturating_mul(4) {
            let mut live: Vec<(u64, String)> =
                self.entries.iter().map(|(k, (_, t))| (*t, k.clone())).collect();
            live.sort_unstable();
            self.order = live.into();
        }
        self.clock += 1;
        self.order.push_back((self.clock, key.to_owned()));
        self.clock
    }

    fn insert(&mut self, key: String, media: StoredMedia) {
        let stamp = self.stamp(&key);
        self.entries.insert(key, (media, stamp));
        while self.entries.len() > self.cap {
            let Some((stamp, key)) = self.order.pop_front() else { break };
            if self.entries.get(&key).map(|(_, t)| *t) == Some(stamp) {
                self.entries.remove(&key);
            }
        }
    }

    fn get(&mut self, key: &str) -> Option<&StoredMedia> {
        if !self.entries.contains_key(key) {
            return None;
        }
        let stamp = self.stamp(key);
        let entry = self.entries.get_mut(key)?;
        entry.1 = stamp;
        Some(&entry.0)
    }

    #[cfg(test)]
    fn contains(&self, key: &str) -> bool {
        self.entries.contains_key(key)
    }

    #[cfg(test)]
    fn len(&self) -> usize {
        self.entries.len()
    }

    fn clear(&mut self) {
        self.entries.clear();
        self.order.clear();
    }
}

struct ActiveTimeline {
    /// Thread roots whose hidden-reply answer must be re-read because a shown
    /// reply just reached an open thread panel.
    hidden_reply_refresh: Vec<String>,
    hidden_reply_notify: Arc<tokio::sync::Notify>,
    room_id: String,
    room_gen: u64,
    timeline: Option<Arc<Timeline>>,
    task: Option<tokio::task::JoinHandle<()>>,
    pagination_busy: Arc<AtomicBool>,
    reached_start: Arc<AtomicBool>,
}

struct ActiveThread {
    room_id: String,
    root_event_id: String,
    thread_gen: u64,
    timeline: Option<Arc<Timeline>>,
    task: Option<tokio::task::JoinHandle<()>>,
    pagination_busy: Arc<AtomicBool>,
    reached_start: Arc<AtomicBool>,
    clear_epoch: Arc<AtomicU64>,
}

struct ActiveContext {
    room_id: String,
    event_id: String,
    context_gen: u64,
    timeline: Option<Arc<Timeline>>,
    task: Option<tokio::task::JoinHandle<()>>,
    back_busy: Arc<AtomicBool>,
    fwd_busy: Arc<AtomicBool>,
    reached_start: Arc<AtomicBool>,
    reached_end: Arc<AtomicBool>,
}

const CONTEXT_EVENTS: u16 = 20;
const CONTEXT_PAGE: u16 = 20;
const MAX_ROOM_VIEWS: usize = 4;
const MAX_THREAD_VIEWS: usize = 4;

struct ActiveThreadList {
    room_id: String,
    list_gen: u64,
    service: Option<Arc<ThreadListService>>,
    tally: Arc<Mutex<ThreadTally>>,
    task: Option<tokio::task::JoinHandle<()>>,
    pagination_busy: Arc<AtomicBool>,
}

struct ThreadTallyEntry {
    base: u32,
    since_ms: u64,
    counted: HashSet<OwnedEventId>,
    latest: Option<ThreadListItemEvent>,
}

/// The SDK's thread list adds one reply and replaces the latest event for
/// every thread event the room cache emits, including paginated history and
/// re-emitted events. This keeps the server's count and adds only new replies.
// shortcut: "new" is judged against the local clock, so a reply inside the
// client/server clock skew is missed; upgrade if the SDK exposes the diff origin.
#[derive(Default)]
struct ThreadTally {
    threads: HashMap<OwnedEventId, ThreadTallyEntry>,
    /// The SDK's list builds each root from its original content and never
    /// applies an `m.replace`, bundled or live; this is the latest valid edit.
    root_edits: HashMap<OwnedEventId, RootEdit>,
    /// Roots whose edits were looked up, kept to validate live edits.
    roots: HashMap<OwnedEventId, RootRecord>,
    /// Threads started while the list is open: the SDK only updates listed ones.
    fresh: Vec<(ThreadListItem, HashSet<OwnedEventId>)>,
    /// Fresh roots that could not be read, retried only after a backoff.
    failed_roots: HashMap<OwnedEventId, std::time::Instant>,
}

struct RootRecord {
    raw: matrix_sdk::ruma::serde::Raw<AnySyncTimelineEvent>,
    encryption: Option<Arc<matrix_sdk::deserialized_responses::EncryptionInfo>>,
    redacted: bool,
}

struct RootEdit {
    ts: u64,
    edit_id: OwnedEventId,
    content: TimelineItemContent,
}

impl ThreadTally {
    fn observe(&mut self, item: &ThreadListItem, now_ms: u64) {
        let entry = self
            .threads
            .entry(item.root_event.event_id.clone())
            .or_insert_with(|| ThreadTallyEntry {
                base: item.num_replies,
                since_ms: now_ms,
                counted: HashSet::new(),
                latest: None,
            });
        let Some(latest) = &item.latest_event else { return };
        if u64::from(latest.timestamp.get()) >= entry.since_ms {
            entry.counted.insert(latest.event_id.clone());
        }
        if entry.latest.as_ref().map_or(true, |known| latest.timestamp >= known.timestamp) {
            entry.latest = Some(latest.clone());
        }
    }

    fn edit_root(&mut self, root: &EventId, edit: RootEdit) -> bool {
        if self.roots.get(root).is_some_and(|record| record.redacted)
            || self
                .root_edits
                .get(root)
                .is_some_and(|known| (known.ts, &known.edit_id) > (edit.ts, &edit.edit_id))
        {
            return false;
        }
        self.root_edits.insert(root.to_owned(), edit);
        true
    }

    fn root_media_spoiler(&self, root: &EventId) -> bool {
        self.roots.get(root).is_some_and(|record| {
            let json = record.raw.deserialize_as::<serde_json::Value>().ok();
            crate::spoiler::event_spoiler(json.as_ref(), None).is_some()
        })
    }

    fn corrected(&self, item: &ThreadListItem) -> ThreadListItem {
        let mut out = item.clone();
        let root = &item.root_event.event_id;
        let redacted = item.root_event.content.as_ref().is_some_and(|content| {
            content.as_msglike().is_some_and(|m| matches!(m.kind, MsgLikeKind::Redacted))
        }) || self.roots.get(root).is_some_and(|record| record.redacted);
        if redacted {
            out.root_event.content = Some(TimelineItemContent::MsgLike(
                matrix_sdk_ui::timeline::MsgLikeContent::redacted(),
            ));
        } else if let Some(edit) = self.root_edits.get(root) {
            out.root_event.content = Some(edit.content.clone());
        }
        if let Some(entry) = self.threads.get(&item.root_event.event_id) {
            let extra = u32::try_from(entry.counted.len()).unwrap_or(u32::MAX);
            out.num_replies = entry.base.saturating_add(extra);
            out.latest_event = entry.latest.clone();
        }
        out
    }
}

fn thread_list_now_ms() -> u64 {
    std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|elapsed| elapsed.as_millis() as u64)
        .unwrap_or(0)
}

pub(crate) struct StartCheckClaim<'a> {
    registry: &'a TimelineRegistry,
    room_id: &'a str,
    lifecycle: u64,
}

impl StartCheckClaim<'_> {
    pub(crate) fn take(&self) -> bool {
        self.registry.claim_start_check(self.room_id, self.lifecycle)
    }

    pub(crate) fn release(&self) {
        self.registry.release_start_check(self.room_id, self.lifecycle);
    }
}

pub struct TimelineRegistry {
    events: EventQueue,
    views: Mutex<HashMap<String, ActiveTimeline>>,
    /// The view the user last opened or focused; only it may fetch backup keys
    /// immediately after an account-wide recovery reset.
    focused: Mutex<Option<String>>,
    thread_views: Mutex<HashMap<(String, String), ActiveThread>>,
    active_thread_list: Mutex<Option<ActiveThreadList>>,
    active_context: Mutex<Option<ActiveContext>>,
    context_gen: AtomicU64,
    thread_list_gen: AtomicU64,
    thread_gen: AtomicU64,
    room_gen: AtomicU64,
    lifecycle_gen: AtomicU64,
    lifecycle_commit: Mutex<()>,
    media_sources: Mutex<MediaRegistry>,
    encrypted_room_media: Mutex<EncryptedRoomMedia>,
    export_media: Mutex<HashMap<String, (StoredMedia, bool)>>,
    reaction_inflight: Mutex<std::collections::HashSet<String>>,
    send_lanes: Mutex<HashMap<String, SendLane>>,
    attachment_reads: AttachmentReads,
    send_lane_seq: AtomicU64,
    backup_download_attempts: Mutex<BackupAttemptBook>,
    start_checks: Mutex<std::collections::HashSet<(u64, String)>>,
    /// Per open room: the `origin_server_ts` of the newest event our own
    /// UNTHREADED read receipt (public or private) points at. By spec such a
    /// receipt covers every thread too, so a thread whose latest reply is no
    /// newer reads as read (finding 134). `None` inside: no such receipt, or its
    /// event is not in the local cache — then only threaded receipts count
    /// (conservative, §8). Never a MAIN-thread receipt: that one covers the main
    /// timeline only. Identifiers and a timestamp only.
    unthreaded_read_cover: Mutex<HashMap<String, Option<u64>>>,
    /// Our own thread read receipts keyed by room and thread root: the receipt
    /// target event IDs, public and private. Rebuilt from the state store and
    /// cleared with the timeline lifecycle; never persisted here.
    thread_read_targets: Mutex<HashMap<(String, String), Vec<String>>>,
    thread_auto_subscriptions: Mutex<Vec<tokio::task::AbortHandle>>,
    threads_in_live: AtomicBool,
    unthreaded_receipts: AtomicBool,
    stable_poll_tallies: Mutex<HashMap<String, crate::stablepoll::Tally>>,
    poll_reconcile_gen: Mutex<Option<u64>>,
    call_media_capable: Mutex<Arc<AtomicBool>>,
    call_subscriptions: Mutex<Option<Arc<Mutex<SubscriptionSet>>>>,
    call_room_list: Mutex<Option<Arc<Mutex<Option<Arc<RoomListService>>>>>>,
    call_send_lock: Mutex<Arc<tokio::sync::Mutex<()>>>,
    background_profile: AtomicBool,
}

#[derive(Clone, Copy)]
pub(crate) struct BackupAttempt {
    tries: u32,
    attempts: u32,
    last: std::time::Instant,
}

struct BackupAttemptBook {
    epoch: u64,
    marks: HashMap<String, BackupAttempt>,
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub(crate) enum BackupOutcome {
    Definitive,
    NoDecryptionKey,
    PermanentRefusal,
    Inconclusive,
}

fn backup_attempt_allowed(tries: u32, attempts: u32, since_last: std::time::Duration) -> bool {
    attempts < MAX_BACKUP_ATTEMPTS
        && since_last >= backup_attempt_backoff(tries.saturating_sub(1))
}

const MAX_BACKUP_ATTEMPTS: u32 = 8;

/// Marks a key never to be tried again this lifecycle. Distinct from
/// `MAX_BACKUP_ATTEMPTS` so raising the cap cannot un-park refused keys.
/// `clear_backup_attempt` still frees these.
const BACKUP_ATTEMPTS_STOPPED: u32 = u32::MAX;

fn backup_attempt_backoff(attempts_already_made: u32) -> std::time::Duration {
    let secs = 30u64.saturating_mul(1u64 << attempts_already_made.min(6));
    std::time::Duration::from_secs(secs.min(32 * 60))
}

impl TimelineRegistry {
    pub fn new(events: EventQueue) -> Self {
        Self {
            events,
            views: Mutex::new(HashMap::new()),
            focused: Mutex::new(None),
            thread_views: Mutex::new(HashMap::new()),
            active_thread_list: Mutex::new(None),
            active_context: Mutex::new(None),
            context_gen: AtomicU64::new(0),
            thread_list_gen: AtomicU64::new(0),
            thread_gen: AtomicU64::new(0),
            room_gen: AtomicU64::new(0),
            lifecycle_gen: AtomicU64::new(1),
            lifecycle_commit: Mutex::new(()),
            media_sources: Mutex::new(MediaRegistry::with_cap(MEDIA_SOURCE_CAP)),
            encrypted_room_media: Mutex::new(EncryptedRoomMedia::default()),
            export_media: Mutex::new(HashMap::new()),
            reaction_inflight: Mutex::new(std::collections::HashSet::new()),
            send_lanes: Mutex::new(HashMap::new()),
            attachment_reads: AttachmentReads::default(),
            send_lane_seq: AtomicU64::new(0),
            backup_download_attempts: Mutex::new(BackupAttemptBook {
                epoch: 0,
                marks: HashMap::new(),
            }),
            start_checks: Mutex::new(std::collections::HashSet::new()),
            unthreaded_read_cover: Mutex::new(HashMap::new()),
            thread_read_targets: Mutex::new(HashMap::new()),
            thread_auto_subscriptions: Mutex::new(Vec::new()),
            threads_in_live: AtomicBool::new(false),
            unthreaded_receipts: AtomicBool::new(false),
            stable_poll_tallies: Mutex::new(HashMap::new()),
            poll_reconcile_gen: Mutex::new(None),
            call_media_capable: Mutex::new(Arc::new(AtomicBool::new(false))),
            call_subscriptions: Mutex::new(None),
            call_room_list: Mutex::new(None),
            call_send_lock: Mutex::new(Arc::new(tokio::sync::Mutex::new(()))),
            background_profile: AtomicBool::new(false),
        }
    }

    pub(crate) fn set_call_media_capable(&self, capable: Arc<AtomicBool>) {
        if let Ok(mut slot) = self.call_media_capable.lock() {
            *slot = capable;
        }
    }

    fn call_media_capable(&self) -> Arc<AtomicBool> {
        self.call_media_capable
            .lock()
            .map(|slot| Arc::clone(&*slot))
            .unwrap_or_else(|_| Arc::new(AtomicBool::new(false)))
    }

    pub(crate) fn set_call_room_subscription(
        &self,
        subscriptions: Arc<Mutex<SubscriptionSet>>,
        room_list: Arc<Mutex<Option<Arc<RoomListService>>>>,
    ) {
        if let Ok(mut slot) = self.call_subscriptions.lock() {
            *slot = Some(subscriptions);
        }
        if let Ok(mut slot) = self.call_room_list.lock() {
            *slot = Some(room_list);
        }
    }

    pub(crate) fn set_call_send_lock(&self, lock: Arc<tokio::sync::Mutex<()>>) {
        if let Ok(mut slot) = self.call_send_lock.lock() {
            *slot = lock;
        }
    }

    pub(crate) fn call_send_lock(&self) -> Arc<tokio::sync::Mutex<()>> {
        self.call_send_lock
            .lock()
            .map(|slot| Arc::clone(&*slot))
            .unwrap_or_else(|_| Arc::new(tokio::sync::Mutex::new(())))
    }

    pub(crate) fn set_background_profile(&self, background: bool) {
        self.background_profile.store(background, Ordering::Relaxed);
    }

    fn rescue_late_call_room(&self, room_id: &RoomId) {
        let subscriptions = self.call_subscriptions.lock().ok()
            .and_then(|slot| slot.clone());
        let room_list = self.call_room_list.lock().ok()
            .and_then(|slot| slot.clone());
        let (Some(subscriptions), Some(room_list)) = (subscriptions, room_list)
        else {
            return;
        };
        let send_lock = self.call_send_lock();
        let room_id = room_id.to_owned();
        tokio::spawn(async move {
            crate::calls::subscribe_call_room_forced(
                &subscriptions,
                &room_list,
                &room_id,
                &send_lock,
            )
            .await;
        });
    }

    fn request_hidden_reply_refresh(&self, room_id: &str, root: &str) {
        if let Ok(mut views) = self.views.lock() {
            if let Some(view) = views.get_mut(room_id) {
                if !view.hidden_reply_refresh.iter().any(|id| id == root) {
                    view.hidden_reply_refresh.push(root.to_owned());
                }
                view.hidden_reply_notify.notify_one();
            }
        }
    }

    fn take_hidden_reply_refresh(&self, room_id: &str, room_gen: u64) -> Vec<String> {
        self.views.lock().ok()
            .and_then(|mut views| {
                let view = views.get_mut(room_id)?;
                (view.room_gen == room_gen).then(|| std::mem::take(&mut view.hidden_reply_refresh))
            })
            .unwrap_or_default()
    }

    pub fn set_threads_in_live(&self, on: bool) {
        self.threads_in_live.store(on, Ordering::SeqCst);
    }

    pub fn set_unthreaded_receipts(&self, on: bool) {
        self.unthreaded_receipts.store(on, Ordering::SeqCst);
    }

    pub fn unthreaded_receipts(&self) -> bool {
        self.unthreaded_receipts.load(Ordering::SeqCst)
    }

    fn live_focus(&self) -> TimelineFocus {
        TimelineFocus::Live {
            hide_threaded_events: !self.threads_in_live.load(Ordering::SeqCst),
        }
    }

    fn unthreaded_read_cover_ms(&self, room_id: &str) -> Option<u64> {
        let guard = self.unthreaded_read_cover.lock().ok()?;
        guard.get(room_id).copied().flatten()
    }

    fn set_unthreaded_read_cover(&self, room_id: &str, cover: Option<u64>) -> Option<u64> {
        let Ok(mut guard) = self.unthreaded_read_cover.lock() else { return None };
        guard.insert(room_id.to_owned(), cover).flatten()
    }

    /// Writes the cover only while this exact view still exists, so a slow
    /// receipt read cannot land on a reopened view.
    fn set_unthreaded_read_cover_current(
        &self,
        room_id: &str,
        room_gen: u64,
        lifecycle: u64,
        cover: Option<u64>,
    ) -> Option<Option<u64>> {
        if !self.lifecycle_current(lifecycle) {
            return None;
        }
        let Ok(views) = self.views.lock() else { return None };
        if !views
            .get(room_id)
            .is_some_and(|view| view.room_gen == room_gen)
        {
            return None;
        }
        let Ok(mut covers) = self.unthreaded_read_cover.lock() else { return None };
        Some(covers.insert(room_id.to_owned(), cover).flatten())
    }

    pub(crate) fn backup_epoch(&self) -> u64 {
        self.backup_download_attempts
            .lock()
            .map(|book| book.epoch)
            .unwrap_or(0)
    }

    #[cfg(test)]
    pub(crate) fn backup_attempt_recorded(&self, key: &str) -> bool {
        self.backup_download_attempts
            .lock()
            .map(|book| book.marks.contains_key(key))
            .unwrap_or(false)
    }

    fn thread_read_covers(&self, room_id: &str, root: &str, event_id: &str) -> bool {
        let Ok(guard) = self.thread_read_targets.lock() else { return false };
        guard
            .get(&(room_id.to_owned(), root.to_owned()))
            .is_some_and(|targets| targets.iter().any(|id| id == event_id))
    }

    fn set_thread_read_targets(&self, room_id: &str, root: &str, targets: Vec<String>) -> bool {
        let Ok(mut guard) = self.thread_read_targets.lock() else { return false };
        let key = (room_id.to_owned(), root.to_owned());
        if guard.get(&key) == Some(&targets) {
            return false;
        }
        guard.insert(key, targets);
        true
    }

    fn clear_thread_read_targets(&self) {
        if let Ok(mut guard) = self.thread_read_targets.lock() {
            guard.clear();
        }
    }

    fn mark_backup_attempt(&self, key: &str) -> bool {
        let epoch = self.backup_epoch();
        self.mark_backup_attempt_in(epoch, key, std::time::Instant::now())
    }

    fn mark_backup_attempt_at(&self, key: &str, now: std::time::Instant) -> bool {
        let epoch = self.backup_epoch();
        self.mark_backup_attempt_in(epoch, key, now)
    }

    pub(crate) fn mark_backup_attempt_in(
        &self,
        epoch: u64,
        key: &str,
        now: std::time::Instant,
    ) -> bool {
        let Ok(mut book) = self.backup_download_attempts.lock() else {
            return false;
        };
        if book.epoch != epoch {
            return false;
        }
        match book.marks.get_mut(key) {
            None => {
                book.marks.insert(
                    key.to_owned(),
                    BackupAttempt { tries: 1, attempts: 0, last: now },
                );
                true
            }
            Some(record) => {
                if !backup_attempt_allowed(
                    record.tries,
                    record.attempts,
                    now.saturating_duration_since(record.last),
                ) {
                    return false;
                }
                record.tries = record.tries.saturating_add(1);
                record.last = now;
                true
            }
        }
    }

    fn record_backup_outcome(&self, key: &str, outcome: BackupOutcome) {
        let epoch = self.backup_epoch();
        self.record_backup_outcome_in(epoch, key, outcome);
    }

    pub(crate) fn record_backup_outcome_in(
        &self,
        epoch: u64,
        key: &str,
        outcome: BackupOutcome,
    ) {
        let spend = match outcome {
            BackupOutcome::Definitive => 1,
            BackupOutcome::PermanentRefusal => BACKUP_ATTEMPTS_STOPPED,
            BackupOutcome::Inconclusive | BackupOutcome::NoDecryptionKey => {
                return
            }
        };
        if let Ok(mut book) = self.backup_download_attempts.lock() {
            if book.epoch != epoch {
                return;
            }
            if let Some(record) = book.marks.get_mut(key) {
                record.attempts = if spend == BACKUP_ATTEMPTS_STOPPED {
                    BACKUP_ATTEMPTS_STOPPED
                } else {
                    record.attempts.saturating_add(spend)
                };
            }
        }
    }

    pub fn clear_backup_attempt(&self, room_id: &str) {
        let epoch = self.backup_epoch();
        self.clear_backup_attempt_in(epoch, room_id);
    }

    pub(crate) fn clear_backup_attempt_in(&self, epoch: u64, room_id: &str) {
        if let Ok(mut book) = self.backup_download_attempts.lock() {
            if book.epoch != epoch {
                return;
            }
            let prefix = format!("{room_id}\u{1f}");
            book.marks
                .retain(|key, _| key != room_id && !key.starts_with(&prefix));
        }
    }

    /// A usable backup makes every exhausted room worth one retry; bumping the
    /// epoch under the same lock stops passes already in flight from writing
    /// their old outcome back into the cleared book.
    pub(crate) fn reset_backup_attempts(&self) {
        if let Ok(mut book) = self.backup_download_attempts.lock() {
            book.epoch = book.epoch.wrapping_add(1);
            book.marks.clear();
        }
    }

    /// The most recently opened room view, oldest generation last.
    pub fn active_room_id(&self) -> Option<String> {
        self.open_room_ids().into_iter().next()
    }

    /// Room ids of every open view, most recently opened first.
    pub(crate) fn open_room_ids(&self) -> Vec<String> {
        let Ok(guard) = self.views.lock() else { return Vec::new() };
        let mut views: Vec<&ActiveTimeline> = guard.values().collect();
        views.sort_by_key(|view| std::cmp::Reverse(view.room_gen));
        views.into_iter().map(|view| view.room_id.clone()).collect()
    }

    #[cfg(test)]
    pub(crate) fn set_active_room_for_test(&self, room_id: &str) {
        self.reserve_room_view(room_id).unwrap();
        *self.focused.lock().unwrap() = Some(room_id.to_owned());
    }

    #[cfg(test)]
    pub(crate) fn set_active_thread_for_test(&self, room_id: &str, root_event_id: &str) {
        self.reserve_thread_view(room_id, root_event_id).unwrap();
    }

    #[cfg(test)]
    pub(crate) fn poison_views_for_test(self: &Arc<Self>) {
        let registry = Arc::clone(self);
        let _ = std::thread::spawn(move || {
            let _guard = registry.views.lock().unwrap();
            panic!("poison views lock");
        })
        .join();
    }

    #[cfg(test)]
    pub(crate) fn set_active_timeline_for_test(&self, room_id: &str, timeline: Arc<Timeline>) {
        self.set_active_room_for_test(room_id);
        if let Some(view) = self.views.lock().unwrap().get_mut(room_id) {
            view.timeline = Some(timeline);
        }
    }

    fn view_generation(&self, room_id: &str) -> Option<u64> {
        self.views.lock().ok()?.get(room_id).map(|view| view.room_gen)
    }

    /// The view allowed a backup pass after the account-wide epoch reset.
    pub(crate) fn focused_view(&self) -> Option<(String, u64)> {
        let focused = self.focused.lock().ok()?.clone()?;
        let room_gen = self.view_generation(&focused)?;
        Some((focused, room_gen))
    }

    /// Focuses an open view and admits one bounded whole-room backup pass for
    /// it, so a room that waited out the recovery reset retries on focus.
    pub(crate) fn focus_room_view(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        client: Client,
        room_id: &str,
    ) -> bool {
        let Some(room_gen) = self.view_generation(room_id) else {
            return false;
        };
        if let Ok(mut guard) = self.focused.lock() {
            *guard = Some(room_id.to_owned());
        }
        let registry = Arc::clone(self);
        let room_id = room_id.to_owned();
        runtime.spawn(async move {
            registry
                .download_backup_keys_for_view(&client, &room_id, room_gen)
                .await;
        });
        true
    }

    fn refocus_after_close(&self, closed_room: &str) {
        let Ok(mut focused) = self.focused.lock() else { return };
        if focused.as_deref() != Some(closed_room) {
            return;
        }
        *focused = self
            .views
            .lock()
            .ok()
            .and_then(|guard| {
                guard
                    .values()
                    .max_by_key(|view| view.room_gen)
                    .map(|view| view.room_id.clone())
            });
    }

    /// Rooms whose event cache a retention sweep must not clear: every open
    /// room view, thread view, thread list and context target. `None` when a
    /// lock cannot be read: the sweep must fail closed rather than guess.
    pub(crate) fn protected_event_cache_room_ids(
        &self,
    ) -> Option<std::collections::HashSet<String>> {
        let mut ids = std::collections::HashSet::new();
        ids.extend(self.views.lock().ok()?.keys().cloned());
        ids.extend(
            self.thread_views
                .lock()
                .ok()?
                .keys()
                .map(|(room, _)| room.clone()),
        );
        if let Some(list) = self.active_thread_list.lock().ok()?.as_ref() {
            ids.insert(list.room_id.clone());
        }
        if let Some(ctx) = self.active_context.lock().ok()?.as_ref() {
            ids.insert(ctx.room_id.clone());
        }
        Some(ids)
    }

    pub(crate) fn any_view_open(&self) -> bool {
        fn held<T>(slot: &Mutex<Option<T>>) -> bool {
            slot.lock().map_or(true, |guard| guard.is_some())
        }
        self.views.lock().map_or(true, |guard| !guard.is_empty())
            || self.thread_views.lock().map_or(true, |guard| !guard.is_empty())
            || held(&self.active_thread_list)
            || held(&self.active_context)
    }

    fn view_current(&self, room_id: &str, room_gen: u64, lifecycle: u64) -> bool {
        if self.lifecycle_gen.load(Ordering::SeqCst) != lifecycle {
            return false;
        }
        let Ok(guard) = self.views.lock() else { return false };
        guard
            .get(room_id)
            .is_some_and(|view| view.room_gen == room_gen)
    }

    fn thread_view_current(
        &self,
        room_id: &str,
        root_event_id: &str,
        thread_gen: u64,
        lifecycle: u64,
    ) -> bool {
        if self.lifecycle_gen.load(Ordering::SeqCst) != lifecycle {
            return false;
        }
        let Ok(guard) = self.thread_views.lock() else { return false };
        guard
            .get(&(room_id.to_owned(), root_event_id.to_owned()))
            .is_some_and(|view| view.thread_gen == thread_gen)
    }

    fn enqueue_room_view_event(
        &self, room: &str, generation: u64, lifecycle: u64, event: serde_json::Value,
    ) {
        if let Ok(views) = self.views.lock() {
            if self.lifecycle_current(lifecycle)
                && views.get(room).is_some_and(|view| view.room_gen == generation)
            {
                enqueue(&self.events, event);
            }
        }
    }

    fn enqueue_thread_view_event(
        &self, room: &str, root: &str, generation: u64, lifecycle: u64, event: serde_json::Value,
    ) {
        if let Ok(views) = self.thread_views.lock() {
            let key = (room.to_owned(), root.to_owned());
            if self.lifecycle_current(lifecycle)
                && views.get(&key).is_some_and(|view| view.thread_gen == generation)
            {
                enqueue(&self.events, event);
            }
        }
    }

    /// Once per room per lifecycle: a start the server confirms again is believed.
    fn claim_start_check(&self, room_id: &str, lifecycle: u64) -> bool {
        let mut claimed = self
            .start_checks
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner());
        claimed.retain(|(claimed_in, _)| *claimed_in == lifecycle);
        claimed.insert((lifecycle, room_id.to_owned()))
    }

    fn release_start_check(&self, room_id: &str, lifecycle: u64) {
        self.start_checks
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner())
            .remove(&(lifecycle, room_id.to_owned()));
    }

    pub(crate) fn start_check_claim<'a>(
        &'a self,
        room_id: &'a str,
        lifecycle: u64,
    ) -> StartCheckClaim<'a> {
        StartCheckClaim { registry: self, room_id, lifecycle }
    }

    pub fn lifecycle(&self) -> u64 {
        self.lifecycle_gen.load(Ordering::SeqCst)
    }

    pub fn lifecycle_current(&self, lifecycle: u64) -> bool {
        self.lifecycle_gen.load(Ordering::SeqCst) == lifecycle
    }

    pub(crate) fn remember_media(
        &self,
        room_id: &str,
        key: String,
        media: StoredMedia,
    ) {
        if key.is_empty() {
            return;
        }
        if let Ok(mut guard) = self.media_sources.lock() {
            guard.insert(key.clone(), media);
        }
        if let Ok(mut marks) = self.encrypted_room_media.lock() {
            if marks.overflowed {
                return;
            }
            if marks.pending.len() >= MEDIA_SOURCE_CAP
                && !marks.pending.contains_key(&key)
            {
                marks.lost = true;
                return;
            }
            marks.pending.insert(key, room_id.to_owned());
        }
    }

    pub(crate) fn release_event_media(&self, event_id: &str) -> Result<usize, String> {
        if event_id.is_empty() {
            return Ok(0);
        }
        let edit_suffix = format!("#edit:{event_id}");
        let owned = |key: &str| {
            key == event_id
                || key.strip_prefix(event_id).is_some_and(|rest| rest.starts_with('#'))
                || key.ends_with(&edit_suffix)
        };
        let mut sources = self.media_sources.lock()
            .map_err(|_| "media registry unavailable".to_owned())?;
        let mut marks = self.encrypted_room_media.lock()
            .map_err(|_| "media registry unavailable".to_owned())?;
        let before = sources.entries.len();
        sources.entries.retain(|key, _| !owned(key));
        sources.order.retain(|(_, key)| !owned(key));
        marks.pending.retain(|key, _| !owned(key));
        marks.private.retain(|key| !owned(key));
        marks.public.retain(|key| !owned(key));
        Ok(before - sources.entries.len())
    }

    pub fn media_source(
        &self,
        key: &str,
        thumbnail: bool,
    ) -> Option<(MediaSource, String, Option<String>, Option<u64>, bool)> {
        if key.starts_with(crate::roomexport::EXPORT_KEY_PREFIX) {
            let guard = self.export_media.lock().ok()?;
            let (media, _) = guard.get(key)?;
            return Some(Self::source_tuple(media, thumbnail));
        }
        let mut guard = self.media_sources.lock().ok()?;
        let media = guard.get(key)?;
        Some(Self::source_tuple(media, thumbnail))
    }

    fn source_tuple(
        media: &StoredMedia,
        thumbnail: bool,
    ) -> (MediaSource, String, Option<String>, Option<u64>, bool) {
        let has_embedded_thumbnail = thumbnail && media.thumbnail.is_some();
        let source = if thumbnail {
            media.thumbnail.clone().unwrap_or_else(|| media.source.clone())
        } else {
            media.source.clone()
        };
        (
            source,
            media.filename.clone(),
            media.mimetype.clone(),
            media.declared_size,
            has_embedded_thumbnail,
        )
    }

    pub(crate) fn remember_export_media(
        &self,
        key: String,
        media: StoredMedia,
        private_room: bool,
    ) -> bool {
        let Ok(mut guard) = self.export_media.lock() else {
            return false;
        };
        if guard.len() >= EXPORT_MEDIA_CAP && !guard.contains_key(&key) {
            return false;
        }
        guard.insert(key, (media, private_room));
        true
    }

    pub(crate) fn release_export_media(&self, prefix: &str) {
        if prefix.is_empty() {
            return;
        }
        if let Ok(mut guard) = self.export_media.lock() {
            guard.retain(|key, _| !key.starts_with(prefix));
        }
    }

    fn clear_media(&self) {
        if let Ok(mut guard) = self.media_sources.lock() {
            guard.clear();
        }
        if let Ok(mut guard) = self.encrypted_room_media.lock() {
            *guard = EncryptedRoomMedia::default();
        }
    }

    // The view keeps rows of an earlier visit and asks for their media before
    // the reopened timeline has listed them, so keys outlive a room switch.
    // An unmarked key is judged by the room being closed: pin that answer
    // before its view goes away.
    fn retire_media_for(&self, client: &Client, room_id: &str) {
        let private = RoomId::parse(room_id)
            .ok()
            .and_then(|id| client.get_room(&id))
            .map_or(true, |room| {
                let state = room.encryption_state();
                state.is_encrypted() || state.is_unknown()
            });
        let (Ok(mut sources), Ok(mut marks)) =
            (self.media_sources.lock(), self.encrypted_room_media.lock())
        else {
            return;
        };
        if marks.overflowed || marks.lost {
            sources.clear();
            *marks = EncryptedRoomMedia::default();
            return;
        }
        let keys: Vec<String> = marks
            .pending
            .iter()
            .filter(|(_, pending_room)| pending_room.as_str() == room_id)
            .map(|(key, _)| key.clone())
            .collect();
        for key in keys {
            marks.pending.remove(&key);
            if private {
                if marks.private.len() >= MEDIA_SOURCE_CAP
                    && !marks.private.contains(&key)
                {
                    marks.overflowed = true;
                    break;
                }
                marks.public.remove(&key);
                marks.private.insert(key);
            } else if !marks.private.contains(&key) {
                if marks.public.len() >= MEDIA_SOURCE_CAP
                    && !marks.public.contains(&key)
                {
                    marks.overflowed = true;
                    break;
                }
                marks.public.insert(key);
            }
        }
        marks.private.retain(|key| sources.entries.contains_key(key));
        marks.public.retain(|key| sources.entries.contains_key(key));
        if marks.overflowed {
            sources.clear();
            *marks = EncryptedRoomMedia::default();
        }
    }

    pub(crate) fn mark_media_from_encrypted_room(&self, key: &str) {
        if let Ok(mut guard) = self.encrypted_room_media.lock() {
            if guard.overflowed {
                return;
            }
            if guard.private.len() >= MEDIA_SOURCE_CAP
                && !guard.private.contains(key)
            {
                guard.overflowed = true;
                return;
            }
            guard.pending.remove(key);
            guard.public.remove(key);
            guard.private.insert(key.to_owned());
        }
    }

    pub(crate) fn media_privacy(&self, key: &str) -> MediaPrivacy {
        if key.starts_with(crate::roomexport::EXPORT_KEY_PREFIX) {
            return match self.export_media.lock() {
                Ok(guard) => match guard.get(key) {
                    Some((_, true)) => MediaPrivacy::Private,
                    Some((_, false)) => MediaPrivacy::Public,
                    None => MediaPrivacy::Unknown,
                },
                Err(_) => MediaPrivacy::Unknown,
            };
        }
        let Ok(guard) = self.encrypted_room_media.lock() else {
            return MediaPrivacy::Unknown;
        };
        if guard.overflowed || guard.lost {
            return MediaPrivacy::Unknown;
        }
        if guard.private.contains(key) {
            return MediaPrivacy::Private;
        }
        if guard.public.contains(key) {
            return MediaPrivacy::Public;
        }
        match guard.pending.get(key) {
            Some(room) => MediaPrivacy::UnknownRoom(room.clone()),
            None => MediaPrivacy::Unknown,
        }
    }

    /// Whether `key` was marked, or might have been. True when unsure.
    pub(crate) fn media_from_encrypted_room(&self, key: &str) -> bool {
        match self.media_privacy(key) {
            MediaPrivacy::Private => true,
            MediaPrivacy::Public => false,
            MediaPrivacy::UnknownRoom(_) | MediaPrivacy::Unknown => true,
        }
    }

    fn take_room_view(
        &self,
        room_id: &str,
    ) -> Option<(Option<tokio::task::JoinHandle<()>>, String, u64)> {
        let mut guard = self.views.lock().ok()?;
        let view = guard.remove(room_id)?;
        if let Some(task) = &view.task {
            task.abort();
        }
        Some((view.task, view.room_id, view.room_gen))
    }

    fn take_all_room_views(
        &self,
    ) -> Vec<(Option<tokio::task::JoinHandle<()>>, String, u64)> {
        let Ok(mut guard) = self.views.lock() else { return Vec::new() };
        std::mem::take(&mut *guard)
            .into_values()
            .map(|view| {
                if let Some(task) = &view.task {
                    task.abort();
                }
                (view.task, view.room_id, view.room_gen)
            })
            .collect()
    }

    pub fn open_room(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        client: Client,
        room_id: String,
    ) {
        self.open_room_inner(runtime, client, room_id, false)
    }

    pub fn reload_room_at_live(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        client: Client,
        room_id: String,
    ) {
        self.open_room_inner(runtime, client, room_id, true)
    }

    fn open_room_inner(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        client: Client,
        room_id: String,
        shrink_first: bool,
    ) {
        self.close_thread_views();
        // A jump can open this room's context before its live timeline.
        let context_room = self
            .active_context
            .lock()
            .ok()
            .and_then(|guard| guard.as_ref().map(|ctx| ctx.room_id.clone()));
        if context_room.as_deref() != Some(room_id.as_str()) {
            self.close_context();
        }
        self.close_thread_list();
        let mut closed = self.take_all_room_views();
        if let Ok(mut covers) = self.unthreaded_read_cover.lock() {
            for (_, closed_room, _) in &closed {
                covers.remove(closed_room);
            }
        }
        let lifecycle = self.lifecycle_gen.load(Ordering::SeqCst);
        for (_, closed_room, closed_gen) in &closed {
            self.retire_media_for(&client, closed_room);
            enqueue(
                &self.events,
                json!({
                    "type": "timeline_closed",
                    "room_id": closed_room,
                    "room_generation": closed_gen,
                    "lifecycle": lifecycle,
                }),
            );
        }
        // Keep the most recent task's handle when shrinking: the event-cache
        // subscriber lives in it, and abort() only requests cancellation.
        let previous_task = if shrink_first {
            let mut latest: Option<usize> = None;
            for index in 0..closed.len() {
                if latest.map_or(true, |best| closed[index].2 > closed[best].2) {
                    latest = Some(index);
                }
            }
            latest.and_then(|index| closed[index].0.take())
        } else {
            None
        };
        let Ok(Some((room_gen, lifecycle))) = self.reserve_room_view(&room_id) else {
            return;
        };
        crate::eventcachecap::record_room_opened(runtime.handle(), &client, &room_id);
        self.spawn_room_view_task(
            runtime, client.clone(), room_id.clone(), room_gen, lifecycle,
            previous_task,
        );
        self.focus_room_view(runtime, client, &room_id);
    }

    /// Reserves a room view slot and its generation before anything can fail.
    fn reserve_room_view(
        &self,
        room_id: &str,
    ) -> Result<Option<(u64, u64)>, String> {
        let lifecycle = self.lifecycle_gen.load(Ordering::SeqCst);
        let mut guard = self
            .views
            .lock()
            .map_err(|_| "timeline registry lock poisoned".to_owned())?;
        if guard.contains_key(room_id) {
            return Ok(None);
        }
        if guard.len() >= MAX_ROOM_VIEWS {
            return Err("view_limit".to_owned());
        }
        // A view can be replaced before Qt sees its first generation.
        discard_previous_view_events(&self.events, room_id, None);
        let room_gen = self.room_gen.fetch_add(1, Ordering::SeqCst) + 1;
        guard.insert(
            room_id.to_owned(),
            ActiveTimeline {
                hidden_reply_refresh: Vec::new(),
                hidden_reply_notify: Arc::new(tokio::sync::Notify::new()),
                room_id: room_id.to_owned(),
                room_gen,
                timeline: None,
                task: None,
                pagination_busy: Arc::new(AtomicBool::new(false)),
                reached_start: Arc::new(AtomicBool::new(false)),
            },
        );
        Ok(Some((room_gen, lifecycle)))
    }

    /// Opens one more room view without disturbing the others.
    pub fn open_room_view(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        client: Client,
        room_id: String,
    ) -> Result<(), String> {
        let Some((room_gen, lifecycle)) = self.reserve_room_view(&room_id)? else {
            crate::eventcachecap::record_room_opened(runtime.handle(), &client, &room_id);
            self.focus_room_view(runtime, client, &room_id);
            return Ok(());
        };
        crate::eventcachecap::record_room_opened(runtime.handle(), &client, &room_id);
        self.spawn_room_view_task(
            runtime, client.clone(), room_id.clone(), room_gen, lifecycle, None,
        );
        self.focus_room_view(runtime, client, &room_id);
        Ok(())
    }

    fn spawn_room_view_task(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        client: Client,
        room_id: String,
        room_gen: u64,
        lifecycle: u64,
        previous_task: Option<tokio::task::JoinHandle<()>>,
    ) {
        let registry = Arc::clone(self);
        let events = Arc::clone(&self.events);
        let shrinking = previous_task.is_some();
        let handle = runtime.spawn(open_room_task(
            registry,
            client,
            room_id.clone(),
            room_gen,
            lifecycle,
            events,
            shrinking,
            previous_task,
        ));

        if let Ok(mut guard) = self.views.lock() {
            match guard.get_mut(&room_id) {
                Some(view) if view.room_gen == room_gen => view.task = Some(handle),
                _ => handle.abort(),
            }
        } else {
            handle.abort();
        }
    }

    fn reclaim_room_view(&self, room_id: &str, room_gen: u64, lifecycle: u64) {
        if !self.lifecycle_current(lifecycle) {
            return;
        }
        let removed = match self.views.lock() {
            Ok(mut guard) => {
                let matches = guard
                    .get(room_id)
                    .is_some_and(|view| view.room_gen == room_gen);
                if matches {
                    guard.remove(room_id);
                }
                matches
            }
            Err(_) => false,
        };
        if removed {
            if let Ok(mut covers) = self.unthreaded_read_cover.lock() {
                covers.remove(room_id);
            }
            self.refocus_after_close(room_id);
        }
    }

    /// Closes one room view, its threads, and the context/thread list if they
    /// belong to that room.
    pub fn close_room_view(&self, client: Option<&Client>, room_id: &str) {
        if let Some((_task, closed_room, closed_gen)) = self.take_room_view(room_id) {
            if let Some(client) = client {
                self.retire_media_for(client, &closed_room);
            }
            enqueue(
                &self.events,
                json!({
                    "type": "timeline_closed",
                    "room_id": closed_room,
                    "room_generation": closed_gen,
                    "lifecycle": self.lifecycle_gen.load(Ordering::SeqCst),
                }),
            );
        }
        if let Ok(mut guard) = self.unthreaded_read_cover.lock() {
            guard.remove(room_id);
        }
        self.close_thread_views_for_room(room_id);
        let context_room = self
            .active_context
            .lock()
            .ok()
            .and_then(|guard| guard.as_ref().map(|ctx| ctx.room_id.clone()));
        if context_room.as_deref() == Some(room_id) {
            self.close_context();
        }
        let list_room = self
            .active_thread_list
            .lock()
            .ok()
            .and_then(|guard| guard.as_ref().map(|list| list.room_id.clone()));
        if list_room.as_deref() == Some(room_id) {
            self.close_thread_list();
        }
        self.refocus_after_close(room_id);
    }

    pub fn close(&self) {
        self.close_thread_views();
        self.close_context();
        self.close_thread_list();
        self.room_gen.fetch_add(1, Ordering::SeqCst);
        let closed = self.take_all_room_views();
        if let Ok(mut covers) = self.unthreaded_read_cover.lock() {
            for (_, room, _) in &closed {
                covers.remove(room);
            }
        }
        for (_, room, generation) in closed {
            enqueue(
                &self.events,
                json!({
                    "type": "timeline_closed",
                    "room_id": room,
                    "room_generation": generation,
                    "lifecycle": self.lifecycle_gen.load(Ordering::SeqCst),
                }),
            );
        }
        if let Ok(mut focused) = self.focused.lock() {
            *focused = None;
        }
    }

    fn take_thread_view(
        &self,
        room_id: &str,
        root_event_id: &str,
    ) -> Option<(Option<tokio::task::JoinHandle<()>>, String, String, u64)> {
        let key = (room_id.to_owned(), root_event_id.to_owned());
        let mut guard = self.thread_views.lock().ok()?;
        let view = guard.remove(&key)?;
        if let Some(task) = &view.task {
            task.abort();
        }
        Some((view.task, view.room_id, view.root_event_id, view.thread_gen))
    }

    fn take_all_thread_views(
        &self,
    ) -> Vec<(Option<tokio::task::JoinHandle<()>>, String, String, u64)> {
        let Ok(mut guard) = self.thread_views.lock() else { return Vec::new() };
        std::mem::take(&mut *guard)
            .into_values()
            .map(|view| {
                if let Some(task) = &view.task {
                    task.abort();
                }
                (view.task, view.room_id, view.root_event_id, view.thread_gen)
            })
            .collect()
    }

    fn emit_thread_closed(&self, room_id: &str, root_event_id: &str, generation: u64) {
        enqueue(
            &self.events,
            json!({
                "type": "thread_closed",
                "room_id": room_id,
                "thread_root_id": root_event_id,
                "thread_generation": generation,
                "lifecycle": self.lifecycle_gen.load(Ordering::SeqCst),
            }),
        );
    }

    fn close_thread_views_for_room(&self, room_id: &str) {
        let keys: Vec<(String, String)> = match self.thread_views.lock() {
            Ok(guard) => guard
                .keys()
                .filter(|key| key.0.as_str() == room_id)
                .cloned()
                .collect(),
            Err(_) => return,
        };
        for (room, root) in keys {
            self.close_thread_view(&room, &root);
        }
    }

    fn close_thread_views(&self) {
        for (_, room, root, generation) in self.take_all_thread_views() {
            self.emit_thread_closed(&room, &root, generation);
        }
    }

    pub fn open_thread(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        client: Client,
        room_id: String,
        root_event_id: String,
    ) {
        self.close_thread_views();
        let _ = self.open_thread_view(runtime, client, room_id, root_event_id);
    }

    /// Opens one more thread view without disturbing the others.
    fn reserve_thread_view(
        &self,
        room_id: &str,
        root_event_id: &str,
    ) -> Result<Option<(u64, u64)>, String> {
        let lifecycle = self.lifecycle_gen.load(Ordering::SeqCst);
        let key = (room_id.to_owned(), root_event_id.to_owned());
        let mut guard = self
            .thread_views
            .lock()
            .map_err(|_| "thread registry lock poisoned".to_owned())?;
        if guard.contains_key(&key) {
            return Ok(None);
        }
        if guard.len() >= MAX_THREAD_VIEWS {
            return Err("view_limit".to_owned());
        }
        discard_previous_view_events(&self.events, room_id, Some(root_event_id));
        let thread_gen = self.thread_gen.fetch_add(1, Ordering::SeqCst) + 1;
        guard.insert(
            key,
            ActiveThread {
                room_id: room_id.to_owned(),
                root_event_id: root_event_id.to_owned(),
                thread_gen,
                timeline: None,
                task: None,
                pagination_busy: Arc::new(AtomicBool::new(false)),
                reached_start: Arc::new(AtomicBool::new(false)),
                clear_epoch: Arc::new(AtomicU64::new(0)),
            },
        );
        Ok(Some((thread_gen, lifecycle)))
    }

    /// Opens one more thread view without disturbing the others.
    pub fn open_thread_view(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        client: Client,
        room_id: String,
        root_event_id: String,
    ) -> Result<(), String> {
        let Some((thread_gen, lifecycle)) =
            self.reserve_thread_view(&room_id, &root_event_id)?
        else {
            return Ok(());
        };
        crate::eventcachecap::record_room_opened(runtime.handle(), &client, &room_id);
        self.spawn_thread_view_task(
            runtime, client, room_id, root_event_id, thread_gen, lifecycle,
        );
        Ok(())
    }

    fn spawn_thread_view_task(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        client: Client,
        room_id: String,
        root_event_id: String,
        thread_gen: u64,
        lifecycle: u64,
    ) {
        let registry = Arc::clone(self);
        let events = Arc::clone(&self.events);
        let handle = runtime.spawn(open_thread_task(
            registry,
            client,
            room_id.clone(),
            root_event_id.clone(),
            thread_gen,
            lifecycle,
            events,
        ));

        if let Ok(mut guard) = self.thread_views.lock() {
            match guard.get_mut(&(room_id, root_event_id)) {
                Some(thread) if thread.thread_gen == thread_gen => {
                    thread.task = Some(handle)
                }
                _ => handle.abort(),
            }
        } else {
            handle.abort();
        }
    }

    fn reclaim_thread_view(
        &self,
        room_id: &str,
        root_event_id: &str,
        thread_gen: u64,
        lifecycle: u64,
    ) {
        if !self.lifecycle_current(lifecycle) {
            return;
        }
        let key = (room_id.to_owned(), root_event_id.to_owned());
        if let Ok(mut guard) = self.thread_views.lock() {
            if guard
                .get(&key)
                .is_some_and(|view| view.thread_gen == thread_gen)
            {
                guard.remove(&key);
            }
        }
    }

    pub fn close_thread_view(&self, room_id: &str, root_event_id: &str) {
        if let Some((_task, room, root, generation)) =
            self.take_thread_view(room_id, root_event_id)
        {
            self.emit_thread_closed(&room, &root, generation);
        }
    }

    fn take_active_context(&self) -> Option<(Option<tokio::task::JoinHandle<()>>, String, String)> {
        let mut guard = self.active_context.lock().ok()?;
        let ctx = guard.take()?;
        if let Some(task) = &ctx.task {
            task.abort();
        }
        Some((ctx.task, ctx.room_id, ctx.event_id))
    }

    fn context_current(&self, context_gen: u64, lifecycle: u64) -> bool {
        self.context_gen.load(Ordering::SeqCst) == context_gen
            && self.lifecycle_gen.load(Ordering::SeqCst) == lifecycle
    }

    fn context_timeline_for(&self, room_id: &str) -> Option<Arc<Timeline>> {
        let guard = self.active_context.lock().ok()?;
        guard.as_ref().and_then(|ctx| {
            (ctx.room_id == room_id).then(|| ctx.timeline.clone()).flatten()
        })
    }

    pub fn open_context(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        client: Client,
        room_id: String,
        event_id: String,
    ) {
        let context_gen = self.context_gen.fetch_add(1, Ordering::SeqCst) + 1;
        let lifecycle = self.lifecycle_gen.load(Ordering::SeqCst);
        if let Some((_task, old_room, old_event)) = self.take_active_context() {
            enqueue(
                &self.events,
                json!({
                    "type": "context_closed",
                    "room_id": old_room,
                    "event_id": old_event,
                }),
            );
        }
        let back_busy = Arc::new(AtomicBool::new(false));
        let fwd_busy = Arc::new(AtomicBool::new(false));
        let reached_start = Arc::new(AtomicBool::new(false));
        let reached_end = Arc::new(AtomicBool::new(false));
        if let Ok(mut guard) = self.active_context.lock() {
            *guard = Some(ActiveContext {
                room_id: room_id.clone(),
                event_id: event_id.clone(),
                context_gen,
                timeline: None,
                task: None,
                back_busy,
                fwd_busy,
                reached_start,
                reached_end,
            });
        }
        let registry = Arc::clone(self);
        let events = Arc::clone(&self.events);
        crate::eventcachecap::record_room_opened(runtime.handle(), &client, &room_id);
        let handle = runtime.spawn(open_context_task(
            registry, client, room_id, event_id, context_gen, lifecycle, events,
        ));
        if let Ok(mut guard) = self.active_context.lock() {
            match guard.as_mut() {
                Some(ctx) if ctx.context_gen == context_gen => ctx.task = Some(handle),
                _ => handle.abort(),
            }
        } else {
            handle.abort();
        }
    }

    pub fn close_context(&self) {
        self.context_gen.fetch_add(1, Ordering::SeqCst);
        if let Some((_task, old_room, old_event)) = self.take_active_context() {
            enqueue(
                &self.events,
                json!({
                    "type": "context_closed",
                    "room_id": old_room,
                    "event_id": old_event,
                }),
            );
        }
    }

    pub fn paginate_context(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        room_id: String,
        event_id: String,
        forward: bool,
    ) -> Result<(), String> {
        let (timeline, context_gen, busy, reached) = {
            let guard = self
                .active_context
                .lock()
                .map_err(|_| "context registry lock poisoned".to_owned())?;
            let ctx = guard.as_ref().ok_or("No context view is open.")?;
            if ctx.room_id != room_id || ctx.event_id != event_id {
                return Err("No context view is open for that event.".to_owned());
            }
            let timeline = ctx.timeline.clone().ok_or("context view not ready")?;
            if forward {
                (timeline, ctx.context_gen, Arc::clone(&ctx.fwd_busy),
                 Arc::clone(&ctx.reached_end))
            } else {
                (timeline, ctx.context_gen, Arc::clone(&ctx.back_busy),
                 Arc::clone(&ctx.reached_start))
            }
        };
        let lifecycle = self.lifecycle_gen.load(Ordering::SeqCst);
        let dir = if forward { "forward" } else { "backward" };
        if reached.load(Ordering::SeqCst) {
            enqueue(
                &self.events,
                context_pagination_json(&room_id, &event_id, context_gen,
                    self.lifecycle_gen.load(Ordering::SeqCst), dir, "idle",
                    json!({ "reached_edge": true })),
            );
            return Ok(());
        }
        if busy
            .compare_exchange(false, true, Ordering::SeqCst, Ordering::SeqCst)
            .is_err()
        {
            return Ok(());
        }
        let registry = Arc::clone(self);
        let events = Arc::clone(&self.events);
        enqueue(
            &events,
            context_pagination_json(&room_id, &event_id, context_gen, lifecycle,
                                    dir, "loading", json!({})),
        );
        runtime.spawn(async move {
            let result = if forward {
                timeline.paginate_forwards(CONTEXT_PAGE).await
            } else {
                timeline.paginate_backwards(CONTEXT_PAGE).await
            };
            busy.store(false, Ordering::SeqCst);
            if !registry.context_current(context_gen, lifecycle) {
                return;
            }
            let payload = match result {
                Ok(hit_edge) => {
                    reached.store(hit_edge, Ordering::SeqCst);
                    context_pagination_json(&room_id, &event_id, context_gen,
                        lifecycle, dir, "idle", json!({ "reached_edge": hit_edge }))
                }
                Err(_err) => context_pagination_json(&room_id, &event_id,
                    context_gen, lifecycle, dir, "failed",
                    json!({ "category": "network" })),
            };
            enqueue(&events, payload);
        });
        Ok(())
    }

    fn take_active_thread_list(&self) -> Option<(Option<tokio::task::JoinHandle<()>>, String)> {
        let mut guard = self.active_thread_list.lock().ok()?;
        let list = guard.take()?;
        if let Some(task) = &list.task {
            task.abort();
        }
        Some((list.task, list.room_id))
    }

    fn thread_list_current(&self, list_gen: u64, lifecycle: u64) -> bool {
        self.thread_list_gen.load(Ordering::SeqCst) == list_gen
            && self.lifecycle_gen.load(Ordering::SeqCst) == lifecycle
    }

    pub fn open_thread_list(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        client: Client,
        room_id: String,
    ) {
        let list_gen = self.thread_list_gen.fetch_add(1, Ordering::SeqCst) + 1;
        let lifecycle = self.lifecycle_gen.load(Ordering::SeqCst);
        let _ = self.take_active_thread_list();

        let pagination_busy = Arc::new(AtomicBool::new(false));
        if let Ok(mut guard) = self.active_thread_list.lock() {
            *guard = Some(ActiveThreadList {
                room_id: room_id.clone(),
                list_gen,
                service: None,
                tally: Arc::default(),
                task: None,
                pagination_busy: Arc::clone(&pagination_busy),
            });
        }

        let registry = Arc::clone(self);
        let events = Arc::clone(&self.events);
        crate::eventcachecap::record_room_opened(runtime.handle(), &client, &room_id);
        let handle = runtime.spawn(open_thread_list_task(
            registry, client, room_id, list_gen, lifecycle, events,
        ));
        if let Ok(mut guard) = self.active_thread_list.lock() {
            match guard.as_mut() {
                Some(list) if list.list_gen == list_gen => list.task = Some(handle),
                _ => handle.abort(),
            }
        } else {
            handle.abort();
        }
    }

    pub fn close_thread_list(&self) {
        self.thread_list_gen.fetch_add(1, Ordering::SeqCst);
        let _ = self.take_active_thread_list();
    }

    pub fn paginate_thread_list(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        room_id: String,
    ) -> Result<(), String> {
        let (service, tally, list_gen, lifecycle, busy) = {
            let guard = self
                .active_thread_list
                .lock()
                .map_err(|_| "thread list lock poisoned".to_owned())?;
            let list = guard.as_ref().ok_or("no thread list open")?;
            if list.room_id != room_id {
                return Err("thread list is open for another room".to_owned());
            }
            let service = list.service.clone().ok_or("thread list not ready")?;
            (
                service,
                Arc::clone(&list.tally),
                list.list_gen,
                self.lifecycle_gen.load(Ordering::SeqCst),
                Arc::clone(&list.pagination_busy),
            )
        };
        if busy
            .compare_exchange(false, true, Ordering::SeqCst, Ordering::SeqCst)
            .is_err()
        {
            return Ok(());
        }
        let registry = Arc::clone(self);
        let events = Arc::clone(&self.events);
        runtime.spawn(async move {
            let result = service.paginate().await;
            busy.store(false, Ordering::SeqCst);
            if !registry.thread_list_current(list_gen, lifecycle) {
                return;
            }
            emit_thread_list_snapshot(
                &events, &room_id, list_gen, lifecycle, &service, &tally,
                result.is_err(),
            );
        });
        Ok(())
    }

    pub fn mark_thread_read(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        room_id: String,
        root_event_id: String,
        privacy: i32,
        op_id: u64,
    ) -> Result<(), String> {
        let Some((timeline, _gen, _lifecycle)) =
            self.thread_timeline_for(&room_id, &root_event_id)
        else {
            return Err("No live thread timeline is open for that root.".to_owned());
        };
        let receipt_type = thread_receipt_type(privacy);
        let events = Arc::clone(&self.events);
        runtime.spawn(async move {
            let event = match timeline.mark_as_read(receipt_type).await {
                Ok(_) => json!({
                    "type": "thread_read_marker_advanced",
                    "room_id": room_id,
                    "thread_root_id": root_event_id,
                    "op_id": op_id,
                }),
                Err(_) => json!({
                    "type": "thread_mark_read_failed",
                    "room_id": room_id,
                    "thread_root_id": root_event_id,
                    "op_id": op_id,
                }),
            };
            enqueue(&events, event);
        });
        Ok(())
    }

    pub fn close_thread(&self) {
        self.thread_gen.fetch_add(1, Ordering::SeqCst);
        self.close_thread_views();
    }

    fn thread_timelines_in_room(&self, room_id: &str) -> Vec<Arc<Timeline>> {
        let Ok(guard) = self.thread_views.lock() else { return Vec::new() };
        guard
            .values()
            .filter(|thread| thread.room_id == room_id)
            .filter_map(|thread| thread.timeline.clone())
            .collect()
    }

    fn thread_timeline_for(
        &self,
        room_id: &str,
        root_event_id: &str,
    ) -> Option<(Arc<Timeline>, u64, u64)> {
        let guard = self.thread_views.lock().ok()?;
        let thread = guard.get(&(room_id.to_owned(), root_event_id.to_owned()))?;
        let timeline = thread.timeline.clone()?;
        Some((timeline, thread.thread_gen, self.lifecycle_gen.load(Ordering::SeqCst)))
    }

    pub(crate) async fn insert_resolved_replies_into_open_threads(
        &self,
        client: &Client,
        room_id: &str,
        resolved: &[String],
    ) -> usize {
        let open: Vec<(String, Arc<Timeline>)> = {
            let Ok(guard) = self.thread_views.lock() else { return 0 };
            guard
                .values()
                .filter(|thread| thread.room_id == room_id)
                .filter_map(|thread| {
                    Some((thread.root_event_id.clone(), thread.timeline.clone()?))
                })
                .collect()
        };
        if open.is_empty() {
            return 0;
        }
        let Ok(room_ref) = RoomId::parse(room_id) else { return 0 };
        let Some(room) = client.get_room(&room_ref) else { return 0 };
        let Ok((cache, _drop_handles)) = crate::sdk_room_cache(&room).await else { return 0 };
        // An undecryptable reply was never routed into the thread cache and
        // the redecryptor only replaces copies already there.
        let mut missing: Vec<(
            OwnedEventId,
            Arc<Timeline>,
            matrix_sdk::ruma::serde::Raw<AnySyncTimelineEvent>,
        )> = Vec::new();
        for id in resolved {
            let Ok(event_id) = matrix_sdk::ruma::EventId::parse(id) else { continue };
            let Ok(Some(event)) = cache.find_event(&event_id).await else { continue };
            let root = decrypted_thread_root(event.raw());
            let Some((_, timeline)) = open
                .iter()
                .find(|(known, _)| Some(known.as_str()) == root.as_deref())
            else {
                continue;
            };
            if timeline.item_by_event_id(&event_id).await.is_none() {
                missing.push((event_id, Arc::clone(timeline), event.raw().clone()));
            }
        }
        if missing.is_empty() {
            return 0;
        }
        if let Some(event_cache) = client.event_cache() {
            let mut joined = matrix_sdk::sync::JoinedRoomUpdate::default();
            joined.timeline.events = missing
                .iter()
                .map(|(_, _, raw)| {
                    matrix_sdk::deserialized_responses::TimelineEvent::from_plaintext(
                        raw.clone(),
                    )
                })
                .collect();
            let mut updates = matrix_sdk::sync::RoomUpdates::default();
            updates.joined.insert(room_ref.to_owned(), joined);
            let _ = event_cache.handle_room_updates(updates).await;
        }
        let mut still_missing = 0;
        for (event_id, timeline, _) in &missing {
            let mut found = false;
            for _ in 0..50 {
                if timeline.item_by_event_id(event_id).await.is_some() {
                    found = true;
                    break;
                }
                tokio::time::sleep(std::time::Duration::from_millis(20)).await;
            }
            if !found {
                still_missing += 1;
            }
        }
        still_missing
    }

    pub fn paginate_thread_back(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        room_id: String,
        root_event_id: String,
        count: u16,
    ) -> Result<(), String> {
        let Some((timeline, thread_gen, lifecycle)) =
            self.thread_timeline_for(&room_id, &root_event_id)
        else {
            return Err("No live thread timeline is open for that root.".to_owned());
        };
        let (busy, reached, epoch) = {
            let guard = self
                .thread_views
                .lock()
                .map_err(|_| "thread registry lock poisoned".to_owned())?;
            let thread = guard
                .get(&(room_id.clone(), root_event_id.clone()))
                .ok_or("thread timeline gone")?;
            (Arc::clone(&thread.pagination_busy), Arc::clone(&thread.reached_start),
             Arc::clone(&thread.clear_epoch))
        };
        if reached.load(Ordering::SeqCst) {
            return Ok(());
        }
        if busy
            .compare_exchange(false, true, Ordering::SeqCst, Ordering::SeqCst)
            .is_err()
        {
            return Ok(());
        }

        let count = if count == 0 { PAGINATION_BATCH } else { count };
        let registry = Arc::clone(self);
        let events = Arc::clone(&self.events);
        enqueue(
            &events,
            thread_pagination_json(&room_id, &root_event_id, thread_gen, lifecycle,
                                   "loading", json!({})),
        );
        let started = epoch.load(Ordering::SeqCst);
        runtime.spawn(async move {
            let result = timeline.paginate_backwards(count).await;
            busy.store(false, Ordering::SeqCst);
            finish_thread_pagination(
                &registry, &timeline, &events, &room_id, &root_event_id, thread_gen,
                lifecycle, &reached, &epoch, started, result.map_err(|_| ()),
            );
        });
        Ok(())
    }

    #[allow(clippy::too_many_arguments)]
    pub fn send_thread_text(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        client: Client,
        room_id: String,
        root_event_id: String,
        body: String,
        in_reply_to: Option<String>,
        mention_user_ids: Vec<String>,
        spec: SendBodySpec,
    ) -> Result<(), String> {
        self.send_thread_text_op(
            runtime, client, room_id, root_event_id, body, in_reply_to,
            mention_user_ids, spec, 0,
        )
    }

    /// With a nonzero `op_id` the server's answer arrives as
    /// `acked_send_result`, and a failure is not also `thread_send_failed`.
    #[allow(clippy::too_many_arguments)]
    pub(crate) fn send_thread_text_op(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        client: Client,
        room_id: String,
        root_event_id: String,
        body: String,
        in_reply_to: Option<String>,
        mention_user_ids: Vec<String>,
        spec: SendBodySpec,
        op_id: u64,
    ) -> Result<(), String> {
        let reply_to = match &in_reply_to {
            Some(id) if !id.trim().is_empty() => Some(
                EventId::parse(id)
                    .map_err(|_| "Invalid reply target event id.".to_owned())?,
            ),
            _ => None,
        };
        let events = Arc::clone(&self.events);
        let lifecycle = self.lifecycle_gen.load(Ordering::SeqCst);
        let registry = Arc::clone(self);
        let open_thread = self.thread_timeline_for(&room_id, &root_event_id);
        let open_thread_gen = open_thread.as_ref().map(|(_, gen, _)| *gen);
        let lane = send_lane_key(&room_id, &root_event_id);
        self.spawn_ordered(runtime, lane, async move {
            let watcher = bounded(watch_thread_send(&client, &room_id))
                .await
                .flatten();
            let ack_updates = if op_id != 0 {
                bounded(watch_thread_send(&client, &room_id)).await.flatten()
            } else {
                None
            };
            let send_on = |timeline: Arc<Timeline>| {
                let body = body.clone();
                let reply_to = reply_to.clone();
                let mention_user_ids = mention_user_ids.clone();
                let spec = spec.clone();
                async move {
                    match reply_to {
                        Some(reply_to) => {
                            let content = outgoing_content_without_relation(
                                &body,
                                &spec,
                                mention_user_ids,
                            );
                            unwedge_send_queue(&timeline);
                            // Never timed: send_reply ends in the queue push, and a
                            // timeout there reports failure for a message still sent.
                            timeline.send_reply(content, reply_to).await.map(|_| None)
                        }
                        None => {
                            let message =
                                outgoing_content(&body, &spec, mention_user_ids);
                            unwedge_send_queue(&timeline);
                            timeline
                                .send(AnyMessageLikeEventContent::RoomMessage(
                                    message,
                                ))
                                .await
                                .map(Some)
                        }
                    }
                }
            };
            let queued = if let Some((timeline, _gen, _lc)) = open_thread {
                send_on(timeline).await.ok()
            } else {
                match bounded(build_transient_thread_timeline(
                    &client, &room_id, &root_event_id,
                ))
                .await
                .flatten()
                {
                    Some(timeline) => send_on(timeline).await.ok(),
                    None => None,
                }
            };
            let sent = queued.is_some();
            if sent {
                registry.subscribe_after_thread_send(
                    client.clone(), &room_id, &root_event_id, watcher, lifecycle,
                );
            }
            if op_id != 0 {
                let room = RoomId::parse(&room_id).ok().and_then(|id| client.get_room(&id));
                registry.report_acked_send(
                    room, room_id, queued, ack_updates, op_id, lifecycle,
                    true, std::time::Duration::from_secs(THREAD_SEND_WATCH_SECS),
                );
                return;
            }
            if !sent
                && open_thread_gen.is_some_and(|generation| {
                    registry.thread_view_current(
                        &room_id, &root_event_id, generation, lifecycle,
                    )
                })
            {
                enqueue(
                    &events,
                    json!({
                        "type": "thread_send_failed",
                        "room_id": room_id,
                        "thread_root_id": root_event_id,
                        "lifecycle": lifecycle,
                        "category": "rejected",
                    }),
                );
            }
        });
        Ok(())
    }

    pub(crate) fn send_content(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        client: Client,
        room_id: String,
        thread_root_id: String,
        content: AnyMessageLikeEventContent,
        failure_category: &'static str,
    ) -> Result<(), String> {
        self.send_content_to_timeline(
            runtime, client, room_id, thread_root_id, content, failure_category, 0,
            false, false,
        )
    }

    /// With a nonzero `op_id` the outcome is `acked_send_result`. With
    /// `watch_outcome` the queue admission comes first (`category` "queued")
    /// and the definitive send result follows; without it `ok` only means the
    /// queue holds the event.
    #[allow(clippy::too_many_arguments)]
    fn send_content_to_timeline(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        client: Client,
        room_id: String,
        thread_root_id: String,
        content: AnyMessageLikeEventContent,
        failure_category: &'static str,
        op_id: u64,
        watch_outcome: bool,
        report_transaction: bool,
    ) -> Result<(), String> {
        if thread_root_id.trim().is_empty() {
            let Some((timeline, room_gen, lifecycle)) = self.timeline_for(&room_id)
            else {
                return Err("No live timeline is open for that room.".to_owned());
            };
            let registry = Arc::clone(self);
            let events = Arc::clone(&self.events);
            let lane = send_lane_key(&room_id, "");
            let expected_content = if report_transaction {
                serde_json::to_value(&content).ok()
            } else {
                None
            };
            let wants_transaction = report_transaction && op_id != 0;
            self.spawn_ordered(runtime, lane, async move {
                if op_id != 0 && watch_outcome {
                    let room = RoomId::parse(&room_id)
                        .ok()
                        .and_then(|id| client.get_room(&id));
                    let Some(room) = room else {
                        registry.report_acked_send(
                            None, room_id, None, None, op_id, lifecycle, false,
                            std::time::Duration::from_secs(POLL_VOTE_WATCH_SECS),
                        );
                        return;
                    };
                    let (updates, handle) =
                        crate::sendrecovery::enqueue_watched(&room, content).await;
                    if handle.is_some() {
                        registry.report_admitted(&room_id, op_id, lifecycle);
                    }
                    registry.report_acked_send(
                        Some(room), room_id, handle.map(Some), updates, op_id, lifecycle,
                        false, std::time::Duration::from_secs(POLL_VOTE_WATCH_SECS),
                    );
                    return;
                }
                let watcher = if wants_transaction {
                    bounded(watch_room_send(&client, &room_id)).await.flatten()
                } else {
                    None
                };
                unwedge_send_queue(&timeline);
                let queued = timeline.send(content).await.is_ok();
                let transaction_id = if queued && wants_transaction {
                    wait_for_local_echo_txn(
                        watcher, expected_content.as_ref(), None,
                        &room_id, &events,
                    )
                    .await
                } else {
                    String::new()
                };
                if op_id != 0 {
                    registry.report_queued(
                        &room_id, op_id, queued, failure_category, lifecycle,
                        &transaction_id,
                    );
                } else if !queued
                    && registry.view_current(&room_id, room_gen, lifecycle)
                {
                    enqueue(
                        &events,
                        json!({
                            "type": "timeline_send_failed",
                            "room_id": room_id,
                            "room_generation": room_gen,
                            "lifecycle": lifecycle,
                            "category": failure_category,
                        }),
                    );
                }
            });
            return Ok(());
        }

        let events = Arc::clone(&self.events);
        let lifecycle = self.lifecycle_gen.load(Ordering::SeqCst);
        let registry = Arc::clone(self);
        let open_thread = self.thread_timeline_for(&room_id, &thread_root_id);
        let open_thread_gen = open_thread.as_ref().map(|(_, gen, _)| *gen);
        let lane = send_lane_key(&room_id, &thread_root_id);
        let expected_content = if report_transaction {
            serde_json::to_value(&content).ok()
        } else {
            None
        };
        let wants_transaction = report_transaction && op_id != 0;
        self.spawn_ordered(runtime, lane, async move {
            let watcher = bounded(watch_thread_send(&client, &room_id))
                .await
                .flatten();
            let txn_watcher = if wants_transaction {
                bounded(watch_thread_send(&client, &room_id)).await.flatten()
            } else {
                None
            };
            let ack_updates = if op_id != 0 && watch_outcome {
                bounded(watch_thread_send(&client, &room_id)).await.flatten()
            } else {
                None
            };
            let queued = if let Some((timeline, _gen, _lc)) = open_thread {
                unwedge_send_queue(&timeline);
                timeline.send(content).await.ok().map(Some)
            } else {
                match bounded(build_transient_thread_timeline(
                    &client, &room_id, &thread_root_id,
                ))
                .await
                .flatten()
                {
                    Some(timeline) => {
                        unwedge_send_queue(&timeline);
                        timeline.send(content).await.ok().map(Some)
                    }
                    None => None,
                }
            };
            let sent = queued.is_some();
            if sent {
                registry.subscribe_after_thread_send(
                    client.clone(), &room_id, &thread_root_id, watcher, lifecycle,
                );
            }
            let transaction_id = if sent && wants_transaction {
                wait_for_local_echo_txn(
                    txn_watcher, expected_content.as_ref(),
                    Some(thread_root_id.as_str()),
                    &room_id, &events,
                )
                .await
            } else {
                String::new()
            };
            if op_id != 0 {
                if watch_outcome {
                    if sent {
                        registry.report_admitted(&room_id, op_id, lifecycle);
                    }
                    let room = RoomId::parse(&room_id)
                        .ok()
                        .and_then(|id| client.get_room(&id));
                    registry.report_acked_send(
                        room, room_id, queued, ack_updates, op_id, lifecycle,
                        false, std::time::Duration::from_secs(POLL_VOTE_WATCH_SECS),
                    );
                } else {
                    registry.report_queued(
                        &room_id, op_id, sent, failure_category, lifecycle,
                        &transaction_id,
                    );
                }
            } else if !sent
                && open_thread_gen.is_some_and(|generation| {
                    registry.thread_view_current(
                        &room_id, &thread_root_id, generation, lifecycle,
                    )
                })
            {
                enqueue(
                    &events,
                    json!({
                        "type": "thread_send_failed",
                        "room_id": room_id,
                        "thread_root_id": thread_root_id,
                        "lifecycle": lifecycle,
                        "category": failure_category,
                    }),
                );
            }
        });
        Ok(())
    }

    pub fn send_poll_response(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        client: Client,
        room_id: String,
        thread_root_id: String,
        poll_start_event_id: String,
        answers: Vec<String>,
        op_id: u64,
    ) -> Result<(), String> {
        let poll_start = EventId::parse(&poll_start_event_id)
            .map_err(|_| "Invalid poll event id.".to_owned())?;
        let content = AnyMessageLikeEventContent::UnstablePollResponse(
            UnstablePollResponseEventContent::new(answers, poll_start),
        );
        self.send_content_to_timeline(
            runtime, client, room_id, thread_root_id, content,
            "poll_response_rejected", op_id, true, false,
        )
    }

    pub fn end_poll(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        client: Client,
        room_id: String,
        thread_root_id: String,
        poll_start_event_id: String,
    ) -> Result<(), String> {
        let poll_start = EventId::parse(&poll_start_event_id)
            .map_err(|_| "Invalid poll event id.".to_owned())?;
        let content = AnyMessageLikeEventContent::UnstablePollEnd(
            UnstablePollEndEventContent::new("The poll has ended.", poll_start),
        );
        self.send_content_to_timeline(
            runtime, client, room_id, thread_root_id, content,
            "poll_end_rejected", 0, false, false,
        )
    }

    /// Best effort end without the room's active timeline. The entry is kept
    /// by the caller only until this returns Ok.
    pub fn end_poll_in_background(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        client: Client,
        room_id: String,
        thread_root_id: String,
        poll_start_event_id: String,
        transaction_id: String,
        op_id: u64,
    ) -> Result<(), String> {
        let room_ref = RoomId::parse(&room_id)
            .map_err(|_| "Invalid room id.".to_owned())?;
        let poll_start = EventId::parse(&poll_start_event_id)
            .map_err(|_| "Invalid poll event id.".to_owned())?;
        if transaction_id.trim().is_empty() || op_id == 0 {
            return Err("Invalid poll end dispatch.".to_owned());
        }
        let Some(room) = client.get_room(&room_ref) else {
            return Err("No such room.".to_owned());
        };
        let content = AnyMessageLikeEventContent::UnstablePollEnd(
            UnstablePollEndEventContent::new("The poll has ended.", poll_start),
        );
        let lane = send_lane_key(&room_id, &thread_root_id);
        let events = Arc::clone(&self.events);
        let room_id = room_id.clone();
        let thread_root_id = thread_root_id.clone();
        let poll_id = poll_start_event_id.clone();
        let txn = transaction_id;
        let check_client = client.clone();
        let check_room = room_id.clone();
        let check_thread = thread_root_id.clone();
        let check_poll = poll_id.clone();
        let lifecycle = self.lifecycle_gen.load(Ordering::SeqCst);
        let registry = Arc::clone(self);
        let handle = runtime.handle().clone();
        runtime.spawn(async move {
            let state = poll_start_state(
                &check_client, &check_room, &check_thread, &check_poll,
            )
            .await;
            if state != PollCloseState::Open {
                enqueue(
                    &events,
                    json!({
                        "type": "poll_end_background_result",
                        "op_id": op_id,
                        "room_id": room_id,
                        "thread_root_id": thread_root_id,
                        "event_id": poll_id,
                        "ok": state == PollCloseState::Terminal,
                        "sent": false,
                    }),
                );
                return;
            }
            if !registry.lifecycle_current(lifecycle) {
                enqueue(
                    &events,
                    json!({
                        "type": "poll_end_background_result",
                        "op_id": op_id,
                        "room_id": room_id,
                        "thread_root_id": thread_root_id,
                        "event_id": poll_id,
                        "ok": false,
                        "sent": false,
                    }),
                );
                return;
            }
            let send_registry = Arc::clone(&registry);
            let send_client = check_client.clone();
            registry.spawn_ordered_on(&handle, lane, async move {
                if !send_registry.lifecycle_current(lifecycle)
                    || room.state() != matrix_sdk::RoomState::Joined
                {
                    enqueue(
                        &events,
                        json!({
                            "type": "poll_end_background_result",
                            "op_id": op_id,
                            "room_id": room_id,
                            "thread_root_id": thread_root_id,
                            "event_id": poll_id,
                            "ok": false,
                            "sent": false,
                        }),
                    );
                    return;
                }
                let ok = if thread_root_id.is_empty() {
                    room.send(content)
                        .with_transaction_id(txn.as_str().into())
                        .await
                        .is_ok()
                } else {
                    let timeline = match send_registry
                        .thread_timeline_for(&room_id, &thread_root_id)
                    {
                        Some((timeline, _, _)) => Some(timeline),
                        None => bounded(build_transient_thread_timeline(
                            &send_client,
                            &room_id,
                            &thread_root_id,
                        ))
                        .await
                        .flatten(),
                    };
                    match timeline {
                        Some(timeline) => {
                            unwedge_send_queue(&timeline);
                            timeline.send(content).await.is_ok()
                        }
                        None => false,
                    }
                };
                enqueue(
                    &events,
                    json!({
                        "type": "poll_end_background_result",
                        "op_id": op_id,
                        "room_id": room_id,
                        "thread_root_id": thread_root_id,
                        "event_id": poll_id,
                        "ok": ok,
                        "sent": true,
                    }),
                );
            });
        });
        Ok(())
    }

    pub fn send_poll_start(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        client: Client,
        room_id: String,
        thread_root_id: String,
        question: String,
        answers: Vec<String>,
        answer_ids: Vec<String>,
        undisclosed: bool,
        max_selections: u64,
        op_id: u64,
    ) -> Result<(), String> {
        let content = build_poll_start_content(
            &question, &answers, &answer_ids, undisclosed, max_selections,
        )?;
        self.send_content_to_timeline(
            runtime, client, room_id, thread_root_id,
            AnyMessageLikeEventContent::UnstablePollStart(
                UnstablePollStartEventContent::New(content),
            ),
            "poll_create_rejected", op_id, false, true,
        )
    }

    /// Voter ids per answer id, for the open room only; empty for anything
    /// else. This is on demand so ids never enter timeline row JSON.
    pub fn poll_voters(
        &self,
        runtime: &tokio::runtime::Runtime,
        room_id: &str,
        thread_root_id: &str,
        poll_id: &str,
    ) -> Result<String, String> {
        if !thread_root_id.is_empty()
            && self.thread_timeline_for(room_id, thread_root_id).is_none()
        {
            return Ok("{}".to_owned());
        }
        if let Ok(map) = self.stable_poll_tallies.lock() {
            if let Some(tally) = map.get(poll_id) {
                return serde_json::to_string(&tally.votes)
                    .map_err(|e| format!("poll voters: {e}"));
            }
        }
        let timeline = if thread_root_id.is_empty() {
            self.timeline_for(room_id).map(|(timeline, _, _)| timeline)
        } else {
            self.thread_timeline_for(room_id, thread_root_id)
                .map(|(timeline, _, _)| timeline)
        };
        let Some(timeline) = timeline else {
            return Ok("{}".to_owned());
        };
        let votes = runtime.block_on(async move {
            for item in timeline.items().await.iter() {
                let Some(event) = item.as_event() else { continue };
                if event.event_id().map(|id| id.as_str()) != Some(poll_id) {
                    continue;
                }
                let TimelineItemContent::MsgLike(msg_like) = event.content() else {
                    continue;
                };
                if let MsgLikeKind::Poll(state) = &msg_like.kind {
                    return state.results().votes;
                }
            }
            HashMap::new()
        });
        serde_json::to_string(&votes).map_err(|e| format!("poll voters: {e}"))
    }

    pub async fn download_backup_keys_for_room(
        self: &Arc<Self>,
        client: &Client,
        room_id: &str,
    ) {
        self.backup_keys_pass(client, room_id, None, true).await;
    }

    pub async fn prefetch_backup_keys_for_room(
        self: &Arc<Self>,
        client: &Client,
        room_id: &str,
    ) {
        self.backup_keys_pass(client, room_id, None, false).await;
    }

    /// One bounded whole-room pass for an open view; its result is dropped if
    /// that exact generation closed while the request was in flight.
    pub async fn download_backup_keys_for_view(
        self: &Arc<Self>,
        client: &Client,
        room_id: &str,
        room_gen: u64,
    ) {
        self.backup_keys_pass(client, room_id, Some(room_gen), true).await;
    }

    pub(crate) async fn download_focused_backup_keys(
        self: &Arc<Self>,
        client: &Client,
    ) {
        let Some((room_id, room_gen)) = self.focused_view() else {
            return;
        };
        self.download_backup_keys_for_view(client, &room_id, room_gen).await;
    }

    async fn backup_keys_pass(
        self: &Arc<Self>,
        client: &Client,
        room_id: &str,
        view_gen: Option<u64>,
        report: bool,
    ) {
        let lifecycle = self.lifecycle();
        let epoch = self.backup_epoch();
        let view_current = || match view_gen {
            Some(room_gen) => self.view_current(room_id, room_gen, lifecycle),
            None => true,
        };
        let emit = |state: &str| {
            if report && self.lifecycle_current(lifecycle) && view_current() {
                enqueue(
                    &self.events,
                    json!({
                        "type": "crypto_bootstrap",
                        "kind": if state.starts_with("skipped_") {
                            "backup_download_skipped"
                        } else {
                            "backup_download"
                        },
                        "state": state,
                        "count": 0,
                        "lifecycle": lifecycle,
                    }),
                );
            }
        };
        if !view_current() {
            return;
        }
        let backups = client.encryption().backups();
        if !backups.are_enabled().await {
            emit("skipped_no_backup_key");
            return;
        }
        let Ok(room_ref) = RoomId::parse(room_id) else {
            emit("skipped_bad_room_id");
            return;
        };
        if !self.mark_backup_attempt_in(epoch, room_id, std::time::Instant::now()) {
            emit("skipped_already_attempted");
            return;
        }
        if !view_current() {
            return;
        }
        emit("started");
        if !self.lifecycle_current(lifecycle) || self.backup_epoch() != epoch || !view_current() {
            return;
        }
        let mut result = backups.download_room_keys_for_room(&room_ref).await;
        if result.is_err()
            && self.lifecycle_current(lifecycle)
            && self.backup_epoch() == epoch
            && view_current()
        {
            tokio::time::sleep(std::time::Duration::from_secs(3)).await;
            if self.lifecycle_current(lifecycle) && self.backup_epoch() == epoch && view_current() {
                result = backups.download_room_keys_for_room(&room_ref).await;
            }
        }
        let ok = result.is_ok();
        if !self.finish_backup_pass_in_view(
            epoch, room_id, view_gen, lifecycle, ok,
        ) {
            return;
        }
        emit(if ok { "ok" } else { "failed" });
    }

    fn finish_backup_pass_in_view(
        &self,
        epoch: u64,
        room_id: &str,
        view_gen: Option<u64>,
        lifecycle: u64,
        ok: bool,
    ) -> bool {
        if let Some(room_gen) = view_gen {
            if !self.view_current(room_id, room_gen, lifecycle) {
                return false;
            }
        }
        if !ok {
            self.clear_backup_attempt_in(epoch, room_id);
        }
        true
    }

    /// Runs `job` after every earlier job for the same lane key. Spawning each
    /// send separately lets tasks reach the SDK send queue in any order.
    /// Re-subscribe to the SDK send queues after a restart and report poll
    /// creates that later get a server event id, even when no timeline opens.
    pub fn spawn_poll_settle_reconcile(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        client: Client,
        events: Arc<Mutex<VecDeque<String>>>,
    ) {
        let lifecycle = self.lifecycle_gen.load(Ordering::SeqCst);
        {
            let Ok(mut guard) = self.poll_reconcile_gen.lock() else { return };
            if *guard == Some(lifecycle) {
                return;
            }
            *guard = Some(lifecycle);
        }
        let registry = Arc::clone(self);
        runtime.spawn(async move {
            use tokio::sync::broadcast::error::RecvError;
            let own_user = client.user_id().map(ToOwned::to_owned);
            let deadline = tokio::time::Instant::now()
                + std::time::Duration::from_secs(POLL_SETTLE_WATCH_SECS);
            let mut subscribed: HashSet<String> = HashSet::new();
            while registry.lifecycle_current(lifecycle)
                && tokio::time::Instant::now() < deadline
            {
                for room in client.rooms() {
                    let room_id = room.room_id().to_string();
                    if !subscribed.insert(room_id.clone()) {
                        continue;
                    }
                    if let Some(own_user) = own_user.clone() {
                        let room = room.clone();
                        let events = Arc::clone(&events);
                        let registry = Arc::clone(&registry);
                        tokio::spawn(async move {
                            watch_cached_poll_settles(
                                room, own_user, events, registry, lifecycle,
                            ).await;
                        });
                    }
                    let events = Arc::clone(&events);
                    let registry = Arc::clone(&registry);
                    tokio::spawn(async move {
                        let Ok((echoes, mut updates)) =
                            room.send_queue().subscribe().await
                        else {
                            return;
                        };
                        let mut ours: HashSet<String> = echoes
                            .into_iter()
                            .filter_map(poll_start_txn)
                            .collect();
                        loop {
                            if !registry.lifecycle_current(lifecycle) {
                                return;
                            }
                            let update = match tokio::time::timeout(
                                std::time::Duration::from_secs(5),
                                updates.recv(),
                            )
                            .await
                            {
                                Ok(Ok(update)) => update,
                                Ok(Err(RecvError::Lagged(_))) => continue,
                                Ok(Err(RecvError::Closed)) => return,
                                Err(_) => continue,
                            };
                            match update {
                                RoomSendQueueUpdate::NewLocalEvent(echo) => {
                                    if let Some(txn) = poll_start_txn(echo) {
                                        ours.insert(txn);
                                    }
                                }
                                RoomSendQueueUpdate::SentEvent {
                                    transaction_id, event_id,
                                } if ours.remove(transaction_id.as_str()) => {
                                    enqueue(
                                        &events,
                                        json!({
                                            "type": "poll_create_settled",
                                            "transaction_id": transaction_id,
                                            "room_id": room_id,
                                            "event_id": event_id,
                                        }),
                                    );
                                }
                                RoomSendQueueUpdate::CancelledLocalEvent {
                                    transaction_id,
                                } => {
                                    ours.remove(transaction_id.as_str());
                                }
                                _ => {}
                            }
                        }
                    });
                }
                tokio::time::sleep(std::time::Duration::from_secs(2)).await;
            }
            if let Ok(mut guard) = registry.poll_reconcile_gen.lock() {
                if *guard == Some(lifecycle) {
                    *guard = None;
                }
            }
        });
    }

    fn spawn_ordered(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        key: String,
        job: impl std::future::Future<Output = ()> + Send + 'static,
    ) {
        self.spawn_ordered_on(runtime.handle(), key, job);
    }

    fn spawn_ordered_on(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Handle,
        key: String,
        job: impl std::future::Future<Output = ()> + Send + 'static,
    ) {
        let job: SendJob = Box::pin(job);
        let lane_id = {
            let mut lanes = self
                .send_lanes
                .lock()
                .unwrap_or_else(|poisoned| poisoned.into_inner());
            if let Some(lane) = lanes.get_mut(&key) {
                lane.jobs.push_back(job);
                return;
            }
            let id = self.send_lane_seq.fetch_add(1, Ordering::SeqCst);
            lanes.insert(key.clone(), SendLane { id, jobs: VecDeque::from([job]) });
            id
        };
        let registry = Arc::clone(self);
        runtime.spawn(async move {
            loop {
                let next = {
                    let mut lanes = registry
                        .send_lanes
                        .lock()
                        .unwrap_or_else(|poisoned| poisoned.into_inner());
                    match lanes.get_mut(&key) {
                        Some(lane) if lane.id == lane_id => match lane.jobs.pop_front() {
                            Some(job) => job,
                            None => {
                                lanes.remove(&key);
                                return;
                            }
                        },
                        _ => return,
                    }
                };
                let _ = tokio::spawn(next).await;
            }
        });
    }

    fn clear_send_lanes(&self) {
        self.send_lanes
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner())
            .clear();
    }

    pub(crate) fn with_lifecycle<R>(&self, lifecycle: u64, commit: impl FnOnce() -> R) -> Option<R> {
        let _guard = self.lifecycle_commit.lock().ok()?;
        self.lifecycle_current(lifecycle).then(commit)
    }

    pub fn advance_lifecycle(&self) {
        let _guard = self.lifecycle_commit.lock().unwrap_or_else(|e| e.into_inner());
        self.lifecycle_gen.fetch_add(1, Ordering::SeqCst);
        self.room_gen.fetch_add(1, Ordering::SeqCst);
        self.thread_gen.fetch_add(1, Ordering::SeqCst);
        self.clear_stable_poll_tallies();
        self.clear_thread_read_targets();
        if let Ok(mut views) = self.views.lock() {
            for view in views.values_mut() {
                view.hidden_reply_refresh.clear();
            }
        }
    }

    fn clear_stable_poll_tallies(&self) {
        if let Ok(mut guard) = self.stable_poll_tallies.lock() {
            guard.clear();
        }
    }

    pub(crate) async fn read_attachment_path(&self, path: std::path::PathBuf) -> Option<Vec<u8>> {
        self.attachment_reads.read(path).await
    }

    pub(crate) fn stop_attachment_reads(&self) {
        self.attachment_reads.close();
    }

    pub fn shutdown(&self, runtime: &tokio::runtime::Runtime) {
        self.clear_send_lanes();
        {
            let _guard = self.lifecycle_commit.lock().unwrap_or_else(|e| e.into_inner());
            self.lifecycle_gen.fetch_add(1, Ordering::SeqCst);
        }
        self.room_gen.fetch_add(1, Ordering::SeqCst);
        self.thread_gen.fetch_add(1, Ordering::SeqCst);
        self.close_context();
        self.close_thread_list();
        self.clear_media();
        if let Ok(mut guard) = self.export_media.lock() {
            guard.clear();
        }
        if let Ok(mut book) = self.backup_download_attempts.lock() {
            book.marks.clear();
        }
        if let Ok(mut focused) = self.focused.lock() {
            *focused = None;
        }
        if let Ok(mut guard) = self.reaction_inflight.lock() {
            guard.clear();
        }
        self.clear_thread_read_targets();
        self.clear_stable_poll_tallies();
        // Each holds a Client of the departing session. After the lifecycle
        // bump above, so register_thread_auto_subscription() can tell.
        self.abort_thread_auto_subscriptions();
        for (task, _room, _root, _) in self.take_all_thread_views() {
            if let Some(task) = task {
                let _ = runtime.block_on(async {
                    tokio::time::timeout(
                        std::time::Duration::from_millis(SHUTDOWN_ABORTED_JOIN_MS),
                        task,
                    )
                    .await
                });
            }
        }
        for (task, _room, _) in self.take_all_room_views() {
            if let Some(task) = task {
                let _ = runtime.block_on(async {
                    tokio::time::timeout(
                        std::time::Duration::from_millis(SHUTDOWN_ABORTED_JOIN_MS),
                        task,
                    )
                    .await
                });
            }
        }
        enqueue(&self.events, json!({ "type": "timeline_shutdown" }));
    }

    fn timeline_for(&self, room_id: &str) -> Option<(Arc<Timeline>, u64, u64)> {
        let guard = self.views.lock().ok()?;
        let view = guard.get(room_id)?;
        let timeline = view.timeline.clone()?;
        Some((timeline, view.room_gen, self.lifecycle_gen.load(Ordering::SeqCst)))
    }

    pub fn paginate_back(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        room_id: String,
        count: u16,
    ) -> Result<(), String> {
        let Some((timeline, room_gen, lifecycle)) = self.timeline_for(&room_id) else {
            return Err("No live timeline is open for that room.".to_owned());
        };
        let (busy, reached) = {
            let guard = self
                .views
                .lock()
                .map_err(|_| "timeline registry lock poisoned".to_owned())?;
            let view = guard.get(&room_id).ok_or("timeline gone")?;
            (Arc::clone(&view.pagination_busy), Arc::clone(&view.reached_start))
        };
        if reached.load(Ordering::SeqCst) {
            return Ok(());
        }
        if busy
            .compare_exchange(false, true, Ordering::SeqCst, Ordering::SeqCst)
            .is_err()
        {
            return Ok(());
        }

        let count = if count == 0 { PAGINATION_BATCH } else { count };
        let registry = Arc::clone(self);
        let events = Arc::clone(&self.events);
        enqueue(
            &events,
            json!({
                "type": "timeline_pagination",
                "room_id": room_id,
                "room_generation": room_gen,
                "lifecycle": lifecycle,
                "state": "loading",
            }),
        );
        let trace = crate::pagewalk::pagination_trace_enabled().then(|| {
            crate::pagewalk::PageTrace { events: Arc::clone(&events), room_gen }
        });
        runtime.spawn(async move {
            let walk = crate::pagewalk::walk_backwards(
                &timeline,
                count,
                crate::pagewalk::FILTERED_RUN_WALK,
                || registry.view_current(&room_id, room_gen, lifecycle),
                &registry.start_check_claim(&room_id, lifecycle),
                trace.as_ref(),
            )
            .await;
            let walked_pages = walk.as_ref().map(|walk| walk.outcome.pages).unwrap_or(0);
            let start_check = walk
                .as_ref()
                .map(|walk| walk.start_check)
                .unwrap_or(crate::pagewalk::StartCheck::NotAsked);
            let result = walk.map(|walk| walk.outcome.hit_start);
            busy.store(false, Ordering::SeqCst);
            if !registry.view_current(&room_id, room_gen, lifecycle) {
                return;
            }
            match result {
                Ok(hit_start) => {
                    reached.store(hit_start, Ordering::SeqCst);
                    enqueue(
                        &events,
                        json!({
                            "type": "timeline_pagination",
                            "room_id": room_id,
                            "room_generation": room_gen,
                            "lifecycle": lifecycle,
                            "state": "idle",
                            "reached_start": hit_start,
                            "filter_offered": FILTER_OFFERED
                                .load(Ordering::Relaxed),
                            "filter_dropped_sdk": FILTER_DROP_SDK
                                .load(Ordering::Relaxed),
                            "filter_dropped_rtc": FILTER_DROP_RTC
                                .load(Ordering::Relaxed),
                            "walked_pages": walked_pages,
                            "start_check": start_check.as_str(),
                        }),
                    );
                }
                Err(_err) => {
                    enqueue(
                        &events,
                        json!({
                            "type": "timeline_pagination",
                            "room_id": room_id,
                            "room_generation": room_gen,
                            "lifecycle": lifecycle,
                            "state": "failed",
                            "category": "network",
                        }),
                    );
                }
            }
        });
        Ok(())
    }

    pub fn send_text(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        room_id: String,
        body: String,
        mention_user_ids: Vec<String>,
        spec: SendBodySpec,
    ) -> Result<(), String> {
        let Some((timeline, room_gen, lifecycle)) = self.timeline_for(&room_id) else {
            return Err("No live timeline is open for that room.".to_owned());
        };
        let registry = Arc::clone(self);
        let events = Arc::clone(&self.events);
        let lane = send_lane_key(&room_id, "");
        self.spawn_ordered(runtime, lane, async move {
            let message = outgoing_content(&body, &spec, mention_user_ids);
            let content = AnyMessageLikeEventContent::RoomMessage(message);
            unwedge_send_queue(&timeline);
            if timeline.send(content).await.is_err()
                && registry.view_current(&room_id, room_gen, lifecycle)
            {
                enqueue(
                    &events,
                    json!({
                        "type": "timeline_send_failed",
                        "room_id": room_id,
                        "room_generation": room_gen,
                        "lifecycle": lifecycle,
                        "category": "rejected",
                    }),
                );
            }
        });
        Ok(())
    }

    #[allow(clippy::too_many_arguments)]
    pub fn send_attachment(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        room_id: String,
        source: impl Into<OutgoingSource>,
        mime_str: String,
        caption: Option<String>,
        info: Option<AttachmentInfo>,
        thumbnail: Option<Thumbnail>,
        in_reply_to: Option<OwnedEventId>,
        op_id: u64,
    ) -> Result<(), String> {
        let Some((timeline, room_gen, lifecycle)) = self.timeline_for(&room_id) else {
            return Err("No live timeline is open for that room.".to_owned());
        };
        let mime: mime::Mime = mime_str
            .parse()
            .map_err(|_| "Unsupported attachment MIME type.".to_owned())?;
        let source: OutgoingSource = source.into();
        let registry = Arc::clone(self);
        let events = Arc::clone(&self.events);
        let lane = send_lane_key(&room_id, "");
        self.spawn_ordered(runtime, lane, async move {
            let allowed = crate::rooms::can_notify_room(timeline.room()).await;
            let mentions = caption_mentions(caption.as_deref().unwrap_or(""), allowed);
            let config =
                attachment_config(info, thumbnail, caption, in_reply_to, mentions);
            let accepted = source
                .send_on(&timeline, &registry.attachment_reads, mime, config)
                .await;
            if !registry.lifecycle_current(lifecycle) {
                return;
            }
            let was_accepted = accepted.is_some();
            let transaction_id = accepted
                .map(|txn| txn.to_string())
                .unwrap_or_default();
            enqueue(
                &events,
                json!({
                    "type": "attachment_send_result",
                    "op_id": op_id,
                    "room_id": room_id,
                    "room_generation": room_gen,
                    "lifecycle": lifecycle,
                    "ok": was_accepted,
                    "accepted": was_accepted,
                    "transaction_id": transaction_id,
                    "category": if was_accepted { "" } else { "rejected" },
                }),
            );
        });
        Ok(())
    }

    /// Queues a raw-bytes attachment in a room without requiring an open
    /// timeline; ordered on the room's send lane like the timeline sends.
    #[allow(clippy::too_many_arguments)]
    pub fn send_room_attachment_bytes(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        room: matrix_sdk::Room,
        room_id: String,
        bytes: Vec<u8>,
        filename: String,
        mime: mime::Mime,
        caption: Option<String>,
        info: Option<AttachmentInfo>,
        op_id: u64,
    ) -> Result<(), String> {
        let events = Arc::clone(&self.events);
        let lifecycle = self.lifecycle_gen.load(Ordering::SeqCst);
        let registry = Arc::clone(self);
        let lane = send_lane_key(&room_id, "");
        self.spawn_ordered(runtime, lane, async move {
            if !registry.lifecycle_current(lifecycle) {
                return;
            }
            let transaction_id = matrix_sdk::ruma::TransactionId::new();
            let allowed = crate::rooms::can_notify_room(&room).await;
            let mentions = caption_mentions(caption.as_deref().unwrap_or(""), allowed);
            let mut config = matrix_sdk::attachment::AttachmentConfig::new()
                .caption(caption_content(caption.as_deref().unwrap_or("")))
                .mentions(Some(mentions))
                .txn_id(transaction_id.clone());
            if let Some(info) = info {
                config = config.info(info);
            }
            let queue = room.send_queue();
            queue.set_enabled(true);
            let accepted = queue
                .send_attachment(filename, mime, bytes, config)
                .await
                .is_ok();
            if !registry.lifecycle_current(lifecycle) {
                return;
            }
            enqueue(
                &events,
                json!({
                    "type": "attachment_send_result",
                    "op_id": op_id,
                    "room_id": room_id,
                    "lifecycle": lifecycle,
                    "ok": accepted,
                    "accepted": accepted,
                    "transaction_id": if accepted { transaction_id.to_string() } else { String::new() },
                    "category": if accepted { "" } else { "rejected" },
                }),
            );
        });
        Ok(())
    }

    pub fn send_reply(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        room_id: String,
        in_reply_to: String,
        body: String,
        mention_user_ids: Vec<String>,
        spec: SendBodySpec,
    ) -> Result<(), String> {
        let Some((timeline, room_gen, lifecycle)) = self.timeline_for(&room_id) else {
            return Err("No live timeline is open for that room.".to_owned());
        };
        let reply_to = EventId::parse(&in_reply_to)
            .map_err(|_| "Invalid reply target event id.".to_owned())?;
        let registry = Arc::clone(self);
        let events = Arc::clone(&self.events);
        let lane = send_lane_key(&room_id, "");
        self.spawn_ordered(runtime, lane, async move {
            let content =
                outgoing_content_without_relation(&body, &spec, mention_user_ids);
            unwedge_send_queue(&timeline);
            // Never timed: see the thread reply path.
            if timeline.send_reply(content, reply_to).await.is_err()
                && registry.view_current(&room_id, room_gen, lifecycle)
            {
                enqueue(
                    &events,
                    json!({
                        "type": "timeline_send_failed",
                        "room_id": room_id,
                        "room_generation": room_gen,
                        "lifecycle": lifecycle,
                        "category": "rejected",
                    }),
                );
            }
        });
        Ok(())
    }

    /// Uploads MSC4193 spoiler media on its own task, then queues the event
    /// on the room's ordered lane; see `crate::spoiler`.
    pub fn send_spoiler_media(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        client: Client,
        room_id: String,
        request: crate::spoiler::SpoilerSend,
        upload_bytes: u64,
        op_id: u64,
    ) -> Result<(), String> {
        let room = RoomId::parse(&room_id)
            .ok()
            .and_then(|id| client.get_room(&id))
            .ok_or_else(|| "That room is not available.".to_owned())?;
        let events = Arc::clone(&self.events);
        let lifecycle = self.lifecycle_gen.load(Ordering::SeqCst);
        let registry = Arc::clone(self);
        let root = request
            .thread_root
            .as_ref()
            .map(ToString::to_string)
            .unwrap_or_default();
        let handle = runtime.handle().clone();
        runtime.spawn(async move {
            let report = {
                let events = Arc::clone(&events);
                let registry = Arc::clone(&registry);
                let room_id = room_id.clone();
                let root = root.clone();
                move |accepted: bool, transaction_id: Option<OwnedTransactionId>| {
                    if !registry.lifecycle_current(lifecycle) {
                        return;
                    }
                    let mut result = json!({
                        "type": "attachment_send_result",
                        "op_id": op_id,
                        "room_id": room_id,
                        "lifecycle": lifecycle,
                        "ok": accepted,
                        "accepted": accepted,
                        "transaction_id": transaction_id
                            .map(|txn| txn.to_string())
                            .unwrap_or_default(),
                        "category": if accepted { "" } else { "rejected" },
                    });
                    if !root.is_empty() {
                        result["thread_root_id"] = root.into();
                    }
                    enqueue(&events, result);
                }
            };
            let prepared = crate::spoiler::prepare_spoiler(
                &client, &room, request, &registry, upload_bytes,
            )
            .await;
            let content = match prepared {
                Ok(content) if registry.lifecycle_current(lifecycle) => content,
                _ => {
                    report(false, None);
                    return;
                }
            };
            let lane = send_lane_key(&room_id, &root);
            let lane_registry = Arc::clone(&registry);
            registry.spawn_ordered_on(&handle, lane, async move {
                let watcher = if root.is_empty() {
                    None
                } else {
                    bounded(watch_thread_send(&client, &room_id)).await.flatten()
                };
                let (accepted, transaction_id) =
                    if lane_registry.lifecycle_current(lifecycle) {
                        match crate::spoiler::queue_spoiler(&room, content).await {
                            Ok(transaction_id) => (true, transaction_id),
                            Err(_) => (false, None),
                        }
                    } else {
                        (false, None)
                    };
                if accepted && !root.is_empty() {
                    lane_registry.subscribe_after_thread_send(
                        client.clone(), &room_id, &root, watcher, lifecycle,
                    );
                }
                report(accepted, transaction_id);
            });
        });
        Ok(())
    }

    #[allow(clippy::too_many_arguments)]
    pub fn send_thread_attachment(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        client: Client,
        room_id: String,
        root_event_id: String,
        source: impl Into<OutgoingSource>,
        mime_str: String,
        caption: Option<String>,
        info: Option<AttachmentInfo>,
        thumbnail: Option<Thumbnail>,
        in_reply_to: Option<OwnedEventId>,
        op_id: u64,
    ) -> Result<(), String> {
        let mime: mime::Mime = mime_str
            .parse()
            .map_err(|_| "Unsupported attachment MIME type.".to_owned())?;
        let source: OutgoingSource = source.into();
        let events = Arc::clone(&self.events);
        let lifecycle = self.lifecycle_gen.load(Ordering::SeqCst);
        let registry = Arc::clone(self);
        let open_thread = self.thread_timeline_for(&room_id, &root_event_id);
        let lane = send_lane_key(&room_id, &root_event_id);
        self.spawn_ordered(runtime, lane, async move {
            let watcher = bounded(watch_thread_send(&client, &room_id))
                .await
                .flatten();
            let timeline = match open_thread {
                Some((timeline, _gen, _lc)) => Some(timeline),
                None => {
                    bounded(build_transient_thread_timeline(
                        &client, &room_id, &root_event_id,
                    ))
                    .await
                    .flatten()
                }
            };
            let room = RoomId::parse(&room_id)
                .ok()
                .and_then(|id| client.get_room(&id));
            let allowed = match room {
                Some(room) => crate::rooms::can_notify_room(&room).await,
                None => false,
            };
            let mentions = caption_mentions(caption.as_deref().unwrap_or(""), allowed);
            let transaction = if let Some(timeline) = timeline {
                let config =
                    attachment_config(info, thumbnail, caption, in_reply_to, mentions);
                source
                    .send_on(&timeline, &registry.attachment_reads, mime, config)
                    .await
            } else {
                None
            };
            let accepted = transaction.is_some();
            if accepted {
                registry.subscribe_after_thread_send(
                    client.clone(), &room_id, &root_event_id, watcher, lifecycle,
                );
            }
            if registry.lifecycle_current(lifecycle) {
                let transaction_id = transaction.map(|id| id.to_string()).unwrap_or_default();
                enqueue(
                    &events,
                    json!({
                        "type": "attachment_send_result",
                        "op_id": op_id,
                        "room_id": room_id,
                        "thread_root_id": root_event_id,
                        "lifecycle": lifecycle,
                        "ok": accepted,
                        "accepted": accepted,
                        "transaction_id": transaction_id,
                        "category": if accepted { "" } else { "rejected" },
                    }),
                );
            }
        });
        Ok(())
    }

    pub fn edit(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        room_id: String,
        thread_root_id: String,
        target_event_id: String,
        new_body: String,
        mention_user_ids: Vec<String>,
        spec: SendBodySpec,
    ) -> Result<(), String> {
        let in_thread = !thread_root_id.trim().is_empty();
        let resolved = if in_thread {
            self.thread_timeline_for(&room_id, &thread_root_id)
        } else {
            self.timeline_for(&room_id)
        };
        let Some((timeline, timeline_gen, lifecycle)) = resolved else {
            return Err(if in_thread {
                "No live timeline is open for that thread.".to_owned()
            } else {
                "No live timeline is open for that room.".to_owned()
            });
        };
        let event_id = EventId::parse(&target_event_id)
            .map_err(|_| "Invalid edit target event id.".to_owned())?;
        let context = if in_thread { None } else { self.context_timeline_for(&room_id) };
        let registry = Arc::clone(self);
        let events = Arc::clone(&self.events);
        let room_gen_for_report = self.room_gen.load(Ordering::SeqCst);
        runtime.spawn(async move {
            let timeline = timeline_holding(timeline, context, &event_id).await;
            let item_id = TimelineEventItemId::EventId(event_id);
            // ruma's make_replacement puts mentions in m.new_content and only newly
            // added ones at top level, so attach them before wrapping. ALWAYS, even
            // when empty: an edit without the key re-runs the legacy body rules
            // and pings everyone the text names a second time.
            let message =
                outgoing_content_without_relation(&new_body, &spec, mention_user_ids);
            let content = EditedContent::RoomMessage(message);
            unwedge_send_queue(&timeline);
            if timeline.edit(&item_id, content).await.is_err() {
                let current = if in_thread {
                    registry.thread_view_current(
                        &room_id, &thread_root_id, timeline_gen, lifecycle,
                    )
                } else {
                    registry.view_current(&room_id, timeline_gen, lifecycle)
                };
                if current {
                    enqueue(
                        &events,
                        json!({
                            "type": "timeline_send_failed",
                            "room_id": room_id,
                            "room_generation": room_gen_for_report,
                            "lifecycle": lifecycle,
                            "category": "edit_rejected",
                        }),
                    );
                }
            }
        });
        Ok(())
    }

    pub fn toggle_reaction(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        client: Client,
        room_id: String,
        thread_root_id: String,
        target_event_id: String,
        key: String,
    ) -> Result<(), String> {
        let open_room_timeline = self.timeline_for(&room_id);
        let in_thread = !thread_root_id.trim().is_empty();
        if !in_thread && open_room_timeline.is_none() {
            return Err("No live timeline is open for that room.".to_owned());
        }
        let open_thread = if in_thread {
            self.thread_timeline_for(&room_id, &thread_root_id)
        } else {
            None
        };
        let event_id = EventId::parse(&target_event_id)
            .map_err(|_| "Invalid reaction target event id.".to_owned())?;
        let lifecycle = self.lifecycle_gen.load(Ordering::SeqCst);
        let guard_key =
            format!("{lifecycle}\u{1f}{room_id}\u{1f}{target_event_id}\u{1f}{key}");
        if !self.begin_reaction(&guard_key) {
            return Ok(());
        }
        let registry = Arc::clone(self);
        let events = Arc::clone(&self.events);
        let thread_gen_for_report = open_thread.as_ref().map(|(_, g, _)| *g);
        let room_gen_for_report =
            open_room_timeline.as_ref().map(|(_, g, _)| *g).unwrap_or_else(
                || self.room_gen.load(Ordering::SeqCst));
        let room_timeline = open_room_timeline.map(|(t, _, _)| t);
        let context_timeline = if in_thread { None } else { self.context_timeline_for(&room_id) };
        let report_room_id = room_id.clone();
        let report_thread_root = thread_root_id.clone();
        runtime.spawn(async move {
            let item_id = TimelineEventItemId::EventId(event_id.clone());
            let send = tokio::spawn(async move {
                let timeline = if in_thread {
                    match open_thread {
                        Some((timeline, _, _)) => Some(timeline),
                        None => build_transient_thread_timeline(
                            &client, &room_id, &thread_root_id,
                        )
                        .await,
                    }
                } else {
                    // A jumped-to event is held only by the context timeline.
                    match (room_timeline, context_timeline) {
                        (Some(live), Some(context))
                            if live.item_by_event_id(&event_id).await.is_none() =>
                        {
                            Some(context)
                        }
                        (live, _) => live,
                    }
                };
                match timeline {
                    Some(timeline) => {
                        unwedge_send_queue(&timeline);
                        match timeline.toggle_reaction(&item_id, &key).await {
                            Ok(_) => true,
                            Err(matrix_sdk_ui::timeline::Error::FailedToToggleReaction) => {
                                true
                            }
                            Err(_) => false,
                        }
                    }
                    None => false,
                }
            });
            let outcome = tokio::time::timeout(
                std::time::Duration::from_secs(REACTION_GUARD_TIMEOUT_SECS),
                send,
            )
            .await;
            registry.end_reaction(&guard_key);
            if let Ok(Ok(false)) = outcome {
                let stale = if in_thread {
                    thread_gen_for_report.is_none_or(|generation| {
                        !registry.thread_view_current(
                            &report_room_id, &report_thread_root, generation, lifecycle,
                        )
                    })
                } else {
                    !registry.view_current(
                        &report_room_id, room_gen_for_report, lifecycle,
                    )
                };
                if !stale {
                    enqueue(
                        &events,
                        json!({
                            "type": if in_thread { "thread_send_failed" }
                                    else { "timeline_send_failed" },
                            "room_id": report_room_id,
                            "thread_root_id": report_thread_root,
                            "room_generation": room_gen_for_report,
                            "lifecycle": lifecycle,
                            "category": "reaction_rejected",
                        }),
                    );
                }
            }
        });
        Ok(())
    }

    fn subscribe_after_thread_send(
        self: &Arc<Self>,
        client: Client,
        room_id: &str,
        root_event_id: &str,
        watcher: Option<tokio::sync::broadcast::Receiver<RoomSendQueueUpdate>>,
        lifecycle: u64,
    ) {
        if !self.lifecycle_current(lifecycle) {
            return;
        }
        let Some(updates) = watcher else { return };
        let Ok(root) = EventId::parse(root_event_id) else { return };
        let Some(room) = RoomId::parse(room_id).ok().and_then(|id| client.get_room(&id))
        else {
            return;
        };
        let registry = Arc::clone(self);
        let task = tokio::spawn(async move {
            if !registry.lifecycle_current(lifecycle) {
                return;
            }
            let supported = client
                .unstable_features()
                .await
                .map(|features| server_supports_thread_subscriptions(&features))
                .unwrap_or(false);
            if !supported {
                return;
            }
            let Some(sent) = wait_for_thread_send(updates, &root).await else { return };
            if !registry.lifecycle_current(lifecycle) {
                return;
            }
            let _ = room.subscribe_thread_if_needed(&root, Some(sent)).await;
        });
        self.register_thread_auto_subscription(task.abort_handle(), lifecycle);
    }

    pub(crate) fn send_room_text_op(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        room: matrix_sdk::Room,
        room_id: String,
        body: String,
        op_id: u64,
    ) {
        let lifecycle = self.lifecycle_gen.load(Ordering::SeqCst);
        let registry = Arc::clone(self);
        let lane = send_lane_key(&room_id, "");
        // The lane orders the enqueue only; the wait for the answer runs apart.
        self.spawn_ordered(runtime, lane, async move {
            let content = AnyMessageLikeEventContent::RoomMessage(outgoing_content(
                &body,
                &SendBodySpec::default(),
                Vec::new(),
            ));
            let (updates, handle) = crate::sendrecovery::enqueue_watched(&room, content).await;
            registry.report_acked_send(
                Some(room), room_id, handle.map(Some), updates, op_id, lifecycle,
                true, std::time::Duration::from_secs(THREAD_SEND_WATCH_SECS),
            );
        });
    }

    /// The send queue took the content locally; the definitive result follows.
    fn report_admitted(&self, room_id: &str, op_id: u64, lifecycle: u64) {
        if !self.lifecycle_current(lifecycle) {
            return;
        }
        enqueue(
            &self.events,
            json!({
                "type": "acked_send_result", "lifecycle": lifecycle,
                "op_id": op_id, "room_id": room_id, "ok": true,
                "category": "queued",
            }),
        );
    }

    fn report_queued(
        &self,
        room_id: &str,
        op_id: u64,
        queued: bool,
        failure_category: &str,
        lifecycle: u64,
        transaction_id: &str,
    ) {
        if !self.lifecycle_current(lifecycle) {
            return;
        }
        enqueue(
            &self.events,
            json!({
                "type": "acked_send_result", "lifecycle": lifecycle,
                "op_id": op_id, "room_id": room_id, "ok": queued,
                "category": if queued { "" } else { failure_category },
                "transaction_id": transaction_id,
            }),
        );
    }

    /// `acked_send_result {op_id, room_id, ok, category}`; category `pending`
    /// means the request may still go out, so it must not be offered again.
    /// `withdraw_unanswered` keeps the text-send contract (withdraw or redact an
    /// unanswered request); the vote path observes and reports it uncertain.
    #[allow(clippy::too_many_arguments)]
    fn report_acked_send(
        self: &Arc<Self>,
        room: Option<matrix_sdk::Room>,
        room_id: String,
        queued: Option<Option<matrix_sdk::send_queue::SendHandle>>,
        updates: Option<tokio::sync::broadcast::Receiver<RoomSendQueueUpdate>>,
        op_id: u64,
        lifecycle: u64,
        withdraw_unanswered: bool,
        wait: std::time::Duration,
    ) {
        use crate::sendrecovery::Acked;
        let registry = Arc::clone(self);
        let events = Arc::clone(&self.events);
        let task = tokio::spawn(async move {
            let outcome = match (queued, updates, room) {
                (None, _, _) => Acked::Failed("rejected".to_owned()),
                (Some(Some(handle)), Some(updates), Some(room)) => {
                    if withdraw_unanswered {
                        crate::sendrecovery::settle_acked(
                            &room.send_queue(), updates, handle, wait,
                        )
                        .await
                    } else {
                        crate::sendrecovery::observe_acked(
                            &room.send_queue(), updates, handle, wait,
                        )
                        .await
                    }
                }
                (Some(Some(handle)), _, _) => {
                    if withdraw_unanswered {
                        crate::sendrecovery::abort_or_pending(handle).await
                    } else {
                        Acked::Pending
                    }
                }
                (Some(None), _, _) => Acked::Pending,
            };
            if !registry.lifecycle_current(lifecycle) {
                return;
            }
            let (ok, category) = match outcome {
                Acked::Sent => (true, ""),
                Acked::Failed(err) => (false, crate::rooms::classify_room_error(&err)),
                Acked::Pending => (false, "pending"),
            };
            enqueue(
                &events,
                json!({
                    "type": "acked_send_result", "lifecycle": lifecycle,
                    "op_id": op_id, "room_id": room_id, "ok": ok,
                    "category": category,
                }),
            );
        });
        self.register_thread_auto_subscription(task.abort_handle(), lifecycle);
    }

    fn register_thread_auto_subscription(
        &self,
        handle: tokio::task::AbortHandle,
        lifecycle: u64,
    ) -> bool {
        let Ok(mut guard) = self.thread_auto_subscriptions.lock() else {
            handle.abort();
            return false;
        };
        // Under the lock shutdown() drains with: either this sees the bumped
        // lifecycle, or the drain sees this handle. Only this handle is
        // aborted; a newer session's watchers in the list are its own.
        if !self.lifecycle_current(lifecycle) {
            handle.abort();
            return false;
        }
        guard.retain(|tracked| !tracked.is_finished());
        guard.push(handle);
        true
    }

    fn abort_thread_auto_subscriptions(&self) {
        if let Ok(mut guard) = self.thread_auto_subscriptions.lock() {
            for task in guard.drain(..) {
                task.abort();
            }
        }
    }

    fn begin_reaction(&self, key: &str) -> bool {
        match self.reaction_inflight.lock() {
            Ok(mut guard) => guard.insert(key.to_owned()),
            Err(_) => false,
        }
    }

    fn end_reaction(&self, key: &str) {
        if let Ok(mut guard) = self.reaction_inflight.lock() {
            guard.remove(key);
        }
    }

    pub fn redact(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        client: Client,
        room_id: String,
        target_event_id: String,
        reason: String,
        require_redact_other: bool,
    ) -> Result<(), String> {
        let room = crate::rooms::joined_room(&client, &room_id)?;
        let (room_gen, lifecycle) = match self.timeline_for(&room_id) {
            Some((_, gen, lc)) => (gen, lc),
            None => (
                self.room_gen.load(Ordering::SeqCst),
                self.lifecycle_gen.load(Ordering::SeqCst),
            ),
        };
        let event_id = EventId::parse(&target_event_id)
            .map_err(|_| "Invalid redaction target event id.".to_owned())?;
        let registry = Arc::clone(self);
        let events = Arc::clone(&self.events);
        runtime.spawn(async move {
            if require_redact_other && !own_can_redact_other(&room).await {
                if registry.lifecycle_current(lifecycle) {
                    enqueue(
                        &events,
                        redaction_finished_payload(
                            &room_id,
                            event_id.as_str(),
                            room_gen,
                            lifecycle,
                            Some("forbidden"),
                        ),
                    );
                }
                return;
            }
            let reason = if reason.is_empty() { None } else { Some(reason.as_str()) };
            let result = room.redact(&event_id, reason, None).await;
            if registry.lifecycle_current(lifecycle) {
                let category = result.as_ref().err().map(|err| {
                    redaction_error_category(err.client_api_error_kind(), &err.to_string())
                });
                let mut payload = redaction_finished_payload(
                    &room_id,
                    event_id.as_str(),
                    room_gen,
                    lifecycle,
                    category,
                );
                if let Some(ms) = result.as_ref().err().and_then(redaction_retry_after_ms) {
                    payload["retry_after_ms"] = ms.into();
                }
                enqueue(&events, payload);
            }
        });
        Ok(())
    }

    pub fn retry_send(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        room_id: String,
        transaction_id: String,
    ) -> Result<(), String> {
        let Some((timeline, room_gen, lifecycle)) = self.timeline_for(&room_id) else {
            return Err("No live timeline is open for that room.".to_owned());
        };
        let thread_timelines = self.thread_timelines_in_room(&room_id);
        let registry = Arc::clone(self);
        let events = Arc::clone(&self.events);
        runtime.spawn(async move {
            fn scan<'a, I: IntoIterator<Item = &'a Arc<TimelineItem>>>(
                items: I,
                txn: &str,
            ) -> Option<matrix_sdk::send_queue::SendHandle>
            where
                I::IntoIter: DoubleEndedIterator,
            {
                items.into_iter().rev().find_map(|item| {
                    let event = item.as_event()?;
                    if event.transaction_id().map(|t| t.to_string())
                        == Some(txn.to_owned())
                    {
                        event.local_echo_send_handle()
                    } else {
                        None
                    }
                })
            }
            let mut handle = scan(&timeline.items().await, &transaction_id);
            if handle.is_none() {
                for thread in &thread_timelines {
                    handle = scan(&thread.items().await, &transaction_id);
                    if handle.is_some() {
                        break;
                    }
                }
            }
            let Some(handle) = handle else {
                if registry.view_current(&room_id, room_gen, lifecycle) {
                    enqueue(
                        &events,
                        json!({
                            "type": "timeline_send_failed",
                            "room_id": room_id,
                            "room_generation": room_gen,
                            "lifecycle": lifecycle,
                            "category": "retry_target_missing",
                        }),
                    );
                }
                return;
            };
            unwedge_send_queue(&timeline);
            let _ = handle.unwedge().await;
        });
        Ok(())
    }

    pub fn cancel_send(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        room_id: String,
        transaction_id: String,
    ) -> Result<(), String> {
        let Some((timeline, room_gen, lifecycle)) = self.timeline_for(&room_id) else {
            return Err("No live timeline is open for that room.".to_owned());
        };
        let thread_timelines = self.thread_timelines_in_room(&room_id);
        let registry = Arc::clone(self);
        let events = Arc::clone(&self.events);
        runtime.spawn(async move {
            fn scan<'a, I: IntoIterator<Item = &'a Arc<TimelineItem>>>(
                items: I,
                txn: &str,
            ) -> Option<EventTimelineItem>
            where
                I::IntoIter: DoubleEndedIterator,
            {
                items.into_iter().rev().find_map(|item| {
                    let event = item.as_event()?;
                    (event.transaction_id().map(|t| t.as_str()) == Some(txn))
                        .then(|| event.clone())
                })
            }
            async fn find(
                timeline: &Timeline,
                threads: &[Arc<Timeline>],
                txn: &str,
            ) -> Option<EventTimelineItem> {
                if let Some(item) = scan(&timeline.items().await, txn) {
                    return Some(item);
                }
                for thread in threads {
                    if let Some(item) = scan(&thread.items().await, txn) {
                        return Some(item);
                    }
                }
                None
            }
            let target = find(&timeline, &thread_timelines, &transaction_id).await;
            let outcome = match target.as_ref().and_then(|item| item.local_echo_send_handle()) {
                None => None,
                Some(handle) => {
                    let txn = matrix_sdk::ruma::OwnedTransactionId::from(transaction_id.clone());
                    Some(
                        crate::sendrecovery::cancel_unsent(
                            timeline.room(),
                            handle,
                            &txn,
                            crate::sendrecovery::CANCEL_IN_FLIGHT_WAIT,
                        )
                        .await,
                    )
                }
            };
            let mut event_id = None;
            let category = match outcome {
                None => Some("cancel_target_missing"),
                Some(crate::sendrecovery::CancelOutcome::Aborted) => None,
                Some(crate::sendrecovery::CancelOutcome::Failed) => Some("cancel_failed"),
                Some(crate::sendrecovery::CancelOutcome::TooLate(sent)) => {
                    event_id = match sent {
                        Some(id) => Some(id.to_string()),
                        None => find(&timeline, &thread_timelines, &transaction_id)
                            .await
                            .or(target)
                            .and_then(|item| item.event_id().map(|id| id.to_string())),
                    };
                    Some(if event_id.is_some() {
                        "cancel_too_late"
                    } else {
                        "cancel_unknown_outcome"
                    })
                }
            };
            if let Some(category) = category {
                if registry.view_current(&room_id, room_gen, lifecycle) {
                    enqueue(
                        &events,
                        json!({
                            "type": "timeline_send_failed",
                            "room_id": room_id,
                            "room_generation": room_gen,
                            "lifecycle": lifecycle,
                            "category": category,
                            "transaction_id": transaction_id,
                            "event_id": event_id,
                        }),
                    );
                }
            }
        });
        Ok(())
    }

    pub fn retry_visible_decryption(
        self: &Arc<Self>,
        runtime: &tokio::runtime::Runtime,
        client: Client,
        room_id: String,
    ) -> Result<(), String> {
        let Some((timeline, room_gen, lifecycle)) = self.timeline_for(&room_id) else {
            return Err("No live timeline is open for that room.".to_owned());
        };
        let thread_timelines = self.thread_timelines_in_room(&room_id);
        let context_timeline = self.context_timeline_for(&room_id);
        let epoch = self.backup_epoch();
        let registry = Arc::clone(self);
        let events = Arc::clone(&self.events);
        runtime.spawn(async move {
            let mut session_ids = utd_session_ids(&timeline).await;
            for thread in &thread_timelines {
                for id in utd_session_ids(thread).await {
                    if !session_ids.contains(&id) {
                        session_ids.push(id);
                    }
                }
            }
            if let Some(context) = &context_timeline {
                for id in utd_session_ids(context).await {
                    if !session_ids.contains(&id) {
                        session_ids.push(id);
                    }
                }
            }
            if session_ids.is_empty() {
                return;
            }
            enqueue(
                &events,
                json!({
                    "type": "timeline_retry_decryption",
                    "room_id": room_id,
                    "room_generation": room_gen,
                    "lifecycle": lifecycle,
                    "state": "started",
                    "sessions": session_ids.len(),
                }),
            );
            let backups = client.encryption().backups();
            if backups.are_enabled().await {
                if let Ok(room_ref) = RoomId::parse(&room_id) {
                    for session_id in &session_ids {
                        if !registry.view_current(&room_id, room_gen, lifecycle)
                            || registry.backup_epoch() != epoch
                        {
                            break;
                        }
                        let key = format!("{room_id}\u{1f}{session_id}");
                        if !registry.mark_backup_attempt_in(
                            epoch, &key, std::time::Instant::now(),
                        ) {
                            continue;
                        }
                        let _ = backups
                            .download_room_key(&room_ref, session_id)
                            .await;
                    }
                }
            }
            timeline.retry_decryption(session_ids.iter().cloned()).await;
            for thread in &thread_timelines {
                thread.retry_decryption(session_ids.iter().cloned()).await;
            }
            if let Some(context) = &context_timeline {
                context.retry_decryption(session_ids.iter().cloned()).await;
            }
            if !registry.view_current(&room_id, room_gen, lifecycle) {
                return;
            }
            enqueue(
                &events,
                json!({
                    "type": "timeline_retry_decryption",
                    "room_id": room_id,
                    "room_generation": room_gen,
                    "lifecycle": lifecycle,
                    "state": "done",
                    "sessions": session_ids.len(),
                }),
            );
        });
        Ok(())
    }

    pub async fn retry_decryption_after_import(
        &self,
        client: &Client,
        sessions_by_room: &[(String, Vec<String>)],
    ) {
        let context = {
            let guard = self.active_context.lock().ok();
            guard.and_then(|g| {
                g.as_ref().and_then(|ctx| {
                    Some((ctx.timeline.clone()?, ctx.room_id.clone()))
                })
            })
        };
        if let Some((context_timeline, context_room)) = context {
            let wanted = sessions_for_room(sessions_by_room, &context_room);
            if !wanted.is_empty() {
                context_timeline.retry_decryption(wanted.iter().cloned()).await;
            }
        }

        let lifecycle = self.lifecycle_gen.load(Ordering::SeqCst);
        let views: Vec<(String, u64, Arc<Timeline>)> = {
            let Ok(guard) = self.views.lock() else { return };
            guard
                .values()
                .filter_map(|view| {
                    Some((view.room_id.clone(), view.room_gen, view.timeline.clone()?))
                })
                .collect()
        };
        for (room_id, room_gen, timeline) in views {
            let session_ids = sessions_for_room(sessions_by_room, &room_id);
            if session_ids.is_empty() {
                continue;
            }
            enqueue(
                &self.events,
                json!({
                    "type": "timeline_retry_decryption",
                    "room_id": room_id,
                    "room_generation": room_gen,
                    "lifecycle": lifecycle,
                    "state": "started",
                    "sessions": session_ids.len(),
                }),
            );
            timeline.retry_decryption(session_ids.iter().cloned()).await;
            if !self.view_current(&room_id, room_gen, lifecycle) {
                continue;
            }
            enqueue(
                &self.events,
                json!({
                    "type": "timeline_retry_decryption",
                    "room_id": room_id,
                    "room_generation": room_gen,
                    "lifecycle": lifecycle,
                    "state": "done",
                    "sessions": session_ids.len(),
                }),
            );
        }

        let threads: Vec<(String, Arc<Timeline>)> = {
            let Ok(guard) = self.thread_views.lock() else { return };
            guard
                .values()
                .filter_map(|thread| {
                    Some((thread.room_id.clone(), thread.timeline.clone()?))
                })
                .collect()
        };
        for (room_id, timeline) in threads {
            let session_ids = sessions_for_room(sessions_by_room, &room_id);
            if !session_ids.is_empty() {
                timeline.retry_decryption(session_ids.iter().cloned()).await;
            }
        }

        let open_rooms: HashSet<String> = {
            let Ok(guard) = self.views.lock() else { return };
            guard.keys().cloned().collect()
        };
        for (room_id, session_ids) in sessions_by_room {
            if session_ids.is_empty()
                || open_rooms.contains(room_id)
                || self.background_profile.load(Ordering::Relaxed)
            {
                continue;
            }
            let Ok(room_ref) = RoomId::parse(room_id) else { continue };
            let Some(room) = client.get_room(&room_ref) else { continue };
            if !cache_has_fresh_encrypted_candidate(&room).await {
                continue;
            }
            let Ok(timeline) = lightning_timeline_builder(&room)
                .with_focus(TimelineFocus::Live { hide_threaded_events: true })
                .build()
                .await
            else {
                continue;
            };
            let mut items = timeline.items().await;
            let mut attempts = 0;
            while items.is_empty() && attempts < 20 {
                tokio::time::sleep(std::time::Duration::from_millis(25)).await;
                items = timeline.items().await;
                attempts += 1;
            }
            timeline.retry_decryption(session_ids.iter().cloned()).await;
            if !self.lifecycle_current(lifecycle) {
                continue;
            }
            items = timeline.items().await;
            let mut attempts = 0;
            while attempts < 20
                && items.iter().any(|item| {
                    item.as_event()
                        .is_some_and(|event| event.content().is_unable_to_decrypt())
                })
            {
                tokio::time::sleep(std::time::Duration::from_millis(25)).await;
                timeline.retry_decryption(session_ids.iter().cloned()).await;
                items = timeline.items().await;
                attempts += 1;
            }
            let ended = if items.iter().any(|item| {
                item.as_event()
                    .is_some_and(|event| matches!(event.content(), TimelineItemContent::CallInvite))
            }) {
                ended_call_ids_in_cache(&room).await
            } else {
                HashSet::new()
            };
            if !self.lifecycle_current(lifecycle) {
                continue;
            }
            let emitted_remote = emit_late_call_invites(
                &self.events, self, room_id, lifecycle, items.iter(), &ended,
            );
            if emitted_remote {
                self.rescue_late_call_room(&room_ref);
            }
        }
    }
}

pub(crate) fn sessions_for_room<'a>(
    sessions_by_room: &'a [(String, Vec<String>)],
    room_id: &str,
) -> &'a [String] {
    sessions_by_room
        .iter()
        .find(|(room, _)| room == room_id)
        .map(|(_, ids)| ids.as_slice())
        .unwrap_or(&[])
}

const SHRINK_WAIT_BUDGET_MS: u64 = 600;
const SHRINK_POLL_STEP_MS: u64 = 60;

async fn await_event_cache_shrink(
    room: &matrix_sdk::Room,
    previous_task: Option<tokio::task::JoinHandle<()>>,
) -> Option<(usize, bool)> {
    let (cache, _drop_handles) = crate::sdk_room_cache(&room).await.ok()?;
    let before = cache.events().await.ok()?.len();
    if before == 0 {
        return None;
    }
    if let Some(task) = previous_task {
        let _ = tokio::time::timeout(
            std::time::Duration::from_millis(SHRINK_WAIT_BUDGET_MS),
            task,
        )
        .await;
    }
    if let Ok(events) = cache.events().await {
        if events.len() < before {
            return Some((before, true));
        }
    }
    let steps = SHRINK_WAIT_BUDGET_MS / SHRINK_POLL_STEP_MS;
    for _ in 0..steps {
        tokio::time::sleep(std::time::Duration::from_millis(SHRINK_POLL_STEP_MS))
            .await;
        let Ok(events) = cache.events().await else { return Some((before, false)) };
        if events.len() < before {
            return Some((before, true));
        }
    }
    Some((before, false))
}

const HOLE_CHECK_PAGES: u32 = 3;
const HOLE_CHECK_PAGE_SIZE: u32 = 50;
const HOLE_REFILL_ATTEMPTS: u32 = 24;

/// A shown window with a hole in it: the server lists a filter-shown event
/// between two shown items that the event cache does not hold at all.
async fn timeline_has_hole(room: &matrix_sdk::Room, shown: &[String]) -> bool {
    use std::future::IntoFuture as _;
    if shown.len() < 2 {
        return false;
    }
    let Some(oldest) = shown.first() else { return false };
    let shown_set: HashSet<String> = shown.iter().cloned().collect();
    let rules = room.clone_info().room_version_rules_or_default();
    let mut newest_first: Vec<crate::missingtrace::ServerEvent> = Vec::new();
    let mut from: Option<String> = None;
    let mut reached_oldest = false;
    for _ in 0..HOLE_CHECK_PAGES {
        let mut request = matrix_sdk::ruma::api::client::message::get_message_events::v3::Request::backward(room.room_id().to_owned());
        request.from = from.clone();
        request.limit = HOLE_CHECK_PAGE_SIZE.into();
        let send = room
            .client()
            .send(request)
            .with_request_config(
                matrix_sdk::config::RequestConfig::new()
                    .disable_retry()
                    .timeout(std::time::Duration::from_secs(10)),
            )
            .into_future();
        let Ok(response) = tokio::time::timeout(std::time::Duration::from_secs(10), send).await else {
            return false;
        };
        let Ok(response) = response else { return false };
        for raw in &response.chunk {
            if let Some(event) = crate::missingtrace::event_from_json(raw.json(), &rules) {
                if &event.event_id == oldest {
                    reached_oldest = true;
                }
                newest_first.push(event);
            }
        }
        match response.end {
            Some(end) if !reached_oldest && !response.chunk.is_empty() => from = Some(end),
            _ => break,
        }
    }
    let Ok((cache, _handles)) = crate::sdk_room_cache(room).await else { return false };
    for index in crate::missingtrace::sandwiched_missing(&newest_first, &shown_set) {
        let server = &newest_first[index];
        if crate::missingtrace::classify(server, None)
            != crate::missingtrace::Missing::NotInRoomChunk
        {
            continue;
        }
        let Ok(id) = EventId::parse(&server.event_id) else { continue };
        if cache.find_event(&id).await.ok().flatten().is_none() {
            return true;
        }
    }
    false
}

/// Heal a holed cache by clearing the room and back-paginating a continuous
/// window back from the server, until the oldest previously shown event is
/// back in the timeline (or its start is reached).
async fn heal_open_room_hole(
    registry: Arc<TimelineRegistry>,
    room: matrix_sdk::Room,
    room_id: String,
    room_gen: u64,
    lifecycle: u64,
    timeline: Arc<Timeline>,
    shown_oldest: String,
    events: EventQueue,
) {
    let current = || registry.view_current(&room_id, room_gen, lifecycle);
    if !current() {
        return;
    }
    let client = room.client();
    let Some(cache) = client.event_cache() else { return };
    if cache.clear_room(room.room_id()).await.is_err() {
        return;
    }
    enqueue(&events, json!({
        "type": "rust_trace",
        "line": format!(
            "timeline-trace room={} hole healed by refetch",
            crate::redact_matrix_id(&room_id)
        ),
    }));
    for _ in 0..HOLE_REFILL_ATTEMPTS {
        if !current() {
            return;
        }
        match timeline.paginate_backwards(PAGINATION_BATCH).await {
            Ok(true) => break,
            Ok(false) => {}
            Err(_) => return,
        }
        let items = timeline.items().await;
        if items.iter().any(|item| {
            item.as_event()
                .and_then(|event| event.event_id())
                .map(|id| id.to_string())
                == Some(shown_oldest.clone())
        }) {
            break;
        }
    }
}

fn ended_call_ids_in_items(items: &[&Arc<TimelineItem>]) -> HashSet<String> {
    let mut ended = HashSet::new();
    for item in items {
        let Some(event) = item.as_event() else { continue };
        let Some(raw) = event.original_json() else { continue };
        let Ok(value) = raw.deserialize_as::<serde_json::Value>() else { continue };
        let kind = value.get("type").and_then(|value| value.as_str()).unwrap_or_default();
        if kind == "m.call.hangup" || kind == "m.call.reject" {
            if let Some(call_id) = value
                .pointer("/content/call_id")
                .and_then(|value| value.as_str())
            {
                ended.insert(call_id.to_owned());
            }
        }
    }
    ended
}

async fn cache_has_fresh_encrypted_candidate(room: &matrix_sdk::Room) -> bool {
    let Ok((cache, _drop_handles)) = crate::sdk_room_cache(room).await else {
        return false;
    };
    let Ok(events) = cache.events().await else { return false };
    let now = u64::from(
        matrix_sdk::ruma::MilliSecondsSinceUnixEpoch::now().get(),
    );
    events.iter().rev().take(100).any(|event| {
        let raw = event.raw();
        raw.get_field::<String>("type").ok().flatten().as_deref()
            == Some("m.room.encrypted")
            && raw
                .get_field::<u64>("origin_server_ts")
                .ok()
                .flatten()
                .is_some_and(|ts| {
                    now.saturating_sub(ts) <= crate::calls::MAX_INVITE_LIFETIME_MS
                })
    })
}

/// Hangups and rejects never become timeline items by default; the cache holds them.
async fn ended_call_ids_in_cache(room: &matrix_sdk::Room) -> HashSet<String> {
    let mut ended = HashSet::new();
    let Ok((cache, _drop_handles)) = crate::sdk_room_cache(room).await else {
        return ended;
    };
    let Ok(events) = cache.events().await else { return ended };
    for event in events.iter().rev().take(100) {
        let raw = event.raw();
        let kind = raw.get_field::<String>("type").ok().flatten().unwrap_or_default();
        if kind == "m.call.hangup" || kind == "m.call.reject" {
            if let Some(content) =
                raw.get_field::<serde_json::Value>("content").ok().flatten()
            {
                if let Some(call_id) =
                    content.get("call_id").and_then(|value| value.as_str())
                {
                    ended.insert(call_id.to_owned());
                }
            }
        }
    }
    ended
}

/// Sync handlers never see an invite undecryptable at sync time; C++ dedups repeats.
fn emit_late_call_invites<'a>(
    events: &EventQueue,
    registry: &TimelineRegistry,
    room_id: &str,
    lifecycle: u64,
    items: impl IntoIterator<Item = &'a Arc<TimelineItem>>,
    ended_call_ids: &HashSet<String>,
) -> bool {
    let items: Vec<&Arc<TimelineItem>> = items.into_iter().collect();
    let mut ended = ended_call_ids.clone();
    ended.extend(ended_call_ids_in_items(&items));
    let capable = registry.call_media_capable();
    let mut emitted_remote = false;
    for item in items {
        let Some(event) = item.as_event() else { continue };
        if !matches!(event.content(), TimelineItemContent::CallInvite) {
            continue;
        }
        if !crate::calls::is_fresh(event.timestamp()) {
            continue;
        }
        let Some(event_id) = event.event_id() else { continue };
        let Some(raw) = event.original_json() else { continue };
        let Ok(value) = raw.deserialize_as::<serde_json::Value>() else { continue };
        if value.get("type").and_then(|value| value.as_str()) != Some("m.call.invite") {
            continue;
        }
        let Some(content) = value.get("content") else { continue };
        let own = event.is_own();
        if let Some(payload) = crate::calls::invite_payload_from_content(
            content,
            room_id,
            event_id.as_str(),
            event.sender().as_str(),
            own,
            u64::from(event.timestamp().get()),
            lifecycle,
            &capable,
        ) {
            let already_ended = payload["call_id"]
                .as_str()
                .is_some_and(|call_id| ended.contains(call_id));
            if already_ended {
                continue;
            }
            emitted_remote |= !own;
            enqueue(events, payload);
        }
    }
    emitted_remote
}

#[cfg(test)]
mod late_call_invite_tests {
    use super::{
        cache_has_fresh_encrypted_candidate, emit_late_call_invites,
        ended_call_ids_in_cache, lightning_event_filter, TimelineRegistry,
    };
    use matrix_sdk::ruma::api::client::sync::sync_events::msc4186 as v5;
    use matrix_sdk::ruma::events::{AnyMessageLikeEventContent, AnySyncTimelineEvent};
    use matrix_sdk::ruma::{room_id, RoomId};
    use matrix_sdk::ruma::serde::Raw;
    use matrix_sdk::test_utils::mocks::MatrixMockServer;
    use matrix_sdk::Client;
    use matrix_sdk_base::crypto::olm::InboundGroupSession;
    use matrix_sdk_base::RequestedRequiredStates;
    use matrix_sdk_ui::timeline::{TimelineBuilder, TimelineFocus, TimelineItemContent};
    use serde_json::{json, Value};
    use std::collections::{HashSet, VecDeque};
    use std::sync::{atomic::AtomicBool, Arc, Mutex};
    use std::time::{Duration, Instant};

    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn a_late_decrypted_timeline_invite_replays_its_sync_payload() {
        let server = MatrixMockServer::new().await;
        let client = server.client_builder().build().await;
        let room_id = room_id!("!lateinvite:localhost");
        let now = u64::from(matrix_sdk::ruma::MilliSecondsSinceUnixEpoch::now().get());
        let invite = |id: &str, ts: u64, call_id: &str| -> Raw<AnySyncTimelineEvent> {
            Raw::from_json_string(json!({
                "type": "m.call.invite",
                "event_id": id,
                "sender": "@alice:localhost",
                "origin_server_ts": ts,
                "content": {
                    "call_id": call_id,
                    "party_id": "party-1",
                    "lifetime": 120_000,
                    "version": "1",
                    "offer": { "type": "offer", "sdp": "v=0\r\nm=audio 9 UDP\r\n" }
                }
            }).to_string()).unwrap()
        };
        let mut response = v5::Response::new("pos-1".to_owned());
        let mut entry = v5::response::Room::default();
        entry.timeline = vec![
            invite("$stale:localhost", now - 3_600_000, "stale-call"),
            invite("$fresh:localhost", now, "fresh-call"),
        ];
        response.rooms.insert(room_id.to_owned(), entry);
        client
            .process_sliding_sync_test_helper(&response, &RequestedRequiredStates::default())
            .await
            .expect("sync processed");

        let room = client.get_room(room_id).expect("room known");
        let timeline = TimelineBuilder::new(&room)
            .event_filter(lightning_event_filter)
            .with_focus(TimelineFocus::Live { hide_threaded_events: true })
            .build()
            .await
            .expect("timeline");

        let deadline = Instant::now() + Duration::from_secs(10);
        let items = loop {
            let items = timeline.items().await;
            if items.iter().any(|item| {
                item.as_event().is_some_and(|event| {
                    matches!(event.content(), TimelineItemContent::CallInvite)
                        && event.event_id()
                            .is_some_and(|id| id.as_str() == "$fresh:localhost")
                })
            }) {
                break items;
            }
            assert!(
                Instant::now() < deadline,
                "the fresh invite never reached the timeline"
            );
            tokio::time::sleep(Duration::from_millis(50)).await;
        };

        let events: Arc<Mutex<VecDeque<String>>> = Arc::new(Mutex::new(VecDeque::new()));
        let registry = TimelineRegistry::new(Arc::clone(&events));
        registry.set_call_media_capable(Arc::new(AtomicBool::new(true)));
        let emitted_remote = emit_late_call_invites(
            &events, &registry, room_id.as_str(), 3, items.iter(),
            &std::collections::HashSet::new(),
        );
        assert!(emitted_remote, "a fresh remote invite must replay");

        let queued: Vec<serde_json::Value> = events
            .lock()
            .unwrap()
            .iter()
            .map(|raw| serde_json::from_str(raw).expect("queued JSON"))
            .collect();
        assert_eq!(queued.len(), 1, "only the fresh invite replays: {queued:?}");
        assert_eq!(queued[0]["type"], json!("call_invite"));
        assert_eq!(queued[0]["call_id"], json!("fresh-call"));
        assert_eq!(queued[0]["party_id"], json!("party-1"));
        assert_eq!(queued[0]["sender"], json!("@alice:localhost"));
        assert_eq!(queued[0]["event_id"], json!("$fresh:localhost"));
        assert_eq!(queued[0]["lifecycle"], json!(3));
        assert_eq!(queued[0]["offer_type"], json!("offer"));
        assert_eq!(queued[0]["offer_sdp"], json!("v=0\r\nm=audio 9 UDP"));
        assert_eq!(queued[0]["has_offer"], json!(true));
    }

    async fn alice_invites(
        room: &RoomId,
        specs: &[(&str, u64, &str)],
    ) -> (Vec<Value>, String, InboundGroupSession) {
        use matrix_sdk::ruma::{OwnedDeviceId, OwnedUserId};
        use matrix_sdk_base::crypto::Account;
        let alice = OwnedUserId::try_from("@alice:localhost").unwrap();
        let account =
            Account::with_device_id(&alice, &OwnedDeviceId::from("ALICEDEVICE"));
        let (outbound, inbound) =
            account.create_group_session_pair_with_defaults(room).await;
        let session_id = outbound.session_id().to_owned();
        let mut wires = Vec::new();
        for (event_id, ts, call_id) in specs {
            let content = Raw::<AnyMessageLikeEventContent>::from_json_string(
                json!({
                    "call_id": call_id,
                    "party_id": "party-1",
                    "lifetime": 120_000,
                    "version": "1",
                    "offer": { "type": "offer", "sdp": "v=0\r\nm=audio 9 UDP\r\n" },
                })
                .to_string(),
            )
            .unwrap();
            let encrypted = outbound.encrypt("m.call.invite", &content).await;
            wires.push(json!({
                "event_id": event_id,
                "origin_server_ts": ts,
                "sender": "@alice:localhost",
                "type": "m.room.encrypted",
                "content": serde_json::from_str::<Value>(
                    encrypted.content.json().get()
                )
                .expect("ciphertext json"),
            }));
        }
        (wires, session_id, inbound)
    }

    async fn import_inbound(client: &Client, inbound: InboundGroupSession) {
        use matrix_sdk_base::crypto::store::types::Changes;
        use matrix_sdk_base::crypto::store::CryptoStore;
        let guard = client.olm_machine_for_testing().await;
        let machine = guard.as_ref().expect("olm machine");
        machine
            .store()
            .save_changes(Changes {
                inbound_group_sessions: vec![inbound],
                ..Default::default()
            })
            .await
            .expect("store inbound session");
    }

    async fn sync_wires(client: &Client, room_id: &RoomId, wires: Vec<Value>, pos: &str) {
        let ids: Vec<String> = wires
            .iter()
            .map(|wire| wire["event_id"].as_str().unwrap().to_owned())
            .collect();
        let mut response = v5::Response::new(pos.to_owned());
        let mut entry = v5::response::Room::default();
        entry.timeline = wires
            .into_iter()
            .map(|wire| Raw::from_json_string(wire.to_string()).unwrap())
            .collect();
        response.rooms.insert(room_id.to_owned(), entry);
        client
            .process_sliding_sync_test_helper(
                &response,
                &RequestedRequiredStates::default(),
            )
            .await
            .expect("sync processed");
        let room = client.get_room(room_id).expect("room known");
        let (cache, _handles) = crate::sdk_room_cache(&room).await.expect("room cache");
        let deadline = Instant::now() + Duration::from_secs(10);
        for id in ids {
            let parsed = matrix_sdk::ruma::EventId::parse(&id).unwrap();
            while cache.find_event(&parsed).await.unwrap().is_none() {
                assert!(
                    Instant::now() < deadline,
                    "{id} never reached the event cache"
                );
                tokio::time::sleep(Duration::from_millis(20)).await;
            }
        }
    }

    fn queued_call_invites(events: &Arc<Mutex<VecDeque<String>>>) -> Vec<Value> {
        events
            .lock()
            .unwrap()
            .iter()
            .filter_map(|raw| {
                let value: Value = serde_json::from_str(raw).ok()?;
                (value["type"] == json!("call_invite")).then_some(value)
            })
            .collect()
    }

    async fn wait_for_call_invite(events: &Arc<Mutex<VecDeque<String>>>) -> Value {
        let deadline = Instant::now() + Duration::from_secs(10);
        loop {
            if let Some(first) = queued_call_invites(events).into_iter().next() {
                return first;
            }
            assert!(Instant::now() < deadline, "no call_invite enqueued");
            tokio::time::sleep(Duration::from_millis(25)).await;
        }
    }

    async fn wait_for_queue_text(
        events: &Arc<Mutex<VecDeque<String>>>,
        needle: &str,
    ) {
        let deadline = Instant::now() + Duration::from_secs(10);
        loop {
            if events.lock().unwrap().iter().any(|raw| raw.contains(needle)) {
                return;
            }
            assert!(Instant::now() < deadline, "{needle} never enqueued");
            tokio::time::sleep(Duration::from_millis(25)).await;
        }
    }

    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn a_late_decrypted_invite_skips_when_the_snapshot_already_hung_up() {
        let server = MatrixMockServer::new().await;
        let client = server.client_builder().build().await;
        let room_id = room_id!("!lateinvite:localhost");
        let now = u64::from(matrix_sdk::ruma::MilliSecondsSinceUnixEpoch::now().get());
        let invite = |id: &str, ts: u64, call_id: &str| -> Raw<AnySyncTimelineEvent> {
            Raw::from_json_string(json!({
                "type": "m.call.invite",
                "event_id": id,
                "sender": "@alice:localhost",
                "origin_server_ts": ts,
                "content": {
                    "call_id": call_id,
                    "party_id": "party-1",
                    "lifetime": 120_000,
                    "version": "1",
                    "offer": { "type": "offer", "sdp": "v=0\r\nm=audio 9 UDP\r\n" }
                }
            }).to_string()).unwrap()
        };
        let hangup = Raw::from_json_string(json!({
            "type": "m.call.hangup",
            "event_id": "$hangup:localhost",
            "sender": "@alice:localhost",
            "origin_server_ts": now,
            "content": { "call_id": "fresh-call", "version": "1", "party_id": "party-1" },
        }).to_string()).unwrap();
        let mut response = v5::Response::new("pos-1".to_owned());
        let mut entry = v5::response::Room::default();
        entry.timeline = vec![invite("$fresh:localhost", now, "fresh-call"), hangup];
        response.rooms.insert(room_id.to_owned(), entry);
        client
            .process_sliding_sync_test_helper(
                &response,
                &RequestedRequiredStates::default(),
            )
            .await
            .expect("sync processed");

        let room = client.get_room(room_id).expect("room known");
        let timeline = TimelineBuilder::new(&room)
            .event_filter(lightning_event_filter)
            .with_focus(TimelineFocus::Live { hide_threaded_events: true })
            .build()
            .await
            .expect("timeline");
        let deadline = Instant::now() + Duration::from_secs(10);
        let items = loop {
            let items = timeline.items().await;
            if items.iter().any(|item| {
                item.as_event().is_some_and(|event| {
                    matches!(event.content(), TimelineItemContent::CallInvite)
                })
            }) {
                break items;
            }
            assert!(
                Instant::now() < deadline,
                "the invite never reached the timeline"
            );
            tokio::time::sleep(Duration::from_millis(50)).await;
        };

        let ended = ended_call_ids_in_cache(&room).await;
        assert!(
            ended.contains("fresh-call"),
            "the hangup is in the cache: {ended:?}"
        );
        let events: Arc<Mutex<VecDeque<String>>> = Arc::new(Mutex::new(VecDeque::new()));
        let registry = TimelineRegistry::new(Arc::clone(&events));
        registry.set_call_media_capable(Arc::new(AtomicBool::new(true)));
        let emitted = emit_late_call_invites(
            &events, &registry, room_id.as_str(), 3, items.iter(), &ended,
        );
        assert!(!emitted, "an already-ended invite must not ring");
        assert!(queued_call_invites(&events).is_empty());
    }

    #[test]
    fn a_late_decrypted_invite_rings_from_the_open_timeline_diff() {
        let runtime = tokio::runtime::Builder::new_multi_thread()
            .worker_threads(2)
            .enable_all()
            .build()
            .expect("runtime");
        let registry = runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = server.client_builder().build().await;
            client
                .encryption()
                .wait_for_e2ee_initialization_tasks()
                .await;
            let room_id = room_id!("!lateinvite:localhost");
            let now =
                u64::from(matrix_sdk::ruma::MilliSecondsSinceUnixEpoch::now().get());
            let (wires, session_id, inbound) =
                alice_invites(room_id, &[("$late:localhost", now, "fresh-call")]).await;
            let encryption = server.mock_room_state_encryption();
            let _scope = encryption.encrypted().mount_as_scoped().await;
            server.sync_joined_room(&client, room_id).await;
            sync_wires(&client, room_id, wires, "pos-1").await;

            let events: Arc<Mutex<VecDeque<String>>> =
                Arc::new(Mutex::new(VecDeque::new()));
            let registry = Arc::new(TimelineRegistry::new(Arc::clone(&events)));
            registry.set_call_media_capable(Arc::new(AtomicBool::new(true)));
            registry
                .open_room_view(&runtime, client.clone(), room_id.to_string())
                .expect("open view");
            wait_for_queue_text(&events, "\"type\":\"timeline_reset\"").await;
            assert!(
                queued_call_invites(&events).is_empty(),
                "undecryptable at open: no ring"
            );

            registry
                .retry_decryption_after_import(
                    &client,
                    &[(room_id.to_string(), vec!["WRONG_SESSION".to_owned()])],
                )
                .await;
            tokio::time::sleep(Duration::from_millis(400)).await;
            assert!(
                queued_call_invites(&events).is_empty(),
                "a Set that does not decrypt enqueues none"
            );

            import_inbound(&client, inbound).await;
            registry
                .retry_decryption_after_import(
                    &client,
                    &[(room_id.to_string(), vec![session_id])],
                )
                .await;
            let payload = wait_for_call_invite(&events).await;
            assert_eq!(payload["type"], json!("call_invite"));
            assert_eq!(payload["call_id"], json!("fresh-call"));
            assert_eq!(payload["event_id"], json!("$late:localhost"));
            assert_eq!(payload["sender"], json!("@alice:localhost"));
            assert_eq!(payload["offer_sdp"], json!("v=0\r\nm=audio 9 UDP"));
            tokio::time::sleep(Duration::from_millis(300)).await;
            assert_eq!(queued_call_invites(&events).len(), 1, "exactly one ring");
            registry
        });
        registry.shutdown(&runtime);
    }

    #[test]
    fn a_late_decrypted_invite_for_an_unopened_room_is_emitted_on_key_import() {
        let runtime = tokio::runtime::Builder::new_multi_thread()
            .worker_threads(2)
            .enable_all()
            .build()
            .expect("runtime");
        let registry = runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = server.client_builder().build().await;
            client
                .encryption()
                .wait_for_e2ee_initialization_tasks().await;
            let room_id = room_id!("!lateinvite:localhost");
            let now =
                u64::from(matrix_sdk::ruma::MilliSecondsSinceUnixEpoch::now().get());
            let (wires, session_id, inbound) = alice_invites(
                room_id,
                &[
                    ("$stale:localhost", now - 3_600_000, "stale-call"),
                    ("$fresh:localhost", now, "fresh-call"),
                ],
            )
            .await;
            let encryption = server.mock_room_state_encryption();
            let _scope = encryption.encrypted().mount_as_scoped().await;
            server.sync_joined_room(&client, room_id).await;
            sync_wires(&client, room_id, wires, "pos-1").await;

            let events: Arc<Mutex<VecDeque<String>>> =
                Arc::new(Mutex::new(VecDeque::new()));
            let registry = Arc::new(TimelineRegistry::new(Arc::clone(&events)));
            registry.set_call_media_capable(Arc::new(AtomicBool::new(true)));
            assert!(
                registry.timeline_for(room_id.as_str()).is_none(),
                "the room was never opened"
            );

            import_inbound(&client, inbound).await;
            registry
                .retry_decryption_after_import(
                    &client,
                    &[(room_id.to_string(), vec![session_id])],
                )
                .await;
            let payload = wait_for_call_invite(&events).await;
            assert_eq!(payload["call_id"], json!("fresh-call"));
            assert_eq!(payload["event_id"], json!("$fresh:localhost"));
            tokio::time::sleep(Duration::from_millis(300)).await;
            assert_eq!(
                queued_call_invites(&events).len(),
                1,
                "the stale invite stays excluded"
            );
            registry
        });
        registry.shutdown(&runtime);
    }

    async fn alice_invite_and_hangup(
        room: &RoomId,
        ts: u64,
    ) -> (Vec<Value>, String, InboundGroupSession) {
        use matrix_sdk::ruma::{OwnedDeviceId, OwnedUserId};
        use matrix_sdk_base::crypto::Account;
        let alice = OwnedUserId::try_from("@alice:localhost").unwrap();
        let account =
            Account::with_device_id(&alice, &OwnedDeviceId::from("ALICEDEVICE"));
        let (outbound, inbound) =
            account.create_group_session_pair_with_defaults(room).await;
        let session_id = outbound.session_id().to_owned();
        let mut wires = Vec::new();
        for (event_id, event_type, content_json) in [
            (
                "$late:localhost",
                "m.call.invite",
                json!({
                    "call_id": "fresh-call",
                    "party_id": "party-1",
                    "lifetime": 120_000,
                    "version": "1",
                    "offer": { "type": "offer", "sdp": "v=0\r\nm=audio 9 UDP\r\n" },
                }),
            ),
            (
                "$hangup:localhost",
                "m.call.hangup",
                json!({ "call_id": "fresh-call", "version": "1", "party_id": "party-1" }),
            ),
        ] {
            let content = Raw::<AnyMessageLikeEventContent>::from_json_string(
                content_json.to_string(),
            )
            .unwrap();
            let encrypted = outbound.encrypt(event_type, &content).await;
            wires.push(json!({
                "event_id": event_id,
                "origin_server_ts": ts,
                "sender": "@alice:localhost",
                "type": "m.room.encrypted",
                "content": serde_json::from_str::<Value>(
                    encrypted.content.json().get()
                )
                .expect("ciphertext json"),
            }));
        }
        (wires, session_id, inbound)
    }

    #[test]
    fn a_late_decrypted_invite_that_already_hung_up_does_not_ring_from_the_diff() {
        let runtime = tokio::runtime::Builder::new_multi_thread()
            .worker_threads(2)
            .enable_all()
            .build()
            .expect("runtime");
        let registry = runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = server.client_builder().build().await;
            client
                .encryption()
                .wait_for_e2ee_initialization_tasks()
                .await;
            let room_id = room_id!("!lateinvite:localhost");
            let now =
                u64::from(matrix_sdk::ruma::MilliSecondsSinceUnixEpoch::now().get());
            let (wires, session_id, inbound) =
                alice_invite_and_hangup(room_id, now).await;
            let encryption = server.mock_room_state_encryption();
            let _scope = encryption.encrypted().mount_as_scoped().await;
            server.sync_joined_room(&client, room_id).await;
            sync_wires(&client, room_id, wires, "pos-1").await;

            let events: Arc<Mutex<VecDeque<String>>> =
                Arc::new(Mutex::new(VecDeque::new()));
            let registry = Arc::new(TimelineRegistry::new(Arc::clone(&events)));
            registry.set_call_media_capable(Arc::new(AtomicBool::new(true)));
            registry
                .open_room_view(&runtime, client.clone(), room_id.to_string())
                .expect("open view");
            wait_for_queue_text(&events, "\"type\":\"timeline_reset\"").await;
            assert!(queued_call_invites(&events).is_empty());

            import_inbound(&client, inbound).await;
            registry
                .retry_decryption_after_import(
                    &client,
                    &[(room_id.to_string(), vec![session_id])],
                )
                .await;

            let room = client.get_room(room_id).expect("room known");
            let deadline = Instant::now() + Duration::from_secs(10);
            loop {
                if ended_call_ids_in_cache(&room).await.contains("fresh-call") {
                    break;
                }
                assert!(
                    Instant::now() < deadline,
                    "the hangup never decrypted into the cache"
                );
                tokio::time::sleep(Duration::from_millis(25)).await;
            }
            tokio::time::sleep(Duration::from_millis(300)).await;
            assert!(
                queued_call_invites(&events).is_empty(),
                "an invite whose hangup decrypted with it must not ring"
            );
            registry
        });
        registry.shutdown(&runtime);
    }

    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn a_fresh_encrypted_invite_candidate_gates_the_unopened_transient_timeline() {
        let server = MatrixMockServer::new().await;
        let client = server.client_builder().build().await;
        client
            .encryption()
            .wait_for_e2ee_initialization_tasks()
            .await;
        let now = u64::from(matrix_sdk::ruma::MilliSecondsSinceUnixEpoch::now().get());
        let stale_room = room_id!("!staleinvite:localhost");
        let fresh_room = room_id!("!freshinvite:localhost");
        let (stale_wires, _, _) = alice_invites(
            stale_room,
            &[("$stale:localhost", now - 3_600_000, "stale-call")],
        )
        .await;
        let (fresh_wires, _, _) = alice_invites(
            fresh_room,
            &[("$fresh:localhost", now, "fresh-call")],
        )
        .await;
        let encryption = server.mock_room_state_encryption();
        let _scope = encryption.encrypted().mount_as_scoped().await;
        server.sync_joined_room(&client, stale_room).await;
        server.sync_joined_room(&client, fresh_room).await;
        sync_wires(&client, stale_room, stale_wires, "pos-1").await;
        sync_wires(&client, fresh_room, fresh_wires, "pos-2").await;

        let stale = client.get_room(stale_room).expect("stale room known");
        let fresh = client.get_room(fresh_room).expect("fresh room known");
        assert!(
            !cache_has_fresh_encrypted_candidate(&stale).await,
            "a stale-only encrypted cache has no fresh candidate"
        );
        assert!(
            cache_has_fresh_encrypted_candidate(&fresh).await,
            "a fresh encrypted invite is a candidate"
        );
    }

    #[test]
    fn late_invite_wiring_is_pinned_in_the_timeline_tasks() {
        let src = include_str!("timeline.rs");
        let slice_after = |needle: &str, len: usize| -> String {
            let at = src
                .find(needle)
                .unwrap_or_else(|| panic!("{needle} not found"));
            src[at..(at + len).min(src.len())].to_owned()
        };

        let snapshot = slice_after("\"trim_shrunk\"", 800);
        assert!(
            snapshot.contains("emit_late_call_invites")
                && snapshot.contains("rescue_late_call_room"),
            "snapshot emission must force the rescue: {snapshot}"
        );

        let diff = slice_after("let arrival = !matches!(&diff, VectorDiff::Set", 1400);
        assert!(
            diff.contains("ended_call_ids_in_cache")
                && diff.contains("emit_late_call_invites")
                && diff.contains("rescue_late_call_room"),
            "a decrypted diff must scan for ended calls, emit, and force the rescue: {diff}"
        );

        let import_def = concat!("pub async fn ", "retry_decryption_after_import(");
        let after = src
            .split(import_def)
            .nth(1)
            .unwrap_or_else(|| panic!("{import_def} not found"));
        let cut = after
            .find("\n    }\n")
            .unwrap_or_else(|| panic!("{import_def} has no end"));
        let after_import = &after[..cut];
        assert!(
            after_import.contains("lightning_timeline_builder")
                && after_import.contains("emit_late_call_invites")
                && after_import.contains("rescue_late_call_room"),
            "key import must emit invites for rooms with no open timeline"
        );

        let calls = include_str!("calls.rs");
        let forced_at = calls
            .find("pub(crate) async fn subscribe_call_room_forced")
            .expect("forced rescue not found");
        let forced = &calls[forced_at..(forced_at + 1400).min(calls.len())];
        assert!(
            forced.contains("forced_cycle")
                && forced.contains("send_lock.lock().await")
                && forced.contains("set_room_subscriptions(&without_refs).await")
                && forced.contains("set_room_subscriptions(&with_refs).await"),
            "the forced rescue must cycle the room out and back in under the send lock: {forced}"
        );

        let plain_at = calls
            .find("pub(crate) async fn subscribe_call_room(")
            .expect("plain rescue not found");
        let plain = &calls[plain_at..(plain_at + 1100).min(calls.len())];
        assert!(
            plain.contains("send_lock.lock().await"),
            "the plain rescue must send under the shared lock: {plain}"
        );
    }
}

async fn open_room_task(
    registry: Arc<TimelineRegistry>,
    client: Client,
    room_id: String,
    room_gen: u64,
    lifecycle: u64,
    events: EventQueue,
    shrink_first: bool,
    previous_task: Option<tokio::task::JoinHandle<()>>,
) {
    let opened = crate::syncnotify::now();
    let own_user = client.user_id().map(|u| u.to_string()).unwrap_or_default();
    let fallback_verdicts = crate::push_verdict::SyncVerdicts::default();
    let fail = |category: &str| {
        registry.enqueue_room_view_event(
            &room_id, room_gen, lifecycle,
            json!({
                "type": "timeline_error",
                "room_id": room_id,
                "room_generation": room_gen,
                "lifecycle": lifecycle,
                "category": category,
            }),
        );
        registry.reclaim_room_view(&room_id, room_gen, lifecycle);
    };

    let Ok(room_ref) = RoomId::parse(&room_id) else {
        fail("invalid_room_id");
        return;
    };

    let Some(room) = client.get_room(&room_ref) else {
        fail("unknown_room");
        return;
    };

    let trim_report: Option<(usize, bool)> = if shrink_first {
        await_event_cache_shrink(&room, previous_task).await
    } else {
        None
    };

    let timeline = match lightning_timeline_builder(&room)
        .with_focus(registry.live_focus())
        .track_read_marker_and_receipts(TimelineReadReceiptTracking::MessageLikeEvents)
        .build()
        .await
    {
        Ok(timeline) => Arc::new(timeline),
        Err(_err) => {
            fail("build_failed");
            return;
        }
    };

    let own_receipts = timeline.subscribe_own_user_read_receipts_changed().await;
    tokio::pin!(own_receipts);
    let mut own_receipts_open = true;
    if let Some(own) = client.user_id() {
        let cover = load_unthreaded_read_cover(&room, own).await;
        registry.set_unthreaded_read_cover_current(
            &room_id, room_gen, lifecycle, cover,
        );
    }

    let (items, mut stream) = timeline.subscribe().await;

    {
        let Ok(mut guard) = registry.views.lock() else { return };
        match guard.get_mut(&room_id) {
            Some(active) if active.room_gen == room_gen => {
                active.timeline = Some(Arc::clone(&timeline));
            }
            _ => return,
        }
    }

    if crate::missingtrace::enabled() {
        let trace_registry = Arc::clone(&registry);
        let trace_room = room_id.clone();
        tokio::spawn(crate::missingtrace::check_open_room(
            Arc::downgrade(&timeline),
            events.clone(),
            move || trace_registry.view_current(&trace_room, room_gen, lifecycle),
        ));
    }

    {
        let heal_registry = Arc::clone(&registry);
        let heal_room = room.clone();
        let heal_timeline = Arc::clone(&timeline);
        let heal_events = events.clone();
        let heal_room_id = room_id.clone();
        let shown: Vec<String> = items
            .iter()
            .filter_map(|item| item.as_event()?.event_id().map(|id| id.to_string()))
            .collect();
        tokio::spawn(async move {
            if timeline_has_hole(&heal_room, &shown).await {
                let Some(oldest) = shown.first().cloned() else { return };
                heal_open_room_hole(
                    heal_registry, heal_room, heal_room_id, room_gen, lifecycle,
                    heal_timeline, oldest, heal_events,
                )
                .await;
            }
        });
    }

    if std::env::var_os("LIGHTNING_SEND_TRACE").is_some() {
        let watch_timeline = Arc::clone(&timeline);
        let watch_client = client.clone();
        let watch_registry = Arc::clone(&registry);
        let watch_room = room_id.clone();
        let watch_registry_room = room_id.clone();
        tokio::spawn(async move {
            loop {
                tokio::time::sleep(std::time::Duration::from_secs(5)).await;
                if !watch_registry.view_current(
                    &watch_registry_room, room_gen, lifecycle,
                ) {
                    break;
                }
                let mut in_flight: Vec<String> = Vec::new();
                for item in watch_timeline.items().await.iter() {
                    let Some(event) = item.as_event() else { continue };
                    if matches!(
                        event.send_state(),
                        Some(EventSendState::NotSentYet { .. })
                            | Some(EventSendState::SendingFailed { .. })
                    ) {
                        in_flight.push(match event.identifier() {
                            TimelineEventItemId::TransactionId(id) => id.to_string(),
                            TimelineEventItemId::EventId(id) => id.to_string(),
                        });
                    }
                }
                if in_flight.is_empty() {
                    continue;
                }
                let queued: Vec<String> = match watch_client.send_queue().local_echoes().await {
                    Ok(rooms) => rooms
                        .iter()
                        .filter(|(room, _)| room.as_str() == watch_room)
                        .flat_map(|(_, echoes)| {
                            echoes.iter().map(|echo| echo.transaction_id.to_string())
                        })
                        .collect(),
                    Err(err) => {
                        eprintln!(
                            "lightning.send_trace: room={watch_room} \
queue read FAILED ({err}) — this tick says nothing either way"
                        );
                        continue;
                    }
                };
                let orphaned = in_flight.iter().filter(|id| !queued.contains(id)).count();
                eprintln!(
                    "lightning.send_trace: room={} in_flight={} queued={} \
orphaned={}{}",
                    watch_room,
                    in_flight.len(),
                    queued.len(),
                    orphaned,
                    if orphaned > 0 {
                        format!(
                            "  <-- the timeline calls these in flight and the \
send queue owes nothing for them: {in_flight:?}"
                        )
                    } else {
                        String::new()
                    }
                );
            }
        });
    }

    let reply_details_fetched: Arc<Mutex<HashSet<String>>> =
        Arc::new(Mutex::new(HashSet::new()));
    fetch_missing_reply_details(&timeline, items.iter(), &reply_details_fetched);

    recover_keys_for_utds(
        &registry, &client, &room_id, &timeline,
        utd_sessions_in(items.iter()), RecoveryScope::Room(room_gen),
        lifecycle,
    );

    if let Some(own) = client.user_id() {
        load_thread_read_targets(
            &room,
            thread_roots_in(items.iter().map(|item| item.as_ref())),
            own,
            &registry,
            || registry.view_current(&room_id, room_gen, lifecycle),
        )
        .await;
        if !registry.view_current(&room_id, room_gen, lifecycle) {
            return;
        }
    }
    let mut snapshot: Vec<serde_json::Value> =
        items.iter().map(|item| item_to_json(item, &room_id, &own_user, &registry)).collect();
    annotate_snapshot_verdicts(&room, &fallback_verdicts, &items, &mut snapshot).await;
    annotate_room_gone_rows(&room, &mut snapshot).await;
    let mut backlog = crate::push_verdict::BacklogMarker::new(
        opened,
        items.iter().filter_map(|item| crate::push_verdict::item_facts(item)),
    );
    let mut stable_polls = crate::stablepoll::Watch::default();
    let polls_seen = stable_polls.observe(items.iter());
    let mut tail = LiveTail::new(items.clone());
    let mut send_order = crate::sendorder::SendOrder::new(&items);
    registry.enqueue_room_view_event(
        &room_id, room_gen, lifecycle,
        json!({
            "type": "timeline_reset",
            "room_id": room_id,
            "room_generation": room_gen,
            "lifecycle": lifecycle,
            "items": snapshot,
            "trimmed_from": trim_report.map(|(before, _)| before),
            "trim_shrunk": trim_report.map(|(_, shrunk)| shrunk),
        }),
    );
    let ended = if items.iter().any(|item| {
        item.as_event().is_some_and(|event| {
            matches!(event.content(), TimelineItemContent::CallInvite)
                && crate::calls::is_fresh(event.timestamp())
        })
    }) {
        ended_call_ids_in_cache(&room).await
    } else {
        HashSet::new()
    };
    let emitted_remote = emit_late_call_invites(
        &events, &registry, &room_id, lifecycle, items.iter(), &ended,
    );
    if emitted_remote {
        registry.rescue_late_call_room(&room_ref);
    }
    let poll_view = StablePollRepaint {
        room: &room, registry: &registry, events: &events, room_id: &room_id,
        room_gen, lifecycle, own_user: &own_user, thread_root: None,
    };
    poll_view.refresh(&mut stable_polls, &polls_seen, &tail).await;

    {
        let registry = Arc::clone(&registry);
        let client = client.clone();
        let room = room_id.clone();
        tokio::spawn(async move {
            registry.download_backup_keys_for_room(&client, &room).await;
        });
    }

    let Some(hidden_reply_notify) = registry.views.lock().ok().and_then(|views| {
        let view = views.get(&room_id)?;
        (view.room_gen == room_gen).then(|| Arc::clone(&view.hidden_reply_notify))
    }) else {
        return;
    };
    let fetch_timeline = Arc::clone(&timeline);
    let fetch_members = async move { fetch_timeline.fetch_members().await };
    tokio::pin!(fetch_members);
    let mut members_fetched = false;
    loop {
        tokio::select! {
            _ = &mut fetch_members, if !members_fetched => {
                members_fetched = true;
            }
            _ = hidden_reply_notify.notified() => {
                if !registry.view_current(&room_id, room_gen, lifecycle) {
                    break;
                }
                for root in registry.take_hidden_reply_refresh(&room_id, room_gen) {
                    let Some((index, item)) = tail.find_event(&root) else { continue };
                    let repaint = VectorDiff::Set { index, value: item };
                    let mut value = diff_to_json(
                        &room_id, room_gen, lifecycle, &repaint, &own_user, &registry,
                    );
                    annotate_room_gone(&room, &mut value).await;
                    enqueue(&events, value);
                }
            }
            maybe_diffs = stream.next() => {
                let Some(diffs) = maybe_diffs else { break };
                if !registry.view_current(&room_id, room_gen, lifecycle) {
                    break;
                }
                let mut push_context = None;
                backlog.begin_batch();
                let mut polls_seen = Vec::new();
                for diff in send_order.translate(diffs) {
                    let changed = diff_items(&diff);
                    let changed_roots = thread_roots_in(changed.iter().map(|item| item.as_ref()));
                    if !changed_roots.is_empty() {
                        if let Some(own) = client.user_id() {
                            load_thread_read_targets(
                                &room,
                                changed_roots,
                                own,
                                &registry,
                                || registry.view_current(&room_id, room_gen, lifecycle),
                            )
                            .await;
                        }
                    }
                    polls_seen.extend(stable_polls.observe(changed.iter()));
                    fetch_missing_reply_details(
                        &timeline, changed.iter(), &reply_details_fetched,
                    );
                    recover_keys_for_utds(
                        &registry, &client, &room_id, &timeline,
                        utd_sessions_in(changed.iter()),
                        RecoveryScope::Room(room_gen), lifecycle,
                    );
                    let mut value = diff_to_json(
                        &room_id, room_gen, lifecycle, &diff, &own_user, &registry,
                    );
                    let now = crate::syncnotify::now();
                    let decrypted = tail.decrypts_in_place(&diff, item_is_utd, item_event_id);
                    let live_insert = tail.classify_and_apply(&diff, |item| {
                        arrived_since_open(item, opened, now)
                    });
                    let judged = mark_live_insert(&diff, live_insert.as_ref(), &mut value);
                    annotate_push_verdicts(
                        &room, &fallback_verdicts, &mut push_context, judged, &mut value,
                    ).await;
                    annotate_room_gone(&room, &mut value).await;
                    if decrypted {
                        annotate_decrypted_set(&diff, &mut value, opened, now);
                    }
                    backlog.mark(
                        judged,
                        &mut value,
                        now,
                        |item| crate::push_verdict::item_facts(item),
                    );
                    enqueue(&events, value);
                    let arrival = !matches!(&diff, VectorDiff::Set { .. });
                    if decrypted || arrival {
                        let ended = if changed.iter().any(|item| {
                            item.as_event().is_some_and(|event| {
                                matches!(event.content(), TimelineItemContent::CallInvite)
                                    && crate::calls::is_fresh(event.timestamp())
                            })
                        }) {
                            ended_call_ids_in_cache(&room).await
                        } else {
                            HashSet::new()
                        };
                        let emitted_remote = emit_late_call_invites(
                            &events, &registry, &room_id, lifecycle, changed.iter(),
                            &ended,
                        );
                        if decrypted && emitted_remote {
                            registry.rescue_late_call_room(&room_ref);
                        }
                    }
                }
                if !polls_seen.is_empty() {
                    poll_view.refresh(&mut stable_polls, &polls_seen, &tail).await;
                }
            }
            changed = own_receipts.next(), if own_receipts_open => {
                if changed.is_none() {
                    own_receipts_open = false;
                    continue;
                }
                if !registry.view_current(&room_id, room_gen, lifecycle) {
                    break;
                }
                let Some(own) = client.user_id() else { continue };
                let cover = load_unthreaded_read_cover(&room, own).await;
                let Some(previous) = registry.set_unthreaded_read_cover_current(
                    &room_id, room_gen, lifecycle, cover,
                ) else {
                    continue;
                };
                // The mirror is the order Qt has received; the SDK timeline may
                // already include diffs still waiting on `stream`.
                let delivered_roots: Vec<OwnedEventId> = tail
                    .thread_roots()
                    .into_iter()
                    .filter_map(|(_, item)| item.as_event()?.event_id().map(ToOwned::to_owned))
                    .collect();
                let targets_changed = load_thread_read_targets(
                    &room,
                    delivered_roots,
                    own,
                    &registry,
                    || registry.view_current(&room_id, room_gen, lifecycle),
                )
                .await;
                if !registry.view_current(&room_id, room_gen, lifecycle) {
                    break;
                }
                let mut repaints = if previous != cover {
                    tail.thread_roots_flipped_by(previous, cover)
                } else {
                    Vec::new()
                };
                if targets_changed {
                    for (index, item) in tail.thread_roots() {
                        if !repaints.iter().any(|(seen, _)| *seen == index) {
                            repaints.push((index, item));
                        }
                    }
                }
                for (index, item) in repaints {
                    let repaint = VectorDiff::Set { index, value: item };
                    let mut value = diff_to_json(
                        &room_id, room_gen, lifecycle, &repaint, &own_user, &registry,
                    );
                    annotate_room_gone(&room, &mut value).await;
                    if !registry.view_current(&room_id, room_gen, lifecycle) {
                        break;
                    }
                    enqueue(&events, value);
                }
            }
            polls = stable_polls.next_update(), if stable_polls.watching() => {
                if !registry.view_current(&room_id, room_gen, lifecycle) {
                    break;
                }
                poll_view.refresh(&mut stable_polls, &polls, &tail).await;
            }
        }
    }
}

/// Re-tallies stable polls and repaints the rows whose tally moved.
struct StablePollRepaint<'a> {
    room: &'a matrix_sdk::Room,
    registry: &'a Arc<TimelineRegistry>,
    events: &'a EventQueue,
    room_id: &'a str,
    room_gen: u64,
    lifecycle: u64,
    own_user: &'a str,
    /// Set for a thread panel, whose rows travel as `thread_diff`.
    thread_root: Option<&'a str>,
}

impl StablePollRepaint<'_> {
    fn current(&self) -> bool {
        match self.thread_root {
            Some(root) => self.registry.thread_view_current(
                self.room_id, root, self.room_gen, self.lifecycle,
            ),
            None => self.registry.view_current(
                self.room_id, self.room_gen, self.lifecycle,
            ),
        }
    }

    async fn refresh(
        &self,
        watch: &mut crate::stablepoll::Watch,
        ids: &[String],
        tail: &LiveTail<Arc<TimelineItem>>,
    ) {
        if ids.is_empty() {
            return;
        }
        watch.subscribe(self.room).await;
        let changed = watch
            .refresh(self.room, &self.registry.stable_poll_tallies, ids, || self.current())
            .await;
        // The tally map is shared with the main timeline, which may have stored
        // it first; a thread repaints every poll it was told about.
        let repaint_ids = if self.thread_root.is_some() { ids } else { &changed };
        for id in repaint_ids {
            let Some((index, item)) = tail.find_event(id) else { continue };
            let repaint = VectorDiff::Set { index, value: item };
            let mut value = match self.thread_root {
                Some(root) => fill_diff_json(
                    json!({
                        "type": "thread_diff",
                        "room_id": self.room_id,
                        "thread_root_id": root,
                        "thread_generation": self.room_gen,
                        "lifecycle": self.lifecycle,
                    }),
                    &repaint, self.own_user, self.registry,
                ),
                None => diff_to_json(self.room_id, self.room_gen, self.lifecycle, &repaint,
                                     self.own_user, self.registry),
            };
            annotate_room_gone(self.room, &mut value).await;
            enqueue(self.events, value);
        }
    }
}

fn thread_pagination_json(
    room_id: &str,
    root_event_id: &str,
    thread_gen: u64,
    lifecycle: u64,
    state: &str,
    extra: serde_json::Value,
) -> serde_json::Value {
    let mut v = json!({
        "type": "thread_pagination",
        "room_id": room_id,
        "thread_root_id": root_event_id,
        "thread_generation": thread_gen,
        "lifecycle": lifecycle,
        "state": state,
    });
    if let (Some(obj), Some(add)) = (v.as_object_mut(), extra.as_object()) {
        for (k, val) in add {
            obj.insert(k.clone(), val.clone());
        }
    }
    v
}

async fn open_thread_task(
    registry: Arc<TimelineRegistry>,
    client: Client,
    room_id: String,
    root_event_id: String,
    thread_gen: u64,
    lifecycle: u64,
    events: EventQueue,
) {
    let opened = crate::syncnotify::now();
    let own_user = client.user_id().map(|u| u.to_string()).unwrap_or_default();
    let fallback_verdicts = crate::push_verdict::SyncVerdicts::default();

    let emit_error = |category: &str| {
        registry.enqueue_thread_view_event(
            &room_id, &root_event_id, thread_gen, lifecycle,
            json!({
                "type": "thread_error",
                "room_id": room_id,
                "thread_root_id": root_event_id,
                "thread_generation": thread_gen,
                "lifecycle": lifecycle,
                "category": category,
            }),
        );
    };
    let fail = |category: &str| {
        emit_error(category);
        registry.reclaim_thread_view(
            &room_id, &root_event_id, thread_gen, lifecycle,
        );
    };

    let Ok(room_ref) = RoomId::parse(&room_id) else {
        fail("invalid_room_id");
        return;
    };
    let Some(room) = client.get_room(&room_ref) else {
        fail("unknown_room");
        return;
    };
    let Ok(root_ref) = EventId::parse(&root_event_id) else {
        fail("invalid_root_id");
        return;
    };

    let timeline = match lightning_timeline_builder(&room)
        .with_focus(TimelineFocus::Thread { thread_id: root_ref })
        .build()
        .await
    {
        Ok(timeline) => Arc::new(timeline),
        Err(_err) => {
            fail("build_failed");
            return;
        }
    };

    let (items, mut stream) = timeline.subscribe().await;

    {
        let Ok(mut guard) = registry.thread_views.lock() else { return };
        match guard.get_mut(&(room_id.clone(), root_event_id.clone())) {
            Some(thread) if thread.thread_gen == thread_gen => {
                thread.timeline = Some(Arc::clone(&timeline));
            }
            _ => return,
        }
    }

    let reply_details_fetched: Arc<Mutex<HashSet<String>>> =
        Arc::new(Mutex::new(HashSet::new()));
    fetch_missing_reply_details(&timeline, items.iter(), &reply_details_fetched);

    recover_keys_for_utds(
        &registry, &client, &room_id, &timeline,
        utd_sessions_in(items.iter()),
        RecoveryScope::Thread {
            root_event_id: root_event_id.clone(),
            generation: thread_gen,
        },
        lifecycle,
    );

    if let Some(own) = client.user_id() {
        load_thread_read_targets(
            &room,
            thread_roots_in(items.iter().map(|item| item.as_ref())),
            own,
            &registry,
            || registry.thread_view_current(
                &room_id, &root_event_id, thread_gen, lifecycle,
            ),
        )
        .await;
        if !registry.thread_view_current(&room_id, &root_event_id, thread_gen, lifecycle) {
            return;
        }
    }
    let mut snapshot: Vec<serde_json::Value> =
        items.iter().map(|item| item_to_json(item, &room_id, &own_user, &registry)).collect();
    annotate_snapshot_verdicts(&room, &fallback_verdicts, &items, &mut snapshot).await;
    annotate_room_gone_rows(&room, &mut snapshot).await;
    // An empty thread is filled by back-pagination, which arrives as appends:
    // the root and old replies are history, and live replies notify through sync.
    // The floor is on the server's clock when the room holds any event.
    let history_floor = match newest_held_timestamp(&room).await {
        Some(newest) => newest.saturating_add(1),
        None => opened.wall_ms.saturating_sub(crate::syncnotify::TIMESTAMP_ALLOWANCE_MS),
    };
    let mut backlog = crate::push_verdict::BacklogMarker::new(
        opened,
        items.iter().filter_map(|item| crate::push_verdict::item_facts(item)),
    )
    .history_before(history_floor);
    backlog.remember(root_event_id.clone());
    let mut tail = LiveTail::new(items.clone());
    let mut stable_polls = crate::stablepoll::Watch::default();
    let polls_seen = stable_polls.observe(items.iter());
    let has_event_rows = items
        .iter()
        .any(|item| matches!(item.kind(), TimelineItemKind::Event(_)));
    registry.enqueue_thread_view_event(
        &room_id, &root_event_id, thread_gen, lifecycle,
        json!({
            "type": "thread_reset",
            "room_id": room_id,
            "thread_root_id": root_event_id,
            "thread_generation": thread_gen,
            "lifecycle": lifecycle,
            "items": snapshot,
        }),
    );
    if shows_thread_reply(items.iter(), &root_event_id)
        && forget_hidden_thread_replies(&room, &root_event_id)
    {
        registry.request_hidden_reply_refresh(&room_id, &root_event_id);
    }

    let poll_view = StablePollRepaint {
        room: &room, registry: &registry, events: &events, room_id: &room_id,
        room_gen: thread_gen, lifecycle, own_user: &own_user,
        thread_root: Some(&root_event_id),
    };
    poll_view.refresh(&mut stable_polls, &polls_seen, &tail).await;

    if !has_event_rows {
        backfill_thread(&registry, &timeline, &events, &room_id, &root_event_id,
                        thread_gen, lifecycle, false);
    }

    let fetch_timeline = Arc::clone(&timeline);
    let fetch_members = async move { fetch_timeline.fetch_members().await };
    tokio::pin!(fetch_members);
    let mut members_fetched = false;
    loop {
        tokio::select! {
            _ = &mut fetch_members, if !members_fetched => {
                members_fetched = true;
            }
            polls = stable_polls.next_update(), if stable_polls.watching() => {
                if !registry.thread_view_current(
                    &room_id, &root_event_id, thread_gen, lifecycle,
                ) {
                    break;
                }
                poll_view.refresh(&mut stable_polls, &polls, &tail).await;
            }
            maybe_diffs = stream.next() => {
                let Some(diffs) = maybe_diffs else { break };
                if !registry.thread_view_current(
                    &room_id, &root_event_id, thread_gen, lifecycle,
                ) {
                    break;
                }
                let mut push_context = None;
                backlog.begin_batch();
                let mut cleared = false;
                let mut removed = false;
                let mut polls_seen = Vec::new();
                let mut shows_reply = false;
                for diff in diffs {
                    cleared |= matches!(diff, VectorDiff::Clear);
                    removed |= matches!(diff, VectorDiff::Remove { .. }
                        | VectorDiff::Truncate { .. } | VectorDiff::PopFront
                        | VectorDiff::PopBack);
                    let changed = diff_items(&diff);
                    let changed_roots = thread_roots_in(changed.iter().map(|item| item.as_ref()));
                    if !changed_roots.is_empty() {
                        if let Some(own) = client.user_id() {
                            load_thread_read_targets(
                                &room,
                                changed_roots,
                                own,
                                &registry,
                                || registry.thread_view_current(
                                    &room_id, &root_event_id, thread_gen, lifecycle,
                                ),
                            )
                            .await;
                        }
                    }
                    shows_reply |= shows_thread_reply(changed.iter(), &root_event_id);
                    polls_seen.extend(stable_polls.observe(changed.iter()));
                    fetch_missing_reply_details(
                        &timeline, changed.iter(), &reply_details_fetched,
                    );
                    recover_keys_for_utds(
                        &registry, &client, &room_id, &timeline,
                        utd_sessions_in(changed.iter()),
                        RecoveryScope::Thread {
                            root_event_id: root_event_id.clone(),
                            generation: thread_gen,
                        },
                        lifecycle,
                    );
                    let base = json!({
                        "type": "thread_diff",
                        "room_id": room_id,
                        "thread_root_id": root_event_id,
                        "thread_generation": thread_gen,
                        "lifecycle": lifecycle,
                    });
                    let mut value = fill_diff_json(base, &diff, &own_user, &registry);
                    let now = crate::syncnotify::now();
                    let decrypted = tail.decrypts_in_place(&diff, item_is_utd, item_event_id);
                    let live_insert = tail.classify_and_apply(&diff, |item| {
                        arrived_since_open(item, opened, now)
                    });
                    let judged = mark_live_insert(&diff, live_insert.as_ref(), &mut value);
                    annotate_push_verdicts(
                        &room, &fallback_verdicts, &mut push_context, judged, &mut value,
                    ).await;
                    annotate_room_gone(&room, &mut value).await;
                    if decrypted {
                        annotate_decrypted_set(&diff, &mut value, opened, now);
                    }
                    backlog.mark(
                        judged,
                        &mut value,
                        now,
                        |item| crate::push_verdict::item_facts(item),
                    );
                    enqueue(&events, value);
                }
                if !polls_seen.is_empty() {
                    poll_view.refresh(&mut stable_polls, &polls_seen, &tail).await;
                }
                if shows_reply && forget_hidden_thread_replies(&room, &root_event_id) {
                    registry.request_hidden_reply_refresh(&room_id, &root_event_id);
                }
                // The room's event cache was cleared under us (the own-join
                // reopen): the thread is empty and its start is unknown again.
                // With a local echo pending the SDK removes rows instead of Clear.
                if !cleared && removed {
                    cleared = !timeline.items().await.iter().any(|item| {
                        item.as_event().is_some_and(|event| !event.is_local_echo())
                    });
                }
                if cleared {
                    backfill_thread(&registry, &timeline, &events, &room_id,
                                    &root_event_id, thread_gen, lifecycle, true);
                }
            }
        }
    }
}

async fn newest_held_timestamp(room: &matrix_sdk::Room) -> Option<u64> {
    let (cache, _drop_handles) = crate::sdk_room_cache(&room).await.ok()?;
    let events = cache.events().await.ok()?;
    events.iter().filter_map(|event| event.timestamp()).map(|ts| u64::from(ts.get())).max()
}

/// Paginates an open thread backwards once, unless its start is known or a
/// pagination is already running. `restart` forgets a known start first.
#[allow(clippy::too_many_arguments)]
fn backfill_thread(
    registry: &Arc<TimelineRegistry>,
    timeline: &Arc<Timeline>,
    events: &EventQueue,
    room_id: &str,
    root_event_id: &str,
    thread_gen: u64,
    lifecycle: u64,
    restart: bool,
) -> bool {
    let (busy, reached, epoch) = match registry.thread_views.lock() {
        Ok(guard) => {
            match guard.get(&(room_id.to_owned(), root_event_id.to_owned())) {
                Some(thread) if thread.thread_gen == thread_gen => (
                    Arc::clone(&thread.pagination_busy),
                    Arc::clone(&thread.reached_start),
                    Arc::clone(&thread.clear_epoch),
                ),
                _ => return false,
            }
        }
        Err(_) => return false,
    };
    if restart {
        epoch.fetch_add(1, Ordering::SeqCst);
        reached.store(false, Ordering::SeqCst);
    }
    if reached.load(Ordering::SeqCst)
        || busy
            .compare_exchange(false, true, Ordering::SeqCst, Ordering::SeqCst)
            .is_err()
    {
        return false;
    }
    enqueue(
        events,
        thread_pagination_json(room_id, root_event_id, thread_gen,
                               lifecycle, "loading", json!({})),
    );
    let events = Arc::clone(events);
    let registry = Arc::clone(registry);
    let timeline = Arc::clone(timeline);
    let room_id = room_id.to_owned();
    let root_event_id = root_event_id.to_owned();
    let started = epoch.load(Ordering::SeqCst);
    tokio::spawn(async move {
        let result = timeline.paginate_backwards(PAGINATION_BATCH).await;
        busy.store(false, Ordering::SeqCst);
        finish_thread_pagination(
            &registry, &timeline, &events, &room_id, &root_event_id, thread_gen,
            lifecycle, &reached, &epoch, started, result.map_err(|_| ()),
        );
    });
    true
}

/// A pagination that began before the thread was cleared answers for the old
/// chunk: its start is not this thread's start, so it pages once more instead.
#[allow(clippy::too_many_arguments)]
fn finish_thread_pagination(
    registry: &Arc<TimelineRegistry>,
    timeline: &Arc<Timeline>,
    events: &EventQueue,
    room_id: &str,
    root_event_id: &str,
    thread_gen: u64,
    lifecycle: u64,
    reached: &AtomicBool,
    epoch: &AtomicU64,
    started: u64,
    result: Result<bool, ()>,
) {
    if !registry.thread_view_current(room_id, root_event_id, thread_gen, lifecycle) {
        return;
    }
    let cleared_meanwhile = epoch.load(Ordering::SeqCst) != started;
    let payload = match result {
        Ok(hit_start) => {
            let hit_start = hit_start && !cleared_meanwhile;
            reached.store(hit_start, Ordering::SeqCst);
            thread_pagination_json(room_id, root_event_id, thread_gen, lifecycle, "idle",
                                   json!({ "reached_start": hit_start }))
        }
        Err(()) => thread_pagination_json(room_id, root_event_id, thread_gen, lifecycle,
                                          "failed", json!({ "category": "network" })),
    };
    enqueue(events, payload);
    if cleared_meanwhile {
        backfill_thread(registry, timeline, events, room_id, root_event_id, thread_gen,
                        lifecycle, false);
    }
}

fn context_pagination_json(
    room_id: &str,
    event_id: &str,
    context_gen: u64,
    lifecycle: u64,
    direction: &str,
    state: &str,
    extra: serde_json::Value,
) -> serde_json::Value {
    let mut v = json!({
        "type": "context_pagination",
        "room_id": room_id,
        "event_id": event_id,
        "context_generation": context_gen,
        "lifecycle": lifecycle,
        "direction": direction,
        "state": state,
    });
    if let (Some(obj), Some(add)) = (v.as_object_mut(), extra.as_object()) {
        for (k, val) in add {
            obj.insert(k.clone(), val.clone());
        }
    }
    v
}

async fn open_context_task(
    registry: Arc<TimelineRegistry>,
    client: Client,
    room_id: String,
    event_id: String,
    context_gen: u64,
    lifecycle: u64,
    events: EventQueue,
) {
    let own_user = client.user_id().map(|u| u.to_string()).unwrap_or_default();
    let emit_error = |category: &str| {
        enqueue(
            &events,
            json!({
                "type": "context_error",
                "room_id": room_id,
                "event_id": event_id,
                "context_generation": context_gen,
                "lifecycle": lifecycle,
                "category": category,
            }),
        );
    };
    let Ok(room_ref) = RoomId::parse(&room_id) else {
        emit_error("invalid_room_id");
        return;
    };
    let Some(room) = client.get_room(&room_ref) else {
        emit_error("unknown_room");
        return;
    };
    let Ok(event_ref) = EventId::parse(&event_id) else {
        emit_error("invalid_event_id");
        return;
    };

    let timeline = match lightning_timeline_builder(&room)
        .with_focus(TimelineFocus::Event {
            target: event_ref,
            num_context_events: CONTEXT_EVENTS,
            thread_mode: TimelineEventFocusThreadMode::Automatic {
                hide_threaded_events: true,
            },
        })
        .build()
        .await
    {
        Ok(timeline) => Arc::new(timeline),
        Err(_err) => {
            emit_error("context_failed");
            return;
        }
    };

    let (items, mut stream) = timeline.subscribe().await;
    {
        let Ok(mut guard) = registry.active_context.lock() else { return };
        match guard.as_mut() {
            Some(ctx) if ctx.context_gen == context_gen => {
                ctx.timeline = Some(Arc::clone(&timeline));
            }
            _ => return,
        }
    }
    if !registry.context_current(context_gen, lifecycle) {
        return;
    }

    let reply_details_fetched: Arc<Mutex<HashSet<String>>> =
        Arc::new(Mutex::new(HashSet::new()));
    fetch_missing_reply_details(&timeline, items.iter(), &reply_details_fetched);

    if let Some(own) = client.user_id() {
        load_thread_read_targets(
            &room,
            thread_roots_in(items.iter().map(|item| item.as_ref())),
            own,
            &registry,
            || registry.context_current(context_gen, lifecycle),
        )
        .await;
        if !registry.context_current(context_gen, lifecycle) {
            return;
        }
    }
    recover_keys_for_utds(
        &registry, &client, &room_id, &timeline,
        utd_sessions_in(items.iter()), RecoveryScope::Context(context_gen),
        lifecycle,
    );
    let mut snapshot: Vec<serde_json::Value> =
        items.iter().map(|item| item_to_json(item, &room_id, &own_user, &registry)).collect();
    annotate_room_gone_rows(&room, &mut snapshot).await;
    enqueue(
        &events,
        json!({
            "type": "context_reset",
            "room_id": room_id,
            "event_id": event_id,
            "context_generation": context_gen,
            "lifecycle": lifecycle,
            "items": snapshot,
        }),
    );

    while let Some(diffs) = stream.next().await {
        if !registry.context_current(context_gen, lifecycle) {
            break;
        }
        for diff in diffs {
            let changed = diff_items(&diff);
            let changed_roots = thread_roots_in(changed.iter().map(|item| item.as_ref()));
            if !changed_roots.is_empty() {
                if let Some(own) = client.user_id() {
                    load_thread_read_targets(
                        &room,
                        changed_roots,
                        own,
                        &registry,
                        || registry.context_current(context_gen, lifecycle),
                    )
                    .await;
                }
            }
            fetch_missing_reply_details(&timeline, changed.iter(), &reply_details_fetched);
            recover_keys_for_utds(
                &registry, &client, &room_id, &timeline,
                utd_sessions_in(changed.iter()), RecoveryScope::Context(context_gen),
                lifecycle,
            );
            let base = json!({
                "type": "context_diff",
                "room_id": room_id,
                "event_id": event_id,
                "context_generation": context_gen,
                "lifecycle": lifecycle,
            });
            let mut value = fill_diff_json(base, &diff, &own_user, &registry);
            annotate_room_gone(&room, &mut value).await;
            enqueue(&events, value);
        }
    }
}

async fn open_thread_list_task(
    registry: Arc<TimelineRegistry>,
    client: Client,
    room_id: String,
    list_gen: u64,
    lifecycle: u64,
    events: EventQueue,
) {
    let Ok(room_ref) = RoomId::parse(&room_id) else {
        enqueue(
            &events,
            json!({
                "type": "thread_list_error",
                "room_id": room_id,
                "thread_list_generation": list_gen,
                "lifecycle": lifecycle,
                "category": "invalid_room_id",
            }),
        );
        return;
    };
    let Some(room) = client.get_room(&room_ref) else {
        enqueue(
            &events,
            json!({
                "type": "thread_list_error",
                "room_id": room_id,
                "thread_list_generation": list_gen,
                "lifecycle": lifecycle,
                "category": "unknown_room",
            }),
        );
        return;
    };

    let mut live_edits = match crate::sdk_room_cache(&room).await {
        Ok((cache, handles)) => cache.subscribe().await.ok().map(|(_, sub)| (sub, handles)),
        Err(_) => None,
    };
    let service = Arc::new(ThreadListService::new(room.clone()));
    let opened_ms = thread_list_now_ms();
    let tally = {
        let Ok(mut guard) = registry.active_thread_list.lock() else { return };
        match guard.as_mut() {
            Some(list) if list.list_gen == list_gen => {
                list.service = Some(Arc::clone(&service));
                Arc::clone(&list.tally)
            }
            _ => return,
        }
    };

    let (_initial, mut stream) = service.subscribe_to_items_updates();

    let first_page_failed = service.paginate().await.is_err();
    if !registry.thread_list_current(list_gen, lifecycle) {
        return;
    }
    emit_thread_list_snapshot(
        &events, &room_id, list_gen, lifecycle, &service, &tally, first_page_failed,
    );
    if look_up_root_edits(&room, &service, &tally).await
        && registry.thread_list_current(list_gen, lifecycle)
    {
        emit_thread_list_snapshot(&events, &room_id, list_gen, lifecycle, &service, &tally, false);
    }

    loop {
        let diffs = tokio::select! {
            diffs = stream.next() => diffs,
            news = next_cache_update(&mut live_edits) => {
                let mut replies = Vec::new();
                let (mut changed, relook) = match news {
                    Some(update) => apply_live_root_edits(&room, update, &tally, &mut replies).await,
                    None => {
                        // A missed update may have deleted the edit in use.
                        let mut tally = lock_tally(&tally);
                        tally.roots.clear();
                        let had_edits = !tally.root_edits.is_empty();
                        tally.root_edits.clear();
                        (had_edits, true)
                    }
                };
                let adopted =
                    adopt_new_threads(&room, &service, replies, &tally, opened_ms).await;
                changed |= adopted;
                if relook || adopted {
                    changed |= look_up_root_edits(&room, &service, &tally).await;
                }
                if !registry.thread_list_current(list_gen, lifecycle) {
                    break;
                }
                if changed {
                    emit_thread_list_snapshot(
                        &events, &room_id, list_gen, lifecycle, &service, &tally, false,
                    );
                }
                continue;
            }
        };
        let Some(diffs) = diffs else { break };
        if !registry.thread_list_current(list_gen, lifecycle) {
            break;
        }
        if let Ok(mut tally) = tally.lock() {
            let now = thread_list_now_ms();
            for diff in &diffs {
                match diff {
                    VectorDiff::Append { values } | VectorDiff::Reset { values } => {
                        values.iter().for_each(|item| tally.observe(item, now));
                    }
                    VectorDiff::PushFront { value }
                    | VectorDiff::PushBack { value }
                    | VectorDiff::Insert { value, .. }
                    | VectorDiff::Set { value, .. } => tally.observe(value, now),
                    _ => {}
                }
            }
        }
        emit_thread_list_snapshot(
            &events, &room_id, list_gen, lifecycle, &service, &tally, false,
        );
        if look_up_root_edits(&room, &service, &tally).await
            && registry.thread_list_current(list_gen, lifecycle)
        {
            emit_thread_list_snapshot(
                &events, &room_id, list_gen, lifecycle, &service, &tally, false,
            );
        }
    }
}

fn lock_tally(tally: &Mutex<ThreadTally>) -> std::sync::MutexGuard<'_, ThreadTally> {
    tally.lock().unwrap_or_else(|poisoned| poisoned.into_inner())
}

fn bundled_thread_count(raw: &matrix_sdk::ruma::serde::Raw<AnySyncTimelineEvent>) -> Option<u64> {
    raw.get_field::<serde_json::Value>("unsigned")
        .ok()
        .flatten()?
        .pointer("/m.relations/m.thread/count")?
        .as_u64()
}

pub(crate) fn is_redacted(raw: &matrix_sdk::ruma::serde::Raw<AnySyncTimelineEvent>) -> bool {
    raw.get_field::<serde_json::Value>("unsigned")
        .ok()
        .flatten()
        .is_some_and(|unsigned| unsigned.get("redacted_because").is_some())
}

/// `(origin_server_ts, event id)` of `edit` when the SDK's own rules accept it
/// as a replacement of the root.
fn valid_root_edit(
    root: &RootRecord,
    edit: &matrix_sdk::deserialized_responses::TimelineEvent,
    edit_encryption: Option<&matrix_sdk::deserialized_responses::EncryptionInfo>,
) -> Option<(u64, OwnedEventId)> {
    matrix_sdk::check_validity_of_replacement_events(
        &root.raw,
        root.encryption.as_deref(),
        edit.raw(),
        edit_encryption,
    )
    .ok()?;
    Some((edit.raw().get_field::<u64>("origin_server_ts").ok()??, edit.event_id()?.into()))
}

/// A listed root and its latest valid edit: the cached replacements and the
/// server's bundled one, which the SDK decrypts with the root. `None` when the
/// root could not be read, so the lookup is retried.
async fn look_up_root(
    room: &matrix_sdk::Room,
    root: &EventId,
) -> Option<(RootRecord, Option<RootEdit>)> {
    use matrix_sdk::deserialized_responses::{TimelineEvent, UnsignedEventLocation};
    use matrix_sdk::ruma::{events::relation::RelationType, serde::Raw};
    let (cache, _handles) = crate::sdk_room_cache(&room).await.ok()?;
    let (root_event, cached) = match cache
        .find_event_with_relations(root, Some(vec![RelationType::Replacement]))
        .await
    {
        Ok(Some(found)) => found,
        _ => (room.event(root, None).await.ok()?, Vec::new()),
    };
    let record = RootRecord {
        raw: root_event.raw().clone(),
        encryption: root_event.encryption_info().cloned(),
        redacted: is_redacted(root_event.raw()),
    };
    if record.redacted {
        return Some((record, None));
    }
    let mut candidates: Vec<_> = cached
        .into_iter()
        .map(|event| {
            let encryption = event.encryption_info().cloned();
            (event, encryption)
        })
        .collect();
    let bundled = root_event
        .raw()
        .get_field::<serde_json::Value>("unsigned")
        .ok()
        .flatten()
        .and_then(|unsigned| unsigned.pointer("/m.relations/m.replace").cloned())
        .and_then(|edit| Raw::from_json_string(edit.to_string()).ok());
    // A bundle can outlive the edit's redaction, which the cache applies.
    let bundled = match bundled {
        Some(edit) => match edit.get_field::<OwnedEventId>("event_id").ok().flatten() {
            Some(id) => match cache.find_event(&id).await {
                Ok(Some(cached)) if is_redacted(cached.raw()) => None,
                _ => Some(edit),
            },
            None => None,
        },
        None => None,
    };
    if let Some(bundled) = bundled {
        let encryption = root_event
            .kind
            .unsigned_encryption_map()
            .and_then(|map| map.get(&UnsignedEventLocation::RelationsReplace))
            .and_then(|result| result.encryption_info().cloned());
        candidates.push((TimelineEvent::from_plaintext(bundled), encryption));
    }
    let best = candidates
        .into_iter()
        .filter_map(|(event, encryption)| {
            let (ts, edit_id) = valid_root_edit(&record, &event, encryption.as_deref())?;
            Some((ts, edit_id, event))
        })
        .max_by(|a, b| a.0.cmp(&b.0).then_with(|| a.1.cmp(&b.1)));
    let edit = match best {
        Some((ts, edit_id, event)) => TimelineItemContent::from_event(room, event)
            .await
            .map(|content| RootEdit { ts, edit_id, content }),
        None => None,
    };
    Some((record, edit))
}

const ROOT_LOOKUPS_IN_FLIGHT: usize = 4;

async fn look_up_root_edits(
    room: &matrix_sdk::Room,
    service: &ThreadListService,
    tally: &Mutex<ThreadTally>,
) -> bool {
    let pending: Vec<OwnedEventId> = {
        let tally = lock_tally(tally);
        service
            .items()
            .into_iter()
            .map(|item| item.root_event.event_id)
            .chain(tally.fresh.iter().map(|(item, _)| item.root_event.event_id.clone()))
            .filter(|root| !tally.roots.contains_key(root))
            .collect()
    };
    if pending.is_empty() {
        return false;
    }
    let found: Vec<_> = futures_util::stream::iter(pending)
        .map(|root| async move {
            let found = look_up_root(room, &root).await;
            (root, found)
        })
        .buffer_unordered(ROOT_LOOKUPS_IN_FLIGHT)
        .collect()
        .await;
    let mut tally = lock_tally(tally);
    let mut changed = false;
    for (root, found) in found {
        let Some((record, edit)) = found else { continue };
        changed |= record.redacted;
        tally.roots.insert(root.clone(), record);
        if let Some(edit) = edit {
            changed |= tally.edit_root(&root, edit);
        }
    }
    changed
}

/// The next room event cache update, or `None` when updates were missed.
async fn next_cache_update(
    live: &mut Option<(
        matrix_sdk::event_cache::Subscriber<matrix_sdk::event_cache::RoomEventCacheUpdate>,
        Arc<matrix_sdk::event_cache::EventCacheDropHandles>,
    )>,
) -> Option<matrix_sdk::event_cache::RoomEventCacheUpdate> {
    use tokio::sync::broadcast::error::RecvError;
    loop {
        let Some((subscriber, _)) = live.as_mut() else {
            return std::future::pending().await;
        };
        match subscriber.recv().await {
            Ok(update) => return Some(update),
            Err(RecvError::Lagged(_)) => return None,
            Err(RecvError::Closed) => *live = None,
        }
    }
}

/// Applies edits and redactions of listed roots from the room event cache, as
/// `(changed, a root needs a new lookup)`. A redacted edit drops the root's
/// record so the lookup recomputes it.
async fn apply_live_root_edits(
    room: &matrix_sdk::Room,
    update: matrix_sdk::event_cache::RoomEventCacheUpdate,
    tally: &Mutex<ThreadTally>,
    replies: &mut Vec<matrix_sdk::deserialized_responses::TimelineEvent>,
) -> (bool, bool) {
    let matrix_sdk::event_cache::RoomEventCacheUpdate::UpdateTimelineEvents(update) = update
    else {
        return (false, false);
    };
    let mut changed = false;
    let mut relook = false;
    for diff in update.diffs {
        let added: Vec<_> = match diff {
            VectorDiff::Append { values } | VectorDiff::Reset { values } => {
                values.into_iter().collect()
            }
            VectorDiff::PushBack { value }
            | VectorDiff::PushFront { value }
            | VectorDiff::Insert { value, .. }
            | VectorDiff::Set { value, .. } => vec![value],
            _ => Vec::new(),
        };
        for event in added {
            let Some(id) = event.event_id().map(ToOwned::to_owned) else { continue };
            if matrix_sdk::serde_helpers::extract_thread_root(event.raw()).is_some() {
                replies.push(event.clone());
            }
            let candidate = {
                let mut guard = lock_tally(tally);
                let tally = &mut *guard;
                if is_redacted(event.raw()) {
                    if let Some(record) = tally.roots.get_mut(&id) {
                        if !record.redacted {
                            record.redacted = true;
                            tally.root_edits.remove(&id);
                            changed = true;
                        }
                    } else if let Some(root) = tally
                        .root_edits
                        .iter()
                        .find(|(_, edit)| edit.edit_id == id)
                        .map(|(root, _)| root.clone())
                    {
                        tally.root_edits.remove(&root);
                        tally.roots.remove(&root);
                        changed = true;
                        relook = true;
                    }
                    continue;
                }
                let target = event
                    .raw()
                    .get_field::<serde_json::Value>("content")
                    .ok()
                    .flatten()
                    .and_then(|content| {
                        EventId::parse(content.pointer("/m.relates_to/event_id")?.as_str()?).ok()
                    });
                target.and_then(|target| {
                    let record = tally.roots.get(&target)?;
                    let encryption = event.encryption_info().map(|info| &**info);
                    let (ts, edit_id) = valid_root_edit(record, &event, encryption)?;
                    Some((target, ts, edit_id))
                })
            };
            let Some((target, ts, edit_id)) = candidate else { continue };
            if let Some(content) = TimelineItemContent::from_event(room, event).await {
                changed |= lock_tally(tally).edit_root(&target, RootEdit { ts, edit_id, content });
            }
        }
    }
    (changed, relook)
}

async fn list_event(
    room: &matrix_sdk::Room,
    event: &matrix_sdk::deserialized_responses::TimelineEvent,
) -> Option<ThreadListItemEvent> {
    let raw = event.raw();
    let sender = raw.get_field::<OwnedUserId>("sender").ok()??;
    let timestamp = raw
        .get_field::<matrix_sdk::ruma::MilliSecondsSinceUnixEpoch>("origin_server_ts")
        .ok()??;
    let sender_profile = match room.get_member_no_sync(&sender).await {
        Ok(Some(member)) => TimelineDetails::Ready(matrix_sdk_ui::timeline::Profile {
            display_name: member.display_name().map(str::to_owned),
            display_name_ambiguous: member.name_ambiguous(),
            avatar_url: member.avatar_url().map(ToOwned::to_owned),
        }),
        _ => TimelineDetails::Unavailable,
    };
    Some(ThreadListItemEvent {
        event_id: event.event_id().map(Into::into)?,
        timestamp,
        is_own: sender == room.own_user_id(),
        sender,
        sender_profile,
        content: TimelineItemContent::from_event(room, event.clone()).await,
    })
}

const FRESH_ROOT_RETRY: std::time::Duration = std::time::Duration::from_secs(60);
const FRESH_ROOT_FAILURES_KEPT: usize = 256;

/// Lists threads whose first replies arrive while the list is open.
async fn adopt_new_threads(
    room: &matrix_sdk::Room,
    service: &ThreadListService,
    replies: Vec<matrix_sdk::deserialized_responses::TimelineEvent>,
    tally: &Mutex<ThreadTally>,
    opened_ms: u64,
) -> bool {
    if replies.is_empty() {
        return false;
    }
    let listed: HashSet<OwnedEventId> =
        service.items().into_iter().map(|item| item.root_event.event_id).collect();
    let mut changed = false;
    for reply in replies {
        let Some(root) = matrix_sdk::serde_helpers::extract_thread_root(reply.raw()) else {
            continue;
        };
        let (Some(reply_id), Some(ts)) = (
            reply.event_id().map(ToOwned::to_owned),
            reply.raw().get_field::<u64>("origin_server_ts").ok().flatten(),
        ) else {
            continue;
        };
        // Older replies are history being paginated, not a new thread.
        if listed.contains(&root) || ts.saturating_add(60_000) < opened_ms {
            continue;
        }
        let Some(latest) = list_event(room, &reply).await else { continue };
        let known = lock_tally(tally).fresh.iter().any(|(item, _)| item.root_event.event_id == root);
        let backing_off = lock_tally(tally)
            .failed_roots
            .get(&root)
            .is_some_and(|at| at.elapsed() < FRESH_ROOT_RETRY);
        if !known && !backing_off {
            // The server's copy bundles the thread's real reply count; an old
            // thread whose history we never loaded must not read as one reply.
            let fetched = tokio::time::timeout(
                std::time::Duration::from_secs(10),
                room.event(&root, None),
            )
            .await
            .ok()
            .and_then(Result::ok);
            let bundled = fetched.as_ref().and_then(|event| bundled_thread_count(event.raw()));
            let root_event = match fetched {
                Some(event) => Some(event),
                None => match crate::sdk_room_cache(&room).await {
                    Ok((cache, _handles)) => cache.find_event(&root).await.ok().flatten(),
                    Err(_) => None,
                },
            };
            let Some(root_event) = root_event else {
                let mut guard = lock_tally(tally);
                if guard.failed_roots.len() >= FRESH_ROOT_FAILURES_KEPT {
                    guard.failed_roots.clear();
                }
                guard.failed_roots.insert(root.clone(), std::time::Instant::now());
                continue;
            };
            let Some(root_item) = list_event(room, &root_event).await else { continue };
            let num_replies = u32::try_from(bundled.unwrap_or(0)).unwrap_or(u32::MAX);
            let counted: HashSet<OwnedEventId> =
                if num_replies > 0 { HashSet::from([reply_id.clone()]) } else { HashSet::new() };
            let item = ThreadListItem {
                root_event: root_item,
                latest_event: (num_replies > 0).then(|| latest.clone()),
                num_replies,
            };
            lock_tally(tally).fresh.insert(0, (item, counted));
            changed = true;
        }
        let mut guard = lock_tally(tally);
        let Some((item, counted)) =
            guard.fresh.iter_mut().find(|(item, _)| item.root_event.event_id == root)
        else {
            continue;
        };
        if counted.insert(reply_id) {
            item.num_replies = item.num_replies.saturating_add(1);
            if item.latest_event.as_ref().map_or(true, |known| latest.timestamp >= known.timestamp) {
                item.latest_event = Some(latest);
            }
            changed = true;
        }
    }
    changed
}

fn emit_thread_list_snapshot(
    events: &EventQueue,
    room_id: &str,
    list_gen: u64,
    lifecycle: u64,
    service: &ThreadListService,
    tally: &Mutex<ThreadTally>,
    failed: bool,
) {
    use matrix_sdk_ui::timeline::thread_list_service::ThreadListPaginationState;
    let now = thread_list_now_ms();
    let mut tally = tally.lock().unwrap_or_else(|poisoned| poisoned.into_inner());
    let items: Vec<serde_json::Value> = service
        .items()
        .iter()
        .map(|item| {
            tally.observe(item, now);
            let mut json = thread_list_item_to_json(&tally.corrected(item));
            if tally.root_media_spoiler(&item.root_event.event_id) {
                json["root_preview"] = spoiler_media_preview(item.root_event.content.as_ref()).into();
            }
            json
        })
        .collect();
    let listed: HashSet<OwnedEventId> =
        service.items().into_iter().map(|item| item.root_event.event_id).collect();
    let fresh: Vec<serde_json::Value> = tally
        .fresh
        .iter()
        .filter(|(item, _)| !listed.contains(&item.root_event.event_id))
        .map(|(item, _)| {
            let mut json = thread_list_item_to_json(&tally.corrected(item));
            if tally.root_media_spoiler(&item.root_event.event_id) {
                json["root_preview"] =
                    spoiler_media_preview(item.root_event.content.as_ref()).into();
            }
            json
        })
        .collect();
    let items: Vec<serde_json::Value> = fresh.into_iter().chain(items).collect();
    drop(tally);
    let end_reached = matches!(
        service.pagination_state(),
        ThreadListPaginationState::Idle { end_reached: true }
    );
    enqueue(
        events,
        json!({
            "type": "thread_list_reset",
            "room_id": room_id,
            "thread_list_generation": list_gen,
            "lifecycle": lifecycle,
            "end_reached": end_reached,
            "failed": failed,
            "items": items,
        }),
    );
}

/// A spoiler's caption is hidden with its media, so only the kind is shown.
fn spoiler_media_preview(content: Option<&TimelineItemContent>) -> String {
    let kind = match content.and_then(|c| c.as_msglike()).map(|m| &m.kind) {
        Some(MsgLikeKind::Message(message)) => message_summary(message.msgtype()).kind,
        _ => "media",
    };
    format!("[{kind}]")
}

fn thread_list_item_to_json(item: &ThreadListItem) -> serde_json::Value {
    let mut out = json!({
        "root_event_id": item.root_event.event_id.to_string(),
        "root_sender": item.root_event.sender.to_string(),
        "root_timestamp_ms": u64::from(item.root_event.timestamp.get()),
        // Long enough for a forum title line and its #tags.
        "root_preview": item
            .root_event
            .content
            .as_ref()
            .map(|c| content_preview_capped(c, 320))
            .unwrap_or_else(|| "[unsupported event]".to_owned()),
        "reply_count": item.num_replies,
    });
    if let TimelineDetails::Ready(profile) = &item.root_event.sender_profile {
        if let Some(name) = &profile.display_name {
            out["root_sender_name"] = name.clone().into();
        }
        if let Some(avatar) = &profile.avatar_url {
            out["root_sender_avatar_url"] = avatar.to_string().into();
        }
    }
    if let Some(latest) = &item.latest_event {
        out["latest_sender"] = latest.sender.to_string().into();
        out["latest_timestamp_ms"] =
            u64::from(latest.timestamp.get()).into();
        out["latest_preview"] = latest
            .content
            .as_ref()
            .map(content_preview)
            .unwrap_or_else(|| "[unsupported event]".to_owned())
            .into();
        if let TimelineDetails::Ready(profile) = &latest.sender_profile {
            if let Some(name) = &profile.display_name {
                out["latest_sender_name"] = name.clone().into();
            }
        }
    }
    out
}

const THREAD_SUBSCRIPTIONS_FEATURE: &str = "org.matrix.msc4306";

pub(crate) fn server_supports_thread_subscriptions(
    features: &std::collections::BTreeSet<matrix_sdk::ruma::api::FeatureFlag>,
) -> bool {
    features.contains(&matrix_sdk::ruma::api::FeatureFlag::from(THREAD_SUBSCRIPTIONS_FEATURE))
}

pub(crate) fn thread_root_of_content(content: &serde_json::Value) -> Option<&str> {
    let relation = content.get("m.relates_to")?;
    if relation.get("rel_type")?.as_str()? != "m.thread" {
        return None;
    }
    relation.get("event_id")?.as_str()
}

async fn watch_thread_send(
    client: &Client,
    room_id: &str,
) -> Option<tokio::sync::broadcast::Receiver<RoomSendQueueUpdate>> {
    let room = RoomId::parse(room_id).ok().and_then(|id| client.get_room(&id))?;
    room.send_queue().subscribe().await.ok().map(|(_, updates)| updates)
}

async fn watch_room_send(
    client: &Client,
    room_id: &str,
) -> Option<tokio::sync::broadcast::Receiver<RoomSendQueueUpdate>> {
    watch_thread_send(client, room_id).await
}

const THREAD_SEND_WATCH_SECS: u64 = 600;
const LOCAL_ECHO_WATCH_SECS: u64 = 5;
const POLL_START_EVENT_TYPE: &str = "org.matrix.msc3381.poll.start";
const POLL_SETTLE_WATCH_SECS: u64 = 600;

fn poll_start_txn(echo: matrix_sdk::send_queue::LocalEcho) -> Option<String> {
    use matrix_sdk::send_queue::LocalEchoContent;
    let LocalEchoContent::Event { serialized_event, .. } = echo.content else {
        return None;
    };
    let (_raw, event_type) = serialized_event.into_raw();
    (event_type == POLL_START_EVENT_TYPE).then(|| echo.transaction_id.to_string())
}

async fn watch_cached_poll_settles(
    room: matrix_sdk::Room,
    own_user: OwnedUserId,
    events: Arc<Mutex<VecDeque<String>>>,
    registry: Arc<TimelineRegistry>,
    lifecycle: u64,
) {
    use matrix_sdk::event_cache::RoomEventCacheUpdate;
    use tokio::{sync::broadcast::error::RecvError, time::{timeout_at, Instant}};

    let Ok((cache, _drop_handles)) = crate::sdk_room_cache(&room).await else {
        return;
    };
    let Ok((stored, mut updates)) = cache.subscribe().await else {
        return;
    };
    let mut reported = HashSet::new();
    let mut report = |event| {
        if registry.lifecycle_current(lifecycle) {
            emit_recovered_poll(&room, &own_user, &events, &mut reported, event);
        }
    };
    stored.into_iter().for_each(&mut report);
    while registry.lifecycle_current(lifecycle) {
        let wake = Instant::now() + std::time::Duration::from_secs(5);
        match timeout_at(wake, updates.recv()).await {
            Ok(Ok(RoomEventCacheUpdate::UpdateTimelineEvents(update))) => {
                for diff in update.diffs {
                    match diff {
                        VectorDiff::Append { values } | VectorDiff::Reset { values } => {
                            values.into_iter().for_each(&mut report);
                        }
                        VectorDiff::PushBack { value }
                        | VectorDiff::PushFront { value }
                        | VectorDiff::Insert { value, .. }
                        | VectorDiff::Set { value, .. } => report(value),
                        _ => {}
                    }
                }
            }
            Ok(Err(RecvError::Lagged(_))) => {
                if let Ok(stored) = cache.events().await {
                    stored.into_iter().for_each(&mut report);
                }
            }
            Ok(Err(RecvError::Closed)) => return,
            _ => {}
        }
    }
}

fn emit_recovered_poll(
    room: &matrix_sdk::Room,
    own_user: &UserId,
    events: &Arc<Mutex<VecDeque<String>>>,
    reported: &mut HashSet<OwnedEventId>,
    event: matrix_sdk::deserialized_responses::TimelineEvent,
) {
    #[derive(serde::Deserialize)]
    struct Unsigned {
        transaction_id: Option<matrix_sdk::ruma::OwnedTransactionId>,
    }

    let raw = event.raw();
    let kind = raw.get_field::<String>("type").ok().flatten();
    if !matches!(kind.as_deref(), Some(crate::stablepoll::START_TYPE | POLL_START_EVENT_TYPE))
        || event.sender().as_deref() != Some(own_user)
        || is_redacted(raw)
    {
        return;
    }
    let Some(transaction_id) = raw.get_field::<Unsigned>("unsigned").ok().flatten()
        .and_then(|unsigned| unsigned.transaction_id)
        .filter(|id| !id.as_str().is_empty())
    else {
        return;
    };
    let Some(event_id) = event.event_id() else {
        return;
    };
    if reported.insert(event_id.to_owned()) {
        enqueue(
            events,
            json!({
                "type": "poll_create_recovered",
                "transaction_id": transaction_id,
                "user_id": own_user,
                "room_id": room.room_id(),
                "event_id": event_id,
            }),
        );
    }
}

async fn watch_poll_sent(
    mut updates: tokio::sync::broadcast::Receiver<RoomSendQueueUpdate>,
    transaction_id: String,
    room_id: String,
    events: Arc<Mutex<VecDeque<String>>>,
) {
    use tokio::sync::broadcast::error::RecvError;
    let deadline = tokio::time::Instant::now()
        + std::time::Duration::from_secs(POLL_SETTLE_WATCH_SECS);
    loop {
        let update = match tokio::time::timeout_at(deadline, updates.recv()).await {
            Ok(Ok(update)) => update,
            Ok(Err(RecvError::Lagged(_))) => continue,
            Ok(Err(RecvError::Closed)) | Err(_) => return,
        };
        match update {
            RoomSendQueueUpdate::SentEvent { transaction_id: txn, event_id }
                if txn.as_str() == transaction_id.as_str() =>
            {
                enqueue(
                    &events,
                    json!({
                        "type": "poll_create_settled",
                        "transaction_id": transaction_id,
                        "room_id": room_id,
                        "event_id": event_id,
                    }),
                );
                return;
            }
            RoomSendQueueUpdate::CancelledLocalEvent { transaction_id: txn }
                if txn.as_str() == transaction_id.as_str() =>
            {
                return;
            }
            _ => {}
        }
    }
}

/// The SDK transaction id of the local echo this send just queued, so the
/// schedule can be tied to that exact submission.
async fn wait_for_local_echo_txn(
    updates: Option<tokio::sync::broadcast::Receiver<RoomSendQueueUpdate>>,
    expected: Option<&serde_json::Value>,
    thread_root: Option<&str>,
    room_id: &str,
    events: &Arc<Mutex<VecDeque<String>>>,
) -> String {
    use matrix_sdk::send_queue::LocalEchoContent;
    use tokio::sync::broadcast::error::RecvError;
    let Some(expected) = expected else {
        return String::new();
    };
    let Some(mut updates) = updates else {
        return String::new();
    };
    let deadline = tokio::time::Instant::now()
        + std::time::Duration::from_secs(LOCAL_ECHO_WATCH_SECS);
    loop {
        let update = match tokio::time::timeout_at(deadline, updates.recv()).await {
            Ok(Ok(update)) => update,
            Ok(Err(RecvError::Lagged(_))) => continue,
            Ok(Err(RecvError::Closed)) | Err(_) => return String::new(),
        };
        let RoomSendQueueUpdate::NewLocalEvent(echo) = update else { continue };
        let LocalEchoContent::Event { serialized_event, .. } = echo.content else {
            continue;
        };
        let (raw, _event_type) = serialized_event.into_raw();
        let Ok(content) = serde_json::from_str::<serde_json::Value>(raw.json().get()) else {
            continue;
        };
        if thread_root_of_content(&content) != thread_root {
            continue;
        }
        let mut echo_content = content;
        let mut wanted = expected.clone();
        if let Some(object) = echo_content.as_object_mut() {
            object.remove("m.relates_to");
        }
        if let Some(object) = wanted.as_object_mut() {
            object.remove("m.relates_to");
        }
        if echo_content != wanted {
            continue;
        }
        let transaction_id = echo.transaction_id.to_string();
        let room_id = room_id.to_owned();
        let events = Arc::clone(events);
        let settle_txn = transaction_id.clone();
        tokio::spawn(async move {
            watch_poll_sent(updates, settle_txn, room_id, events).await;
        });
        return transaction_id;
    }
}
// The vote path keeps an unanswered request instead of withdrawing it; tests
// take a short watch so the uncertain result is reachable.
#[cfg(test)]
const POLL_VOTE_WATCH_SECS: u64 = 1;
#[cfg(not(test))]
const POLL_VOTE_WATCH_SECS: u64 = THREAD_SEND_WATCH_SECS;

async fn wait_for_thread_send(
    mut updates: tokio::sync::broadcast::Receiver<RoomSendQueueUpdate>,
    root: &EventId,
) -> Option<OwnedEventId> {
    use matrix_sdk::send_queue::LocalEchoContent;
    use tokio::sync::broadcast::error::RecvError;
    let deadline = tokio::time::Instant::now()
        + std::time::Duration::from_secs(THREAD_SEND_WATCH_SECS);
    let mut ours: HashSet<matrix_sdk::ruma::OwnedTransactionId> = HashSet::new();
    loop {
        let update = match tokio::time::timeout_at(deadline, updates.recv()).await {
            Ok(Ok(update)) => update,
            Ok(Err(RecvError::Lagged(_))) => continue,
            Ok(Err(RecvError::Closed)) | Err(_) => return None,
        };
        match update {
            RoomSendQueueUpdate::NewLocalEvent(echo) => {
                let LocalEchoContent::Event { serialized_event, .. } = echo.content else {
                    continue;
                };
                let (raw, _event_type) = serialized_event.into_raw();
                let Ok(content) = serde_json::from_str::<serde_json::Value>(raw.json().get())
                else {
                    continue;
                };
                if thread_root_of_content(&content) == Some(root.as_str()) {
                    ours.insert(echo.transaction_id);
                }
            }
            RoomSendQueueUpdate::CancelledLocalEvent { transaction_id } => {
                ours.remove(&transaction_id);
            }
            RoomSendQueueUpdate::SentEvent { transaction_id, event_id }
                if ours.contains(&transaction_id) =>
            {
                return Some(event_id);
            }
            _ => {}
        }
    }
}

#[cfg(test)]
static POLL_LOOKUP_HOLD: std::sync::OnceLock<
    Mutex<HashMap<String, std::time::Duration>>,
> = std::sync::OnceLock::new();

#[cfg(test)]
pub(crate) fn hold_poll_lookup_for_test(
    room_id: &str,
    hold: std::time::Duration,
) {
    let holds = POLL_LOOKUP_HOLD.get_or_init(|| Mutex::new(HashMap::new()));
    if let Ok(mut holds) = holds.lock() {
        holds.insert(room_id.to_owned(), hold);
    }
}

#[cfg(test)]
fn poll_lookup_hold(room_id: &str) -> Option<std::time::Duration> {
    let holds = POLL_LOOKUP_HOLD.get_or_init(|| Mutex::new(HashMap::new()));
    holds
        .lock()
        .ok()
        .and_then(|holds| holds.get(room_id).copied())
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum PollCloseState {
    Open,
    Terminal,
    Unknown,
}

/// The poll creator and a moderator who may redact other users' events may
/// end a poll.
pub(crate) fn end_is_authorized(
    creator: &UserId,
    sender: &UserId,
    power_levels: Option<&matrix_sdk::ruma::events::room::power_levels::RoomPowerLevels>,
) -> bool {
    sender == creator
        || power_levels.is_some_and(|levels| {
            levels.user_can_redact_event_of_other(sender)
        })
}

/// The poll's real room/thread target: Open to end, Terminal when it is
/// already ended or redacted (or not in the requested thread), Unknown when
/// the room, membership or event could not be read.
async fn poll_start_state(
    client: &Client,
    room_id: &str,
    thread_root_id: &str,
    poll_id: &str,
) -> PollCloseState {
    let Ok(room_ref) = RoomId::parse(room_id) else {
        return PollCloseState::Unknown;
    };
    let Some(room) = client.get_room(&room_ref) else {
        return PollCloseState::Unknown;
    };
    if room.state() != matrix_sdk::RoomState::Joined {
        return PollCloseState::Unknown;
    }
    let Ok(id) = EventId::parse(poll_id) else {
        return PollCloseState::Unknown;
    };
    let Ok(start) = room.load_or_fetch_event(&id, None).await else {
        return PollCloseState::Unknown;
    };
    #[cfg(test)]
    if let Some(hold) = poll_lookup_hold(room_id) {
        if !hold.is_zero() {
            tokio::time::sleep(hold).await;
        }
    }
    if !start.event_id().is_some_and(|id| id.as_str() == poll_id) {
        return PollCloseState::Unknown;
    }
    let Some(kind) = start.raw().get_field::<String>("type").ok().flatten()
    else {
        return PollCloseState::Unknown;
    };
    if kind != crate::stablepoll::START_TYPE && kind != POLL_START_EVENT_TYPE {
        return PollCloseState::Unknown;
    }
    if is_redacted(start.raw()) {
        return PollCloseState::Terminal;
    }
    let wanted_thread = (!thread_root_id.is_empty()).then(|| thread_root_id.to_owned());
    if raw_thread_root(start.raw()) != wanted_thread {
        return PollCloseState::Terminal;
    }
    let Some(creator) = start.raw().get_field::<OwnedUserId>("sender").ok().flatten()
    else {
        return PollCloseState::Unknown;
    };
    use matrix_sdk::room::{IncludeRelations, RelationsOptions};
    use matrix_sdk::ruma::{api::Direction, UInt};
    let mut power_levels: Option<
        matrix_sdk::ruma::events::room::power_levels::RoomPowerLevels,
    > = None;
    let mut power_loaded = false;
    let mut from = None;
    loop {
        let options = RelationsOptions {
            from,
            dir: Direction::Backward,
            limit: Some(UInt::from(100u32)),
            include_relations: IncludeRelations::RelationsOfType(
                matrix_sdk::ruma::events::relation::RelationType::Reference,
            ),
            recurse: true,
        };
        let page = match room.relations(id.clone(), options).await {
            Ok(page) => page,
            Err(_) => return PollCloseState::Unknown,
        };
        for relation in &page.chunk {
            if is_redacted(relation.raw()) {
                continue;
            }
            if crate::stablepoll::relation_target(relation.raw()).as_deref()
                != Some(poll_id)
                || crate::stablepoll::relating(relation.raw())
                    .is_none_or(|relating| relating.selections.is_some())
            {
                continue;
            }
            let Some(sender) = relation
                .raw()
                .get_field::<OwnedUserId>("sender")
                .ok()
                .flatten()
            else {
                continue;
            };
            if sender == creator {
                return PollCloseState::Terminal;
            }
            if !power_loaded {
                power_levels = room.power_levels().await.ok();
                power_loaded = true;
            }
            let Some(levels) = power_levels.as_ref() else {
                // A possible moderator end with unreadable power levels is not
                // proof that the poll is still open.
                return PollCloseState::Unknown;
            };
            if end_is_authorized(&creator, &sender, Some(levels)) {
                return PollCloseState::Terminal;
            }
        }
        from = page.next_batch_token;
        if from.is_none() {
            return PollCloseState::Open;
        }
    }
}

async fn build_transient_thread_timeline(
    client: &Client,
    room_id: &str,
    root_event_id: &str,
) -> Option<Arc<Timeline>> {
    let room_ref = RoomId::parse(room_id).ok()?;
    let room = client.get_room(&room_ref)?;
    let root_ref = EventId::parse(root_event_id).ok()?;
    lightning_timeline_builder(&room)
        .with_focus(TimelineFocus::Thread { thread_id: root_ref })
        .build()
        .await
        .ok()
        .map(Arc::new)
}

fn diff_items(diff: &VectorDiff<Arc<TimelineItem>>) -> Vec<Arc<TimelineItem>> {
    match diff {
        VectorDiff::Append { values }
        | VectorDiff::Reset { values } => values.iter().cloned().collect(),
        VectorDiff::PushFront { value }
        | VectorDiff::PushBack { value }
        | VectorDiff::Insert { value, .. }
        | VectorDiff::Set { value, .. } => vec![Arc::clone(value)],
        VectorDiff::Clear
        | VectorDiff::PopFront
        | VectorDiff::PopBack
        | VectorDiff::Remove { .. }
        | VectorDiff::Truncate { .. } => Vec::new(),
    }
}

/// Whether a thread timeline row set holds a reply the panel shows (anything
/// but its root); such a row invalidates a count-only thread card.
fn shows_thread_reply<'a>(
    items: impl IntoIterator<Item = &'a Arc<TimelineItem>>,
    root: &str,
) -> bool {
    items.into_iter().any(|item| {
        item.as_event()
            .and_then(|event| event.event_id())
            .is_some_and(|id| id.as_str() != root)
    })
}

fn diff_to_json(
    room_id: &str,
    room_gen: u64,
    lifecycle: u64,
    diff: &VectorDiff<Arc<TimelineItem>>,
    own_user: &str,
    registry: &TimelineRegistry,
) -> serde_json::Value {
    let mut base = json!({
        "type": "timeline_diff",
        "room_id": room_id,
        "room_generation": room_gen,
        "lifecycle": lifecycle,
    });
    if let Some(stamp) = crate::sync_trace_stamp_ms() {
        base["trace_sdk_ms"] = stamp.into();
    }
    fill_diff_json(base, diff, own_user, registry)
}

pub(crate) struct LiveTail<T> {
    items: Vector<T>,
    lost: bool,
}

pub(crate) trait RemoteEventItem {
    fn is_remote_event(&self) -> bool;
}

impl RemoteEventItem for Arc<TimelineItem> {
    fn is_remote_event(&self) -> bool {
        self.as_event().is_some_and(|event| !event.is_local_echo())
    }
}

impl<T: Clone + RemoteEventItem> LiveTail<T> {
    pub(crate) fn new(items: Vector<T>) -> Self {
        Self { items, lost: false }
    }

    pub(crate) fn classify_and_apply(
        &mut self,
        diff: &VectorDiff<T>,
        arrived_live: impl Fn(&T) -> bool,
    ) -> Option<VectorDiff<T>> {
        let live = self.classify(diff, arrived_live);
        self.apply(diff);
        live
    }

    fn classify(
        &self,
        diff: &VectorDiff<T>,
        arrived_live: impl Fn(&T) -> bool,
    ) -> Option<VectorDiff<T>> {
        if self.lost {
            return None;
        }
        let VectorDiff::Insert { index, value } = diff else { return None };
        let len = self.items.len();
        if *index > len || !value.is_remote_event() {
            return None;
        }
        if self.items.iter().rev().take(len - *index).any(|item| item.is_remote_event()) {
            return None;
        }
        let follows_remote =
            self.items.iter().rev().skip(len - *index).any(|item| item.is_remote_event());
        if !follows_remote && !arrived_live(value) {
            return None;
        }
        Some(VectorDiff::PushBack { value: value.clone() })
    }

    pub(crate) fn decrypts_in_place(
        &self,
        diff: &VectorDiff<T>,
        is_utd: impl Fn(&T) -> bool,
        event_id: impl Fn(&T) -> Option<String>,
    ) -> bool {
        if self.lost {
            return false;
        }
        let VectorDiff::Set { index, value } = diff else { return false };
        let Some(previous) = self.items.get(*index) else { return false };
        if !is_utd(previous) || is_utd(value) {
            return false;
        }
        match (event_id(previous), event_id(value)) {
            (Some(before), Some(after)) => before == after,
            _ => false,
        }
    }

    fn items(&self) -> Option<&Vector<T>> {
        (!self.lost).then_some(&self.items)
    }

    /// Rows in the order already delivered to the mirror, with their indices.
    fn rows_where(&self, mut predicate: impl FnMut(&T) -> bool) -> Vec<(usize, T)> {
        let Some(items) = self.items() else { return Vec::new() };
        items
            .iter()
            .enumerate()
            .filter(|(_, item)| predicate(item))
            .map(|(index, item)| (index, item.clone()))
            .collect()
    }

    fn apply(&mut self, diff: &VectorDiff<T>) {
        if self.lost {
            return;
        }
        let len = self.items.len();
        let in_range = match diff {
            VectorDiff::Insert { index, .. } => *index <= len,
            VectorDiff::Set { index, .. } | VectorDiff::Remove { index } => *index < len,
            VectorDiff::Truncate { length } => *length <= len,
            _ => true,
        };
        if !in_range {
            self.lost = true;
            self.items.clear();
            return;
        }
        diff.clone().apply(&mut self.items);
    }
}

impl LiveTail<Arc<TimelineItem>> {
    fn thread_roots(&self) -> Vec<(usize, Arc<TimelineItem>)> {
        self.rows_where(item_is_thread_root)
    }

    fn find_event(&self, event_id: &str) -> Option<(usize, Arc<TimelineItem>)> {
        self.items()?.iter().enumerate().find_map(|(index, item)| {
            (item.as_event()?.event_id()?.as_str() == event_id)
                .then(|| (index, Arc::clone(item)))
        })
    }

    fn thread_roots_flipped_by(
        &self,
        before: Option<u64>,
        after: Option<u64>,
    ) -> Vec<(usize, Arc<TimelineItem>)> {
        let Some(items) = self.items() else { return Vec::new() };
        items
            .iter()
            .enumerate()
            .filter(|(_, item)| {
                thread_latest_reply_ts(item)
                    .is_some_and(|ts| cover_flips(before, after, ts))
            })
            .map(|(index, item)| (index, Arc::clone(item)))
            .collect()
    }
}

fn item_is_thread_root(item: &Arc<TimelineItem>) -> bool {
    item.as_event().is_some_and(|event| {
        matches!(event.content(), TimelineItemContent::MsgLike(msg_like)
            if msg_like.thread_summary.is_some())
    })
}

fn thread_latest_reply_ts(item: &TimelineItem) -> Option<u64> {
    let TimelineItemContent::MsgLike(msg_like) = item.as_event()?.content() else {
        return None;
    };
    let summary = msg_like.thread_summary.as_ref()?;
    match &summary.latest_event {
        TimelineDetails::Ready(latest) => Some(u64::from(latest.timestamp.get())),
        _ => None,
    }
}

fn cover_flips(before: Option<u64>, after: Option<u64>, latest_reply_ts_ms: u64) -> bool {
    thread_latest_reply_read(false, false, latest_reply_ts_ms, before)
        != thread_latest_reply_read(false, false, latest_reply_ts_ms, after)
}

fn mark_live_insert<'a>(
    diff: &'a VectorDiff<Arc<TimelineItem>>,
    live_insert: Option<&'a VectorDiff<Arc<TimelineItem>>>,
    value: &mut serde_json::Value,
) -> &'a VectorDiff<Arc<TimelineItem>> {
    match live_insert {
        Some(as_append) => {
            if let Some(object) = value.as_object_mut() {
                object.insert("live_append".to_owned(), true.into());
            }
            as_append
        }
        None => diff,
    }
}

fn arrived_since_open(
    item: &Arc<TimelineItem>,
    opened: crate::syncnotify::Now,
    now: crate::syncnotify::Now,
) -> bool {
    crate::push_verdict::item_facts(item)
        .is_some_and(|facts| !crate::push_verdict::arrived_before(&facts, opened, now))
}

fn item_is_utd(item: &Arc<TimelineItem>) -> bool {
    item.as_event().is_some_and(|event| {
        matches!(
            event.content(),
            TimelineItemContent::MsgLike(msg_like)
                if matches!(msg_like.kind, MsgLikeKind::UnableToDecrypt(_))
        )
    })
}

fn item_event_id(item: &Arc<TimelineItem>) -> Option<String> {
    item.as_event().and_then(|event| event.event_id()).map(|id| id.to_string())
}

/// A wedge rebuilt from the send-queue store keeps only the error's text. Read
/// a recognizable ruma server refusal instead of guessing from arbitrary text.
fn server_refusal_status(msg: &str) -> Option<u16> {
    let msg = msg.strip_prefix("Other unrecoverable error: ").unwrap_or(msg);
    let msg = msg.strip_prefix("the server returned an error: ").unwrap_or(msg);
    let rest = msg.strip_prefix('[')?;
    let code: u16 = rest.get(..3)?.parse().ok()?;
    rest.get(3..)?.starts_with(" / ").then_some(code)
}

fn server_refused(error: &matrix_sdk::Error) -> bool {
    match error {
        matrix_sdk::Error::SendQueueWedgeError(wedge) => match &**wedge {
            matrix_sdk::QueueWedgeError::GenericApiError { msg } => {
                matches!(server_refusal_status(msg), Some(400..=499))
            }
            _ => false,
        },
        _ => crate::roomaction::failure_reason(error).starts_with("http_"),
    }
}

/// A send refused with 403 in a room the server no longer lists as joined is
/// "room_gone"; only a recognizable 403 sets the probe.
fn send_refused_with_403(error: &matrix_sdk::Error) -> bool {
    match error {
        matrix_sdk::Error::SendQueueWedgeError(wedge) => match &**wedge {
            matrix_sdk::QueueWedgeError::GenericApiError { msg } => {
                server_refusal_status(msg) == Some(403)
            }
            _ => false,
        },
        _ => crate::roomaction::failure_reason(error).starts_with("http_403_"),
    }
}

struct SendFailure {
    category: &'static str,
    users: Vec<String>,
}

fn send_failure(error: &matrix_sdk::Error, is_recoverable: bool) -> SendFailure {
    if let Some(refusal) = crate::rooms::send_policy_refusal(error) {
        return SendFailure { category: refusal.category, users: refusal.users };
    }
    let category = if is_recoverable {
        "network"
    } else if server_refused(error) || matches!(error, matrix_sdk::Error::Http(_)) {
        "rejected"
    } else {
        "unknown"
    };
    SendFailure { category, users: Vec::new() }
}

/// A send refused with 403 in a room the server no longer lists as joined is
/// "room_gone"; the probe runs only when such a row is present. Every emitter of
/// event rows must pass them through here so `send_forbidden` never reaches C++.
pub(crate) async fn annotate_room_gone(room: &matrix_sdk::Room, value: &mut serde_json::Value) {
    let Some(diff) = value.as_object_mut() else { return };
    let mut slots: Vec<&mut serde_json::Value> = Vec::new();
    for (key, entry) in diff.iter_mut() {
        match (key.as_str(), entry) {
            ("item", item) => slots.push(item),
            ("items", serde_json::Value::Array(items)) => slots.extend(items.iter_mut()),
            _ => {}
        }
    }
    annotate_room_gone_slots(room, slots).await;
}

pub(crate) async fn annotate_room_gone_rows(room: &matrix_sdk::Room, rows: &mut [serde_json::Value]) {
    annotate_room_gone_slots(room, rows.iter_mut().collect()).await;
}

async fn annotate_room_gone_slots(room: &matrix_sdk::Room, mut slots: Vec<&mut serde_json::Value>) {
    skip_hidden_thread_replies(room, &mut slots).await;
    for slot in slots.iter_mut() {
        if slot.get("reply_to_media_key").is_none() {
            continue;
        }
        let Some(id) = slot
            .get("reply_to_event_id")
            .and_then(|id| id.as_str())
            .and_then(|id| EventId::parse(id).ok())
        else {
            continue;
        };
        crate::spoiler::learn_cached_spoiler(room, &id).await;
        if crate::spoiler::replied_spoiler_state(id.as_str()) != Some(false) {
            if let Some(slot) = slot.as_object_mut() {
                slot.remove("reply_to_media_key");
            }
        }
    }
    slots.retain(|slot| slot.get("send_forbidden").is_some());
    if slots.is_empty() {
        return;
    }
    let gone = crate::invites::server_dropped_room(room).await;
    for slot in slots {
        let Some(slot) = slot.as_object_mut() else { continue };
        slot.remove("send_forbidden");
        if gone {
            slot.insert("send_error".to_owned(), "room_gone".into());
        }
    }
}

type ThreadSummaryKey = (u64, u64, String);

struct HiddenReplies {
    hidden: u64,
    /// Replaces the summary's latest reply when that reply is hidden; empty
    /// when no shown reply is cached.
    latest: Option<serde_json::Map<String, serde_json::Value>>,
}

const HIDDEN_THREAD_REPLIES_KEPT: usize = 256;
/// A shown reply can reach the store without changing the summary (the thread
/// panel's pagination), so an answer that found none is re-read after this.
const UNRESOLVED_THREAD_REPLY_TTL: std::time::Duration = std::time::Duration::from_secs(5);
#[derive(PartialEq, Eq)]
struct HiddenReplySource {
    user: OwnedUserId,
    device: OwnedDeviceId,
    room: OwnedRoomId,
    root: String,
}

impl HiddenReplySource {
    fn new(room: &matrix_sdk::Room, root: &str) -> Option<Self> {
        let client = room.client();
        Some(Self {
            user: client.user_id()?.to_owned(),
            device: client.device_id()?.to_owned(),
            room: room.room_id().to_owned(),
            root: root.to_owned(),
        })
    }
}

type KeptHiddenReplies = (HiddenReplySource, ThreadSummaryKey, Arc<HiddenReplies>, Option<std::time::Instant>);
static HIDDEN_THREAD_REPLIES: Mutex<VecDeque<KeptHiddenReplies>> = Mutex::new(VecDeque::new());
#[cfg(test)]
pub(crate) static HIDDEN_THREAD_REPLY_READS: Mutex<Vec<String>> = Mutex::new(Vec::new());

/// Removes only count-only answers; returns whether any were removed.
fn forget_hidden_thread_replies(room: &matrix_sdk::Room, root: &str) -> bool {
    let Some(source) = HiddenReplySource::new(room, root) else { return false };
    let Ok(mut kept) = HIDDEN_THREAD_REPLIES.lock() else {
        return false;
    };
    let before = kept.len();
    kept.retain(|(known, _, _, until)| *known != source || until.is_none());
    kept.len() != before
}

const THREAD_LATEST_FIELDS: [&str; 6] = [
    "thread_latest_preview",
    "thread_latest_kind",
    "thread_latest_sender",
    "thread_latest_timestamp_ms",
    "thread_latest_sender_display_name",
    "thread_latest_sender_avatar_url",
];

/// The SDK's thread summary counts every `m.thread` relation, but the thread
/// panel never shows a hidden event, so the card leaves out the cached ones.
async fn skip_hidden_thread_replies(room: &matrix_sdk::Room, slots: &mut [&mut serde_json::Value]) {
    for slot in slots.iter_mut() {
        let Some(count) = slot.get("thread_reply_count").and_then(|c| c.as_u64()) else {
            continue;
        };
        let Some(root) = slot
            .get("event_id")
            .and_then(|id| id.as_str())
            .and_then(|id| EventId::parse(id).ok())
        else {
            continue;
        };
        let latest_ts = slot.get("thread_latest_timestamp_ms").and_then(|t| t.as_u64());
        let latest_kind = slot
            .get("thread_latest_kind")
            .and_then(|k| k.as_str())
            .unwrap_or_default()
            .to_owned();
        let key = (count, latest_ts.unwrap_or(0), latest_kind);
        let Some(skip) = hidden_thread_replies(room, &root, key, latest_ts).await else {
            continue;
        };
        let Some(slot) = slot.as_object_mut() else { continue };
        slot.insert("thread_reply_count".to_owned(), count.saturating_sub(skip.hidden).into());
        if let Some(latest) = &skip.latest {
            for field in THREAD_LATEST_FIELDS {
                slot.remove(field);
            }
            slot.extend(latest.clone());
        }
    }
}

async fn hidden_thread_replies(
    room: &matrix_sdk::Room,
    root: &EventId,
    key: ThreadSummaryKey,
    latest_ts: Option<u64>,
) -> Option<Arc<HiddenReplies>> {
    use matrix_sdk::ruma::events::relation::RelationType;
    let source = HiddenReplySource::new(room, root.as_str())?;
    let now = std::time::Instant::now();
    if let Some(known) = HIDDEN_THREAD_REPLIES.lock().ok()?.iter().find_map(|(known, k, v, until)| {
        (*known == source && *k == key && until.map_or(true, |until| now < until))
            .then(|| Arc::clone(v))
    }) {
        return Some(known);
    }
    #[cfg(test)]
    {
        if let Ok(mut reads) = HIDDEN_THREAD_REPLY_READS.lock() {
            reads.push(root.to_string());
        }
    }
    let client = room.client();
    let event_cache = client.event_cache().expect("event cache");
    let (thread_cache, _handles) = event_cache.thread(room.room_id(), root).await.ok()?;
    let (_, replies) = thread_cache
        .find_event_with_relations(root, Some(vec![RelationType::Thread]))
        .await
        .ok()??;
    // The UI drops a hidden latest reply from its summary, so ask the thread
    // cache which event is latest instead of relying on `latest_ts` alone.
    let cached_latest = event_cache
        .thread_info(room.room_id(), root)
        .await
        .ok()
        .flatten()
        .and_then(|info| info.latest_event);
    let rules = room.clone_info().room_version_rules_or_default();
    let mut hidden = 0u64;
    let mut latest_hidden = false;
    let mut newest_shown: Option<AnySyncTimelineEvent> = None;
    for reply in &replies {
        let Ok(event) = reply.raw().deserialize() else { continue };
        let ts = u64::from(event.origin_server_ts().get());
        let is_latest = latest_ts == Some(ts)
            || cached_latest
                .as_ref()
                .is_some_and(|id| id.as_str() == event.event_id().as_str());
        if shown_by_filter(&event, &rules, false) {
            if newest_shown
                .as_ref()
                .map_or(true, |known| ts >= u64::from(known.origin_server_ts().get()))
            {
                newest_shown = Some(event);
            }
        } else {
            hidden += 1;
            latest_hidden |= is_latest;
        }
    }
    let latest = if latest_hidden || latest_ts.is_none() {
        let mut fields = serde_json::Map::new();
        if let Some(event) = newest_shown {
            let (kind, preview) = raw_reply_kind_and_preview(&event);
            fields.insert("thread_latest_kind".to_owned(), kind.into());
            fields.insert("thread_latest_preview".to_owned(), preview.into());
            fields.insert("thread_latest_sender".to_owned(), event.sender().to_string().into());
            fields.insert(
                "thread_latest_timestamp_ms".to_owned(),
                u64::from(event.origin_server_ts().get()).into(),
            );
            if let Ok(Some(member)) = room.get_member_no_sync(event.sender()).await {
                if let Some(name) = member.display_name() {
                    fields.insert("thread_latest_sender_display_name".to_owned(), name.into());
                }
                if let Some(avatar) = member.avatar_url() {
                    fields.insert(
                        "thread_latest_sender_avatar_url".to_owned(),
                        avatar.to_string().into(),
                    );
                }
            }
        }
        Some(fields)
    } else {
        None
    };
    let until = latest.as_ref().is_some_and(|fields| fields.is_empty())
        .then(|| now + UNRESOLVED_THREAD_REPLY_TTL);
    let answer = Arc::new(HiddenReplies { hidden, latest });
    if let Ok(mut kept) = HIDDEN_THREAD_REPLIES.lock() {
        kept.retain(|(known, _, _, _)| *known != source);
        if kept.len() >= HIDDEN_THREAD_REPLIES_KEPT {
            kept.pop_front();
        }
        kept.push_back((source, key, Arc::clone(&answer), until));
    }
    Some(answer)
}

fn raw_reply_kind_and_preview(event: &AnySyncTimelineEvent) -> (&'static str, String) {
    use matrix_sdk::ruma::events::{AnySyncMessageLikeEvent as M, SyncMessageLikeEvent};
    let AnySyncTimelineEvent::MessageLike(message) = event else {
        return ("unsupported", String::new());
    };
    if message.original_content().is_none() {
        return ("redacted", String::new());
    }
    match message {
        M::RoomMessage(SyncMessageLikeEvent::Original(m)) => {
            let text = message_preview_text(&m.content.msgtype);
            let preview = if text.chars().count() > 80 {
                text.chars().take(80).chain(['\u{2026}']).collect()
            } else {
                text
            };
            (message_summary(&m.content.msgtype).kind, preview)
        }
        M::RoomEncrypted(_) => ("encrypted", String::new()),
        M::Sticker(_) => ("sticker", String::new()),
        M::PollStart(_) | M::UnstablePollStart(_) => ("poll", String::new()),
        _ => ("unsupported", String::new()),
    }
}

fn annotate_decrypted_set(
    diff: &VectorDiff<Arc<TimelineItem>>,
    value: &mut serde_json::Value,
    opened: crate::syncnotify::Now,
    now: crate::syncnotify::Now,
) {
    let VectorDiff::Set { value: item, .. } = diff else { return };
    if !arrived_since_open(item, opened, now) {
        if let Some(slot) = value.get_mut("item").and_then(|slot| slot.as_object_mut()) {
            slot.insert("backlog".to_owned(), true.into());
        }
    }
}

async fn annotate_snapshot_verdicts<'a, I>(
    room: &matrix_sdk::Room,
    fallback_verdicts: &crate::push_verdict::SyncVerdicts,
    items: I,
    snapshot: &mut [serde_json::Value],
) where
    I: IntoIterator<Item = &'a Arc<TimelineItem>>,
{
    let context = room.push_context().await.ok().flatten();
    for (item, slot) in items.into_iter().zip(snapshot.iter_mut()) {
        let Some(raw) = item.as_event().and_then(|event| event.original_json()) else {
            continue;
        };
        let verdict = crate::push_verdict::for_timeline_json(
            room, context.as_ref(), fallback_verdicts, raw.json(),
        ).await;
        crate::push_verdict::PushVerdict::write_room_mention(
            fallback_verdicts.room_mention_rule_matched(room, raw.json(), verdict).await,
            slot,
        );
        crate::push_verdict::PushVerdict::write(verdict, slot);
    }
}

async fn annotate_push_verdicts(
    room: &matrix_sdk::Room,
    fallback_verdicts: &crate::push_verdict::SyncVerdicts,
    context: &mut Option<Option<matrix_sdk::room::PushContext>>,
    diff: &VectorDiff<Arc<TimelineItem>>,
    value: &mut serde_json::Value,
) {
    for (item, slot) in crate::push_verdict::event_slots(diff, value) {
        let Some(event) = item.as_event() else { continue };
        if event.original_json().is_none() {
            continue;
        }
        if context.is_none() {
            *context = Some(room.push_context().await.ok().flatten());
        }
        let raw = event.original_json().expect("remote timeline item has original JSON");
        let verdict = crate::push_verdict::for_timeline_json(
            room, context.as_ref().and_then(Option::as_ref), fallback_verdicts, raw.json(),
        ).await;
        crate::push_verdict::PushVerdict::write_room_mention(
            fallback_verdicts.room_mention_rule_matched(room, raw.json(), verdict).await,
            slot,
        );
        crate::push_verdict::PushVerdict::write(verdict, slot);
    }
}

fn fill_diff_json(
    envelope: serde_json::Value,
    diff: &VectorDiff<Arc<TimelineItem>>,
    own_user: &str,
    registry: &TimelineRegistry,
) -> serde_json::Value {
    let room_id = envelope
        .get("room_id")
        .and_then(|value| value.as_str())
        .unwrap_or_default()
        .to_owned();
    let room_id = room_id.as_str();
    let base = |op: &str| {
        let mut v = envelope.clone();
        v["op"] = op.into();
        v
    };
    match diff {
        VectorDiff::Append { values } => {
            let mut v = base("append");
            v["items"] = values.iter().map(|i| item_to_json(i, room_id, own_user, registry)).collect();
            v
        }
        VectorDiff::PushBack { value } => {
            let mut v = base("push_back");
            v["item"] = item_to_json(value, room_id, own_user, registry);
            v
        }
        VectorDiff::PushFront { value } => {
            let mut v = base("push_front");
            v["item"] = item_to_json(value, room_id, own_user, registry);
            v
        }
        VectorDiff::Insert { index, value } => {
            let mut v = base("insert");
            v["index"] = (*index).into();
            v["item"] = item_to_json(value, room_id, own_user, registry);
            v
        }
        VectorDiff::Set { index, value } => {
            let mut v = base("set");
            v["index"] = (*index).into();
            v["item"] = item_to_json(value, room_id, own_user, registry);
            v
        }
        VectorDiff::Remove { index } => {
            let mut v = base("remove");
            v["index"] = (*index).into();
            v
        }
        VectorDiff::PopFront => base("pop_front"),
        VectorDiff::PopBack => base("pop_back"),
        VectorDiff::Clear => base("clear"),
        VectorDiff::Truncate { length } => {
            let mut v = base("truncate");
            v["length"] = (*length).into();
            v
        }
        VectorDiff::Reset { values } => {
            let mut v = base("reset");
            v["items"] = values.iter().map(|i| item_to_json(i, room_id, own_user, registry)).collect();
            v
        }
    }
}

// A jumped-to event is held only by the context timeline.
async fn timeline_holding(
    live: Arc<Timeline>,
    context: Option<Arc<Timeline>>,
    event_id: &EventId,
) -> Arc<Timeline> {
    match context {
        Some(context) if live.item_by_event_id(event_id).await.is_none() => context,
        _ => live,
    }
}

const REPLY_DETAIL_FETCH_BURST: usize = 8;

fn fetch_missing_reply_details<'a, I>(
    timeline: &Arc<Timeline>,
    items: I,
    fetched: &Arc<Mutex<HashSet<String>>>,
) where
    I: IntoIterator<Item = &'a Arc<TimelineItem>>,
{
    let mut wanted: Vec<(OwnedEventId, OwnedEventId)> = Vec::new();
    for item in items {
        let TimelineItemKind::Event(event) = item.kind() else { continue };
        let TimelineItemContent::MsgLike(msg_like) = event.content() else { continue };
        let Some(reply) = &msg_like.in_reply_to else { continue };
        if event.original_json().is_some_and(is_thread_reply_fallback) {
            continue;
        }
        if !matches!(reply.event, TimelineDetails::Unavailable) {
            continue;
        }
        // A sent local echo has an event id the SDK refuses to fetch for;
        // recording it here would skip the remote echo that replaces it.
        if event.is_local_echo() {
            continue;
        }
        let Some(event_id) = event.event_id() else { continue };
        let key = event_id.to_string();
        match fetched.lock() {
            Ok(mut guard) => {
                if !guard.insert(key) {
                    continue;
                }
            }
            Err(_) => continue,
        }
        wanted.push((event_id.to_owned(), reply.event_id.clone()));
        if wanted.len() >= REPLY_DETAIL_FETCH_BURST {
            break;
        }
    }
    if wanted.is_empty() {
        return;
    }
    let timeline = Arc::clone(timeline);
    let fetched = Arc::clone(fetched);
    tokio::spawn(async move {
        for (event_id, target_id) in wanted {
            // Before the fetch: the row it re-emits is annotated from this.
            crate::spoiler::learn_replied_spoiler(timeline.room(), &target_id).await;
            // The SDK re-emits an event it already holds (a synced copy of a
            // sent reply) with fresh, unfetched details, so release it after
            // Ok. An Err (item gone, unsupported) stays recorded; a network
            // failure returns Ok as Error, which the Unavailable filter skips.
            if timeline.fetch_details_for_event(&event_id).await.is_ok() {
                if let Ok(mut guard) = fetched.lock() {
                    guard.remove(event_id.as_str());
                }
            }
        }
    });
}

pub(crate) fn thread_latest_reply_read(
    sent_by_us: bool,
    threaded_receipt_on_latest: bool,
    latest_reply_ts_ms: u64,
    unthreaded_cover_ms: Option<u64>,
) -> bool {
    sent_by_us
        || threaded_receipt_on_latest
        || unthreaded_cover_ms.is_some_and(|cover| cover >= latest_reply_ts_ms)
}

fn thread_latest_reply_unread(
    sent_by_us: bool,
    threaded_receipt_on_latest: bool,
    latest_reply_ts_ms: u64,
    unthreaded_cover_ms: Option<u64>,
) -> bool {
    !thread_latest_reply_read(
        sent_by_us,
        threaded_receipt_on_latest,
        latest_reply_ts_ms,
        unthreaded_cover_ms,
    )
}

async fn load_unthreaded_read_cover(room: &matrix_sdk::Room, own_user: &UserId) -> Option<u64> {
    use matrix_sdk::ruma::events::receipt::{ReceiptThread, ReceiptType as StoredReceipt};
    let mut cover: Option<u64> = None;
    let mut cache: Option<matrix_sdk::event_cache::RoomEventCache> = None;
    let mut _drop_handles = None;
    for receipt_type in [StoredReceipt::Read, StoredReceipt::ReadPrivate] {
        let Ok(Some((event_id, _receipt))) = room
            .load_user_receipt(receipt_type, &ReceiptThread::Unthreaded, own_user)
            .await
        else {
            continue;
        };
        if cache.is_none() {
            let Ok((room_cache, handles)) = crate::sdk_room_cache(&room).await else { return cover };
            cache = Some(room_cache);
            _drop_handles = Some(handles);
        }
        let Some(room_cache) = cache.as_ref() else { continue };
        let Ok(Some(event)) = room_cache.find_event(&event_id).await else { continue };
        if let Some(ts) = event.timestamp() {
            let ts = u64::from(ts.get());
            cover = Some(cover.map_or(ts, |current| current.max(ts)));
        }
    }
    cover
}

/// The thread roots in a batch, which are the only items whose read state
/// comes from thread receipts.
fn thread_roots_in<'a>(items: impl IntoIterator<Item = &'a TimelineItem>) -> Vec<OwnedEventId> {
    items
        .into_iter()
        .filter_map(|item| {
            let event = item.as_event()?;
            let TimelineItemContent::MsgLike(msg_like) = event.content() else { return None };
            msg_like.thread_summary.as_ref()?;
            event.event_id().map(ToOwned::to_owned)
        })
        .collect()
}

/// Our own public and private thread receipts, keyed by thread root, for the
/// rows `event_item_to_json` builds outside a thread timeline.
async fn load_thread_read_targets_for_root(
    room: &matrix_sdk::Room,
    root: OwnedEventId,
    own_user: &UserId,
) -> Vec<String> {
    use matrix_sdk::ruma::events::receipt::{ReceiptThread, ReceiptType as StoredReceipt};
    let mut targets = Vec::new();
    for receipt_type in [StoredReceipt::Read, StoredReceipt::ReadPrivate] {
        if let Ok(Some((event_id, _receipt))) = room
            .load_user_receipt(receipt_type, &ReceiptThread::Thread(root.clone()), own_user)
            .await
        {
            targets.push(event_id.to_string());
        }
    }
    targets
}

/// Publish each loaded receipt only while the view that asked for it is still
/// current; a read that finishes after a view/lifecycle switch is dropped.
async fn publish_thread_read_targets<F, Fut>(
    room_id: &str,
    roots: impl IntoIterator<Item = OwnedEventId>,
    registry: &TimelineRegistry,
    is_current: impl Fn() -> bool,
    mut load: F,
) -> bool
where
    F: FnMut(OwnedEventId) -> Fut,
    Fut: std::future::Future<Output = Vec<String>>,
{
    let mut changed = false;
    for root in roots {
        let targets = load(root.clone()).await;
        if !is_current() {
            return false;
        }
        changed |= registry.set_thread_read_targets(room_id, root.as_str(), targets);
    }
    changed
}

async fn load_thread_read_targets(
    room: &matrix_sdk::Room,
    roots: impl IntoIterator<Item = OwnedEventId>,
    own_user: &UserId,
    registry: &TimelineRegistry,
    is_current: impl Fn() -> bool,
) -> bool {
    let room_id = room.room_id().as_str().to_owned();
    publish_thread_read_targets(
        &room_id,
        roots,
        registry,
        is_current,
        |root| async move { load_thread_read_targets_for_root(room, root, own_user).await },
    )
    .await
}

fn item_to_json(
    item: &TimelineItem,
    room_id: &str,
    own_user: &str,
    registry: &TimelineRegistry,
) -> serde_json::Value {
    match item.kind() {
        TimelineItemKind::Virtual(virt) => {
            let (kind, ts) = match virt {
                VirtualTimelineItem::DateDivider(ts) => ("date_divider", u64::from(ts.get())),
                VirtualTimelineItem::ReadMarker => ("read_marker", 0),
                VirtualTimelineItem::TimelineStart => ("timeline_start", 0),
            };
            json!({
                "item_id": item.unique_id().0,
                "kind": kind,
                "timestamp_ms": ts,
            })
        }
        TimelineItemKind::Event(event) => {
            event_item_to_json(&item.unique_id().0, event, room_id, own_user, registry)
        }
    }
}

const READ_BY_CAP: usize = 16;

fn read_by_json<'a>(
    receipts: impl IntoIterator<Item = (&'a OwnedUserId, &'a Receipt)>,
) -> (Vec<serde_json::Value>, usize) {
    let mut entries: Vec<(Option<u64>, String)> = receipts
        .into_iter()
        .map(|(user_id, receipt)| {
            (
                receipt.ts.map(|ts| u64::from(ts.get())),
                user_id.to_string(),
            )
        })
        .collect();
    let total = entries.len();
    entries.sort_by(|a, b| b.0.unwrap_or(0).cmp(&a.0.unwrap_or(0)));
    entries.truncate(READ_BY_CAP);
    let serialized = entries
        .into_iter()
        .map(|(ts, user_id)| json!({ "user_id": user_id, "ts": ts }))
        .collect();
    (serialized, total)
}

const REACTION_SENDER_CAP: usize = 16;

const REACTION_SENDER_MAX_BYTES: usize = 255;

fn reaction_senders_json<'a>(
    senders: impl IntoIterator<Item = &'a str>,
    own_user: &str,
) -> Vec<serde_json::Value> {
    let mut own_reacted = false;
    let mut others: Vec<&str> = Vec::new();
    for id in senders {
        if id.len() > REACTION_SENDER_MAX_BYTES {
            continue;
        }
        if !own_user.is_empty() && id == own_user {
            own_reacted = true;
            continue;
        }
        others.push(id);
    }

    let mut out: Vec<serde_json::Value> = Vec::new();
    if own_reacted {
        out.push(own_user.into());
    }
    for id in others {
        if out.len() >= REACTION_SENDER_CAP {
            break;
        }
        out.push(id.into());
    }
    out
}

const PROFILE_NAME_CAP: usize = 255;

fn bound_profile_name(name: &str) -> String {
    name.chars().take(PROFILE_NAME_CAP).collect()
}

fn profile_name_change(
    old: Option<&str>,
    new: Option<&str>,
) -> Option<(&'static str, Option<String>, Option<String>)> {
    let old = old.filter(|name| !name.is_empty());
    let new = new.filter(|name| !name.is_empty());
    match (old, new) {
        (None, Some(new)) => Some(("set", None, Some(bound_profile_name(new)))),
        (Some(old), None) => Some(("cleared", Some(bound_profile_name(old)), None)),
        (Some(old), Some(new)) if old != new => Some((
            "changed",
            Some(bound_profile_name(old)),
            Some(bound_profile_name(new)),
        )),
        _ => None,
    }
}

pub(crate) fn state_sentence(kind: &str) -> &'static str {
    match kind {
        "m.room.create" => "room_created",
        "m.room.name" => "room_name_changed",
        "m.room.topic" => "room_topic_changed",
        "m.room.avatar" => "room_avatar_changed",
        "m.room.encryption" => "encryption_enabled",
        "m.room.tombstone" => "room_upgraded",
        "m.call" => "call_started",
        "m.call.video" => "video_call_started",
        kind if is_policy_rule_type(kind) => "policy_rule_updated",
        kind if kind == crate::backdrop::ROOM_BACKGROUND_EVENT => "room_background_changed",
        kind if kind == crate::stickers::ROOM_EMOTES
            || kind == crate::stickers::STABLE_ROOM_PACK =>
        {
            "sticker_pack_updated"
        }
        _ => "settings_updated",
    }
}

fn room_background_sentence(content: &serde_json::Value) -> &'static str {
    let has_picture = content
        .get("url")
        .and_then(serde_json::Value::as_str)
        .is_some_and(crate::backdrop::is_usable_url);
    if has_picture {
        "room_background_changed"
    } else {
        "room_background_removed"
    }
}

fn event_content(event: &EventTimelineItem) -> serde_json::Value {
    event
        .original_json()
        .and_then(|raw| raw.deserialize_as::<serde_json::Value>().ok())
        .and_then(|value| value.get("content").cloned())
        .unwrap_or(serde_json::Value::Null)
}

fn membership_sentence(change: Option<matrix_sdk_ui::timeline::MembershipChange>) -> &'static str {
    use matrix_sdk_ui::timeline::MembershipChange as M;
    match change {
        Some(M::Joined) => "member_joined",
        Some(M::Left) => "member_left",
        Some(M::Invited) => "member_invited",
        Some(M::InvitationAccepted) => "invitation_accepted",
        Some(M::Kicked) => "member_kicked",
        Some(M::Banned) | Some(M::KickedAndBanned) => "member_banned",
        Some(M::Unbanned) => "member_unbanned",
        Some(M::InvitationRejected) => "invitation_rejected",
        Some(M::InvitationRevoked) => "invitation_revoked",
        _ => "membership_changed",
    }
}

fn state_sentence_english(sentence: &str, actor: &str, target: &str) -> String {
    match sentence {
        "room_created" => format!("{actor} created the room."),
        "room_name_changed" => format!("{actor} changed the room name."),
        "room_name_removed" => format!("{actor} removed the room name."),
        "room_topic_removed" => format!("{actor} removed the room topic."),
        "room_topic_changed" => format!("{actor} changed the room topic."),
        "room_avatar_changed" => format!("{actor} changed the room avatar."),
        "encryption_enabled" => "Encryption was enabled.".to_owned(),
        "room_upgraded" => format!("{actor} upgraded this room."),
        "call_started" => format!("{actor} started a call."),
        "video_call_started" => format!("{actor} started a video call."),
        "policy_rule_updated" => format!("{actor} updated a moderation rule."),
        "room_background_changed" => format!("{actor} changed the room background."),
        "room_background_removed" => format!("{actor} removed the room background."),
        "sticker_pack_updated" => {
            format!("{actor} updated the sticker pack {target}.")
        }
        "sticker_pack_removed" => format!("{actor} removed the sticker pack."),
        "sticker_pack_changed" => format!("{actor} updated the sticker pack."),
        "space_parent_removed" => format!("{actor} removed this room from a space."),
        "policy_rule_removed" => format!("{actor} removed a moderation rule."),
        "member_joined" => format!("{target} joined the room."),
        "member_left" => format!("{target} left the room."),
        "member_invited" => format!("{actor} invited {target}."),
        "invitation_accepted" => format!("{target} accepted the invitation."),
        "member_kicked" => format!("{actor} removed {target} from the room."),
        "member_banned" => format!("{actor} banned {target}."),
        "member_unbanned" => format!("{actor} unbanned {target}."),
        "invitation_rejected" => format!("{target} rejected the invitation."),
        "invitation_revoked" => format!("{actor} revoked {target}'s invitation."),
        "membership_changed" => format!("Membership for {target} changed."),
        "unsupported_event" => format!("Unsupported event ({target})"),
        _ => format!("{actor} updated room settings."),
    }
}

fn state_row_text(kind: &str, actor: &str) -> String {
    state_sentence_english(state_sentence(kind), actor, "")
}

fn is_policy_rule_type(event_type: &str) -> bool {
    ["m.policy.rule.", "m.room.rule.", "org.matrix.mjolnir.rule."]
        .iter()
        .any(|prefix| {
            event_type
                .strip_prefix(prefix)
                .is_some_and(|rest| matches!(rest, "user" | "room" | "server"))
        })
}

fn failed_state_sentence(event_type: &str, error_display: &str) -> Option<&'static str> {
    if event_type == "m.space.parent" && error_display.contains("missing field `via`") {
        Some("space_parent_removed")
    } else if is_policy_rule_type(event_type) && error_display.contains("missing field `entity`") {
        Some("policy_rule_removed")
    } else if event_type == "m.room.name" && error_display.contains("missing field `name`") {
        Some("room_name_removed")
    } else if event_type == "m.room.topic" && error_display.contains("missing field `topic`") {
        Some("room_topic_removed")
    } else {
        None
    }
}

#[cfg(test)]
fn failed_state_parse_body(event_type: &str, error_display: &str, actor: &str) -> Option<String> {
    failed_state_sentence(event_type, error_display)
        .map(|sentence| state_sentence_english(sentence, actor, ""))
}

fn event_item_to_json(
    unique_id: &str,
    event: &EventTimelineItem,
    room_id: &str,
    own_user: &str,
    registry: &TimelineRegistry,
) -> serde_json::Value {
    let mut out = json!({
        "item_id": unique_id,
        "kind": "event",
        "event_id": event.event_id().map(|e| e.to_string()).unwrap_or_default(),
        "transaction_id": event
            .transaction_id()
            .map(|t| t.to_string())
            .unwrap_or_default(),
        "sender": event.sender().to_string(),
        "timestamp_ms": u64::from(event.timestamp().get()),
        "is_own": event.is_own(),
        "is_local_echo": event.is_local_echo(),
        "is_encrypted": event.encryption_info().is_some(),
        "is_decrypted": event.encryption_info().is_some(),
        "undecryptable": false,
        "redacted": false,
        "edited": false,
    });

    if let TimelineDetails::Ready(profile) = event.sender_profile() {
        if let Some(name) = &profile.display_name {
            out["sender_display_name"] = name.clone().into();
        }
        if profile.display_name_ambiguous {
            out["sender_name_ambiguous"] = true.into();
        }
        if let Some(avatar) = &profile.avatar_url {
            out["sender_avatar_url"] = avatar.to_string().into();
        }
    }

    let receipts = event.read_receipts();
    if !receipts.is_empty() {
        let (entries, total) = read_by_json(receipts);
        out["read_by"] = entries.into();
        out["read_by_total"] = total.into();
    }

    if let Some(state) = event.send_state() {
        match state {
            EventSendState::NotSentYet { progress } => {
                out["send_state"] = "sending".into();
                if let Some(progress) = progress {
                    if progress.progress.total > 0 {
                        out["send_upload_current"] =
                            (progress.progress.current as u64).into();
                        out["send_upload_total"] =
                            (progress.progress.total as u64).into();
                    }
                }
            }
            EventSendState::Sent { .. } => {
                out["send_state"] = "sent".into();
            }
            EventSendState::SendingFailed { error, is_recoverable } => {
                out["send_state"] = "failed".into();
                let failure = send_failure(error, *is_recoverable);
                out["send_error"] = failure.category.into();
                if !failure.users.is_empty() {
                    out["send_error_users"] = json!(failure.users);
                }
                if !*is_recoverable && send_refused_with_403(error) {
                    out["send_forbidden"] = true.into();
                }
            }
        }
    }

    match event.content() {
        TimelineItemContent::MsgLike(msg_like) => {
            if !event.reactions().is_empty() {
                let reactions: Vec<serde_json::Value> = event
                    .reactions()
                    .iter()
                    .map(|(key, senders)| {
                        let by_me = UserId::parse(own_user)
                            .map(|uid| senders.contains_key(&uid))
                            .unwrap_or(false);
                        json!({
                            "key": key,
                            "count": senders.len(),
                            "by_me": by_me,
                            "senders": reaction_senders_json(
                                senders.keys().map(|user| user.as_str()),
                                own_user,
                            ),
                        })
                    })
                    .collect();
                out["reactions"] = reactions.into();
            }
            // A thread reply carries `m.in_reply_to` with `is_falling_back`
            // only for clients without threads; it is not a quote the sender
            // chose. matrix-sdk-ui drops it in a thread-focused timeline but
            // keeps it in a live timeline that shows threaded events (the
            // Inline style), where it rendered as a quote card on every
            // reply. An explicit in-thread reply (is_falling_back false or
            // absent) still quotes. A local echo has no original JSON and keeps
            // the SDK's answer until the remote event replaces it.
            let reply_is_thread_fallback =
                event.original_json().is_some_and(is_thread_reply_fallback);
            if let Some(reply) =
                msg_like.in_reply_to.as_ref().filter(|_| !reply_is_thread_fallback)
            {
                out["reply_to_event_id"] = reply.event_id.to_string().into();
                if let TimelineDetails::Ready(embedded) = &reply.event {
                    out["reply_to_sender_id"] = embedded.sender.to_string().into();
                    let mut reply_sender = embedded.sender.to_string();
                    if let TimelineDetails::Ready(profile) = &embedded.sender_profile {
                        if let Some(name) = &profile.display_name {
                            if !name.is_empty() {
                                reply_sender = name.clone();
                            }
                        }
                    }
                    out["reply_to_sender"] = reply_sender.into();
                    out["reply_to_preview"] = reply_preview(&embedded.content).into();
                    let (reply_kind, reply_count) = content_kind(&embedded.content);
                    out["reply_to_kind"] = reply_kind.into();
                    if reply_count > 1 {
                        out["reply_to_count"] = reply_count.into();
                    }
                    if let TimelineItemContent::MsgLike(embedded_kind) =
                        &embedded.content
                    {
                        if let MsgLikeKind::Message(message) =
                            &embedded_kind.kind
                        {
                            if matches!(message.msgtype(),
                                        MessageType::Image(_))
                                || is_gallery_msgtype(
                                    message.msgtype().msgtype())
                            {
                                let reply_key = reply.event_id.to_string();
                                let mut scratch = serde_json::json!({});
                                let primary = fill_message_media(
                                    &mut scratch, message.msgtype(),
                                    &reply_key)
                                    .into_iter()
                                    .next();
                                if let Some((key, media)) = primary {
                                    if scratch["msgtype"] == "image" {
                                        out["reply_to_media_key"] =
                                            key.clone().into();
                                        registry.remember_media(room_id, key, media);
                                    }
                                }
                            }
                        }
                    }
                }
            }
            if let Some(root) = &msg_like.thread_root {
                out["thread_root_id"] = root.to_string().into();
            }
            if let Some(summary) = &msg_like.thread_summary {
                out["is_thread_root"] = true.into();
                out["thread_reply_count"] = summary.num_replies.into();
                if let TimelineDetails::Ready(latest) = &summary.latest_event {
                    out["thread_latest_preview"] =
                        content_preview(&latest.content).into();
                    out["thread_latest_kind"] =
                        thread_latest_kind(&latest.content).into();
                    out["thread_latest_sender"] = latest.sender.to_string().into();
                    out["thread_latest_timestamp_ms"] =
                        u64::from(latest.timestamp.get()).into();
                    if let TimelineDetails::Ready(profile) = &latest.sender_profile {
                        if let Some(name) = &profile.display_name {
                            out["thread_latest_sender_display_name"] =
                                name.clone().into();
                        }
                        if let Some(avatar) = &profile.avatar_url {
                            out["thread_latest_sender_avatar_url"] =
                                avatar.to_string().into();
                        }
                    }
                    if let TimelineEventItemId::EventId(latest_id) = &latest.identifier {
                        let threaded_receipt = event
                            .event_id()
                            .is_some_and(|root| {
                                registry.thread_read_covers(
                                    room_id,
                                    root.as_str(),
                                    latest_id.as_str(),
                                )
                            });
                        let unread = thread_latest_reply_unread(
                            latest.sender.as_str() == own_user,
                            threaded_receipt,
                            u64::from(latest.timestamp.get()),
                            registry.unthreaded_read_cover_ms(room_id),
                        );
                        out["thread_unread"] =
                            (unread && summary.num_replies > 0).into();
                    }
                }
            }
            match &msg_like.kind {
                MsgLikeKind::Message(message) => {
                    out["edited"] = message.is_edited().into();
                    if message.is_edited() {
                        if let Some(replacement_id) = effective_replacement_id(event) {
                            out["replacement_event_id"] = replacement_id.into();
                        }
                    }
                    if let Some(mentions) = message.mentions() {
                        if mentions.room {
                            out["mentions_room"] = true.into();
                        }
                        if let Ok(own) = UserId::parse(own_user) {
                            if mentions.user_ids.contains(&own) {
                                out["mentions_me"] = true.into();
                            }
                        }
                    }
                    // matrix-sdk-ui sanitizes HTML with `HtmlSanitizerMode::Compat` (a const),
                    // which strips MSC2545's `data-mx-emoticon`, so the raw formatted body is
                    // restored below. Safe: MessageHtml::sanitize is the boundary for
                    // untrusted HTML, stricter than Compat except for that one attribute, and
                    // it rebuilds `<img>` from validated parts.
                    //
                    // Retrieval key: the event id once remote, the SDK unique id for a local
                    // echo.
                    let key: String = match out["event_id"].as_str() {
                        Some(event_id) if !event_id.is_empty() => event_id.to_owned(),
                        _ => unique_id.to_owned(),
                    };
                    let key = if message.is_edited() {
                        swapped_media_key(event, &key).unwrap_or(key)
                    } else {
                        key
                    };
                    let mut sources = fill_message_media(&mut out, message.msgtype(), &key);
                    if matches!(message.msgtype(), MessageType::Audio(_)) {
                        let wire = event
                            .original_json()
                            .and_then(|raw| raw.deserialize_as::<serde_json::Value>().ok());
                        if let (Some(wire), Some((_, primary))) = (wire, sources.first_mut()) {
                            if primary.thumbnail.is_none() {
                                primary.thumbnail = audio_thumbnail_from_wire(&wire);
                            }
                        }
                    }
                    if let Some((primary_key, primary)) = sources.first() {
                        out["media_key"] = primary_key.clone().into();
                        out["media_source_available"] = true.into();
                        out["media_thumb_available"] =
                            primary.thumbnail.is_some().into();
                    }
                    let primary_source = sources.first().map(|(_, m)| m.source.clone());
                    for (media_key, media) in sources {
                        registry.remember_media(room_id, media_key, media);
                    }
                    restore_raw_formatted_body(&mut out, event, message.is_edited());
                    if matches!(
                        message.msgtype(),
                        MessageType::Image(_)
                            | MessageType::Video(_)
                            | MessageType::Audio(_)
                            | MessageType::File(_)
                    ) {
                        fill_spoiler(&mut out, event, primary_source.as_ref());
                    }
                    if message.is_edited()
                        && std::env::var_os("LIGHTNING_EDIT_TRACE").is_some()
                    {
                        eprintln!(
                            "edit-trace stage=aggregated room={} event={} body_len={} formatted_len={} \
                             original_json={} latest_edit_json={} local_echo={}",
                            crate::redact_matrix_id(room_id),
                            crate::redact_matrix_id(out["event_id"].as_str().unwrap_or("")),
                            message.body().len(),
                            out["formatted_body"].as_str().map_or(0, str::len),
                            event.original_json().is_some(),
                            event.latest_edit_json().is_some(),
                            event.is_local_echo(),
                        );
                    }
                }
                MsgLikeKind::Redacted => {
                    out["msgtype"] = "redacted".into();
                    out["redacted"] = true.into();
                    out["body"] = "".into();
                    // matrix-sdk gives a redacted root no thread summary; the
                    // server's bundled count keeps its thread reachable.
                    if msg_like.thread_summary.is_none() {
                        if let Some(count) = event.original_json().and_then(bundled_thread_count) {
                            out["is_thread_root"] = true.into();
                            out["thread_reply_count"] = count.into();
                        }
                    }
                }
                MsgLikeKind::UnableToDecrypt(encrypted) => {
                    out["msgtype"] = "encrypted".into();
                    out["is_encrypted"] = true.into();
                    out["is_decrypted"] = false.into();
                    out["undecryptable"] = true.into();
                    out["body"] = "".into();
                    out["error_kind"] = utd_category(encrypted).into();
                    if msg_like.thread_root.is_none() {
                        if let Some(root) =
                            event.original_json().and_then(cleartext_thread_root)
                        {
                            out["thread_root_id"] = root.into();
                        }
                    }
                }
                MsgLikeKind::Sticker(sticker) => {
                    let content = sticker.content();
                    out["msgtype"] = "sticker".into();
                    out["body"] = content.body.clone().into();
                    out["media_filename"] = content.body.clone().into();
                    let source: MediaSource = content.source.clone().into();
                    if let MediaSource::Plain(mxc) = &source {
                        out["media_mxc"] = mxc.to_string().into();
                    }
                    let info = &content.info;
                    let mut mimetype = None;
                    if let Some(mime) = &info.mimetype {
                        out["media_mimetype"] = mime.clone().into();
                        mimetype = Some(mime.clone());
                    }
                    if let Some(size) = info.size {
                        out["media_size"] = u64::from(size).into();
                    }
                    if let Some(width) = info.width {
                        out["media_width"] = u64::from(width).into();
                    }
                    if let Some(height) = info.height {
                        out["media_height"] = u64::from(height).into();
                    }
                    let media = StoredMedia {
                        source,
                        thumbnail: info.thumbnail_source.clone(),
                        filename: content.body.clone(),
                        mimetype,
                        declared_size: info.size.map(u64::from),
                    };
                    let key: String = match out["event_id"].as_str() {
                        Some(event_id) if !event_id.is_empty() => {
                            event_id.to_owned()
                        }
                        _ => unique_id.to_owned(),
                    };
                    out["media_key"] = key.clone().into();
                    out["media_source_available"] = true.into();
                    out["media_thumb_available"] =
                        media.thumbnail.is_some().into();
                    registry.remember_media(room_id, key, media);
                }
                MsgLikeKind::Poll(state) => {
                    fill_poll_content(
                        &mut out,
                        &PollView::from_results(state.results()),
                        state.fallback_text(),
                        own_user,
                    );
                }
                MsgLikeKind::Other(other) => {
                    // The SDK reads no thread relation from an unknown type, so
                    // C++ keeps such a thread reply out of the main timeline.
                    if let Some(root) = event.original_json().and_then(raw_thread_root) {
                        out["thread_root_id"] = root.into();
                    }
                    let stable_poll = (other.event_type().to_string()
                        == crate::stablepoll::START_TYPE)
                        .then(|| event.original_json().and_then(crate::stablepoll::parse_start))
                        .flatten();
                    if let Some(start) = stable_poll {
                        let tally = event.event_id().and_then(|id| {
                            registry.stable_poll_tallies.lock().ok()?.get(id.as_str()).cloned()
                        }).unwrap_or_default();
                        let fallback = start.text.find_plain().map(ToOwned::to_owned);
                        fill_poll_content(
                            &mut out,
                            &PollView::from_stable(start, tally),
                            fallback,
                            own_user,
                        );
                    } else {
                        fill_hidden_event(&mut out, &other.event_type().to_string());
                        if crate::stablepoll::is_response_or_end_type(
                            &other.event_type().to_string(),
                        ) {
                            out["poll_relation"] = true.into();
                        }
                    }
                }
                MsgLikeKind::LiveLocation(state) => {
                    let latest = state.latest_location();
                    let geo = latest.map(|b| b.geo_uri().to_owned())
                        .unwrap_or_default();
                    let description = state.description();
                    crate::location::fill_location(
                        &mut out,
                        &geo,
                        live_location_body(description),
                        description,
                        Some("m.self"),
                    );
                    out["locationLive"] = true.into();
                    out["locationLiveActive"] = state.is_live().into();
                    if let Some(fix) = latest {
                        out["locationTs"] = u64::from(fix.ts().get()).into();
                    }
                    let timeout_ms = u64::try_from(state.timeout().as_millis()).unwrap_or(u64::MAX);
                    out["locationLiveUntil"] =
                        u64::from(state.ts().get()).saturating_add(timeout_ms).into();
                }
            }
        }
        TimelineItemContent::MembershipChange(_) => {
            if let TimelineItemContent::MembershipChange(change) = event.content() {
                use matrix_sdk_ui::timeline::MembershipChange as M;
                let target = change.display_name().unwrap_or_else(|| change.user_id().to_string());
                let actor = event.sender().to_string();
                let sentence = membership_sentence(change.change());
                let text = state_sentence_english(sentence, &actor, &target);
                out["state_sentence"] = sentence.into();
                out["membership_change"] = match change.change() {
                    Some(M::Joined) | Some(M::InvitationAccepted) => "joined",
                    Some(M::Left) | Some(M::InvitationRejected) => "left",
                    Some(M::Invited) => "invited",
                    Some(M::Kicked) => "kicked",
                    Some(M::Banned) | Some(M::KickedAndBanned) => "banned",
                    Some(M::Unbanned) => "unbanned",
                    Some(M::InvitationRevoked) => "revoked",
                    _ => "",
                }
                .into();
                out["msgtype"] = "state".into();
                out["state_kind"] = "membership".into();
                out["state_target"] = target.into();
                out["body"] = text.into();
            }
        }
        TimelineItemContent::ProfileChange(change) => {
            out["msgtype"] = "state".into();
            out["state_kind"] = "member_profile".into();
            out["state_target"] = change.user_id().to_string().into();

            let name_change = change.displayname_change().and_then(|names| {
                profile_name_change(names.old.as_deref(), names.new.as_deref())
            });
            match name_change {
                Some((kind, old, new)) => {
                    out["profile_name_change"] = kind.into();
                    if let Some(old) = old {
                        out["profile_name_old"] = old.into();
                    }
                    if let Some(new) = new {
                        out["profile_name_new"] = new.into();
                    }
                }
                None => out["profile_name_change"] = serde_json::Value::Null,
            }
            out["profile_avatar_changed"] =
                change.avatar_url_change().is_some().into();

            out["body"] = "".into();
        }
        TimelineItemContent::OtherState(state) => {
            let kind = state.content().event_type().to_string();
            let actor = event.sender().to_string();
            let content = event_content(event);
            let (sentence, target) =
                if kind == crate::backdrop::ROOM_BACKGROUND_EVENT {
                    (room_background_sentence(&content), String::new())
                } else if kind == crate::stickers::ROOM_EMOTES
                    || kind == crate::stickers::STABLE_ROOM_PACK
                {
                    let name = crate::stickers::pack_state_name(&content);
                    if !name.is_empty() {
                        ("sticker_pack_updated", name)
                    } else if content.as_object().is_some_and(|object| {
                        !object.contains_key("images") && !object.contains_key("pack")
                    }) {
                        ("sticker_pack_removed", String::new())
                    } else {
                        ("sticker_pack_changed", String::new())
                    }
                } else {
                    (state_sentence(&kind), String::new())
                };
            out["msgtype"] = "state".into();
            out["state_kind"] = kind.into();
            out["state_sentence"] = sentence.into();
            if !target.is_empty() {
                out["state_target"] = target.clone().into();
            }
            out["body"] = state_sentence_english(sentence, &actor, &target).into();
        }
        TimelineItemContent::FailedToParseMessageLike { event_type, .. } => {
            if *event_type == MessageLikeEventType::Reaction {
                fill_hidden_event(&mut out, "m.reaction");
            } else if crate::stablepoll::is_response_or_end_type(&event_type.to_string()) {
                fill_hidden_event(&mut out, &event_type.to_string());
                out["poll_relation"] = true.into();
            } else {
                out["msgtype"] = "unsupported".into();
                out["body"] = "[unsupported event]".into();
            }
        }
        TimelineItemContent::FailedToParseState { event_type, error, .. } => {
            let actor = event.sender().to_string();
            let event_type = event_type.to_string();
            if event_type == "m.reaction" {
                fill_hidden_event(&mut out, "m.reaction");
            } else {
                match failed_state_sentence(&event_type, &error.to_string()) {
                    Some(sentence) => {
                        out["msgtype"] = "state".into();
                        out["state_kind"] = event_type.into();
                        out["state_sentence"] = sentence.into();
                        out["body"] = state_sentence_english(sentence, &actor, "").into();
                    }
                    None => {
                        out["msgtype"] = "unsupported".into();
                        out["body"] = "[unsupported event]".into();
                    }
                }
            }
        }
        TimelineItemContent::CallInvite => {
            out["msgtype"] = "call".into();
            out["call_kind"] = "invite".into();
            out["call_video"] = false.into();
            out["body"] = "".into();
        }
        TimelineItemContent::RtcNotification { call_intent, declined_by, .. } => {
            out["msgtype"] = "call".into();
            out["call_kind"] = "notification".into();
            out["call_video"] = matches!(call_intent, Some(CallIntent::Video)).into();
            out["body"] = "".into();
            if !declined_by.is_empty() {
                out["call_declined_count"] = declined_by.len().into();
            }
        }
    }

    out
}

/// A row only "Show hidden events" admits. Only the event type is shown, never
/// its content.
fn fill_hidden_event(out: &mut serde_json::Value, event_type: &str) {
    out["msgtype"] = "state".into();
    out["state_kind"] = "hidden_event".into();
    out["state_sentence"] = "unsupported_event".into();
    out["state_target"] = event_type.into();
    out["body"] = state_sentence_english("unsupported_event", "", event_type).into();
}

fn set_formatted_body(out: &mut serde_json::Value, formatted: Option<&FormattedBody>) {
    if let Some(fb) = formatted {
        if fb.format == MessageFormat::Html {
            out["formatted_body"] = fb.body.clone().into();
        }
    }
}

/// Put the wire `formatted_body` back, when there is one.
///
/// matrix-sdk-ui's Compat sanitizer strips `data-mx-emoticon`, the only
/// marker of an inline custom emoji. Lightning's own sanitizer is the
/// security boundary and runs after this. Only applies when the raw event
/// has an `org.matrix.custom.html` body and a formatted body was already
/// going to be sent; bounded; anything unexpected keeps the SDK's version.
///
/// The raw body must be the one the SDK displays: `original_json()` never
/// changes on edit, so for edited messages the latest edit's content is
/// used (see `raw_displayed_formatted_body`).
fn restore_raw_formatted_body(
    out: &mut serde_json::Value,
    event: &EventTimelineItem,
    is_edited: bool,
) {
    if !out.get("formatted_body").map(|v| v.is_string()).unwrap_or(false) {
        return;
    }
    let parse = |raw: &matrix_sdk::ruma::serde::Raw<AnySyncTimelineEvent>| {
        raw.deserialize_as::<serde_json::Value>().ok()
    };
    let original = event.original_json().and_then(parse);
    let latest_edit = event.latest_edit_json().and_then(parse);
    if let Some(body) = raw_displayed_formatted_body(
        is_edited,
        original.as_ref(),
        latest_edit.as_ref(),
    ) {
        out["formatted_body"] = body.into();
    }
}

fn fill_spoiler(
    out: &mut serde_json::Value,
    event: &EventTimelineItem,
    source: Option<&MediaSource>,
) {
    let local_uri = source.map(|s| match s {
        MediaSource::Plain(uri) => uri.to_string(),
        MediaSource::Encrypted(file) => file.url.to_string(),
    });
    if let Some(reason) = event
        .is_local_echo()
        .then(|| local_uri.and_then(|u| crate::spoiler::local_spoiler(&u)))
        .flatten()
    {
        out["media_spoiler"] = true.into();
        if !reason.is_empty() {
            out["media_spoiler_reason"] = reason.into();
        }
        return;
    }
    let parse = |raw: &matrix_sdk::ruma::serde::Raw<AnySyncTimelineEvent>| {
        raw.deserialize_as::<serde_json::Value>().ok()
    };
    let original = event.original_json().and_then(parse);
    let latest_edit = event.latest_edit_json().and_then(parse);
    let spoiler = crate::spoiler::event_spoiler(original.as_ref(), latest_edit.as_ref());
    if let Some(id) = event.event_id() {
        crate::spoiler::note_replied_spoiler(id.as_str(), spoiler.is_some());
    }
    if let Some(reason) = spoiler {
        out["media_spoiler"] = true.into();
        if !reason.is_empty() {
            out["media_spoiler_reason"] = reason.into();
        }
    }
}

/// The SDK's latest edit event is the effective replacement of the original.
fn effective_replacement_id(event: &EventTimelineItem) -> Option<String> {
    let edit = event.latest_edit_json()?;
    let value = edit.deserialize_as::<serde_json::Value>().ok()?;
    value
        .get("event_id")
        .and_then(|v| v.as_str())
        .map(str::to_owned)
}

/// The bridge caches bytes per media key, so an edit that swaps the file needs
/// a key of its own or the row keeps drawing the original.
fn swapped_media_key(event: &EventTimelineItem, key: &str) -> Option<String> {
    let parse = |raw: &matrix_sdk::ruma::serde::Raw<AnySyncTimelineEvent>| {
        raw.deserialize_as::<serde_json::Value>().ok()
    };
    let url = |content: &serde_json::Value| {
        content
            .get("url")
            .or_else(|| content.get("file")?.get("url"))
            .and_then(|v| v.as_str())
            .map(str::to_owned)
    };
    let edit = event.latest_edit_json().and_then(parse)?;
    let original = event.original_json().and_then(parse)?;
    let swapped = url(edit.get("content")?.get("m.new_content")?)?;
    if url(original.get("content")?).as_deref() == Some(swapped.as_str()) {
        return None;
    }
    let edit_id = edit.get("event_id")?.as_str()?;
    Some(format!("{key}#edit:{edit_id}"))
}

fn raw_displayed_formatted_body(
    is_edited: bool,
    original: Option<&serde_json::Value>,
    latest_edit: Option<&serde_json::Value>,
) -> Option<String> {
    const MAX_FORMATTED_BYTES: usize = 64 * 1024;
    let content = if is_edited {
        latest_edit?.get("content")?.get("m.new_content")?
    } else {
        original?.get("content")?
    };
    if content.get("format").and_then(|v| v.as_str()) != Some("org.matrix.custom.html") {
        return None;
    }
    let body = content.get("formatted_body").and_then(|v| v.as_str())?;
    if body.is_empty() || body.len() > MAX_FORMATTED_BYTES {
        return None;
    }
    Some(body.to_owned())
}

fn media_display_name(body: &str, filename: Option<&str>) -> String {
    match filename {
        Some(name) if !name.trim().is_empty() => name.to_owned(),
        _ => body.to_owned(),
    }
}

fn explicit_media_filename(filename: Option<&str>) -> &str {
    match filename {
        Some(name) if !name.trim().is_empty() => name,
        _ => "",
    }
}

pub(crate) const GALLERY_MSGTYPES: [&str; 2] = ["dm.filament.gallery", "m.gallery"];

pub(crate) const GALLERY_ITEM_CAP: usize = 32;

pub(crate) fn is_gallery_msgtype(msgtype: &str) -> bool {
    GALLERY_MSGTYPES.contains(&msgtype)
}

pub(crate) struct Gallery {
    pub caption: String,
    pub formatted_caption: Option<String>,
    pub items: Vec<MessageType>,
}

impl Gallery {
    pub fn all_images(&self) -> bool {
        self.items.iter().all(|item| matches!(item, MessageType::Image(_)))
    }
}

pub(crate) fn parse_gallery(msgtype: &MessageType) -> Option<Gallery> {
    if !is_gallery_msgtype(msgtype.msgtype()) {
        return None;
    }
    let data = msgtype.data();
    let raw_items: &[serde_json::Value] = data
        .get("itemtypes")
        .and_then(|v| v.as_array())
        .map(|v| v.as_slice())
        .unwrap_or(&[]);
    let mut items = Vec::new();
    for raw in raw_items {
        if items.len() >= GALLERY_ITEM_CAP {
            break;
        }
        let Some(obj) = raw.as_object() else { continue };
        let Some(itemtype) = obj.get("itemtype").and_then(|v| v.as_str()) else {
            continue;
        };
        if !matches!(itemtype, "m.image" | "m.video" | "m.audio" | "m.file") {
            continue;
        }
        let mut fields = obj.clone();
        fields.remove("itemtype");
        let body = match fields.remove("body") {
            Some(serde_json::Value::String(body)) => body,
            _ => String::new(),
        };
        if let Ok(item) = MessageType::new(itemtype, body, fields) {
            items.push(item);
        }
    }

    let body = msgtype.body();
    let has_caption =
        !body.trim().is_empty() && !gallery_body_is_item_list(body, raw_items);
    let formatted_caption = if has_caption
        && data.get("format").and_then(|v| v.as_str()) == Some("org.matrix.custom.html")
    {
        data.get("formatted_body")
            .and_then(|v| v.as_str())
            .filter(|html| !html.is_empty())
            .map(str::to_owned)
    } else {
        None
    };
    Some(Gallery {
        caption: if has_caption { body.to_owned() } else { String::new() },
        formatted_caption,
        items,
    })
}

fn gallery_body_is_item_list(body: &str, raw_items: &[serde_json::Value]) -> bool {
    if raw_items.is_empty() {
        return false;
    }
    let mut lines = body.split('\n');
    for raw in raw_items {
        let Some(line) = lines.next() else { return false };
        let name = raw
            .get("filename")
            .and_then(|v| v.as_str())
            .or_else(|| raw.get("itemtype").and_then(|v| v.as_str()))
            .unwrap_or("");
        let url = raw.get("url").and_then(|v| v.as_str()).unwrap_or("file");
        if line != format!("[{name}: {url}]") {
            return false;
        }
    }
    lines.next().is_none()
}

pub(crate) fn gallery_item_key(row_key: &str, index: usize) -> String {
    format!("{row_key}#item{index}")
}

fn gallery_primary_index(gallery: &Gallery) -> usize {
    gallery
        .items
        .iter()
        .position(|item| matches!(item, MessageType::Image(_)))
        .unwrap_or(0)
}

pub(crate) fn audio_thumbnail_from_wire(wire: &serde_json::Value) -> Option<MediaSource> {
    let info = wire.get("content")?.get("info")?;
    if let Some(file) = info.get("thumbnail_file").filter(|v| v.is_object()) {
        if let Ok(file) = serde_json::from_value::<
            matrix_sdk::ruma::events::room::EncryptedFile,
        >(file.clone())
        {
            return Some(MediaSource::Encrypted(Box::new(file)));
        }
    }
    let url = info.get("thumbnail_url")?.as_str()?;
    if url.len() > 512 {
        return None;
    }
    let mxc = matrix_sdk::ruma::OwnedMxcUri::from(url);
    mxc.is_valid().then(|| MediaSource::Plain(mxc))
}

fn fill_message_media(
    out: &mut serde_json::Value,
    msgtype: &MessageType,
    row_key: &str,
) -> Vec<(String, StoredMedia)> {
    let Some(gallery) = parse_gallery(msgtype).filter(|g| !g.items.is_empty()) else {
        return fill_message_content(out, msgtype)
            .map(|media| vec![(row_key.to_owned(), media)])
            .unwrap_or_default();
    };
    let primary = gallery_primary_index(&gallery);
    let mut sources: Vec<(String, StoredMedia)> = Vec::with_capacity(gallery.items.len());
    let mut entries: Vec<serde_json::Value> = Vec::with_capacity(gallery.items.len());
    for (index, item) in gallery.items.iter().enumerate() {
        let mut scratch = json!({});
        let Some(media) = fill_message_content(&mut scratch, item) else { continue };
        let key = if index == primary {
            row_key.to_owned()
        } else {
            gallery_item_key(row_key, index)
        };
        let mut entry = json!({
            "media_key": key.clone(),
            "kind": scratch["msgtype"].clone(),
            "filename": media.filename.clone(),
            "thumb_available": media.thumbnail.is_some(),
        });
        for (from, to) in [
            ("media_mimetype", "mimetype"),
            ("media_size", "size"),
            ("media_width", "width"),
            ("media_height", "height"),
            ("media_duration_ms", "duration_ms"),
        ] {
            if let Some(value) = scratch.get(from) {
                entry[to] = value.clone();
            }
        }
        entries.push(entry);
        if index == primary {
            fill_message_content(out, item);
            sources.insert(0, (key, media));
        } else {
            sources.push((key, media));
        }
    }
    out["body"] = gallery.caption.clone().into();
    match &gallery.formatted_caption {
        Some(html) => out["formatted_body"] = html.clone().into(),
        None => {
            if let Some(obj) = out.as_object_mut() {
                obj.remove("formatted_body");
            }
        }
    }
    if entries.len() > 1 {
        out["gallery_items"] = entries.into();
    }
    sources
}

pub(crate) struct MessageSummary {
    pub kind: &'static str,
    pub count: usize,
    pub text: String,
}

pub(crate) fn voice_message_label(
    content: &matrix_sdk::ruma::events::room::message::AudioMessageEventContent,
) -> Option<String> {
    content.voice.as_ref().map(|_| "Voice message".to_owned())
}

pub(crate) fn message_summary(msgtype: &MessageType) -> MessageSummary {
    let media = |kind: &'static str, body: &str, filename: Option<&str>| MessageSummary {
        kind,
        count: 0,
        text: if body.trim().is_empty() {
            filename.unwrap_or("").to_owned()
        } else {
            body.to_owned()
        },
    };
    match msgtype {
        MessageType::Text(c) => MessageSummary { kind: "text", count: 0, text: c.body.clone() },
        MessageType::Notice(c) => MessageSummary { kind: "notice", count: 0, text: c.body.clone() },
        MessageType::Emote(c) => MessageSummary { kind: "emote", count: 0, text: c.body.clone() },
        MessageType::Image(c) => {
            let gif = c.info.as_ref().and_then(|info| info.mimetype.as_deref())
                == Some("image/gif");
            media(if gif { "gif" } else { "image" }, &c.body, c.filename.as_deref())
        }
        MessageType::Video(c) => media("video", &c.body, c.filename.as_deref()),
        MessageType::Audio(c) => match voice_message_label(c) {
            Some(text) => MessageSummary { kind: "audio", count: 0, text },
            None => media("audio", &c.body, c.filename.as_deref()),
        },
        MessageType::File(c) => media("file", &c.body, c.filename.as_deref()),
        other => match parse_gallery(other).filter(|g| !g.items.is_empty()) {
            Some(gallery) if gallery.items.len() == 1 => {
                let mut single = message_summary(&gallery.items[0]);
                if !gallery.caption.is_empty() {
                    single.text = gallery.caption;
                }
                single
            }
            Some(gallery) => MessageSummary {
                kind: if gallery.all_images() { "image" } else { "file" },
                count: gallery.items.len(),
                text: gallery.caption,
            },
            None => MessageSummary {
                kind: "text",
                count: 0,
                text: other.body().to_owned(),
            },
        },
    }
}

fn fill_message_content(
    out: &mut serde_json::Value,
    msgtype: &MessageType,
) -> Option<StoredMedia> {
    match msgtype {
        MessageType::Text(content) => {
            out["msgtype"] = "text".into();
            out["body"] = content.body.clone().into();
            set_formatted_body(out, content.formatted.as_ref());
            None
        }
        MessageType::Notice(content) => {
            out["msgtype"] = "notice".into();
            out["body"] = content.body.clone().into();
            set_formatted_body(out, content.formatted.as_ref());
            None
        }
        MessageType::Emote(content) => {
            out["msgtype"] = "emote".into();
            out["body"] = content.body.clone().into();
            set_formatted_body(out, content.formatted.as_ref());
            None
        }
        MessageType::Image(content) => {
            let filename = media_display_name(&content.body, content.filename.as_deref());
            out["msgtype"] = "image".into();
            out["body"] = content.body.clone().into();
            set_formatted_body(out, content.formatted.as_ref());
            out["media_filename"] = explicit_media_filename(content.filename.as_deref()).into();
            if let MediaSource::Plain(mxc) = &content.source {
                out["media_mxc"] = mxc.to_string().into();
            }
            let mut mimetype = None;
            let mut thumbnail = None;
            if let Some(info) = &content.info {
                if let Some(mime) = &info.mimetype {
                    out["media_mimetype"] = mime.clone().into();
                    mimetype = Some(mime.clone());
                }
                if let Some(size) = info.size {
                    out["media_size"] = u64::from(size).into();
                }
                if let Some(width) = info.width {
                    out["media_width"] = u64::from(width).into();
                }
                if let Some(height) = info.height {
                    out["media_height"] = u64::from(height).into();
                }
                thumbnail = info.thumbnail_source.clone();
            }
            Some(StoredMedia {
                source: content.source.clone(),
                thumbnail,
                filename,
                mimetype,
                declared_size: content.info.as_ref()
                    .and_then(|info| info.size)
                    .map(u64::from),
            })
        }
        MessageType::File(content) => {
            out["msgtype"] = "file".into();
            out["body"] = content.body.clone().into();
            set_formatted_body(out, content.formatted.as_ref());
            let filename = media_display_name(&content.body, content.filename.as_deref());
            out["media_filename"] = explicit_media_filename(content.filename.as_deref()).into();
            if let MediaSource::Plain(mxc) = &content.source {
                out["media_mxc"] = mxc.to_string().into();
            }
            let mut mimetype = None;
            if let Some(info) = &content.info {
                if let Some(mime) = &info.mimetype {
                    out["media_mimetype"] = mime.clone().into();
                    mimetype = Some(mime.clone());
                }
                if let Some(size) = info.size {
                    out["media_size"] = u64::from(size).into();
                }
            }
            Some(StoredMedia {
                source: content.source.clone(),
                thumbnail: None,
                filename,
                mimetype,
                declared_size: content.info.as_ref()
                    .and_then(|info| info.size)
                    .map(u64::from),
            })
        }
        MessageType::Audio(content) => {
            let filename = media_display_name(&content.body, content.filename.as_deref());
            out["msgtype"] = "audio".into();
            out["body"] = content.body.clone().into();
            set_formatted_body(out, content.formatted.as_ref());
            out["media_filename"] = explicit_media_filename(content.filename.as_deref()).into();
            if let MediaSource::Plain(mxc) = &content.source {
                out["media_mxc"] = mxc.to_string().into();
            }
            if content.voice.is_some() {
                out["media_voice"] = true.into();
            }
            if let Some(audio) = &content.audio {
                if !audio.waveform.is_empty() {
                    let raw: Vec<u64> = audio
                        .waveform
                        .iter()
                        .map(|amp| u64::from(amp.get()))
                        .collect();
                    let normalized = downsample_waveform(&raw, 1024);
                    out["media_waveform"] = normalized.into();
                }
            }
            let mut mimetype = None;
            if let Some(info) = &content.info {
                if let Some(mime) = &info.mimetype {
                    out["media_mimetype"] = mime.clone().into();
                    mimetype = Some(mime.clone());
                }
                if let Some(size) = info.size {
                    out["media_size"] = u64::from(size).into();
                }
                if let Some(duration) = info.duration {
                    out["media_duration_ms"] =
                        (duration.as_millis() as u64).into();
                }
            }
            Some(StoredMedia {
                source: content.source.clone(),
                thumbnail: None,
                filename,
                mimetype,
                declared_size: content.info.as_ref()
                    .and_then(|info| info.size)
                    .map(u64::from),
            })
        }
        MessageType::Video(content) => {
            let filename = media_display_name(&content.body, content.filename.as_deref());
            out["msgtype"] = "video".into();
            out["body"] = content.body.clone().into();
            set_formatted_body(out, content.formatted.as_ref());
            out["media_filename"] = explicit_media_filename(content.filename.as_deref()).into();
            if let MediaSource::Plain(mxc) = &content.source {
                out["media_mxc"] = mxc.to_string().into();
            }
            let mut mimetype = None;
            let mut thumbnail = None;
            if let Some(info) = &content.info {
                if let Some(mime) = &info.mimetype {
                    out["media_mimetype"] = mime.clone().into();
                    mimetype = Some(mime.clone());
                }
                if let Some(size) = info.size {
                    out["media_size"] = u64::from(size).into();
                }
                if let Some(width) = info.width {
                    out["media_width"] = u64::from(width).into();
                }
                if let Some(height) = info.height {
                    out["media_height"] = u64::from(height).into();
                }
                if let Some(duration) = info.duration {
                    out["media_duration_ms"] =
                        (duration.as_millis() as u64).into();
                }
                thumbnail = info.thumbnail_source.clone();
            }
            Some(StoredMedia {
                source: content.source.clone(),
                thumbnail,
                filename,
                mimetype,
                declared_size: content.info.as_ref()
                    .and_then(|info| info.size)
                    .map(u64::from),
            })
        }
        MessageType::Location(content) => {
            crate::location::fill_location(
                out,
                content.geo_uri(),
                &content.body,
                content
                    .location
                    .as_ref()
                    .and_then(|l| l.description.as_deref()),
                Some(content.asset_type().as_str()),
            );
            None
        }
        other if crate::roomcards::card_kind(other.msgtype()).is_some() => {
            out["msgtype"] = "text".into();
            out["card_kind"] = crate::roomcards::card_kind(other.msgtype()).into();
            out["body"] = other.body().to_owned().into();
            None
        }
        other => {
            out["msgtype"] = "unsupported".into();
            let body = other.body();
            out["body"] = if body.trim().is_empty() {
                "[unsupported event]".into()
            } else {
                body.to_owned().into()
            };
            None
        }
    }
}

fn downsample_waveform(raw: &[u64], max: u64) -> Vec<u64> {
    const BUCKETS: usize = 96;
    if raw.is_empty() || max == 0 {
        return Vec::new();
    }
    let buckets = raw.len().min(BUCKETS);
    let mut vals = Vec::with_capacity(buckets);
    for i in 0..buckets {
        let start = i * raw.len() / buckets;
        let end = (((i + 1) * raw.len()) / buckets).max(start + 1);
        let slice = &raw[start..end.min(raw.len())];
        let avg: u64 = slice.iter().sum::<u64>() / slice.len() as u64;
        vals.push(avg.min(max));
    }

    let peak = vals.iter().copied().max().unwrap_or(0);
    if peak == 0 {
        return vec![0; buckets];
    }
    vals.into_iter().map(|v| (v * 100) / peak).collect()
}

/// Strip the legacy rich-reply fallback (spec "Rich replies", removed from
/// the spec in v1.13 but still sent by many clients) from a plain body, for
/// every surface that shows the RAW body as one line of text: room-list
/// previews, notifications, the local search index.
///
/// Strict on purpose, so a message that merely begins with a quote survives:
/// the first line must open `> <@` (or `> * <@` for an emote), every
/// following `> `-prefixed or bare `>` line is part of the block (nested
/// quotes included), and the block must be closed by an EMPTY line. A body
/// without that separator is returned unchanged. The C++ twin is
/// `matrix::preview::stripReplyFallback`; keep them in step.
pub(crate) fn strip_reply_fallback(body: &str) -> &str {
    if !(body.starts_with("> <@") || body.starts_with("> * <@")) {
        return body;
    }
    let mut rest = body;
    loop {
        let (line, tail) = match rest.split_once('\n') {
            Some(parts) => parts,
            None => return body,
        };
        let line = line.strip_suffix('\r').unwrap_or(line);
        if line.is_empty() {
            return tail;
        }
        if line == ">" || line.starts_with("> ") {
            rest = tail;
        } else {
            return body;
        }
    }
}

pub(crate) fn mention_plain_body(markdown: &str) -> String {
    const TARGET: &str = "](https://matrix.to/#/";
    let mut out = String::with_capacity(markdown.len());
    let mut rest = markdown;
    loop {
        let Some(mid) = rest.find(TARGET) else {
            out.push_str(rest);
            break;
        };
        let head = &rest[..mid];
        let after = &rest[mid + TARGET.len()..];
        // The composer backslash-escapes every '[' inside a label.
        let open = head
            .match_indices('[')
            .rev()
            .map(|(i, _)| i)
            .find(|&i| head[..i].bytes().rev().take_while(|&b| b == b'\\').count() % 2 == 0);
        let (Some(open), Some(close)) = (open, after.find(')')) else {
            out.push_str(&rest[..mid + TARGET.len()]);
            rest = after;
            continue;
        };
        let url_frag = &after[..close];
        let is_user = (url_frag.starts_with("%40") || url_frag.starts_with('@'))
            && !url_frag.contains(char::is_whitespace);
        let consumed = mid + TARGET.len() + close + 1;
        if !is_user {
            out.push_str(&rest[..consumed]);
            rest = &rest[consumed..];
            continue;
        }
        out.push_str(&head[..open]);
        let mut chars = head[open + 1..].chars();
        while let Some(c) = chars.next() {
            if c == '\\' {
                if let Some(n) = chars.next() {
                    out.push(n);
                }
            } else {
                out.push(c);
            }
        }
        rest = &rest[consumed..];
    }
    out
}

fn set_mention_plain_body(msgtype: &mut MessageType, markdown: &str) {
    let plain = mention_plain_body(markdown);
    if plain == markdown {
        return;
    }
    match msgtype {
        MessageType::Text(text) => text.body = plain,
        MessageType::Emote(emote) => emote.body = plain,
        _ => {}
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum BodyFormat {
    Markdown,
    Plain,
    Html,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) struct SendBodySpec {
    pub(crate) format: BodyFormat,
    pub(crate) html: String,
    pub(crate) emote: bool,
    pub(crate) emoticons: Vec<OutgoingEmoticon>,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) struct OutgoingEmoticon {
    pub code: String,
    pub mxc: String,
    pub alt: String,
}

impl Default for SendBodySpec {
    fn default() -> Self {
        Self {
            format: BodyFormat::Markdown,
            html: String::new(),
            emote: false,
            emoticons: Vec::new(),
        }
    }
}

pub(crate) fn parse_body_spec(spec: &str) -> Result<SendBodySpec, String> {
    if spec.trim().is_empty() {
        return Ok(SendBodySpec::default());
    }
    let value: serde_json::Value =
        serde_json::from_str(spec).map_err(|_| "Invalid body spec.".to_owned())?;
    let format = match value["format"].as_str().unwrap_or("markdown") {
        "markdown" => BodyFormat::Markdown,
        "plain" => BodyFormat::Plain,
        "html" => BodyFormat::Html,
        _ => return Err("Unknown body format.".to_owned()),
    };
    let html = value["html"].as_str().unwrap_or_default().to_owned();
    if format == BodyFormat::Html && html.trim().is_empty() {
        return Err("HTML body spec without HTML content.".to_owned());
    }
    if format != BodyFormat::Html && !html.is_empty() {
        return Err("HTML content outside the html format.".to_owned());
    }
    let emote = match value["msgtype"].as_str().unwrap_or("text") {
        "text" => false,
        "emote" => true,
        _ => return Err("Unknown body msgtype.".to_owned()),
    };
    let mut emoticons: Vec<OutgoingEmoticon> = Vec::new();
    if let Some(map) = value.get("emoticons").and_then(|v| v.as_object()) {
        for (code, target) in map {
            let (mxc, body) = match target {
                serde_json::Value::String(mxc) => (mxc.as_str(), ""),
                serde_json::Value::Object(o) => (
                    o.get("url").and_then(|v| v.as_str()).unwrap_or(""),
                    o.get("body").and_then(|v| v.as_str()).unwrap_or(""),
                ),
                _ => continue,
            };
            if !crate::stickers::is_valid_mxc(mxc) {
                continue;
            }
            if code.len() < 3 || !code.starts_with(':') || !code.ends_with(':') {
                continue;
            }
            let body: String = body
                .chars()
                .map(|c| if c.is_control() { ' ' } else { c })
                .collect::<String>()
                .split_whitespace()
                .collect::<Vec<_>>()
                .join(" ")
                .chars()
                .take(160)
                .collect();
            let alt = if body.is_empty() {
                code.trim_matches(':').to_owned()
            } else {
                body
            };
            emoticons.push(OutgoingEmoticon { code: code.clone(), mxc: mxc.to_owned(), alt });
        }
        emoticons.sort_by(|a, b| b.code.len().cmp(&a.code.len()));
    }
    Ok(SendBodySpec { format, html, emote, emoticons })
}

fn substitute_emoticons(html: &str, emoticons: &[OutgoingEmoticon]) -> String {
    if emoticons.is_empty() {
        return html.to_owned();
    }
    let mut out = String::with_capacity(html.len());
    let bytes = html.as_bytes();
    let mut i = 0usize;
    let mut literal_depth = 0usize;
    while i < html.len() {
        if bytes[i] == b'<' {
            let Some(close) = html[i..].find('>') else {
                out.push_str(&html[i..]);
                break;
            };
            let tag = &html[i..i + close + 1];
            let lower = tag.to_ascii_lowercase();
            if lower.starts_with("<code") || lower.starts_with("<pre") {
                literal_depth += 1;
            } else if lower.starts_with("</code") || lower.starts_with("</pre") {
                literal_depth = literal_depth.saturating_sub(1);
            }
            out.push_str(tag);
            i += close + 1;
            continue;
        }
        if literal_depth == 0 && bytes[i] == b':' {
            let mut matched = false;
            for emoticon in emoticons {
                let (code, mxc) = (&emoticon.code, &emoticon.mxc);
                if html[i..].starts_with(code.as_str()) {
                    // Not inside a URL run: look back for a scheme separator with no
                    // whitespace since. Bytes, not chars: 160 bytes back can land inside a
                    // code point, and slicing there panics (silently losing the send). Using
                    // the whole string instead is equivalent, since only the last run is
                    // inspected.
                    let preceding = out
                        .get(out.len().saturating_sub(160)..)
                        .unwrap_or(out.as_str());
                    let in_url = preceding
                        .rsplit(|c: char| c.is_whitespace() || c == '>')
                        .next()
                        .map(|run| run.contains("://"))
                        .unwrap_or(false);
                    if in_url {
                        break;
                    }
                    let label = code.trim_matches(':');
                    out.push_str("<img data-mx-emoticon src=\"");
                    out.push_str(&html_escape_attr(mxc));
                    out.push_str("\" alt=\"");
                    out.push_str(&html_escape_attr(&emoticon.alt));
                    out.push_str("\" title=\"");
                    out.push_str(&html_escape_attr(label));
                    out.push_str("\" height=\"32\">");
                    i += code.len();
                    matched = true;
                    break;
                }
            }
            if matched {
                continue;
            }
        }
        let step = html[i..].chars().next().map(|c| c.len_utf8()).unwrap_or(1);
        out.push_str(&html[i..i + step]);
        i += step;
    }
    out
}

fn html_escape_attr(value: &str) -> String {
    value
        .replace('&', "&amp;")
        .replace('"', "&quot;")
        .replace('<', "&lt;")
        .replace('>', "&gt;")
}

fn strip_non_mxc_images(html: &str) -> String {
    let mut out = String::with_capacity(html.len());
    let mut rest = html;
    loop {
        let Some(found) = find_img_tag(rest) else {
            out.push_str(rest);
            return out;
        };
        out.push_str(&rest[..found]);
        let tail = &rest[found..];
        let Some(close) = tail.find('>') else { return out };
        let tag = &tail[..=close];
        if img_src_is_mxc(tag) {
            out.push_str(tag);
        }
        rest = &tail[close + 1..];
    }
}

fn find_img_tag(html: &str) -> Option<usize> {
    let bytes = html.as_bytes();
    let mut i = 0usize;
    while i + 4 <= bytes.len() {
        // `get`, not a length check and slice: slicing across a code point panics.
        if bytes[i] == b'<'
            && html
                .get(i + 1..i + 4)
                .is_some_and(|name| name.eq_ignore_ascii_case("img"))
        {
            let after = bytes.get(i + 4).copied();
            if matches!(after, None | Some(b' ') | Some(b'\t') | Some(b'\n')
                             | Some(b'\r') | Some(b'/') | Some(b'>')) {
                return Some(i);
            }
        }
        i += 1;
    }
    None
}

fn img_src_is_mxc(tag: &str) -> bool {
    let lower = tag.to_ascii_lowercase();
    let mut from = 0usize;
    while let Some(at) = lower[from..].find("src") {
        let start = from + at;
        let before_ok = start == 0
            || matches!(lower.as_bytes()[start - 1],
                        b' ' | b'\t' | b'\n' | b'\r' | b'<' | b'"' | b'\'');
        let after = lower[start + 3..].trim_start();
        if before_ok && after.starts_with('=') {
            let value = after[1..].trim_start();
            let terminated = if let Some(rest) = value.strip_prefix('"') {
                rest.split('"').next().unwrap_or("")
            } else if let Some(rest) = value.strip_prefix('\'') {
                rest.split('\'').next().unwrap_or("")
            } else {
                value
                    .split(|c: char| c.is_whitespace() || c == '>')
                    .next()
                    .unwrap_or("")
            };
            return terminated.starts_with("mxc://")
                && terminated.len() > "mxc://".len();
        }
        from = start + 3;
    }
    false
}

pub(crate) fn sanitize_outgoing_formatted(msgtype: &mut MessageType) {
    use matrix_sdk::ruma::html::{
        ElementAttributesSchemes, Html, ListBehavior, PropertiesNames,
        SanitizerConfig,
    };
    let slot = match msgtype {
        MessageType::Text(text) => &mut text.formatted,
        MessageType::Emote(emote) => &mut emote.formatted,
        _ => return,
    };
    let Some(formatted) = slot.as_mut() else { return };
    // Pin the scheme rather than inherit it: with the attribute added and the
    // scheme implicit, `<img src="https://tracker.example/pixel.png">` passed
    // the strict config.
    let config = SanitizerConfig::strict()
        .allow_attributes(
            [PropertiesNames { parent: "img", properties: &["data-mx-emoticon"] }],
            ListBehavior::Add,
        )
        .allow_schemes(
            [
                ElementAttributesSchemes {
                    element: "img",
                    attr_schemes: &[PropertiesNames {
                        parent: "src",
                        properties: &["mxc"],
                    }],
                },
                // `a` must be restated: Override replaces the whole scheme list, and an
                // element missing from it is not scheme-checked at all (`javascript:`
                // hrefs would pass). These are the spec's link schemes.
                ElementAttributesSchemes {
                    element: "a",
                    attr_schemes: &[PropertiesNames {
                        parent: "href",
                        properties: &["http", "https", "ftp", "mailto", "magnet"],
                    }],
                },
            ],
            ListBehavior::Override,
        );
    let html = Html::parse(&strip_non_mxc_images(&formatted.body));
    html.sanitize_with(&config);
    formatted.body = html.to_string();
    if formatted.body.trim().is_empty() {
        *slot = None;
    }
}

fn apply_emoticons(msgtype: &mut MessageType, spec: &SendBodySpec) {
    if spec.emoticons.is_empty() {
        return;
    }
    let (plain, formatted) = match msgtype {
        MessageType::Text(text) => (text.body.clone(), &mut text.formatted),
        MessageType::Emote(emote) => (emote.body.clone(), &mut emote.formatted),
        _ => return,
    };
    let source = match formatted.as_ref() {
        Some(existing) => existing.body.clone(),
        None => html_escape_attr(&plain),
    };
    let replaced = substitute_emoticons(&source, &spec.emoticons);
    if replaced == source && formatted.is_none() {
        return;
    }
    *formatted = Some(FormattedBody::html(replaced));
}

pub(crate) fn composed_content(body: &str, spec: &SendBodySpec) -> RoomMessageEventContent {
    let mut message = match (spec.format, spec.emote) {
        (BodyFormat::Markdown, false) => RoomMessageEventContent::text_markdown(body),
        (BodyFormat::Markdown, true) => RoomMessageEventContent::emote_markdown(body),
        (BodyFormat::Plain, false) => RoomMessageEventContent::text_plain(body),
        (BodyFormat::Plain, true) => RoomMessageEventContent::emote_plain(body),
        (BodyFormat::Html, false) => {
            RoomMessageEventContent::text_html(body, spec.html.clone())
        }
        (BodyFormat::Html, true) => {
            RoomMessageEventContent::emote_html(body, spec.html.clone())
        }
    };
    match spec.format {
        BodyFormat::Markdown => {
            set_mention_plain_body(&mut message.msgtype, body);
            sanitize_outgoing_formatted(&mut message.msgtype);
        }
        BodyFormat::Plain => {}
        BodyFormat::Html => sanitize_outgoing_formatted(&mut message.msgtype),
    }
    apply_emoticons(&mut message.msgtype, spec);
    if !spec.emoticons.is_empty() {
        sanitize_outgoing_formatted(&mut message.msgtype);
    }
    message
}

pub(crate) fn composed_content_without_relation(
    body: &str,
    spec: &SendBodySpec,
) -> RoomMessageEventContentWithoutRelation {
    let mut message = match (spec.format, spec.emote) {
        (BodyFormat::Markdown, false) => {
            RoomMessageEventContentWithoutRelation::text_markdown(body)
        }
        (BodyFormat::Markdown, true) => {
            RoomMessageEventContentWithoutRelation::emote_markdown(body)
        }
        (BodyFormat::Plain, false) => {
            RoomMessageEventContentWithoutRelation::text_plain(body)
        }
        (BodyFormat::Plain, true) => {
            RoomMessageEventContentWithoutRelation::emote_plain(body)
        }
        (BodyFormat::Html, false) => {
            RoomMessageEventContentWithoutRelation::text_html(body, spec.html.clone())
        }
        (BodyFormat::Html, true) => {
            RoomMessageEventContentWithoutRelation::emote_html(body, spec.html.clone())
        }
    };
    match spec.format {
        BodyFormat::Markdown => {
            set_mention_plain_body(&mut message.msgtype, body);
            sanitize_outgoing_formatted(&mut message.msgtype);
        }
        BodyFormat::Plain => {}
        BodyFormat::Html => sanitize_outgoing_formatted(&mut message.msgtype),
    }
    apply_emoticons(&mut message.msgtype, spec);
    if !spec.emoticons.is_empty() {
        sanitize_outgoing_formatted(&mut message.msgtype);
    }
    message
}

pub(crate) fn build_poll_start_content(
    question: &str,
    answers: &[String],
    answer_ids: &[String],
    undisclosed: bool,
    max_selections: u64,
) -> Result<NewUnstablePollStartEventContent, String> {
    let question = question.trim();
    if question.is_empty() {
        return Err("A poll needs a question.".to_owned());
    }
    let trimmed: Vec<&str> = answers
        .iter()
        .map(|text| text.trim())
        .filter(|text| !text.is_empty())
        .collect();
    if trimmed.len() < 2 {
        return Err("A poll needs at least two answers.".to_owned());
    }
    if !answer_ids.is_empty() {
        if answer_ids.len() != trimmed.len() {
            return Err("A poll needs one id per answer.".to_owned());
        }
        if answer_ids.iter().any(|id| id.trim().is_empty()) {
            return Err("Poll answer ids cannot be empty.".to_owned());
        }
        let mut seen = std::collections::HashSet::new();
        if !answer_ids.iter().all(|id| seen.insert(id.as_str())) {
            return Err("Poll answer ids must be unique.".to_owned());
        }
    }
    let unique_ms = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_millis())
        .unwrap_or(0);
    let poll_answers: Vec<UnstablePollAnswer> = trimmed
        .iter()
        .enumerate()
        .map(|(idx, text)| {
            let id = answer_ids
                .get(idx)
                .cloned()
                .unwrap_or_else(|| format!("lp{unique_ms:x}-{idx}"));
            UnstablePollAnswer::new(id, *text)
        })
        .collect();
    let poll_answers = UnstablePollAnswers::try_from(poll_answers)
        .map_err(|_| "A poll allows at most 20 answers.".to_owned())?;

    let mut block = UnstablePollStartContentBlock::new(question, poll_answers);
    block.kind = if undisclosed {
        PollKind::Undisclosed
    } else {
        PollKind::Disclosed
    };
    let clamped = max_selections.clamp(1, trimmed.len() as u64);
    if let Some(max) = matrix_sdk::ruma::UInt::new(clamped) {
        block.max_selections = max;
    }

    let mut fallback = question.to_owned();
    for (idx, text) in trimmed.iter().enumerate() {
        fallback.push_str(&format!("\n{}. {}", idx + 1, text));
    }
    Ok(NewUnstablePollStartEventContent::plain_text(fallback, block))
}

pub(crate) struct PollView {
    pub question: String,
    pub disclosed: bool,
    pub max_selections: u64,
    pub answers: Vec<(String, String)>,
    pub votes: HashMap<String, Vec<String>>,
    pub ended: bool,
    pub edited: bool,
}

impl PollView {
    fn from_stable(
        start: matrix_sdk::ruma::events::poll::start::PollStartEventContent,
        tally: crate::stablepoll::Tally,
    ) -> Self {
        use matrix_sdk::ruma::events::poll::start::PollKind as StableKind;
        let text = |block: &matrix_sdk::ruma::events::message::TextContentBlock| {
            block.find_plain().unwrap_or_default().to_owned()
        };
        PollView {
            question: text(&start.poll.question.text),
            disclosed: matches!(start.poll.kind, StableKind::Disclosed),
            max_selections: u64::from(start.poll.max_selections),
            answers: start
                .poll
                .answers
                .iter()
                .map(|answer| (answer.id.clone(), text(&answer.text)))
                .collect(),
            votes: tally.votes,
            ended: tally.ended,
            edited: false,
        }
    }

    fn from_results(results: PollResult) -> Self {
        PollView {
            question: results.question,
            disclosed: matches!(results.kind, PollKind::Disclosed),
            max_selections: results.max_selections,
            answers: results
                .answers
                .into_iter()
                .map(|answer| (answer.id, answer.text))
                .collect(),
            votes: results
                .votes
                .into_iter()
                .map(|(answer, users)| {
                    (answer, users.into_iter().map(|user| user.to_string()).collect())
                })
                .collect(),
            ended: results.end_time.is_some(),
            edited: results.has_been_edited,
        }
    }
}

fn fill_poll_content(
    out: &mut serde_json::Value,
    view: &PollView,
    fallback_text: Option<String>,
    own_user: &str,
) {
    let show_counts = view.disclosed || view.ended;

    let mut voters: Vec<&str> = view
        .votes
        .values()
        .flatten()
        .map(String::as_str)
        .collect();
    voters.sort_unstable();
    voters.dedup();

    let answers: Vec<serde_json::Value> = view
        .answers
        .iter()
        .map(|(id, text)| {
            let votes = view.votes.get(id);
            let count = votes.map(Vec::len).unwrap_or(0);
            let by_me = votes
                .map(|v| v.iter().any(|voter| voter == own_user))
                .unwrap_or(false);
            json!({
                "id": id,
                "text": text,
                "count": if show_counts { count } else { 0 },
                "by_me": by_me,
            })
        })
        .collect();

    out["msgtype"] = "poll".into();
    out["body"] = fallback_text
        .unwrap_or_else(|| view.question.clone())
        .into();
    out["poll_question"] = view.question.clone().into();
    out["poll_kind"] =
        if view.disclosed { "disclosed" } else { "undisclosed" }.into();
    out["poll_max_selections"] = view.max_selections.into();
    out["poll_answers"] = answers.into();
    out["poll_total_voters"] = (voters.len() as u64).into();
    out["poll_ended"] = view.ended.into();
    if view.edited {
        out["edited"] = true.into();
    }
}

fn thread_latest_kind(content: &TimelineItemContent) -> &'static str {
    content_kind(content).0
}

fn content_kind(content: &TimelineItemContent) -> (&'static str, usize) {
    match content {
        TimelineItemContent::MsgLike(msg_like) => match &msg_like.kind {
            MsgLikeKind::Message(message) => {
                let summary = message_summary(message.msgtype());
                (summary.kind, summary.count)
            }
            MsgLikeKind::Redacted => ("redacted", 0),
            MsgLikeKind::UnableToDecrypt(_) => ("encrypted", 0),
            MsgLikeKind::Sticker(_) => ("sticker", 0),
            MsgLikeKind::Poll(_) => ("poll", 0),
            MsgLikeKind::Other(other)
                if other.event_type().to_string() == crate::stablepoll::START_TYPE =>
            {
                ("poll", 0)
            }
            _ => ("unsupported", 0),
        },
        _ => ("unsupported", 0),
    }
}

fn content_preview(content: &TimelineItemContent) -> String {
    content_preview_capped(content, 80)
}

fn reply_preview(content: &TimelineItemContent) -> String {
    let preview = content_preview_capped(content, 320);
    if is_emote_content(content) {
        format!("* {preview}")
    } else {
        preview
    }
}

fn is_emote_content(content: &TimelineItemContent) -> bool {
    matches!(
        content,
        TimelineItemContent::MsgLike(msg_like)
            if matches!(
                &msg_like.kind,
                MsgLikeKind::Message(message)
                    if matches!(message.msgtype(), MessageType::Emote(_))
            )
    )
}

pub(crate) const SPOILER_MASK: &str = "\u{2588}\u{2588}\u{2588}";

/// Plain text of a message's HTML: rendered text, not Markdown source, with
/// every spoiler masked and the reply fallback dropped.
pub(crate) fn html_preview_text(html: &str) -> String {
    use html5ever::tokenizer::{
        BufferQueue, TagKind, Token, TokenSink, TokenSinkResult, Tokenizer, TokenizerOpts,
    };
    #[derive(Default)]
    struct State {
        out: String,
        spoiler: usize,
        reply: usize,
    }
    struct Sink(std::cell::RefCell<State>);
    impl TokenSink for Sink {
        type Handle = ();
        fn process_token(&self, token: Token, _: u64) -> TokenSinkResult<()> {
            let mut s = self.0.borrow_mut();
            match token {
                Token::TagToken(tag) => {
                    let name = tag.name.as_ref();
                    let start = tag.kind == TagKind::StartTag;
                    if name == "mx-reply" {
                        s.reply = if start { s.reply + 1 } else { s.reply.saturating_sub(1) };
                    } else if s.spoiler > 0 {
                        if name == "span" {
                            s.spoiler = if start { s.spoiler + 1 } else { s.spoiler - 1 };
                        }
                    } else if s.reply == 0 {
                        if start
                            && name == "span"
                            && tag.attrs.iter().any(|a| a.name.local.as_ref() == "data-mx-spoiler")
                        {
                            s.out.push(' ');
                            s.out.push_str(SPOILER_MASK);
                            s.out.push(' ');
                            s.spoiler = 1;
                        } else if matches!(
                            name,
                            "br" | "p" | "div" | "li" | "blockquote" | "tr" | "pre" | "ul" | "ol"
                                | "h1" | "h2" | "h3" | "h4" | "h5" | "h6"
                        ) {
                            s.out.push('\n');
                        }
                    }
                }
                Token::CharacterTokens(text) if s.spoiler == 0 && s.reply == 0 => {
                    s.out.push_str(&text);
                }
                _ => {}
            }
            TokenSinkResult::Continue
        }
    }
    let mut input = BufferQueue::default();
    input.push_back(tendril::StrTendril::from(html));
    let tokenizer = Tokenizer::new(Sink(Default::default()), TokenizerOpts::default());
    let _ = tokenizer.feed(&mut input);
    tokenizer.end();
    let out = tokenizer.sink.0.into_inner().out;
    let lines: Vec<String> = out
        .lines()
        .map(|l| l.split_whitespace().collect::<Vec<_>>().join(" "))
        .filter(|l| !l.is_empty())
        .collect();
    lines.join("\n")
}

pub(crate) fn msgtype_formatted(msgtype: &MessageType) -> Option<&FormattedBody> {
    match msgtype {
        MessageType::Text(c) => c.formatted.as_ref(),
        MessageType::Notice(c) => c.formatted.as_ref(),
        MessageType::Emote(c) => c.formatted.as_ref(),
        MessageType::Image(c) => c.formatted.as_ref(),
        MessageType::Video(c) => c.formatted.as_ref(),
        MessageType::Audio(c) => c.formatted.as_ref(),
        MessageType::File(c) => c.formatted.as_ref(),
        _ => None,
    }
}

/// A message's preview line: the rendered text when it carries HTML.
pub(crate) fn message_preview_text(msgtype: &MessageType) -> String {
    let summary = message_summary(msgtype);
    match msgtype_formatted(msgtype) {
        Some(formatted)
            if formatted.format == MessageFormat::Html
                && summary.text == msgtype.body() =>
        {
            html_preview_text(&formatted.body)
        }
        _ => summary.text,
    }
}

fn content_preview_capped(content: &TimelineItemContent, max: usize) -> String {
    let text = match content {
        TimelineItemContent::MsgLike(msg_like) => match &msg_like.kind {
            MsgLikeKind::Message(message) => message_preview_text(message.msgtype()),
            MsgLikeKind::Redacted => "[message deleted]".to_owned(),
            MsgLikeKind::UnableToDecrypt(_) => "[unable to decrypt]".to_owned(),
            MsgLikeKind::Sticker(_) => "[sticker]".to_owned(),
            MsgLikeKind::Poll(state) => {
                let question = state.results().question;
                if question.is_empty() {
                    "[poll]".to_owned()
                } else {
                    format!("Poll: {question}")
                }
            }
            MsgLikeKind::Other(other)
                if other.event_type().to_string() == crate::stablepoll::START_TYPE =>
            {
                "[poll]".to_owned()
            }
            MsgLikeKind::Other(_) | MsgLikeKind::LiveLocation(_) => {
                "[unsupported event]".to_owned()
            }
        },
        _ => "[event]".to_owned(),
    };
    if text.chars().count() > max {
        let mut out: String = text.chars().take(max).collect();
        out.push('\u{2026}');
        out
    } else {
        text
    }
}

fn utd_sessions_in<'a>(
    items: impl Iterator<Item = &'a Arc<TimelineItem>>,
) -> Vec<String> {
    use matrix_sdk_base::crypto::types::events::UtdCause;

    let mut out: Vec<String> = Vec::new();
    for item in items {
        let TimelineItemKind::Event(event) = item.kind() else { continue };
        let TimelineItemContent::MsgLike(msg_like) = event.content() else {
            continue;
        };
        let MsgLikeKind::UnableToDecrypt(encrypted) = &msg_like.kind else {
            continue;
        };
        if let EncryptedMessage::MegolmV1AesSha2 { session_id, cause, .. } = encrypted {
            if *cause != UtdCause::Malformed && !out.contains(session_id) {
                out.push(session_id.clone());
            }
        }
    }
    out
}

pub(crate) fn redaction_error_category(
    kind: Option<&matrix_sdk::ruma::api::error::ErrorKind>,
    text: &str,
) -> &'static str {
    use matrix_sdk::ruma::api::error::ErrorKind;
    match kind {
        Some(ErrorKind::LimitExceeded(_)) => "rate_limited",
        Some(ErrorKind::Forbidden) => "forbidden",
        Some(ErrorKind::NotFound) => "not_found",
        _ => crate::rooms::classify_room_error(text),
    }
}

async fn own_can_redact_other(room: &matrix_sdk::Room) -> bool {
    let own = room.own_user_id().to_owned();
    room.power_levels()
        .await
        .map(|levels| levels.user_can_redact_event_of_other(&own))
        .unwrap_or(false)
}

pub(crate) fn redaction_retry_after_ms(err: &matrix_sdk::HttpError) -> Option<u64> {
    use matrix_sdk::ruma::api::error::{ErrorKind, LimitExceededErrorData};
    let ErrorKind::LimitExceeded(LimitExceededErrorData { retry_after, .. }) =
        err.client_api_error_kind()?
    else {
        return None;
    };
    crate::presence::retry_after_to_ms(retry_after.as_ref()?)
}

pub(crate) fn redaction_finished_payload(
    room_id: &str,
    event_id: &str,
    room_generation: u64,
    lifecycle: u64,
    category: Option<&'static str>,
) -> serde_json::Value {
    json!({
        "type": "timeline_redaction_finished",
        "room_id": room_id,
        "event_id": event_id,
        "room_generation": room_generation,
        "lifecycle": lifecycle,
        "ok": category.is_none(),
        "category": category.unwrap_or_default(),
    })
}

fn classify_backup_error(err: &matrix_sdk::Error) -> BackupOutcome {
    use matrix_sdk::ruma::api::error::ErrorKind;
    match err.client_api_error_kind() {
        Some(ErrorKind::NotFound) => BackupOutcome::Definitive,
        Some(ErrorKind::Unrecognized) | Some(ErrorKind::Forbidden) => {
            BackupOutcome::PermanentRefusal
        }
        _ => BackupOutcome::Inconclusive,
    }
}

pub(crate) enum RecoveryScope {
    Room(u64),
    Thread { root_event_id: String, generation: u64 },
    Context(u64),
}

fn recover_keys_for_utds(
    registry: &Arc<TimelineRegistry>,
    client: &Client,
    room_id: &str,
    timeline: &Arc<Timeline>,
    sessions: Vec<String>,
    scope: RecoveryScope,
    lifecycle: u64,
) {
    if sessions.is_empty() {
        return;
    }
    let epoch = registry.backup_epoch();
    let registry = Arc::clone(registry);
    let client = client.clone();
    let timeline = Arc::clone(timeline);
    let room_id = room_id.to_owned();
    tokio::spawn(async move {
        // Room, thread and context timelines have separate generations; answering
        // to the wrong one lets a late callback mutate the next timeline. The
        // caller names which.
        let current = |registry: &Arc<TimelineRegistry>| match &scope {
            RecoveryScope::Room(generation) => {
                registry.view_current(&room_id, *generation, lifecycle)
            }
            RecoveryScope::Thread { root_event_id, generation } => {
                registry.thread_view_current(
                    &room_id, root_event_id, *generation, lifecycle,
                )
            }
            RecoveryScope::Context(generation) => {
                registry.context_current(*generation, lifecycle)
            }
        };
        let fresh = |registry: &Arc<TimelineRegistry>| {
            current(registry) && registry.backup_epoch() == epoch
        };
        if !current(&registry) {
            return;
        }
        let emit = |state: &str, count: usize, inconclusive: usize| {
            // Guarded: C++ drops the lifecycle field, so this is the only gate against
            // a previous account's pass reporting into the next.
            if current(&registry) {
                enqueue(
                    &registry.events,
                    json!({
                        "type": "crypto_bootstrap",
                        "kind": "auto_key_recovery",
                        "state": state,
                        "count": count,
                        "inconclusive": inconclusive,
                        "lifecycle": lifecycle,
                    }),
                );
            }
        };
        let backups = client.encryption().backups();
        if !backups.are_enabled().await {
            if registry.mark_backup_attempt_in(
                epoch, "\u{1f}auto-recovery-no-backup", std::time::Instant::now(),
            ) {
                emit("skipped_no_backup_key", 0, 0);
            }
            return;
        }
        let Ok(room_ref) = RoomId::parse(&room_id) else { return };
        const MAX_SESSIONS_PER_PASS: usize = 32;
        let mut wanted: Vec<String> = Vec::new();
        for session_id in sessions {
            if wanted.len() >= MAX_SESSIONS_PER_PASS {
                break;
            }
            let key = format!("{room_id}\u{1f}{session_id}");
            if registry.mark_backup_attempt_in(epoch, &key, std::time::Instant::now()) {
                wanted.push(session_id);
            }
        }
        if wanted.is_empty() {
            return;
        }
        tokio::time::sleep(SDK_KEY_RECOVERY_GRACE).await;
        if !fresh(&registry) {
            return;
        }
        let asked = wanted.len();
        let wanted =
            still_undecryptable(wanted, &utd_session_ids(&timeline).await);
        if wanted.is_empty() {
            emit("resolved_before_fetch", asked, 0);
            return;
        }
        emit("started", wanted.len(), 0);
        let mut downloaded = 0usize;
        let mut inconclusive = 0usize;
        let mut no_decryption_key = 0usize;
        for session_id in &wanted {
            if !fresh(&registry) {
                return;
            }
            let key = format!("{room_id}\u{1f}{session_id}");
            match backups.download_room_key(&room_ref, session_id).await {
                Ok(true) => {
                    downloaded += 1;
                    registry.record_backup_outcome_in(
                        epoch, &key, BackupOutcome::Definitive,
                    );
                }
                Ok(false) => {
                    no_decryption_key += 1;
                    registry.record_backup_outcome_in(
                        epoch, &key, BackupOutcome::NoDecryptionKey,
                    );
                }
                Err(err) => {
                    let outcome = classify_backup_error(&err);
                    if outcome == BackupOutcome::Inconclusive {
                        inconclusive += 1;
                    }
                    registry.record_backup_outcome_in(epoch, &key, outcome);
                }
            }
        }
        if !current(&registry) {
            return;
        }
        timeline.retry_decryption(wanted.iter().cloned()).await;
        if !current(&registry) {
            return;
        }
        emit(
            if downloaded > 0 {
                "ok"
            } else if no_decryption_key > 0 {
                "no_decryption_key"
            } else if inconclusive > 0 {
                "failed"
            } else {
                "no_keys_found"
            },
            downloaded,
            inconclusive,
        );
    });
}

const SDK_KEY_RECOVERY_GRACE: std::time::Duration =
    std::time::Duration::from_secs(2);

fn still_undecryptable(wanted: Vec<String>, undecryptable_now: &[String]) -> Vec<String> {
    wanted
        .into_iter()
        .filter(|session| undecryptable_now.contains(session))
        .collect()
}

async fn utd_session_ids(timeline: &Timeline) -> Vec<String> {
    utd_sessions_in(timeline.items().await.iter())
}

#[cfg(test)]
pub(crate) async fn utd_session_ids_for_test(timeline: &Timeline) -> Vec<String> {
    utd_session_ids(timeline).await
}

#[cfg(test)]
pub(crate) fn recover_keys_for_utds_for_test(
    registry: &Arc<TimelineRegistry>,
    client: &Client,
    room_id: &str,
    timeline: &Arc<Timeline>,
    sessions: Vec<String>,
) {
    let room_gen = registry.views.lock().unwrap().get(room_id).unwrap().room_gen;
    recover_keys_for_utds(
        registry, client, room_id, timeline, sessions,
        RecoveryScope::Room(room_gen), registry.lifecycle(),
    );
}

fn cleartext_thread_root(
    raw: &matrix_sdk::ruma::serde::Raw<AnySyncTimelineEvent>,
) -> Option<String> {
    if raw.get_field::<String>("type").ok().flatten().as_deref()
        != Some("m.room.encrypted")
    {
        return None;
    }
    raw_thread_root(raw)
}

fn raw_thread_root(raw: &matrix_sdk::ruma::serde::Raw<AnySyncTimelineEvent>) -> Option<String> {
    let content = raw.get_field::<serde_json::Value>("content").ok().flatten()?;
    let relation = content.get("m.relates_to")?;
    if relation.get("rel_type")?.as_str()? != "m.thread" {
        return None;
    }
    let root = relation.get("event_id")?.as_str()?;
    matrix_sdk::ruma::EventId::parse(root).ok().map(|id| id.to_string())
}

fn is_thread_reply_fallback(raw: &matrix_sdk::ruma::serde::Raw<AnySyncTimelineEvent>) -> bool {
    let Some(content) = raw.get_field::<serde_json::Value>("content").ok().flatten() else {
        return false;
    };
    let Some(relation) = content.get("m.relates_to") else { return false };
    relation.get("rel_type").and_then(|v| v.as_str()) == Some("m.thread")
        && relation.get("is_falling_back").and_then(|v| v.as_bool()) == Some(true)
}

fn decrypted_thread_root(
    raw: &matrix_sdk::ruma::serde::Raw<AnySyncTimelineEvent>,
) -> Option<String> {
    let content = raw.get_field::<serde_json::Value>("content").ok().flatten()?;
    let relation = content.get("m.relates_to")?;
    if relation.get("rel_type")?.as_str()? != "m.thread" {
        return None;
    }
    relation.get("event_id")?.as_str().map(str::to_owned)
}

fn utd_category(encrypted: &EncryptedMessage) -> &'static str {
    use matrix_sdk_base::crypto::types::events::UtdCause;
    match encrypted {
        EncryptedMessage::MegolmV1AesSha2 { cause, .. } => match cause {
            UtdCause::Malformed => "malformed",
            UtdCause::SentBeforeWeJoined => "membership",
            UtdCause::VerificationViolation => "sender_identity_changed",
            UtdCause::UnsignedDevice | UtdCause::UnknownDevice => "sender_unverified_device",
            UtdCause::WithheldForUnverifiedOrInsecureDevice | UtdCause::WithheldBySender => {
                "withheld"
            }
            _ => "no_key",
        },
        EncryptedMessage::OlmV1Curve25519AesSha2 { .. } | EncryptedMessage::Unknown => "no_key",
    }
}

pub fn sessions_by_room_from_import(
    keys: &std::collections::BTreeMap<
        matrix_sdk::ruma::OwnedRoomId,
        std::collections::BTreeMap<String, std::collections::BTreeSet<String>>,
    >,
) -> Vec<(String, Vec<String>)> {
    keys.iter()
        .map(|(room_id, by_sender)| {
            let mut sessions: Vec<String> =
                by_sender.values().flatten().cloned().collect();
            sessions.sort();
            sessions.dedup();
            (room_id.to_string(), sessions)
        })
        .collect()
}

#[cfg(test)]
mod tests {
    use super::{
        backup_attempt_allowed, backup_attempt_backoff, failed_state_parse_body,
        failed_state_sentence, find_img_tag, membership_sentence, state_sentence,
        state_sentence_english, room_background_sentence,
        is_rtc_membership_event, raw_displayed_formatted_body,
        sessions_by_room_from_import, state_row_text, substitute_emoticons,
        attachment_config, parse_reply_target, TimelineRegistry, MAX_BACKUP_ATTEMPTS,
        still_undecryptable, SDK_KEY_RECOVERY_GRACE,
        redaction_error_category, redaction_finished_payload,
        send_failure,
    };

    use matrix_sdk::ruma::events::AnySyncTimelineEvent;
    use std::collections::{BTreeMap, BTreeSet, VecDeque};

    #[test]
    fn a_restored_wedged_echo_still_reads_as_a_403() {
        let wedged = |msg: &str| matrix_sdk::Error::SendQueueWedgeError(Box::new(
            matrix_sdk::QueueWedgeError::GenericApiError { msg: msg.to_owned() },
        ));
        assert!(super::send_refused_with_403(&wedged(
            "the server returned an error: [403 / M_FORBIDDEN] You are not in this room"
        )));
        assert!(!super::send_refused_with_403(&wedged("[429 / M_LIMIT_EXCEEDED] slow down")));
        assert!(!super::send_refused_with_403(&wedged("[4030 / M_UNKNOWN]")));
        assert!(!super::send_refused_with_403(&wedged(
            "the server returned an error: [500 / M_UNKNOWN] upstream said [403 / M_FORBIDDEN]"
        )));
    }

    fn olm_policy_failure(
        cause: matrix_sdk_base::crypto::SessionRecipientCollectionError,
    ) -> matrix_sdk::Error {
        matrix_sdk::Error::OlmError(Box::new(
            matrix_sdk_base::crypto::OlmError::SessionRecipientCollectionError(cause),
        ))
    }

    fn queue_failure(kind: matrix_sdk::QueueWedgeError) -> matrix_sdk::Error {
        matrix_sdk::Error::SendQueueWedgeError(Box::new(kind))
    }

    #[test]
    fn send_refusal_timeline_carries_each_typed_category_and_users() {
        use matrix_sdk_base::crypto::SessionRecipientCollectionError as Cause;
        let alice = matrix_sdk::ruma::UserId::parse("@alice:example.org").unwrap();
        let bob = matrix_sdk::ruma::UserId::parse("@bob:example.org").unwrap();

        let failure = send_failure(&olm_policy_failure(Cause::CrossSigningNotSetup), false);
        assert_eq!(failure.category, "cross_signing_missing");

        let failure = send_failure(&olm_policy_failure(Cause::SendingFromUnverifiedDevice), false);
        assert_eq!(failure.category, "own_session_unverified");

        let changed = olm_policy_failure(Cause::VerifiedUserChangedIdentity(vec![
            bob.clone(),
            alice.clone(),
        ]));
        let failure = send_failure(&changed, false);
        assert_eq!(failure.category, "verified_identity_changed");
        assert_eq!(failure.users, vec![alice.to_string(), bob.to_string()]);

        let failure = send_failure(
            &queue_failure(matrix_sdk::QueueWedgeError::IdentityViolations {
                users: vec![bob.clone()],
            }),
            false,
        );
        assert_eq!(failure.category, "verified_identity_changed");
        assert_eq!(failure.users, vec![bob.to_string()]);

        let failure = send_failure(
            &queue_failure(matrix_sdk::QueueWedgeError::CrossVerificationRequired),
            false,
        );
        assert_eq!(failure.category, "cross_verification_required");
        assert!(failure.users.is_empty());
    }

    #[test]
    fn send_refusal_flattened_wedge_keeps_its_policy_cause_on_the_timeline() {
        let failure = send_failure(
            &queue_failure(matrix_sdk::QueueWedgeError::GenericApiError {
                msg: "Other unrecoverable error: Own verification is required".to_owned(),
            }),
            false,
        );
        assert_eq!(failure.category, "cross_verification_required");
        assert!(failure.users.is_empty());

        let failure = send_failure(
            &queue_failure(matrix_sdk::QueueWedgeError::GenericApiError {
                msg: "encryption failed due to an error collecting the recipient devices: \
                      Encryption failed because cross-signing is not set up on your account"
                    .to_owned(),
            }),
            false,
        );
        assert_eq!(failure.category, "cross_signing_missing");
        assert!(failure.users.is_empty());
    }

    #[test]
    fn send_refusal_unsupported_algorithm_keeps_its_cause_on_the_timeline() {
        use matrix_sdk_base::crypto::{EventError, OlmError};

        let olm = matrix_sdk::Error::OlmError(Box::new(OlmError::EventError(
            EventError::UnsupportedAlgorithm,
        )));
        let failure = send_failure(&olm, false);
        assert_eq!(failure.category, "unsupported_encryption");
        assert!(failure.users.is_empty());

        let failure = send_failure(
            &queue_failure(matrix_sdk::QueueWedgeError::GenericApiError {
                msg: "Other unrecoverable error: the Encrypted message has been \
                      encrypted with a unsupported algorithm."
                    .to_owned(),
            }),
            false,
        );
        assert_eq!(failure.category, "unsupported_encryption");
        assert!(failure.users.is_empty());
    }

    #[test]
    fn send_refusal_timeline_falls_back_without_quoting_the_sdk_error() {
        let sentinel = "SECRET-SENTINEL-https://matrix.example/token=abc";
        let error = matrix_sdk::Error::UnknownError(Box::new(std::io::Error::other(
            sentinel.to_owned(),
        )));
        let failure = send_failure(&error, false);
        assert_eq!(failure.category, "unknown");
        assert!(failure.users.is_empty());
        assert!(!failure.category.contains("SECRET"));

        let failure = send_failure(&matrix_sdk::Error::Timeout, true);
        assert_eq!(failure.category, "network");
    }

    #[test]
    fn send_refusal_server_refusal_fixture_survives_reconstruction() {
        let wedge = |msg: &str| {
            queue_failure(matrix_sdk::QueueWedgeError::GenericApiError {
                msg: msg.to_owned(),
            })
        };
        let before = wedge(
            "the server returned an error: [404 / M_NOT_FOUND] that room is gone",
        );
        assert_eq!(send_failure(&before, false).category, "rejected");
        let after = wedge(&before.to_string());
        assert_eq!(send_failure(&after, false).category, "rejected");

        let forbidden = wedge(
            "the server returned an error: [403 / M_FORBIDDEN] not allowed",
        );
        assert_eq!(send_failure(&forbidden, false).category, "rejected");
        assert!(super::send_refused_with_403(&forbidden));
        let forbidden_after = wedge(&forbidden.to_string());
        assert!(super::send_refused_with_403(&forbidden_after));

        let local = wedge("SECRET-SENTINEL local failure");
        assert_eq!(send_failure(&local, false).category, "unknown");
        assert!(!super::send_refused_with_403(&local));

        let ambiguous = queue_failure(matrix_sdk::QueueWedgeError::CrossVerificationRequired);
        assert_eq!(
            send_failure(&ambiguous, false).category,
            "cross_verification_required"
        );
    }

    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn send_refusal_persisted_ambiguous_wedge_keeps_its_recorded_cause() {
        use matrix_sdk::ruma::room_id;
        use matrix_sdk::test_utils::mocks::MatrixMockServer;
        use serde_json::json;

        let server = MatrixMockServer::new().await;
        let client = server.client_builder().build().await;
        let room = server
            .sync_joined_room(&client, room_id!("!refusal:localhost"))
            .await;
        let mut value = json!({
            "op": "set",
            "item": { "send_error": "cross_verification_required" },
        });
        // Recorded when the queue flattened the cause. A later trust-state
        // change must not relabel the persisted row.
        crate::timeline::annotate_room_gone(&room, &mut value).await;
        assert_eq!(value["item"]["send_error"], "cross_verification_required");
        assert!(value["item"].get("send_error_users").is_none());
    }

    #[test]
    fn a_failed_redaction_is_reported_as_a_category_never_as_text() {
        use matrix_sdk::ruma::api::error::{ErrorKind, LimitExceededErrorData};
        let limited = ErrorKind::LimitExceeded(LimitExceededErrorData::new());
        assert_eq!(redaction_error_category(Some(&limited), "anything"), "rate_limited");
        assert_eq!(redaction_error_category(Some(&ErrorKind::Forbidden), "x"), "forbidden");
        assert_eq!(redaction_error_category(Some(&ErrorKind::NotFound), "x"), "not_found");
        assert_eq!(
            redaction_error_category(None, "the server returned an error: [429 / ] Too Many Requests"),
            "rate_limited");
        assert_eq!(redaction_error_category(None, "connection reset by peer"), "network");

        let secret = "https://matrix.example.org/_matrix/client/v3/rooms/!r/redact/$e?token=abc";
        let failed = redaction_finished_payload(
            "!r:example.org",
            "$e:example.org",
            7,
            3,
            Some(redaction_error_category(None, secret)),
        );
        assert_eq!(failed["type"], "timeline_redaction_finished");
        assert_eq!(failed["ok"], false);
        assert_eq!(failed["category"], "network");
        assert!(failed.get("error").is_none());
        assert!(!failed.to_string().contains("token=abc"));
        assert!(!failed.to_string().contains("matrix.example.org"));

        let ok = redaction_finished_payload("!r:example.org", "$e:example.org", 7, 3, None);
        assert_eq!(ok["ok"], true);
        assert_eq!(ok["category"], "");
        assert_eq!(ok["lifecycle"], 3);
    }

    #[test]
    fn an_attachment_config_carries_the_reply_target() {
        let target = parse_reply_target("$target:example.org").unwrap();
        assert!(target.is_some());
        let config = attachment_config(
            None,
            None,
            Some("look".to_owned()),
            target.clone(),
            matrix_sdk::ruma::events::Mentions::new(),
        );
        assert_eq!(config.in_reply_to, target);
        assert_eq!(
            config.caption.as_ref().map(|c| c.body.as_str()),
            Some("look"),
            "a caption must survive alongside the reply target"
        );
        let plain = attachment_config(
            None,
            None,
            Some(String::new()),
            None,
            matrix_sdk::ruma::events::Mentions::new(),
        );
        assert!(plain.in_reply_to.is_none());
        assert!(plain.caption.is_none());
    }

    #[test]
    fn a_caption_is_trimmed_plain_text_or_nothing() {
        let c = super::caption_content(" hi ").unwrap();
        assert_eq!((c.body.as_str(), c.formatted.is_none()), ("hi", true));
        assert!(super::caption_content("  ").is_none());
    }

    #[test]
    fn typed_room_caption_needs_permission_and_boundaries() {
        for (caption, allowed, expected) in [
            ("@room bring coffee", true, true),
            ("@room bring coffee", false, false),
            ("x@room", true, false),
            ("say `@room`", true, false),
            ("[@room](https://example.org/x)", true, false),
            ("https://example.org/@room", true, false),
            ("@roomba", true, false),
            ("@room.example", true, false),
            ("@room:example.org", true, false),
            ("```\n@room\n```", true, false),
            ("@room.", true, true),
            ("@room: hi", true, true),
        ] {
            assert_eq!(
                super::caption_mentions(caption, allowed).room,
                expected,
                "{caption} allowed={allowed}"
            );
        }
        let config = super::attachment_config(
            None,
            None,
            Some("@room bring coffee".to_owned()),
            None,
            super::caption_mentions("@room bring coffee", true),
        );
        let mentions = config
            .mentions
            .expect("an attachment always carries m.mentions");
        assert!(mentions.room, "the caption must notify the room");
        assert!(mentions.user_ids.is_empty());
    }

    #[test]
    fn the_reply_target_is_empty_valid_or_an_error_never_silently_dropped() {
        assert_eq!(parse_reply_target("").unwrap(), None);
        assert_eq!(parse_reply_target("   ").unwrap(), None);
        assert_eq!(
            parse_reply_target(" $abc:example.org ").unwrap().unwrap().as_str(),
            "$abc:example.org"
        );
        assert!(parse_reply_target("not an event id").is_err());
        assert!(parse_reply_target("!room:example.org").is_err());
    }

    #[test]
    fn an_edited_message_renders_the_edits_html_not_the_originals() {
        let original = serde_json::json!({
            "type": "m.room.message",
            "content": {
                "msgtype": "m.text",
                "body": "**old**",
                "format": "org.matrix.custom.html",
                "formatted_body": "<strong>old</strong>",
            },
        });
        let edit = serde_json::json!({
            "type": "m.room.message",
            "content": {
                "msgtype": "m.text",
                "body": "* **new**",
                "format": "org.matrix.custom.html",
                "formatted_body": "* <strong>new</strong>",
                "m.new_content": {
                    "msgtype": "m.text",
                    "body": "**new**",
                    "format": "org.matrix.custom.html",
                    "formatted_body": "<strong>new</strong>",
                },
                "m.relates_to": { "rel_type": "m.replace", "event_id": "$orig" },
            },
        });

        assert_eq!(
            raw_displayed_formatted_body(false, Some(&original), None).as_deref(),
            Some("<strong>old</strong>"),
        );
        assert_eq!(
            raw_displayed_formatted_body(true, Some(&original), Some(&edit)).as_deref(),
            Some("<strong>new</strong>"),
            "an edited message rendered pre-edit HTML",
        );
        assert_eq!(
            raw_displayed_formatted_body(true, Some(&original), None),
            None,
            "a local-echo edit fell back to the original's HTML",
        );
        let plain_edit = serde_json::json!({
            "content": {
                "msgtype": "m.text",
                "body": "* plain",
                "m.new_content": { "msgtype": "m.text", "body": "plain" },
                "m.relates_to": { "rel_type": "m.replace", "event_id": "$orig" },
            },
        });
        assert_eq!(
            raw_displayed_formatted_body(true, Some(&original), Some(&plain_edit)),
            None,
        );
        let opaque = serde_json::json!({ "content": { "algorithm": "m.megolm.v1.aes-sha2" } });
        assert_eq!(
            raw_displayed_formatted_body(true, Some(&original), Some(&opaque)),
            None
        );
        let emoji_edit = serde_json::json!({
            "content": {
                "m.new_content": {
                    "msgtype": "m.text",
                    "body": ":blob:",
                    "format": "org.matrix.custom.html",
                    "formatted_body": "<img data-mx-emoticon src=\"mxc://e.org/blob\" alt=\":blob:\">",
                },
            },
        });
        assert!(
            raw_displayed_formatted_body(true, Some(&original), Some(&emoji_edit))
                .is_some_and(|html| html.contains("data-mx-emoticon"))
        );
    }

    #[test]
    fn key_arrival_routes_its_sessions_to_the_context_views_room() {
        use super::sessions_for_room;
        let by_room = vec![
            ("!a:x".to_owned(), vec!["s1".to_owned(), "s2".to_owned()]),
            ("!b:x".to_owned(), vec!["s3".to_owned()]),
        ];
        assert_eq!(sessions_for_room(&by_room, "!a:x"), ["s1", "s2"]);
        assert_eq!(sessions_for_room(&by_room, "!b:x"), ["s3"]);
        assert!(sessions_for_room(&by_room, "!c:x").is_empty());
        assert!(sessions_for_room(&[], "!a:x").is_empty());
    }

    #[test]
    fn both_decryption_retry_paths_reach_the_context_timeline() {
        let src = include_str!("timeline.rs");
        let body = |def: &str, end: &str| -> String {
            let after = src
                .split(def)
                .nth(1)
                .unwrap_or_else(|| panic!("{def} not found"));
            let cut = after.find(end).unwrap_or(after.len());
            after[..cut].to_owned()
        };
        let import_def = concat!("pub async fn ", "retry_decryption_after_import(");
        let manual_def = concat!("pub fn ", "retry_visible_decryption(");
        let after_import = body(import_def, "\n}\n");
        let manual = body(manual_def, import_def);

        assert!(
            after_import.contains("active_context")
                && after_import.contains("sessions_for_room(")
                && after_import.contains(".retry_decryption("),
            "retry_decryption_after_import no longer retries the context view",
        );
        assert!(
            manual.contains("context_timeline_for(")
                && manual.contains("utd_session_ids(context)")
                && manual.contains("context.retry_decryption("),
            "retry_visible_decryption no longer retries the context view",
        );
    }

    #[test]
    fn retry_decryption_after_import_reaches_the_open_thread() {
        let src = include_str!("timeline.rs");
        let import_def = concat!("pub async fn ", "retry_decryption_after_import(");
        let after = src
            .split(import_def)
            .nth(1)
            .unwrap_or_else(|| panic!("{import_def} not found"));
        let cut = after
            .find("\n    }\n")
            .unwrap_or_else(|| panic!("{import_def} has no end"));
        let after_import = &after[..cut];
        let threads = after_import
            .split("for (room_id, timeline) in threads {")
            .nth(1)
            .expect("retry_decryption_after_import has no thread retry loop");
        assert!(
            after_import.contains("thread_views")
                && threads.contains("timeline.retry_decryption("),
            "retry_decryption_after_import no longer retries the open thread",
        );
    }

    #[test]
    fn the_fallback_pass_skips_sessions_the_sdk_already_recovered() {
        let wanted = vec!["a".to_owned(), "b".to_owned(), "c".to_owned()];
        let now = vec!["c".to_owned(), "x".to_owned(), "a".to_owned()];
        assert_eq!(still_undecryptable(wanted.clone(), &now), vec!["a", "c"]);
        assert!(still_undecryptable(wanted, &[]).is_empty());
        assert!(SDK_KEY_RECOVERY_GRACE > std::time::Duration::from_millis(100));
    }

    #[test]
    fn the_backup_retry_schedule_is_the_one_documented() {
        let secs = |n: u32| backup_attempt_backoff(n).as_secs();
        assert_eq!(secs(0), 30);
        assert_eq!(secs(1), 60);
        assert_eq!(secs(2), 120);
        assert_eq!(secs(3), 240);
        assert_eq!(secs(4), 480);
        assert_eq!(secs(5), 960);
        assert_eq!(secs(6), 1920);
        assert_eq!(secs(7), 1920);
        assert_eq!(secs(50), 1920);
        assert!(MAX_BACKUP_ATTEMPTS > 6,
                "the 32-minute ceiling must be reachable before the budget \
                 runs out, or it is decoration");

        let mut previous = 0;
        for n in 0..10 {
            let current = secs(n);
            assert!(current > 0);
            assert!(current >= previous);
            previous = current;
        }
    }

    /// Every queue-backed send unwedges the room first (source scan).
    ///
    /// Splits on braces as well as semicolons (a block's tail expression has no
    /// `;`) and requires the unwedge in the immediately preceding statement,
    /// so builder chains split by rustfmt still match and a neighbour's unwedge
    /// cannot satisfy another send. Mutation-checked per site: this catches 11
    /// of the 12 `unwedge_send_queue` calls; `retry_send`'s is covered by
    /// `retry_send_re_enables_before_unwedging` (its "send" is
    /// `handle.unwedge()`). `Timeline::redact` is absent because Lightning uses
    /// `Room::redact`, which bypasses the queue. The room and thread
    /// attachment sends share one site inside `OutgoingSource::send_on`.
    #[test]
    fn every_queue_backed_send_unwedges_the_room_first() {
        let source = include_str!("timeline.rs");
        assert!(
            source.contains("fn unwedge_send_queue"),
            "the scan is not reading the file it thinks it is"
        );
        // Collapse statements onto one line so rustfmt-split chains match. Comment
        // lines are dropped first, since this file mentions these names in prose.
        let code: String = source
            .lines()
            .map(|l| {
                let trimmed = l.trim();
                if trimmed.starts_with("//") { "" } else { l }
            })
            .collect::<Vec<_>>()
            .join("\n");
        let statements: Vec<String> = code
            .split(|c| c == ';' || c == '{' || c == '}')
            .map(|s| s.split_whitespace().collect::<Vec<_>>().join(" "))
            .filter(|s| !s.is_empty())
            .collect();

        const SENDS: [&str; 5] = [
            ".send(",
            ".send_reply(",
            ".send_attachment(",
            ".edit(",
            ".toggle_reaction(",
        ];
        let mut sends = 0usize;
        for (i, stmt) in statements.iter().enumerate() {
            let is_send = SENDS.iter().any(|n| stmt.contains(n))
                && stmt.contains("timeline")
                && !stmt.contains("fn ")
                && !stmt.contains("count(\"")
                && !stmt.contains("const SENDS");
            if !is_send {
                continue;
            }
            sends += 1;
            let guarded = statements[i.saturating_sub(1)..=i]
                .iter()
                .any(|s| s.contains("unwedge_send_queue("));
            assert!(
                guarded,
                "queue-backed send #{sends} is not preceded by \
                 unwedge_send_queue — a send-only failure would leave that \
                 room unable to send for the life of the process:\n  {}",
                stmt.chars().take(140).collect::<String>()
            );
        }
        assert_eq!(
            sends, 11,
            "expected 11 queue-backed sends in timeline.rs; found {sends}. \
             If a send was added or removed, update this number AND confirm \
             every site is still guarded."
        );
    }

    /// Reply sends must go through the SDK calls that infer the reply
    /// mention (`AddMentions::Yes`, skipped when the target is our own
    /// message) instead of building the relation by hand (source scan).
    #[test]
    fn reply_sends_go_through_the_sdk_mention_inference() {
        let source = include_str!("timeline.rs");
        let code: String = source
            .lines()
            .map(|l| {
                let trimmed = l.trim();
                if trimmed.starts_with("//") { "" } else { l }
            })
            .collect::<Vec<_>>()
            .join("\n");
        let statements: Vec<String> = code
            .split(|c| c == ';' || c == '{' || c == '}')
            .map(|s| s.split_whitespace().collect::<Vec<_>>().join(" "))
            .filter(|s| !s.is_empty())
            .collect();
        let count = |needle: &str| {
            statements
                .iter()
                .filter(|s| s.contains(needle) && !s.contains("count(\""))
                .count()
        };

        assert_eq!(
            count("timeline.send_reply(content, reply_to)"),
            2,
            "room and thread text replies must both use timeline.send_reply \
             so the SDK adds the replied-to sender to m.mentions"
        );
        assert_eq!(
            count("attachment_config(info, thumbnail, caption, in_reply_to, mentions)"),
            2,
            "room and thread attachment sends must both preserve in_reply_to \
             in the AttachmentConfig"
        );
        assert_eq!(
            count(".send_attachment(source, mime, config)"),
            1,
            "the shared attachment send must pass the config through to \
             Timeline::send_attachment unchanged"
        );
    }

    #[test]
    fn a_thread_edit_checks_the_thread_generation() {
        let source = include_str!("timeline.rs");
        let after = source
            .split("pub fn edit(")
            .nth(1)
            .expect("edit() not found — the scan is reading the wrong file");
        let bound = "\n    pub fn toggle_reaction(";
        assert!(
            after.contains(bound),
            "edit() is no longer followed by toggle_reaction — re-bound this \
             scan before trusting it"
        );
        let body = after.split(bound).next().unwrap();

        let (then_arm, else_arm) = {
            let head = "let current = if in_thread {";
            let split = "} else {";
            let rest = body
                .split(head)
                .nth(1)
                .expect("edit() no longer branches its staleness test by lane");
            let mut halves = rest.split(split);
            let then_arm = halves
                .next()
                .expect("the in_thread arm is empty");
            let else_arm = halves
                .next()
                .expect("edit()'s staleness test has no else arm")
                .split("};")
                .next()
                .expect("the else arm is unterminated");
            (then_arm, else_arm)
        };
        assert!(
            then_arm.contains("registry.thread_view_current(")
                && then_arm.contains("timeline_gen, lifecycle"),
            "the THREAD arm does not check the thread view generation, so a \
             rejected thread edit reports nothing: {then_arm:?}"
        );
        assert!(
            !then_arm.contains("registry.view_current("),
            "the THREAD arm checks the ROOM view — this IS the original \
             defect: {then_arm:?}"
        );
        assert!(
            else_arm.contains("registry.view_current(")
                && else_arm.contains("timeline_gen, lifecycle"),
            "the ROOM arm does not check the room view generation: {else_arm:?}"
        );
        assert!(
            !else_arm.contains("registry.thread_view_current("),
            "the ROOM arm checks the thread view: {else_arm:?}"
        );
        assert!(
            !body.contains("let Some((timeline, room_gen, lifecycle))"),
            "edit() binds the resolved generation as `room_gen`, which is a \
             thread generation in the thread branch"
        );
    }

    #[test]
    fn a_thread_attachment_result_is_gated_on_the_lifecycle_not_the_thread() {
        let source = include_str!("timeline.rs");
        let start = source
            .find(concat!("pub fn send_thread", "_attachment("))
            .expect("send_thread_attachment is gone");
        let end = start
            + source[start..]
                .find("\"type\": \"attachment_send_result\"")
                .expect("the thread attachment result is gone");
        let body = &source[start..end];
        assert!(
            body.contains("registry.lifecycle_current(lifecycle)"),
            "the thread attachment result is not gated on the lifecycle"
        );
        assert!(
            !body.contains("thread_current("),
            "the thread attachment result is gated on the THREAD generation: \
             a re-subscribed thread orphans its chip, image prep and voice file"
        );
    }

    #[test]
    fn retry_send_re_enables_before_unwedging() {
        let source = include_str!("timeline.rs");
        let body = source
            .split("pub fn retry_send(")
            .nth(1)
            .expect("retry_send not found — the scan is reading the wrong file")
            .split("\n    pub fn ")
            .next()
            .expect("retry_send has no following item to bound it");
        let unwedge = body
            .find("unwedge_send_queue(")
            .expect("retry_send no longer re-enables the queue; handle.unwedge() alone parks");
        let call = body
            .find("handle.unwedge()")
            .expect("retry_send no longer calls unwedge()");
        assert!(
            unwedge < call,
            "retry_send re-enables the queue AFTER unwedge(), so the wake is lost"
        );
    }

    use std::sync::{Arc, Mutex};

    #[test]
    fn an_img_scan_does_not_panic_across_a_code_point() {
        assert_eq!(find_img_tag("<a\u{65e5}b"), None);
        assert_eq!(find_img_tag("x<img src=y>"), Some(1));
        assert_eq!(find_img_tag("<image>"), None);
        assert_eq!(find_img_tag("<IMG/>"), Some(0));
        assert_eq!(find_img_tag("<im"), None);
    }

    #[test]
    fn an_emoticon_scan_does_not_panic_on_a_long_multibyte_body() {
        let body = "\u{65e5}".repeat(54);
        let emoticons = vec![super::OutgoingEmoticon {
            code: ":tada:".to_owned(), mxc: "mxc://x/y".to_owned(), alt: "tada".to_owned() }];
        let out = substitute_emoticons(&format!("{body}:tada:"), &emoticons);
        assert!(out.contains("mxc://x/y"), "the emoticon was not substituted");
    }

    #[test]
    fn what_an_attempt_established_decides_whether_it_cost_anything() {
        let registry = TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new())));
        let later = |h: u64| {
            std::time::Instant::now()
                .checked_add(std::time::Duration::from_secs(h * 3600))
                .expect("a few hours must be representable")
        };

        let transient = "!room:example.org\u{1f}TRANSIENT";
        assert!(registry.mark_backup_attempt(transient));
        for hour in 1..=12 {
            registry.record_backup_outcome(transient, super::BackupOutcome::Inconclusive);
            assert!(
                registry.mark_backup_attempt_at(transient, later(hour)),
                "hour {hour}: an inconclusive failure must never exhaust the budget"
            );
        }

        let undecryptable = "!room:example.org\u{1f}NODECRYPTKEY";
        assert!(registry.mark_backup_attempt(undecryptable));
        for hour in 1..=12 {
            registry
                .record_backup_outcome(undecryptable, super::BackupOutcome::NoDecryptionKey);
            assert!(
                registry.mark_backup_attempt_at(undecryptable, later(hour)),
                "hour {hour}: a missing decryption key must not spend the budget"
            );
        }

        let definitive = "!room:example.org\u{1f}DEFINITIVE";
        assert!(registry.mark_backup_attempt(definitive));
        let mut allowed = 1;
        for hour in 1..=20 {
            registry.record_backup_outcome(definitive, super::BackupOutcome::Definitive);
            if registry.mark_backup_attempt_at(definitive, later(hour)) {
                allowed += 1;
            }
        }
        assert_eq!(
            allowed, MAX_BACKUP_ATTEMPTS,
            "a definitive answer must spend exactly one unit of budget"
        );

        let refused = "!room:example.org\u{1f}REFUSED";
        assert!(registry.mark_backup_attempt(refused));
        registry.record_backup_outcome(refused, super::BackupOutcome::PermanentRefusal);
        assert!(
            !registry.mark_backup_attempt_at(refused, later(99)),
            "a permanent refusal must not be retried, however much time passes"
        );
        registry.clear_backup_attempt("!room:example.org");
        assert!(registry.mark_backup_attempt(refused));
    }

    #[test]
    fn a_failing_server_is_asked_less_often_and_never_for_ever() {
        let huge = std::time::Duration::from_secs(u32::MAX as u64);
        let secs = std::time::Duration::from_secs;

        assert!(
            backup_attempt_allowed(1, 0, secs(45)),
            "45s must satisfy the 30s wait that follows the first try"
        );
        assert!(
            !backup_attempt_allowed(2, 0, secs(45)),
            "45s must NOT satisfy the wait after two tries -- if it does, the \
             backoff is pinned at its floor and a failing server is hammered"
        );
        assert!(!backup_attempt_allowed(3, 0, secs(45)));
        assert!(!backup_attempt_allowed(4, 0, secs(200)));
        assert!(backup_attempt_allowed(4, 0, secs(300)));

        let mut last_needed = 0u64;
        for tries in 1..=7u32 {
            let needed = (0..=4000u64)
                .find(|&t| backup_attempt_allowed(tries, 0, secs(t)))
                .expect("some wait must eventually be enough");
            assert!(
                needed > last_needed || tries > 6,
                "try {tries}: required wait {needed}s did not grow past \
                 {last_needed}s"
            );
            last_needed = needed;
        }
        assert!(
            last_needed >= 1920,
            "the ceiling must actually be reached within the budget"
        );

        assert!(backup_attempt_allowed(8, 0, huge));
        assert!(backup_attempt_allowed(99, 0, huge));

        for attempts in 0..MAX_BACKUP_ATTEMPTS {
            assert!(
                backup_attempt_allowed(1, attempts, huge),
                "budget {attempts} of {MAX_BACKUP_ATTEMPTS} must still allow a try"
            );
        }
        assert!(
            !backup_attempt_allowed(1, MAX_BACKUP_ATTEMPTS, huge),
            "a spent budget must stop the key, however long we wait"
        );
        assert!(!backup_attempt_allowed(99, MAX_BACKUP_ATTEMPTS, huge));
    }

    #[test]
    fn clearing_a_room_forgets_its_per_session_attempts_too() {
        let registry = TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new())));
        let room = "!room:example.org";
        let session = format!("{room}\u{1f}SESSIONID");
        let other_room_session = "!other:example.org\u{1f}SESSIONID";

        assert!(registry.mark_backup_attempt(room));
        assert!(registry.mark_backup_attempt(&session));
        assert!(registry.mark_backup_attempt(other_room_session));
        assert!(
            !registry.mark_backup_attempt(&session),
            "a second attempt inside the backoff must be refused"
        );

        registry.clear_backup_attempt(room);

        assert!(registry.mark_backup_attempt(room), "the room pass is freed");
        assert!(
            registry.mark_backup_attempt(&session),
            "and so is every session recorded under that room"
        );
        assert!(
            !registry.mark_backup_attempt(other_room_session),
            "but another room's sessions are left alone"
        );
    }

    #[test]
    fn only_one_reaction_toggle_per_target_is_in_flight() {
        let registry = TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new())));
        let target = "!room\u{1f}$event\u{1f}\u{1f44d}";
        assert!(registry.begin_reaction(target), "the first click must run");
        assert!(
            !registry.begin_reaction(target),
            "a second click while the first is in flight must be dropped"
        );
        let other = "!room\u{1f}$event\u{1f}\u{2764}";
        assert!(registry.begin_reaction(other));

        registry.end_reaction(target);
        assert!(
            registry.begin_reaction(target),
            "the slot must be reusable once the toggle has completed"
        );
    }

    #[test]
    fn no_timeout_wraps_a_call_that_queues_a_message() {
        let source = include_str!("timeline.rs");
        let wrapped = ["bounded(timeline.send", "bounded(room.send", "bounded(queue.send"];
        let guard = format!("{}{}", "fn no_timeout_wraps", "_a_call");
        let production = source.split(&guard).next().unwrap();
        for needle in wrapped {
            assert!(!production.contains(needle), "{needle} can fail a sent message");
        }
    }

    #[test]
    fn every_send_path_goes_through_the_ordered_lane() {
        let source = include_str!("timeline.rs");
        for name in [
            "pub fn send_text(",
            "pub fn send_reply(",
            "pub fn send_attachment(",
            "pub fn send_room_attachment_bytes(",
            "pub fn send_thread_text(",
            "pub fn send_thread_attachment(",
            "fn send_content_to_timeline(",
        ] {
            let body = source
                .split(name)
                .nth(1)
                .unwrap_or_else(|| panic!("{name} is gone"))
                .split("\n    pub fn ")
                .next()
                .unwrap();
            let body = body.split("\n    fn ").next().unwrap();
            assert!(
                !body.contains("runtime.spawn("),
                "{name} spawns its send directly; tasks then race to the send queue"
            );
            assert!(body.contains("self.spawn_ordered("), "{name} bypasses the lane");
        }
        let body = source
            .split("pub fn end_poll_in_background(")
            .nth(1)
            .expect("end_poll_in_background is gone")
            .split("\n    pub fn ")
            .next()
            .unwrap();
        assert!(
            body.contains("runtime.spawn("),
            "the close lookup still blocks the send lane"
        );
        assert!(
            body.contains("spawn_ordered_on(&handle, lane"),
            "the close send bypasses the ordered lane"
        );
    }

    #[test]
    fn a_room_attachment_waiting_on_its_lane_is_not_enqueued_after_lifecycle_change() {
        use matrix_sdk::ruma::room_id;
        use matrix_sdk::test_utils::mocks::MatrixMockServer;

        let runtime = tokio::runtime::Builder::new_current_thread()
            .enable_all()
            .build()
            .expect("runtime");
        let rid = room_id!("!stale-attachment:example.org");
        let (server, _client, room, queue, mut updates) = runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = server.client_builder().build().await;
            server.mock_room_state_encryption().plain().mount().await;
            server.mock_authenticated_media_config().ok_default().mount().await;
            let room = server.sync_joined_room(&client, rid).await;
            room.latest_encryption_state()
                .await
                .expect("room encryption state");
            let queue = room.send_queue();
            queue.set_enabled(false);
            let (echoes, updates) = queue.subscribe().await.expect("queue snapshot");
            assert!(echoes.is_empty());
            (server, client, room, queue, updates)
        });
        let events = Arc::new(Mutex::new(VecDeque::new()));
        let registry = Arc::new(TimelineRegistry::new(Arc::clone(&events)));
        let lane = super::send_lane_key(rid.as_str(), "");
        let (release, blocked) = tokio::sync::oneshot::channel::<()>();
        let (started, running) = tokio::sync::oneshot::channel::<()>();
        registry.spawn_ordered(&runtime, lane.clone(), async move {
            let _ = started.send(());
            let _ = blocked.await;
        });
        runtime.block_on(async {
            tokio::time::timeout(std::time::Duration::from_secs(5), running)
                .await
                .expect("the preceding send starts")
                .expect("the preceding send signals readiness");
        });
        registry
            .send_room_attachment_bytes(
                &runtime,
                room,
                rid.to_string(),
                b"stale bytes".to_vec(),
                "note.txt".to_owned(),
                mime::TEXT_PLAIN,
                None,
                None,
                741,
            )
            .expect("the current session accepts dispatch");
        assert_eq!(registry.send_lanes.lock().unwrap()[&lane].jobs.len(), 1);
        registry.advance_lifecycle();
        release.send(()).expect("release the preceding send");
        runtime.block_on(async {
            tokio::time::timeout(std::time::Duration::from_secs(5), async {
                while !registry.send_lanes.lock().unwrap().is_empty() {
                    tokio::task::yield_now().await;
                }
            })
            .await
            .expect("the old lane finishes");
            assert!(!queue.is_enabled(), "the ended session re-enabled the queue");
            let (echoes, _) = queue.subscribe().await.expect("queue snapshot");
            assert!(echoes.is_empty(), "the ended session enqueued an attachment");
            assert!(
                matches!(
                    updates.try_recv(),
                    Err(tokio::sync::broadcast::error::TryRecvError::Empty)
                ),
                "the ended session emitted a queue update"
            );
            let requests = server.server().received_requests().await.expect("requests");
            let attachment_requests: Vec<_> = requests
                .iter()
                .map(|request| request.url.path())
                .filter(|path| {
                    (path.contains("/rooms/") && path.contains("/send/"))
                        || (path.contains("/media/") && path.contains("/upload"))
                })
                .collect();
            assert!(
                attachment_requests.is_empty(),
                "the ended session sent attachment data: {attachment_requests:?}"
            );
        });
        assert!(events.lock().unwrap().is_empty(), "a stale result escaped");
    }

    #[test]
    fn ordered_jobs_run_in_call_order_per_key_and_do_not_block_other_keys() {
        let registry = Arc::new(TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new()))));
        let runtime = tokio::runtime::Builder::new_multi_thread()
            .worker_threads(4)
            .enable_all()
            .build()
            .expect("runtime");
        let seen = Arc::new(Mutex::new(Vec::new()));
        let (gate_tx, gate_rx) = tokio::sync::oneshot::channel::<()>();
        let (first_tx, first_rx) = tokio::sync::oneshot::channel::<()>();
        {
            let seen = Arc::clone(&seen);
            registry.spawn_ordered(&runtime, "room".to_owned(), async move {
                let _ = first_rx.await;
                seen.lock().unwrap().push(0u64);
            });
        }
        registry.spawn_ordered(&runtime, "stalled".to_owned(), async move {
            let _ = gate_rx.await;
        });
        for n in 1..50u64 {
            let seen = Arc::clone(&seen);
            registry.spawn_ordered(&runtime, "room".to_owned(), async move {
                seen.lock().unwrap().push(n);
            });
        }
        let reached = Arc::new(Mutex::new(false));
        let flag = Arc::clone(&reached);
        registry.spawn_ordered(&runtime, "other".to_owned(), async move {
            *flag.lock().unwrap() = true;
        });
        runtime.block_on(async {
            for _ in 0..200 {
                if *reached.lock().unwrap() {
                    break;
                }
                tokio::time::sleep(std::time::Duration::from_millis(10)).await;
            }
            tokio::time::sleep(std::time::Duration::from_millis(50)).await;
        });
        assert!(seen.lock().unwrap().is_empty(), "a later job overtook the first");
        assert!(*reached.lock().unwrap(), "a stalled lane blocked another key");
        first_tx.send(()).unwrap();
        runtime.block_on(async {
            for _ in 0..200 {
                if seen.lock().unwrap().len() == 50 {
                    break;
                }
                tokio::time::sleep(std::time::Duration::from_millis(10)).await;
            }
        });
        assert_eq!(*seen.lock().unwrap(), (0..50).collect::<Vec<_>>());
        registry.shutdown(&runtime);
        assert!(registry.send_lanes.lock().unwrap().is_empty());
        drop(gate_tx);
    }

    #[test]
    fn a_panicking_job_does_not_wedge_its_lane() {
        let registry = Arc::new(TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new()))));
        let runtime = tokio::runtime::Builder::new_multi_thread()
            .worker_threads(2)
            .enable_all()
            .build()
            .expect("runtime");
        registry.spawn_ordered(&runtime, "room".to_owned(), async {
            panic!("send job panic");
        });
        let ran = Arc::new(Mutex::new(0u32));
        for _ in 0..2 {
            let ran = Arc::clone(&ran);
            registry.spawn_ordered(&runtime, "room".to_owned(), async move {
                *ran.lock().unwrap() += 1;
            });
        }
        runtime.block_on(async {
            for _ in 0..200 {
                if *ran.lock().unwrap() == 2 {
                    break;
                }
                tokio::time::sleep(std::time::Duration::from_millis(10)).await;
            }
        });
        assert_eq!(*ran.lock().unwrap(), 2, "jobs after a panic were dropped");
        let later = Arc::clone(&ran);
        registry.spawn_ordered(&runtime, "room".to_owned(), async move {
            *later.lock().unwrap() += 1;
        });
        runtime.block_on(async {
            for _ in 0..200 {
                if *ran.lock().unwrap() == 3 {
                    break;
                }
                tokio::time::sleep(std::time::Duration::from_millis(10)).await;
            }
        });
        assert_eq!(*ran.lock().unwrap(), 3, "the lane stayed wedged after a panic");
    }

    #[test]
    fn shutdown_releases_in_flight_reaction_slots() {
        let registry = TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new())));
        let target = "!room\u{1f}$event\u{1f}\u{1f44d}";
        assert!(registry.begin_reaction(target));
        let runtime = tokio::runtime::Builder::new_current_thread()
            .enable_all()
            .build()
            .expect("runtime");
        registry.shutdown(&runtime);
        assert!(
            registry.begin_reaction(target),
            "shutdown must clear the in-flight set"
        );
    }

    #[test]
    fn every_state_kind_crosses_as_a_closed_sentence() {
        for (kind, sentence) in [
            ("m.room.create", "room_created"),
            ("m.room.name", "room_name_changed"),
            ("m.room.topic", "room_topic_changed"),
            ("m.room.avatar", "room_avatar_changed"),
            ("m.room.encryption", "encryption_enabled"),
            ("m.room.tombstone", "room_upgraded"),
            ("m.call", "call_started"),
            ("m.call.video", "video_call_started"),
            ("m.policy.rule.user", "policy_rule_updated"),
            ("org.matrix.mjolnir.rule.server", "policy_rule_updated"),
            ("org.example.custom", "settings_updated"),
            ("m.policy.rule.userx", "settings_updated"),
            ("m.room.name.extra", "settings_updated"),
            ("org.lightning_matrix.room.background", "room_background_changed"),
            ("im.ponies.room_emotes", "sticker_pack_updated"),
            ("m.room.image_pack", "sticker_pack_updated"),
        ] {
            assert_eq!(state_sentence(kind), sentence, "{kind}");
        }
        assert_eq!(
            failed_state_sentence("m.space.parent", "missing field `via` at line 1 column 2"),
            Some("space_parent_removed")
        );
        assert_eq!(
            failed_state_sentence("m.policy.rule.room", "missing field `entity`"),
            Some("policy_rule_removed")
        );
        assert_eq!(failed_state_sentence("m.space.parent", "invalid type"), None);
    }

    #[test]
    fn lightning_custom_state_has_its_own_words() {
        assert_eq!(
            room_background_sentence(&serde_json::json!({"url": "mxc://example.org/a"})),
            "room_background_changed"
        );
        assert_eq!(
            room_background_sentence(&serde_json::json!({})),
            "room_background_removed"
        );
        assert_eq!(
            state_sentence_english("room_background_changed", "@a:b.c", ""),
            "@a:b.c changed the room background."
        );
        assert_eq!(
            state_sentence_english("room_background_removed", "@a:b.c", ""),
            "@a:b.c removed the room background."
        );
        assert_eq!(
            state_sentence_english("sticker_pack_updated", "@a:b.c", "Cats"),
            "@a:b.c updated the sticker pack Cats."
        );
        assert_eq!(
            state_sentence_english("sticker_pack_removed", "@a:b.c", ""),
            "@a:b.c removed the sticker pack."
        );
        assert_eq!(
            state_sentence_english("sticker_pack_changed", "@a:b.c", ""),
            "@a:b.c updated the sticker pack."
        );
    }

    #[test]
    fn removing_a_room_name_or_topic_is_a_state_sentence_not_unsupported() {
        use matrix_sdk::ruma::events::AnySyncStateEvent;
        for (kind, _field, sentence, english) in [
            ("m.room.name", "name", "room_name_removed", "@a:b.c removed the room name."),
            ("m.room.topic", "topic", "room_topic_removed", "@a:b.c removed the room topic."),
        ] {
            let err = serde_json::from_value::<AnySyncStateEvent>(serde_json::json!({
                "type": kind, "state_key": "", "event_id": "$p",
                "sender": "@a:b.c", "origin_server_ts": 1, "content": {},
            }))
            .expect_err("empty content does not parse");
            assert_eq!(failed_state_sentence(kind, &err.to_string()), Some(sentence), "{err}");
            assert_eq!(state_sentence_english(sentence, "@a:b.c", ""), english);
            assert_eq!(failed_state_sentence(kind, "invalid type: integer `5`"), None);
        }
        assert_eq!(failed_state_sentence("m.room.avatar", "missing field `name`"), None);
    }

    #[test]
    fn every_membership_change_crosses_as_a_closed_sentence() {
        use matrix_sdk_ui::timeline::MembershipChange as M;
        for (change, sentence, english) in [
            (Some(M::Joined), "member_joined", "Bob joined the room."),
            (Some(M::Left), "member_left", "Bob left the room."),
            (Some(M::Invited), "member_invited", "@a:b.c invited Bob."),
            (Some(M::InvitationAccepted), "invitation_accepted", "Bob accepted the invitation."),
            (Some(M::Kicked), "member_kicked", "@a:b.c removed Bob from the room."),
            (Some(M::Banned), "member_banned", "@a:b.c banned Bob."),
            (Some(M::KickedAndBanned), "member_banned", "@a:b.c banned Bob."),
            (Some(M::Unbanned), "member_unbanned", "@a:b.c unbanned Bob."),
            (Some(M::InvitationRejected), "invitation_rejected", "Bob rejected the invitation."),
            (Some(M::InvitationRevoked), "invitation_revoked", "@a:b.c revoked Bob's invitation."),
            (None, "membership_changed", "Membership for Bob changed."),
        ] {
            assert_eq!(membership_sentence(change), sentence, "{change:?}");
            assert_eq!(state_sentence_english(sentence, "@a:b.c", "Bob"), english, "{sentence}");
        }
    }

    #[test]
    fn tombstone_state_row_names_the_upgrade() {
        assert_eq!(
            state_row_text("m.room.tombstone", "@alice:example.org"),
            "@alice:example.org upgraded this room."
        );
    }

    #[test]
    fn state_row_text_uses_only_kind_and_actor() {
        let row = state_row_text("m.room.tombstone", "@alice:example.org");
        assert!(!row.contains('!'), "a room id must never appear in the row: {row}");

        let unknown = state_row_text("org.example.custom", "@bob:example.org");
        assert_eq!(unknown, "@bob:example.org updated room settings.");
        assert!(!unknown.contains("org.example.custom"));
    }

    #[test]
    fn existing_state_rows_are_unchanged() {
        assert_eq!(state_row_text("m.room.create", "@a:b.c"), "@a:b.c created the room.");
        assert_eq!(state_row_text("m.room.name", "@a:b.c"), "@a:b.c changed the room name.");
        assert_eq!(state_row_text("m.room.topic", "@a:b.c"), "@a:b.c changed the room topic.");
        assert_eq!(state_row_text("m.room.avatar", "@a:b.c"), "@a:b.c changed the room avatar.");
        assert_eq!(state_row_text("m.room.encryption", "@a:b.c"), "Encryption was enabled.");
    }

    #[test]
    fn empty_space_parent_is_described_as_removed_not_unsupported() {
        let body = failed_state_parse_body(
            "m.space.parent",
            "missing field `via` at line 1 column 2",
            "@alice:example.org",
        );
        assert_eq!(
            body,
            Some("@alice:example.org removed this room from a space.".to_owned())
        );
    }

    #[test]
    fn a_differently_malformed_space_parent_stays_unsupported() {
        assert_eq!(
            failed_state_parse_body(
                "m.space.parent",
                "invalid type: string \"nope\", expected a sequence at line 1 column 20",
                "@alice:example.org",
            ),
            None
        );
    }

    #[test]
    fn the_via_message_alone_is_not_enough_without_the_right_event_type() {
        assert_eq!(
            failed_state_parse_body(
                "org.example.unrelated",
                "missing field `via`",
                "@alice:example.org",
            ),
            None
        );
    }

    #[test]
    fn policy_rule_rows_say_what_happened() {
        use matrix_sdk::ruma::events::AnySyncStateEvent;
        let removal = serde_json::from_value::<AnySyncStateEvent>(serde_json::json!({
            "type": "m.policy.rule.user", "state_key": "rule:*", "event_id": "$p",
            "sender": "@a:b.c", "origin_server_ts": 1, "content": {},
        }))
        .expect_err("an empty policy rule does not parse");
        assert!(removal.to_string().contains("missing field `entity`"), "{removal}");
        for kind in [
            "m.policy.rule.user",
            "m.policy.rule.server",
            "m.policy.rule.room",
            "m.room.rule.user",
            "org.matrix.mjolnir.rule.server",
        ] {
            assert_eq!(
                failed_state_parse_body(kind, "missing field `entity` at line 1 column 2", "@a:b.c"),
                Some("@a:b.c removed a moderation rule.".to_owned()),
                "{kind}"
            );
            assert_eq!(state_row_text(kind, "@a:b.c"), "@a:b.c updated a moderation rule.", "{kind}");
        }
        assert_eq!(
            failed_state_parse_body("m.policy.rule.user", "invalid type: integer `5`, expected a string", "@a:b.c"),
            None
        );
        assert_eq!(
            failed_state_parse_body("m.policy.rule.users", "missing field `entity`", "@a:b.c"),
            None
        );
        assert_eq!(state_row_text("m.policy.rule.userx", "@a:b.c"), "@a:b.c updated room settings.");
    }

    #[test]
    fn import_result_maps_to_room_session_pairs() {
        let mut keys = BTreeMap::new();
        let mut senders = BTreeMap::new();
        senders.insert(
            "sender_key_a".to_owned(),
            BTreeSet::from(["session1".to_owned(), "session2".to_owned()]),
        );
        senders.insert(
            "sender_key_b".to_owned(),
            BTreeSet::from(["session2".to_owned(), "session3".to_owned()]),
        );
        keys.insert(
            matrix_sdk::ruma::RoomId::parse("!room:example.org").unwrap().to_owned(),
            senders,
        );

        let mapped = sessions_by_room_from_import(&keys);
        assert_eq!(mapped.len(), 1);
        assert_eq!(mapped[0].0, "!room:example.org");
        assert_eq!(mapped[0].1, vec!["session1", "session2", "session3"]);
    }

    #[test]
    fn empty_import_result_maps_to_empty() {
        let keys = BTreeMap::new();
        assert!(sessions_by_room_from_import(&keys).is_empty());
    }

    #[test]
    fn read_by_serializes_user_id_and_timestamp_only() {
        use matrix_sdk::ruma::{
            events::receipt::Receipt, MilliSecondsSinceUnixEpoch, OwnedUserId,
            UInt, UserId,
        };

        let alice: OwnedUserId =
            UserId::parse("@alice:example.org").unwrap().to_owned();
        let bob: OwnedUserId =
            UserId::parse("@bob:example.org").unwrap().to_owned();
        let with_ts = Receipt::new(MilliSecondsSinceUnixEpoch(
            UInt::try_from(1_700_000_123_000u64).unwrap(),
        ));
        let without_ts = Receipt::default();

        let (entries, total) =
            super::read_by_json([(&alice, &with_ts), (&bob, &without_ts)]);
        assert_eq!(entries.len(), 2);
        assert_eq!(total, 2);
        assert_eq!(entries[0]["user_id"], "@alice:example.org");
        assert_eq!(entries[0]["ts"], 1_700_000_123_000u64);
        assert_eq!(entries[1]["user_id"], "@bob:example.org");
        assert!(entries[1]["ts"].is_null());
        for entry in &entries {
            assert_eq!(entry.as_object().unwrap().len(), 2);
        }

        let (empty, empty_total) = super::read_by_json(
            std::iter::empty::<(&OwnedUserId, &Receipt)>(),
        );
        assert!(empty.is_empty());
        assert_eq!(empty_total, 0);
    }

    #[test]
    fn read_by_caps_entries_newest_first_and_reports_total() {
        use matrix_sdk::ruma::{
            events::receipt::Receipt, MilliSecondsSinceUnixEpoch, OwnedUserId,
            UInt, UserId,
        };

        let users: Vec<OwnedUserId> = (0..20)
            .map(|i| {
                UserId::parse(format!("@u{i}:example.org"))
                    .unwrap()
                    .to_owned()
            })
            .collect();
        let receipts: Vec<Receipt> = (0..20)
            .map(|i| {
                Receipt::new(MilliSecondsSinceUnixEpoch(
                    UInt::try_from(1_700_000_000_000u64 + i * 1000).unwrap(),
                ))
            })
            .collect();

        let (entries, total) =
            super::read_by_json(users.iter().zip(receipts.iter()));
        assert_eq!(total, 20);
        assert_eq!(entries.len(), super::READ_BY_CAP);
        assert_eq!(entries[0]["user_id"], "@u19:example.org");
        assert_eq!(
            entries[super::READ_BY_CAP - 1]["user_id"],
            "@u4:example.org"
        );
    }

    #[test]
    fn reaction_senders_put_the_local_user_first_and_cap_the_rest() {
        let ids: Vec<String> = (0..20).map(|i| format!("@u{i}:example.org")).collect();
        let refs: Vec<&str> = ids.iter().map(String::as_str).collect();

        let mine = super::reaction_senders_json(
            refs.iter().copied(),
            "@u5:example.org",
        );
        assert_eq!(mine.len(), super::REACTION_SENDER_CAP);
        assert_eq!(mine[0], "@u5:example.org");
        assert_eq!(mine[1], "@u0:example.org");
        assert_eq!(mine[6], "@u6:example.org");
        assert_eq!(
            mine[super::REACTION_SENDER_CAP - 1],
            "@u15:example.org"
        );

        let theirs = super::reaction_senders_json(
            refs.iter().copied(),
            "@someone-else:example.org",
        );
        assert_eq!(theirs.len(), super::REACTION_SENDER_CAP);
        assert_eq!(theirs[0], "@u0:example.org");
        assert_eq!(
            theirs[super::REACTION_SENDER_CAP - 1],
            "@u15:example.org"
        );

        let few = super::reaction_senders_json(
            ["@a:example.org", "@b:example.org"],
            "@b:example.org",
        );
        assert_eq!(few.len(), 2);
        assert_eq!(few[0], "@b:example.org");
        assert_eq!(few[1], "@a:example.org");
        assert!(
            super::reaction_senders_json(std::iter::empty::<&str>(), "@a:b.c")
                .is_empty()
        );
    }

    #[test]
    fn reaction_senders_drop_an_unbounded_id() {
        let huge = format!("@{}:example.org", "x".repeat(4096));
        let out = super::reaction_senders_json(
            [huge.as_str(), "@ok:example.org"],
            "@me:example.org",
        );
        assert_eq!(out.len(), 1);
        assert_eq!(out[0], "@ok:example.org");
    }

    #[test]
    fn profile_name_change_classifies_set_changed_and_cleared() {
        assert_eq!(
            super::profile_name_change(None, Some("Alice")),
            Some(("set", None, Some("Alice".to_owned())))
        );
        assert_eq!(
            super::profile_name_change(Some(""), Some("Alice")),
            Some(("set", None, Some("Alice".to_owned())))
        );
        assert_eq!(
            super::profile_name_change(Some("Alice"), Some("Alice A.")),
            Some((
                "changed",
                Some("Alice".to_owned()),
                Some("Alice A.".to_owned())
            ))
        );
        assert_eq!(
            super::profile_name_change(Some("Alice"), None),
            Some(("cleared", Some("Alice".to_owned()), None))
        );
        assert_eq!(
            super::profile_name_change(Some("Alice"), Some("")),
            Some(("cleared", Some("Alice".to_owned()), None))
        );
    }

    #[test]
    fn profile_name_change_reports_nothing_when_the_name_did_not_move() {
        assert_eq!(super::profile_name_change(Some("Alice"), Some("Alice")), None);
        assert_eq!(super::profile_name_change(None, None), None);
        assert_eq!(super::profile_name_change(Some(""), None), None);
        assert_eq!(super::profile_name_change(None, Some("")), None);
    }

    #[test]
    fn profile_names_are_bounded_by_chars_never_bytes() {
        let long: String = "🌩".repeat(300);
        let (kind, _, new) = super::profile_name_change(None, Some(&long))
            .expect("a long name is still a set");
        assert_eq!(kind, "set");
        let new = new.expect("set carries the new name");
        assert_eq!(new.chars().count(), super::PROFILE_NAME_CAP);
        assert_eq!(new.len(), super::PROFILE_NAME_CAP * 4);
        assert!(new.chars().all(|c| c == '🌩'));

        let exact: String = "a".repeat(super::PROFILE_NAME_CAP);
        assert_eq!(
            super::profile_name_change(None, Some(&exact)),
            Some(("set", None, Some(exact)))
        );
    }

    #[test]
    fn markdown_body_produces_formatted_content() {
        use matrix_sdk::ruma::events::room::message::{
            MessageType, RoomMessageEventContent,
        };
        let content = RoomMessageEventContent::text_markdown("**bold** _it_");
        match content.msgtype {
            MessageType::Text(text) => {
                let formatted = text.formatted.expect("formatted body");
                assert!(formatted.body.contains("<strong>bold</strong>"));
                assert!(formatted.body.contains("<em>it</em>"));
                assert_eq!(text.body, "**bold** _it_");
            }
            other => panic!("unexpected msgtype: {other:?}"),
        }
    }

    #[test]
    fn plain_body_stays_plain() {
        use matrix_sdk::ruma::events::room::message::{
            MessageType, RoomMessageEventContent,
        };
        let content = RoomMessageEventContent::text_markdown("hello world");
        match content.msgtype {
            MessageType::Text(text) => {
                assert!(text.formatted.is_none());
                assert_eq!(text.body, "hello world");
            }
            other => panic!("unexpected msgtype: {other:?}"),
        }
    }

    #[test]
    fn body_spec_defaults_and_refusals() {
        use super::{parse_body_spec, BodyFormat, SendBodySpec};
        assert_eq!(parse_body_spec("").unwrap(), SendBodySpec::default());
        assert_eq!(parse_body_spec("  ").unwrap(), SendBodySpec::default());
        let emote = parse_body_spec(r#"{"msgtype":"emote"}"#).unwrap();
        assert!(emote.emote);
        assert_eq!(emote.format, BodyFormat::Markdown);
        assert!(parse_body_spec(r#"{"format":"htm"}"#).is_err());
        assert!(parse_body_spec(r#"{"msgtype":"notice"}"#).is_err());
        assert!(parse_body_spec("not json").is_err());
        assert!(parse_body_spec(r#"{"format":"html"}"#).is_err());
        assert!(parse_body_spec(r#"{"format":"plain","html":"<b>x</b>"}"#).is_err());
    }

    #[test]
    fn html_spec_sends_both_bodies_from_the_caller() {
        use super::{composed_content, parse_body_spec};
        use matrix_sdk::ruma::events::room::message::MessageType;
        let spec =
            parse_body_spec(r#"{"format":"html","html":"<strong>hi</strong>"}"#)
                .unwrap();
        let content = composed_content("hi", &spec);
        match content.msgtype {
            MessageType::Text(text) => {
                assert_eq!(text.body, "hi");
                let formatted = text.formatted.expect("formatted body");
                assert_eq!(formatted.body, "<strong>hi</strong>");
            }
            other => panic!("unexpected msgtype: {other:?}"),
        }
    }

    #[test]
    fn outgoing_html_is_strict_sanitized_at_the_boundary() {
        use super::{composed_content, parse_body_spec};
        use matrix_sdk::ruma::events::room::message::MessageType;
        let spec = parse_body_spec(
            r#"{"format":"html","html":"<b onclick=\"x()\">b</b><script>evil()</script><a href=\"javascript:evil()\">l</a>"}"#,
        )
        .unwrap();
        let content = composed_content("b l", &spec);
        match content.msgtype {
            MessageType::Text(text) => {
                let formatted = text.formatted.expect("formatted body");
                assert!(!formatted.body.contains("script"),
                        "script survived: {}", formatted.body);
                assert!(!formatted.body.contains("onclick"),
                        "event handler survived: {}", formatted.body);
                assert!(!formatted.body.contains("javascript:"),
                        "unsafe scheme survived: {}", formatted.body);
                assert!(formatted.body.contains("<b>b</b>"));
            }
            other => panic!("unexpected msgtype: {other:?}"),
        }
    }

    #[test]
    fn outgoing_markdown_is_strict_sanitized_too() {
        use super::{composed_content, composed_content_without_relation, SendBodySpec};
        use matrix_sdk::ruma::events::room::message::MessageType;
        let spec = SendBodySpec::default();
        let body = "**bold** <b onclick=\"x()\">raw</b> &amp; <script>alert(1)</script> [link](javascript:alert(1))";
        let check = |msgtype: MessageType| match msgtype {
            MessageType::Text(text) => {
                let formatted = text.formatted.expect("formatted body");
                assert!(!formatted.body.contains("<script"), "script survived: {}", formatted.body);
                assert!(!formatted.body.contains("onclick"), "handler survived: {}", formatted.body);
                assert!(!formatted.body.contains("javascript:"), "scheme survived: {}", formatted.body);
                assert!(formatted.body.contains("<strong>bold</strong>"), "{}", formatted.body);
                assert!(formatted.body.contains("<b>raw</b>"), "{}", formatted.body);
                assert_eq!(text.body, body);
            }
            other => panic!("unexpected msgtype: {other:?}"),
        };
        check(composed_content(body, &spec).msgtype);
        check(composed_content_without_relation(body, &spec).msgtype);
        let ok = "[site](https://example.org) [@a](https://matrix.to/#/%40a%3Ax)";
        match composed_content(ok, &spec).msgtype {
            MessageType::Text(text) => {
                let formatted = text.formatted.expect("formatted body").body;
                assert!(formatted.contains("href=\"https://example.org\""), "{formatted}");
                assert!(formatted.contains("https://matrix.to/#/%40a%3Ax"), "{formatted}");
            }
            other => panic!("unexpected msgtype: {other:?}"),
        }
    }

    #[test]
    fn a_formatted_body_that_sanitizes_to_nothing_is_dropped() {
        use super::sanitize_outgoing_formatted;
        use matrix_sdk::ruma::events::room::message::{
            EmoteMessageEventContent, MessageType, TextMessageEventContent,
        };
        let empties = "<img src=\"https://tracker.example/pixel.png\"> ";
        let mut text = MessageType::Text(TextMessageEventContent::html("plain words", empties));
        sanitize_outgoing_formatted(&mut text);
        match text {
            MessageType::Text(text) => {
                assert!(text.formatted.is_none(), "kept: {:?}", text.formatted);
                assert_eq!(text.body, "plain words");
            }
            other => panic!("unexpected msgtype: {other:?}"),
        }
        let mut emote = MessageType::Emote(EmoteMessageEventContent::html("waves", empties));
        sanitize_outgoing_formatted(&mut emote);
        match emote {
            MessageType::Emote(emote) => assert!(emote.formatted.is_none(), "kept: {:?}", emote.formatted),
            other => panic!("unexpected msgtype: {other:?}"),
        }
        let mut kept = MessageType::Text(TextMessageEventContent::html("hi", "<em>hi</em><img src=\"https://x/p.png\">"));
        sanitize_outgoing_formatted(&mut kept);
        match kept {
            MessageType::Text(text) => {
                assert_eq!(text.formatted.expect("formatted body kept").body, "<em>hi</em>");
            }
            other => panic!("unexpected msgtype: {other:?}"),
        }
    }

    #[test]
    fn a_shortcode_becomes_an_image_and_the_plain_body_keeps_it() {
        use super::{composed_content, parse_body_spec};
        use matrix_sdk::ruma::events::room::message::MessageType;
        let spec = parse_body_spec(
            r#"{"format":"markdown","emoticons":{":blob:":"mxc://e.org/blob"}}"#,
        )
        .unwrap();
        match composed_content("hey :blob: there", &spec).msgtype {
            MessageType::Text(text) => {
                assert_eq!(text.body, "hey :blob: there");
                let formatted = text.formatted.expect("a formatted body");
                assert!(formatted.body.contains("data-mx-emoticon"),
                        "{}", formatted.body);
                assert!(formatted.body.contains("mxc://e.org/blob"),
                        "{}", formatted.body);
                assert!(!formatted.body.contains(":blob:"),
                        "the shortcode text was left beside the image: {}",
                        formatted.body);
            }
            other => panic!("unexpected msgtype: {other:?}"),
        }
    }

    #[test]
    fn a_selected_image_sends_its_description_as_alt_and_shortcode_as_title() {
        use super::{composed_content, parse_body_spec};
        use matrix_sdk::ruma::events::room::message::MessageType;
        let spec = parse_body_spec(
            r#"{"format":"markdown","emoticons":{
                ":Cat_Wave:":{"url":"mxc://packs.example.org/catWave","body":"A cat \"waving\" <hello> & bye"},
                ":plain:":"mxc://e.org/plain",
                ":evil:":{"url":"https://tracker.example/x.png","body":"x"},
                ":bad:":{"url":"mxc://e.org/a/b?c","body":"x"}}}"#,
        )
        .unwrap();
        assert_eq!(spec.emoticons.len(), 2, "{:?}", spec.emoticons);
        match composed_content("Hello :Cat_Wave: :plain: :evil:", &spec).msgtype {
            MessageType::Text(text) => {
                assert_eq!(text.body, "Hello :Cat_Wave: :plain: :evil:");
                let html = text.formatted.expect("formatted").body;
                assert!(html.contains(r#"src="mxc://packs.example.org/catWave""#), "{html}");
                assert!(html.contains(
                    r#"alt="A cat &quot;waving&quot; &lt;hello&gt; &amp; bye""#), "{html}");
                assert!(html.contains(r#"title="Cat_Wave""#), "{html}");
                assert!(html.contains(r#"height="32""#), "{html}");
                assert!(html.contains(r#"alt="plain""#), "{html}");
                assert!(html.contains(r#"title="plain""#), "{html}");
                assert!(html.contains(r#"src="mxc://e.org/plain""#), "{html}");
                assert!(!html.contains("tracker.example"), "{html}");
            }
            other => panic!("unexpected msgtype: {other:?}"),
        }
    }

    #[test]
    fn an_emoji_does_not_cost_the_message_its_markdown() {
        use super::{composed_content, parse_body_spec};
        use matrix_sdk::ruma::events::room::message::MessageType;
        let spec = parse_body_spec(
            r#"{"format":"markdown","emoticons":{":blob:":"mxc://e.org/blob"}}"#,
        )
        .unwrap();
        match composed_content("**bold** :blob: `code`", &spec).msgtype {
            MessageType::Text(text) => {
                let body = text.formatted.expect("formatted").body;
                assert!(body.contains("<strong>bold</strong>"), "{body}");
                assert!(body.contains("data-mx-emoticon"), "{body}");
            }
            other => panic!("unexpected msgtype: {other:?}"),
        }
    }

    #[test]
    fn shortcodes_are_left_alone_where_they_are_not_emoji() {
        use super::substitute_emoticons;
        let map = vec![super::OutgoingEmoticon {
            code: ":blob:".to_owned(), mxc: "mxc://e.org/blob".to_owned(), alt: "blob".to_owned() }];

        for literal in [
            "<code>:blob:</code>",
            "<pre><code>x :blob: y</code></pre>",
        ] {
            assert_eq!(substitute_emoticons(literal, &map), literal,
                       "rewrote a shortcode inside code");
        }

        let url = r#"<a href="https://h.example/:blob:/x">l</a>"#;
        assert_eq!(substitute_emoticons(url, &map), url,
                   "rewrote inside a tag");
        let bare = "see https://h.example/:blob:/x now";
        assert_eq!(substitute_emoticons(bare, &map), bare,
                   "rewrote inside a bare URL run");

        let prose = "hi :blob: there";
        assert!(substitute_emoticons(prose, &map).contains("data-mx-emoticon"));
    }

    #[test]
    fn the_longest_shortcode_wins() {
        use super::{parse_body_spec, substitute_emoticons};
        let spec = parse_body_spec(
            r#"{"format":"markdown","emoticons":{":blob:":"mxc://e.org/a",":blob_wave:":"mxc://e.org/b"}}"#,
        )
        .unwrap();
        let out = substitute_emoticons("x :blob_wave: y", &spec.emoticons);
        assert!(out.contains("mxc://e.org/b"), "{out}");
        assert!(!out.contains("mxc://e.org/a"), "{out}");
    }

    #[test]
    fn only_mxc_images_survive_the_outgoing_filter() {
        use super::strip_non_mxc_images;

        let good = r#"a <img data-mx-emoticon src="mxc://e.org/b" alt=":b:" height="32"> z"#;
        assert_eq!(strip_non_mxc_images(good), good);

        for hostile in [
            r#"<img data-mx-emoticon src="https://tracker.example/p.png">"#,
            r#"<img src="http://evil.test/x.png">"#,
            r#"<img src="//evil.test/x.png">"#,
            r#"<img src="javascript:evil()">"#,
            r#"<img src="data:image/png;base64,AAAA">"#,
            r#"<img src="mxc://">"#,
            r#"<img data-mx-emoticon alt=":b:">"#,
            r#"<IMG SRC="https://evil.test/x.png">"#,
            r#"<img src='https://evil.test/x.png'>"#,
            r#"<img src = "https://evil.test/x.png">"#,
            r#"<img data-src="mxc://e.org/b" src="https://evil.test/x.png">"#,
        ] {
            let cleaned = strip_non_mxc_images(hostile);
            assert!(
                !cleaned.contains("<img") && !cleaned.contains("<IMG"),
                "{hostile} survived as {cleaned}"
            );
        }

        assert!(!strip_non_mxc_images(r#"ok <img src="mxc://e.org/b""#)
            .contains("<img"));

        let other = "<image>x</image>";
        assert_eq!(strip_non_mxc_images(other), other);
        let text = "1 < 2 and imgs are fine";
        assert_eq!(strip_non_mxc_images(text), text);
    }

    #[test]
    fn an_inline_custom_emoji_keeps_the_attribute_that_makes_it_one() {
        use super::{composed_content, parse_body_spec};
        use matrix_sdk::ruma::events::room::message::MessageType;
        let spec = parse_body_spec(
            r#"{"format":"html","html":"hi <img data-mx-emoticon src=\"mxc://example.org/blob\" alt=\":blob:\" title=\":blob:\" height=\"32\" />"}"#,
        )
        .unwrap();
        let content = composed_content("hi :blob:", &spec);
        match content.msgtype {
            MessageType::Text(text) => {
                let formatted = text.formatted.expect("formatted body");
                assert!(
                    formatted.body.contains("data-mx-emoticon"),
                    "the emoticon marker was stripped: {}",
                    formatted.body
                );
                assert!(formatted.body.contains("mxc://example.org/blob"));
                assert!(formatted.body.contains("alt="));
                assert!(formatted.body.contains("height="));
                assert_eq!(text.body, "hi :blob:");
            }
            other => panic!("unexpected msgtype: {other:?}"),
        }
    }

    #[test]
    fn widening_for_emoji_did_not_widen_anything_else() {
        use super::{composed_content, parse_body_spec};
        use matrix_sdk::ruma::events::room::message::MessageType;
        let spec = parse_body_spec(
            r#"{"format":"html","html":"<img data-mx-emoticon src=\"https://tracker.example/pixel.png\" onerror=\"evil()\" /><img src=\"http://evil.test/x.png\" /><b data-mx-emoticon>b</b>"}"#,
        )
        .unwrap();
        let content = composed_content("x", &spec);
        match content.msgtype {
            MessageType::Text(text) => {
                let body = text.formatted.expect("formatted body").body;
                assert!(
                    !body.contains("tracker.example")
                        && !body.contains("evil.test"),
                    "an http image survived, so an outgoing message could \
                     carry a tracking pixel: {body}"
                );
                assert!(!body.contains("onerror"), "handler survived: {body}");
                assert!(
                    !body.contains("<b data-mx-emoticon"),
                    "the marker leaked onto a non-image element: {body}"
                );
            }
            other => panic!("unexpected msgtype: {other:?}"),
        }

        let links = parse_body_spec(
            r#"{"format":"html","html":"<a href=\"javascript:evil()\">a</a><a href=\"https://ok.example/\">b</a>"}"#,
        )
        .unwrap();
        match composed_content("x", &links).msgtype {
            MessageType::Text(text) => {
                let body = text.formatted.expect("formatted body").body;
                assert!(
                    !body.contains("javascript:"),
                    "pinning img schemes stopped href being checked: {body}"
                );
                assert!(body.contains("https://ok.example/"),
                        "an ordinary link was refused: {body}");
            }
            other => panic!("unexpected msgtype: {other:?}"),
        }
    }

    #[test]
    fn plain_spec_never_parses_markdown() {
        use super::{composed_content, parse_body_spec};
        use matrix_sdk::ruma::events::room::message::MessageType;
        let spec = parse_body_spec(r#"{"format":"plain"}"#).unwrap();
        let content = composed_content(r"¯\_(ツ)_/¯ **not bold**", &spec);
        match content.msgtype {
            MessageType::Text(text) => {
                assert!(text.formatted.is_none());
                assert_eq!(text.body, r"¯\_(ツ)_/¯ **not bold**");
            }
            other => panic!("unexpected msgtype: {other:?}"),
        }
    }

    #[test]
    fn emote_spec_builds_an_emote_with_markdown_and_mention_reduction() {
        use super::{composed_content, parse_body_spec};
        use matrix_sdk::ruma::events::room::message::MessageType;
        let spec = parse_body_spec(r#"{"msgtype":"emote"}"#).unwrap();
        let markdown =
            "waves at [Alice](https://matrix.to/#/@alice:example.org)";
        let content = composed_content(markdown, &spec);
        match content.msgtype {
            MessageType::Emote(emote) => {
                assert_eq!(emote.body, "waves at Alice");
                let formatted = emote.formatted.expect("formatted body");
                assert!(formatted.body.contains("matrix.to/#/@alice:example.org"));
            }
            other => panic!("unexpected msgtype: {other:?}"),
        }
    }

    #[test]
    fn mentions_serialize_user_ids_and_drop_invalid() {
        use matrix_sdk::ruma::events::room::message::RoomMessageEventContent;

        let mentions = super::mentions_from_ids(vec![
            "@alice:example.org".to_owned(),
            "not a user id".to_owned(),
            "@bob:example.org".to_owned(),
        ]);
        let content =
            RoomMessageEventContent::text_markdown("hi").add_mentions(mentions);
        let value = serde_json::to_value(&content).expect("serialize");
        let user_ids = value["m.mentions"]["user_ids"]
            .as_array()
            .expect("user_ids array");
        let ids: Vec<&str> =
            user_ids.iter().map(|v| v.as_str().unwrap()).collect();
        assert_eq!(ids.len(), 2, "the invalid MXID must be dropped");
        assert!(ids.contains(&"@alice:example.org"));
        assert!(ids.contains(&"@bob:example.org"));

        let none_valid = super::mentions_from_ids(vec!["nope".to_owned()]);
        assert!(none_valid.user_ids.is_empty() && !none_valid.room);
    }

    #[test]
    fn a_message_with_no_pill_still_declares_that_it_mentions_nobody() {
        use super::{outgoing_content, outgoing_content_without_relation, parse_body_spec};
        use serde_json::json;
        let spec = parse_body_spec("").unwrap();
        for ids in [vec![], vec!["not a user id".to_owned()]] {
            let room = serde_json::to_value(outgoing_content(
                "ask Max about it @room",
                &spec,
                ids.clone(),
            ))
            .unwrap();
            assert_eq!(room["m.mentions"], json!({}), "room/scheduled send: {room}");
            let reply = serde_json::to_value(outgoing_content_without_relation(
                "ask Max about it",
                &spec,
                ids,
            ))
            .unwrap();
            assert_eq!(reply["m.mentions"], json!({}), "reply / edit base: {reply}");
        }
        let pill = serde_json::to_value(outgoing_content(
            "hi",
            &spec,
            vec!["@max:example.org".to_owned(), "@room".to_owned()],
        ))
        .unwrap();
        assert_eq!(pill["m.mentions"]["user_ids"], json!(["@max:example.org"]));
        assert_eq!(pill["m.mentions"]["room"], json!(true));
        let config = super::attachment_config(
            None,
            None,
            Some("Max".to_owned()),
            None,
            super::caption_mentions("Max", true),
        );
        let caption_mentions = config.mentions.expect("an attachment always carries m.mentions");
        assert!(caption_mentions.user_ids.is_empty() && !caption_mentions.room);
    }

    #[test]
    fn an_edit_carries_m_mentions_and_pings_only_newly_added_users() {
        use super::{outgoing_content_without_relation, parse_body_spec};
        use serde_json::json;
        use matrix_sdk::ruma::events::room::message::ReplacementMetadata;
        use matrix_sdk::ruma::events::Mentions;
        use matrix_sdk::ruma::{owned_event_id, owned_user_id};
        let spec = parse_body_spec("").unwrap();
        let target = owned_event_id!("$orig:example.org");

        let edit = outgoing_content_without_relation("ask Max, fixed", &spec, vec![])
            .make_replacement(ReplacementMetadata::new(target.clone(), None));
        let value = serde_json::to_value(&edit).unwrap();
        assert_eq!(value["m.mentions"], json!({}), "top level: {value}");
        assert_eq!(value["m.new_content"]["m.mentions"], json!({}), "{value}");
        assert_eq!(value["m.relates_to"]["rel_type"], json!("m.replace"));

        let edit = outgoing_content_without_relation(
            "alice and bob",
            &spec,
            vec!["@alice:example.org".to_owned(), "@bob:example.org".to_owned()],
        )
        .make_replacement(ReplacementMetadata::new(
            target,
            Some(Mentions::with_user_ids([owned_user_id!("@alice:example.org")])),
        ));
        let value = serde_json::to_value(&edit).unwrap();
        assert_eq!(value["m.mentions"]["user_ids"], json!(["@bob:example.org"]));
        assert_eq!(
            value["m.new_content"]["m.mentions"]["user_ids"],
            json!(["@alice:example.org", "@bob:example.org"])
        );
    }

    #[test]
    fn mention_plain_body_reduces_user_links_only() {
        use super::mention_plain_body;
        assert_eq!(
            mention_plain_body(
                "[@test](https://matrix.to/#/%40test%3Amatrix.example.org) hi"
            ),
            "@test hi"
        );
        assert_eq!(
            mention_plain_body(
                "[@a](https://matrix.to/#/%40a%3Ax) and [@b](https://matrix.to/#/@b:x)"
            ),
            "@a and @b"
        );
        let room = "[room](https://matrix.to/#/%23room%3Ax) **bold**";
        assert_eq!(mention_plain_body(room), room);
        let site = "[site](https://example.org/page)";
        assert_eq!(mention_plain_body(site), site);
        assert_eq!(
            mention_plain_body("[@A\\]B](https://matrix.to/#/%40a%3Ax)"),
            "@A]B"
        );
        assert_eq!(
            mention_plain_body("[@Bob \\[away\\]](https://matrix.to/#/%40b%3Ax) [x]"),
            "@Bob [away] [x]"
        );
        assert_eq!(mention_plain_body("no links"), "no links");
    }

    #[test]
    fn outgoing_mention_body_is_display_text_with_formatted_anchor() {
        use matrix_sdk::ruma::events::room::message::{
            MessageType, RoomMessageEventContent,
        };
        let markdown =
            "[@test](https://matrix.to/#/%40test%3Amatrix.example.org) hello";
        let mut message = RoomMessageEventContent::text_markdown(markdown);
        super::set_mention_plain_body(&mut message.msgtype, markdown);
        match message.msgtype {
            MessageType::Text(text) => {
                assert_eq!(text.body, "@test hello");
                let formatted = text.formatted.expect("formatted body");
                assert!(formatted.body.contains("https://matrix.to/#/"));
                assert!(formatted.body.contains("@test"));
            }
            other => panic!("unexpected msgtype: {other:?}"),
        }
    }

    fn poll_view(disclosed: bool, ended: bool) -> super::PollView {
        let mut votes = std::collections::HashMap::new();
        votes.insert(
            "a1".to_owned(),
            vec!["@alice:example.org".to_owned(), "@me:example.org".to_owned()],
        );
        votes.insert("a2".to_owned(), vec!["@bob:example.org".to_owned()]);
        super::PollView {
            question: "Favourite colour?".to_owned(),
            disclosed,
            max_selections: 1,
            answers: vec![
                ("a1".to_owned(), "Blue".to_owned()),
                ("a2".to_owned(), "Green".to_owned()),
                ("a3".to_owned(), "Red".to_owned()),
            ],
            votes,
            ended,
            edited: false,
        }
    }

    fn filled(view: &super::PollView) -> serde_json::Value {
        let mut out = serde_json::json!({});
        super::fill_poll_content(&mut out, view, None, "@me:example.org");
        out
    }

    #[test]
    fn disclosed_poll_payload_exposes_counts_and_own_vote() {
        let out = filled(&poll_view(true, false));
        assert_eq!(out["msgtype"], "poll");
        assert_eq!(out["poll_question"], "Favourite colour?");
        assert_eq!(out["poll_kind"], "disclosed");
        assert_eq!(out["poll_ended"], false);
        assert_eq!(out["poll_total_voters"], 3);
        let answers = out["poll_answers"].as_array().unwrap();
        assert_eq!(answers.len(), 3);
        assert_eq!(answers[0]["id"], "a1");
        assert_eq!(answers[0]["count"], 2);
        assert_eq!(answers[0]["by_me"], true);
        assert_eq!(answers[1]["count"], 1);
        assert_eq!(answers[1]["by_me"], false);
        assert_eq!(answers[2]["count"], 0);
        assert!(!out.to_string().contains("@alice:example.org"));
    }

    #[test]
    fn undisclosed_running_poll_hides_counts_but_keeps_own_vote() {
        let out = filled(&poll_view(false, false));
        assert_eq!(out["poll_kind"], "undisclosed");
        let answers = out["poll_answers"].as_array().unwrap();
        assert!(answers.iter().all(|a| a["count"] == 0));
        assert_eq!(answers[0]["by_me"], true);
        assert_eq!(out["poll_total_voters"], 3);
    }

    #[test]
    fn undisclosed_ended_poll_discloses_counts() {
        let out = filled(&poll_view(false, true));
        assert_eq!(out["poll_ended"], true);
        let answers = out["poll_answers"].as_array().unwrap();
        assert_eq!(answers[0]["count"], 2);
        assert_eq!(answers[1]["count"], 1);
    }

    #[test]
    fn poll_body_prefers_fallback_text() {
        let view = poll_view(true, false);
        let mut out = serde_json::json!({});
        super::fill_poll_content(
            &mut out, &view, Some("fallback".to_owned()), "@me:example.org",
        );
        assert_eq!(out["body"], "fallback");
        assert_eq!(filled(&view)["body"], "Favourite colour?");
    }

    #[test]
    fn poll_start_content_builds_msc3381_shape() {
        let content = super::build_poll_start_content(
            "  Question?  ",
            &["One".to_owned(), " Two ".to_owned(), "".to_owned()],
            &[],
            false,
            2,
        )
        .expect("valid poll");
        assert_eq!(content.poll_start.question.text, "Question?");
        let answers: Vec<_> = content.poll_start.answers.iter().collect();
        assert_eq!(answers.len(), 2);
        assert_eq!(answers[0].text, "One");
        assert_eq!(answers[1].text, "Two");
        assert_ne!(answers[0].id, answers[1].id);
        assert!(matches!(
            content.poll_start.kind,
            matrix_sdk::ruma::events::poll::start::PollKind::Disclosed
        ));
        assert_eq!(u64::from(content.poll_start.max_selections), 2);
        let fallback = content.text.expect("fallback text");
        assert!(fallback.contains("Question?"));
        assert!(fallback.contains("1. One"));
        assert!(fallback.contains("2. Two"));
    }

    #[test]
    fn date_poll_answer_ids_are_sent_unchanged() {
        let ids = vec![
            "ltdt1.1764547200000.1080".to_owned(),
            "ltdt1.1764633600000.0".to_owned(),
        ];
        let content = super::build_poll_start_content(
            "When?",
            &["Tue 1 Dec, 18:00".to_owned(), "Wed 2 Dec".to_owned()],
            &ids,
            false,
            1,
        )
        .expect("valid date poll");
        let got: Vec<&str> =
            content.poll_start.answers.iter().map(|a| a.id.as_str()).collect();
        assert_eq!(got, ids.iter().map(String::as_str).collect::<Vec<_>>());
        let fallback = content.text.expect("fallback text");
        assert!(fallback.contains("1. Tue 1 Dec, 18:00"));
        assert!(fallback.contains("2. Wed 2 Dec"));
    }

    #[test]
    fn date_poll_serializes_as_unstable_msc3381_only() {
        let ids = vec![
            "ltdt1.1764547200000.60".to_owned(),
            "ltdt1.1764633600000.0".to_owned(),
        ];
        let content = super::build_poll_start_content(
            "When?",
            &["Tue 18:00–19:00 (UTC)".to_owned(), "Wed all day (UTC)".to_owned()],
            &ids,
            false,
            2,
        )
        .expect("valid date poll");
        let json = serde_json::to_value(&content).expect("serialize");
        let poll = &json["org.matrix.msc3381.poll.start"];
        assert_eq!(poll["kind"], "org.matrix.msc3381.poll.disclosed");
        assert_eq!(poll["max_selections"], 2);
        assert_eq!(poll["answers"][0]["id"], ids[0]);
        assert_eq!(poll["answers"][1]["id"], ids[1]);
        assert!(json.get("m.poll.start").is_none());
        assert!(json.get("m.poll").is_none());
    }

    #[test]
    fn poll_start_content_rejects_bad_answer_ids() {
        let answers = ["a".to_owned(), "b".to_owned()];
        assert!(super::build_poll_start_content(
            "Q", &answers, &["only-one".to_owned()], false, 1
        )
        .is_err());
        assert!(super::build_poll_start_content(
            "Q", &answers, &["".to_owned(), "b".to_owned()], false, 1
        )
        .is_err());
        assert!(super::build_poll_start_content(
            "Q", &answers, &["same".to_owned(), "same".to_owned()], false, 1
        )
        .is_err());
    }

    #[test]
    fn poll_start_content_rejects_bad_input() {
        assert!(super::build_poll_start_content(
            "", &["a".to_owned(), "b".to_owned()], &[], false, 1
        )
        .is_err());
        assert!(super::build_poll_start_content(
            "Q", &["only one".to_owned()], &[], false, 1
        )
        .is_err());
        let too_many: Vec<String> =
            (0..21).map(|i| format!("answer {i}")).collect();
        assert!(
            super::build_poll_start_content("Q", &too_many, &[], false, 1).is_err()
        );
        let clamped = super::build_poll_start_content(
            "Q", &["a".to_owned(), "b".to_owned()], &[], true, 99,
        )
        .expect("valid poll");
        assert_eq!(u64::from(clamped.poll_start.max_selections), 2);
        assert!(matches!(
            clamped.poll_start.kind,
            matrix_sdk::ruma::events::poll::start::PollKind::Undisclosed
        ));
    }

    #[test]
    fn waveform_downsamples_and_normalizes() {
        let out = super::downsample_waveform(&[0, 512, 1024], 1024);
        assert_eq!(out, vec![0, 50, 100]);
        let long: Vec<u64> = (0..1000).map(|i| i % 1025).collect();
        let out = super::downsample_waveform(&long, 1024);
        assert_eq!(out.len(), 96);
        assert!(out.iter().all(|v| *v <= 100));
        assert!(super::downsample_waveform(&[], 1024).is_empty());
        assert!(super::downsample_waveform(&[5], 0).is_empty());
        assert_eq!(super::downsample_waveform(&[9999], 1024), vec![100]);
    }

    #[test]
    fn waveform_of_a_quiet_recording_is_not_flattened() {
        let raw: Vec<u64> = (0..180)
            .map(|i| {
                let f = i as f64;
                let env = 0.4 + 0.6 * (f / 23.0).sin().abs();
                (90.0 + 90.0 * (f / 7.0).sin() * env).max(0.0) as u64
            })
            .collect();
        assert!(raw.iter().copied().max().unwrap() < 200, "fixture is not quiet");

        let out = super::downsample_waveform(&raw, 1024);
        assert_eq!(out.len(), 96);

        assert_eq!(out.iter().copied().max().unwrap(), 100);
        let above_floor = out.iter().filter(|v| **v >= 12).count();
        assert!(
            above_floor >= 70,
            "only {above_floor} of 96 buckets clear the 0.12 display floor; \
             a quiet recording is still being flattened"
        );
        let distinct: std::collections::BTreeSet<u64> = out.iter().copied().collect();
        assert!(
            distinct.len() >= 30,
            "only {} distinct bar heights", distinct.len()
        );
    }

    #[test]
    fn waveform_of_a_full_range_recording_is_unchanged() {
        let raw: Vec<u64> = (0..96).map(|i| (i * 1024) / 95).collect();
        let out = super::downsample_waveform(&raw, 1024);
        let expected: Vec<u64> = raw.iter().map(|v| (v.min(&1024) * 100) / 1024).collect();
        assert_eq!(out, expected);
        assert_eq!(super::downsample_waveform(&[0, 0, 0], 1024), vec![0, 0, 0]);
    }

    #[test]
    fn poll_response_content_uses_reference_relation() {
        use matrix_sdk::ruma::events::poll::unstable_response::UnstablePollResponseEventContent;
        let event_id =
            matrix_sdk::ruma::EventId::parse("$poll:example.org").unwrap();
        let content = UnstablePollResponseEventContent::new(
            vec!["a1".to_owned()],
            event_id.to_owned(),
        );
        let json = serde_json::to_value(&content).unwrap();
        assert_eq!(json["m.relates_to"]["rel_type"], "m.reference");
        assert_eq!(json["m.relates_to"]["event_id"], "$poll:example.org");
        assert_eq!(
            json["org.matrix.msc3381.poll.response"]["answers"][0], "a1"
        );
        let retract = UnstablePollResponseEventContent::new(
            Vec::new(), event_id.to_owned(),
        );
        let json = serde_json::to_value(&retract).unwrap();
        assert_eq!(
            json["org.matrix.msc3381.poll.response"]["answers"]
                .as_array()
                .unwrap()
                .len(),
            0
        );
    }

    #[test]
    fn rtc_membership_state_is_filtered_and_messages_are_not() {
        let member: AnySyncTimelineEvent = serde_json::from_value(serde_json::json!({
            "type": "org.matrix.msc3401.call.member",
            "state_key": "@a:example.org",
            "sender": "@a:example.org",
            "event_id": "$m",
            "origin_server_ts": 1,
            "content": { "memberships": [] }
        }))
        .expect("a call member state event deserializes");
        assert!(is_rtc_membership_event(&member));

        let custom: AnySyncTimelineEvent = serde_json::from_value(serde_json::json!({
            "type": "org.matrix.msc4143.rtc.member",
            "state_key": "@a:example.org_DEV",
            "sender": "@a:example.org",
            "event_id": "$r",
            "origin_server_ts": 1,
            "content": {}
        }))
        .expect("a custom state event deserializes");
        assert!(is_rtc_membership_event(&custom));

        let message: AnySyncTimelineEvent = serde_json::from_value(serde_json::json!({
            "type": "m.room.message",
            "sender": "@a:example.org",
            "event_id": "$t",
            "origin_server_ts": 1,
            "content": { "msgtype": "m.text", "body": "hi" }
        }))
        .expect("a message deserializes");
        assert!(!is_rtc_membership_event(&message));

        let topic: AnySyncTimelineEvent = serde_json::from_value(serde_json::json!({
            "type": "m.room.topic",
            "state_key": "",
            "sender": "@a:example.org",
            "event_id": "$s",
            "origin_server_ts": 1,
            "content": { "topic": "x" }
        }))
        .expect("a topic state event deserializes");
        assert!(!is_rtc_membership_event(&topic));
    }
}

#[cfg(test)]
mod gallery_tests {
    use super::{
        fill_message_content, fill_message_media, gallery_item_key, lightning_event_filter, message_summary,
        parse_gallery, MediaRegistry, StoredMedia, TimelineRegistry, GALLERY_ITEM_CAP,
        MEDIA_SOURCE_CAP,
    };
    use std::collections::VecDeque;
    use std::sync::{Arc, Mutex};
    use matrix_sdk::ruma::events::{
        room::{
            message::{MessageType, RoomMessageEventContent},
            MediaSource,
        },
        AnySyncTimelineEvent,
    };
    use matrix_sdk::ruma::room_version_rules::RoomVersionRules;
    use serde_json::{json, Value};

    const MXC_A: &str = "mxc://sable.example/aaaaaaaaaaaaaaaaaaaa";
    const MXC_B: &str = "mxc://sable.example/bbbbbbbbbbbbbbbbbbbb";

    fn sable_plain_image_item(name: &str, mxc: &str, w: u64, h: u64) -> Value {
        json!({
            "filename": name,
            "body": name,
            "page.codeberg.everypizza.msc4193.spoiler": false,
            "info": {
                "w": w,
                "h": h,
                "mimetype": "image/png",
                "size": 482_113,
                "xyz.amorgan.blurhash": "LEHV6nWB2yk8pyo0adR*.7kCMdnj",
            },
            "url": mxc,
            "itemtype": "m.image",
        })
    }

    fn sable_encrypted_image_item(name: &str, mxc: &str) -> Value {
        json!({
            "filename": name,
            "body": name,
            "page.codeberg.everypizza.msc4193.spoiler": false,
            "info": { "w": 1920, "h": 1080, "mimetype": "image/png", "size": 1_024_000 },
            "file": {
                "v": "v2",
                "url": mxc,
                "key": {
                    "alg": "A256CTR",
                    "ext": true,
                    "k": "qcHVMSgYg-71CauWBezXI5qkaRb0LuIy-Wx5kIaHMIA",
                    "key_ops": ["encrypt", "decrypt"],
                    "kty": "oct",
                },
                "iv": "X85+XgHN+HEAAAAAAAAAAA",
                "hashes": { "sha256": "7jHGYSGzBf/mE4W5DGf1vU6Iw7NI0eXyV3NtP9yZw0E" },
            },
            "itemtype": "m.image",
        })
    }

    fn sable_gallery(items: Vec<Value>) -> Value {
        let body = items
            .iter()
            .map(|item| {
                format!(
                    "[{}: {}]",
                    item["filename"].as_str().unwrap(),
                    item.get("url").and_then(Value::as_str).unwrap_or("file")
                )
            })
            .collect::<Vec<_>>()
            .join("\n");
        json!({ "msgtype": "dm.filament.gallery", "body": body, "itemtypes": items })
    }

    fn content(value: Value) -> RoomMessageEventContent {
        serde_json::from_value(value).expect("the wire content deserializes")
    }

    fn event(content: Value) -> AnySyncTimelineEvent {
        serde_json::from_value(json!({
            "type": "m.room.message",
            "event_id": "$gallery:sable.example",
            "sender": "@seikm:sable.example",
            "origin_server_ts": 1_790_000_000_000u64,
            "content": content,
        }))
        .expect("the wire event deserializes")
    }

    #[test]
    fn a_sable_gallery_is_admitted_to_the_timeline() {
        let rules = RoomVersionRules::V11;
        let plain = sable_gallery(vec![
            sable_plain_image_item("before.png", MXC_A, 1280, 720),
            sable_plain_image_item("after.png", MXC_B, 1280, 720),
        ]);
        assert!(lightning_event_filter(&event(plain), &rules));
        let encrypted = sable_gallery(vec![
            sable_encrypted_image_item("before.png", MXC_A),
            sable_encrypted_image_item("after.png", MXC_B),
        ]);
        assert!(lightning_event_filter(&event(encrypted), &rules));
        let mut stable = sable_gallery(vec![sable_plain_image_item("a.png", MXC_A, 10, 10)]);
        stable["msgtype"] = "m.gallery".into();
        assert!(lightning_event_filter(&event(stable), &rules));
    }

    #[test]
    fn a_gallery_edit_stays_out() {
        let rules = RoomVersionRules::V11;
        let mut edit = sable_gallery(vec![sable_plain_image_item("a.png", MXC_A, 10, 10)]);
        edit["m.relates_to"] = json!({ "rel_type": "m.replace", "event_id": "$orig:sable.example" });
        edit["m.new_content"] = sable_gallery(vec![sable_plain_image_item("a.png", MXC_A, 10, 10)]);
        assert!(!lightning_event_filter(&event(edit), &rules));
    }

    #[test]
    fn a_custom_msgtype_message_is_admitted_and_its_edit_is_not() {
        let rules = RoomVersionRules::V11;
        let custom = json!({ "msgtype": "com.example.custom", "body": "hi" });
        assert!(lightning_event_filter(&event(custom.clone()), &rules));
        assert!(super::shown_by_lightning_filter(&event(custom), &rules));

        let mut edit = json!({ "msgtype": "com.example.custom", "body": "* hi again" });
        edit["m.new_content"] = json!({ "msgtype": "com.example.custom", "body": "hi again" });
        edit["m.relates_to"] = json!({ "rel_type": "m.replace", "event_id": "$orig:sable.example" });
        assert!(!lightning_event_filter(&event(edit.clone()), &rules));
        assert!(!super::shown_by_lightning_filter(&event(edit), &rules));

        let text = json!({ "msgtype": "m.text", "body": "plain" });
        assert!(lightning_event_filter(&event(text), &rules));
        let mut text_edit = json!({ "msgtype": "m.text", "body": "* plain" });
        text_edit["m.new_content"] = json!({ "msgtype": "m.text", "body": "plain" });
        text_edit["m.relates_to"] = json!({ "rel_type": "m.replace", "event_id": "$orig:sable.example" });
        assert!(!lightning_event_filter(&event(text_edit), &rules));
    }

    #[test]
    fn a_custom_msgtype_row_carries_its_body() {
        let custom =
            content(json!({ "msgtype": "com.example.custom", "body": "line one\nline two" }));
        let mut out = json!({});
        assert!(fill_message_content(&mut out, &custom.msgtype).is_none());
        assert_eq!(out["msgtype"], "unsupported");
        assert_eq!(out["body"], "line one\nline two");

        let empty = content(json!({ "msgtype": "com.example.custom", "body": " " }));
        let mut out = json!({});
        fill_message_content(&mut out, &empty.msgtype);
        assert_eq!(out["body"], "[unsupported event]");
    }

    #[test]
    fn a_media_caption_keeps_its_filename_and_its_formatted_body() {
        for source in [
            json!({ "url": "mxc://x/y" }),
            json!({ "file": {
                "url": "mxc://x/y", "v": "v2", "mimetype": "image/png",
                "key": { "kty": "oct", "key_ops": ["encrypt", "decrypt"], "alg": "A256CTR",
                         "k": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "ext": true },
                "iv": "AAAAAAAAAAAAAAAAAAAAAA", "hashes": { "sha256": "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA" }
            } }),
        ] {
            for kind in ["m.image", "m.video", "m.audio", "m.file"] {
                let mut wire = json!({
                    "msgtype": kind,
                    "body": "look **here**",
                    "filename": "photo.png",
                    "format": "org.matrix.custom.html",
                    "formatted_body": "look <strong>here</strong>",
                });
                for (k, v) in source.as_object().unwrap() {
                    wire[k] = v.clone();
                }
                let msgtype: MessageType = serde_json::from_value(wire).unwrap();
                let mut out = json!({});
                let _ = fill_message_content(&mut out, &msgtype);
                assert_eq!(out["media_filename"], "photo.png", "{kind}");
                assert_eq!(out["body"], "look **here**", "{kind}");
                assert_eq!(
                    out["formatted_body"], "look <strong>here</strong>",
                    "{kind}: the formatted caption was dropped"
                );
            }
        }
    }

    #[test]
    fn a_filename_less_media_caption_carries_no_media_filename() {
        for kind in ["m.image", "m.video", "m.audio", "m.file"] {
            let wire = json!({
                "msgtype": kind,
                "body": "t104 single caption here",
                "url": "mxc://x/y",
            });
            let msgtype: MessageType = serde_json::from_value(wire).unwrap();
            let mut out = json!({});
            let _ = fill_message_content(&mut out, &msgtype);
            assert_eq!(out["body"], "t104 single caption here", "{kind}");
            assert_eq!(out["media_filename"], "", "{kind}");
        }

        let wire = json!({
            "msgtype": "m.image",
            "body": "photo.png",
            "filename": "photo.png",
            "url": "mxc://x/y",
        });
        let msgtype: MessageType = serde_json::from_value(wire).unwrap();
        let mut out = json!({});
        let _ = fill_message_content(&mut out, &msgtype);
        assert_eq!(out["body"], "photo.png");
        assert_eq!(out["media_filename"], "photo.png");
    }

    #[test]
    fn a_two_image_sable_gallery_becomes_one_image_row_with_two_items() {
        let wire = content(sable_gallery(vec![
            sable_plain_image_item("before.png", MXC_A, 1280, 720),
            sable_plain_image_item("after.png", MXC_B, 640, 480),
        ]));
        let mut out = json!({});
        let sources = fill_message_media(&mut out, &wire.msgtype, "$g");

        assert_eq!(out["msgtype"], "image");
        assert_eq!(out["media_filename"], "before.png");
        assert_eq!(out["media_mxc"], MXC_A);
        assert_eq!(out["media_width"], 1280);
        assert_eq!(out["body"], "");
        assert!(out.get("formatted_body").is_none());
        let items = out["gallery_items"].as_array().expect("gallery_items");
        assert_eq!(items.len(), 2);
        assert_eq!(items[0]["media_key"], "$g");
        assert_eq!(items[1]["media_key"], gallery_item_key("$g", 1));
        assert_eq!(items[0]["kind"], "image");
        assert_eq!(items[1]["filename"], "after.png");
        assert_eq!(items[1]["width"], 640);
        assert_eq!(items[1]["height"], 480);
        assert_eq!(items[1]["mimetype"], "image/png");
        assert_eq!(items[1]["thumb_available"], false);

        let keys: Vec<&str> = sources.iter().map(|(k, _)| k.as_str()).collect();
        assert_eq!(keys, vec!["$g", "$g#item1"]);
        assert!(matches!(&sources[1].1.source, MediaSource::Plain(m) if m.as_str() == MXC_B));
        assert_eq!(sources[1].1.filename, "after.png");
    }

    #[test]
    fn audio_cover_is_read_from_the_wire() {
        use super::audio_thumbnail_from_wire as cover;
        let plain = json!({ "content": { "msgtype": "m.audio", "info": {
            "thumbnail_url": "mxc://example.org/cover" } } });
        assert!(matches!(cover(&plain), Some(MediaSource::Plain(m)) if m.as_str() == "mxc://example.org/cover"));
        let enc = json!({ "content": { "msgtype": "m.audio", "info": {
            "thumbnail_file": { "url": "mxc://example.org/encthumb",
              "key": { "kty": "oct", "key_ops": ["encrypt","decrypt"], "alg": "A256CTR",
                       "k": "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA", "ext": true },
              "iv": "AAAAAAAAAAAAAAAAAAAAAA",
              "hashes": { "sha256": "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA" }, "v": "v2" } } } });
        assert!(matches!(cover(&enc), Some(MediaSource::Encrypted(_))));
        for bad in [
            json!({ "content": { "info": { "thumbnail_url": "https://evil.example/x.png" } } }),
            json!({ "content": { "info": { "thumbnail_url": 7 } } }),
            json!({ "content": { "info": { "thumbnail_file": { "url": "nope" } } } }),
            json!({ "content": { "info": {} } }),
            json!({ "content": {} }),
            json!({}),
        ] {
            assert!(cover(&bad).is_none(), "{bad}");
        }
    }

    #[test]
    fn an_encrypted_sable_gallery_keeps_its_sources_in_rust() {
        let wire = content(sable_gallery(vec![
            sable_encrypted_image_item("before.png", MXC_A),
            sable_encrypted_image_item("after.png", MXC_B),
        ]));
        let mut out = json!({});
        let sources = fill_message_media(&mut out, &wire.msgtype, "$enc");
        assert_eq!(out["msgtype"], "image");
        assert_eq!(out["body"], "", "the `[name: file]` list is not a caption");
        assert!(out.get("media_mxc").is_none());
        assert_eq!(sources.len(), 2);
        assert!(sources.iter().all(|(_, m)| matches!(m.source, MediaSource::Encrypted(_))));
        let wire_json = out.to_string();
        assert!(!wire_json.contains("A256CTR") && !wire_json.contains(MXC_B));
        assert_eq!(out["gallery_items"].as_array().map(Vec::len), Some(2));
    }

    #[test]
    fn a_voice_message_summary_is_a_voice_message() {
        let voice = content(json!({
            "msgtype": "m.audio", "body": "t12.ogg", "url": MXC_A,
            "org.matrix.msc3245.voice": {},
        }));
        let summary = message_summary(&voice.msgtype);
        assert_eq!(summary.kind, "audio");
        assert_eq!(summary.text, "Voice message");
        let audio = content(json!({ "msgtype": "m.audio", "body": "song.ogg", "url": MXC_A }));
        assert_eq!(message_summary(&audio.msgtype).text, "song.ogg");
    }

    #[test]
    fn a_gallery_caption_is_the_body_and_keeps_its_html() {
        let mut wire = sable_gallery(vec![
            sable_plain_image_item("before.png", MXC_A, 10, 10),
            sable_plain_image_item("after.png", MXC_B, 10, 10),
        ]);
        wire["body"] = "left is **0.9.8**".into();
        wire["format"] = "org.matrix.custom.html".into();
        wire["formatted_body"] = "left is <strong>0.9.8</strong>".into();
        let wire = content(wire);
        let mut out = json!({});
        fill_message_media(&mut out, &wire.msgtype, "$c");
        assert_eq!(out["body"], "left is **0.9.8**");
        assert_eq!(out["formatted_body"], "left is <strong>0.9.8</strong>");
        let summary = message_summary(&wire.msgtype);
        assert_eq!((summary.kind, summary.count), ("image", 2));
        assert_eq!(summary.text, "left is **0.9.8**");
    }

    #[test]
    fn only_the_exact_generated_list_is_dropped_as_a_caption() {
        let mut wire = sable_gallery(vec![sable_plain_image_item("a.png", MXC_A, 1, 1)]);
        wire["body"] = "[a.png: see the diff]".into();
        let gallery = parse_gallery(&content(wire).msgtype).expect("a gallery");
        assert_eq!(gallery.caption, "[a.png: see the diff]");
    }

    #[test]
    fn a_gallery_summarises_as_its_kind_and_count() {
        let images = content(sable_gallery(vec![
            sable_plain_image_item("a.png", MXC_A, 1, 1),
            sable_plain_image_item("b.png", MXC_B, 1, 1),
        ]));
        let summary = message_summary(&images.msgtype);
        assert_eq!((summary.kind, summary.count, summary.text.as_str()), ("image", 2, ""));

        let mut file_item = sable_plain_image_item("notes.pdf", MXC_B, 1, 1);
        file_item["itemtype"] = "m.file".into();
        file_item["info"] = json!({ "mimetype": "application/pdf", "size": 10 });
        let mixed = content(sable_gallery(vec![
            sable_plain_image_item("a.png", MXC_A, 1, 1),
            file_item,
        ]));
        let summary = message_summary(&mixed.msgtype);
        assert_eq!((summary.kind, summary.count), ("file", 2));
    }

    #[test]
    fn foreign_items_are_skipped_and_the_array_is_bounded() {
        let mut text_item = sable_plain_image_item("x", MXC_A, 1, 1);
        text_item["itemtype"] = "m.text".into();
        let mut odd_item = sable_plain_image_item("y", MXC_A, 1, 1);
        odd_item["itemtype"] = "com.example.hologram".into();
        let wire = content(json!({
            "msgtype": "dm.filament.gallery",
            "body": "",
            "itemtypes": [text_item, odd_item, sable_plain_image_item("ok.png", MXC_B, 1, 1)],
        }));
        let gallery = parse_gallery(&wire.msgtype).expect("a gallery");
        assert_eq!(gallery.items.len(), 1);
        let mut out = json!({});
        let sources = fill_message_media(&mut out, &wire.msgtype, "$one");
        assert_eq!(out["media_filename"], "ok.png");
        assert!(out.get("gallery_items").is_none());
        assert_eq!(sources.len(), 1);

        let many: Vec<Value> = (0..GALLERY_ITEM_CAP + 10)
            .map(|i| sable_plain_image_item(&format!("{i}.png"), MXC_A, 1, 1))
            .collect();
        let wire = content(json!({ "msgtype": "dm.filament.gallery", "body": "", "itemtypes": many }));
        assert_eq!(parse_gallery(&wire.msgtype).unwrap().items.len(), GALLERY_ITEM_CAP);
    }

    #[test]
    fn an_empty_body_image_takes_its_name_from_filename() {
        let mut wire = sable_plain_image_item("comparison.png", MXC_A, 800, 600);
        wire.as_object_mut().unwrap().remove("itemtype");
        wire["msgtype"] = "m.image".into();
        wire["body"] = "".into();
        let wire = content(wire);
        let mut out = json!({});
        let sources = fill_message_media(&mut out, &wire.msgtype, "$single");
        assert_eq!(out["msgtype"], "image");
        assert_eq!(out["body"], "");
        assert_eq!(out["media_filename"], "comparison.png");
        assert_eq!(sources.len(), 1);
        assert_eq!(sources[0].0, "$single");
        let summary = message_summary(&wire.msgtype);
        assert_eq!((summary.kind, summary.text.as_str()), ("image", "comparison.png"));
    }

    fn stored(name: &str) -> StoredMedia {
        StoredMedia {
            source: MediaSource::Plain(format!("mxc://sable.example/{name}").as_str().into()),
            thumbnail: None,
            filename: name.to_owned(),
            mimetype: None,
            declared_size: None,
        }
    }

    #[test]
    fn a_full_media_registry_still_takes_a_new_rows_key() {
        let registry = TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new())));
        let galleries = MEDIA_SOURCE_CAP / GALLERY_ITEM_CAP + 8;
        for g in 0..galleries {
            let row = format!("$gallery{g}");
            registry.remember_media("!media:localhost", row.clone(), stored(&row));
            for i in 1..GALLERY_ITEM_CAP {
                registry.remember_media(
                    "!media:localhost",
                    gallery_item_key(&row, i),
                    stored(&row),
                );
            }
        }
        registry.remember_media("!media:localhost", "$new".to_owned(), stored("new"));
        assert!(registry.media_source("$new", false).is_some());
        let last = format!("$gallery{}", galleries - 1);
        assert!(registry.media_source(&last, false).is_some());
        assert!(registry.media_source("$gallery0", false).is_none());
    }

    #[test]
    fn the_media_registry_evicts_the_least_recently_used_key() {
        let mut registry = MediaRegistry::with_cap(3);
        for key in ["a", "b", "c"] {
            registry.insert(key.to_owned(), stored(key));
        }
        assert!(registry.get("a").is_some());
        registry.insert("d".to_owned(), stored("d"));
        assert!(registry.contains("a") && registry.contains("d"));
        assert!(!registry.contains("b"), "b was the least recently used");
        registry.insert("c".to_owned(), stored("c"));
        registry.insert("e".to_owned(), stored("e"));
        assert!(!registry.contains("a") && registry.contains("c"));
        assert_eq!(registry.len(), 3);
    }

    #[test]
    fn the_media_registry_stays_bounded_under_repeated_touches() {
        let mut registry = MediaRegistry::with_cap(4);
        for round in 0..1000 {
            registry.insert(format!("k{}", round % 7), stored("x"));
            let _ = registry.get("k0");
            let _ = registry.get("k3");
            assert!(registry.len() <= 4);
            assert!(registry.order.len() <= 4 * 4 + 1, "{}", registry.order.len());
        }
        assert!(registry.contains("k0") && registry.contains("k3"));
    }

    fn media_at(mxc: &str) -> StoredMedia {
        StoredMedia {
            source: MediaSource::Plain(mxc.into()),
            thumbnail: None,
            filename: "x".to_owned(),
            mimetype: None,
            declared_size: None,
        }
    }

    #[test]
    fn event_media_release_drops_only_owned_lookup_keys() {
        let registry = TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new())));
        let uri = "mxc://sable.example/shared";
        for key in ["$a", "$a#item1", "$a#edit:$edit", "$ab", "$b"] {
            registry.remember_media("!media:localhost", key.to_owned(), media_at(uri));
            registry.mark_media_from_encrypted_room(key);
        }
        assert_eq!(registry.release_event_media("$a").unwrap(), 3);
        assert_eq!(registry.release_event_media("$a").unwrap(), 0);
        for key in ["$a", "$a#item1", "$a#edit:$edit"] {
            assert!(registry.media_source(key, false).is_none());
            assert!(!registry.encrypted_room_media.lock().unwrap().private.contains(key));
        }
        for key in ["$ab", "$b"] {
            assert!(registry.media_source(key, false).is_some());
            assert!(registry.encrypted_room_media.lock().unwrap().private.contains(key));
        }
    }
    #[test]
    fn event_media_release_by_edit_id_drops_the_root_edit_key() {
        let registry = TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new())));
        let uri = "mxc://sable.example/shared-edit";
        for key in ["$root", "$root#item1", "$root#edit:$edit", "$ab"] {
            registry.remember_media("!media:localhost", key.to_owned(), media_at(uri));
        }
        assert_eq!(registry.release_event_media("$edit").unwrap(), 1);
        assert!(registry.media_source("$root#edit:$edit", false).is_none());
        for key in ["$root", "$root#item1", "$ab"] {
            assert!(registry.media_source(key, false).is_some());
        }
    }
    #[test]
    fn event_media_release_keeps_export_lookup_keys() {
        let registry = TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new())));
        let uri = "mxc://sable.example/exported";
        registry.remember_media("!media:localhost", "$a".to_owned(), media_at(uri));
        assert!(registry.remember_export_media("export:1".to_owned(), media_at(uri), false));
        assert_eq!(registry.release_event_media("$a").unwrap(), 1);
        assert!(registry.export_media.lock().unwrap().contains_key("export:1"));
    }

    fn with_event_media_store(
        label: &str,
        test: impl FnOnce(&crate::RustClient, &matrix_sdk::Client),
    ) {
        use matrix_sdk::test_utils::mocks::MatrixMockServer;

        let dir = std::env::temp_dir()
            .join(format!("lightning-event-media-{label}-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let bridge = crate::RustClient::new(dir.clone()).unwrap();
        let (server, client) = bridge.runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = server.client_builder()
                .on_builder(|builder| builder.sqlite_store(&dir, None))
                .build().await;
            (server, client)
        });
        *bridge.client.lock().unwrap() = Some(client.clone());
        test(&bridge, &client);
        // The store close spawns tasks, so both clients drop inside the runtime.
        bridge.runtime.block_on(async {
            drop(client);
            *bridge.client.lock().unwrap() = None;
            drop(server);
        });
        drop(bridge);
        let _ = std::fs::remove_dir_all(&dir);
    }

    fn release_via_ffi(bridge: &crate::RustClient, event: &str) -> Value {
        use std::ffi::{CStr, CString};

        let room = CString::new("!media:sable.example").unwrap();
        let event = CString::new(event).unwrap();
        let ptr = unsafe {
            crate::mx_rust_forget_event_media(
                (bridge as *const crate::RustClient).cast_mut().cast(),
                room.as_ptr(), event.as_ptr(),
            )
        };
        assert!(!ptr.is_null());
        let result = unsafe { CStr::from_ptr(ptr) }.to_str().unwrap().to_owned();
        unsafe { crate::mx_rust_free_cstring(ptr) };
        serde_json::from_str(&result).unwrap()
    }

    fn media_request(uri: &str) -> matrix_sdk::media::MediaRequestParameters {
        use matrix_sdk::media::{MediaFormat, MediaRequestParameters};
        MediaRequestParameters {
            source: MediaSource::Plain(uri.into()),
            format: MediaFormat::File,
        }
    }

    fn seed_media(
        bridge: &crate::RustClient, client: &matrix_sdk::Client, uri: &str, pinned: bool,
    ) {
        use matrix_sdk_base::media::store::IgnoreMediaRetentionPolicy;
        let pin = if pinned { IgnoreMediaRetentionPolicy::Yes }
                  else { IgnoreMediaRetentionPolicy::No };
        bridge.runtime.block_on(async {
            let store = client.media_store().lock().await.unwrap();
            store.add_media_content(&media_request(uri), b"attachment".to_vec(), pin)
                .await.unwrap();
        });
    }

    fn assert_media_retained(bridge: &crate::RustClient, client: &matrix_sdk::Client, uri: &str) {
        bridge.runtime.block_on(async {
            let store = client.media_store().lock().await.unwrap();
            assert_eq!(store.get_media_content(&media_request(uri)).await.unwrap(),
                       Some(b"attachment".to_vec()));
        });
    }

    #[test]
    fn event_media_unprojected_live_owner_keeps_sdk_bytes() {
        use matrix_sdk::ruma::{
            api::client::sync::sync_events::msc4186 as v5, event_id, room_id, serde::Raw,
        };
        use matrix_sdk_base::RequestedRequiredStates;

        with_event_media_store("unprojected", |bridge, client| {
            let uri = "mxc://sable.example/shared";
            seed_media(bridge, client, uri, false);
            bridge.runtime.block_on(async {
                client.event_cache().expect("event cache");
                let room = room_id!("!media:sable.example");
                let mut response = v5::Response::new("pos-1".to_owned());
                let mut entry = v5::response::Room::default();
                entry.timeline = vec![Raw::from_json_string(json!({
                    "type": "m.room.message", "event_id": "$outside",
                    "sender": "@bob:sable.example", "origin_server_ts": 1,
                    "content": { "msgtype": "m.image", "body": "x.png", "url": uri }
                }).to_string()).unwrap()];
                response.rooms.insert(room.to_owned(), entry);
                client.process_sliding_sync_test_helper(&response, &RequestedRequiredStates::default())
                    .await.unwrap();
                let room = client.get_room(room).unwrap();
                let (cache, _handles) = crate::sdk_room_cache(&room).await.unwrap();
                assert!(cache.find_event(event_id!("$outside")).await.unwrap().is_some());
            });
            bridge.timelines.remember_media("!media:sable.example", "$a".to_owned(), media_at(uri));
            assert!(bridge.timelines.media_source("$outside", false).is_none());
            let report = release_via_ffi(bridge, "$a");
            assert_eq!(report, json!({ "keys": 1, "queued": 0 }));
            assert!(bridge.timelines.media_source("$a", false).is_none());
            assert_media_retained(bridge, client, uri);
        });
    }

    #[test]
    fn event_media_aged_out_live_owner_keeps_sdk_bytes() {
        with_event_media_store("aged-out", |bridge, client| {
            let uri = "mxc://sable.example/aged";
            seed_media(bridge, client, uri, false);
            *bridge.timelines.media_sources.lock().unwrap() = MediaRegistry::with_cap(1);
            bridge.timelines.remember_media("!media:sable.example", "$outside".to_owned(), media_at(uri));
            bridge.timelines.remember_media("!media:sable.example", "$a".to_owned(), media_at(uri));
            assert!(bridge.timelines.media_source("$outside", false).is_none());
            assert_eq!(release_via_ffi(bridge, "$a"), json!({ "keys": 1, "queued": 0 }));
            assert_media_retained(bridge, client, uri);
        });
    }

    #[test]
    fn event_media_pinned_store_entry_is_not_evicted() {
        with_event_media_store("pinned", |bridge, client| {
            for (event, uri) in [("$remote", "mxc://sable.example/pinned"),
                                 ("$local", "mxc://send-queue.localhost/txn1")] {
                seed_media(bridge, client, uri, true);
                bridge.timelines.remember_media("!media:sable.example", event.to_owned(), media_at(uri));
                assert_eq!(release_via_ffi(bridge, event), json!({ "keys": 1, "queued": 0 }));
                assert!(bridge.timelines.media_source(event, false).is_none());
                assert_media_retained(bridge, client, uri);
            }
        });
    }

    #[test]
    fn event_media_repeated_release_after_new_owner_keeps_sdk_bytes() {
        with_event_media_store("retry", |bridge, client| {
            let uri = "mxc://sable.example/retry";
            seed_media(bridge, client, uri, false);
            bridge.timelines.remember_media("!media:sable.example", "$a".to_owned(), media_at(uri));
            let first = release_via_ffi(bridge, "$a");
            bridge.timelines.remember_media("!media:sable.example", "$b".to_owned(), media_at(uri));
            let retried = release_via_ffi(bridge, "$a");
            assert_eq!(first, json!({ "keys": 1, "queued": 0 }));
            assert_eq!(retried, json!({ "keys": 0, "queued": 0 }));
            assert!(bridge.timelines.media_source("$b", false).is_some());
            assert_media_retained(bridge, client, uri);
        });
    }
    #[test]
    fn event_media_release_keeps_sdk_bytes_for_shared_and_unshared_uri() {
        with_event_media_store("keys-only", |bridge, client| {
            let uri = "mxc://sable.example/keys-only";
            seed_media(bridge, client, uri, false);
            bridge.timelines.remember_media("!media:localhost", "$a".to_owned(), media_at(uri));
            bridge.timelines.remember_media("!media:localhost", "$b".to_owned(), media_at(uri));
            assert_eq!(release_via_ffi(bridge, "$a"), json!({ "keys": 1, "queued": 0 }));
            assert!(bridge.timelines.media_source("$a", false).is_none());
            assert!(bridge.timelines.media_source("$b", false).is_some());
            assert_media_retained(bridge, client, uri);
            assert_eq!(release_via_ffi(bridge, "$b"), json!({ "keys": 1, "queued": 0 }));
            assert!(bridge.timelines.media_source("$b", false).is_none());
            assert_media_retained(bridge, client, uri);
        });
    }

    #[test]
    fn a_captioned_image_keeps_caption_and_name_apart() {
        let wire = content(json!({
            "msgtype": "m.image",
            "body": "look at this",
            "filename": "cat.png",
            "info": { "mimetype": "image/png" },
            "url": MXC_A,
        }));
        let mut out = json!({});
        fill_message_media(&mut out, &wire.msgtype, "$cap");
        assert_eq!(out["body"], "look at this");
        assert_eq!(out["media_filename"], "cat.png");
    }
}

#[cfg(test)]
mod preview_text_tests {
    use super::{html_preview_text, message_preview_text};
    use matrix_sdk::ruma::events::room::message::{MessageType, TextMessageEventContent};

    #[test]
    fn a_spoiler_is_masked_and_markdown_is_shown_rendered() {
        assert_eq!(
            html_preview_text("Spoiler first: <span data-mx-spoiler=\"\">hidden-word</span> then visible tail"),
            "Spoiler first: \u{2588}\u{2588}\u{2588} then visible tail"
        );
        assert_eq!(
            html_preview_text(
                "<mx-reply><blockquote>quoted</blockquote></mx-reply><p><strong>Bold</strong> and \
                 <code>code</code>:</p><ul><li>one</li><li>two &amp; <span data-mx-spoiler>\
                 a <span>nested</span> secret</span> end</li></ul>"
            ),
            "Bold and code:\none\ntwo & \u{2588}\u{2588}\u{2588} end"
        );
        assert_eq!(
            html_preview_text("a <SPAN DATA-MX-SPOILER/>hidden</span> b"),
            "a \u{2588}\u{2588}\u{2588} b"
        );
        let markdown = MessageType::Text(TextMessageEventContent::markdown("**Bold** and `code`"));
        assert_eq!(message_preview_text(&markdown), "Bold and code");
        let plain = MessageType::Text(TextMessageEventContent::plain("**not markdown**"));
        assert_eq!(message_preview_text(&plain), "**not markdown**");
    }
}

#[cfg(test)]
mod reply_fallback_tests {
    use super::strip_reply_fallback as strip;

    #[test]
    fn single_line_quote() {
        assert_eq!(strip("> <@a:b.c> You know\n\nyes I do"), "yes I do");
    }

    #[test]
    fn multi_line_quote_and_crlf() {
        assert_eq!(strip("> <@a:b.c> one\n> two\n>\n> three\n\nreply"), "reply");
        assert_eq!(strip("> <@a:b.c> one\r\n> two\r\n\r\nreply"), "reply");
    }

    #[test]
    fn nested_fallback() {
        assert_eq!(
            strip("> <@a:b.c> > <@d:e.f> older\n> \n> newer\n\nreply"),
            "reply"
        );
        assert_eq!(strip("> <@a:b.c> > <@d:e.f> older\n> newer\n\nreply"), "reply");
    }

    #[test]
    fn emote_fallback() {
        assert_eq!(strip("> * <@a:b.c> waves\n\nok"), "ok");
    }

    #[test]
    fn a_legit_quote_without_a_blank_line_is_kept() {
        for b in [
            "> <@a:b.c> quoting a person\nand my reply with no separator",
            "> <@a:b.c> only a quote",
            "> just a markdown quote\n\ntext",
            "> not a mention <@a:b.c>\n\ntext",
            "plain\n\n> <@a:b.c> later quote\n\nx",
        ] {
            assert_eq!(strip(b), b);
        }
    }

    #[test]
    fn nothing_after_the_fallback_is_empty() {
        assert_eq!(strip("> <@a:b.c> q\n\n"), "");
    }
}

#[cfg(test)]
mod thread_utd_tests {
    use super::{
        cleartext_thread_root, event_item_to_json, is_thread_reply_fallback, lightning_event_filter,
        TimelineRegistry,
    };
    use matrix_sdk::ruma::api::client::sync::sync_events::msc4186 as v5;
    use matrix_sdk::ruma::events::AnySyncTimelineEvent;
    use matrix_sdk::ruma::{event_id, room_id};
    use matrix_sdk::ruma::serde::Raw;
    use matrix_sdk::test_utils::mocks::MatrixMockServer;
    use matrix_sdk_base::RequestedRequiredStates;
    use matrix_sdk_ui::timeline::{TimelineBuilder, TimelineFocus};
    use serde_json::{json, Value};
    use std::collections::{HashMap, VecDeque};
    use std::sync::{Arc, Mutex};
    use std::time::{Duration, Instant};

    const ROOT: &str = "$threadroot:morpheus.localhost";
    const REPLY: &str = "$JbFHtZpEJiH8uaajZjPLz0QUZc1xtBR9rPGBOjF6WFM";

    fn encrypted(relates_to: Option<Value>) -> Value {
        let mut content = json!({
            "algorithm": "m.megolm.v1.aes-sha2",
            "ciphertext": "AwgAEpABhetEzzZzyYrxtEVUtlJnZtJcURBlQUQJ9irVeklCTs06LwgTMQj61PMUS4Vy\
                           YOX+PD67+hhU40/8olOww+Ud0m2afjMjC3wFX+4fFfSkoWPVHEmRVucfcdSF1RSB4EmK\
                           PIP4eo1X6x8kCIMewBvxl2sI9j4VNvDvAN7M3zkLJfFLOFHbBviI4FN7hSFHFeM739Zg\
                           iwxEs3hIkUXEiAfrobzaMEM/zY7SDrTdyffZndgJo7CZOVhoV6vuaOhmAy4X2t4UnbuV\
                           JGJjKfV57NAhp8W+9oT7ugwO",
            "device_id": "KIUVQQSDTM",
            "sender_key": "LvryVyoCjdONdBCi2vvoSbI34yTOx7YrCFACUEKoXnc",
            "session_id": "64H7XKokIx0ASkYDHZKlT5zd/Zccz/cQspPNdvnNULA"
        });
        if let Some(relation) = relates_to {
            content["m.relates_to"] = relation;
        }
        json!({
            "event_id": REPLY,
            "origin_server_ts": 1698579035927u64,
            "sender": "@example2:morpheus.localhost",
            "type": "m.room.encrypted",
            "content": content,
        })
    }

    fn thread_relation(root: &str) -> Value {
        json!({
            "rel_type": "m.thread",
            "event_id": root,
            "is_falling_back": true,
            "m.in_reply_to": { "event_id": root },
        })
    }

    fn raw(value: Value) -> Raw<AnySyncTimelineEvent> {
        Raw::from_json_string(value.to_string()).unwrap()
    }

    #[test]
    fn only_a_falling_back_thread_relation_is_a_fallback_quote() {
        let mut plain = encrypted(Some(thread_relation(ROOT)));
        assert!(is_thread_reply_fallback(&raw(plain.clone())));
        plain["type"] = json!("m.room.message");
        assert!(is_thread_reply_fallback(&raw(plain)));
        let explicit = json!({
            "rel_type": "m.thread",
            "event_id": ROOT,
            "is_falling_back": false,
            "m.in_reply_to": { "event_id": "$chosen:example.org" },
        });
        assert!(!is_thread_reply_fallback(&raw(encrypted(Some(explicit)))));
        let absent = json!({
            "rel_type": "m.thread",
            "event_id": ROOT,
            "m.in_reply_to": { "event_id": "$chosen:example.org" },
        });
        assert!(!is_thread_reply_fallback(&raw(encrypted(Some(absent)))));
        let reply = json!({ "m.in_reply_to": { "event_id": ROOT } });
        assert!(!is_thread_reply_fallback(&raw(encrypted(Some(reply)))));
        assert!(!is_thread_reply_fallback(&raw(encrypted(None))));
    }

    #[test]
    fn only_a_cleartext_thread_relation_names_a_root() {
        assert_eq!(
            cleartext_thread_root(&raw(encrypted(Some(thread_relation(ROOT))))).as_deref(),
            Some(ROOT)
        );
        let reply = json!({ "m.in_reply_to": { "event_id": ROOT } });
        assert_eq!(cleartext_thread_root(&raw(encrypted(Some(reply)))), None);
        assert_eq!(cleartext_thread_root(&raw(encrypted(None))), None);
        assert_eq!(
            cleartext_thread_root(&raw(encrypted(Some(thread_relation("not-an-id"))))),
            None
        );
        let mut plain = encrypted(Some(thread_relation(ROOT)));
        plain["type"] = json!("m.room.message");
        assert_eq!(cleartext_thread_root(&raw(plain)), None);
    }

    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn an_undecryptable_thread_reply_in_the_room_timeline_names_its_thread() {
        let server = MatrixMockServer::new().await;
        let client = server
            .client_builder()
            .on_builder(|builder| builder.with_encryption_settings(crate::encryption_settings()))
            .build()
            .await;
        client.encryption().wait_for_e2ee_initialization_tasks().await;

        let room = room_id!("!DovneieKSTkdHKpIXy:morpheus.localhost");
        let mut response = v5::Response::new("pos-1".to_owned());
        let mut entry = v5::response::Room::default();
        entry.required_state = vec![Raw::from_json_string(
            json!({
                "type": "m.room.encryption", "state_key": "",
                "event_id": "$encryption", "origin_server_ts": 1698579035000u64,
                "sender": "@example2:morpheus.localhost",
                "content": { "algorithm": "m.megolm.v1.aes-sha2" }
            })
            .to_string(),
        )
        .unwrap()];
        entry.timeline = vec![Raw::from_json_string(
            encrypted(Some(thread_relation(ROOT))).to_string(),
        )
        .unwrap()];
        response.rooms.insert(room.to_owned(), entry);
        client
            .process_sliding_sync_test_helper(&response, &RequestedRequiredStates::default())
            .await
            .expect("sync processed");

        let room = client.get_room(room).expect("room known");
        // The live timeline below (threaded events shown) surfaces it through the cleartext fallback.
        let timeline = TimelineBuilder::new(&room)
            .event_filter(lightning_event_filter)
            .with_focus(TimelineFocus::Thread {
                thread_id: matrix_sdk::ruma::EventId::parse(ROOT).unwrap(),
            })
            .build()
            .await
            .expect("timeline");

        let deadline = Instant::now() + Duration::from_secs(10);
        let utd = loop {
            let found = timeline.items().await.iter().find_map(|item| {
                item.as_event()
                    .filter(|event| event.content().is_unable_to_decrypt())
                    .map(|event| (item.unique_id().0.clone(), event.clone()))
            });
            if let Some(found) = found {
                break found;
            }
            assert!(
                Instant::now() < deadline,
                "SDK premise changed: the undecryptable thread reply is not in \
                 the thread timeline; the tag may no longer be needed"
            );
            tokio::time::sleep(Duration::from_millis(50)).await;
        };

        let registry = TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new())));
        let row = event_item_to_json(
            &utd.0, &utd.1, "!room:morpheus.localhost", "@me:morpheus.localhost", &registry,
        );
        assert_eq!(row["undecryptable"], true);
        assert_eq!(row["event_id"], REPLY);
        assert_eq!(
            row["thread_root_id"], ROOT,
            "the thread timeline row must name the thread it belongs to"
        );

        let live = TimelineBuilder::new(&room)
            .event_filter(lightning_event_filter)
            .with_focus(TimelineFocus::Live { hide_threaded_events: false })
            .build()
            .await
            .expect("live timeline");

        let deadline = Instant::now() + Duration::from_secs(10);
        let utd = loop {
            let found = live.items().await.iter().find_map(|item| {
                item.as_event()
                    .filter(|event| event.content().is_unable_to_decrypt())
                    .map(|event| (item.unique_id().0.clone(), event.clone()))
            });
            if let Some(found) = found {
                break found;
            }
            assert!(
                Instant::now() < deadline,
                "SDK premise changed: the undecryptable thread reply is not in \
                 the live timeline with threaded events shown"
            );
            tokio::time::sleep(Duration::from_millis(50)).await;
        };

        let row = event_item_to_json(
            &utd.0, &utd.1, "!room:morpheus.localhost", "@me:morpheus.localhost", &registry,
        );
        assert_eq!(row["undecryptable"], true);
        assert_eq!(row["event_id"], REPLY);
        assert_eq!(
            row["thread_root_id"], ROOT,
            "the live timeline row must name the thread it belongs to"
        );
    }
}

#[cfg(test)]
mod live_tail_tests {
    use super::{thread_latest_reply_unread, LiveTail, RemoteEventItem, TimelineRegistry};
    use crate::push_verdict::{live_append_slots, BacklogMarker, ItemFacts};
    use matrix_sdk_ui::eyeball_im::{Vector, VectorDiff};
    use serde_json::json;
    use std::collections::VecDeque;
    use std::sync::{Arc, Mutex};

    #[derive(Clone, Debug, PartialEq)]
    struct Row {
        id: &'static str,
        remote: bool,
        live: bool,
        thread: Option<(&'static str, &'static str, u64, bool)>,
    }
    impl RemoteEventItem for Row {
        fn is_remote_event(&self) -> bool {
            self.remote
        }
    }
    fn remote(id: &'static str) -> Row {
        Row { id, remote: true, live: true, thread: None }
    }
    fn local(id: &'static str) -> Row {
        Row { id, remote: false, live: true, thread: None }
    }
    fn thread_root(root: &'static str, latest: &'static str, ts: u64) -> Row {
        Row {
            id: root,
            remote: true,
            live: true,
            thread: Some((root, latest, ts, false)),
        }
    }
    fn tail(rows: &[Row]) -> LiveTail<Row> {
        LiveTail::new(rows.iter().cloned().collect::<Vector<_>>())
    }
    fn facts(row: &Row) -> Option<ItemFacts> {
        row.remote.then(|| ItemFacts {
            event_id: row.id.to_owned(),
            timestamp_ms: 2_000,
            age_ms: None,
        })
    }

    #[test]
    fn only_a_set_that_decrypts_the_same_event_is_a_late_decryption() {
        let utd = |row: &Row| !row.live;
        let id = |row: &Row| row.remote.then(|| row.id.to_owned());
        let cipher = Row { id: "$e", remote: true, live: false, thread: None };
        let mirror = tail(&[remote("$a"), cipher.clone()]);
        let decrypt = VectorDiff::Set { index: 1, value: remote("$e") };
        assert!(mirror.decrypts_in_place(&decrypt, utd, id));
        let other = VectorDiff::Set { index: 1, value: remote("$f") };
        assert!(!mirror.decrypts_in_place(&other, utd, id));
        let still = VectorDiff::Set { index: 1, value: cipher.clone() };
        assert!(!mirror.decrypts_in_place(&still, utd, id));
        let readable = VectorDiff::Set { index: 0, value: remote("$a") };
        assert!(!mirror.decrypts_in_place(&readable, utd, id));
        let push = VectorDiff::PushBack { value: remote("$e") };
        assert!(!mirror.decrypts_in_place(&push, utd, id));
        let far = VectorDiff::Set { index: 9, value: remote("$e") };
        assert!(!mirror.decrypts_in_place(&far, utd, id));
    }

    #[test]
    fn an_insert_above_a_failed_echo_is_judged_as_a_live_append() {
        let mut mirror = tail(&[remote("$a"), remote("$b"), local("echo")]);
        let insert = VectorDiff::Insert { index: 2, value: remote("$new") };
        let mut payload = json!({ "op": "insert", "index": 2, "item": { "event_id": "$new" } });

        assert!(live_append_slots(&insert, &mut payload).is_empty());

        let judged = mirror
            .classify_and_apply(&insert, |row| row.live)
            .expect("an arrival above the echo region is a live append");
        assert_eq!(judged, VectorDiff::PushBack { value: remote("$new") });
        let slots = live_append_slots(&judged, &mut payload);
        assert_eq!(slots.len(), 1, "the verdict slot is the insert's own `item`");
        assert_eq!(slots[0].0.id, "$new");

        let at = |ms| crate::syncnotify::Now { wall_ms: ms, mono_ms: ms };
        let mut backlog = BacklogMarker::new(at(1_000), std::iter::empty());
        backlog.begin_batch();
        backlog.mark(&judged, &mut payload, at(3_000), facts);
        assert!(payload["item"].get("backlog").is_none());
        let mut again = json!({ "op": "insert", "index": 3, "item": { "event_id": "$new" } });
        backlog.mark(&judged, &mut again, at(3_000), facts);
        assert_eq!(again["item"]["backlog"], json!(true));

        let next = VectorDiff::Insert { index: 3, value: remote("$next") };
        assert!(mirror.classify_and_apply(&next, |row| row.live).is_some());
    }

    #[test]
    fn a_virtual_item_below_the_slot_does_not_hide_an_arrival() {
        let mut mirror =
            tail(&[remote("$a"), Row {
                id: "read-marker", remote: false, live: false, thread: None,
            }]);
        let insert = VectorDiff::Insert { index: 1, value: remote("$new") };
        assert!(mirror.classify_and_apply(&insert, |row| row.live).is_some());
    }

    #[test]
    fn history_and_echoes_are_not_live_appends() {
        let mut mirror = tail(&[remote("$a"), remote("$b"), local("echo")]);
        let middle = VectorDiff::Insert { index: 1, value: remote("$old") };
        assert!(mirror.classify_and_apply(&middle, |row| row.live).is_none());
        let echo = VectorDiff::Insert { index: 4, value: local("echo2") };
        assert!(mirror.classify_and_apply(&echo, |row| row.live).is_none());
        let push = VectorDiff::PushBack { value: remote("$c") };
        assert!(mirror.classify_and_apply(&push, |row| row.live).is_none());
    }

    #[test]
    fn with_no_remote_event_above_it_only_an_event_from_after_the_open_counts() {
        let mut mirror = tail(&[local("echo")]);
        let old = Row { id: "$old", remote: true, live: false, thread: None };
        assert!(mirror
            .classify_and_apply(&VectorDiff::Insert { index: 0, value: old }, |row| row.live)
            .is_none());
        let mut mirror = tail(&[local("echo")]);
        let new = VectorDiff::Insert { index: 0, value: remote("$new") };
        assert!(mirror.classify_and_apply(&new, |row| row.live).is_some());
    }

    #[test]
    fn a_diff_the_mirror_cannot_apply_stops_classification_without_panicking() {
        let mut mirror = tail(&[remote("$a"), local("echo")]);
        assert!(mirror
            .classify_and_apply(&VectorDiff::Remove { index: 9 }, |row| row.live)
            .is_none());
        let insert = VectorDiff::Insert { index: 1, value: remote("$new") };
        assert!(mirror.classify_and_apply(&insert, |row| row.live).is_none());
        let reset = VectorDiff::Reset { values: Vector::new() };
        assert!(mirror.classify_and_apply(&reset, |row| row.live).is_none());
    }

    #[test]
    fn a_receipt_repaint_uses_delivered_order_across_a_pending_prepend() {
        let room = "!room:example.org";
        let mut mirror = tail(&[thread_root("$root", "$reply", 2_000), remote("$old")]);
        let registry =
            TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new())));

        let (_, latest, ts, sent) = mirror.items().unwrap()[0].thread.unwrap();
        assert!(
            thread_latest_reply_unread(
                sent,
                registry.thread_read_covers(room, "$root", latest),
                ts,
                None,
            ),
            "the thread starts unread"
        );

        registry.set_thread_read_targets(room, "$root", vec!["$reply".to_owned()]);
        let repaints = mirror.rows_where(|row| row.thread.is_some());
        assert_eq!(repaints.len(), 1);
        // The SDK timeline already prepended a row that Qt has not received, so
        // its index would be 1; the delivered mirror still has the root at 0.
        assert_eq!(repaints[0].0, 0, "the repaint must target the delivered row");
        assert_eq!(repaints[0].1.id, "$root");

        let (_, latest, ts, sent) = repaints[0].1.thread.unwrap();
        assert!(
            !thread_latest_reply_unread(
                sent,
                registry.thread_read_covers(room, "$root", latest),
                ts,
                None,
            ),
            "the new thread receipt must clear the unread state"
        );

        // Both updates were ready together; the receipt repaint is delivered
        // before the prepend, and the prepend shifts every row behind it.
        let repaint = VectorDiff::Set { index: 0, value: repaints[0].1.clone() };
        assert!(mirror.classify_and_apply(&repaint, |row| row.live).is_none());
        let prepend = VectorDiff::Insert { index: 0, value: remote("$new") };
        assert!(mirror.classify_and_apply(&prepend, |row| row.live).is_none());
        let ids: Vec<&str> = mirror.items().unwrap().iter().map(|row| row.id).collect();
        assert_eq!(ids, ["$new", "$root", "$old"]);
    }
}

#[cfg(test)]
mod thread_read_tests {
    use super::{
        cover_flips, thread_latest_reply_read, thread_receipt_type, ActiveThread,
        ActiveTimeline, TimelineRegistry,
    };
    use matrix_sdk::ruma::api::client::receipt::create_receipt::v3::ReceiptType;
    use std::collections::VecDeque;
    use std::sync::{
        atomic::{AtomicBool, AtomicU64, Ordering},
        Arc, Mutex,
    };

    #[test]
    fn an_unthreaded_receipt_at_or_after_the_latest_reply_reads_the_thread() {
        let reply_ts = 1_000;
        assert!(!thread_latest_reply_read(false, false, reply_ts, None));
        assert!(thread_latest_reply_read(false, false, reply_ts, Some(1_000)));
        assert!(thread_latest_reply_read(false, false, reply_ts, Some(5_000)));
        assert!(!thread_latest_reply_read(false, false, reply_ts, Some(999)));
        assert!(thread_latest_reply_read(true, false, reply_ts, None));
        assert!(thread_latest_reply_read(false, true, reply_ts, Some(1)));
    }

    #[test]
    fn a_cover_change_repaints_only_the_threads_it_crosses() {
        assert!(cover_flips(None, Some(2_000), 1_500));
        assert!(!cover_flips(None, Some(2_000), 2_500));
        assert!(!cover_flips(Some(2_000), Some(3_000), 1_500));
        assert!(cover_flips(Some(2_000), Some(3_000), 2_500));
    }

    #[test]
    fn the_cover_belongs_to_one_room() {
        let registry = TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new())));
        assert_eq!(registry.unthreaded_read_cover_ms("!a:x"), None);
        assert_eq!(registry.set_unthreaded_read_cover("!a:x", Some(7)), None);
        assert_eq!(registry.unthreaded_read_cover_ms("!a:x"), Some(7));
        assert_eq!(registry.unthreaded_read_cover_ms("!b:x"), None);
        assert_eq!(registry.set_unthreaded_read_cover("!a:x", Some(9)), Some(7));
        assert_eq!(registry.set_unthreaded_read_cover("!b:x", None), None);
        assert_eq!(registry.unthreaded_read_cover_ms("!a:x"), Some(9));
        assert_eq!(registry.unthreaded_read_cover_ms("!b:x"), None);
    }

    #[tokio::test]
    async fn a_delayed_receipt_cannot_publish_into_a_replaced_view() {
        use std::sync::atomic::{AtomicBool, Ordering};
        use tokio::sync::oneshot;

        let registry = Arc::new(TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new()))));
        let current = Arc::new(AtomicBool::new(true));
        let room = "!a:x";
        let root = matrix_sdk::ruma::EventId::parse("$root:x").unwrap();
        registry.set_thread_read_targets(room, root.as_str(), vec!["$old:x".to_owned()]);

        let (loaded_tx, loaded_rx) = oneshot::channel();
        let (release_tx, release_rx) = oneshot::channel();
        let task = {
            let registry = Arc::clone(&registry);
            let current = Arc::clone(&current);
            let task_root = root.clone();
            tokio::spawn(async move {
                let mut loaded_tx = Some(loaded_tx);
                let mut release_rx = Some(release_rx);
                super::publish_thread_read_targets(
                    room,
                    vec![task_root],
                    &registry,
                    move || current.load(Ordering::SeqCst),
                    move |_| {
                        let loaded_tx = loaded_tx.take();
                        let release_rx = release_rx.take();
                        async move {
                            let _ = loaded_tx.unwrap().send(());
                            let _ = release_rx.unwrap().await;
                            vec!["$new:x".to_owned()]
                        }
                    },
                )
                .await
            })
        };

        loaded_rx.await.unwrap();
        registry.advance_lifecycle();
        current.store(false, Ordering::SeqCst);
        release_tx.send(()).unwrap();

        assert!(!task.await.unwrap(), "a stale receipt was published");
        assert!(
            !registry.thread_read_covers(room, root.as_str(), "$old:x"),
            "the lifecycle cleanup must forget the old view's receipts"
        );
        assert!(!registry.thread_read_covers(room, root.as_str(), "$new:x"));
    }

    #[tokio::test]
    async fn a_receipt_completed_after_close_and_reopen_stays_out_of_the_new_views() {
        use tokio::sync::oneshot;

        let registry = Arc::new(TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new()))));
        let lifecycle = registry.lifecycle();
        let room = "!multi:x";
        let root = matrix_sdk::ruma::EventId::parse("$root:x").unwrap();

        registry.views.lock().unwrap().insert(
            room.to_owned(),
            ActiveTimeline {
                hidden_reply_refresh: Vec::new(),
                hidden_reply_notify: Arc::new(tokio::sync::Notify::new()),
                room_id: room.to_owned(),
                room_gen: 1,
                timeline: None,
                task: None,
                pagination_busy: Arc::new(AtomicBool::new(false)),
                reached_start: Arc::new(AtomicBool::new(false)),
            },
        );
        registry.thread_views.lock().unwrap().insert(
            (room.to_owned(), root.to_string()),
            ActiveThread {
                room_id: room.to_owned(),
                root_event_id: root.to_string(),
                thread_gen: 1,
                timeline: None,
                task: None,
                pagination_busy: Arc::new(AtomicBool::new(false)),
                reached_start: Arc::new(AtomicBool::new(false)),
                clear_epoch: Arc::new(AtomicU64::new(0)),
            },
        );
        assert_eq!(
            registry.set_unthreaded_read_cover_current(room, 1, lifecycle, Some(5)),
            Some(None)
        );
        assert!(registry.view_current(room, 1, lifecycle));
        assert!(registry.thread_view_current(room, root.as_str(), 1, lifecycle));

        let (loaded_tx, loaded_rx) = oneshot::channel();
        let (release_tx, release_rx) = oneshot::channel();
        let task = {
            let registry = Arc::clone(&registry);
            let task_root = root.clone();
            tokio::spawn(async move {
                let mut loaded_tx = Some(loaded_tx);
                let mut release_rx = Some(release_rx);
                super::publish_thread_read_targets(
                    room,
                    vec![task_root],
                    &registry,
                    || registry.view_current(room, 1, lifecycle),
                    move |_| {
                        let loaded_tx = loaded_tx.take();
                        let release_rx = release_rx.take();
                        async move {
                            let _ = loaded_tx.unwrap().send(());
                            let _ = release_rx.unwrap().await;
                            vec!["$new:x".to_owned()]
                        }
                    },
                )
                .await
            })
        };

        loaded_rx.await.unwrap();
        registry.close_room_view(None, room);
        assert!(!registry.view_current(room, 1, lifecycle));
        assert!(!registry.thread_view_current(room, root.as_str(), 1, lifecycle));
        assert_eq!(registry.unthreaded_read_cover_ms(room), None);
        registry.views.lock().unwrap().insert(
            room.to_owned(),
            ActiveTimeline {
                hidden_reply_refresh: Vec::new(),
                hidden_reply_notify: Arc::new(tokio::sync::Notify::new()),
                room_id: room.to_owned(),
                room_gen: 2,
                timeline: None,
                task: None,
                pagination_busy: Arc::new(AtomicBool::new(false)),
                reached_start: Arc::new(AtomicBool::new(false)),
            },
        );
        release_tx.send(()).unwrap();

        assert!(!task.await.unwrap(), "a stale receipt reached the reopened room");
        assert!(
            !registry.thread_read_covers(room, root.as_str(), "$new:x"),
            "the stale load must not publish into the new view"
        );
        assert_eq!(registry.unthreaded_read_cover_ms(room), None);
        assert_eq!(
            registry.set_unthreaded_read_cover_current(room, 1, lifecycle, Some(9)),
            None
        );
        assert_eq!(registry.unthreaded_read_cover_ms(room), None);
        assert_eq!(
            registry.set_unthreaded_read_cover_current(room, 2, lifecycle, Some(9)),
            Some(None)
        );
        assert_eq!(registry.unthreaded_read_cover_ms(room), Some(9));
    }

    #[test]
    fn a_thread_receipt_covers_only_the_event_it_names() {
        let registry = TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new())));
        registry.set_thread_read_targets("!a:x", "$root:x", vec!["$reply:x".to_owned()]);
        assert!(registry.thread_read_covers("!a:x", "$root:x", "$reply:x"));
        assert!(!registry.thread_read_covers("!a:x", "$root:x", "$older:x"));
        assert!(!registry.thread_read_covers("!b:x", "$root:x", "$reply:x"));
        assert!(!registry.thread_read_covers("!a:x", "$other:x", "$reply:x"));
        registry.advance_lifecycle();
        assert!(
            !registry.thread_read_covers("!a:x", "$root:x", "$reply:x"),
            "a new lifecycle must forget thread receipt state"
        );
    }

    #[test]
    fn do_not_send_read_receipts_sends_a_private_thread_receipt() {
        assert_eq!(thread_receipt_type(0), ReceiptType::Read);
        assert_eq!(thread_receipt_type(1), ReceiptType::ReadPrivate);
        assert_eq!(thread_receipt_type(2), ReceiptType::ReadPrivate);
    }
}

#[cfg(test)]
mod live_location_tests {
    use super::live_location_body;

    #[test]
    fn a_live_location_without_a_description_has_an_empty_body() {
        assert_eq!(live_location_body(None), "");
        assert_eq!(live_location_body(Some("On my way")), "On my way");
    }
}

#[cfg(test)]
mod thread_auto_subscription_tests {
    use super::{server_supports_thread_subscriptions, thread_root_of_content};
    use matrix_sdk::ruma::api::FeatureFlag;
    use serde_json::json;
    use std::collections::BTreeSet;

    #[tokio::test(flavor = "current_thread")]
    async fn a_watcher_from_a_departed_session_is_never_kept() {
        use super::TimelineRegistry;
        use std::collections::VecDeque;
        use std::sync::{atomic::Ordering, Arc, Mutex};
        let registry = TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new())));
        let lifecycle = registry.lifecycle();
        let pending = || tokio::spawn(std::future::pending::<()>());

        let kept = pending();
        assert!(registry.register_thread_auto_subscription(kept.abort_handle(), lifecycle));
        registry.lifecycle_gen.fetch_add(1, Ordering::SeqCst);
        registry.abort_thread_auto_subscriptions();
        assert!(kept.await.expect_err("aborted").is_cancelled());

        let late = pending();
        assert!(!registry.register_thread_auto_subscription(late.abort_handle(), lifecycle));
        assert!(late.await.expect_err("aborted").is_cancelled());
        assert!(registry.thread_auto_subscriptions.lock().unwrap().is_empty());

        let current = registry.lifecycle();
        let fresh = pending();
        assert!(registry.register_thread_auto_subscription(fresh.abort_handle(), current));
        let stale = pending();
        assert!(!registry.register_thread_auto_subscription(stale.abort_handle(), lifecycle));
        assert_eq!(registry.thread_auto_subscriptions.lock().unwrap().len(), 1);
        assert!(!fresh.is_finished());
        fresh.abort();
    }

    #[test]
    fn only_a_server_that_advertises_msc4306_is_asked() {
        let mut features = BTreeSet::new();
        assert!(!server_supports_thread_subscriptions(&features));
        features.insert(FeatureFlag::from("org.matrix.msc4308"));
        assert!(!server_supports_thread_subscriptions(&features));
        features.insert(FeatureFlag::from("org.matrix.msc4306"));
        assert!(server_supports_thread_subscriptions(&features));
    }

    #[test]
    fn only_a_thread_relation_names_the_thread_it_was_sent_in() {
        let reply = json!({
            "msgtype": "m.text", "body": "hi",
            "m.relates_to": {
                "rel_type": "m.thread", "event_id": "$root",
                "is_falling_back": true,
                "m.in_reply_to": { "event_id": "$root" }
            }
        });
        assert_eq!(thread_root_of_content(&reply), Some("$root"));
        let rich = json!({ "body": "x", "m.relates_to": { "m.in_reply_to": { "event_id": "$a" } } });
        assert_eq!(thread_root_of_content(&rich), None);
        let edit = json!({ "body": "x", "m.relates_to": { "rel_type": "m.replace", "event_id": "$a" } });
        assert_eq!(thread_root_of_content(&edit), None);
        assert_eq!(thread_root_of_content(&json!({ "body": "x" })), None);
    }
}

#[cfg(test)]
#[path = "multiview_tests.rs"]
mod multiview_tests;

#[cfg(test)]
#[path = "edit_regression_tests.rs"]
mod edit_regression_tests;

#[cfg(test)]
#[path = "unread_receipt_tests.rs"]
mod unread_receipt_tests;

#[cfg(test)]
#[path = "eventcache_read_tests.rs"]
mod eventcache_read_tests;

#[cfg(test)]
mod start_check_claim_tests {
    use super::TimelineRegistry;
    use std::collections::VecDeque;
    use std::sync::{Arc, Mutex};

    #[test]
    fn a_start_is_checked_once_per_room_per_lifecycle_and_old_lifecycles_are_dropped() {
        let registry = TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new())));
        assert!(registry.claim_start_check("!a:x", 1));
        assert!(!registry.claim_start_check("!a:x", 1));
        assert!(registry.claim_start_check("!b:x", 1));
        assert!(registry.claim_start_check("!a:x", 2));
        assert!(!registry.claim_start_check("!a:x", 2));
        let held = registry.start_checks.lock().unwrap().clone();
        assert_eq!(held.len(), 1, "{held:?}");
        assert!(held.contains(&(2, "!a:x".to_owned())));
    }
}

#[cfg(test)]
mod thread_list_tally_tests {
    use super::{thread_list_item_to_json, ThreadTally};
    use matrix_sdk::ruma::{
        owned_mxc_uri, EventId, MilliSecondsSinceUnixEpoch, OwnedEventId, UserId,
    };
    use matrix_sdk_ui::timeline::{
        thread_list_service::{ThreadListItem, ThreadListItemEvent},
        Profile, TimelineDetails,
    };

    fn event(id: &str, ts: u32) -> ThreadListItemEvent {
        ThreadListItemEvent {
            event_id: EventId::parse(id).unwrap(),
            timestamp: MilliSecondsSinceUnixEpoch(ts.into()),
            sender: UserId::parse("@b:example.org").unwrap(),
            is_own: false,
            sender_profile: TimelineDetails::Ready(Profile {
                display_name: Some("Bo".to_owned()),
                display_name_ambiguous: false,
                avatar_url: Some(owned_mxc_uri!("mxc://example.org/bo")),
            }),
            content: None,
        }
    }

    fn item(replies: u32, latest: Option<ThreadListItemEvent>) -> ThreadListItem {
        ThreadListItem {
            root_event: event("$root:example.org", 1_000),
            latest_event: latest,
            num_replies: replies,
        }
    }

    fn latest_id(item: &ThreadListItem) -> Option<OwnedEventId> {
        item.latest_event.as_ref().map(|event| event.event_id.clone())
    }

    #[test]
    fn paginated_history_does_not_inflate_the_reply_count() {
        let mut tally = ThreadTally::default();
        tally.observe(&item(2, None), 5_000);
        // What the SDK reports after two old replies came through the cache.
        let old_newer = item(3, Some(event("$r2:example.org", 1_200)));
        let old_older = item(4, Some(event("$r1:example.org", 1_100)));
        tally.observe(&old_newer, 6_000);
        tally.observe(&old_older, 6_000);
        let shown = tally.corrected(&old_older);
        assert_eq!(shown.num_replies, 2);
        assert_eq!(latest_id(&shown), latest_id(&old_newer));
    }

    #[test]
    fn a_new_reply_counts_once_however_often_it_is_emitted() {
        let mut tally = ThreadTally::default();
        tally.observe(&item(2, None), 5_000);
        let fresh = item(3, Some(event("$r3:example.org", 7_000)));
        tally.observe(&fresh, 7_100);
        let again = item(4, Some(event("$r3:example.org", 7_000)));
        tally.observe(&again, 7_200);
        let shown = tally.corrected(&again);
        assert_eq!(shown.num_replies, 3);
        assert_eq!(latest_id(&shown), latest_id(&fresh));
    }

    #[test]
    fn the_root_senders_avatar_is_reported() {
        let json = thread_list_item_to_json(&item(0, None));
        assert_eq!(json["root_sender_avatar_url"], "mxc://example.org/bo");
    }
}

#[cfg(test)]
mod send_release_tests {
    use super::{event_item_to_json, ActiveTimeline, EventSendState, TimelineRegistry};
    use matrix_sdk::{
        ruma::{event_id, events::room::message::RoomMessageEventContent, room_id},
        send_queue::RoomSendQueueUpdate,
        test_utils::mocks::MatrixMockServer,
    };
    use matrix_sdk_ui::timeline::TimelineBuilder;
    use serde_json::json;
    use std::collections::VecDeque;
    use std::sync::{
        atomic::{AtomicBool, Ordering},
        Arc, Mutex,
    };
    use std::time::Duration;

    #[derive(Clone, Copy, PartialEq)]
    enum Release {
        Retry,
        Cancel,
    }

    fn released_by_action(action: Release) {
        let runtime = tokio::runtime::Builder::new_multi_thread()
            .worker_threads(2)
            .enable_all()
            .build()
            .unwrap();
        let events = Arc::new(Mutex::new(VecDeque::new()));
        let registry = Arc::new(TimelineRegistry::new(Arc::clone(&events)));
        runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = server.client_builder().build().await;
            let room_id = room_id!("!release:localhost");
            let room = server.sync_joined_room(&client, room_id).await;
            server.mock_room_state_encryption().plain().mount().await;
            room.latest_encryption_state().await.unwrap();
            server.mock_room_send()
                .body_matches_partial_json(json!({ "body": "a" }))
                .error_too_large().up_to_n_times(1).expect(1).mount().await;
            server.mock_room_send()
                .body_matches_partial_json(json!({ "body": "a" }))
                .ok(event_id!("$a"))
                .expect(if action == Release::Retry { 1 } else { 0 })
                .mount().await;
            server.mock_room_send()
                .body_matches_partial_json(json!({ "body": "b" }))
                .ok(event_id!("$b")).expect(1).mount().await;
            server.mock_room_redact().ok(event_id!("$redaction")).expect(0).mount().await;
            let timeline = Arc::new(TimelineBuilder::new(&room).build().await.unwrap());
            let room_gen = registry.room_gen.load(Ordering::SeqCst);
            registry.views.lock().unwrap().insert(
                room_id.to_string(),
                ActiveTimeline {
                    hidden_reply_refresh: Vec::new(),
                    hidden_reply_notify: Arc::new(tokio::sync::Notify::new()),
                    room_id: room_id.to_string(),
                    room_gen,
                    timeline: Some(Arc::clone(&timeline)),
                    task: None,
                    pagination_busy: Arc::new(AtomicBool::new(false)),
                    reached_start: Arc::new(AtomicBool::new(false)),
                },
            );

            let queue = room.send_queue();
            queue.set_enabled(false);
            let (_, mut updates) = queue.subscribe().await.unwrap();
            let first = queue.send(RoomMessageEventContent::text_plain("a").into()).await.unwrap();
            let second = queue.send(RoomMessageEventContent::text_plain("b").into()).await.unwrap();
            queue.set_enabled(true);
            let deadline = tokio::time::Instant::now() + Duration::from_secs(5);
            loop {
                match tokio::time::timeout_at(deadline, updates.recv()).await {
                    Ok(Ok(RoomSendQueueUpdate::SendError {
                        transaction_id, is_recoverable: false, ..
                    })) if &*transaction_id == first.transaction_id() => break,
                    Ok(Ok(RoomSendQueueUpdate::SentEvent { .. })) => {
                        panic!("a send was delivered before Retry/Cancel")
                    }
                    Ok(Ok(_)) => {}
                    _ => panic!("the first item never wedged"),
                }
            }
            let row = loop {
                let items = timeline.items().await;
                if let Some(event) = items.iter().filter_map(|item| item.as_event()).find(|event| {
                    event.transaction_id() == Some(first.transaction_id())
                        && matches!(event.send_state(), Some(EventSendState::SendingFailed { .. }))
                }) {
                    assert!(event.local_echo_send_handle().is_some());
                    break event_item_to_json(
                        "failed", event, room_id.as_str(), client.user_id().unwrap().as_str(), &registry,
                    );
                }
                assert!(tokio::time::Instant::now() < deadline, "no failed local echo");
                tokio::time::sleep(Duration::from_millis(10)).await;
            };
            assert_eq!(row["send_state"], "failed");
            assert_eq!(row["send_error"], "rejected");
            assert_eq!(row["transaction_id"], first.transaction_id().as_str());
            assert_eq!(row["is_local_echo"], true);
            assert_eq!(queue.subscribe().await.unwrap().0.len(), 2);

            match action {
                Release::Retry => registry.retry_send(
                    &runtime, room_id.to_string(), first.transaction_id().to_string(),
                ).unwrap(),
                Release::Cancel => registry.cancel_send(
                    &runtime, room_id.to_string(), first.transaction_id().to_string(),
                ).unwrap(),
            }
            let expected = match action {
                Release::Retry => vec![
                    (first.transaction_id().to_string(), "$a".to_owned()),
                    (second.transaction_id().to_string(), "$b".to_owned()),
                ],
                Release::Cancel => vec![(second.transaction_id().to_string(), "$b".to_owned())],
            };
            let deadline = tokio::time::Instant::now() + Duration::from_secs(10);
            let mut delivered = Vec::new();
            while delivered.len() < expected.len() {
                match tokio::time::timeout_at(deadline, updates.recv()).await {
                    Ok(Ok(RoomSendQueueUpdate::SentEvent { transaction_id, event_id })) => {
                        delivered.push((transaction_id.to_string(), event_id.to_string()));
                    }
                    Ok(Ok(RoomSendQueueUpdate::SendError { .. })) => panic!("release failed"),
                    Ok(Ok(_)) => {}
                    _ => panic!("the production action did not release the held send"),
                }
            }
            assert_eq!(delivered, expected);
            assert!(queue.subscribe().await.unwrap().0.is_empty());
            server.server().verify().await;
        });
        registry.shutdown(&runtime);
    }

    #[test]
    fn retry_releases_the_valid_send_held_behind_a_wedged_one() {
        released_by_action(Release::Retry);
    }

    #[test]
    fn cancel_releases_the_valid_send_held_behind_a_wedged_one() {
        released_by_action(Release::Cancel);
    }

    fn failed_events(events: &Mutex<VecDeque<String>>) -> Vec<serde_json::Value> {
        events
            .lock()
            .unwrap()
            .iter()
            .filter_map(|line| serde_json::from_str::<serde_json::Value>(line).ok())
            .filter(|value| value["type"] == "timeline_send_failed")
            .collect()
    }

    #[test]
    fn cancel_sending_queued_behind_in_flight_removes_it_and_never_sends() {
        let runtime = tokio::runtime::Builder::new_multi_thread()
            .worker_threads(2)
            .enable_all()
            .build()
            .unwrap();
        let events = Arc::new(Mutex::new(VecDeque::new()));
        let registry = Arc::new(TimelineRegistry::new(Arc::clone(&events)));
        runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = server.client_builder().build().await;
            let room_id = room_id!("!cancelq:localhost");
            let room = server.sync_joined_room(&client, room_id).await;
            server.mock_room_state_encryption().plain().mount().await;
            room.latest_encryption_state().await.unwrap();
            server.mock_room_send()
                .body_matches_partial_json(json!({ "body": "a" }))
                .with_delay(Duration::from_millis(1500))
                .ok(event_id!("$a")).expect(1).mount().await;
            server.mock_room_send()
                .body_matches_partial_json(json!({ "body": "b" }))
                .ok(event_id!("$b")).expect(0).mount().await;
            server.mock_room_send()
                .body_matches_partial_json(json!({ "body": "c" }))
                .ok(event_id!("$c")).expect(1).mount().await;
            server.mock_room_redact().ok(event_id!("$redaction")).expect(0).mount().await;
            let timeline = Arc::new(TimelineBuilder::new(&room).build().await.unwrap());
            let room_gen = registry.room_gen.load(Ordering::SeqCst);
            registry.views.lock().unwrap().insert(
                room_id.to_string(),
                ActiveTimeline {
                    hidden_reply_refresh: Vec::new(),
                    hidden_reply_notify: Arc::new(tokio::sync::Notify::new()),
                    room_id: room_id.to_string(),
                    room_gen,
                    timeline: Some(Arc::clone(&timeline)),
                    task: None,
                    pagination_busy: Arc::new(AtomicBool::new(false)),
                    reached_start: Arc::new(AtomicBool::new(false)),
                },
            );

            let queue = room.send_queue();
            queue.set_enabled(true);
            let (_, mut updates) = queue.subscribe().await.unwrap();
            let first = queue
                .send(RoomMessageEventContent::text_plain("a").into())
                .await
                .unwrap();
            let second = queue
                .send(RoomMessageEventContent::text_plain("b").into())
                .await
                .unwrap();
            let third = queue
                .send(RoomMessageEventContent::text_plain("c").into())
                .await
                .unwrap();

            let deadline = tokio::time::Instant::now() + Duration::from_secs(10);
            loop {
                let dispatched = server
                    .server()
                    .received_requests()
                    .await
                    .unwrap()
                    .iter()
                    .any(|request| request.url.path().ends_with(first.transaction_id().as_str()));
                let items = timeline.items().await;
                let shown = |txn: &matrix_sdk::ruma::TransactionId| {
                    items
                        .iter()
                        .filter_map(|item| item.as_event())
                        .any(|event| event.transaction_id() == Some(txn))
                };
                if dispatched
                    && shown(second.transaction_id())
                    && shown(third.transaction_id())
                {
                    break;
                }
                assert!(
                    tokio::time::Instant::now() < deadline,
                    "the held sends never appeared as local echoes"
                );
                tokio::time::sleep(Duration::from_millis(10)).await;
            }

            registry
                .cancel_send(
                    &runtime,
                    room_id.to_string(),
                    second.transaction_id().to_string(),
                )
                .unwrap();

            loop {
                let gone = !timeline
                    .items()
                    .await
                    .iter()
                    .filter_map(|item| item.as_event())
                    .any(|event| event.transaction_id() == Some(second.transaction_id()));
                if gone {
                    break;
                }
                assert!(
                    tokio::time::Instant::now() < deadline,
                    "a cancelled queued send stayed in the timeline"
                );
                tokio::time::sleep(Duration::from_millis(10)).await;
            }
            assert!(
                !queue
                    .subscribe()
                    .await
                    .unwrap()
                    .0
                    .iter()
                    .any(|echo| &*echo.transaction_id == second.transaction_id()),
                "a cancelled queued send stayed in the send queue"
            );

            let deliver_deadline =
                tokio::time::Instant::now() + Duration::from_secs(10);
            let mut delivered = Vec::new();
            while delivered.len() < 2 {
                match tokio::time::timeout_at(deliver_deadline, updates.recv()).await {
                    Ok(Ok(RoomSendQueueUpdate::SentEvent { transaction_id, event_id })) => {
                        delivered.push((transaction_id.to_string(), event_id.to_string()));
                    }
                    Ok(Ok(RoomSendQueueUpdate::SendError { .. })) => {
                        panic!("a held send failed after the cancel")
                    }
                    Ok(Ok(_)) | Ok(Err(tokio::sync::broadcast::error::RecvError::Lagged(_))) => {}
                    _ => panic!("the held sends were not delivered after the cancel"),
                }
            }
            assert_eq!(
                delivered,
                vec![
                    (first.transaction_id().to_string(), "$a".to_owned()),
                    (third.transaction_id().to_string(), "$c".to_owned()),
                ]
            );
            assert!(
                failed_events(&events)
                    .iter()
                    .all(|value| value["transaction_id"] != second.transaction_id().as_str()),
                "a cancelled queued send was reported as a send failure"
            );
            server.server().verify().await;
        });
        registry.shutdown(&runtime);
    }

    #[test]
    fn cancel_sending_in_flight_removes_it_without_redacting() {
        let runtime = tokio::runtime::Builder::new_multi_thread()
            .worker_threads(2)
            .enable_all()
            .build()
            .unwrap();
        let events = Arc::new(Mutex::new(VecDeque::new()));
        let registry = Arc::new(TimelineRegistry::new(Arc::clone(&events)));
        runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = server.client_builder().build().await;
            let room_id = room_id!("!canceli:localhost");
            let room = server.sync_joined_room(&client, room_id).await;
            server.mock_room_state_encryption().plain().mount().await;
            room.latest_encryption_state().await.unwrap();
            server.mock_room_send()
                .with_delay(Duration::from_millis(1500))
                .ok(event_id!("$late")).expect(1).mount().await;
            server.mock_room_redact().ok(event_id!("$redaction")).expect(0).mount().await;
            let timeline = Arc::new(TimelineBuilder::new(&room).build().await.unwrap());
            let room_gen = registry.room_gen.load(Ordering::SeqCst);
            registry.views.lock().unwrap().insert(
                room_id.to_string(),
                ActiveTimeline {
                    hidden_reply_refresh: Vec::new(),
                    hidden_reply_notify: Arc::new(tokio::sync::Notify::new()),
                    room_id: room_id.to_string(),
                    room_gen,
                    timeline: Some(Arc::clone(&timeline)),
                    task: None,
                    pagination_busy: Arc::new(AtomicBool::new(false)),
                    reached_start: Arc::new(AtomicBool::new(false)),
                },
            );

            let queue = room.send_queue();
            queue.set_enabled(true);
            let (_, mut updates) = queue.subscribe().await.unwrap();
            let sent = queue
                .send(RoomMessageEventContent::text_plain("late").into())
                .await
                .unwrap();
            let txn = sent.transaction_id().to_owned();

            let deadline = tokio::time::Instant::now() + Duration::from_secs(10);
            loop {
                let dispatched = server
                    .server()
                    .received_requests()
                    .await
                    .unwrap()
                    .iter()
                    .any(|request| request.url.path().ends_with(txn.as_str()));
                let shown = timeline
                    .items()
                    .await
                    .iter()
                    .filter_map(|item| item.as_event())
                    .any(|event| event.transaction_id() == Some(&*txn));
                if dispatched && shown {
                    break;
                }
                assert!(
                    tokio::time::Instant::now() < deadline,
                    "the in-flight send never appeared as a local echo"
                );
                tokio::time::sleep(Duration::from_millis(10)).await;
            }

            registry
                .cancel_send(&runtime, room_id.to_string(), txn.to_string())
                .unwrap();

            loop {
                let gone = !timeline
                    .items()
                    .await
                    .iter()
                    .filter_map(|item| item.as_event())
                    .any(|event| event.transaction_id() == Some(&*txn));
                if gone {
                    break;
                }
                assert!(
                    tokio::time::Instant::now() < deadline,
                    "a cancelled in-flight send stayed in the timeline"
                );
                tokio::time::sleep(Duration::from_millis(10)).await;
            }

            loop {
                let reported = failed_events(&events)
                    .iter()
                    .any(|value| {
                        value["transaction_id"] == txn.as_str()
                            && value["category"] == "cancel_unknown_outcome"
                            && value["event_id"].is_null()
                    });
                if reported {
                    break;
                }
                assert!(
                    tokio::time::Instant::now() < deadline,
                    "the in-flight cancel outcome was never reported"
                );
                tokio::time::sleep(Duration::from_millis(10)).await;
            }
            assert!(
                !queue
                    .subscribe()
                    .await
                    .unwrap()
                    .0
                    .iter()
                    .any(|echo| echo.transaction_id == txn),
                "a cancelled in-flight send stayed in the send queue"
            );

            let drain_deadline =
                tokio::time::Instant::now() + Duration::from_millis(2000);
            loop {
                match tokio::time::timeout_at(drain_deadline, updates.recv()).await {
                    Ok(Ok(RoomSendQueueUpdate::SentEvent { transaction_id, .. }))
                        if transaction_id == txn =>
                    {
                        panic!("a cancelled in-flight send was reported sent");
                    }
                    Ok(Ok(_)) | Ok(Err(tokio::sync::broadcast::error::RecvError::Lagged(_))) => {}
                    Ok(Err(tokio::sync::broadcast::error::RecvError::Closed)) | Err(_) => {
                        break;
                    }
                }
            }
            server.server().verify().await;
        });
        registry.shutdown(&runtime);
    }
}

#[cfg(test)]
mod poll_queue_tests {
    use super::{
        end_is_authorized, hold_poll_lookup_for_test,
        ActiveTimeline, TimelineRegistry,
    };
    use matrix_sdk::deserialized_responses::TimelineEvent;
    use matrix_sdk::ruma::{event_id, room_id};
    use matrix_sdk::ruma::serde::Raw;
    use matrix_sdk::test_utils::mocks::{MatrixMockServer, RoomRelationsResponseTemplate};
    use matrix_sdk_ui::timeline::TimelineBuilder;
    use serde_json::{json, Value};
    use std::collections::{HashMap, VecDeque};
    use std::sync::atomic::AtomicBool;
    use std::sync::{Arc, Mutex};
    use std::time::{Duration, Instant};

    const ROOM: &str = "!poll:localhost";

    fn of_type(events: &Mutex<VecDeque<String>>, kind: &str) -> Vec<Value> {
        events
            .lock()
            .unwrap()
            .iter()
            .filter_map(|e| serde_json::from_str::<Value>(e).ok())
            .filter(|e| e["type"] == kind)
            .collect()
    }

    #[test]
    fn a_poll_is_answered_once_the_send_queue_holds_it() {
        let runtime = tokio::runtime::Builder::new_multi_thread()
            .worker_threads(2)
            .enable_all()
            .build()
            .expect("runtime");
        let (_server, client, timeline) = runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = server.client_builder().build().await;
            let room = server.sync_joined_room(&client, room_id!("!poll:localhost")).await;
            server.mock_room_state_encryption().plain().mount().await;
            room.latest_encryption_state().await.unwrap();
            let timeline = TimelineBuilder::new(&room).build().await.expect("timeline");
            (server, client, Arc::new(timeline))
        });
        let events = Arc::new(Mutex::new(VecDeque::new()));
        let registry = Arc::new(TimelineRegistry::new(Arc::clone(&events)));
        let send = |op_id: u64| {
            registry.send_poll_start(
                &runtime, client.clone(), ROOM.to_owned(), String::new(),
                "Lunch?".to_owned(), vec!["red".to_owned(), "blue".to_owned()],
                Vec::new(), false, 1, op_id,
            )
        };
        assert!(send(7).is_err(), "no live timeline must refuse before any queue");

        registry.views.lock().unwrap().insert(
            ROOM.to_owned(),
            ActiveTimeline {
                hidden_reply_refresh: Vec::new(),
                hidden_reply_notify: Arc::new(tokio::sync::Notify::new()),
                room_id: ROOM.to_owned(),
                room_gen: 0,
                timeline: Some(timeline),
                task: None,
                pagination_busy: Arc::new(AtomicBool::new(false)),
                reached_start: Arc::new(AtomicBool::new(false)),
            },
        );
        send(7).expect("a live timeline takes the poll");
        let deadline = Instant::now() + Duration::from_secs(10);
        while of_type(&events, "acked_send_result").is_empty() {
            assert!(Instant::now() < deadline, "the poll was never answered");
            std::thread::sleep(Duration::from_millis(20));
        }
        let acked = of_type(&events, "acked_send_result");
        assert_eq!(acked.len(), 1);
        assert_eq!(acked[0]["op_id"], 7);
        assert_eq!(acked[0]["ok"], true);
        assert_eq!(acked[0]["room_id"], ROOM);
        assert!(
            acked[0]["transaction_id"].as_str().is_some_and(|t| !t.is_empty()),
            "the poll create did not report the SDK transaction id: {}",
            acked[0],
        );
        assert!(of_type(&events, "timeline_send_failed").is_empty());
        registry.shutdown(&runtime);
    }

    fn poll_start_event(redacted: bool, thread_root: Option<&str>) -> Value {
        let mut content = json!({
            "org.matrix.msc3381.poll.start": {
                "question": {"m.text": [{"body": "Lunch?"}]},
                "kind": "org.matrix.msc3381.poll.disclosed",
                "max_selections": 1,
                "answers": [{"id": "a", "m.text": [{"body": "Pizza"}]}],
            },
        });
        if let Some(root) = thread_root {
            content["m.relates_to"] = json!({
                "rel_type": "m.thread", "event_id": root,
            });
        }
        let mut event = json!({
            "type": "org.matrix.msc3381.poll.start",
            "event_id": "$poll:localhost",
            "room_id": ROOM,
            "sender": "@alice:localhost",
            "origin_server_ts": 1000,
            "content": content,
        });
        if redacted {
            event["unsigned"] = json!({
                "redacted_because": {"type": "m.room.redaction", "content": {}},
            });
        }
        event
    }

    fn poll_end_event(sender: &str) -> Value {
        json!({
            "type": "org.matrix.msc3381.poll.end",
            "event_id": "$end:localhost",
            "room_id": ROOM,
            "sender": sender,
            "origin_server_ts": 2000,
            "content": {
                "m.relates_to": {
                    "rel_type": "m.reference",
                    "event_id": "$poll:localhost",
                },
            },
        })
    }

    async fn sent_poll_end_requests(
        server: &MatrixMockServer,
    ) -> Vec<(String, Value)> {
        server
            .server()
            .received_requests()
            .await
            .unwrap_or_default()
            .iter()
            .filter(|request| {
                request.method.as_str() == "PUT"
                    && request.url.path().contains("/send/org.matrix.msc3381.poll.end/")
            })
            .map(|request| {
                (
                    request.url.path().to_owned(),
                    serde_json::from_slice(&request.body).unwrap_or(Value::Null),
                )
            })
            .collect()
    }

    async fn wait_end_result(events: &Mutex<VecDeque<String>>, op_id: u64) -> Value {
        let deadline = Instant::now() + Duration::from_secs(10);
        loop {
            if let Some(found) = events
                .lock()
                .unwrap()
                .iter()
                .filter_map(|e| serde_json::from_str::<Value>(e).ok())
                .find(|e| {
                    e["type"] == "poll_end_background_result"
                        && e["op_id"] == op_id
                })
            {
                return found;
            }
            assert!(Instant::now() < deadline, "the close result never arrived");
            tokio::time::sleep(Duration::from_millis(20)).await;
        }
    }

    async fn wait_event_type(events: &Mutex<VecDeque<String>>, kind: &str) -> Value {
        let deadline = Instant::now() + Duration::from_secs(10);
        loop {
            if let Some(found) = events
                .lock()
                .unwrap()
                .iter()
                .filter_map(|e| serde_json::from_str::<Value>(e).ok())
                .find(|e| e["type"] == kind)
            {
                return found;
            }
            assert!(Instant::now() < deadline, "{kind} never arrived");
            tokio::time::sleep(Duration::from_millis(20)).await;
        }
    }

    fn run_end_case(
        runtime: &tokio::runtime::Runtime,
        case: &str,
        redacted: bool,
        thread_root: Option<&str>,
        relations: Vec<Value>,
        mount_event: bool,
        mount_relations: bool,
        start_type: Option<&str>,
        mount_power: bool,
        expected_sends: u64,
    ) -> Value {
        let (registry, result) = runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = server.client_builder().build().await;
            client.event_cache().expect("event cache");
            let room = server
                .sync_joined_room(&client, room_id!("!poll:localhost"))
                .await;
            server.mock_room_state_encryption().plain().mount().await;
            room.latest_encryption_state().await.unwrap();
            if mount_power {
                use matrix_sdk::ruma::api::client::sync::sync_events::msc4186 as v5;
                use matrix_sdk::ruma::events::room::power_levels::RoomPowerLevelsEventContent;
                use matrix_sdk::ruma::room_version_rules::AuthorizationRules;
                let create = json!({
                    "type": "m.room.create", "state_key": "",
                    "event_id": "$create:localhost",
                    "origin_server_ts": 1,
                    "sender": "@alice:localhost",
                    "content": {"creator": "@alice:localhost", "room_version": "10"},
                });
                let power = json!({
                    "type": "m.room.power_levels", "state_key": "",
                    "event_id": "$power:localhost",
                    "origin_server_ts": 2,
                    "sender": "@alice:localhost",
                    "content": serde_json::to_value(
                        RoomPowerLevelsEventContent::new(&AuthorizationRules::V1),
                    )
                    .unwrap(),
                });
                let mut entry = v5::response::Room::default();
                entry.required_state = vec![
                    Raw::from_json_string(create.to_string()).unwrap(),
                    Raw::from_json_string(power.to_string()).unwrap(),
                ];
                let mut response = v5::Response::new("power".to_owned());
                response.rooms.insert(
                    room_id!("!poll:localhost").to_owned(), entry,
                );
                client
                    .process_sliding_sync_test_helper(
                        &response,
                        &matrix_sdk_base::RequestedRequiredStates::default(),
                    )
                    .await
                    .unwrap();
                assert!(
                    room.power_levels().await.is_ok(),
                    "the power-level fixture did not reach the room state",
                );
            }
            if mount_event {
                let mut start = poll_start_event(redacted, thread_root);
                if let Some(start_type) = start_type {
                    start["type"] = json!(start_type);
                }
                let raw = Raw::from_json_string(start.to_string()).unwrap();
                server
                    .mock_room_event()
                    .match_event_id()
                    .ok(TimelineEvent::from_plaintext(raw))
                    .mount()
                    .await;
            }
            if mount_relations {
                let rels: Vec<_> = relations
                    .into_iter()
                    .map(|v| Raw::from_json_string(v.to_string()).unwrap())
                    .collect();
                server
                    .mock_room_relations()
                    .match_target_event(
                        matrix_sdk::ruma::EventId::parse("$poll:localhost").unwrap(),
                    )
                    .ok(RoomRelationsResponseTemplate::default().events(rels))
                    .mount()
                    .await;
            }
            // The threaded case also drives the normal thread end below, for
            // a request-level comparison with the background send.
            let total_sends = expected_sends
                + u64::from(thread_root.is_some() && expected_sends == 1);
            server
                .mock_room_send()
                .ok(event_id!("$end:localhost"))
                .expect(total_sends)
                .mount()
                .await;
            let events = Arc::new(Mutex::new(VecDeque::new()));
            let registry = Arc::new(TimelineRegistry::new(Arc::clone(&events)));
            let thread_client = client.clone();
            registry
                .end_poll_in_background(
                    runtime,
                    client,
                    ROOM.to_owned(),
                    thread_root.unwrap_or("").to_owned(),
                    "$poll:localhost".to_owned(),
                    "dispatch-1".to_owned(),
                    1,
                )
                .expect("close accepted");
            let result = wait_end_result(&events, 1).await;
            assert_eq!(
                result["sent"].as_bool(),
                Some(expected_sends > 0),
                "{case}: {result}",
            );
            if thread_root.is_some() && expected_sends == 1 {
                registry
                    .end_poll(
                        runtime,
                        thread_client.clone(),
                        ROOM.to_owned(),
                        thread_root.unwrap().to_owned(),
                        "$poll:localhost".to_owned(),
                    )
                    .expect("normal thread end accepted");
                let deadline = Instant::now() + Duration::from_secs(10);
                let sends = loop {
                    let sends = sent_poll_end_requests(&server).await;
                    if sends.len() >= 2 {
                        break sends;
                    }
                    assert!(
                        Instant::now() < deadline,
                        "the normal thread end never sent; saw {} sends",
                        sends.len()
                    );
                    tokio::time::sleep(Duration::from_millis(20)).await;
                };
                let (background_path, background_body) = &sends[0];
                let (_, normal_body) = &sends[1];
                let relates = background_body
                    .get("m.relates_to")
                    .or_else(|| {
                        background_body
                            .get("org.matrix.msc3381.poll.end")
                            .and_then(|block| block.get("m.relates_to"))
                    })
                    .and_then(|relates| relates.get("event_id"))
                    .and_then(Value::as_str);
                assert_eq!(relates, Some("$poll:localhost"), "{background_body}");
                assert_eq!(
                    background_body, normal_body,
                    "the background thread end differs from the normal thread end"
                );
                let background_txn = background_path.rsplit('/').next().unwrap_or("");
                assert_ne!(
                    background_txn, "dispatch-1",
                    "the background thread end used the room send path: {background_path}"
                );
            }
            server.server().verify().await;
            (registry, result)
        });
        registry.shutdown(runtime);
        result
    }

    #[test]
    fn only_a_confirmed_open_joined_poll_emits_one_end() {
        let runtime = tokio::runtime::Builder::new_multi_thread()
            .worker_threads(2)
            .enable_all()
            .build()
            .expect("runtime");
        let open = run_end_case(&runtime, "open", false, None, Vec::new(), true, true, None, true, 1);
        assert_eq!(open["ok"], true);
        assert_eq!(open["sent"], true);

        let unopened_thread = run_end_case(
            &runtime, "unopened thread", false, Some("$root:localhost"),
            Vec::new(), true, true, None, true, 1,
        );
        assert_eq!(unopened_thread["ok"], true);
        assert_eq!(unopened_thread["sent"], true);

        let redacted = run_end_case(&runtime, "redacted", true, None, Vec::new(), true, true, None, true, 0);
        assert_eq!(redacted["ok"], true);
        assert_eq!(redacted["sent"], false);

        let creator_end = run_end_case(
            &runtime, "creator end", false, None,
            vec![poll_end_event("@alice:localhost")], true, true, None, true, 0,
        );
        assert_eq!(creator_end["ok"], true);
        assert_eq!(creator_end["sent"], false);

        let foreign_end = run_end_case(
            &runtime, "foreign end", false, None,
            vec![poll_end_event("@bob:localhost")], true, true, None, true, 1,
        );
        assert_eq!(foreign_end["ok"], true);
        assert_eq!(foreign_end["sent"], true);

        let non_poll = run_end_case(
            &runtime, "non-poll response", false, None, Vec::new(), true, true,
            Some("m.room.message"), true, 0,
        );
        assert_eq!(non_poll["ok"], false);
        assert_eq!(non_poll["sent"], false);

        let unresolved_power = run_end_case(
            &runtime, "unresolved moderator power", false, None,
            vec![poll_end_event("@bob:localhost")], true, true, None, false, 0,
        );
        assert_eq!(unresolved_power["ok"], false);
        assert_eq!(unresolved_power["sent"], false);

        let relations_failed = run_end_case(
            &runtime, "relations failed", false, None, Vec::new(), true, false, None, true, 0,
        );
        assert_eq!(relations_failed["ok"], false);
        assert_eq!(relations_failed["sent"], false);

        let failed = run_end_case(&runtime, "failed lookup", false, None, Vec::new(), false, false, None, true, 0);
        assert_eq!(failed["ok"], false);
        assert_eq!(failed["sent"], false);
    }

    #[test]
    fn an_authorized_end_on_a_later_relations_page_is_terminal() {
        let runtime = tokio::runtime::Builder::new_multi_thread()
            .worker_threads(2)
            .enable_all()
            .build()
            .expect("runtime");
        let (registry, result) = runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = server.client_builder().build().await;
            client.event_cache().expect("event cache");
            let room = server
                .sync_joined_room(&client, room_id!("!poll:localhost"))
                .await;
            server.mock_room_state_encryption().plain().mount().await;
            room.latest_encryption_state().await.unwrap();
            let raw = Raw::from_json_string(poll_start_event(false, None).to_string())
                .unwrap();
            server
                .mock_room_event()
                .match_event_id()
                .ok(TimelineEvent::from_plaintext(raw))
                .mount()
                .await;
            server
                .mock_room_relations()
                .match_target_event(
                    matrix_sdk::ruma::EventId::parse("$poll:localhost").unwrap(),
                )
                .ok(RoomRelationsResponseTemplate::default().next_batch("page2"))
                .up_to_n_times(1)
                .mount()
                .await;
            let end = Raw::from_json_string(
                poll_end_event("@alice:localhost").to_string(),
            )
            .unwrap();
            server
                .mock_room_relations()
                .match_target_event(
                    matrix_sdk::ruma::EventId::parse("$poll:localhost").unwrap(),
                )
                .match_from("page2")
                .ok(RoomRelationsResponseTemplate::default().events(vec![end]))
                .mount()
                .await;
            server
                .mock_room_send()
                .ok(event_id!("$end:localhost"))
                .expect(0)
                .mount()
                .await;
            let events = Arc::new(Mutex::new(VecDeque::new()));
            let registry = Arc::new(TimelineRegistry::new(Arc::clone(&events)));
            registry
                .end_poll_in_background(
                    &runtime,
                    client,
                    ROOM.to_owned(),
                    String::new(),
                    "$poll:localhost".to_owned(),
                    "dispatch-1".to_owned(),
                    1,
                )
                .expect("close accepted");
            let result = wait_end_result(&events, 1).await;
            server.server().verify().await;
            (registry, result)
        });
        assert_eq!(result["ok"], true);
        assert_eq!(result["sent"], false);
        registry.shutdown(&runtime);
    }

    #[test]
    fn a_poll_with_more_relations_than_the_old_cap_still_ends_once() {
        let runtime = tokio::runtime::Builder::new_multi_thread()
            .worker_threads(2)
            .enable_all()
            .build()
            .expect("runtime");
        let (registry, result) = runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = server.client_builder().build().await;
            client.event_cache().expect("event cache");
            let room = server
                .sync_joined_room(&client, room_id!("!poll:localhost"))
                .await;
            server.mock_room_state_encryption().plain().mount().await;
            room.latest_encryption_state().await.unwrap();
            let raw = Raw::from_json_string(poll_start_event(false, None).to_string())
                .unwrap();
            server
                .mock_room_event()
                .match_event_id()
                .ok(TimelineEvent::from_plaintext(raw))
                .mount()
                .await;
            // 42 pages of 100 vote relations: the old accumulate-then-cap
            // scan failed past 4096 relations, the per-page scan ends once.
            for page in 0..42usize {
                let chunk: Vec<_> = (0..100)
                    .map(|j| {
                        let n = page * 100 + j;
                        Raw::from_json_string(
                            json!({
                                "type": "org.matrix.msc3381.poll.response",
                                "event_id": format!("$r{n}:localhost"),
                                "sender": "@bob:localhost",
                                "origin_server_ts": 1000 + n,
                                "room_id": ROOM,
                                "content": {
                                    "org.matrix.msc3381.poll.response": {
                                        "answers": ["a"],
                                    },
                                    "m.relates_to": {
                                        "rel_type": "m.reference",
                                        "event_id": "$poll:localhost",
                                    },
                                },
                            })
                            .to_string(),
                        )
                        .unwrap()
                    })
                    .collect();
                let mut template = RoomRelationsResponseTemplate::default().events(chunk);
                if page < 41 {
                    template = template.next_batch(format!("page{}", page + 1));
                }
                let mock = server
                    .mock_room_relations()
                    .match_target_event(
                        matrix_sdk::ruma::EventId::parse("$poll:localhost").unwrap(),
                    );
                let mock = if page == 0 {
                    mock
                } else {
                    mock.match_from(&format!("page{page}"))
                };
                mock.ok(template).up_to_n_times(1).mount().await;
            }
            server
                .mock_room_send()
                .ok(event_id!("$end:localhost"))
                .expect(1)
                .mount()
                .await;
            let events = Arc::new(Mutex::new(VecDeque::new()));
            let registry = Arc::new(TimelineRegistry::new(Arc::clone(&events)));
            registry
                .end_poll_in_background(
                    &runtime,
                    client,
                    ROOM.to_owned(),
                    String::new(),
                    "$poll:localhost".to_owned(),
                    "dispatch-1".to_owned(),
                    1,
                )
                .expect("close accepted");
            let result = wait_end_result(&events, 1).await;
            server.server().verify().await;
            (registry, result)
        });
        assert_eq!(result["ok"], true, "{result}");
        assert_eq!(result["sent"], true, "{result}");
        registry.shutdown(&runtime);
    }

    #[test]
    fn a_held_close_lookup_does_not_block_sends_and_invalidates_before_send() {
        const HELD: &str = "!held:localhost";
        let runtime = tokio::runtime::Builder::new_multi_thread()
            .worker_threads(2)
            .enable_all()
            .build()
            .expect("runtime");
        let (registry, result) = runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = server.client_builder().build().await;
            client.event_cache().expect("event cache");
            let room = server
                .sync_joined_room(&client, room_id!("!held:localhost"))
                .await;
            server.mock_room_state_encryption().plain().mount().await;
            room.latest_encryption_state().await.unwrap();
            let mut start = poll_start_event(false, None);
            start["room_id"] = json!(HELD);
            start["event_id"] = json!("$heldpoll:localhost");
            let raw = Raw::from_json_string(start.to_string()).unwrap();
            server
                .mock_room_event()
                .match_event_id()
                .ok(TimelineEvent::from_plaintext(raw))
                .mount()
                .await;
            server
                .mock_room_relations()
                .match_target_event(
                    matrix_sdk::ruma::EventId::parse("$heldpoll:localhost").unwrap(),
                )
                .ok(RoomRelationsResponseTemplate::default())
                .mount()
                .await;
            server
                .mock_room_send()
                .ok(event_id!("$msg:localhost"))
                .expect(1)
                .mount()
                .await;
            let events = Arc::new(Mutex::new(VecDeque::new()));
            let registry = Arc::new(TimelineRegistry::new(Arc::clone(&events)));
            hold_poll_lookup_for_test(HELD, Duration::from_millis(2000));
            registry
                .end_poll_in_background(
                    &runtime,
                    client.clone(),
                    HELD.to_owned(),
                    String::new(),
                    "$heldpoll:localhost".to_owned(),
                    "dispatch-held".to_owned(),
                    1,
                )
                .expect("close accepted");
            let sent = tokio::time::timeout(
                Duration::from_millis(1000),
                room.send(
                    matrix_sdk::ruma::events::room::message::RoomMessageEventContent::text_plain(
                        "hi",
                    ),
                ),
            )
            .await;
            assert!(
                matches!(sent, Ok(Ok(_))),
                "ordinary send was blocked by the held close lookup"
            );
            registry
                .lifecycle_gen
                .fetch_add(1, std::sync::atomic::Ordering::SeqCst);
            let result = wait_end_result(&events, 1).await;
            hold_poll_lookup_for_test(HELD, Duration::ZERO);
            server.server().verify().await;
            (registry, result)
        });
        assert_eq!(result["ok"], false);
        assert_eq!(result["sent"], false);
        registry.shutdown(&runtime);
    }

    #[test]
    fn a_poll_settled_before_the_restart_listener_is_recovered() {
        check_poll_restart_recovery(false, false);
    }

    #[test]
    fn spawning_reconcile_twice_in_one_lifecycle_recovers_each_poll_once() {
        check_poll_restart_recovery(false, true);
    }

    #[test]
    fn a_poll_settled_after_the_restart_snapshot_is_recovered_in_an_unopened_room() {
        check_poll_restart_recovery(true, false);
    }

    fn check_poll_restart_recovery(sync_late: bool, spawn_twice: bool) {
        use matrix_sdk::ruma::api::client::sync::sync_events::msc4186 as v5;
        const RECOVERED_ROOM: &str = "!recovered:localhost";
        const OWN_USER: &str = "@example:localhost";
        const OLD: &str = "$older:localhost";
        const CORRECT: &str = "$recovered:localhost";

        async fn sync(client: &matrix_sdk::Client, pos: &str, events: Vec<Value>) {
            let mut response = v5::Response::new(pos.to_owned());
            let mut sync_room = v5::response::Room::default();
            sync_room.timeline = events
                .into_iter()
                .map(|event| Raw::from_json_string(event.to_string()).unwrap())
                .collect();
            response.rooms.insert(room_id!("!recovered:localhost").to_owned(), sync_room);
            client
                .process_sliding_sync_test_helper(
                    &response,
                    &matrix_sdk_base::RequestedRequiredStates::default(),
                )
                .await
                .unwrap();
        }

        let runtime = tokio::runtime::Builder::new_multi_thread()
            .worker_threads(2)
            .enable_all()
            .build()
            .expect("runtime");
        let registry = runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = server.client_builder().build().await;
            client.event_cache().expect("event cache");
            let room = server
                .sync_joined_room(&client, room_id!("!recovered:localhost"))
                .await;
            let mut correct = poll_start_event(false, None);
            correct["room_id"] = json!(RECOVERED_ROOM);
            correct["event_id"] = json!(CORRECT);
            correct["sender"] = json!(OWN_USER);
            correct["unsigned"] = json!({"transaction_id": "pending-send"});

            let initial_id = if sync_late {
                let mut older = correct.clone();
                older["event_id"] = json!(OLD);
                older["unsigned"]["transaction_id"] = json!("older-send");
                let mut unknown = older.clone();
                unknown["event_id"] = json!("$unknown:localhost");
                unknown["unsigned"] = json!({});
                let mut foreign = correct.clone();
                foreign["event_id"] = json!("$foreign:localhost");
                foreign["sender"] = json!("@somebody-else:localhost");
                sync(&client, "1", vec![unknown, foreign, older]).await;
                OLD
            } else {
                sync(&client, "1", vec![correct.clone()]).await;
                CORRECT
            };
            let id = matrix_sdk::ruma::EventId::parse(initial_id).unwrap();
            let (cache, _handles) = crate::sdk_room_cache(&room).await.unwrap();
            let deadline = Instant::now() + Duration::from_secs(10);
            while cache.find_event(&id).await.unwrap().is_none() {
                assert!(Instant::now() < deadline, "the sent poll never reached the cache");
                tokio::time::sleep(Duration::from_millis(20)).await;
            }
            let (echoes, _) = room.send_queue().subscribe().await.unwrap();
            assert!(echoes.is_empty());

            let events = Arc::new(Mutex::new(VecDeque::new()));
            let registry = Arc::new(TimelineRegistry::new(Arc::clone(&events)));
            registry.spawn_poll_settle_reconcile(
                &runtime, client.clone(), Arc::clone(&events),
            );
            if spawn_twice {
                registry.spawn_poll_settle_reconcile(
                    &runtime, client.clone(), Arc::clone(&events),
                );
            }
            let initial = wait_event_type(&events, "poll_create_recovered").await;
            assert_eq!(initial["event_id"], initial_id);
            assert_eq!(initial["room_id"], RECOVERED_ROOM);
            assert_eq!(initial["user_id"], OWN_USER);
            if sync_late {
                assert_eq!(initial["transaction_id"], "older-send");
                events.lock().unwrap().clear();
                correct["origin_server_ts"] = json!(2000);
                sync(&client, "2", vec![correct]).await;
                let recovered = wait_event_type(&events, "poll_create_recovered").await;
                assert_eq!(recovered["event_id"], CORRECT);
                assert_eq!(recovered["transaction_id"], "pending-send");
                assert_eq!(recovered["room_id"], RECOVERED_ROOM);
                assert_eq!(recovered["user_id"], OWN_USER);
            } else {
                assert_eq!(initial["transaction_id"], "pending-send");
                if spawn_twice {
                    tokio::time::sleep(Duration::from_millis(500)).await;
                    let recovered: Vec<_> = events
                        .lock()
                        .unwrap()
                        .iter()
                        .filter_map(|e| serde_json::from_str::<Value>(e).ok())
                        .filter(|e| {
                            e["type"] == "poll_create_recovered"
                                && e["event_id"] == CORRECT
                        })
                        .collect();
                    assert_eq!(recovered.len(), 1, "{recovered:?}");
                }
            }
            registry
        });
        registry.shutdown(&runtime);
    }

    #[test]
    fn a_moderator_end_is_authorized_by_the_poll_rules() {
        use matrix_sdk::ruma::{
            events::room::power_levels::{
                RoomPowerLevels, RoomPowerLevelsEventContent,
            },
            room_version_rules::AuthorizationRules,
            OwnedUserId,
        };
        let creator: OwnedUserId = "@alice:localhost".try_into().unwrap();
        let moderator: OwnedUserId = "@mod:localhost".try_into().unwrap();
        let content: RoomPowerLevelsEventContent =
            serde_json::from_value(json!({"users": {"@mod:localhost": 100}}))
                .unwrap();
        let levels = RoomPowerLevels::new(
            content.into(),
            &AuthorizationRules::V1,
            Vec::<OwnedUserId>::new(),
        );
        assert!(!end_is_authorized(&creator, &moderator, None));
        assert!(end_is_authorized(&creator, &moderator, Some(&levels)));
        assert!(end_is_authorized(&creator, &creator, None));
    }

    #[test]
    fn stable_voters_are_returned_on_demand_and_unknown_is_empty() {
        use crate::stablepoll::Tally;
        let events = Arc::new(Mutex::new(VecDeque::new()));
        let registry = Arc::new(TimelineRegistry::new(Arc::clone(&events)));
        let mut votes = HashMap::new();
        votes.insert("a".to_owned(), vec!["@bob:localhost".to_owned()]);
        if let Ok(mut guard) = registry.stable_poll_tallies.lock() {
            guard.insert("$stable:localhost".to_owned(),
                         Tally { votes, ended: false });
        }
        let runtime = tokio::runtime::Builder::new_current_thread()
            .enable_all()
            .build()
            .expect("runtime");
        let json = registry
            .poll_voters(&runtime, ROOM, "", "$stable:localhost")
            .expect("voters");
        let value: Value = serde_json::from_str(&json).expect("json");
        assert_eq!(value["a"], serde_json::json!(["@bob:localhost"]));
        let unknown = registry
            .poll_voters(&runtime, ROOM, "", "$missing:localhost")
            .expect("unknown");
        assert_eq!(unknown, "{}");
    }

    #[test]
    fn a_poll_response_is_answered_with_its_request_id() {
        let runtime = tokio::runtime::Builder::new_multi_thread()
            .worker_threads(2)
            .enable_all()
            .build()
            .expect("runtime");
        let (_server, client, timeline) = runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = server.client_builder().build().await;
            let room = server.sync_joined_room(&client, room_id!("!poll:localhost")).await;
            server.mock_room_state_encryption().plain().mount().await;
            room.latest_encryption_state().await.unwrap();
            server
                .mock_room_send()
                .ok(event_id!("$vote"))
                .mount()
                .await;
            let timeline = TimelineBuilder::new(&room).build().await.expect("timeline");
            (server, client, Arc::new(timeline))
        });
        let events = Arc::new(Mutex::new(VecDeque::new()));
        let registry = Arc::new(TimelineRegistry::new(Arc::clone(&events)));
        registry.set_active_timeline_for_test(ROOM, timeline);
        registry
            .send_poll_response(
                &runtime, client.clone(), ROOM.to_owned(), String::new(),
                "$pollstart:localhost".to_owned(), vec!["blue".to_owned()], 9,
            )
            .expect("a live timeline takes the vote");
        let deadline = Instant::now() + Duration::from_secs(10);
        while of_type(&events, "acked_send_result").len() < 2 {
            assert!(Instant::now() < deadline, "the vote was never definitively answered");
            std::thread::sleep(Duration::from_millis(20));
        }
        let acked = of_type(&events, "acked_send_result");
        assert_eq!(acked.len(), 2);
        // Queue admission is its own outcome, not the send confirmation.
        assert_eq!(acked[0]["op_id"], 9);
        assert_eq!(acked[0]["ok"], true);
        assert_eq!(acked[0]["category"], "queued");
        assert_eq!(acked[0]["room_id"], ROOM);
        assert_eq!(acked[1]["op_id"], 9);
        assert_eq!(acked[1]["ok"], true);
        assert_eq!(acked[1]["category"], "");
        assert_eq!(acked[1]["room_id"], ROOM);
        registry.shutdown(&runtime);
    }

    #[test]
    fn an_unanswered_vote_stays_uncertain_and_is_not_redacted() {
        let runtime = tokio::runtime::Builder::new_multi_thread()
            .worker_threads(2)
            .enable_all()
            .build()
            .expect("runtime");
        let (_server, client, room, timeline) = runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = server.client_builder().build().await;
            let room = server.sync_joined_room(&client, room_id!("!poll:localhost")).await;
            server.mock_room_state_encryption().plain().mount().await;
            room.latest_encryption_state().await.unwrap();
            server
                .mock_room_send()
                .with_delay(Duration::from_secs(3)).ok(event_id!("$late"))
                .mount()
                .await;
            let timeline = TimelineBuilder::new(&room).build().await.expect("timeline");
            (server, client, room, Arc::new(timeline))
        });
        let events = Arc::new(Mutex::new(VecDeque::new()));
        let registry = Arc::new(TimelineRegistry::new(Arc::clone(&events)));
        registry.set_active_timeline_for_test(ROOM, timeline);
        registry
            .send_poll_response(
                &runtime, client.clone(), ROOM.to_owned(), String::new(),
                "$pollstart:localhost".to_owned(), vec!["blue".to_owned()], 11,
            )
            .expect("a live timeline takes the vote");
        let deadline = Instant::now() + Duration::from_secs(8);
        loop {
            let acked = of_type(&events, "acked_send_result");
            if acked.iter().any(|e| e["category"] == "pending") {
                break;
            }
            assert!(Instant::now() < deadline, "the unanswered vote was not reported uncertain");
            std::thread::sleep(Duration::from_millis(20));
        }
        let acked = of_type(&events, "acked_send_result");
        let uncertain = acked
            .iter()
            .find(|e| e["category"] == "pending")
            .expect("no uncertain outcome");
        assert_eq!(uncertain["op_id"], 11);
        assert_eq!(uncertain["ok"], false);
        // The vote was observed, not withdrawn: its echo stays queued and no
        // redaction dependent is created.
        let (echoes, deps) = runtime.block_on(async {
            let echoes = room.send_queue().subscribe().await.unwrap().0;
            let deps = client
                .state_store()
                .load_dependent_queued_requests(room.room_id())
                .await
                .expect("state store");
            (echoes, deps)
        });
        assert!(!echoes.is_empty(), "the uncertain vote was withdrawn from the queue");
        assert!(deps.is_empty(), "the uncertain vote queued a redaction");
        registry.shutdown(&runtime);
    }
}

#[cfg(test)]
mod attachment_handoff_tests {
    use super::{ActiveTimeline, TimelineRegistry};
    use matrix_sdk::ruma::{event_id, mxc_uri, room_id};
    use matrix_sdk::send_queue::RoomSendQueueUpdate;
    use matrix_sdk::test_utils::mocks::MatrixMockServer;
    use matrix_sdk_ui::timeline::{AttachmentSource, TimelineBuilder};
    use serde_json::Value;
    use std::collections::VecDeque;
    use std::sync::atomic::AtomicBool;
    use std::sync::{Arc, Mutex};
    use std::time::Duration;

    const ROOM: &str = "!attach:localhost";

    fn results(events: &Mutex<VecDeque<String>>, kind: &str) -> Vec<Value> {
        events
            .lock()
            .unwrap()
            .iter()
            .filter_map(|e| serde_json::from_str::<Value>(e).ok())
            .filter(|e| e["type"] == kind)
            .collect()
    }

    #[test]
    fn attachment_send_result_carries_the_local_echo_transaction_id() {
        let runtime = tokio::runtime::Builder::new_multi_thread()
            .worker_threads(2)
            .enable_all()
            .build()
            .expect("runtime");
        let (_server, client, room, timeline) = runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = server.client_builder().build().await;
            server.mock_room_state_encryption().plain().mount().await;
            server
                .mock_authenticated_media_config()
                .ok_default()
                .mount()
                .await;
            server
                .mock_upload()
                .ok(mxc_uri!("mxc://localhost/handoff"))
                .mount()
                .await;
            server
                .mock_room_send()
                .ok(event_id!("$handoff"))
                .mount()
                .await;
            let room = server
                .sync_joined_room(&client, room_id!("!attach:localhost"))
                .await;
            room.latest_encryption_state().await.unwrap();
            let timeline = TimelineBuilder::new(&room)
                .build()
                .await
                .expect("timeline");
            (server, client, room, Arc::new(timeline))
        });
        let events = Arc::new(Mutex::new(VecDeque::new()));
        let registry = Arc::new(TimelineRegistry::new(Arc::clone(&events)));
        registry.set_active_timeline_for_test(ROOM, timeline);
        let (echoes, mut updates) = runtime
            .block_on(async { room.send_queue().subscribe().await })
            .expect("queue snapshot");
        assert!(echoes.is_empty());
        registry
            .send_attachment(
                &runtime,
                ROOM.to_owned(),
                AttachmentSource::Data {
                    bytes: b"reviewed bytes".to_vec(),
                    filename: "note.txt".to_owned(),
                },
                "text/plain".to_owned(),
                None,
                None,
                None,
                None,
                9,
            )
            .expect("a live timeline takes the attachment");
        let (echoed, reported) = runtime.block_on(async {
            tokio::time::timeout(Duration::from_secs(10), async {
                let echoed = loop {
                    if let RoomSendQueueUpdate::NewLocalEvent(echo) =
                        updates.recv().await.expect("queue update")
                    {
                        break echo.transaction_id.to_string();
                    }
                };
                let reported = loop {
                    let reported = results(&events, "attachment_send_result");
                    if !reported.is_empty() {
                        break reported;
                    }
                    tokio::time::sleep(Duration::from_millis(20)).await;
                };
                (echoed, reported)
            })
            .await
            .expect("the attachment must produce a local echo and a result")
        });
        assert_eq!(reported.len(), 1);
        let result = &reported[0];
        assert_eq!(result["op_id"], 9);
        assert_eq!(result["accepted"], true);
        assert_eq!(result["ok"], true);
        assert_eq!(result["transaction_id"], echoed);
        assert_eq!(result["category"], "");
        registry.shutdown(&runtime);
        let _ = client;
    }
}

#[cfg(test)]
mod attachment_offline_handoff_tests {
    use super::TimelineRegistry;
    use matrix_sdk::ruma::room_id;
    use matrix_sdk::test_utils::mocks::MatrixMockServer;
    use matrix_sdk_ui::timeline::{AttachmentSource, TimelineBuilder};
    use serde_json::Value;
    use std::collections::VecDeque;
    use std::sync::{Arc, Mutex};
    use std::time::{Duration, Instant};

    const ROOM: &str = "!attach:localhost";

    fn results(events: &Mutex<VecDeque<String>>, kind: &str) -> Vec<Value> {
        events
            .lock()
            .unwrap()
            .iter()
            .filter_map(|e| serde_json::from_str::<Value>(e).ok())
            .filter(|e| e["type"] == kind)
            .collect()
    }

    #[test]
    fn offline_attachment_send_result_carries_the_local_echo_transaction_id() {
        let runtime = tokio::runtime::Builder::new_multi_thread()
            .worker_threads(2)
            .enable_all()
            .build()
            .expect("runtime");
        let (_server, client, room, timeline) = runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = server.client_builder().build().await;
            client.event_cache().expect("event cache");
            let room = server
                .sync_joined_room(&client, room_id!("!attach:localhost"))
                .await;
            server.mock_room_state_encryption().plain().mount().await;
            server.mock_authenticated_media_config().ok_default().mount().await;
            room.latest_encryption_state().await.unwrap();
            let timeline = TimelineBuilder::new(&room)
                .build()
                .await
                .expect("timeline");
            (server, client, room, Arc::new(timeline))
        });
        let events = Arc::new(Mutex::new(VecDeque::new()));
        let registry = Arc::new(TimelineRegistry::new(Arc::clone(&events)));
        registry.set_active_timeline_for_test(ROOM, timeline);
        let (_, mut updates) = runtime
            .block_on(async { room.send_queue().subscribe().await })
            .unwrap();
        registry
            .send_attachment(
                &runtime,
                ROOM.to_owned(),
                AttachmentSource::Data {
                    bytes: b"reviewed bytes".to_vec(),
                    filename: "note.txt".to_owned(),
                },
                "text/plain".to_owned(),
                None,
                None,
                None,
                None,
                9,
            )
            .expect("a live timeline takes the attachment");
        let deadline = Instant::now() + Duration::from_secs(10);
        let mut echo_txn = None;
        loop {
            if echo_txn.is_none() {
                if let Ok(Ok(update)) = runtime.block_on(async {
                    tokio::time::timeout(Duration::from_millis(20), updates.recv()).await
                }) {
                    if let matrix_sdk::send_queue::RoomSendQueueUpdate::NewLocalEvent(echo) = update {
                        echo_txn = Some(echo.transaction_id.to_string());
                    }
                }
            }
            if echo_txn.is_some() && !results(&events, "attachment_send_result").is_empty() {
                break;
            }
            assert!(
                Instant::now() < deadline,
                "the attachment send was never answered"
            );
            std::thread::sleep(Duration::from_millis(20));
        }
        let echoed = echo_txn.expect("the queue emitted no local echo");
        let reported = results(&events, "attachment_send_result");
        let result = &reported[0];
        assert_eq!(result["op_id"], 9);
        assert_eq!(result["accepted"], true);
        assert_eq!(result["ok"], true);
        assert_eq!(result["transaction_id"], echoed);
        assert_eq!(result["category"], "");
        registry.shutdown(&runtime);
        let _ = client;
    }
}


/// Plain thread message through the thread-focused send path; answered by
/// `acked_send_result`.
#[no_mangle]
pub unsafe extern "C" fn mx_rust_thread_send_text_acked(
    ptr: *mut std::ffi::c_void,
    room_id: *const std::ffi::c_char,
    root_event_id: *const std::ffi::c_char,
    body: *const std::ffi::c_char,
    op_id: u64,
) -> *mut std::ffi::c_char {
    crate::ffi_string(|| {
        let bridge = unsafe { crate::bridge(ptr)? };
        let room_id = unsafe { crate::cstr_arg(room_id) }?;
        let root = unsafe { crate::cstr_arg(root_event_id) }?;
        let body = unsafe { crate::cstr_arg(body) }?;
        if op_id == 0 || body.trim().is_empty() {
            return Err("invalid_arguments".to_owned());
        }
        let Some(client) = bridge.client.lock().ok().and_then(|g| g.clone()) else {
            return Err("Rust SDK session is not logged in.".to_owned());
        };
        bridge
            .timelines
            .send_thread_text_op(
                &bridge.runtime, client, room_id, root, body, None, Vec::new(),
                SendBodySpec::default(), op_id,
            )
            .map(|_| String::new())
    })
}

/// Plain room message through the room's send queue; answered by
/// `acked_send_result`.
#[no_mangle]
pub unsafe extern "C" fn mx_rust_send_text_acked(
    ptr: *mut std::ffi::c_void,
    room_id: *const std::ffi::c_char,
    body: *const std::ffi::c_char,
    op_id: u64,
) -> *mut std::ffi::c_char {
    crate::ffi_string(|| {
        let bridge = unsafe { crate::bridge(ptr)? };
        let room_id = unsafe { crate::cstr_arg(room_id) }?;
        let body = unsafe { crate::cstr_arg(body) }?;
        if op_id == 0 || body.trim().is_empty() {
            return Err("invalid_arguments".to_owned());
        }
        let Some(client) = bridge.client.lock().ok().and_then(|g| g.clone()) else {
            return Err("Rust SDK session is not logged in.".to_owned());
        };
        let room = crate::rooms::joined_room(&client, &room_id)?;
        bridge
            .timelines
            .send_room_text_op(&bridge.runtime, room, room_id, body, op_id);
        Ok(String::new())
    })
}

#[cfg(test)]
mod hidden_event_tests {
    use super::{event_item_to_json, hidden_thread_replies, shown_by_filter,
        HiddenReplies, HiddenReplySource, TimelineRegistry, HIDDEN_THREAD_REPLIES};
    use matrix_sdk::ruma::api::client::sync::sync_events::msc4186 as v5;
    use matrix_sdk::ruma::events::AnySyncTimelineEvent;
    use matrix_sdk::ruma::{device_id, event_id, room_id, user_id};
    use matrix_sdk::ruma::room_version_rules::RoomVersionRules;
    use matrix_sdk::ruma::serde::Raw;
    use matrix_sdk::test_utils::mocks::MatrixMockServer;
    use matrix_sdk_base::RequestedRequiredStates;
    use matrix_sdk_ui::timeline::{Timeline, TimelineBuilder, TimelineFocus};
    use serde_json::{json, Value};
    use std::collections::{HashMap, VecDeque};
    use std::sync::{Arc, Mutex};
    use std::time::Duration;

    #[tokio::test]
    async fn a_cached_thread_preview_cannot_cross_accounts() {
        let server = MatrixMockServer::new().await;
        let first = server.client_builder().build().await;
        let second = server.client_builder()
            .logged_in_with_token(
                "synthetic-preview-session".to_owned(),
                user_id!("@other:localhost").to_owned(),
                device_id!("SECOND").to_owned(),
            )
            .build().await;
        let room_id = room_id!("!preview-scope:localhost");
        let first_room = server.sync_joined_room(&first, room_id).await;
        let second_room = server.sync_joined_room(&second, room_id).await;
        let root = event_id!("$preview-scope");
        let key = (1, 0, String::new());
        let answer = Arc::new(HiddenReplies {
            hidden: 0,
            latest: Some(serde_json::Map::from_iter([(
                "thread_latest_preview".to_owned(), "private result".into(),
            )])),
        });
        HIDDEN_THREAD_REPLIES.lock().unwrap().push_back((
            HiddenReplySource::new(&first_room, root.as_str()).unwrap(),
            key.clone(),
            answer,
            None,
        ));

        let first = hidden_thread_replies(&first_room, root, key.clone(), None).await;
        let second = hidden_thread_replies(&second_room, root, key, None).await;
        HIDDEN_THREAD_REPLIES.lock().unwrap().retain(|(source, _, _, _)| {
            source.root != root.as_str()
        });
        assert_eq!(
            first.unwrap().latest.as_ref().unwrap()["thread_latest_preview"],
            "private result"
        );
        assert!(second.is_none());
    }

    const ROOT: &str = "$root:hidden.example";

    fn wire(id: &str, kind: &str, content: Value) -> Value {
        json!({
            "type": kind, "event_id": id, "sender": "@bob:hidden.example",
            "origin_server_ts": 1_790_000_000_000u64, "content": content,
        })
    }

    fn parsed(value: Value) -> AnySyncTimelineEvent {
        serde_json::from_value(value).expect("the wire event deserializes")
    }

    fn hangup() -> Value {
        wire("$hangup:hidden.example", "m.call.hangup",
             json!({ "call_id": "c1", "version": "1", "party_id": "p" }))
    }
    fn verification_done() -> Value {
        wire("$done:hidden.example", "m.key.verification.done",
             json!({ "m.relates_to": { "rel_type": "m.reference", "event_id": "$req" } }))
    }
    fn custom() -> Value {
        wire("$custom:hidden.example", "com.example.widget_ping", json!({ "n": 1 }))
    }
    fn threaded_custom() -> Value {
        wire("$threaded:hidden.example", "com.example.widget_ping",
             json!({ "m.relates_to": { "rel_type": "m.thread", "event_id": ROOT } }))
    }

    #[test]
    fn hidden_types_are_admitted_only_with_the_setting_on() {
        let rules = RoomVersionRules::V11;
        for event in [hangup(), verification_done(), custom()] {
            let kind = event["type"].as_str().unwrap().to_owned();
            assert!(!shown_by_filter(&parsed(event.clone()), &rules, false), "{kind} shown while off");
            assert!(shown_by_filter(&parsed(event), &rules, true), "{kind} still hidden while on");
        }
    }

    #[test]
    fn rtc_membership_and_redacted_reactions_stay_out_with_the_setting_on() {
        let rules = RoomVersionRules::V11;
        let mut member = wire("$m:hidden.example", "org.matrix.msc3401.call.member",
                              json!({ "memberships": [] }));
        member["state_key"] = json!("@bob:hidden.example");
        assert!(!shown_by_filter(&parsed(member), &rules, true));
        let mut reaction = wire("$r:hidden.example", "m.reaction", json!({}));
        reaction["unsigned"] = json!({ "redacted_because": {
            "type": "m.room.redaction", "event_id": "$x", "sender": "@bob:hidden.example",
            "origin_server_ts": 1u64, "redacts": "$r:hidden.example",
            "content": { "redacts": "$r:hidden.example" } } });
        assert!(!shown_by_filter(&parsed(reaction), &rules, true));
    }

    #[test]
    fn a_reaction_is_never_shown_by_the_filter_even_with_hidden_events_on() {
        let rules = RoomVersionRules::V11;
        let reaction = wire("$r:hidden.example", "m.reaction",
            json!({ "m.relates_to": { "rel_type": "m.annotation",
                "event_id": ROOT, "key": "mxc://hidden.example/emoji" } }));
        assert!(!shown_by_filter(&parsed(reaction.clone()), &rules, false));
        assert!(!shown_by_filter(&parsed(reaction), &rules, true));
    }

    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn a_malformed_mxc_reaction_never_becomes_an_unsupported_row() {
        let mxc = "mxc://hidden.example/T22SMILE";
        let malformed = wire("$badreact:hidden.example", "m.reaction",
            json!({ "m.relates_to": { "type": "m.annotation",
                "event_id": ROOT, "key": mxc } }));
        let valid = wire("$goodreact:hidden.example", "m.reaction",
            json!({ "m.relates_to": { "rel_type": "m.annotation",
                "event_id": ROOT, "key": mxc } }));
        for show_hidden in [false, true] {
            let (_timeline, rows) = live_timeline_of(vec![
                wire(ROOT, "m.room.message", json!({ "msgtype": "m.text", "body": "root" })),
                malformed.clone(),
                valid.clone(),
                wire("$after:hidden.example", "m.room.message",
                     json!({ "msgtype": "m.text", "body": "after" })),
            ], show_hidden).await;
            for (id, row) in &rows {
                assert_ne!(row["body"], "[unsupported event]",
                           "show_hidden={show_hidden} {id} became an unsupported row: {row}");
            }
            if let Some((_, bad)) = rows.iter().find(|(id, _)| id == "$badreact:hidden.example") {
                assert_eq!(bad["msgtype"], "state", "{bad}");
                assert_eq!(bad["state_kind"], "hidden_event", "{bad}");
                assert_eq!(bad["state_target"], "m.reaction", "{bad}");
            }
            let root_row = &rows.iter().find(|(id, _)| id == ROOT)
                .unwrap_or_else(|| panic!("root row missing: {rows:?}")).1;
            let reactions = root_row["reactions"].as_array()
                .unwrap_or_else(|| panic!("valid mxc reaction did not fold: {root_row}"));
            assert_eq!(reactions.len(), 1, "{root_row}");
            assert_eq!(reactions[0]["key"], mxc, "{root_row}");
            assert_eq!(reactions[0]["senders"], json!(["@bob:hidden.example"]), "{root_row}");
        }
    }

    async fn live_timeline(show_hidden: bool) -> (Timeline, Vec<(String, Value)>) {
        live_timeline_of(
            vec![
                wire(ROOT, "m.room.message", json!({ "msgtype": "m.text", "body": "root" })),
                hangup(),
                custom(),
                threaded_custom(),
                wire("$after:hidden.example", "m.room.message", json!({ "msgtype": "m.text", "body": "after" })),
            ],
            show_hidden,
        )
        .await
    }

    async fn live_timeline_of(events: Vec<Value>, show_hidden: bool) -> (Timeline, Vec<(String, Value)>) {
        let server = MatrixMockServer::new().await;
        let client = server.client_builder().build().await;
        let room = room_id!("!hidden:hidden.example");
        let mut response = v5::Response::new("pos-1".to_owned());
        let mut entry = v5::response::Room::default();
        entry.timeline = events
            .iter()
            .map(|v| Raw::from_json_string(v.to_string()).unwrap())
            .collect();
        response.rooms.insert(room.to_owned(), entry);
        client
            .process_sliding_sync_test_helper(&response, &RequestedRequiredStates::default())
            .await
            .expect("sync processed");
        let room = client.get_room(room).expect("room known");
        let timeline = TimelineBuilder::new(&room)
            .event_filter(move |e, r| shown_by_filter(e, r, show_hidden))
            .with_focus(TimelineFocus::Live { hide_threaded_events: true })
            .build()
            .await
            .expect("timeline");
        let mut rows = Vec::new();
        for _ in 0..100 {
            let items = timeline.items().await;
            rows = items
                .iter()
                .filter_map(|item| {
                    let event = item.as_event()?;
                    let registry = TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new())));
                    let row = event_item_to_json(
                        &item.unique_id().0, event, room.room_id().as_str(), "@me:hidden.example", &registry,
                    );
                    Some((row["event_id"].as_str().unwrap_or_default().to_owned(), row))
                })
                .collect();
            if rows.iter().any(|(id, _)| id == "$after:hidden.example") {
                break;
            }
            tokio::time::sleep(Duration::from_millis(50)).await;
        }
        (timeline, rows)
    }

    #[test]
    fn thread_poll_voters_come_from_the_open_thread_timeline() {
        let runtime = tokio::runtime::Builder::new_multi_thread()
            .worker_threads(2)
            .enable_all()
            .build()
            .expect("runtime");
        let timeline = runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = server.client_builder().build().await;
            client.event_cache().expect("event cache");
            let room_id = room_id!("!threadpoll:localhost");
            let poll_id = "$tpoll:localhost";
            let root = ROOT;
            let mut response = v5::Response::new("pos-1".to_owned());
            let mut entry = v5::response::Room::default();
            entry.timeline = vec![
                Raw::from_json_string(wire(root, "m.room.message",
                    json!({"msgtype": "m.text", "body": "root"})).to_string()).unwrap(),
                Raw::from_json_string(json!({
                    "type": "org.matrix.msc3381.poll.start",
                    "event_id": poll_id, "sender": "@alice:hidden.example",
                    "origin_server_ts": 1_790_000_000_001u64,
                    "content": {
                        "org.matrix.msc3381.poll.start": {
                            "question": {"org.matrix.msc1767.text": "When?"},
                            "kind": "org.matrix.msc3381.poll.disclosed",
                            "max_selections": 1,
                            "answers": [{"id": "a", "org.matrix.msc1767.text": "A"}]
                        },
                        "m.relates_to": {
                            "rel_type": "m.thread", "event_id": root,
                            "is_falling_back": true,
                            "m.in_reply_to": {"event_id": root}
                        }
                    }
                }).to_string()).unwrap(),
                Raw::from_json_string(json!({
                    "type": "org.matrix.msc3381.poll.response",
                    "event_id": "$tvote:localhost", "sender": "@bob:hidden.example",
                    "origin_server_ts": 1_790_000_000_002u64,
                    "content": {
                        "org.matrix.msc3381.poll.response": {"answers": ["a"]},
                        "m.relates_to": {"rel_type": "m.reference", "event_id": poll_id}
                    }
                }).to_string()).unwrap(),
            ];
            response.rooms.insert(room_id.to_owned(), entry);
            client.process_sliding_sync_test_helper(
                &response, &RequestedRequiredStates::default()).await.expect("sync");
            let room = client.get_room(room_id).expect("room");
            let timeline = TimelineBuilder::new(&room)
                .with_focus(TimelineFocus::Thread {
                    thread_id: matrix_sdk::ruma::EventId::parse(root)
                        .expect("root id"),
                })
                .build().await.expect("thread timeline");
            for _ in 0..100 {
                if timeline.items().await.iter().any(|item| {
                    item.as_event().and_then(|e| e.event_id())
                        .map(|id| id.as_str() == poll_id).unwrap_or(false)
                }) {
                    break;
                }
                tokio::time::sleep(Duration::from_millis(20)).await;
            }
            timeline
        });
        let registry = Arc::new(TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new()))));
        registry.thread_views.lock().unwrap().insert(
            ("!threadpoll:localhost".to_owned(), ROOT.to_owned()),
            super::ActiveThread {
                room_id: "!threadpoll:localhost".to_owned(),
                root_event_id: ROOT.to_owned(),
                thread_gen: 0,
                timeline: Some(Arc::new(timeline)),
                task: None,
                pagination_busy: Arc::new(std::sync::atomic::AtomicBool::new(false)),
                reached_start: Arc::new(std::sync::atomic::AtomicBool::new(false)),
                clear_epoch: Arc::new(std::sync::atomic::AtomicU64::new(0)),
            },
        );
        let voters = registry
            .poll_voters(&runtime, "!threadpoll:localhost", ROOT, "$tpoll:localhost")
            .expect("voters");
        let value: Value = serde_json::from_str(&voters).expect("json");
        assert_eq!(value["a"], json!(["@bob:hidden.example"]));
        let wrong = registry
            .poll_voters(&runtime, "!threadpoll:localhost", "$other:localhost",
                         "$tpoll:localhost")
            .expect("wrong root");
        assert_eq!(wrong, "{}");
    }

    #[test]
    fn room_poll_voters_come_from_the_open_room_timeline() {
        let runtime = tokio::runtime::Builder::new_multi_thread()
            .worker_threads(2)
            .enable_all()
            .build()
            .expect("runtime");
        let timeline = runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = server.client_builder().build().await;
            client.event_cache().expect("event cache");
            let room_id = room_id!("!roompoll:localhost");
            let poll_id = "$rpoll:localhost";
            let mut response = v5::Response::new("pos-1".to_owned());
            let mut entry = v5::response::Room::default();
            entry.timeline = vec![
                Raw::from_json_string(json!({
                    "type": "org.matrix.msc3381.poll.start",
                    "event_id": poll_id, "sender": "@alice:hidden.example",
                    "origin_server_ts": 1_790_000_000_001u64,
                    "content": {
                        "org.matrix.msc3381.poll.start": {
                            "question": {"org.matrix.msc1767.text": "When?"},
                            "kind": "org.matrix.msc3381.poll.disclosed",
                            "max_selections": 1,
                            "answers": [{"id": "a", "org.matrix.msc1767.text": "A"}]
                        }
                    }
                }).to_string()).unwrap(),
                Raw::from_json_string(json!({
                    "type": "org.matrix.msc3381.poll.response",
                    "event_id": "$rvote:localhost", "sender": "@bob:hidden.example",
                    "origin_server_ts": 1_790_000_000_002u64,
                    "content": {
                        "org.matrix.msc3381.poll.response": {"answers": ["a"]},
                        "m.relates_to": {"rel_type": "m.reference", "event_id": poll_id}
                    }
                }).to_string()).unwrap(),
            ];
            response.rooms.insert(room_id.to_owned(), entry);
            client.process_sliding_sync_test_helper(
                &response, &RequestedRequiredStates::default()).await.expect("sync");
            let room = client.get_room(room_id).expect("room");
            let timeline = TimelineBuilder::new(&room)
                .build().await.expect("room timeline");
            for _ in 0..100 {
                if timeline.items().await.iter().any(|item| {
                    item.as_event().and_then(|e| e.event_id())
                        .map(|id| id.as_str() == poll_id).unwrap_or(false)
                }) {
                    break;
                }
                tokio::time::sleep(Duration::from_millis(20)).await;
            }
            timeline
        });
        let registry = Arc::new(TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new()))));
        registry.set_active_timeline_for_test(
            "!roompoll:localhost", Arc::new(timeline));
        let voters = registry
            .poll_voters(&runtime, "!roompoll:localhost", "", "$rpoll:localhost")
            .expect("voters");
        let value: Value = serde_json::from_str(&voters).expect("json");
        assert_eq!(value["a"], json!(["@bob:hidden.example"]));
        let wrong_room = registry
            .poll_voters(&runtime, "!other:localhost", "", "$rpoll:localhost")
            .expect("wrong room");
        assert_eq!(wrong_room, "{}");
    }

    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn the_live_timeline_shows_hidden_rows_only_with_the_setting_on() {
        let (_off_timeline, off) = live_timeline(false).await;
        let mut off_ids: Vec<&str> = off.iter().map(|(id, _)| id.as_str()).collect();
        off_ids.sort_unstable();
        off_ids.dedup();
        assert_eq!(off_ids, ["$after:hidden.example", ROOT]);

        let (_on_timeline, on) = live_timeline(true).await;
        let on_ids: Vec<&str> = on.iter().map(|(id, _)| id.as_str()).collect();
        assert!(on_ids.contains(&"$hangup:hidden.example"), "{on_ids:?}");
        assert!(on_ids.contains(&"$custom:hidden.example"), "{on_ids:?}");
        if let Some((_, threaded)) = on.iter().find(|(id, _)| id == "$threaded:hidden.example") {
            assert_eq!(threaded["thread_root_id"], ROOT,
                       "a hidden thread reply must name its thread so main can drop it");
        }
        assert!(on.iter().filter(|(id, _)| id != "$threaded:hidden.example")
                    .all(|(_, row)| row.get("thread_root_id").is_none()));
        for (id, kind) in [("$hangup:hidden.example", "m.call.hangup"),
                           ("$custom:hidden.example", "com.example.widget_ping")] {
            let row = &on.iter().find(|(i, _)| i == id).unwrap().1;
            assert_eq!(row["msgtype"], "state");
            assert_eq!(row["state_kind"], "hidden_event");
            assert_eq!(row["state_sentence"], "unsupported_event");
            assert_eq!(row["state_target"], kind);
            assert_eq!(row["body"], format!("Unsupported event ({kind})"));
            assert!(row.get("formatted_body").is_none());
        }
    }

    fn threaded_stable_poll() -> Value {
        wire("$tpoll:hidden.example", "m.poll.start", json!({
            "m.text": [{"body": "Threaded?"}],
            "m.poll": {"kind": "m.disclosed", "max_selections": 1,
                "question": {"m.text": [{"body": "Threaded?"}]},
                "answers": [{"m.id": "a", "m.text": [{"body": "Alpha"}]},
                            {"m.id": "b", "m.text": [{"body": "Beta"}]}]},
            "m.relates_to": {"rel_type": "m.thread", "event_id": ROOT,
                "is_falling_back": false, "m.in_reply_to": {"event_id": ROOT}},
        }))
    }

    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn a_threaded_stable_poll_never_becomes_a_main_timeline_row() {
        for show_hidden in [false, true] {
            let (_timeline, rows) = live_timeline_of(
                vec![
                    wire(ROOT, "m.room.message", json!({ "msgtype": "m.text", "body": "root" })),
                    threaded_stable_poll(),
                    wire("$after:hidden.example", "m.room.message",
                         json!({ "msgtype": "m.text", "body": "after" })),
                ],
                show_hidden,
            )
            .await;
            let ids: Vec<&str> = rows.iter().map(|(id, _)| id.as_str()).collect();
            assert!(ids.contains(&ROOT), "{show_hidden}: {ids:?}");
            assert!(ids.contains(&"$after:hidden.example"), "{show_hidden}: {ids:?}");
            assert!(!ids.contains(&"$tpoll:hidden.example"),
                    "show_hidden={show_hidden}: threaded stable poll leaked as a main row: {rows:?}");
        }
    }

    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn poll_responses_and_ends_are_not_rows_in_the_main_timeline() {
        let server = MatrixMockServer::new().await;
        let client = server.client_builder().build().await;
        let room_id = room_id!("!pollrows:hidden.example");
        let reference = |target: &str| {
            json!({"rel_type": "m.reference", "event_id": target})
        };
        let events = vec![
            json!({
                "type": "org.matrix.msc3381.poll.start",
                "event_id": "$upoll:hidden.example", "sender": "@alice:hidden.example",
                "origin_server_ts": 1_790_000_000_001u64,
                "content": {
                    "org.matrix.msc1767.text": "Tea or coffee?",
                    "org.matrix.msc3381.poll.start": {
                        "question": {"org.matrix.msc1767.text": "Tea or coffee?"},
                        "kind": "org.matrix.msc3381.poll.disclosed",
                        "max_selections": 1,
                        "answers": [
                            {"id": "a", "org.matrix.msc1767.text": "Tea"},
                            {"id": "b", "org.matrix.msc1767.text": "Coffee"},
                        ],
                    },
                },
            }),
            json!({
                "type": "m.poll.start",
                "event_id": "$spoll:hidden.example", "sender": "@alice:hidden.example",
                "origin_server_ts": 1_790_000_000_002u64,
                "content": {
                    "m.text": [{"body": "Lunch?"}],
                    "m.poll": {"kind": "m.disclosed", "max_selections": 1,
                        "question": {"m.text": [{"body": "Lunch?"}]},
                        "answers": [
                            {"m.id": "a", "m.text": [{"body": "Pizza"}]},
                            {"m.id": "b", "m.text": [{"body": "Soup"}]},
                        ]},
                },
            }),
            json!({
                "type": "org.matrix.msc3381.poll.response",
                "event_id": "$uvote:hidden.example", "sender": "@bob:hidden.example",
                "origin_server_ts": 1_790_000_000_003u64,
                "content": {
                    "org.matrix.msc3381.poll.response": {"answers": ["a"]},
                    "m.relates_to": reference("$upoll:hidden.example"),
                },
            }),
            json!({
                "type": "m.poll.response",
                "event_id": "$svote:hidden.example", "sender": "@bob:hidden.example",
                "origin_server_ts": 1_790_000_000_004u64,
                "content": {
                    "m.selections": ["a"],
                    "m.relates_to": reference("$spoll:hidden.example"),
                },
            }),
            // Ends without their text field fail to deserialize in the SDK.
            json!({
                "type": "org.matrix.msc3381.poll.end",
                "event_id": "$uend:hidden.example", "sender": "@alice:hidden.example",
                "origin_server_ts": 1_790_000_000_005u64,
                "content": {"m.relates_to": reference("$upoll:hidden.example")},
            }),
            json!({
                "type": "m.poll.end",
                "event_id": "$send:hidden.example", "sender": "@alice:hidden.example",
                "origin_server_ts": 1_790_000_000_006u64,
                "content": {"m.relates_to": reference("$spoll:hidden.example")},
            }),
            json!({
                "type": "org.matrix.msc3381.poll.end",
                "event_id": "$uend2:hidden.example", "sender": "@alice:hidden.example",
                "origin_server_ts": 1_790_000_000_007u64,
                "content": {
                    "org.matrix.msc1767.text": "Ended",
                    "m.relates_to": reference("$upoll:hidden.example"),
                },
            }),
            json!({
                "type": "m.poll.end",
                "event_id": "$send2:hidden.example", "sender": "@alice:hidden.example",
                "origin_server_ts": 1_790_000_000_008u64,
                "content": {
                    "m.text": [{"body": "Ended"}],
                    "m.relates_to": reference("$spoll:hidden.example"),
                },
            }),
            wire("$after:hidden.example", "m.room.message",
                 json!({"msgtype": "m.text", "body": "after"})),
        ];
        let mut response = v5::Response::new("pos-1".to_owned());
        let mut entry = v5::response::Room::default();
        entry.timeline = events
            .iter()
            .map(|v| Raw::from_json_string(v.to_string()).unwrap())
            .collect();
        response.rooms.insert(room_id.to_owned(), entry);
        client
            .process_sliding_sync_test_helper(&response, &RequestedRequiredStates::default())
            .await
            .expect("sync processed");
        let room = client.get_room(room_id).expect("room known");
        let timeline = super::lightning_timeline_builder(&room)
            .with_focus(TimelineFocus::Live { hide_threaded_events: true })
            .build()
            .await
            .expect("timeline");
        let mut rows = Vec::new();
        for _ in 0..100 {
            let items = timeline.items().await;
            rows = items
                .iter()
                .filter_map(|item| {
                    let event = item.as_event()?;
                    let registry = TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new())));
                    let row = event_item_to_json(
                        &item.unique_id().0, event, room.room_id().as_str(),
                        "@me:hidden.example", &registry,
                    );
                    Some((row["event_id"].as_str().unwrap_or_default().to_owned(), row))
                })
                .collect();
            if rows.iter().any(|(id, _)| id == "$after:hidden.example") {
                break;
            }
            tokio::time::sleep(Duration::from_millis(50)).await;
        }
        let ids: Vec<&str> = rows.iter().map(|(id, _)| id.as_str()).collect();
        for shown in ["$upoll:hidden.example", "$spoll:hidden.example", "$after:hidden.example"] {
            assert!(ids.contains(&shown), "{shown} missing from {ids:?}");
        }
        for hidden in [
            "$uvote:hidden.example", "$svote:hidden.example",
            "$uend2:hidden.example", "$send2:hidden.example",
        ] {
            assert!(!ids.contains(&hidden), "{hidden} is a row: {ids:?}");
        }
        // The text-less ends fail to parse in the SDK, so they reach the
        // bridge as rows — marked poll relations the model omits.
        for (id, target) in [
            ("$uend:hidden.example", "org.matrix.msc3381.poll.end"),
            ("$send:hidden.example", "m.poll.end"),
        ] {
            let row = &rows.iter().find(|(row_id, _)| row_id == id)
                .unwrap_or_else(|| panic!("{id} missing from {ids:?}")).1;
            assert_eq!(row["poll_relation"], true, "{id}");
            assert_eq!(row["msgtype"], "state", "{id}");
            assert_eq!(row["state_kind"], "hidden_event", "{id}");
            assert_eq!(row["state_target"], target, "{id}");
        }
        assert!(rows.iter().all(|(_, row)| row["msgtype"] != "unsupported"
            && row["body"] != "[unsupported event]"), "{rows:?}");
        let unstable = &rows.iter().find(|(id, _)| id == "$upoll:hidden.example").unwrap().1;
        assert_eq!(unstable["poll_ended"], true, "the parseable end still aggregates");
        assert_eq!(unstable["poll_answers"][0]["count"], 1, "the vote still aggregates");
    }

    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn failed_to_parse_rows_outside_polls_are_unchanged() {
        let server = MatrixMockServer::new().await;
        let client = server.client_builder().build().await;
        let room_id = room_id!("!failedrows:hidden.example");
        let mut empty_name = wire("$name:hidden.example", "m.room.name", json!({}));
        empty_name["state_key"] = json!("");
        let events = vec![
            wire("$bad:hidden.example", "m.room.message", json!({})),
            empty_name,
            wire("$after:hidden.example", "m.room.message",
                 json!({"msgtype": "m.text", "body": "after"})),
        ];
        let mut response = v5::Response::new("pos-1".to_owned());
        let mut entry = v5::response::Room::default();
        entry.timeline = events
            .iter()
            .map(|v| Raw::from_json_string(v.to_string()).unwrap())
            .collect();
        response.rooms.insert(room_id.to_owned(), entry);
        client
            .process_sliding_sync_test_helper(&response, &RequestedRequiredStates::default())
            .await
            .expect("sync processed");
        let room = client.get_room(room_id).expect("room known");
        let timeline = super::lightning_timeline_builder(&room)
            .with_focus(TimelineFocus::Live { hide_threaded_events: true })
            .build()
            .await
            .expect("timeline");
        let mut rows = Vec::new();
        for _ in 0..100 {
            let items = timeline.items().await;
            rows = items
                .iter()
                .filter_map(|item| {
                    let event = item.as_event()?;
                    let registry = TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new())));
                    let row = event_item_to_json(
                        &item.unique_id().0, event, room.room_id().as_str(),
                        "@me:hidden.example", &registry,
                    );
                    Some((row["event_id"].as_str().unwrap_or_default().to_owned(), row))
                })
                .collect();
            if rows.iter().any(|(id, _)| id == "$after:hidden.example") {
                break;
            }
            tokio::time::sleep(Duration::from_millis(50)).await;
        }
        let bad = &rows.iter().find(|(id, _)| id == "$bad:hidden.example")
            .expect("the malformed message is still a row").1;
        assert_eq!(bad["msgtype"], "unsupported");
        assert_eq!(bad["body"], "[unsupported event]");
        assert!(bad.get("poll_relation").is_none(), "{bad}");
        let name = &rows.iter().find(|(id, _)| id == "$name:hidden.example")
            .expect("the empty room name is still a row").1;
        assert_eq!(name["msgtype"], "state");
        assert_eq!(name["state_kind"], "m.room.name");
        assert_eq!(name["state_sentence"], "room_name_removed");
    }

    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn an_ignored_senders_call_announcement_is_not_a_timeline_row() {
        let server = MatrixMockServer::new().await;
        let client = server.client_builder().build().await;
        let room_id = room_id!("!ignoredcall:hidden.example");
        let rtc = json!({
            "notification_type": "notification", "sender_ts": 1_790_000_000_000u64,
            "lifetime": 30_000, "m.mentions": {"user_ids": [], "room": true},
        });
        let mut ignored_announce =
            wire("$ignored-call:hidden.example", "m.rtc.notification", rtc.clone());
        ignored_announce["sender"] = json!("@carol:hidden.example");
        let mut ignored_state =
            wire("$ignored-state:hidden.example", "m.call", json!({}));
        ignored_state["sender"] = json!("@carol:hidden.example");
        ignored_state["state_key"] = json!("");
        let kept_announce =
            wire("$kept-call:hidden.example", "m.rtc.notification", rtc);
        let mut ignored_text = wire("$ignored-text:hidden.example", "m.room.message",
                                    json!({"msgtype": "m.text", "body": "still a row here"}));
        ignored_text["sender"] = json!("@carol:hidden.example");
        let events = vec![ignored_announce, ignored_state, kept_announce, ignored_text];
        let mut response = v5::Response::new("pos-1".to_owned());
        let mut entry = v5::response::Room::default();
        entry.timeline = events
            .iter()
            .map(|v| Raw::from_json_string(v.to_string()).unwrap())
            .collect();
        response.rooms.insert(room_id.to_owned(), entry);
        client
            .process_sliding_sync_test_helper(&response, &RequestedRequiredStates::default())
            .await
            .expect("sync processed");
        let room = client.get_room(room_id).expect("room known");
        let own = room.own_user_id().to_owned();
        let guard = crate::previewbackfill::RunGuard::new(own.clone());
        crate::previewbackfill::set_ignored(&own, &["@carol:hidden.example".to_owned()]);
        let timeline = super::lightning_timeline_builder(&room)
            .with_focus(TimelineFocus::Live { hide_threaded_events: true })
            .build()
            .await
            .expect("timeline");
        let mut rows = Vec::new();
        for _ in 0..100 {
            let items = timeline.items().await;
            rows = items
                .iter()
                .filter_map(|item| {
                    let event = item.as_event()?;
                    let registry = TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new())));
                    let row = event_item_to_json(
                        &item.unique_id().0, event, room.room_id().as_str(),
                        own.as_str(), &registry,
                    );
                    Some((row["event_id"].as_str().unwrap_or_default().to_owned(), row))
                })
                .collect();
            if rows.iter().any(|(id, _)| id == "$ignored-text:hidden.example") {
                break;
            }
            tokio::time::sleep(Duration::from_millis(50)).await;
        }
        crate::previewbackfill::set_ignored(&own, &[]);
        drop(guard);
        let ids: Vec<&str> = rows.iter().map(|(id, _)| id.as_str()).collect();
        assert!(!ids.contains(&"$ignored-call:hidden.example"), "{ids:?}");
        assert!(!ids.contains(&"$ignored-state:hidden.example"), "{ids:?}");
        let kept = &rows.iter().find(|(row_id, _)| row_id == "$kept-call:hidden.example")
            .unwrap_or_else(|| panic!("the kept call announcement is missing: {ids:?}")).1;
        assert_eq!(kept["msgtype"], "call");
        assert_eq!(kept["call_kind"], "notification");
        assert!(ids.contains(&"$ignored-text:hidden.example"), "{ids:?}");
    }

    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn a_decrypted_stable_poll_response_and_end_are_omitted_rows() {
        use matrix_sdk::ruma::{device_id, user_id};
        use matrix_sdk_base::crypto::{EncryptionSettings, OlmMachine};

        async fn sealed(
            machine: &OlmMachine,
            room: &matrix_sdk::ruma::RoomId,
            mut event: Value,
            event_type: &str,
        ) -> Value {
            let content = Raw::from_json_string(event["content"].to_string()).unwrap();
            let sealed = machine
                .encrypt_room_event_raw(room, event_type, &content)
                .await
                .expect("encrypt");
            event["type"] = json!("m.room.encrypted");
            event["content"] = serde_json::from_str(sealed.content.json().get()).unwrap();
            event
        }

        let server = MatrixMockServer::new().await;
        let client = server
            .client_builder()
            .on_builder(|b| b.with_encryption_settings(crate::encryption_settings()))
            .build()
            .await;
        client.encryption().wait_for_e2ee_initialization_tasks().await;
        let room_id = room_id!("!pollenc:hidden.example");
        let alice = OlmMachine::new(
            user_id!("@alice:hidden.example"), device_id!("ALICEDEVICE")).await;
        alice
            .share_room_key(room_id, std::iter::empty(), EncryptionSettings::default())
            .await
            .expect("alice room key");
        let bob = OlmMachine::new(
            user_id!("@bob:hidden.example"), device_id!("BOBDEVICE")).await;
        bob.share_room_key(room_id, std::iter::empty(), EncryptionSettings::default())
            .await
            .expect("bob room key");

        let reference = json!({"rel_type": "m.reference",
                               "event_id": "$spoll:hidden.example"});
        let vote = sealed(&bob, room_id, json!({
            "type": "m.poll.response",
            "event_id": "$svote:hidden.example", "sender": "@bob:hidden.example",
            "origin_server_ts": 1_790_000_000_002u64,
            "content": {"m.selections": ["a"], "m.relates_to": reference.clone()},
        }), "m.poll.response").await;
        let end = sealed(&alice, room_id, json!({
            "type": "m.poll.end",
            "event_id": "$send:hidden.example", "sender": "@alice:hidden.example",
            "origin_server_ts": 1_790_000_000_003u64,
            "content": {"m.text": [{"body": "Ended"}], "m.relates_to": reference},
        }), "m.poll.end").await;
        let events = vec![
            json!({
                "type": "m.poll.start",
                "event_id": "$spoll:hidden.example", "sender": "@alice:hidden.example",
                "origin_server_ts": 1_790_000_000_001u64,
                "content": {
                    "m.text": [{"body": "Lunch?"}],
                    "m.poll": {"kind": "m.disclosed", "max_selections": 1,
                        "question": {"m.text": [{"body": "Lunch?"}]},
                        "answers": [
                            {"m.id": "a", "m.text": [{"body": "Pizza"}]},
                            {"m.id": "b", "m.text": [{"body": "Soup"}]},
                        ]},
                },
            }),
            vote,
            end,
            json!({
                "type": "m.room.message",
                "event_id": "$after:hidden.example", "sender": "@bob:hidden.example",
                "origin_server_ts": 1_790_000_000_004u64,
                "content": {"msgtype": "m.text", "body": "after"},
            }),
        ];
        let mut response = v5::Response::new("pos-1".to_owned());
        let mut entry = v5::response::Room::default();
        entry.required_state = vec![Raw::from_json_string(
            json!({
                "type": "m.room.encryption", "state_key": "",
                "event_id": "$encryption", "origin_server_ts": 1_790_000_000_000u64,
                "sender": "@alice:hidden.example",
                "content": {"algorithm": "m.megolm.v1.aes-sha2"},
            }).to_string(),
        ).unwrap()];
        entry.timeline = events
            .iter()
            .map(|v| Raw::from_json_string(v.to_string()).unwrap())
            .collect();
        response.rooms.insert(room_id.to_owned(), entry);
        client
            .process_sliding_sync_test_helper(&response, &RequestedRequiredStates::default())
            .await
            .expect("sync processed");
        let room = client.get_room(room_id).expect("room known");
        let timeline = super::lightning_timeline_builder(&room)
            .with_focus(TimelineFocus::Live { hide_threaded_events: true })
            .build()
            .await
            .expect("timeline");

        let rows_of = |items: &matrix_sdk_ui::eyeball_im::Vector<
            Arc<matrix_sdk_ui::timeline::TimelineItem>,
        >| {
            items
                .iter()
                .filter_map(|item| {
                    let event = item.as_event()?;
                    let registry = TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new())));
                    let row = event_item_to_json(
                        &item.unique_id().0, event, room.room_id().as_str(),
                        "@me:hidden.example", &registry,
                    );
                    Some((row["event_id"].as_str().unwrap_or_default().to_owned(), row))
                })
                .collect::<Vec<(String, Value)>>()
        };
        let relations = ["$svote:hidden.example", "$send:hidden.example"];
        let deadline = std::time::Instant::now() + Duration::from_secs(10);
        let mut rows = Vec::new();
        loop {
            rows = rows_of(&timeline.items().await);
            if rows.iter().any(|(id, _)| id == "$after:hidden.example") {
                break;
            }
            assert!(std::time::Instant::now() < deadline, "the room never loaded: {rows:?}");
            tokio::time::sleep(Duration::from_millis(50)).await;
        }
        for id in relations {
            let row = &rows.iter().find(|(row_id, _)| row_id == id)
                .unwrap_or_else(|| panic!("{id} is not a placeholder yet: {rows:?}")).1;
            assert_eq!(row["msgtype"], "encrypted", "{id} must start undecryptable");
        }

        for machine in [&alice, &bob] {
            let keys = machine.store().export_room_keys(|_| true).await.expect("export");
            let guard = client.olm_machine_for_testing().await;
            guard
                .as_ref()
                .expect("olm machine")
                .store()
                .import_exported_room_keys(keys, |_, _| {})
                .await
                .expect("import");
        }

        let registry = TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new())));
        let mut watch = crate::stablepoll::Watch::default();
        let mut poll_ids: Vec<String> = Vec::new();
        let rendered = loop {
            let items = timeline.items().await;
            let fresh = watch.observe(items.iter());
            if !fresh.is_empty() {
                poll_ids = fresh;
            }
            if !poll_ids.is_empty() {
                watch.refresh(&room, &registry.stable_poll_tallies, &poll_ids, || true).await;
            }
            rows = rows_of(&items);
            let settled = !poll_ids.is_empty()
                && !rows.iter().any(|(id, row)| relations.contains(&id.as_str())
                    && row["msgtype"] == "encrypted");
            if settled {
                if let Some(item) = items.iter().find(|item| {
                    item.as_event().and_then(|e| e.event_id())
                        .map(|id| id.as_str() == "$spoll:hidden.example").unwrap_or(false)
                }) {
                    let event = item.as_event().unwrap();
                    let row = event_item_to_json(
                        &item.unique_id().0, event, room.room_id().as_str(),
                        "@me:hidden.example", &registry,
                    );
                    if row["poll_ended"] == true && row["poll_total_voters"] == 1 {
                        break row;
                    }
                }
            }
            assert!(std::time::Instant::now() < deadline, "the tally never settled: {rows:?}");
            tokio::time::sleep(Duration::from_millis(50)).await;
        };
        assert_eq!(rendered["poll_answers"][0]["count"], 1);
        assert_eq!(rendered["poll_ended"], true);
        for (id, row) in &rows {
            assert_ne!(row["msgtype"], "unsupported", "{id} is visible unsupported: {row}");
            if relations.contains(&id.as_str()) {
                assert_eq!(row["poll_relation"], true, "{id} must be omitted rows: {row}");
            }
        }
    }

    fn removed(id: &str, unsigned: Value) -> Value {
        let mut event = wire(id, "m.room.message", json!({}));
        let mut unsigned = unsigned;
        unsigned["redacted_because"] = json!({
            "type": "m.room.redaction", "event_id": "$why:hidden.example",
            "sender": "@bob:hidden.example", "origin_server_ts": 1_790_000_000_001u64,
            "redacts": id, "content": { "redacts": id } });
        event["unsigned"] = unsigned;
        event
    }

    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn a_nameless_pack_removal_does_not_end_in_an_empty_pack_name() {
        let mut pack = wire(
            "$pack:hidden.example",
            "im.ponies.room_emotes",
            json!({}),
        );
        pack["state_key"] = json!("");
        let mut changed = wire(
            "$packchanged:hidden.example",
            "im.ponies.room_emotes",
            json!({ "images": { "x": {} }, "pack": {} }),
        );
        changed["state_key"] = json!("");
        let (_timeline, rows) = live_timeline_of(vec![pack, changed], true).await;
        let row = |id: &str| {
            rows.iter()
                .find(|(row_id, _)| row_id == id)
                .map(|(_, row)| row.clone())
                .unwrap_or_else(|| panic!("{id} has no row: {rows:?}"))
        };
        let removed = row("$pack:hidden.example");
        assert_eq!(removed["state_sentence"], "sticker_pack_removed");
        assert_eq!(removed["body"], "@bob:hidden.example removed the sticker pack.");
        assert!(!removed["body"].as_str().unwrap_or_default().contains("sticker pack ."));
        let updated = row("$packchanged:hidden.example");
        assert_eq!(updated["state_sentence"], "sticker_pack_changed");
        assert_eq!(updated["body"], "@bob:hidden.example updated the sticker pack.");
        assert!(!updated["body"].as_str().unwrap_or_default()
            .contains("removed the sticker pack"));
    }

    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn a_removed_thread_root_still_names_its_thread() {
        let (_timeline, rows) = live_timeline_of(
            vec![
                removed(ROOT, json!({ "m.relations": { "m.thread": {
                    "count": 2, "current_user_participated": false,
                    "latest_event": wire("$reply:hidden.example", "m.room.message", json!({
                        "msgtype": "m.text", "body": "reply",
                        "m.relates_to": { "rel_type": "m.thread", "event_id": ROOT } })) } } })),
                removed("$plain:hidden.example", json!({})),
                wire("$after:hidden.example", "m.room.message", json!({ "msgtype": "m.text", "body": "after" })),
            ],
            false,
        )
        .await;
        let row = |id: &str| rows.iter().find(|(i, _)| i == id).map(|(_, r)| r.clone())
            .unwrap_or_else(|| panic!("{id} has no row: {rows:?}"));
        let root = row(ROOT);
        assert_eq!(root["redacted"], true);
        assert_eq!(root["body"], "");
        assert_eq!(root["is_thread_root"], true, "{root}");
        assert_eq!(root["thread_reply_count"], 2);
        let plain = row("$plain:hidden.example");
        assert_eq!(plain["redacted"], true);
        assert!(plain.get("is_thread_root").is_none(), "{plain}");
    }

    #[test]
    fn every_sdk_utd_cause_keeps_its_actionable_category() {
        use matrix_sdk_base::crypto::types::events::UtdCause;
        use matrix_sdk_ui::timeline::EncryptedMessage;

        #[allow(deprecated)]
        fn megolm(cause: UtdCause) -> EncryptedMessage {
            EncryptedMessage::MegolmV1AesSha2 {
                sender_key: None,
                device_id: None,
                session_id: "session".to_owned(),
                cause,
            }
        }

        for (cause, expected) in [
            (UtdCause::Malformed, "malformed"),
            (UtdCause::Unknown, "no_key"),
            (UtdCause::SentBeforeWeJoined, "membership"),
            (UtdCause::VerificationViolation, "sender_identity_changed"),
            (UtdCause::UnsignedDevice, "sender_unverified_device"),
            (UtdCause::UnknownDevice, "sender_unverified_device"),
            (UtdCause::HistoricalMessageAndBackupIsDisabled, "no_key"),
            (UtdCause::WithheldForUnverifiedOrInsecureDevice, "withheld"),
            (UtdCause::WithheldBySender, "withheld"),
            (UtdCause::HistoricalMessageAndDeviceIsUnverified, "no_key"),
        ] {
            assert_eq!(super::utd_category(&megolm(cause)), expected, "{cause:?}");
        }
        assert_eq!(
            super::utd_category(&EncryptedMessage::OlmV1Curve25519AesSha2 {
                sender_key: "sender-key".to_owned(),
            }),
            "no_key"
        );
        assert_eq!(super::utd_category(&EncryptedMessage::Unknown), "no_key");
    }
}

#[cfg(test)]
mod context_utd_tests {
    use super::TimelineRegistry;
    use crate::EventQueueRef;
    use matrix_sdk::deserialized_responses::TimelineEvent;
    use matrix_sdk::ruma::api::client::sync::sync_events::msc4186 as v5;
    use matrix_sdk::ruma::events::AnySyncTimelineEvent;
    use matrix_sdk::ruma::serde::Raw;
    use matrix_sdk::ruma::RoomId;
    use matrix_sdk::test_utils::mocks::{MatrixMockServer, RoomContextResponseTemplate};
    use matrix_sdk::Client;
    use matrix_sdk_base::crypto::store::types::BackupDecryptionKey;
    use matrix_sdk_base::RequestedRequiredStates;
    use serde_json::{json, Value};
    use std::collections::VecDeque;
    use std::sync::{Arc, Mutex};
    use std::time::{Duration, Instant};

    const ROOM: &str = "!context:localhost";

    fn encrypted(event_id: &str, session: &str, ts: u64) -> Value {
        json!({
            "event_id": event_id,
            "origin_server_ts": ts,
            "sender": "@them:localhost",
            "type": "m.room.encrypted",
            "content": {
                "algorithm": "m.megolm.v1.aes-sha2",
                "ciphertext": "AwgAEpABhetEzzZzyYrxtEVUtlJnZtJcURBlQUQJ9irVeklCTs06LwgTMQj61PMUS4Vy\
                               YOX+PD67+hhU40/8olOww+Ud0m2afjMjC3wFX+4fFfSkoWPVHEmRVucfcdSF1RSB4EmK\
                               PIP4eo1X6x8kCIMewBvxl2sI9j4VNvDvAN7M3zkLJfFLOFHbBviI4FN7hSFHFeM739Zg\
                               iwxEs3hIkUXEiAfrobzaMEM/zY7SDrTdyffZndgJo7CZOVhoV6vuaOhmAy4X2t4UnbuV\
                               JGJjKfV57NAhp8W+9oT7ugwO",
                "device_id": "KIUVQQSDTM",
                "sender_key": "LvryVyoCjdONdBCi2vvoSbI34yTOx7YrCFACUEKoXnc",
                "session_id": session
            }
        })
    }

    fn parsed(value: &Value) -> Raw<AnySyncTimelineEvent> {
        Raw::from_json_string(value.to_string()).unwrap()
    }

    async fn test_client(server: &MatrixMockServer) -> Client {
        let client = server
            .client_builder()
            .on_builder(|builder| {
                let mut settings = crate::encryption_settings();
                settings.backup_download_strategy =
                    matrix_sdk::encryption::BackupDownloadStrategy::Manual;
                builder.with_encryption_settings(settings)
            })
            .build()
            .await;
        client.encryption().wait_for_e2ee_initialization_tasks().await;
        client
    }

    async fn sync_room(client: &Client, events: &[Value]) {
        let mut response = v5::Response::new("pos-1".to_owned());
        let mut entry = v5::response::Room::default();
        entry.required_state = vec![Raw::from_json_string(
            json!({
                "type": "m.room.encryption", "state_key": "",
                "event_id": "$encryption", "origin_server_ts": 1_698_579_035_000u64,
                "sender": "@them:localhost",
                "content": { "algorithm": "m.megolm.v1.aes-sha2" }
            })
            .to_string(),
        )
        .unwrap()];
        entry.timeline = events.iter().map(parsed).collect();
        response.rooms.insert(
            RoomId::parse(ROOM).unwrap(),
            entry,
        );
        client
            .process_sliding_sync_test_helper(&response, &RequestedRequiredStates::default())
            .await
            .expect("sync processed");
    }

    async fn mount_context(server: &MatrixMockServer, event: &Value) {
        let event = TimelineEvent::from_plaintext(parsed(event));
        server
            .mock_room_event_context()
            .match_event_id()
            .ok(RoomContextResponseTemplate::new(event))
            .mount()
            .await;
    }

    async fn enable_backup(client: &Client) {
        let machine = client.olm_machine_for_testing().await;
        let backup = machine.as_ref().expect("olm machine").backup_machine();
        let key = BackupDecryptionKey::new();
        let public = key.megolm_v1_public_key();
        public.set_version("1".to_owned());
        backup
            .save_decryption_key(Some(key), Some("1".to_owned()))
            .await
            .expect("backup key stored");
        backup.enable_backup_v1(public).await.expect("backup enabled");
    }

    fn queue() -> EventQueueRef {
        Arc::new(Mutex::new(VecDeque::new()))
    }

    fn bootstrap_states(events: &EventQueueRef) -> Vec<String> {
        let guard = events.lock().unwrap();
        guard
            .iter()
            .filter_map(|raw| serde_json::from_str::<Value>(raw).ok())
            .filter(|value| {
                value["type"] == "crypto_bootstrap"
                    && value["kind"] == "auto_key_recovery"
            })
            .filter_map(|value| value["state"].as_str().map(str::to_owned))
            .collect()
    }

    async fn wait_for_state(events: &EventQueueRef, wanted: &str) -> Vec<String> {
        let deadline = Instant::now() + Duration::from_secs(12);
        loop {
            let states = bootstrap_states(events);
            if states.iter().any(|state| state == wanted) {
                return states;
            }
            assert!(
                Instant::now() < deadline,
                "no auto_key_recovery {wanted}; saw {states:?}"
            );
            tokio::time::sleep(Duration::from_millis(50)).await;
        }
    }

    fn queued_types(events: &EventQueueRef) -> Vec<String> {
        let guard = events.lock().unwrap();
        guard
            .iter()
            .filter_map(|raw| serde_json::from_str::<Value>(raw).ok())
            .filter_map(|value| value["type"].as_str().map(str::to_owned))
            .collect()
    }

    async fn wait_for_context_reset(events: &EventQueueRef) {
        let deadline = Instant::now() + Duration::from_secs(12);
        loop {
            if queued_types(events).iter().any(|kind| kind == "context_reset") {
                return;
            }
            assert!(
                Instant::now() < deadline,
                "no context_reset; saw {:?}",
                queued_types(events)
            );
            tokio::time::sleep(Duration::from_millis(50)).await;
        }
    }

    async fn session_requests(server: &MatrixMockServer) -> Vec<String> {
        server
            .server()
            .received_requests()
            .await
            .unwrap_or_default()
            .iter()
            .filter(|request| request.method.as_str() == "GET")
            .filter_map(|request| request.url.path().rsplit('/').next().map(str::to_owned))
            .filter(|last| last.starts_with("s-"))
            .collect()
    }

    async fn wait_for_session(server: &MatrixMockServer, session: &str) -> Vec<String> {
        let deadline = Instant::now() + Duration::from_secs(12);
        loop {
            let sessions = session_requests(server).await;
            if sessions.iter().any(|seen| seen == session) {
                return sessions;
            }
            assert!(
                Instant::now() < deadline,
                "{session} was never fetched; saw {sessions:?}"
            );
            tokio::time::sleep(Duration::from_millis(50)).await;
        }
    }

    fn runtime() -> tokio::runtime::Runtime {
        tokio::runtime::Builder::new_multi_thread()
            .worker_threads(2)
            .enable_all()
            .build()
            .expect("runtime")
    }

    #[test]
    fn the_context_recovery_gate_checks_the_context_generation() {
        let source = include_str!("timeline.rs");
        let recovery = source
            .split("fn recover_keys_for_utds(")
            .nth(1)
            .expect("recover_keys_for_utds is gone");
        let arm = concat!("RecoveryScope::Context(", "generation) =>");
        let current = concat!("registry.context_current(", "*generation, lifecycle)");
        assert!(
            recovery.contains(arm) && recovery.contains(current),
            "a context recovery pass is not gated on its context generation"
        );
        let context = source
            .split("async fn open_context_task(")
            .nth(1)
            .expect("open_context_task is gone");
        let call = concat!("RecoveryScope::Context(", "context_gen)");
        assert_eq!(
            context.matches(call).count(),
            2,
            "the context view must recover its first page and later diffs"
        );
    }

    #[test]
    fn a_context_view_recovers_its_undecryptable_rows() {
        let runtime = runtime();
        runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = test_client(&server).await;
            let event = encrypted("$ctx-a:localhost", "s-a", 1_700_000_000_000);
            sync_room(&client, std::slice::from_ref(&event)).await;
            mount_context(&server, &event).await;

            let events = queue();
            let registry = Arc::new(TimelineRegistry::new(events.clone()));
            registry.open_context(
                &runtime,
                client.clone(),
                ROOM.to_owned(),
                "$ctx-a:localhost".to_owned(),
            );

            let states = wait_for_state(&events, "skipped_no_backup_key").await;
            assert_eq!(
                states
                    .iter()
                    .filter(|state| state.as_str() == "skipped_no_backup_key")
                    .count(),
                1
            );
        });
    }

    #[test]
    fn a_context_view_waits_for_the_recovery_grace_before_fetching() {
        let runtime = runtime();
        runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = test_client(&server).await;
            enable_backup(&client).await;
            let event = encrypted("$ctx-a:localhost", "s-a", 1_700_000_000_000);
            sync_room(&client, std::slice::from_ref(&event)).await;
            mount_context(&server, &event).await;

            let events = queue();
            let registry = Arc::new(TimelineRegistry::new(events.clone()));
            registry.open_context(
                &runtime,
                client.clone(),
                ROOM.to_owned(),
                "$ctx-a:localhost".to_owned(),
            );

            tokio::time::sleep(Duration::from_millis(600)).await;
            assert!(
                bootstrap_states(&events).is_empty(),
                "the fallback ran inside the grace period"
            );
            assert!(
                session_requests(&server).await.is_empty(),
                "a session was fetched inside the grace period"
            );

            wait_for_state(&events, "started").await;
            wait_for_session(&server, "s-a").await;
        });
    }

    #[test]
    fn closing_a_context_drops_its_pending_pass_and_the_next_one_runs() {
        let runtime = runtime();
        runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = test_client(&server).await;
            enable_backup(&client).await;
            let first = encrypted("$ctx-a:localhost", "s-a", 1_700_000_000_000);
            let second = encrypted("$ctx-b:localhost", "s-b", 1_700_000_001_000);
            sync_room(&client, &[first.clone(), second.clone()]).await;
            mount_context(&server, &first).await;
            mount_context(&server, &second).await;

            let events = queue();
            let registry = Arc::new(TimelineRegistry::new(events.clone()));
            registry.open_context(
                &runtime,
                client.clone(),
                ROOM.to_owned(),
                "$ctx-a:localhost".to_owned(),
            );
            tokio::time::sleep(Duration::from_millis(100)).await;
            registry.close_context();
            registry.open_context(
                &runtime,
                client.clone(),
                ROOM.to_owned(),
                "$ctx-b:localhost".to_owned(),
            );

            wait_for_state(&events, "started").await;
            let fetched = wait_for_session(&server, "s-b").await;
            assert!(
                !fetched.iter().any(|session| session == "s-a"),
                "a closed context fetched its key: {fetched:?}"
            );
        });
    }

    #[test]
    fn opening_the_live_timeline_keeps_a_context_for_that_room() {
        let runtime = runtime();
        runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = test_client(&server).await;
            let event = encrypted("$ctx-a:localhost", "s-a", 1_700_000_000_000);
            sync_room(&client, std::slice::from_ref(&event)).await;
            mount_context(&server, &event).await;

            let events = queue();
            let registry = Arc::new(TimelineRegistry::new(events.clone()));
            registry.open_context(
                &runtime,
                client.clone(),
                ROOM.to_owned(),
                "$ctx-a:localhost".to_owned(),
            );
            wait_for_context_reset(&events).await;

            registry.open_room(&runtime, client.clone(), ROOM.to_owned());
            tokio::time::sleep(Duration::from_millis(100)).await;
            let types = queued_types(&events);
            assert!(
                !types.iter().any(|kind| kind == "context_closed"),
                "opening the live timeline closed the room's context: {types:?}"
            );
            let still_open = {
                let guard = registry.active_context.lock().unwrap();
                guard.as_ref().map(|ctx| ctx.room_id.clone())
            };
            assert_eq!(still_open.as_deref(), Some(ROOM));

            registry.open_room(&runtime, client.clone(), "!other:localhost".to_owned());
            let types = queued_types(&events);
            assert!(
                types.iter().any(|kind| kind == "context_closed"),
                "opening another room kept the context: {types:?}"
            );
        });
    }

    #[test]
    fn a_recovery_pass_marks_at_most_32_of_33_sessions() {
        let runtime = runtime();
        runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = test_client(&server).await;
            enable_backup(&client).await;
            sync_room(&client, &[]).await;

            let queue = queue();
            let registry = Arc::new(TimelineRegistry::new(queue));
            registry
                .open_room_view(&runtime, client.clone(), ROOM.to_owned())
                .expect("room view opened");

            let deadline = Instant::now() + Duration::from_secs(12);
            let (room_gen, timeline) = loop {
                let view = {
                    let guard = registry.views.lock().unwrap();
                    guard.get(ROOM).and_then(|view| {
                        view.timeline
                            .clone()
                            .map(|timeline| (view.room_gen, timeline))
                    })
                };
                if let Some(view) = view {
                    break view;
                }
                assert!(Instant::now() < deadline, "the room view never became ready");
                tokio::time::sleep(Duration::from_millis(20)).await;
            };
            let lifecycle = registry.lifecycle();
            let sessions: Vec<String> = (0..33).map(|i| format!("s-{i:02}")).collect();
            super::recover_keys_for_utds(
                &registry,
                &client,
                ROOM,
                &timeline,
                sessions,
                super::RecoveryScope::Room(room_gen),
                lifecycle,
            );

            let deadline = Instant::now() + Duration::from_secs(2);
            loop {
                let marked = {
                    let guard = registry.backup_download_attempts.lock().unwrap();
                    guard
                        .marks
                        .keys()
                        .filter(|key| {
                            key.rsplit('\u{1f}')
                                .next()
                                .is_some_and(|session| session.starts_with("s-"))
                        })
                        .count()
                };
                if marked >= 32 || Instant::now() >= deadline {
                    assert_eq!(
                        marked, 32,
                        "one pass marked {marked} sessions, expected 32"
                    );
                    return;
                }
                tokio::time::sleep(Duration::from_millis(10)).await;
            }
        });
    }
}
