# Changelog

All notable changes to Hermit are documented here. Version numbers come from
`include/cst_version.h`. GitHub releases are tagged `vMAJOR.MINOR.PATCH`.

## 1.5.8 — 2026-12-28

Fix TUI crash on terminal resize. `PROMPT_VERSION` stays 8.

- Fixed a SIGSEGV inside ncurses `wnoutrefresh` when the terminal shrinks (e.g.
  dragging Konsole from 300 to 137 columns): ncurses' SIGWINCH handling resizes
  `stdscr`/`newscr` immediately while child windows keep their old coordinates,
  and `layout()`'s `drop_win` called `werase`/`wnoutrefresh` on those stale
  windows, computing a negative width and writing past `newscr` row buffers.
  - `drop_win` now only calls `delwin` (no stale window refresh into `newscr`,
    which also stops deleted windows painting over freshly drawn `stdscr`).
  - `tui_newwin` clamps geometry to current `stdscr` bounds and returns `NULL`
    for out-of-bounds windows; `layout()` frees old windows before painting root
    and guards optional windows (`logw`, `input`).
  - All four `KEY_RESIZE` handlers (main loop, picker, permission modal, ask
    modal) set `clearok(curscr, TRUE)` and repaint cleanly; picker drops its
    old dialog window on resize.
  - Added `tui_stage_win` wrapping TUI `wnoutrefresh` calls so windows whose
    origin lies outside the current `newscr` are never staged during the window
    between SIGWINCH and `KEY_RESIZE` layout rebuild.
- Added `tests/test_tui_resize` covering wide-to-narrow sidebar shrink, tiny
  terminal geometry matrix, picker dialog resize, and redraw-before-layout.

## 1.5.7 — 2026-12-28

Context/pairing safety, wire UTF-8 safety, 429 budget separation, runtime
evidence fidelity, and unified permission gating. `PROMPT_VERSION` stays 8.

- Context window trimming and compaction (`src/request_build.c`, `src/agent_loop.c`):
  - `agent_window_start` keeps `win_start` aligned to a startable message
    boundary and never splits an assistant `tool_calls` message from its
    `tool` results. `agent_build_request_msgs` sanitizes native tool pairing
    (drops orphan `tool` messages and synthesizes explicit `[cst: missing
    tool result]` replies for unanswered tool calls) so providers never
    reject a trimmed window with a 400 pairing error.
  - Auto-compact (`cst_agent_auto_compact_needed`) estimates the next prompt
    locally (system prompt, `tools[]` schema, message bytes) so compaction
    triggers reliably even before a provider usage report arrives.
- Wire UTF-8 safety and Anthropic ordering (`src/util.c`, `src/llm_anthropic.c`,
  `src/llm_gemini.c`): added `cst_utf8_cap_middle` (UTF-8-aligned head/marker/tail
  truncation + invalid-sequence sanitization); Anthropic `tool_result` blocks
  are always emitted before `text` blocks inside a merged `user` message and
  system strings are sanitized; Gemini `functionResponse` output is only
  parsed as JSON when untruncated so its declared `output` type stays accurate.
- Rate limiting and `Retry-After` (`src/llm_retry.c`, all three LLM backends):
  - HTTP 429 has its own retry budget (`HERMIT_RETRY_429`, default 6) that no
    longer consumes the general transport retry budget (`LLM_MAX_RETRIES`).
  - `Retry-After` accepts fractional seconds, `0` (explicit zero wait), and
    HTTP-date timestamps (past dates clamp to 0); HTTP `5xx` with `Retry-After`
    also honors it. Malformed or negative values fall back to exponential backoff.
- Runtime evidence, jobs, and cancellation (`src/runtime.c`, `src/agent_loop.c`):
  - Evidence files persist the **exact untruncated bytes** (`output_len` of the
    raw tool result, before inline truncation or compaction); inline tool
    output follows `tool_out_cap` (core default 12 KiB, CLI default 16 KiB, hard
    wire cap 48 KiB) and appends head (4096 B) +
    `[truncated bytes=... evidence=...]` hint + real tail (2048 B).
  - `evidence_read` reads full job/evidence output from disk by byte range
    (`offset`, `limit` capped at 8192), returns a byte-range header with
    `next_offset`, and reports explicit EOF / unavailable-evidence errors
    instead of an empty success or path traversal.
  - Denied, refused or not-executed tool calls never write evidence; cancelled
    calls (exit 130) and user-cancelled jobs never increment failure counters
    or pollute `last_failure`. A turn whose tool calls were all refused no
    longer triggers the bogus "action requires tool evidence" follow-up.
  - Full streamed shell output (`stream_artifact`) is stored intact on disk and
    is no longer overwritten by the 512 KiB captured result buffer; large
    foreground outputs print an `evidence_read` range hint.
  - Toggling `/task pause` (runtime controls) no longer kills running jobs or
    marks completed jobs cancelled; pause only parks queued jobs. `worker_start`
    runs its jobs in the background. Model completion notice ring grew from
    32 to 128 entries, is fully drained per injection, and reports overflow
    drops explicitly. Foreground `run_shell` honors Esc/user cancellation
    (kills the process group, exit 130) and startup failures report `error: ...`.
- Worktree workers and scoped shell (`src/worktree.c`, `src/agent_loop.c`):
  - Scope path entries tolerate trailing slashes; a failed `worker_start` or
    `.scope.json` write cleans up partial state; `.agent/.gitignore` (`*`) is
    written on first worktree creation.
  - `worker_diff` preview warns about tracked changes outside the declared
    scope (and excludes them from the patch) while `worker_integrate` still
    refuses them. Successful integration removes the worktree and its sidecar
    files (and releases `git_mu` before removal); conflicts keep both.
  - Workers with a declared scope (`worker_scope`) may run `run_shell` **only**
    inside an OS sandbox (refused when sandbox is off/unavailable) and can never
    escalate out of it. `worker_start(kind="edit"|"external")` refuses in Plan
    or read-only mode even when called directly.
- Unified permission gating, `read_only_shell` and MCP separation
  (`src/agent_loop.c`, `src/subagent.c`, `src/mcp.c`, `src/tools/registry.c`):
  - Added `call_mutating` as the single side-effect test used for workspace
    exclusive locks, runtime `readonly` checks, Plan mode refusal, and
    `write_epoch`/`mutations` accounting: it covers `WRITE` tools, `download`,
    `task` (non-read-only role), and `worker_start` (`kind != "read"`).
    Plan mode now also refuses `download` and mutating `task`/`worker_start`.
  - Internal `read_only_shell` flag (never inherited from parent config):
    only the built-in `verify` role (`source == "builtin"`, validated on
    snapshot resume) sets it, letting `verify` run whitelisted read-only shell
    commands (`git status/diff/log/show/branch` listing, `grep`/`rg`, safe
    `find`, `ls`/`cat`/`head`/`tail`/`wc`/`pwd`/`which`/`file`/`stat`/`du`/`tree`/`echo`
    with pipes and `>/dev/null` or `2>&1`). Non-whitelisted commands are hard
    refused (never an approval prompt, even under YOLO), sandboxed when an OS
    sandbox is available, exempt from confirmation, and count as non-mutating.
    The `verify` role prompt and snapshot flag match this exact contract.
  - MCP `perm` now reflects `annotations.readOnlyHint` (`true` → `CST_TP_READ`,
    otherwise `CST_TP_WRITE`), and `autoApprove` sets a separate `auto_approve`
    flag on the tool definition that only skips the confirmation prompt.
    Non-autoApprove MCP write tools prompt via `confirm_write`; plugin argument
    rewrites re-pass scope, Plan mode and active-tool gates before running.

## 1.5.6 — 2026-12-28

Prompt-engineering pass, loop/transport correctness fixes, and TUI/i18n polish.

- Fixed foreground `run_shell` (default tool profile) returning a `status:"running"`
  job snapshot with `exit_code=0` after only 250 ms. Foreground commands now block
  until the command actually finishes, return the real combined output and exit
  code, and enforce a default 600 s timeout (`timeout_s`/`timeout_ms`/`SHELL_TIMEOUT`
  override it; timeout kills the process group and reports exit 124). Synchronous
  foreground jobs no longer also enqueue a model "Background jobs finished" note.
- Fixed `run_shell` ignoring `timeout_s`/`timeout_ms` on the non-runtime path
  (sub-agents and non-compact contexts).
- Fixed truncated-stream retries corrupting answers or replaying side effects in
  OpenAI, Anthropic and Gemini backends: once any delta or tool call has been
  delivered to the caller, a cut stream is never blindly resent (it fails cleanly
  without flushing half-parsed tool arguments). Streams cut before emitting any
  output still retry with backoff as before.
- Fixed `steer`/cancel being swallowed during attachment preparation by removing
  the unconditional cancel reset inside `run_turn_once`.
- Local context token estimate now includes the system prompt and `tools[]`
  schema, so auto-compact and 85% window trimming trigger reliably when large
  prompts or MCP schemas are attached.
- `tools[]` signature now covers registered external/MCP tool schemas, so an MCP
  server that finishes connecting after session start becomes callable on the
  next step instead of staying invisible for the rest of the session.
- Prompt and tool-contract alignment (`PROMPT_VERSION` 8):
  - `task_finish` is no longer suggested with a nonexistent `evidence` argument or
    as a required extra round-trip on normal completion; its description matches
    the real `status`/`summary`/`action` schema.
  - `evidence_read` also accepts `job_id` as an alias and all loop notices refer to
    the correct `evidence_id` parameter.
  - Background job completion notices (`[cst] Background jobs finished`) are now
    also injected between steps while the model keeps working, not only at turn
    boundaries, and completion ring entries consumed synchronously are not repeated.
  - Unified runtime notices under the `[cst]` prefix (nudges, repair messages,
    permission/plan/index changes) and explicitly told the model what `[cst]`
    means. Replaced `[system]` user-role nudges and softened the idle nudge so
    questions and approach discussions are not forced into tool calls.
  - Runtime permission changes (`read_only`/`delegation`/`paused`) now emit a
    single concise note via `sync_notes` only when a flag changes, replacing the
    noisy JSON task-controls block appended every turn.
  - Split sub-agent roles: `verify` is a general read-only code/results verifier;
    new `math-verify` keeps the math blind re-solve contract (math prompt updated).
  - Broke the dense S9 Task control and S11 Delegation walls of text into short
    bullets; removed duplicate Worker contract in sub-agents and placed `Role
    instructions` last; removed repetitive/accusatory todo phrasing and repeated
    ask_user boilerplate; scoped verification-command reporting to real work.
  - Project instructions now merge `AGENTS.md`, `CLAUDE.md`, and `CST.md` with a
    precedence note that they never override safety rules or direct user
    instructions; language guidance covers short follow-ups and code/commit style.
  - Skills and sub-agent catalog changes mid-session are delivered via a
    replacing `[cst]` note; `skill` tool results are exempt from middle evidence
    truncation so skill instructions are not cut in half.

TUI job cards, sidebar and composer polish, and UI string internationalization.

- Background job completions now render as compact collapsible cards (`BLK_JOB`)
  instead of long `job ... exit=... — summary` lines: one line with status icon,
  job id, status and duration, expandable to the cleaned output (redundant
  `exit=N` prefix removed, newlines restored).
- Redesigned the TUI sidebar: thin left rail, grouped sections with separators,
  right-aligned context percentage and aligned bar, session titles filtered of
  internal `[session compacted …]` summaries with single-line ellipsis fitting,
  changes summary with total `+adds -dels`, two-column key hints, and no
  overlapping `HER`/`MIT` brand art.
- Redesigned the composer and bottom status bar: rounded borders (`╭─╮` / `╰─╯`)
  that keep their corners, mode row combining `Build · mode · effort` with
  approval/sandbox on the right (busy spinner when running), and contextual key
  hints in the status row instead of a bare `~`.
- Added a real i18n layer (`src/i18n.c`, `include/cst_i18n.h`) with 142 keys in
  English and Simplified Chinese: `HERMIT_LANG` env > `settings.json` `"lang"` >
  system locale auto-detection > English. Switch live with `/lang` (also in
  `/settings`) without restarting. Model prompts and tool outputs are unchanged.

## 1.5.5 — 2026-12-27

Thread-stack crash fix and TUI visual refresh.

- Fixed a SIGSEGV in the static musl release build where worker threads hit
  the 128 KiB default pthread stack during the agent loop, skills scan, and
  lazybox shell frames. All self-created threads now go through
  `os_thread_create` with an explicit 2 MiB stack (`test_os_thread` verifies).
- Refreshed the TUI with a Tokyo Night 256-color palette and calmer tool
  cards: finished/failed tools collapse to a single status line by default
  with a thin left rail, and expand on demand with HTTP headers and wrapper
  JSON `output`/`frags` stripped so the real payload is shown
  (`test_tui_tool_display` verifies).

## 1.5.4 — 2026-12-27

WorkBuddy exported API provider and the `after_answer` hook.

- Added the `workbuddy` provider preset (`https://www.workbuddy.cn/v2`) for
  WorkBuddy's exported personal API keys (`ck_<id>.<secret>`). The key is read
  from `WORKBUDDY_KEY`, saved credentials, or `export WORKBUDDY_KEY=...` in
  `~/.bashrc` (useful when the shell is non-interactive and `.bashrc` returns
  early). Both text streaming and tool calling run over the SSE-only
  `/v2/chat/completions` endpoint.
- WorkBuddy model lists are probed live from `{origin}/v3/config` (CLI catalog
  with `maxInputTokens` / `supportsImages` metadata) and cached in
  `<config>/models-cache/workbuddy.json`. A hardcoded snapshot of the 26 CLI
  models in `providers.toml` is used as fallback when probing fails; when
  probing succeeds, pickers and startup model selection use the live list.
- Added the `after_answer` hook (both `plugin.json` shell hooks and `.hmpk`
  Lua package hooks): it runs before a tool-free final answer ends the turn,
  can rewrite the output, or return `retry` to continue the same turn (up to 8
  retries per turn), with optional per-retry `effort` override and `shadow`
  mode that keeps the rejected answer out of session history. `turn_begin`
  remains observation-only.

## 1.5.3 — 2026-12-21

WebUI composer and package-contribution improvements.

- WebUI chat composer now has an attach button that opens the system file
  picker for images, PDFs and text files. Uploaded files become pending
  attachments with preview chips and a clear action; `/api/attach` accepts both
  raw bodies and base64 JSON, and auto-detects image/PDF/UTF-8 text content.
  The Android picker accepts any document type for the same flow.
- Added the `ask` / `auto` / `yolo` approval-mode segmented switch to the
  bottom-left of both composer surfaces, backed by `POST /api/config`.
- Added a header mode selector that lists built-in and package-contributed
  modes, refreshing whenever installed packages change.
- WebUI package manager now shows contribution details (modes, tools, skills,
  prompts, commands, hooks and permissions), lists registered skills and can
  run package commands through `GET /api/packages/commands` and
  `POST /api/packages/run`.

## 1.4.17 — 2026-12-21

CI e2e fix: PTY WebUI checks accept the system-shell fallback.

- `scripts/e2e_webui_pty_jobs.py` required `interpreter == "lazybox"`, so the
  `build` job (which links without embedded lazybox) failed the three PTY
  metadata assertions even though shell input/output, attach replay and close
  all worked. The checks now assert a resolved interpreter kind and compare
  attach/list metadata against the session's own interpreter.

## 1.4.16 — 2026-12-21

CI test fix: PTY close terminates the whole shell session, not just its
process group.

- Interactive shells with job control (`dash` on CI, busybox) put `cmd &` into
  separate process groups, so `kill(-pid)` left background children holding
  the PTY slave open and `cst_pty_close` waited past its deadline. Closing now
  signals every process in the shell's session (`/proc` session-id scan on
  Linux) with SIGHUP, escalating to SIGKILL, so the reader sees EOF and the
  session slot is released promptly.
- Build/CI/release scripts and migration docs now use direct GitHub URLs
  instead of `ghfast.top`/`ghproxy.net`/`gitclone.com` relays.

## 1.4.15 — 2026-12-21

CI and cross-platform fixes for the 1.4.14 terminal/background/trace release.

- PTY shell resolution falls back to a bundled/PATH `lazybox`, then the
  system shell, when the binary is built without the embedded lazybox (dev and
  CI builds), and `test_pty` checks the resolved interpreter instead of
  requiring lazybox unconditionally.
- Windows ConPTY shutdown waits with `Sleep()` instead of POSIX `usleep()`,
  fixing the `-Werror` implicit declaration (`_sleep`) in the mingw build.

## 1.4.14 — 2026-12-21

Trace overview zoom/cursor polish, lazybox terminal attach/replay, and
background jobs that no longer freeze the workspace.

- Trace view time overview now draws background jobs on their own lane with
  real spans and queued/untimed markers lined up in one row; overlapping timed
  jobs still stagger across two sub-rows. A hover cursor line tracks the
  pointer (with a timestamp label in real-time mode), Ctrl/Cmd+wheel and
  touch two-finger pinch zoom the scale around the cursor/midpoint, and the
  zoom percentage button resets to 100%.
- Interactive WebUI terminals now attach to existing sessions with replay
  (`POST /api/pty/attach`), retain output offsets across reconnects, and run
  the embedded `lazybox sh` shell directly; the terminal panel reconnects
  with the last offset instead of losing earlier output.
- Background jobs no longer hold the workspace lock: foreground turns and
  later jobs are not blocked while a background process runs. Job metadata
  history and streamed output artifacts persist across hot-slot reuse and
  restarts, `/api/jobs/output` pages through output bytes, and SSE emits
  `job_queued` / `job_started` / `job_output` / `job_finished`.
- `/api/trajectory` projects the persisted job history (including background
  flag, `output_bytes`, summaries and cancel source), so the trace view keeps
  finished background spans visible.
- WebUI tasks panel and terminal integration complete; docs updated.

## 1.4.13 — 2026-12-21

WebUI trajectory projection, realtime process chain fixes, and trace view
polish.

- Trace view gained a compact single-line mode (persisted per browser): rows
  drop to 32 px and show the title, argument/output preview, status and
  duration on one line, so long multi-step runs can be scanned on one screen.
- Added `GET /api/tools` (`cst_tools_detail_json`) exposing every built-in and
  dynamically registered tool with its permission class, owner/source,
  active/availability state and full JSON Schema parameters; the trace
  inspector shows them in a new Schema tab with a structured argument table
  and the raw schema.
- Background jobs now persist wall-clock start/end times in the runtime
  state file, and the trajectory projection (`GET /api/trajectory`) carries a
  `jobs` array; the trace view lists background jobs and draws their real
  spans across steps and turns in the timing overview.

- WebUI now subscribes to `/api/events` before `POST /api/turn`, buffers and
  replays events by the returned `run_id`, so the first `think_delta` / `tool`
  events no longer race past a late subscription; the process chain appears
  before the first assistant prose.
- Streaming turns are anchored with `run_id`, `turn`, `step` and `ts`; a new
  `step` event reports each model request's timing (`started_at`, `ended_at`,
  `duration_ms`, `ttft_ms`), model, finish reason, error and usage, and
  `tool_result` gains `duration_ms` (null when unknown).
- The top-bar 「轨迹」 tab is now a real read-only projection view: three-lane
  timing overview, per-turn record table with search/filter/collapse/paging,
  and an inspector with I/O, reasoning, raw JSON and attachment details.
- Added `GET /api/trajectory` and `src/trajectory.c`: the transcript and
  `.agent/metrics/<session>.jsonl` are projected into turns → steps → records
  (`user`/`assistant`/`reasoning`/`tool`/`context`/`error`/…), pairing tool
  calls and results by `tool_call_id`; missing metrics degrade to `null`
  instead of fabricated timings.
- Reasoning text is always persisted in session messages (model passback
  still follows `reasoning_passback`), messages carry `turn`/`step`/`ts`
  metadata, and metrics record `started_at`/`ended_at`/`ttft_ms` per step.
- Conversation history reload keeps reasoning/tool-only assistant messages and
  rebuilds their process chain from the trajectory; sticky auto-scroll follows
  growing chains, pauses on user scroll-up, and offers a "back to bottom"
  button shared by the chat and trace views.
- Added `tests/test_trajectory.c` and extended the WebUI E2E scripts to cover
  trajectory metadata, tool pairing, refresh-consistent IDs and session
  isolation.

## 1.4.12 — 2026-12-21

Android usability fixes.

- UI Next and the native bridge define a `crypto.randomUUID` polyfill for
  insecure origins. Android WebView serves `http://hermit.local` (not a secure
  context), where `crypto.randomUUID` is missing; OpenUI's send path threw
  `TypeError: crypto.randomUUID is not a function` before `/api/turn`, so
  sending a message looked completely dead. The fallback uses
  `crypto.getRandomValues`.
- The phone-width empty state had no input: OpenUI hides its desktop welcome
  composer in the mobile layout while Hermit hid the thread composer slot.
  The mobile thread composer now stays visible, full width, while empty.
- The Android PTY (the in-page terminal) now runs the statically linked
  lazybox interpreter in the forked child instead of falling back to
  `/system/bin/sh`. The APK cannot self-exec, so the child calls
  `hermit_lazybox_dispatch` in process; `PTY_EMBED=1` exercises the same path
  on a desktop host. The terminal reports `lazybox` and shares the shell
  implementation `run_shell` uses.

## 1.4.11 — 2026-12-21

Release unblock for the static Linux CI checks.

- `cst_agent_create` and `cst_parliament_is_active` no longer keep the large
  settings table on their stack frames; a subagent worker on musl's 128 KiB
  default thread stack overflowed there and `test_subagent` died with
  SIGSEGV on the x86 build. The settings struct is heap-allocated on those two
  paths.
- `tests/test_tui_hist_race` sleeps briefly between worker appends, so musl's
  futex spin/re-lock loop cannot starve the UI thread and stall `make check`.
- `scripts/ci_run.sh` publishes the last log lines before the grep matches and
  ignores configure probe "not found" noise, so GitHub's 10-annotation limit
  no longer hides the actual failing test.
- The missing-assets help page in `webui.c` links to the latest release rather
  than a hardcoded version.

## 1.4.10 — 2026-12-21

### Provider / API setup

- UI Next has a provider sheet (gear button, provider chip, Ctrl+, or automatic
  on a fresh install with no key): choose a provider, edit the API base URL,
  type or pick a model, enter/replace the API key, and set approval, working
  mode and Plan mode in the same sheet. It works in a phone-width viewport;
  the sheet scrolls above the soft keyboard and the save bar stays reachable.
- `/api/state` now reports `need_key` alongside `key_set`; the page opens the
  sheet instead of waiting for a failed turn. The old key-only bar is gone.
- Per-provider API base URLs are persisted in `settings.json` (`api_bases`),
  with `/api/config {api_base}` to change/clear one and `/api/provider
  {name,key?,api_base?}` to switch against it (rejected switches roll back the
  base). CLI, TUI, WebUI and the Android JNI path all honour the override;
  `/api/providers` exposes `default_api_base` and `api_base_custom`.
- The model list can be fetched from the sheet after the provider/base/key
  are saved, and picked by tapping a model id.

### Shortcuts

- UI Next implements the desktop contract on every front end: Ctrl/Cmd+P
  command palette, Ctrl/Cmd+K/B sidebar, Ctrl/Cmd+J right rail, Ctrl/Cmd+`
  terminal, Ctrl/Cmd+, setup sheet, Shift+Tab approval cycle, F1/? palette;
  Esc closes the command palette or setup sheet, and outside a text field
  closes the terminal or cancels the running turn (inside the terminal Esc is
  sent to the shell). The palette lists every action for touch users,
  including terminal, Plan, approval, sidebar/right rail and theme.
- Android `MainActivity` makes the WebView focusable and requests focus after
  `setContentView`, so a Bluetooth or dock keyboard's shortcuts reach the
  page instead of being dropped before the first tap.

## 1.4.9 — 2026-12-20

Attachment staging, pasting and clipboards got a release-quality pass: paths
are no longer mistaken for commands or images, images paste straight from the
clipboard on Linux, and large files only touch disk when the turn is sent.

### Attachments

- `/`-prefixed absolute paths are no longer treated as slash commands or
  image attachments; slash completion and command dispatch share one
  path-vs-command rule (`cst_slash_rule`).
- Pasting a path or clipboard image defers the import: only a cheap stat and
  magic-byte probe runs at paste time, and the streamed copy starts when the
  turn is sent (`cst_agent_prepare_pending` in `run_turn_once`). Clipboard
  image bytes stay in memory until then.
- Imports write to a `.part` temp file and atomically `rename` into place.
  Cancelling or hitting an error removes the temp file, leaving no half-written
  attachments behind.
- Before sending, the source file is re-verified (still a regular file, same
  size/mtime and header/magic hash). A deleted, renamed or overwritten source
  fails with a clear error and keeps the queued path text intact.
- File imports report progress; the TUI shows a progress bar in the status
  line (`attaching <name> [████░░░░] 52%  esc cancel`) and Esc / Ctrl+C cancels
  the copy, cleaning up partial files.
- Every attachment now carries its resolved local path in model requests
  (OpenAI, Anthropic and Gemini) so the agent can read the original file, and
  `for_user` attachments are kept out of model payloads.

### Clipboard

- Linux reads images and text natively: Wayland data offers and X11 selection
  requests are spoken directly over the Unix socket (Wayland and X11 wire
  protocols, no libwayland/libX11), so static musl builds no longer need
  `xclip`, `xsel` or `wl-clipboard`; external helpers remain a fallback.
- Clipboard image paste (Ctrl+V and `/attach paste`) sniffs the payload and
  stages it directly as an attachment instead of forcing a save-to-disk step
  first.

### TUI

- Side-ask and composer paste share text cleaning: CR/control bytes are
  stripped, Unicode zero-width characters are filtered, and truncation at the
  composer cap is reported instead of silently dropping input.
- Side-ask paste no longer lands in the wrong input target.
- TUI session view no longer leaves the transcript blank after startup.
  Row fingerprints skipped the middle pane after `redraw_all` cleared the
  root window, and idle refresh never restacked those rows.

## 1.4.8 — 2026-12-20

UI Next is the only GUI shell. Linux/Windows/AppImage packages statically
link lazybox (`hermit --lazybox-sh`); classic `/classic` assets are gone.

### Web UI

- Drop the classic Chinese shell (`web/index.html` and friends). `/` and
  `/ui-next` serve UI Next; `/classic` returns 404.
- UI Next shares one EventBus poll, implements `__hermitResume`, and adds
  an interactive terminal (`TermPanel` + `/api/pty/*`) plus the in-page
  `need_key` form.
- Ship and install `web/hermit-native-bridge.js` so Android WebView and
  `--web-dev` load the Engine JNI shim before the React bundle.

### Shell

- When `liblazybox` is linked, desktop `run_shell` execs
  `hermit --lazybox-sh` and the PTY slave is this binary. The APK cannot
  self-exec, so Android `run_shell` captures through the embedded
  interpreter in a child. Release packaging builds the archive for musl,
  MinGW and Android.
- Windows still ships `lazybox.exe` as an NSIS sidecar fallback.
- `scripts/build_lazybox_embed.sh` clones lazybox from GitHub first.
  Android embed uses the NDK `prebuilt/*/bin` clang wrappers and builds
  `liblazybox-android.a` with `-fPIC`. Release `make check` links
  `lazybox_embed.c` into the small OS tests.
- `run_shell` keeps the existing timeout / output-cap path and reaches
  embedded lazybox by exec'ing `hermit --lazybox-sh`. Background jobs in
  `-c` no longer hang the capture or abort the shell.
- `scripts/build_apk.sh` prints the CMake configure/build log so a JNI
  link failure is visible in CI. `hermit_jni` also links the mbedTLS
  archives beside `libcurl.a` when building `libhermit.so`.
- Static musl `make check` links `test_tui_hist_race` with `-static` so
  the CI runner can execute it.

## 1.4.7 — 2026-12-15

### Fix

- Android WebView default `/` now loads **UI Next** (`ui-next.html`) when the
  APK assets include it; classic shell moves to `/classic` (same as desktop).
  1.4.6 APKs already packaged `assets/web/ui-next.*` but still opened
  `index.html`.
- UI Next right rail narrowed (DSH shrink order kept; prefer ~320px / ~28%
  viewport instead of ~45%, and stop CSS `min-width: 300` from fighting the
  computed width).
- Release: Gitea tag sync is `continue-on-error` + unshallow fetch so a
  mirror rejection no longer marks a successful GitHub publish as failed.

## 1.4.6 — 2026-12-15

### Fix

- `scripts/install_linux.sh` (the `hermit-update` fast path) now installs
  `web/ui-next.{html,js,css}` next to the binary. 1.4.5 tarballs already
  shipped those files, but the installer only copied `hermit`, so `--web`
  stayed on a white screen (`/ui-next.js` 404).
- Missing-asset startup warning and a short HTML help page when the bundle
  cannot be found.

## 1.4.5 — 2026-12-15

Default WebUI is UI Next; release packages ship the disk JS/CSS bundle.

### Web UI

- `hermit --web` serves **UI Next at `/`** (and `/ui-next`); classic Chinese
  shell moves to **`/classic`**.
- Ship `web/ui-next.{html,js,css}` in Linux/Windows/AppImage packages and
  install them next to the binary (and under `share/hermit/web`); without
  these disk assets `/` / `/ui-next` was a blank page after release installs.
- Look up UI Next assets under `<prefix>/share/hermit/web` when the binary
  lives in `<prefix>/bin`.

### Build

- Release workflow pushes the version tag to the Gitea mirror before
  `scripts/release.sh`, and soft-fails the Gitea upload so a lagging mirror
  cannot mark a successful GitHub publish as failed.

## 1.4.4 — 2026-12-15

Web `/ui-next` shell and shared kernel 旁问 (side-ask).

### Build

- Quiet musl `-Werror=format-truncation` on `<exe>/web` path join in
  `webui.c`, and replace mingw-unavailable `strndup` with `xstrndup` in
  TUI side-ask submit (release artifacts).

### Web UI

- New **`/ui-next`** chat shell on OpenUI AgentInterface: session rail,
  Plan/Build chrome, centered empty welcome (Hermit + greeting + composer),
  grayscale density; classic WebUI unchanged. ([#21](https://github.com/WHC2006/hermit/pull/21))
- Docs: `docs/ui-next.md`.

### Side-ask (旁问)

- Shared kernel `cst_side_ask_*`: read-only fork of the main session, discard
  on main turn, explicit inject into the main transcript.
- Web: `POST/GET /api/side_ask/*` + SSE; multiturn thread in the right rail.
- TUI: `/side-ask`, Tab focus, mid-screen split when wide enough.

## 1.4.3 — 2026-12-15

Capability-roadmap slice: providers, remote MCP, Android FGS, real PTY,
native Anthropic/Gemini, and skill packs.

### Providers

- Built-in provider table moves from JSON to **`providers.toml`** (embedded);
  user overrides at `~/.config/hermit/providers.toml`. Legacy `models.json`
  still loads at lower precedence. ([#8](https://github.com/WHC2006/hermit/pull/8))
- `api_style` selects the LLM transport: `openai-compat`, `anthropic-messages`,
  `gemini-native`.

### LLM backends

- **Anthropic Messages** native streaming + tools
  (`api_style=anthropic-messages`); builtin `[providers.anthropic]`.
  ([#12](https://github.com/WHC2006/hermit/pull/12))
- **Gemini native** streaming via `streamGenerateContent?alt=sse` + tools
  (`api_style=gemini-native`); `[providers.gemini]` switches to native,
  `[providers.gemini-openai]` keeps the OpenAI-compat endpoint.
  ([#14](https://github.com/WHC2006/hermit/pull/14))

### MCP

- Remote **Streamable HTTP** MCP: `url` plus Bearer / static `headers`
  (no OAuth yet). stdio path unchanged; tools remain `mcp__srv__tool`.
  ([#9](https://github.com/WHC2006/hermit/pull/9))

### Android & sessions

- **Foreground service** (`dataSync`) so Activity teardown does not always
  stop the engine; notification opens the current session; disk
  `resolve_default` resume. ([#10](https://github.com/WHC2006/hermit/pull/10))
- **Real PTY** + enterable sessions: Hermit owns the PTY master
  (`posix_openpt` / ConPTY), slave spawns `lazybox sh`; WebUI `/api/pty/*`
  and SSE `pty_out`/`pty_exit`; WebView VT panel.
  ([#11](https://github.com/WHC2006/hermit/pull/11))

### Skills

- Skill pack **install / update / list**: zip or local directory with root
  `manifest.json` (name, version, description, optional sha256); packs land
  under `<config>/skills/<name>/`. Existing local scan + ≤4KB index +
  on-demand `skill` tool unchanged. ([#13](https://github.com/WHC2006/hermit/pull/13))

### Docs

- `docs/plugins.md`, `docs/android.md`, `docs/webui.md`, `docs/env_openai.md`
  updated for the above.

### Build

- Quiet mingw `-Werror=cast-function-type` on ConPTY `GetProcAddress` loads and
  musl `-Werror=format-truncation` in skill-pack path joins, Anthropic/Gemini
  attachment error buffers, and PTY session-id copies next to `shell[]`
  (release artifacts).

## 1.4.2 — 2026-12-14

Closed most of the 2026-11 review findings (atomic writes, context compact,
tool truncation reporting, TUI/WebUI hardening). See `docs/review-2026-11.md`.
