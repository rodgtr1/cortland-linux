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
