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
- `[sessions] keep_running_on_quit = true` setting and **End All Sessions**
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
- When `HOME` isn't the account's own home folder and that path would be in
  `/run/user/<uid>` or the `/tmp` fallback, the socket is `home-<hash>.sock`
  in the same folder, so a dev build with a scratch `HOME` can't take over the
  real `cortlandd`.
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
- **Unsupported daemon:** a daemon that rejects the client's `Hello` is a
  version mismatch. The GUI never kills or takes it over; new panes show the
  error instead of starting.

### Session & I/O Frames

| Type | Code | Direction | Payload |
|---|---|---|---|
| `Spawn` | `0x03` | C → S | UTF-8 JSON: `{sessionId?, program, args, cwd, env, replaceEnv?, cols, rows, pixelWidth, pixelHeight, scopedToSelf, replayCapacity?, meta?}` |
| `Spawned` | `0x04` | S → C | UTF-8 JSON: `{ok, sessionId?, pid?, error?}` |
| `Attach` | `0x05` | C → S | UTF-8 JSON: `{sessionId, cols, rows, pixelWidth, pixelHeight, replay?, keepHeadless?}` (`replay` defaults to `true`; `false` skips replay on transparent reconnect. An attach clears a headless session's `meta.headless`, so it reopens like any other; `keepHeadless: true`, the Agents inbox's agent view, leaves it set) |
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
8. **Sandboxed sessions survive a takeover.** `bwrap` runs with
   `--die-with-parent`, so it must never be the daemon's own child: the old
   daemon exits after the handoff, and bwrap would kill the whole sandbox.
   `cortlandd` therefore never execs `bwrap` directly. A session whose program
   is `bwrap` runs as `/proc/self/exe --sandbox-parent <bwrap> <args…>` (see
   `Pty::setSandboxParent`): a small process that runs no Qt and keeps no
   daemon state (`comm` is `sandbox-parent`). It forks bwrap, stays its parent,
   and exits with bwrap's status. This sandbox parent is the session's root
   process, the one whose master fd and `pidfd` are handed over. It survives
   the old daemon's exit like any unsandboxed shell, and bwrap's parent never
   changes.

   **When the daemon dies without a handoff** (crash, `SIGKILL`, OOM), the last
   copy of the pty master closes and the kernel hangs up the terminal. The
   sandbox parent is the session leader, so it gets `SIGHUP`. It gives the
   sandbox one second to exit on the hangup its foreground also got, then exits
   on `SIGALRM`. `--die-with-parent` then kills outer `bwrap` with `SIGKILL`,
   which kills bwrap's init (pid 1 of the sandbox's pid namespace) and every
   process in the namespace with it, including ones that ignore `SIGHUP` or
   left the session with `setsid`. Nothing in the sandbox outlives it by more
   than a second or so. `SIGTERM` is handled the same way, and `SIGKILL` of the
   sandbox parent takes the sandbox down at once. A takeover sends no hangup:
   the master fd is open in one daemon or the other at every moment.
   (Relying on the hangup alone, without `--die-with-parent`, would not work:
   bwrap's init ignores `SIGHUP`, and so can anything inside, so the sandbox
   would stay up with nothing attached.) Sandboxed panes that the window runs
   itself, without a daemon, still exec bwrap directly: their parent never
   changes.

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

When the ring has dropped older output, the replay may start inside an escape
sequence or a UTF-8 character, so it is sent prefixed with CAN (`0x18`, which
returns the terminal's parser to ground) and without leading UTF-8
continuation bytes. `Attached.replayBytes` counts exactly the replay bytes that
follow. The window mutes the terminal's replies to queries in the replay until
it has fed that many bytes (or `ReplayDone` arrives); a fallback timer covers a
daemon that sends neither, and it starts over while replay data is still
arriving or waiting unread.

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
  and daemon-backed or headless sessions running, quitting says what is running
  and offers **Quit and keep sessions** or **Quit and end sessions** (which
  sends `KillAll`, so headless workers and other windows' sessions end too);
  `keep_running_on_quit` picks the default button, and what happens unasked.
  With unsaved edits it also offers **Save**, the default then, which saves them
  and asks again about the sessions alone. By default
  (`keep_running_on_quit = true`), closing the window kills idle bare shells at
  their prompt while leaving busy panes (anything running in the foreground, or
  a command pane started with `argv`/`command`) alive in `cortlandd`. With
  `keep_running_on_quit = false`, quitting kills all sessions. **End All
  Sessions** in the command palette counts the running sessions, asks, then
  sends `KillAll` to `cortlandd` and closes the panes whose sessions it ended,
  worker and restored panes included. Editors stay, as do panes that had
  already exited.
- **Reopening unattached sessions on launch (never auto-kill):** On every
  launch, regardless of `restore_session`, Cortland first probes `cortlandd`
  (upgrading a stale daemon via `--takeover`), lets `restore_session` (if
  enabled) reattach its saved layout, and then queries `cortlandd` for any remaining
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
  session (but see [Risky Change Alarm](#risky-change-alarm)) so the pane displays its final output and exited state rather than
  starting a fresh shell. When `cortlandd` has zero sessions (active or
  retained) and zero connected clients, it starts an idle timer (default 30 s,
  overridable with `--idle-timeout` or `CORTLAND_DAEMON_IDLE_MS`) and exits
  cleanly when the timer expires.

---

# Milestone 2 (Step 2): Daemon-Owned State, Approvals & Control Socket

In Milestone 1, `cortlandd` owned only PTYs while the GUI window owned the
control socket (`cortland.sock`), `AgentStateDetector`, `ApprovalDesk`,
telemetry, and `taskboard`. As a result, a reattached agent's status was blank
until its next hook, and `cortland-ctl` and `cortland-api`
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
    `wait agent-status`, `events`, and `cortland-api` all work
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
| `ApprovalDesk` (`show_diff` approval path, `approval_list`, `approval_resolve`) | `cortlandd` | Parked approvals stay queued across window close; resolvable via `cortland-ctl` / `cortland-api` |
| `ping`, `pane_list`, `agent_list`, `agent_summary`, `status_summary`, `pane_current` (by `pane_id`), `pane_rename`, `pane_send_text`, `pane_run`, `pane_send_key`, `pane_sandbox_info`, `wait_agent_status`, `events` | `cortlandd` | Answered directly by `cortlandd` |
| `pane_close` | `cortlandd` (forwarded when window attached) | Kills daemon session directly when detached; forwards to window when attached so QML removes the split/tab |
| `new_tab`, `pane_split`, `pane_focus`, `focus_attention`, `show_diff` (open file: empty `old` & `new`), `agent_ready`/`busy`/`done`/`idle` (legacy tab badge) | Window (forwarded via `ForwardRequest`) | Replies `{"ok":false,"error":"No window attached","no_window":true}` |
| `open_url` | `cortlandd` decides whether the caller may, then the window decides again and opens it (protocol §13.10) | Replies `{"ok":false,"error":"Couldn't open the link: Cortland has no window open.","no_window":true}` |
| `pane_read`, `wait_output`, non-hook text heuristics | Window (VT grid lives in `TerminalView`) | Replies `{"ok":false,"error":"No window attached","no_window":true}` |
| `task_*`, `pane_message`, `wait_children`, `worktree_*` | Window in Step 2a (forwarded); tasks/mail/worktrees move to `cortlandd` in Step 2b | Replies `"No window attached"` in Step 2a |
| `TurnCoordinator` and checks (`VerifyModel`, `verify_run`) | Window for its panes; `cortlandd` for sessions with no pane and queue workers | Run for headless workers and queue workers ([below](#checks-for-headless-workers)) |
| Risky change alarm (`RiskAlarm`) | Scanning: as for checks. Warnings and the ignore list: `cortlandd` | Headless turns are scanned; every session's warnings are kept ([below](#risky-change-alarm)) |
| `ChangesModel`, `EditorDocument`, `FileTreeModel`, `GitPanelModel`, `Notifier`, `SessionRecallModel`, `PaneLayout` | Window | Window-local UI state; `Notifier` reacts to daemon `StateEvent` pushes |

## Control Socket Path, Ownership & Single-Instance Launch

- **Ownership:** `cortlandd` accepts `--control-socket <path>` (default:
  `$CORTLAND_SOCKET_PATH` if set, else `~/.config/cortland/cortland.sock`; pass
  `--no-control-socket` to disable in isolated PTY-only tests). When enabled,
  `cortlandd` binds both `<control-socket>` and its restricted counterpart
  in a folder of its own beside it (`cortland-sandbox/cortland.sock`; `0700`
  dirs, `0600` sockets, `SO_PEERCRED` uid check).
- **Auto-start from the GUI:** When the GUI auto-starts `cortlandd`, it passes
  `--socket <daemonSock> --control-socket <controlSock>` (and `--config
  <configPath>` when `CORTLAND_CONFIG_FILE` is set).
- **Sandbox isolation:** Sandboxed panes get the restricted socket's folder
  (`cortland-sandbox/`) mounted read-only, with `CORTLAND_SOCKET_PATH` a link
  into it, never `~/.config/cortland` itself: a takeover binds both sockets
  again, and a mount of the real socket's folder would then uncover the real
  one. Of `~/.config/cortland` only `shell-integration/`, `shims/` and
  `approval-mode-sandbox` are mounted, read-only. `cortlandd.sock` is masked
  with `--ro-bind /dev/null <daemonSocketPath>`, with `CORTLAND_DAEMON_SOCKET`
  / `CORTLAND_DAEMON_BIN` unset. `cortlandd` finds the calling pane on every
  request (`SO_PEERCRED` → `/proc/<pid>/stat`) and treats one from a
  sandboxed pane as restricted on either socket (`Sandbox::mayDrive` /
  `maySee`); a request on the sandbox socket whose pane it can't find is
  refused. An agent's pane can't type into or message a queue reviewer's pane
  (`pane_run`, `pane_send_text`, `pane_send_key`, `pane_message`), its
  worker's included.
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
  `cortland-agent-status`, `cortland-telemetry`, and
  `cortland-api`. `no_window` is an optional boolean field on error responses.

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
| `WindowAttach` | `0x20` | W → S | UTF-8 JSON: `{controlSocketPath?, configPath?, sessionAutoApprove?, headlessChecks?, queueChecks?}` |
| `WindowAttachAck` | `0x21` | S → W | UTF-8 JSON: `{ok, ownsControlSocket, controlSocketPath?, snapshot?, error?}` |
| `StateEvent` | `0x22` | S → W | UTF-8 JSON: `{kind: "agent_state"\|"telemetry"\|"approvals"\|"diff"\|"pane_renamed"\|"session_closed"\|"session_exited"\|"headless_checks"\|"checks_released"\|"risk_warnings"\|"risk_ignores"\|"risk_answer"\|"turn_released"\|"proof"\|"kept_proofs"\|"queue_leads"\|"queue_activity"\|"agent_work"\|"mail_held", ...}`. `mail_held` (`paneId`, `held`) says that mail for the pane waits on text nobody sent in its input box, or no longer does ("Outbox delivery" below): the window shows a notice in the pane while it's true. The WindowAttachAck snapshot's session entry has `mailHeld: true` then. `queue_activity` (`root`, `id`, `doing`) says what a queue worker is doing (protocol.md §7.7), or (`root`, `unit`, `agent`) what a fix's agent is. `proof` (`paneId`, `proof`) carries what a pane that is not a task's worker sent with `task_proof` (a worker's is on the worker, in `tasks`); an empty `proof` clears it when that pane's next turn starts. The WindowAttachAck snapshot has `proofs` (`{paneId: proof}`). `queue_leads` (`leads`: the whole list, sent when it changes; the snapshot has it as `queueLeads`) says which open panes lead what, in every queue cortlandd has loaded, and it loads those of the repositories open panes are in: each unfinished item whose lead's pane is open, `{root, id, title, state, stack?, stack_title?, waiting? (true: its question or verdict waits on the lead), lead (the pane), lead_label, pane? (its worker's, while that session runs)}`. Only windows get it, never the control sockets, so a sandboxed pane learns nothing from it. `agent_work` (`panes`: `{paneId: work}`, only those that changed, at most every 200 ms; the snapshot has all as `agentWork`) says what each pane's agent is doing and for what: `{doing? {text, since}, for? {as: "fixing"\|"working"\|"reviewing"\|"leads", id, title?, more? (how many other items it leads)}, worker? {text, since}}`, or `{}` for nothing any more. `worker` is what a lead's worker is doing, only while the lead's own turn is over; it is never the lead's `doing`. Never the command, and only to windows, as `queue_leads`. `kept_proofs` (`kept`: the whole list) carries the finished proof of panes that have closed, until the person dismisses it (protocol.md, "Kept proof"); the snapshot has it as `keptProofs`, and a cortlandd that keeps it lists the capability `kept_proofs`. A headless worker (`task_spawn`/`pane_split` with `headless`) is announced to every window with `session_opened` and `meta.headless: true`, its exit with `session_exited` (`sessionId`, `paneId`, `exitCode`); the WindowAttachAck snapshot's session entries carry `headless`, `meta` (and `exited`, `exitCode`) for such sessions. |
| `WindowUpdate` | `0x23` | W → S | UTF-8 JSON: `{kind: "pane_meta"\|"focus"\|"tab_titles"\|"heuristic_state"\|"command_finished"\|"ipc_event"\|"approval_resolve"\|"session_auto_approve"\|"config_reload"\|"verify_answered"\|"risk_warnings"\|"risk_ignore"\|"risk_unignore"\|"risk_ignores"\|"risk_ignores_changed"\|"risk_recheck", ...}`. `command_finished` (`sessionId`): a shell command finished in the pane showing the session, so `cortlandd` forgets the agent log reported there (`logPath`); its agent status doesn't change. A window never sends it for output `cortlandd` replays. `ipc_event` (`event`): sent at the same moment, a whole `command` event (protocol.md §4.3) for `cortlandd` to pass to its `events` subscribers under their filters and sandbox rules. It takes only `type: "command"`, only for a pane the window shows, and only from the window that has shown the session longest, so one command is one event when several windows show it. |
| `ForwardRequest` | `0x24` | S → W | UTF-8 JSON: `{reqId, restricted, peerPid, callerPane?, request: <IPC JSON object>}` |
| `ForwardResponse` | `0x25` | W → S | UTF-8 JSON: `{reqId, response: <IPC JSON object>}` |

## Checks for Headless Workers

`cortlandd` runs the project's checks (README, "Checks") for a session that no
window has as a pane, and for a queue worker in a tab or not, using the window's own `VerifyModel` and
`TurnCoordinator` (`tools/daemon/daemonchecks.cpp`).

- **One owner.** A session started with no pane belongs to `cortlandd`, window
  attached or not, until an `Attach` without `keepHeadless` (Keep as tab)
  makes it that window's. The agent view (`keepHeadless`) leaves it with
  `cortlandd`: the window neither snapshots nor checks it when the
  `WindowAttachAck` `capabilities` include `headless_checks`. A window that
  doesn't send `headlessChecks: true` in `WindowAttach` is older and checks
  what it shows, so `cortlandd` stands back while such a window has the
  session attached.
- **Queue workers.** A live session that is the worker of a task with a queue
  item is `cortlandd`'s too, in a tab, with that tab closed, or with no window
  open. A window whose `capabilities` include `queue_checks` neither snapshots
  nor checks it, and shows `cortlandd`'s result on its row. Keep as tab hands
  nothing over, and closing the window neither stops nor restarts a run. A
  window that doesn't send `queueChecks: true` is older and checks the tabs it
  shows: `cortlandd` stands back, and takes over when that window goes, with
  the turn under way and any run the queue had asked that window for. Once the
  worker's program has ended, a window runs its checks, as for any other pane.
  The window isn't sent each check's output: its Changes panel shows only the
  runs the person starts there.
- **One run per checkout, across processes.** A run holds a lock on
  `$XDG_STATE_HOME/cortland/check-locks/<hash of the root>`; checks run from the
  Changes panel wait for `cortlandd`'s in that checkout, and the other way
  round. A proof's commands share the lock among themselves.
- **When.** After a turn that changed files; a task's worker's wait until it
  reports, and again after feedback from its lead.
- **Sharing a checkout.** One run per root. Every worker whose reported turn it
  covers gets the result; a failure goes to the one whose turn started it, or
  another if that one has ended. A `verify_run` that covers a reported turn
  counts as that turn's run.
- **Sending back.** `[verify] headless_auto_send` (default true; `verify.toml`
  beats `config.toml`) types a failure into the worker as mail, at most
  `max_auto_rounds` times in a row. `auto_send` is for panes, a queue worker
  in a tab among them, also after its window closed or `cortlandd` was
  upgraded: what the queue sends back is its own.
- **Trust.** As in a window: a fetched `verify.toml` runs only with a saved
  "Always allow". Until then the state is `approval`. A window that saves an
  answer sends `WindowUpdate` `{kind: "verify_answered"}`; `cortlandd` reads
  the trust file again and runs what waited, or after "Don't run" drops it.
  The message itself grants nothing. For a queue worker in a tab, the window
  opens the question by itself, without "Allow once", at most once for each of
  its turns. A remote window can't answer for a file on the remote host.
- **Sandbox.** A sandboxed worker's checks run in its sandbox or not at all.
- **Result.** `StateEvent` `{kind: "headless_checks", sessionId, paneId,
  checks}` on each change, and `checks` in the snapshot's session entries:
  `{state, tries, root, trigger, reason}`, empty for nothing to show. `state`
  is `running`, `passed`, `fixing` (failed and sent back), `failed` (nothing
  more is sent), `approval`, `error` (`reason` says why they can't run) or
  `stopped` (the worker ended first). `tries` counts the runs after turns
  since they last passed. The task's log gets the outcome.
- **Keep as tab**, for a worker that isn't the queue's: `StateEvent` `{kind: "checks_released", sessionId, paneId,
  checks}` goes to the attaching window with the counts so far and, if a run
  was due, `due: true` and its `root`; the window runs it once the pane has
  attached, unless a newer turn's checks got there first.
- **`verify_run`** for a session whose checks are `cortlandd`'s is answered by `cortlandd`.
- **Lifetime.** Checks run off the event loop in their own process groups,
  killed when the session or daemon ends. The daemon doesn't idle-exit while
  one runs.
- **Takeover.** `HandoffSession` adds `paneless`, and `HandoffState` adds
  `checks`: by pane, `{turn, verify, status}`. The old daemon kills its runs at
  `HandoffCommit` and the new one starts them again; results and counts carry
  over. A `verify_run` waiting on the old daemon fails with `cortlandd
  upgrading`. From a daemon without these fields, `meta.headless` decides who
  owns a session and a turn under way counts from the takeover.

## Risky Change Alarm

After each turn its changes are scanned (README, "Risky changes";
`src/riskscan.h` has the rules, `src/riskalarm.h` the rest, and
`tools/daemon/daemonrisk.cpp` is `cortlandd`'s side).

- **Who scans.** Whoever runs the session's checks, by the same rules, so a turn
  is scanned once. Every turn is, a task worker's before its report too, and one
  that changed only git hooks. `[alarm] enabled` in the `config.toml` of the
  machine that scans turns it off.
- **With no window.** `cortlandd` scans a pane's turns while nothing is attached
  to it. A window tells it of each turn that begins (`risk_turn`), so it can
  finish one the window started; on `Attach` during a turn, `turn` in the
  reply's `agentState` lets the window go on with it from its real start. An
  `agent_state` event that arrives before that reply is applied after it.
- **Against what.** The turn's snapshot, plus a baseline taken with it: HEAD's
  reflog length, the remote-tracking tips and hashes of the hooks. A file is
  taken as pulled only when it's identical at a fetched tip that HEAD came to
  contain during the turn, and the turn neither committed nor pushed it. Pulled
  files are scanned for keys only. This goes by git's reflogs, which the agent
  can write, so a forged pull can still hide the other kinds of change.
- **Who keeps them.** `cortlandd`, by session, until the session is destroyed:
  past its program's exit and, as `risk` in `HandoffState`, a takeover. A window
  sends its panes' along and gets them back when it attaches. A headless session
  that ends in the agent view, or is shown there after it ended, is retained
  like one nobody was watching while it has warnings or its last turn is still
  being scanned. A pane's session that ends while attached is destroyed as
  usual, and the window keeps that pane's warnings while it stays open.
- **Rechecked** against their own snapshots after each turn and when a window
  shows them: undone ones go. A key goes only if HEAD hasn't moved since.
  `cortlandd` runs git only in checkouts where it scanned the session's turns
  itself (`scanned` in `HandoffState`'s `risk`), never in one that only a
  window's `risk_warnings` name.
- **Ignoring** is for windows only: no control-socket action, so no agent, can.
  `cortlandd` writes `$XDG_STATE_HOME/cortland/risk-ignores.json` on its host
  and tells every window. When it no longer has the warning (the pane's program
  ended), the window that does writes the file and sends `risk_ignores_changed`.
- **No secrets.** Messages, logs and files hold rules, paths, line numbers and
  hashes, never the text that matched.

A window uses all this only when the `WindowAttachAck` `capabilities` include
`risk_alarm`; otherwise it scans its own panes and keeps their warnings to
itself. Older windows ignore the new `StateEvent`s.

| Message | Kind | Fields |
|---|---|---|
| Snapshot session entry | | `risk`: `{warnings, turn, hooks?, off?}` (absent: nothing known). A warning is `{rule, path, line, message, fingerprint, root, repository, commit, head, headMoves, ignored?}`; `turn` is the last turn's snapshot; `off`: the alarm is off on this host |
| `StateEvent` | `risk_warnings` | `sessionId`, `paneId`, `risk`: replaces what was known |
| `StateEvent` | `risk_ignores` | `ignores`: `[{id, repository, label, scope, at}]`, `error?` when the list can't be read |
| `StateEvent` | `risk_answer` | `request`, `error?`: to the window that asked |
| `StateEvent` | `turn_released` | `sessionId`, `paneId`, `baseline`: Keep as tab during a turn, so the window can scan it |
| `WindowUpdate` | `risk_warnings` | `sessionId`, `paneId`, `risk`: a window's pane's. Not taken for a headless session |
| `WindowUpdate` | `risk_turn` | `sessionId`, `turn`: `{state, startedAtMs, baseline?}`, a pane's turn that began |
| `Attached` | | `agentState.turn`: the same, for a turn under way |
| `WindowUpdate` | `risk_ignore` | `request`, `sessionId`, `id` (the fingerprint), `scope` (`warning`, `file`, `project`) |
| `WindowUpdate` | `risk_unignore` | `request`, `repository`, `id` (the ignore's) |
| `WindowUpdate` | `risk_ignores` | Asks for the list |
| `WindowUpdate` | `risk_ignores_changed` | The window changed the list itself: read it again |
| `WindowUpdate` | `risk_recheck` | `sessionId`: look again, where `cortlandd` scanned it |

## Allowed Hosts for Sandboxed Panes

With `[sandbox] allow_hosts`, a sandboxed pane reaches only the hosts listed
there (README, "Only the hosts you list").

```
program ── 127.0.0.1:19128 ── cortland-sandbox-net ── Unix socket ── EgressProxy ── host
└───────────── the sandbox (--unshare-net) ─────────────┘            └─ cortlandd ─┘
```

- The sandbox has no network but its own loopback, so a program that ignores
  the proxy variables reaches nothing.
- `cortland-sandbox-net <socket> -- <program> [args…]`
  (`tools/cortland-sandbox-net.cpp`) listens inside, starts a background process
  that passes each connection to the socket, and becomes the program. It decides
  nothing. It is installed beside `cortlandd` everywhere: `/usr/bin`,
  `runtime/<build id>/` and a remote host's `remote/<version>/`.
- `EgressProxy` (`tools/daemon/egressproxy.h`) takes only `CONNECT host:port`.
  It checks the list before it looks the name up, refuses every address that
  isn't public, and connects to the address it checked. What passes through
  isn't decrypted, so it can't tell whether the server behind an allowed name is
  the one the program then asks for (domain fronting).
- Answers: `403` is a refusal; `502` and `504` mean the host was allowed but
  couldn't be found or reached.
- `AllowedHosts` (`src/allowedhosts.h`) is the list: `example.com`,
  `example.com:8443`, `*.example.com` (every name below it, not itself). The port
  is 443 unless given. A bad entry is dropped, so it allows nothing.
- Mount the socket's folder, not the socket: a `cortlandd` that takes over binds
  a new one at the same path. Connections open during a takeover end.
- `cortlandd` runs one proxy (`SandboxProxy`, `src/sandboxproxy.h`) for each
  such pane, wherever it was prepared, on `p.sock` in a new folder under
  `$XDG_RUNTIME_DIR/cortland-net` (else `/tmp/cortland-net-<uid>`). That folder
  is mounted at `/.cortland-net/proxy`; the one above it is hidden in every
  sandbox, as another pane's proxy may allow more. The folder goes when the
  session ends, not on a takeover.
- The session's metadata has the list and the path (`sandboxHosts`,
  `sandboxProxySocket`), so the next `cortlandd` opens the same proxy. It never
  reads the list from `config.toml` again for a running pane. If it can't open
  it, the pane is offline.
- A pane whose proxy or helper is missing isn't started. A window doesn't fall
  back to running it without `cortlandd`. An older `cortlandd` starts no proxy,
  so the folder isn't there and `bwrap` fails.
- A check run in the pane's sandbox, here or in a window, opens a proxy of its
  own for as long as it runs, with the pane's list. It takes the list from the
  sandbox's arguments (`CORTLAND_SANDBOX_HOSTS`, `Sandbox::listedHosts`). When
  the check fails, its output ends with the hosts that proxy refused.
- `cortlandd` keeps what a pane's proxy refused (`RefusedHosts`): host, port and
  count, the latest 50. What was sent in place of a host is dropped unless it is
  a host name or an address. It outlives a takeover (`refusedHosts` in the
  session's `agentState`) and goes with the session. Windows get it in the
  snapshot, on attach, and as a `StateEvent` of kind `refused_hosts`
  (`sessionId`, `paneId`, and the fields of `pane_sandbox_info`), at most every
  300 ms.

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
     unlinking `cortland.sock` / `cortland-sandbox/cortland.sock`).

## Fallback When `cortlandd` Is Unavailable

- If `cortlandd` cannot be started, speaks an unsupported protocol, or is an
  older v2 daemon (Step 1 `cortlandd`, which replies `FrameType::Error("unknown frame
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
| `task_new`, `task_spawn`, `task_ask`, `task_report`, `task_proof`, `task_proof_again`, `task_note`, `task_status`, `task_accept`, `task_close`, `task_done` | `cortlandd` | Full lifecycle works headlessly; task `.md` files in `.cortland/tasks/` keep the same format |
| `pane_message`, `wait_children`, worker exit reports (`onSessionExited`) | `cortlandd` | Each reaches the lead once: in a live `wait_children`'s reply, else as an envelope typed via the per-pane outbox (the lead's next wait takes one not typed yet) |
| `worktree_list`, `worktree_remove`, `worktree_prune` | `cortlandd` (background thread) | Runs git off the daemon event loop; enforces sandbox `gitConfigProtected` and confinement rules |
| `pane_split` (headless fallback) & `task_spawn` | `cortlandd` (forwards visual split when window attached) | Spawns a daemon session directly with no tab yet; when a window attaches it reopens as a tab |
| `pane_read`, `wait_output` | `cortlandd` (forwards attached panes when window attached) | Served from daemon's replay buffer + on-demand `libghostty-vt` rendering and live `StreamScanner` transcript matching |
| Named target resolution (`panenames::resolve`) | `cortlandd` | Resolves UUIDs, task worker aliases (`tk3f9.2`), short ids, pane names, and single-pane tab titles directly |
| `new_tab`, `pane_focus`, `focus_attention`, `show_diff` (open file), legacy `agent_*` tab badges | Window (forwarded) | Replies `{"ok":false,"error":"No window attached","no_window":true}` |
| `open_url` | `cortlandd` decides whether the caller may, then the window decides again and opens it (protocol §13.10) | Replies `{"ok":false,"error":"Couldn't open the link: Cortland has no window open.","no_window":true}` |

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
  is rolled back and the task file re-saved. A `pane_split` for the queue also
  carries a `spawn_token`, which the window puts in the new session's metadata
  (`spawnToken`): when the request fails, as when the window goes before it
  answers, `cortlandd` stops the session with that token before the rollback,
  and closes one that opens with it later.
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
- **`StateEvent` (`0x22`, Daemon → Window):** adds `kind: "tasks"` whenever
  task or worker state changes, with optional fields: `tasks` (the full list,
  replacing the window's; sent when several tasks change at once), `task` (the
  one task that changed, added or replaced by id), `removed` (ids of done
  tasks `cortlandd` dropped from memory once their workers' panes were gone;
  their files stay on disk; `cortlandd` remembers the last 64 such ids, also
  across `--takeover`, so `task status` on one answers from its file and
  `task note`/`done`/`accept` say it is already done), and `parentOf`
  (always the full map). `Automation` hydrates its local `m_tasks` / `m_parentOf` mirror from the snapshot and
  `tasks` events and emits `agentRowsChanged()`, keeping `paneTags`, worker
  badges, and the Agents panel in sync across detach/reattach.
- **`WindowUpdate` (`0x23`, Window → Daemon):** `pane_meta` adds optional
  `repoRoot` and `sandboxGitConfigProtected` so daemon-side `task_new` and
  sandboxed `worktree_*` have exact repository metadata for window-spawned
  panes.
- **Outbox delivery:** `cortlandd` maintains the per-pane mail outbox. Mail is
  typed into the agent's own input box, which is the person's too, so one
  message at a time goes through three checked steps (`flushOutbox`):
  1. **Typed** only when the pane runs an agent (never a shell prompt or a
     program such as `python` or `psql`, which would run it line by line),
     that agent is at its prompt (`done`, or `ready` from a hook with no
     permission prompt or menu on screen: typed text would answer one; or
     `working` only on a background command, below), no one typed there in the
     last 1.5 s, and its input box holds nothing unsent. The last is `DaemonSession::inputBox` (`agentmail::InputBox`),
     told from the keys `handleInput` and `pane_send_text`/`pane_run`/
     `pane_send_key` pass on; Cortland never reads the box itself. Text leaves
     a draft. Enter clears it, and so do Ctrl-C (unless the agent is working,
     when it stops the turn and leaves the box), Ctrl-U on a single line, and
     deleting as many characters as were typed. Keys whose effect isn't
     certain (a cursor move, a completion, a word deleted, Escape) leave it a
     draft, so it can stand over a box that looks empty. Keys pressed at a
     permission prompt or menu are the prompt's, and what the window's
     terminal sends by itself (focus and mouse reports, replies to queries)
     is neither text nor typing. Both key encodings count (legacy, and the
     kitty protocol's `CSI … u`). Whether there's a draft is kept across
     `--takeover`. Cortland's own paste sets it too, until the agent takes
     the message.
     The envelope goes as one write, inside bracketed paste when the agent
     turned it on, so none of its newlines submits early. While the agent
     works it waits: it goes when the turn ends. That comes before anything
     else in the way, so a draft or typing there counts as waiting on the
     person only from the end of the turn.
     Claude Code whose turn ended with a command still running in the
     background counts as `working`, since it wakes when that command ends, but
     it's at its prompt and takes a message. Its Stop hook says so (`at_prompt`,
     docs/protocol.md §7.7), and `DaemonSession::waitsAtPrompt` holds until its
     next report of any kind or a change of state. Mail is then typed as for
     `done`, and everything else that holds mail still does. It's kept across
     `--takeover` and never told to a window. agy's Stop doesn't say it, so mail
     for agy waits.
  2. **Enter** only once the pane has printed since the paste and gone quiet
     (120 ms), within 3 s, and only if nothing changed meanwhile: the same
     session, the same agent state, no keys typed, and (a lead's question)
     still the lead's. Otherwise no Enter, except that a question whose lead
     only began a turn stays first in line (`OutMail::inBox`) and gets its
     Enter when that turn ends. If a key was pressed there meanwhile it gets
     none: it stays the lead's through the turn, and text still in the box
     then holds it for the usual 20 s before it goes to the person.
  3. **Confirmed** when the agent starts its turn (`working`, from its
     `UserPromptSubmit` hook or the detector) within 5 s of Enter, before
     anyone types there.
  Typed while `waitsAtPrompt`, the state is `working` before and after, so the
  agent's reports stand in for it (`OutMail::whileWaiting`): any report between
  the paste and Enter counts as a changed state, and only a submitted prompt
  (`turn`, not a subagent's nor Claude's own `wake`) confirms the message.
  Nothing is typed twice. A paste never pressed or an Enter never confirmed may
  sit in the box, so the pane goes on holding a draft (no more mail goes
  until someone presses Enter or Ctrl-C there, or says it's empty from the
  Queue; a key pressed there meanwhile already settled it). The agent starting
  a turn later doesn't settle it: something else may have started that turn.
  The exception is a leftover known to be all the box can hold
  (`InputBox::onlyMail`: no key since the paste but a menu's, and no turn since
  an Enter on it). When a lead's question still waits for the pane, first in
  line or behind other mail, or the leftover is one, Enter is pressed on the
  leftover (`OutMail::Clearing`), and the next message is typed once the agent
  has taken it and is back at its prompt; the rest follow in order. An
  Enter that starts no turn isn't pressed again: the mail holds as for a draft.
  A `--takeover` hands all of this to the next `cortlandd` (`inputOnlyMail`,
  and `clearing` for an Enter still waiting for its turn), never to a window.
  A review's verdict for the lead is handled as a question is throughout.
  Mail tied to a queue item (a lead's question, an answer,
  feedback, a proposal's notice) marks the item `unsent` with the pane and
  why: a Needs you card in Queue, with Go to pane. Mail never typed that waits
  20 s on the person marks it too, as `held` rather than `unconfirmed`
  (`unsent_stage`); that note goes by itself once the mail waits only on the
  agent, or is typed. `queue_unsent_clear` says the box is empty: refused when
  text may have come in since the person looked (`look`, `seen`), saved before
  any mail goes, and never applied to a message being typed. An `unconfirmed`
  note goes by itself when keys send or clear what was in the box (also when
  the same keys go on to type a new draft), the agent takes what was
  left there, the pane's agent ends (a question's), or the item moves on
  (`queue::apply`); a question settled or not in the box gets none. A question that can't go
  (waiting 20 s on the person's draft, typing or prompt, or unconfirmed)
  falls back to the person at once, so its lead never answers a stale copy;
  one settled while it waits is never typed. Mail waiting on the agent
  stays queued (and survives `--takeover`; one already typed when
  `cortlandd` restarts counts as unconfirmed).
  `pane_message`, `task_ask` and `task_report` answer `{queued: true, note}`
  while no agent runs there. `pane_message` and `queue_answer` answer
  `{held: true, why}` (`mailHold`'s words) when the message waits for any other
  reason, or behind one that does; not when it's being typed or only waits its
  turn. While the first in line waits on a draft and the agent is at its
  prompt, windows have `mail_held` for the pane, and it shows a notice. Not
  while the agent works or shows a prompt: the keys the notice names (Enter,
  Ctrl+C) would stop the turn or answer the prompt. Mail for a pane that
  closes is dropped.
- **Task file writes:** a log entry (`task_note`, messages, questions,
  reports, exits, acceptances) marks the task dirty, and every dirty task file
  is written once, 250 ms after the first entry of a burst, instead of being
  rewritten and fsynced per entry. Windows still get the `tasks` push at once.
  A finished task (`task_done`), a task about to be evicted, a `--takeover`
  handoff and daemon shutdown write the dirty files at once.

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
    `HandoffEnd`) carrying `{tasks, parentOf, childEvents, outbox, windowEnv}`,
    and `proofSenders`: who sent each recent proof and its sandbox, for
    `task_proof_again`.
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

---

# Milestone 3 (Step 3): Remote Attach

Step 3 lets a Cortland GUI window on a laptop attach to a `cortlandd` running on
another machine (home server, build box, VM) so coding agents run there and keep
working when the laptop closes or switches networks.

## Threat Model & Security

`cortlandd.sock` and `cortland.sock` grant full command execution as the owning
user (spawning shells/agents, injecting keystrokes, resolving edit approvals).
Remote attach must never weaken that boundary:

| Threat | Mitigation |
|---|---|
| **Unauthenticated network exposure** | `cortlandd` **never** listens on TCP or any network address. All remote access travels over an authenticated, encrypted byte-stream transport the user already trusts (v1: SSH, including Tailscale SSH; future: an E2E-encrypted relay). |
| **Privilege escalation / cross-user access on remote host** | Remote `cortlandd.sock` lives in a `0700` directory with mode `0600`. `DaemonServer::onAccept()` verifies `SO_PEERCRED` (`cred.uid == getuid()`) on every connection (matching `IpcServer`), so only processes authenticated as the same remote user via SSH can connect. |
| **Local sandboxed pane reaching a remote daemon** | The local window does **not** bind a local TCP port or a local Unix socket file for the remote tunnel. `RemoteTransport` bridges each virtual channel over an anonymous `socketpair(AF_UNIX, SOCK_STREAM \| SOCK_NONBLOCK \| SOCK_CLOEXEC, 0)` inside the window process. There is no filesystem path, no loopback port, and no inherited fd for a local `bwrap` sandbox to discover or connect to. |
| **Remote sandboxed pane escaping to remote `cortlandd`** | Remote panes are prepared on the remote host by `cortlandd` via `panelaunch::buildSpec` + `panelaunch::prepare`. Sandboxed remote panes get the remote `cortland-sandbox.sock` bind-mounted at `CORTLAND_SOCKET_PATH`, the remote `cortlandd.sock` masked with `--ro-bind /dev/null`, and `CORTLAND_DAEMON_SOCKET` / `CORTLAND_DAEMON_BIN` unset—identical to local sandboxing. |
| **Host-key spoofing / MITM / interactive hangs** | The SSH transport runs with `-o BatchMode=yes` (respecting the user's `~/.ssh/config`, `known_hosts`, and `ssh-agent`). Unknown host keys or missing auth fail immediately with the SSH error text rather than bypassing verification or hanging on a non-TTY prompt. |
| **Argument injection via host names** | Host names are validated (`sshhosts::isPlausibleHost` or `user@host` with safe characters, never starting with `-`) and passed after `--` to `ssh`, never interpolated through a local shell. |
| **Accidental local fallback / local state clobbering** | A remote window never falls back to an in-process `IpcServer` or local `Pty` on disconnect, never writes `~/.config/cortland/approval-mode`, never refreshes local agent hooks, and never overwrites local `session.json`. |
| **Remote `SCM_RIGHTS` / takeover abuse** | `--takeover` is never initiated over a remote transport, and `cortlandd --bridge` only forwards byte streams (never ancillary `SCM_RIGHTS` fds). |

## (a) Transport Architecture (v1 SSH & Future Relay)

Remote attach uses a **transport-agnostic multiplexed byte stream** between the
local Cortland window (`RemoteTransport`) and a remote stdio bridge
(`cortlandd --bridge`):

```text
  Local Cortland Window                       Remote Machine (same user)
  ┌─────────────────────────┐                 ┌──────────────────────────────┐
  │ DaemonControlClient     │                 │                              │
  │ DaemonPty (pane 1..N)   │                 │  cortlandd --bridge (stdio)  │
  │   │  anonymous          │   SSH stdin/    │    │  AF_UNIX (0600,         │
  │   ▼  socketpair()       │ ◄── stdout ───► │    ▼  SO_PEERCRED uid check) │
  │ RemoteTransport (mux)   │   (1 SSH conn)  │  cortlandd (cortlandd.sock)  │
  └─────────────────────────┘                 │    └── PTYs, hooks, tasks    │
                                              └──────────────────────────────┘
```

### Why `cortlandd --bridge` over stdio instead of `ssh -L`?

1. **Works everywhere SSH works:** does not require `AllowStreamLocalForwarding`
   on the SSH server and does not need the client to guess the remote
   `$XDG_RUNTIME_DIR` or UID.
2. **Single SSH connection:** one TCP connection, one authentication, and one
   keepalive carries the control channel plus all pane PTY streams—no
   `ControlMaster` temp sockets and no per-pane SSH handshakes.
3. **Auto-starts `cortlandd`:** `cortlandd --bridge` ensures `cortlandd` is
   running on the remote host before opening channels, avoiding races with the
   30 s idle timeout.
4. **Zero local listening sockets:** the client uses anonymous `socketpair()`
   fds internally, so local sandboxed panes have nothing to reach.
5. **Open to other transports:** anything that provides the same bidirectional
   byte stream to `RemoteTransport` (via a helper command or an in-process
   encrypted stream) works without changing `cortlandd`, `DaemonPty`,
   `DaemonControlClient`, or the wire protocol.

### Stdio Mux Framing (`cortlandd --bridge`)

Every packet over stdin/stdout uses a 9-byte header:

```text
+-------------------+------------------+------------+----------------------+
| length (uint32 BE)| channel (uint32) | op (uint8) | payload (length - 5) |
+-------------------+------------------+------------+----------------------+
```

- `length`: `5 + payload.size()`, bounded at 16 MiB.
- `channel`: client-assigned `uint32` channel id (`0` for transport-level
  `Ping`/`Pong`).
- `op`:
  - `0x01 Open` (C → S): empty payload (**carries no path**). Opens a local
    `AF_UNIX` connection strictly to the bridge's own `cortlandd.sock` (never
    `cortland.sock`, any other socket, or a client-supplied path), auto-starting
    `cortlandd` if needed.
  - `0x02 OpenAck` (S → C): `uint8 ok` (`1`/`0`) + optional UTF-8 error.
  - `0x03 Data` (bidirectional): raw `cortlandd` wire bytes for `channel`
    (opaque to the bridge; payload bytes are never interpreted or inspected by
    the bridge).
  - `0x04 Close` (bidirectional): close `channel` cleanly.
  - `0x05 Ping` / `0x06 Pong` (bidirectional, `channel == 0`): 8-byte payload
    for fast stall/wake detection and RTT measurement. The window counts the
    link alive on any bytes from the bridge, not only `Pong`, since a `Pong`
    can wait behind bulk data on a slow link. A bridge that has stopped
    reading stdin (flow control, below) sends an unsolicited empty `Pong`
    every second meanwhile.

Priority: each side's outbound queue to the link (`MuxSendQueue`,
`src/remotemux.h`) writes frames whole, but a small frame goes ahead of
queued bulk frames at the next frame boundary: every `channel == 0` frame
(`Ping`, `Pong`, `Notice`) and any frame of at most 4 KiB payload for a
channel with no bulk frame waiting (keystrokes, their echo, `Open`, `Close`,
short replies). One channel's frames never pass each other, so a keystroke
waits at most for the frame already on the wire, not for megabytes of fs data.

Flow control: each side queues `Data` for a channel's local reader. When any
channel has more than 4 MiB queued, that side stops reading the mux stream
(the window its ssh/child stdout, the bridge its stdin), so backpressure
reaches the sender through ssh, and reads again once every channel is under
1 MiB. Channels are closed only as a last resort: past 64 MiB queued, or still
over 4 MiB after a minute in which no channel took a byte.
  - `0x07 Notice` (S → C, `channel == 0`): UTF-8 warning from the remote bridge
    (e.g. systemd lingering disabled on the remote host), displayed once by the
    window.

When SSH exits or stdin hits EOF, `cortlandd --bridge` closes its local sockets
to `cortlandd.sock` and exits cleanly; `cortlandd` and all remote sessions keep
running untouched.

### SSH Command (v1)

```text
ssh -T -o BatchMode=yes -o ServerAliveInterval=15 -o ServerAliveCountMax=3 \
    -o ConnectTimeout=10 -- <host> <remote_bin> --bridge
```

Custom transports (e.g. a future relay helper or test harness) can supply an
explicit `command = [...]` argv list speaking the same stdio mux protocol.

## (b) Window Model & Choosing a Remote Host

- **One window = one daemon:** a Cortland window is bound to either the local
  daemon or one remote host (never mixing local and remote panes in one window).
  Each remote host opens its own window with:
  - Window title `Cortland — <name>` and a distinct remote host pill/badge in
    the tab bar so local and remote windows are never confused.
  - Its own per-target single-instance lock (`~/.local/state/cortland/remote-<hash>.lock`),
    so launching `cortland --remote buildbox` again raises/opens a tab on that
    window without touching the local Cortland window.
  - No writes to the local `session.json`; remote sessions are discovered live
    from the remote `cortlandd` via `reconcileOrphanSessions` on attach.
- **How a remote is chosen:**
  1. **CLI:** `cortland --remote <name-or-host>` (matches a `[[remote.hosts]]`
     `name`, an `~/.ssh/config` alias, or a direct `user@host`).
  2. **`config.toml` (all keys optional, Mac-compatible):**
     ```toml
     [[remote.hosts]]
     name = "buildbox"
     transport = "ssh"          # default "ssh"; also "command" (for relay/tests)
     host = "buildbox"          # SSH host, user@host, or ~/.ssh/config alias
     # remote_bin = "cortlandd" # optional remote binary path
     # command = [...]          # when transport = "command"
     ```
  3. **Command palette:** **Connect to Remote Host…** lists configured
     `[[remote.hosts]]` and `~/.ssh/config` hosts and spawns a new
     `cortland --remote <name>` window.

## (c) Window-Only Features & Graceful Degradation

| Feature | Behavior in a Remote Window (Step 3a) |
|---|---|
| Terminal panes, splits, tabs, replay, reopen | **Works fully** (via remote `cortlandd`). |
| Agents panel (states, timestamps, telemetry, tasks, worker badges, `Ctrl+Shift+J`, desktop notifications) | **Works fully** (pushed via `StateEvent` from remote `cortlandd`). |
| Edit approvals (`show_diff` with `old`/`new`) | **Works fully** (`old` and `new` travel inline in the approval event; Approve/Reject resolves on remote `cortlandd`). |
| `cortland-ctl`, hooks, tasks, agent mail, `worktree_*` CLI | **Works fully** inside remote panes against remote `cortlandd`. |
| File tree, Search, Quick Open | **Degraded:** disabled in remote windows with a clear empty-state message (*"Not available in remote windows — files live on `<host>`"*). Never shows laptop files. |
| Built-in Editor & `show_diff` open-file (empty `old` & `new`) | **Degraded:** local file open is disabled in remote windows and returns a clear error/notice; `show_diff` approvals still work. |
| Git panel, Changes pane, Turn snapshots (`TurnCoordinator`), Worktrees sidebar | **Degraded:** `TurnCoordinator` is disabled so it never snapshots local paths; sidebar panels show the remote-unavailable notice. |
| Session Recall | **Degraded:** disabled in remote windows (remote agent logs live on `<host>`). |
| File / image drops | **Degraded:** local temp-image drops are disabled in remote windows (remote agents cannot read laptop `/tmp`); plain text paste works normally. |

Bringing File Tree, Git, Changes, and Editor to remote windows via remote
filesystem/git RPCs is deferred to a follow-up (Step 3b).

## (d) Connection Loss, Reconnect & Laptop Sleep

1. **Detection:** OpenSSH `ServerAliveInterval=15` × `ServerAliveCountMax=3`
   plus mux-level `Ping`/`Pong` (every 10 s, 15 s timeout) detect dead links
   and laptop sleep/wake quickly.
2. **While disconnected:**
   - The window displays a persistent banner: *"Disconnected from `<host>` —
     reconnecting… Keystrokes are ignored until reconnected."* with a
     **Reconnect Now** action.
   - Keystrokes typed while disconnected are **dropped** (never buffered across
     a disconnect or sleep, so stale input is never replayed into an agent
     minutes later).
   - Open panes stay visible with their last screen contents (never closed,
     never marked exited, never falling back to a local `Pty` or local
     `IpcServer`).
3. **Reconnect & stale-attach takeover:**
   - `RemoteTransport` retries with capped exponential backoff (1 s → 2 s → 4 s
     → 8 s → 15 s → 30 s) indefinitely while the window is open, or immediately
     when the user clicks **Reconnect Now**.
   - **Stale attach after sleep:** when a laptop sleeps, the old remote bridge's
     connection to `cortlandd` may linger for minutes until `sshd` notices,
     which would otherwise reject the reconnecting window with
     `alreadyAttached`. To handle this, `WindowAttachAck` returns a random
     `windowToken`; when the same window reconnects, it passes that
     `windowToken` in `WindowAttach`, and `cortlandd` closes the stale
     attachment and replaces it seamlessly (while a *different* window without
     the matching token is still refused with `alreadyAttached: true`).
   - Once the bridge is back, `DaemonControlClient` re-sends `WindowAttach`
     (with its saved `windowToken`) to hydrate fresh agent states, telemetry,
     tasks, and pending approvals.
   - Each live `DaemonPty` re-attaches to its `sessionId` (replaying output
     produced while the laptop was closed, resetting the local VT before replay
     so output is clean and duplicate-free) and `reconcileOrphanSessions` opens
     any new headless sessions spawned remotely while disconnected.

## (e) Version Skew Handling

`--takeover` cannot run remotely. Remote attach distinguishes protocol version
from `buildId`:

- **Incompatible protocol version** (remote rejects `Hello` with `ok == 0`, or
  remote reports an unsupported protocol): refuse to attach, never touch or
  kill the remote daemon, and show a clear error banner naming both protocol
  versions and telling the user to upgrade `cortlandd` on `<host>`.
- **Same protocol version (`2`), different `buildId`:** **allowed** without
  running `--takeover`. Because v2 additions are backward-compatible optional
  JSON fields, the window attaches normally and logs/shows a non-blocking notice
  if `buildId` differs. If a remote v2 daemon is too old to support
  `WindowAttach` (Step-1 v2 returning `Error: unknown frame type`), the window
  surfaces a clear upgrade notice instead of falling back to a local
  `IpcServer`.

## (f) Remote Installation & Auto-Start

- `cortlandd` (plus `cortland-ctl` / `cortland-agent-status` for agent hooks)
  must already be installed on the remote host (on `PATH`, or pointed to by
  `remote_bin` in `config.toml`). Cortland never uploads binaries over SSH.
  Note that `cortlandd` links only `Qt6::Core` and `libghostty-vt`—no Wayland
  or GUI libraries are required on a headless server.
- Auto-start is automatic: `cortlandd --bridge` starts `cortlandd` on the remote
  host if its socket is not yet listening. When running on the default user
  socket, it prefers `systemd-run --user --unit=cortlandd ...` so `cortlandd`
  runs in the user's systemd manager scope rather than inside the SSH session
  scope (falling back to detached `fork` + `setsid` + double-fork when
  `systemd-run` is unavailable or fails). If `cortlandd` is missing on the
  remote (`exit 127` / `command not found`), the window shows a clear
  installation hint.
- **Systemd lingering on the remote host:** when the last SSH session ends,
  `systemd-logind` may tear down `/run/user/<uid>` (removing `cortlandd.sock`)
  and stop user processes if lingering is disabled (`KillUserProcesses=yes` or
  no linger). On startup, `cortlandd --bridge` checks
  `loginctl show-user <user> -p Linger` and, if lingering is off (`Linger=no`),
  emits a `Notice` frame so the window warns the user once:
  *"Lingering is off on `<host>`; sessions may stop when SSH disconnects.
  Enable with: `loginctl enable-linger`."*

## (g) Latency & Flow Control

- **Input:** `DaemonPty::write()` sends raw `Input` frames asynchronously over
  the persistent mux stream with no per-keystroke round-trip. (No predictive
  local echo in v1, since agent TUIs like Claude Code/Codex/Pi manage their own
  input line and cursor.)
- **Output:** `cortlandd --bridge` forwards channel output in 16–32 KiB chunks
  round-robin across channels so a noisy build pane cannot starve keystrokes or
  `StateEvent`s on other channels. `TerminalView` coalesces redraws to the
  display refresh rate.
- **Replay:** initial 4 MiB ring-buffer replay streams asynchronously off the UI
  thread while the pane displays `"Connecting…"`.

## (h) `cortland-ctl`, Hooks & Sandboxes Inside Remote Panes

Remote panes are spawned on the remote host using `Spawn` with
`serverPrepare: true` (additive optional field on protocol v2 `Spawn`):

- Instead of sending local laptop paths, local `$SHELL`, or local `bwrap`
  arguments, the remote window sends `{serverPrepare: true, cwd?, argv?,
  sandbox?, sandboxAllowNetwork?, cols, rows, pixelWidth, pixelHeight, meta?}`.
- `cortlandd` runs `panelaunch::buildSpec` + `panelaunch::prepare` on the
  remote host using the remote user's `config.toml`, `$HOME`, `$SHELL`,
  `m_controlSocketPath`, `m_sandboxControlSocketPath`, `m_socketPath`, and
  `bwrap`.
- `WindowAttach` adds optional `remote: true` so a remote window does not
  overwrite the remote daemon's `m_windowEnv` with the laptop's environment.
- Inside remote panes, `CORTLAND_SOCKET_PATH` points directly to the remote
  `cortland.sock` (or `cortland-sandbox.sock` when sandboxed), so agent hooks,
  `cortland-ctl` and `cortland-api` work natively on the remote
  host even while the laptop is closed.
- In remote mode, `DaemonPty` never reads local `/proc/<pid>` (since `pid`
  belongs to the remote host); working directory and titles come from OSC 7 /
  OSC 0/2 and daemon metadata.

## Proposed Sub-Steps

- **Step 3a (this pass):**
  1. `SO_PEERCRED` uid verification on `DaemonServer::onAccept()`.
  2. `cortlandd --bridge` stdio multiplexer with remote auto-start.
  3. Additive v2 protocol support: `Spawn` `serverPrepare: true` and
     `WindowAttach` `remote: true`.
  4. `RemoteTransport` client (SSH + custom `command` transport, anonymous
     `socketpair` channels, `Ping`/`Pong`, exponential-backoff reconnect).
  5. `DaemonPty`, `DaemonControlClient`, `SessionStore`, `main.cpp`, and QML
     integration (`--remote`, `[[remote.hosts]]`, Command Palette entry, remote
     window title/badge, disconnected/reconnect banner, no local `/proc` reads,
     no remote `--takeover`, no local fallback, graceful degradation of
     local-only panels).
  6. Automated tests covering: attach via `RemoteTransport` + `cortlandd --bridge`,
     output/input round-trip, disconnect and reconnect, protocol version
     mismatch and `buildId` skew, and sandbox isolation (local and remote).
- **Step 3b (follow-up):**
  - Remote filesystem/git RPCs for File Tree, Search, Git Panel, Changes/Diffs,
    and built-in Editor.
  - Other transports, such as an end-to-end encrypted one.
- **Step 3c (below):**
  - Visible, consent-gated remote install, update (with remote-side takeover),
    and one-step uninstall of a self-contained `cortlandd` tarball.
- **Step 3d (below):**
  - Ship the four hook/CLI helpers alongside `cortlandd` in the remote tarball,
    inject per-launch hooks for Claude Code and Codex via Cortland's shims
    without touching host agent configs, put `CORTLAND_SHIM_DIR` on `PATH` in
    remote-managed panes, and keep the remote approval-mode file inside
    `~/.local/share/cortland/remote/shell/`.

---

## Step 3c: Visible, Consent-Gated Remote Install, Update & Uninstall

Step 3a required `cortlandd` to be pre-installed on the remote host. Step 3c
lets Cortland install, update, and remove `cortlandd` on a remote Linux host
over SSH—**never silently**. Every change on a remote host is shown to the user
in plain words, requires explicit consent, stays strictly inside
`~/.local/share/cortland/remote/`, and is recorded locally.

### 1. Strict Remote Boundary & PATH Priority

| Rule | Guarantee |
|---|---|
| **Filesystem boundary** | Cortland writes **only** under `~/.local/share/cortland/remote/` on the remote host (`<version>/` directories, temp staging files, `shell/` for shell integration scripts and worker shims, panes' proof folders where there's no `$XDG_RUNTIME_DIR`, and proofs' own files, and a `current` symlink) so a desktop Cortland sharing `~/.local/share/cortland/` on the same host is never touched and `~/.config/cortland/` is never created. Every remote shell script refuses to run if `$HOME` is empty or `/`. It never creates or edits shell rc files (`.bashrc`, `.zshrc`, `.profile`), `PATH`, crontabs, `/etc`, `/usr/local`, or persistent systemd unit files (`~/.config/systemd/user/`). |
| **Detached daemon start** | `cortlandd --bridge` probes `loginctl show-user $USER -p Linger` and `busctl get-property org.freedesktop.login1 /org/freedesktop/login1 org.freedesktop.login1.Manager KillUserProcesses` (defaulting to `Linger=no`, `KillUserProcesses=false` if unavailable). When `Linger=yes`, it starts `cortlandd` as a transient `systemd-run --user --unit=cortlandd ...` service (no installed unit file). When `Linger=no`, it uses a `tmux`-style detached `setsid` double-fork (`SIGHUP` ignored, stdio to `/dev/null`, extra fds closed) so `cortlandd` stays out of `user@.service` and survives SSH logout without lingering. |
| **No automatic lingering** | Cortland never runs `loginctl enable-linger`. It emits a `MuxOp::Notice` warning **only** when `Linger=no` **and** `KillUserProcesses=yes`: *"This host stops your processes when you log out, so sessions here end when you disconnect. To keep them running, run this on `<host>`: `loginctl enable-linger`."* |
| **PATH / distro priority** | If `cortlandd` is already on the remote `PATH` (e.g. installed via a distro package) or configured via `remote_bin`, Cortland uses it as-is and **never** offers to overwrite, update, or uninstall it. |

### 2. Remote Probe & Version Handshake

Before starting `RemoteTransport` for an SSH host, `RemoteInstaller::probe()`
runs a single read-only command over SSH (`ssh -T -o BatchMode=yes -o
ConnectTimeout=10 -- <host> ...`) to inspect the host without modifying it:

1. **Architecture:** `uname -sm` (e.g. `Linux x86_64`, `Linux aarch64`).
2. **Explicit `remote_bin` or `PATH` `cortlandd`:** checks `command -v
   cortlandd` (or `remote_bin`) and queries `--version` / `--build-id`.
3. **Managed install:** checks `~/.local/share/cortland/remote/current/cortlandd` and
   queries `--version` / `--build-id` (and whether a daemon is currently
   answering on the remote `cortlandd.sock` plus its live session count via
   `--session-count`).

`cortlandd` adds three lightweight local-only CLI flags to support probing,
takeover, and clean removal:
- `--build-id`: prints `CORTLAND_BUILD_ID` and exits `0`.
- `--session-count`: connects to `--socket`, queries `List`, prints the count
  of active (non-exited) sessions (or `0` if no daemon is listening), and exits `0`.
- `--stop`: connects to `--socket`, sends `KillAll` and a clean shutdown
  request (or waits for idle exit) so uninstall stops only the managed daemon
  without `pkill`, and exits `0`.
- `--takeover-detached`: launches the new `cortlandd --takeover` detached
  (preferring a transient `systemd-run --user` unit, falling back to
  double-fork), polls `cortlandd.sock` until the new `buildId` is answering (up
  to 5 s), and exits `0` (or non-zero with error on stderr). This lets an SSH
  update command complete cleanly while the new daemon stays running in the
  background.

**Decision flow from probe result:**

- **SSH error (auth, host key, unreachable):** fail immediately and display the
  SSH error text; never show the install dialog.
- **Explicit `remote_bin` or `PATH` `cortlandd` found:** connect directly with
  `RemoteTransport` (Step 3a behavior; never modified or uninstalled). If its
  version/buildId is older than the window and protocol is compatible, attach
  and display a notice: *"`<host>`'s `cortlandd` comes from a package; update
  it with your package manager."* If the protocol is incompatible, refuse to
  attach, explain why, and offer nothing that writes to the host.
- **Managed `cortlandd` found and matches local `buildId` (and version):**
  connect directly via `~/.local/share/cortland/remote/current/cortlandd --bridge`.
- **Managed `cortlandd` found, version or `buildId` differs:**
  - If `always_update = true` on this host's `[[remote.hosts]]` entry in
    `config.toml`, run the update with visible progress (still logged locally).
  - Otherwise, show the **Update Consent Dialog**.
- **No `cortlandd` found on `PATH` or `~/.local/share/cortland/remote/`:**
  - Show the **Install Consent Dialog**.

### 3. Consent Dialogs & User Flows

#### First-Connect Install Dialog (no `cortlandd` on host)

Shown in the remote window before any bytes are uploaded:

> **Keep your sessions running on `<host>`?**
>
> To keep terminals and agents running on `<host>` after you close Cortland,
> lose Wi-Fi, or shut your laptop, Cortland needs a small helper there called
> `cortlandd`. When you reconnect, everything is where you left it, including
> output from while you were away.
>
> Install it to `~/.local/share/cortland/remote/` on `<host>`? About a `<size>`
> download, no admin rights needed, nothing else on `<host>` changes. You can
> remove it any time.
>
> `[Install and connect]` `[Connect without it]` `[Cancel]` · `Details…`

- **`Details…`** (collapsible disclosure inside the dialog): shows the exact
  tarball filename and target arch (`linux-x86_64` / `linux-aarch64`), where it
  comes from (local bundle path or release URL), its **pinned** SHA-256
  checksum, download/unpacked size, and the exact destination path
  (`~/.local/share/cortland/remote/<version>/`). When a dev override
  (`CORTLAND_REMOTE_BUNDLE_DIR`) supplies its own manifest, the dialog
  prominently displays **"unofficial build"**.
- **`Install and connect`:** verifies the tarball locally against the pinned
  manifest SHA-256 before uploading a single byte; streams the tarball over SSH
  stdin into a temporary file under `~/.local/share/cortland/remote/`; verifies
  SHA-256 **on the remote host** using `sha256sum` or `shasum -a 256` (refusing
  to unpack or execute if neither tool exists or if the hash mismatches);
  extracts into a temp dir under `~/.local/share/cortland/remote/`, renames it into
  `~/.local/share/cortland/remote/<version>/`, and atomically swaps
  `~/.local/share/cortland/remote/current` (`ln -s` to a temp symlink + `mv -Tf`);
  writes the local audit log entry; and connects `RemoteTransport` to
  `~/.local/share/cortland/remote/current/cortlandd --bridge`. Progress steps
  (*Uploading…*, *Verifying checksum…*, *Starting cortlandd…*) are shown
  visibly in the window.
- **`Connect without it`:** opens a plain interactive `ssh -- <host>` session
  as a tab in the **local** Cortland window (not a remote window; ends when disconnected) and leaves the remote host
  completely untouched.
- **`Cancel`:** leaves the remote host completely untouched and displays the
  manual install steps (tarball path/URL, pinned SHA-256, and extraction
  commands).

#### Update Dialog (managed `cortlandd` is a different version)

> `<host>` has `cortlandd` `<remoteVer>`; this Cortland is `<localVer>`.
> Running sessions and agents keep going during the update.
>
> `[Update]` `[Not now]`
> `☐ Always update on this host`

- **`Update`:** uploads and checksum-verifies the new tarball into
  `~/.local/share/cortland/remote/<newVer>/`, flips
  `~/.local/share/cortland/remote/current` atomically, runs
  `~/.local/share/cortland/remote/<newVer>/cortlandd --takeover-detached` so any
  running daemon hands over all live PTYs, replay buffers, agent states, and
  tasks over local `SCM_RIGHTS` on the remote host, prunes superseded version
  directories strictly inside `~/.local/share/cortland/remote/`, records the
  update in the local audit log, and connects the bridge.
- **`Not now`:** connects immediately using the existing
  `~/.local/share/cortland/remote/current/cortlandd --bridge` (protocol v2
  tolerates `buildId` skew).
- **`Always update on this host`:** opt-in checkbox, **off by default**, stored
  per-host as `always_update = true` on `[[remote.hosts]]` in `config.toml` and
  toggleable in **Preferences → Remote** (and in the remote window's host menu).

### 4. Tarball Source & Packaging (`bin/package-cortlandd`)

#### Where the Window Gets the Tarball & Pinned Checksums (No Hidden Fetches)

A `.sha256` file fetched next to a tarball only guards against truncation, not
tampering. Therefore, the expected SHA-256 for every supported architecture
(`x86_64`, `aarch64`) is **pinned in a manifest (`manifest.json`) generated by
`bin/package-cortlandd` and shipped with the local Cortland package** (e.g.
`/usr/share/cortland/remote/manifest.json` or compiled-in fallback).

`RemoteInstaller` resolves `cortlandd-<version>-linux-<arch>.tar.gz` in this
explicit order, and **refuses any tarball whose SHA-256 does not match the
pinned manifest** (no upload, no unpack, no run):

1. **Dev override:** `CORTLAND_REMOTE_BUNDLE_DIR` env var or `[remote]
   bundle_dir` in `config.toml`. May supply its own `manifest.json` for local
   testing/development; whenever a non-shipped manifest is used, the consent
   dialog clearly labels it **"unofficial build"**.
2. **Bundled alongside Cortland (primary; both `x86_64` and `aarch64`):**
   `/usr/share/cortland/remote/` (or `<appDir>/../share/cortland/remote/`, or
   `<repo>/dist/` in dev builds). Zero network requests from the laptop; works
   completely offline.
3. **Release URL fallback (only for an arch not bundled locally):** fetched
   **only after** the user clicks **Install and connect** or **Update** (never
   silently before consent), downloaded from `[remote] release_url` (defaulting
   to GitHub Releases for the matching `v<version>` tag), cached in
   `~/.cache/cortland/remote/`, and verified against the **pinned** SHA-256
   from the local manifest before upload.

`Details…` always displays the exact resolved source (local file path or
release URL), the pinned SHA-256, and whether the build is official or an
unofficial dev override before the user consents.

Every tarball name in a manifest must match
`^cortlandd-[0-9A-Za-z.+_-]+-linux-[a-z0-9_]+\.tar\.gz$` before it is used in a
path, URL or `sed` pattern: `RemoteInstaller` drops an entry that doesn't,
`bin/fetch-cortlandd-release` refuses the release, and the PKGBUILD doesn't
ship `dist/`.

#### Release Integrity (`.github/workflows/cortlandd-package.yml`)

- Every GitHub Action in the workflows is pinned to a full commit SHA, with its
  tag in a comment.
- The builder image is pushed to ghcr.io only from the default branch or a
  tag; a pull request or a manual run on another branch builds it locally and
  uses it unpushed.
- The release job attests build provenance for the tarballs and
  `manifest.json` (`actions/attest-build-provenance`).
  `bin/fetch-cortlandd-release` checks each file with `gh attestation verify
  --repo rodgtr1/cortland-linux` when the GitHub CLI is installed and logged
  in, refuses a file that fails, and otherwise says plainly that only the
  checksums were checked (`CORTLAND_SKIP_ATTESTATION=1` skips it for releases
  made before attestations).
- Follow-up, not done: the app itself checks only the pinned SHA-256 of a
  tarball against the manifest it ships with. Checking a signature in the app
  (for the release-URL fallback, or a manifest from elsewhere) would need a
  signing key and its management, which this change does not add.

#### Packaging Script (`bin/package-cortlandd`)

`[DOCKER="sudo docker"] bin/package-cortlandd [--arch x86_64|aarch64] [--version <ver>] [--out <dir>]`
builds a self-contained, stripped release tarball + `.sha256` inside a cached
Docker builder image (passing `DOCKER="sudo docker"` keeps `git describe`, the
build ID, and `dist/` file ownership as the invoking user via `--user
"$(id -u):$(id -g)"`):

- **Base image & glibc baseline:** `ubuntu:22.04` (**glibc 2.35**), which runs
  on Ubuntu 22.04 / 24.04 / 26.04, Debian 12+ (glibc 2.36), Fedora 36+, and
  Arch Linux.
- **Qt 6 Core, Concurrent and Network without ICU:** built statically from
  Qt 6 `qtbase` source inside a cached Docker layer
  (`packaging/Dockerfile.cortlandd-builder`) with ICU, GUI, widgets, SQL,
  D-Bus, XML and OpenGL off. Network is on because `cortlandd` waits for a
  proof site's URL with `QNetworkAccessManager`; its TLS backend loads OpenSSL
  at run time (not linked), and GSSAPI, brotli and libproxy are off, so no
  Qt, ICU or OpenSSL library is needed at run time (`bin/package-cortlandd`
  checks `ldd`). The Qt builder layer is cached in Docker so rebuilding
  `cortlandd` takes seconds.
- **Size budget:** ~5 MB gzipped download, ~12 MB unpacked on disk (avoiding
  ICU's ~39 MB of locale tables).
- **Outputs:**
  - `dist/cortlandd-<version>-linux-<arch>.tar.gz`
  - `dist/cortlandd-<version>-linux-<arch>.tar.gz.sha256`
  - `dist/manifest.json` (merges/updates the pinned `{version, buildId, arches: {x86_64: {file, sha256, downloadBytes, unpackedBytes, glibcBaseline}, ...}}` entry)
  - Prints download size, unpacked size, and maximum required `GLIBC_*` symbol
    version (verified via `readelf`).

### 5. One-Step Uninstall

Exposed in three places:
1. **Command Palette:** **Remove cortlandd from `<host>`…**
2. **Remote Window Menu:** clicking the remote host badge pill in the tab bar
   opens a menu with *Reconnect Now*, *Always update on `<host>`*, and
   *Remove cortlandd from `<host>`…*.
3. **CLI:** `cortland --remote <host> --uninstall` (prints a warning and asks
   for confirmation if sessions are running; exits `0` on success).

**Uninstall steps:**
1. Probe the host. If `cortlandd` is on `PATH` / `remote_bin` and
   `~/.local/share/cortland/remote/` does not exist, refuse to touch it and
   report that it is managed outside Cortland.
2. Query active session count (`~/.local/share/cortland/remote/current/cortlandd
   --session-count`). If `> 0`, warn the user with the count of running
   sessions and require explicit confirmation before stopping them.
3. Stop the managed daemon (`~/.local/share/cortland/remote/current/cortlandd
   --stop`) and check that no `cortlandd` from that folder still runs. While one
   does, nothing is deleted: after a few seconds the removal fails with
   "cortlandd didn't stop, so nothing was deleted." Otherwise remove **only**
   `~/.local/share/cortland/remote/` (`rm -rf --
   "$HOME/.local/share/cortland/remote"`), and `rmdir` the parent
   `~/.local/share/cortland` only if empty.
4. Record the removal in the local audit log.

### 6. Local Audit Log

Every install, update, and removal appends one JSON-lines record to
`~/.local/state/cortland/remote-install.log` (respecting `$XDG_STATE_HOME`,
overridable via `CORTLAND_REMOTE_LOG` for tests):

```json
{"ts":"2026-12-02T23:30:00Z","action":"install","host":"buildbox","version":"0.1.0","buildId":"0.1.0-...","sha256":"...","source":"/usr/share/cortland/remote/cortlandd-0.1.0-linux-x86_64.tar.gz","remotePath":"~/.local/share/cortland/remote/0.1.0","ok":true}
```

### 7. Test Plan (Simulated Remote, No Real SSH Hosts)

All tests use an injectable fake-SSH wrapper executing commands locally with
`HOME` and `XDG_RUNTIME_DIR` pointed at a `QTemporaryDir` (never connecting to
real SSH hosts or touching `~/.config/cortland/` or `/run/user/1000/`):

1. **Install on consent:** missing `cortlandd` → consent → upload + SHA-256
   verify + extract into `$TEMP_HOME/.local/share/cortland/remote/<ver>/` + `current`
   symlink → bridge connects → audit log written; no shell rc or systemd unit
   files created.
2. **Cancel leaves host untouched:** cancel creates nothing under `$TEMP_HOME`
   and returns manual install steps.
3. **Connect without it:** returns plain `ssh -- <host>` command and leaves
   `$TEMP_HOME` untouched.
4. **Update with takeover keeping a session alive:** running session on v1
   managed daemon survives update to v2 via `--takeover-detached` and stays
   interactive; old version pruned; audit log written.
5. **PATH-installed daemon untouched:** daemon on fake remote `PATH` takes
   priority, is never overwritten, and uninstall refuses to remove it.
6. **Uninstall removes only `~/.local/share/cortland/remote/` and warns if sessions
   run:** reports running session count before confirming; after confirmation,
   stops daemon and deletes only `~/.local/share/cortland/remote/` (rmdir parent
   only if empty) while preserving sibling files in `$TEMP_HOME/.local/share/cortland/`,
   `$TEMP_HOME/.local/share/`, and `$TEMP_HOME/.bashrc`; verifies empty/root
   `$HOME` is refused; audit log written.
7. **Checksum mismatch refuses to run:** tampered tarball or `.sha256` fails
   verification before extraction/execution and leaves the host untouched.

---

## Step 3b: Remote Files, Search, Editor & Git

Step 3a left the Files sidebar, Search, built-in Editor, Git panel, and Changes
pane disabled in remote windows so they would never read laptop files. Step 3b
routes those features to the remote machine's filesystem and `git` over the
existing SSH stdio mux connection to `cortlandd`.

### 1. Where Operations Run (Dedicated Mux Channel to `cortlandd`)

- Every file, search, watch, and `git` operation runs inside the remote
  `cortlandd` process (as the authenticated remote user), served over a
  dedicated virtual channel opened through `RemoteTransport::openChannel()` on
  the **existing** `ssh … cortlandd --bridge` stdio mux.
- No extra SSH connections are opened, no local TCP/Unix ports are bound, and
  the local window never shells out to `ssh` for file or git operations.
- Using a dedicated channel (separate from `DaemonControlClient` and per-pane
  `DaemonPty` channels) prevents large file reads, searches, or diffs from
  head-of-line-blocking PTY I/O, `StateEvent`s, or edit approvals (the bridge
  already round-robins 16–32 KiB chunks across channels).
- Inside `cortlandd`, blocking filesystem I/O, search (`rg`/`grep`), and `git`
  subprocesses run on a bounded `QThreadPool` so the daemon's main event loop
  stays responsive.

### 2. Wire Protocol Additions & Versioning

All additions are **additive on protocol v2** (`kProtocolVersion` stays `2`):

- **Capability advertisement:** `WindowAttachAck` (`0x21`) adds an optional
  `"capabilities": ["fs", "search", "git", "watch"]` array.
  - Incompatible protocol `< 2` is still rejected at `Hello`/`HelloAck`.
  - Same protocol (`2`) with an older `buildId` lacking `"fs"` in
    `WindowAttachAck` (or replying `Error("unknown frame type")` to
    `FsRequest`) degrades cleanly to Step 3a's disabled-panel notice (*"Update
    `cortlandd` on `<host>` to browse remote files"*) without disconnecting or
    falling back to local disk.
- **New v2 frames** (all length-prefixed, max 16 MiB):

| Type | Code | Direction | Payload (UTF-8 JSON) |
|---|---|---|---|
| `FsRequest` | `0x30` | W → S | `{id, op, root, ...}` |
| `FsResponse` | `0x31` | S → W | `{id, ok, error?, code?, ...}` |
| `FsCancel` | `0x32` | W → S | `{id}` (cancels an in-flight `search` or `git` request) |
| `FsWatch` | `0x33` | W → S | `{watchId, action: "add"\|"remove"\|"clear", kind: "dir"\|"file"\|"git_status"\|"git_branch", root, paths?: [...]}` |
| `FsEvent` | `0x34` | S → W | `{watchId, kind, root, paths?: [...]}` (debounced remote change notifications) |

### 3. Operation Set

| `op` | Request fields | Response fields |
|---|---|---|
| `list_dir` | `{root, path, showHidden?}` | `{entries: [{name, path, isDir, isSymlink, isHidden, size, mtimeMs}], truncated?}` |
| `stat` | `{root, path, hash?}` | `{exists, isFile, isDir, isSymlink, size, mtimeMs, sha256?}` |
| `read_file` | `{root, path, maxBytes?, allowBinary?}` | `{bytesBase64, size, mtimeMs, sha256, binary, truncated}` |
| `write_file` | `{root, path, bytesBase64, expectedMtimeMs?, expectedSize?, expectedSha256?, overwrite?}` | `{size, mtimeMs, sha256}` or `{ok: false, code: "conflict", currentMtimeMs, currentSize, currentSha256}` |
| `search` | `{root, path?, query, maxResults?, timeoutMs?}` | `{matches: [{path, line, start, length, text}], outcome: "complete"\|"capped"\|"timeout"\|"failed", error?}` |
| `git` | `{root, args: [...], optionalLocks?, timeoutMs?}` | `{started, timedOut, exitCode, stdoutBase64, stderrBase64, startError?}` |

- **`write_file` conflict check & atomicity:** When `overwrite` is false and
  the file exists, `cortlandd` compares `expectedMtimeMs` + `expectedSize` (and
  `expectedSha256` when supplied) against the current file; on mismatch it
  refuses the write with `code: "conflict"` so an agent's concurrent edit is
  never silently overwritten. Writes use a temp file in the same directory +
  permission preservation + atomic rename (following a symlink target only if
  the target also resolves inside `root`).
- **`search`:** Shares the exact same argv builder and limits as local
  `SearchModel`: probes `rg` on the remote `PATH` and runs `rg --json
  --line-number --column --fixed-strings --max-count 10 --max-filesize 2M --
  <query> <dir>`, falling back to `grep -r -n -I -F -Z -m 1000
  --exclude-dir=.git --exclude-dir=node_modules --exclude-dir=.build
  --exclude-dir=target -- <query> <dir>` (always fixed argv, never a shell
  string). The `isBroadRoot` guard (*"Install ripgrep to search this folder"*)
  is evaluated on the remote host against the remote `$HOME` and `/` using
  remote `rg` availability. Stops at `maxResults` (default 1000) or `timeoutMs`
  (default 8000 ms), and kills the child immediately on `FsCancel`.
- **`git`:** Runs `git -c core.fsmonitor=false -C <resolvedRoot> <args...>` via
  `QProcess` with a fixed argv list (never a shell string), `LC_ALL=C`,
  `GIT_TERMINAL_PROMPT=0`, `GIT_ASKPASS=true`, the variables that have git
  read the real commits (`gitguard::readRealCommits`), and optional
  `GIT_OPTIONAL_LOCKS=0`. The subcommand allowlist is derived directly from
  Cortland's callers (`src/gitservice.cpp`, `src/worktrees.cpp`,
  `src/filetreemodel.cpp`, `src/turnsnapshots.cpp`): `rev-parse`, `rev-list`,
  `status`, `diff`, `ls-files`, `symbolic-ref`, `for-each-ref`, `add`, `reset`,
  `rm`, `clean`, `checkout`, `commit`, `push`, `pull`, `fetch`, `worktree`,
  `merge`, and `update-index`. The one `config` command allowed is the exact
  read-only query Pull makes (`git::pullConfigArgs`). The internal `-c core.fsmonitor=false` form is
  permitted; arbitrary `-c`, `--exec-path`, `--git-dir`, `--work-tree`,
  `--upload-pack`, and unknown subcommands are rejected with an error.
  Where a sandboxed agent works or has worked (`src/gitguard.h`, by this
  host's own record, `sandboxed-checkouts.json` in its state folder),
  `cortlandd` itself adds the `-c` settings that turn off filters and hooks an
  agent could supply (for a `merge`, also where one has only worked in the
  worktree of the branch being merged). With a `status`, the reply's
  `skippedHooks` (`folder`, `link`, `config`) names those a commit or push
  there would leave out, for the line by the Commit box. The reply's
  `unfiltered` then lists the files a `status --porcelain` shows as modified
  that use one. When git would read config an agent can write, it isn't run:
  `started: false`, `refused: true`, and why in `startError`. An `add`,
  `checkout`, `merge` or `pull` that would store or write a file that uses such
  a filter is refused the same way, before it changes anything. A `pull` there
  runs as a `fetch`, then a look at what came, then the merge or rebase it
  would do. A request's optional `next` lists the commands (each its
  `args`) the window will run after this one: this one is refused when any of
  those would be. A `cortlandd` that doesn't know `next` ignores it.
- **Notifications (`FsWatch` / `FsEvent`):** Replaces local
  `QFileSystemWatcher` and `gitwatch::RepositoryWatcher` in remote windows.
  `cortlandd` watches requested directories/files (and repositories via
  `gitwatch::RepositoryWatcher`) on the remote host, debounces bursts, and
  pushes `FsEvent` frames. Watched paths are capped per client (2,000
  directories); hitting the cap or remote inotify limits degrades silently to
  periodic refresh with no error spam. All watches and in-flight jobs for a
  client are cleaned up automatically when that client disconnects.

### 4. Backend Abstraction (`WorkspaceBackend`)

Existing models call a single `WorkspaceBackend` interface (defaulting to
`LocalWorkspaceBackend`, switched to `RemoteWorkspaceBackend` in remote
windows):

- **`LocalWorkspaceBackend`:** Delegates directly to today's local code
  (`QDir`/`QFile`, `editorfile::*`, local `rg`/`grep`, `git::runGit`,
  `QFileSystemWatcher`, `gitwatch::RepositoryWatcher`). Local windows behave
  identically to today with zero extra hops.
- **`RemoteWorkspaceBackend`:** Implements the exact same interface over one
  persistent `RemoteTransport` workspace channel, supporting concurrent tagged
  requests (`reqId`), `FsCancel`, watch re-subscription on reconnect, and
  thread-safe calls from model worker threads (`FileTreeModel`, `SearchModel`,
  `EditorDocument`, `GitPanelModel`, `ChangesModel`).

### 5. Path Safety

- `cortlandd` runs strictly as the authenticated remote user (never elevated)
  and enforces `SO_PEERCRED` (`uid == getuid()`) on `cortlandd.sock`.
- **Correctness guard vs. security boundary:** The security boundary is SSH
  authentication plus `SO_PEERCRED` (the authenticated user can already run any
  command in a remote shell). Root confinement is a correctness guard so a
  window never accidentally reads or writes outside the projects its sessions
  were opened in.
- **Allowed roots:** `cortlandd` computes the allowed project roots from each
  session's canonical `repoRoot` or `spawnCwd` (the project it was opened in),
  **not** its live `currentCwd` (so running `cd /` in a shell never widens the
  root to `/`).
- Every `FsRequest` and `FsWatch` must supply a `root` that canonicalizes
  within one of the allowed roots.
- Every `path` is validated against `root`: empty paths, NUL bytes, `..`
  escapes, and symlinks resolving outside canonical `root` are rejected with
  `code: "path_escape"`. For `write_file` on a new file, the parent directory
  is canonicalized and verified within `root` before creating the temp file.

### 6. Large Files, Binary Files, Limits & Cancellation

- **File size cap:** 10 MiB (`editorfile::kMaxFileSize`, matching local
  `EditorDocument`; base64 overhead ~13.3 MiB stays under the 16 MiB frame
  limit). `read_file` reads at most `maxBytes + 1` bytes so growing files
  cannot OOM the daemon.
- **Binary detection:** NUL byte in the first 8 KiB outside UTF-16 BOMs
  (matching `editorfile::looksBinary`). `read_file` returns `binary: true`
  without transmitting binary bytes unless `allowBinary: true` (e.g. image
  previews in Changes, capped at 4 MiB).
- **Directory listing cap:** 10,000 entries per `list_dir` call
  (`truncated: true` when capped).
- **Watch cap:** 2,000 watched paths per client; hitting the cap or inotify
  limits degrades to periodic refresh without error spam.
- **Search & git caps:** Search caps at 1000 matches / 8 s; git stdout/stderr
  capped at 10 MiB with existing timeouts (`kDefaultTimeoutMs` /
  `kUserOperationTimeoutMs`). Both honor `FsCancel` immediately.

### 7. Behaviour While Disconnected

- While `RemoteTransport::isConnected()` is false, open file trees, search
  results, editor buffers, git status, and Changes panes remain visible as a
  **read-only stale view** (never cleared to local disk, never falling back to
  local files).
- Read/refresh calls fail immediately with `code: "disconnected"` and mark
  models stale so they auto-refresh upon reconnect.
- **Mutations are refused with a visible message:** saving an edited file,
  staging/unstaging, discarding, committing, or pushing/pulling fails cleanly
  with *"Disconnected from `<host>`. Reconnect to save."* (no em dashes in
  user-visible strings). Unsaved editor buffers remain open and marked modified
  so edits are **never silently lost**.
- On reconnect, `RemoteWorkspaceBackend` reopens the workspace channel,
  re-registers active `FsWatch` subscriptions, and notifies models to refresh.

### 8. Sub-Steps

- **Step 3b-1 (this pass):**
  1. Protocol frames (`0x30`–`0x34`), `WindowAttachAck` `capabilities`,
     daemon-side `DaemonFs` handler (`list_dir`, `stat`, `read_file`,
     `write_file` with conflict check, `search` using shared argv builder,
     `git` with real-caller allowlist, capped dir/file watches, strict
     path-escape checks against session `repoRoot`/`spawnCwd`), and
     `WorkspaceBackend` (`LocalWorkspaceBackend` + `RemoteWorkspaceBackend`).
  2. Wire **Files (`FileTreeModel`)**, **Editor (`EditorDocument`)**, and
     **Search (`SearchModel`)** through `WorkspaceBackend`, and enable those
     panels in remote windows when the remote daemon advertises `"fs"`.
  3. Full loopback tests (`RemoteTransport` + `cortlandd --bridge`) covering
     every operation, path escape rejection, unknown git subcommand rejection,
     write conflict, binary/size limits, search cancellation,
     disconnect/reconnect refusal, older-daemon fallback, and local-window
     regression.
- **Step 3b-2 (next pass in this task):**
  - Wire **Git panel (`GitPanelModel`)**, **Changes pane (`ChangesModel`)**,
    **Worktrees panel (`WorktreeModel`)**, and remote
    `gitwatch::RepositoryWatcher` notifications through the same
    `WorkspaceBackend`, and enable Git, Changes, and Worktrees in remote
    windows.

---

## Step 3d: Remote Agents (Per-Launch Hooks & Packaged Helpers)

Step 3c installed `cortlandd` inside `~/.local/share/cortland/remote/` without
touching anything outside that directory. As a result, agents started inside a
remote window's tab had `CORTLAND_ENV`, `CORTLAND_PANE_ID`, and
`CORTLAND_SOCKET_PATH` set, but reported no status or edit-gate approvals
because (a) the remote tarball shipped only `cortlandd` (none of the hook
helpers), (b) no hooks were configured on the host, (c) `CORTLAND_SHIM_DIR` was
not on `PATH` in interactive remote panes, and (d) `CORTLAND_APPROVAL_MODE_FILE`
still pointed at `~/.config/cortland/approval-mode`.

Step 3d makes Claude Code and Codex started in remote tabs report live status,
route edit-gate approvals to the attached window, and preserve state across
window detach/reattach while strictly preserving Step 3c's consent boundary
(never editing `~/.claude`, `~/.codex`, `~/.gemini`, `~/.config/cortland`, or
shell rc files on the remote host).

### 1. Remote Package (`bin/package-cortlandd` & `Dockerfile.cortlandd-builder`)

- `bin/package-cortlandd` builds the helpers alongside `cortlandd` using the
  same cached static ICU-free Qt 6 builder image
  (`packaging/Dockerfile.cortlandd-builder`):
  - `cortland-agent-status`
  - `cortland-ctl`
  - `cortland-telemetry`
  - `cortland-sandbox-net` (no Qt at all)
- All the stripped binaries are packaged together in
  `cortlandd-<version>-linux-<arch>.tar.gz` and unpack into
  `~/.local/share/cortland/remote/<version>/` (symlinked at `current/`).
- `bin/package-cortlandd` records the combined `unpackedBytes` and maximum
  `GLIBC_*` symbol version across all the binaries in `manifest.json` (which
  already feeds the Step 3c consent dialog's size text).
- `RemoteInstaller::installOrUpdate` sets mode `0755` on any of the helper
  binaries present in the extracted directory (keeping only `cortlandd`
  mandatory for backward compatibility with minimal tarballs). Atomic directory
  swap and one-step uninstall (`rm -rf ~/.local/share/cortland/remote`) cover
  all the binaries automatically.

### 2. Shared Hook Table & Per-Launch Hook Injection (No Host Config Edits)

- Extract the canonical hook table and builders from `src/agentinstaller.cpp`
  into a shared Qt-Core module (`src/agenthooks.h` / `src/agenthooks.cpp`) used
  by both `AgentInstaller` (local GUI) and `shellintegration` (remote-managed
  `cortlandd`) so local and remote hook definitions never drift.
- When `cortlandd` runs in `--remote-managed` mode (or from
  `~/.local/share/cortland/remote/`), `shellintegration::install()` generates
  per-launch hook files strictly under
  `~/.local/share/cortland/remote/shell/agents/`, using absolute paths to the
  helpers in `~/.local/share/cortland/remote/current/` (falling back to
  `QCoreApplication::applicationDirPath()` when running from a dev/test build
  directory):
  - **Claude Code (`agents/claude-settings.json`):** standalone JSON containing
    the exact `hooks` object produced by `agenthooks::addClaudeHooks`
    (`UserPromptSubmit`, `Stop`, `PreToolUse` status + `Edit|Write` `edit-gate`
    with 600 s timeout, `PermissionRequest`, `Notification`, `PostToolUse`,
    `PostToolUseFailure`, `SessionEnd`, `StopFailure`, plus `SessionStart`/`Stop` telemetry).
    The remote `claude` shim injects `--settings <claude-settings.json>` (which
    Claude Code merges on top of user/project/local settings) unless:
    - `$HOME/.claude/settings.json` already references `cortland-agent-status`
      (preventing duplicate hook invocations), or
    - the caller explicitly passed `--settings`, `--bare`, `--safe-mode`,
      `-h`/`--help`, or `-v`/`--version`.
  - **Codex (`agents/codex-hooks.sh`):** POSIX `sh` snippet generated from the
    same `agenthooks` table that prepends `-c features.hooks=true` and one
    `-c 'hooks.<Event>=[...]'` TOML override per event (`UserPromptSubmit`,
    `PreToolUse`, `PermissionRequest`, and `Stop` combining status + telemetry).
    The remote `codex` shim sources this snippet unless:
    - `$HOME/.codex/config.toml` already references `cortland-agent-status`, or
    - the caller passed `-h`/`--help` or `-V`/`--version`.
  - **Antigravity (`agy`):** verified via `agy --help` and customization docs
    that `agy` discovers hooks only from `~/.gemini/config/hooks.json` or
    workspace `.agents/hooks.json` (`--settings` accepts `settings.json` keys
    only, not hooks). Respecting the hard boundary (never editing `~/.gemini/`
    or workspace files), `agy` remote hooks are a documented limitation in Step
    3d: the `agy` shim keeps approval-mode wrapping only and does not inject
    hooks.
  - **Skills (`cortland-panes`, `delegate`):** installing skills into
    `~/.claude/skills/` or `~/.codex/skills/` is out of scope for Step 3d (same
    boundary rule) and left as a follow-up.
- Hook injection in the remote `claude` and `codex` shims is orthogonal to
  approval-mode flags: when an interactive shell's `claude()` / `codex()`
  wrapper function already adds `--permission-mode` / `--sandbox` and calls
  `command claude` / `command codex`, the shim still injects the per-launch
  hooks without duplicating approval flags.

### 3. Remote Panes: `PATH` & Approval-Mode File

- **Remote-managed shell integration only:** `cortland.bash` and `cortland.zsh`
  prepend `$CORTLAND_SHIM_DIR` (`~/.local/share/cortland/remote/shell/shims`)
  to `PATH` (when not already present) so interactive `claude`/`codex`/`agy`
  invocations resolve through the shims. Local shell integration and local
  panes are completely unchanged (no shim dir on `PATH`).
- **Helper CLI convenience:** in remote-managed mode, `shellintegration::install()`
  also places a `cortland-ctl` symlink in `shimDirectory()`
  when that helper exists in the resolved helper directory, so agents and
  users inside remote panes can invoke `cortland-ctl` without modifying host
  `PATH` or exposing `cortlandd` on `PATH`.
- **Approval-mode file boundary fix:** `panelaunch::prepare()` derives
  `CORTLAND_APPROVAL_MODE_FILE` from `shellintegration::baseDirectory()`
  instead of hardcoded `~/.config/cortland`, placing it at
  `~/.local/share/cortland/remote/shell/approval-mode` (and
  `approval-mode-sandbox`) for remote-managed daemons while keeping
  `~/.config/cortland/approval-mode` unchanged for local panes.

### 4. Verification Plan (No Real SSH Hosts, No Agent APIs)

All tests run locally using `RemoteTransport` (command transport) + `cortlandd
--bridge --remote-managed` with `HOME` and `XDG_RUNTIME_DIR` pointed at a
`QTemporaryDir`:

1. **Fake `claude` end-to-end:** fake `claude` behind the shim parses
   `--settings <file>`, runs hook commands for `SessionStart`,
   `UserPromptSubmit`, `PreToolUse` (`Edit` -> `edit-gate`), and `Stop`; verifies
   the attached window receives live `StateEvent`s (`busy` -> `done`), the
   edit-gate approval round-trips from remote `cortlandd` to the window and
   returns `permissionDecision: "allow"`, and agent state survives window
   detach/reattach.
2. **Fake `codex` end-to-end:** fake `codex` behind the shim parses `-c`
   overrides (`features.hooks=true`, `hooks.*`), runs hook commands for
   `UserPromptSubmit` and `Stop`; verifies live `StateEvent`s and persistence
   across detach/reattach.
3. **No double-injection:** when `$TEMP_HOME/.claude/settings.json` or
   `$TEMP_HOME/.codex/config.toml` already contains `cortland-agent-status`,
   the shims do not inject `--settings` or `-c hooks.*`.
4. **Boundary & uninstall:** verifies nothing is created in `$TEMP_HOME`
   outside `~/.local/share/cortland/` (and `~/.local/state/cortland/`),
   `CORTLAND_APPROVAL_MODE_FILE` points under `~/.local/share/cortland/remote/shell/`,
   and `RemoteInstaller::uninstall` removes `~/.local/share/cortland/remote/`
   cleanly.
5. **Local regression:** local panes do not prepend `CORTLAND_SHIM_DIR` to
   `PATH`, keep `CORTLAND_APPROVAL_MODE_FILE` at `~/.config/cortland/approval-mode`,
   and leave local shims free of remote hook injection.

---

# Milestone 4 (Step 4): Several Windows

Steps 1 to 3 assume at most one GUI window is attached to a `cortlandd` instance
at a time. Today:

- `tools/daemon/daemoncontrol.cpp:DaemonServer::handleWindowAttach` stores a
  single `DaemonClient* m_windowClient` (`tools/daemon/daemonserver.h`) and
  rejects any second window with `WindowAttachAck {ok: false, already_attached:
  true}` unless it presents the matching `windowToken` (same-window reconnect
  after sleep).
- `src/main.cpp:main` checks `daemonControl.alreadyAttached()` on startup and
  exits with code `1` after printing to stderr.
- `tools/daemon/daemonserver.cpp:DaemonServer::handleAttach` and
  `DaemonServer::handleSpawn` store a single `DaemonClient* attached` per
  `DaemonSession` (`tools/daemon/daemonserver.h`) and silently detach any prior
  client on `Attach` without telling it.
- `tools/daemon/daemoncontrol.cpp:DaemonServer::pushStateEvent`,
  `DaemonServer::pushApprovalsChanged`, `DaemonServer::forwardToWindow`,
  `DaemonServer::handleWindowUpdate`, and
  `tools/daemon/daemontasks.cpp:DaemonServer::pushTasksState` all assume one
  window client.

Opening Cortland again on the **same** machine must keep its existing
single-instance rule (`src/main.cpp:main`,
`src/singleinstance.cpp:singleinstance::acquireOrForward`): a second local
launch opens a tab in the existing local window, never a second local window.
"Several windows" therefore means different devices attached to one remote
`cortlandd` (for example, a laptop and a desktop both connected to `beeworker`
over `cortlandd --bridge`), or a local window plus a remote window attached to
the same host's `cortlandd`.

This milestone is phased so device takeover ships first and works on its own:

- **Step 4a (Device Takeover):** one active window at a time, with clean,
  visible handoff from one device/window to another and a one-click take-back.
- **Step 4b (Side-by-Side Multi-Attach):** several windows attached to the same
  `cortlandd` concurrently, sharing live PTYs, approvals, agent state, and
  tasks.
- **Step 4c (Multi-Window UX & Live Session Sync):** optional follow-up polish
  for attached-window indicators, listing sessions opened in another window,
  and choosing takeover vs. side-by-side in the UI.

## 1. Takeover Flow and UX (Step 4a)

Step 4a keeps one active window per `cortlandd`, but replaces the hard
`already_attached` exit with a clean, visible takeover between windows. Nothing
happens silently, no running session is killed, and the displaced window never
fights to reconnect.

### Connecting When Another Window Is Attached

1. Every window sends an optional human-readable `windowLabel` (default: local
   hostname plus `"local"` or `"remote"`) in `WindowAttach`.
2. When a second window connects without `takeover: true` and presents no
   matching `windowToken`, `DaemonServer::handleWindowAttach` replies:
   ```json
   {
     "ok": false,
     "already_attached": true,
     "supportsTakeover": true,
     "attachedWindow": { "label": "thinkpad (remote)", "remote": true, "attachedAtMs": 1796326000000 },
     "error": "Another window is already attached"
   }
   ```
3. Instead of exiting with code `1` (`src/main.cpp:main`), the new window opens
   and displays an explicit takeover prompt:
   > **Sessions on `<target>` are open in another window (`<label>`).**
   >
   > Taking over moves control of running terminals and agents to this window.
   > The other window will be paused and told you took over. Nothing is stopped.
   >
   > `[Take over here]` `[Cancel]`
   Takeover always asks first; it never happens just because a window was
   launched (decision 1 below).

### Executing Takeover (`takeover: true`)

When the user chooses **Take over here** (or passes a `--takeover` flag), the
new window sends `WindowAttach` with `takeover: true`:

1. **Notify the old window first:** `cortlandd` sends
   `StateEvent {kind: "window_displaced", by: {label, remote}, atMs}` to the
   existing `m_windowClient` and calls `closeWhenFlushed()` (not `closeNow()`),
   so the old window receives the reason before its control socket closes.
2. **Fail old forwards and detach old PTYs:** `cortlandd` fails any in-flight
   `ForwardRequest`s owned by the old window with
   `{"ok": false, "error": "Window displaced by takeover"}` (without
   `no_window: true`), and detaches/closes every `DaemonPty` connection bound to
   the old window's `windowToken`. Each session's `attached` pointer becomes
   `nullptr` while its PTY and child process stay untouched.
3. **Install the new window:** `cortlandd` sets `m_windowClient` to the new
   client, assigns a fresh `windowToken`, updates `remoteApprovalMode` if
   applicable, and replies `WindowAttachAck {ok: true, displacedPrevious: true,
   previousWindow: {label, remote}, windowToken, snapshot, capabilities}`.
4. **Hydrate and reopen:** The new window hydrates approvals, agent state, and
   tasks from `snapshot`, runs `SessionStore::reconcileOrphanSessions`
   (`src/sessionstore.cpp:SessionStore::reconcileOrphanSessions`) to attach to
   every live or retained-exited session with full replay, and shows a brief
   non-blocking notice: *"Took over sessions from `<old label>`."*

### Old Window UX (Paused, Never Silent, No Reconnect War)

Today, unexpected EOF on the control or PTY sockets triggers automatic
exponential-backoff reconnect in
`src/daemoncontrolclient.cpp:DaemonControlClient::beginReconnect` and
`src/daemonpty.cpp:DaemonPty::beginReconnect`. Without an explicit displacement
state, two windows would ping-pong control back and forth.

When the old window receives `StateEvent {kind: "window_displaced", by: {...}}`:

1. `DaemonControlClient` enters a `displaced` state and **suppresses automatic
   reconnect** (stopping its reconnect timer and pausing `DaemonPty` reconnect
   timers and `RemoteWorkspaceBackend` writes).
2. The old window stays open. Its tabs and panes remain visible as a frozen,
   read-only view of their last screen contents. It never exits silently, never
   closes tabs, and never falls back to a local `Pty` or in-process `IpcServer`.
3. Keystrokes typed into paused panes are dropped (matching Step 3a's
   disconnected rule in `src/daemonpty.cpp:DaemonPty::beginReconnect`).
4. A persistent banner appears at the top of the window:
   *"Sessions moved to `<label>`. This window is paused; keystrokes are
   ignored."* with two actions: **`[Take back here]`** and **`[Close window]`**.
5. **Taking back:** Clicking **`[Take back here]`** sends `WindowAttach` with
   `takeover: true`, cleanly displacing the other window via the same path. Once
   `WindowAttachAck` succeeds, the window reattaches every open `DaemonPty` with
   `replay: true` (resetting the local VT before replay via
   `reconnectedWithReplay`, as in Step 3a) and calls `reconcileOrphanSessions`
   to pick up any sessions spawned while it was paused.
6. **Closing a displaced window:** Closing a paused window exits the GUI process
   without sending `Kill` or `KillAll` to `cortlandd`, even if
   `keep_running_on_quit = false`, because another window owns the sessions.

### Local Single-Instance Rule When a Remote Window Is Attached

Today `src/singleinstance.cpp:singleinstance::forwardNewTab` sends
`{"action": "new_tab", "raise": true}` to `~/.config/cortland/cortland.sock`
before checking the instance lock. If a remote laptop is attached to a desktop's
`cortlandd` while no local window is open on that desktop, `cortlandd` would
forward `new_tab` to the remote laptop and the local launch would exit `0`
without opening a window on the desktop.

To preserve the single-instance rule locally without blocking takeover from the
host machine:

- `singleinstance::forwardNewTab` adds `"local_only": true` to its `new_tab`
  request.
- In `tools/daemon/daemoncontrol.cpp:DaemonServer::handleControlRequest`, when
  `new_tab` carries `local_only: true`, `cortlandd` forwards it **only** to an
  attached local (`remote == false`) window. If only remote windows are
  attached, `cortlandd` replies `{"ok": false, "error": "No local window
  attached", "no_window": true}`.
- `singleinstance::forwardNewTab` already treats `no_window: true` as
  `Result::NotRunning` (`src/singleinstance.cpp:singleinstance::forwardNewTab`),
  so the local desktop GUI launches normally and enters the takeover flow (4a)
  or attaches alongside the remote window (4b).
- Opening `cortland` a second time on the same machine while a local window is
  attached still routes to that local window and opens a tab there.

## 2. Multi-Attach Routing (Step 4b)

In Step 4b, `cortlandd` replaces `DaemonClient* m_windowClient`
(`tools/daemon/daemonserver.h`) with a table of attached `WindowAttachment`
entries (`windowToken`, `windowId`, `DaemonClient*`, `label`, `remote`,
`focusedPaneId`, `lastActiveMs`, `capabilities`), and replaces
`DaemonSession::attached` (`tools/daemon/daemonserver.h`) with a list of
`PtyAttachment` entries (`DaemonClient*`, `windowToken`, `cols`, `rows`,
`pixelWidth`, `pixelHeight`).

### Approvals, Questions, and Forwards

- **Edit approvals (`ApprovalDesk`):** `cortlandd` owns `m_approvalDesk`
  (`tools/daemon/daemoncontrol.cpp:DaemonServer::initStateSubsystem`). On
  `pendingChanged`, `DaemonServer::pushApprovalsChanged` fans out
  `StateEvent {kind: "approvals", ...}` to **all** attached windows so every
  window displays pending approval cards.
- **First to answer wins:** When any window sends
  `WindowUpdate {kind: "approval_resolve", id, accepted, remember}`,
  `src/approvals.cpp:ApprovalDesk::resolve` executes atomically on the daemon
  event loop. The first caller resolves the approval and returns `true`; any
  concurrent second caller sees `false` (no-op). `cortlandd` immediately
  broadcasts the updated `approvals` list (clearing the card on every window)
  and `StateEvent {kind: "diff", id, paneId, path, decision, resolvedBy}` so
  other windows know the approval was already handled and by which window.
- **No self-approval:** `approval_resolve` on the control socket
  (`cortland-ctl approval accept|reject`, `cortland-api`) is
  refused when the caller runs inside the approval's own pane or inside any
  pane the agent detector says runs an agent (any state but `idle`): an agent
  can neither approve its own or another agent's edits nor turn on
  `--remember session`. A plain shell pane, a caller outside every pane, and
  the window's own cards (`WindowUpdate`) still resolve. The window-side
  `Automation` (no daemon) applies the same rule. The caller's pane is found
  from its process ancestry, so a process that leaves the pane's tree
  (`setsid`, a daemonized helper) counts as outside every pane.
- **Agent questions and task `ask`:** Task questions (`task_ask`) travel via
  `StateEvent {kind: "tasks", ...}` and PTY output, both of which fan out to all
  attached windows. Any window can reply; the first reply enters the PTY and
  task log.
- **`ForwardRequest` / `ForwardResponse`:** Never broadcast. Each forward is
  sent to a single chosen window (rules below), and `PendingForward` stores that
  window's `windowToken`. If that window disconnects mid-flight, only its
  pending forwards fail (other attached windows are unaffected).

### Agent State, Tasks, and Session Fan-Out

- `DaemonServer::pushStateEvent` (`tools/daemon/daemoncontrol.cpp`) and
  `DaemonServer::pushTasksState` (`tools/daemon/daemontasks.cpp`) send every
  `StateEvent` (`agent_state`, `telemetry`, `approvals`, `diff`,
  `pane_renamed`, `session_closed`, `tasks`, plus new `window_list`,
  `session_opened`, `session_size`, `approval_mode`) to **all** attached
  windows.
- `DaemonServer::onSessionOutput` (`tools/daemon/daemonserver.cpp`) writes each
  PTY output chunk to every `DaemonClient*` in `session->attachments`.
- `DaemonServer::onSessionExited` (`tools/daemon/daemonserver.cpp`) sends
  `Exited` to every `DaemonClient*` in `session->attachments` before destroying
  the session; an exited session is retained in the 24-hour exited list only
  when `session->attachments` is empty (or it's a headless one with risky change
  warnings).
- `SessionStore::reconcileOrphanSessions`
  (`src/sessionstore.cpp:SessionStore::reconcileOrphanSessions`) currently skips
  any session where `attached == true`. When attaching to a daemon that
  advertises `"multi_window"`, `reconcileOrphanSessions` takes an
  `includeAttached` flag so the second window attaches to all live sessions not
  already in its own `claimedSessionIds`.

### Pane Size Ownership and TUI Redraw

When two windows of different dimensions (for example, a 27-inch desktop monitor
and a 13-inch laptop) view the same PTY, calling `session->pty->resize` on every
`Attach` or `Resize` (as `tools/daemon/daemonserver.cpp:DaemonServer::handleAttach`
and `DaemonServer::handleResize` do today) causes resize thrashing or clips the
active window.

- **Rule: last-active window owns the PTY size (per session).**
  - Each `DaemonSession` stores `sizeOwnerWindowToken`, and each
    `PtyAttachment` stores that window's latest `{cols, rows, pixelWidth,
    pixelHeight}`.
  - A window becomes the session's `sizeOwner` when:
    1. it sends `Input` to that session (`DaemonServer::handleInput`), or
    2. it sends `WindowUpdate {kind: "focus", paneId}` for that session's pane
       (`DaemonServer::handleWindowUpdate`), or
    3. it is the first or only window attached to that session, or
    4. the current `sizeOwner` detaches or disconnects (ownership falls back to
       the most recently active remaining attached window for that session).
  - When `sizeOwner` changes, `cortlandd` applies the new owner's stored
    dimensions via `session->pty->resize(...)`.
  - **Full-screen TUI redraw:** On every `sizeOwner` transition, if dimensions
    changed, `TIOCSWINSZ` delivers `SIGWINCH`; if dimensions happen to match
    `session->lastCols`/`lastRows`, `cortlandd` calls `session->pty->sendWinch()`
    explicitly (reusing the pattern already in
    `tools/daemon/daemonserver.cpp:DaemonServer::handleAttach`). Full-screen
    TUIs (Claude Code, Codex, vim, htop) therefore redraw cleanly as soon as the
    user focuses or types in a window.
  - **Non-owner resizes:** When a non-owner window sends `Resize`, `cortlandd`
    updates that attachment's stored geometry without resizing the PTY. Whenever
    the PTY's effective size or `sizeOwner` changes, `cortlandd` pushes
    `StateEvent {kind: "session_size", sessionId, cols, rows, ownerLabel}` to
    attached windows.
  - **Why last-active instead of smallest-of-all:** Smallest-of-all (tmux's
    classic default) shrinks a wide desktop terminal whenever a smaller laptop
    window is merely left open in the background. Last-active-wins keeps the
    window the user is actively typing in at its native size.

### Focus and Input from Two Windows

- **Input:** `DaemonServer::handleInput` (`tools/daemon/daemonserver.cpp`)
  accepts `Input` frames from any client attached to the session, updates
  `session->lastUserInputMs`, feeds `session->agent->handleInput(payload)`,
  writes to `session->pty->write(payload)`, promotes that client's window to
  `sizeOwner`, and updates `window.lastActiveMs` and `m_lastActiveWindowToken`.
- **Focus:** Each `WindowAttachment` tracks its own `focusedPaneId`.
  `cortlandd` sets its global `m_focusedPaneId` to the `focusedPaneId` of
  `m_lastActiveWindowToken`, so `pane_current` (when called without `pane_id`)
  deterministically resolves to the most recently active window's focused pane.
- **Closing a pane vs. closing a window:** Explicitly closing a pane/tab sends
  `Kill` (terminating the session for all windows, which all receive `Exited`).
  Closing a window only disconnects that window's control and PTY sockets,
  leaving sessions alive for remaining attached windows and background
  persistence.

### Approval Mode Ownership

Today, approval mode is a single per-daemon state:

- On a local (non-`--remote-managed`) daemon,
  `tools/daemon/daemoncontrol.cpp:DaemonServer::applyConfig` reads
  `m_config->approvalMode()` from `~/.config/cortland/config.toml` and
  `DaemonServer::applyRemoteApprovalMode` is a no-op (`if (!m_remoteManaged)
  return;`).
- On a `--remote-managed` daemon, `DaemonServer::applyRemoteApprovalMode`
  writes `~/.local/share/cortland/remote/shell/approval-mode` (and
  `approval-mode-sandbox`) whenever a remote window attaches or sends
  `WindowUpdate {kind: "approval_mode"}`.
- `sessionAutoApprove` is a single boolean on `m_approvalDesk`.

Because hooks and `CORTLAND_APPROVAL_MODE_FILE` are shared by every agent on
that host, approval mode remains **daemon-owned (one effective mode per
`cortlandd`)**:

- **Local daemon with a remote window also attached:** The host's `config.toml`
  stays authoritative. Attaching a remote window never overwrites the host's
  `config.toml` or `~/.config/cortland/approval-mode`; `WindowAttachAck.snapshot`
  reports the host's effective `approvalMode` and `sandboxApprovalMode` so the
  remote window displays what is actually enforced.
- **Remote-managed daemon with multiple remote windows:** Last **explicit**
  user change wins, not passive attach/reconnect:
  - On `WindowAttach`, if the daemon already has an effective approval mode
    (from another attached window or its persisted
    `~/.local/share/cortland/remote/shell/approval-mode`), a newly attaching
    window does **not** overwrite it with its own local default. Instead,
    `WindowAttachAck.snapshot` sends `{approvalMode, sandboxApprovalMode}` so
    the joining window reflects the host's current mode. Only when the daemon
    has no mode set yet does `WindowAttach.approvalMode` seed it.
  - When any window explicitly changes the mode (`WindowUpdate {kind:
    "approval_mode"}`) or toggles `session_auto_approve`, `cortlandd` updates
    the daemon state and broadcasts `StateEvent {kind: "approval_mode", mode,
    sandboxMode, changedBy}` (and `approvals` for `sessionAutoApprove`) to all
    attached windows so every window stays visibly in sync.

### Routing Window-Needing Control Socket Actions

Every action in `tools/daemon/daemoncontrol.cpp:DaemonServer::handleControlRequest`
and `tools/daemon/daemontasks.cpp` that calls `forwardToWindow` routes as
follows when several windows are attached:

| Control Action | Current Call Site | Multi-Attach Target Window |
|---|---|---|
| `new_tab` with `local_only: true` | `daemoncontrol.cpp:handleControlRequest` | Attached local (`remote == false`) window only; replies `no_window: true` if only remote windows are attached. |
| `new_tab` (general `cortland-ctl tab new`) | `daemoncontrol.cpp:handleControlRequest` | Most recently active window (`m_lastActiveWindowToken`, preferring local on tie). |
| `pane_split` / `task_spawn` | `daemontasks.cpp:handleSplitOrSpawn` | Most recently active window that has `source` attached; emits `StateEvent {kind: "session_opened"}` for other windows. Falls back to headless spawn if no window has `source` attached. |
| `pane_close` / `task_close` / `task_done` | `daemoncontrol.cpp:handleControlRequest`, `daemontasks.cpp:handleTask` | Most recently active window that has the target pane attached (preserving its single-pane tab rule); once the session is destroyed, `Exited` and `StateEvent {kind: "session_closed"}` notify all other windows. If no window has it attached, destroys the session directly. |
| `pane_read` / `wait_output` | `daemontasks.cpp:handlePaneRead`, `daemontasks.cpp:handleWaitOutput` | The session's `sizeOwner` window (whose VT grid matches the current PTY dimensions), falling back to daemon-side `headlessvt` if unavailable. |
| `pane_focus`, `agent_ready`/`busy`/`done`/`idle` | `daemoncontrol.cpp:handleControlRequest` | Most recently active window that has the target pane attached, else `m_lastActiveWindowToken`. |
| `focus_attention`, `show_diff` (open file: empty `old` & `new`) | `daemoncontrol.cpp:handleControlRequest` | Most recently active window (`m_lastActiveWindowToken`). |
| `open_url` | `daemoncontrol.cpp:handleControlRequest` | The window showing the caller's pane, else the most recently active window on this machine, else any (a remote window refuses it). |
| `agent_status` (unknown session fallback) | `daemoncontrol.cpp:handleControlRequest` | Local (`remote == false`) window if attached, since only local in-process fallback panes lack a daemon session. |

## 3. Protocol Changes and Version Skew

Per the existing versioning rule (`src/daemonprotocol.h:kProtocolVersion` and
Milestone 2/3), `kProtocolVersion` stays **`2`**. Every addition is an optional
JSON field on an existing frame, a new `StateEvent` `kind`, or a capability
string in `WindowAttachAck.capabilities` (matching Step 3b's pattern in
`tools/daemon/daemoncontrol.cpp:DaemonServer::handleWindowAttach`).

### Additive Protocol Changes (Protocol v2)

- **`WindowAttach` (`0x20`, W -> S):** optional fields:
  - `takeover` (bool, default `false`): displace an existing attached window
    (Step 4a).
  - `multiAttach` (bool, default `false` in 4a): request side-by-side attach
    instead of takeover/reject (Step 4b).
  - `windowLabel` (string): human-readable device/window label (sanitized and
    capped at 64 chars by `cortlandd`).
  - `windowToken` (existing string): reconnect correlation handle.
- **`WindowAttachAck` (`0x21`, S -> W):**
  - On rejection (`ok: false, already_attached: true`): optional
    `supportsTakeover` (bool), `supportsMultiAttach` (bool), and
    `attachedWindow` (`{label, remote, attachedAtMs}`).
  - On success (`ok: true`): optional `windowId` (opaque server-assigned id for
    UI display), `displacedPrevious` (bool), `previousWindow` (`{label,
    remote}`), new capability strings `"takeover"` (4a) and `"multi_window"`
    (4b) in `capabilities`, and optional `approvalMode`, `sandboxApprovalMode`,
    `windows` inside `snapshot`.
- **`Attach` (`0x05`, C -> S) and `Spawn` (`0x03`, C -> S):** optional
  `windowToken` (string) linking the PTY connection to its owning window for
  clean displacement (4a) and size-owner tracking (4b).
- **`SessionList` (`0x10`, S -> C):** optional `attachedCount` (int) alongside
  existing `attached` (bool, remains `true` whenever `attachedCount > 0`).
- **`StateEvent` (`0x22`, S -> W):** new additive `kind` values:
  - `"window_displaced"` (4a): `{kind, by: {label, remote}, atMs}`.
  - `"window_list"` (4b): `{kind, windows: [{windowId, label, remote, active}]}`.
  - `"session_opened"` (4b): `{kind, sessionId, paneId, meta}`.
  - `"session_size"` (4b): `{kind, sessionId, cols, rows, ownerLabel}`.
  - `"approval_mode"` (4b): `{kind, mode, sandboxMode, changedBy}`.
  - Existing `"diff"` event adds optional `resolvedBy` (string).
- **`HandoffState` (`0x18`, Old -> New):** optional `remoteApprovalMode`,
  `remoteSandboxApprovalMode`, `focusedPaneId`, `lastActiveWindowToken`.
- **`HandoffSession` (`0x13`, Old -> New):** optional `sizeOwnerWindowToken`.
- **Control socket `new_tab`:** optional `local_only` (bool).

### Version Skew Matrix

| Combination | Behavior |
|---|---|
| **Old window (Step 3d or earlier) -> New daemon (Step 4a/4b)** | If no window is attached, attaches normally (daemon assigns default label `"another window"`). If a window is attached, daemon replies `already_attached: true` in the exact shape the old window expects, so it exits cleanly. If a new window later takes over from an old window, the daemon sends `window_displaced` (ignored by old `DaemonControlClient::processFrame`) and closes the old window's sockets; the old window's reconnect attempt receives `already_attached: true`, which already stops reconnect in `src/daemoncontrolclient.cpp:DaemonControlClient::attemptReconnect`. No reconnect loop occurs. |
| **New window (Step 4a/4b) -> Old daemon (Step 3d or earlier), local** | `SessionStore::checkDaemonOnStartup` sees a different `buildId` and upgrades the local daemon via `--takeover` automatically. |
| **New window (Step 4a/4b) -> Old daemon (Step 3d or earlier), remote** | If the user declines the Step 3c update or uses a `PATH`-installed daemon: when another window is already attached, `WindowAttachAck` has `already_attached: true` without `supportsTakeover: true`. The new window shows a clear message (*"Another window is already attached on `<host>`. Update `cortlandd` on `<host>` to enable device takeover."*) instead of silently exiting or retrying. When no other window is attached, `capabilities` lacks `"takeover"` and `"multi_window"`, and the window operates in single-window mode. |

## 4. Live Upgrade (`--takeover` Handoff) with Several Windows

Today `tools/daemon/daemonserver.cpp:DaemonServer::handleHandoffRequest` drains
parked approvals, fails pending forwards with `"cortlandd upgrading"`, unlinks
sockets, disconnects every client in `m_clients` via `closeNow()`, releases all
PTYs without killing children, and exits. Each client then reconnects with
exponential backoff (`DaemonControlClient::beginReconnect` and
`DaemonPty::beginReconnect`).

- **In Step 4a (one active window, zero or more displaced windows):**
  - Displaced windows already have their sockets closed and auto-reconnect
    suppressed, so only the active window is connected during `--takeover`
    (local or remote `--takeover-detached`).
  - At `HandoffCommit`, the active window disconnects and transparently
    reconnects to the new daemon with its saved `windowToken`. Displaced
    windows remain paused and never race to steal the new daemon.
- **In Step 4b (several windows attached concurrently):**
  - At `HandoffCommit`, the old daemon disconnects **all** attached
    `WindowAttach` and `DaemonPty` clients (the existing `m_clients` loop in
    `DaemonServer::handleHandoffRequest`).
  - Every attached window reconnects concurrently with its saved `windowToken`
    and `multiAttach: true`, so none is rejected with `already_attached`.
  - `HandoffState` (`0x18`) carries `remoteApprovalMode`,
    `remoteSandboxApprovalMode`, `focusedPaneId`, and `lastActiveWindowToken`,
    and each `HandoffSession` carries `sizeOwnerWindowToken`. As windows
    reattach, `cortlandd` restores `remoteApprovalMode` immediately (rather than
    letting the first reconnecting laptop overwrite it) and restores
    `sizeOwner` cleanly once that window's PTY reconnects (falling back to the
    first reattached window after a short grace period if the old owner does not
    return).
  - Parked `show_diff` approvals are still drained at `HandoffCommit` (their
    control-socket fds belong to the old daemon); all reconnecting windows
    receive the updated `approvals` snapshot so no stale cards remain.
  - `--takeover` still never runs over the SSH mux; remote upgrades continue to
    run `cortlandd --takeover-detached` locally on the remote host (Step 3c).

## 5. Security

- **Same-user boundary unchanged:** `tools/daemon/daemonserver.cpp:DaemonServer::onAccept`
  continues to enforce `SO_PEERCRED` (`cred.uid == ::getuid()`) on every
  connection to `cortlandd.sock` (`0600` in a `0700` dir). Remote windows still
  authenticate as the same remote user over SSH (or a future E2E-encrypted
  relay) via `cortlandd --bridge`.
- **Nothing new exposed:** No new listening sockets, no TCP ports, no new
  filesystem paths, and no `SCM_RIGHTS` over `--bridge`. Sandboxed panes still
  have `cortlandd.sock` masked with `--ro-bind /dev/null` and
  `CORTLAND_DAEMON_SOCKET` unset, so a sandboxed agent cannot send
  `WindowAttach` or trigger takeover.
- **Role of `windowToken`:** `windowToken` is a random per-window UUID created
  by `cortlandd` (`handleWindowAttach`) and held only in memory by that window
  process (never written to disk and never passed into pane environments). It is
  **not** an authentication credential or security boundary; it is a
  session-correlation handle used to distinguish same-window reconnect from a
  second window, bind PTY connections to their window, and preserve active
  routing across `--takeover`. `windowToken` is never sent to other windows
  (other windows only see opaque `windowId` and `windowLabel`).
- **Input sanitization:** `windowLabel` is treated as untrusted display text:
  `cortlandd` strips control characters and caps length at 64 characters before
  forwarding it in `attachedWindow`, `window_displaced`, or `window_list`.
- **Approvals:** Every attached window belongs to the same authenticated user,
  so any attached window may resolve an edit approval. `ApprovalDesk` in
  `cortlandd` remains the sole authority for `always_ask`, sandbox confinement,
  and first-resolver-wins atomicity.

## 6. Test Plan (`daemon_tests`)

All tests follow the existing `tests/daemon_tests.cpp` harness: `TestDaemon`
running `DaemonServer` on a `QThread`, `QTemporaryDir` for isolated sockets,
configs, and `HOME`, `DaemonControlClient`, `DaemonPty`, and loopback
`RemoteTransport` (`transport = "command"` running `cortlandd --bridge`). Tests
never connect to real SSH hosts and never touch `~/.config/cortland/` or
`/run/user/1000/cortland/`.

### Step 4a Tests

1. **Conflict metadata:** Window A attaches; Window B attaches without
   `takeover: true` -> rejected with `already_attached: true`,
   `supportsTakeover: true`, and `attachedWindow.label == A`.
2. **Clean takeover and displacement:** Window B sends `WindowAttach` with
   `takeover: true` -> Window A receives `StateEvent {kind: "window_displaced"}`
   before EOF, suppresses auto-reconnect, and its PTYs detach; Window B attaches
   to the live session and receives full replay while the child process keeps
   running.
3. **Take back:** Displaced Window A sends `WindowAttach` with `takeover: true`
   -> Window B receives `window_displaced` and pauses; Window A regains control
   and replays output emitted while paused.
4. **Local single-instance vs. remote window:** Remote Window A attaches
   (`remote: true`) -> `singleinstance::forwardNewTab` sends `new_tab` with
   `local_only: true` -> `cortlandd` replies `no_window: true`; when a local
   Window L is attached, `new_tab` with `local_only: true` forwards to L.
5. **Version skew (4a):** Old-style `WindowAttach` (no `takeover` /
   `windowLabel`) against new daemon; new window against a simulated Step-3d
   daemon (`setDisableTakeoverForTest(true)`).
6. **Live upgrade with displaced window:** Window A displaced by Window B ->
   `--takeover` upgrade -> Window B reconnects transparently while Window A
   stays paused and does not steal control.

### Step 4b Tests

7. **Concurrent multi-attach and PTY fan-out:** Window A and Window B both
   attach (`multiAttach: true`) to the same live session -> PTY output reaches
   both; input from either reaches the PTY; `Exited` reaches both on exit.
8. **Approval fan-out and first-to-answer wins:** Parked `show_diff` appears in
   both A and B -> A resolves `accepted: true` -> B's concurrent resolve is a
   no-op -> both receive empty `approvals` and `diff` with `resolvedBy`.
9. **Agent state and task fan-out:** `agent_status` hook and `task_new` /
   `task_report` events reach both A and B; spawning a session from A emits
   `session_opened` to B.
10. **Size ownership and `SIGWINCH`:** A (120x40) and B (80x24) attached to one
    session -> A sends `Input` (PTY is 120x40); B resizes to 70x20 without
    focus/input (PTY stays 120x40); B sends `Input` or `focus` (PTY resizes to
    70x20 and child receives `SIGWINCH`); B disconnects (PTY reverts to A's
    120x40).
11. **Approval mode ownership:** On `--remote-managed` daemon, A sets `review`,
    B attaches with local default `ask` -> daemon stays `review` and returns it
    in `snapshot`; B explicitly sends `WindowUpdate {kind: "approval_mode",
    mode: "ask"}` -> daemon switches to `ask` and notifies A.
12. **Control-socket forward routing:** `pane_split` routes to the window
    holding the source pane; `pane_read` routes to `sizeOwner`; `new_tab` routes
    to `m_lastActiveWindowToken`; disconnecting one window fails only its own
    pending forwards.
13. **Live upgrade with two attached windows:** Both A and B attached ->
    `--takeover` upgrade -> both reconnect without `already_attached`,
    preserving `remoteApprovalMode` and `sizeOwner`.
14. **Security and isolation:** Sandboxed pane cannot reach `cortlandd.sock`;
    oversized or control-character `windowLabel` is sanitized; `windowToken` is
    never exposed in `window_list` or `attachedWindow`.

## 7. Proposed Sub-Steps

- **Step 4a: Device Takeover (shippable alone)**
  - Implement additive v2 fields (`takeover`, `windowLabel`, `attachedWindow`,
    `supportsTakeover`, `window_displaced`, `windowToken` on `Attach`/`Spawn`,
    `local_only` on `new_tab`, `"takeover"` capability).
  - Implement daemon-side displacement in `DaemonServer::handleWindowAttach`
    (notify old window, flush, fail its forwards, detach its PTYs, hand off).
  - Implement displaced/paused state in `DaemonControlClient`, `DaemonPty`,
    `RemoteWorkspaceBackend`, and QML UI (conflict prompt, persistent paused
    banner with **Take back here** and **Close window**, drop keystrokes, safe
    close without `Kill`).
  - Add `local_only: true` to `singleinstance::forwardNewTab` and honor it in
    `DaemonServer::handleControlRequest`.
  - Add Step 4a tests to `tests/daemon_tests.cpp`.
  - **Done when:** Opening Cortland on a second device (or locally while a
    remote window is attached) against the same `cortlandd` cleanly takes over
    all running sessions, the old window stays open in a paused state naming who
    took over with a working **Take back here** button, taking back restores
    control with missed output replayed, no reconnect loop occurs, no session is
    killed, and all 4a `daemon_tests` pass.
- **Step 4b: Side-by-Side Multi-Attach (Core Daemon & PTY Fan-Out)**
  - Replace single `m_windowClient` and `DaemonSession::attached` in
    `DaemonServer` with `WindowAttachment` and per-session `PtyAttachment`
    tables.
  - Implement `StateEvent` and PTY `Output`/`Exited` fan-out, last-active size
    ownership with `SIGWINCH`, first-to-answer approvals with `resolvedBy`,
    daemon-owned approval mode sync, targeted `ForwardRequest` routing,
    `reconcileOrphanSessions` with `includeAttached`, and multi-window
    `HandoffState`/`HandoffSession` live upgrade.
  - Add Step 4b tests to `tests/daemon_tests.cpp`.
  - **Done when:** Two windows stay attached to one `cortlandd` at the same
    time, receive live PTY output, agent states, tasks, and approvals in sync,
    can type from either window with last-active size ownership and clean TUI
    redraws, resolve approvals from either window with immediate clearing on the
    other, survive a `--takeover` upgrade with both windows still attached, and
    all 4b `daemon_tests` pass.
- **Step 4c: Multi-Window UX & Live Session Sync**
  - Add an attached-windows indicator driven by `window_list`, list sessions
    from `session_opened` in the Agents/Sessions view (decision 5), show the
    non-owner size badge from `session_size` (decision 3), and the attach
    prompt choosing between takeover and side-by-side (decision 2).
  - **Done when:** A pane or worker started in one attached window is listed in
    other attached windows without reconnecting and opens there on request,
    each window shows when another window is attached, and a second window
    asks whether to take over or attach alongside.

## Decisions (2026-12-03)

The user settled the open questions:

1. **Takeover asks first (4a).** Opening Cortland on a second device shows the
   *`[Take over here]` `[Cancel]`* prompt. Nothing moves without that click.
2. **A second window asks (4b).** Once side-by-side attach ships, a second
   window prompts to choose between **Attach alongside** and **Take over**;
   there is no silent default.
3. **The non-owner window clips (4b).** When another window owns a session's
   size, this window renders the PTY at the owner's size, clipped or scrolled,
   with a small size badge (from `session_size`). It does not reflow its local
   VT, so full-screen programs never look misaligned. Focusing or typing makes
   it the owner and the PTY resizes to it.
4. **Last explicit approval-mode change wins (4b),** as proposed in section 2.
   Attaching or reconnecting never changes the mode; every window is told of a
   change and who made it.
5. **Tabs opened elsewhere are listed, not opened (4b).** A session opened in
   Window A appears in Window B's Agents/Sessions view and opens as a tab only
   when the user opens it there.
6. **Closing a tab kills the session for every window (4b),** as proposed
   (it sends `Kill`). Closing a window only detaches that window.
