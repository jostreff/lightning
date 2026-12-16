# FFI operation inventory and outcome contract

Status: final inventory for the outcome contract. The guarantee itself — admission/refusal,
normalized completion, indeterminate state, cancellation races, bounded delivery and lifecycle
retirement, exactly as implemented — is stated in `docs/backend-contract.md`,
[Operation outcome guarantee](backend-contract.md#operation-outcome-guarantee-rust-backend). This
document is the per-function inventory behind that guarantee: every exported declaration has a row,
every asynchronous row declares its correlation, refusal, terminal, generation check and consumer,
and every row without a usable identity is named in the residual block instead of being silently
covered. It does not change any exported signature; the ABI boundary (`""` accepted,
`"error: ..."` refused, `char*` freed only via `mx_rust_free_cstring`) is unchanged, and the
authoritative contract remains `rust/include/matrix_rust.h` plus the poll-event payloads defined
by the Rust modules.

## Method

Every `mx_*` declaration was enumerated from `rust/include/matrix_rust.h` and matched to its Rust
definition (`rust/src/lib.rs`, `oauth.rs`, `sso.rs`, `timeline.rs`, `imagesend.rs`, `keyexport.rs`,
`password.rs`, `aboutinfo.rs`, `storelocking.rs`) and its C++ call sites. The machine block below is
parsed by `tests/FfiWrapperContractTest.cpp` (`ffi-wrapper-contract`), which fails when a declaration
has no row, a row names no declaration, an asynchronous row omits a contract field, a synchronous row
has no exclusion reason, a wrapper discards a string/error result (bare, unbraced, or `(void)` cast)
that the ignored-return block does not name at that wrapper, or a documented exception names an
outcome its inventory row does not carry.

Kinds:

| Kind | Meaning |
|---|---|
| `sync` | Returns a value synchronously (JSON/string/handle/number); no operation identity. |
| `accepted` | Returns `""` after accepting; exactly one named result event completes it. |
| `job` | Long-running; progress events plus a terminal result (or cancellation). |
| `sub` | Continuous subscription or stream; opened/closed and generation-scoped. |
| `auth` | Lifecycle/auth flow: login, restore, OAuth/SSO, sync, handle and token custody. |
| `send` | SDK-owned send path correlated by `op_id`, `transaction_id` or the SDK's own queue identity. |
| `control` | Synchronous control/cancel/free with no terminal event by design. |

`correlation` names the key carried by the completion event. Where the legacy signature has no
operation identity (`room_id only`/`none`), section 4.1 of the domain specification requires a new
**additive operation-aware entry point**; the legacy entry point stays as-is. No such entry point
has been added: those rows are the `blocking-follow-up` residuals below, not a claim that the
legacy call is safe.

`start_refusal` records whether the caller can see a synchronous refusal. `IGNORED` marks a wrapper
that consumes the returned string without checking it; the named event is the only completion route,
so a refused start leaves the caller waiting. The ignored-return block below lists every such site
with its replacement contract.

`generation` names the lifecycle/room/flow identity that must be checked before a result enters a Qt
model. `wrapper` is the method that invokes the FFI function; `consumer` is the poll handler that
actually reads the resulting event (`handleRustEvent`, `handleRoomCommandEvent`, the auth/provider/
revoke/whoami drain, or `ABSENT` when no C++ handler exists). `test` names the structural contract
case (`ffi-wrapper-contract`) unless a runtime suite already owns the row (`operation-ledger`,
`rtc-bridge-payload`); runtime evidence per family is in
[Guarantee scope and evidence](#guarantee-scope-and-evidence).

## Totals

- Exported declarations: **421** (376 string/buffer-returning `char*`/`unsigned char*`, 45 handle/status/void/number returns).
- Kinds: accepted 178, send 69, auth 37, sub 36, sync 59, control 28, job 14.
- Asynchronous rows without a usable correlation key: **134** (recorded per row in the residual block below).
- Ignored-return call sites in `src/matrix/RustSdkMatrixClient.cpp`: **57**
  (32 legacy-contract, 25 fire-and-forget).
- Every row names `ffi-wrapper-contract` as its structural test. Runtime evidence per family is
  listed in [Guarantee scope and evidence](#guarantee-scope-and-evidence) below; a row whose
  `blocking-follow-up` disposition appears in the residual block has **no** runtime guarantee
  yet, whatever its `test` column says.

## Guarantee scope and evidence

The guarantee in `backend-contract.md` does not apply per-family blanket-fashion: it applies per
row by mechanism, audited against whether the Qt wrapper calls `OperationLedger::begin`
(`src/matrix/RustSdkMatrixClient.cpp`) and whether Rust spawns through the correlated helpers.
Three groups result. `Qt signal` is the failure-state evidence surface: the `operation-ledger`
cases drive the real `RustSdkMatrixClient` signals QML and controllers consume (including their
failure arguments), so a green case proves the GUI-visible failure state, not a live server or
live GUI run. `ffi-wrapper-contract` checks only this file's machine-readable inventory block,
totals and ignored-return list; it does **not** check the group assignments below.

### (a) Dual-ledger rows (Rust guard + Qt `begin`/`accept`)

Full admission, single-settle and panic-settle claims apply. Bounded delivery (reservation
becomes a protected undelivered final) applies **only** to generic envelopes and typed terminals
routed through `enqueue_terminal_routed` on the command lane; typed terminals a worker
`enqueue`s on the session lane remain evictable on session-lane overflow (`queue_overflow`
settles nothing) even though admission and panic-settle apply. Audited session-lane examples are
annotated on the rows below; the full rule is in `backend-contract.md`, [Bounded
delivery](backend-contract.md#bounded-delivery).

| Family | Covered rows (examples) | Rust evidence (`cargo test`) | Qt / GUI-signal evidence (`operation-ledger`) |
|---|---|---|---|
| `identity` | `mx_rust_rename_device`, `mx_rust_backup_action` only — `mx_rust_cross_signing_action`, `mx_rust_set_display_name`, `mx_rust_set_own_avatar`/`clear_own_avatar` are Qt-only exceptions (group c below), not dual-ledger. Note: both covered rows' typed terminals (`device_renamed`, `backup_action_result`) are `enqueue`d on the **session lane** (`rust/src/lib.rs:5890,5983`) — evictable on session overflow; only their generic panic envelopes ride the protected command lane | `correlated_spawn_*` (`rust/src/lib.rs`); rename/backup correlated spawns | `deviceRenameTypedTerminalSettlesOnce`, `backupActionTypedTerminalSettlesOnce`; Qt-normalization evidence only for the group-(c) exceptions: `crossSigningCancellationSettlesOnce`, `profileDirectoryTypedTerminalsSettleOnce`, `profileDirectoryGenericFailureKeepsOnePublicSignal`, `synchronousRefusalIsQueuedAfterReturnAndLateTerminalIsDropped`, `lateSuccessAfterIndeterminateSettlesOnce` |
| `rooms` | `mx_rust_create_room`, `mx_rust_create_dm`, `mx_rust_invite_users`, `mx_rust_leave_room`, `mx_rust_join_room`, `mx_rust_knock_room`/`cancel_knock`, `mx_rust_upgrade_room`, join-rule/history/guest/directory/alt-alias/canonical-alias edits, space-child writes only (`mx_rust_add_room_to_space`, order/suggested/remove — `mx_rust_space_children` itself rides a plain `spawn_room_action` in `discover.rs:639` and is uncovered), `mx_rust_get_user_profile`, `mx_rust_mutual_rooms`, `mx_rust_member_join_date`, `mx_rust_room_user_recent_events`, `mx_rust_room_members`/`room_member_check`/`room_own_permissions` (untracked-tolerant) | `*_is_one_correlated_terminal`, `room_policy_mutations_use_the_reserved_terminal_lane`, `space_child_*`, `a_full_completion_ledger_refuses_a_room_policy_mutation` (`rust/src/lib.rs`, `rust/src/aboutinfo.rs`) | `roomLeaveSuccessSettlesOnceAndDropsADuplicate`, `roomJoinSuccessSettlesOnceAndDropsADuplicate`, `roomKnockSuccessSettlesOnceAndDropsADuplicate`, `knockCancelSuccessSettlesOnceAndDropsADuplicate`, `genericKnockFailuresReachTheirFamilyConsumer`, `roomReadTypedTerminalsSettleOnce`, `roomMembersPartialSnapshotsDoNotSettleTheRead`, `roomPolicy*`, `spaceChild*`, `lateRoomJoinTerminalAfterRetirementIsDropped` |
| `room_widgets` | `mx_rust_room_widgets` only — `mx_rust_room_widget_write` is a Qt-only exception (group c below), not dual-ledger | `room_widgets_empty_result_is_one_correlated_terminal`, `a_room_widgets_family_panic_settles_one_generic_terminal` (`rust/src/lib.rs`) | generic dispatch via `roomWidgetWritten` is Qt-normalization evidence only for the group-(c) exception; `roomWidgetsReceived` via generic dispatch; ledger cases above |
| `search` | `mx_rust_search_users` | `user_search_*_is_one_correlated_terminal` (`aboutinfo.rs`) | `userSearchFinished` via generic dispatch; `duplicateTypedAndGenericEventsSettleOnce` |
| `calls` | `mx_rust_calls_*` sends, `mx_rust_calls_turn_servers`, `mx_rust_calls_hangup`/`reject`, `mx_rust_rtc_session`, `mx_rust_rtc_transports`, `mx_rust_rtc_notify`, `mx_rust_rtc_send_call_reaction`, `mx_rust_rtc_set_hand`, `mx_rust_rtc_read_hands`, `mx_rust_rtc_publish_membership`, `mx_rust_rtc_restart_delayed_leave`, `mx_rust_rtc_retract_membership`, `mx_rust_rtc_send_media_key`. Note: `call_send_result` (`rust/src/calls.rs:290`) and `rtc_session` (`rust/src/rtc.rs:1433`) typed terminals are `enqueue`d on the **session lane** — evictable on session overflow; only their generic panic envelopes ride the protected command lane | `rtc_send_outcome_refuses_a_full_ledger_before_any_request` (`rust/src/lib.rs:27611`), correlated call/RTC cases in `rust/src/calls.rs`/`rtc.rs` | `callSendSuccessSettlesOneTypedCompletion`, `callSendFailureKeepsItsCategoryAndDropsALateGenericOutcome`, `callSendPanicOutcomeReachesTheCallControllerOnce`, `turnServer*`, `rtcWrappersRefuseWithoutPendingAndDropTheirLateTerminal`, `rtcSendAdmissionRefusesWhenTheLedgerIsFull`, `rtcMediaKey*`, `rtc*TerminalSettlesOnce*`, `lateCallSendResultAfterRetirementIsDropped` |

### (b) Rust-guard-only rows (wrapper never calls `m_operations.begin`)

The Rust side reserves and settles (including panic-settle and the 512-slot budget), but there is
**no Qt settle and no duplicate tombstone**: a typed terminal is delivered as-is (the dual-owned
room-edit/space-child branch accepts a Qt `Unknown` verdict), a duplicate typed terminal is not
suppressed on the Qt side, and a generic panic envelope produces **no Qt signal** — it is logged
and the consumer sees nothing. Consumers rely on the typed terminal alone.

| Family | Rows | Rust evidence (`cargo test`) | Qt surface |
|---|---|---|---|
| `media` | `mx_rust_media_fetch`, `mx_rust_media_fetch_mxc`, `mx_rust_media_cache_clear` (correlated spawn `Family::Media`, `rust/src/lib.rs:11473`) | `media_fetch_success_is_one_reserved_typed_terminal`, `media_fetch_failure_is_one_reserved_typed_terminal`, `a_full_terminal_lane_refuses_a_media_read_before_it_starts`; cancel: `cancelling_an_admitted_media_fetch_settles_its_slot` (Rust ledger settled + discarded, lane drained empty — no `op_outcome`/`mediaFailed` reaches Qt; caller settles locally) — all cases in `rust/src/lib.rs` | typed `media_ready`/`media_failed`/`media_cache_cleared` only |
| `link_media` | `mx_rust_link_media_fetch` | `link_media_failure_is_one_reserved_typed_terminal` (`rust/src/lib.rs:22445`) | typed `media_failed` only |
| `gifs` | `mx_rust_gif_get`, `mx_rust_gif_download` | `gif_get_failure_is_one_reserved_typed_terminal` (`rust/src/lib.rs:22469`), `gif_download_failure_is_one_reserved_typed_terminal` (`rust/src/lib.rs:22492`) | typed `gif_response`/`gif_download_result` only |
| `settings_sync` | `mx_rust_push_rules_snapshot`, `mx_rust_push_rules_write`, `mx_rust_push_rules_simulate` (correlated spawns in `pushrules.rs`) | `push_rules_snapshot_success_is_one_reserved_typed_terminal` (`rust/src/lib.rs:22892`), `push_rule_simulation_failure_is_one_reserved_typed_terminal`, `a_push_rule_write_plan_failure_is_one_reserved_typed_terminal` (`rust/src/lib.rs`) | typed push-rule signals via `handleRoomCommandEvent` only |
| `identity` (ignore) | `mx_rust_set_user_ignored`, `mx_rust_list_ignored_users` (correlated spawns `Family::Identity`, `rust/src/ignore.rs:53,118`) | `ignored_users_list_success_is_one_reserved_typed_terminal` (`rust/src/lib.rs:22870`); `ignore_user_result` typed cases in `rust/src/lib.rs` | typed `ignore_user_result`/`ignored_users_list` only |
| `rooms` (selected) | `mx_rust_set_room_name`/`set_room_topic`/`set_room_avatar`/`remove_room_avatar`, `mx_rust_set_member_power_level`, `mx_rust_set_room_power_level_key` (correlated spawn, `rust/src/rooms.rs:4038`), `mx_rust_moderate_user`, `mx_rust_get_url_preview` (correlated spawn, `rust/src/rooms.rs:895`), `mx_rust_report_message` (correlated spawn `Family::Rooms`, `rust/src/ignore.rs:169`), `mx_rust_event_cache_clear` (correlated spawn `Family::Rooms`, `rust/src/aboutinfo.rs:459`; wrapper checks the result but never `begin`s, `src/matrix/RustSdkMatrixClient.cpp:9597`) — wrappers return `opId`/`0` on the sync string but never `begin` | `room_metadata_*_is_one_correlated_terminal`, `member_power_level_*`, `room_power_level_key_*`, `room_moderation_*`, `url_preview_failure_is_one_reserved_typed_terminal` (`rust/src/lib.rs:22515`), `a_report_message_failure_is_one_reserved_typed_terminal` (`rust/src/lib.rs:23422`), `clearing_the_event_and_media_caches_reports_once_on_the_reserved_lane` (`rust/src/lib.rs:23454`) — all cases in `rust/src/lib.rs` | typed `room_edit_result`/`room_power_level_result`/`room_power_matrix_result`/`room_moderation_result`/`url_preview_result`/`report_message_result`/`event_cache_cleared` delivered on legacy (`Unknown`-tolerant) path only |

No admission guarantee (IGNORED legacy wrapper — the FFI return string is discarded, so a refused
start is invisible even though Rust reserves internally): `mx_rust_room_bridges` (Rust
`Family::Rooms`, `rust/src/lib.rs:8811`; `room_bridges_empty_result_is_one_correlated_terminal`),
`mx_rust_local_search` (`admit_correlated_read` on the Rust side;
`local_search_empty_result_is_one_correlated_terminal`,
`a_too_short_local_search_is_a_typed_correlated_failure`), and
`mx_rust_media_history_page` (`media_history_*_is_one_correlated_terminal`),
`mx_rust_event_at_timestamp` (correlated spawn, `rust/src/rooms.rs:4668`;
`event_at_timestamp_backend_failure_is_one_correlated_terminal`, `rust/src/lib.rs:20410`), and
`mx_rust_request_event_source` (correlated spawn, `rust/src/rooms.rs:4762`;
`event_source_backend_failure_is_one_correlated_terminal`, `rust/src/lib.rs:20435`) — the last
two wrappers discard the FFI return string and always return the op id, so even the `0`-means-refused
convention never fires (`src/matrix/RustSdkMatrixClient.cpp:9989`). Treat silence from
these five as *no answer*, never as refusal or failure.

### (c) Qt-only rows (`auth`/`export` plus the named `identity`/`room_widgets` exceptions — no Rust guard, no reserved slot)

The Qt wrapper begins/accepts and the Qt ledger alone provides single-settle. Rust workers run on
plain `spawn_room_action` with the spawn result discarded and enqueue typed terminals on the
*session* lane (`enqueue`, `rust/src/lib.rs:16379`): unreserved, evictable on session-lane
overflow, and a worker panic produces **no terminal** — the Qt entry stays pending until
retirement. The 512-slot delivery invariant and panic-settle claims do not apply.

| Family | Rows | Rust evidence | Qt / GUI-signal evidence (`operation-ledger`) |
|---|---|---|---|
| `export` | `mx_rust_export_room_keys` only. Exception: `exportRoomKeys` returns its op id even on sync refusal and queues `roomKeyExportFinished(opId, false, 0, category)` (`RustSdkMatrixClient.cpp:11608`). `mx_rust_room_export_start` is in **neither** ledger (plain media spawn, typed pages only) and is not covered | `events_carry_counts_and_a_category_only` (`rust/src/keyexport.rs:685`: progress/result/failed events carry counts + category only) | `roomKeyExportTerminalSettlesOnce`, `exportRefusalKeepsItsCategoryAndIsRecordedOnce`, `lateAuthAndExportTerminalsAfterRetirementAreDropped` |
| `auth` | `mx_rust_oauth_management_url`, `mx_rust_change_password`, `mx_rust_password_change_probe` | typed `password_change_result`/`oauth_management_url` terminals (`password.rs`, `oauth.rs`) | `oauthManagementUrlTerminalSettlesOnce`, `oauthManagementUrlFailureIsReportedOnce`, `passwordChangeTerminalSettlesOnceAndDropsALateGenericOutcome`, `passwordProbeAnswersSettleOnce`, `refusedAccountStartsAreNotLeftPending` |
| `identity`/`room_widgets` exceptions | `mx_rust_cross_signing_action` (wrapper `begin`s, but Rust worker is `spawn_reported_action`, `rust/src/uia.rs:1050` — a worker panic there yields only an uncorrelated `error` event, no terminal), `mx_rust_set_display_name`, `mx_rust_set_own_avatar`/`clear_own_avatar` (plain `spawn_room_action`, `rust/src/profile.rs:59,321,364`), `mx_rust_room_widget_write` (plain `spawn_room_action`, `rust/src/widgets.rs:70`). Qt ledger single-settle only; no Rust ledger guard, no reserved slot, no panic-settle — a worker panic produces no terminal and the Qt entry stays pending until retirement | typed terminals only (no `*_is_one_*` correlated cases for these rows) | Qt-normalization evidence only: `crossSigningCancellationSettlesOnce`, `profileDirectoryTypedTerminalsSettleOnce`, `profileDirectoryGenericFailureKeepsOnePublicSignal`, `synchronousRefusalIsQueuedAfterReturnAndLateTerminalIsDropped`, `lateSuccessAfterIndeterminateSettlesOnce`, `queuedTerminalDeliversOneFamilyCompletion`, `duplicateTypedAndGenericEventsSettleOnce` |

`background`, `session_tokens` and `generic` labels: no production correlated spawn uses them
today (closed family lists + tests only); their rows keep their inventory dispositions
(`lifecycle`/`sync`) and are not covered by the outcome guarantee.

Shared evidence: `opoutcome` state-machine, admission, delivery-reservation, panic-settle and
retirement tests in `rust/src/opoutcome.rs` (groups a/b only — group c has no Rust guard);
reserved-lane tests (`delivery_reserved_terminals_survive_a_legacy_flood_and_consume_once`,
`terminal_queue_overflow_frees_parked_bytes`) in `rust/src/lib.rs`; and the structural fence in
`ffi-wrapper-contract` (machine-readable block/totals only — it does not check the group split
above). Rows in the residual block (`blocking-follow-up`, `lifecycle`,
`subscription`, `sdk-send`, `control`) are **not** in this table and carry no outcome guarantee
beyond what their disposition states; `queue_overflow` or silence never completes such a row.

## Machine-readable inventory

Format: `name kind wrapper correlation start_refusal terminal generation consumer test note`.

<!-- ffi-inventory:begin -->
```tsv
mx_rust_backend_name	sync	rustBackendName	none	n/a (synchronous)	n/a (synchronous value)	none	none (no poll event)	ffi-wrapper-contract	Synchronous value; no operation identity or poll event.
mx_rust_status_string	sync	rustBackendStatus	none	n/a (synchronous)	n/a (synchronous value)	none	none (no poll event)	ffi-wrapper-contract	Synchronous value; no operation identity or poll event.
mx_rust_version	sync	rustBackendVersion	none	n/a (synchronous)	n/a (synchronous value)	none	none (no poll event)	ffi-wrapper-contract	Synchronous value; no operation identity or poll event.
mx_rust_passphrase_vault_open	sync	PassphraseSecretStore.cpp	none	n/a (synchronous)	n/a (synchronous value)	account	none (no poll event)	ffi-wrapper-contract	Synchronous authenticated vault read; wrong passphrase/account/provider refuses without secrets; no poll event.
mx_rust_passphrase_vault_write	sync	PassphraseSecretStore.cpp	none	n/a (synchronous)	n/a (synchronous value)	account	none (no poll event)	ffi-wrapper-contract	Synchronous atomic vault replace; secrets JSON is secret and must not be logged; no poll event.
mx_rust_archive_open	sync	ArchiveOpenController::openArchive	op_id	checked (error JSON)	n/a (synchronous value)	generation	none (no poll event)	ffi-wrapper-contract	Synchronous open on a worker; ok/error JSON carries the handle or a failure code, and cancellation is by op_id.
mx_rust_archive_open_cancel	control	ArchiveOpenController::cancelOpen	op_id	n/a (no terminal)	n/a (cancel; no terminal)	none	none (no poll event)	ffi-wrapper-contract	Synchronous control; no terminal event by design.
mx_rust_archive_rooms	sync	ArchiveOpenController::finishOpen	none	checked (error JSON)	n/a (synchronous value)	generation	none (no poll event)	ffi-wrapper-contract	Synchronous value; archive handle and generation in the JSON reply, no poll event.
mx_rust_archive_page	sync	ArchiveOpenController::page	none	checked (error JSON)	n/a (synchronous value)	generation	none (no poll event)	ffi-wrapper-contract	Synchronous value; caller refuses a reply whose generation differs, no poll event.
mx_rust_archive_search	sync	ArchiveOpenController::search	none	checked (error JSON)	n/a (synchronous value)	generation	none (no poll event)	ffi-wrapper-contract	Synchronous value; caller refuses a reply whose generation differs, no poll event.
mx_rust_archive_media	sync	ArchiveOpenController::media	none	checked (null on failure)	n/a (synchronous value)	none	none (no poll event)	ffi-wrapper-contract	Synchronous value; bytes freed with mx_rust_archive_media_free, no poll event.
mx_rust_archive_media_free	control	ArchiveOpenController::media	none	n/a (no terminal)	n/a (control)	none	none (no poll event)	ffi-wrapper-contract	Synchronous control; no terminal event by design.
mx_rust_archive_has_media	sync	ArchiveOpenController::hasMedia	none	n/a (synchronous value)	n/a (synchronous value)	none	none (no poll event)	ffi-wrapper-contract	Synchronous value; no operation identity or poll event.
mx_rust_archive_close	sync	ArchiveOpenController::closeArchive/finishOpen	none	checked (error JSON)	n/a (synchronous value)	none	none (no poll event)	ffi-wrapper-contract	Synchronous value; releases the archive handle, no poll event.
mx_rust_profile_lock_held	auth	main	none	checked (error string)	n/a (synchronous lifecycle)	lifecycle	none (no poll event)	ffi-wrapper-contract	Lifecycle/auth flow; completion is the named login/logout event or a synchronous lifetime action.
mx_rust_create	auth	ensureRustHandleForStorePath	none	checked (error string)	n/a (returns handle)	lifecycle	none (no poll event)	ffi-wrapper-contract	Lifecycle/auth flow; completion is the named login/logout event or a synchronous lifetime action.
mx_rust_destroy	auth	completeOAuthLogin/completeSsoLogin/ensureRustHandleForStorePath/finishSignOut/releaseAuthHandle/releaseProvidersHandle/releaseRevokeHandle/releaseWhoamiHandle/revokeRefusedSignIn	none	checked (error string)	n/a (releases handle)	lifecycle	none (no poll event)	ffi-wrapper-contract	Lifecycle/auth flow; completion is the named login/logout event or a synchronous lifetime action.
mx_rust_destroy_and_report	sync	retireRustHandleAsync	none	n/a (synchronous)	n/a (synchronous value)	none	none (no poll event)	ffi-wrapper-contract	Synchronous value; no operation identity or poll event.
mx_rust_destroy_and_report_owned	sync	retireRustHandleAsync	none	n/a (synchronous)	n/a (synchronous status)	close_token	none (no poll event)	ffi-wrapper-contract	Retires the handle and keeps unconfirmed store probes under the owner token.
mx_rust_store_release_state	sync	retireRustHandleAsync	none	checked (status)	n/a (synchronous status)	close_token	none (no poll event)	ffi-wrapper-contract	Checks the retired owner probes independently of the export result.
mx_rust_set_session_file	auth	ensureRustHandleForStorePath/setPersistentSessionFile	none	checked (error string)	n/a (synchronous config)	lifecycle	none (no poll event)	ffi-wrapper-contract	Lifecycle/auth flow; completion is the named login/logout event or a synchronous lifetime action.
mx_rust_login	auth	login	none	checked (error string)	login_ok, login_failed, login_rate_limited	lifecycle	handleRustEvent	ffi-wrapper-contract	Lifecycle/auth flow; completion is the named login/logout event or a synchronous lifetime action.
mx_rust_cancel_login	auth	cancelPasswordLogin	none	IGNORED (fire-and-forget; no terminal)	n/a (local cancel; login_failed(cancelled) follows from the login loop)	lifecycle	none (no poll event)	ffi-wrapper-contract	Lifecycle/auth flow; completion is the named login/logout event or a synchronous lifetime action.
mx_rust_restore_from_file	auth	restoreSessionFromFile	none	checked (error string)	login_ok, login_failed	lifecycle	handleRustEvent	ffi-wrapper-contract	Lifecycle/auth flow; completion is the named login/logout event or a synchronous lifetime action.
mx_rust_restore	auth	completeSsoLogin/restoreSession	none	checked (error string)	login_ok, login_failed	lifecycle	handleRustEvent	ffi-wrapper-contract	Lifecycle/auth flow; completion is the named login/logout event or a synchronous lifetime action.
mx_rust_logout	auth	logout	none	checked (error string)	logged_out	lifecycle	handleRustEvent	ffi-wrapper-contract	Lifecycle/auth flow; completion is the named login/logout event or a synchronous lifetime action.
mx_rust_oauth_bootstrap_create	auth	ensureOAuthBootstrapHandle/requestSsoProviders/startAdoptedSessionCheck	none	checked (error string)	n/a (returns handle)	lifecycle	none (no poll event)	ffi-wrapper-contract	Lifecycle/auth flow; completion is the named login/logout event or a synchronous lifetime action.
mx_rust_oauth_discover	auth	discoverAuthMethods	homeserver	checked (error string)	auth_discovery	lifecycle	drainAuthEvents	ffi-wrapper-contract	Lifecycle/auth flow; completion is the named login/logout event or a synchronous lifetime action.
mx_rust_oauth_begin	auth	startOAuthAttempt	none	checked (error string)	oauth_url, oauth_failed	lifecycle	drainAuthEvents	ffi-wrapper-contract	Lifecycle/auth flow; completion is the named login/logout event or a synchronous lifetime action.
mx_rust_oauth_finish	auth	startOAuthAttempt	none	checked (error string)	oauth_ok, oauth_failed, oauth_rate_limited	lifecycle	drainAuthEvents	ffi-wrapper-contract	Lifecycle/auth flow; completion is the named login/logout event or a synchronous lifetime action.
mx_rust_oauth_abort	auth	cancelOAuthLogin/startOAuthAttempt	none	IGNORED (fire-and-forget; no terminal)	n/a (local cancel; late callback refused)	lifecycle	none (no poll event)	ffi-wrapper-contract	Lifecycle/auth flow; completion is the named login/logout event or a synchronous lifetime action.
mx_rust_oauth_restore	auth	completeOAuthLogin/restoreSession	none	checked (error string)	login_ok, login_failed	lifecycle	handleRustEvent	ffi-wrapper-contract	Lifecycle/auth flow; completion is the named login/logout event or a synchronous lifetime action.
mx_rust_oauth_logout	auth	logout	none (event id absent; account lifecycle scopes it)	IGNORED (legacy contract: logged_out)	logged_out (result ok|failed|no_session)	lifecycle	handleRustEvent	ffi-wrapper-contract	Lifecycle/auth flow; completion is the named login/logout event or a synchronous lifetime action.
mx_rust_revoke_refused_sign_in	auth	revokeRefusedSignIn	none	checked (error string)	refused_sign_in_revoked	lifecycle	drainRevokeEvents	ffi-wrapper-contract	Lifecycle/auth flow; completion is the named login/logout event or a synchronous lifetime action.
mx_rust_whoami_probe	auth	startAdoptedSessionCheck	none	checked (error string)	whoami_probe	lifecycle	drainWhoamiEvents	ffi-wrapper-contract	Lifecycle/auth flow; completion is the named login/logout event or a synchronous lifetime action.
mx_rust_sso_providers	auth	requestSsoProviders	homeserver (event field)	IGNORED (legacy contract: sso_providers)	sso_providers	lifecycle	drainProvidersEvents	ffi-wrapper-contract	Lifecycle/auth flow; completion is the named login/logout event or a synchronous lifetime action.
mx_rust_sso_begin	auth	beginSsoLogin	none	checked (error string)	sso_url, sso_failed	lifecycle	drainAuthEvents	ffi-wrapper-contract	Lifecycle/auth flow; completion is the named login/logout event or a synchronous lifetime action.
mx_rust_sso_finish	auth	beginSsoLogin	none	checked (error string)	sso_ok, sso_failed	lifecycle	drainAuthEvents	ffi-wrapper-contract	Lifecycle/auth flow; completion is the named login/logout event or a synchronous lifetime action.
mx_rust_sso_abort	auth	beginSsoLogin/cancelSsoLogin	none	IGNORED (fire-and-forget; no terminal)	n/a (local cancel; late callback refused)	lifecycle	none (no poll event)	ffi-wrapper-contract	Lifecycle/auth flow; completion is the named login/logout event or a synchronous lifetime action.
mx_rust_start_sync	auth	startSync	none	checked (error string)	status, room_list_mode, sync_error	lifecycle	handleRustEvent	ffi-wrapper-contract	Lifecycle/auth flow; completion is the named login/logout event or a synchronous lifetime action.
mx_rust_stop_sync	auth	stopSync	none	checked (error string)	status	lifecycle	handleRustEvent	ffi-wrapper-contract	Lifecycle/auth flow; completion is the named login/logout event or a synchronous lifetime action.
mx_rust_poll_event	sync	drainAuthEvents/drainProvidersEvents/drainRevokeEvents/drainWhoamiEvents/pollRustEvents	none	n/a (synchronous)	n/a (synchronous value)	none	none (no poll event)	ffi-wrapper-contract	Synchronous value; no operation identity or poll event.
mx_rust_poll_command_event	sync	pollRustEvents	none	n/a (synchronous)	n/a (synchronous value)	none	none (no poll event)	ffi-wrapper-contract	Synchronous value; no operation identity or poll event.
mx_rust_send_typing	accepted	logout/retireRustHandleAsync/sendTyping	none (typing_sent carries no room id; additive entry point required)	IGNORED (legacy contract: typing_sent)	typing_sent (emitted; no C++ consumer)	lifecycle	ABSENT (no C++ handler reads typing_sent)	ffi-wrapper-contract	Ephemeral typing notice; typing_sent is emitted but never read by C++.
mx_rust_send_read_receipt	accepted	sendReadReceipt	room_id only (no op id; additive entry point required)	checked (error string)	read_marker_advanced	lifecycle+room	handleRustEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_set_fully_read_marker	accepted	setFullyReadMarker	room_id only (no op id; additive entry point required)	checked (error string)	room_action_error (action=fully_read)	lifecycle+room	handleRustEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_set_receipt_privacy	sub	applyPerHandleSettings/setReadReceiptPrivacy	none	IGNORED (legacy contract: n/a (synchronous config))	n/a (synchronous config)	lifecycle+room	none (no poll event)	ffi-wrapper-contract	Continuous subscription; consumers reject stale generations after close/switch.
mx_rust_set_marked_unread	accepted	setRoomMarkedUnread	room_id only (no op id; additive entry point required)	checked (error string)	room_action_error (action=mark_unread)	lifecycle+room	handleRustEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_mark_room_read	accepted	markRoomRead	room_id only (no op id; additive entry point required)	checked (error string)	read_marker_advanced, room_action_error (action=mark_read)	lifecycle+room	handleRustEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_set_room_favourite	accepted	setRoomFavourite	room_id only (no op id; additive entry point required)	checked (error string)	room_tag_confirmed / room_action_error	lifecycle	handleRustEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_set_room_low_priority	accepted	setRoomLowPriority	room_id only (no op id; additive entry point required)	checked (error string)	room_tag_confirmed / room_action_error (low_priority)	lifecycle	handleRustEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_set_room_archived	accepted	setRoomArchived	room_id only (no op id; additive entry point required)	checked (error string)	room_tag_confirmed / room_action_error (archive)	lifecycle	handleRustEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_room_send_attachment_bytes	send	sendAttachmentBytesToRoom	op_id	checked (error string)	attachment_send_result	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_set_room_notification_mode	accepted	setRoomNotificationMode	room_id only (no op id; additive entry point required)	checked (error string)	notification_mode_error, room_notification_mode	lifecycle	handleRustEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_clear_room_notification_mode	accepted	clearRoomNotificationMode	room_id only (no op id; additive entry point required)	checked (error string)	room_notification_mode, notification_mode_error	lifecycle	handleRustEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_thread_participants	accepted	requestThreadParticipants	room_id only (no op id; additive entry point required)	checked (error string)	thread_participants	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_remove_message_edits	accepted	removeMessageEdits	room_id only (no op id; additive entry point required)	checked (error string)	message_edits_removed	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_get_room_notification_mode	accepted	requestRoomNotificationMode	room_id only (no op id; additive entry point required)	checked (error string)	room_notification_mode	lifecycle	handleRustEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_refresh_room_notification_modes	accepted	requestAllRoomNotificationModes	none (bridge-global; additive entry point required)	checked (error string)	room_notification_mode, push_rules_changed	lifecycle	handleRustEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_accept_invite	accepted	acceptInvite	room_id only (no op id; additive entry point required)	checked (error string)	room_action_result (accept) / room_action_error	lifecycle+room	handleRustEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_reject_invite	accepted	rejectInvite	room_id only (no op id; additive entry point required)	checked (error string)	room_action_result (reject) / room_action_error	lifecycle+room	handleRustEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_resync_rooms	accepted	handleRustEvent/requestRoomListReset	none (bridge-global; additive entry point required)	IGNORED (legacy contract: room_list_reset (sliding))	room_list_reset (sliding), room_snapshot (classic)	lifecycle	handleRustEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_send_text	send	sendTextMessage	transaction_id	checked (error string)	send_ok, send_failed	lifecycle+room	handleRustEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_probe_encrypted_send	send	probeEncryptedSend	transaction_id	checked (error string)	encrypted_send_ok, encrypted_send_failed	lifecycle+room	handleRustEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_recover_from_backup	accepted	recoverFromBackup	none (bridge-global; additive entry point required)	checked (error string)	key_backup_status	lifecycle	handleRustEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_acknowledge_interrupted_setup	auth	acknowledgeInterruptedSetup	none	checked (error string)	account_pref_written	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	Lifecycle/auth flow; completion is the named login/logout event or a synchronous lifetime action.
mx_rust_ack_recovery_key	accepted	ackRecoveryKey	op_id	checked (error string)	backup_action_result	lifecycle	routeTypedOperationTerminal	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event; the saved-key record is bound to the displayed public key ID and the current setup attempt.
mx_rust_pending_saved_recovery_key	sync	pendingSavedRecoveryKey	none	n/a (synchronous)	n/a (synchronous value)	account	none (no poll event)	ffi-wrapper-contract	Synchronous non-secret attempt-id read scoped to the recorded account store; zero means no known returned key; no poll event.
mx_rust_acknowledge_saved_recovery_key	accepted	acknowledgeSavedRecoveryKey	op_id	checked (error string)	backup_action_result	lifecycle	routeTypedOperationTerminal	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event; acknowledges only the exact pending attempt after the current key is re-read unchanged.
mx_rust_accept_verification	accepted	acceptVerification	flow_id	checked (error string)	verification_ready / verification_qr_* / verification_done|_cancelled|_failed	lifecycle	handleRustEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_confirm_verification	accepted	confirmVerification	flow_id	checked (error string)	verification_done / verification_failed	lifecycle	handleRustEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_mismatch_verification	accepted	mismatchVerification	flow_id	checked (error string)	verification_cancelled / verification_failed	lifecycle	handleRustEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_cancel_verification	accepted	cancelVerification	flow_id	n/a (synchronous)	verification_cancelled	none	handleRustEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_confirm_qr_verification	accepted	confirmQrVerification	flow_id	checked (error string)	verification_qr_confirmed / verification_failed	lifecycle	handleRustEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_start_own_verification	accepted	startOwnVerification	flow_id (assigned by Rust)	checked (error string)	verification_request_started then verification_*	lifecycle	handleRustEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_start_own_verification_attempt	accepted	startOwnVerification	attempt (caller-owned start id; flow_id assigned by Rust)	checked (error string)	verification_failed (attempt) then verification_request_started then verification_*	lifecycle	handleRustEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event; the caller-owned attempt id correlates pre-flow failures so a superseded start cannot settle a newer one.
mx_rust_start_user_verification	accepted	startUserVerification	op_id (target user_id and expected lifecycle are explicit arguments)	checked (error string)	verification_request_started / verification_failed	lifecycle	handleRustEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event; never reuses the own-device path.
mx_rust_query_own_device_status	sync	refreshOwnDeviceStatus	none	IGNORED (synchronous query; no terminal)	n/a (synchronous value)	none	none (no poll event)	ffi-wrapper-contract	Synchronous value; no operation identity or poll event.
mx_rust_check_own_identity_key	accepted	checkOwnIdentityKey	none (bridge-global; additive entry point required)	checked (error string)	own_identity_key	lifecycle	handleRustEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_check_resumed_device_key	accepted	scheduleResumedDeviceCheck	none (bridge-global; additive entry point required)	checked (error string)	resumed_device_key	lifecycle	handleRustEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_query_crypto_health	accepted	queryCryptoHealth	none (bridge-global; additive entry point required)	IGNORED (legacy contract: crypto_health)	crypto_health	lifecycle	handleRustEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_request_missing_secrets	accepted	requestMissingSecrets	none (bridge-global; additive entry point required)	checked (error string)	crypto_bootstrap	lifecycle	handleRustEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_import_room_keys	job	importRoomKeys	none (bridge-global; additive entry point required)	checked (error string)	room_key_import_started/_progress/_done/_failed	lifecycle	handleRustEvent	ffi-wrapper-contract	Long-running job with progress events.
mx_rust_validate_room_key_export	sync	validateRoomKeyExport	none	checked (rejection category)	n/a (synchronous preflight)	none	none (no poll event)	ffi-wrapper-contract	Checks the immutable encrypted bytes and work factor without acquiring the import slot.
mx_rust_import_room_keys_op	job	importRoomKeys/authenticateRoomKeys	op_id	checked (error string); room_key_import_refused for competing requests	room_key_import_done / room_key_import_failed / room_key_auth_done / room_key_auth_failed	lifecycle + handle generation	handleRustEvent	ffi-wrapper-contract	A refusal names the rejected request and does not settle the admitted operation.
mx_rust_import_room_key_terminal	sync	roomKeyImportTerminal	none	n/a (synchronous query)	n/a (stored terminal or empty)	handle generation + op_id	none (no poll event)	ffi-wrapper-contract	Reads an already-settled import or authentication result for reconciliation.
mx_rust_room_key_import_active	sync	logout/roomKeyImportActive	none	IGNORED (synchronous query; no terminal)	n/a (synchronous value)	none	none (no poll event)	ffi-wrapper-contract	Synchronous value; no operation identity or poll event.
mx_rust_import_receipt_complete	sync	importReceiptComplete	none	checked (status)	n/a (synchronous status)	retirement receipt token	none (no poll event)	ffi-wrapper-contract	Reports whether the retired import and its blocking reader have stopped.
mx_rust_import_receipt_forget	control	forgetImportReceipt	none	n/a (synchronous control)	n/a (no terminal)	retirement receipt token	none (no poll event)	ffi-wrapper-contract	Releases the retired reader receipt by token.
mx_rust_export_room_keys	job	exportRoomKeys	op_id	checked (error string)	room_key_export_progress, room_key_export_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	Long-running job with progress events.
mx_rust_export_room_keys_scoped	job	exportRoomKeys	op_id	checked (error string)	room_key_export_progress, room_key_export_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	Long-running job with progress events; exports only the named rooms.
mx_rust_export_room_keys_strict	job	startRoomKeyExport	op_id	checked (error string)	room_key_export_progress / room_key_export_result	lifecycle + handle generation	handleRoomCommandEvent	ffi-wrapper-contract	Exports all room keys into the private staging directory with strict publication.
mx_rust_export_room_keys_scoped_strict	job	startRoomKeyExport	op_id	checked (error string)	room_key_export_progress / room_key_export_result	lifecycle + handle generation	handleRoomCommandEvent	ffi-wrapper-contract	Exports only the specified room keys into the private staging directory with strict publication.
mx_rust_take_export_terminal	sync	takeRoomKeyExportTerminal	none	n/a (synchronous query)	n/a (stored terminal or empty)	op_id	none (no poll event)	ffi-wrapper-contract	Consumes a previously recorded export terminal after the writer stops.
mx_rust_timeline_open	sub	openRoomTimeline	room_id	checked (error string)	timeline_reset, timeline_diff, timeline_pagination, timeline_error, timeline_closed	lifecycle+room	handleRustEvent	ffi-wrapper-contract	Continuous subscription; consumers reject stale generations after close/switch.
mx_rust_timeline_reload_at_live	sub	reloadRoomTimelineAtLive	room_id	checked (error string)	timeline_reset (trimmed_from)	lifecycle+room	handleRustEvent	ffi-wrapper-contract	Continuous subscription; consumers reject stale generations after close/switch.
mx_rust_timeline_set_threads_in_live	sub	applyPerHandleSettings/setThreadRepliesInLiveTimeline	none	IGNORED (legacy contract: n/a (synchronous config; applies to next timeline))	n/a (synchronous config; applies to next timeline)	lifecycle+room	none (no poll event)	ffi-wrapper-contract	Continuous subscription; consumers reject stale generations after close/switch.
mx_rust_timeline_set_show_hidden_events	sub	setShowHiddenEvents	none	checked (error string)	n/a (process-wide synchronous config)	lifecycle+room	none (no poll event)	ffi-wrapper-contract	Continuous subscription; consumers reject stale generations after close/switch.
mx_rust_set_unthreaded_receipts	sub	applyPerHandleSettings/setUnthreadedReadReceipts	none	IGNORED (legacy contract: n/a (synchronous config))	n/a (synchronous config)	lifecycle+room	none (no poll event)	ffi-wrapper-contract	Continuous subscription; consumers reject stale generations after close/switch.
mx_rust_timeline_close	sub	closeRoomTimeline	none	IGNORED (legacy contract: timeline_closed)	timeline_closed	lifecycle+room	handleRustEvent	ffi-wrapper-contract	Continuous subscription; consumers reject stale generations after close/switch.
mx_rust_timeline_paginate_back	sub	loadOlderMessages	room_id	checked (error string)	timeline_pagination	lifecycle+room	handleRustEvent	ffi-wrapper-contract	Continuous subscription; consumers reject stale generations after close/switch.
mx_rust_timeline_send_text	send	sendTextMessage	SDK transaction/timeline identity (no bridge op id)	checked (error string)	SDK timeline_diff (local echo update); timeline_send_failed	lifecycle+room	handleRustEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_timeline_send_reply	send	sendReply	SDK transaction/timeline identity (no bridge op id)	checked (error string)	SDK timeline_diff; timeline_send_failed	lifecycle+room	handleRustEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_context_open	sub	openEventContext	room_id	checked (error string)	context_reset, context_diff, context_pagination, context_error, context_closed	lifecycle+room	handleRustEvent	ffi-wrapper-contract	Continuous subscription; consumers reject stale generations after close/switch.
mx_rust_context_close	sub	closeEventContext	none	IGNORED (legacy contract: context_closed)	context_closed	lifecycle+room	handleRustEvent	ffi-wrapper-contract	Continuous subscription; consumers reject stale generations after close/switch.
mx_rust_context_paginate	sub	paginateEventContext	room_id	checked (error string)	context_pagination	lifecycle+room	handleRustEvent	ffi-wrapper-contract	Continuous subscription; consumers reject stale generations after close/switch.
mx_rust_thread_open	sub	openThread	room_id	checked (error string)	thread_reset, thread_diff, thread_pagination, thread_error	lifecycle+room	handleRustEvent	ffi-wrapper-contract	Continuous subscription; consumers reject stale generations after close/switch.
mx_rust_thread_close	sub	closeThread	none	IGNORED (legacy contract: thread_closed)	thread_closed	lifecycle+room	handleRustEvent	ffi-wrapper-contract	Continuous subscription; consumers reject stale generations after close/switch.
mx_rust_thread_paginate_back	sub	loadOlderMessages	room_id	checked (error string)	thread_pagination	lifecycle+room	handleRustEvent	ffi-wrapper-contract	Continuous subscription; consumers reject stale generations after close/switch.
mx_rust_thread_send_text	send	sendThreadReplyTo	SDK transaction/timeline identity (no bridge op id)	checked (error string)	SDK thread_diff (local echo); thread_send_failed	lifecycle+room	handleRustEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_thread_send_text_acked	send	sendThreadTextAcked	op_id	checked (error string)	acked_send_result	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_send_text_acked	send	sendRoomTextAcked	op_id	checked (error string)	acked_send_result	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_list_devices	accepted	requestDeviceList	none (bridge-global; additive entry point required)	IGNORED (legacy contract: device_list)	device_list	lifecycle	handleRustEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_rename_device	accepted	renameDevice	op_id	checked (error string)	device_renamed	lifecycle	routeTypedOperationTerminal	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_backup_action	accepted	backupAction	op_id	checked (error string)	backup_action_result	lifecycle	routeTypedOperationTerminal	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_request_backup_progress	accepted	requestBackupProgress	request_id	checked (error string)	backup_progress	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_cross_signing_action	accepted	crossSigningAction	op_id	checked (error string)	backup_action_result / uia_required / cross_signing_approval	lifecycle	routeTypedOperationTerminal	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_timeline_retry_decryption	accepted	retryDecryption	room_id only (no op id; additive entry point required)	checked (error string)	timeline_retry_decryption	lifecycle	handleRustEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_thread_list_open	sub	openThreadList	room_id	checked (error string)	thread_list_reset, thread_list_error	lifecycle+room	handleRustEvent	ffi-wrapper-contract	Continuous subscription; consumers reject stale generations after close/switch.
mx_rust_thread_list_close	sub	closeThreadList	none	IGNORED (legacy contract: n/a (subscription drop; stale lists rejected by generation))	n/a (subscription drop; stale lists rejected by generation)	lifecycle+room	none (no poll event)	ffi-wrapper-contract	Continuous subscription; consumers reject stale generations after close/switch.
mx_rust_thread_list_paginate	sub	paginateThreadList	room_id	IGNORED (legacy contract: thread_list_reset)	thread_list_reset, thread_list_error	lifecycle+room	handleRustEvent	ffi-wrapper-contract	Continuous subscription; consumers reject stale generations after close/switch.
mx_rust_thread_mark_read	accepted	markThreadRead	op_id	checked (error string)	thread_read_marker_advanced, thread_mark_read_failed	lifecycle	handleRustEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_thread_subscription_query	accepted	queryThreadSubscription	room_id only (no op id; additive entry point required)	IGNORED (legacy contract: thread_subscription_state)	thread_subscription_state	lifecycle	handleRustEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_thread_set_subscribed	accepted	setThreadSubscribed	room_id only (no op id; additive entry point required)	IGNORED (legacy contract: thread_subscription_result)	thread_subscription_result, thread_subscription_state	lifecycle	handleRustEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_timeline_edit	send	editMessage	SDK transaction/timeline identity (no bridge op id)	checked (error string)	SDK timeline_diff; timeline_send_failed	lifecycle+room	handleRustEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_timeline_toggle_reaction	send	toggleReaction	SDK transaction/timeline identity (no bridge op id)	checked (error string)	SDK timeline_diff; timeline_send_failed	lifecycle+room	handleRustEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_timeline_redact	send	redactEventVia	SDK transaction/timeline identity (no bridge op id)	checked (error string)	SDK timeline_diff; timeline_send_failed	lifecycle+room	handleRustEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_timeline_redact_other	send	redactEventVia	SDK transaction/timeline identity (no bridge op id)	checked (error string)	SDK timeline_diff; timeline_send_failed	lifecycle+room	handleRustEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_room_user_recent_events	accepted	requestUserRecentEvents	op_id	checked (error string)	user_recent_events	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_timeline_retry_send	send	retryFailedSend	transaction_id	checked (error string)	SDK timeline_diff; timeline_send_failed	lifecycle+room	handleRustEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_timeline_cancel_send	send	cancelSend	transaction_id	checked (error string)	SDK timeline_diff; timeline_send_failed (cancel_*)	lifecycle+room	handleRustEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_timeline_poll_response	send	sendPollResponse	SDK transaction/timeline identity (no bridge op id)	checked (error string)	timeline_diff; timeline_send_failed	lifecycle+room	handleRustEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_timeline_poll_end	send	endPoll	SDK transaction/timeline identity (no bridge op id)	checked (error string)	timeline_diff; timeline_send_failed	lifecycle+room	handleRustEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_poll_reconcile	control	reconcilePollSettles	none (bridge-global; single-flight per lifecycle)	checked (error string)	n/a (control; settles emit poll_create_settled)	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	Synchronous trigger; queued poll settles are reported per poll as poll_create_settled.
mx_rust_poll_end_in_background	send	endPollInBackground	op_id	checked (error string)	poll_end_background_result	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	Background poll end without the active timeline; completion is poll_end_background_result.
mx_rust_timeline_poll_voters	sync	pollVoters	none	n/a (synchronous value)	n/a (synchronous value)	lifecycle+room	none (no poll event)	ffi-wrapper-contract	Synchronous JSON voter map for the open room; no operation identity or poll event.
mx_rust_timeline_poll_create	send	createPoll	op_id	checked (error string)	acked_send_result	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_search_users	accepted	searchUsers	op_id	checked (error string)	user_search_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_get_user_profile	accepted	fetchUserProfile	op_id	checked (error string)	user_profile_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_mutual_rooms	accepted	fetchMutualRooms	op_id	checked (error string)	mutual_rooms_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_member_join_date	accepted	fetchMemberJoinDate	op_id	checked (error string)	member_join_date_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_set_own_avatar	accepted	setOwnAvatar	op_id	checked (error string)	own_avatar_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_clear_own_avatar	accepted	clearOwnAvatar	op_id	checked (error string)	own_avatar_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_set_display_name	accepted	setOwnDisplayName	op_id	checked (error string)	own_display_name_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_set_room_member_display_name	accepted	setRoomDisplayName	op_id	checked (error string)	room_profile_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_set_room_member_avatar	accepted	setRoomMemberAvatar	op_id	checked (error string)	room_profile_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_get_presence	accepted	requestPresence	op_id	checked (error string)	presence_batch	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_set_presence	sub	publishPresence	none	checked (error string)	presence_publish_failed (success emits nothing)	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	Continuous subscription; consumers reject stale generations after close/switch.
mx_rust_fetch_profile_banner	accepted	fetchProfileBanner	op_id	checked (error string)	profile_banner	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_fetch_name_color	accepted	fetchNameColor	op_id	checked (error string)	name_color	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_set_name_color	accepted	setNameColor	op_id	checked (error string)	name_color_set	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_set_profile_banner	accepted	setProfileBanner	op_id	checked (error string)	profile_banner_set	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_fetch_profile_bio	accepted	fetchProfileBio	op_id	checked (error string)	profile_bio	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_set_profile_bio	accepted	setProfileBio	op_id	checked (error string)	profile_bio_set	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_fetch_profile_fields	accepted	fetchProfileFields	op_id	checked (error string)	profile_fields	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_set_profile_field	accepted	setProfileField	op_id	checked (error string)	profile_field_set	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_fetch_room_banner	accepted	fetchRoomBanner	op_id	checked (error string)	room_banner	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_set_room_banner	accepted	setRoomBanner	op_id	checked (error string)	room_banner_set	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_fetch_room_background	accepted	fetchRoomBackground	op_id	checked (error string)	room_background	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_set_room_background	accepted	setRoomBackground	op_id	checked (error string)	room_background_set	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_account_pref_read	accepted	readAccountPref	none (bridge-global; additive entry point required)	checked (error string)	account_pref	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_account_pref_write	accepted	writeAccountPref	none (bridge-global; additive entry point required)	checked (error string)	account_pref_written, account_pref_failed	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_invite_policy_support	accepted	requestInvitePolicySupport	none (bridge-global; additive entry point required)	checked (error string)	invite_policy_support	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_personal_backgrounds_read	accepted	readPersonalBackgrounds	op_id	checked (error string)	personal_backgrounds	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_settings_sync_read	accepted	readSyncedSettings	op_id	checked (error string)	settings_sync_read	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_settings_sync_write	accepted	writeSyncedSettings	op_id	checked (error string)	settings_sync_written	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_personal_background_download	accepted	downloadPersonalBackground	op_id	checked (error string)	personal_background_bytes	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_personal_background_write	accepted	writePersonalBackground	op_id	checked (error string)	personal_background_written	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_personal_backgrounds_clear_all	accepted	clearAllPersonalBackgrounds	op_id	checked (error string)	personal_backgrounds_cleared	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_personal_background_take	sync	handleRoomCommandEvent	none	n/a (synchronous)	n/a (synchronous value)	none	none (no poll event)	ffi-wrapper-contract	Synchronous value; no operation identity or poll event.
mx_rust_stickers_fetch_packs	accepted	fetchStickerPacks	op_id	checked (error string)	sticker_packs	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_stickers_migrate_user_pack	accepted	migrateUserStickerPack	op_id	checked (error string)	sticker_pack_migration	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_stickers_upload_to_room_pack	send	uploadStickerToRoomPack	op_id	checked (error string)	sticker_pack_add_result	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_stickers_create_room_pack	send	createStickerRoomPack	op_id	checked (error string)	sticker_pack_edit_result	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_stickers_send	send	sendSticker	SDK transaction/timeline identity (no bridge op id)	checked (error string)	timeline_diff; timeline_send_failed	lifecycle+room	handleRustEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_stickers_add_to_room_pack	send	addStickerToRoomPack	op_id	checked (error string)	sticker_pack_add_result	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_stickers_set_room_pack_enabled	accepted	setStickerRoomPackEnabled	op_id	checked (error string)	sticker_pack_rooms_set	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_stickers_upload_to_user_pack	send	uploadStickerToUserPack	op_id	checked (error string)	sticker_pack_add_result	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_set_strict_device_trust	auth	setStrictDeviceTrust	none	checked (error string)	n/a (synchronous config; applies at next client build)	lifecycle	none (no poll event)	ffi-wrapper-contract	Lifecycle/auth flow; completion is the named login/logout event or a synchronous lifetime action.
mx_rust_trust_policy	sync	strictDeviceTrustEffective	none	n/a (synchronous)	n/a (synchronous value)	none	none (no poll event)	ffi-wrapper-contract	Synchronous value; no operation identity or poll event.
mx_rust_set_keep_media	auth	setKeepMediaOnDevice	none	checked (error string)	n/a (synchronous config)	lifecycle	none (no poll event)	ffi-wrapper-contract	Lifecycle/auth flow; completion is the named login/logout event or a synchronous lifetime action.
mx_rust_set_event_cache_retention_days	auth	setEventCacheRetentionDays	none	checked (error string)	n/a (synchronous config)	lifecycle	none (no poll event)	ffi-wrapper-contract	Lifecycle/auth flow; completion is the named login/logout event or a synchronous lifetime action.
mx_rust_set_media_store_key	auth	applyMediaStoreKey	none	IGNORED (fire-and-forget; no terminal)	n/a (synchronous config)	lifecycle	none (no poll event)	ffi-wrapper-contract	Lifecycle/auth flow; completion is the named login/logout event or a synchronous lifetime action.
mx_rust_set_network_route	auth	applyNetworkRoute/applySignInRoute	none	checked (error string)	n/a (synchronous config)	lifecycle	none (no poll event)	ffi-wrapper-contract	Lifecycle/auth flow; completion is the named login/logout event or a synchronous lifetime action.
mx_rust_media_store_state	sync	refreshMediaKeepState	none	IGNORED (synchronous query; no terminal)	n/a (synchronous value)	none	none (no poll event)	ffi-wrapper-contract	Synchronous value; no operation identity or poll event.
mx_rust_media_cache_clear	accepted	clearStoredMedia	op_id	checked (error string)	media_cache_cleared	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_room_widget_write	accepted	writeRoomWidget	op_id	checked (error string)	room_widget_written	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_policy_fetch_rules	accepted	fetchPolicyRules	op_id	checked (error string)	policy_rules	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_policy_write_rule	accepted	writePolicyRule	op_id	checked (error string)	policy_rule_written	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_policy_subscribe	accepted	setPolicySubscribed	op_id	checked (error string)	policy_subscriptions	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_policy_subscriptions	accepted	fetchPolicySubscriptions	op_id	checked (error string)	policy_subscriptions	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_policy_check	accepted	checkPolicyEntity	op_id	IGNORED (legacy contract: policy_check)	policy_check	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_qr_login_generate	sync	qrLoginGenerate	none	n/a (synchronous)	n/a (sync)	none	none (no poll event)	ffi-wrapper-contract	Synchronous value; no operation identity or poll event.
mx_rust_qr_login_scan	sync	qrLoginScan	none	n/a (synchronous)	n/a (sync)	none	none (no poll event)	ffi-wrapper-contract	Synchronous value; no operation identity or poll event.
mx_rust_qr_login_check_code	accepted	qrLoginSubmitCheckCode	generation	checked (error string)	qr_login_progress	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_qr_login_cancel	control	qrLoginCancel	none	n/a (no terminal)	n/a (control)	none	none (no poll event)	ffi-wrapper-contract	Synchronous control; no terminal event by design.
mx_rust_stickers_edit_pack	send	editStickerPack	op_id	checked (error string)	sticker_pack_edit_result	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_stickers_save_room_pack	send	saveStickerRoomPack	op_id	checked (error string)	sticker_pack_edit_result	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_stickers_add_to_user_pack	send	addStickerToUserPack	op_id	checked (error string)	sticker_pack_add_result	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_get_url_preview	accepted	fetchUrlPreview	op_id	checked (error string)	url_preview_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_gif_get	accepted	gifGet	op_id	checked (error string)	gif_response	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_gif_download	accepted	gifDownload	op_id	checked (error string)	gif_download_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_get_dm_rooms	sync	existingDirectRooms	none	IGNORED (synchronous query; no terminal)	n/a (synchronous m.direct projection)	none	none (no poll event)	ffi-wrapper-contract	Synchronous value; no operation identity or poll event.
mx_rust_create_dm	accepted	createDirectChat	op_id	checked (error string)	dm_create_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_create_room	accepted	createRoom	op_id	checked (error string)	room_create_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_invite_users	accepted	inviteUsers	op_id	checked (error string)	room_invite_result, room_invite_done	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_room_members	accepted	requestRoomMembers	op_id	checked (error string)	room_members	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_room_member_check	accepted	requestRoomMemberCheck	op_id	checked (error string)	room_member_check	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_room_own_permissions	accepted	requestRoomOwnPermissions	op_id	checked (error string)	room_own_permissions	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_set_room_name	accepted	setRoomName	op_id	checked (error string)	room_edit_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_set_room_topic	accepted	setRoomTopic	op_id	checked (error string)	room_edit_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_set_room_avatar	accepted	setRoomAvatar	op_id	checked (error string)	room_edit_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_remove_room_avatar	accepted	removeRoomAvatar	op_id	checked (error string)	room_edit_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_leave_room	send	leaveRoom	op_id	checked (error string)	room_leave_result	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_moderate_user	send	moderateUser	op_id	checked (error string)	room_moderation_result	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_moderation_plan	accepted	requestModerationPlan	op_id	checked (error string)	moderation_plan	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_room_closure_plan	accepted	requestRoomClosurePlan	op_id	checked (error string)	room_closure_plan	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_close_room	job	closeRoom	op_id	checked (error string)	room_closure_progress, room_closure_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	Long-running job with progress events.
mx_rust_server_admin_status	accepted	requestServerAdminStatus	op_id	checked (error string)	server_admin_status	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_admin_delete_room	job	adminDeleteRoom	op_id	checked (error string)	admin_room_delete_progress, admin_room_delete_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	Long-running job with progress events.
mx_rust_set_member_power_level	accepted	setMemberPowerLevel	op_id	checked (error string)	room_power_level_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_set_room_power_level_key	accepted	setRoomPowerLevelKey	op_id	checked (error string)	room_power_matrix_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_set_room_join_rule	accepted	setRoomJoinRule	op_id	checked (error string)	room_edit_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_set_room_history_visibility	accepted	setRoomHistoryVisibility	op_id	checked (error string)	room_edit_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_set_room_guest_access	accepted	setRoomGuestAccess	op_id	checked (error string)	room_edit_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_request_room_directory_visibility	accepted	requestRoomDirectoryVisibility	room_id only (no op id; additive entry point required)	IGNORED (legacy contract: room_directory_visibility)	room_directory_visibility	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_set_room_directory_visibility	accepted	setRoomDirectoryVisibility	op_id	checked (error string)	room_edit_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_set_room_alt_aliases	accepted	setRoomAltAliases	op_id	checked (error string)	room_edit_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_request_room_versions	accepted	requestRoomVersions	none (bridge-global; additive entry point required)	IGNORED (legacy contract: room_versions)	room_versions	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_upgrade_room	accepted	upgradeRoom	op_id	checked (error string)	room_upgrade_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_probe_delayed_events	accepted	probeDelayedEvents	none (bridge-global; additive entry point required)	IGNORED (legacy contract: delayed_events_support)	delayed_events_support	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_probe_report_support	accepted	probeReportSupport	none (bridge-global; additive entry point required)	IGNORED (legacy contract: report_support)	report_support	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_schedule_message	send	scheduleMessage	op_id	checked (error string)	scheduled_send_result	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_prepare_scheduled_media	send	mediaUpload	op_id	checked (error string)	scheduled_media_prepared	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_schedule_content	send	scheduleContent	op_id	checked (error string)	scheduled_send_result	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_send_room_content	send	sendRoomContent	op_id	checked (error string)	room_send_result	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_create_document	send	createDocument	op_id	checked (error string)	product_event_result	lifecycle+room+document	handleRustEvent	ffi-wrapper-contract	Typed product event; "queued" is local admission, "published" is server acceptance.
mx_rust_send_document_changes	send	sendDocumentChanges	op_id	checked (error string)	product_event_result	lifecycle+room+document	handleRustEvent	ffi-wrapper-contract	Typed product event; "queued" is local admission, "published" is server acceptance.
mx_rust_save_document_version	send	saveDocumentVersion	op_id	checked (error string)	product_event_result	lifecycle+room+document	handleRustEvent	ffi-wrapper-contract	Typed product event; "queued" is local admission, "published" is server acceptance.
mx_rust_document_versions	sync	namedDocumentVersions	none	checked (error string)	n/a (synchronous value)	lifecycle+room+document	none (no poll event)	ffi-wrapper-contract	Synchronous authoritative snapshot of named versions for an open document; null/error is not an empty snapshot.
mx_rust_document_version_text	sync	documentVersionText	none	checked (error string)	n/a (synchronous value)	lifecycle+room+document	none (no poll event)	ffi-wrapper-contract	Synchronous historical text resolution by exact heads; unknown or redacted versions refuse without substituting current text.
mx_rust_start_playback_session	send	startPlaybackSession	op_id	checked (error string)	product_event_result	lifecycle+room+session	handleRustEvent	ffi-wrapper-contract	Bounded direct send; a timeout is indeterminate, not published.
mx_rust_send_playback_control	send	sendPlaybackControl	op_id	checked (error string)	product_event_result	lifecycle+room+session	handleRustEvent	ffi-wrapper-contract	Bounded direct send; a timeout is indeterminate, not published.
mx_rust_update_scheduled_message	send	updateScheduledMessage	op_id	checked (error string)	scheduled_update_result	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_send_room_message	send	sendRoomMessage	op_id	checked (error string)	room_send_result	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_request_activity_seed	accepted	requestActivitySeed	none (bridge-global; additive entry point required)	checked (error string)	activity_seed	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_fetch_unread_events	accepted	flushHighlightGaps	room_id only (no op id; additive entry point required)	IGNORED (legacy contract: unread_fetch_done)	unread_fetch_done	lifecycle	handleRustEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_request_activity_seed_page	accepted	requestActivitySeedPage	none (bridge-global; additive entry point required)	checked (error string)	activity_seed_page	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_request_edit_history	accepted	requestEditHistory	room_id only (no op id; additive entry point required)	IGNORED (legacy contract: message_edit_history)	message_edit_history	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_request_event_source	accepted	requestEventSource	op_id	checked (error string)	event_source	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_room_widgets	accepted	roomWidgets	op_id	checked (error string)	room_widgets	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_room_bridges	accepted	roomBridges	op_id	checked (error string)	room_bridges	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_media_history_page	job	requestMediaHistoryPage	op_id	checked (error string)	media_history_page, media_history_failed	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	Long-running job with progress events.
mx_rust_media_history_replay	job	requestMediaHistoryPage	op_id	checked (error string)	media_history_page, media_history_failed	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	Long-running job with progress events.
mx_rust_room_export_start	job	startRoomExport	op_id	checked (error string)	room_export_page, room_export_failed	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	Long-running job with progress events.
mx_rust_room_export_cancel	control	cancelRoomExport	op_id	n/a (no terminal)	n/a (cancel; no terminal)	none	none (no poll event)	ffi-wrapper-contract	Synchronous control; no terminal event by design.
mx_rust_archive_writer_begin	sync	archiveWriterBegin	none	checked (error JSON)	n/a (synchronous value)	none	none (no poll event)	ffi-wrapper-contract	Synchronous value; writer handle in the ok JSON, no poll event.
mx_rust_archive_writer_record	sync	archiveWriterRecord	none	checked (nonzero result)	n/a (synchronous value)	none	none (no poll event)	ffi-wrapper-contract	Synchronous value; no operation identity or poll event.
mx_rust_archive_writer_media_begin	sync	archiveWriterMediaBegin	none	checked (nonzero result)	n/a (synchronous value)	none	none (no poll event)	ffi-wrapper-contract	Synchronous value; no operation identity or poll event.
mx_rust_archive_writer_media_chunk	sync	archiveWriterMediaChunk	none	checked (nonzero result)	n/a (synchronous value)	none	none (no poll event)	ffi-wrapper-contract	Synchronous value; no operation identity or poll event.
mx_rust_archive_writer_media_finish	sync	archiveWriterMediaFinish	none	checked (nonzero result)	n/a (synchronous value)	none	none (no poll event)	ffi-wrapper-contract	Synchronous value; no operation identity or poll event.
mx_rust_archive_writer_settings	sync	archiveWriterSettings	none	checked (nonzero result)	n/a (synchronous value)	none	none (no poll event)	ffi-wrapper-contract	Synchronous value; no operation identity or poll event.
mx_rust_archive_writer_finish	sync	archiveWriterFinish	none	checked (error JSON)	n/a (synchronous value)	none	none (no poll event)	ffi-wrapper-contract	Synchronous value; ok/error JSON from the finished writer, no poll event.
mx_rust_archive_writer_abort	control	archiveWriterAbort	none	n/a (no terminal)	n/a (control)	none	none (no poll event)	ffi-wrapper-contract	Synchronous control; no terminal event by design.
mx_rust_local_search	accepted	localSearch	op_id	checked (error string)	local_search_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_search_index_stats	accepted	searchIndexStats	op_id	checked (error string)	search_index_stats / op_outcome	lifecycle	operation ledger	ffi-wrapper-contract	Nonterminal search_index_rebuild_progress while opening an old plaintext projection; exactly one terminal.
mx_rust_search_index_sweep	job	sweepSearchIndex	op_id	checked (error string)	search_index_swept / op_outcome	lifecycle	operation ledger	ffi-wrapper-contract	Shares a single open/rebuild with stats; nonterminal search_index_rebuild_progress.
mx_rust_search_index_deep	job	deepenSearchIndex	op_id	checked (error string)	search_index_deepened	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	Long-running job with progress events.
mx_rust_room_search_coverage	accepted	requestRoomSearchCoverage	op_id	checked (error string)	room_search_coverage	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_cancel_room_search_index	control	cancelRoomSearchIndex	op_id	n/a (no terminal)	n/a (control)	none	none (no poll event)	ffi-wrapper-contract	Synchronous control; no terminal event by design.
mx_rust_search_index_forget_event	control	forgetIndexedEvent	none (control; no terminal by design)	n/a (no terminal)	n/a (fire-and-forget)	lifecycle	none (no poll event)	ffi-wrapper-contract	Synchronous control; no terminal event by design.
mx_rust_forget_event_media	sync	evictEventMedia	none	checked (failures count)	n/a (synchronous value)	lifecycle	none (no poll event)	ffi-wrapper-contract	Synchronous JSON counts; refused evictions are reported in the failures count, no poll event.
mx_rust_search_index_forget_room	control	forgetIndexedRoom	room_id only (control; no terminal by design)	n/a (no terminal)	n/a (fire-and-forget index maintenance)	lifecycle	none (no poll event)	ffi-wrapper-contract	Synchronous control; no terminal event by design.
mx_rust_search_index_clear	control	clearSearchIndex	none (control; no terminal by design)	n/a (no terminal)	n/a (fire-and-forget index maintenance)	lifecycle	none (no poll event)	ffi-wrapper-contract	Synchronous control; no terminal event by design.
mx_rust_search_index_all_start	job	startIndexAll	op_id	checked (error string)	search_index_all	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	Long-running job with progress events.
mx_rust_search_index_all_pause	accepted	pauseIndexAll	op_id	checked (error string)	search_index_all	none	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_search_index_all_cancel	accepted	cancelIndexAll	op_id	checked (error string)	search_index_all	none	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_search_index_all_hold	sub	applyPerHandleSettings/setIndexAllHold	none	IGNORED (legacy contract: n/a (synchronous config))	n/a (synchronous config)	lifecycle+room	none (no poll event)	ffi-wrapper-contract	Continuous subscription; consumers reject stale generations after close/switch.
mx_rust_search_index_all_status	accepted	requestIndexAllStatus	op_id	checked (error string)	search_index_all	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_event_at_timestamp	accepted	eventAtTimestamp	op_id	checked (error string)	timestamp_event	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_set_room_canonical_alias	accepted	setRoomCanonicalAlias	op_id	checked (error string)	room_edit_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_room_pinned	accepted	requestPinnedMessages	op_id	checked (error string)	room_pinned	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_set_room_pinned	accepted	setEventPinned	op_id	checked (error string)	room_pin_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_room_polls	accepted	requestRoomPolls	op_id	checked (error string)	room_polls	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_resolve_room_target	accepted	resolveRoomTarget	op_id	checked (error string)	room_target_resolved	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_search_public_rooms	accepted	searchPublicRooms	op_id	checked (error string)	public_rooms_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_join_room	accepted	joinRoomByIdOrAlias	op_id	checked (error string)	room_join_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_knock_room	accepted	knockRoom	op_id	checked (error string)	room_knock_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_cancel_knock	accepted	cancelKnock	op_id	checked (error string)	knock_cancel_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_set_user_ignored	send	setUserIgnored	op_id	checked (error string)	ignore_user_result	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_list_ignored_users	accepted	requestIgnoredUsers	op_id	checked (error string)	ignored_users_list	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_push_rules_snapshot	accepted	requestPushRules	op_id	checked (error string)	push_rules_snapshot	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_push_rules_write	accepted	writePushRule	op_id	checked (error string)	push_rules_write, push_rules_snapshot	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_push_rules_simulate	accepted	simulatePushRule	op_id	checked (error string)	push_rules_simulation	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_report_message	send	reportMessage	op_id	checked (error string)	report_message_result	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_calls_invite	send	callInvite	op_id	checked (error string)	call_send_result	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_calls_answer	send	callAnswer	op_id	checked (error string)	call_send_result	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_calls_negotiate	send	callNegotiate	op_id	checked (error string)	call_send_result	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_calls_stream_metadata	send	callStreamMetadata	op_id	checked (error string)	call_send_result	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_calls_reject	send	callReject	op_id	checked (error string)	call_send_result	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_calls_hangup	send	callHangup	op_id	checked (error string)	call_send_result	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_calls_select_answer	send	callSelectAnswer	op_id	checked (error string)	call_send_result	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_calls_rtc_decline	send	callRtcDecline	op_id	checked (error string)	call_send_result	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_calls_set_media_capable	sub	applyPerHandleSettings/setCallMediaCapable	none	IGNORED (legacy contract: n/a (synchronous config))	n/a (synchronous config)	lifecycle+room	none (no poll event)	ffi-wrapper-contract	Continuous subscription; consumers reject stale generations after close/switch.
mx_rust_calls_candidates	send	callCandidates	op_id	checked (error string)	call_send_result	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_calls_turn_servers	accepted	requestCallTurnServers	op_id	checked (error string)	call_turn_servers	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_rtc_session	accepted	rtcSession	op_id	checked (error string)	rtc_session	lifecycle	handleRoomCommandEvent	operation-ledger	Correlated one-shot read on the reserved command lane; rtc_session is the typed success, and a generic outcome without it emits rtcSessionReadFailed keyed by op_id and admitted room.
mx_rust_rtc_transports	accepted	rtcTransports	op_id	checked (error string)	rtc_transports	lifecycle	handleRoomCommandEvent	operation-ledger	Correlated one-shot read; rtc_transports is the typed terminal on the reserved command lane.
mx_rust_rtc_notify	send	rtcNotify	op_id	checked (error string)	rtc_send_result	lifecycle+room	handleRoomCommandEvent	operation-ledger	Correlated typed send; completion is rtc_send_result keyed by op_id.
mx_rust_rtc_send_call_reaction	send	rtcSendCallReaction	op_id	checked (error string)	rtc_send_result	lifecycle+room	handleRoomCommandEvent	operation-ledger	Correlated typed send; completion is rtc_send_result keyed by op_id.
mx_rust_rtc_set_hand	send	rtcSetHandRaised	op_id	checked (error string)	rtc_hand_result	lifecycle+room	handleRoomCommandEvent	operation-ledger	Correlated typed send; completion is rtc_hand_result keyed by op_id.
mx_rust_rtc_read_hands	accepted	rtcReadRaisedHands	op_id	checked (error string)	rtc_hands	lifecycle	handleRoomCommandEvent	operation-ledger	Correlated one-shot read; rtc_hands is the typed success, and generic outcomes without hands data emit rtcHandsReadFailed keyed by op_id and admitted room.
mx_rust_rtc_sticky_view	accepted	rtcStickyView	op_id	checked (error string)	rtc_sticky_view	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_rtc_publish_membership	send	rtcPublishMembership	op_id	checked (error string)	rtc_membership_published	lifecycle+room	handleRoomCommandEvent	operation-ledger	Correlated typed send; rtc_membership_published is the terminal on the reserved command lane, including preamble refusals.
mx_rust_rtc_restart_delayed_leave	send	rtcRestartDelayedLeave	op_id	checked (error string)	rtc_delayed_updated	lifecycle+room	handleRoomCommandEvent	operation-ledger	Correlated typed send; rtc_delayed_updated is the terminal on the reserved command lane.
mx_rust_rtc_retract_membership	send	rtcRetractMembership	op_id	checked (error string)	rtc_membership_retracted	lifecycle+room	handleRoomCommandEvent	operation-ledger	Correlated typed send; rtc_membership_retracted is the terminal on the reserved command lane, including the superseded preamble.
mx_rust_rtc_send_media_key	send	rtcSendMediaKey	op_id	checked (error string)	rtc_key_sent	lifecycle+room	handleRoomCommandEvent	operation-ledger	Correlated typed send; rtc_key_received is the inbound subscription, not its completion.
mx_rust_handoff_begin	control	callHandoffBegin	none	checked (error string)	n/a (local binding)	lifecycle	none (no poll event)	ffi-wrapper-contract	Installs the one handoff binding for this bridge; no terminal event by design.
mx_rust_handoff_finish	control	callHandoffFinish	none	checked (error string)	n/a (local tombstone)	lifecycle	none (no poll event)	ffi-wrapper-contract	Retires the binding and tombstones its handoff id; no terminal event by design.
mx_rust_handoff_send	send	callHandoffSend	op_id	checked (error string)	call_handoff_sent	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	SDK-owned Olm to-device send path; the outcome carries ok and category, and a non-refusal failure is indeterminate.
mx_rust_sfu_connect	sub	sfuConnect	op_id	checked (error string)	sfu_state, sfu_joined, sfu_participants, sfu_track_published, sfu_speakers, sfu_quality, sfu_server_mute	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	Continuous subscription; consumers reject stale generations after close/switch.
mx_rust_sfu_connect_many	sub	sfuConnectMany	op_id	checked (error string)	sfu_state, sfu_joined, sfu_participants	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	Continuous subscription; consumers reject stale generations after close/switch.
mx_rust_sfu_local_description_for	sub	sfuLocalDescriptionFor	generation	IGNORED (legacy contract: sfu_remote_description (peer); sfu_state)	sfu_remote_description (peer); sfu_state	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	Continuous subscription; consumers reject stale generations after close/switch.
mx_rust_sfu_local_candidate_for	sub	sfuLocalCandidateFor	generation	IGNORED (legacy contract: sfu_remote_candidate (peer); sfu_state)	sfu_remote_candidate (peer); sfu_state	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	Continuous subscription; consumers reject stale generations after close/switch.
mx_rust_sfu_local_description	sub	sfuLocalDescription	none	IGNORED (legacy contract: sfu_remote_description (peer); sfu_state)	sfu_remote_description (peer); sfu_state	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	Continuous subscription; consumers reject stale generations after close/switch.
mx_rust_sfu_local_candidate	sub	sfuLocalCandidate	none	IGNORED (legacy contract: sfu_remote_candidate (peer); sfu_state)	sfu_remote_candidate (peer); sfu_state	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	Continuous subscription; consumers reject stale generations after close/switch.
mx_rust_sfu_add_track	sub	sfuAddTrack	none	IGNORED (legacy contract: sfu_track_published)	sfu_track_published	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	Continuous subscription; consumers reject stale generations after close/switch.
mx_rust_sfu_add_track_for	sub	sfuAddTrackFor	generation	IGNORED (legacy contract: sfu_track_published)	sfu_track_published	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	Continuous subscription; consumers reject stale generations after close/switch.
mx_rust_sfu_add_share_backup_for	sub	sfuAddShareWithBackupFor	generation	IGNORED (legacy contract: sfu_track_published)	sfu_track_published	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	Continuous subscription; consumers reject stale generations after close/switch.
mx_rust_sfu_mute_track	sub	sfuMuteTrack	none	IGNORED (legacy contract: sfu_server_mute)	sfu_server_mute	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	Continuous subscription; consumers reject stale generations after close/switch.
mx_rust_sfu_mute_track_for	sub	sfuMuteTrackFor	generation	IGNORED (legacy contract: sfu_server_mute)	sfu_server_mute	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	Continuous subscription; consumers reject stale generations after close/switch.
mx_rust_sfu_disconnect	sub	sfuDisconnect	none	IGNORED (legacy contract: sfu_state (closed))	sfu_state (closed)	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	Continuous subscription; consumers reject stale generations after close/switch.
mx_rust_delete_devices	accepted	deleteDevices	op_id	checked (error string)	device_delete_result / uia_required	lifecycle	routeTypedOperationTerminal + handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event; UIA challenges retain the same operation guard until completion or cancellation.
mx_rust_uia_submit_password	accepted	uiaSubmitPassword	uia_id	checked (error string)	device_delete_result / password_change_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_uia_cancel	control	uiaCancel	uia_id	n/a (no terminal)	n/a (control)	none	none (no poll event)	ffi-wrapper-contract	Synchronous control; no terminal event by design.
mx_rust_oauth_management_url	accepted	requestOAuthManagementUrl	op_id	checked (error string)	oauth_management_url	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_change_password	accepted	changePassword	op_id	checked (error string)	password_change_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_password_change_probe	accepted	probePasswordChange	op_id	checked (error string)	password_change_probe	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_account_probe	accepted	probeAccountManagement	op_id	checked (error string)	account_probe	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_account_emails	accepted	listAccountEmails	op_id	checked (error string)	account_emails	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_email_token_request	accepted	requestEmailToken	op_id	checked (error string)	email_token_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_add_email	accepted	addEmail	op_id	checked (error string)	email_add_result / uia_required	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event; a password challenge parks in the shared UIA slot and is answered via mx_rust_uia_submit_password.
mx_rust_delete_email	accepted	deleteEmail	op_id	checked (error string)	email_delete_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_deactivate_account	accepted	deactivateAccount	op_id	checked (error string)	account_deactivate_result / uia_required	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event; a password challenge parks in the shared UIA slot and is answered via mx_rust_uia_submit_password.
mx_rust_homeserver_info	accepted	requestHomeserverInfo	op_id	checked (error string)	homeserver_info	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_account_data_listing	accepted	requestAccountDataListing	op_id	checked (error string)	account_data_listing	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_event_cache_clear	accepted	clearEventCache	op_id	checked (error string)	event_cache_cleared	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_user_clients	accepted	requestUserClients	op_id	checked (error string)	user_clients	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_search_messages	accepted	searchMessages	op_id	checked (error string)	message_search_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_space_children	accepted	requestSpaceChildren	op_id	checked (error string)	space_children_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_cancel_space_children	control	cancelSpaceChildren	op_id	n/a (no terminal)	n/a (no answer follows; late result dropped by op id)	none	none (no poll event)	ffi-wrapper-contract	Synchronous control; no terminal event by design.
mx_rust_add_room_to_space	accepted	addRoomToSpace	op_id	checked (error string)	space_child_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_set_space_child_order	accepted	setSpaceChildOrder	op_id	checked (error string)	space_child_order_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_set_space_child_suggested	accepted	setSpaceChildSuggested	op_id	checked (error string)	space_child_suggested_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_remove_room_from_space	accepted	removeRoomFromSpace	op_id	checked (error string)	space_child_removed_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_timeline_send_attachment	send	sendAttachment	op_id	checked (error string)	SDK timeline_diff; timeline_send_failed	lifecycle+room	handleRustEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_timeline_send_video	send	sendVideo	op_id	checked (error string)	SDK timeline_diff; timeline_send_failed	lifecycle+room	handleRustEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_send_spoiler_media	send	mediaUpload	op_id	checked (error string)	attachment_send_result	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_timeline_send_image	send	sendImageWithThumbnail	op_id	checked (error string)	SDK timeline_diff; timeline_send_failed	lifecycle+room	handleRustEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_thread_send_image	send	sendThreadImageWithThumbnail	op_id	checked (error string)	attachment_send_result	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_timeline_send_voice	send	sendVoiceMessage	op_id	checked (error string)	SDK timeline_diff; timeline_send_failed	lifecycle+room	handleRustEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_thread_send_voice	send	sendThreadVoiceMessage	op_id	checked (error string)	attachment_send_result	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_timeline_send_attachment_bytes	send	sendAttachmentBytes/sendCaptionedAttachmentBytes	op_id	checked (error string)	SDK timeline_diff; timeline_send_failed	lifecycle+room	handleRustEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_thread_send_attachment	send	sendThreadAttachment	op_id	checked (error string)	attachment_send_result	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_thread_send_video	send	sendThreadVideo	op_id	checked (error string)	attachment_send_result	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_thread_send_attachment_bytes	send	sendCaptionedAttachmentBytes/sendThreadAttachmentBytes	op_id	checked (error string)	attachment_send_result	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	SDK-owned send path; completion is the SDK timeline/attachment result.
mx_rust_media_fetch	accepted	fetchMedia	op_id	checked (error string)	account_pref, account_pref_failed, account_pref_written, media_failed, media_ready	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_media_fetch_mxc	accepted	fetchMxcThumbnail	op_id	checked (error string)	media_failed, media_ready	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_link_media_fetch	accepted	fetchLinkMedia	op_id	checked (error string)	media_failed, media_ready	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_media_cancel	control	cancelMediaFetch	op_id	n/a (no terminal)	n/a (control)	none	none (no poll event)	ffi-wrapper-contract	Synchronous control; no terminal event by design.
mx_rust_media_take	sync	handleMediaReady/handleRoomCommandEvent	none	n/a (synchronous)	n/a (synchronous value)	none	none (no poll event)	ffi-wrapper-contract	Synchronous value; no operation identity or poll event.
mx_rust_media_free	control	handleMediaReady/handleRoomCommandEvent	none	n/a (no terminal)	n/a (control)	none	none (no poll event)	ffi-wrapper-contract	Synchronous control; no terminal event by design.
mx_rust_fetch_upload_limit	accepted	handleRustEvent	none (bridge-global; additive entry point required)	IGNORED (legacy contract: upload_limit)	upload_limit	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_shutdown_tasks	sync	logout/retireRustHandleAsync	none	n/a (synchronous)	n/a (synchronous)	none	none (no poll event)	ffi-wrapper-contract	Synchronous value; no operation identity or poll event.
mx_rust_final_session_tokens	sync	handleRustEvent/retireRustHandleAsync/retryRotatedTokenWrite	none	n/a (synchronous)	n/a (synchronous value)	none	none (no poll event)	ffi-wrapper-contract	Synchronous value; no operation identity or poll event.
mx_rust_session_tokens_persisted	auth	handleRustEvent/reconcileAdoptedTokens	generation	checked (error string)	n/a (releases Rust wait; no event)	lifecycle	none (no poll event)	ffi-wrapper-contract	Lifecycle/auth flow; completion is the named login/logout event or a synchronous lifetime action.
mx_rust_token_ledger_retain	auth	retireRustHandleAsync	none	checked (error string)	n/a (returns ledger handle)	lifecycle	none (no poll event)	ffi-wrapper-contract	Lifecycle/auth flow; completion is the named login/logout event or a synchronous lifetime action.
mx_rust_token_ledger_latest	sync	retireRustHandleAsync	none	n/a (synchronous)	n/a (synchronous value)	none	none (no poll event)	ffi-wrapper-contract	Synchronous value; no operation identity or poll event.
mx_rust_token_ledger_release	auth	retireRustHandleAsync	none	checked (error string)	n/a (releases ledger handle)	lifecycle	none (no poll event)	ffi-wrapper-contract	Lifecycle/auth flow; completion is the named login/logout event or a synchronous lifetime action.
mx_rust_supports_e2ee	sync	rustSupportsE2ee	none	n/a (synchronous)	n/a (synchronous value)	none	none (no poll event)	ffi-wrapper-contract	Synchronous value; no operation identity or poll event.
mx_rust_free_cstring	control	?	none	n/a (no terminal)	n/a (control)	none	none (no poll event)	ffi-wrapper-contract	Synchronous control; no terminal event by design.
mx_rust_labs_enable	auth	RustBridgeApi	none	checked (error string)	n/a (process-wide flag)	lifecycle	none (no poll event)	ffi-wrapper-contract	Lifecycle/auth flow; completion is the named login/logout event or a synchronous lifetime action.
mx_rust_labs_active	sync	RustBridgeApi	none	n/a (synchronous)	n/a (synchronous value)	none	none (no poll event)	ffi-wrapper-contract	Synchronous value; no operation identity or poll event.
mx_rust_handle_serial	sync	RustBridgeApi	none	n/a (synchronous)	n/a (synchronous value)	none	none (no poll event)	ffi-wrapper-contract	Synchronous value; no operation identity or poll event.
mx_rust_create_background	auth	RustBridgeApi	none	null handle on refusal	n/a (returns handle)	lifecycle	none (no poll event)	ffi-wrapper-contract	Synchronous background handle construction; destruction releases its owned state.
mx_rust_bg_poll	sync	RustBridgeApi	none	n/a (synchronous)	n/a (synchronous value)	none	none (no poll event)	ffi-wrapper-contract	Synchronous value; no operation identity or poll event.
mx_rust_bg_take	sync	RustBridgeApi	none	n/a (synchronous)	n/a (synchronous value)	none	none (no poll event)	ffi-wrapper-contract	Synchronous value; no operation identity or poll event.
mx_rust_bg_take_session_state	sync	RustBridgeApi	none	n/a (synchronous)	n/a (synchronous value)	none	none (no poll event)	ffi-wrapper-contract	Synchronous value; no operation identity or poll event.
mx_rust_bg_set_local_rules	auth	RustBridgeApi	none	checked (error string)	n/a (synchronous config)	lifecycle	none (no poll event)	ffi-wrapper-contract	Synchronous update of the background notification rules; no account-data write or completion event.
mx_rust_bg_set_send_queue_enabled	auth	RustBridgeApi	none	checked (error string)	n/a (asynchronous SDK queue configuration)	lifecycle	none (no poll event)	ffi-wrapper-contract	Lifecycle configuration applied by a tracked task to the existing SDK queue; no one-shot result event.
mx_rust_bg_promote	sync	adoptLiveSession	none	n/a (synchronous)	n/a (synchronous value)	none	none (no poll event)	ffi-wrapper-contract	Synchronous value; no operation identity or poll event.
mx_rust_take_custody	sync	reconcileAdoptedTokens	none	n/a (synchronous)	n/a (synchronous value)	none	none (no poll event)	ffi-wrapper-contract	Synchronous value; no operation identity or poll event.
mx_rust_store_any_held	sync	RustBridgeApi	none	n/a (synchronous)	n/a (synchronous value)	none	none (no poll event)	ffi-wrapper-contract	Synchronous value; no operation identity or poll event.
mx_rust_space_community	accepted	spaceCommunityAction	op_id	checked (error string)	space_community_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	One-shot accepted operation answered by its named poll event.
mx_rust_timeline_view_open	sub	openRoomView	room_id	checked (error string)	timeline_reset, timeline_diff, timeline_pagination, timeline_error, timeline_closed, identity_warnings	lifecycle+room	handleRustEvent	ffi-wrapper-contract	Continuous subscription; consumers reject stale generations after close/switch.
mx_rust_identity_warning_binding	sync	identityWarningBinding	room_id	checked (error string)	n/a (synchronous value)	lifecycle+room	none (no poll event)	ffi-wrapper-contract	Synchronous binding read; identity_warnings events are matched to it.
mx_rust_timeline_view_close	sub	closeRoomView/reopenRoomView	none	IGNORED (legacy contract: n/a (subscription drop; stale lists rejected by generation))	n/a (subscription drop; stale lists rejected by generation)	lifecycle+room	none (no poll event)	ffi-wrapper-contract	Continuous subscription; consumers reject stale generations after close/switch.
mx_rust_thread_view_open	sub	openThreadView	room_id	checked (error string)	thread_reset, thread_diff, thread_pagination, thread_error	lifecycle+room	handleRustEvent	ffi-wrapper-contract	Continuous subscription; consumers reject stale generations after close/switch.
mx_rust_thread_view_close	sub	closeThreadView	none	IGNORED (legacy contract: n/a (subscription drop; stale lists rejected by generation))	n/a (subscription drop; stale lists rejected by generation)	lifecycle+room	none (no poll event)	ffi-wrapper-contract	Continuous subscription; consumers reject stale generations after close/switch.
mx_rust_identity_pin	accepted	pinIdentity	op_id	checked (error string)	identity_action_result / op_outcome	lifecycle+user	handleRustEvent	identity-review-qml	One-shot accepted operation answered by its correlated outcome.
mx_rust_identity_withdraw_verification	accepted	withdrawIdentityVerification	op_id	checked (error string)	identity_action_result / op_outcome	lifecycle+user	handleRustEvent	identity-review-qml	One-shot accepted operation answered by its correlated outcome.
mx_rust_room_redact_own_scheduled	accepted	requestScheduledOwnRedaction	op_id	checked (status)	scheduled_redaction_finished	lifecycle+room	handleRustEvent	ffi-wrapper-contract	Redacts one owned event after admission.
mx_rust_outbox_snapshot	accepted	requestOutboxSnapshot	op_id	checked (error string)	outbox_update	lifecycle	handleRustEvent	ffi-wrapper-contract	Reads the active account queue.
mx_rust_outbox_retry	accepted	retryOutboxItem	op_id	checked (error string)	outbox_update	lifecycle+room	handleRustEvent	ffi-wrapper-contract	Retries an existing SDK queue item; it never creates a new send or a second queue.
mx_rust_outbox_cancel	accepted	cancelOutboxItem	op_id	checked (error string)	outbox_update	lifecycle+room	handleRustEvent	ffi-wrapper-contract	Cancels an existing SDK queue item.
mx_rust_report_room	accepted	reportRoom	op_id	checked (error string)	report_room_result	lifecycle+room	handleRoomCommandEvent	ffi-wrapper-contract	Submits a room report.
mx_rust_report_user	accepted	reportUser	op_id	checked (error string)	report_user_result	lifecycle	handleRoomCommandEvent	ffi-wrapper-contract	Submits a user report.
mx_rust_set_store_protection	control	applyStoreProtection	none	checked (error string)	n/a (synchronous config)	lifecycle	none (no poll event)	ffi-wrapper-contract	Records the store protection preference before opening.
mx_rust_set_store_key	control	applyStoreProtection	none	checked (error string)	n/a (synchronous config)	lifecycle	none (no poll event)	ffi-wrapper-contract	Copies one typed store key into the opening handle.
mx_rust_set_search_store_key	control	applySearchStoreKey	none	checked (error string)	n/a (synchronous config)	lifecycle	none (no poll event)	ffi-wrapper-contract	Copies the search key and protection decision before index use.
mx_rust_store_maintenance_begin	control	setStoreMaintenance	none	checked (status)	n/a (synchronous admission)	maintenance_generation	none (no poll event)	ffi-wrapper-contract	Begins store-migration maintenance for one generation; a live call refuses before admission.
mx_rust_store_maintenance_admit	control	admitMaintenanceOp	none	checked (status)	n/a (synchronous admission)	maintenance_generation	none (no poll event)	ffi-wrapper-contract	Admits one operation token under maintenance; a non-zero status drops the tracked op.
mx_rust_store_maintenance_settle	control	settleMaintenanceOp	none	IGNORED (synchronous status)	n/a (synchronous settle)	maintenance_generation	none (no poll event)	ffi-wrapper-contract	Settles one admitted maintenance token once; a stale token settles nothing.
mx_rust_store_maintenance_abort	control	setStoreMaintenance/releaseStoreMaintenance	none	IGNORED (synchronous status)	n/a (synchronous release)	maintenance_generation	none (no poll event)	ffi-wrapper-contract	Aborts maintenance admission for the generation without touching accepted work.
mx_rust_store_maintenance_active	sync	storeMaintenanceActive	none	checked (status)	n/a (synchronous status)	maintenance_generation	none (no poll event)	ffi-wrapper-contract	Reports whether maintenance admission is active for the generation.
mx_rust_store_maintenance_quiesce	control	quiesceStoreMaintenance	none	checked (status)	n/a (synchronous reservation)	maintenance_generation	none (no poll event)	ffi-wrapper-contract	Reserves the store only after owners release; refusals leave ordinary admission restored by the caller.
mx_rust_store_maintenance_release	control	releaseStoreMaintenance	none	IGNORED (synchronous status)	n/a (synchronous release)	maintenance_generation	none (no poll event)	ffi-wrapper-contract	Releases the maintenance reservation for the store path, owner serial and generation.
mx_rust_store_protection_plan	sync	applyStoreProtection	none	n/a (synchronous)	n/a (synchronous value)	lifecycle	none (no poll event)	ffi-wrapper-contract	Describes the next store open without creating keys.
mx_rust_store_protection_state	sync	storeProtectionState	none	n/a (synchronous)	n/a (synchronous value)	lifecycle	none (no poll event)	ffi-wrapper-contract	Describes protection established by the last store open.
mx_rust_rtc_check_media_key_envelope	sync	RtcBridgePayloadTest	none	n/a (synchronous)	n/a (synchronous value)	none	none (no poll event)	ffi-wrapper-contract	Validates the shared Rust and C++ media-key envelope fixtures.
mx_rust_drain_room_actions	control	drainShutdownActions	none	n/a (synchronous report)	n/a (synchronous report)	lifecycle	none (no poll event)	ffi-wrapper-contract	Drains the tracked room actions before stopping the session.
```
<!-- ffi-inventory:end -->

## Ignored-return sites

Each row is one `takeRustString(mx_rust_*...)` statement whose value is discarded. `legacy-contract`
rows are the risk: the only completion is the named asynchronous event. `fire-and-forget` rows have
no caller waiting on a terminal. This is an explicit list, not a wildcard allow-list.

Format: `file ffi_function wrapper category legacy_contract`.

<!-- ffi-ignored-returns:begin -->
```tsv
src/matrix/RustSdkMatrixClient.cpp	mx_rust_set_media_store_key	applyMediaStoreKey	fire-and-forget	none (no poll event; synchronous path)
src/matrix/RustSdkMatrixClient.cpp	mx_rust_send_typing	retireRustHandleAsync	legacy-contract	typing_sent
src/matrix/RustSdkMatrixClient.cpp	mx_rust_set_receipt_privacy	applyPerHandleSettings	fire-and-forget	none (no poll event; synchronous path)
src/matrix/RustSdkMatrixClient.cpp	mx_rust_timeline_set_threads_in_live	applyPerHandleSettings	fire-and-forget	none (no poll event; synchronous path)
src/matrix/RustSdkMatrixClient.cpp	mx_rust_set_unthreaded_receipts	applyPerHandleSettings	fire-and-forget	none (no poll event; synchronous path)
src/matrix/RustSdkMatrixClient.cpp	mx_rust_search_index_all_hold	applyPerHandleSettings	fire-and-forget	none (no poll event; synchronous path)
src/matrix/RustSdkMatrixClient.cpp	mx_rust_calls_set_media_capable	applyPerHandleSettings	fire-and-forget	none (no poll event; synchronous path)
src/matrix/RustSdkMatrixClient.cpp	mx_rust_oauth_abort	startOAuthAttempt	fire-and-forget	none (no poll event; synchronous path)
src/matrix/RustSdkMatrixClient.cpp	mx_rust_oauth_abort	startOAuthAttempt	fire-and-forget	none (no poll event; synchronous path)
src/matrix/RustSdkMatrixClient.cpp	mx_rust_oauth_abort	cancelOAuthLogin	fire-and-forget	none (no poll event; synchronous path)
src/matrix/RustSdkMatrixClient.cpp	mx_rust_cancel_login	cancelPasswordLogin	fire-and-forget	none (no poll event; synchronous path)
src/matrix/RustSdkMatrixClient.cpp	mx_rust_sso_providers	requestSsoProviders	legacy-contract	sso_providers
src/matrix/RustSdkMatrixClient.cpp	mx_rust_sso_abort	beginSsoLogin	fire-and-forget	none (no poll event; synchronous path)
src/matrix/RustSdkMatrixClient.cpp	mx_rust_sso_abort	beginSsoLogin	fire-and-forget	none (no poll event; synchronous path)
src/matrix/RustSdkMatrixClient.cpp	mx_rust_sso_abort	cancelSsoLogin	fire-and-forget	none (no poll event; synchronous path)
src/matrix/RustSdkMatrixClient.cpp	mx_rust_send_typing	logout	legacy-contract	typing_sent
src/matrix/RustSdkMatrixClient.cpp	mx_rust_oauth_logout	logout	legacy-contract	logged_out
src/matrix/RustSdkMatrixClient.cpp	mx_rust_policy_check	checkPolicyEntity	legacy-contract	policy_check
src/matrix/RustSdkMatrixClient.cpp	mx_rust_qr_login_cancel	qrLoginCancel	fire-and-forget	none (no poll event; synchronous path)
src/matrix/RustSdkMatrixClient.cpp	mx_rust_thread_close	closeThread	legacy-contract	thread_closed
src/matrix/RustSdkMatrixClient.cpp	mx_rust_query_crypto_health	queryCryptoHealth	legacy-contract	crypto_health
src/matrix/RustSdkMatrixClient.cpp	mx_rust_list_devices	requestDeviceList	legacy-contract	device_list
src/matrix/RustSdkMatrixClient.cpp	mx_rust_thread_list_close	closeThreadList	fire-and-forget	none (no poll event; synchronous path)
src/matrix/RustSdkMatrixClient.cpp	mx_rust_thread_list_paginate	paginateThreadList	legacy-contract	thread_list_reset
src/matrix/RustSdkMatrixClient.cpp	mx_rust_thread_subscription_query	queryThreadSubscription	legacy-contract	thread_subscription_state
src/matrix/RustSdkMatrixClient.cpp	mx_rust_thread_set_subscribed	setThreadSubscribed	legacy-contract	thread_subscription_result
src/matrix/RustSdkMatrixClient.cpp	mx_rust_context_close	closeEventContext	legacy-contract	context_closed
src/matrix/RustSdkMatrixClient.cpp	mx_rust_timeline_close	closeRoomTimeline	legacy-contract	timeline_closed
src/matrix/RustSdkMatrixClient.cpp	mx_rust_timeline_view_close	closeRoomView	fire-and-forget	none (no poll event; subscription drop)
src/matrix/RustSdkMatrixClient.cpp	mx_rust_timeline_view_close	reopenRoomView	fire-and-forget	none (no poll event; subscription drop)
src/matrix/RustSdkMatrixClient.cpp	mx_rust_thread_view_close	closeThreadView	fire-and-forget	none (no poll event; subscription drop)
src/matrix/RustSdkMatrixClient.cpp	mx_rust_fetch_upload_limit	handleRustEvent	legacy-contract	upload_limit
src/matrix/RustSdkMatrixClient.cpp	mx_rust_resync_rooms	handleRustEvent	legacy-contract	room_list_reset
src/matrix/RustSdkMatrixClient.cpp	mx_rust_fetch_unread_events	flushHighlightGaps	legacy-contract	unread_fetch_done
src/matrix/RustSdkMatrixClient.cpp	mx_rust_resync_rooms	requestRoomListReset	legacy-contract	room_list_reset
src/matrix/RustSdkMatrixClient.cpp	mx_rust_request_room_directory_visibility	requestRoomDirectoryVisibility	legacy-contract	room_directory_visibility
src/matrix/RustSdkMatrixClient.cpp	mx_rust_probe_delayed_events	probeDelayedEvents	legacy-contract	delayed_events_support
src/matrix/RustSdkMatrixClient.cpp	mx_rust_probe_report_support	probeReportSupport	legacy-contract	report_support
src/matrix/RustSdkMatrixClient.cpp	mx_rust_request_edit_history	requestEditHistory	legacy-contract	message_edit_history
src/matrix/RustSdkMatrixClient.cpp	mx_rust_cancel_room_search_index	cancelRoomSearchIndex	fire-and-forget	none (no poll event; synchronous path)
src/matrix/RustSdkMatrixClient.cpp	mx_rust_search_index_forget_event	forgetIndexedEvent	fire-and-forget	none (no poll event; synchronous path)
src/matrix/RustSdkMatrixClient.cpp	mx_rust_search_index_forget_room	forgetIndexedRoom	fire-and-forget	none (no poll event; synchronous path)
src/matrix/RustSdkMatrixClient.cpp	mx_rust_search_index_all_hold	setIndexAllHold	fire-and-forget	none (no poll event; synchronous path)
src/matrix/RustSdkMatrixClient.cpp	mx_rust_request_room_versions	requestRoomVersions	legacy-contract	room_versions
src/matrix/RustSdkMatrixClient.cpp	mx_rust_sfu_local_description_for	sfuLocalDescriptionFor	legacy-contract	sfu_remote_description
src/matrix/RustSdkMatrixClient.cpp	mx_rust_sfu_local_candidate_for	sfuLocalCandidateFor	legacy-contract	sfu_remote_candidate
src/matrix/RustSdkMatrixClient.cpp	mx_rust_sfu_local_description	sfuLocalDescription	legacy-contract	sfu_remote_description
src/matrix/RustSdkMatrixClient.cpp	mx_rust_sfu_local_candidate	sfuLocalCandidate	legacy-contract	sfu_remote_candidate
src/matrix/RustSdkMatrixClient.cpp	mx_rust_sfu_add_track	sfuAddTrack	legacy-contract	sfu_track_published
src/matrix/RustSdkMatrixClient.cpp	mx_rust_sfu_add_track_for	sfuAddTrackFor	legacy-contract	sfu_track_published
src/matrix/RustSdkMatrixClient.cpp	mx_rust_sfu_add_share_backup_for	sfuAddShareWithBackupFor	legacy-contract	sfu_track_published
src/matrix/RustSdkMatrixClient.cpp	mx_rust_sfu_mute_track	sfuMuteTrack	legacy-contract	sfu_server_mute
src/matrix/RustSdkMatrixClient.cpp	mx_rust_sfu_mute_track_for	sfuMuteTrackFor	legacy-contract	sfu_server_mute
src/matrix/RustSdkMatrixClient.cpp	mx_rust_sfu_disconnect	sfuDisconnect	legacy-contract	sfu_state
src/matrix/RustSdkMatrixClient.cpp	mx_rust_calls_set_media_capable	setCallMediaCapable	fire-and-forget	none (no poll event; synchronous path)
src/matrix/RustSdkMatrixClient.cpp	mx_rust_uia_cancel	uiaCancel	fire-and-forget	none (no poll event; synchronous path)
src/matrix/RustSdkMatrixClient.cpp	mx_rust_cancel_space_children	cancelSpaceChildren	fire-and-forget	none (no poll event; synchronous path)
```
<!-- ffi-ignored-returns:end -->

## Exclusions

Nothing is excluded from the inventory: every declaration has a row. `sync` and `control` rows are
non-asynchronous and carry a concrete reason in their `note` column, because they have no poll event
to map. The two `poll_event`/`poll_command_event` drains are synchronous by design; they are the
transport, not operations. Handle constructors/destructors and one-shot probes return their value
synchronously and are covered by the same rule.

## Residual async identities

This block names every non-sync row without a bridge operation id and every correlated row whose note
starts with `BLOCKING completion gap:`. An operation id on the normal result does not by itself
prove that refusal, panic or delivery failure can reach the consumer.

`blocking-follow-up` is unresolved work, not a completed outcome adapter. Those rows without a
usable identity need additive operation-aware companion entry points under the reviewed ABI
contract (domain specification 4.1). The three outbox rows already have `op_id` and are not
residual: `request_outbox` refuses synchronously with a checked error string, and the normal
`outbox_update` answer carries the same `op_id`. `sdk-send` rows complete through the SDK's
own transaction or timeline identity and never enter a bridge-owned send queue.

Format: `name kind identity disposition`.

<!-- ffi-residuals:begin -->
```tsv
mx_rust_profile_lock_held	auth	none	lifecycle
mx_rust_create	auth	none	lifecycle
mx_rust_destroy	auth	none	lifecycle
mx_rust_set_session_file	auth	none	lifecycle
mx_rust_login	auth	none	lifecycle
mx_rust_cancel_login	auth	none	lifecycle
mx_rust_restore_from_file	auth	none	lifecycle
mx_rust_restore	auth	none	lifecycle
mx_rust_logout	auth	none	lifecycle
mx_rust_oauth_bootstrap_create	auth	none	lifecycle
mx_rust_oauth_begin	auth	none	lifecycle
mx_rust_oauth_finish	auth	none	lifecycle
mx_rust_oauth_abort	auth	none	lifecycle
mx_rust_oauth_restore	auth	none	lifecycle
mx_rust_oauth_logout	auth	none (event id absent; account lifecycle scopes it)	lifecycle
mx_rust_revoke_refused_sign_in	auth	none	lifecycle
mx_rust_whoami_probe	auth	none	lifecycle
mx_rust_sso_begin	auth	none	lifecycle
mx_rust_sso_finish	auth	none	lifecycle
mx_rust_sso_abort	auth	none	lifecycle
mx_rust_start_sync	auth	none	lifecycle
mx_rust_stop_sync	auth	none	lifecycle
mx_rust_send_typing	accepted	none (typing_sent carries no room id; additive entry point required)	blocking-follow-up
mx_rust_send_read_receipt	accepted	room_id only (no op id; additive entry point required)	blocking-follow-up
mx_rust_set_fully_read_marker	accepted	room_id only (no op id; additive entry point required)	blocking-follow-up
mx_rust_set_receipt_privacy	sub	none	subscription
mx_rust_set_marked_unread	accepted	room_id only (no op id; additive entry point required)	blocking-follow-up
mx_rust_mark_room_read	accepted	room_id only (no op id; additive entry point required)	blocking-follow-up
mx_rust_set_room_favourite	accepted	room_id only (no op id; additive entry point required)	blocking-follow-up
mx_rust_set_room_low_priority	accepted	room_id only (no op id; additive entry point required)	blocking-follow-up
mx_rust_set_room_archived	accepted	room_id only (no op id; additive entry point required)	blocking-follow-up
mx_rust_set_room_notification_mode	accepted	room_id only (no op id; additive entry point required)	blocking-follow-up
mx_rust_clear_room_notification_mode	accepted	room_id only (no op id; additive entry point required)	blocking-follow-up
mx_rust_thread_participants	accepted	room_id only (no op id; additive entry point required)	blocking-follow-up
mx_rust_remove_message_edits	accepted	room_id only (no op id; additive entry point required)	blocking-follow-up
mx_rust_get_room_notification_mode	accepted	room_id only (no op id; additive entry point required)	blocking-follow-up
mx_rust_refresh_room_notification_modes	accepted	none (bridge-global; additive entry point required)	blocking-follow-up
mx_rust_accept_invite	accepted	room_id only (no op id; additive entry point required)	blocking-follow-up
mx_rust_reject_invite	accepted	room_id only (no op id; additive entry point required)	blocking-follow-up
mx_rust_resync_rooms	accepted	none (bridge-global; additive entry point required)	blocking-follow-up
mx_rust_recover_from_backup	accepted	none (bridge-global; additive entry point required)	blocking-follow-up
mx_rust_acknowledge_interrupted_setup	auth	none	lifecycle
mx_rust_check_own_identity_key	accepted	none (bridge-global; additive entry point required)	blocking-follow-up
mx_rust_check_resumed_device_key	accepted	none (bridge-global; additive entry point required)	blocking-follow-up
mx_rust_query_crypto_health	accepted	none (bridge-global; additive entry point required)	blocking-follow-up
mx_rust_request_missing_secrets	accepted	none (bridge-global; additive entry point required)	blocking-follow-up
mx_rust_import_room_keys	job	none (bridge-global; additive entry point required)	blocking-follow-up
mx_rust_timeline_open	sub	room_id	subscription
mx_rust_timeline_reload_at_live	sub	room_id	subscription
mx_rust_timeline_set_threads_in_live	sub	none	subscription
mx_rust_timeline_set_show_hidden_events	sub	none	subscription
mx_rust_set_unthreaded_receipts	sub	none	subscription
mx_rust_timeline_close	sub	none	subscription
mx_rust_timeline_paginate_back	sub	room_id	subscription
mx_rust_timeline_send_text	send	SDK transaction/timeline identity (no bridge op id)	sdk-send
mx_rust_timeline_send_reply	send	SDK transaction/timeline identity (no bridge op id)	sdk-send
mx_rust_context_open	sub	room_id	subscription
mx_rust_context_close	sub	none	subscription
mx_rust_context_paginate	sub	room_id	subscription
mx_rust_thread_open	sub	room_id	subscription
mx_rust_thread_close	sub	none	subscription
mx_rust_thread_paginate_back	sub	room_id	subscription
mx_rust_thread_send_text	send	SDK transaction/timeline identity (no bridge op id)	sdk-send
mx_rust_list_devices	accepted	none (bridge-global; additive entry point required)	blocking-follow-up
mx_rust_timeline_retry_decryption	accepted	room_id only (no op id; additive entry point required)	blocking-follow-up
mx_rust_thread_list_open	sub	room_id	subscription
mx_rust_thread_list_close	sub	none	subscription
mx_rust_thread_list_paginate	sub	room_id	subscription
mx_rust_thread_subscription_query	accepted	room_id only (no op id; additive entry point required)	blocking-follow-up
mx_rust_thread_set_subscribed	accepted	room_id only (no op id; additive entry point required)	blocking-follow-up
mx_rust_timeline_edit	send	SDK transaction/timeline identity (no bridge op id)	sdk-send
mx_rust_timeline_toggle_reaction	send	SDK transaction/timeline identity (no bridge op id)	sdk-send
mx_rust_timeline_redact	send	SDK transaction/timeline identity (no bridge op id)	sdk-send
mx_rust_timeline_redact_other	send	SDK transaction/timeline identity (no bridge op id)	sdk-send
mx_rust_timeline_poll_response	send	SDK transaction/timeline identity (no bridge op id)	sdk-send
mx_rust_timeline_poll_end	send	SDK transaction/timeline identity (no bridge op id)	sdk-send
mx_rust_poll_reconcile	control	none (bridge-global; single-flight per lifecycle)	control
mx_rust_set_presence	sub	none	subscription
mx_rust_account_pref_read	accepted	none (bridge-global; additive entry point required)	blocking-follow-up
mx_rust_account_pref_write	accepted	none (bridge-global; additive entry point required)	blocking-follow-up
mx_rust_invite_policy_support	accepted	none (bridge-global; additive entry point required)	blocking-follow-up
mx_rust_stickers_send	send	SDK transaction/timeline identity (no bridge op id)	sdk-send
mx_rust_set_strict_device_trust	auth	none	lifecycle
mx_rust_set_keep_media	auth	none	lifecycle
mx_rust_set_event_cache_retention_days	auth	none	lifecycle
mx_rust_set_media_store_key	auth	none	lifecycle
mx_rust_set_network_route	auth	none	lifecycle
mx_rust_qr_login_cancel	control	none	control
mx_rust_handoff_begin	control	none	control
mx_rust_handoff_finish	control	none	control
mx_rust_request_room_directory_visibility	accepted	room_id only (no op id; additive entry point required)	blocking-follow-up
mx_rust_request_room_versions	accepted	none (bridge-global; additive entry point required)	blocking-follow-up
mx_rust_probe_delayed_events	accepted	none (bridge-global; additive entry point required)	blocking-follow-up
mx_rust_request_activity_seed	accepted	none (bridge-global; additive entry point required)	blocking-follow-up
mx_rust_fetch_unread_events	accepted	room_id only (no op id; additive entry point required)	blocking-follow-up
mx_rust_request_activity_seed_page	accepted	none (bridge-global; additive entry point required)	blocking-follow-up
mx_rust_request_edit_history	accepted	room_id only (no op id; additive entry point required)	blocking-follow-up
mx_rust_search_index_forget_event	control	none (control; no terminal by design)	control
mx_rust_search_index_forget_room	control	room_id only (control; no terminal by design)	control
mx_rust_search_index_clear	control	none (control; no terminal by design)	control
mx_rust_search_index_all_hold	sub	none	subscription
mx_rust_calls_set_media_capable	sub	none	subscription
mx_rust_sfu_local_description	sub	none	subscription
mx_rust_sfu_local_candidate	sub	none	subscription
mx_rust_sfu_add_track	sub	none	subscription
mx_rust_sfu_mute_track	sub	none	subscription
mx_rust_sfu_disconnect	sub	none	subscription
mx_rust_media_free	control	none	control
mx_rust_fetch_upload_limit	accepted	none (bridge-global; additive entry point required)	blocking-follow-up
mx_rust_token_ledger_retain	auth	none	lifecycle
mx_rust_token_ledger_release	auth	none	lifecycle
mx_rust_free_cstring	control	none	control
mx_rust_labs_enable	auth	none	lifecycle
mx_rust_create_background	auth	none	lifecycle
mx_rust_bg_set_local_rules	auth	none	lifecycle
mx_rust_bg_set_send_queue_enabled	auth	none	lifecycle
mx_rust_import_receipt_forget	control	none	control
mx_rust_probe_report_support	accepted	none (bridge-global; additive entry point required)	blocking-follow-up
mx_rust_timeline_view_open	sub	room_id	subscription
mx_rust_timeline_view_close	sub	none	subscription
mx_rust_thread_view_open	sub	room_id	subscription
mx_rust_thread_view_close	sub	none	subscription
mx_rust_set_store_protection	control	none	control
mx_rust_set_store_key	control	none	control
mx_rust_drain_room_actions	control	none	control
mx_rust_set_search_store_key	control	none	control
mx_rust_archive_media_free	control	none	control
mx_rust_archive_writer_abort	control	none	control
mx_rust_store_maintenance_begin	control	none	control
mx_rust_store_maintenance_admit	control	none	control
mx_rust_store_maintenance_settle	control	none	control
mx_rust_store_maintenance_abort	control	none	control
mx_rust_store_maintenance_quiesce	control	none	control
mx_rust_store_maintenance_release	control	none	control
```
<!-- ffi-residuals:end -->

## Reconciliation findings

- `mx_rust_send_typing` is the only asynchronous operation whose producer event has **no consumer**:
  Rust enqueues `typing_sent` (`rust/src/lib.rs`), but no `src/` handler reads it. The row therefore
  names its terminal as emitted and its consumer as `ABSENT`; the three ignored-return sites
  (`sendTyping`, `logout`, `retireRustHandleAsync`) keep `typing_sent` as the legacy contract.
- `mx_rust_oauth_logout` does emit `logged_out` with `ok|failed|no_session` from a spawned thread and
  is read by `handleRustEvent`; it is a legacy contract, not fire-and-forget. `mx_rust_sso_providers`
  emits `sso_providers` and is read by `drainProvidersEvents`; its correlation is the event's
  `homeserver`, not an operation id.
- Ten attachment/voice send paths (`timeline_send_*`, `thread_send_*`) take `op_id`; an earlier
  header parse stopped at a `;` inside their argument comments and marked them bridge-global. They
  are restored to `op_id` correlation.
- `mx_rust_create_room` and `mx_rust_invite_users` answer `room_create_result` and
  `room_invite_result`/`room_invite_done` (not the earlier invented names) and are consumed by
  `handleRoomCommandEvent`.
- `consumer` previously repeated the invoking method; it now names the actual poll handler, so a row
  cannot look consumed when only the caller is known.

## Cancellation routes

Cancellation is a request, not proof that a server-side mutation was undone; the terminal remains the
result the worker actually reached. The inventory rows name the completion event, and these are the
calls that can cancel or supersede a nonterminal operation:

| Family | Cancel/supersede call | Result |
|---|---|---|
| Media fetch / link media | `mx_rust_media_cancel` | No terminal event; the caller's slot is released. |
| Room export | `mx_rust_room_export_cancel` | No terminal; partial files are removed by the worker. |
| Room search index walk | `mx_rust_cancel_room_search_index` | `search_index_all` report. |
| All-rooms search index | `mx_rust_search_index_all_pause` / `_cancel` | `search_index_all` report. |
| Device verification | `mx_rust_cancel_verification` | `verification_cancelled`. |
| Space children | `mx_rust_cancel_space_children` | No answer follows; stale op ids are dropped. |
| Timeline send | `mx_rust_timeline_cancel_send` | `timeline_send_failed` with a `cancel_*` category, or the SDK removes the local echo. |
| Legacy calls | `mx_rust_calls_hangup` / `_reject` | `call_send_result`; the peer sees hangup/reject. |
| QR login | `mx_rust_qr_login_cancel` | `qr_login_progress` (cancelled). |
| UIA flow | `mx_rust_uia_cancel` | `device_delete_result` (cancelled). |
| Account lifecycle | handle release / store retirement | No callbacks into the next lifecycle; stale generations are rejected. |

Rows without a cancellation call are non-cancellable or have no SDK cancel handle. That does not
establish completion for a `blocking-follow-up` row; those still need their documented adapters.

Race and limit notes for consumer authors (full contract in `backend-contract.md`):

- The ledger `CancelRequested` state is exercised by tests only; no production entry point calls
  `request_cancel`. The routes above are the real cancels, and whichever terminal settles first
  wins — a cancel that loses the race still reports the worker's actual result, never a second
  `cancelled` completion.
- `mx_rust_media_cancel` (media/link-media fetch) settles only on the Rust side: it aborts the
  worker, drops the parked result, settles the ledger record `cancelled`, discards it internally
  (`take_terminal`, `rust/src/lib.rs:10972`) and releases the reserved slot — **no `op_outcome`
  envelope and no `mediaFailed` reaches Qt** (`cancelling_an_admitted_media_fetch_settles_its_slot`
  asserts the drained lane is empty). The caller settles locally (e.g.
  `MediaBridge::abortFetch`/`cancelSave`). Only a typed result that already won the Rust settle
  race before the cancel is delivered, as its real outcome. `mx_rust_room_export_cancel` likewise
  aborts the worker and emits nothing; the exporting controller settles locally. Timeline-send
  cancel is SDK-owned, and an outbox cancel of an in-flight send answers `too_late` and is never
  redacted.
- Aborting a worker is not proof a server-side mutation was undone. For a sent or possibly-sent
  mutation the outcome stays whatever the worker reached (`failed` with its category, or the SDK
  result); consumers must not retry a non-idempotent operation on an unconfirmed failure — resend
  only under the same `transactionId`, or reconcile against authoritative state. Reads may be
  re-issued under a new op id; late terminals for the old id are dropped as duplicates.
- No consumer deadline marks an operation indeterminate in production today (see
  `backend-contract.md`): a never-answering operation stays pending, holding its slot, until
  lifecycle retirement detaches it locally with no fabricated outcome.

## Decisions for review

- The inventory is derived from the current header and Rust bodies, not from the audit snapshot; the
  totals above are the inspected counts on this branch.
- Existing signatures stay unchanged, and the outcome guarantee is scoped exactly to the covered
  rows by mechanism group (a) dual-ledger / (b) Rust-guard-only / (c) Qt-only `auth`+`export` in
  [Guarantee scope and evidence](#guarantee-scope-and-evidence) — it is not a per-family blanket:
  e.g. `rooms` rows appear in both (a) and (b), generic-envelope dispatch exists only for
  `identity`, `room_widgets`, `search`, `rooms` and `calls`, and group (b)/(c) rows have no
  cross-ledger single-settle. `mx_rust_room_bridges`, `mx_rust_local_search`,
  `mx_rust_media_history_page`, `mx_rust_event_at_timestamp` and `mx_rust_request_event_source`
  carry no admission guarantee (IGNORED legacy wrappers; the last two always return the op id).
- Of the 39 `blocking-follow-up` rows, all need additive operation-aware entry points. The
  residual guard rejects omission of any of them; the other 83 rows retain their declared
  lifecycle, subscription, SDK or control disposition. Inventory classification does not
  close these implementation follow-ups: until a
  row leaves the residual block, its consumers get no admission/completion guarantee, and a
  `queue_overflow` notice or an uncorrelated `error` event must never be read as its completion.
- The guard fails closed on an unreadable inventory or header, so a missing file cannot pass.
