# `cortlandd`: Persistent PTY Service (Milestone 1)

`cortlandd` is a per-user background daemon that owns every terminal pane's PTY
and child process so shells and coding agents outlive the Cortland GUI window.
Closing, upgrading, or crashing the window detaches from `cortlandd` without
killing the running programs; relaunching Cortland reattaches each restored
pane to its session and replays recent output.

## Scope (Milestone 1)

In scope:
- `cortlandd` binary owning PTY child processes (reusing `Pty` for `forkpty`,
  environment setup, `bwrap` sandboxing, Landlock scope-to-self, nonblocking
  writes, and `pidfd` exit tracking).
- `PtyBackend` interface so `TerminalView` talks to either a `cortlandd`
  session (`DaemonPty`) or an in-process `Pty` fallback through the same API.
- Session ID persistence in `session.json` so restored panes reattach with the
  same `CORTLAND_PANE_ID` and replay buffered output.
- `[sessions] keep_running_on_quit = true` setting and **Stop All Sessions**
  command-palette action.
- Sandboxed panes blocked from reaching the daemon socket.

Out of scope for milestone 1:
- Moving the control socket, automation, approvals, tasks, or hooks into the
  daemon.
- Remote attach over SSH/Tailscale, multiple windows attached to one session at
  once, and the macOS app.

## Socket & Security

- Default socket path: `$XDG_RUNTIME_DIR/cortland/cortlandd.sock` (fallback:
  `/tmp/cortland-<uid>/cortlandd.sock`).
- When `CORTLAND_DAEMON_SOCKET` is unset and Cortland is started with a
  non-default `CORTLAND_SOCKET_PATH` (such as a dev build or `--script`), the
  daemon socket is derived as a sibling in the same directory
  (`<stem>-cortlandd.sock`, shortened if needed to stay within the 108-byte
  `AF_UNIX` path limit) so separate Cortland instances never share the user's
  real `cortlandd`.
- Explicit override for development/tests: `CORTLAND_DAEMON_SOCKET`.
- Parent directory mode `0700`; socket created with `umask(0077)` and `0600`.
- **Sandbox isolation:** `Sandbox::buildArgs` masks the daemon socket path with
  `--ro-bind /dev/null <daemonSocketPath>` whenever it exists, and
  `Sandbox::envToUnset` always unsets `CORTLAND_DAEMON_SOCKET` and
  `CORTLAND_DAEMON_BIN` so sandboxed panes cannot discover or connect to
  `cortlandd`.

## Wire Protocol

Every message over the Unix stream socket uses binary length-prefixed framing
(PTY I/O is raw binary):

```text
+-------------------+---------------+----------------------+
| length (uint32 BE)| type (uint8)  | payload (length - 1) |
+-------------------+---------------+----------------------+
```

- `length`: big-endian unsigned 32-bit integer (`1 + payload.size()`), bounded
  at 16 MiB.
- `type`: 1-byte frame type.

### Protocol Version Handshake

The current protocol version is `2` (minimum supported client version: `1`).
Immediately after connecting, the client sends `Hello` and waits for `HelloAck`:

| Type | Code | Direction | Payload |
|---|---|---|---|
| `Hello` | `0x01` | C → S | `uint32 BE` client protocol version |
| `HelloAck` | `0x02` | S → C | `uint32 BE` server version + `uint8` ok (`1`/`0`) + UTF-8 `buildId` (when `ok == 1`) or UTF-8 error (when `ok == 0`) |

- Both `cortland` and `cortlandd` bake the same compile-time `buildId` from
  `cortland_build_id.pri` (version + git describe + daemon source hash;
  overridable at runtime via `CORTLAND_DAEMON_BUILD_ID` for tests).
- A v2 daemon accepts clients whose protocol version is within
  `[kMinProtocolVersion, kProtocolVersion]`.
- **Legacy v1 daemon:** When a v2 GUI encounters a running v1 daemon (which has
  no handoff support), it never kills or takes over the v1 daemon. It queries
  the v1 session count read-only, falls back to in-process `Pty` for new panes,
  and shows one persistent banner telling the user how many sessions the older
  daemon is still running and how to switch (`pkill -x cortlandd`).

### Session & I/O Frames

| Type | Code | Direction | Payload |
|---|---|---|---|
| `Spawn` | `0x03` | C → S | UTF-8 JSON: `{sessionId?, program, args, cwd, env, replaceEnv?, cols, rows, pixelWidth, pixelHeight, scopedToSelf, replayCapacity?, meta?}` |
| `Spawned` | `0x04` | S → C | UTF-8 JSON: `{ok, sessionId?, pid?, error?}` |
| `Attach` | `0x05` | C → S | UTF-8 JSON: `{sessionId, cols, rows, pixelWidth, pixelHeight, replay?}` (`replay` defaults to `true`; `false` skips replay on transparent reconnect) |
| `Attached` | `0x06` | S → C | UTF-8 JSON: `{ok, sessionId?, pid?, exited?, exitCode?, replayBytes?, error?}` |
| `Input` | `0x07` | C → S | Raw PTY input bytes |
| `Output` | `0x08` | S → C | Raw PTY output bytes |
| `Resize` | `0x09` | C → S | 4 × `uint16 BE`: `cols`, `rows`, `pixelWidth`, `pixelHeight` |
| `Kill` | `0x0A` | C → S | Optional UTF-8 `sessionId` (empty = attached session) |
| `Exited` | `0x0B` | S → C | `int32 BE` exit code |
| `ReplayDone` | `0x0C` | S → C | Empty |
| `KillAll` | `0x0D` | C → S | Empty |
| `Ack` | `0x0E` | S → C | UTF-8 JSON: `{ok, killed?, error?}` |
| `List` | `0x0F` | C → S | Empty |
| `SessionList` | `0x10` | S → C | UTF-8 JSON: `{sessions: [{sessionId, pid, attached, exited, exitCode, replayBytes, busy?, cwd?, meta?}]}` |
| `HandoffRequest` | `0x11` | New → Old | UTF-8 JSON: `{buildId}` |
| `HandoffBegin` | `0x12` | Old → New | UTF-8 JSON: `{ok, sessionCount?, error?}` |
| `HandoffSession` | `0x13` | Old → New | UTF-8 JSON session state (followed by a 1-byte `SCM_RIGHTS` message with `[masterFd, pidfd]` for live sessions) |
| `HandoffReplay` | `0x14` | Old → New | Raw replay buffer chunk (64 KiB) |
| `HandoffEnd` | `0x15` | Old → New | Empty |
| `HandoffCommit` | `0x16` | New → Old | Empty (point of no return) |
| `HandoffAck` | `0x17` | Old → New | UTF-8 JSON: `{ok, error?}` |
| `Error` | `0x7F` | S → C | UTF-8 error string |

## Live Upgrade Handoff (`--takeover`)

When a launching GUI finds a v2+ `cortlandd` whose `buildId` differs from its
own, it spawns its own `cortlandd --socket <path> --takeover`:

1. The new daemon connects to the old daemon over the existing socket, completes
   the v2 handshake, and sends `HandoffRequest`.
2. The old daemon streams every session (`HandoffSession` + `SCM_RIGHTS`
   transfer of PTY master fd and `pidfd` for live sessions + `HandoffReplay`
   chunks + `HandoffEnd`) while keeping its own state untouched.
3. Once all sessions are staged, the new daemon sends `HandoffCommit`. Only then
   does the old daemon close/unlink the socket, disconnect attached clients,
   detach every `Pty` via `Pty::release()` (without signaling any child), reply
   with `HandoffAck`, and exit cleanly.
4. The new daemon binds the socket path and adopts every session via
   `Pty::adopt(masterFd, pidfd, pid)`.
5. **Failure safety:** If anything fails or disconnects before `HandoffCommit`,
   the old daemon aborts the handoff and continues serving all sessions with no
   partial loss.
6. **Transparent client reconnect:** Existing `DaemonPty` clients whose socket
   closes while their session is still live retry with exponential backoff (up
   to 5 s) and re-attach with `replay: false` instead of emitting `finished(-1)`.
7. **Adopted child exit status limitation:** Handed-off processes are no longer
   direct children of the new `cortlandd` (they are reparented when the old
   daemon exits), so `waitpid`/`waitid` returns `ECHILD`. Exit detection uses
   the transferred `pidfd` (`poll`/`QSocketNotifier`), and the exit code is
   reported as `-1`.

## Replay Buffer

Each session in `cortlandd` keeps a bounded FIFO ring buffer of raw PTY output
(default 4 MiB, configurable via `--replay-bytes` or
`CORTLAND_DAEMON_REPLAY_BYTES`). While no client is attached, `cortlandd` keeps
reading from the PTY master fd into the ring buffer so the child process never
blocks on a full kernel PTY buffer.

On `Attach`, `cortlandd` streams the ring buffer contents as `Output` frames
(in 64 KiB chunks), sends `ReplayDone`, and applies the client's terminal size
(delivering `SIGWINCH` to the foreground process group even when dimensions are
unchanged so full-screen TUIs redraw).

**Known limitation:** State emitted before the oldest retained byte in the ring
buffer is lost once evicted; if a detached program writes more than the buffer
capacity, earlier scrollback and terminal mode transitions are not replayed.

## Lifecycle

- **Auto-start:** When the GUI connects and the socket is not answering, it
  locates `cortlandd` (via `CORTLAND_DAEMON_BIN`, next to the `cortland`
  binary, `tools/cortlandd` in dev builds, or `PATH`) and spawns it fully
  detached (`fork` + `setsid` + double-fork) with `--socket <path>`. If
  `cortlandd` cannot be started, `TerminalView` logs a warning and falls back
  to an in-process `Pty`.
- **Closing a pane or tab:** Sends `Kill` to `cortlandd`, terminating the
  session's child process and removing the session.
- **Quitting or crashing the window:** With `[behavior] confirm_close = true`
  and daemon-backed agents/processes running, quitting prompts the user (stating
  whether they will keep running in the background when `keep_running_on_quit =
  true`, or be stopped when `keep_running_on_quit = false`). By default
  (`keep_running_on_quit = true`), closing the window kills idle bare shells at
  their prompt while leaving busy panes (anything running in the foreground, or
  a command pane started with `argv`/`command`) alive in `cortlandd`. With
  `keep_running_on_quit = false`, quitting kills all sessions. **Stop All
  Sessions** in the command palette sends `KillAll` to `cortlandd`.
- **Reopening unattached sessions on launch (never auto-kill):** On every
  launch, regardless of `restore_session`, Cortland first probes `cortlandd`
  (upgrading a stale v2+ daemon via `--takeover`, or surfacing the legacy v1
  banner without touching a v1 daemon), lets `restore_session` (if enabled)
  reattach its saved layout, and then queries `cortlandd` for any remaining
  unattached sessions. Every unattached session—live or exited, busy or bare
  shell—is reopened in its own tab (preserving pane id, cwd, title/name,
  command/argv, and sandbox state via `meta`) so startup never auto-kills a
  session; the user closes what they don't want.
- **No silent quit & logging:** A restored or reopened pane that fails to attach
  or exits stays open in its exited state with a one-line reason instead of
  closing its tab. If the last tab closes on its own (not a user close action),
  Cortland opens a fresh tab instead of quitting. `cortlandd` lifecycle,
  handoff, reconnect, and attach errors are appended to
  `~/.local/state/cortland/cortlandd.log` (or `$XDG_STATE_HOME/cortland/cortlandd.log`),
  rotated at 1 MiB to `cortlandd.log.1`.
- **Idle exit & exited-session retention:** If a session exits while no window
  is attached, `cortlandd` releases its PTY fd but retains its replay buffer
  and exit code for up to 24 hours (`--exited-ttl` /
  `CORTLAND_DAEMON_EXITED_TTL_MS`, capped at 64 retained exited sessions,
  oldest evicted FIFO). When a window reattaches, `cortlandd` replies with
  `exited: true`, streams the replay buffer, sends `Exited`, and discards the
  session so the pane displays its final output and exited state rather than
  starting a fresh shell. When `cortlandd` has zero sessions (active or
  retained) and zero connected clients, it starts an idle timer (default 30 s,
  overridable with `--idle-timeout` or `CORTLAND_DAEMON_IDLE_MS`) and exits
  cleanly when the timer expires.

---

# Milestone 2 (Step 2): Daemon-Owned State, Approvals & Control Socket

In Milestone 1, `cortlandd` owned only PTYs while the GUI window owned the
control socket (`cortland.sock`), `AgentStateDetector`, `ApprovalDesk`,
telemetry, and `taskboard`. As a result, a reattached agent's status was blank
until its next hook, and `cortland-ctl`, `cortland-api`, and `cortland-mcp`
stopped working whenever no window was open.

In Milestone 2, `cortlandd` becomes the source of truth for agent state, hooks,
approvals, telemetry, and the control socket. The GUI window becomes a client
of `cortlandd` for that state and only handles GUI-bound commands forwarded
from the daemon.

## Proposed Sub-Steps

- **Step 2a (this pass):** Control sockets (`cortland.sock` +
  `cortland-sandbox.sock`), per-session `AgentStateDetector` & hooks
  (`agent_status`), telemetry (`report_telemetry`/`reset_telemetry`),
  `ApprovalDesk` (`show_diff` approvals, `approval_list`, `approval_resolve`),
  direct headless commands (`ping`, `pane_list`, `agent_list`, `agent_summary`,
  `status_summary`, `pane_current`, `pane_rename`, `pane_send_text`,
  `pane_run`, `pane_send_key`, `pane_sandbox_info`, `wait_agent_status`,
  `events`), and the window control channel (`WindowAttach`, `StateSnapshot`,
  `StateEvent`, `WindowUpdate`, `ForwardRequest`/`ForwardResponse`).
  - With no window open, `cortland-ctl agent-list`, `pane list`, `approval
    list`, `approval accept/reject`, `agent-status`, `pane send/run`,
    `wait agent-status`, `events`, `cortland-api`, and `cortland-mcp` all work
    against `cortlandd`.
  - On window detach/reattach, every reattached pane immediately shows its
    hook-reported agent status, timestamp, telemetry, and any pending approvals.
- **Step 2b (follow-up):** Move `taskboard` (`task_*`), `agentmail`
  (`pane_message`, `wait_children`), headless `task_spawn`, git worktree
  commands (`worktree_list`/`remove`/`prune`), and daemon-side `pane_read` /
  `wait_output` from the replay ring buffer into `cortlandd` so multi-agent
  task orchestration and screen reads also run with no window attached. (During
  Step 2a, these commands continue to work identically whenever a window is
  attached via `ForwardRequest` → `Automation`, and return `no_window: true`
  when detached.)

## What Moves into `cortlandd` vs. What Stays in the Window

| Component / Command | Owner in Step 2a | Behavior with No Window Attached |
|---|---|---|
| Control sockets (`cortland.sock`, `cortland-sandbox.sock`) | `cortlandd` | Always listening while `cortlandd` runs |
| `AgentStateDetector` per session (`agent_status`, PTY input, exit, parked approval) | `cortlandd` | Updated live; survives detach/reattach |
| Telemetry (`report_telemetry`, `reset_telemetry`) & rate card | `cortlandd` | Updated live; included in `agent_list` / `agent_summary` |
| `ApprovalDesk` (`show_diff` approval path, `approval_list`, `approval_resolve`) | `cortlandd` | Parked approvals stay queued across window close; resolvable via `cortland-ctl` / `cortland-api` / `cortland-mcp` |
| `ping`, `pane_list`, `agent_list`, `agent_summary`, `status_summary`, `pane_current` (by `pane_id`), `pane_rename`, `pane_send_text`, `pane_run`, `pane_send_key`, `pane_sandbox_info`, `wait_agent_status`, `events` | `cortlandd` | Answered directly by `cortlandd` |
| `pane_close` | `cortlandd` (forwarded when window attached) | Kills daemon session directly when detached; forwards to window when attached so QML removes the split/tab |
| `new_tab`, `pane_split`, `pane_focus`, `focus_attention`, `show_diff` (open file: empty `old` & `new`), `agent_ready`/`busy`/`done`/`idle` (legacy tab badge) | Window (forwarded via `ForwardRequest`) | Replies `{"ok":false,"error":"No window attached","no_window":true}` |
| `pane_read`, `wait_output`, non-hook text heuristics & `gated` screen polling | Window (VT grid lives in `TerminalView`) | Replies `{"ok":false,"error":"No window attached","no_window":true}` |
| `task_*`, `pane_message`, `wait_children`, `worktree_*`, `extension_*` | Window in Step 2a (forwarded); tasks/mail/worktrees move to `cortlandd` in Step 2b | Replies `"No window attached"` in Step 2a |
| `TurnCoordinator`, `ChangesModel`, `EditorDocument`, `FileTreeModel`, `GitPanelModel`, `Notifier`, `SessionRecallModel`, `PaneLayout` | Window | Window-local UI state; `Notifier` reacts to daemon `StateEvent` pushes |

## Control Socket Path, Ownership & Single-Instance Launch

- **Ownership:** `cortlandd` accepts `--control-socket <path>` (default:
  `$CORTLAND_SOCKET_PATH` if set, else `~/.config/cortland/cortland.sock`; pass
  `--no-control-socket` to disable in isolated PTY-only tests). When enabled,
  `cortlandd` binds both `<control-socket>` and its restricted sibling
  `cortland-sandbox.sock` in the same directory (`0700` dir, `0600` socket,
  `SO_PEERCRED` uid check).
- **Auto-start from the GUI:** When the GUI auto-starts `cortlandd`, it passes
  `--socket <daemonSock> --control-socket <controlSock>` (and `--config
  <configPath>` when `CORTLAND_CONFIG_FILE` is set).
- **Sandbox isolation (unchanged):** Sandboxed panes still get
  `cortland-sandbox.sock` bind-mounted at `CORTLAND_SOCKET_PATH` and
  `cortlandd.sock` masked with `--ro-bind /dev/null <daemonSocketPath>`, with
  `CORTLAND_DAEMON_SOCKET` / `CORTLAND_DAEMON_BIN` unset. `cortlandd` enforces
  the same `SO_PEERCRED` → `/proc/<pid>/stat` caller lookup and
  `Sandbox::mayDrive` / `maySee` checks on restricted connections.
- **Single-instance relaunch (`singleinstance::forwardNewTab`):** When a user
  closes the window while `cortlandd` stays alive, `cortland.sock` is still
  listening. A subsequent `cortland` launch sends `{"action":"new_tab","raise":true}`:
  - If a window **is** attached, `cortlandd` forwards `new_tab` to it, the
    window opens a tab and raises itself, and the second launch exits `0`.
  - If **no** window is attached, `cortlandd` replies
    `{"ok":false,"error":"No window attached","no_window":true}`.
    `singleinstance::forwardNewTab` treats `no_window: true` as
    `Result::NotRunning`, so the new `cortland` process launches normally,
    attaches to `cortlandd`, and reopens all running sessions.
- **Control-socket protocol compatibility:** Every request/response format in
  `docs/protocol.md` stays wire-compatible with the macOS app, `cortland-ctl`,
  `cortland-agent-status`, `cortland-telemetry`, `cortland-api`, and
  `cortland-mcp`. `no_window` is an optional boolean field on error responses.

## Daemon Wire Protocol Additions (Backward-Compatible, Protocol v2)

All additions are additive optional JSON fields or new frame types; existing
v2 PTY clients continue to work unchanged, so `kProtocolVersion` remains `2`.

### Optional Fields on Existing Frames

- **`Attached` (`0x06`)** and **`SessionList` (`0x10`)** entries include an
  optional `agentState` object:
  ```json
  {
    "state": "working",
    "changedAtMs": 1796234400000,
    "hookAuthoritative": true,
    "staleHelper": false,
    "name": "impl",
    "tabId": "...",
    "tabTitle": "cortland (main)",
    "telemetry": { "model": "...", "cost_usd": 0.12 }
  }
  ```
- **`HandoffSession` (`0x13`)** includes the same optional `agentState` object
  so live upgrades preserve hook-reported agent state and telemetry.

### Window Control Channel Frames

The GUI maintains one persistent control connection to `cortlandd.sock`
(separate from per-pane `DaemonPty` connections) using these frames:

| Type | Code | Direction | Payload |
|---|---|---|---|
| `WindowAttach` | `0x20` | W → S | UTF-8 JSON: `{controlSocketPath?, configPath?, sessionAutoApprove?}` |
| `WindowAttachAck` | `0x21` | S → W | UTF-8 JSON: `{ok, ownsControlSocket, controlSocketPath?, snapshot?, error?}` |
| `StateEvent` | `0x22` | S → W | UTF-8 JSON: `{kind: "agent_state"\|"telemetry"\|"approvals"\|"diff"\|"pane_renamed"\|"session_closed", ...}` |
| `WindowUpdate` | `0x23` | W → S | UTF-8 JSON: `{kind: "pane_meta"\|"focus"\|"tab_titles"\|"heuristic_state"\|"command_finished"\|"approval_resolve"\|"session_auto_approve"\|"config_reload", ...}` |
| `ForwardRequest` | `0x24` | S → W | UTF-8 JSON: `{reqId, restricted, peerPid, callerPane?, request: <IPC JSON object>}` |
| `ForwardResponse` | `0x25` | W → S | UTF-8 JSON: `{reqId, response: <IPC JSON object>}` |

## Window Sync on Attach & Detach

1. **Startup:** The GUI probes `cortlandd` (auto-starting it with
   `--control-socket` if not running, or upgrading a stale v2+ daemon via
   `--takeover`).
2. **Control channel attach:** The GUI connects to `cortlandd.sock` and sends
   `WindowAttach`. `cortlandd` replies with `WindowAttachAck` containing
   `ownsControlSocket: true` and a full `snapshot`:
   - `sessions`: map of `sessionId` / `paneId` → `agentState` (state,
     `changedAtMs`, `hookAuthoritative`, `telemetry`, `name`, `tabId`,
     `tabTitle`).
   - `approvals`: current pending approval entries (same shape as
     `ApprovalDesk::pending()`) and `sessionAutoApprove`.
3. **Immediate UI hydration:**
   - `ApprovalDesk` (in daemon-client mode) hydrates its `pending` list from
     `snapshot.approvals` and forwards `resolve()` / `setSessionAutoApprove()`
     calls to `cortlandd` via `WindowUpdate`.
   - Each `TerminalView` that reattaches to a daemon session reads
     `Attached.agentState` (or `snapshot.sessions`) and calls
     `AgentStateDetector::restoreState(state, changedAt, hookAuthoritative)` so
     the tab badge and Agents panel immediately show `working`/`ready`/`done`
     without waiting for the next hook.
   - `Automation` hydrates `m_telemetry` and emits `agentStatesChanged()` /
     `agentRowsChanged()`.
4. **Live updates while attached:**
   - Hooks (`agent_status`), telemetry (`report_telemetry`), and approvals
     (`show_diff`, `approval_resolve`) arrive at `cortlandd`'s control socket,
     mutate daemon state, and push `StateEvent` to the window.
   - GUI-originated metadata changes (tab rename, focused pane change, OSC 133
     `commandFinished`, non-hook text heuristic transitions) are sent to
     `cortlandd` via `WindowUpdate`.
   - GUI-only control-socket requests (`new_tab`, `pane_split`, `pane_read`,
     `wait_output`, `pane_focus`, `focus_attention`, `task_*`, etc.) are
     forwarded to the window via `ForwardRequest` and answered via
     `ForwardResponse`.
5. **Window detach (quit or crash) & idle exit:**
   - Closing the window disconnects the `WindowAttach` connection.
   - `cortlandd` fails any in-flight `ForwardRequest`s with `"No window
     attached"`, keeps all running sessions, agent states, telemetry, and
     parked approvals intact, and continues serving `cortland.sock` directly.
   - **Idle exit rule:** Control-socket connections (`cortland-ctl status
     --follow` from Waybar, `events --follow`, `wait_*`, `cortland-api`'s
     long-lived connection) do **not** keep `cortlandd` alive. Once there are
     zero sessions (active or retained), zero parked approvals, and no
     `WindowAttach` / PTY clients on `cortlandd.sock`, the idle timer runs and
     `cortlandd` exits cleanly when it expires (draining any parked approvals
     if shutting down via signal, closing control-socket followers, and
     unlinking `cortland.sock` / `cortland-sandbox.sock`).

## Fallback When `cortlandd` Is Unavailable or Legacy

- If `cortlandd` cannot be started, is a legacy v1 daemon, or is an older v2
  daemon (Step 1 `cortlandd`, which replies `FrameType::Error("unknown frame
  type")` and leaves the connection open), or does not respond to
  `WindowAttach` within a bounded timeout (2 s), or reports
  `ownsControlSocket: false`, the GUI closes the control connection and falls
  back cleanly to its Milestone 1 behavior: it binds `IpcServer` on
  `cortland.sock` and `cortland-sandbox.sock` in-process and runs `Automation`
  and `ApprovalDesk` locally. The startup wait is always bounded so the window
  never hangs.
- **Isolation:** Tests and dev builds never bind or unlink the real
  `~/.config/cortland/cortland.sock` or
  `$XDG_RUNTIME_DIR/cortland/cortlandd.sock`. `DaemonServer` leaves its
  control socket disabled unless explicitly passed a path, and dev/`--script`
  launches derive isolated temp/sibling socket paths.
- Existing unit tests that instantiate `IpcServer`, `Automation`, and
  `ApprovalDesk` directly without a daemon continue to work unchanged.

## UI Thread & Async I/O

Once the GUI window is running, no wait on `cortlandd` runs synchronously on
the UI thread:

- **Pane open, attach, and reattach:** `TerminalView::start()` uses
  `DaemonPty::startAsync()` and `DaemonPty::attachAsync()`, which run socket
  connect, optional auto-start/takeover, `Hello`/`HelloAck`, and
  `Spawn`/`Spawned` or `Attach`/`Attached` on a worker thread and deliver the
  connected fd back to the GUI thread (where non-blocking `QSocketNotifier`
  handles all subsequent I/O). While `TerminalView::connecting` is true, the
  pane appears immediately with a `"Connecting…"` indicator, buffers keystrokes
  and resizes, and flushes/applies them in order once connected (or forwards
  buffered input to the in-process `Pty` fallback if daemon start fails).
  Transparent client reconnect (`DaemonPty::attemptReconnect`) likewise runs
  off the UI thread.
- **Dead-daemon recovery & control reconnect:** When `DaemonControlClient`
  loses its connection, both `attemptReconnect()` and dead-daemon restart
  (`startRestartAndReattach()`, called from `main.cpp` on `disconnected`) run
  on a worker thread so the window stays responsive while `cortlandd` restarts
  or falls back to in-process `IpcServer`.
- **Bounded synchronous startup checks:** In `src/main.cpp`, the initial
  startup checks that run *before* the QML window is loaded or shown
  (`SessionStore::checkDaemonOnStartup`, `DaemonPty::ensureDaemonRunning`, and
  the initial `DaemonControlClient::attach` with its 1 s budget) intentionally
  remain synchronous and bounded.

## Migration & Live Upgrade (`--takeover`)

- When a Step-2 GUI encounters a Milestone-1 v2 `cortlandd` (different
  `buildId`), startup runs `cortlandd --socket <daemonSock> --control-socket
  <controlSock> --takeover`:
  - The old v2 daemon hands off all live/exited PTY sessions over `SCM_RIGHTS`
    (with no `agentState` field, which the new daemon defaults to `idle`).
  - The new `cortlandd` binds both `cortlandd.sock` and `cortland.sock` /
    `cortland-sandbox.sock`.
- When a newer Step-2+ `cortlandd` takes over from an existing Step-2
  `cortlandd`:
  - `HandoffSession` includes `agentState` (state, `changedAtMs`,
    `hookAuthoritative`, telemetry, name, tab metadata), so agent status
    survives daemon upgrades too.
  - At `HandoffCommit`, the old daemon unlinks `cortland.sock` and
    `cortland-sandbox.sock` alongside `cortlandd.sock` (and drains any parked
    in-flight `show_diff` connections, since their client fds belong to the old
    daemon), and the new daemon immediately binds all three sockets.
  - The GUI's `DaemonControlClient` reconnects with exponential backoff (same
    pattern as `DaemonPty`) and re-sends `WindowAttach`.

---

# Milestone 2, Step 2b: Tasks, Agent Mail, Worktrees & Headless Screen Reads

Step 2b moves multi-agent task orchestration, agent mail, git worktree commands,
headless worker spawning, and replay-backed `pane_read` / `wait_output` into
`cortlandd` so full lead/worker workflows run with no GUI window open.

## What Moves into `cortlandd`

| Component / Command | Owner in Step 2b | Behavior with No Window Attached |
|---|---|---|
| `task_new`, `task_spawn`, `task_ask`, `task_report`, `task_note`, `task_status`, `task_accept`, `task_close`, `task_done` | `cortlandd` | Full lifecycle works headlessly; task `.md` files in `.cortland/tasks/` keep the same format |
| `pane_message`, `wait_children`, worker exit reports (`onSessionExited`) | `cortlandd` | Envelopes delivered to PTY via per-pane outbox; `wait_children` wakes on message/question/report/exit |
| `worktree_list`, `worktree_remove`, `worktree_prune` | `cortlandd` (background thread) | Runs git off the daemon event loop; enforces sandbox `gitConfigProtected` and confinement rules |
| `pane_split` (headless fallback) & `task_spawn` | `cortlandd` (forwards visual split when window attached) | Spawns a daemon session directly with no tab yet; when a window attaches it reopens as a tab |
| `pane_read`, `wait_output` | `cortlandd` (forwards attached panes when window attached) | Served from daemon's replay buffer + on-demand `libghostty-vt` rendering and live `StreamScanner` transcript matching |
| Named target resolution (`panenames::resolve`) | `cortlandd` | Resolves UUIDs, task worker aliases (`tk3f9.2`), short ids, pane names, and single-pane tab titles directly |
| `new_tab`, `pane_focus`, `focus_attention`, `show_diff` (open file), legacy `agent_*` tab badges | Window (forwarded) | Replies `{"ok":false,"error":"No window attached","no_window":true}` |

All sandbox confinement rules (`Sandbox::mayDrive`, `Sandbox::maySee` including
a worker's visibility of its lead, workspace confinement, `gitConfigProtected`,
and task visibility) are enforced identically in `cortlandd`.

## Headless Spawn (`task_spawn` and `pane_split`)

- **With a window attached:** `task_spawn` validates arguments, creates the
  `taskboard::Worker` entry (`status = "starting"`), resolves any `worktree` in
  a background thread, and forwards a `pane_split` request to the window so QML
  creates the visible split (preserving the 4-pane tab limit, split direction,
  and focus). On `ForwardResponse`, `cortlandd` records `worker.paneId`, sets
  `worker.status = "working"`, sets `m_parentOf[paneId] = leadPane`, saves the
  task file, and pushes a `tasks` `StateEvent`. On split error, the worker entry
  is rolled back and the task file re-saved.
- **With no window attached:** `task_spawn` (and `pane_split`) spawns a
  `DaemonSession` directly inside `cortlandd` with `tabId` empty:
  - Allocates a unique `paneId` via `panenames::newPaneId`.
  - Resolves `worktree` off the main thread if requested (applying sandbox
    worktree confinement when restricted).
  - Calls the shared `panelaunch::buildSpec` + `panelaunch::prepare` builder
    used by both `TerminalView` and `cortlandd` so headless and window-spawned
    panes cannot drift: starts
    from the last attached window's environment (sent in `WindowAttach`, else
    `cortlandd`'s own), merges `[terminal] env`, `TERM_PROGRAM`,
    `TERM_PROGRAM_VERSION`, `CORTLAND_ENV`, `CORTLAND_SOCKET_PATH`,
    `CORTLAND_APPROVAL_MODE`, `CORTLAND_APPROVAL_MODE_FILE`,
    `CORTLAND_SHIM_DIR`, `CORTLAND_PANE_ID`, `TERM`, and `COLORTERM`; wraps
    `argv` with `CORTLAND_SHIM_DIR` first on `PATH` (preserving approval-mode
    wrapper shims for `claude`/`codex`/`agy`) or prepares shell integration for
    bare shells; appends Cortland's worker brief; and applies
    `Sandbox::buildArgs` + `CORTLAND_SANDBOX*` env when sandboxed (failing
    cleanly if `bwrap` is unavailable).
  - Stores full session metadata (`paneId`, `cwd`, `name`, `argv`, `sandbox*`,
    `worktreeBranch`) so when a GUI window later attaches, the existing
    `SessionStore::reopenUnattachedSessions` path automatically opens every
    unattached live or exited session in its own tab.
- **`task_close` / `task_done`:** When a window is attached, closes worker panes
  via forwarded `pane_close` (preserving the single-pane tab rule); when
  detached, terminates the worker's daemon session directly.

## Daemon-Side `pane_read` & `wait_output`

`cortlandd` links the existing static `libghostty-vt.a` (pure C, no `QtGui`
dependency) via a small `HeadlessVt` helper:

- **Attached panes with a window:** `pane_read` and `wait_output` continue to
  forward to the window so live viewport scroll position and `TerminalView`
  state stay exact.
- **Detached / headless panes:**
  - `pane_read` (`source: "visible"`): feeds `session->replay.snapshot()` into
    an on-demand `GhosttyTerminal(lastCols, lastRows)`, reads viewport rows with
    dim ghost-text marking, drops trailing blank rows, and returns the bottom 12
    rows (or `lines` if smaller), matching `TerminalView::readVisible`.
  - `pane_read` (`source: "recent"`): each `DaemonSession` tracks monotonic
    `totalOutputBytes` (`dropped = totalOutputBytes - replay.size()`), emitting
    cursors `<generation>:<totalOutputBytes>`. Valid incremental cursors slice
    the unread tail through `StreamScanner::transcript` (or return the
    alternate-screen frame when in alt-screen); missing/evicted cursors render
    the replay buffer via `GhosttyTerminal` (`screenText`) with `truncated: true`
    when `since` was non-empty.
  - `pane_read` (`format: "json"`): scans `replay` with `StreamScanner` for
    OSC 133 `C`/`D` marks to return `commands`.
  - `wait_output`: checks `StreamScanner::transcript(replay)` and visible text
    immediately; if unmatched, registers a per-session waiter that checks
    incoming `onSessionOutput` chunks (with a `match.size() - 1` carry buffer)
    until matched, timed out, or the session closes.
  - Worker exit reports (`onSessionExited`) use the same on-demand visible
    reader to populate `agentmail::exitReport`.

## Window Sync for Tasks & Agent Mail

All additions are optional JSON fields or new `kind` values on existing v2
frames (`kProtocolVersion` remains `2`):

- **`WindowAttach` (`0x20`, Window → Daemon):** adds optional `windowEnv`
  (array of `KEY=VALUE` strings so headless spawns inherit the window's
  session environment) and optional `initialTasks` / `initialParentOf` (for
  migrating in-flight tasks from a Step-2a/in-process window to a freshly
  upgraded Step-2b daemon whose task table is empty).
- **`WindowAttachAck.snapshot`:** adds optional `tasks` (serialized
  `taskboard::Task` list) and `parentOf` (`workerPaneId -> leadPaneId` map).
- **`StateEvent` (`0x22`, Daemon → Window):** adds `kind: "tasks"` carrying
  `{tasks, parentOf}` whenever task or worker state changes. `Automation`
  hydrates its local `m_tasks` / `m_parentOf` mirror from the snapshot and
  `tasks` events and emits `agentRowsChanged()`, keeping `paneTags`, worker
  badges, and the Agents panel in sync across detach/reattach.
- **`WindowUpdate` (`0x23`, Window → Daemon):** `pane_meta` adds optional
  `repoRoot` and `sandboxGitConfigProtected` so daemon-side `task_new` and
  sandboxed `worktree_*` have exact repository metadata for window-spawned
  panes.
- **Outbox delivery:** `cortlandd` maintains the per-pane mail outbox, pausing
  briefly when `handleInput` saw recent user keystrokes, and writes envelopes +
  150 ms `\r` directly to the target session's PTY.

## Migration & Live Upgrade (`--takeover`)

- **From a Step-2a daemon:** The old 2a daemon does not send task/mail state,
  and the old window has already exited before the new window/daemon starts.
  To prevent open tasks from being orphaned across the 2a → 2b upgrade (or a
  daemon restart), `taskboard::render` appends a hidden trailing HTML comment
  (`<!-- cortland-task:<json> -->`) carrying the task's `leadPane`, worker
  `paneId`s, statuses, and log while leaving the visible Markdown unchanged.
  Both the window and `cortlandd` write this block. At startup, session spawn,
  and after takeover, `cortlandd` scans `<repoRoot or cwd>/.cortland/tasks/*.md`
  for its live sessions, reloads any open (not `done`) task whose lead or
  worker panes are still alive, and rebinds `m_parentOf[worker.paneId] =
  leadPane` so `task status`, `report`, `ask`, and `wait children` continue
  uninterrupted. (If an attaching window also sends `initialTasks` /
  `initialParentOf`, those are adopted when the daemon has none.)
- **Between Step-2b+ daemons:**
  - Adds optional `HandoffState` frame (`0x18`, Old → New, sent right before
    `HandoffEnd`) carrying `{tasks, parentOf, childEvents, outbox, windowEnv}`.
  - `HandoffSession` adds optional `totalOutputBytes` so `pane_read` `since`
    cursors survive takeover.
  - **In-flight waiters:** Control-socket connections (`wait_children`,
    `wait_output`, `wait_agent_status`, `events`) belong to the old daemon's
    fds and cannot be transferred; at `HandoffCommit` the old daemon replies
    `{"ok":false,"error":"cortlandd upgrading"}` (same as `ForwardRequest`)
    while preserving any unconsumed `childEvents` in `HandoffState`.
    `cortland-ctl`'s wait commands (`wait children`, `wait output`,
    `wait agent-status`, `wait event`, and `events --follow`) retry once
    against the new daemon on `"cortlandd upgrading"` (or reconnect on EOF
    during takeover) so a lead waiting on workers survives an upgrade without
    failing.
