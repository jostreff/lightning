`matrix-sdk-0.20.0-lightning/` is the crates.io `matrix-sdk` 0.20.0 package with
local changes, not upstream. First ("known page after its gap"): in
`event_cache/caches/room/pagination.rs` a back-paginated page is dropped, and
its gap resolved, when every event in it is already stored after the gap being
filled, whoever sent them. Upstream keeps such a page when all of it is our
own and moves the events to the gap, which misorders the room when an older
gap is filled after a newer one already covered it. Events stored before the
gap, as the send queue's are, keep upstream's behaviour. Second:
`RoomEventCache::network_back_pagination_count()` exposes a per-cache count of
`/messages` requests so the host's opt-in pagination trace can tell a network
page that inserted nothing from a local start. Third:
`SendHandle::abort_if_unsent` aborts an in-flight event request itself —
dropping its HTTP future and removing it from the store — instead of
scheduling a dependent redaction, and reports whether it removed a queued
request or aborted an in-flight one; the sending task emits
`CancelledLocalEvent` once the dropped future settles, or `SentEvent` if
the response arrived first. Fourth: `HttpClient` carries an optional
retry hook (`set_retry_hook`, or `ClientBuilder::http_retry_hook` so it is
already installed for build-time discovery) that the native retry loop
calls with a `RetryNotice` (rate-limited?, server retry-after, actual
delay) before each automatic retry; upstream only logs the retry. The
host installs it only around sign-in/discovery requests, so a 429 the SDK
is silently waiting out can be shown to the user. Fifth:
`LoginBuilder::send` takes an optional `request_config` override
(`LoginBuilder::request_config`), so the host can disable the SDK's silent
retry for password login and retry itself after reporting the server's
rate-limit wait. Sixth: the OAuth HTTP client (`OAuthHttpClient`) gained
an optional rate-limit listener (`OAuth::set_rate_limit_listener`): with
one set, a 429 response is reported (`RateLimitNotice::Waiting` with the
wait, `Exhausted` after the last attempt), waited out (`Retry-After` or
`retry_after_ms`), and retried — three attempts in all — and
`OAuth::cancel_rate_limit_retry` stops the wait and returns the 429
instead. Without a listener nothing changes.

The 0.18 package also carried upstream commit 83e14bf13 ("The EventCache
receives RoomUpdates from the sync flow"); 0.19 and later include it, so it is
no longer patched.

`matrix-sdk-crypto-0.20.0-lightning/` is the crates.io `matrix-sdk-crypto`
0.20.0 package with one local change: when a MatrixRTC call media key is refused
because its sender device does not meet the trust requirement, the crypto layer
reports the authenticated room, sender and device to a receipt hook the app
registers, without exposing the key. Upstream drops the event before any handler
can see its type or room. `rust/src/rtc.rs` turns a receipt for the live call
registration into that call's media-block warning and never installs a refused
key. No cryptography changes.

Against the published crypto crate, `src/call_key_receipts.rs` is a new file,
`src/lib.rs` line 23 declares the new receipt module and lines 90–93 export it.
`src/error.rs` after line 95 adds the internal refusal variant.
`src/olm/account.rs` line 1551 classifies the refused event after the existing
trust check, and `src/machine/mod.rs` line 1734 scopes the receipt and lines
1752–1756 consume it while dropping the refused event.

Remove the local changes and the `[patch.crates-io]` entries in
`rust/Cargo.toml` when a matrix-sdk release includes the pagination change,
the event-send abort, the HTTP retry hook, the login `request_config`
override, the OAuth rate-limit listener/retry, and the call-key receipt
hook.

`matrix-sdk-sqlite-0.20.0-lightning/` is the crates.io `matrix-sdk-sqlite`
0.20.0 package with local changes, ported from the 0.18 patch (see its
`PROVENANCE.md`): `SqliteStoreConfig::connection_key` and the internal
`ConnectionKey` type — `connection::Manager::create` applies the SQLCipher
key with `PRAGMA key` before the connection's first schema query and verifies
that the linked SQLite is SQLCipher; `close_connections`/`reopen_connections`
retain the key because every store keeps its `ConnectionKey` — plus
`migration::copy_plain_database_to_encrypted`, a schema-agnostic
plaintext-to-SQLCipher copy using SQLCipher's `sqlcipher_export`, with
explicit `page_size`, `auto_vacuum`, `user_version` and `application_id`
handling and post-copy keyed verification. The SDK value cipher (`Secret`,
`SqliteStoreConfig::key`/`passphrase`) and the SQLCipher connection key are
separate layers; the patch does not change the former.

Another local change adds `EventCache::clear_room`: it empties one room's
events and reloads its caches without dropping the cache or its subscribers,
the per-room equivalent of `clear_all_rooms`. `forget_room` removes the caches,
which cannot be recreated afterwards.

`send_queue/mod.rs` retains `SendHandle::abort_if_unsent` so cancelling an
unsent queue item never schedules a redaction after the send has started.
`test_utils/mocks/mod.rs` retains the account-data and Matrix 404 fixtures.

`matrix-sdk-sqlite-0.20.0-lightning/` carries the SQLCipher connection-key and
plaintext-copy patches from main. Each connection receives its key before
the 0.20 runtime pragmas, including when a store reopens its pool. The SDK's
value cipher remains independent. See the crate's `PROVENANCE.md`.

MSC4354 sticky events are not patched here. matrix-sdk 0.20 provides the seam
behind the `unstable-msc4354` feature, enabled through matrix-sdk-ui:
`Room::sticky_events()`, `StickyEvents`, `Room::send_raw(..).with_sticky_duration`
and `Client::supports_sticky_events()`. See `docs/matrixrtc-sdk-adapter.md`.
