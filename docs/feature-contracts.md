# Implemented feature contracts

This is section 7 of CLAUDE.md, moved out of that file on 2026-08-28 because
CLAUDE.md had grown to 199,237 characters against a 150,000 limit and was being
SILENTLY TRUNCATED — which meant its own tail (the completion-report rules, the
review protocol and the continuity rules) was not reaching agents at all.
Nothing here was edited; it is the same text, one file away.

**Read this before changing any feature it describes.** These are contracts, not
descriptions: most entries record a decision that cost something to learn, and
several say plainly what must never be done again.

Treat the following as implemented in the current repository, while preserving
backend capability checks and honest live-test status.

### Waves 4–5 additions (2026-10-27)

Unless an entry below says otherwise, these are source contracts; **live status:
NOT TESTED**. Automated tests named in commits do not establish live behavior.

- **Bulk message deletion.** Moderators can select eligible messages in one
  real room, including a range, up to 50 at once. The action has a confirmation
  before redaction and an optional reason. Eligibility uses the SDK's actual
  redaction grant, including the distinction between one's own messages and
  other members' messages; the server remains the authority when a level
  changes after selection. The room permission editor reuses the Space power
  level controls and includes the custom per-member level in the grant
  confirmation. A batch sends one request at a time, reports per-message
  progress and failures, and stops after a `rate_limited` result. Results
  carry categories (`rate_limited`, `forbidden`, `not_found`, `invalid`,
  `unrecognized`, `network`, `not_ready`, `rejected`), never raw SDK or server
  error text in UI. A missing response fails that item after 60 seconds and
  advances; a late response is ignored. A cancelled or timed-out request's
  message cannot be reselected for ten minutes, since it may still land.
- **Settings and navigation.** Appearance, Layout and Chat are separate
  Settings sections with one-line navigation rows. A branch toggles from the
  whole row; Return/Enter activates a focused navigation row. Layout has a
  conversation-list preview. The room list can collapse to an avatar column;
  its divider has focus, click-to-expand and double-click-to-collapse behavior.
  The expanded width floor fits an invite. Batch room selection in the
  expanded list supports mark read, favourite, notification setting and leave,
  with a result for each room; selection exits on compacting. Channels has
  an opt-in collapsed-group setting that retains the current, calling,
  hovered and unread rooms, deduplicating a room shown under multiple parents
  and keeping the hidden unread count for rows actually hidden.
- **Activity and message rows.** The Activity Center Threads area and the
  saved-message hub are specified below. Reply quotes label a redacted or
  otherwise removed original as removed. Grouped room activity still surfaces
  security changes, including power and encryption changes. Media captions
  use the denser row spacing. Per-message receipts remain the default: the
  experimental compact receipt footer was removed before HEAD.
- **Composers and commands.** Room, edit and thread composers share one height
  and Enter behavior policy, including the tall mode. New navigation commands
  route through the command palette; actions that have no safe default key
  binding are palette-only rather than acquiring an implicit shortcut.
- **Image edit before send.** A queued raster image may be cropped, rotated,
  mirrored and marked up before dispatch. The preview is rendered into a new
  PNG from pixels, stripping source metadata. Commit replaces the queued
  upload source with that edited file; the original file stays untouched and
  is never uploaded for that edited send. Invalid, oversized, SVG, pending or
  already-dispatching entries are refused. The editor is available from both
  room and thread composers.
- **Diagnostics and density.** `LIGHTNING_THREAD_TRACE` emits selected thread
  state, receipt, pagination and presentation metadata (generation, redacted
  room/root IDs, row counts, preset, placement and geometry), without message
  body, draft, URL, path or backend error text. The compact preset tightens
  the Spaces rail tile, gutter and row gaps. Its compact default is 66 px,
  chosen to leave air around a 32 px tile; the actual compact floor is 62 px
  (32 px tile plus two 15 px gutters), enforced by both Settings and the
  SplitView. Widths are stored per layout preset.
- **Timeline cost and shutdown.** Newest-end row-window extension exposes at
  most three rows per 16 ms turn while the reader is within a three-viewport
  runway. A settled trim moves at most eight rows at each end per turn,
  remeasures the reader's anchor, and stops on new motion. Decoded image
  sources outside the symmetric 2.5-viewport retention range are released;
  this is separate from the fetch band's open newest edge. The opt-in scroll
  memory trace reports RSS, bridge cache bytes, Qt's public pixmap-cache
  *limit* and row counts; it cannot report Qt Quick's private texture-cache
  occupancy. Shutdown first hides windows and clears timeline delegates,
  while media worker joins have a bounded wait. The detailed anchoring rules
  remain in `docs/timeline-scrolling.md`.
- **Camera and identity.** After a portal camera fails, the portal capture is
  released before opening the direct device. A release signalled during
  unpublish is remembered; a missing release has a bounded fallback window.
  A busy direct device gets bounded retries, with format selected from probed
  caps. `camera_busy` means a busy resource; other resource errors are
  `camera_resource`. The call controller handles both in its fallback policy.
  Issue #57 resolves hashed LiveKit participant identities against membership
  data in both legacy and sticky membership formats; ambiguous identity is
  left unresolved rather than assigned to the wrong device.

### Authentication and lifecycle
- **Per-account files live under the RECORDED account root**, the directory
  the saved record's store slug names (where the SDK store is):
  `bridge-labels.json`, `starred-gifs/`, `scroll-positions.json`,
  `backgrounds/`. Resolve it with `AppController::accountRootFor()` (the
  record; else the root cached at
  sign-in, because a Rust sign-out drops the record before `loggedOut`; else
  derivation), never from the user id. Sign-in moves a copy left under the
  root derived from the user id by one rename, never over an existing one and
  never out of another saved account's recorded root. Sign-out deletes them
  under both roots and logs deleted/absent/failed; removal deletes both roots.
  A root that is another saved account's recorded root is never read from,
  swept or deleted for this account.

- Password login, persistent SDK session/store, session restoration, logout,
  sync/initial-sync state, and account-scoped local reset paths
- **OAuth 2.0 / OIDC browser sign-in** through `Client::oauth()` on
  matrix-sdk 0.18 (`rust/src/oauth.rs`). PKCE, CSRF `state`, code exchange
  and the refresh REQUEST are SDK-owned; Lightning implements no OAuth
  primitive. Two things the SDK does NOT do itself and must not be dropped:
  * `ClientBuilder::handle_refresh_tokens()` **defaults to FALSE** — without
    it a 401 is forwarded rather than renewed and a saved refresh token is
    inert.
  * The ROTATED pair must be written back (`oauth::spawn_token_persistence`
    on `SessionChange::TokensRefreshed` →
    `SettingsManager::updateSessionTokens`). Skipping it leaves a CONSUMED
    refresh token in the store, and an OAuth 2.1 server treats its reuse as
    compromise.
  `SessionChange::UnknownToken` surfaces as the existing `AccessTokenRevoked`
  state, not an endless sync-failure loop. Added surface is only the
  system-browser launch and `src/auth/OAuthCallbackServer.*` — loopback-only
  (127.0.0.1), ephemeral port, consumes exactly one request on the exact
  `/callback/<nonce>` path (up to 16 connections wait at once, 10 s each for a
  complete head of at most 16 KiB — Chromium-family browsers send the callback
  on a spare connection, 8483516f), 15-minute attempt timeout; hand-
  rolled because matrix-sdk's `local-server` helper needs `sso-login`/`axum`,
  not vendored in this offline `--locked` build. Costs no dependency change.
  **Two-phase store lifecycle, mandatory.** OAuth learns the user id only
  from `whoami` after the code exchange, so phase A authenticates on a
  bootstrap handle with NO persistent store (in-memory default; it must
  never sync, or it would upload device keys phase B would contradict), and
  phase B derives `AccountIdentity`, applies
  `rust_session::oauthLoginBlockReason()`, then opens the account's sqlite
  store and `oauth().restore_session()`. Rule: a device the server just
  issued must never adopt a store belonging to a different device. That
  block deliberately does NOT suggest a local reset — the store belongs to a
  live device whose keys are still valid.
  Sessions carry an `authType` discriminator in **QSettings, not the
  SecretStore**, so restore routes correctly even with a locked keyring:
  `password` and `sso` → `matrix_auth()`, `oauth` → `oauth()`. Refresh tokens
  and the dynamic-registration client id are CREDENTIALS in the SecretStore,
  never in QSettings, never exposed to QML, never logged. **Legacy Matrix SSO
  (`m.login.sso`) IS offered** (`rust/src/sso.rs`, on the ungated
  `get_sso_login_url` / `login_token` primitives), on servers without their
  own sign-in page; the single-use `loginToken` is never logged and shares
  OAuth's two-phase store lifecycle. Live: debian.social's "Salsa" provider
  and Synapse SSO in Vivaldi, Chromium and Firefox PASS (8483516f); the
  Firefox + matrix.org failures a user reported were UNEXPLAINED at that
  commit and later explained by a server typed without `https://` (fixed by
  the address normalisation below, `docs/open-items.md`). Live validation
  (2026-08-15): **PASSED against matrix.org** (MAS/OIDC) end-to-end incl.
  Google-IdP registration, refresh, restart restoration and sign-out — the
  OAuth path is fully live-validated.
- `restore_client()` previously hardcoded `refresh_token: None`, discarding
  a saved refresh token on every restore so an expired access token surfaced
  as `M_UNKNOWN_TOKEN`. Fixed for password sessions as well as OAuth
- Persistent multi-account support: records under `accounts/<slug>/` in
  QSettings, tokens per-user-id in the SecretStore, accessors are views of
  the active account. `AppController::switchToAccount` detaches the local
  session (`MatrixClient::detachSession` emits `loggedOut` for model cleanup
  WITHOUT server logout or store deletion), repoints settings, restores
  normally. Only the active account syncs; removal/logout are scoped to one
  account and logout continues with the most recently added remaining one. A
  failed activation falls back once
- Secret Service/libsecret token storage when available, with an explicit
  insecure QSettings fallback warning
- Rust-backed unified sync/Sliding Sync behavior with compatibility fallback

- **Live accounts, Phase 1 (Labs, ON by default since 0.11.0).** Accounts the user
  pins keep syncing, decrypting and notifying in the background, each in its
  own Rust handle (`src/accounts/`, `rust/src/labs.rs`, `rust/src/bgsession.rs`;
  design: vault `Tasks/2026-10-15-live-accounts-design.md`). Its switch in
  Settings > Labs is ON by default and is the way to turn it off: it runs
  unless `labsConcurrentAccounts` is stored false (and the Rust bridge is
  built in); switched off, nothing of it is constructed and the Rust switch
  is never set. No account keeps running until the user pins it. An account
  that is not running still shows, in the account switcher and on the rail
  tile, the unread and mention counts it had when it was last in front, until
  it next runs in the background or is opened and read.
  `LIGHTNING_LABS_LIVE_ACCOUNTS=0` forces it off (test override). The card
  is where the "always signed in" accounts are chosen. Binding: one store, one handle (the store registry's claims are
  enforced and Rust reserves the store before touching a file, keyed by its
  file identity); a host opens only the store its record names, never the
  foreground account's, and never creates a crypto store (the precheck
  refuses a missing or mismatched one); "cannot tell" from the keyring is
  never "no account"; a background rotation is persisted before matrix-sdk
  uses the new access token (24a485c5's rule, through custody and
  `mx_rust_session_tokens_persisted`) and the retirement reads the token
  ledger after the destroy; the worker's keyring store reads the account's
  recorded backend (356668cb); background accounts send no receipts, typing
  or presence; with live accounts on, removal of a background account also
  signs its device out on the server (a live one's own session, a not-live
  one's saved credentials through a store-less revoke, once each), and with
  live accounts off removal deletes local state only. Phase
  1 switching retires the host and then runs today's switch. The switches
  are not portable (not exported, not synced). Live: NOT TESTED.
- **Unified inbox (#35, 2026-11-18; default with live accounts).** With live accounts on, the
  Activity panel's All tab shows "From your other accounts": what a Running
  background account received that its notification rule would show
  (`NotificationManager::decide` without the notifications-on, synced and
  backlog gates), each row labelled with its account (`UnifiedInboxModel`,
  fed by `BackgroundSessionHost::feedInbox`). "All accounts" means the other
  accounts signed in and Running in the background right now: paused, stopped,
  signed-out, waiting for sign-in, keyring-locked and not enabled to keep
  running in Settings > Labs contribute no rows, and an account's rows go when
  it leaves Running. The feed is bounded (100 rows), in memory and
  notification-derived; it persists no message content and is not an archive
  or an offline history of any account. A row goes when it is redacted, when its room
  stops being unread for that account, when a decrypted copy does not notify,
  and all of an account's rows go when it leaves Running (switched to,
  paused, stopped, removed, Labs off). Caught-up history (older than the
  catch-up floor) is kept only while its room is unread. `add()` refuses an
  account that is not Running, is removed or is the foreground one, and a host
  epoch other than `SessionPool::epochFor`. A click switches account and
  opens the room through `claimCrossAccountOpen`. Drafts are scoped to the
  account, and the composer drops unsaved text when the session it belongs
  to signs out, so a switch from an inbox row cannot carry text into another
  account. With live accounts switched off, a user with two or more saved
  accounts sees one line pointing at Settings > Labs. With them on and another
  account running, an empty inbox says nothing new has arrived, so the section
  stays discoverable. A non-mention edit does not refresh a row's preview.
  A message that arrives while its account is paused shows up on that
  account's next run, not in the inbox while it is paused.
  Live: PASS for text, reply, thread, redaction, pause and removal;
  encrypted rows NOT TESTED.
- **Warm account adoption (2026-10-27, review-gated).** Switching to a pinned
  account whose host is Running, past its initial sync, not being removed and
  with custody settled (no keyring write of its sign-in or live token write
  pending) ADOPTS that live session (`SessionPool::canAdopt` /
  `takeForAdoption`, `MatrixClient::adoptLiveSession`, `mx_rust_bg_promote`):
  the foreground is unbound as for any switch, no keyring read runs, the store
  record moves Host -> Foreground on the same serial (one store, one handle,
  never re-opened), the epoch and the foreground handle generation move (late
  host and previous-handle callbacks are stale), the handle is promoted in
  place (background sync stopped, mode Foreground, custody detached, UI
  handlers installed, a token-free `login_ok` with `adopted:true`), and the
  ordinary login path starts a foreground sync on the same Client. Anything
  else, or a handle that refuses promotion, takes the cold path; a refused
  promotion retires the handle normally (tokens handed back) before the cold
  restore. Trace: `switch-trace path=adopt`. NOT done: the outgoing account
  is not demoted in place (with "keep running" it restarts as a host the cold
  way); the adopted Client keeps the background profile's request retry
  settings and SQLite memory profile for its life. Live: NOT TESTED.

### Sign-in screen (2026-09-29, Rokas chose option A)

- **The typed server address** is normalised once, in
  `AuthManager::normalizedServerAddress()`, for discovery, password, OAuth
  and SSO alike: optional scheme (none means https, a typed `http://` is
  kept, never upgraded or downgraded), case, spaces, trailing slash, a pasted
  `/_matrix/...` or `/.well-known/...` path and a pasted `@you:server` are
  accepted. Without a scheme the text must be a Matrix server name, so a
  password typed into the field by mistake is not looked up; text with an
  `@` (name:password@host), another or a doubled scheme, or a bad host is
  refused and never sent anywhere. The result still goes through
  `server_name_or_homeserver_url()`, which strips the scheme again; it is
  never a guessed client API URL (CLAUDE.md §16, "A restore must not need a
  live server").
- **Refuse before the browser, explain after it.** Whatever the account
  record at the end of a browser sign-in would refuse is refused BEFORE the
  browser opens (`AuthManager::refuseBeforeTheBrowser`). Before this, a bare
  `matrix.org` / `sk.community` completed sign-in in the browser, the server
  issued a device, and Phase B refused with a message about "saved account
  details" (reported by darkcoffee, 2026-09-29). What can only be known after
  (the user id the server returns, a device the store belongs to) is said in
  plain words, never a generic failure. The issued device is still not
  revoked on such a refusal: open item.
- **A failed restore leaves nothing behind (D6).** Phase B writes the account
  record before its restore (so a crash leaves a store with its record), and
  opening the handle creates the store directory. When the restore then fails,
  the store and the record THIS attempt created are taken back
  (`m_freshLoginIdentity` / `m_freshBrowserRecord`): the store through
  `removeAttemptRustStore`, which removes that one directory and never a
  quarantined `.orphaned-*` sibling (the account-wide `removeAccountRustState`
  is for sign-out; used here it deleted "moved aside, never deleted" copies,
  on the password path too), after waiting for the retiring handle; the
  record only on an exact match, and only when `saveSession()` really wrote
  it. A record or store that existed before is never touched, and the message
  says honestly whether the rollback completed. A browser sign-in whose
  account's storage name collides with another saved one is refused before
  anything is written, as `login()` does. Before, they refused every later
  browser sign-in as "already signed in on this device" with no way out
  (reported live 2026-09-29). A session that really is there and blocks a
  sign-in as a new device is reported with the account
  (`existing_store_requires_restore`), and the login screen's card offers
  "Open it" and "Remove this account" (with its confirmation). A removal that
  could not delete every file turns the card into "removal_incomplete": it
  lists what is still here and "Try again" deletes from the identity resolved
  before the record went (`AppController::retryAccountRemoval`, never a
  re-derived path); the card goes only when nothing is left.
- **No dead end on the sign-in screen.** A store with no saved account beside
  it (a rollback or removal that could not finish, a crash before the save,
  an older build) is moved aside exactly as `login()` does, never deleted, and
  the browser sign-in goes on: a server with its own sign-in page shows no
  password form, so `login()`'s own quarantine was unreachable and the old
  "Sign in again to continue" refusal could never help. It is left alone only
  when a saved account differs from this one by case alone or records this
  store (on a case-insensitive file system it may be theirs); that refusal
  says to remove the other account. Every remaining Phase B refusal names an
  exact saved record and carries it to the login screen's card (open or
  remove it; rebuild a record with no device). Tests:
  `browser-sign-in-rollback`, `account-removal-retry`, `login-screen-qml`.
- **Layout (option A).** The server first, as one row: the field while it is
  typed or asked, then a summary ("matrix.org · Change") with a status line
  that always keeps at least one line ("Checking…", "Found"); a failure
  ("Can't reach this server. Check the address.", "This server has no sign-in
  method Lightning supports.") wraps to at most three, and nothing is shown
  below it then. Then
  only the ways that server lets people in, the most suitable first:
  * a server with its own sign-in page (OAuth 2.0 / MAS, e.g. matrix.org):
    ONLY "Continue with <server>", as Element Web does (its `Login.ts`
    `getFlows()` keeps only the OAuth flow when the server publishes one), plus
    "Create account" when the metadata lists `prompt=create` (Element Web
    `isUserRegistrationSupported.ts`, Element X iOS
    `AuthenticationService.swift`) and "Forgot password?", which opens the
    metadata's `account_management_uri` (https only);
  * a password server: the form, then "Or" and its single sign-on providers,
    as Element shows both; three or more providers become a two-column grid;
  * single sign-on only: the provider button(s), no password form.
  Lightning has no registration or password reset of its own, so a server
  without its own page shows neither link.
- **Provider logos** come from the IdP's MSC2858 `brand` (apple, facebook,
  github, gitlab, google, twitter/x), drawn from Simple Icons paths (CC0-1.0,
  `docs/third-party-notices.md`) in the button's ink; any other provider gets
  a neutral glyph, never a letter. A server-supplied `icon` (mxc) is NOT
  fetched: nothing can fetch media before sign-in (MediaBridge needs a
  session, and authenticated media needs a token).
- **"Not encrypted"** shows when the base URL discovery RESOLVED is plain http
  and not loopback (`AuthManager::isInsecureRemoteUrl`). A warning only: a
  development server needs http. It follows the resolved URL, not the typed
  scheme: `http://matrix.org` redirects to https.
- **Nothing moves under the cursor.** The card is anchored near the top, never
  centred on its height, and the server row keeps its height in every state
  (the status line only grows on a failure, when no field is below it), so a
  server answering cannot slide a field (a password landed in the clear-text
  server field that way, twice).
- A password sign-in's common failures read in words ("Wrong username or
  password.", "Too many attempts…", "This account has been deactivated.",
  "Can't reach the server…") from a fixed reason token rust/src/lib.rs
  attaches; anything else keeps the backend's message.
- Tests: `server-address-input` (AuthManager), `login-screen-qml` (the screen
  loaded for real). Live: NOT TESTED against a real MAS sign-up.

### Rooms and navigation

- Joined rooms, DM detection from `m.direct`, invites, Space hierarchy, room
  membership/actions, room information, and room creation
- **Starting a DM, and the failed-DM cleanup.** Every DM `/createRoom` carries
  `org.lightning_matrix.dm_attempt` in its creation content: a random id
  (`TransactionId::new()`) minted for that one attempt, with no account, device
  or peer data in it. When the request fails with an answered Matrix error,
  the delayed sweep may leave and forget a room only if its `m.room.create`
  content carries THAT attempt's id (and every older guard still holds). The
  id is the proof of ownership; looking like an orphan is not. A matching room
  from another device or another attempt, or one whose create event did not
  keep the key, is never touched.
- **Two navigation layouts, chosen per account** (Settings → Appearance →
  Conversation list), plus the Spaces rail above both. Full contract in
  `docs/navigation-layouts.md`; read it before touching any of this. The
  load-bearing parts:
  * **Classic** — one activity-ordered conversation list: invites, then
    **Favourites under a header of their own** (Element's shape, restored
    2026-09-05 at Rokas's request after the 2026-08 round had retired the
    group so a star would not buy rank), then the feed. The default and the
    clamp target for an out-of-range stored value, because it works in an
    account with no Spaces at all.
  * **Channels** — Sable's model, reworked 2026-08-26 into THREE VIEWS the
    rail chooses between: **Home** (Create Room / Join with Address / Explore
    Spaces / Message Search, then the room invites, the rooms in no Space,
    and — since 2026-09-05, at Rokas's request — a **Direct Messages** group
    of the joined DMs after Rooms, with its own collapse key; the DM invites
    stay in the tab, the People chip is offered at Home too, where it
    narrows the view to that group, and the rail's Home badge counts those
    DMs as well as the unparented rooms),
    **Direct Messages** (Create Chat, the DM invites and the DMs) and **one
    per Space** (Lobby / Message Search, its own DIRECT child rooms, its
    subspaces as sibling folders). It no longer falls back to Classic at
    Home — a layout that becomes the other layout depending on where you are
    is not a layout.
    The selection is written to `scopeSpaceId` VERBATIM and CLASSIFIED there;
    it used to collapse every non-`!` value to `""`, which left the rail one
    way to say anything that was not a Space, so a People tab could not be
    expressed and DMs had to ride along inside every view to stay reachable.
    **A DM is never a Space CHILD** — Matrix gives no way for a DM to be a
    Space's child, so a DM under a Space heading as a *child* is a claim the
    state does not make. This used to read "a DM is in the People tab and
    nowhere else"; AMENDED 2026-08-29 at Rokas's explicit request that the
    people filter follow the selected Space in BOTH layouts. A Space view now
    carries a **People group** listing DMs with people who are joined or
    invited to that SPACE ROOM — a claim about Space MEMBERSHIP, which the
    state does make, and Element's own reading. The literal invariant above is
    intact: nothing is presented as a Space child. The **@people tab stays
    ACCOUNT-WIDE**, which is what keeps every DM reachable, and Classic's
    scope predicate FAILS OPEN (an unknown roster moves nothing) while the
    Channels group FAILS CLOSED (no roster, no group) — opposite directions on
    purpose, because one filters a list that already has rows and the other
    adds rows to a view that has none. **The People tab is CHANNELS ONLY** and the rail
    resets a selection left on it when the layout changes. **The People/Rooms
    filter chips are dropped in Channels** (the tabs are that split); the
    stored value is MAPPED on the way in, never rewritten, so Classic gets the
    user's own chip back. A selection on a Space the account no longer has
    STAYS that Space and renders its own emptiness — falling back to
    "everything" would silently be a different Space's view under a tile that
    is gone. **Lobby is the HEAD of a SPACE'S view and only that one**; Home
    and People have no overview of themselves to open. Subspaces are NOT
    nested; a subspace is a Space folder at the same level. A room in two
    Spaces appears under both. Rows carry the room's AVATAR (the lock/DM glyph
    is a corner badge, not a replacement), and a DM's face comes from
    `DirectAvatarResolver` — ONE derivation shared with the Classic list,
    because `RoomInfo::avatarUrl` is empty on most DMs and this column drew
    initials next to a Home strip showing the real pictures. Order is the
    rail's arrangement for subspaces and `m.space.child` for rooms — never
    activity. Command rows carry a synthetic `@` id the presenter must name
    (contract-pinned: an unnamed one renders as a control that does nothing)
    and the MODEL names each row's glyph, because the icon font is a SUBSET
    and the ordinary icon sweep only sees a literal beside an `Icon { name: }`.
    Live GUI validation of the three-view rework: **NOT TESTED**.
  * **The rail's drag** lives in `RailEntryModel`, a real QAbstractListModel
    emitting `beginMoveRows`, so a preview reorder ANIMATES and the delegate
    holding the gesture survives a refresh. A JS array rebuilt per change is a
    model reset and could do neither. Nothing is written until release. THE
    TILE ITSELF MOVES — full opacity, following the pointer, neighbours
    animating around it; the first revision's dimmed gap, insertion line and
    floating proxy were all cut on testing ("spaces should always be their
    normal image and move freely without a line appearing between them").
    `endDrag` ANNOUNCES the cleared drag flags: `refresh()` may find the rows
    identical and emit nothing, which left a released tile dimmed until an
    unrelated room update happened along.
    **REORDER vs GROUP is measured from the side the pointer arrived from.**
    Short of a row's MIDPOINT the pointer is RESTING on that tile — nothing
    moves, and it is what a release groups with; past the midpoint it has
    PUSHED THROUGH and the dragged block takes the row. The previous rule
    ("the middle 24 px is the group zone") could never fire: reaching that
    middle means crossing the near edge first, which reordered, so the tile
    being aimed at stepped aside and the row under the pointer became the
    DRAGGED entry — never a group target. **No drop ever created a folder, and
    every model test passed throughout**, because they hand the model the
    target's row directly. Resting needs its own verb (`clearDropTarget()`);
    `updateDrag(row, false)` reorders. The 250 ms dwell is now a SECOND guard,
    not the only one. On a group the target lights accent with a 3 px ring and
    the dragged tile PARKS on it at 0.56 scale, so a full-size tile no longer
    covers the ring that says where it would land.
  * **The rail's Space menu** carries Sable's set and names its Space in
    AppMenu's context header: Mark as read, Mute/Unmute, Invite, Copy link,
    Share link…, Space settings. Matrix has no "mark a Space read" and no "mute
    a Space" primitive — a Space is a room with no timeline — so both do what a
    person would do by hand to each room inside it, bounded by the Space's own
    transitive membership, through the ONE per-room path. Unmute restores
    FOLLOW THE ACCOUNT DEFAULT, never "all messages"; Mark as read routes to
    `RoomListModel::markRoomRead`. Links are the PUBLIC `matrix.to` permalink.
    **Invite is deliberately NOT gated on `canInvite`**: that reads
    `app.roomInfo`, which follows whatever surface last pointed it somewhere,
    so gating would grey the row out because nobody LOOKED — a worse lie than
    offering something the server may refuse.
  * **`SpaceSettingsDialog`** (General / Members / Permissions / Developer
    tools) is `RoomInfoController` behind a Space-shaped surface: a Space IS a
    Matrix room, so name/topic/avatar/join rule/alias/power levels are ordinary
    room state, gated on the room's REAL required level and never applied
    optimistically. Fields are EXPLICIT MIRRORS (a keystroke destroys a
    binding; a rejection must snap back; the dialog reopens on other Spaces),
    and it restores `app.roomInfo` to wherever it was pointing on close.
    Sable's Cosmetics / Abbreviations / Emojis & Stickers / Appearance pages
    are deliberately ABSENT — none is Matrix state, so they would be private
    storage only Lightning could read presented as part of the Space. Four dead
    tabs are worse than four missing ones; a contract test bans `app.settings`
    and `app.railLayout` from the file.
  * **Default room order** in Space settings > General edits the shared
    `m.space.child.order` fields, gated on `canManageSpaceChildren`. Up/down
    controls stage the complete direct-child order (including subspaces and
    unjoined children); Save writes printable ASCII rank keys through the SDK,
    preserving routing, suggested flags and extension fields. Matrix has no
    atomic multi-child write: the shared order is NOT atomic. Every child is
    read and validated before the first write (an unwritable id means zero
    writes), but a rate limit or network failure mid-way can still leave mixed
    keys; the editor says so and keeps the draft dirty so Save can be retried.
    Only children with a real `m.space.child` event are listed; a child linked
    only by its own `m.space.parent` keeps its fallback position after the
    ordered ones. Sync remains the source of the applied order. The rail's
    room list for a Space no longer defaults to `lastActivity`: it follows the
    shared order, then the user's personal arrangement (A-Z and Recent
    activity remain explicit choices).
    Invalid order keys are treated as absent; equal keys fall back to the
    event timestamp, then room id. The existing device-local room arrangement
    overrides this default in both conversation layouts when Space order is
    selected; an explicit Activity/A–Z/Unread choice still wins. The lobby
    continues to show the shared default.
  * **Favourites** has a header shortcut in both layouts, toggling the existing
    scoped filter. Channels supports the same filter and retains invitations,
    as Classic does. Gear/account visibility switches are deliberately absent.
    The room-list options menu explains the grouping and current sort; unread
    status changes rank only when Unread first is selected.
  * **Archived** rooms carry the `org.lightning_matrix.archived` room tag and
    are listed only under the Archived filter (Archived (N), hidden at zero;
    an Archived button in the compact list); room-list search excludes them
    unless that filter is active, while Ctrl+K and notifications still reach
    them. They stay archived when new messages arrive, feed no Space, rail,
    Lobby or window-title badge, and joining or accepting an invite clears the
    tag when this device already knows it (the store keeps a left room's tags,
    so a rejoin is covered); a device that never saw the tag leaves the room
    archived until the user unarchives it.
  * **Activity search** filters loaded rows in memory, intersected with the
    selected category or thread scope. It searches the room name, sender name and
    Matrix ID, the displayed preview (the "Encrypted message" placeholder for an
    encrypted row, never the hidden body), a reaction's key and, for threads,
    the root preview, which the row shows; it never fetches history by itself, changes badge/seen
    counts or persists the query. Load older remains explicit; closing the
    dialog or changing accounts clears the query. Encrypted placeholders do
    not expose hidden previews through search.
    Ctrl+F (the rebindable `room.find` key) or typing while the list has focus
    moves into the field; Down moves from the field to the first result and
    Enter opens it; Escape from a result returns to the field, Escape in the
    field clears a non-empty query, and only then does Escape close the dialog.
  * **Activity Favourites** is a star toggle beside the search field, shown
    only where the room list offers Favourites (`roomFavouritesSupported`). It
    intersects the category tab, the thread scope and the search with rooms
    carrying `m.favourite`, follows tag changes live, never changes the badge
    or seen state, and resets on account change. The dialog carries no gear or
    account controls; its header is Mark all seen, the options menu (read-row
    cutoff) and Close, which are all specific to Activity. Mark all seen does
    not hide a direct-message row while its room still reports unread; reading
    the room clears it.
  * **Sort order, in plain words.** Activity rows are newest first by
    timestamp in every tab; unread rows are never hidden by the read-row
    cutoff, but they are not moved to the top. The room list's "All" (the
    rail's "All rooms" in Channels) is grouped first — Classic: current call,
    invitations, Favourites, other conversations, low priority; Channels keeps
    its groups and ranks the current call, favourites, other rooms, then low
    priority inside each — and the chosen sort orders each group: Activity
    (newest message-like event; unread state does not move a room), A–Z,
    Space order, or Unread first. The "All" chip's tooltip and the room-list
    options menu both show the active grouping and sort sentence, and the
    Activity "All" tab's tooltip says newest first.
  * **A hidden `AppMenuSeparator` now takes NO height.** QQuickMenu lays rows
    out in a ListView that honours each item's height, and a separator's height
    comes from its contentItem plus padding whether it is visible or not — so
    the rail's Space menu opened with a 13 px band above its first row, left by
    the divider belonging to the folder-only rows. AppMenuItem already did this.
  * **Local Space folders** are device-local organisation and touch NO Matrix
    state — banned by contract test, not by convention. Dropping one Space
    onto another creates a folder where the target was; folders never nest.
    The stored format is ADDITIVE, so a 0.7.6 layout loads with its folders,
    membership, order and collapse intact.
  * **Matrix subspaces** are the real hierarchy: only ROOT Spaces sit at the
    rail's top level, a subspace nests under its expanded parent at its REAL
    depth (was a hardcoded 0-or-1 approximation), and a subspace row is not
    draggable because its position is Matrix's. Several parents → nested under
    exactly one, deterministically; cycles → every Space stays reachable as a
    root; parent links only one side reports → resolved from the union.
- **`RoomInfo::childRoomIds` is DIRECT children in `m.space.child` order** on
  every backend. The Rust backend used to fill it from its payload's
  `descendants` (the TRANSITIVE closure), so everything that needed the
  admin's structure saw one flat run of the whole tree — the mock and HTTP
  backends were right, which is exactly why no test caught it.
  `enqueue_spaces` now emits `children` read from each Space's own state,
  ordered by the spec's comparator; `descendants` remains a fallback.
- **Space Home's lobby is SECTIONED (2026-09-23, Sable's shape)**, replacing
  the 2026-08-19 flat "Rooms and spaces" list, which read the TRANSITIVE
  `childRoomsDetailed()` so a subspace's rooms ran together with the Space's
  own ("you can't tell which rooms belong to each space"). The Space's own
  DIRECT rooms come first ("Rooms"), then ONE collapsible section per joined
  direct child Space listing THAT Space's direct children. ONE level of
  sections: a grandchild Space is a ROW in its parent's section and drills
  into its own Home; its rooms are never flattened into the section. An
  UNJOINED child Space is a row with Join in the section of its parent.
  Every row shows the room's topic as a second line (plain text, one elided
  line; an unjoined room's topic comes from `/hierarchy`, which is also the
  only source of member counts and `suggested`). Order inside a section is
  the parent's own `m.space.child` order (`RoomInfo::childRoomIds`), then any
  row only `/hierarchy` knows, in the SDK's spec order. The grouping, order,
  search (names AND topics; a subspace whose own name matches keeps all its
  rows; empty filtered sections are dropped; a search overrides folding) and
  the folded state are `SpaceManager::lobbySections()` — the view
  (`SpaceLobby.qml`) draws data and never hides rows with `visible:`. Folded
  sections are SESSION state per Space, cleared on sign-out: persisting them
  would write Matrix room ids into settings and need the account-removal
  sweep. `/hierarchy` is asked once per section Space (the SDK's listing is
  max_depth 1; `RoomDiscoveryController` is single-flight per Space).
  Kept from the flat list: search, the Suggested badge, Join / Ask to join /
  Request pending, the unread and mention badges, and the manager's
  multi-select Remove / Mark as suggested — now offered ONLY on the Home's
  DIRECT children (its rooms and its subspace sections, the latter also via
  the section's ⋮ menu), because those are the only children its
  m.space.child events can change. `removeRoomFromSpace` checks the DIRECT
  child list too: its old transitive pre-check sent an empty-via
  m.space.child into the Home for a subspace's room and reported "removed",
  and reported child Spaces and unjoined children "removed" without sending
  anything. **Removal sends `{}`, not `{"via": []}`** (2026-09-24, measured live
  on a throwaway Space): the spec calls both "not a child", but matrix-sdk-ui's
  space graph keeps an edge for `via: []` (it drops only content that fails to
  parse), so a removed child stayed in the Space's rooms, rail and room list.
  `enqueue_spaces` also filters children a Space's own state unlinked (empty
  via, unparsable, or redacted), which covers Spaces removed from the old way
  and a child SPACE whose own `m.space.parent` still points back (an
  event unparsable for any other reason keeps its link unless its `via` is
  missing or empty); and an empty
  `children` list is an answer, never a reason to fall back to the SDK's
  `descendants`. A JOINED room or subspace the parent's synced state no
  longer lists is never drawn from a cached `/hierarchy` answer. While `/hierarchy` has not
  answered, a section says "Loading rooms…", not "No rooms yet".
  A listing stopped by the 10-page / 200-row bound says more rooms may be
  available and offers Find by address; a filter miss on an incomplete
  listing says no LOADED room matched. A refresh is bounded (45 s overall,
  15 s per page) and can be cancelled; cancelling, a failed refresh or a
  partial one keeps the rows already shown (up to 200), and a late answer to
  a cancelled refresh is discarded. Retry refreshes only the incomplete
  section. The **"Joined" chip is gone** from rows: beside every room it
  read as the user's ROLE (Portuguese renders it "Membro"), and the row's
  action — Join, or the open arrow — already says it; the accessible name
  carries "not joined".
- The "room is in a Space you have not joined" banner (`spaceParentBanner`,
  `TimelinePane.qml`) says in one line what joining does (adds the Space to the
  sidebar; leave any time) and carries the detail in the info icon's tooltip:
  joining only adds the Space, joins no other room, and members can see it.
  Dismiss is stored per account AND per Space id
  (`SettingsManager::dismissSpaceBanner`, under the account's own settings
  group), so it survives restarts, covers every room of that Space, and goes
  with the account's other settings on sign-out. Joining stays available from
  the room's info panel. The Space name is whatever the local store knows; no
  network lookup is made for it, and it renders as plain text.
- Quick switching across rooms, direct messages, Spaces, invites, threads
- Activity ordering, unread state/navigation, first-unread and latest jumps,
  threaded receipts, and local marked-unread behavior
- Matrix presence indicators on unambiguous 1:1 DM rows, the People list and
  the member profile popover, via bounded client polling — Sliding Sync has
  no presence extension. §16 carries the mechanism and honesty rules; live
  validation NOT TESTED
- Presence DISPLAY is a setting separate from publishing
  (`presenceDisplay`: 0 Automatic, 1 Always, 2 Never; default Automatic).
  Automatic shows nothing until the server has answered one user, ourselves
  included, with anything but a bare `offline`; a presence-disabled Synapse
  (matrix.org) never does. Never sends no presence GET at all
- **Member power levels** via `Room::update_power_levels`, which preserves
  every other user's value including arbitrary custom numbers. OFFER policy
  is `RoomInfoController::canSetPowerLevel` (§5), applying what the server
  applies anyway: never above the viewer's own level, never against a peer
  at or above it, self-DEMOTION only, and an unknown target **FAILS CLOSED**
  — levels may legitimately be NEGATIVE (Element's "Restricted" is -1), so
  absence of the roster row, never a sentinel, is the unknown state.
  `roleLabelForLevel` renders 100/50/users_default as
  Administrator/Moderator/Member and **anything else as its number**: a room
  using 42 must not be relabelled 50 and must not be SAVED as 50. Nothing is
  applied optimistically — the write completes, the roster is re-read, so a
  rejection cannot leave a value the room does not have.
  `own_can_change_power_levels` is the SDK's `can_send_state`, never a role
  label. Live homeserver validation NOT TESTED
- **Join rule and canonical alias** in Room Information → Overview, each
  gated on the room's REAL required level for that state event. Only
  `invite`/`public`/`knock` are settable: restricted rules carry an
  allow-rule list this surface cannot build, and sending one with an empty
  list would silently lock the room to invite-only while claiming otherwise
  — a restricted room is displayed honestly and left alone. The alias path
  publishes the directory mapping first (`Client::create_room_alias`) when
  the alias does not already resolve to this room, because a server rejects
  a canonical alias it cannot resolve; clearing sends the state event with
  no alias and deliberately does NOT delete the directory mapping. Both ride
  the MEMBER snapshot, so a successful write must ask for a roster refresh
  explicitly. NOT TESTED
- **Room upgrades / tombstones**: banner-and-link, deliberately **NOT
  auto-follow**. The old room stays open and readable; the successor is
  OFFERED. Security reason: a transition discards navigation and draft
  context, and `m.room.tombstone` is state anyone with the power level can
  send — it NAMES the room you would be moved into. No code path changes the
  current room, joins, or leaves except as the direct result of the user
  pressing the banner. Room ids come ONLY from the SDK's
  `Room::successor_room()` / `predecessor_room()` (ruma `OwnedRoomId`);
  nothing hand-parses `m.room.tombstone` or `m.room.create`. The tombstone's
  `body` **NEVER crosses the FFI** (free text chosen by whoever sent the
  event, on a control the user is invited to click), so the banner uses
  Lightning's own wording. Joined successor → navigate, no join. Invited or
  UNKNOWN → join through `RoomDiscoveryController::join` (so error
  categories and wait-for-room settling cannot drift from Discover),
  navigate once settled; refused → stay put, reason inline. A successor we
  HOLD but cannot enter is the one case reported inaccessible; one never
  heard of is **Unknown**. `chainVerified` requires the successor's
  predecessor to point BACK; false-because-unknown means "not established
  yet", and only a CONTRADICTED chain withholds the room list's de-emphasis
  — a demotion WITHIN the room's own category, never a filter. Permalinks
  untouched. NOT TESTED
- **Unverified-session prompts**: `sessionVerificationNeeded` is true for
  exactly one actionable state — signed in, crypto-capable backend,
  `sessionTrustState == "Not verified"`. An SDK "unknown" with a snapshot
  that is not cross-signed is that state (a fresh account with no
  cross-signing identity sits there for good); only a cross-signed snapshot
  contradicting the SDK stays "Unknown", and "Cross-signing unavailable"
  (no SDK state yet) does not prompt. `sessionVerificationWarning` adds
  the per-account dismissal and ONLY the badges read it — the Sessions page
  states the fact from the undismissible property, so silencing the reminder
  never hides the truth. The dismissal is strictly account-scoped (NOT
  `appearanceValue`, which mirrors into a shared global fallback) and clears
  on verification, so it can never silence a later unverified session

### Room tabs (opt-in workspace)

- **One tab per room.** Opening a room from the list or switcher navigates the
  active tab and replaces its room when the room is not already open in another
  tab; only "Open in new tab" (room menu, Ctrl+Enter in the switcher) appends.
  The list is capped at 8 and refuses another tab instead of evicting one.
- **A tab owns its thread panel and reading anchor.** The thread is a real root
  event id, never the composite internal timeline id. Leaving records the top
  visible event (empty at the live edge); returning jumps there once the
  timeline is ready. While a restore is in flight the read hold suppresses
  marking; a failed restore lands at the live edge, releases the hold, shows
  one notice line, and normal visibility rules decide marking from there.
  Tab switches send no receipt of their own.
- Stored per account as `accounts/<slug>/workspace` JSON v1, never exported or
  synced and deleted with the account. Tabs for rooms no longer joined are
  dropped only after initial sync. A newer version's JSON is never overwritten
  before the user changes tabs. The lab is off by default and writes nothing
  while off.

### Workspaces and side-by-side panes

- **Model.** An account has 1-12 named workspaces; a workspace is an ordered
  row of 1-4 horizontal panes with relative sizes and one focused pane. A pane
  targets a room or a room+thread root. No grid, nesting or cross-account
  panes. One pane keeps today's single-room chrome exactly.
- **Uniqueness and focus.** A target appears at most once per workspace; a
  room pane's open thread panel counts as that thread. Opening a shown target
  focuses its pane. `app.currentRoomId` and every `app.timeline`/`composer`/
  `pagination` alias follow the focused pane, and a dialog or delayed send
  captures its own pane and is refused after a retarget, close or account
  switch.
- **Visibility and reading.** Only visible, rendered panes of the active
  workspace hold a backend view and model. Hidden panes send no receipts and
  flush the leave-time fully-read marker. Visible unfocused panes follow the
  normal window-active/near-bottom rule; notifications are suppressed only for
  rooms visible at latest.
- **Persistence.** One `accounts/<slug>/workspaces` QSettings value holds the
  JSON record (v1) and is written debounced; invalid panes drop individually,
  a newer or damaged file loads the default and is not overwritten until the
  user edits. Workspaces belong to one account: switching flushes and closes
  the outgoing panes before loading the incoming account's.
- **Unavailable targets.** Decided after initial sync: Loading before. A room
  the account has not joined (left, banned, invited, unknown) or a thread that
  failed shows a placeholder with the reason, "Choose another conversation"
  (quick switcher in replace-pane mode) and "Remove pane" when another pane
  exists. Entries are never dropped automatically; rejoining recovers in place.
- **Narrow windows.** Narrow when the pane area is below
  `paneCount × AppTheme.scaled(360)`: only the focused pane is rendered, with
  an accessible "Pane N of M" switcher in its header, while Ctrl+F6 /
  Ctrl+Shift+F6 cycle. Widening restores the saved sizes and all panes; narrow
  mode never writes sizes.
- **Stays single (focused pane only).** Event context, the thread list, room
  info/search panels, pinned messages, room upgrade, calls/RTC, sticker
  activity, quick-switcher history and back/forward history.
- **Live: NOT TESTED.**

### Timeline and media

- **Pinned messages** (`m.room.pinned_events`). Lightning invents NO storage
  format: **the list IS the state event**, read via
  `Room::pinned_event_ids()` with `Room::load_pinned_events()` re-reading
  `/state` authoritatively on the once-per-room probe and on change pokes
  (a store copy alone can lag or lack the state), written via
  `Room::pin_event()`/`unpin_event()`, **which do the read-modify-send
  themselves** — a concurrent change can never be clobbered by a stale list
  of ours. Each pinned id resolves through `Room::load_or_fetch_event()`
  (cache-first, one bounded `/event` on a miss, SDK-decrypted), fan-out
  bounded at `PINNED_RESOLVE_CAP` (32) sequential resolutions, 10 s no-retry
  each; longer lists report `truncated`. **The COMPLETE id list crosses
  uncapped**, because it answers "is this pinned?" for the message menu — a
  capped answer there would be a WRONG answer, not a partial one.
  `PinnedMessagesController` tracks the ACTIVE room (not the Room
  Information panel's room, which may be a Space home), never applies a pin
  optimistically (re-reads the authoritative list on success AND rejection),
  and a failed READ keeps the last known list — a flaky connection must not
  read as "nothing is pinned any more". A remote change arrives as a
  payload-free `room_pinned_changed` poke answered by re-reading, so remote
  and local converge on one path. Entry previews are decrypted text in an
  encrypted room: **MEMORY ONLY, never CacheStore**. NOT TESTED
- SDK-backed live timelines and local echoes
- Text, rich replies, edits, reactions, redactions, typing indicators, read
  receipts, mentions, and room-state activity rows
- Consecutive room-state activity collapses into one "N room updates" row.
  Days that hold ONLY activity merge into one row across their date
  dividers, which are hidden: "N room updates since <day>" (the divider's
  wording: Today, Yesterday, weekday, else the date), and the expanded list
  labels each day. A divider joins the run only when the days on both sides
  hold VISIBLE activity and the later day ends at another divider or the end
  of the loaded timeline; a day whose activity is followed by a message keeps
  its divider, so a message never sits under an earlier day's date. A day of
  only hidden activity (a disabled kind) does not join. The rows stay in the
  model; the merge is the leader/entries walk and
  `DividerIntroducesVisibleContentRole` (`TimelineModel::dividerJoinsStateRun`).
  Live look NOT TESTED
- Element-style read-receipt chips on live-room rows: newest 16 receipts
  cross the bridge with a truthful uncapped total, and **ONLY the local user
  is excluded** — a user's marker renders even on their own message, as in
  real Element; the earlier extra sender-exclusion made receipts vanish
  asymmetrically when the other side sent (docs/receipt-semantics.md).
  Thread timeline builders deliberately keep receipt tracking **Disabled** —
  SDK receipts are not thread-aware
- Images, files, clipboard images, encrypted attachments, media
  viewing/saving, animated GIF attachments, validated direct-raster previews
- Inline video/audio playback materializes the decrypted payload as a
  session-scoped 0600 temp file (wiped on sign-out/switch/exit); a BOUNDED
  speculative prefetch for on-screen video/audio rows (≤ 32 MiB declared,
  lowest priority, dropped on room switch) governed by the Privacy › Media
  "Preload videos and audio" switch alone (since 2026-10-20 the animation
  setting no longer gates downloads of playable media; a user whose
  gif/autoplay was "Never" — or legacy animateGifs=false — gets the switch
  turned OFF once on upgrade, marker `media/prefetchDecoupledFromAnimation`,
  and a version-1 settings export from such a user imports with it off;
  settings files are version 2 from then); and a
  locally extracted first-frame poster for videos without a Matrix thumbnail
  (JPEG, RAM image cache only — never disk). In-flight fetches are
  cancellable end-to-end (QML card → MediaBridge → `mx_rust_media_cancel`),
  and the SDK media store runs a retention policy (100 MiB of downloaded
  payload, 1 GiB in total since 2026-10-01; see the size rule below) so
  larger payloads do not enter or stall matrix-sdk-media.sqlite3
- **The SDK media store is encrypted at rest, and encrypted-room media is
  kept in it (2026-09-30).** `rust/src/mediastore.rs` opens the media store
  on its own, in `lightning-media-store/` inside the account's store
  directory, with a 32-byte per-account key that `src/matrix/MediaStoreKey.cpp`
  keeps in the SecretStore beside the tokens (so sign-out and account removal
  delete it with them). The state, event-cache and crypto stores are opened
  exactly as `sqlite_store(path, None)` opened them; only the media store has
  a key. Binding rules:
  * a key is made only when its record is PROVABLY absent — the read
    succeeded, the store can vouch for that miss, and the account's own
    access token reads back from the same store. A locked keyring, a damaged
    value, or a key that could not be written and read back all give NO key;
  * the plaintext fallback standing in for a keyring that did not answer
    (2026-10-01: a Linux desktop with NO Secret Service, e.g. COSMIC from the
    COPR) vouches for a miss only for an account it already holds secrets for
    — one signed in while no keyring answered. Its key is made THERE, exactly
    as on macOS and in a portable folder, and admits no encrypted-room media.
    For an account whose secrets are in a merely LOCKED keyring the fallback
    holds nothing, the miss stays inconclusive and no key is made
    (`MediaStoreKey::mayCreate`, `read`). Before this, such a desktop kept
    nothing at all, unencrypted-room media included. Residual (sign-in itself
    is refused during a keyring outage, so it cannot be the trigger): a
    fallback group that SURVIVES `migrateInsecureSecretsGroup` (a partial
    migration, or a group kept whole for a key it does not know) still holds
    the account's token; at a LATER outage the fallback answers for that
    account, a miss for the media key there is taken as absent, and a fallback
    key is made. The keyring-keyed store is then preserved for its old key,
    unsent attachments in it included, and that session keeps media in memory
    (`key_mismatch_preserved`); returning to the original key opens it again.
    After a PARTIAL migration the fallback group wins the next one, so the
    keys agree from then on; a group KEPT whole never overwrites the
    keyring's value, so each switch between an outage and a working keyring
    hands the store the other key and preserves it for the key it belongs to.
    Rare: it needs a group kept for a key a newer build wrote;
  * no key means an IN-MEMORY media store for the session: nothing kept,
    nothing on disk, never a plaintext file. The encrypted store on disk is
    left exactly as it is for the next start;
  * a store recorded for another key (`lightning-key-id`, a one-way id) is
    never re-keyed or deleted: it is preserved for that key and this session
    keeps media in memory (`key_mismatch_preserved`). A key marker that is
    unreadable, or absent from a non-empty store, is treated the same way: it
    cannot prove which key the store belongs to;
  * encrypted-room media is cached only in that store and only when the key
    is in a secure keyring (`isSecure()`: Secret Service, Credential
    Manager). Never as a kept file (`lightning-media-files/`), which is plain;
  * the old plaintext `matrix-sdk-media.sqlite3` is removed only when it is
    a readable store with no row pinned by the send queue (`ignore_policy`).
    A pinned row keeps the whole store in use for that session, whatever its
    age: the upload can finish, and new attachments sent then are written to
    it unencrypted. Its state is `migration_pending`, never "encrypted". An
    unreadable database, or lone -wal/-shm files, are preserved: they may be
    the only copy of an unsent attachment;
  * cache clearing (`rooms::clear_kept_media`, `mx_rust_media_cache_clear`)
    runs the SDK's own clean under a zero-size policy. It removes only rows
    the SDK considers evictable and keeps the send queue's pinned rows; it
    never deletes `lightning-media-store/` or its key record. Account removal
    is the only path that deletes the media store;
  * nothing from an encrypted room becomes a plain kept file, judged by the
    ROOM (unknown counts as encrypted), not by the media's own encryption;
  * the key is read through `SettingsManager::secretStore()` on every handle,
    never cached: `setSecretStore()` can swap it after a keyring outage, and
    no key is made while `secretBackendUnavailable()`, nor while
    `secretMissesAreInconclusive()` on a SECURE store. A session already open
    keeps the media store it opened; the swap applies from the next handle;
  * SIZE: 100 MiB (`MEDIA_STORE_MAX_FILE_BYTES`) of DOWNLOADED payload is the
    one cap (Rokas, 2026-10-01, raised from 24 MiB so a phone video from an
    encrypted room is kept). Lightning applies it itself before writing
    (`mediafetch::cache_put`), and an unencrypted-room file above it is a kept
    file, so no size falls between the two. The SDK's `max_file_size` is
    measured on the ENCODED row, which the keyed store makes 1.5x larger
    (ciphertext serialized as a msgpack array of integers; measured 1.5000x),
    so the policy is `MEDIA_STORE_ENCODED_MAX_BYTES` (151 MiB). The total
    (`max_cache_size`, also encoded bytes) is 1 GiB, about 680 MiB of media.
    Until 2026-10-01 the policy WAS 24 MiB, which kept only ~16 MiB, and an
    unencrypted-room file of 16-24 MiB was kept nowhere;
  * LIMIT: encrypted-room media over 100 MiB is never kept (a kept file is
    plain on disk), so it is downloaded and decrypted again every session.
    Cost of the size: a keyed write or read of a payload holds ~3.5x it in
    memory transiently (payload, ciphertext, encoded row), and the INSERT
    holds the store's single write connection while it runs;
  * Settings shows what THIS session keeps beside the checkbox
    (`MatrixClient::mediaKeepState`, read from `mx_rust_media_store_state`
    once the client is built): kept / kept except encrypted rooms (key not in
    a secure keyring) / kept except encrypted rooms this session (the old
    plaintext store, kept for an unsent attachment, never labelled encrypted)
    / not kept (first session after sign-in, keyring locked or its key
    unreadable or belonging to another key, an unreadable store, or both
    store locations present without a layout marker);
  * `mediaStoreKey` is one of the keys `migrateInsecureSecretsGroup` moves, so
    a fallback group holding it still migrates whole. A key the fallback made
    is thereby PROMOTED: once a secure keyring holds it, the same store opens
    with `admits_encrypted` and encrypted-room media is kept from then on.
    What the store already holds then is unencrypted-room media and the send
    queue's attachments, written under a key that was on the same disk.
  On an insecure store (macOS, portable, a desktop with no Secret Service or
  Credential Manager) sent attachments, encrypted rooms
  included, are still kept by the send queue, encrypted with a key on the same
  disk; disclosed in docs/privacy.md and the Settings note. A first sign-in has
  no saved record yet, so its first session runs in memory and the key is made
  at the next start; a memory session loses an upload still running at quit.
  Live validation: NOT TESTED.
- **Outgoing videos carry a real poster thumbnail.** `AttachmentQueueModel`
  drives the same `VideoPosterExtractor` the receive side uses; the decoded
  frame is also the only honest source of the video's width/height and
  duration on the send side. Dispatch waits for the poster and nothing else;
  extraction failure is NOT send failure. Bytes cross
  `mx_rust_timeline_send_video`/`mx_rust_thread_send_video`, are re-validated
  by magic sniffing (`rooms::PosterBytes`, ≤ 2 MiB, SVG and every non-raster
  refused; a refusal degrades to no thumbnail), and become
  `AttachmentConfig::thumbnail`. **The SDK owns everything after that** —
  upload, encryption alongside the payload, the thumbnail fields on the
  `m.video` event. Nothing in C++ builds thumbnail content or encrypts
  anything. Live Element interop of sent posters: NOT TESTED
- **Element-style Hide image / Show image**, on image and sticker rows only.
  PURELY LOCAL: nothing is redacted, edited, deleted or sent, no other client
  sees anything, and `MediaVisibilityStore` reaches no MatrixClient and writes
  no account data (asserted). THE contract is GEOMETRY —
  `MediaHiddenPlaceholder` fills the media box and contributes no implicit
  size, so the row keeps the exact rectangle the picture reserved and the
  timeline does not move; a text row in its place would jump every message
  above it. State is keyed by media identity in the STORE, never in the
  delegate (a timeline row is destroyed the moment it leaves the cache
  buffer). **Session-only, per account within the process**: `SettingsManager`
  stores the hidden set under the active account's saved slug, with no global
  fallback, so one account never inherits another's on an account switch or
  sign-in in the same process — the login path sets the active account to the
  signed-in user before reloading, including when it replaces a live session.
  The first load for an account in a new process discards its stored list, so
  a restart clears every hide. Sign-out drops the in-memory set and removes the
  saved account record, hidden list included, so signing back in starts empty.
  No Matrix standard exists, so nothing goes to account data — a local
  preference, like a collapsed rail folder. This session's hides are listed in
  Settings (Privacy & security: this account's hidden count, the per-key
  list with an individual Show per key, and Show all). Bounded at 4096
  keys; at the cap a new hide is refused until one is shown. Hiding starts NO fetch
  and removes nothing from the cache; the `Image` source is CLEARED (an Image
  with a source still holds the decoded pixmap) and a hidden GIF stops
  animating. Hide is on the action bar and in the menu; once hidden the
  placeholder's Show image is the only control, because a second control
  offering to hide what is already hidden is noise. Live validation NOT TESTED
- **Spoiler media (MSC4193, GitHub #69).** Read: an image or video whose
  content (original, or its latest edit's `m.new_content`; either marks it)
  carries `page.codeberg.everypizza.msc4193.spoiler: true` or a stable
  `m.spoiler` object renders under `SpoilerCover`, with the
  `...spoiler.reason` / `m.spoiler.reason` text (bounded, controls and bidi
  overrides stripped). The cover never draws the picture: the full `Image`
  source is cleared and the cover decodes the SAME bridge source at 8-32 px
  (`sourceSize`, which `MediaImageProvider` honours) under a blur, so no blur
  setting can show more than a smear and nothing is fetched that the row would
  not fetch anyway. Click, Enter or Space reveals; revealed ids live in the
  `SpoilerState` singleton for the session. A reply quote of a LOADED spoiler
  shows no thumbnail. Send: the composer chip's toggle marks an image or video;
  the SDK attachment path builds typed content that cannot carry the field, so
  `rust/src/spoiler.rs` uploads through the SDK (`upload_encrypted_file` in an
  encrypted room) and queues the raw event with `send_raw`, adding the
  reply/thread relation via `Room::make_reply_event`. Only the unstable key is
  SENT (what Cinny and Sable read); the stable name is read, never written,
  until the MSC merges. The sender's own local echo is not covered until the
  remote echo arrives. The image viewer leaves covered spoilers out of its
  list and strip, the Media browser covers its tiles (the first activation
  reveals), forwarding keeps the marker (or refuses), and the thread panel has
  the same toggle. The upload runs off the room's ordered send lane under a
  size-scaled timeout; only the queueing of the event takes the lane. Gallery
  items, audio and stickers do not honour the marker yet (`docs/open-items.md`).
  Blur strength: Settings, Privacy, Media. Live validation NOT TESTED beyond the
  swarm round recorded in the branch report.
- Backward pagination and retry, stable navigation, loaded-timeline search,
  message links/permalinks, message details, context menus, sender profiles
- Link previews with encrypted-room privacy controls and security validation
- **Issue and pull-request links get a context card without a request.** A
  link on the public hosts `github.com`, `gitlab.com` or `codeberg.org` whose
  path is an issue/PR is shown as a card naming the provider, repository and
  number. The card comes from the URL the message already displays: no fetch
  happens, no credential is used, and the card's URL drops any query or
  fragment, so a token in the original link is never opened from the card.
  A host outside that list — including every self-hosted/private forge — is an
  ordinary link with the normal preview consent path. The card's Preview
  button uses that same consent path when the user asks.
- **A link that is itself an image or a video shows as that media** (setting
  "Show images and videos from links inline", `previews/inlineMedia`, ON; it
  is presentation and loads nothing itself, and has its own NOTIFY so a
  toggle does not make rows re-request evicted previews). A direct image
  draws inline and a click opens the in-app
  viewer (zoom, copy, save, Open in browser); a video, or an image over the
  5 MiB inline cap, is a cover that fetches NOTHING until Play or View. The
  preview reads a 64 KiB head and describes a video from it, so the body is
  never downloaded to preview it (it used to read 5 MiB of an mp4 and show
  nothing). Invariants: every byte goes through `rooms::safe_open` (https,
  public DNS pinned, no proxy, every redirect re-validated) and is validated
  by magic (`rust/src/linkmedia.rs`, caps 25 MiB / 50 MP image, 100 MiB
  video); MediaBridge reaches a link only through a `link:<sha256>` key that
  `LinkPreviewController::resolveLinkMedia` answers, and only for a preview
  that LOADED, with inline media on, and not when the preview already knows
  it is over the cap; loaded is per URL but contacting the site is per ROW
  (`mediaAllowed` = auto-load for the row's room class or its own consent), so
  a card that came from another room's preview states that the site sees the
  IP before the Play/View press that records the row's consent; a row whose
  cache entry was evicted (64 MiB budget) opens the browser on click, never a
  dead click; an image the preview holds is served from those bytes
  and a server-route image from the homeserver's mxc, so opening the viewer
  contacts the site again only for an over-5 MiB image; a link leaves no
  learned size or dimensions on disk; no QML Image or MediaPlayer ever gets
  the URL. A server answer for a direct image (mxc plus a raster type, no
  title) is now used instead of falling back to a direct fetch. Preview
  images are held within a 64 MiB budget. og:video is NOT supported: a page's
  video is a second host and a second policy question. Live validation NOT
  TESTED.
- Smooth mouse-wheel motion, touchpad pixel scrolling, configurable wheel
  speed, keyboard scrolling, and per-room position preservation
- **Copying several messages.** A mouse drag that starts in a message's text
  and leaves its row selects across rows (`MessageDragSelection.qml`, used by
  the timeline and the thread panel): the end rows keep a partial text
  selection from the press and the pointer, the rows between are selected
  whole, and dragging into the top or bottom 40 px auto-scrolls, which
  paginates like any other scroll. Ctrl+C, or the row menu's Copy text / Copy
  messages while the row is in the selection, copies plain text built FROM
  THE MODEL by `TimelineModel::plainTextForMessages`, the same formatter as
  the Shift+J/K / Shift+C keyboard range: a `Name — time` line at the start
  and whenever the sender or the day changes (the date is added unless it is
  today), then each message's text. Without a drag, keyboard Ctrl+C copies
  just the bodies in timeline order with a blank line between messages;
  both keyboard formats also work on a single selected message. An end of
  a drag copies only its selected part when that part is a prefix/suffix of
  the model text; otherwise (a pill or inline image painted differently) it
  copies the whole message. Media without a caption, state and virtual rows
  are left out. A new left press in the view, Escape, or a room/thread change
  clears it; a click outside the view does not. Disabled while forwarding or
  bulk-deleting. Live GUI NOT TESTED.

### Shared playback: watch and listen together

- **Sources are Matrix media only.** A session is bound to one visible,
  non-redacted `m.audio` (including a voice message), `m.video`, or a
  recognized audio/video `m.file` the existing validated media path can play.
  The source is resolved by event ID through the SDK timeline and MediaBridge
  under the existing size/format caps; images, stickers, other files,
  undecryptable sources, unrevealed spoilers and unknown events are refused
  with a reason. No external URL, web player, YouTube/DRM or streaming service
  is fetched.
- **Consent is explicit.** Starting a session publishes only a paused
  invitation. Join loads the source paused; nothing starts on creation, join,
  history, scrolling or a heartbeat. Follow playback is a separate action;
  sound starts only after a matching nonce-bound sample from the authenticated
  winning controller and a live 20 s lease. A call, disconnect, account/room
  change, source edit/redaction, session end or explicit Leave revokes the
  arm; playback never resumes automatically and the user must Follow again.
- **Synchronization is best effort.** Samples carry a logical control stamp and
  a position; a known SDK event age may add at most a 2 s transport correction.
  Drift inside 750 ms is left alone, correction happens at most once per 2 s
  and following stops after three failed corrections. This is not
  sample-accurate and promises no millisecond clock; it depends on the room's
  transport, and no sender timestamp is trusted for security.
- **Who issued the accepted control** is the SDK-authenticated sender of the
  winning control, resolved through the room's member profile. It is not a
  presence or roster claim, and the UI does not invent participants from
  absent events. The invitation's Join/Follow/Leave and the joined bar's
  Follow/Pause locally, Play/Pause, Seek, Expand and Leave are ordinary
  focusable Qt controls reachable by Tab and keyboard activation; status
  changes and heartbeat updates do not move focus. Titles, sender names and status are plain text.
- **Tests:** `shared-playback`, `shared-playback-player`,
  `shared-playback-video-qml`, `shared-playback-qml`. A 25-cycle lifecycle
  loop (join, source replacement, follow, overlay attach/detach, row-sink
  destruction, call interruption, leave) asserts exactly one outstanding pin
  while joined and zero after leaving, no fetch cancels, the same single
  player object throughout, an inactive timer and empty seen/candidate sets
  after leaving, and under 16 MiB RSS growth after the first cycle. Real GUI
  driving, real-codec decode and two-client live behaviour are NOT TESTED
  here; the final verification gates own them.

### Threads

- SDK `TimelineFocus::Thread` timelines and `ThreadListService`
- Thread panel and per-room Threads view, real `m.thread` text/rich replies,
  follow/unfollow where MSC4306 is supported, threaded read receipts, and
  pagination. Replying in a thread (text, attachment, poll, sticker)
  subscribes automatically once the server has accepted the reply, with that
  reply as the MSC4306 `automatic` event, as Element does; only on a server
  that advertises `org.matrix.msc4306`, and a later unsubscription is
  honoured by the server. `with_subscriptions` stays false (§8 of CLAUDE.md),
  so being mentioned in a thread does not subscribe, and the subscription
  does not change this device's push verdicts (2026-10-15)
- Thread image/file/clipboard attachments through the SDK including
  encrypted rooms, with local echoes, send state, retry/failure handling.
  Thread video sends carry the same locally extracted poster
  (`mx_rust_thread_send_video`), still routed through the thread-focused SDK
  timeline so the `m.thread` relation and encryption stay SDK-owned
- Element-style root summary cards with server reply counts, latest
  metadata, live updates, conservative unread indication
- **Thread voice messages.** Same mic, pill, waveform, cancel and send as
  the room composer, reusing the ONE shared `VoiceRecorder`;
  `rooms::send_thread_voice_path` builds the same `AttachmentInfo::Voice`
  and routes through `mx_rust_thread_send_voice`. Invariants:
  * **NO room-send fallback, ever** — a thread voice message that cannot
    reach its thread must fail, never land in the main timeline.
  * It hands over **BYTES, not a path**. The SDK resolves
    `AttachmentSource::File` with `fs::read` INSIDE its spawned task, so
    reclaiming the recording when the panel closes (one click after Send)
    could delete it before it was read, and the advanced thread generation
    would suppress the failure report. Do not switch back to `File`.
  * Recorder ownership is ONE authoritative value
    (`AppController::voiceOwner`), never two per-composer flags: with two,
    recording in the room composer and then in a thread (opening a thread
    does not change `currentRoomId`, so cancel-on-room-change never fires)
    left both armed and one `ready()` sent the same file to BOTH.
  * Ownership is taken only AFTER a successful start and is NEVER stolen
    from a live recorder — `VoiceRecorder::start()` refuses while
    Recording/Processing and returns false WITHOUT emitting `failed()`, so
    moving ownership first orphaned the microphone with no pill and no
    owner, for up to 15 minutes and across sign-out.
  Live mic capture and Element interop: NOT TESTED
- **Thread participant facepiles.** matrix-sdk-ui 0.18 exposes NO
  participant list: `ThreadSummary`/`ThreadListItem` carry only the root
  sender, the latest reply's sender and a count of REPLIES — `num_replies`
  is not a participant count. Participants therefore come from the thread's
  own events via `Room::load_or_fetch_event_with_relations` (cache-first),
  deduped by user id in Rust, root sender first then first-appearance order.
  Only user id, display name and avatar mxc cross the FFI — never event
  content. `ThreadManager` caches per (roomId, rootEventId), cleared on
  sign-out; requests are idempotent per root and an unanswered one is
  released after 60 s so a root never becomes permanently un-retryable.
  **An empty list means UNKNOWN, never "nobody"** — a FAILED lookup is
  deliberately NOT cached, and the card falls back to the latest sender's
  avatar. No "+N" badge: the distinct total beyond the cap is not known.
  Fan-out is BOUNDED (the timeline is not virtualized, so every root's card
  calls `requestParticipants` on the same frame):
  `kMaxConcurrentParticipantFetches` (4) concurrent + a FIFO queue capped at
  64, beyond which a root is DROPPED, keeping it genuinely retryable rather
  than queued forever. A slot is released by the answer, by the 60 s
  timeout, **and by a FAILED (empty) answer** — otherwise one failure per
  round would shrink the pool permanently. Dedup covers cached, in-flight
  AND queued roots. `setActiveRoom()` discards QUEUED work for other rooms
  but deliberately leaves IN-FLIGHT work running: the cache key is
  `(roomId, rootEventId)`, so a late answer can only populate its own room
- True thread-reply filtering from the live main timeline, cold-cache
  initial loading, stable per-thread scrolling, quick-switch navigation, and
  in-place thread E2EE recovery
- **Thread style setting (2026-10-23), Settings > Appearance.** `threadStyle`
  0 = Thread panel (Element-like, DEFAULT, everything above unchanged) or
  1 = Inline (Nheko-like). Account-scoped like `messageLayout`, synced.
  * Inline builds the live room timeline with `TimelineFocus::Live {
    hide_threaded_events: false }` (`TimelineRegistry::threads_in_live`, FFI
    `mx_rust_timeline_set_threads_in_live`, carried onto every fresh handle);
    changing the setting reopens the open room. Thread replies are then
    ordinary rows of the room timeline in time order, so keyboard selection,
    double-click reply, `:shortcode` completion, search and every row action
    work on them without a second implementation. Each root and reply carries
    a thread tag (`threadTag`, the root id's identity ink) in a dedicated
    trailing-edge rail, mirrored in RTL. The rail reserves width rather than
    height and keeps the message, hover actions and receipts outside the tag.
    The tag falls back to its icon when the label does not fit.
  * Two presentation filters on `TimelineModel`, zero-height like the
    room-activity filter (rows stay in the model, so selection, search and
    receipts keep their indexes): `threadFilterRootId` narrows to one thread
    (root + replies), cleared on a room switch -- since 2026-10-25 NO user
    affordance sets it (see "Focused threads" below); `hideThreadReplies` is the inverse — the room without any thread
    reply, roots keeping their summary card — a persistent global setting
    (`timeline/hideThreadReplies`) switched from the room header
    (`threadRepliesToggleButton`). The narrowed thread wins while set; the
    filter bar's "Back to the room" returns to the room as the reader keeps it.
  * **§8 still holds for sending**: while narrowed, the ROOM composer targets
    the thread. In the interleaved Inline view, its target chip offers the
    room and recent threads from the Threads list, without opening a thread
    or changing the timeline filter. Ctrl+Shift+T targets the selected
    message's root (or its thread root if it is a reply), and focuses the
    composer; Ctrl+Alt+Shift+T or Esc on the chip returns to the room. Both
    shortcuts are rebindable. `MessageComposer::threadTargetRootId` persists
    across sends, clears on a room switch, and selects the corresponding
    draft and attachment tray. Text, rich text, replies, attachments, voice,
    polls, GIFs and stickers go through the SDK THREAD send paths
    (`sendThreadReplyTo`, `sendThread*`) when the effective target is a
    thread, never a room send. A reply to a thread reply shown inline still
    goes into its thread as an in-thread reply; the chip shows this effective
    destination.
  * The automatic read receipt covers only what the reader can see. Inline
    with the room shown whole it is UNTHREADED (the newest row may be a
    threaded event, which a main-thread receipt cannot name, and the reader
    saw those replies). Narrowed to one thread there is NO automatic receipt
    (`latestReadableEventId` is empty). With thread replies hidden it targets
    the newest non-thread row on `ReceiptThread::Main`, so hidden replies stay
    unread. Panel mode keeps `ReceiptThread::Main`. AppController pushes the
    choice (`setUnthreadedReadReceipts`, FFI `mx_rust_set_unthreaded_receipts`).
    Found in review: the first version sent an unthreaded receipt at hidden
    rows in both filtered views.
  * An undecryptable thread reply is an ordinary UTD row with a tag inline;
    the one-line "waiting for keys" notice is panel mode only.
  * **Focused threads (2026-10-25) are the SDK thread session in BOTH
    styles.** Every "open this thread" affordance -- tag, "Reply in thread",
    summary card, Threads list, notification, voice player -- goes through
    `AppController::showThread`, which opens `ThreadController`
    (`TimelineFocus::Thread`: full thread history independent of the loaded
    room window, the thread's own draft, thread receipts). The inline style
    used to narrow the loaded room rows instead, which could only show
    replies that happened to be loaded and gave the thread no draft of its
    own. Where it is shown is `threadPlacement` ("Threads open in": 0 Side
    panel, 1 Main view; account-scoped, export-only). Until chosen it is
    DERIVED from `threadStyle` (Panel -> side, Inline -> main), so existing
    configurations keep their meaning; an explicit choice is stored and wins.
    Main view is the same `ThreadPanel` instance laid out over the whole
    pane: the room column stays alive (scroll position kept) and reports
    itself not visible, so the room is not read while the thread covers it;
    the header offers Back to the room and a placement switch, which only
    writes the setting (the session is never closed or reopened).
  * Room composer drafts are per conversation: retargeting it at a narrowed
    thread saves the outgoing draft and restores the incoming one under
    `MessageComposer::draftKey()` (`MatrixClient::threadTimelineId` for a
    thread -- the panel's key, so a draft follows its thread between
    placements). Leaving edit mode (cancel or a sent edit) restores the
    pre-edit draft. Live homeserver/Element interop of inline mode: NOT TESTED.
  * The thread card counts what the thread panel shows: replies the panel
    hides (hidden event types) are subtracted from the SDK summary's count,
    and a hidden latest reply is replaced by the newest shown one
    (`skip_hidden_thread_replies`, from the event cache only). When no shown
    reply is cached the card shows the count alone, never a senderless
    preview; an open thread panel that shows a reply refreshes that card at
    once (one `set` for its row, never a reset), and otherwise the count-only
    answer is re-read at most every 5 s. Accepted
    limits: a hidden reply the cache never saw is still counted; a UTD reply
    that decrypts to a hidden type stays counted until the summary next
    changes; `thread_unread` is the SDK's; a swapped-in latest reply shows its
    original text, not its latest edit; the thread list (`ThreadTally`) is
    unchanged.
- **Layout preset (2026-10-25), Settings > Appearance > Layout preset:
  Lightning / Nheko compact.** `layoutPreset` (account-scoped, synced) is a
  PROFILE for the presentation keys `messageLayout`, `messageSpacing` and
  `threadPlacement`: in Nheko compact their getters answer the profile's own
  override (`ui/nhekoCompact/*`, account-scoped, never synced or exported)
  else the preset's value (Small avatars, Cozy spacing, threads in the main
  view), and their setters write that override. The Lightning values are
  never written by the preset, so switching back restores them exactly; a
  preset change announces only the keys whose answer moved (one transaction).
  `layoutPresetCustomized`, `presetSuppliesValue(key)` and
  `resetLayoutPresetOverrides()` drive the Settings hint, per-control origin
  label (`PresetOriginLabel`) and Reset. Fonts, text scale, palette, privacy,
  notification and media choices are not presentation keys. Message layout 3
  "Small avatars" (also selectable on its own): flat rows, a 20 px avatar in
  the sender header ABOVE the body (`senderHeaderAvatar`), no gutter avatar,
  2 px between continuations and 6 px between senders at Cozy, and the user's
  own text size (unlike Compact, which drops avatars and uses 13 px). The
  thread panel follows it. NOT YET in the preset (Part 2 ledger): room-list,
  rail, header, composer and dialog density; the one-hour grouping window;
  measured Nheko parity (NOT TESTED). Exporting while the preset is selected
  writes effective values, and an import applies them to the selected profile.
- **Thread and density follow-ups (2026-10-26, wave 2).**
  * Nheko compact also tightens chrome through `AppTheme.compactDensity`
    (read from the settings): `headerBandHeight` 60 -> 48 (room, room list,
    Room information, Settings; the thread header derives from it),
    `roomRowPaddingV` 6 -> 4, composer outer inset 20/16 -> 12/8. No text size
    changes. Dialogs, menus and the Channels presenter are not converted yet.
  * Room list, Spaces rail and side panel widths are remembered per layout
    preset (device-local; Nheko compact under `nhekoCompactWidths/`, starting
    from the Lightning width); export and import carry the Lightning widths
    (`settingsport::readSettings` / `writeSettings`).
  * A followed thread re-pins to its newest reply when rows above it grow
    (it used to open part-way through its history); a reply arriving while
    the reader is up in the thread is counted on a jump pill and sends no
    receipt; the header has an explicit Mark this thread read
    (`ThreadController::markReadNow`, threaded receipt only).
  * The Inline style no longer draws a thread reply's `is_falling_back`
    `m.in_reply_to` as a quote card (`event_item_to_json`); an explicit
    in-thread reply still quotes.
  * Classic room list: an "Unread/Mention above/below" pill scrolls the list
    to the nearest off-screen unread room without opening it
    (`RoomListModel::attentionRowFrom`).
- **Thread panel parity (2026-10-23).** The panel composer has the room
  composer's `:shortcode` completion popup and `:alias: ` auto-convert
  through the SAME C++ rules (`MessageComposer::emojiCompletionsForText`,
  `emojiCompletionEdit`, `shortcodeAutoConvertEdit`, which return an edit
  instead of owning the text), and thread sends take the same send-time
  emoji pass (`applyOutgoingEmoji`, so installed-pack `:shortcode:`s become
  inline emoji in threads too). While the panel holds a thread,
  `composer.focus`, `timeline.selectLatestMessage` and
  `timeline.resumeMessageSelection` drive the panel, and its reply list takes
  the MessageSelectionContext keys (older/newer, half pages, reply) with the
  same delegate mark and eligibility as the room timeline.

#### Threads in the Activity Center (Q1)

The Activity Center's Threads area groups its bounded account activity rows by
real `(room_id, root_event_id)` and keeps the newest exact reply as the open
target. Unread is a conservative dot from a notification not yet covered by a
confirmed threaded/unthreaded receipt or reconciled room read state. Seeing an
activity row, opening the list, or marking notifications seen does not mark a
thread read. A mention cue is a still-unread highlighted row; Participating
means a classified reply in a thread the user started/joined or a direct reply.
Following is only shown when the server reports an MSC4306 subscription; the
model queries at most 50 discovered roots per visit and never guesses a state.
Muted rooms are hidden under the existing Activity Center notification-mode
rule, not marked read. It does not enumerate unrelated threads: those remain
in the per-room SDK Threads list. The server's highlight notification feed is
paged by `next_token` 60 at a time, with a retry that keeps the same cursor.
If the server lacks `/notifications`, older discovery is explicitly unavailable.
No participant fan-out or all-room polling is involved.

The Threads area also filters by Mentioned (any mention in the thread, read
or not) and To do: threads holding a message marked "Needs reply" or
"Waiting", a saved message or a reminder (`ActivityModel::PersonalThread`,
fed by real room and root ids only; composite ids are refused). Such a thread
is listed even when no activity row names it, opening the marked message. An
empty list says why when it cannot know: the server does not report followed
threads, or older activity is unavailable.

#### Follow-ups and catch-up

"Needs reply" and "Waiting for reply" are personal marks on a message, set
and cleared from its menu and listed under Activity › To do
(`FollowUpController`). Nothing is inferred: no message gets a mark the user
did not set, and only the user marks one done. Sending a reply to a marked
message, or a message in its thread, shows "You replied" on that row as an
offer. Marks are local to this device in `follow-ups.json` under the
account's recorded root (`kAccountFiles`): room id, event id, thread root, the
state and a time, at most 500, written atomically, never any text. Nothing
here sends a receipt or touches the server. A due date is an ordinary
reminder on the same message.

**Local automation rules.** A rule matches a received message's text
(case-insensitively) and sets one local follow-up mark, "Needs reply" or
"Waiting"; that is the complete action set. Only messages from another sender
that are not on the user's ignore list and are not undecryptable placeholders
are observed. A rule cannot send, redact, invite,
add an account-data event or contact another service — such action names are
refused at creation and on load. Rules are evaluated only for events sync
already delivered, one pass per event, at most four actions per event, never
from an action itself, so evaluation cannot loop. The same event and rule
produce the same plan, and an event already carrying the rule's mark is not
marked or logged again, so replay is deterministic. The Preview action runs the
same matcher on a sample the user types and changes no mark, log or rule. Rules
persist in `automation-rules.json` under the account's recorded root (name,
looked-for text, optional room id, action, enabled); no message body, sender or
event id is written there. The run log is memory-only, capped at 200, and the
pause switch stops evaluation without affecting previews.

Activity › All opens with a catch-up card while anything is unread
(`ActivityModel::catchUp`): unread mentions and replies, threads with unread
replies (grouped by real room and root), and polls received since sign-in in
rooms still unread. Every item opens its exact event; muted rooms are left
out. It counts messages it cannot decrypt yet and names its coverage gaps:
older activity not loaded, not available from the server, or past the
activity limit. It is computed from loaded activity and stores nothing.
Pinned-message changes are not included (the sync signal carries no event).

### Private scratchpad

An account-scoped note area owned by `ScratchpadController` and exposed to
the shell as `app.scratchpad` (`qml/ScratchpadPanel.qml`, opened from the
command palette). The note is the user's own plain text: it persists in the
account's settings
store like an unencrypted-room draft (`accounts/<slug>/scratchpad/text`),
is refused without an active account, is never sent, never logged, and is
not part of settings sync or export. It is NOT an encrypted note store, and
the panel says so in those terms. The editor is deliberately not the message
box: Enter makes a newline and nothing in it has a send path.
`moveToRoomDraft(roomId)` writes the note as that room's draft (memory-only
for encrypted rooms, per the draft contract) and then clears the note; it
refuses, keeping the note, when the room is unknown or already holds a draft
of its own (`moveRefusal` `target-has-draft`: an existing draft is never
replaced), or when the room is open with a reply, an edit, a thread target or
text in the message box, whose next draft save would clobber the moved note.
A successful move reports `lastMoveDraftPersisted` from the draft contract's
own rule, and the panel says so when the draft will not survive a restart.
For the currently open room the note
is staged straight into the composer (`MessageComposer::setText`), so the
user reviews it there before sending; for other rooms it is restored the way
any room draft is. Signing out clears only the in-memory copy, like a room
draft; the stored note stays with the account.

### Saved messages (Q4)

The personal saved hub uses the existing SDK global account-data transport,
with the allow-listed type `org.lightning_matrix.saved_messages`. Lightning
had no general message bookmark state; `m.room.pinned_events` is shared room
state and cannot represent a personal bookmark. The namespaced type is used
so it cannot collide with Matrix's standard events or another client's private
schema. Version 1 contains only `entries` of `{room_id, event_id,
thread_root_id, saved_at_ms}`. The Rust boundary validates real Matrix IDs,
rejects internal composite IDs and every extra field, and caps the event at
16 KiB / 100 references. It contains no preview, filename, message body,
media URL, key or token. **Global account data is readable by the homeserver
and is synchronized across devices**: room/event/root identifiers and save
times are exposed there. The feature has one default, with no special-case
sync toggle. This is the account-data storage path requested for the absent
bookmark foundation; it is not an encrypted private note store.

The hub resolves content on demand through the SDK's cache-first
`load_or_fetch_event` source path, at most four events at once and without
downloading media. Resolved previews live in memory only and are dropped on
account switch, reload, or redaction. A missing/redacted/undecryptable event
remains a saved reference with an unavailable label; no old excerpt is stored
in account data. Open routes real room/event/root IDs through the same exact
navigation used by Activity. Save/remove writes are serialized; a failed write
restores the prior local list. Account data has no compare-and-swap, so
simultaneous edits from two devices to this one event can overwrite each
other; a server read after writes converges to its accepted state. This
limitation needs live multi-device validation before a stronger merge claim.

Capacity: with ten or fewer slots or under 10% of the 16 KiB left, the hub
and the "Message saved" notice state both remaining limits. A save that would
exceed either limit is refused and the server's list is kept as read, never
trimmed. A record over either limit or with an unknown version is shown as
unavailable and never overwritten, so a newer schema written by another
device survives; version 1 needs no migration. If, within the session, a
reread brings back one of the last 100 references this device removed (same
save time), the hub says another device restored it instead of hiding it.

**Tags, collections and notes (2026-11-28).** A saved reference may carry
device-local collection names (at most 10 per reference, 40 characters each)
and one personal note (at most 2,000 characters), stored in
`saved-message-meta.json` under the account's recorded root, 0600 and deleted
with the account. They never enter the account-data event, so another device
does not receive them; the local metadata is kept when the server list changes
(re-adding a reference restores its tags and note) and is removed when the user
clears both fields. A redacted or unavailable message keeps the user's own note
and clears any resolved preview; nothing auto-copies message text into a note.
A user-created collection filter only narrows the shown references.

**Links shelf.** The hub's Links filter lists saved messages whose resolved
body contains an https URL. The URL is read from the resolved event in memory;
like the preview it is never written to account data and never fetched. Read
state is local to this device in `reading-shelf.json` under the account's
recorded root: room id, event id and nothing else (no URL, host or text). It
is dropped when the message is redacted or when a later successful server read
no longer lists it, and the file is removed when its last mark goes. Opening a
link launches the same validated external URL path as any other link; the
source room and event stay on the row, and no page is fetched in the
background. There is no snapshot store, so there is nothing to retain or
delete: the shelf shows only what the saved reference still resolves to.

### E2EE

- SDK-owned encrypted sending/receiving and persistent crypto store
- Crypto readiness/health model and sanitized recovery diagnostics
- Verified-session secret gossip, plus three automatic routes from "this
  message cannot be decrypted" to a key (Rokas's decision, 2026-10-13; until
  then only Lightning's own passes existed, see CLAUDE.md §9):
  - **SDK backup download after a decryption failure**
    (`BackupDownloadStrategy::AfterDecryptionFailure`, `encryption_settings()`
    in `rust/src/lib.rs`). matrix-sdk 0.18 installs a UTD event handler and a
    `BackupDownloadTask`; `Room::decrypt_event` feeds the same task, so sync,
    pagination and retries all count. Per failing Megolm session it waits
    100 ms, skips if the key arrived meanwhile, if backups are not enabled, if
    that session was downloaded in the last 24 h or recently failed (its own
    backoff), and otherwise fetches that ONE key. It replaced `OneShot`, which
    downloaded the whole backup in one unpaginated request when the backup key
    arrived (upstream's own comment: "doesn't work for any sizeable account")
    and never again. Consequence: history that failed BEFORE the backup key
    arrived is restored room by room by Lightning's
    `download_backup_keys_for_room` (backup-enabled edge for the open room,
    then on every room open; once per room per lifecycle), not all at once.
    The background history walks run the same pass, silently
    (`prefetch_backup_keys_for_room`), before paging a room: index-all
    (`index_all_walk`) and a fresh media-history walk. So after verification
    or recovery-key entry, a room that is neither opened nor indexed keeps its
    old undecryptable previews until it is opened, indexed, or one of its
    events is decrypted again.
  - **SDK room-key requests and forwarding** (`automatic-room-key-forwarding`
    cargo feature; it adds no crate and leaves `Cargo.lock` unchanged). On
    `MissingRoomKey` or `UnknownMessageIndex` the crypto layer queues one
    `m.room_key_request` per session to ALL our own devices, and only if at
    least one of our OTHER devices is verified (`is_any_verified` excludes
    this one). A forwarded key is accepted only if we requested that session
    AND it arrived Olm-encrypted from our own verified device. This device
    also ANSWERS requests (Rokas decided both halves, requesting and
    answering, on 2026-10-13; it is Element's default): in full only for our
    own verified devices; another user's device gets a session only if WE
    sent it that session originally, and only from the index it already had;
    every other request is refused (SDK `should_share_key`). Trust is never
    promoted: "verified" is the SDK's own `is_verified()` (local trust or
    cross-signing), and accepting a key verifies nothing.
  - **Lightning's fallback** (`recover_keys_for_utds`, room, open thread and
    context view): after a 2 s grace for the two routes above, it fetches what
    is still undecryptable per session on its 30 s .. 32 min backoff and logs
    why a fetch failed. The manual Retry stays a bounded diagnostic control.
- Request VOLUME of those routes. Every decryption attempt that fails for a
  session not yet handled costs up to two requests: one backup GET for that
  session (the SDK spawns these per event with no concurrency bound; it skips
  a session downloaded in the last 24 h or in failure backoff) and, if one of
  our other devices is verified, one `m.room_key_request` TO-DEVICE send to
  ALL our devices (once per session; the request is persisted, so it is not
  repeated on restart). Our other devices may each answer with an
  Olm-encrypted `m.forwarded_room_key`, and this device likewise answers their
  requests. Walking an old encrypted history (index-all, media history,
  `Room::messages` reload) is where this multiplies, which is why the two
  walks prefetch each room's keys in one request first: only the keys the
  backup lacks then reach the per-session routes. The one-page reload does not
  prefetch (bounded at 200 events, and normally an already-open room).
- Security and privacy of those routes: an `m.room_key_request` is a PLAIN
  to-device message (the spec's design), so the homeserver sees which room and
  Megolm session this device lacks; it already knows our rooms. A forwarded
  key is stored as `imported` with unknown sender data (as a backup key is),
  so any authenticity shield comes from SDK state. Nothing here lowers the
  MSC4153 receive mode, creates cross-signing or a backup, or touches the
  crypto store outside the SDK. NOT LIVE-TESTED (Element interop, a second Lightning device
  answering, and the bulk-history case after verification); the automated
  coverage is `utd_recovery_tests` in `rust/src/lib.rs` against a loopback
  homeserver.
- Late in-place decryption updates, manual bounded retry, key import, and
  recovery-key/passphrase backup restore controls
- SAS emoji device verification in both directions, show-QR verification
  (Lightning displays a code the other device scans; SDK-owned reciprocate
  flow, SAS fallback, **never scans** — live Element interop NOT TESTED),
  session/device trust UI, cross-signing/backup state, and
  generation-isolated callbacks

These mechanisms cannot guarantee recovery of historical messages whose keys
were never backed up or shared.

#### Recovery and verification evidence

Element interoperability requires a live run with an Element peer. The
automated cases below use source inspection and synthetic fixtures.

| Surface | Source | Automated cases (registered) | GUI | Real server / Element |
|---|---|---|---|---|
| Room timeline UTD fallback | `recover_keys_for_utds` (`RecoveryScope::Room`) and `download_backup_keys_for_room` in `rust/src/timeline.rs` | `utd_recovery_tests::an_undecryptable_event_fetches_its_key_from_the_backup`, `a_gap_fetched_encrypted_event_keeps_one_utd_row_for_activity`, `a_gap_fetched_utd_row_is_replaced_once_after_the_key_import`, `a_stale_gap_response_adds_no_utd_row`; `timeline::the_fallback_pass_skips_sessions_the_sdk_already_recovered`, `a_recovery_pass_marks_at_most_32_of_33_sessions` | NOT TESTED | PASS for the room hook on 2026-09-15 (`e72d97d`); Element interoperability NOT TESTED |
| Backup recovery epoch and room retry marks | `apply_backup_recovery_outcome` and `reset_backup_attempts` (`rust/src/lib.rs`, `rust/src/timeline.rs`) | `utd_recovery_tests::a_usable_recovery_frees_every_exhausted_room_but_fetches_only_the_open_one`, `an_old_pass_cannot_poison_a_room_in_the_new_recovery_epoch`, `a_failed_or_keyless_recovery_keeps_every_counter_and_downloads_nothing`, `a_manual_retry_admitted_before_a_reset_fetches_nothing_in_the_new_epoch`, `an_automatic_pass_in_its_grace_cannot_fetch_after_a_recovery_reset`, `a_whole_room_pass_in_backoff_does_not_retry_after_a_reset`; `multiview_tests::backup_epoch_admits_only_the_focused_view_then_focus_admits_the_other_once` | NOT TESTED | NOT TESTED |
| Open thread timeline | `RecoveryScope::Thread` on the initial snapshot and every diff. `retry_decryption_after_import` retries open thread views. | `retry_decryption_after_import_reaches_the_open_thread` (source structure), `thread_utd_tests::an_undecryptable_thread_reply_in_the_room_timeline_names_its_thread` (SDK timeline projection) | FAIL on `78a1ab00` | FAIL on `78a1ab00`: the open thread did not display the decrypted reply until restart |
| Context (jump-to-event) view | `RecoveryScope::Context` on the first page and every diff | `timeline::the_context_recovery_gate_checks_the_context_generation`, `a_context_view_recovers_its_undecryptable_rows`, `a_context_view_waits_for_the_recovery_grace_before_fetching`, `closing_a_context_drops_its_pending_pass_and_the_next_one_runs`, `key_arrival_routes_its_sessions_to_the_context_views_room`, `both_decryption_retry_paths_reach_the_context_timeline` | NOT TESTED | NOT TESTED |
| Verification categories and flow ownership | `rust/src/lib.rs` closed categories and generation/flow checks; `tests/VerificationFlowTest.cpp` | CTest `verification-flow`; `verification_failure_categories::start_errors_map_to_stable_categories`, `cancel_direction_and_code_map_to_stable_categories` | NOT TESTED | NOT TESTED with Element |

The test definitions are in [the Rust bridge](../rust/src/lib.rs),
[timeline recovery](../rust/src/timeline.rs),
[multiview](../rust/src/multiview_tests.rs), and
[`verification-flow`](../tests/VerificationFlowTest.cpp).
The earlier room-only result is recorded in [live validation](live-validation.md).

**Recovery center.** Settings → Privacy & security shows one section built
from the separate dimensions the crypto health and bootstrap models already
observe: device verification, whether a key backup exists and whether this
session can use it, upload progress, interrupted setup and credential
availability. Each row keeps `unknown` and `checking` distinct from a definite
"absent", and a verified session never implies that every older message is
recoverable. Opening the section performs observational checks only. Its
refresh row action re-runs those checks; every other row action navigates to
the existing verification, recovery-key, setup or progress control. No row
action enables backup, rotates keys, resets identity or runs recovery.
Recipient-side recovery reconciliation, encrypted-history migration and
portable key backups remain parked.

The readiness group inside that section reports only what this installation
observes: session verification, backup existence and usability (separate
values), local-key upload counts, a known other verified session and a
recovery-key reminder, each with the time of its accepted observation. The
backup progress reply carries the bridge's explicit count-observed fact: a
genuine idle/done `0/0` reads "Nothing to back up", while a failed or
unanswered count read (including a request still pending after a timeout)
stays `Unknown`. A successful empty device list means "no other verified
session"; a failed or unloaded list is `Unknown`. Its `readinessResultType` is always
`readinessObserved`; `savedKeyChecked` (not implemented) and
`freshDeviceRestoreExercised` (the parked fresh-device harness) are separate
result types, and no string or property may present readiness as a restore.
The section explains the manual separate-device test and states that Lightning
has not tested a restore.

#### Room-key export (2026-10-13)

Settings → Privacy & security, beside the import (`RoomKeyExportSection`,
`app.roomKeyExport`, `rust/src/keyexport.rs`). The contract:

- **matrix-sdk writes the file.** `Encryption::export_room_keys` exports every
  inbound group session the store holds in the standard encrypted
  key-export format (PBKDF2-SHA-512 at 500,000 rounds, AES-CTR plus
  HMAC-SHA-256): the file Element and other clients import, and the one this
  client's own import reads. No custom format, no custom crypto, and nothing
  opens the crypto store (§6). A Rust test exports from one store, imports
  into a brand-new one and decrypts a message encrypted before the export.
- **A passphrase is required**, typed twice, at least 8 characters (counted
  as characters), and **a weak one blocks the export, as in Element**
  (Rokas, 2026-10-13). Element refuses below zxcvbn score 3; zxcvbn is not
  in `rust/Cargo.lock` and no dependency was added, so the bar is mapped onto
  the change-password strength scale (0 empty, 1 too short, 2 weak, 3 fair,
  4 strong) at rung 3 (`RoomKeyExportController::kRequiredStrength`): at
  least 12 characters, or 10 mixing three of lower case, upper case, digits
  and symbols. One export-only guard: fewer than 5 distinct characters is
  weak at any length. The mapping cannot see dictionary phrases or keyboard
  runs, which zxcvbn marks down, so it is a minimum, not zxcvbn's verdict.
  While too weak the button is disabled and the strength line says why;
  the controller refuses the same passphrase (`too_weak`) if it is called
  anyway.
- **The passphrase is never kept.** It reaches C++ as the argument of one
  call, the QML fields are wiped (assignment, so no undo history) after it,
  on hide and on account change; the C++ UTF-8 copy and Rust's `Secret` are
  zeroed; the SDK holds its own `Zeroizing` copy. No property, signal, event
  or log line carries it, the destination path or any key material: the
  events carry counts and a category.
- **The file is written whole or not at all.** The SDK writes a private
  (0600 on Unix, `create_new`) hidden sibling, renamed over the chosen path
  only on success; a failure leaves the chosen path untouched and says so. If
  no sibling can be created the SDK writes the path directly: a path that did
  not exist is pre-created private the same way (and removed on failure), an
  existing one keeps its mode, and a failure there is reported as a possibly
  incomplete file. The file is flushed (opened for writing, which Windows
  needs) before the rename, and the directory after it on Unix.
- **The native save dialog** chooses the location (`NativeFileDialog`, mode
  save, suggested `lightning-keys.txt`).
- **Progress is honest**: the SDK gathers every session then encrypts in one
  step, so the bar sweeps and shows the sessions gathered so far.
- The page explains what the file is (it unlocks your encrypted history for
  whoever has it and the passphrase; it covers messages up to now; importing
  it verifies nothing) and how to keep it.
- **Sign-out never cancels a write in progress** (§18 review, 2026-10-13).
  matrix-sdk writes the file inside `spawn_blocking`, which no abort stops,
  so the export runs in its own task that the room action only awaits:
  sign-out waits for it within the room-action budget, then detaches it, and
  the task always ends after the SDK returns, in a rename or a removal. A
  file the SDK may still be writing is never deleted (deleting it let the
  write re-create it at the umask). If the session ended meanwhile, the
  finished file is removed rather than put in place, and the late answer is
  dropped. Only a runtime torn down mid-write can leave the private hidden
  sibling behind.
- One export at a time, held until the SDK's write has ended. Exporting
  never changes trust or backup state.

Live interoperability (importing a Lightning export into Element, and an
export of a real account) is NOT TESTED.

### Calls, screen sharing and MatrixRTC

The deep contract is `docs/matrixrtc.md` and `docs/voice-calls.md`; §16 carries
the lane's refuted hypotheses and must be read before touching any of it. What
EXISTS, so nobody rebuilds it:

**OpenID exposure in multi-SFU calls.** Joining a call asks the account's
homeserver for one OpenID token and sends that same token, the room id and
device id to each selected focus service's `/sfu/get`. A joined room member
with a current, valid, non-expired membership in the *room-wide call session*
can advertise a remote service: `multi_sfu` selects that member's first
focus; an `oldest_membership` peer can select the oldest call member's first
focus for the legacy publisher and its subscribers. A room member without a
current membership in this call, a departed member, an expired membership or
a membership for another `call_id` cannot add a service. The publisher uses
our own discovered service when the call permits multi-SFU and our server
advertises one; legacy/no-own-focus fallback may use a remote service.
Only HTTPS services with public hosts and public DNS answers are contacted;
redirects are refused, and there are at most eight distinct focus connections
total, including the publisher. Thus at most eight remote services can receive
the same OpenID token (normally at most seven when the publisher is our own
service). A malicious participant who joins this call can still choose an
otherwise valid public HTTPS service and receive that token. The token is not
the Matrix access token, but the recipient may use it to verify the account's
identity with the homeserver until the homeserver's `expires_in` duration
elapses. That duration comes from the homeserver; Lightning neither extends
it nor imposes a fixed one-hour lifetime. Legacy session memberships default
to four hours without `expires`, and each event's expiry is capped at 24 hours
past its server timestamp; refreshes can keep a call membership current.
These membership lifetimes control *which services are selected*, not the
OpenID token's expiry.

- **MatrixRTC group calls over LiveKit**, with audio, camera and screen share
  working in both directions against Element (live-validated 2026-08-25 on
  the legacy `org.matrix.msc3401.call.member` lane).
  Per-participant frame encryption, raised hands interoperating with Element,
  per-participant volume, a spotlight/grid stage, and a device picker.
- **Legacy 1:1 `m.call.*` signalling** plus a GStreamer/webrtcbin media
  backend behind a build-time seam, re-probed at runtime, with a
  `LIGHTNING_DISABLE_WEBRTC=1` kill switch and an honest signalling-only
  refusal when no engine is present. **Voice and video since 2026-10-31**:
  VP8 both ways, one msid for both tracks, MSC3077 stream metadata in the
  invite and answer and `m.call.sdp_stream_metadata_changed` on a mute, and
  `m.call.negotiate` in both directions (voice to video from either end, a
  peer's hold). The send chain stays on webrtcbin while the camera is off;
  the camera is a front swapped in and out, so off closes the device and needs
  no renegotiation. An offer without VP8 is answered with its video inactive.
  Offers that cross are not repaired: webrtcbin accepts a rollback and then
  aborts the process answering the next offer (`_create_answer_task`, measured
  on 1.28.6), so Lightning never rolls back. The callee delays its upgrade
  offer 1.5 s and a caller's offer arriving meanwhile serves both; a real
  crossing leaves each camera reporting failure after the 60 s negotiate
  lifetime, audio unaffected, and video stays unavailable on both ends for the
  rest of that call.
  `LIGHTNING_CALL_TEST_CAMERA` (any value) replaces this lane's camera with a
  moving test pattern, for a machine without one.
- **Choosing the call format.** The chevron beside the room header's call
  button starts a voice or video call and sets `calls/format`: Automatic (the
  only behaviour before 2026-10-31: MatrixRTC where the room can, else legacy
  in a 1:1 DM), MatrixRTC, or Direct (legacy `m.call.*`). A format the room
  cannot use falls back to Automatic there. Choosing MatrixRTC also stops a
  refused membership from falling back to a legacy ring. The running format
  is named in the call bar and the stage header (Direct or MatrixRTC). The
  formats that exist: legacy `m.call.*` (1:1, peer to peer), MatrixRTC over
  LiveKit, published as the legacy `org.matrix.msc3401.call.member` state
  event, with `multi_sfu` or `oldest_membership` focus selection, and a Jitsi
  widget, which is a room widget opened in the browser and not a call this
  app places, so the menu does not list it. **Stable MatrixRTC is not
  published by this build.** The full mode × peer × server matrix, the
  precise unsupported cases and the evidence keyed to exact SHAs are in
  `docs/matrixrtc.md` ("Implemented matrix"); in short at `28ad6d93`:
  stable publication is refused, the production sender uses the legacy
  16-byte key policy (legacy receive {16, 32} bytes; the stable policy —
  send 32, receive 32–64, indices 0–255 — exists in the cryptor and
  fixtures but is never selected for sending), stable slot/membership
  state is read per lane (an encrypted stable lane stays closed because
  no sender device is authenticated in production), a stable slot is
  written only into Lightning-created private/DM rooms on a server
  advertising MSC4143, discovery tries the stable then unstable transports
  endpoint before the well-known, and the MSC4195 token client is
  fail-closed for want of a published stable tuple.
- **Call preflight.** The call menu's "Check camera and microphone…" opens a
  pre-join panel: the room's call lane and an on-demand homeserver discovery
  read, the existing microphone level/loopback test and output test sound,
  and a local camera preview. It never joins or publishes, and it changes no
  call encryption or transport; the only traffic is the existing RTC service
  discovery and room-state read. Closing the panel — or starting a call —
  stops the microphone test, the tone and the camera capture. The preview
  uses the call's direct/portal route selection, and a chosen camera that is
  missing is refused rather than replaced by the default.
- **Screen sharing per platform.** Linux goes through the xdg-desktop-portal,
  which owns its own picker and hands back a PipeWire node — Lightning
  enumerates nothing there. Windows and macOS have no such broker, so
  Lightning draws the picker: displays on both, and on Windows also SINGLE
  WINDOWS through `src/calls/WindowCaptureSrc.*`, an element Lightning
  compiles in itself because nothing shippable captures a window
  (`d3d11screencapturesrc` has `window-handle` but its plugin does not load in
  this toolchain). It asks the window to render itself via `PrintWindow`
  rather than cropping the screen, DELIBERATELY: cropping would share whatever
  is stacked on top, and a share that can leak a window the user did not
  choose is not a feature. The honest cost is that a window drawing through
  its own swapchain prints blank, which is reported as a black frame and NOT
  worked around.
  An X11 session WITHOUT a ScreenCast portal (Cinnamon, MATE, Xfce, LXQt, i3)
  gets the same picker, displays plus single windows from the EWMH client
  list, through the same element: it redirects the window with Composite and
  reads the window's own pixmap, so nothing stacked on top leaks with or
  without a compositor (measured on Cinnamon and on Xfce with compositing off).
  `ximagesrc xid=` was measured and refused: a window closing mid-share is a
  fatal Xlib `BadWindow` that ends the process. A resize is fitted into the
  negotiated caps, a minimised window sends black, a closed one ends the share
  with "The window you were sharing was closed." Wayland is never offered it.
- **Publish ceilings match livekit-client's presets** — 1920x1080/30 for a
  screen share, 1280x720/30 for a camera — with `pixel-aspect-ratio` pinned to
  1/1 at BOTH the ceiling and the source, so a non-16:9 source arrives the
  right shape instead of carrying a PAR that VP8 discards (§16).
- Windows and macOS packages BUNDLE GStreamer and each artifact proves itself
  with `--call-media-status`; Linux packages declare no runtime dependency and
  a distro without GStreamer keeps the honest refusal.

- **Call sounds (2026-09-23).** Lightning's own synthesised set
  (`scripts/generate-call-sounds.py` renders `data/sounds/*.wav`,
  GPL-3.0-or-later; nothing sampled from another product). The RULES are
  `src/calls/CallSoundPolicy.*` and are binding: every cue is LOCAL; the room
  already present at connect (and after a reconnect) is a silent baseline for
  2 s; join/leave throttled to one per 500 ms and silent above 8 people;
  deafened, nothing OTHER people do makes a sound while your own actions still
  confirm; a join that never connected and an unanswered ring end silently;
  no cue plays while a share captures the whole output mix. The incoming ring
  is Lightning's own looping ringer once it has loaded (the notification card
  then goes silent) and the desktop's themed call sound only as the fallback;
  it plays on the system default output, in-call sounds on the call's chosen
  speaker. `--call-sounds-status` asks a package whether the sounds load.
  Live: loading and playback measured on the laptop; in-call triggering in a
  real call and audibility are NOT TESTED.
- **The speaking indicator uses RFC 6464 audio levels** (2026-09-26): the
  microphone track carries the `ssrc-audio-level` RTP header extension, which
  is what LiveKit's active-speaker detection reads. The level travels in the
  clear, even in an encrypted room: SRTP does not encrypt header extensions and
  LiveKit terminates SRTP, so the SFU learns each sender's per-packet level.
  Element Call and livekit-client expose exactly the same, and Opus packet
  sizes already leak similar activity. Nothing is sent while muted, and share
  audio carries no level.
- **A failed capture or playback device never ends the call** (2026-09-26): a
  receive sink that fails (a sound-server drop) is isolated and rebuilt on a
  fresh sound-server connection; a microphone that fails is restarted in place;
  a failed or refused camera never blocks a later video publish; a chosen camera
  that is missing is refused, never replaced by the default one (a portal camera
  is exempt: the portal picks it). Each gives a notice when it gives up.

- **Meeting notes (agenda + follow-ups) are local-first and attached to the
  room's call** (`MeetingNotesController`, `qml/CallAgendaPanel.qml` in the
  call stage). The file under the account's recorded root (`kAccountFiles`)
  holds, per room, agenda points and follow-up actions with their text, an
  explicit author (the account's own name, recorded at add time), a done flag
  and a time — at most 500 entries and 2000 characters, written atomically.
  The controller holds no client and has no send path: nothing is recorded,
  published or distributed automatically, and the one way out is the user's
  own plain-text export. This is NOT a transcript or recording; a distributed
  or collaborative agenda would be a separate feature with its own consent
  and retention design.

Live status, and do not inflate it: **audio, camera and screen share are
live-confirmed on the legacy membership lane** — against Element on Linux
(2026-08-24/25, historical) and on a packaged Windows build (2026-08-27,
historical), and re-qualified at `32d38205`/`57b11fdc` on 2026-12-11:
Lightning↔Lightning encrypted and plain group calls (measured tones both
ways, rotation past key index 15, crash and token-denial faults) and a
mixed legacy test-driver peer, on a private Continuwuity/LiveKit rig whose
server had no MSC4140 delayed events (5-minute membership fallback
exercised). Stable MatrixRTC has no live evidence at any SHA; Element Call
was not re-run in the 2026-12-11 round, no package was built from that
tree (flatpak lane failed on the rustc pin), and group-call behaviour on
macOS is **NOT TESTED**. An answered legacy 1:1 call is scripted-live PASS
against Element Web (`docs/live-validation.md`, 2026-10-31). The full
inventory is at the end of §16, and the mode × peer × server matrix with
per-SHA evidence is at the top of `docs/matrixrtc.md`.

### Notifications

- **Delivery, per platform (2026-09-05).** A build with QtDBus (Linux) talks
  to the freedesktop daemon and gets actions, inline reply and per-id
  withdrawal. A build without it (Windows, macOS) delivers through the tray
  icon's balloon — Windows shows it as a toast in the Action Centre, macOS
  as a user notification — which needs a visible icon, so there the icon
  shows while notifications are enabled (as well as with close-to-tray). Qt
  reports a click on any balloon as one signal. No current delivery is
  withdrawable (`TrayIcon::canWithdrawBalloon` is false everywhere): a
  legacy Windows balloon promoted to the Action Centre ignores the empty
  `NIF_INFO` withdrawal, icon hide/show and its own timeout. So every
  balloon is shown as it comes, several may pile up, and a click opens the
  room only when every balloon raised since the last click is for that
  room; otherwise it raises the window without choosing a room. Each shown
  balloon carries a tag/group record (bounded, keyed by account and
  routable room/event/thread/group) in `NotificationManager`: withdrawing
  it emits one history-remove through `TrayIcon::hideMessage(tag, group)`
  and forgets its click payload. In the serialised mode a click on the
  stale toast afterwards therefore opens no room; while the gate is false
  such a click still resolves only by the multi-balloon rule above (the
  latest room when every balloon since the last click is that room,
  otherwise the window without a room), and a withdrawn non-latest
  toast's click cannot be attributed to its room at all. Records survive
  the balloon hold expiring, because the history entry does. The serialised one-balloon hold, pending summary,
  mention displacement and call-balloon protection in `NotificationManager`
  activate only where `canWithdrawBalloon` is true. Read-withdrawal of the
  on-screen toast itself is NOT available until Windows delivery becomes a
  WinRT toast removable by grouped tag (`RemoveGroupedTagWithId` over the
  C ABI, with a registered AppUserModelID and ToastActivatorCLSID click
  routing) — that replacement is a recorded follow-up, deliberately not
  claimed by this interim.
- **Notification sound (2026-10-06).** A delivered notification makes
  LIGHTNING's chime (`data/sounds/message.wav`, `mention.wav`, rendered by
  `scripts/generate-call-sounds.py` in the call set's voice) through
  `CallSoundPlayer`, not the desktop's. `NotificationManager::planSound` is the
  one decision: Lightning source plays ours and sends `suppress-sound: true`
  with no `sound-name`; System default sends `sound-name` and plays nothing;
  a silent notification (sound off, mode, a burst already sounded within
  1.5 s) also sends `suppress-sound` so no daemon adds its default. Muted,
  active-room, DND-by-mode and ignored senders never reach delivery, so they
  never sound. `Policy::allowsNotificationSound` keeps the chime quiet in a
  call, while a call rings and while a share captures the output mix.
  Windows and macOS deliver through the tray balloon, which carries the
  plan's `platformSound`. **Windows (2026-10-07):** Qt's
  `QWindowsSystemTrayIcon::showMessage` never sets `NIIF_NOSOUND`, so every
  balloon played Windows' "Notify System Generic" on top of our chime, for
  silent messages and with sound Off (measured on the pipeline-289 package).
  `TrayIcon` now raises the balloon itself with `Shell_NotifyIconW(NIM_MODIFY)`
  on Qt's own icon (its hidden `QTrayIconMessageWindow`, uID 0, found among
  the GUI thread's windows) with `NIIF_NOSOUND` unless System default was
  chosen, so a click still reaches Qt's `messageClicked()`. If that window
  cannot be found, or the shell refuses, it falls back to Qt's call and logs
  once that Windows may add its sound. The call balloon is silent while our
  own ringer plays. macOS: Qt's `NSUserNotification` sets no sound (by
  reading Qt 6.11.2). Read-withdrawal still needs a native toast path.
  NOT LIVE-TESTED.
- **Reading a room withdraws its notifications.** `closeRoomNotifications`
  runs on Mark as read and on a reply, and it reaches the desktop's HISTORY:
  an expired popup (freedesktop reason 1) keeps its payload, since KDE and
  GNOME keep the entry, while a dismissed or closed one is forgotten. The
  room list's walk (`refreshTrayUnread`) goes through `observeRoomUnread`,
  which withdraws only once the list has shown the room UNREAD since its
  latest card (2026-09-29), or five seconds have passed: a card can come
  before the list's unread fields catch up, and that stale "read" withdrew
  the card 0.3-0.6 s after it appeared. The bound keeps a card whose room
  was read before the list ever showed it unread from staying for good.
- **A room's history re-delivered after the initial sync never notifies
  (2026-09-29).** Opening a room subscribes it with matrix-sdk-ui's
  `timeline_limit` 20; the server re-sends its last 20 events (`initial`,
  `num_live` 0, which matrix-sdk never reads), the event cache drops to its
  last chunk, and the open room's timeline clears and APPENDS them as live.
  A gap or an expired sync session produces the same batch, carrying NEW
  messages, so the mark is per EVENT (`push_verdict::BacklogMarker`, one per
  open room or thread timeline): after a `Clear` or `Reset` in a diff batch,
  an append is `backlog` when it reached the server before the timeline
  opened (`unsigned.age` against this device's clock, the timestamp without
  one); an event the timeline already forwarded is `backlog` reset or not.
  `decide` returns on it before the verdict. Measured before the fix: 20
  popups on opening a room on a new device or after a restart whenever the
  batch landed with the window unfocused or off the bottom, identical on the
  published 0.9.9 (not a #15 regression). A first version marked every append
  after a reset, which silenced the new messages of a gap in the open room
  (review, 2026-09-30). The sync handlers (unopened rooms) are unchanged; a
  fresh login with 24 rooms raised none. Live: the first version PASSED
  2026-09-29 (same procedure, 20 popups on the old build and 0 on the fixed
  one, the SDK's reset traced in both). The per-event rule PASSED live
  2026-09-30 on a 1.5 s link: a room's first open, 0; a forced gap in the
  open, unfocused room (30 new messages during a 30 s stall), 21 (the first
  before the stall and the 20 re-appended after the reset), where the
  per-batch rule gave 1; one message after it, 1. Against a daemon that never
  answers: no stall, and GetCapabilities asked again after the pause.
- **Every call to the notification daemon is asynchronous (2026-09-29).**
  `Notify` and `GetCapabilities` go through `QDBusPendingCallWatcher`
  (10 s and 3 s), `CloseNotification` is sent without waiting, and no
  `QDBusInterface` is built (its constructor introspects synchronously). A
  daemon that owned the name and never answered held the GUI thread for
  75 s per message (measured). Deliveries wait for the capabilities, which
  decide escaping; without an answer bodies are escaped and inline reply is
  off. A daemon not up yet or not answering (`ServiceUnknown`, `NoReply`) is
  asked again 30 s later, four times per session at most; any other error
  is its answer. The call card has one `Notify` in flight at a time, and a card raised
  for a call that ended meanwhile is closed when its id arrives. A daemon
  that is D-Bus-activatable but not running is now started by the call,
  where the old validity check wanted a current owner and fell back to the
  tray balloon (by reading; NOT TESTED live).

- Native freedesktop notifications when Qt DBus and a notification service
  are available
- SDK-derived mention metadata, direct-message and per-room local modes,
  privacy modes, active-room suppression, invite and verification notices
- Cold-start/backlog suppression, bounded click routing to room/event/thread,
  configurable sounds, and burst coalescing
- Per-room notification modes synchronize to server push rules on the Rust
  backend (SDK-managed; user-defined-rule reports reconcile a device-local
  cache that keeps policy working offline, and a failed write is disclosed
  in the UI as kept-on-this-device). Non-Rust backends remain device-local.
  Live homeserver/Element interoperability of the rules: NOT TESTED
- **Desktop notifications follow the account's push rules as matrix-sdk
  evaluates them (GitHub issue #15, 2026-09-29).** That cache is written only
  by this device's picker and by a report that arrives when a picker OPENS,
  so a room set to "Mentions & keywords" on another client, and an account
  default of mentions-and-keywords, notified for every message — measured
  live, and opening the room's Notifications flyout was enough to make the
  same room go quiet. Every event payload now carries `push_notify` /
  `push_highlight` (`rust/src/push_verdict.rs`: the sync handlers' own
  actions — an empty list is a verdict only in a room whose own member the
  store holds, because that is exactly when the SDK builds a push context,
  looked up once per room and never re-evaluated per event — and one
  `PushContext` per batch of live-timeline appends), and
  `NotificationManager::decide` follows a known verdict: a local Muted still
  silences first, so a mute applies before the server echoes it; a local
  Mentions-only does NOT narrow a notifying verdict, because matrix-sdk
  writes keyword rules without a highlight; and while the server does not
  have a room's choice (`localModeUnsynced`) the local mode decides alone:
  a FAILED WRITE, persisted per account (SettingsManager
  `roomNotificationModeUnsynced`, with the mode the server held before it)
  so it survives a restart or an account switch, or a DEVICE-ONLY legacy
  mode — a 1 or 2 held only in the pre-0.6.6 device-global key, chosen as
  "Local setting: it does not change this room's server push rules". A
  device-only mode is NEVER sent to any account's rules and is not on the
  retry list (a first draft sent them, which made a laptop-only mute silence
  the phone and wrote one account's choice into another's rules). The retry
  READS before it writes: the server still holding the rule the failed
  choice replaced means send again; any other rule, or a replaced rule now
  gone, was set elsewhere since and is adopted. Reports keep the cache on the
  server's side once the account's rules are known (after the first sync): a
  user-defined rule is adopted, and "no rule" becomes "Follow account
  default", so the picker tells the truth; a refresh after each first sync
  asks about every room this account stored a mode for (reads only), which
  also ends a stale local mute. No verdict (another backend, a local echo, no
  push context yet) keeps the old local policy. `m.notice` and edits now stay
  quiet where the account's ruleset has `.m.rule.suppress_notices` /
  `.m.rule.suppress_edits` (the spec defaults do); both notified before —
  a release-notes item. With the rules known a highlight is the only mention
  (`m.mentions.room` is never trusted alone); every message card is normal
  urgency (only the call card is critical); in the default sound mode the
  rule's `sound` tweak decides; without a verdict, edits (unless newly
  mentioning) and notices stay quiet (2026-10-15). Known gaps: the picker's disclaimer still says "Saved to your
  account's notification settings" for a device-only room (needs a new
  string), and CallController's ring gate reads the local mode. Live: the
  defect is measured (FAIL, pre-fix build, 2026-09-29), and the fix PASSED
  live the same day in 10 cases: a room rule and an account default set
  elsewhere, keywords, notices and edits, and an open unfocused room
  (unencrypted rooms, one account). Still NOT TESTED live: encrypted rooms,
  Element X interop, the failed-write retry paths, and legacy keys across
  several accounts.
- **"Follow account default" and retry on reconnect.** Matrix has no
  follow-default rule — it has the ABSENCE of a room override — so mode 3
  routes to `clearRoomNotificationMode` →
  `mx_rust_clear_room_notification_mode` → the SDK's
  `delete_user_defined_room_rules`, and `setRoomNotificationMode` still
  refuses 3 toward the FFI so an invalid `RoomNotificationMode` can never
  cross. Success reports on its OWN `roomNotificationModeCleared` signal:
  the absence of a rule is not a rule's value, and routing it through
  `roomNotificationModeChanged` DROPPED a successful clear, so a clear that
  failed once claimed "couldn't save" for the whole session and was
  re-issued on every reconnect. Mode 3 is stored EXPLICITLY, not as a
  missing key — an absent key already reads back as 0, so absence cannot
  distinguish "following the default" from "never configured". Clamps are
  0..3 in `SettingsManager` only; other mode settings stay 0..2.
  On the Rust backend mode 3 follows the account's rules through the push
  verdict above; without a verdict `NotificationManager` branches only on
  Muted/MentionsOnly and mode 3 notifies for everything. Offered only on a
  backend that
  owns server push rules. A failed offline write is retried on the EDGE into
  Syncing (not on every status change), and a room leaves the failed set
  ONLY when the server acknowledges it, never merely because a retry was
  attempted. Live homeserver validation: NOT TESTED
- **Unread dot setting (2026-11-05).** Settings → Notifications → "Unread
  dot": All rooms / Only rooms with notifications on (default) / Never. It is
  one policy, `roomunread` in `src/matrix/RoomUnreadRule.h`, carried as bits
  above the notification mode by `SettingsManager::roomUnreadPolicy`, so every
  surface that already read the shared rule follows it: the classic row's
  dot and bold (`HasUnreadRole`), the Channels feed, the Spaces rail
  aggregates, the Unreads chip, the unread locator, recents, the quick
  switcher, the tray and the background accounts' badges. Muted rooms show
  nothing in every mode. "Notifications on" means: the room's own mode is
  not Mentions/Muted, and a room following the account (mode 0 or 3) is
  quiet only when the account default for its kind is mentions-only or the
  master mute is on (`PushRulesController`) AND it has no notifying unread.
  A quiet room keeps what notified (counts, mentions) and a marked-unread
  mark; Never also drops the plain count and keeps only mentions.
  Background-account badges apply the dot setting and the room's own mode
  but NOT the account-default part (Lightning holds no push rules for a
  background account), so such a badge can count a room that account then
  shows without a dot once it is in front.
  "Mark as read" in the row menu follows the RAW unread state
  (`RoomListModel` `rawUnread`), not the dot, so a quiet room that matrix-sdk
  still counts can be marked read, as mark-all-read does.
- **Reminders and snooze.** `RemindersController` keeps message reminders
  and conversation snoozes in `reminders.json` under the account's RECORDED
  root (`AppController::accountRootFor`, `kAccountFiles`): room id, event id,
  thread root and a time, never text or names. It is closed and deleted on
  sign-out and goes with the account root on removal. A reminder reads its
  message from the SDK when it fires, honours the room's preview mode, opens
  that exact event (or thread), says only that the message was removed when
  it was redacted, and is removed from the file before its card is shown, so
  it fires once; several due at once (or due while the app was closed) are
  one summary card. A snooze is local to this device: it writes no push rule
  and sends no receipt, holds the room's message cards until it ends, then
  shows one summary.
- **Quiet hours.** One device-wide daily window (`quietHoursStart/End`,
  wall-clock minutes, so DST and zone changes follow the clock) with three
  exceptions: mentions, direct messages and rooms chosen from the room menu.
  `NotificationManager::setHoldCheck` holds a message card instead of
  showing it; Activity and unread counts still update, calls are never asked,
  and the end of the window (or turning it off) shows one summary card. A
  sign-out drops what that account had held.
- **Rule simulator.** Settings › Notifications asks matrix-sdk's own ruleset
  (`mx_rust_push_rules_simulate`: `Ruleset::get_match` and `get_actions` on a
  synthetic message from another user in the open room) which rule wins; it
  never writes a rule. The troubleshooter adds what this device would do on
  top (switch off, local mute, snooze, quiet hours, a freedesktop service
  reporting itself inhibited).
- **Receipts past events no row shows (2026-11-05).** matrix-sdk counts
  `m.room.message`, encrypted, sticker and poll start/end events after the
  newest receipt; the automatic receipt lands on the newest visible row.
  `receipt_target_past_relations` (`rust/src/lib.rs`) therefore moves it past
  trailing reactions and poll ends aimed at a known unthreaded event, and
  past an unrendered extensible `m.message`; otherwise the room kept an unread
  dot with nothing new on screen. `ReadReceiptCoordinator` resends the same
  event once when only the unread flag stays set, as it already did for
  counts.
- **Stable polls (2026-11-07).** matrix-sdk-ui knows only the MSC3381
  unstable namespace, so `lightning_event_filter` admits an UNTHREADED stable
  `m.poll.start` itself and it reaches the timeline as an "other" row (a
  threaded one stays hidden: the SDK never marks an "other" row as threaded,
  so it would leak into main, §8);
  responses and ends of either namespace are never visible timeline rows:
  the filter refuses them, and the few the SDK still surfaces as rows (an
  end missing its text field, which fails to parse; a stable response or
  end decrypted after arriving undecryptable) carry a `poll_relation`
  marker that `TimelineModel` omits — in plaintext and encrypted rooms
  alike. Every other failed-to-parse event keeps its row exactly as
  before;
  `rust/src/stablepoll.rs` reads the poll from that row's JSON and tallies
  responses of BOTH namespaces from the room's event cache with ruma's
  `compile_poll_results` (latest response per user, a spoiled vote counts for
  nothing, responses after the end are dropped). An end counts only from the
  poll's sender or someone allowed to redact other people's events (the SDK
  checks neither for unstable polls). The main timeline subscribes to the
  room's event cache only once it shows a stable poll, and repaints a poll's
  row when its tally moves; a thread panel shows the tally the main timeline
  last computed. Votes and ends are still sent in the unstable namespace,
  which this tally counts (Element's counting both is assumed, not checked).
  The row is a real row now, so the automatic receipt no longer skips it; it
  still skips an `m.poll.start` the filter refused (threaded aside), by the
  same predicate.
- **Date and time polls (2026-11-28).** The create dialog can take date, start
  time and a duration (0, 15, 30, 60, 90, 120, 180, 240 or all-day 1440) in
  one IANA zone, converted with `RoomCardsController::toUtcMs`; a DST-skipped
  or out-of-range start is refused inline. It stays an ordinary MSC3381
  unstable poll, so other clients show the readable answer text. An answer
  id is `ltdt1.<startUtcMs>.<durationMin>` (≤32 chars). Only ids are
  Lightning-specific; text always carries the full meaning. A received poll
  is a date poll only when every id matches the bounded pattern, duration is
  ≤1440 and the start is within ±10 years of the event, otherwise it renders
  as a normal poll. Date polls send `max_selections` = option count, disclosed
  by default, and an undisclosed poll hides tallies, not voters; the UI says
  so. The optional close time has no protocol field: the question gets a
  localised ` — closes <date, time> <zone>` suffix. The creator's app also
  keeps a bounded per-account schedule and sends the existing poll end while
  it runs. There is no ranked choice.
  The schedule is `accounts/<slug>/pollCloseSchedule` JSON
  `[{room,event,closeAtMs}]`, max 50, device-only and deleted with the account
  record. It is best effort: the card says the app closes it when running and
  it may be late. A due entry uses a background poll end that does not need the
  room's active timeline; it is kept across restarts and while a room mirror is
  empty, and removed only on an observed end/redaction, a known leave, or an
  accepted background end. Voter ids are fetched on demand (`mx_rust_timeline_poll_voters`)
  and never enter row JSON; results copy and the accessible summary are built
  from the authoritative response events.
- **Mark all rooms read automatically (2026-11-05).** Off (default) / 15 /
  30 / 60 minutes / custom 5..1440, a device setting. `AutoMarkReadController`
  runs one pass per interval for the active account only, through
  `RoomListModel::roomsToMarkRead` + `markRoomRead` (the bulk action's path,
  so the receipt-privacy mode applies; each mark-read re-sends only its own
  room's payload, though every `roomsChanged` still refreshes the models over
  all rooms), one room in flight at a time within a pass (a step past its
  timeout holds the slot one more timeout, then the pass ends; a request still
  stuck then can overlap the NEXT pass), never
  the open room or the open thread's room, never a marked-unread room. A pass
  still running when the next interval fires is not doubled; an account
  switch, sign-out or Off abandons it. Live: NOT TESTED.

### Settings, usability, and accessibility

- **Focus mode** (Settings › Appearance › Accessibility,
  per-account `ui/focusMode`): one reversible low-distraction switch. While it is on,
  message notifications are HELD (never dropped; one summary card titled
  "Focus mode ended" on exit), the conversation list and Spaces rail hide
  (their prior switches are restored on exit, so a temporary in-focus show
  with Ctrl+B does not survive the mode), and motion is reduced (an
  override: the user's own Reduce motion switch is never written). Calls and
  generic notices — security prompts among them — never consult the hold
  check, so critical state still comes through; unread counts are unchanged.
- **Low vision preset** (Settings › Appearance › Accessibility,
  per-account `ui/lowVision`): one switch applying the largest message text
  (`kMaxTextScale`), Increase contrast and Always underline links. The three
  values as they were are recorded at apply time and restored on exit; tweaks
  made while the preset is on do not change what exit restores. Presence
  states keep a lightness cue besides the hue (away is a half-weight disc,
  offline a hollow ring), and the keyboard focus ring is wider under
  Increase contrast (`AppTheme.focusRingWidth`).
- **Media browser tiles fetch through the media registry** (2026-09-05).
  The history scanner registers every attachment's sources under its event
  id — the same `StoredMedia` record and key the timeline registers for its
  own rows (`mediahistory::stored_media_from_event`, `TimelineRegistry::
  remember_media`) — and the row carries `mediaKey`, which the tile hands to
  `mediaBridge.mediaSource(key, "list_thumb")`. That is the only path that
  can decrypt an encrypted attachment's thumbnail: the old tile asked the
  server to thumbnail an encrypted mxc, which is impossible, and every tile
  in an encrypted room failed with `category=network` (reported with a
  screenshot from the 0.9.0 AppImage and reproduced in the source build).
  The plain mxc route stays for a row the scanner could not register.
- **A custom display-name colour** (2026-09-05): a tenth swatch beside the
  nine theme inks opens the theme editor's `ColorPickerPanel` inline; the
  picker reports every drag step, so nothing is written until **Apply**, the
  one `setOwnColor` call. Readers still see it through
  `IdentityPalette.legibleChoice`, adjusted for their theme.
- **Settings is built once and kept** (2026-09-05). `Main.qml`'s loader used
  to follow the current screen, so the 7,000-line screen was instantiated on
  every open and destroyed on every close — measured with
  `LIGHTNING_GUI_STALL_TRACE=100` as a 428 ms GUI-thread block per open,
  reported as "takes like a second". The first build sticks (`warm`), a close
  merely hides it, and the first build is started asynchronously a moment
  after the main screen shows. A section requested while the screen is alive
  (`showSettingsSection`) reaches it through `settingsSectionRequested`,
  since `Component.onCompleted` now runs once. The settings header is
  `AppTheme.headerBandHeight`, the same 60 px as the room header it replaces
  on screen, so opening Settings no longer changes the top band's height.
- **Read receipts are hosted by the nearest row that draws a body.** The
  SDK attaches a reader's receipt to the newest event they read, which
  during a call is a call-membership update — a row that draws nothing —
  and the chips vanished (reported: "when call event read receipts
  disappear"). `TimelineModel::rowHostsReceipts` decides who draws (a
  message, a call card, or a state-run leader with at least one entry the
  activity settings show); `receiptHostRow` walks up to that row, and its
  ReadReceipts roles merge every row it hosts, one entry per reader, newest
  first, with the host re-announced whenever a hosted row changes. The strip
  itself now lives outside MessageDelegate's message-only layout so call
  cards and run leaders can paint it. Regression: `timeline-model-diff`.
- **The encryption lock sits beside the room name** (non-fill label under a
  half-header cap), and the call popout (`CallPipWindow.qml`) hosts the
  stage's `CallTileGrid` — every participant a tile, every screen share a
  tile of its own — instead of one chosen surface.
- **A participant volume chosen before their track arrives lands when it
  does.** `SfuMediaEngine` remembers the wanted value per stream/track key
  and applies it when the receive bin is built; the "nowhere to land"
  diagnostic fires once per key instead of per attempt (a live log carried
  hundreds). Regression: `sfu-media-engine`
  `aVolumeChosenBeforeTheTrackArrivesLandsWhenItDoes`. Whether this is the
  whole of the Windows "volume 0 does not mute" report is NOT TESTED live.
- **Settings keeps its state between opens** (last section, search text)
  and its two window-level Shortcuts are enabled ONLY while it is visible —
  found in review: kept alive, an unconditional Escape would have made
  Qt's ambiguous-shortcut rule swallow Escape on the main screen. Backup
  progress and profile banners are re-requested on every open, not once at
  creation.
- **Widgets: Remove names the exact state key** (`stateKey` on the row) and
  is offered only for rows the reader could name exactly and that carry the
  `im.vector.modular.widgets` type (`removable`); a failed write is shown in
  the tab (`lastWriteError`); a room switch resets the write and the
  permission claim. The Rust write validation is one function,
  `validate_widget_write`, pinned by its test.
- **Room information tabs wrap.** The tab strip is kept as one row while it
  fits and becomes two rows (split at the midpoint, one shared `current`)
  when it overflows — driven by the strip's own `overflowing`, which only
  works because the strip's `Layout.minimumWidth` is pinned to 0: a RowLayout
  of non-fill children reports their SUM as its minimum, the panel inherited
  it, and TimelinePane's row pushed the whole panel off the window instead of
  narrowing it (reported as "widgets go off screen").
- **Light themes are not pure white anywhere.** Lightning Light's and Moss
  Light's card surface (`_cardLight`, `_mosCard`) carry a whisper of their own
  hue (`#F5F9FE`, `#F6FBF7`) — the search field, composer bar, status strip
  and the Classic card were the only `#FFFFFF` on a tinted canvas.
- **The GIF picker re-runs the typed search when the provider changes**;
  it used to fall back to trending until a keystroke.
- **GIF picker previews never load a provider URL in Qt** (2026-09-25).
  `GifPreviewCache` fetches each tile through the same Rust path as a send
  (`gif_download`: https only, the provider host allowlist, redirect and
  DNS/IP checks, GIF magic, size and edge caps), re-checks the bytes in C++
  and hands QML a local file. The cache is a 0700 temporary directory, at most
  256 files / 64 MB, six fetches at a time, active only while a picker is open
  and cleared on sign-out. It holds public provider content only. KLIPY's JPG
  stills are no longer shown.
- **The Home "no key backup" banner** says "Set up backup" and opens the
  Sessions section, which is where backup is set up; it opened Privacy.
- Eleven complete semantic themes (ids 1–11): Lightning Light, Lightning
  Dark, Graphite, Midnight, Nordic, Purple Dusk, Warm, the design-handoff
  Moss Light / Indigo Night / Deep Teal, and Storm (11), the brand theme.
  **Indigo Night is the flagship** (2026-08-25, maintainer's call): it leads
  the featured cards and System (0) resolves to Moss Light / Indigo Night.
  Storm stays a featured card, fourth, and stays the shell's own chrome. An
  explicitly persisted id is never rerouted, so changing what System means
  touches nobody's stored choice. The identity discs damp the magenta wedge
  (290-350 degrees, saturation x0.55) so a cool accent stops producing pink
  fallback avatars; hues are unmoved, so per-theme families and the dE 19.7
  all-pairs separation are unchanged.
  AppTheme.qml is the sole token source; the theme test enforces palette
  completeness, routing, and WCAG AA pairs. The storm* namespace (menus,
  popovers, Settings) is theme-ROUTED: Storm literals under theme 11, each
  legacy theme's own semantic tones otherwise. There is NO invariant
  exception left — the Sessions trust card was the last one, and 2026-08-26
  deleted its ten pinned `trust*` tokens and routed it here too, because a
  brand-navy card sitting between themed SettingsCards was the one surface
  on the page that read as foreign. Ink on a bolt/accent fill uses boltInk,
  never stormPanel — the trust card's complete-node glyph was the case that
  proves it: it only looked right as `trustNavy` because the pinned fill
  happened to be navy, and routed unchanged it would have painted the page
  ground onto a yellow disc
- The four-pane design shell: 68 px spaces rail (home, Spaces, settings,
  account avatar + switcher popover), 300 px room list with workspace header
  and Ctrl-K hint, timeline with members/threads side panel, card composer;
  bundled Manrope/JetBrains Mono fonts; application icon and desktop entry
  installed by CMake (data/, scripts/generate-icons.sh)
- The full-view Settings screen covers the whole content area (chat shell
  loaded but hidden — no rail, room list, timeline, composer or right panel
  while open; closing restores the selected room with the right panel
  remaining None), 60 px header above 260 px navigation (Account,
  Appearance, Notifications, Privacy & security, Sessions, Labs; About
  pinned bottom). Appearance carries featured theme cards, a match-system
  switch, a FUNCTIONAL message-layout selector (Modern / Bubbles, scoped by `bubbleScope` to DMs, DMs and non-public rooms, or all rooms /
  Compact) and a text-size slider (90-140%) — theme, layout and text scale
  persist per account with a global fallback. Avatar shapes are baked into
  the cached bitmap by MediaImageProvider ("|shape:" suffix) instead of
  per-item MultiEffect masks. Headless/offscreen runs force stderr logging
  in main.cpp because Qt otherwise routes category logs to the journal when
  stderr is no TTY
- Room-activity visibility, link/GIF preview policy, notification privacy
  and sound, per-room notification mode, and wheel-speed settings
- **"Animated images"** (Appearance › Motion and time, under Reduce motion;
  2026-10-20): Play automatically / Play on hover / Don't play, the ONE
  switch over every animated image — avatars (people, rooms, Spaces),
  banners, the chat background, GIFs and animated WebP in messages and link
  previews, stickers, the GIF and sticker pickers and the composer's GIF
  chip, all through `qml/MotionPolicy.qml`. It governs animation and the
  fetch of animated bytes ONLY; speculative video/audio downloads are the
  Privacy › Media **"Preload videos and audio"** switch
  (`videoPrefetchEnabled`, historical name). Reduce motion turns Play
  automatically into Play on hover (motion the pointer asks for still
  plays), as Element and Discord do. Every animation also stops while no
  Lightning window has focus (`AppController::animationsSuspended`); unlike
  Discord this is not a toggle, deliberately. The image viewer and the crop
  dialog are explicit intent and play unless Don't play. The stored key
  stays `gif/autoplay` and the property stays `gifAutoplay` **ON PURPOSE** —
  renaming the key would silently reset every existing user's preference,
  which is worse than a stale identifier. Before 2026-10-20 it was labelled
  "Autoplay and prefetch media" under Privacy and its Never also refused the
  video/audio prefetch
- **Pre-send upload-limit preflight** against the homeserver's advertised
  `m.upload.size` ONLY; both fabricated 100 MiB ceilings are gone (the Rust
  one reported an invented value as though the server had advertised it).
  **0 means UNKNOWN** — never "unlimited", never replaced by a client
  default — and suppresses local rejection entirely rather than refusing
  files the server would have accepted. Voice messages share
  `AttachmentQueueModel::exceedsUploadLimit` so the check cannot drift
  between composers. **Exactly-at-limit is allowed** (`>`, not `>=`):
  `m.upload.size` is the largest ACCEPTED payload. Consequence: with no
  advertised limit there is no client-side ceiling at all; re-adding a bound
  would have to be worded plainly as a CLIENT safety limit, never presented
  as the server's
- **Send failures are scoped to where they happened.**
  `onAttachmentQueueFinished` received a `roomId` and discarded it, so a
  late voice-send failure surfaced over whatever room the composer had since
  moved to. Ops now carry their target room (and thread root). Cleanup of
  the recording stays UNCONDITIONAL so nothing is orphaned on disk; only the
  NOTICE is scoped — deliberately not the same decision
- Unicode emoji picker with search, tones, and bounded local recents
- Keyboard quick switch/search/navigation, accessible labels/roles/actions,
  focus handling, and keyboard-operable message/thread actions

### Display-name colours

Every name in the client is coloured from a nine-slot family DERIVED FROM THE
ACTIVE THEME, and a user may override their own with a colour other Lightning
clients see.

* **Derived, not tabled.** `lightning::theme::nameInk` builds the family from
  the theme's own anchor and solves each ink against that theme's real
  grounds (background, card, elevated card, other-party bubble) to 4.5:1. It
  lives in C++ beside the avatar-disc arithmetic so the two cannot drift, and
  so the desktop-notification painter can reach it with no QML engine. Custom
  themes get real colours from their own two colours.
* **The inks spend 340 degrees of the wheel where the discs spend 190**, and
  that is measured rather than chosen: nine text inks are not separable in
  190 degrees (worst pair dE 3.3), and no lightness pattern rescues it. A
  filled disc can afford a tight family; thin text cannot. The family stays
  centred on the anchor, which is what makes it the theme's.
* **The separation floor is dE 9.0**, below the 12 the old hand-picked tables
  met. That is the cost of matching the theme — those tables cleared 18
  because they walked 321 degrees and belonged to no theme.
* **A user-chosen colour** lives in the Matrix profile as
  `org.lightning.name_color` over MSC4133 extended profile fields, so it is
  global, readable by anyone who can see the profile, and changed in one
  write. Account data would be private to one account; a state event would
  mean a different colour per room and a write to every room per change.
* **The choice is clamped, not obeyed.** `legibleChoice()` keeps the hue and
  saturation exactly and moves only lightness, far enough to clear 4.5:1 on
  the viewer's worst ground. A colour already legible there is returned
  untouched. The field is written by its owner and read by everybody else, so
  painting it verbatim would let anyone hand every other user a name they
  cannot read on a theme the sender has never seen.
* **Validated twice** — in Rust leaving the profile field, in C++ reaching a
  QML colour property — because that is remote text becoming a paint
  instruction. Anything that is not exactly `#rrggbb` is dropped, never
  repaired.
* **One fetch per user per session.** `colorFor()` is called from a binding
  that re-evaluates for every name on screen, so the guard is set when the
  request is SENT; "this user has no colour" is stored as an ANSWER so the
  commonest case is not re-asked forever. A homeserver without extended
  profile fields stops the asking and hides the control.

LIVE-VALIDATED against `matrix.smetonis.net`: picking a swatch wrote
`{"org.lightning.name_color":"#fbe7ed"}` to the real profile field; and a
colour set on a SECOND account's profile rendered on that account's name in
the first account's client, which is the cross-user claim.

### Time zone, pronouns and other small profile fields

Read with one `GET /profile/{userId}` per user (cached 12 hours, per MSC4175's
advice) by `rust/src/profilefields.rs` and `ProfileFieldsManager`
(`app.profileFields`).

- **Time zone (MSC4175).** Read `m.tz`, then `us.cloke.msc4175.tz`; write both;
  "Not set" deletes both. The profile card shows `Local time 14:32 (UTC+2)`,
  refreshed while open, in the user's clock format. A name must have the shape
  of an IANA zone (Rust) and be in Qt's zone list (C++) before it is used or
  sent; anything else is treated as not set. Qt also lists fixed offsets
  (`UTC+05:30`); those are not IANA names and are not offered. With no zone
  database (Qt reads `TZDIR`, then `/usr/share/zoneinfo`; 6.8.2 and 6.11 are
  the same here) the picker is replaced by a note and no local time is shown;
  `--build-info` prints `iana_time_zones: N` so a package can be asked.
- **Pronouns (MSC4247).** Read `m.pronouns`, then `io.fsky.nyx.pronouns`; write
  the unstable key in Sable's shape (`[{summary, language}]`, summary at most
  16 characters, at most four sets). The editor takes `she/her, de:sie/ihr`.
- **Display only:** MSC4522 name colours (`eu.she-a.color`, and Sable's two
  legacy keys) colour the name on the card when the user picked no Lightning
  name colour, through the same legibility correction; the card colour
  (`chat.commet.profile_color_scheme.color`) tints the banner strip, which
  carries no text, so its `brightness` is not needed; animal identity
  (`pet.plz.me`/`my`/`gib`) is one plain line. "Show profile colours from other
  users" (Appearance, default on) turns both colours off, and with it off
  `AppTheme.userColor()` ignores `org.lightning.name_color` too, so timeline
  names use the theme/hash colour.
- Editing is offered when the `m.profile_fields` capability does not refuse
  the key; a server without the capability is tried and a refusal closes the
  editor. Everything is plain text, bounded, with control and bidi characters
  removed. The editor says the fields are public.

### Mention pills and unknown users (2026-09-05)

- A `matrix.to` user link renders as a pill whose label is, in order: the
  room's own member name for that user, the user's global profile display
  name (`app.userProfiles`, asked once per user per session), and the bare
  localpart until one of those exists. The text the sender wrote inside the
  anchor is never the label: a pill reading "@admin" that links to another
  user is a spoof, and the localpart fallback is what prevents it.
- `app.userProfiles` (`UserProfileResolver`) answers `lookup(userId)` from a
  session cache and asks the homeserver's `/profile` once per unknown user;
  a refused answer is remembered and re-asked only after five minutes. Its
  `resolved` signal re-renders exactly the timeline rows whose pill used that
  user, through the per-event name record every render keeps.
- The member profile popover fills from the room roster first and from the
  resolver second, so a mention of someone who is not in the room opens with
  their name and picture. A room nick still wins where one exists.
- Member hydration (`membersChanged`) re-announces the identity roles on every
  row and the BODY roles only on rows whose recorded names changed; a
  hydration that changes nothing re-renders nothing.
- Read receipts: a reader has ONE position. With receipt hosting (a host row
  draws the receipts of the bodiless rows after it), a receipt the backend
  still carries on an older row while the same reader is on a newer one is
  shown only at the newer one, and the host the reader left is re-announced
  so it stops drawing them.

### MatrixRTC membership events are not timeline items (2026-09-05)

- Every Lightning timeline is built with `lightning_event_filter`: the SDK's
  default filter minus MatrixRTC membership state
  (`org.matrix.msc3401.call.member`, `org.matrix.msc4143.rtc.member`,
  `m.call.member`, `m.rtc.member`). A call re-publishes one per participant
  per minute; a room that hosts calls carried thousands, each paginated,
  ingested, instantiated and counted. The "started a call" row is the
  notification event and stays; the call UI reads membership from room state;
  the collapsed activity group simply no longer lists them. The pagination
  controller allows twelve consecutive empty pages (was two) so the fill can
  walk through such a run; the pane's row cap bounds what is inserted.

### Show hidden events

- Settings › Chat › Timeline › "Show hidden events" (`showHiddenEvents`), off
  by default. Toggling it reopens the open room's timeline and thread panel.
- On, `lightning_event_filter` also admits every unredacted message-like event
  the SDK filter drops. Those that become items (unknown or unsupported types,
  legacy 1:1 call signalling, in-room verification steps, stable poll
  responses) show as plain-text "Unsupported event (type)" entries in the
  room-activity group, italic, never their content. They stay visible when
  room activity is hidden.
- Still hidden: MatrixRTC membership (a call room carries thousands);
  redacted reactions; reactions whose content fails to parse (the SDK adds
  those items past the filter, so the model omits them). State events already
  show as room activity under their own toggles.
- Reactions, edits and redactions are folded by the SDK and never get rows of
  their own.
- §8 holds: hidden events inside threads are not shown anywhere, in either
  thread style (the SDK cannot place an unknown type in a thread).
- The mock and HTTP backends ignore the setting.

### Removed messages

- Settings › Chat › Timeline › "Show a placeholder for removed messages"
  (`showRedactions`), on by default. Toggling it reopens the open room's
  timeline and thread panel.
- Off, `TimelineModel::isOmittedRedaction` makes a redacted row draw nothing:
  no "Message deleted" row, no receipts (they move to the row above), and it
  does not split a sender group, a room-update run or a day. The rows stay in
  the model, so pagination and the fill see them as rows without height.
- A redacted thread root keeps its placeholder and thread card (§8). matrix-sdk
  drops a root's thread summary when it redacts it; the model keeps the one it
  had, and a root that arrives redacted is a root when the server bundles an
  `m.thread` count.
- "Show hidden events" on shows the placeholders whatever this setting says.
- The room-list preview never shows a removed message: matrix-sdk's latest
  event skips them and the preview backfill does too.

### Remove later (Labs)

- Off by default. Enables a "Remove later…" action on this account's own sent
  messages, and a "Scheduled removals" list in Settings › Labs.
- Lightning asks the server to redact the selected events when this account is
  signed in and online at the chosen time. If it is offline, the request waits
  for the next connection; a scheduled job is cancelled before dispatch or
  retried after a permanent failure.
- People who already saw a message may keep copies. Downloaded files,
  notifications already shown, exports and server backups are outside the
  guarantee, and an unconfirmed server redaction is never shown as removed.
  A "Save As" file is never deleted or rewritten by a scheduled removal.

### Media rows and the viewport band (2026-09-05)

- An image row asks the media bridge for its picture only while it lies inside
  the pane's media band: a ROW-INDEX range `TimelinePane` computes from the
  viewport (2.5 viewports towards the newest end, 1.5 towards history) at
  load, model reset, viewport resize, and 300 ms after the last content
  movement, and assigns to each row through the row Loader — the same shape
  as `rowOnScreen`. A row entering the band asks then; a row that already
  holds its picture is left alone. Fixtures and the thread panel, which
  assign no band, are permissive.
- The history fill spends at most 12 pages on rows that add no visible height
  (was 60 since `a5e64a6`); after that a wheel towards older history on
  content too short to scroll requests the next page, so a collapsed
  activity run never has to be expanded to reach older history.

### Call diagnostics: the RTP statistics trace (2026-09-05)

- `LIGHTNING_CALL_STATS_TRACE=<seconds>` (1/true/yes = 5) makes the media
  engine ask both webrtcbins for their statistics on that interval and log,
  per SSRC, packets, loss, jitter, the bitrate over the interval, PLI / NACK
  / FIR counts, and for what this client sends the remote side's round-trip
  time and fraction lost. Numbers and the media kind only, no identifiers.
  Off unless set; stops with the call.
- `LIGHTNING_SHARE_AUDIO_LEGACY_PIPEWIRE` (any value, 2026-10-07) makes
  per-application share audio behave as with a PipeWire GStreamer plugin
  older than 1.6: branches are built without `pipewiresrc on-disconnect`,
  and the engine retires a departed application's branch itself. For
  exercising that path on a 1.6 host; see docs/voice-calls.md, "Choosing
  which applications are heard".

### Explainable call health (2026-11-28)

- The call's Stream Info panel leads with a plain-language per-direction summary
  built only from state and counters the media engine already publishes: own
  mute, microphone silence and encryption state; each participant's connection
  quality, undecryptable media and unsupported video codec. A local mute offers
  Unmute; a technical fault offers Copy diagnostics, never an action that
  pretends to fix someone else's device.
- The copied report carries states and connection quality only. It contains no
  display names, user or room ids, keys, tokens, SDP or stream identifiers.

### The hover action bar and the call popout (2026-09-05)

- The message hover bar offers Edit (before More) under exactly the context
  menu's gate — own, editable, not a local echo — and starts the composer's
  edit for that message.
- The call popout fills itself with a share when that share's tile is
  clicked (or through the bar's fill button): the share alone, no control
  bar, a small margin; clicking the filled share or pressing Escape brings
  the tiles back, and the mode drops on its own when the share ends. It is
  local to the popout window and does not touch the stage's spotlight.
- A share tile frames the PICTURE (the painted rectangle computed from the
  frame size, a 2px light edge with a small radius; the spotlight accent
  rides on it), not the tile bounds, and while the picture shows the tile's
  own edge steps aside so there is ONE frame. Only the keyboard focus ring
  still draws on the tile. On a surface 480px or wider the owner nameplate
  behaves like the full-screen controls: shown for three seconds after the
  tile appears or the pointer moves over it, then faded; small grid tiles
  keep it.
- The popout's fill tiles exist only while the window SHOWS, exactly like
  its tile grid: a share tile claims its track's sink when it is built and
  the main stage's tiles claim it back on pop-in, so a fill tile that
  outlived a pop-in came back as a grey box. The reader's fill choice is
  kept across pop-outs.
- The "Voice connected" bar in the navigation column keeps its four buttons
  inside itself at the column's floor: the status text is the part that
  yields (elides), never the hang-up button.
- In Channels a favourite sorts FIRST within its group — Home's Rooms and
  Direct Messages, the tab's Chats, a Space's rooms and People — and recency
  orders the rest; the group structure is untouched.
- A Channels room row carries a favourite star between the name and the
  call glyph: filled while the room is a favourite, an empty outline while
  the row is hovered, and a click toggles the `m.favourite` tag (the same
  write as the row's menu). Neither favourite nor hovered: no star, no
  reserved width, so the unread pill never moves.
- A mention query ends at its second space, and a completed rich-mode pill
  (a matrix.to anchor) is never re-read as a token; the markdown editor's
  recorded refs already refused that.
- The message context menu is closed by any timeline content movement: it is
  popped up at a fixed overlay point, so a scroll would otherwise leave it
  floating away from its row. The pane owns the one open menu.
- `NameColorManager` fetches a user's colour once per session. It re-asks
  when sync delivers an `m.room.member` event for that user (`userProfileChanged`;
  at most one ask per 10 s per user) and, for names read in the last five
  minutes, every 5 minutes, because an MSC4133 field change raises no member
  event and a colour changed alone reaches other clients within 5 minutes. A
  failed ask keeps the cached colour and backs off (30 s doubling, capped at the
  5 min interval). A refused call join is surfaced on the status bar
  (the controller's `callFailed` reason).
- The room header's title bound (`Layout.maximumWidth`) is ceiled: a Layout
  hands an item an integer width and the title's own implicitWidth is a
  fraction, so an unrounded bound elided every name by a quarter pixel
  ("Ho…" at Home).

### Local message search

Server search (`POST /_matrix/client/v3/search`) can only search what the
SERVER can read, so it returns nothing for an encrypted room — which for most
people is most of their conversations. The local index is the other half: a
SQLite FTS5 database of the plaintext this client already holds, so an
encrypted room searches exactly like a public one.

It does not introduce decrypted text to disk where the SDK store is
unprotected: the SDK's own event cache already persists it
(`encode_event` serializes the whole `TimelineEvent` including its
`Decrypted` variant, `encode_value` is a no-op with no cypher configured, and
Lightning opens `sqlite_store(path, None)`), so the index is a second copy of
something already present, in a form that is faster to query. See
`docs/store-encryption.md` for the protected modes: a freshly created
protected account holds its stores under per-store keys, and the search
index then opens keyed (SQLCipher, its own key) and is rebuilt encrypted
rather than replaced with plaintext when its key is missing or wrong —
search reports locked instead. The SQLCipher search resource gate was
measured on Linux at `7b5287f0` (section 6.2 of that document); other
platforms and package lanes remain NOT TESTED there, and an account whose
search encryption is unavailable is reported partly protected, never
protected, until the index actually opens keyed.

* **The index lives in the account's own store directory**, so it is deleted
  with the account and inherits the same 0700 protection as the SDK store.
* **`bundled-sqlite` adds nothing to package.** It compiles the amalgamation
  into the Rust staticlib, so SQLite is linked STATICALLY — measured on the
  built binary: `ldd` names no `libsqlite3`, and 430 FTS5 symbols are present.
  No packaging list on any platform needs a new entry, which is the question
  a per-platform shared-library dependency would otherwise have raised
  thirty minutes into a release pipeline.
* **Tokenizer: trigram**, because `unicode61` cannot segment CJK — a Chinese
  sentence becomes one token and nothing inside it is findable, a silent total
  failure for a language Lightning ships. trigram's cost is a hard
  three-character minimum, reported as its own state so the user can act on it
  rather than reading "no results". `remove_diacritics 2` folds case and
  accents on both the stored text and the query.
* **The query is text, not a language.** FTS5 has operators; a user typing
  `AND` or a quotation mark means the characters. The whole query becomes one
  quoted phrase.
* **Attachment file names are indexed (decision 2026-10-14, Rokas).** A
  captioned attachment (MSC2530) has the caption in `body` and its name in
  `filename`, so it was unfindable by name — the commonest media search. The
  `filename` of `m.image`/`m.video`/`m.audio`/`m.file` is now stored beside the
  body and is part of the sanctioned exception above, encrypted rooms
  included. NOTHING ELSE about the attachment is stored: no mxc URI, no key or
  hash, no mimetype, size or dimensions. A name is stripped of control and
  bidi-control characters and capped at 255 BYTES (cut on a character boundary); a name equal to the body is not stored twice.
  Redaction, forgetting a room and "Clear index" remove it with the row.
  **A persistent media index (kind/mxc/metadata rows feeding the media
  browser) was considered and DECLINED for now**; the browser stays a live
  `/messages` walk.
  Schema version 1 (`PRAGMA user_version`, migrated inside one
  `BEGIN IMMEDIATE ... COMMIT`) adds `messages.filename` (NULL = "not examined")
  and `messages.edit_id`, and a SECOND external-content FTS table
  `messages_fn_fts`; the existing text index is neither rebuilt nor rewritten,
  so upgrading is not a write burst. Old attachment rows are filled in once, by
  the ordinary paced sweeps and index-all walks as they meet the event again,
  never by a scan of the table. Every migration step is guarded and idempotent.
  **Rooms that "Index encrypted rooms" had already completed were walked
  without file names, and the queue skips completed rooms, so on the first start
  after this change the stored index-all record (`lightning-index-all.json`,
  version 1 -> 2) forgets its `complete` set ONCE.** The migration starts
  nothing itself: the old names appear for a room when the next run (the
  background start below, or "Index encrypted rooms") re-walks it at the existing pacing (one room and one page at a
  time, 5 s and 10 s gaps). Until then only rooms the sweeps happen to re-read
  (about one cached page per room, 40 rooms per wake) gain names.
* **An edit counts only from the original's sender**, as the spec says: the
  index applies an `m.replace` when its sender equals the stored original's
  sender, and skips it otherwise (including when the original is unknown;
  no row is ever created under an editor's name). Redacting an edit drops the
  row (`edit_id`, partially indexed, records which edit produced its text) and the next sweep
  re-indexes the original from the event cache, which ignores the redacted edit
  and applies any earlier one. **Consequence: a message whose edit was
  redacted can be unfindable until that sweep meets it again** (the next
  five-minute sweep when its event is still in the cache, otherwise the next
  index-all or "Index this room" walk over it). That is the deliberate,
  privacy-safe direction: a redacted edit's wording never stays findable.
* **Edits overwrite, redactions delete.** An `m.replace` is filed on the event
  it REPLACES using `m.new_content`, never under its own id with the
  "* fallback" body. A redacted message is removed outright — leaving it
  findable by its own text would be the worst thing this index could do.
* **Fed as sync delivers each message, and from the event cache**, never the
  live timeline (which exists only for the open room). A sync event handler
  (`register_live_index_handler`, decrypted messages included) writes every
  `m.room.message` of a joined room as it arrives. The write is AWAITED in
  the handler, not spawned: the SDK runs handlers event by event, so a
  redaction or edit later in the same sync lands after the row it changes.
  Every redaction the index sees is also kept in a `redacted` table (event ids
  only, at most 50,000), and every writer — this handler, the sweep, "Index
  this room", index-all and the gap fill — skips an id in it, so a writer
  that meets a message after its redaction cannot index it again. Encrypted
  messages that decrypt LATE are not seen by the handler; they reach the index
  eventually, through the sweep or a later walk. Until
  2026-11-08 the sweep was the only writer, and it reads only what the event
  cache holds IN MEMORY when its turn comes — so a message that left memory
  first (the room closed and shrank, or a later gap replaced it) was never
  indexed, the user's own included. A sweep runs on sync and every five
  minutes: the first one after start-up takes the 40 most recently active
  rooms, later ones the rooms with messages since the previous sweep first,
  then 40 rooms round-robin. **The
  room list syncs ONE event per room** (`timeline_limit` 1, matrix-sdk-ui's
  default), so a burst, or whatever arrived while the client was closed, sits
  behind a gap in the event cache that the cache alone never fills; the sweep
  used to index only what was cached, and an indexed DM lost its newer
  messages until "Index this room" (2026-11-08 report; measured on the
  local homeserver: of a 5-message burst into an unopened room only the last
  was ever indexed). Now a limited sync of an already-indexed room queues a gap
  fill (`spawn_gap_filler`): `/messages` backwards from the sync's
  `prev_batch`. `Room::messages` stores the events in the event-cache store
  but leaves the room's linked chunk alone, so an open timeline never moves.
  At most 3 pages of 50, one room at a time 0.5 s apart, FIFO with the newest
  token per room, at most 200 rooms queued; it starts 60 s after sync starts,
  waits out the same call and scroll holds as index-all, and stops at the first
  page holding a message indexed before. Redactions on a fetched page (a
  redaction event, or an event already carrying `redacted_because`) remove
  their targets. Not run in Labs background sessions. A fill is reported (and
  logged, counts only) when it wrote something or its request failed. The sweep does the same
  through the event cache for an indexed room whose cache shows unindexed
  messages (3 pages per room, 20 per sweep). While a sweep runs an empty local search says
  "Indexing new messages… Results may be incomplete."; "Index this
  room" remains available for any room, encrypted or unencrypted, and pages
  history in, bounded at 50 pages, indexing after EVERY page
  because `events()` returns the in-memory chunk and the history trim shrinks
  it back.
* **Bounded at 250,000 rows**, evicting oldest first, checked after every
  500 rows written (not per message).
* **"Index encrypted rooms"** (the background "Index all rooms" action in
  Settings → Privacy & security → Message search index, also offered once
  after a sign-in made on this device) walks only encrypted joined rooms
  with the SAME bounded per-room walk, `deep_index_room_gated` — there is
  no second indexer and no second history bound. Strictly one room and one
  `/messages` page at a time, 5 s between pages and 10 s between rooms;
  each fetched page is persisted by the SDK event cache, so the longer gaps
  reduce background request/write pressure (60% lower maximum page rate than
  the former 2 s gap) and give foreground work breathing room. The explicit
  "Index this room" action keeps its existing speed. Unencrypted rooms can
  use server search and are excluded before fetching history; a
  rate limit matrix-sdk's own retries did not absorb backs the whole queue off
  by the server's `retry_after_ms`. A call or a scrolling timeline HOLDS it
  between pages. The queue, its position and the rooms already done persist in
  `lightning-index-all.json` in the account's store directory (room ids and
  counters only; 0600; deleted with the account, reset when the index is
  cleared), so a restart continues and a finished room is skipped next time.
  On start or resume, including a paused resume, the stored queue drops rooms
  that are
  no longer encrypted and joined, preserving the remaining position. Old
  completion markers for currently unencrypted joined rooms are removed, so
  a room encrypted later is eligible on the next user-started run. Unknown
  encryption state is excluded until the SDK confirms encryption.
  Undecryptable history is never indexed; a room that still holds any is not
  recorded as done, and no run (background or user-started) walks it again
  until a room key arrives for one of the megolm sessions the walk was missing
  (up to 16 recorded per room; past that, or in an older record, any key for
  the room) — by then matrix-sdk's redecryptor has rewritten what that key
  opens, in the event-cache store the walk re-reads. A key for new live
  traffic does not re-queue a room (#98: active rooms were re-walked every
  session, and Stop then start re-queued every such room). "Finished" means
  every eligible room was walked to that bound or its start, not that all
  history is searchable: failed rooms are revisited next run. Every walk and
  sweep holds an event-cache subscription while it reads and drops it after,
  because matrix-sdk shrinks a room's in-memory chunk only when its last
  subscriber drops: without it each walked room kept up to 5,000 events, and
  each unopened busy room everything sync appended, for the session. A
  "Clear index" wins over any writer in flight — every writer (this pass,
  "Index this room", the sweep) captures the index generation before its
  first await and writes only while it matches, under the mutex `clear`
  holds. The offer is asked once per account record, never
  for a restored session, and waits while a verification or recovery prompt
  is up. Runs on the room-action pool and stops on sign-out, account switch or
  teardown through `index_shutdown` and the lifecycle generation. NOT
  live-tested.
* **Background start (2026-11-08).** "Index older messages in the background"
  (Settings → Privacy & security → Message search index, default ON, global)
  runs that same queue once per sign-in lifecycle, 60 s after the client first
  reaches Syncing. Mode 2 of `mx_rust_search_index_all_start`: it resumes an
  interrupted run or plans a new one over rooms NOT in `complete`, and leaves
  a run the user PAUSED paused. No second run: an active pass is left alone
  (Rust `begin` also answers `AlreadyRunning`). Not started when the setting is
  off, when this account answered "no" to the sign-in offer, or after "Clear
  index" in the same lifecycle; turning the setting off pauses an active pass
  so the next sync does not resume it. With it on the one-time sign-in offer is
  not shown. A room walked with undecryptable history is not `complete`; every
  start skips it until a key for a session it was missing arrives (the SDK's
  room-keys stream, which backup imports feed too). Rooms whose walk failed
  are revisited at the same bounds. The record gains
  `finished_ms` (wall clock of the last run that left nothing to walk; reset by
  "Clear index"; no message content), shown in the empty search state.
* **Empty local search** (the global search dialog and the room search panel)
  says "No matches in indexed messages", when older messages were last indexed (from
  `finished_ms`, refreshed every minute), and offers "Index older messages"
  (or "Resume indexing"), replaced by progress while a pass runs. The room
  panel offers it only in an encrypted room, since index-all walks only those.
* The find bar prefers local and offers server as an explicit CHOICE where the
  server can read the room — they answer different questions, and switching
  silently would make "no results" mean two things on consecutive keystrokes.
  The coverage line (`RoomSearchCoverage.qml`, both the find bar and the room
  search panel) is per room: the room's row count in the index, and the last
  scan's receipt — outcome (covered to the room start, capped at the page
  bound, waiting for keys, history fetch failed, index write failed,
  interrupted, or never scanned), pages committed, oldest message time,
  undecryptable count and scan time. Receipts live in
  `lightning-index-all.json` (record version 3: room ids, counts and times
  only, never a body; capped at 20,000 rooms; dropped by "Clear index" and
  when the room is forgotten). A version 2 record migrates in place with no
  receipts and its queue, position and completion set intact; a receipt
  written in a shape this build does not know is dropped alone. A receipt is
  written as "interrupted" before the first page, so a crash or a refused
  final write never reads as covered. "Retry this room" after a fetch or
  index-write failure walks only that room; "Cancel indexing" stops the
  walk at the next page and survives switching rooms. An index-all walk that
  ends capped is not marked done and is not re-queued.

**Saved searches.** A named view stores the query, the exact room scope (empty
for all rooms), the visible source (indexed or server) and the filter map in
`saved-searches.json` under the account's recorded root, 0600, at most 50 views
and 64 KiB. Applying a view restores that scope; a room that is no longer
available keeps its exact room id, so an empty result can never become an
all-rooms one, and a file belonging to another signed-in user is refused. The
index keeps a departed room's rows, so indexed hits (saved view or global)
whose room is no longer joined are not shown, and a result list on screen loses
them when membership is lost; rows that are shown fall back to the room id when
the room has no name yet. The
index's newest-first order and the server's own result order are kept, so a
view has no separate sort choice.

**Backlinks.** "References to this message" asks the local index for the
newest 500 messages containing the target event id, then keeps only rows whose
body carries a `matrix.to` permalink to that exact room and event and whose room
the client can still see. Nothing is written and no server search is used. A
redacted referring message leaves the list immediately (and its index row is
removed); a redacted target ends the list. Messages whose link exists only in
`formatted_body`, or whose permalink is outside the newest 500 matches, are not
found (the dialog says the newest references only).

Live-validated against a real homeserver, including a Megolm-encrypted message
this client sent and then found.

### Widgets

See `docs/widgets.md` for the whole contract and the evidence behind it.
Lightning LISTS a room's widgets, validates their addresses, discloses what
each will learn about the user, and opens it in the user's BROWSER. It does not
embed them: Windows cannot build Qt WebEngine, Flatpak could only ship Chromium
unsandboxed beside Megolm keys, and initialising it would force the whole
application's scenegraph to OpenGL.

Since 0.9.0 it also ADDS and REMOVES them (`docs/widgets.md`, "Adding and
removing"): the Widgets tab offers **Add widget…** and a per-row **Remove**
only when the SDK's `can_send_state` for `im.vector.modular.widgets` says so
(`can_manage` on every `room_widgets` answer, never inferred from a role).
Adding writes Element's event shape under a fresh UUID state key; removing
writes an empty object, which is Element's tombstone and what the reader
already reads as "no widget". A `url` that is not https with a host and no
credentials is refused in the dialog AND in `write_room_widget`, so a widget
this client would refuse to open is never published. Success re-reads the
list rather than applying optimistically.

### Navigating a room's history

- **Jump to first unread.** The SDK places a read-marker virtual row from
  `m.fully_read` and MessageDelegate draws it as the "New messages" divider,
  for the whole visit, pinned or not. Since 2026-10-15 the automatic read
  receipt no longer carries `m.fully_read` (matrix-sdk-ui follows it live and
  dropped the divider about a second after a room opened);
  `ReadReceiptCoordinator` moves it with `mx_rust_set_fully_read_marker` when
  the reader LEAVES (room switch, window deactivation, account change,
  sign-out), never backwards past a position another device wrote, and
  explicit mark-as-read still writes it. The pill at the TOP
  of the timeline scrolls to it. THE MARKER HAS NO EVENT ID, so this is a ROW
  (`TimelineModel::firstUnreadRow`, NOTIFY countChanged — a virtual row can
  only move by being inserted or removed) handed to
  `beginNavigationLanding()`, which holds a target by stable id across
  paginations landing while it waits. Offered when the marker is loaded, and
  also when the room opened with unread messages and no marker is loaded yet
  (the marker is above the window): the click then pages toward it, and the
  pill withdraws if the bounded hunt finds nothing, the marker goes away, or
  this client writes the marker itself (2026-10-15). The hunt is bounded at 8 pages
  and one per 240 ms, and the reader taking hold of the view cancels the hunt.
- **Jump to date** (MSC3030 `timestamp_to_event`, stable since Matrix 1.6),
  from the find bar. FORWARD from local midnight of the chosen day, so a date
  lands on its FIRST message; a day with no messages lands on the next message
  after it rather than refusing to move. There is deliberately NO client-side
  fallback — paginating backwards until the dates look right is an unbounded
  walk through a room's whole history to answer a question one request
  answers, and it would be slowest in exactly the rooms the feature is for. A
  homeserver without the endpoint arrives as `not_found` and the dialog says
  so; it STAYS OPEN until the answer arrives, because a dialog that closes on
  click and then does nothing is the failure this surface exists to avoid.
  An answer whose room is no longer the open one is dropped as `stale`.
- **Mark all rooms read**, on the rail's Home menu beside the Space tile's own
  scoped version. `RoomListModel::markAllRoomsRead()` — that model owns "mark
  a room read", so it owns marking them all. Only rooms that are actually
  unread; invites are skipped (a decision, not unread mail), `markedUnread` is
  skipped (the user's own "leave this for later"), and Spaces are skipped (a
  room with no timeline). It clears the bell too, because the receipt it sends
  per room is what `ActivityModel::markRoomReadUpTo` listens for.
- **"Other rooms" is a CLASSIC tile.** It narrows a Home that shows
  everything, which is Classic's Home; Channels' Home already lists exactly
  the rooms in no Space, so the two opened the same page and the tile is not
  offered there (`RailEntryModel::orphansEntryVisible`, the mirror of
  `peopleEntryVisible`, selection rescue included).

### Export a room

Writes the open room to a file the user picks, as HTML (the default), plain
text or JSON (`ExportRoomDialog`, `app.startRoomExport`, `app.roomExport` =
`RoomExportController`). Modelled on Element's export dialog.

**What it covers is chosen and stated.** "Loaded messages" writes what the
timeline holds, with no network, and its count is on screen before a file is
picked. "Latest N" (1..100,000), "From the beginning" and "Between dates"
(local days, either end open) read the room's history with a walk of their own
(`rust/src/roomexport.rs`, `mx_rust_room_export_start`) — NEVER by paging the
live timeline, whose un-virtualised view that would hurt. The walk is the
media-history scanner's shape: unfiltered backward `/messages` pages, one
whole-room backup fetch first in an encrypted room, edits folded in (only the
ORIGINAL sender's newest edit replaces content; a newer edit by someone else
cannot even take its slot), redactions kept as "message deleted" rows,
undecryptable events kept as rows AND counted. Thread replies stay in time
order, marked "in thread". 100,000 rows is a hard cap for every range. The
file says what range it carries, how many messages, how many could not be
decrypted, and whether it reaches the start of the room's readable history,
because the person who reads it later may not be the person who made it.
A JSON export marks each edited row `edited`; a walked range also names the
replacement shown (`replacement_event_id`, with `projection_version` 1 = the
rules in `rust/src/replacement.rs`). Superseded content and media are never
exported.

**HTML is one self-contained page that can make no request and run no code**
(`src/models/RoomExportHtml.*`). The first element of `<head>` is a CSP
(`default-src 'none'; img-src data:; media-src data:; style-src
'unsafe-inline'; base-uri 'none'; form-action 'none'`) and the writer emits no
`<script>`. Formatted bodies go through `MessageHtml::sanitize` and are then
reduced further: every `<img>` becomes its alt text and every non-http(s) link
(mention:, spoiler:) is unwrapped. Plain bodies are escaped; their http(s) URLs
become links.

**Attachments (HTML only, opt-in, on by default)** are embedded as `data:`
URIs within a size limit the user sets (1..2000 MB, total raw bytes, in file
order); what does not fit, fails or is not available is a named placeholder
saying so. They are fetched one at a time through `MatrixClient::fetchMedia`
(the controlled path that decrypts inside the SDK), keyed by an opaque
`export:<op>:<event>` handle the walk registers in an export-only map beside
the timeline's media registry — never an `mxc:`, never a URL, never a token —
released when the export ends and on shutdown. The BYTES decide how a file is
shown: a recognised raster image as `<img>`, a recognised video/audio
container as `<video>`/`<audio>`, anything else as an inert
`application/octet-stream` download. **SVG is never embedded** — by declared
type, by name, or by content that opens as markup or gzip (§6).

Text and JSON carry no media: an attachment exports as its filename and type
with a sentence saying the bytes are absent, never as an `mxc:`.

**This is the one place in Lightning that writes encrypted-room plaintext to
disk, and it is an explicit user-chosen exception to §6, not a hole.** The
checkbox is off by default, re-armed on every open, and worded as a
consequence rather than an option ("Write the message text into this file in
the clear"); declining still produces a usable export with every body AND
every attachment withheld (decrypted media is private content too), so the
shape of the conversation survives and none of its content does. An UNKNOWN
encryption state counts as encrypted, the same way the draft store fails
closed. Nothing else is relaxed: `CacheStore` still refuses encrypted rows and
the export writes no message text to any cache. Attachment downloads are
ordinary `fetchMedia` fetches and follow the normal media-store policy
(`rooms::media_fetch`): media from an encrypted (or unknown) room is cached
only in the store encrypted at rest with the account's key, never as a kept
plaintext file, and a public room's large files may be kept as usual. The
dialog's opt-in names attachments too when an HTML export includes them.

The writers are pure or stream into a `QIODevice`, so the file's shape is
unit-tested without a filesystem. The controller writes through `QSaveFile`,
a batch of rows or one base64 chunk per event-loop turn, so the dialog stays
responsive; Cancel aborts the walk, cancels the download in flight, and keeps
the rows that reached disk as a labelled `<name>.partial.<ext>` beside the
target. Closing the dialog cancels too. A NEW export file is private by
default: owner-only (0600 on Unix) whatever the umask, like the key export
above; overwriting an existing destination deliberately keeps that file's own
mode. A crashed export can leave only a hidden owner-only temporary file
beside the destination — nothing sweeps a user-chosen directory. The suggested
filename is a LEAF — a room name is chosen by somebody else and this string is
handed to a file dialog. File content (header sentences, placeholders) is
English, like the text and JSON exports.

**An interrupted export is journalled and resumable** (`RoomExportController`
journal). A walked range records the job (room, target, format, range, dates,
the encryption opt-in) plus per-step counts in `<accountRoot>/export-journal.json`,
mode 0600, beside the account's other sidecars so account removal deletes it.
It carries NO message text or media. A restart offers Resume or Discard in the
export dialog; resuming repeats the read-only walk (no irreversible write is
repeated) and reuses media the encrypted store already kept, and a completed
run removes the record and the superseded partial. "Loaded messages" exports
are a single commit and are not journalled; text/JSON exports drop their
record when the single write begins. Entries older than seven days are pruned.

Live behaviour (a real room walk, decrypting real encrypted media, opening the
page in browsers): NOT TESTED.

### Portable backup: recovery bundle (A) and offline archive (B)

Two products with different promises, labelled apart in copy (`docs/portable-backup.md`
is the format contract; this is the behaviour contract):

- **Recovery bundle (A)** holds SDK-encrypted room keys plus optional portable
  settings and a readable manifest — **no message text, no media**. Restore
  signs in normally, imports keys, and history comes from the server by sync
  and late decryption. A bundle can never make missing server history appear.
- **Offline archive (B)** is one age-encrypted file (maintained `age` 0.12.1,
  strict generated-entry uncompressed tar inside, no custom crypto) holding
  the selected rooms' records as exported: JSONL per room, optional media,
  an optional settings entry the format permits but the current export does
  not write, and a final manifest binding every entry's SHA-256 and
  per-room coverage. It restores **nothing** into a live account and is never
  an SDK event-cache import. The native viewer (`ArchiveViewer`, backed by an
  ephemeral encrypted index destroyed on close) opens it offline with no
  account, no composer/trust actions and no automatic network or autoplay;
  included media renders only after integrity validation, missing media and
  coverage gaps are shown, not hidden.

Export (`ArchiveExportDialog`, `app.startArchiveExport`, `app.archiveExport` =
`ArchiveExportController`) reuses the room-export walk — never a second
history fetch — streaming pages through a bounded queue (16 MiB of queued
record bytes; a record that cannot fit after draining aborts the export) with
a capped set of emitted event IDs, so memory does not scale without bound
with room size. Scope (rooms, range), the separate
archive passphrase and the media budget (off by default; explicit MB budget
when on) are immutable while running, and no fetch starts before the user
confirms. A redaction observed for an already-emitted record aborts the
unpublished export; one still queued is scrubbed before it is written. The
encrypted file is staged privately beside the target and published by rename
only after the writer finished, flushed and synced, and only with overwrite
consent captured before the write; every pre-commit failure (cancel, account
change, writer/flush/rename failure) leaves a prior valid file untouched and
removes staging. Only one export runs per process (a process-wide gate in
`ArchiveExportController`); opening an archive is guarded per controller
instance, so an export and an open may run concurrently. The result states
rooms/messages exported plus omitted/failed media and coverage completeness —
"complete" means all history
this account could retrieve within the chosen scope and limits, never all
events ever sent. Neither file contains tokens, device private identity,
crypto stores or authenticated URLs. A forgotten archive passphrase is
unrecoverable, and redacting a message later cannot reach copies of an
archive already exported; the dialog and docs say both plainly.

Evidence is automated suites (`archive` Rust codec/index tests,
`archive-coverage`, `archive-history-sink`, `archive-media-sink`,
`archive-export-controller`, `archive-export-qml`, `archive-model`,
`archive-viewer-qml`) measured on code tip
`d4ce36e9e04534a63349172a87b44815b7906d13` (focused pipeline 3188309639:
Rust-tree ctest 7/7 passed, zero `FAIL!` lines; cargo `archive` filter
25 passed, 0 failed, 1 ignored); landing-tip re-runs are the authority
for exact totals in both CTest trees and cargo; the
Stage A fresh-device and Stage B live protocols in
`docs/portable-backup.md` are NOT TESTED until run for real.

### The message box (composer) controls

Left to right: attach, formatting, the text field, emoji, GIFs and stickers,
voice message, send, send options. **2026-09-03, from tester feedback:**

- **One button for GIFs and stickers, and one window.** They were two buttons
  opening two popups. The two pickers are still two components — a pack is not
  a GIF: it has an owner, an attribution, a room it may belong to, and failure
  states (no packs, a pack of emoticons only) the GIF grid has no words for —
  and the merge is that both now carry the same GIFs/Stickers strip and the
  HOST swaps them in place. They already shared the anchor, the chrome and the
  remembered size (`sizeSettingsKey: "picker"`), and neither declares an enter
  or exit transition, so the swap reads as the window changing tab. A picker
  never opens its sibling itself: it emits `kindRequested` and the composer
  that owns both does it, because only the host knows its own anchor item.
  When only one kind is available the strip is absent; when NEITHER is, the
  button stays present and disabled with a tooltip that says why.
- **A chevron on the right of Send, not a clock in the glyph row.** "Send
  later" was an unrelated-looking icon among emoji and GIF, and it vanished
  entirely in a narrow window with no menu entry standing in for it. The
  split-button shape says "another way to send THIS", and it rides beside a
  button that is always present. The menu carries Send later (available only
  with something to send) and Scheduled messages (always, with the room's
  pending count). The scheduler itself is unchanged — see "Send later".
- **Scheduled sends with a thread or reply relation (text and media) go out
  through the room's `send`/`send_raw` with the relation in the content**, a
  deliberate exception to the thread-focused send path: the room's timeline
  need not be open at the deadline, so there is no local echo.
- **The buttons can be switched off**, in Settings › Appearance › Message box
  › Message box buttons: formatting, emoji, GIFs and stickers, voice message,
  send options. **Attach is deliberately not offered**: it carries files and
  polls, and in a narrow window the emoji and media actions are displaced INTO
  its menu, so hiding it could stand between the user and an action the user
  had not hidden. Stored as `SettingsManager::hiddenComposerButtons`, a list
  of what is HIDDEN rather than what is shown, so a button added in a later
  release appears for everyone instead of being hidden from every existing
  user. Both composers honour it; a recording in flight keeps its controls
  whatever the setting says, because the pill is the way to stop it.

**Text sent with an attachment is its caption (MSC2530, in the spec since
Matrix v1.10), on by default since 2026-11-21 (Rokas).** One event carries the
file and the text, as Element and Element X send it, in the room, in a reply
and in a thread, from both composers; a thread send still goes through the
SDK's thread-focused path. The setting (Settings › "Send text with an
attachment as its caption", `composer/textAsCaption`) defaults to on only while
unset: a stored false is a user's choice and stays false. The text stays a
separate message when it carries a mention (the caption is plain text) or when
nothing in the batch can take it. With several attachments the text rides on
the first one this send owns. A pasted image (raw bytes) takes its caption
through `sendCaptionedAttachmentBytes`, the clipboard twins of the file sends
with a caption argument; a pasted image with no relation keeps the room-scoped
send, which works without the room's timeline open.

A picker button TOGGLES. The pickers carry `Popup.CloseOnPressOutside` and the
icon that opens them is outside, so a second press closed the panel and the
button's own click — which arrives on the RELEASE — opened it again. The popup
layer sees the press first, so `opened` already reads false in `onClicked`;
what identifies the gesture is that a panel of that kind was dismissed a
moment ago and the very next thing is a click on its own button.

### Vim-style editing in the composer (opt-in)

Settings › Chat › Message box, off by default. The keymap is C++
(`src/models/VimKeymap.*`, exposed as `app.composer.vim`); the composer QML only
routes keys and applies the result through the TextArea, so undo, drafts,
mentions and the send path are the existing ones. Covers the markdown and the
rich editor in the room composer and in the thread panel; the thread panel has
its own mode and register (`app.composer.threadVim`), and there a final Esc in
Normal mode still closes the panel. The setting is exported and synced.

- **Esc order.** Insert: open completion popup, then Normal. Normal: a pending
  count/operator, then reply/edit/thread cancel, then the key leaves the
  composer as it did before. Both mode keys are registry actions
  (`composer.vimInsertEscape`, `composer.vimNormalEscape`), and the Insert one
  may be a two-key sequence with a 500 ms timeout. Focusing the composer from
  a selected message is `timeline.focusComposerFromSelection`.
- **Badge.** Settings › Chat › Message box can hide the INSERT/NORMAL badge; the
  cursor then shows the mode: a bar while typing, an accent-coloured block in
  Normal mode, in both the room and thread composers.
- **Normal never types.** The editor is `readOnly` there, which also disables
  the input method; unbound printable keys are swallowed, chords other than
  Ctrl+R pass to the app, and formatting shortcuts do nothing. Completion
  popups stay closed. Type-to-focus does not target a Normal-mode composer.
- **Keys:** i a I A o O, h j k l (arrows too), w b e, 0 ^ $, gg G, x X, dd dw
  D C cw cc yy p P with counts and d/c/y over any motion, u and Ctrl+R through
  the TextArea's undo stack, Enter sends and returns to Insert. `/` is not
  bound (slash commands). The register mirrors the system clipboard through
  QClipboard; a clipboard changed elsewhere is what p pastes, linewise when it
  ends in a newline.
- A room switch or turning the setting off returns to Insert.

### GIF provider integration

Implemented: strict GIPHY and KLIPY parsing behind a shared provider
interface (provider-specific endpoint/key/rating/pagination, attribution), a
provider-agnostic search controller and result model with stale-response
rejection and deduplication, and bounded redirect-validated HTTPS transport
through the Rust backend. The user-facing browser is implemented too: shared
room/thread picker with provider tabs, trending, debounced search,
client-side categories, pagination, attribution, favorites, bounded local
recents, safe-search rating, configurable autoplay, accessible
keyboard-navigable tiles. The safe validated download pipeline (HTTPS-only,
revalidated redirects, bounded size, GIF magic and dimension validation) and
the send path into a room or a real Matrix thread — uploading through the SDK
media path, with SDK media encryption in encrypted rooms — are implemented.
Existing GIF attachment/direct-media playback remains separate and
implemented. Live Element interop of provider GIF sends: to be tested
honestly rather than assumed.

**Saving GIFs** is implemented; the star accepts every safe static raster the
timeline shows (GIF, PNG, JPEG, WebP). Bytes are validated by magic sniffing
— never a claimed MIME or file name; SVG and everything else refused —
stored in their ORIGINAL format as `<sha256>.<ext>` (no transcoding), and
re-sent with a truthful MIME and dimensions. Legacy index entries without a
format field load as GIF, so existing saved GIFs survive with no migration.
The store is account-scoped and content-addressed, bounded at 200 items /
64 MiB by **refusal, never eviction** — a full store must not silently
discard what the user asked to keep. Sends go from local bytes.

A star means exactly one thing everywhere — "save this GIF" — with one
destination: the picker's **Saved** tab, which renders `GifSavedModel`, a
presentation-only `QConcatenateTablesProxyModel` merge of the local byte
store and the provider favorites. The two **stores stay separate**, because
only one of them holds decrypted media. Each tile carries its own source tag
(GIPHY/KLIPY/LOCAL). Saved and Recent issue **no provider API request** — no
search, trending, pagination or category call is reachable from either — but
they are not offline: a saved *provider bookmark* is a link, so its tile
still loads its preview from that provider's CDN. Only locally-saved rows
are pure device-local content; do not describe the Saved tab as having "no
provider traffic".

Never read `GifResultModel::FavoriteRole` from a `GifStoredModel` as an "is
this saved" oracle: that role is a constant `true` for every stored
collection — honest for favorites and local-saved rows, a lie for Recents.
Ask the collection (`GifFavoritesModel::isFavorite`).

This is a deliberate, documented exception to the §6 rule against persisting
decrypted media, on explicit-export semantics: the user chooses to save one
image, exactly as Save-As already allows. It is only defensible because
deletion is REAL — the store is removed on sign-out and on account removal
through a shared path helper with tri-state deleted/absent/failed reporting
(an earlier version *claimed* this cleanup and did not have it; decrypted
media would have survived sign-out indefinitely). Settings → Privacy &
security discloses the store and offers Clear All. The index records **no
provenance**: no room, event, or sender. Do not weaken any of that, and do
not extend the exception to other media without the same guarantees.


### Stickers and custom emoji (Matrix v1.19 image packs, with MSC2545 compatibility)

**Image packs are STABLE since Matrix v1.19** (`m.room.image_pack` room state,
`m.image_pack.rooms` global account data). Everything below that names the
`im.ponies.*` events describes the LEGACY adapter, which stays. Current
contract (2026-10-25, `rust/src/stickers.rs`):

- **Identity is exact.** A pack is (dialect, room id, state key); the opaque
  C++ id JSON-encodes that tuple (room ids and state keys both contain colons).
  An image is its EXACT `images` key: never repaired, truncated or case-folded.
  A key outside `[A-Za-z0-9_-]{1,100}` is shown with an "Invalid name" badge and
  stays removable/renamable; only new and renamed keys are validated. Collisions
  are case-sensitive. The empty state key is an ordinary pack with no "default"
  meaning: a save to a room with no writable pack creates a NEW stable pack under
  a fresh key (`stickers`, `stickers-2`, ...).
- **Reads are typed** (Found / Absent / Failed). Only the server's M_NOT_FOUND
  is an absence; a timeout, refusal or unparseable body never becomes an empty
  pack to write over, and an add never writes after a failed read.
- **Record precedence per (room, key):** a present stable record is shown and a
  legacy twin is reported (`legacyTwin`), never merged; a cleared/redacted stable
  record (`{}`) hides the key, so stale legacy images cannot resurrect; a
  legacy-only record is shown as legacy. Writes go back to the record's own
  dialect; nothing is moved between dialects without an explicit action.
- **Usage:** room packs are pack-wide in both dialects (`pack.usage`;
  absent/empty = both; a stable pack whose only values are unknown = neither,
  flagged `usageUnsupported`). The pre-stabilisation image-level `usage` some
  older `im.ponies.*` clients still write into room state is ignored, as other
  clients do, and is never written into stable packs. The account's own mixed
  `im.ponies.user_emotes` pack, which is outside MSC2545, keeps its per-image
  usage.
- **Subscriptions:** a present `m.image_pack.rooms` is authoritative, EMPTY
  included (an intentional unsubscribe-all is not refilled from legacy data);
  references only `im.ponies.emote_rooms` holds are reported as legacy-only, not
  activated. A confirmed-absent stable document leaves the legacy references in
  force; an unreadable one shows them but is flagged and never treated as absent.
  The FIRST stable document written carries every legacy reference verbatim (leaf
  objects included), so creating it switches nothing off. Toggling a legacy pack
  also mirrors the change into the legacy document for older clients; that second
  write is reported separately (`mirror`) and never turns a saved stable write
  into a failure. An empty room object is never written or read as "all packs".
  Leaf objects are preserved.
- **Discovery:** subscriptions first, then the active room's packs (stable and
  legacy). Sliding sync never delivers these custom state types, so the active
  room's packs come from the store plus, when a pack surface is OPENED (not on
  navigation), one full `/state` read cached per room for 10 minutes. Sync
  handlers for all five types drop that cache and poke C++
  (`sticker_packs_changed`), which re-reads once per 250 ms burst, so another
  device's subscription or a member's pack edit appears without a restart. An
  unreadable subscribed reference stays visible as unavailable with its reason;
  Lightning never joins a room for it. Canonical-space ancestry: NOT YET.
- **Concurrency:** state and account-data PUTs replace whole documents and have
  NO compare-and-swap. Reading fresh state immediately before a write narrows
  the race with another device; it cannot close it. Lightning does not claim
  lossless concurrent editing. Creating a room pack picks the first free key
  and, if the server says that key already exists (a removed pack leaves an
  empty state event behind), retries the next key with the same name and usage.
- **Retiring** a stable pack writes the schema-valid `{"images":{}}` keeping its
  `pack` metadata; this removes nothing from room history or the media
  repository.

Lightning invents NO storage format here. The three events are MSC2545's own,
transcribed from ruma's `ruma_events::image_pack` (ruma-events 0.34.0) without
enabling its `unstable-msc2545` feature — that would mean taking ruma-events as
a DIRECT dependency, and dependencies are lock-file controlled. All of it lives
in `rust/src/stickers.rs`:

- **`im.ponies.user_emotes`** — global account data, the account's own pack.
- **`im.ponies.room_emotes`** — ROOM STATE, and **the state key IS the pack
  id**, so one room may publish several packs; the empty state key is the
  room's default pack.
- **`im.ponies.emote_rooms`** — global account data,
  `{ "rooms": { room_id: { state_key: {} } } }`, selecting which ROOM packs are
  active outside their own room. A room's packs are always usable INSIDE that
  room whatever this holds.

**A pack is remote, author-chosen content and is validated in Rust before it
crosses the FFI.** A `url` that is not a syntactically valid `mxc://` is
DROPPED, not merely unrendered — an `https://` on a picker tile is a beacon
that fires once per pack listing. A DECLARED `info.mimetype` outside the five
raster types is refused (`image/svg+xml` above all — §6); an ABSENT one is
UNKNOWN, which is a different fact, so it passes and the bytes are sniffed on
arrival. Shortcodes are repaired to the MSC's own `[a-zA-Z0-9-_]` alphabet
rather than rejected (packs in the wild carry illegal ones, and dropping them
would make another client's pack look empty); bodies, pack names and
attribution are stripped of control characters and bounded. Pack and image
counts are capped. Everything that crosses is a LABEL and is never rendered as
rich text.

**Sending** is an `m.sticker` carrying the pack's own `mxc`
(`mx_rust_stickers_send` → the SDK timeline, so local echo, send queue and
Retry all work, and the SDK attaches any `m.thread` relation — §8). There is no
uploader: a pack image is already Matrix media. **Stated plainly rather than
glossed: in an encrypted room the EVENT is SDK-encrypted like every other
event, but the BITMAP is ordinary unencrypted media, because that is what a
shared pack IS.** Inherent to the MSC, true of every client that implements it,
and the reason a pack sticker is never presented as private content. A thread
send has NO room fallback.

**"Add to my stickers"** writes one image into `im.ponies.user_emotes`
(read-modify-write against the SERVER copy, so another device's edit is not
clobbered). Taken from Sable's PR #107: the destination pack, dedupe by MXC,
`usage: ["sticker"]`. Deliberately DIVERGED: the shortcode comes from the
sticker's BODY sanitized to the MSC's alphabet, where Sable uses
`sticker-$eventId` — illegal under the MSC twice over and unusable in another
client's `:shortcode:` completion; a name collision gets a numeric suffix; a
duplicate is refused in Rust rather than only hidden in the UI. It is NOT gated
on "already saved" (that needs a fetched pack, and greying the row out because
nothing LOOKED is the worse lie); an ENCRYPTED sticker has an `EncryptedFile`
and no mxc, so it structurally cannot go in a pack and the action is absent.

**"Add to this room's stickers"** is the one write that is ROOM STATE, so it is
POWER-LEVEL GATED on the room's OWN required level for `im.ponies.room_emotes`,
asked of the SDK (`can_send_state`) — never a role label, FALSE when unknown,
checked in Rust before anything is sent. That permission is reported on the
SNAPSHOT (`room_can_manage`), not per pack, because a room with no pack yet has
no pack row to carry it and its first pack could otherwise never be created.
The action is ABSENT rather than greyed when the permission is unknown — the
opposite decision from the account-pack row above, deliberately, since the
account-pack row still works and the sticker is never unsaveable. Both writers
share ONE transform (`add_image_to_pack_content`), so duplicate policy, the 512
cap and the collision rule cannot drift; a room pack is never renamed by an add
(MSC2545 defaults a nameless room pack to the ROOM's name).

Nothing is applied optimistically anywhere: every write completes, the
authoritative snapshot is re-read, and a refusal cannot leave a surface showing
state the account does not have.

**The picker is its own popup** (`qml/StickerPicker.qml`), not a tab on the
emoji picker: a pack is remote content with an owner, an attribution and a room
it may belong to, and its failure modes need words the emoji grid has no place
for. It follows GifPicker's chrome, remembered size, press-sink and one-shot
activation latch. Its sticker button's glyph is `emoji_symbols` only because
the bundled Material Symbols font is a SUBSET and every mapped name is already
spoken for; swap it when the subset can be rebuilt.

**Nothing polls.** A refresh costs one global-account-data read plus a bounded
`/state` read per room pack, so it happens when a surface asks (the picker on
open, the reaction picker on open) and after the account's own pack is written.
Room navigation only MARKS the snapshot stale.

**Custom emoji** are the same packs' `emoticon`-usage images. Implemented as
REACTIONS: an `m.reaction` whose key is the image's `mxc://` — the convention
read out of Sable's own `Reaction.tsx`, not inferred. A reaction chip whose key
is a plain mxc renders the image; its accessible name is the shortcode when a
pack is loaded and "custom emoji" otherwise, never a raw mxc. The reaction
picker gains a "Custom emoji" strip; composer mode does not, and the strip
never records into the Unicode recents.

**Custom emoji INSIDE a message body are IMPLEMENTED (v0.9.0).** Both halves
landed in one round, because sending before the receive side existed would
have emitted messages this client could not display.

Wire format: `formatted_body` carries
`<img data-mx-emoticon src="mxc://…" alt=":code:" height="20" width="20" />`
and the plain `body` carries `:code:`.

Three things that are not obvious and cost time to find:

* **matrix-sdk-ui sanitises INCOMING html itself**, with a hard-coded
  `HtmlSanitizerMode::Compat` `const` that is not configurable, and it strips
  `data-mx-emoticon`. Lightning therefore reads the RAW event's
  `formatted_body` rather than the SDK's cleaned copy
  (`restore_raw_formatted_body`), and must call it AFTER
  `fill_message_content` — an earlier ordering made its guard always return
  early and the whole feature silently did nothing.
* **Allowing that attribute DISABLES ruma's own img-src scheme check.** Its
  loop returns on the first attribute with no scheme rules, so permitting
  `data-mx-emoticon` stops it ever reaching `src`. mxc-only is therefore
  enforced by Lightning's own `strip_non_mxc_images`, not by the sanitizer.
* **The `<img>` is REBUILT from validated parts**, never passed through: it
  is allowed only when it carries BOTH `data-mx-emoticon` and an `mxc://`
  src, and `height`/`width` are forced to 20. A pass-through would let a
  sender choose the dimensions and paint over the surrounding message.

Shortcode completion (`:blob` → the installed packs' matches) is
`EmojiCompletionPopup.qml`, driven by `MessageComposer::emojiCompletionsAt`
— CURSOR-driven rather than a NOTIFY property, because a shortcode can be
anywhere in the text while a slash command is always at position 0.

Automatic `:alias:` conversion is never the only way to send text as typed:
Backspace or Undo right after a conversion puts the shortcode back, and that
code then stays literal, live and at send, for the session
(`undoShortcodeAutoConvert`, `keepShortcodeLiteral`). `/plain <message>`
sends the text exactly as typed: no Markdown, no shortcode or custom-emoji pass.

**Pack management (v0.9.0):** remove an image, rename its shortcode, rename
the pack, empty the pack — `StickerPackEditor.qml`, reached from the picker.
One `PackEdit` enum and one shared writer serve BOTH the account pack
(account data) and a room pack (room state, power-level gated exactly as
adding is). Decisions worth keeping:

* Removing the last image leaves an EMPTY pack that keeps its name; deleting
  the pack drops the name too. MSC2545 says a room pack with no
  `display_name` falls back to the ROOM's name, so keeping an empty pack's
  name is what stops "I removed my last sticker" from renaming it.
* A rename COLLISION is refused, not suffixed. `add` may invent `blob-2`
  because any name will do for something new; someone deliberately renaming
  meant the name they typed.
* Renaming to the SAME name succeeds — the pack ends how the user asked.
* An empty pack name is SENT, not refused: clearing it is a real state, and
  a local guard would make the room-name fallback unreachable.
* A rename is ONE transform, not remove-then-add: a remove that succeeded
  followed by an add that failed would delete the image being renamed.

Live validation: the SEND and RECEIVE of inline custom emoji, and shortcode
completion, are **PASS** (a real `im.ponies.user_emotes` pack, 2026-09-05).
Pack management is **NOT TESTED** on screen.

### Browsing a room's media, files and links

`Room Information → Media`. Walks the room's WHOLE accessible history on its
own `/messages` cursor (`rust/src/mediahistory.rs`), never the timeline's
loaded window — the tab it replaced showed whatever the timeline happened to
hold, so finding an image from March meant scrolling the conversation back to
March.

**Completeness is SHOWN, not implied.** The strip under the toolbar always
says how much history has been examined and whether the start was reached.
"No images" after 60 events and "no images in 12,000 events, all of history"
are different answers, and a browser rendering both as an empty grid is lying
about the second. `undecryptableCount` is the third state: history that
exists and cannot be read, which in an encrypted room would otherwise look
like less media.

A link event contributes one row PER URL, so the event id alone cannot be the
identity — the (event, url) pair is. Pages can overlap at a boundary, which
is what the dedupe is for. A page that matched nothing is NOT completeness,
and a FAILED page never is: it leaves the rest of history unknown, so
reporting it as complete would turn a server error into "that is everything".

Categories are a `Flow`, not a horizontal scroller: this lives in a side
panel whose width the user controls, and a scroller hid Files and Links
behind a gesture nobody would guess was there.

Live validation: **PASS** (2026-09-05). Three defects only GUI testing found:
an `"op"`/`"op_id"` payload-key mismatch that meant pages never arrived;
`available` never re-emitted after login, so the browser said "cannot browse
room history" forever; and the initial category never pushed to the model
(`onCategoryChanged` fires only on a CHANGE), so the Media tab listed files
and links.

### Offline reading packs

A room can be marked "kept offline" from the media browser's offline strip
(`app.offlinePacks` = `OfflinePackController`). The durable part of a pack is
that room's rows in the local search index (`rust/src/localsearch.rs`): they
survive a restart and are readable and searchable with no connection, and the
strip states exactly what they cover — the scan receipt's state, the indexed
message count, the oldest message reached, and how many messages are waiting
for decryption keys. Adding a pack starts a deep scan of the room; removing a
pack forgets only the pack — the room's index rows stay with local search and
are cleared only by its own Clear index action. Media is NOT owned by a pack:
the shared encrypted media store keeps what the user opened (subject to
`keepMediaOnDevice`) and a pack never evicts it. The list lives in
`<accountRoot>/offline-packs.json` (0600) and is removed with the account
root. A pack therefore cannot include content without keys or membership, and
the strip says so instead of implying the room is complete.

### Handing a message to another app, and sharing a file in

One message's menu offers "Export as task or event…" (`HandoffDialog.qml`,
`src/privacy/Handoff.*`): an editable title and notes, prefilled from that one
message only, a preview that is exactly what leaves, then "Copy as text" or
"Save .ics…" (a VTODO or a VEVENT in UTC) to a location the user picks,
written owner-only. Nothing is written anywhere else. The output never
carries a Matrix media URL, an `mxc:` URI, an `access_token` link or a
reply's quoted parent; the message permalink only when the user switches it
on. An event has no ORGANIZER or ATTENDEE, so no calendar app can send an
invitation from it, and the UID is a hash of room and event, so exporting
the same message again updates the entry.

Sharing in: a file passed on the command line, which is how "Open with
Lightning" and the desktop entry's `%u` deliver it, travels to the running
instance as a `file:///` link. `ShareTargetDialog.qml` names the file and the
active account; picking a room only stages the file in that room's composer
through the normal attachment screen (MIME, size, the SVG rule). Nothing is
sent until the user presses Send, and Cancel leaves nothing behind. Text from
other apps is not accepted.

### Privacy overview and activity pause

`src/privacy/PrivacyOverview.*` lists what this client sends off the device,
to which kind of recipient, and which control changes it. Destinations are
fixed categories ("your Matrix homeserver", "the linked website", the chosen
GIF provider), never a room id, user id or user-supplied URL. Matrix routing
and external-service requests are separate rows: the synthetic audit in
`tests/PrivacyOverviewTest.cpp` reads the settings independently and must agree
with the shown policy. Local stores are listed but never counted as egress.

`src/presence/ActivityPause.*` stops the selected presence, typing, game/music,
public-receipt or custom-status activity for a bounded time and restores the
saved values on expiry. A value the user changes during the pause wins, and a
feature that was off before the pause is never switched on by its expiry. The
pause is keyed to the wall clock, so it expires while the app is closed; a
deadline that passed at load is restored at load (a custom status waits until
the presence manager for its account is wired).

Presence, typing, receipts and game/music are device settings, so their pause
is one device-level record. A custom status is per account: its record lives
under `accounts/<slug>/activityPause`, is cleared only for the account that
started the pause, and is never written into another account. Switching away
while it is active leaves the other account's status untouched; switching back
after expiry restores the original account's status. Matrix presence is
account-wide: the UI says so and never implies a per-room audience.

### Trusted-device onboarding

`src/crypto/TrustOnboarding.*` sequences the existing verification and
recovery screens. Every state is derived from `CryptoHealthModel`; a saved step,
a finished QR/SAS screen or an entered recovery key never marks the session
verified or the backup restored. Progress is per Matrix user id, stored under
`accounts/<slug>/trustOnboarding` and therefore removed with the account, and
resumes after an interruption; unknown or failed encryption state makes no
claim. Verification and backup readiness stay separate, and the card points at
the existing SDK-backed flows instead of adding key handling.

### Workspace labels

`src/accounts/WorkspacePresets.*` stores a local name and one of six colours
per Matrix user id under `accounts/<slug>/workspacePreset` and shows it in the
account switcher. It is a label, not an account, a data boundary or a sandbox:
it creates no account, isolates nothing, writes no session, secret or draft
key, and is removed with the account. The account id remains the authority for
which account opens links, composes and receives a switch.

### Forwarding a selection

Multi-select in the timeline, multi-destination picker
(`ForwardSelectionDialog.qml`). N messages to M destinations, with two modes:
"just the message" (a clean copy) and "with original sender" (a copy naming
the sender, the source room and the time). The mode is a CONSCIOUS choice and
the dialog says what it discloses, because that context goes to whoever
receives the copy — who may not be in the source room.

The dialog stays open through the send and reports PER PAIR, with a retry for
the failures. N×M sends can partially fail, and "sent" because one of twelve
worked is a lie the user would act on. Capped at 50 messages.

A text copy counts as SENT only when the server accepts it. Room and thread
copies go through the SDK send queue (local echo, the SDK's own retries,
queued while offline) and each pair waits for its own result, up to 600 s.
A refusal is a FAILED pair and goes on the retry list. A wait that ends
without an answer tries to withdraw the copy: withdrawn is FAILED (retry
offered); a copy that cannot be withdrawn is NOT CONFIRMED and is never
offered for retry, because it may still arrive. Sign-out, an account switch
or a store reset settles every waiting pair as not confirmed. Known limit:
withdrawing a request that is already on the wire succeeds by redacting the
copy when it lands, so the recipients can see that copy, its redaction and
then the retried one.

The selection circle on each row follows `app.forward.selectedCount` — the
row's `isSelected()` check is a plain call Qt cannot observe, and on its own
it ran once (2026-09-05: the footer counted, the circles stayed empty). While
selecting, the gutter belongs to the circle: the hovered row's timestamp does
not draw there, the circle is solid so it reads over an avatar, and the row's
content shifts right so the circle has a column of its own. Only messages
select: a call card or a state row has an event id but is not forwardable.
A selection ends when the reader leaves the room it was started in.

Attachments in a bulk selection are REPORTED as needing the single-message
path rather than silently skipped: unbounded parallel uploads are forbidden
by design.

Live validation: **PASS** (2026-09-05, 2 messages × 2 rooms = "Sent 4
copies", both rooms verified server-side).

### Per-room profiles

`Room Information → Your profile in this room`. A display name and avatar
that apply in ONE room.

The display name uses the SDK's own `Room::set_own_member_display_name`.
There is **no avatar equivalent**, so the avatar is a RAW read-modify-write
of the member event that preserves `join_authorised_via_users_server` (note
the JSON spelling, with the s), `blurhash`, `reason`, `is_direct` and
`third_party_invite` — dropping any of them would rewrite state the server
put there.

It uploads through `client.media().upload()`, **never** `upload_avatar`,
which would rewrite the account's GLOBAL avatar — the exact opposite of what
a per-room override is for. Refuses a membership that is not `join`, and a
stripped one.

Live validation: **PASS** (2026-09-05, verified server-side: the override
applied in one room while another kept the global name).

### Desktop integration (notification actions, call keys, picture-in-picture)

**Notification actions.** Mark as read, and an inline Reply where the daemon
advertises `inline-reply` (queried in the same `GetCapabilities` round trip
as `body-markup`). Offered only on a card with a real event id, so an invite
— which cannot be marked read and cannot be replied into — is not given two
buttons that fail.

**A notification card OUTLIVES the account that raised it.** The user can
switch accounts, or sign out, while it is on screen, and the desktop
delivers the action minutes later. Acting under whichever account is current
would mark another account's room read, or send a reply from the wrong
identity into a room the current account may not even be in — and it would
SUCCEED, so nothing would report it. Every payload is stamped with the
account it was raised for, and a mismatch is refused with a notice that says
why rather than silently switching who you are signed in as.

`inline-reply` arrives in TWO parts on some daemons (ActionInvoked, then
NotificationReplied), so the payload survives the first and is consumed by
the second. A threaded message is answered in its thread.

**Encrypted rooms get their own preview level**, defaulting to "same as other
rooms". A notification body is written to the desktop daemon and its log in
plaintext, outside everything the room's encryption guarantees. When
encryption is not yet KNOWN — a real state during hydration — the STRICTER of
the two wins: guessing "unencrypted" would put a body on screen the user
asked to withhold, and nobody would learn it had happened.

**Mute and deafen keys** are window-global and follow the same lane selection
the call bar's buttons use. Since 2026-11-15 they are Discord's Ctrl+Shift+M and
Ctrl+Shift+D: Ctrl+Shift+U, the old mute key, is IBus's Unicode-entry hotkey and
never reached us from a focused text field. The camera has NO default: its old
Ctrl+Shift+V is "paste as plain text" everywhere else and turned the camera on
from the composer. They are inert outside a call rather than absent — a key
that quietly does nothing is better than one that takes the sequence away
from something else while a call is up.

**Shortcut overlaps: a key the user chose beats a key Lightning chose.** Only
overrides are stored, so a changed default reaches everyone who never touched
that row and nobody who did. Binding a key that another action holds only by
default is allowed; that action resolves to no key and both rows say so. Two
chosen keys on one sequence, and the hard-coded keys, are still refused, except
Alt+V and the message menu's R/T/E for a Global action: Qt blocks window
shortcuts while the popup that owns them is open.

**Picture-in-picture** (`CallPipWindow.qml`) is a small always-on-top window
opened from the call bar, and — only when the "automatic pop-out" setting is
on, which it is NOT by default since 2026-09-05 — opened by itself while the
main window is minimised or in the tray. Shipped on, it popped the call out
on every minimise, a window the reader had not asked for. It is a REPLACEMENT, never a duplicate:
`SfuVideoRouter` holds ONE sink per track and the last attach owns it, so two
surfaces on the same participant means one goes black. Hence the flag is
mutually exclusive with full screen in `CallStageState`, the window's
surfaces are built only while it is really showing, and its tiles are
Repeaters over the LIVE models rather than `get(row)` snapshots (a share's
track key fills in late; a snapshot never attaches a sink). Unlike full
screen it is NOT refused without a focused surface — a voice-only call is
when a floating window is most useful.

Live validation of the actions, the keys and the PiP window: **NOT TESTED**.

**`matrix:` links from outside the app.** Every launcher entry declares
`MimeType=x-scheme-handler/matrix;` and passes `%u`. A `matrix:` or
`https://matrix.to/#/` link in argv opens through the same join flow as a
link clicked in a message (a joined room opens, any other room shows the
join dialog; nothing is joined without the user); a second launch forwards
the link to the running instance over the single-instance socket, and a link
that arrives before sign-in waits for it and is dropped on sign-out.
Packaged installs (deb, rpm, Flatpak, snap) only DECLARE the scheme. The
AppImage also CLAIMS the default in `$XDG_CONFIG_HOME/mimeapps.list`, and
only when nothing handles the scheme: not when that file's
`[Default Applications]` names a handler, not when `xdg-mime query default`
names another one, and never when the file is a symlink or unreadable.

**The AppImage's own launcher entry and icons are the user's once edited**
(GitHub #71). The entry ends in `X-Lightning-Generated=<sha256 of the rest>`
and is rewritten (moved AppImage, new version, new keys) only while the hash
still matches; an entry from 0.9.3-0.10.5 (`=true`) counts as ours only if it
is byte for byte what those releases wrote. Anything else logs and reports
`launcher entry: kept (edited by the user)`. The icon manifest records each
copied icon's hash and follows the same rule. `StartupWMClass` is
`matrix-client`, the X11 class Qt takes from the application name: the
instance half is argv[0], which inside an AppImage is `AppRun.wrapped`, so
the old `lightning-matrix` matched nothing there. The Wayland app id is the
desktop file name (`lightning`, or `FLATPAK_ID`).

### Reading and typing privacy

`Settings → Privacy & security → Reading and typing`.

**Read receipts**: public (as before), private (MSC2285 `m.read.private` —
the server records it so this account's OTHER devices still clear their
badge, and no other member sees it), or "Do not send read receipts". Since
2026-10-15 that third mode ALSO sends `m.read.private`, on all three paths:
matrix-sdk computes this device's unread counts from the user's own receipts
only, so sending none left every room unread on this device after it was
read, and a private receipt shows other members nothing. It is therefore the
same as Private on the wire; whether to keep it as a separate choice is an
open decision. The settings text says a private receipt is still sent. The
automatic receipt is on the MAIN thread (the live timeline hides threaded
events), so reading the room no longer marks unopened thread replies read.
The mode is stored ONCE on the
bridge rather than passed per call, because THREE Rust paths send a receipt —
reading a room, marking one read from the room list, and the thread panel's —
and a rule honoured by two of three is not a rule.

**The fully-read marker is written in every mode.** It is account data only
this user can read, and it carries their place in the conversation between
their own devices and across a reinstall; losing it is not what a privacy
setting should cost. It is written when the reader leaves a room (see
"Jump to first unread") and by mark-as-read, not with every receipt. Receipts already sent cannot be retracted — the protocol has no
un-send — and the UI says so.

**Typing notices** can be switched off. They are the highest-frequency thing
a client discloses — every few keystrokes, to every member — and they say
when you are at the keyboard, not only what you send. Turning it off MID-NOTICE
sends the stop immediately: the server would time it out eventually, but "you
stop appearing to type within thirty seconds" is not what the switch says.

Live validation: **NOT TESTED**.

### Sign in another device with a code (MSC4108)

`Settings → Sessions → Sign in another device…`. Lightning implements the
two combinations where THIS device is the one already signed in: it shows a
code a new device scans, or takes the TEXT of a code a new device shows.
Either way the new device ends up signed in AND cross-signed — the SDK moves
the private cross-signing keys and the backup key across the channel, which
is the value of it and why the two confirmation digits matter.

**The other direction is deliberately absent.** Signing THIS device in from a
code requires the OAuth device-code grant in the client metadata, and
`rust/src/oauth.rs` does not request it — there is a test asserting so with a
comment saying the omission is on purpose. If that is ever revisited, the
route is clean: `login_with_qr_code` takes its OWN `ClientRegistrationData`,
so a separate metadata can request device_code while the ordinary
authorization-code flow keeps not to, and that test stays true.

**There is no camera.** Lightning bundles no camera-frame decoder, so the
scanning leg takes the code's base64 text. The dialog says so rather than
showing a viewfinder that will never fill.

Two rules, both tested:

* A progress step for a SUPERSEDED flow is ignored. Applying it would drive
  the current flow with the previous one's input, and for a check code that
  means comparing digits from a channel that no longer exists — skipping the
  comparison the digits exist to force.
* The rendered code does not outlive its flow, by ANY exit (cancel,
  sign-out, failure, success). The grid store is shared with device
  verification and served over an `image://` URL, so a code left behind is
  one a stale URL can still fetch.

The progress stream is not optional: the check code and the verification URL
arrive only through it, so the task always spawns consumer-plus-future.

Live validation: **NOT TESTED** (needs a homeserver with the MSC4108
rendezvous endpoint and a second device).

### Invisible crypto (MSC4153)

`Settings → Privacy & security → Device trust`. ONE switch driving BOTH SDK
knobs, because setting one alone gives an asymmetric client: refusing to
share room keys with devices that are not cross-signed while still decrypting
what those devices send, or the reverse.

* send: `CollectStrategy::IdentityBasedStrategy`
* receive: `TrustRequirement::CrossSignedOrLegacy` — **never**
  `CrossSigned`, which refuses legacy Megolm sessions (those created before
  clients collected trust information) and would turn existing history into
  undecryptable events the moment someone enabled a privacy setting.

**Default OFF**, deliberately: enabling it makes anyone who has not
cross-signed their own devices unreadable, and doing that to an existing
install unasked reads as the client breaking.

**Calls follow the same switch.** Call media keys are to-device events, not
room keys, so they have their own send path (`rtc::send_media_key`); it uses
`IdentityBasedStrategy` under strict trust for the same reason: a device its
owner has not cross-signed must not receive the media key. A call with such a
device can therefore be silent in one direction. The receive half is
deliberately weaker than the send half — `CrossSignedOrLegacy` still decrypts
legacy Megolm sessions — and the settings copy says so.

**RESTART TO APPLY**, said plainly in the UI. matrix-sdk 0.18 exposes no
runtime setter for either half — `decryption_settings()` is read-only and
there is no recipient-strategy setter — so a settings change cannot reach a
client that is already built. The setting is read when a handle is built and
captured on that handle (`RustSdkMatrixClient::trustSnapshot`,
`labs::TrustPolicy`), including a background profile's choice across promotion;
the UI shows configured, effective and pending-reconnect separately.

Conformance. "Executed" names a registered test case in this tree that the CI
run executes; state is claimed per client, never inferred from a setting being
present.

| Behaviour | State | Implementation | Test evidence |
|---|---|---|---|
| Post-login recovery prompt | Supported | `CryptoBootstrapModel::needsRecoveryKey`/`statusMessage`, `qml/HomePane.qml` `homeSecurityCard` | `crypto-bootstrap-model` `verifiedWithoutBackupFallsBackToRecoveryKey`, `unansweredRequestEscalatesToManualRecovery`, `unverifiedIdentityBlocksRequests` (executed) |
| Cross-signing setup prompt | Client-specific: settings action only, never automatic | `qml/CrossSigningSetupCard.qml`, `SettingsScreen.qml` `backupEnableButton`, `BackupController::runCrossSigning` | `backup-controller` `crossSigningActionsAreAccepted`, `anExistingRecoveryKeyNeedsAnExplicitChoice`; `encryption-prompts-stale-state` `hidingTheCardDisarmsTheResetConfirmation` (executed) |
| Own-session verification offer | Supported, explicit only | `SettingsScreen.qml` `strictTrustCard.strictTrustVerificationOffer`, `AppController::startOwnVerification` | `privacy-settings-qml` `theStrictTrustVerificationOfferIsExplicitAndCancelable` (executed) |
| Other-user verification start | Partial: controller and Rust only, no profile entry point in this tree | `AppController::beginUserVerification`/`startUserVerification`, `identities::other_user::start`, `VerificationPanel.qml` DM-side-effect copy | `verification-flow` `outgoingStartNeedsAnExplicitTargetAndKeepsIncomingOtherUser` (executed); cargo `identities::other_user` `absent_dm_creates_one_dm_for_the_intended_user`, `existing_dm_reuses_the_room_and_targets_the_intended_user`, `removed_peer_is_reinvited_before_the_request`, `own_identity_is_refused_without_any_request`, `stale_lifecycle_is_refused_without_any_request` (executed). No QML caller of `beginUserVerification`; `VerificationPanel.qml` can only complete an already-started flow. |
| Both MSC4153 knobs from one setting | Supported | `labs::TrustPolicy::room_key_recipient_strategy`/`sender_device_trust_requirement`, `build_client` | cargo `strict_trust_off_keeps_the_sdk_defaults`, `strict_trust_on_selects_identity_based_sending_and_cross_signed_or_legacy_receiving` (executed) |
| Configured vs effective vs pending restart | Supported | `labs::TrustPolicy::report`, `SessionDiagnostics::strictTrust*`, `SettingsScreen.qml` labels | `session-diagnostics` `reportPendingReconnectSeparatesCapturedFromConfigured`, `reportLeavesTrustUnknownWithoutABuiltClient`, `reportKeepsAdoptedBackgroundPolicyAndRedactsIdentifiers` (executed); cargo `strict_trust_setting_changes_after_build_are_pending_not_applied`, `strict_trust_background_profile_overrides_the_setting_and_survives_promotion`, `login_ok_carries_the_built_trust_snapshot`, `a_setting_change_after_build_keeps_the_emitted_snapshot` (executed) |
| Call media keys under the captured policy | Supported | `RustClient::call_key_recipient_strategy`, `rtc::send_media_key_with` | cargo `call_key_sends_follow_the_handles_captured_trust_strategy` (executed) |
| UTD cause categories | Supported | `timeline::utd_category`, `RustTimelineIngest`, `MessageDelegate.qml` | `media-placeholder-qml` `senderTrustFailuresHaveTheirOwnCopy` (executed); cargo `every_sdk_utd_cause_keeps_its_actionable_category` (executed) |
| Local send-policy refusal and action | Supported | `rooms::send_policy_refusal`, `RustTimelineIngest`, `MessageDelegate.qml`, `AppController::openSendPolicyRecovery` | `send-policy-failure-qml` `aRefusedSendNamesItsPolicyCause`, `aSessionPolicyActionStartsVerificationWithoutResending`, `aChangedIdentityActionOpensReviewWithoutResending`, `aStaleAccountCannotOpenTheRecoveryFlow`, `nonPolicyFailuresOfferNoPolicyAction` (executed); cargo `send_refusal_maps_every_typed_policy_variant`, `send_refusal_maps_the_send_queue_wedge_variants`, `send_refusal_timeline_carries_each_typed_category_and_users` (executed) |
| Room identity-warning stream | Partial: Rust produces it; no Qt consumer or wrapper in this tree | `identities::Registry` (`identity_warnings`), `mx_rust_identity_pin`/`mx_rust_identity_withdraw_verification` | cargo `nonempty_initial_snapshot_reports_each_warning_kind`, `pinned_after_pin_violation_removes_the_warning_without_trust`, `verified_after_verification_violation_removes_the_warning_without_trust`, `every_visible_room_has_its_own_single_subscription`, `close_then_reopen_discards_old_generation_and_queued_events`, `account_change_retires_every_generation`, `warning_entries_carry_the_reviewed_fingerprint`, `pin_acknowledges_only_the_reviewed_identity`, `withdraw_never_runs_a_verification`, `a_changed_identity_is_refused_before_acting` (executed). No C++/QML consumer; the FFI has no wrapper. |
| Own-device secret request (gossip) | Supported | `install_event_handlers` `ToDeviceSecretSendEvent`, `queue_missing_secret_requests`, `emit_crypto_bootstrap("secret_request")`, `CryptoBootstrapModel` | `crypto-bootstrap-model` `secretRequestAttemptsRefineWaitingState`, `unverifiedIdentityBlocksRequests`, `exhaustedLadderEscalatesExplicitly`, `secretResponseNamesProcessingState` (executed); cargo `secret_request_event_shape_matches_bootstrap_events` (executed) |
| Room-key request and forwarding | Supported (SDK feature; both halves) | `rust/Cargo.toml` `automatic-room-key-forwarding`, SDK `should_share_key`/`is_any_verified`; see E2EE above | cargo `utd_recovery_tests` `a_failure_asks_our_verified_device_for_the_key`, `no_request_goes_out_without_a_verified_device_of_ours`, `an_undecryptable_event_fetches_its_key_from_the_backup`, `without_a_backup_key_a_failure_fetches_nothing` (executed) |
| Lifecycle ownership | Supported | `identities::Registry::sync_visible` (one subscription per visible room, abort on last close/account change), `AppController::openSendPolicyRecovery` account check | cargo `every_visible_room_has_its_own_single_subscription`, `reload_retires_the_other_open_room_and_keeps_the_target`, `close_then_reopen_discards_old_generation_and_queued_events`, `account_change_retires_every_generation`, `a_retired_account_receives_no_identity_outcome` (executed); `send-policy-failure-qml` `aStaleAccountCannotOpenTheRecoveryFlow` (executed) |

The identity-warning stream is a warning source, not a trust directory: the
SDK reports `Pinned` for a departed user, and the module removes the warning
for `Pinned`/`Verified`/membership removal without promoting trust. Absence of
a warning is not a verification badge.

Live validation: **NOT TESTED**. A live check must enable strict trust on an
unverified session and confirm configured/effective/pending, cancel and
restart, then exercise calls and older untrusted history with a second device;
verify another user explicitly and confirm the DM/invite side effect; confirm
pin/withdraw and identity warnings once a UI consumes them; and confirm both
directions of the key-request/forwarding routes after verification.

### Identity warnings, pin and verification

Room-scoped SDK identity warnings are a review aid, not a trust badge and not
a trust audit.

**Scope is the visible room.** `sync_identity_views` (`rust/src/lib.rs`) mirrors
the timeline registry's currently open room views into
`identities::Registry::sync_visible`; `start_identity_subscription` creates one
`Room::subscribe_to_identity_status_changes` stream per room. Identical open
views share the subscription; closing the last view cancels it; a reopen gets a
fresh generation. No subscription is created for a joined room that is not
open, and there is no background scan. A key change in a room that is not open
therefore produces no banner until that room is opened again.

**States.** `IdentityChangeModel` (`src/crypto/IdentityChangeModel.h`) exposes
Idle, Loading, Ready and Failed per room. A subscription is Loading until the
SDK's initial snapshot arrives; that snapshot may be empty. Ready-empty means
"no warning in this snapshot", never "verified", and an update that arrives
before the initial snapshot is discarded. Failed carries only the allow-listed
category `room_unavailable` or `subscribe_failed`, never SDK text. Stale
account lifecycles, view generations and revisions are ignored.

**Only two states warn.** A `PinViolation` or `VerificationViolation` adds a
warning entry. `Pinned`, `Verified` and membership removal remove that entry;
they are not rendered as a trust value, and a member who leaves loses the
banner without becoming verified or pinned. Display-name, avatar and other
profile edits never become identity warnings
(`ProfileActivityTest::profileChangesNeverBecomeIdentityWarnings`,
`ProfileActivityTest::keyResetWarningSurvivesProfileChangesAndDeparture`).

**Pin is acknowledgement, not verification.** `mx_rust_identity_pin` calls the
SDK's `UserIdentity::pin()`, which records the identity presently shown as
acceptable and clears its pin violation. It does not verify the peer, must
never add a "verified" label, and is not a substitute for a verification flow.
The action carries the reviewed public master-key fingerprint and the account
lifecycle. The identity is fetched again before the write, and a changed
fingerprint fails with `invalid` instead of acknowledging a different key. A
missing identity is `not_found`, a failed lookup `network`, and a failed write
`storage`; exactly one identity outcome is delivered, and a retired account
receives none (`identities::tests::pin_acknowledges_only_the_reviewed_identity`,
`identities::tests::a_changed_identity_is_refused_before_acting`,
`identities::tests::a_missing_identity_is_reported_not_acknowledged`,
`identities::tests::a_lookup_failure_is_one_network_outcome`).

**Withdrawal is explicit and confirmed.** `mx_rust_identity_withdraw_verification`
calls the SDK's `UserIdentity::withdraw_verification()` only after the user
confirms it. It clears the SDK's local verification for that identity. It does
not redact messages, re-encrypt history, unshare keys already sent, or assert
that the peer's devices are compromised. The same fingerprint, lifecycle and
single-outcome rules apply, and a successful action re-reads SDK facts instead
of setting a verified flag optimistically
(`identities::tests::withdraw_never_runs_a_verification`,
`identities::tests::one_failure_outcome_and_no_second_event`,
`identities::tests::a_retired_account_receives_no_identity_outcome`).

**Profile facts stay separate.** The profile identity query returns `known`
plus `verified`, `previously_verified` and `verification_violation` only when
the SDK has an identity (`rust/src/aboutinfo.rs`;
`E2eeBridgeTest::userClientTrustFactsSurviveTheBridge`). `known=false` or a
failed query is Unknown, never "unverified"; these fields neither create nor
suppress room warnings
(`aboutinfo::tests::an_absent_identity_is_unknown_not_unverified`).

**Verify is an explicit action.** When the other-user verification surface is
present it uses the SDK's `request_verification_with_methods` and nothing else.
The SDK may create a private DM or re-invite a peer who left one, then send the
request there; the copy must say that before starting. Opening, focusing or
merely displaying a profile or banner must not start verification, create a DM
or invite anyone. A profile identity lookup may still query the homeserver,
as described in `privacy.md`. A successful flow refreshes SDK facts; SAS/QR
acceptance stays SDK-owned. In this tree the
warning model and the pin/withdraw FFI exist, but the review banner, People
badge, profile trust section and explicit other-user Verify action are not yet
wired, so this paragraph binds that surface rather than claiming its copy is
already on screen.

Automated coverage: `identity-change-model` (states, stale revisions,
generations and lifecycles, safe display fields,
`tests/IdentityChangeModelTest.cpp`), `profile-activity` (profile edits and
departure; `tests/ProfileActivityTest.cpp`), `e2ee-bridge` (profile identity
facts; `tests/E2eeBridgeTest.cpp`), and the `identities::tests` Rust cases
named above.

Live validation: **NOT TESTED**. Still required: a real pin violation and
verification violation with a peer client, a confirmed withdrawal, and an
explicit other-user verification that creates or re-invites a DM. No live run
was performed for this contract.

### Policy lists (Mjolnir-style moderation)

`Room Information → Moderation rules…`. Reads a policy room's
`m.policy.rule.{user,server,room}` state, publishes and removes rules where
the account has the power level, and keeps the list of rooms this account
follows (its own account data, `org.lightning_matrix.policy_lists`).

**Following a list does NOT act on it, and that is the contract.** A
subscribed list is somebody else's judgement; hiding people on the strength
of it — with no way to see that it happened or why — is a different feature
from showing that a list covers someone and offering to act. Lightning
already has ignore (`m.ignored_user_list`, server-side and account-wide) and
kick/ban/unban; this feeds them. The dialog says so, and a test pins it.

WHERE it tells you: the member profile popover asks the controller on open
(`app.policy.check("user", …)`) and, when a followed list covers the person,
shows "On a moderation list you follow — <the list's reason>" beside the
existing ignore report. The action is the popover's ordinary Ignore item,
deliberately unchanged. Until 2026-09-05 the check existed with NO caller —
the README's "Lightning tells you" was not true on screen — which is worth
remembering as a shape: a controller method proves nothing about a surface.

Details that decide whether a REAL list is readable at all:

* `recommendation` crosses as a STRING, not an enum. ruma models
  `Recommendation` with one known variant (`m.ban`) plus an open `_Custom`,
  so Mjolnir's legacy `org.matrix.mjolnir.ban` lands in the latter — and a
  client comparing the enum reads a real ban list as EMPTY.
* The legacy `org.matrix.mjolnir.rule.*` type names are read too.
* A rule recommending something OTHER than a ban matches nothing: the spec
  allows other recommendations and acting on them would be acting on advice
  nobody gave. Such rules are still SHOWN, and marked.
* A SERVER rule covers everyone on that server — the point of one.
* Removal is an EMPTY content object, so a removed rule must not parse as a
  rule with an empty entity, which would match nothing under a careful
  matcher and EVERYTHING under a careless one.
* The glob is a GLOB: `*` and `?` only. `.` and `+` are literal, because a
  Matrix localpart can contain both.

Reading uses the store-then-raw-`/state` pattern `widgets.rs` documents (the
SDK's state store is empty for uncommon types), bounded at 2000 rules — and
the bound is REPORTED, because a partial list that does not say so reads as
complete, and for a ban list "complete" means "this person is not on it".

Live validation: **NOT TESTED**.

### Sharing a place (m.location, live beacons)

RECEIVING both kinds is implemented in full: static `m.location` (MSC3488)
and live beacons (MSC3672), each rendered as its own card with the place, the
coordinates, the sender's stated accuracy, and — for a live share — whether
it is STILL CURRENT (`is_live()` checks the flag AND `ts + timeout`; showing
an expired share as live tells the reader somebody is somewhere they may have
left).

**SENDING is deliberately not implemented, in either form.** A static send
from a desktop is "paste a map link", which an ordinary message already is;
wrapping it in an `m.location` bought a native pin on phones and cost a
dialog, a menu item and a code path, and the maintainer judged that not worth
it (2026-09-05 — a first version with coordinate fields was built and
removed the same day). A LIVE send would be worse than absent: a desktop has
no position source, `send_location_beacon` exists to be called repeatedly
with new positions, and a "live" share that never moves is a lie told to
everyone in the room under a banner saying otherwise.

Two rules on the receive side:

* **An unreadable or out-of-range point leaves the coordinates ABSENT, never
  0,0.** A geo URI is a field of a message anyone can send. Zero is a real
  spot in the Atlantic, and a UI reading it would draw a confident link to
  the wrong place. `locationHasPoint` is the flag that distinguishes absence
  from a genuine 0,0, which is the equator at the prime meridian and must
  still render.
* **No embedded map, and no widening of the URL allowlist.** A map widget
  means tiles, and tiles mean every reader's IP address reaching a tile
  server the moment a message renders. "Open in…" offers the system map app
  (`geo:`) or openStreetMap.org, and only on that click
  (`urls::openMapPoint`). Both URLs are built from the PARSED NUMBERS;
  `UrlLauncher`'s allowlist (http/https/mailto) is untouched, because a
  `geo:` string from a message would hand attacker text to `xdg-open`.
* **A live share says how old its point is.** The row carries the latest
  fix's time (`locationTs`) and the share's end (`locationLiveUntil`); the
  card re-checks the end on a clock, says "not updating" once the fix is over
  five minutes old, and labels anything else as the last known position.

ruma parses no geo URIs (`LocationContent::new` takes a `String`), so
`rust/src/location.rs` owns the parser.

Live validation: **NOT TESTED**.

### Space moderation (kick, ban, unban from a Space)

- From a Space's Members tab, Room Information's People list or a member's
  profile card. The dialog states the consequence, takes an optional reason
  and offers to cascade to the Space's rooms: the Space first, then joined
  subspaces and rooms depth-first (`SpaceManager::moderationScopeRoomIds`,
  cycle-safe, depth 64).
- The plan comes from Rust (`rooms::moderation_plan`), which SENDS NOTHING:
  store-first member reads, one bounded fetch per unsynced room (15 s), at
  most 100 rooms, six rooms at once, and 25 s for the whole plan
  (`assess_within_budget`). A room not assessed in time comes back
  `not_checked`: listed, never offered, and counted in the status line. The
  controller fails a plan that never answers after 40 s. A room is offered
  only when the action can succeed
  (`moderation_verdict`: kick needs join or invite, ban needs not banned,
  unban needs banned; the SDK's own `can_kick`/`can_ban`/`can_do(Unban)`; the
  target strictly below the viewer). Others are listed with their reason.
- `SpaceModerationController` dispatches ONLY plan-offered rooms, one at a
  time through the existing room kick/ban/unban path, and reports each room's
  own outcome. A failed step does not stop the rest, and "done" never hides a
  failure. Asking for a new flow while one runs is refused VISIBLY: the dialog
  opens on the running flow with a notice.
- Lowering your OWN power level is confirmed like a grant of your own level,
  with its own warning (you cannot raise yourself back; only someone above
  your new level can), plus a second line when the new level can no longer
  edit `m.room.power_levels`. In the Space settings member menu, the
  Permissions tab's role buttons (which used to apply with no confirmation at
  all) and the room member card. A v12 room CREATOR (MSC4289; the bridge
  reports 2^53, one above the largest finite level, and the UI labels it
  "Creator") is never offered a demotion: no power-level event can change
  a creator's level, so `canSetPowerLevel` refuses it for the viewer's own
  row.
- A display name with no visible character (fillers, zero-width, format or
  tag characters) falls back to the localpart on the profile card.

### Closing a room or Space, and deleting one as a server administrator

Matrix has no client-side room deletion: a room exists on every server that
took part, and no member can make other servers or other people's devices
forget it. Element, Cinny, FluffyChat and Nheko offer none (Element's
maintainers have declined Synapse admin APIs in the client; FluffyChat's
"archive" is leave). Discord deletes a channel outright and asks for the
server name before deleting a server. Lightning offers the two honest pieces.

- **Close** (anyone who may set the join rule). The plan
  (`rooms::closure_plan`, same budget and concurrency as the moderation plan,
  SENDS NOTHING) says per room whether it is offered (`not_joined`,
  `no_permission` = cannot set `m.room.join_rules`, `unknown`, `not_checked`)
  and whom closing removes: members strictly below the viewer, and only
  with the kick permission (joined, invited and knocking). Everyone else
  STAYS and is named in the row; without the kick permission the row says
  "you can't remove members here: all N stay", and a result names that as
  the reason. A world-readable room says its history stays readable by
  anyone. `rooms::close_room` then, in order: join rule to invite (a
  failure stops here, nothing else changed), out of the public directory if
  listed, out of the Spaces the caller names (one room only, optional), every
  removable member kicked one at a time with the optional reason (at most
  1000 per run), and LEAVES only when every step succeeded. The Spaces
  offered for unlisting are only the parents where the viewer may send
  `m.space.child` (the plan reads each parent too, from the store only, with
  no member load); the others are named as "stays listed" and do not count
  against the close. Anything less is
  "partly closed": the viewer stays so it can be run again, and the row says
  exactly what is left. It is never called a delete; the dialog says history
  stays on every server that took part, people keep what their apps
  downloaded, and anyone not below the viewer stays and can reopen it.
- **Close a Space** cascades through `SpaceManager::moderationScopeRoomIds`
  like Space moderation. Rooms run in reverse scope order, so a subspace's
  rooms go before the subspace, and the Space itself LAST. A Space or
  subspace is never LEFT while any room beneath it is partly closed, failed
  or not known: once out of a Space it cannot be cascaded again. The row
  says "you stayed: rooms inside it are not fully closed". A room another Space also lists
  starts UNSELECTED and says so. Cascade rooms are not unlisted from the Space.
- **Delete from server** (Synapse server administrators only). Offered only
  after `GET /_synapse/admin/v1/users/{self}/admin` answered 200 with an
  explicit `"admin": true`; 403, 404, a proxy hiding `/_synapse/admin`, MAS,
  or any other answer reads as "not an administrator" and the button never
  appears. Asked once per session, when Space settings or Room Information
  opens, never in the background. Confirmed by TYPING the room's name (its id
  when it has none). `DELETE /_synapse/admin/v2/rooms/{id}` with
  `{"block": <choice>, "purge": true}`, then the delete status is followed
  every 2 s for up to 10 minutes; past that the row says the server is still
  deleting it rather than guessing. The dialog states the limit: this removes
  the room from THIS homeserver; members on other servers keep it and its
  history. Every path segment is percent-encoded, `.`/`..` are refused, and a
  delete id other than letters, digits, `-` and `_` is not used. A COMPLETED
  delete marks the room left in the deleting admin's own store
  (`serveradmin::mark_deleted_room_left`, what matrix-sdk does to the room
  info after a leave; the crypto store is not touched):
  the purge removes the room before sync can deliver the forced leave, so
  without it the room stayed listed as joined, even after a restart (seen
  live 2026-09-29). It is not forgotten: that would clear the event cache
  under a timeline that may be open, for a room the server no longer has.
- The "also in another space" note on a row means a Space OTHER than the one
  being closed lists that room; a single room's own Spaces never count. It is
  added to the row's summary (whom closing removes, who stays), never shown
  instead of it.
- `RoomClosureController` (app.roomClosure) is the one flow; `RoomCloseDialog`
  renders it for both. The dialog can always be HIDDEN (a close can take
  many minutes); the controller keeps going and the next open shows where it
  is, or, once, how it ended. A step silent for 15 minutes (longer than every
  backend bound; a close reports after every step and removal) reads "not
  known yet" and the flow moves on. A flow, and the administrator answer,
  are PINNED to the account that started them: add-account resets both
  (`resetForAccountChange`, as Space moderation), and nothing more is sent
  once the client speaks for another account. A DELETE that got no answer
  (a timeout or lost response, not a refused connection) reads "not known:
  check the room before trying again", never "failed"; a 400 says a delete
  may already be running. A delete is confirmed by typing the name or the
  room id; a name with characters nobody can type asks for the id. A Space
  delete's title and text give the number of rooms it purges. Rooms the plan
  could not assess, rooms past its cap (no row at all) and rooms still
  waiting to run also keep the viewer in the Space. A 200 to the DELETE
  without a usable delete id, and a 502/503/504 from a proxy, read "not
  known" (the purge may be running), never "refused"; a delete whose status
  never answered reads "not known", not "still deleting"; a join-rule change
  that timed out reads "may or may not have changed". `serverAdmin` itself
  reads "unknown" for any account other than the one the answer was about,
  whatever reset did or did not run. Space moderation has a 3-minute step
  watchdog ("not known", the rest go on), so a lost answer cannot hold its
  modal dialog for the session. A 401 from the admin
  API says "sign in again"; an administrator answer that could not be obtained (or a question
  that could not be sent) is asked again after 10 minutes, a "not an administrator" answer is kept for the session. Entry points: Space settings > General > "Close or
  delete", and Room Information beside "Leave room". A flow requested while
  one runs is refused visibly, as in Space moderation.
- NOT TESTED live: closing against a real homeserver, the rate-limit
  behaviour of a large close (the SDK retries 429s within the 60 s per-request
  bound), and the admin delete against a real Synapse.

### Space guides, announcement review, access and lifecycle previews

- **Guide.** State `org.lightning_matrix.room_guide`, state key "", on the
  Space: `{welcome, rules, rooms, links}`. Text up to 4000 characters each,
  at most 12 room ids and 8 plain `https` links (no userinfo). Editable by
  whoever the power levels let send that state type (`state_default` unless
  set). The lobby shows it above the room list; a recommended room appears
  only if the reader's lobby already lists it, and joining or knocking is
  always the reader's click. On read the content is treated as hostile: text
  is cut to 4000 characters, invalid rooms and non-https links are dropped
  and the lists cut to 12 and 8; everything renders as plain text and a link
  opens only through `MediaManager::openWebUrl`.
- **Announcement review.** Proposal: state
  `org.lightning_matrix.announcement_proposal`, state key = the author's
  user id (so the server forbids filing one for someone else),
  `{body, target}`. Members can propose only once an administrator sets that
  type's level to 0 ("Enable member proposals", a power-level change written
  without compare-and-swap, like the existing power-level editors). At most
  100 proposals are listed. A proposal whose author can no longer send that
  type is shown as such and is never publishable.
  Review marker: state `org.lightning_matrix.announcement_review`, state key =
  the proposal's event id (an `@` key must equal its sender), holding
  `{status: publishing|published, revision, body, target, reviewer, author,
  event_id}`. Reviewers are whoever may send that type. A reviewer previews
  the exact final text and the destination's current join rule, allow list,
  history visibility and member count; publishing sends an `m.text` from the
  REVIEWER's own account with `org.lightning_matrix.announcement`
  `{space, revision, author, reviewer}`. Publish is refused as stale when the
  proposal revision, the text or the destination's access changed since the
  preview. The transaction id is derived from revision, text, destination and
  reviewer, so a retried publish cannot post twice; a `published` marker
  ends the proposal.
- **Access and role previews** (Space settings) are computed from the room's
  current power levels and join/history rules only. They describe this room
  or Space alone and say that servers enforce access and may hold newer
  state; nothing is applied until the explicit confirm, and a refused change
  leaves the shown state at the server's.
- **Lifecycle review** (leave, close, upgrade dialogs) shows last known
  activity, joined members, parent Spaces and predecessor/successor links
  from the local room list. It states that archiving is local, leaving
  affects only the viewer and closing changes server access. It sends
  nothing.

### Forum view, shared checklists, community events, moderation queue

- **Forum view** (Threads list). Each thread is its root's first line as a
  title, the rest as a preview, and up to five `#tags` read from the root's
  text (not inside a word or URL, never `#alias:server`). Sort (latest
  activity, newest, most replies), filter (all, unread, no replies yet) and a
  tag are view state of this panel only: never stored or sent, and cleared on
  a room change. Tags need no permission beyond posting and nobody can tag
  another member's thread. "All threads" hides nothing. Threads stay ordinary
  `m.thread` threads opened by their real room and root ids (§8).
- **Checklist / event cards.** An `m.room.message` with msgtype
  `org.lightning_matrix.checklist` or `org.lightning_matrix.event`, a plain
  `body` other clients show (the items, or title, zoned time, UTC time, place,
  link), and the data under the msgtype key: checklist `{title, anyone_edits,
  items: [{id, text}]}` (1-100 items, 300 chars, unique ids); event `{title,
  start, end, tz, location, link, cancelled}` (UTC ms, end 0 or within a year,
  IANA zone, `https` link only). Only the sender's `m.replace` edits count.
  Updates are reference relations: `org.lightning_matrix.checklist.update`
  `{op: add|done|undone|remove, item, text}` (an added item's id is its
  event id) and `org.lightning_matrix.rsvp` `{status: yes|maybe|no}`, the
  latest per member. Every reader folds them in (origin_server_ts, event_id)
  order, so concurrent edits converge; a redacted update or root stops
  counting. When the creator turns `anyone_edits` off, other members'
  updates are ignored except from those who may redact others' events. All
  of it is room events: encrypted in an encrypted room and visible only to
  its members. Other clients do not see ticks, added items or RSVPs.
- Times are entered as wall time in a chosen zone; a time skipped by a DST
  change is refused. The card shows the event's zone and the reader's own
  time. RSVP "going" or "maybe" sets a reminder 15 minutes before; when a
  loaded card shows a moved time the reminder moves, and a cancellation or
  "can't go" removes it. "Save to calendar" writes a UTC `.ics` file.
- A visible card re-reads the local event cache every 15 s (updates are
  hidden events); it fetches `/relations` from the server once when shown.
- **Moderation queue** (Room information). Members (joined, invited,
  knocking) covered by a ban rule in a followed policy list, one case per
  member with every matching list and rule as evidence, at most 200. A match
  enforces nothing. "Ban…" opens a confirmation for that one member; on
  confirm Rust re-reads the lists (no longer covered: refused as stale) and
  re-checks the member and the viewer's power with the Space-moderation
  verdict before banning. One action at a time, no bulk path. Decisions
  (open, dismissed, banned) are the moderator's own account data
  `org.lightning_matrix.moderation_cases`: room id, user id, status, time,
  newest 500 kept. Reports sent with "Report" go to the homeserver's admins
  and do not reach this queue.

### SVG images (rasterised on send)

- §6 still holds: nothing RECEIVED is ever decoded as SVG. A received SVG
  image shows only the SENDER's raster thumbnail, with an "SVG" badge; without
  one it is a file card. Clicking saves; the viewer never opens it, and the row
  never falls back to an HTTP URL (which would bypass the media bridge's
  markup refusal). `rooms::media_fetch` refuses a declared SVG with no sender
  thumbnail before making any request. None of that changed.
- **RASTERIZE ON SEND (Rokas, 2026-10-06).** A user may PICK an SVG anywhere
  Lightning uploads a picture: message attachments (composer and thread),
  room, Space and own avatars, banners, chat backgrounds and sticker uploads.
  Lightning converts it LOCALLY to a PNG first and uploads only that PNG
  (`image/png`, with the PNG's own size and dimensions); a recipient never
  receives SVG from Lightning. The converter is `src/media/SvgRaster.h`; the
  job runner is `src/media/SvgRasterJob.h`.
- The file is hostile (it may have come from the web). `screen()` refuses,
  before QtSvg sees it: gzip/SVGZ (never inflated), over 2 MB, over 20000
  elements, over 1000 `<use>`, over 64 deep, external entities or an entity
  budget over 2 M characters, processing instructions, every `<image>` and
  `<feImage>` (QtSvg loads rasters from the local disk), any non-document
  `href`, external `url()` and `@import`. The render uses the SVG 1.2 Tiny
  subset with no animation (Qt 6.7+) and paints straight into a transparent
  QImage.
- It runs in a HELPER PROCESS: the app binary with the hidden
  `--rasterize-svg IN OUT MIN MAX` flag (preflight, exits, never reaches the
  Qt parser). The parent kills it after 10 s; the helper also has a CPU rlimit
  on Unix. Files, not pipes (a Windows GUI binary has no stdout). Up to three
  run at once. It runs under a QGuiApplication on every platform (the offscreen
  plugin on Linux, the native one on Windows and macOS; it never shows a
  window), so SVG text has fonts. Only if that app cannot start (the helper
  crashes) is the conversion retried once with `--no-text`, a core-only app
  where an SVG containing text is refused with a message saying to convert
  text to outlines.
- Size: the declared size (width/height with px, pt, pc, mm, cm, in, em, ex at
  96 dpi, else the viewBox, viewBox-only files included) sets the aspect ratio,
  which is kept to within a pixel. The longest side becomes the declared one
  raised to a floor and lowered to a ceiling, and never above 4096: attachments
  1024..4096, avatar and banner crop sources 1024..2048, chat backgrounds 2560,
  stickers 512..1024. A vector is drawn AT the target size, so a 24x24 icon is
  crisp, not an upscaled raster, and `width="100000"` is clamped.
- Needs the Qt SVG LIBRARY (`LIGHTNING_HAVE_QT_SVG`; packaging passes
  `LIGHTNING_REQUIRE_QT_SVG=ON`). It never needs the qsvg image-format PLUGIN,
  which the AppImage, macOS and Windows builds leave out and then assert
  absent: QSvgRenderer is the library. A build without it reports "This build
  of Lightning can't convert SVG pictures".
- UI: the pickers list `*.svg`. An attachment shows as the converted PNG
  (name, size and type are the PNG's) once ready; a refused one fails with the
  reason and Retry converts again. The crop dialog and the background editor
  say "Converting the SVG to a picture..." while the helper runs.

### Animated avatars and banners (GIF, animated WebP)

User avatars, room and Space avatars, profile banners (MSC4427) and Space
banners (`page.codeberg.everypizza.room.banner`) play when they are a GIF with
two or more frames or an animated WebP.

- **Thumbnails never animate.** Measured on Synapse 1.156: `animated=true`
  (MSC2705) is ignored, a GIF thumbnail comes back as PNG and a WebP one as
  JPEG. So the still thumbnail is always drawn first, and the ORIGINAL is
  fetched to find out (`MediaBridge::avatarAnimationSource`, "motion:" key):
  once per mxc per session, in the heavy lane.
- **What that costs.** The transfer is the whole original: matrix-sdk 0.18
  buffers media whole. Rust drops anything over 8 MiB (the motion-probe size
  class, `mxc_fetch_cap`) before the FFI copy, but after the download. The
  SDK media store keeps the original (`use_cache`, 100 MiB cap), so a
  later session re-reads it from disk, not the network. No verdict is
  persisted by Lightning: that would be a new on-disk record of the avatars a
  user has seen.
- **When it probes.** On hover and in a profile card (any format); otherwise,
  under autoplay "Always", only when the thumbnail is not a JPEG (a JPEG
  thumbnail is a JPEG or WebP source: every photo would be downloaded in full
  for nothing). So an animated WebP avatar plays in lists only once hovered.
- **Policy.** "Animated images" through `MotionPolicy`: Don't play fetches
  nothing extra; Play on hover, and Reduce motion, probe and play only the
  avatar the pointer rests on; a playing avatar holds its frame while
  Lightning is unfocused. The avatar must also be on screen:
  `onScreen`, visible, a window that is not minimised or hidden, and inside
  its nearest Flickable's viewport (checked by the avatar itself, because
  Repeater sites cannot bind `onScreen`). Off on the software scene graph,
  where the shape mask cannot draw.
- **Bounds.** 24 playing avatars plus 4 for hover and the profile card; avatar
  canvas 512 x 512, banner 4 MP, 8 MiB; `cache: false`; the layer is torn down
  (`Loader active: false`) whenever it may not play.
- **Security.** Nothing reaches a decoder before the markup/SVG and A/V byte
  sniff. Files are 0600 in the 0700 scratch directory, wiped on sign-out, and
  read by the app alone.
- **Uploading.** Qt cannot encode an animation, so a crop flattens it. "Keep
  animation" in the crop dialog uploads the original frames uncropped (clients
  centre-crop), with metadata stripped first by a bounded parser that refuses
  anything malformed: GIF comments and every application extension except the
  looping ones (XMP), WebP EXIF and XMP chunks.

### Settings file and settings sync

Settings -> Account -> "Settings file" (Export / Import) and "Sync across your
devices". One allow-listed preference set (`src/settings/SettingsPortable.*`,
keyed by `SettingsManager` property name; each field is `Export`, or `Export`
+ `Sync`) feeds both, through one codec. Nothing outside the list can travel:
no token, key, recovery material, device or hardware id, path, account id,
homeserver URL, window geometry or dismissal flag, and the tests assert it.

- **File.** `{"format":"lightning-settings","version":2,"settings":{...},
  "shortcuts":{id: seq},"customThemes":[...],"activeCustomTheme":n}`. Version 2
  since 2026-10-20 (animated images decoupled from preloading): a version-1
  file whose GIF autoplay is "Never" imports with "Preload videos and audio"
  off (`parseDocument` in `src/settings/SettingsPortable.cpp` carries the v1
  rule). Export
  captures the ACTIVE account's effective values (an account-scoped value with
  its global fallback, as the UI shows it); import writes through the setters,
  so it lands on the active account and the signed-out fallback exactly like a
  click would. Import shows a preview (what changes, what is skipped), applies
  validated values in one pass and puts every earlier one back if a setter
  refuses; an invalid value is REJECTED per key with a reason (never clamped),
  unknown keys and a newer file version are tolerated and reported. Shortcuts
  go through `ShortcutRegistry::setBinding` (conflicts refused, counted).
  Custom themes are added through `CustomThemeStore::importTheme` (identical
  ones are reused).
- **Sync.** Account data `org.lightning_matrix.settings`
  (`{version:1, settings:{key:{v,t}}}`, per-key last-writer-wins, `t` = ms) and
  the account-wide switch `org.lightning_matrix.settings.sync`
  (`{version:1, enabled}`; ABSENT = OFF, it is opt-in). Reads ask the server
  (never the store); a blob write re-reads the switch from the server first
  (`sync_disabled`). Only an explicitly changed setting is ever uploaded (an
  untouched default is not a choice), so later default improvements still
  reach a device that never chose. Local edits are noticed by the properties'
  change signals, debounced 2 s, then read-merge-write. A later server value
  replaces an unsynced local edit only after being REPORTED in Settings; a
  server clock >5 min ahead is clamped; a key a concurrent writer dropped is
  re-asserted; keys this build does not know are carried through every write;
  a newer schema is read-only. First enable: a fresh device adopts the
  account's settings, an empty account takes this device's explicit choices,
  and when both hold different explicit choices nothing moves until the user
  picks "Use my account's settings" or "Upload this device's settings".
  "Turn off and remove" switches it off for every device and empties the blob.
  It reads "removed" only after a read-back finds the blob empty and the switch
  off; until then it stays pending, across a restart too, retries a bounded
  number of times and then says it could not confirm the removal.
- **Never synced (export only):** window state and widths, zoom, smooth
  scrolling, volumes and microphone gain, share size/fps, picture-in-picture,
  video prefetch, tray/start behaviour, AND every setting that widens what
  leaves the app or what is shown outside its protection (strict device trust,
  link previews in encrypted rooms, notification previews, keeping media on
  device): the homeserver can write account data, so it must not be able to
  loosen them. Custom themes and shortcuts are export only (size, layout).
- **Known residual races.** Account data has no compare-and-set. A blob PUT
  that passed its switch check can still land after another device's "Turn off
  and remove"; the writer re-reads the switch after its PUT and empties the blob
  again when it went off, which narrows the window to the gap between that
  re-read and its PUT's effect, it does not close it. If that emptying cannot
  be verified, the stale-write cleanup stays pending and is retried; it never
  claims the blob is gone, never writes the switch (consent is the user's), and
  re-reads the switch before each clear, so a switch now on cancels it instead
  of emptying the account's new upload. An explicit "Turn off and remove" is a
  separate pending/confirmed/failed flow. Likewise two devices writing the blob
  at once can lose one edit; the loser re-asserts it on its next read (a key the
  server holds older than this device last synced is pushed back).
- **Account scoping.** Local values are device-global while the sync state is
  per account. After a restart or an account switch, differences between the
  local values and that account's baseline that were not noticed live are
  absorbed as the baseline (`absorbLocal`), never uploaded: only edits seen
  while running count as the account's.
- **Unusable entries are preserved.** An entry for a known key that this build
  cannot use (invalid value, or a key it does not sync) is reported and carried
  through every write verbatim, so an older build never undoes a newer one's.
  A server timestamp ahead by more than 5 minutes counts as the time it was
  first seen (remembered), not as "now".
- Not live-validated between two real sessions unless stated in the task note.

### Device profiles, and what an import is allowed to change

Named device profiles are local to one computer. A profile captures only
export-only preferences that are not `Sync` fields and not privacy
restrictions (`strictDeviceTrust`, `keepMediaOnDevice`,
`loadPreviewsInEncryptedRooms`, notification previews), so applying one cannot
change a sign-in, token, device id or a privacy allowance. A settings-file
import leaves those privacy keys on the device and lists them as skipped.
"Preview" shows the effective before → after value per setting, marks each row
`this device only` (or `synced to your account` for a settings file), and says
`takes effect after restart` for interface zoom. Conflicting shortcuts and
unknown or unsafe file entries are listed with a reason, never silently
dropped.

### Support bundle review and capability evidence

The troubleshooting export is built in a staging area of the three known
files only (`README.txt`, `lightning-diagnostics.txt`, `lightning-log.txt`).
"Review files…" lists every file with its purpose and size and shows the exact
sanitized text that will be exported; export and sharing remain separate user
actions. The diagnostics file carries a `[capabilities]` section. Each row
states implementation, enablement, platform, server and verification
evidence; a compiled-in feature is never called working from compilation alone,
and a missing server version or advertised feature is `server-blocked` or
`server-unchecked`, not a checkmark.

### Chat backgrounds and surface depth

A picture behind a room's timeline, from one of four places, resolved per room
(`backdrop::resolve`): this account's own picture for the room, the room's
SHARED picture, its Space's shared picture (nearest Space first; a room in two
Spaces inherits from the one being browsed), this account's own default, none.
Settings "Show backgrounds set by others" (default on) and the per-room "Hide
backgrounds others set for this room" remove the two shared levels only.

- **Shared = state.** `org.lightning_matrix.room.background`, state key "",
  schema version 1 (`rust/src/backdrop.rs`): an `mxc://` url only, advisory
  `info`, a dominant `color`, and `presentation` {dim, blur, tint, fit,
  align}, every field clamped on read AND write; `{}` clears. Unknown keys are
  ignored; a version above 1 is reported, never rendered. Set only when the
  SDK's `can_send_state` allows it; other clients ignore the type.
- **Privacy.** State is cleartext to the homeserver even in an encrypted room,
  so the picture is uploaded unencrypted and the editor says so first.
  Personal pictures are Lightning-encoded JPEG/PNG files under
  `<accountRoot>/backgrounds` (removed with the account), served to QML from
  memory via the staged-image store. "Use as my background here" is offered
  only in rooms known to be unencrypted: an encrypted room's picture kept as a
  file would be decrypted media at rest.
- **Personal pictures on the homeserver** (`rust/src/bgsync.rs`, Settings
  "Keep my backgrounds on my homeserver", default on). The every-room picture
  is global account data `org.lightning_matrix.backgrounds`
  (`{version: 1, default: record}`); a room's own picture is room account data
  `org.lightning_matrix.room.background` (`{version: 1, ...record}`); the
  ACCOUNT-WIDE switch is its own global type
  `org.lightning_matrix.backgrounds.settings` (`{version: 1, enabled}`), so no
  picture write can ever carry (and so undo) it. Only an explicit `{}` or a
  version-1 object without `default` / `file` is CLEARED; anything malformed
  is INVALID and changes nothing locally. A record is
  `{file: EncryptedFile, info, color, presentation}` with integer percentages
  only (canonical JSON, as the shared event).
  - Crypto and transport: uploaded with the SDK's attachment encryption
    (`Client::upload_encrypted_file`), downloaded and decrypted through the
    bounded media fetch with no SDK cache, sniffed, re-encoded and kept as the
    same local file as before. The key never leaves Rust: C++ sees a scope,
    the ciphertext's SHA-256 as `id`, and the presentation. Decrypted bytes
    are parked in their OWN map (`mx_rust_personal_background_take`), never
    the timeline media map, whose op ids come from another counter; the
    command lane's overflow cleanup is routed by event type for the same
    reason. Every result rides the command lane, and C++ bounds a write or
    switch answer that never comes. Settings and the notice say the key sits
    in account data, which the homeserver's administrator can read.
  - The switch: off stops every device. Every read carries it and C++ applies
    it before any entry; every upload or presentation write re-reads it from
    the server immediately before its PUT and stops with `sync_disabled`. A
    switch change this device could not send is owed and replayed.
  - Another device's "Remove server copies" never deletes this device's
    pictures, now or later: the switch goes off FIRST, and a device that sees
    it off makes its marks DORMANT (`was`). A dormant mark recognises the same
    picture again (no false conflict) but a cleared copy only drops it, so
    turning sync on again deletes nothing. The removing device says so:
    "Your other devices keep their own copies until you remove them there."
    A removal that did not finish is retried as a removal ("Retry removal"),
    never by turning sync on and off (which would upload first).
  - Reconcile: a local record carries `remote` (the id it mirrors). A server
    copy with another id is downloaded (two at a time, never past the 64-room
    bound, a failed id only again after Retry); a CLEARED one removes a record
    that mirrored it (a live mark only); absent or invalid changes nothing. A
    local-only picture is uploaded only into an empty slot (absent or
    cleared), and that is checked AGAIN on the server after the upload
    (`only_if_empty`; a filled slot answers "changed" and becomes a
    conflict): every device that follows the switch back on migrates at
    once, and the plain upload let each overwrite the last, with each loser
    downloading the winner's picture over its own unasked (live,
    2026-10-07). That check and the PUT are still two requests, so the mark
    such an upload sets is UNCONFIRMED until a read shows the server still
    holds it; a different picture seen on an unconfirmed mark is a conflict,
    never a download over the local one. Before any conflict is shown the
    synced picture is fetched and compared: only IDENTITY (the same bytes as
    this file, or as the file it was re-encoded from) adopts the server's
    copy silently. Alike pixels (every 16 px tile at 512 px within a few
    levels; the local file decoded with its format pinned) are only a hint:
    the card says they look the same and pre-selects "Use the synced one".
    `unconfirmed`, `source` and that hint survive a reload of the store
    (review F2: dropping `unconfirmed` there silently confirmed the mark). Turning sync on again republishes the pictures each device has
    (Settings and the off dialog say so). The notice speaks only while a
    picture still waits for it.
  - Reads ask the SERVER, never the state store first: the store lags this
    device's own writes until sync echoes them (measured live, the switch
    read back "off" 100 ms after this device turned it on), and a stale
    "cleared" would delete the picture just chosen. The start-up full read
    takes rooms from the store (one request per room is too many); C++ asks
    the server again for any room this session wrote, and does not act on a
    read issued before its own write (or switch write) answered. A download
    names the picture it wants (`expected_id`) and is refused as "changed"
    rather than handed the replaced one. A read takes its entries FIRST and
    the switch AFTER them: "Remove server copies" writes the switch off
    before it clears, so a "cleared" a read sees always comes with "off"
    (review N1). Concurrent reads share one switch GET, but only one that
    started after their entries were COMPLETE (review F1: a GET started
    mid-entries can predate a "cleared" a later entry shows). Start-up cost: room change notices wait
    for the start-up full read (one arriving while it is out is read after
    it), and at most 6 single-scope reads are in flight, the rest queued. A
    whole write has a 150 s deadline in Rust, inside C++'s 200 s watchdog.
    Pictures chosen earlier wait for a one-time notice
    (`BackgroundSyncPrompt`: OK, or "Don't keep them on my homeserver", which
    turns the switch off for every device); a picture chosen NEW while sync
    is on uploads at once (the setting is on by default and says so). Against
    a DIFFERENT server picture both are kept as a conflict the user resolves
    in the same prompt.
  - Owed writes: a removal or presentation change the server has not taken
    (including one made while sync was off, for a picture with a live or
    dormant mark) is kept in the store (`pending`), replayed on the next
    start, and the server's old copy is neither downloaded nor followed
    meanwhile. A presentation change names the picture it is for
    (`expected_id`: the mark, the dormant mark, or this device's own upload
    of the SAME file, never an earlier picture's); another picture on the
    server answers "changed" and is followed instead. An owed write for a
    room this account has left is dropped.
  - Sign-out warns separately about pictures not on the homeserver yet and
    about removals it has not taken, then deletes `<root>/backgrounds` under
    the RECORDED and the canonical account root before the empty-directory
    check, so the account directory goes too.
  - Live (2026-10-07, first version, Account 5 on two private instances):
    PASS set on one device and restored on a fresh second one, a change seen
    live, a per-room pick seen live, sign-out deleting every local copy and
    the account directory, sign-in restoring both, and off + remove clearing
    the other device. See the bgsync task note for the later rounds' runs.
- **Pictures.** Shared ones only through `MediaBridge::wideImageSource`; picked
  files are sniffed by magic bytes (SVG refused), scaled to
  2560 px and re-encoded as a first-frame still with nothing of the original file kept (text chunks,
  EXIF, comments). **Animated GIF/WebP (2026-10-14):** an animation within
  8 MiB, 4 MP and 2560 px a side is KEPT (not flattened), its metadata removed
  by `animsniff::stripAnimationMetadata` (the avatar/banner trust model); a
  larger, unparsable, very fast (most frames paced under 50 ms; GIF 0 and 1 cs play at 100 ms like Qt and browsers, so are fine; WebP 0 ms counts as fast; read from the GIF/WebP blocks themselves, using the last graphic-control extension before each image and only the RIFF container), over-300-frame or too-long-to-measure (more frames than the 48-frame decode bound) one stays a first-frame still. This catches very fast pacing, not flashing content: the real protections against photosensitive content are reduced motion and the GIF autoplay setting. A shared picture from another member plays via `MediaBridge::backdropAnimationSource`, which applies the same frame-count and pacing refusal (falling back to the still), and one whose sample was cut short is planned at the worst-case scrim. Stored as `.gif`/`.webp`.
  It plays only when Animated images is "Play automatically", reduced motion is off and the
  backdrop is not blurred (hover has no target on a whole pane); otherwise the
  still shows. Personal pictures play from a scratch file written from the
  staged bytes (`MediaBridge::stagedAnimationSource`), shared ones from the
  bytes the still already fetched (`wideAnimationSource`). The scrim is planned
  over up to 8 frames stepped with read() (GIF/WebP handlers cannot jumpToImage), decoding at most 48 frames / 96 MP / 150 ms (`backdrop::measureFrames`), so the 4.5:1 floor
  holds for the worst of them, not only the first.
- **Readability.** The scrim is the theme ground moved away from the ink
  (+8 L* light, -6 L* dark) at an opacity never below the floor at which
  textPrimary, textSecondary and textMuted all keep 4.5:1 over the picture's
  own MEASURED pixels (a 48 px decode; the worst 1% of samples are specks and
  are allowed to fail; the worst case, pure white and black, until measured).
  `dim` only adds. A fixed 50% scrim fails on all eleven presets (1.2-1.6:1),
  which ChatBackdropTest asserts. Blur is off on a software renderer.
- **Depth.** Settings -> Appearance -> Depth gives background, room list and
  rail a two-stop vertical gradient moved 4 L* AWAY from the ink, so text
  contrast only rises; every readability check passes at the worst stop on all
  eleven presets (ChatBackdropTest). Custom themes may also carry gradients
  for surface roles (`gradients` in the theme JSON, additive, sanitised like
  colours) and are graded at their worst stop
  (`CustomThemeStore::auditWithGradients`).
- **NOT TESTED live** (2026-10-06): two Lightning accounts seeing one shared
  background, Element ignoring the state event, Windows/macOS rendering.

### Activity status: game and music (Labs)

Discord's activity status, reduced to the one line Matrix presence carries
(`status_msg`); no rich-presence MSC is merged (MSC4320/MSC4544 are open), so
there is no album art, progress, or "Listen Along". Both are Labs features,
OFF by default, active only while "Share my online status" is on, a session is
live, and the server answers presence. Research and design: vault note
`Tasks/2026-10-20-musicact.md`; the game: `Tasks/2026-10-17-gameact.md`.

- **One line, Discord's order:** a status the user set > a detected game >
  music (`PresenceManager::effectiveStatusText`). An overlay behind the user's
  status changes nothing on the wire and costs no PUT. The user's own status is
  never overwritten or persisted by an overlay.
- **Wording:** "Playing <game>" and "Listening to <song> by <artist>"
  ("Listening to <song>" without one), in the SENDER's app language (Matrix
  cannot localise a status per reader); the music line is recomposed on a
  language change.
- **Music detection is local and Spotify-only:** Linux through the desktop
  client's MPRIS name `org.mpris.MediaPlayer2.spotify` (no other player; no
  D-Bus activation; Flatpak needs the matching `--talk-name`), Windows through
  the Spotify window's "Artist - Title" caption (GSMTC needs a WinRT header the
  MinGW toolchain lacks). macOS and the Snap: none. Playback on another device
  is never seen. A Spotify Private Session is NOT detected and is said so in
  Settings.
- **Privacy:** only the title and the artist(s) (at most 10) leave the
  machine; the album is a local preview only; no album art is fetched. Bidi
  controls and invisible format characters are dropped (ZWJ, ZWNJ and flag
  tags kept).
- **Rate (rc_presence is per user, burst 1):** a new song is adopted after
  3 s unchanged (skipping through publishes none), a pause or stop clears
  after a 10 s grace, and either rides the next jittered 25 s keep-alive, so
  music adds no PUT of its own. Turning the feature off publishes once.
- **Withdrawal:** sign-out, account switch and quit take the game and music
  lines back TOGETHER in one PUT (`withdrawActivityLine`). The wait ends only
  when every own-presence PUT in flight has been answered and no rate-limit
  refusal since the withdrawal is left unretried (answers are not tagged, so
  any 429 since then counts as possibly the farewell's); one retry on the
  server's `retry_after` if it fits the budget. Budgets: sign-out 11 s (one
  retry after rc_presence's ~10 s fits), quit 3 s (the window is closing, so a
  retry usually does NOT fit: quitting just after a status change can leave the
  last line). The account switch does not wait at all, and restores the line
  only if its own call withdrew it (never a sign-out's). After a crash or a
  forced close the last line stays until that account next publishes from
  Lightning. A revoked session cannot send and is left alone.
- **Tests:** `game-activity`, `music-activity` (MPRIS against a fake Spotify
  on a private dbus-daemon), `presence-manager`. Live behaviour is NOT TESTED.

### Audio album art and the composer's default mode (0.10.3)

- Settings > Sound & video > Media playback > "Album art" is a three-way choice
  (`media/albumArtStyle`): Compact (40 px tile), Card (default, below) and
  Large (a square up to 240 px above the controls, the 0.10.0 look). An unset
  key reads the old boolean `media/largeAlbumArt`: false is Compact, true or
  unset is Card. Large, like Card, needs a cover and a card at least 280 px
  wide; otherwise the compact tile is used. Same tile object in all three.

- An audio-file row with a cover is ONE composed card: a 96 px (scaled) square
  tile on the left, as tall as the control block, with the title, artist/
  duration line and scrubber at its top and the play, speed, volume and save
  controls at its foot. It is on when "Large album art" is on (Settings >
  Sound & video > Media playback, `media/largeAlbumArt`, default ON again from
  this change: 0.10.3 shipped it off because the old layout was a 240 px square
  above the controls; the user's own choice, either way, persists) and the
  card is at least 280 px wide; narrower cards, the setting off, or no cover
  keep the compact 40 px tile beside the play button. The tile is the SAME
  object in both layouts (the grid re-places the same children), so the
  per-row object count does not change. The picture fades in over the already
  reserved tile (not with reduced motion) and the tile never moves; its
  hairline warms to the accent while the clip plays. A cover the EVENT
  declares (`thumbAvailable`) reserves the big tile from the first frame; a
  file's own embedded art is only known after a first play (RAM-only clip
  info), so that row grows once then and never again (reserving the tile on
  every audio row was rejected). The scrubber does not change width on play.
  The docked player strip is unchanged.
- Clicking the cover, or Enter/Space on it with focus ("View cover art"), opens
  the existing image viewer (`ImageViewerOverlay.openArtwork`) on that one
  picture, titled with the file name: zoom and Esc as for images, no paging, no
  Save. The source is MediaBridge's RAM-only image URL, never the homeserver's.
  The click is an exclusive WithinBounds tap: it does not select the message,
  play, pause or seek, and the clip keeps playing under the viewer. Without a
  cover the tile is inert. The docked strip's and the popped-out player's
  small cover are navigation links to the message and do not open the viewer.
  The room's Media > Audio tab lists files with an icon, not art.
- Markdown is the composer's default mode. Because the store cannot tell a
  chosen `composer/mode=rich` from a stale one, every profile is moved to
  Markdown once (`composer/markdownDefaultMigrated`); a rich-text choice made
  afterwards persists.

### Composer and navigation decisions from the 0.10.3 QA round

- Escape never closes the open room, from the message box or anywhere else in
  it (reversing GitHub #27 at Rokas's decision, as Element and Discord behave).
  It keeps its other jobs: completion popups, reply and edit, other popups, the
  find bar and panels, selection. With no room open, a Space overview still
  returns to Home.
- Sending from the message box, a rich document, a posting command or
  attachments returns the timeline to the newest
  (`MessageComposer::ownMessageSent`), however far up the reader was. An edit
  does not. GIFs and stickers do not pass through the composer and do not yet.
- Switching from Markdown to rich text keeps the draft's lines as CommonMark
  hard breaks, and so does opening a message for edit in rich mode
  (`RichComposition::loadMarkdownLines`). Rich to Markdown shows the mirror
  without Qt's 80-column folds (`markdownForPlainBox`), and a return with the
  box untouched keeps the document.
- No load of user text into the rich document may lose any of it: text Qt's
  reader would drop (`use <foo> now`, `a<br>b`, comments) or compose() could
  not send (images, rules, tables, task marks, nested lists, a list not
  starting at 1) opens as the literal text, so the reader sees it before
  sending. Known limits: a restored rich draft still loads with soft breaks, so
  a multi-line one flattens; a typed `>foo` in such a draft comes back as a
  quote with its words intact, and `_x_`, `*x*` or an indented line typed there
  may come back formatted; the comparison ignores markup characters themselves.
  LOW: `|` lines do not join in the plain box.
- Editing a rich-mode send seeds the box with markdown only when the message is
  entirely bold, italic, strike, inline code and http(s) links, with text that
  needs no escaping, and only when the seed reads back as exactly those runs.
  Anything else (mentions, emoji, lists, tables, spoilers, sub) opens the plain
  body as before, and its formatting is lost if the text is changed. Known
  limit. A save with the box unchanged sends nothing, whichever editor.
- The height button floats in the editor's top-right corner, multi-line or
  expanded only. Both editors keep its width clear at all times.
  A send returns an expanded box to normal size.
- Returning to rich text with the markdown box untouched keeps the document.

### Message keyboard navigation (PR #50)

- The timeline has a keyboard selection, separate from the per-row focus Tab
  and the arrows give. Defaults are bare keys dispatched by the focused
  timeline only (`MessageSelectionContext`): K older, J newer, U / D half a
  page, R reply; Ctrl+Shift+Space selects the latest (through the timeline's
  jump-to-latest bookkeeping) and Ctrl+Shift+W resumes the selection.
  Ctrl+L focuses the composer and ends the selection (same-visit Resume is
  still available); a Vim Normal-mode composer keeps that mode. Bare keys can
  shadow no
  global or composer binding; Tab, F6, Return, arrows, Backspace, Escape and
  Space are refused for these actions. Full text and rationale:
  `docs/message-keyboard-navigation.md`.
- **Disable cursor blinking** (Settings > Appearance): `ui/disableCursorBlink`,
  device-global, export-only (never synced), applied through
  `QStyleHints::setCursorFlashTime(0)`.
- **Always show scrollbars** (Settings > Appearance > Motion and time):
  `ui/alwaysShowScrollbars`, off by default, per account on this device and
  export-only (never synced), like smooth scrolling. Read through `AppTheme.alwaysShowScrollbars`
  by `AppScrollBar`: the handle stays visible at hover width whenever the view
  overflows, instead of fading out; `thin` bars stay thin, and a view whose
  content fits still shows nothing.
- NOT TESTED: a screen reader announcing the selection. The selection is a
  drawn outline on a timeline that keeps keyboard focus, so assistive
  technology is not told which message is selected (open item).

### Returning to a conversation, and the selection it remembers (2026-10-25)

- **When returning to a conversation** (Settings > Appearance > Timeline,
  `ui/conversationReturnMode`, account-scoped, synced): 0 Previous position
  (default, unchanged behaviour: the saved anchor, or the live edge when the
  reader left following it), 1 Latest messages, 2 Selected message when
  available. `PaginationController::restoreConversation(room, mode)`; mode 2
  lands on the saved selection only while it is active and was on screen when
  the reader left the room (`PaginationController::setSelectionOnScreen`
  discards an offscreen selection), through the same bounded Restore walk,
  centred unless the selection IS the saved anchor (then the anchor's offset).
  An ended or unreachable selection falls back to the previous position,
  including latest when the saved position is following latest. An explicit target (link, notification, search hit, reply jump)
  still wins: those are Reply navigations and the passive restore is dropped
  once the reader or a newer jump owns the view.
- An active keyboard selection is kept per room (`saveSelection` /
  `savedSelection`) apart from the viewport anchor. Focusing the composer
  explicitly (shortcut, click or focus traversal), sending, Escape, jumping
  to latest or scrolling the selection out of view ends the selection, clears
  its saved id and removes its outline. Scrolling back to the live edge also
  ends it. Ctrl+L, Escape and ordinary timeline clicks may keep a separate
  same-visit Resume target; that target is never saved for room return. An
  active selection remains outlined even if focus moves to another control.
  Returning restores the active selection without taking focus; automatic
  composer focus on entry is not an explicit selection-ending action.
  **Show the message selection outline when returning**
  (`ui/showSelectionOnReturn`, default off) controls whether the returned
  selection is immediately outlined or only available through Resume.
  Selections are memory-only event ids. They and the scroll anchors are keyed
  by (account user id, room id), bounded at 64 entries overall: two accounts
  sharing a room never see each other's place, and A -> B -> A finds A's
  places again. They survive the local detach of a switch and are forgotten
  for one account on its real sign-out or removal
  (`PaginationController::forgetAccount`). A removed selected event is dropped,
  not replaced by another event; passive idle trimming may retain a pending
  selection until its row loads again.
- Not done: "do not move when the selection is already inside the restored
  viewport" (mode 2 centres the selection); thread-panel selections are not
  remembered. Live: NOT TESTED at the time of writing.

### Video player failures and visibility (2026-10-25)

- A failed thumbnail never blocks Play: the poster (`thumb:`) and the
  playable file (`full:`) fail separately, the cover's Play always opens the
  player, and a secondary "Retry preview" button retries the poster.
- A fetch that completes after the reader scrolled the row away gives a ready,
  paused card; it never starts sound off screen. The expanded view owns
  playback while it is open: the row under it leaving the screen does not
  pause it, and closing the view over an off-screen row pauses.
- Failure vocabulary (`VideoPlayerCard.failureReason`): network (Retry),
  unavailable (not_found/rejected: no Retry), too_large (Download), format (a
  player error on the local file: no Retry, Download), audio (the play gate),
  noPicture (playing with no frame delivered for the card's grace period: no
  Retry, Download, sound keeps playing), and the generic message with Retry
  for anything else, including the bridge's transient `unavailable` dispatch
  refusal. No Qt error string is shown.
- The seek track shows the time under the pointer (no frame decode), and every
  media clock reads h:mm:ss from an hour on (`AppTheme.clockText`).
- The card names its wait (`VideoPlayerCard.loadPhase`): Downloading (the
  bridge is still fetching the whole file), Preparing (the player is opening
  the local copy), Buffering (StalledMedia mid-playback). No byte count
  exists, so all are indeterminate; BufferingMedia is not a wait.
- Audio-track and subtitle menus appear only when the container offers more
  than one audio track or any subtitle track (Qt's `audioTracks` /
  `subtitleTracks`); subtitles have Off; labels use the container's language
  and title. Nothing is fetched for them and the Matrix caption is separate.
- NOT changed, deliberately: the compact preset does not shrink audio album
  art (M-F05). The preset contract keeps media choices out of the preset, so
  "Large album art" stays the user's own switch in both presets. Late poster
  dimensions (M-F04) are compensated by the timeline's existing anchor
  machinery; no media delegate writes contentY.

### Timeline avatars, reactions, read receipts and large emoji

- Settings › Chat › Timeline: `timelineAvatars`, `timelineReactions` and
  `timelineReadReceipts`, each Show (0, default) / On hover (1) / Hide (2), and
  `largeEmoji` (on by default). Per account, like the other timeline choices
  (`appearanceValue`), exported and synced (`SettingsSchemaTable.inc`). A
  stored mode outside 0-2 reads as Show.
- They apply wherever `MessageDelegate` renders: the room timeline, the thread
  panel and the jump-to-message context view. The room list, the call event
  rows and the thread summary card are not timeline message chrome and keep
  their avatars.
- Hide does not build the part (`Loader.active: false`). Hidden avatars
  collapse the avatar gutter to the 8px compact gutter in Classic and Bubbles
  (the continuation-row hover timestamp, which lives in that gutter, goes with
  it); Small avatars loses the 20px header avatar; Compact has none. The sender
  name always stays. Hidden receipts also drop the own-bubble receipt band.
- On hover builds the part as Show does and only drives its opacity, so
  hovering builds nothing and the row height never changes. It is revealed
  while the pointer is anywhere in the row (one `HoverHandler`, disabled when
  no part is On hover and while the timeline suspends row hover during a
  scroll), the row is keyboard-selected, its actions are pinned, or its menu
  is open.
- Hiding read receipts is display only; whether this account SENDS them is
  the Privacy setting `readReceiptMode`.
- Large emoji off renders an emoji-only message at the body size.

### Decision register, knowledge pages, reader mode and media bookmarks (2026-11-28)

- Room knowledge (`app.roomKnowledge`, `room-knowledge.json` under the
  account's recorded root) stores ids, annotations and revision history only;
  it never copies a source message's text. Every decision and page entry keeps
  a matrix.to link to its source event, and `sourceState()` reports whether the
  loaded timeline has that event, whether it was edited, and whether it is
  redacted (an event not in the cache is reported as not known, not deleted).
- A decision has a source event, owner, decision date and optional superseded
  event. Editing appends a revision (at most 20 per record). It stays private
  until Publish, which sends one plain-text `m.room.message` fallback
  (Decision/Owner/Date/Source lines) through the normal text send; it is never
  re-sent or edited automatically.
- A knowledge page is local-only until the user declares it ready for sharing;
  that declaration is stored and shown, but no page is synchronised or sent.
  Copied page text carries the same matrix.to source links.
- Reader mode (Ctrl+Alt+R, or the room menu) renders the loaded rows in
  message order with the current edit text; spoilers keep the delegate's
  `spoiler:toggle` link, links go through the app's link handlers, width and
  line height are adjustable, and the overlay never changes the timeline
  position, so closing returns to the same anchor.
- Media timestamp bookmarks (`app.playback`) are private per account in
  `media-bookmarks.json`: room/event ids, position, time and a short local
  label only. Positions clamp to the clip duration, the store is bounded (200
  total, 50 per event), a redacted or deleted clip forgets its bookmarks, and
  sign-out deletes the file.

### Extracting text from an image (Local AI OCR, 2026-12-01)

- The image viewer offers Extract text only after it has rendered the image
  it is showing, addressed by that entry's source identity, event id and the
  current room. A covered spoiler, hidden media, collapsed embed or a source
  that has not loaded refuses the action; the request passes `revealed: true`
  only because the viewer itself shows the revealed image.
- The result is the generic Local AI block under that event. The viewer shows
  where it went and can copy the text; it keeps no second OCR cache, and the
  source image and its message are unchanged.
- OCR text is transient plain text: it never enters the local search index or
  logs, and Copy/Discard act on the in-memory result only.

## Performance budgets

Budgets are deterministic gates unless a measured baseline is given; a
wall-clock number from one machine is never a threshold.

- Image send preparation, image edits and media saves do no file or pixel
  work on the GUI thread above 1 MiB of input or 1 MP of edit
  (`stalltrace::noteGuiWork` categories `image-send-prep`, `image-edit`,
  `media-save`). Gates: `AttachmentQueueTest`
  `aLargePhotoIsStrippedOffTheGuiThreadAndKeepsTheTrayOrder`,
  `aLargePastedPngAndALargeAnimatedGifAreReadOffTheGuiThread`,
  `aLargeImageEditRendersOffTheGuiThread`; `ThreadControllerTest`
  `aLargeThreadPhotoIsStrippedOffTheGuiThreadEvenAfterTheThreadCloses`;
  `MediaBridgeTest` `aSaveThatRunsOutOfSpaceFailsOnceAndLeavesNothing`.
- Playable-file writes hold at most 64 MiB pending in total
  (`MediaBridge::kPlayablePendingBudget`). Gate: `MediaBridgeTest`
  `playableWritesStayInsideTheirPendingBudget`.
- A portal capability probe never blocks its caller. Gate: `CameraPortalTest`
  `aCapabilityProbeNeverBlocksTheCaller`.
- Baseline, cold start (runner build `e4880fce`, `--backend=mock`, empty
  profile, offscreen, i9-10900K, 2026-11-24): one start-up GUI stall of
  2243-2294 ms, unattributed (5 runs); RSS 195-197 MB at 15 s, flat at 45 s;
  idle 1 wakeup/s with tracing off (3 runs). `LIGHTNING_GUI_STALL_TRACE=<ms>`
  is the harness; it adds about 60 wakeups/s itself, so measure idle power
  with it unset.

- At the 4096-image local hiding limit, existing hides stay in effect.
  Showing one image frees one slot for a new hide. This supersedes oldest-first eviction.
- Create folder archive reviews a local snapshot before staging a ZIP in the
  attachment tray. Review is bounded to 256 entries, eight directory levels and
  16 MiB of file data. Hidden and sensitive names, links, special files and
  unreadable entries are excluded. The final ZIP must fit the known upload limit.
- Photo metadata inspection reports EXIF GPS, date/time, camera make/model
  and orientation tags from the source and prepared copy. Unknown covers
  unrecognized or undetected fields. A matching send policy uses that copy.
- Cancelling a queued playable write releases its byte buffer before the
  writer thread drains. The last visible poster owner can drop its decode
  request while an explicit Play continues.

### Screen share diagnostics

`--call-media-status` lists requested settings and installed encoder/GL
factories. Runtime selection is deferred until sharing. Stream info reports
the encoder and scaling path in use and whether an encoded frame was observed.

A portal screen share targets the granted remote and its 64-bit
`pipewire-serial` when supplied. If that delivers no frame within about 3 s,
the share restarts once on the granted node ID (`screen share path=` logs which
one won). Legacy grants use their node ID. A closed portal session ends
the share and requires a fresh selection.

The sharer's own tile names the source the picker handed over and says whether
the share carries sound, next to the live preview; that label does not
auto-hide. The portal owns its picker and reports no source name, so that lane
keeps the generic label and relies on the preview.

A pending desktop camera or screen request can be cancelled from its call
control. A retry starts a fresh request. Only an explicit access-denied error
directs the user to privacy settings.

A chosen microphone follows the system default while it is missing, unless
"Use only this microphone for this session" is set: then the call sends nothing
until that exact device id returns, and a same-name device is never used.

A voice message uses the default input selected at the start of that take.
Losing that input's device id interrupts and discards the take. Starting another
take resolves the current default. Samples are not checked.

### Local app lock

Settings → Privacy & security → App lock stores one OpenSSL scrypt verifier
string (`scrypt$1$<log2N>$<r>$<p>$<salt>$<hash>`, N=2^17, r=8, p=1, 256 MiB
maxmem, 32-byte `RAND_bytes` salt and 32-byte output) in the device settings
file. The passcode itself is never stored, exported by settings sync, or
written to logs; only the verifier may be read and malformed verifiers never
unlock. The passcode is 6–128 arbitrary characters, NFC-normalised before
hashing; every derivation runs on the global thread pool. Five failed
verifications start an exponential back-off (30 s, 60 s, 120 s… capped at 15
minutes), persisted across restarts; a successful verification clears it.
`lockNow()` never clears the counter.

Enabling the lock locks on the next start, after the chosen idle time (0, 1,
5, 15, 30 or 60 minutes; any other value falls back to 5) and, with
`lockWhenHidden`, when the main window is hidden or minimised. The lock screen
covers the window, closes transient popups (draft-bearing dialogs are hidden
and reopened), gives the passcode field the focus and gates every window
shortcut except call mute/leave, lock and quit. While locked, message and
generic desktop notifications are still delivered but always use the Private
preview: no sender, room, body or avatar, and no inline-reply or mark-read
action. A notification click raises the window on the lock screen and the
target is applied only after a successful unlock. MPRIS metadata is Private
and refreshed on both edges; the tray label is `Lightning` and its menu offers
only `Unlock Lightning…` and `Quit`; the unread count is not treated as
content and stays. Voice, audio and video playback pause on the locked edge
and are not resumed automatically. A lock may clear the system clipboard only
when its current content hashes to something Lightning put there, and only
while `clearClipboard` is on. Picture-in-picture is hidden.

The lock is not disk encryption. The account store, media caches and database
stay readable to anything that can read the user's files. A forgotten
passcode cannot be recovered: the lock screen shows only the account count and
requires the user to type the localised word `SIGN OUT` before a reset. The
reset signs out every account on this device and removes their local stores;
it reports a partial removal honestly and keeps the lock material when it
cannot finish. The warning must never be presented as recovering the
passcode or preserving the local encryption identity.

### Local AI (Labs)

Local AI is experimental and off by default. Every capability runs
manually, on one user-chosen item, in a separate `lightning-ai-<engine>`
runtime process over a binary-framed stdio protocol; the GUI links no
inference engine. Results are transient plain text beside the unchanged
original, labelled with engine and model. Inference makes no network
request and inherits a minimal environment; that emptiness is not a
sandbox claim — the subprocess boundary is crash and lifetime isolation,
runtime stderr is drained and discarded, and no input or result is
written to disk, settings, caches or the search index. Models are never
bundled: the Labs page downloads a catalog entry only on an explicit
click (pinned URL, size and SHA-256, HTTPS to the entry's listed hosts
only) or imports a local file, which is copied into the model store,
hashed, and probed by the runtime process before it counts as installed.
With the master switch or a capability off, no runtime is spawned and no
model is opened.

Installed layout. `AiEngineRegistry` searches, first hit per engine:
`$LIGHTNING_AI_RUNTIME_DIR`, `<appDir>/ai-runtimes` (dev builds),
`<appDir>/../libexec/lightning`, then `<appDir>` itself. That covers the
Nix/FHS prefix (`<prefix>/bin` -> `<prefix>/libexec/lightning`), Flatpak
(`/app/bin` -> `/app/libexec/lightning`), AppImage
(`$APPDIR/usr/bin` -> `$APPDIR/usr/libexec/lightning`), Windows next to
the binary, and a macOS bundle's own `Contents/MacOS`. Gating is per
engine at configure time (`LIGHTNING_AI_WHISPER/TESSERACT/BERGAMOT/LLAMA`
= AUTO|ON|OFF); the configure log prints `Local AI runtimes:
whisper=... tesseract=... bergamot=... llama=...`.

`--ai-status` is the package-inspection flag: no accounts, QML, settings,
models or network. It hello-probes each found runtime and prints, in
fixed order for whisper, tesseract, bergamot, llama,
`engine=<id> installed=yes path-found=yes version=<v> capabilities=<ids>`
for a runtime whose hello identity matches its filename, otherwise
`engine=<id> installed=no path-found=yes|no`, then
`local-ai compiled-in: yes|no`, and exits 0. Versions are sanitised to a
safe token; no path, model data or credential can appear. A renamed,
foreign or hung runtime reads as not installed — presence in this output
is never inference evidence, and a model-dependent test skip is never
counted as a successful transcription, OCR or translation. Package
validators judge the transcript through `ai_status_check` in
`packaging-ci/scripts/lib.sh`: `required` dies on a missing capability,
`warn` records it during a declared incomplete lane, `off` accepts a
build with Local AI compiled out.

Lanes. The Nix package requires whisper, tesseract and llama on Linux
and Bergamot on Linux x86_64 (`nix/package.nix`); on every other target
Bergamot is explicitly OFF, not an AUTO pass, because its derivation is
Linux-x86_64 only. Every other format ships no runtime yet: Flatpak
(PKG-AI-04/05), AppImage/deb/rpm (PKG-AI-06/07), Windows (PKG-AI-08/09),
macOS (PKG-AI-10/11, Bergamot excluded) and Snap (PKG-AI-13/14) run the
validator in `warn` mode until their lane lands, then promote to
`required` with the engine list in `lib.sh`. Bergamot is expected only in
the Flatpak set because its pinned prefix builds on Linux x86_64 only and
no PKG-AI card stages it in AppImage/deb/rpm (Windows/macOS/Snap likewise
excluded) — do not add it to another lane's expected set without a card.
Until a person runs a real
model through each installed package, every capability on every lane is
LIVE: NOT TESTED.

### Local AI transcription

- Transcription is manual and local. The result block renders under the
  original message; the message body, media, reactions and edit state are never
  rewritten. Text, OCR and translation results never expose transcript
  segments.
- A segment row belongs to its originating voice/audio event. Activating it
  switches `app.voicePlayback` to that event and applies the segment offset in
  the same play request; it never seeks whichever clip happened to be playing.
- Editing or replacing the source marks the transcript failed with
  `source_changed`; redacting it removes the transcript and its segment rows.
  A source without a media key cannot start or redirect playback.
- The UI contract does not establish engine accuracy, inference time or peak
  memory; those require the real-engine evidence on the authorized test host.

### Local AI translation

- Translation is manual and local. The result bar names the resolved source
  and target languages, the device and the inaccuracy caveat only for a
  completed result; it never reports a translation from an empty catalog or
  a missing engine.
- Source and target pickers offer only installed language pairs (direct, or
  pivoting through English when both halves are installed) and rerun the job
  in the same pane and thread view, so the originating pane keeps its source.
  Changing the pair keeps the picker instance and its focus.
- "Show original only" hides the translation text alone; the original
  message, its media and its edit state are never changed or hidden. An
  Arabic-script target (`ar`, `he`, `fa`, `ur`) lays the result out
  right-to-left even when the translated text itself is Latin script.
- Editing or replacing the source fails the result with `source_changed`
  and withdraws that claim; redacting it removes the result. The default
  target setting (`localAi/translation/target`) is device-local: the Labs
  choice is "Interface language" or an installed target language, and with
  no model installed the card says so instead of offering a choice.
### Collaborative documents: replay limits and measured bounds

- Budgets (pinned by `document_default_limits_match_the_reviewed_budgets`):
  64 KiB rendered UTF-8, 4 MiB total accepted encoded changes, 20,000 changes,
  512 actors, 256 heads, 256 unresolved changes and 1 MiB unresolved bytes;
  helper frames are capped at 16 KiB headers and 64 KiB payloads. Exceeding a
  budget is a finite `limit_*` refusal with the prior state unchanged, never
  truncation labelled complete. Limits are never inferred from input byte
  size alone.
- Asserted bounds observed on the Linux CI runner (GitLab
  `saas-linux-2xlarge-amd64`, Rust backend tree, focused pipeline
  3191510220 on 2026-12-13): a 64 KiB rendered ingest
  and the full 512-actor budget (init actor plus 511 ingested) each
  completed within the asserted 10 s bound; 12 repeated
  helper admit/exchange/terminate cycles (echo, over-memory and hanging
  fixtures) left no helper process alive and parent `VmRSS` growth within
  the asserted 16 MiB of the post-warmup baseline; a hanging helper exchange
  run on an offloaded thread returned at its asserted 800 ms deadline with
  the helper reaped and its pid dead. That is bounded cancellation in the
  configuration production uses (`DocumentWorker` is owned by the Rust
  coordinator's background thread, `rust/src/document/worker.rs`), not a
  measured GUI-thread property of the guard. These figures are asserted
  bounds passed on that runner, not distributions. Helper CPU time and
  helper peak RSS were not measured in this card; guard CPU/memory
  enforcement evidence is `document-worker-linux-limits` (pj-doc-21). Gates:
  `document-worker` (`frameCapsAcceptAtTheCapAndRefuseOneByteOver`,
  `repeatedCyclesLeaveNoHelperAndNoParentGrowth`,
  `hangingHelperExchangeReturnsAtDeadlineAndIsReaped`), the Rust tests
  `document_rendered_text_at_cap_accepted_over_cap_rejected_unchanged`,
  `document_actors_at_cap_accepted_next_actor_rejected_unchanged`,
  `document_heads_at_cap_accepted_next_head_rejected_unchanged`,
  `document_pending_at_cap_accepted_next_unresolved_rejected_then_drains`,
  `document_pending_bytes_rejected_before_the_count_cap`,
  `document_change_count_at_reduced_cap_accepted_next_rejected_unchanged`,
  `document_total_change_bytes_at_cap_accepted_next_change_rejected_unchanged`,
  `document_hostile_garbage_changes_are_rejected_without_state_change` and
  `document_dependency_heavy_change_waits_for_every_head`. The 20,000-change
  and 4 MiB totals are exercised exactly at reduced caps through the same
  checks; their default values are pinned, not re-ingested at full size.
- Windows and macOS helper guards: NOT RUN (pj-doc-22/23 parked for the
  platform lanes). No unchecked helper runs on those platforms; the document
  feature must not be advertised there until a guard lane qualifies it.

### Collaborative documents: native editor contract and verified scope

- Scope: plain text only, explicit creation only. Entry is the room overflow
  (`Documents…`, `New document…`); there is no permanent rail or toolbar entry.
  A document belongs to one room; its identity is the server event ID of its
  creation event. Creation needs a server acknowledgement before editing
  (`creating` until the root event ID arrives); a title is at most 120 scalar
  values and is immutable in v1. Offline, no shared document is claimed to
  exist.
- Status is queue truth, not local optimism: `Saving…`, `Saved on this
  device` (SDK queue accepted, not yet server-shared), `Shared` (only on the
  SDK sent confirmation), `Offline` (device queue states while the app is
  disconnected), `Incomplete` for a failed batch, and `Unavailable` for
  blocked/unsupported/loading-root states. Failed queue writes leave edits
  visibly unsaved in memory and never re-queue silently. Closing with
  memory-only edits requires an explicit Keep editing / Save and close /
  Discard changes choice; there is no hidden plaintext rescue file, settings
  entry or clipboard write. Typing and paste enter as one UTF-16 span; local
  batches flush after 300 ms idle or 2 s maximum.
- Remote patches never echo as local edits and preserve the user's selection
  and focus; during IME composition remote updates are buffered and rebased,
  and ending composition after permission loss inserts nothing. Undo is
  disabled for shared mutations (Ctrl+Z/Ctrl+Shift+Z/Ctrl+Y are swallowed, and
  the editor says so): there is no granular undo of another user's edit.
  Recovery is a named version restore instead.
- Versions: a label is at most 80 scalar values, heads at most 256 and must
  resolve in this document; sender and server timestamp are provenance.
  Viewing a version never mutates the current text. Restore is a new edit
  behind a preview showing current and saved text; if heads change while the
  preview is open it goes stale, refreshes, and must be confirmed again.
  Cancel changes nothing. Restore never rewinds or replaces CRDT history.
- Permissions are room-level only (no per-document access list): current
  membership and send power decide editing, re-checked before queue
  admission, with server denial authoritative. Losing permission blocks new
  submissions and makes the editor read-only without dropping or rerouting
  pending work through another account; leaving the room clears the captured
  scope. Helper missing, unsupported or unadmitted renders the editor
  read-only `Unavailable` with the build-availability explanation. No helper
  process is spawned before the first document exchange, and no document text
  work runs while no document is open.
- Redaction: a redacted root removes the document entry and clears its
  text/version views; a redacted required change makes history incomplete
  and read-only rather than reconstructing from a cached snapshot. Neither
  case can erase copies already read or exported by other devices — no
  erasure guarantee is made or implied.
- Privacy: this feature adds no plaintext document file, settings value,
  search index or clipboard write and logs no document text (fixed category
  strings only). The SDK send queue/event cache remain the persistence
  owner. Screenshots for evidence use synthetic editor content only.
- Verified scope (automated, this card): `document-editor-qml` (create
  gating and signal, typing spans, remote patch without echo, selection and
  focus preservation, IME commit/cancel/permission-loss, undo blocked,
  version list/save, restore preview/stale-refresh/cancel/confirm, helper
  missing, permission loss on overflow and sheet, unsaved-close choices,
  save-and-close flush failure, narrow/large-text/RTL bounds),
  `document-controller` (creating→shared gating, queued=saved-locally vs
  sent=shared, queue-write and send failures, blocked/preserved pending
  work, version/restore gates, stale-generation rejection),
  `document-worker-admission`, `document-worker-layout`,
  `document-worker-linux-limits` and `product-event-bridge`, plus the Rust
  `document` tests (redacted root/change/version, history-incomplete
  coverage). NOT TESTED by this card: any live GUI/server journey —
  real-room create/edit/converge/reconnect, permission loss and redaction
  against a server, Element fallback rendering, and the Windows/macOS
  helper lanes. No live claim may be made from the suites above.
- Production wiring limit, until the pane wiring lands: `TimelinePane`
  passes no init change to `createDocument` (which refuses an empty one as
  unsupported), binds no document list to `DocumentsSheet` and no version
  snapshot to `DocumentEditor`, and has no handler for its
  `saveVersionRequested`; no production caller feeds
  `DocumentController::applyRemotePatch`/`appendEdits` (its
  `localEditRequested` has no listener) and the Rust reducer activation
  (`open_document_events`) has no caller. The real-window journey therefore
  stops at the empty sheet / `Unavailable` editor today; the components are
  proven only at the automated level above and must not be described as
  live-proven.

### Reporting

A report goes only to the administrators of the reporter's own homeserver
(`recipientServer()` from the own user id); never to the reported person, room
moderators or a policy list. Message, room and user reports share the draft,
the reason string and the state machine; the review step shows the recipient,
report type, room id, event/user id and the exact submitted reason as fields.

A message report carries the event by reference (room id + event id in the
request path, a permalink in the reason). Extra evidence is limited to ticked
rows from the already-loaded timeline that holds the event (main or thread,
at most four extras); nothing is paginated, fetched or reconstructed.
Redacted, undecryptable, not-sent and state rows are listed as not includable.
Decrypted text is quoted only after the explicit include-text choice; in an
encrypted room that choice carries the warning. Quotes are capped per item and
in total; links are never truncated. No attachments are uploaded.

Message report is offered whenever the backend supports it. Room and user
reports are hidden until the homeserver probe answers and then shown only when
the probe accepts them; an advertised-but-rejected request fails as
`unsupported`. Entry points are hidden, not disabled, while the probe is
unknown.

States are `editing -> sending -> sent | failed`. One request is in flight; a
second send is ignored while sending and after sent. Retry from failed submits
the identical stored reason. A timeout is a failure whose text says the server
may still have received it.

Reporting is independent of Ignore/Block and of Local AI: a report never
ignores, bans or kicks anyone, and it works with Local AI absent or disabled.
The draft is memory only: cleared on cancel/close, logout and account switch,
and a late result for a stale operation is dropped. Never log the reason, note,
quoted text, display names, room id or event ids.

### Summaries (experimental)

A summary covers one conversation and only rows already loaded: selected
messages, from a message to the newest loaded row, unread rows after the read
marker, or a thread's root and loaded replies. It never paginates, searches or
reads another room. The entry points exist only when the summarization
capability is ready (master switch, runtime present, model installed), and
every surface says Experimental.

Caps: at most 2000 rows scanned, 200 included messages, 1500 characters per
message and 12 000 characters total. Over a cap the oldest included messages
are dropped and counted. Coverage counts undecryptable, redacted, not-sent,
state/virtual and call rows, which are never sent to the engine; captionless
media becomes a placeholder and a poll becomes its question. Missing history
is counted, not hidden: a scope starting at the oldest loaded row without
knowing the room start, and Unread without a loaded read marker, say so.

The prompt is fixed instructions followed by a delimited data block; delimiter
sequences, `[mN]` tokens, control characters and newlines inside message text
and speaker names are neutralised and speakers capped. The prompt is not a
safety boundary.

Citation validation is structural: only contract lines survive, references
must be in the request's source map, duplicates are removed, claims are capped,
and uncited statements are dropped and counted. At navigation time the target
is re-checked against the result's source set and redaction. Output is plain
text: URLs are not links, and the only navigation is a citation chip to its own
source event. Nothing is inserted into the composer, sent, reacted, redacted or
marked read; a citation click is ordinary navigation.

Redaction of a source discards the result; an edit marks it stale. Either
cancels a running job. A summary is memory only: never written to disk,
settings, caches or the search index, and logs carry scope kind, counts,
durations and error category only. Model choice lives in Settings -> Labs ->
Local AI; summaries make no network request, inference runs in the separate
runtime process.

### Collaborative documents: replay limits and measured bounds

- Budgets (pinned by `document_default_limits_match_the_reviewed_budgets`):
  64 KiB rendered UTF-8, 4 MiB total accepted encoded changes, 20,000 changes,
  512 actors, 256 heads, 256 unresolved changes and 1 MiB unresolved bytes;
  helper frames are capped at 16 KiB headers and 64 KiB payloads. Exceeding a
  budget is a finite `limit_*` refusal with the prior state unchanged, never
  truncation labelled complete. Limits are never inferred from input byte
  size alone.
- Measured on the Linux CI runner (GitLab `saas-linux-2xlarge-amd64`, Rust
  backend tree, 2026-12-11): a 64 KiB rendered change and the full
  512-actor budget (init actor plus 511 ingested) each completed within the
  asserted 10 s bound; 12 repeated
  helper admit/exchange/terminate cycles (echo, over-memory and hanging
  fixtures) left no helper process alive and parent `VmRSS` growth within
  16 MiB of the post-warmup baseline; a hanging helper exchange returned at
  its 800 ms deadline while the parent event loop kept ticking. Gates:
  `document-worker` (`frameCapsAcceptAtTheCapAndRefuseOneByteOver`,
  `repeatedCyclesLeaveNoHelperAndNoParentGrowth`,
  `hangingHelperKeepsParentEventLoopResponsive`), the Rust tests
  `document_rendered_text_at_cap_accepted_over_cap_rejected_unchanged`,
  `document_actors_at_cap_accepted_next_actor_rejected_unchanged`,
  `document_heads_at_cap_accepted_next_head_rejected_unchanged`,
  `document_pending_at_cap_accepted_next_unresolved_rejected_then_drains`,
  `document_pending_bytes_rejected_before_the_count_cap`,
  `document_change_count_at_reduced_cap_accepted_next_rejected_unchanged`,
  `document_total_change_bytes_at_cap_accepted_next_change_rejected_unchanged`,
  `document_hostile_garbage_changes_are_rejected_without_state_change` and
  `document_dependency_heavy_change_waits_for_every_head`. The 20,000-change
  and 4 MiB totals are exercised exactly at reduced caps through the same
  checks; their default values are pinned, not re-ingested at full size.
- Windows and macOS helper guards: NOT RUN (pj-doc-22/23 parked for the
  platform lanes). No unchecked helper runs on those platforms; the document
  feature must not be advertised there until a guard lane qualifies it.

### Collaborative documents: native editor contract and verified scope

- Scope: plain text only, explicit creation only. Entry is the room overflow
  (`Documents…`, `New document…`); there is no permanent rail or toolbar entry.
  A document belongs to one room; its identity is the server event ID of its
  creation event. Creation needs a server acknowledgement before editing
  (`creating` until the root event ID arrives); a title is at most 120 scalar
  values and is immutable in v1. Offline, no shared document is claimed to
  exist.
- Status is queue truth, not local optimism: `Saving…`, `Saved on this
  device` (SDK queue accepted, not yet server-shared), `Shared` (only on the
  SDK sent confirmation), `Offline` (device queue states while the app is
  disconnected), `Incomplete` for a failed batch, and `Unavailable` for
  blocked/unsupported/loading-root states. Failed queue writes leave edits
  visibly unsaved in memory and never re-queue silently. Closing with
  memory-only edits requires an explicit Keep editing / Save and close /
  Discard changes choice; there is no hidden plaintext rescue file, settings
  entry or clipboard write. Typing and paste enter as one UTF-16 span; local
  batches flush after 300 ms idle or 2 s maximum.
- Remote patches never echo as local edits and preserve the user's selection
  and focus; during IME composition remote updates are buffered and rebased,
  and ending composition after permission loss inserts nothing. Undo is
  disabled for shared mutations (Ctrl+Z/Ctrl+Shift+Z/Ctrl+Y are swallowed, and
  the editor says so): there is no granular undo of another user's edit.
  Recovery is a named version restore instead.
- Versions: a label is at most 80 scalar values, heads at most 256 and must
  resolve in this document; sender and server timestamp are provenance.
  Viewing a version never mutates the current text. Restore is a new edit
  behind a preview showing current and saved text; if heads change while the
  preview is open it goes stale, refreshes, and must be confirmed again.
  Cancel changes nothing. Restore never rewinds or replaces CRDT history.
- Permissions are room-level only (no per-document access list): current
  membership and send power decide editing, re-checked before queue
  admission, with server denial authoritative. Losing permission blocks new
  submissions and makes the editor read-only without dropping or rerouting
  pending work through another account; leaving the room clears the captured
  scope. Helper missing, unsupported or unadmitted renders the editor
  read-only `Unavailable` with the build-availability explanation. No helper
  process is spawned before the first document exchange, and no document text
  work runs while no document is open.
- Redaction: a redacted root removes the document entry and clears its
  text/version views; a redacted required change makes history incomplete
  and read-only rather than reconstructing from a cached snapshot. Neither
  case can erase copies already read or exported by other devices — no
  erasure guarantee is made or implied.
- Privacy: this feature adds no plaintext document file, settings value,
  search index or clipboard write and logs no document text (fixed category
  strings only). The SDK send queue/event cache remain the persistence
  owner. Screenshots for evidence use synthetic editor content only.
- Verified scope (automated, this card): `document-editor-qml` (create
  gating and signal, typing spans, remote patch without echo, selection and
  focus preservation, IME commit/cancel/permission-loss, undo blocked,
  version list/save, restore preview/stale-refresh/cancel/confirm, helper
  missing, permission loss on overflow and sheet, unsaved-close choices,
  save-and-close flush failure, narrow/large-text/RTL bounds),
  `document-controller` (creating→shared gating, queued=saved-locally vs
  sent=shared, queue-write and send failures, blocked/preserved pending
  work, version/restore gates, stale-generation rejection),
  `document-worker*` and `product-event-bridge`, plus the Rust `document`
  tests (redacted root/change/version, history-incomplete coverage). NOT
  TESTED by this card: any live GUI/server journey — real-room
  create/edit/converge/reconnect, permission loss and redaction against a
  server, Element fallback rendering, and the Windows/macOS helper lanes
  above. No live claim may be made from the suites above. This landing is
  code and automated evidence only: the PJ-DOC-20 encrypted three-client
  live matrix (concurrent/offline edits, delayed keys, version
  read/restore, permission removal, redaction, restart recovery, plain-room
  admission repeat) is deferred until the production wiring below lands,
  and remains NOT TESTED until a live run records it.
- Production wiring limit, until the pane wiring lands: `TimelinePane`
  passes no init change to `createDocument` (which refuses an empty one as
  unsupported), binds no document list to `DocumentsSheet` and no version
  snapshot to `DocumentEditor`, and has no handler for its
  `saveVersionRequested`; no production caller feeds
  `DocumentController::applyRemotePatch`/`appendEdits` (its
  `localEditRequested` has no listener) and the Rust reducer activation
  (`open_document_events`) has no caller. The real-window journey therefore
  stops at the empty sheet / `Unavailable` editor today; the components are
  proven only at the automated level above and must not be described as
  live-proven.
