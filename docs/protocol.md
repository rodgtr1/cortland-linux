# Cortland control socket: wire protocol

This is the protocol spoken by the Cortland macOS app's control socket, taken
from the Swift source in `~/Repos/cortland` (commit `208dcc0`, Cortland 0.9.0).
The Linux server must implement it exactly as written here, so that these
clients keep working without changes:

- `cortland-ctl` (`Sources/cortland-ctl/main.swift`)
- `cortland-agent-status`, including its `edit-gate` subcommand (`Sources/cortland-agent-status/`)
- `cortland-telemetry` (`Sources/cortland-telemetry/main.swift`)
- the Pi extensions (`scripts/pi-cortland-status.ts`, the copy embedded in
  `AgentIntegrationInstaller.swift`, and `scripts/permission-gate.ts`)

All three helpers share one client implementation,
`Sources/CortlandIPCCore/CortlandIPCClient.swift`.

Conventions used here:

- **[mac]** marks behavior tied to macOS. The Linux port has to substitute
  something for it.
- **[ambiguous]** marks places where the code is unclear or looks wrong. These
  are called out rather than guessed at.
- **[app policy]** marks behavior the app decides internally, with no effect on
  the wire format. It is described only as far as a compatible server needs it.
- A *Character* is a Swift `String.count` unit, which is an extended grapheme
  cluster. Several length limits are counted in Characters, not bytes.

---

## Contents

1. [Transport](#1-transport)
2. [Request and response envelope](#2-request-and-response-envelope)
3. [Commands](#3-commands)
4. [Event stream (`events`)](#4-event-stream-events)
5. [Agent status model](#5-agent-status-model)
6. [Edit gate (approval desk) protocol](#6-edit-gate-approval-desk-protocol)
7. [Hook contract (Claude Code, Codex, Pi, agy, Grok)](#7-hook-contract-claude-code-codex-pi-agy-grok)
8. [Environment exported into panes](#8-environment-exported-into-panes)
9. [Pane ids and pane records](#9-pane-ids-and-pane-records)
10. [Pane text semantics (`pane_read`, `wait_output`)](#10-pane-text-semantics-pane_read-wait_output)
11. [Ambiguities and suspected bugs](#11-ambiguities-and-suspected-bugs)
12. [Minimum compatible server checklist](#12-minimum-compatible-server-checklist)
13. [Linux additions](#13-linux-additions)

---

## 1. Transport

### 1.1 Socket path

| Side | Rule |
|---|---|
| Server (`IPCServer.init`) | Always `$HOME/.config/cortland/cortland.sock`. The server never reads `CORTLAND_SOCKET_PATH` or `XDG_CONFIG_HOME`. |
| Clients (`defaultCortlandSocketPath()`) | `$CORTLAND_SOCKET_PATH` if it is set (an empty value still counts as set in the Swift helpers). Otherwise `~/.config/cortland/cortland.sock`, with `~` expanded from `HOME`. |
| Pi extension (TypeScript) | `$CORTLAND_SOCKET_PATH` if it is set and non-empty, else `join(os.homedir(), ".config", "cortland", "cortland.sock")`. |
| Exported into panes | `CORTLAND_SOCKET_PATH=$HOME/.config/cortland/cortland.sock` (see §8). |

**Linux:** listen on `$HOME/.config/cortland/cortland.sock`. Do not move it to
`$XDG_RUNTIME_DIR`. Clients are often started outside any pane, so they never sees `CORTLAND_SOCKET_PATH` and
falls back to the default path. If you want a runtime-dir socket as well, make
the `~/.config` path a working alias of it.

### 1.1a The sandbox socket (Linux)

Cortland for Linux also listens on `cortland-sandbox.sock`, next to the main
socket (same folder, same setup). Sandboxed panes (bwrap) get this socket
mounted at the main socket's path, so `CORTLAND_SOCKET_PATH` and every helper
work unchanged inside. The main socket is never reachable from inside: when
the sandbox socket can't be mounted, `/dev/null` covers the path instead.

Every request on the sandbox socket is **restricted**, whatever it claims:

| Rule | Detail |
|---|---|
| Caller | Found from `SO_PEERCRED`'s pid, walking up to a pane's root process. If no sandboxed pane is found, every action that touches a pane fails. |
| Driving (`pane_focus`, `pane_close`, `pane_send_text`, `pane_run`, `pane_send_key`, `pane_read`, `pane_rename`, `wait_output`, `agent_status`, `report_telemetry`, `reset_telemetry`, `task_accept`, `task_close`, `show_diff`) | Only its own pane, or a sandboxed pane whose workspace is the caller's or inside it and that is offline if the caller is and, if the caller is limited to listed hosts, limited to hosts the caller can reach too. Otherwise `"Not allowed from a sandboxed pane: ..."`. |
| Seeing (`pane_list`, `agent_list`, `status_summary`, `pane_current`, `wait_agent_status`, `pane_message`, `pane_sandbox_info`, `events`) | What it may drive, plus its lead (the pane it reports to, or its task's lead). Lists and event streams leave the rest out. |
| New panes (`pane_split`, `new_tab`, `task_spawn`) | Always sandboxed, offline if the caller is, and never able to reach a host a limited caller can't. `cwd` must be inside the caller's workspace; without one, the new pane opens in the source pane's directory if that is inside it, else the workspace. The new pane's workspace is the source pane's (for `new_tab`, the caller's), never one worked out from the directory, which is re-checked when the pane starts. `worktree` creates or reuses a worktree of the caller's own repository, only when that repository's git config is mounted read-only in the caller, and only at the path Cortland gives the branch (`<repo>.worktrees/<branch>`); a branch checked out anywhere else fails. That worktree is the new pane's workspace. |
| Worktrees | `worktree_list` only for its own repository, listed from its workspace root, and only when that repository's git config is mounted read-only in the caller; `worktree_remove` and `worktree_prune` always fail. |
| Diffs | `show_diff` needs a `pane_id` the caller may drive (an unscoped request is refused), and its `path` must be inside the caller's workspace, whether it asks for an approval or only opens the file. |
| Tasks | A sandboxed pane manages only tasks it leads; it never counts as the person. Tasks it neither leads nor works on don't exist for it (`task_note`, `task_status` say `No task ...`). |
| Web links (`open_url`) | Only where the caller's own network goes: none from an offline pane, and from one limited to listed hosts only links to those, by host and port. Fails when the caller's pane isn't found, as for a check running in a sandbox (§13.10). |
| Other | `focus_attention` fails. `show_diff` with empty `old` and `new` (open a file to read) works only for a file inside the caller's workspace. |

The same rule holds in the window: a split of a sandboxed pane, a sandboxed
tab opened from one, and a restored sandboxed pane all keep that pane's
workspace, whatever directory its program last reported (OSC 7). Without
bwrap a sandboxed pane doesn't start; a sandboxed worker exits with 127.

### 1.2 Socket file setup (server)

Done in this order at startup:

1. Create `~/.config/cortland/` if it is missing, then **force its mode to
   `0700`**. The mode is set even when the directory already existed.
2. If a file already exists at the socket path, `unlink` it. There is no check
   for whether another instance is still listening there. **[ambiguous]** A
   second app instance therefore takes the socket from the first one.
3. `socket(AF_UNIX, SOCK_STREAM, 0)` with `FD_CLOEXEC`.
4. If the path does not fit in `sun_path`, give up and run with no socket.
   **[mac]** `sun_path` is 104 bytes on macOS and 108 on Linux.
5. `bind`, then `chmod(path, 0600)`, then `listen(fd, 5)`.
6. On shutdown: `shutdown(fd, SHUT_RDWR)`, `close`, then `unlink` the path.

### 1.3 Accepting connections

For each accepted fd:

| Step | Detail |
|---|---|
| Peer check | Read the peer's credentials and compare the uid with `getuid()`. On a mismatch, or if the credentials can't be read, close the fd **with no response**. **[mac]** macOS uses `getsockopt(SOL_LOCAL, LOCAL_PEERCRED)` with `xucred`. On Linux use `SO_PEERCRED` (`struct ucred.uid`). |
| `FD_CLOEXEC` | Set on every client fd. Pane shells forked during a request must not inherit it. If one did, the client's wait for EOF could hang for the life of that pane. |
| SIGPIPE | **[mac]** macOS sets `SO_NOSIGPIPE` on the client fd. On Linux, use `MSG_NOSIGNAL` on every send or ignore `SIGPIPE` for the whole process. This is required: fire-and-forget clients close before the reply is written (§1.5). |
| Request read timeout | `SO_RCVTIMEO` of **10 s** while reading the request line. A read that times out is treated like EOF (§1.4). |
| Accept errors | Retry on `EINTR`. For any other error (`EMFILE`, for example), sleep 100 ms and retry. |

### 1.4 Framing: exactly one request per connection

- The client writes **one JSON object followed by `\n`** (UTF-8). It then
  either half-closes its write side (`shutdown(fd, SHUT_WR)`, used for
  request/response and fire-and-forget) or keeps the write side open (used for
  `events` streams). Both are legal for request/response.
- The server reads in 4096-byte chunks until it sees a chunk containing `\n`,
  or reaches EOF or an error, or reaches the size cap.
  - On EOF or error with **no** bytes read: close silently. No response.
  - On EOF or error with some bytes read: treat what arrived as the request.
    This covers a client that half-closes without a trailing newline.
- The whole buffer, which can include bytes after the newline if they arrived
  in the same chunk, is decoded as UTF-8 and trimmed of leading and trailing
  whitespace and newlines. **[ambiguous]** Anything after the first newline
  stays in the buffer and makes the JSON fail to parse. No current client
  sends it. A Linux server should parse only up to the first `\n`, which
  accepts everything the Swift server accepts.
- **Max request size: 16 MiB** (`16 * 1024 * 1024 = 16777216` bytes). The
  check happens per chunk (`while count < max`), so the buffer can go up to
  4095 bytes past the cap before the check trips. If no newline has arrived by
  then, the server:
  1. drains and discards the rest of the request until `\n`, EOF, or
     **10 s** (a fresh `SO_RCVTIMEO` before each read), then
  2. replies `{"ok":false,"error":"Request exceeds maximum size of 16777216 bytes"}`
     and closes.
- The server writes **one JSON object followed by `\n`**, then **closes** the
  connection. `events` is the only exception (§4).
- **Response write timeout:** the server switches the fd to non-blocking and
  writes with `poll(POLLOUT)` against a **10 s** deadline. A client that stops
  reading gets a truncated response, or none at all, and then the close.

### 1.5 Client read behavior (what the server must satisfy)

| Client call | Behavior | Used by |
|---|---|---|
| `send(cmd)` | Write the line, `SHUT_WR`, then read until the **first `\n`** or EOF, up to 16 MiB. Parse the bytes as one JSON object. A `nil` result means "Cortland is not responding". The client does not wait for EOF, because a forked pane shell may hold an inherited fd. | `cortland-ctl`, `cortland-agent-status edit-gate` |
| `sendFireAndForget(cmd)` | Write the line, `SHUT_WR`, `close`. **Never reads the reply.** | `cortland-agent-status <status>`, `cortland-telemetry` |
| `stream(cmd, onLine)` | Write the line and **keep the write side open**. Hand every `\n`-terminated line to the callback until EOF. | `cortland-ctl events` |
| `waitForLine(cmd, timeoutMS, match)` | Like `stream`, but returns on the first line the predicate accepts. Uses `SO_RCVTIMEO` for the deadline. **[linux]** The deadline covers connecting and writing the request too, so a server that has stopped accepting can't hold the client. | `cortland-ctl wait event`, MCP `cortland_wait_event`, `cortland-agent-status busy` when the prompt asks for proof (§7.4) |
| Pi `cortlandRequestDiff` | `socket.end(line)` (which half-closes), reads until the first `\n` or `end`, gives up after 600 s idle. | Pi edit gate |

Consequences for the server:

- Every response must be a single line. JSON escapes newlines, so the encoded
  object never contains a raw `\n`.
- Expect requests whose client has already gone away, which is the normal case
  for fire-and-forget. Read the request, act on it, and let the response write
  fail quietly with `EPIPE`.
- `waitForLine` and `stream` keep the write side open. If the server read EOF
  on an `events` connection, the subscriber is gone (§4.1).

### 1.6 Concurrency model (Swift reference)

Each connection is handled on a background thread. Commands are applied to UI
state on the main thread. The completion handler may run later, for
`show_diff` approvals, waits, worktree commands that shell out to git, and
`pane_run`'s 150 ms Enter delay. The response is then written off the main
thread. Any number of requests can be outstanding at once, for example many
blocked `wait_*` calls plus a parked `show_diff`. A Linux server must not
serialize connections behind a blocked one.

---

## 2. Request and response envelope

### 2.1 Request object

The request is decoded into a single struct (`IPCCommand`) **for every
action**. Every key below is optional except `action`. Unknown keys are
ignored. `null` counts as absent.

| Key | JSON type | Used by |
|---|---|---|
| `action` | string, **required** | all |
| `path` | string | `show_diff` |
| `old` | string | `show_diff` |
| `new` | string | `show_diff` |
| `cwd` | string | `new_tab`, `pane_split`, `worktree_*` |
| `pane_id` | string | most pane commands, `agent_status`, telemetry, `events` |
| `direction` | string | `pane_split` |
| `focus` | bool | `pane_split` |
| `command` | array of strings | `pane_split` |
| `text` | string | `pane_send_text`, `pane_run` |
| `key` | string | `pane_send_key` |
| `source` | string | `pane_read` |
| `lines` | integer | `pane_read` |
| `since` | string | `pane_read` |
| `status` | string | `agent_status`, `wait_agent_status` |
| `match` | string | `wait_output` |
| `timeout_ms` | integer | `wait_agent_status`, `wait_output` |
| `format` | string | `pane_read` |
| `worktree` | string | `pane_split`, `worktree_remove` |
| `sandbox` | bool | `pane_split`, `new_tab`, `task_spawn` (Linux only) |
| `sandbox_network` | bool | `pane_split`, `new_tab`, `task_spawn` (Linux only) |
| `sandbox_trust` | bool | `pane_split` (Linux only; cortlandd's queue) |
| `new_tab_title` | string | `pane_split` (Linux only; cortlandd's queue) |
| `close_tab` | bool | `pane_close` (Linux only; cortlandd) |
| `inherit_sandbox` | bool | `pane_split` (Linux only; cortlandd's queue) |
| `exec` | string | `new_tab` (Linux only) |
| `raise` | bool | `new_tab` (Linux only) |
| `force` | bool | `worktree_remove` |
| `url` | string | `open_url` (Linux only) |
| `type` | string | `events` |
| `backlog` | bool | `events` |
| `telemetry` | string (a JSON document *encoded as a string*) | `report_telemetry` |
| `log_path` | string | `report_telemetry`, `reset_telemetry` (Linux only) |
| `agent` | string | `report_telemetry`, `reset_telemetry` (Linux only) |
| `age_ms` | integer | `report_telemetry`, `reset_telemetry` (Linux only) |
| `protocol_version` | integer | `agent_status` |

**Type strictness.** Swift's `JSONDecoder` is strict. If *any* listed key has
the wrong JSON type, the whole request is rejected with
`"Invalid JSON command"`, even when the action doesn't use that key. Examples:
`"focus":"true"`, `"lines":"10"`, `"command":"ls"`, `"protocol_version":"2"`.
Bools must be JSON `true` or `false`, not `0` or `1`. **[ambiguous]** It is
unclear whether an integer key accepts a number with a fractional part such as
`10.0`; that depends on the Foundation version. The helpers always send plain
integers. Accept integers only, or accept integral floats, but reject
non-integral values. On Linux a `url` of the wrong type gets
`"Invalid arguments for command: open_url"` instead.

### 2.2 Response object (`IPCResponse`)

```json
{"ok": true}
{"ok": false, "error": "<message>"}
{"ok": true, "accepted": true}
{"ok": true, "result": { ... }}
```

| Key | Type | Presence |
|---|---|---|
| `ok` | bool | always |
| `error` | string | only when `ok` is false (in practice) |
| `accepted` | bool | only on a `show_diff` that went through approval |
| `result` | object (`IPCResult`) | only on commands that return data |

Keys whose value is nil are **omitted, not written as `null`**. This applies
throughout, including nested objects. If encoding ever fails, the server sends
`{"ok":false}`. Key order doesn't matter, because every client parses into a
dictionary. Swift's encoder escapes `/` as `\/`, and both forms are valid JSON.

`IPCResult` keys, each present only when set:

| Key | Type | Set by |
|---|---|---|
| `panes` | array of PaneInfo (§9.2) | `pane_list` |
| `pane` | PaneInfo | `pane_current`, `pane_split`, `pane_focus` |
| `agents` | array of AgentInfo (§3.10) | `agent_list` |
| `text` | string | `pane_read` (text formats), `worktree_prune` |
| `matched` | bool | `wait_agent_status`, `wait_output` |
| `commands` | array of CommandRecord (§3.18) | `pane_read` with `format:"json"` |
| `worktrees` | array of WorktreeInfo (§3.21) | `worktree_list` |
| `cursor` | string | `pane_read` with `source:"recent"` |
| `truncated` | bool, only ever `true` | `pane_read` with `source:"recent"` |

### 2.3 Errors that apply to every action

These come from the transport and parse stage, before any command runs. Each
one closes the connection right after the response.

| Condition | Response |
|---|---|
| Request over the size cap | `{"ok":false,"error":"Request exceeds maximum size of 16777216 bytes"}` |
| Empty after trimming, or not valid UTF-8 | `{"ok":false,"error":"Empty or invalid request"}` |
| JSON doesn't parse, `action` is missing, or a key has the wrong type | `{"ok":false,"error":"Invalid JSON command"}` |
| Action recognized but arguments fail validation | `{"ok":false,"error":"Invalid arguments for command: <action>"}` |
| Action not recognized | `{"ok":false,"error":"Unknown command: <action>"}` |
| App window/controller not attached yet | `{"ok":false,"error":"No delegate"}` |
| `events` when 64 subscribers are already connected | `{"ok":false,"error":"Too many event subscribers"}` |
| Peer uid differs from the server's | no response, connection closed |

### 2.4 Shared argument validators

| Name | Rule |
|---|---|
| **UUID** | Parsed with Swift `UUID(uuidString:)`: the canonical hyphenated 8-4-4-4-12 hex form, upper or lower case. Braces, missing hyphens, and anything else are rejected. The server always *emits* lowercase. |
| **validatedDirectory** | Must start with `/`. Symlinks are resolved and the path standardized (`.` and `..` removed). The result must exist and be a directory. The **resolved** path is the one used. |
| **validatedDiffPath** | Must start with `/`. Symlinks are resolved and the path standardized. The file **may be missing**, since a new-file write is allowed, but if it exists it must not be a directory. The resolved path is the one used. |
| **validatedExtensionFolder** | Must start with `/`. The path is standardized but **symlinks are not resolved**. It must exist and be a directory. |
| **branch name** | Non-empty, at most 255 Characters, does not start with `-`, and contains no scalar below `0x20`, no space, and no `0x7F`. Git enforces the rest when it runs. The worktree service adds more checks (§3.21). |
| **timeout** | `timeout_ms` defaults to `30000` and must be in `1...3600000`. Anything outside that range is invalid. |

---

## 3. Commands

The dispatch switch is in `IPCCommandType.parse` (`IPCServer.swift`) and the
handlers are in `AutomationCoordinator.swift`. **There are 28 request/response
actions, plus `events`.** Sections 3.1 to 3.28 follow the switch order.

Quick reference:

| # | action | Blocks? | Required fields | Success result |
|---|---|---|---|---|
| 1 | `ping` | no | none | `{"ok":true}` |
| 2 | `new_tab` | no | none | `{"ok":true}` |
| 3 | `show_diff` | **yes (human)** | `path`, `old`, `new` | `{"ok":true}` or `{"ok":true,"accepted":bool}` |
| 4–7 | `agent_ready` / `agent_busy` / `agent_done` / `agent_idle` | no | none | `{"ok":true}` |
| 8 | `agent_status` | no | `pane_id`, `status` | `{"ok":true}` |
| 9 | `pane_list` | no | none | `result.panes` |
| 10 | `agent_list` | no | none | `result.agents` |
| 11 | `pane_current` | no | none | `result.pane` |
| 12 | `pane_split` | yes, if `worktree` (git) | `pane_id`, `direction` | `result.pane` |
| 13 | `pane_focus` | no | `pane_id` | `result.pane` |
| 14 | `pane_close` | no | `pane_id` | `{"ok":true}` |
| 15 | `pane_send_text` | no | `pane_id`, `text` | `{"ok":true}` |
| 16 | `pane_run` | 150 ms | `pane_id`, `text` | `{"ok":true}` |
| 17 | `pane_send_key` | no | `pane_id`, `key` | `{"ok":true}` |
| 18 | `pane_read` | no | `pane_id` | `result.text` (plus `cursor`, `truncated`) or `result.commands` |
| 19 | `wait_agent_status` | **yes** | `pane_id`, `status` | `result.matched` |
| 20 | `wait_output` | **yes** | `pane_id`, `match` | `result.matched` |
| 21 | `worktree_list` | yes (git) | none | `result.worktrees` |
| 22 | `worktree_remove` | yes (git) | `worktree` | `{"ok":true}` |
| 23 | `worktree_prune` | yes (git) | none | `result.text` |
| 24 | `report_telemetry` | no | `pane_id`, `telemetry` | `{"ok":true}` |
| 25 | `reset_telemetry` | no | `pane_id` | `{"ok":true}` |
| — | `events` | stream | none | JSONL stream (§4) |

Pane lookup rules used below:

- "Pane not found" lookups search **every tab** for a pane with that id, of
  any type.
- "Terminal pane not found" lookups also require the pane to be a terminal.
  An editor or uncommitted-changes pane fails with this error too.

### 3.1 `ping`

Request: `{"action":"ping"}`. Response: `{"ok":true}`. No side effects.

Linux addition: the response carries the running build's id,
`{"ok":true,"result":{"build_id":"0.1.5-…"}}`. `cortland-ctl` asks for it
when a request comes back "Unknown command: <action>", and says the running
Cortland is older and needs a restart when the id isn't its own.
`cortland-ctl ping` prints `Cortland is running`.

### 3.2 `new_tab`

| Field | Type | Req | Default | Notes |
|---|---|---|---|---|
| `cwd` | string | no | none | Checked with validatedDirectory. **An invalid `cwd` does not cause an error.** It is dropped silently and the tab opens as if no `cwd` was given. |
| `exec` | string | no | none | Linux only. A command line for the tab's first pane, run through the login shell as `cortland -e` runs it. At most 32768 characters. |
| `raise` | bool | no | false | Linux only. Brings the window forward. Ignored on the sandbox socket. |

Linux: a second `cortland` launch doesn't start another instance while one
answers on the socket. It sends `new_tab` with `raise`, its `-d` as `cwd`
and its `-e` as `exec`, and exits; it starts as the instance only when
nothing answers within 3 seconds.

Side effect: opens a new terminal tab. What directory a tab with no `cwd`
starts in is an [app policy] matter. The terminal falls back to `$HOME` when
it has no initial directory.

Errors: `"Tab limit (20) reached; close a tab first"` (`Limits.maxTabs = 20`).

`cortland-ctl new-tab [dir]` always sends a `cwd`: either the argument with
`~` expanded, or the CLI's own current directory. MCP sends `args.cwd`, or the
MCP server's own current directory.

```json
{"action":"new_tab","cwd":"/home/u/proj"}
{"ok":true}
```

### 3.3 `show_diff`

This is both the edit-approval request and the "open a file" command.

| Field | Type | Req | Notes |
|---|---|---|---|
| `path` | string | **yes** | Checked with validatedDiffPath. Must be absolute; a relative path makes the whole request invalid. |
| `old` | string | **yes** | Current file body. May be `""`. |
| `new` | string | **yes** | Proposed body. May be `""`. |
| `pane_id` | string | no | If it doesn't parse as a UUID it is **ignored silently** (the request is treated as unscoped), not rejected. It scopes "approve & remember" grants and worktree auto-approve to that pane. It also sets the pane's state to `ready` while the request is parked. |
| `must_review` | bool | no | **[linux]** `true`: if Cortland closes while the request is parked, don't answer it for the person (below). Otherwise it changes nothing. Sent by Grok's edit gate in `ask` mode (§6.5). |

Behavior:

1. If `old == ""` and `new == ""`: **open the file** in the editor and reply
   `{"ok":true}` straight away. There is no `accepted` key. This is
   `cortland-ctl open-diff <file>`.
2. Otherwise run the approval policy ([app policy]; order is a path
   whose `..` follows a link, so that it leads to one place on disk and another
   with `..` collapsed in the text (**[linux]**: always asks, as `always_ask`
   does) > the proof folder of the pane the
   request really comes from, whatever `pane_id` says (**[linux]**, `CORTLAND_PROOF_DIR` in §8.1: always allowed, as
   Cortland assigned it, never as the request says) > `always_ask` > session "remember" grants > a sandboxed pane's workspace
   (**[linux]**, `[sandbox] auto_approve`) > worktree auto-approve >
   `auto_allow` globs > the approval mode). The mode is the last step:
   - `ask` asks. `bypass` allows any path.
   - `auto` and `review`, and `ask` raised to auto "for this session only",
     allow a path inside the pane's project and ask for any other
     (**[linux]**). The project is the root of the git checkout holding the
     pane's folder (a linked worktree's own root, not the main checkout), or
     the folder itself with no repository. The home folder, and any folder that
     holds it (`/`), never count as a project, even as a checkout: a pane there
     has none, so the edit asks. A queue item's worker and reviewer also have
     the item's evidence folder. In a sandboxed pane any path is allowed, since
     the sandbox decides what can be written. A request with no pane, or whose
     pane is gone, has no project, so it asks. Paths are compared with symlinks
     and `..` resolved.

   Then:
   - **Allowed silently:** emit the `diff` event `accepted` and reply
     `{"ok":true,"accepted":true}`.
   - **No window to review in** (the app is closing): the request fails open.
     Reply `accepted: true`, except for `always_ask` paths, which fail closed
     with `accepted: false`. Emit `accepted` or `rejected` to match.
   - **Otherwise park the request:** emit `diff` `pending` and add the request
     to the approval queue. If a `pane_id` was given, flip that pane to
     `ready` (§5.6). **The connection stays open with no reply** until a human
     decides. Then emit `accepted` or `rejected`, flip the pane back to
     `working`, and reply `{"ok":true,"accepted":true|false}`.
   - **Client hangs up while the request is parked:** withdraw the entry
     without answering it, emit `diff` `withdrawn`, and flip the pane back to
     `working`. See §6.3 for an important caveat about half-close.
   - **Window closes while requests are queued:** every entry is resolved.
     Normal paths get `accepted:true`. `always_ask` paths get `accepted:false`.
     **[linux]** A request with `must_review`, whatever its path, gets
     `{"ok":false,"error":…}` and the event `withdrawn`. When `cortlandd` stops
     or hands over to a new one, every waiting request's connection closes with
     no reply, with or without the field: a client must not read that as approval.

There is no server-side timeout. The client's timeout is the only bound
(600 s for the Claude hook and for Pi).

```json
{"action":"show_diff","path":"/home/u/proj/a.txt","old":"x\n","new":"y\n","pane_id":"0b6f3c1e-2d4a-4e8b-9f3a-5c7d1e2f3a4b"}
{"ok":true,"accepted":false}
```

### 3.4–3.7 `agent_ready`, `agent_busy`, `agent_done`, `agent_idle` (legacy)

No fields. These set the **active tab's** aggregate state (the tab badge) to
`ready`, `working`, `done`, or `idle`, with no pane involved. They do **not**
go through any pane's detector and do **not** emit an `agent_state` event.
For `ready` and `done`, macOS also bounces the Dock icon **[mac]**. The
response is always `{"ok":true}`. The `cortland-ctl agent-ready`, `agent-busy`,
`agent-done`, and `agent-idle` subcommands send these. Current hooks don't use
them.

### 3.8 `agent_status` (pane-addressed hook report)

| Field | Type | Req | Notes |
|---|---|---|---|
| `pane_id` | string | **yes** | Must be a UUID. |
| `status` | string | **yes** | Must be a token recognized by §5.2: trimmed, case-insensitive, and must map to a state. An unknown token makes the request invalid. |
| `protocol_version` | integer | no | Missing is treated as `0`. See §5.4. |
| `activity` | object | no | **[linux]** What the agent is doing, as a kind (§7.7). Only cortlandd reads it. |
| `activity_only` | bool | no | **[linux]** The status went by the terminal already: only `activity` counts. |

Behavior: if `protocol_version` is lower than 2, the pane is first flagged as
having a stale helper (§5.4), and the report is delivered anyway. The **raw
token** goes to that pane's detector, exactly as if it had arrived as OSC 666
(§5.3). Reply `{"ok":true}`.

Errors: `"Terminal pane not found"`.

Sent by `cortland-agent-status` as fire-and-forget, so the reply is never read:

```json
{"action":"agent_status","pane_id":"0b6f3c1e-2d4a-4e8b-9f3a-5c7d1e2f3a4b","status":"busy","protocol_version":2}
```

### 3.9 `pane_list`

No fields. Returns every pane in every tab, in tab order and then pane order,
**including editor and uncommitted-changes panes**.

```json
{"ok":true,"result":{"panes":[
  {"pane_id":"0b6f3c1e-2d4a-4e8b-9f3a-5c7d1e2f3a4b","tab_id":"7d2e4f60-1a3b-4c5d-8e9f-0a1b2c3d4e5f",
   "type":"terminal","cwd":"/home/u/proj","focused":true,"agent_status":"working","process_id":48213}
]}}
```

With no tabs the result is `{"ok":true,"result":{"panes":[]}}`.
`cortland-ctl pane list` prints the **entire response** (`ok` plus `result`),
pretty-printed with sorted keys. Scripts and the skill read
`result.pane(s)...`, so keep this envelope exactly as shown.

### 3.10 `agent_list`

No fields. Returns one row per pane whose agent state is **not `idle`**,
across all tabs.

AgentInfo:

| Key | Type | Notes |
|---|---|---|
| `pane_id` | string | lowercase UUID |
| `tab_id` | string | lowercase UUID |
| `tab` | string | The tab's title: directory and branch, or the user's rename. |
| `agent` | string, omitted if nil | Short form of the model from the pane's latest telemetry. To shorten: strip a leading `claude-`, strip a trailing `-\d{8}`, then turn each `(\d)-(\d)` into `$1.$2`. So `claude-opus-4-8` becomes `opus-4.8`. Nil until the pane has reported telemetry. |
| `state` | string | `working`, `ready`, or `done` |
| `since_s` | integer | `max(0, floor(now - agentStateChangedAt))` |
| `cost_usd` | number, omitted if nil | §3.24 cost rule |
| `worktree` | string, omitted if nil | The pane's git branch, but only when its directory is inside a *linked* worktree. |

```json
{"ok":true,"result":{"agents":[{"pane_id":"…","tab_id":"…","tab":"proj (main)","agent":"opus-4.8","state":"ready","since_s":42,"cost_usd":0.1834}]}}
```

`cortland-ctl agent-list` prints just `result.agents`.

### 3.11 `pane_current`

| Field | Type | Req | Notes |
|---|---|---|---|
| `pane_id` | string | no | If present it must be a UUID, otherwise the request is invalid. If absent, the server uses the active pane of the active tab. |

Reply `{"ok":true,"result":{"pane":PaneInfo}}`. Errors: `"Pane not found"`,
both for an unknown id and for "no active pane".

`cortland-ctl pane current` sends `$CORTLAND_PANE_ID` as `pane_id` whenever
that variable is set. So "current" means *the pane this shell runs in*, not
the focused pane. Without the variable, it means the focused pane.

### 3.12 `pane_split`

| Field | Type | Req | Default | Notes |
|---|---|---|---|---|
| `pane_id` | string | **yes** | none | UUID of the pane to split. It can be any pane type. |
| `direction` | string | **yes** | none | Case-sensitive. `"right"` or `"horizontal"` puts the new pane beside the old one. `"down"` or `"vertical"` puts it below. **The server has no default.** If the field is missing, the request is invalid. The CLI and MCP always send `"right"` unless told otherwise. |
| `cwd` | string | no | the source pane's directory | Checked with validatedDirectory. **If present and invalid, the request is invalid**, unlike `new_tab`. |
| `command` | array of strings | no | none (plain shell) | argv for the new pane. It must have 1 to 256 elements, each at most 32768 Characters. An empty array is invalid. |
| `focus` | bool | no | `true` | Whether to focus the new pane. |
| `worktree` | string | no | none | Branch name, checked with the branch rule. It overrides `cwd` (see below). |
| `sandbox` | bool | no | the source pane's, else `[sandbox] enabled` | Linux only, ignored on macOS. Runs the new pane inside bwrap: the system read-only, its repository or worktree read-write, an empty home with only shell startup files and agent state. A request from a sandboxed pane always gets a sandboxed pane. |
| `sandbox_network` | bool | no | `[sandbox] allow_network` | Linux only. `false` also cuts the sandboxed pane off from the network. A request from an offline sandboxed pane can't turn it back on, and `true` doesn't lift `[sandbox] allow_hosts`. |
| `sandbox_trust` | bool | no | `false` | Linux only; what the queue's runner sends for its workers (§13.9). Marks the new sandboxed pane's workspace trusted (`projects[<path>].hasTrustDialogAccepted`) in the sandbox's private copy of `~/.claude.json`, so Claude Code starts without its folder trust prompt. The real file is never changed. Ignored from a sandboxed pane or the sandbox socket. |
| `env` | array of strings | no | none | `"KEY=VALUE"` entries (each under 4096 characters) for the new pane's environment; Cortland's own variables (`CORTLAND_*`, `TERM_PROGRAM`) win over them. In a sandboxed pane they are kept inside but never in bwrap's own environment: they're passed as `bwrap --setenv`, after the allowlist's `--unsetenv`s. Ignored from a sandboxed pane or the sandbox socket, by the window and by cortlandd's headless splits alike. |
| `sandbox_ro` / `sandbox_rw` | array of strings | no | none | Linux only. Absolute paths mounted read-only / read-write in this pane's sandbox on top of `[sandbox] extra_ro` / `extra_rw`. Ignored from a sandboxed pane or the sandbox socket. |
| `inherit_sandbox` | bool | no | `true` | Linux only; cortlandd sends `false` for the queue's workers (§13.9). `false`: the new pane doesn't take on a sandboxed source pane's sandbox and workspace; it gets its own from `sandbox` and its directory, as any pane does. Ignored from a sandboxed pane or the sandbox socket, whose splits are always at least as confined. |
| `new_tab_title` | string | no | none | Linux only; what cortlandd sends for the queue's first worker (§13.9), never from the sandbox socket. With no `pane_id`, the new pane opens as the only pane of a new background tab with this title (at most 80 characters) rather than beside a pane; `cwd` is then required and is the repository for `worktree`. Fails with `"Tab limit (20) reached; close a tab first"` at the tab cap. |

Behavior:

- Without `worktree`: split the target pane right away. The new pane starts
  in `cwd`, or in the source pane's directory. That is the pane model's
  `currentDirectory`, falling back to the terminal's tracked directory, unless
  that is empty or `~`. If neither exists, the new pane starts in `$HOME`.
- With `worktree`, the server works off the main thread:
  1. The repository directory is the source pane's directory, else the
     request's `cwd`, else the app process's current directory. Linux: beside
     a sandboxed pane it is that pane's workspace root, never the folder its
     agent is in. The request fails if the pane's git config wasn't mounted
     read-only.
  2. Find the repo root. If there is none, fail with
     `"Not a git repository — worktree commands need a directory inside one"`.
  3. Look the branch up in `git worktree list --porcelain`. If a worktree
     already exists for it, reuse that path.
  4. Otherwise the path is `<parent of repo root>/<repo dir name>.worktrees/<branch with every "/" changed to "-">`.
     Create the parent directory. Run `git worktree add <path> <branch>` if
     `refs/heads/<branch>` exists, else `git worktree add -b <branch> <path>`.
  5. Copy the files that `.worktreeinclude` lists. A file is copied only if it
     is both included and gitignored ([app policy], best-effort).
     Linux: from or beside a sandboxed pane, git hooks don't run in step 4
     and symbolic links are not copied or followed in step 5; for a queue
     worktree (`worktree_repo`), hooks from a relative or in-checkout
     `core.hooksPath` don't run (`.git/hooks` and an absolute `core.hooksPath`
     outside the checkout still do, unless a hook there is a link into the
     checkout or its worktrees, or a sandbox could have made the repository),
     and step 5 never writes through a
     symbolic link in the checked-out branch.
     In both cases step 4 also runs no git filter but Git LFS's, git-crypt's
     and `cat`, and no hook defined in git config (for a queue worktree, one
     whose command is a single absolute path outside the checkout and its
     worktrees still runs). It fails, with no worktree or branch made, when a
     file on the branch uses another filter, when git would read config from
     a file an agent can write, or when git can't tell. A worktree that's
     there already is reused without these checks (step 3), and a worktree
     beside an unsandboxed pane is made as git normally does, but for the
     hooks an agent can change where a sandboxed one works or has worked.
  6. Split with `cwd` set to the worktree path.
- `command` launch (§8.2): the new pane runs
  `$SHELL -i -c '<workerLaunchScript>' -<shellname> <argv...>`, where
  `workerLaunchScript` is
  `[ -n "$CORTLAND_SHIM_DIR" ] && PATH="$CORTLAND_SHIM_DIR:$PATH"; exec "$@"`.
  The argv is passed as positional parameters and is never re-parsed by a
  shell. When the program's basename is `claude` or `codex`, approval flags
  are injected into argv first (§8.3). When the worker exits, the pane's agent
  state becomes `done`; it does not reset to `idle` (§5.5).

Reply: `{"ok":true,"result":{"pane":PaneInfo}}` for the **new** pane. Its
`focused` is true when `focus` was true and the tab is active.

Errors:

| Message | When |
|---|---|
| `"Pane not found"` | The target pane doesn't exist, either when the request arrives or when it is looked up again after the worktree step. |
| `"Unable to split pane (the tab may be at its pane limit)"` | The tab already has 16 panes (`Limits.maxPanesPerTab = 16`; Linux: `PaneLayout::kMaxPanes`), or the split failed internally. |
| `"Window closed before split completed"` | The window closed during the worktree step. |
| `"Not a git repository — worktree commands need a directory inside one"` | Worktree step (the dash is U+2014). |
| `"git worktree failed: <git stderr, trimmed, or 'git worktree add failed'>"` | Worktree step. The service's own branch check (§3.21) also reports through this message, as `invalid branch name: <b>`. |
| `"git worktree failed: <files> use the git filter \"<name>\", which Cortland doesn't run on a branch an agent can write. Run it in a terminal."` | Linux: worktree step, from or beside a sandboxed pane or for a queue worktree. At most five files are named. |
| `"git worktree failed: git would read config from <file>, which an agent can write, so Cortland doesn't run it. Run it in a terminal."` | Linux: the same. |
| `"Worktree operation failed: <description>"` | Any other worktree error. |

CLI: `cortland-ctl pane split <pane-id> [--direction right|down] [--cwd dir] [--worktree branch] [--no-focus] [--exec argv...]`.
It always sends `"direction":"right"` and `"focus":true` unless overridden.
`--exec` takes every argument after it.

```json
{"action":"pane_split","pane_id":"0b6f3c1e-…","direction":"right","focus":false,"worktree":"feat/x","command":["claude","-p","review tests"]}
{"ok":true,"result":{"pane":{"pane_id":"5e1c…","tab_id":"7d2e…","type":"terminal","cwd":"/home/u/proj.worktrees/feat-x","focused":false,"agent_status":"idle","process_id":48990}}}
```

### 3.12b `pane_proof_dir` (Linux)

No fields. Replies `{"ok":true,"result":{"path":<folder>}}` with the proof
folder Cortland gave the pane the request's process runs in (§8.1), or the
error `"This process's pane has no proof folder"`. Any `pane_id` is ignored.
`cortland-ctl proof-dir` prints the path, and fails if the folder is gone or
has been replaced by a link. The `codex` wrapper and shims let Codex write in
`$CORTLAND_PROOF_DIR` only when it is that path.

### 3.12a `pane_sandbox_info` (Linux)

| Field | Type | Required | Default | Meaning |
|---|---|---|---|---|
| `pane_id` | string | no | the caller's pane on the sandbox socket, else the focused pane | |

Result: `{pane_id, sandboxed}`, and for a sandboxed pane `network` (bool),
`network_mode` (`open`, `listed` or `offline`),
`allow_hosts` (the only hosts it can reach; absent when it isn't limited),
`refused_hosts` (those its sandbox refused, the latest first, at most 50; absent
when none): `[{host, port, count, config_line, config_table}]`, the last two the
`allow_hosts` line that would allow it and the table of `config.toml` it goes in,
or `note` instead, saying why no line would; `refused_dropped` (refusals of hosts
no longer listed; absent when 0),
`root` (the workspace mounted read-write, absent when none is), and `mounts`:
`[{path, mode, source?}]`, mode `rw`, `ro` or `tmpfs`, in mount order (a
later entry is mounted over an earlier one). `cortland-ctl pane sandbox-info
[pane]`.

### 3.13 `pane_focus`

`pane_id` (UUID) is required. The server makes that pane the active pane
**within its own tab**. **[ambiguous]** The code doesn't appear to switch the
window's active tab. The MCP description says "Bring a pane to the
foreground". Reply `{"ok":true,"result":{"pane":PaneInfo}}`.
Error: `"Pane not found"`.

### 3.14 `pane_close`

`pane_id` (UUID) is required.

Errors, checked in this order:

1. `"Pane has unsaved changes; save or close it in Cortland first"`, for an
   editor pane with unsaved edits.
2. `"Pane not found or cannot close the last pane"`, for an unknown id, or
   when this is the only pane in its tab, unless `close_tab` (bool, Linux)
   is set: cortlandd sends it to close a task or queue worker alone in its
   tab, which closes with it. It's ignored from the sandbox socket.

On success the pane closes and its process is killed. Every `wait_*` request
waiting on that pane fails (§3.19). Reply `{"ok":true}`.

### 3.15 `pane_send_text`

| Field | Type | Req | Notes |
|---|---|---|---|
| `pane_id` | string | **yes** | UUID |
| `text` | string | **yes** | At most 1,000,000 Characters. An empty string is allowed by the server. The MCP client rejects an empty string itself. |

The UTF-8 bytes of `text` are written to the pane's pty **as-is**: no newline
is added and no bracketed-paste wrapper is applied. Reply `{"ok":true}`.

**Linux:** when an agent is running in the pane, `<cortland` and `</cortland`
(any case) in `text` have their `<` changed to `‹`, so that the text doesn't
read as a message from Cortland (§13.2). Nothing else in it changes, and any
other program gets it untouched. This guards against mistakes and simple
injection; it isn't a security boundary: a tag split over two requests isn't
caught, nor is plain text.

Error: `"Terminal pane not found"`.

The CLI sends everything after the pane id joined with single spaces.

### 3.16 `pane_run`

The fields are the same as `pane_send_text`, and so is the change to `text`
when an agent is running in the pane. Behavior:

1. Write `text` to the pty as a paste: wrapped in `ESC[200~` … `ESC[201~`
   when the program has turned on bracketed paste (DECSET 2004), as a
   clipboard paste would be. Codex reads fast unbracketed keystrokes as a
   paste whose end it can't see, and turns the Enter after them into a
   newline in its composer instead of sending.
2. **After 150 ms**, write `"\r"` (the `enter` key) as a separate write. TUIs
   such as Claude Code and Codex treat a burst of input as a paste and would
   swallow a carriage return inside it.
3. Reply `{"ok":true}`. The reply comes **after** the Enter is written.

Error: `"Terminal pane not found"`. MCP `cortland_pane_run` maps its `command`
argument onto `text`.

### 3.17 `pane_send_key`

`pane_id` (UUID) and `key` (non-empty string) are required. The key name is
matched **case-insensitively** after lowercasing:

| `key` | Bytes written |
|---|---|
| `enter`, `return` | `\r` (0x0D) |
| `tab` | `\t` (0x09) |
| `escape`, `esc` | `\x1b` |
| `backspace` | `\x7f` |
| `ctrl-c`, `control-c` | `\x03` |
| `ctrl-d`, `control-d` | `\x04` |
| `up` / `down` / `right` / `left` | `\x1bOA` / `\x1bOB` / `\x1bOC` / `\x1bOD` while application cursor-key mode (DECCKM, `?1`) is on; otherwise `\x1b[A` / `\x1b[B` / `\x1b[C` / `\x1b[D` |

Errors: `"Terminal pane not found"`, and `"Unsupported key: <key as sent>"`.
Reply `{"ok":true}`.

### 3.18 `pane_read`

| Field | Type | Req | Default | Valid |
|---|---|---|---|---|
| `pane_id` | string | **yes** | none | UUID |
| `source` | string | no | `"visible"` | `"visible"` or `"recent"`, case-sensitive |
| `format` | string | no | `"text"` | `"text"` or `"json"` |
| `lines` | integer | no | no limit | `1...10000` |
| `since` | string | no | none | at most 128 Characters |

Any value outside these sets makes the request invalid. Error for a missing
or non-terminal pane: `"Terminal pane not found"`.

A pane whose program has ended can still be read, by id or name (not by its
tab's title), while it's on screen or cortlandd keeps its session. cortlandd
asks each window in turn with `exited: true`, which a window answers only for a
pane of its own that has ended, and only if the caller may drive it.

Which branch runs, in priority order:

1. **`format:"json"`** (whatever `source` is; `since` is ignored): returns the
   last `lines` finished shell commands, or all of them, oldest first. The
   server keeps at most 100.
   ```json
   {"ok":true,"result":{"commands":[{"command":"swift build","exit_code":0,"duration":4.91,"output":"Build complete!"}]}}
   ```
   CommandRecord: `command` (string; `""` if the shell sent no command line),
   `exit_code` (int), `duration` (seconds as a number, omitted if unknown),
   and `output` (string, with ANSI and OSC removed and surrounding whitespace
   trimmed). See §10.4 for how records are captured.
2. **`source:"recent"`**: a transcript of the scrollback plus a cursor.
   ```json
   {"ok":true,"result":{"text":"…","cursor":"48213:91234"}}
   {"ok":true,"result":{"text":"…","cursor":"48213:91234","truncated":true}}
   ```
   `truncated` appears only when it is `true`. The full semantics are in §10.2.
3. **otherwise (`visible`)**: the screen text. `since` is ignored and no
   cursor is returned. See §10.1.
   ```json
   {"ok":true,"result":{"text":"$ make\n…"}}
   ```

CLI output: the text goes to stdout. `truncated: cursor was stale or evicted; text is a full re-read`
and `cursor: <cursor>` go to stderr. With `--json`, the CLI prints
`result.commands`. MCP appends `[cursor: X]` to the text, or
`[cursor: X — truncated: prior cursor was stale, this is a full re-read]`.

### 3.19 `wait_agent_status`

| Field | Type | Req | Default | Notes |
|---|---|---|---|---|
| `pane_id` | string | **yes** | none | UUID |
| `status` | string | **yes** | none | **A pane state, not a hook token.** It must be exactly `idle`, `working`, `ready`, or `done` (case-sensitive). `busy` is **invalid** here. |
| `timeout_ms` | integer | no | 30000 | `1...3600000` |

Behavior:

- If the pane doesn't exist: reply `{"ok":false,"error":"Pane not found"}`.
- If the pane is already in `status`: reply `{"ok":true,"result":{"matched":true}}`
  immediately.
- Otherwise wait for a state *change* on that pane that lands on `status`:
  - It does: `{"ok":true,"result":{"matched":true}}`.
  - The deadline passes: `{"ok":true,"result":{"matched":false}}`. **A
    timeout is still `ok:true`.**
  - The pane closes: `{"ok":false,"error":"Pane closed while waiting"}`.
- The server does not watch for the client disconnecting during a wait. The
  wait runs until it resolves and the reply goes to a dead socket.

`cortland-ctl wait agent-status <pane> <state> [--timeout ms]` exits 1 when
`matched` is false. The CLI always sends `timeout_ms` (30000 by default).

### 3.20 `wait_output`

| Field | Type | Req | Default | Notes |
|---|---|---|---|---|
| `pane_id` | string | **yes** | none | UUID, terminal pane |
| `match` | string | **yes** | none | Non-empty, at most 16384 Characters. Plain substring, case-sensitive. |
| `timeout_ms` | integer | no | 30000 | `1...3600000` |

The replies are the same as for `wait_agent_status`. The missing-pane error is
`"Terminal pane not found"`. See §10.3 for the matching rules. **The match is
satisfied immediately if `match` is already present in the retained output or
on the visible screen.** It does not mean "new output only".

### 3.21 `worktree_list`

| Field | Type | Req | Notes |
|---|---|---|---|
| `cwd` | string | no | If present it must pass validatedDirectory, otherwise the request is invalid. |

The directory is `cwd`, else the active pane's directory, else the app's
current directory. (Linux: for a sandboxed active pane it is the pane's
workspace root, and the request fails if its git config wasn't mounted
read-only. The same goes for `worktree_remove` and `worktree_prune`.) The server finds the repo root (no repo gives the
"Not a git repository — …" error), runs `git worktree list --porcelain`, and
parses it. If git fails, the result is an empty list.

WorktreeInfo:

| Key | Type | Notes |
|---|---|---|
| `path` | string | |
| `branch` | string, omitted if nil | The `refs/heads/` prefix is stripped. |
| `head` | string, omitted if nil | Commit SHA. |
| `detached` | bool | |
| `locked` | bool | `locked` or `locked <reason>` |
| `bare` | bool | |

```json
{"ok":true,"result":{"worktrees":[{"path":"/home/u/proj","branch":"main","head":"4cfa848…","detached":false,"locked":false,"bare":false}]}}
```

The worktree service checks branch names itself as well. These checks apply
to `pane_split --worktree` and `worktree_remove` through that message: no
leading or trailing `/`, no `//`, no `..`, and none of `~ ^ : ? * [ \`.

### 3.22 `worktree_remove`

| Field | Type | Req | Default |
|---|---|---|---|
| `worktree` | string (branch) | **yes** | none |
| `cwd` | string | no | as in `worktree_list` |
| `force` | bool | no | `false` |

The server finds the worktree path registered for the branch and runs
`git worktree remove [--force] <path>`. Reply `{"ok":true}`.

Errors: `"No worktree registered for branch '<b>'"`, the not-a-repo message,
and `"git worktree failed: <stderr or 'git worktree remove failed'>"`.
MCP maps its `branch` argument onto `worktree`.

### 3.23 `worktree_prune`

Takes an optional `cwd`. Runs `git worktree prune -v` and replies with its
stdout, trimmed:
`{"ok":true,"result":{"text":"Removing worktrees/x: gitdir file points to non-existent location"}}`.
**`text` is present even when it is empty (`""`).** Errors are as for
`worktree_remove`.

### 3.24 `report_telemetry`

| Field | Type | Req | Notes |
|---|---|---|---|
| `pane_id` | string | **yes** | UUID. **The pane does not have to exist**, because it may still be starting up. |
| `telemetry` | string | **yes** | A **JSON document encoded as a string**, containing a `TranscriptUsage` object. If it doesn't decode, the request is invalid. |
| `log_path` | string | no | Linux only. The transcript the usage came from: the agent session the pane is in. |
| `agent` | string | no | Linux only. `claude`, `codex`, `agy` or `grok`: whose transcript `log_path` is. |
| `age_ms` | integer | no | Linux only. How long ago the hook behind the report ran, for one sent late (Grok's, §7.6); 0 without it, at most 60000. A report older than the pane's latest report or reset gets `{"ok":true}` and changes nothing. One from before the pane's shell command finished keeps its usage and not its `log_path`. |

`TranscriptUsage` uses Swift's default Codable form with **camelCase keys**.
The `Int` keys are **required** when decoding, and the optional keys are
omitted when nil:

| Key | Type | Req |
|---|---|---|
| `model` | string | no |
| `inputTokens` | int | **yes** |
| `outputTokens` | int | **yes** |
| `cacheReadTokens` | int | **yes** |
| `cacheCreation5mTokens` | int | **yes** |
| `cacheCreation1hTokens` | int | **yes** |
| `assistantResponses` | int | **yes** |
| `userPrompts` | int | **yes** |
| `reportedCostUSD` | number | no |
| `contextTokens` | int | **yes** |
| `reportedContextWindow` | int | no |

Side effects: the server stores this as the pane's latest usage and drops
stored usage for panes that no longer exist (the reporting pane is always
kept). It refreshes the owning tab's dashboard numbers and emits a `telemetry`
event (§4.3). Reply `{"ok":true}`. The sender (`cortland-telemetry`) is
fire-and-forget.

Cost rule (`estimatedCostUSD`): if `reportedCostUSD` is present, use it.
Otherwise find a rate for `model`: an exact key match, or else the **longest
key that is a prefix of the model id**, with ties broken by the larger key.
No rate means the cost is nil. With a rate, the cost is
`in*inR + out*outR + cacheRead*0.1*inR + c5m*1.25*inR + c1h*2.0*inR`, where
`R = $/MTok ÷ 1e6`. The default rates are below. `config.toml [telemetry]`
values are layered on top ([app policy]).

| Model key | Input $/MTok | Output $/MTok |
|---|---|---|
| `claude-opus-4-8` | 5 | 25 |
| `claude-opus-4-7` | 5 | 25 |
| `claude-opus-4-6` | 5 | 25 |
| `claude-sonnet-4-6` | 3 | 15 |
| `claude-haiku-4-5` | 1 | 5 |
| `claude-fable-5` | 10 | 50 |

```json
{"action":"report_telemetry","pane_id":"0b6f3c1e-…","telemetry":"{\"model\":\"claude-opus-4-8\",\"inputTokens\":1200,\"outputTokens\":800,\"cacheReadTokens\":50000,\"cacheCreation5mTokens\":3000,\"cacheCreation1hTokens\":0,\"assistantResponses\":4,\"userPrompts\":2,\"contextTokens\":54200}"}
```

### 3.25 `reset_telemetry`

`pane_id` (UUID) is required. The server clears the pane's stored usage,
refreshes the tab, and emits a `telemetry` event with zero usage: no `model`,
`input_tokens` 0, `output_tokens` 0, `turns` 0, and no `cost_usd`. Reply
`{"ok":true}`.

**Session titles (Linux only).** Either request may carry `log_path` and
`agent` (§3.24). When `agent` names a known agent and `log_path` is a `.jsonl`
under that user's `~/.claude/projects`, `~/.codex/sessions`,
`~/.gemini/antigravity-cli` or `~/.pi/agent/sessions`, or an `updates.jsonl` under
`~/.grok/sessions` (symlinks resolved), or in the folder a sandboxed pane has in
place of agy's or Grok's (§7.6), the server records it as the
pane's current session and, in the background, reads the agent's own title
for it (Claude's `ai-title`, agy's summary, a Pi session's name, Grok's title) for the
Agents panel, cut to 60 characters. A session with none yet is read again at
its next report, and a Grok session at each, as Grok rewrites its title over the
first turns; until then the panel shows the tab's title. The panel never
shows a prompt as the title.
A `reset_telemetry` without a usable `log_path`, a pane's shell command
finishing, and the pane closing all end the pane's session, and its title
with it. Anything else in these fields is ignored, never an error. Servers
that don't know the fields ignore them.

---

## 4. Event stream (`events`)

### 4.1 Subscribing

Request, sent as one line with **the write side left open**:

| Field | Type | Default | Meaning |
|---|---|---|---|
| `pane_id` | string | none | Deliver only events whose `pane_id` equals this value **lowercased**. An empty string counts as absent. The value isn't checked as a UUID. |
| `type` | string | none | Deliver only events of this `type`. The value is truncated to 64 Characters, and an empty string counts as absent. |
| `backlog` | bool | `true` | Whether to replay the current per-pane `agent_state` events on connect. |

```json
{"action":"events","pane_id":"0b6f3c1e-…","type":"agent_state","backlog":false}
```

There is **no `{"ok":…}` reply** on success. The server:

1. Checks the subscriber cap (**64**). If it is reached, the server replies
   `{"ok":false,"error":"Too many event subscribers"}` and closes.
2. Clears the 10 s receive timeout on the fd, so it can stay idle forever.
3. Makes the fd non-blocking. Then, as one atomic step with respect to live
   events: registers the subscriber, writes the **`hello`** line, and writes
   the backlog if `backlog` is true. The backlog is the latest `agent_state`
   event for every pane ever seen, **sorted by `pane_id`**, passed through the
   filter. A live event never arrives before or in the middle of the backlog.
4. Streams matching events as one JSON object plus `\n` each.
5. Reads from the socket and throws the bytes away. **EOF or a read error
   ends the subscription** and the server closes the fd. A client that
   half-closes its write side is therefore unsubscribed right away. The
   clients don't half-close here.
6. A slow subscriber is dropped: the socket is `shutdown(SHUT_RDWR)` if a
   zero-timeout `poll(POLLOUT)` says it isn't writable, or if any write fails
   or is partial. The client then sees EOF.

Filter rules:

- `hello` is **always** delivered, whatever the filter.
- A `pane_id` filter excludes every event that has no `pane_id`. That means
  **`diff` events never reach a pane-filtered subscriber.**
- A filter that matches nothing (an unknown type or unknown pane) produces
  only the `hello` line.

Clients:

- `cortland-ctl events [--follow] [--pane id] [--type t]` copies every line
  to stdout. `--follow` is accepted and does nothing.
- `cortland-ctl wait event [--pane id] [--type t] [--timeout ms]` and MCP
  `cortland_wait_event` both send `backlog:false`, skip `hello`, and return
  the first event after it. On timeout the CLI exits 1. The default timeout is
  30000 ms.

### 4.2 Event object (`CortlandEvent`)

Each event is a flat object. Keys that don't apply to the event's type are
omitted.

| Key | Type | Events |
|---|---|---|
| `type` | string | all |
| `at` | string | all. ISO 8601 in UTC with milliseconds, e.g. `2026-11-24T15:04:05.123Z` (`ISO8601DateFormatter` with `.withInternetDateTime, .withFractionalSeconds`). |
| `pane_id` | string | `agent_state`, `command`, `telemetry` |
| `root`, `repo`, `needs` | string, string, object | `queue` (Linux addition, §4.3) |
| `tab_id` | string | `agent_state`, `command`, and `telemetry` (omitted if the pane isn't in a tab) |
| `state` | string | `agent_state` |
| `command` | string | `command` (omitted if no record exists) |
| `exit_code` | int | `command` |
| `duration` | number | `command` (seconds, omitted if unknown) |
| `path` | string | `diff` |
| `decision` | string | `diff` |
| `id` | int | `diff` (Linux addition, §13.4; omitted for edits allowed without parking) |
| `approval_pane_id` | string | `diff` (Linux addition, §13.4; omitted when unscoped — not `pane_id`, so pane-filtered subscribers still do not receive `diff` events) |
| `model` | string | `telemetry` (omitted if nil) |
| `input_tokens` | int | `telemetry` |
| `output_tokens` | int | `telemetry` |
| `cost_usd` | number | `telemetry` (omitted if no rate) |
| `turns` | int | `telemetry` |

### 4.3 Event types

| `type` | When emitted | Fields | Notes |
|---|---|---|---|
| `hello` | Once, first, on subscribe. | `type`, `at` | |
| `agent_state` | A pane's detector changes state (§5). The legacy `agent_*` verbs never emit it. | `pane_id`, `tab_id`, `state` (`idle`, `working`, `ready`, or `done`), `at` | `at` is **the time the state changed**, not the time of sending. The server records this event per pane **even with no subscribers**, so the backlog is available. Backlog events keep their original `at`. The event isn't emitted for a pane that isn't in any tab. |
| `command` | A shell command finishes (OSC 133 `D`). | `pane_id`, `tab_id`, `command`, `exit_code`, `duration`, `at` | Emitted only when there are subscribers. `command` comes from the pane's newest command record (§11, item 6). **[linux]** The window sees the command finish and passes the event to `cortlandd` (`ipc_event`, docs/cortlandd.md), so a session no window shows emits none. |
| `diff` | A `show_diff` approval moves to a new stage. | `path`, `decision` (`pending`, `accepted`, `rejected`, or `withdrawn`), `at` (Linux also adds `id` when parked and `approval_pane_id` when scoped; §13.4) | No `pane_id`. Emitted only when there are subscribers. Files opened with `old`/`new` both empty emit nothing. |
| `telemetry` | `report_telemetry` or `reset_telemetry` arrives. | `pane_id`, `tab_id`, `model`, `input_tokens` (= `inputTokens + cacheCreation5mTokens + cacheCreation1hTokens + cacheReadTokens`), `output_tokens`, `cost_usd`, `turns` (= `userPrompts`), `at` | Emitted only when there are subscribers. |
| `queue` | Linux addition (`cortlandd`, §13.9): a repository's queue changed, at the same moments attached windows get the `queue` state event. | `root` (the repository root, absolute), `repo` (its folder name), `needs` (only when an item or stack just came to need you: the same object as the state event's `needs`, §13.9), `at` (seconds, `Z`) | No `pane_id`, so a pane-filtered subscriber never gets it. Emitted only when there are subscribers; never in the backlog. The state event's `renamed` isn't included. cortland-api forwards it on `GET /v1/events` unchanged (`?type=queue` filters to it). |

Examples:

```json
{"type":"hello","at":"2026-11-24T15:04:05.123Z"}
{"type":"agent_state","pane_id":"0b6f3c1e-…","tab_id":"7d2e4f60-…","state":"ready","at":"2026-11-24T15:04:01.020Z"}
{"type":"command","pane_id":"0b6f3c1e-…","tab_id":"7d2e4f60-…","command":"swift build","exit_code":0,"duration":4.9,"at":"…"}
{"type":"diff","path":"/home/u/proj/a.txt","decision":"pending","at":"…"}
{"type":"telemetry","pane_id":"…","tab_id":"…","model":"claude-opus-4-8","input_tokens":54200,"output_tokens":800,"cost_usd":0.0485,"turns":2,"at":"…"}
{"type":"queue","root":"/home/u/src/app","repo":"app","at":"2026-12-11T20:41:07Z"}
{"type":"queue","root":"/home/u/src/app","repo":"app","needs":{"id":"q1a2b","title":"Parser","state":"blocked","kind":"question","reason":"Which file holds the grammar?","repo":"app","pane":"0b6f3c1e-…"},"at":"…"}
```

---

## 5. Agent status model

### 5.1 States

A pane has exactly one of four states. These raw strings appear in the wire
format as `agent_status`, `state`, and the `wait_agent_status` target.

| State | Meaning | UI label |
|---|---|---|
| `idle` | No agent activity. | none |
| `working` | The agent is processing. | Working |
| `ready` | Waiting on the user (a permission prompt or question). | Needs input |
| `done` | The last run finished. | Done |

`gated` is a **report token, not a state**. It maps to `working` and also
starts the escalation watch (§5.5).

### 5.2 Report tokens

Tokens are matched after trimming whitespace and lowercasing. Two parsers
must agree:

- `AgentStatusReport.status(fromArgument:)`, used by the helper's command-line
  argument
- `AgentStateDetector.state(fromStatus:)`, used by the server

| Tokens | Helper status sent | State |
|---|---|---|
| `busy`, `working`, `running` | `busy` | `working` |
| `ready`, `prompt`, `waiting`, `needs-user`, `needs_user` | `ready` | `ready` |
| `done`, `finished`, `complete` | `done` | `done` |
| `idle`, `clear`, `reset` | `idle` | `idle` |
| `gated` | `gated` | `working`, plus the escalation watch |

The helper always puts the *canonical* token (`busy`, `ready`, `done`, `idle`,
or `gated`) on the wire. The server accepts every alias.

### 5.3 Two transports, one destination

Both transports deliver the raw token to the same handler, the pane's
`AgentStateDetector.handleStatusToken`. Both make the pane
**hook-authoritative** (§5.5).

**(a) OSC 666, in band.** The hook writes the sequence to its controlling
terminal (`/dev/tty`). The bytes go through the pane's pty and appear in its
output stream.

```
ESC ] 6 6 6 ; v t e . e x t . c o r t l a n d . a g e n t = <token> ( ESC \  |  BEL )
"\x1b]666;vte.ext.cortland.agent=busy\x1b\\"
```

- The termprop is exactly `vte.ext.cortland.agent`.
- Parser regex: `\x1b\]666;vte\.ext\.cortland\.agent=([A-Za-z_-]+)(?:\x1b\\|\x07)`.
  The token may contain only ASCII letters, `_`, and `-`.
- The helpers always end the sequence with ST (`ESC \`). The parser also
  accepts BEL.
- The server scans the **raw output bytes** for this sequence, separately
  from the terminal emulator. The emulator should ignore the OSC. The scanner
  buffers a sequence split across reads, keeping only an unterminated trailing
  `ESC ]…` partial, capped at 64,000 bytes.
- A matched sequence whose token is unknown is ignored. It still stops the
  text heuristics from running on that chunk, but it does not make the pane
  hook-authoritative.
- **[ambiguous] / Linux note:** `docs/engine-checklist.md` reports OSC 666
  arriving as `666;state=busy;agent=pi`. Cortland's hooks never emit that
  form. Every emitter (`cortland-agent-status`, both Pi extensions, and
  `permission-gate.ts`) writes `666;vte.ext.cortland.agent=<token>`. Recheck
  the prototype's test payload and use the form shown above.

**(b) Socket, out of band.** `{"action":"agent_status","pane_id":…,"status":…,"protocol_version":2}`
(§3.8). This route exists because **Claude Code spawns its hooks without a
controlling terminal**: `open("/dev/tty")` fails with `ENXIO`. That is the
same on Linux.

**Helper transport order** (`cortland-agent-status <status>`):

1. Try the tty: `FileHandle(forWritingAtPath: "/dev/tty")`. If the open and
   the write both succeed, stop. The socket is **not** used.
2. Otherwise, if `$CORTLAND_PANE_ID` is non-empty, send the socket report
   fire-and-forget.
3. Every failure exits 0 silently.

**Pane identity.** Neither transport uses a pid or tty lookup on the server.

- OSC 666 is attributed to whichever pane's pty carried the bytes.
- The socket report is attributed to `$CORTLAND_PANE_ID`, which the hook
  inherits from the pane's environment.

A hook running outside any Cortland pane, with no tty and no env var, reports
nothing.

**An agent inside another agent. [linux]** An agent that another one runs in
the same pane (`agy -p …` in a shell call of Claude's) inherits the pane's id,
but only the pane's **outermost** agent speaks for the pane. For a nested one
`cortland-agent-status <status>` and `cortland-telemetry` read their stdin,
send nothing by either transport, and exit 0. Its edits still take the edit
gate (§6). The server can't tell, so the helpers do, from `/proc`
(`tools/agentancestry.cpp`):

- They walk up from the hook's parent. A process is an agent when its
  `argv[0]` is named `claude`, `codex`, `agy` (or `antigravity`, the same
  agent), `pi`, `opencode`, `gemini`, `amp`, `droid`, `cursor-agent`,
  `copilot`, or `grok`. A script that launches
  one (a shim, npm's `codex.js`) runs under its interpreter's name, so it
  doesn't count. The first agent found is the hook's own; another above it
  means the hook's agent is nested.
- Two processes of the same agent, one started directly by the other, can be
  one agent. For Claude they always are, for Pi never. For the rest they
  are when they share a process group (a shell call has its own), or when the
  lower one is `codex app-server`.
- The walk ends at a process whose environment has no `CORTLAND_PANE_ID`, or
  another pane's: it's outside the pane. So a worker isn't nested in the agent
  that asked for it, nor a pane in an agent that started Cortland.
- If a process can't be read, or `CORTLAND_PANE_ID` is empty, the hook reports
  as if it weren't nested. That includes an agent in a sandbox with its own
  pid namespace, which can't see the agent outside, and one left running after
  the shell that started it exited.

### 5.4 Protocol version handshake and stale-helper warning

- `AgentStatusReport.protocolVersion = 2`. Version 1 added the
  pane-addressed socket transport with a version number. Version 2 added the
  `gated` token. A report without `protocol_version` counts as **0**: those
  are pre-handshake helpers, up to commit `316e143`.
- A report is **stale** when `(protocol_version ?? 0) < 2`. A higher version
  is **never** stale and is **never rejected**, because the vocabulary only
  ever grows.
- A stale report is still delivered in full. The server additionally flags the
  pane, **once per pane lifetime**:
  - It logs (category `ipc`):
    `Pane <UUID>: agent-status hook reported wire protocol v<N>, but this build speaks v2. The installed cortland-agent-status is stale — relaunch Cortland to refresh ~/.local/bin, or re-run scripts/install-agent-status-hooks.`
  - It shows a banner in the pane:
    `Agent status helper is out of date — relaunch Cortland or re-run the installer`.
- The check happens only for `action == "agent_status"` with a UUID `pane_id`
  and only after the request parses successfully, so after the status token
  has been validated. A stale report for an unknown pane is dropped quietly.
  OSC 666 has no version and is never flagged.

### 5.5 Detector behavior a compatible server should reproduce

This is [app policy] with effects you can see on the wire, in `agent_state`
events, `pane_list`, and waits.

- **Hook-authoritative mode.** The first explicit report, by either transport,
  sets `hasExplicitStatus`. From then on, text heuristics are switched off for
  the pane. Each report sets the state directly; repeating the same state is a
  no-op and emits no event.
- **Reset to `idle`.** This happens when an OSC 133 `D` (command finished)
  arrives, and when the pane's shell process exits for a pane *without* an
  initial `command`. The reset clears hook-authoritative mode and the
  escalation watch.
- **Worker exit.** When the process exits in a pane started with `command`,
  the state becomes **`done`**. It does not reset.
- **Leaving `ready` after an answer.** While a pane is hook-authoritative and
  `ready`, a user keystroke flips it to `working` only if it looks like an
  answer to the prompt: the last input byte is CR or LF, or the input is a
  single `1`–`9`. No hook fires when a permission prompt is answered.
- **`gated`.** The state becomes `working`, and the server starts polling the
  bottom of the screen every 1.5 s for prompt markers. The markers must start
  a line once leading spaces and box-drawing borders are removed. A hit means
  the machine reviewer handed the question to the human, so the state becomes
  `ready`. The watch stops at the next report that *changes* the state.
  **[linux]** cortlandd does the polling, pane or no pane. Once the person
  answers a prompt the watch found, it goes on. agy's menus (§7.5) are known
  by their layout (a `1.` choice, `↑/↓ Navigate`, `esc to cancel`), and while
  one is on screen a `busy` or `gated` report from another tool leaves the
  state `ready`.
- **Folder-trust questions. [linux]** Claude's, agy's and Grok's (`Do you trust
  the contents of this directory?`) come before any hook runs, so they are
  known by their text. Answered (Enter, a digit, or `y` for Grok's), the pane is
  `idle` until the hooks report.
- **Heuristics for panes with no hooks.** Prompt-marker phrases such as
  `do you want to proceed?`, `allow command?`, or `do you want to` together
  with `1. yes` set the state to `ready`. Working cues (`esc to interrupt`,
  `thinking…`, `running...`, and so on) set it to `working`. After 2.5 s of
  quiet the state goes from `working` to `done`. User input while `ready` or
  `done` sets it to `working`. Marker lists are in `AgentStateDetector.swift`.
- **Parked edits** (§6). When a pane's first parked `show_diff` arrives, the
  server applies `ready`. When the last one resolves or is withdrawn, it
  applies `working`, unless the pane is `done` or `idle` by then (**[linux]**):
  an interrupted agent can report the end of its turn before its hook hangs
  up. Both go through the same authoritative path as a report.

### 5.6 `agent_status` and the two state stores

- **Pane state** is the detector's state. It drives `pane_list.agent_status`,
  `agent_list`, `agent_state` events, and `wait_agent_status`.
- **Tab state** is the badge the legacy `agent_*` verbs set. It is not
  visible anywhere in the wire format.

---

## 6. Edit gate (approval desk) protocol

### 6.1 Claude Code: `cortland-agent-status edit-gate`

This is a PreToolUse hook with matcher `Edit|Write` and `timeout: 600`
seconds (§7.1). It is the **only** command that waits on a person.

1. If stdin is a TTY, exit 0 with no output. A person ran it by hand.
2. Read all of stdin and parse the PreToolUse payload. Fields used:
   `tool_name`, `tool_input.file_path`, `tool_input.content` (Write),
   `tool_input.old_string`, `tool_input.new_string`, `tool_input.replace_all`
   (Edit), and `cwd`.
3. Build the proposal. Returning nil means exit 0 silently:
   - `tool_name` must be `Write` or `Edit`. Anything else returns nil, so
     `MultiEdit` and `NotebookEdit` aren't gated.
   - `file_path` must be non-empty. `~` is expanded. A relative path is joined
     onto the payload's `cwd`, if that is absolute. The result must be absolute.
   - The current file, if it exists, must be **at most 4 MiB** (4,194,304
     bytes) and **valid UTF-8**. A file that doesn't exist counts as `old = ""`.
   - **Write:** `new = content`.
   - **Edit:** `old_string` must be non-empty and must occur in `old`. With
     `replace_all == true`, every occurrence is replaced. Otherwise only the
     **first** one is.
   - Return nil if `old == new`, if both are empty, or if `new` is over 4 MiB.
4. Send, blocking with **no client timeout**:
   `{"action":"show_diff","path":<abs path>,"old":…,"new":…,"pane_id":$CORTLAND_PANE_ID}`.
   `pane_id` is sent only if the variable is non-empty.
5. If the response is missing, not `ok:true`, or has no boolean `accepted`,
   exit 0 silently. Claude Code then shows its own permission prompt. This is
   the fail-open path.
6. Otherwise print one line to stdout and exit 0:

```json
{"hookSpecificOutput":{"hookEventName":"PreToolUse","permissionDecision":"allow","permissionDecisionReason":"Approved in Cortland"}}
{"hookSpecificOutput":{"hookEventName":"PreToolUse","permissionDecision":"deny","permissionDecisionReason":"The user rejected this edit to a.txt in Cortland's review panel. Ask the user how to proceed instead of retrying the same edit."}}
```

The hook never outputs `"ask"`. Claude Code's 600 s hook timeout is the outer
bound. When it expires, Claude kills the hook and falls back to its own prompt.

### 6.2 Pi: `cortlandGateEdit` (both Pi extensions)

- Runs on the `tool_call` event for `toolName` `edit` or `write`, reading
  `input.path` (any non-empty string; **not made absolute**).
- The body is reviewable only if it is at most 4 MiB, contains no NUL byte,
  and round-trips as UTF-8. Anything else fails open. A missing file counts as
  `""` for `write`, and fails open for `edit`.
- `edit` input is either `{edits:[{oldText,newText},…]}` or
  `{oldText,newText}`. Every `oldText` must be non-empty and is matched with
  `indexOf` against the **original** body (first occurrence). The matches must
  not overlap, and they are applied in position order. Any problem fails open.
- Pi skips the request when nothing changes (no-op) or `new` is over 4 MiB.
- The request is the same `show_diff`. The connection uses `socket.end(line)`
  (a half-close) and a 600 s idle timeout. The client reads the first line.
- `ok === true` with a boolean `accepted`:
  - `false` blocks the tool with reason
    `The user rejected this edit to <basename> in Cortland's review panel. Ask the user how to proceed instead of retrying the same edit.`
  - `true` lets it run.
- Anything else (an error, a timeout, malformed JSON) lets the tool run. This
  is the fail-open path.
- **[ambiguous]** Pi tool paths can be relative. The server requires an
  absolute `path` (§2.4), so a relative Pi path gets
  `Invalid arguments for command: show_diff`, and Pi fails open without
  asking anyone.

### 6.3 Server side: parking, hang-up detection, fail-open and fail-closed

- A request needs a person only if policy doesn't allow it silently and a
  window exists (§3.3). When it is parked, the server **holds the client fd**
  with no reply and registers a "disconnect handler".
- **Hang-up detection.** A watcher polls the parked fd for `POLLIN` once per
  second. It treats `POLLHUP`, `POLLERR`, or a `recv(MSG_PEEK)` returning 0 or
  less as a hang-up, and then withdraws the entry (`diff` `withdrawn`, pane
  back to `working`) and closes the fd. Exactly one of completion and
  withdrawal wins, using a lock-protected latch.
- **[ambiguous]**, and this one matters: **both** edit-gate clients
  half-close their write side right after sending (Swift `SHUT_WR`, Node
  `socket.end`). After a half-close the parked fd is readable and
  `recv(MSG_PEEK)` returns 0. As written, the reference watcher therefore
  looks like it would treat every parked request as a hang-up within about a
  second. The client would then read EOF and fall back to the agent's own
  prompt. The intent, stated in the comments, is to withdraw only when the
  hook *process* dies. **On Linux, detect a real disconnect with `POLLHUP`
  (or `EPOLLHUP`), which is set only when the peer has closed fully. Do not
  treat `POLLIN`/`POLLRDHUP` or EOF alone as a hang-up**, because a
  half-close only produces `EPOLLRDHUP | EPOLLIN`. That way half-closing
  clients keep their requests parked.
- **The window closes while requests are queued.** Normal paths resolve
  `accepted:true` (fail open). `always_ask` paths resolve `accepted:false`
  (fail closed). **[linux]** Requests with `must_review` get an error (§3.3).
- **Cortland isn't running, or the socket isn't reachable.** The client gets
  no response and both clients fail open.
- **Timeouts.** The server has none. Claude's hook timeout is 600 s and Pi's
  socket timeout is 600 s.

### 6.4 agy: `cortland-agent-status edit-gate`

**[linux]** The same command as §6.1. It tells agy's payload from Claude's by
its `toolCall` object, and it gates `write_file` (`Path`, `Content`,
`Overwrite`) and `edit_file` (`Path`, `Target`, `Replacement`,
`AllowMultiple`). They map onto §6.1's Write and Edit rules: `Target` is
`old_string`, `Replacement` is `new_string`, `AllowMultiple` is
`replace_all`, and a relative `Path` joins the payload's `cwd`. A
`write_file` without `Overwrite` over an existing file fails open, because agy
refuses it anyway. The reply is one line:

```json
{"decision":"allow","reason":"Approved in Cortland"}
{"decision":"deny","reason":"The user rejected this edit to a.txt in Cortland's review panel. Ask the user how to proceed instead of retrying the same edit."}
```

Empty output is the fail-open path: agy's own permission flow decides.

### 6.5 Grok: `cortland-agent-status edit-gate grok`

**[linux]** The same command as §6.1, with `grok` (§7.6). It gates
`search_replace` (`file_path`, `old_string`, `new_string`, `replace_all`) and
`write` (`file_path`, `content`), as §6.1's Edit and Write, and replies as §6.4
does:

```json
{"decision":"allow","reason":"Approved in Cortland"}
{"decision":"deny","reason":"The user rejected this edit to a.txt in Cortland's review panel. Ask the user how to proceed instead of retrying the same edit."}
```

To Grok, a hook's `allow` only means "not blocked": it still shows its own
prompt. So that an edit is answered once, the launchers turn that prompt off
with `--allow Edit` (§7.6), and then **silence lets the edit through**. In `ask`
mode they also set `CORTLAND_GROK_EDIT_GATE=ask`, and with it the gate replies
whenever it has no decision, and Grok shows its prompt with the reason:

```json
{"decision":"ask","reason":"The file is too large to review in Cortland."}
```

| No decision | |
|---|---|
| Cortland | not reachable, gone before answering, or refused the request |
| The file | not UTF-8, over 4 MiB before or after, or unreadable |
| The edit | `old_string` empty or not in the file, or nothing changes |
| The input | not understood, `toolInputTruncated` is true, or the path has spaces or quotes around it (Grok drops them, so the card would name another file) |
| Another tool | `hashline_edit`, and `Delete`, `StrReplace`, `Write` and `EditNotebook` of Grok's Cursor agent: no card shows these |
| Time | no answer 590 s after the gate started, just before Grok's 600 s timeout. The card is withdrawn. |

Without the variable the gate prints nothing in all of these, so `auto`,
`bypass` and a Grok outside Cortland aren't interrupted. With it, the request
carries `must_review` (§3.3), so a closing Cortland doesn't approve the edit. The hook sets
`failClosed`, so a gate that crashes or is killed denies the edit.

---

## 7. Hook contract (Claude Code, Codex, Pi, agy, Grok)

There are two installers, and they are supposed to write the same entries:

- `AgentIntegrationInstaller.swift` (Preferences → Agents, plus a reconcile
  at launch). Its hook commands point at the helpers **inside the app bundle**
  **[mac]** (`Bundle.main.executableURL`'s directory, `Contents/MacOS`).
- `scripts/install-agent-status-hooks`, which points at
  `~/.local/bin/cortland-agent-status`.

Duplicate entries are detected by **binary basename plus arguments**, so paths
from both installers can sit side by side without duplicates. If a helper path
contains anything outside `[A-Za-z0-9/._+\-@%:,=]`, it is single-quoted, with
`'` written as `'\''`.

**Linux:** point the hooks at the installed helpers, such as
`~/.local/bin/cortland-agent-status` or `/usr/bin/...`. The command lines and
arguments must be byte-for-byte the same apart from the path.

### 7.1 Claude Code (`~/.claude/settings.json`, key `hooks`)

Each entry is `{"hooks":[{"type":"command","command":"<cmd>"[,"timeout":N]}][,"matcher":"…"]}`.

| Event | Command | Matcher | Timeout | What reaches the socket |
|---|---|---|---|---|
| `UserPromptSubmit` | `<bin>/cortland-agent-status busy` | none | none | `agent_status busy` (or OSC). A prompt that asks for proof also gets a note on stdout (§7.4) **[linux]**. |
| `Stop` | `<bin>/cortland-agent-status done` | none | none | `agent_status done` |
| `PreToolUse` | `<bin>/cortland-agent-status busy` | none | none | `agent_status busy` |
| `PermissionRequest` | `<bin>/cortland-agent-status ready` | none | none | `agent_status ready` (or `gated`, §7.4) |
| `Notification` | `<bin>/cortland-agent-status ready` | none | none | `agent_status ready`. **Dropped** if stdin's `message` contains `waiting for your input`, case-insensitive (the idle reminder). |
| `PostToolUse` | `<bin>/cortland-agent-status busy` | none | none | `agent_status busy` |
| `PostToolUseFailure` | `<bin>/cortland-agent-status busy` | none | none | `agent_status busy` |
| `SessionEnd` | `<bin>/cortland-agent-status idle` | none | none | `agent_status idle` |
| `StopFailure` | `<bin>/cortland-agent-status done` | none | none | `agent_status done`. Fires in place of `Stop` when a turn ends on an API error (no network, a 5xx); `done` even with a background shell running. |
| `PreToolUse` | `<bin>/cortland-agent-status edit-gate` | `Edit\|Write` | `600` | `show_diff` (blocking, §6.1) |
| `Stop` | `<bin>/cortland-telemetry` | none | none | `report_telemetry` |
| `SessionStart` | `<bin>/cortland-telemetry` | none | none | `report_telemetry` if the transcript has billed turns, else `reset_telemetry` |

The two `cortland-telemetry` rows are written only by the app installer, and
only when the telemetry helper is bundled. **The script installer writes
neither of them.**

Claude Code hook processes have **no controlling tty**, so their reports always
take the socket route. That route needs `CORTLAND_PANE_ID` to be inherited,
which it is.

### 7.2 Codex (`~/.codex/config.toml`)

The installer ensures `[features]` contains `hooks = true` and removes any
`codex_hooks = …` line. Each hook is appended as:

```toml
[[hooks.<Event>]]
[[hooks.<Event>.hooks]]
type = "command"
command = "<cmd>"
```

| Event | Command | What reaches the socket |
|---|---|---|
| `UserPromptSubmit` | `<bin>/cortland-agent-status busy` | OSC 666 if the hook has a tty, else `agent_status`. A prompt that asks for proof also gets a note on stdout (§7.4) **[linux]**. |
| `Stop` | `<bin>/cortland-agent-status done` | same |
| `PreToolUse` | `<bin>/cortland-agent-status busy` | same |
| `PermissionRequest` | `<bin>/cortland-agent-status ready` | same. Sent as `gated` when `CORTLAND_ACTIVE_APPROVAL_REVIEWER=auto_review`. |
| `Stop` | `<bin>/cortland-telemetry codex` | `report_telemetry`. App installer only. |

Codex deliberately has **no edit gate**: its PreToolUse hook can veto an edit
but can't allow one. Codex also has no Notification, SessionEnd or
StopFailure hook. A Codex pane returns to `idle` when its process exits (§5.5).

### 7.3 Pi (`~/.pi/agent/extensions/cortland-status.ts`)

Pi reports **through OSC 666 on `/dev/tty` only**. It has no socket fallback
for status, so in print or RPC mode it reports nothing. A Pi run by another
agent can share its terminal (a subagent does), so on Linux the app-installed
extension asks `cortland-agent-status nested` once, at its first report, and
reports no status when the answer is `yes` (§5.3). The two shipped
variants **behave differently**:

| Pi event | App-installed (embedded in `AgentIntegrationInstaller.swift`) | Script-installed (`scripts/pi-cortland-status.ts`) |
|---|---|---|
| `session_start` | nothing | `done` |
| `agent_start` | `busy` | `busy` |
| `tool_call` | edit gate (§6.2) | `busy`, then the edit gate |
| `project_trust` | nothing | `ready` (returns `{trusted:"undecided"}`) |
| `agent_end` | `done`, then telemetry: spawns `<telemetry-bin> pi` with stdin `{"transcript_path":"<session file>"}`. Only if the bin path is non-empty and `CORTLAND_PANE_ID` is set. | `done` |
| `session_shutdown` (reason `quit`) | `idle` | `idle` |

**Session Recall.** Each log,
`~/.pi/agent/sessions/<folder per directory>/<timestamp>_<id>.jsonl`, is one
row. Its `session` record gives the id, the cwd and the start; without one, the
id is the part of the file name after the last `_`. The first `message` whose
`message.role` is `user` is the title, unless the session was named: the last
`session_info` record's `name` then wins. The preview and deep search read the
`user` and `assistant` messages, with a `toolCall` part's `arguments`, and no
other role. Resume is `pi --session <id>`. Logs kept elsewhere
(`PI_CODING_AGENT_DIR`, `PI_CODING_AGENT_SESSION_DIR`, `sessionDir`) aren't
read.

`scripts/permission-gate.ts` is a separate Pi extension, and neither
installer installs it. Before its own confirmation dialog for a dangerous
`bash` command it writes OSC 666 `ready`, and after the dialog it writes
`busy`.

### 7.4 Helper command-line contracts

**`cortland-agent-status <status|edit-gate> [grok]`**

- **argv[1]:**
  - `edit-gate` runs §6.1.
  - `gate-installed` **[linux]**, with `grok`, prints nothing and exits 0 if
    Grok will run Cortland's edit gate, else 1 (§7.6).
  - `nested` **[linux]** prints `yes` if the agent that runs it is inside
    another agent in the pane (§5.3), else `no`, and reports nothing.
  - Any token from §5.2 is accepted, matched case-insensitively.
  - Anything else prints `usage: cortland-agent-status busy|ready|done|idle|edit-gate`
    to stderr and exits 2.
- **argv[2] [linux]:** `grok` from Cortland's Grok hooks, for every mode but
  `nested`. It has to match the payload: with `grok` on another agent's, or
  without it on Grok's, the helper does nothing and exits 0 (§7.6).
- **stdin:** read only if it isn't a TTY. Parsed as JSON for `message`, which
  is used to drop the idle reminder, for `hook_event_name` and `prompt`
  (below), and, on Linux, for what the agent is doing (§7.7).
- **stdout [linux]:** nothing, except for `busy` on a `UserPromptSubmit` whose
  `prompt` asks for proof in the person's own words ("prove it", "show me it
  works": `proof::personAsksForProof`). Then, after reporting the status, it prints one line,
  which Claude Code and Codex both add to the agent's context for the turn:

  ```json
  {"hookSpecificOutput":{"hookEventName":"UserPromptSubmit","additionalContext":"The person asked for proof. …"}}
  ```

  The note says to open the `cortland-panes` skill and send a proof card with
  `cortland-ctl proof` and `"want": "card"`. Complete `<cortland …>`,
  `<agent-message …>`, `<task-notification>` and `<system-reminder>` blocks
  aren't the person's words, and are left out before looking. It isn't printed
  when one of those has no end (or an end has no start), for a prompt Cortland
  typed that quotes other text (a worker's brief, a proof sent back, failed
  checks, a pull request's failed CI or reviews, told by how it begins), for a
  nested agent, without `CORTLAND_PANE_ID`, or in the pane of a queue item's
  worker or reviewer, whose proof is refused (§13.3). To tell the last, it asks
  `pane_current` and, for a task's worker, `task_status` (`queue_item` or
  `queue_root` in the reply). It waits at most 1 s for both answers together,
  connecting and writing included, and prints nothing without them.
- **env:**
  - `CORTLAND_PANE_ID`: the socket address.
  - `CORTLAND_SOCKET_PATH`: the socket path.
  - `CORTLAND_ACTIVE_APPROVAL_REVIEWER`: if it is exactly `auto_review`, a
    requested `ready` is sent as `gated`. No other status is changed.
- **Nested agents [linux]:** a status from an agent inside another one isn't
  sent (§5.3).
- **Exit:** always 0, except for the usage error.

**`cortland-telemetry [claude|codex|pi|agy|grok]`**

- Exits silently unless `CORTLAND_PANE_ID` is non-empty, and, on Linux, for an
  agent inside another one (§5.3).
- argv[1] selects the transcript parser (default `claude`). **[linux]** A Grok
  payload without `grok`, or `grok` with another agent's, exits silently
  (§7.6).
- stdin (read only if it isn't a TTY) is the hook payload JSON. The transcript
  path is `transcript_path`, else `agent_transcript_path`, else agy's
  `transcriptPath`, with `~` expanded. If `hook_event_name` (agy:
  `hookEventName`) is `"SessionStart"`, the session counts as new.
- If the parsed usage has `assistantResponses > 0`, it sends
  `{"action":"report_telemetry","pane_id":…,"telemetry":"<TranscriptUsage JSON>"}`.
  Otherwise, at SessionStart, it sends
  `{"action":"reset_telemetry","pane_id":…}`. Both are fire-and-forget.
- **[linux]** For Grok's `Stop` it exits at once and a detached copy of it
  reports, with `age_ms` (§7.6).

### 7.5 agy, Antigravity CLI (`~/.gemini/config/hooks.json`)

**[linux]** Google's `agy` replaced Gemini CLI in June 2026 and reads none of
Gemini CLI's hook names or files. Its `hooks.json` holds **named hook sets**
side by side, `{"<set>": {"<Event>": [...]}}`; a file without the set level
fails to parse and agy loads no hooks at all. The installer owns the set
named `cortland` and rewrites only that one, leaving other sets alone.
Detection is `~/.gemini/antigravity-cli/`, since `~/.gemini` alone may be the
old Gemini CLI. All four skills go to `~/.gemini/config/skills`:
`cortland-panes` and `cortland-queue` always, `delegate` and `second-opinion`
unless turned off in `[skills]` (a copy of those two that Cortland didn't
install is never overwritten or removed).

```json
{
  "cortland": {
    "SessionStart": [{"type": "command", "command": "<bin>/cortland-telemetry agy"}],
    "PreInvocation": [{"type": "command", "command": "<bin>/cortland-agent-status busy"}],
    "PreToolUse": [{"matcher": "*", "hooks": [{"type": "command", "command": "<bin>/cortland-agent-status busy"}]}],
    "PostToolUse": [{"matcher": "*", "hooks": [{"type": "command", "command": "<bin>/cortland-agent-status busy"}]}],
    "Stop": [
      {"type": "command", "command": "<bin>/cortland-agent-status done"},
      {"type": "command", "command": "<bin>/cortland-telemetry agy"}
    ]
  }
}
```

agy has six events and no others: `SessionStart`, `PreInvocation` (before
each model call), `PreToolUse`, `PostToolUse`, `PostInvocation`, and `Stop`.
Only the two tool events take `matcher` groups; the rest are flat handler
lists. There is no prompt-submit hook, so `PreInvocation` marks the pane
busy. There is **no permission, notification, or session-end hook**, and an
agy pane returns to `idle` when its process exits (§5.5), as Codex does.
`cortland-agent-status` reads the payload to fill the gaps:

- `busy` on a `PreToolUse` whose `toolCall.name` is `ask_question` (agy's
  multiple-choice question to the user) reports `ready` instead.
  `PostToolUse` fires once the person answers and sets `busy` again.
- `busy` on any other `PreToolUse` reports `gated` (§5.5): agy asks for
  permission after this hook and no hook says so, so the screen is watched for
  its menu while the tool runs.
- `done` on a `Stop` with `"fullyIdle": false` reports `busy`: a background
  command or subagent is still running, and agy resumes the loop and sends
  another `Stop` (with `fullyIdle: true`) when it ends. A `terminationReason`
  of `ERROR` or `MAX_*` reports `ready`, since the turn didn't finish.
- Interrupting a turn with Esc fires no `Stop` and no `PostToolUse`, so the
  pane stays `busy` until the next prompt's hooks or the process exits.

Hooks run without a tty (socket route), synchronously, with a 30 s default
timeout, in the directory holding `hooks.json`, and inherit the agent's
environment, `CORTLAND_PANE_ID` included. Empty stdout with exit 0 is
accepted. stdin is camelCase JSON: `conversationId`, `transcriptPath`,
`hookEventName`, `cwd`, `modelName`, `workspacePaths`, and per-event fields
(`toolCall`, `stepIdx`, `terminationReason`, …).

`PreToolUse` can answer `{"decision": "allow"|"deny"|"ask"|"force_ask"}`, so
agy file edits take the edit gate (§6.4): a second `PreToolUse` group,
`{"matcher": "write_file|edit_file", "hooks": [{"type": "command", "command":
"<bin>/cortland-agent-status edit-gate", "timeout": 600}]}`.

**Approval modes** (the `agy()` wrapper and the `agy` worker shim). agy's
out-of-the-box mode is its own Auto, an AI reviewer, so `ask` has to choose
Default explicitly, and Default has no `--mode` value:

| Cortland mode | agy arguments |
|---|---|
| `ask` | `--settings '{"agentMode":""}'` (session-only; Default asks before edits) |
| `auto` | `--mode accept-edits` |
| `review` | `--mode auto` |
| `bypass` | `--dangerously-skip-permissions` |

An argument of the caller's own `--mode`, `--settings`, or
`--dangerously-skip-permissions` leaves the command as given.

**Session Recall.** Each conversation is one row, read from
`<root>/brain/<id>/.system_generated/logs/transcript_full.jsonl`: the first
`USER_EXPLICIT` input (unwrapped from `<USER_REQUEST>`) is the title and the
first `created_at` the start. The last such input is the row's last message,
and its `created_at` (or else the closest one before it) the last activity the
list sorts by. The cwd (the first `file://` in
`workspace_uris`), agy's own title, and `parent_conversation_id` come from
`<root>/conversation_summaries.db`, opened read-only through Qt's SQLite
driver; without it the row still lists, cwd unknown. A subagent conversation
takes its parent's session id and is not a root, so it folds into the parent's
row. Resume is `agy --conversation <id>`.

The transcript (`~/.gemini/antigravity-cli/brain/<conversation>/.system_generated/logs/transcript_full.jsonl`)
is a line per step. Each model call is a `PLANNER_RESPONSE` step carrying
`model`, `input_tokens` (fresh), `cache_read_tokens`, and `output_tokens`; a
typed prompt is a `USER_INPUT` step with `source` `USER_EXPLICIT`. Steps are
counted once per `step_index`.

### 7.6 Grok (`~/.grok/hooks/cortland.json`)

**[linux]** xAI's `grok` reads every `*.json` in `~/.grok/hooks`, in Claude
Code's format. Cortland owns one file there, `cortland.json`, and its skills in
`~/.grok/skills`; it writes nothing else under `~/.grok` (never `config.toml` or
`trusted_folders.toml`). Detection is `~/.grok/`. A `GROK_HOME` elsewhere isn't
supported. Checked against Grok 1.0.116.

Each entry but the edit gate's is
`{"hooks":[{"type":"command","command":"<cmd>"}]}`, with no matcher or timeout:

| Event | Command | What is reported |
|---|---|---|
| `UserPromptSubmit`, `PreToolUse`, `PostToolUse`, `PostToolUseFailure` | `<bin>/cortland-agent-status busy grok` | `busy` |
| `Notification` | `<bin>/cortland-agent-status ready grok` | `ready` when `notificationType` is `permission_prompt` or `elicitation_dialog` (a question). Nothing for any other (`idle_prompt`, `task_complete`, `agent_error`, …). |
| `Stop` | `<bin>/cortland-agent-status done grok` | `done` when `reason` is `end_turn`, or `busy` if `backgroundTasks` has an entry whose `status` is `running`: Grok starts a turn by itself when it ends. Nothing for any other `reason`: as Grok exits it runs one more `Stop` (`shutdown`, `channel_closed`) beside `SessionEnd`. |
| `StopCancelled` | `<bin>/cortland-agent-status done grok` | `done`. Runs in place of `Stop` when the person interrupts the turn or declines a tool, and at Grok's own limits. |
| `StopFailure` | `<bin>/cortland-agent-status done grok` | `done`, as for Claude Code |
| `SessionEnd` | `<bin>/cortland-agent-status idle grok` | `idle` |

`Stop` and `SessionStart` also run `<bin>/cortland-telemetry grok` (below).

**The edit gate** (§6.5) is one more `PreToolUse` group:

```json
{"matcher": "Edit|Write|Delete", "hooks": [{"type": "command",
 "command": "<bin>/cortland-agent-status edit-gate grok", "timeout": 600, "failClosed": true}]}
```

`Edit` and `Write` match every edit tool Grok has. `Delete`, a tool of its
Cursor agent, is there because `--allow Edit` lets it run too.

**Approval modes** (the `grok()` wrapper and the `grok` worker shim):

| Cortland mode | grok arguments |
|---|---|
| `ask`, edit gate installed | `--permission-mode default --allow Edit`, with `CORTLAND_GROK_EDIT_GATE=ask` |
| `ask`, not installed | `--permission-mode default` (Grok asks by itself) |
| `auto` | `--permission-mode default --allow Edit` (`acceptEdits` still asks before edits) |
| `review` | `--permission-mode auto` |
| `bypass` | `--always-approve` |

The arguments stay as given when one is `--permission-mode`, `--always-approve`
or `--yolo`, or the first is a subcommand of Grok's.

The launchers ask at each start whether the gate is installed: they run the
helper that the hook names as `cortland-agent-status gate-installed grok`, which
exits 0 if it is. It isn't when:

- `cortland.json` doesn't have the group exactly as above, or its helper isn't
  executable.
- `GROK_HOME` names another folder.
- `~/.grok/disabled-hooks`, where Grok's `/hooks` keeps what was turned off,
  names a `PreToolUse` hook of `cortland.json`.
- An organization lets only its own hooks run: `allow_managed_hooks_only` (or
  `allowManagedHooksOnly`) is in `requirements.toml` or `managed_config.toml`,
  in `/etc/grok` or `~/.grok`, or in `/etc/claude-code/managed-settings.json`.
- One of those files can't be read.

**Usage.** The transcript in the payload is the session's `updates.jsonl`, a
JSON object per line at `params.update`, with `signals.json` beside it:

- `sessionUpdate` `turn_completed` has one turn's `usage`, and the turns are
  summed. `inputTokens` includes `cachedReadTokens`, and `outputTokens` the
  reasoning. `costUsdTicks` is the cost, 10,000,000,000 to the dollar, sent as
  `reportedCostUSD`.
- `user_message_chunk` is a typed prompt, counted once for the chunks that share
  a `_meta.promptIndex`. Its `_meta.modelId` is the model.
- `signals.json` has the window, `contextWindowTokens`. The context's size is the
  last turn's `totalTokens` if it took one model call (`modelCalls`), as
  `contextTokensUsed` is wrong then. After several calls it's the larger of
  `contextTokensUsed` and the latest `params._meta.totalTokens`.

Grok writes the turn's line, and then `signals.json`, only after its `Stop` hooks
have returned. So on a `Stop` whose `reason` is `end_turn` the helper exits at
once and leaves a copy of itself, in a session of its own and with no file of the
hook's open. The copy waits for the `turn_completed` whose `prompt_id` is the
payload's `promptId`, then for a newer `signals.json`, and reports what is there
once they've come, or just before it is 5 s old, when it ends whatever happens.
Its report carries `age_ms`, so Cortland drops it when the pane has since had a
later turn's or another session's (§3.24). Any other `reason`, and a subagent's
`Stop` or `SessionStart`, report nothing. `SessionStart` reports at once: the
transcript of a resumed session (`source` `load`), or a reset for a new one,
whose payload names none.

**Session Recall.** Each session is one row, read from
`~/.grok/sessions/<folder, percent-encoded>/<id>/`:

- `updates.jsonl` has the text. A message's `user_message_chunk` lines (those of
  one prompt share `_meta.promptIndex`), or its `agent_message_chunk` lines, are
  joined and read as one; a thought, a tool call or the turn's end closes it. A
  `tool_call` is shown by its `title`, or a later `tool_call_update`'s. Tool output
  and thoughts aren't read, nor are prompts Grok marks `syntheticPrompt` or
  `hideFromScrollback`. A line's time is `timestamp_us`, else `timestamp`.
- `summary.json` has the id and cwd (`info`), the title (`generated_title`, else
  `session_summary`, else the first prompt is shown), the start (`created_at`) and,
  when no prompt's line has a time, the last activity (`last_active_at`). Without
  it the row still lists, cwd unknown. The cwd is never taken from the folder's name.
- A session with no prompt in it isn't listed.
- A subagent has a session of its own in the same tree, maybe under another folder,
  with its task logged as a prompt. Its `session_kind` is `subagent`, and only the
  parent names it, in `<parent>/subagents/<id>/meta.json`. It takes its parent's
  session id and is not a root, so it folds into the parent's row; with no parent
  found it isn't listed. `grok -p` sessions (`headless`) and forks, which have a
  `parent_session_id`, are the person's own.

Resume is `grok --resume <id>`.

**In a sandboxed pane** `~/.grok` is another folder, one for all the sandboxed
panes of a workspace and kept between them:
`~/.local/state/cortland/sandbox-agents/<workspace>/grok/.grok`, where
`<workspace>` is the first 24 hex digits of the SHA-256 of its path and a
`workspace.json` beside `grok/` has `home` and `root`. What's in it is taken as
written by the sandbox: Cortland follows no link there and reads only plain files.

- **Settings** and what Grok runs are mounted over it read-only from the real
  folder: `config.toml`, `trusted_folders.toml`, `sandbox.toml`,
  `requirements.toml`, `managed_config.toml`, `disabled-hooks`, `hooks-paths`,
  `permission.toml`, `pager.toml`, `keybindings.toml`, `workspaced.toml`,
  `mcp.json`, `lsp.json`, `settings.json`, `AGENTS.md`, `CLAUDE.md`, the signed
  policies (`managed_*.sig.json`, `team_hooks*.json`), `hooks/`, `skills/`,
  `commands/`, `plugins/`, `installed-plugins/`, `marketplace-cache/`,
  `bundled/`, `bundles/`, `docs/`, `vendor/`, `bin/`, `agents/`, `roles/`,
  `rules/`, `personas/`, `workflows/`, `extensions/`. For one that's missing an
  empty file (`{}` for JSON settings) or folder of Cortland's is mounted; nothing
  is made in the real folder. Grok and the gate's check above take an empty one
  as a missing one. The rest of an install (`downloads/`, `runtime/`, …), scripts
  and other `*.toml` and `*.md` files there are mounted when they exist.
- **`daemon/`** is empty and private to each sandbox.
- **`auth.json`** is a copy without any refresh token, mode `0600`, put there by
  rename when a pane starts and whenever the person's own changes, and deleted
  when they sign out. A file that isn't an object of logins, each with a `key`
  and, if any, an ISO 8601 `expires_at`, gives no copy. Nor does one with a
  refresh token's value under another name.
- **Renewal.** 10 minutes before the login expires, or after, while a sandboxed
  pane whose workspace has used Grok runs, cortlandd starts the person's own
  `grok models` outside any sandbox, with no input, in an empty folder of its own,
  with `GROK_HOME` set to `~/.grok` and
  `GROK_AUTH_EARLY_INVALIDATION_SECS=10800`, without which Grok renews nothing
  that early. Only a later `expires_at` counts as renewed: Grok can exit 0 or say
  it's signed out either way. One login is tried three times at most, at least 5
  minutes apart and twice as long after each failure.
- **Conversations** begun inside stay there. Session Recall reads them from there,
  with the workspace as their cwd and the folder's name as their id, whatever
  `summary.json` says. `log_path` in a report names the path inside, which
  cortlandd maps to the one outside.

**Which hook speaks.** Grok also runs the hooks in `~/.claude/settings.json`, so
someone with both integrations has two Cortland hooks for each event. Only the
one that says `grok` reports. Every helper, the edit gate included, exits 0
silently when `grok` is missing on a Grok payload, or present on another
agent's (the edit gate still answers `ask` there when it must, §6.5). A Grok payload is known by `hookEventName`, which Grok writes in snake
case (`pre_tool_use`) beside Claude Code's `hook_event_name`; agy's is
`PreToolUse`, and the others send none.

**Subagents** run the same hooks, with `subagentType` in the payload. Their
prompts, tools and permission prompts count. Their `Stop*` and `SessionEnd`
(Grok runs one as each subagent finishes) report nothing.

**Nothing is printed** on `UserPromptSubmit`: Grok discards what an allowing hook
prints there, so the "prove it" note (§7.4) has no way in.

**Limits.**

- Until the person trusts a folder, Grok runs none of their own hooks in it. Its
  question is known by its text (§5.5).
- Grok runs `StopCancelled` apart from its turns, so if the next prompt follows
  an interrupt at once, its `done` can arrive after that prompt's `busy`. The
  next tool puts it right.
- With `grok --leader` (off by default) one shared process runs the hooks of
  every session, with the environment it was started in, so a pane's state can
  go to another pane or nowhere.

**Removal** deletes `cortland.json` only when every entry in it is one Cortland
writes. Otherwise, or when it's a link, it refuses and changes nothing.
Installing adds what is missing and keeps what someone else put in the file.

### 7.7 What the agent is doing

**[linux]** The hooks above also say what the agent is doing now; no hook was
added for it. `cortland-agent-status busy` turns the payload into a **kind** and
sends that as `agent_status`'s `activity` (`src/agentactivity.h`). The command,
the file's path and the prompt never leave the hook.

`{event, kind?, id?, agent?, at_prompt?, wake?, background?, async_ms?, ms?}`:

- `event`: `turn` (a prompt, or agy's next model call: thinking), `start` or
  `end` (a tool), `wait` (the turn ended, but a background command still runs).
- `kind`: `tests`, `build`, `read`, `edit`, `command`, `tool`; on `wait` what
  still runs, if the agent lists it. Shown as "Running tests", "Building",
  "Reading the code", "Editing files", "Running a command", "Using a tool", and
  between tools "Thinking".
- `id`, `agent`: the agent's own opaque ids for the call and its subagent.
- `at_prompt`: on `wait`, from Claude Code alone: it sits at its prompt
  meanwhile, so messages can be typed there (§13.2, "Delivery"). It counts as
  `working` all the same. The agent's next report of any kind ends it.
- `wake`: on `turn`, when Claude Code began it by itself because a background
  command ended (the same hook, with a `<task-notification>` for a prompt).
- `background`, `async_ms`, `ms`: the command went to the background, would
  after so long, or took so long by the agent's own count.

A command is `tests` when it is one of the repository's configured checks
(`verify.toml`, or config.toml's `[verify]`), `cortland-ctl verify`, or a
well-known test command (`make test`, `npm test`, `pytest`, `cargo test`,
`bin/test`, …), also behind `cd x &&`, `timeout 10m` or `bash -c`. Anything
else is `build` or `command`.

| | Claude Code | Codex | agy |
|---|---|---|---|
| Tool starts | `PreToolUse`: `tool_name`, `tool_input` (`command`, `file_path`), `tool_use_id`, `agent_id` in a subagent | `PreToolUse`: the same names, plus `turn_id`. The shell is `Bash`, an edit `apply_patch` | `PreToolUse`: `toolCall` `{id, name, args}`; the shell is `run_command` with `CommandLine` |
| Tool ends | `PostToolUse`, `PostToolUseFailure`, with `duration_ms` | `PostToolUse`, which Cortland does not install | `PostToolUse`, with `toolCall` again |
| Background | `run_in_background`, `backgroundTaskId`; `Stop` lists `background_tasks` | none said | `IsDaemon`, `WaitMsBeforeAsync` |

Grok sends Claude Code's event and field names beside its own, so it's read as
Claude Code is, with its own tool names: the shell is `run_terminal_command`;
edits are `search_replace` and `write`; `read_file`, `grep` and `list_dir` read.
A subagent's event has `subagentType` and its own `session_id`, which is sent as
`agent`. A command went to the background when `isBackgrounded` is true or
`tool_response.type` is `BackgroundTaskStarted`. `Stop` lists `backgroundTasks`.

**Codex shows no line.** Without its end event nobody can tell when a tool
finished, and a new hook has to be trusted by the person in `/hooks` first, so
the helper sends no activity for it. Pi sends none either.

cortlandd tells the windows of every pane's, with what the agent is for
(`agent_work`, docs/cortlandd.md), and of a queue worker's as `queue_activity`
too (§13).

cortlandd keeps it per pane, in memory. The line goes when the tool ends, the
turn ends, the agent needs the person, or its program exits. When an end was
missed, the next tool takes its place and the older one isn't shown again.

---

## 8. Environment exported into panes

### 8.1 Variables set by the app on every pane process

Set in `TerminalViewController.startConfiguredProcess`, and added to the
terminal library's default environment:

| Variable | Value | Consumers |
|---|---|---|
| `TERM_PROGRAM` | `Cortland` | Shell-integration scripts activate only when this is set. |
| `TERM_PROGRAM_VERSION` | The app version (`CFBundleShortVersionString`) **[mac]**. Omitted if unknown. | informational |
| `CORTLAND_ENV` | `1` | Marks a process running inside Cortland. |
| `CORTLAND_PANE_ID` | The pane's id as a lowercase UUID, e.g. `0b6f3c1e-2d4a-4e8b-9f3a-5c7d1e2f3a4b` | All hooks, `cortland-ctl pane current`, telemetry, edit gate |
| `CORTLAND_SOCKET_PATH` | `$HOME/.config/cortland/cortland.sock` | All clients |
| `CORTLAND_APPROVAL_MODE` | Always `ask`. This is the fail-closed fallback. | Shell wrappers and shims |
| `CORTLAND_APPROVAL_MODE_FILE` | `$HOME/.config/cortland/approval-mode`, a file holding one word (`ask`, `auto`, `review`, `bypass`), mode `0600` | Shell wrappers and shims read it every time an agent starts. |
| `CORTLAND_SHIM_DIR` | `$HOME/.config/cortland/shims` (holds `claude`, `codex`, `agy`, and `grok` shims, mode `0755`) | The worker launch script prepends it to `PATH`. |
| `CORTLAND_PROOF_DIR` | **[linux]** The pane's proof folder, `$XDG_RUNTIME_DIR/cortland/proof/<pane id>` (else under the cache folder, or on a managed remote host `~/.local/share/cortland/remote/shell/proof/`; `/tmp/cortland-proof-<uid>/` if that's inside a repository), mode `0700`, made before the pane starts and mounted at the same path in a sandboxed pane. Empty if it can't be made. `cortlandd` deletes one unused for a week. | Agents building proof; the `codex` wrapper and shims |
| `BROWSER` | **[linux]** In a sandboxed pane only: `$HOME/.config/cortland/shell-integration/xdg-open`, a script that sends web links to `open_url` (§13.10). Not set when `[sandbox] env` passes the person's own in. | Programs that open a web page |
| `CORTLAND_ACTIVE_APPROVAL_REVIEWER` | `auto_review` or `user`. Set **only** for a `command` worker whose program is `codex` and whose argv Cortland injects approval flags into (§8.3). | `cortland-agent-status` (`ready` becomes `gated`) |

Inherited from the terminal library's defaults (**[mac]**, from SwiftTerm's
`Terminal.getEnvironmentVariables()`, which isn't in this repo; check it
against SwiftTerm before copying): `TERM=xterm-256color`,
`COLORTERM=truecolor`, `LANG=en_US.UTF-8`, and pass-through of
`LOGNAME`, `USER`, `DISPLAY`, `LC_TYPE`, `HOME`, and `PATH`. **This is from
memory of SwiftTerm, so treat it as unverified.** The Linux port should export
a sensible `TERM` for libghostty-vt and pass through the user environment.

Variables the shell integration and shims set themselves (not the app):

- `CORTLAND_SHELL_INTEGRATION_ACTIVE=1`, a guard against sourcing twice
- `__CORTLAND_COMMAND_RAN`, internal
- `CORTLAND_ACTIVE_APPROVAL_REVIEWER`, set by the `codex()` wrapper or shim
  for each launch: `user` normally, `auto_review` in `review` mode
- **[linux]** `CORTLAND_GROK_EDIT_GATE`, set by the `grok()` wrapper or shim for
  each launch: `ask` in `ask` mode with the edit gate installed, else empty
  (§6.5)

### 8.2 How the pane process is started

- Shell: the user's login shell from `getpwuid_r(getuid())->pw_shell`, or
  `/bin/bash` if that fails. argv[0] is `-<basename>`, which makes it a login
  shell.
- Working directory: the requested initial directory if it exists, else
  `$HOME`.
- Plain pane: just the shell.
- Worker pane (`pane_split` with `command`):
  `<shell> -i -c '[ -n "$CORTLAND_SHIM_DIR" ] && PATH="$CORTLAND_SHIM_DIR:$PATH"; exec "$@"' -<shellname> <argv...>`.
- `process_id` in PaneInfo is this root process's pid. **The recent-read
  cursor generation is the same pid** (§10.2).
- All IPC fds are `FD_CLOEXEC`, so the shell inherits none of them.

### 8.3 Approval flag injection for `command` workers ([app policy])

- When argv[0]'s basename is `claude` and argv doesn't already contain
  `--permission-mode`: insert
  `--permission-mode <default|acceptEdits|auto|bypassPermissions>` after the
  program name (`ask` passes `default` explicitly so Claude's own `auto` default
  cannot override it). Not when the first argument is `attach`, `logs`, `stop`,
  `kill`, `rm` or `respawn`: a flag before one of these makes it a prompt.
- When argv[0]'s basename is `codex` and argv has no approval or sandbox
  flags or reviewer override of its own: insert the mode's flags, such as
  `--sandbox workspace-write --ask-for-approval on-request -c approvals_reviewer=user`,
  and set `CORTLAND_ACTIVE_APPROVAL_REVIEWER`.
- **[linux]** With `CORTLAND_PROOF_DIR` set, the `codex` wrapper and shims also
  let Codex's own sandbox write there: `--add-dir <folder>` in `auto` and
  `review`. In `ask`, whose read-only sandbox takes no extra folders,
  `--sandbox read-only` becomes `-c sandbox_mode="read-only"` with a permission
  profile, `cortland-ask`: `:root` read, the folder write. A Codex that doesn't
  know profiles stays read-only.
- Pi has no built-in tool-approval mode (`--approve`/`--no-approve` only govern
  project-local `.pi/` trust at startup, not tool calls), so Cortland does not
  wrap `pi` with approval flags. Its `edit`/`write` calls still take the edit
  gate (§6.2), so the mode governs Pi file edits; its shell commands are never
  gated.

For the exact mode-to-flags tables, see `ShellIntegration.swift` (the wrappers
and shims) and `AgentIntegrationInstaller.codexApprovalFlags`.

### 8.4 Shell integration (what the server parses from pane output)

These are emitted by `~/.config/cortland/shell-integration/cortland.{zsh,bash}`:

| Sequence | When | Server use |
|---|---|---|
| `ESC ]7;file://<host><path> ESC \` | Each prompt and each `cd` | The pane's directory, shown as `cwd` |
| `ESC ]133;A ESC \` | Prompt drawn | Prompt navigation |
| `ESC ]133;C;<base64 of command line> ESC \` | Command starts (preexec) | Starts a command record. The base64 is decoded as UTF-8 and trimmed. |
| `ESC ]133;D;<exit code> ESC \` | Command ends (precmd, only when a command ran) | Finishes the record. Emits a `command` event. **Resets the agent detector to `idle`.** |

The regex for 133 is `\x1b\]133;([A-Za-z])(?:;([^\x1b\x07]*))?(?:\x1b\\|\x07)`.
A `D` without a numeric parameter means exit code 0.

---

## 9. Pane ids and pane records

### 9.1 Ids

- Pane and tab ids are UUIDv4 values. They are **always emitted in lowercase,
  hyphenated, 36 characters**, for example
  `0b6f3c1e-2d4a-4e8b-9f3a-5c7d1e2f3a4b`. This applies to `pane_list`,
  `CORTLAND_PANE_ID`, and events.
- Input ids are accepted in either case (Swift `UUID(uuidString:)`). The
  `events` pane filter is lowercased before it is compared.
- A pane id stays the same for the pane's whole life, including when its
  process restarts. A new pane gets a new id. Ids are not kept across app
  relaunches.
- The MCP schema describes ids as "Opaque pane ID". Clients never build them.

### 9.2 PaneInfo (in `pane_list`, `pane_current`, `pane_split`, `pane_focus`)

| Key | Type | Presence | Meaning |
|---|---|---|---|
| `pane_id` | string | always | lowercase UUID |
| `tab_id` | string | always | lowercase UUID of the tab holding the pane |
| `type` | string | always | `terminal`, `editor`, or `uncommitted_changes` |
| `cwd` | string | omitted if unknown | The pane's resolved directory: the pane model's `currentDirectory`, else the terminal's OSC 7 or polled directory, unless that is empty or `~`. |
| `focused` | bool | always | True only when this is the active pane of its tab **and** its tab is the active tab. |
| `agent_status` | string | always | `idle`, `working`, `ready`, or `done` (§5.1). Non-terminal panes report their model default, `idle`. |
| `process_id` | int | omitted when the pid is 0 or unknown (for example non-terminal panes) | The pid of the pane's root process (shell or worker) |
| `sandboxed` | bool | always (Linux) | Whether the pane runs inside a bwrap sandbox. |
| `sandbox_root` | string | when sandboxed (Linux) | The workspace mounted read-write in it. |

```json
{"pane_id":"0b6f3c1e-2d4a-4e8b-9f3a-5c7d1e2f3a4b","tab_id":"7d2e4f60-1a3b-4c5d-8e9f-0a1b2c3d4e5f","type":"terminal","cwd":"/home/u/proj","focused":true,"agent_status":"ready","process_id":48213}
```

Limits: at most **20 tabs** and **16 panes per tab**.

---

## 10. Pane text semantics (`pane_read`, `wait_output`)

### 10.1 `source: "visible"`

- The text is the **bottom 12 rows of the screen** (rows `max(0, rows-12)` to
  `rows-1` of the current viewport). It is not the whole screen.
- Each row has trailing spaces trimmed. Rows are joined with `\n`. Blank rows
  are **kept**.
- On the cursor's row, dim or faint "ghost" suggestion text after the cursor
  (an autosuggestion) is wrapped as `⟦suggested, not typed: <text>⟧`. The
  rules for spotting a ghost run are in `Terminal/GhostText.swift`.
- `lines`, if given, keeps the last N of those `\n`-separated rows.

### 10.2 `source: "recent"` and the `since` cursor

The server keeps a rolling **raw output buffer** for each terminal pane. Each
output chunk, decoded to a string, is appended exactly as it arrived, with
every escape sequence still in it. The pane tracks:

- `total`: a running count of UTF-8 bytes ever appended. It only increases.
- `dropped`: how many leading bytes have been removed by trimming.
- The rule `dropped + buffer.utf8.count == total` always holds.
- Trimming: when the buffer grows past 80,000 UTF-8 bytes, keep its last
  64,000 Characters.
- `generation`: the pid of the pane's root process.

**Cursor format:** `"<generation>:<total>"`, two decimal integers such as
`"48213:91234"`. The reply carries the cursor as of read time.

**Parsing a `since` value:** split it once on `:`. Both halves must be
integers, `generation` must equal the current one, and the offset must be at
least 0. If any of that fails, the cursor is stale. It is also stale if
`offset < dropped` or `offset > total`.

Reads:

| Situation | `text` | `truncated` |
|---|---|---|
| No `since`, main screen | A dump of the emulator's **main-screen buffer** (scrollback plus screen, already interpreted, with no escape sequences), trailing blank rows dropped, then capped at the last `lines` rows | absent |
| Stale `since`, main screen | Same as above | `true` |
| Valid `since`, main screen | The raw buffer from `offset` to the end. CSI sequences (`\x1b\[[0-9;?]*[ -/]*[@-~]`) are removed first, then OSC sequences (`\x1b\][^\x07\x1b]*(?:\x07\|\x1b\\)`). Each `\r` run is collapsed: per line, keep the last non-empty part written after a `\r`. Then keep the last `lines` lines. | absent |
| No `since` or stale `since`, **alternate screen active** (a full-screen TUI) | The main-screen buffer dump (the history from before the TUI started) followed by the current alternate-screen frame. Both have trailing blank rows dropped. The cap is applied after joining, so a small `lines` keeps the frame. | `true` only if the cursor was stale |
| Valid `since`, alternate screen active | If `offset >= total` (nothing new): `""`. Otherwise the **whole current alternate-screen frame**, trailing blank rows dropped, capped. This is not a delta. | absent |

A stale cursor is **never an error**. The cursor still moves forward with the
raw stream while a TUI is running, so callers can tell *that* output arrived
even though they can't tell *what* changed.

### 10.3 `wait_output` matching

1. **Already present?** If `match` is a substring of the CSI-stripped raw
   buffer (OSC sequences **not** removed, `\r` not collapsed) or of the
   visible text (§10.1), reply `matched:true` right away.
2. Otherwise register a streaming matcher seeded with the last
   `match.count - 1` Characters of the CSI-stripped buffer. Each new output
   chunk is CSI-stripped and fed through as `carry + chunk`, where `carry`
   holds the last `match.count - 1` Characters. So a match that spans two
   chunks is still found.
3. The comparison is a case-sensitive Swift `String.contains`, which compares
   by grapheme cluster.

### 10.4 Command records (`format: "json"`)

- A record starts at OSC 133 `C`, which carries the command line, and ends at
  `D`, which carries the exit code. Duration is the time from `C` to `D`.
- The output collected between them is capped at 256,000 Characters. Chunks
  that arrive while the **alternate screen** is active are dropped.
- When the record finishes, its output has OSC and then CSI sequences removed
  and surrounding whitespace trimmed.
- At most 100 records are kept per pane, and at most 2,000,000 output
  Characters in total. Past that total, the oldest records except the newest
  are cut down to their last 8,000 Characters.
- A `D` without a preceding `C` produces a status (and a `command` event) but
  no record.
- Output framing is accurate only to within about 100 ms, because detection
  output is coalesced on that interval.

---

## 11. Ambiguities and suspected bugs

1. **Edit-gate hang-up detection after a half-close** (§6.3). The reference
   server appears to treat the client's `SHUT_WR` as a hang-up and withdraw
   the parked request at once. On Linux, use `POLLHUP` only.
2. **OSC 666 payload in `engine-checklist.md`** (`666;state=busy;agent=pi`)
   doesn't match what any emitter writes (`666;vte.ext.cortland.agent=<token>`).
   §5.3.
3. **Bytes after the first newline** in a request make the JSON fail to
   parse in the reference server. Parse up to the first `\n` instead. §1.4.
4. **Integer keys sent with a fractional part** (`10.0`): whether they are
   accepted depends on the Foundation version. §2.1.
5. **`pane_focus`** doesn't appear to switch the active tab. Check what the
   UI does. §3.13.
6. **`command` event's `command` field.** It is read from the pane's newest
   record. A `D` with no `C` makes no new record, so the event would carry the
   *previous* command's text.
7. **Relative paths from Pi** make `show_diff` fail with invalid arguments,
   so Pi fails open without asking anyone. §6.2.
8. **Pi extension drift.** The script-installed and app-installed Pi
   extensions handle different events (§7.3). The script installer also skips
   the telemetry hooks for Claude Code and Codex (§7.1).
9. **SwiftTerm's default environment** (`TERM`, `LANG`, and so on) wasn't
   verified, because the library source isn't in the repo. §8.1.
10. **`new_tab` with an invalid `cwd`** is accepted silently, while
    `pane_split` and `worktree_*` reject one. This is deliberate in the code,
    but inconsistent. Keep it as is for compatibility.
11. **Socket takeover.** On startup the server unlinks any socket already at
    the path without checking it, so two instances fight over it. §1.2.
12. **Length limits are counted in Characters** (grapheme clusters), not
    bytes: `text` ≤ 1,000,000, `match` ≤ 16,384, `since` ≤ 128, argv elements
    ≤ 32,768, branch ≤ 255, events `type` truncated to 64. A C++ server
    counting code points or bytes will differ only for unusual input. If in
    doubt, count code points, which is less strict for combining sequences.
13. **The two installers can disagree** on which hook events are present
    (§7.1). Any hook entry that runs `cortland-agent-status` counts as
    installed. The app's reconcile at launch is meant to align them.

---

## 12. Minimum compatible server checklist

To get `cortland-ctl`'s pane commands, the agent-status hooks,
telemetry, and the edit gate working without changes:

**Transport**

- [ ] Listen on `AF_UNIX SOCK_STREAM` at `$HOME/.config/cortland/cortland.sock`. The directory is `0700` and the socket `0600`. Remove a stale socket on start and remove the socket on exit.
- [ ] Reject peers with a different uid (`SO_PEERCRED`) by closing silently. Set `FD_CLOEXEC` on all IPC fds.
- [ ] Ignore `SIGPIPE`, or use `MSG_NOSIGNAL`. Fire-and-forget clients close before the reply is written.
- [ ] Read one request line: stop at `\n` or EOF, allow 10 s for it, cap at 16 MiB (then drain the remainder and send the size error). Accept a client that half-closes without a newline.
- [ ] Reply with one JSON line and close. Omit nil keys. Use the exact error strings in §2.3.
- [ ] Handle connections concurrently, so a blocked `wait_*` or `show_diff` doesn't stall anything else.

**Pane commands** (`cortland-ctl pane …`, `wait …`, and MCP)

- [ ] `ping`
- [ ] `pane_list` and `pane_current` (`pane_id` optional, defaulting to the focused pane), returning PaneInfo exactly as in §9.2 with lowercase UUIDs and the `{"ok":true,"result":{…}}` envelope.
- [ ] `pane_split` with `direction` required (`right`/`horizontal`/`down`/`vertical`), `cwd`, `command` argv, `focus` (default true), and `worktree` (§3.12). Enforce the pane limit and return the new PaneInfo.
- [ ] `pane_focus` and `pane_close`, including the refusal to close the last pane.
- [ ] `pane_send_text` (raw), `pane_run` (text as a paste, bracketed under DECSET 2004, then 150 ms, then `\r`, then reply), and `pane_send_key` (the key table in §3.17, which depends on DECCKM).
- [ ] `pane_read`: `visible` is the bottom 12 rows; `recent` uses the `generation:total` cursor and `truncated`; `format:"json"` returns command records (§10).
- [ ] `wait_agent_status` (targets are `idle`/`working`/`ready`/`done`; resolve right away if already there) and `wait_output` (resolve right away if already present). A timeout gives `ok:true, matched:false`; a closed pane gives `ok:false "Pane closed while waiting"`. `timeout_ms` defaults to 30000 within `1…3600000`.
- [ ] `new_tab` (drop an invalid `cwd` silently; tab cap of 20).
- [ ] `events` (§4): send `hello` first, then the sorted `agent_state` backlog unless `backlog:false`, then live `agent_state`/`command`/`diff`/`telemetry` events (and `queue` events, §4.3, from a server with the queue). Apply the `pane_id` (lowercased) and `type` filters. Treat EOF as unsubscribe and drop slow consumers. This is required by `cortland-ctl events`, `cortland-ctl wait event`, and MCP `cortland_wait_event`.
- [ ] `agent_list` (rows for panes that aren't idle).
- [ ] `worktree_list`, `worktree_remove`, and `worktree_prune`. MCP exposes these, and `pane split --worktree` relies on the same git logic.

**Agent-status hooks**

- [ ] Export `CORTLAND_PANE_ID` (lowercase UUID), `CORTLAND_SOCKET_PATH`, `TERM_PROGRAM=Cortland`, and `CORTLAND_ENV=1` into every pane (§8.1).
- [ ] Scan each pane's **raw pty output** for `ESC]666;vte.ext.cortland.agent=<token>(ESC\|BEL)`, buffering sequences split across reads. Map tokens with §5.2 and apply them to that pane.
- [ ] Implement `agent_status` (pane-addressed, the same mapping, reply `{"ok":true}`), accepting any `protocol_version` and treating `< 2` (including a missing field) as stale: warn once per pane and never reject.
- [ ] Detector essentials (§5.5): hook-authoritative mode after the first report; reset to `idle` on OSC 133 `D` and on shell exit; `done` when a worker exits; Enter or a digit moves `ready` to `working`; `gated` means `working`. Emit `agent_state` on every change, with `at` set to the time of the change.
- [ ] Parse OSC 133 `A`/`C;<b64>`/`D;<code>` and OSC 7 from the raw stream, for command records, `command` events, and `cwd`.

**Telemetry**

- [ ] `report_telemetry` (decode the `telemetry` string as camelCase `TranscriptUsage`; all `Int` keys are required) and `reset_telemetry`. Both reply `{"ok":true}` even for an unknown pane and emit a `telemetry` event.

**Edit gate**

- [ ] `show_diff`: absolute `path`, `old` and `new` required. Both empty means open the file and reply `{"ok":true}`. Otherwise park the request and reply `{"ok":true,"accepted":bool}` when the user decides. Emit `diff` events with `pending`/`accepted`/`rejected`/`withdrawn`. Set the pane to `ready` while its request is parked and back to `working` afterwards.
- [ ] Withdraw a parked request only on a real peer close (`POLLHUP`), **not** on half-close EOF (§6.3).
- [ ] On window or app close, resolve queued requests: accept everything except `always_ask` paths, which are rejected.
- [ ] A server without an approval UI yet has two compatible options. Reply `{"ok":true,"accepted":true}` at once, which approves silently. Or reply `{"ok":false,"error":…}` at once, which makes both clients fall back to the agent's own permission prompt. Never leave the request unanswered: the hook would block for up to 600 s.

**Optional** (only `cortland-ctl` subcommands use these)

- [ ] `show_diff` open-file mode and the legacy `agent_ready`/`agent_busy`/`agent_done`/`agent_idle` verbs (set the tab badge and reply `{"ok":true}`).

---

## 13. Linux additions

The Linux server accepts everything above unchanged. It also accepts the
following, which the Mac server doesn't. A client that uses them works only
against the Linux app; nothing a Mac client sends changes meaning.

### 13.1 Pane names and short ids, in place of a pane's id

A terminal pane can have a **name**: at most 64 Characters, trimmed, with no
control or format characters, not shaped like a UUID, not one Cortland uses
itself (below), and **unique across the window** (compared ignoring case).
Names are kept in the saved session, so they survive a restart.

Wherever these actions take `pane_id`, the value may be a **pane id, a pane
name, or a tab title**: `pane_current`, `pane_split`, `pane_focus`,
`pane_close`, `pane_send_text`, `pane_run`, `pane_send_key`, `pane_read`,
`pane_rename`, `wait_agent_status`, `wait_output`, and the `pane_id` filter of
`events`. A value that isn't a UUID is resolved in this order:

1. a task worker's id (§13.3), ignoring case;
2. a **short id** (below), with or without its `#`;
3. a pane's name, ignoring case;
4. a tab's title (as the tab strip shows it), ignoring case, **only when that
   tab has one pane**.

A value starting with `#` is only ever a short id: when no pane has it, the
request fails with `"No pane has the short id #x"`. A bare value that is one
pane's short id and another pane's name fails rather than picking one.

**Short ids.** Every terminal pane has a short id people can read and type:
the last 3 characters of its id, shown as `#482` on the tab (a tab with one
pane) or in the pane's header (a split tab). The window makes new pane ids
end in 3 digits that no open pane's id ends with, so a new pane's short id is
always 3 digits and unique. A pane restored from a session saved before short
ids keeps its id, so its short id may have letters (`#f3a`); if two open ids
end the same way, both short ids lengthen until they differ (`#3917`,
`#1917`). A short id lasts as long as the pane, including across restarts,
since it is part of the saved id.

When nothing matches, the request fails with `"No pane or tab named \"x\""`.
A split tab fails with `"Tab \"x\" has N panes; use a pane's name or id: …"`,
listing each pane as `name (#short id)` or `#short id` alone, and
two tabs with the same title fail with
`"Several tabs are titled \"x\"; name a pane or use its id"`. Hook reports
(`agent_status`, `report_telemetry`, `reset_telemetry`, `show_diff`) take ids
only, as in §3.

**`pane_rename`** names a pane:

| Field | Type | Req | Notes |
|---|---|---|---|
| `pane_id` | string | **yes** | The pane: an id, or a name or tab title as above. |
| `name` | string | **yes** | The new name. `""` clears it. |

Reply `{"ok":true,"result":{"pane":PaneInfo}}`. Errors: `"Pane not found"`,
`"Another pane is already named \"x\" (#482)"` (with that pane's short id), and the name rules
(`"Pane names are at most 64 characters"`,
`"Pane names can't contain control characters"`,
`"A pane name can't look like a pane id"`,
`"A pane name can't look like a short pane id (\"#482\")"` for 3 to 12
digits or a `#` and 3 to 12 hex digits,
`"\"x\" is a name Cortland uses itself; pick another"` for a reserved name), and
`"\"x\" is pane #x's short id; pick another name"` when the name is another
open pane's short id. A refused rename changes nothing. A pane whose process
has exited holds no name: giving its name to another pane clears it there.

**Reserved names.** `the person`, `Cortland` and `outside Cortland` are labels
Cortland puts in a message's `from` itself (§13.2), so no pane can have one, in
any case and with any run of spaces between the words. A `task_spawn` `role`
that is one leaves the worker's pane unnamed. A pane that was given one by an
older version goes by its short id instead.

**`pane_split`** takes an optional `name` (string) for the new pane, checked
by the same rules before anything is split.

**PaneInfo** (§3.9) gains `short_id` (always; without the `#`), `name`
(omitted when unnamed) and `tab` (the tab's title, omitted when empty). **AgentInfo** (§3.10) gains `name`, omitted when
unnamed.

CLI: `cortland-ctl pane rename <pane> [name]` (no name clears it) and
`cortland-ctl pane split <pane> --name <name>`; every `<pane>` argument, and
`--pane` on `events` and `wait event`, accepts a short id, name or tab title.
MCP: `cortland_pane_split` takes `name`, and every `pane_id` argument accepts
a short id, name or tab title.


### 13.2 Workers that report back, and messages between panes

**The calling pane.** The server finds which pane a request comes from by
its process: the peer's pid from `SO_PEERCRED`, followed up the process tree
(`/proc/<pid>/stat`) until it reaches a pane's own process. It isn't taken
from the request, so it can't be claimed. A request from outside every pane
has no calling pane.

**`pane_split` with `report: true`** (bool, default `false`): the new pane
*reports to* the calling pane, and the request fails with
`"report needs the request to come from inside a Cortland pane"` when there
is none. PaneInfo then carries `parent` (the pane it reports to). When the new
pane's program ends, the parent hears once: in its live `wait_children`, or
else typed into it, as a message (below):

```
<cortland from="tests">exited 0. Last lines: 95 pass · 0 fail · Ran 95 tests across 5 files. Read more: cortland-ctl pane read tests --source recent</cortland>
```

The last lines are the last three non-blank lines of its screen, at most 300
characters. A program that couldn't start or was ended by Cortland reads
`ended without an exit code …`.

**`pane_message`** types a message into a pane, then Enter:

| Field | Type | Req | Notes |
|---|---|---|---|
| `pane_id` | string | **yes** | The receiving pane (an id, name, or tab title, §13.1). |
| `text` | string | **yes** | 1 to 100000 characters, not only whitespace. |
| `queue_draft` | string | no | The queue drawer's Send with an agent's draft in the box (Ask an agent): the item id (`q…`) whose worker `pane_id` is. When that item has a draft in (`queue_show`'s `draft`, with `text`) for the question it waits on, the message is also logged in its answers as `{by: "you", kind: "answer", text, question, drafted_by}`. Ignored from an agent's pane (sandboxed, running an agent, or a task's worker). |
| `queue_draft_by` | string | no | With `queue_draft`: whose text it was, when more than one offered some for this question: `lead` (`queue_show`'s `lead_advice`, or its draft), or a draft's `by` (`draft`'s or one of its `earlier`). It becomes `drafted_by`; a name that offered nothing logs no draft. Absent: the draft in now. |

The server writes the envelope `<cortland from="LABEL">TEXT</cortland>`,
where LABEL is the calling pane's name, else `#` and its short id (§13.1),
else `outside Cortland`. In TEXT, control and format
characters other than newline and tab are removed (CR becomes newline),
`<cortland` and `</cortland` (any case) lose their `<` to `‹`, and it is cut at
16000 characters with a marker. Reply `{"ok":true,"result":{"from":LABEL}}`,
with `held: true` and `why` when the message has to wait ("Delivery", below),
or `queued: true` and a `note` when no agent runs in the pane.

Errors: `"Pane not found"`, `"A pane can't send a message to itself"`, and
`"That pane is at a shell prompt; messages go only to a running program,
such as an agent"` (the pane must be a worker started with `command`, or have
a foreground program other than its shell).

**Delivery.** Messages to a pane are queued and typed in one at a time, each
as one paste, then Enter once the pane has shown it. The next goes once the
agent has started on that one and is back at its prompt. A message is typed
only into an agent at its prompt with nothing unsent in its input box: it waits
while the agent works, while the box may hold text nobody sent (the person's,
or an earlier message the agent never took), while someone has pressed a key
there within the last 1.5 s, and while a permission prompt or menu is on
screen. Claude Code whose turn ended with a command still running in the
background is at its prompt, though its state is `working`: messages are typed
there too. docs/cortlandd.md, "Outbox delivery", has the whole of it.

A message that waits for one of these when the reply is written has `held:
true` and `why` in it, such as "it is busy: the message goes once it finishes
its turn"; so does one behind it, for the same reason. It goes by itself later:
don't send it again. One that is being typed, or only waits its turn behind one
that is, has neither. While mail waits for unsent text in the box and the agent
is at its prompt, the pane shows a notice saying so (`mail_held`,
docs/cortlandd.md). Messages for a pane that closes are dropped. A worker's
message to its lead goes to the lead's live `wait_children` instead, when there
is one (below).

**`wait_children`** blocks until a pane's workers have news:

| Field | Type | Req | Notes |
|---|---|---|---|
| `pane_id` | string | no | The lead; defaults to the calling pane. |
| `timeout_ms` | integer | no | As in §2.4. |

Events: `{"type":"exit","exit_code":N}` when a worker's program ends,
`{"type":"message"}` when a worker sends its lead a message,
`{"type":"question"}` / `{"type":"report"}` when a task's worker asks or
reports (§13.3), and `{"type":"agent_state","state":"done"|"ready"}` when a
running worker finishes a turn or stops for input. Each carries the worker's
`pane_id`, `name` (its label), and `at`. All but `agent_state` also carry
`from` and `text`: the sender and the whole message, as its envelope would
give them (the same cleaning and 16000-character limit).

**Each exit, message, question and report reaches the lead once:**

- *A live wait on the lead* takes it, in its reply, and nothing is typed into
  the lead's pane. A wait that timed out, or whose client has disconnected,
  isn't live. With several, the one waiting longest takes it.
- *No live wait*: it's typed into the lead's pane as a message (above), and no
  later wait returns it. Until it has been typed (the lead is in the middle of
  a turn, the person has unsent text there, or no agent runs there), the
  lead's next wait takes it instead, at once, and it's then never typed.

With no running program in the lead's pane to type into, it's kept for the
next wait (the latest 100 per lead). `agent_state` events are never typed:
every live wait on the lead gets them, and with none they're kept the same
way. Reply
`{"ok":true,"result":{"matched":true,"events":[…]}}`, or `matched:false` with
no events on timeout. Errors: no lead pane, `"No workers report to that pane;
start them with report (cortland-ctl run)"`, and `"Pane closed while
waiting"`.

CLI: `cortland-ctl run [--name n] [--direction right|down] [--cwd dir]
[--worktree branch] [--focus] -- command args...` sends `pane_split` with
`pane_id` = `$CORTLAND_PANE_ID`, `focus:false`, `report:true`, and the
command, and prints `{"name","pane_id","state":"running"}` (`--bg` is
accepted and ignored). `cortland-ctl send <pane> <message>` sends
`pane_message`, and prints `Waiting: <why>. Don't send it again.` when it's
held, or the `note` when no agent runs there (nothing otherwise; it exits 0 each
time). `cortland-ctl wait children [--timeout ms] [--pane pane]`
sends `wait_children` and prints the events, exiting 1 on timeout.

### 13.3 Tasks

A task is a lead pane's job split among worker panes. Tasks live in the
running app (they don't survive a restart) and each keeps a Markdown file,
written by Cortland after every change, at `<repo>/.cortland/tasks/<id>.md`
(the lead's repository root, else its directory). The folder gets a
`.gitignore` of `*` when it's created.

**Ids.** A task id is `t` and four characters from
`abcdefghjkmnpqrstuvwxyz23456789` (no 0/1/i/l/o), drawn at random until one
is neither a live task nor an existing file; the file is then created with
`O_EXCL`, so no task ever overwrites another's file. Workers are numbered
`<task>.1`, `<task>.2`, … in the order they're started; numbers are never
reused. A worker id resolves like a pane name (§13.1), ahead of names.

**Who may do what.** The *calling pane* (§13.2) decides. Only a task's lead
starts its workers. Only a worker can `ask` or `report`, and only to its own
lead. A worker's `pane_message` may go only to its lead and the other
workers on its task (`"A worker can message only its lead and the other
workers on task tk3f9"`). Accept, close, and done come from the lead or from
any pane that isn't some task's worker (the person).

| Action | Fields | Does |
|---|---|---|
| `task_new` | `text` (the request, verbatim, required), `name` (title) | Makes the calling pane the lead; replies `{task, file}`. |
| `task_spawn` | `task`, `command` (argv, required), `role`, `text` (its part, ≤ 8000), `done_when` (≤ 4000), `brief` (bool), `name`, `direction`, `cwd`, `worktree`, `headless` (bool) | Splits beside the lead like `pane_split` with `report:true` and `focus:false`, registers the new pane as the next worker, and replies with its PaneInfo. The pane is named after the role when that name is free. With `headless` (default: config `[tasks] headless_workers`), the worker runs in cortlandd with no pane even while a window is attached; PaneInfo gains `headless: true`. It keeps its pane id, so `pane_read`, `pane_send_text`, `wait_*`, `ask`/`report` and approvals work as for a pane. Windows hear a `session_opened` StateEvent with `meta.headless: true`, list it in the Agents inbox rather than reopening it as a tab, and attach it to a pane only when asked; attaching clears `meta.headless`. `pane_split` takes `headless` too. There is no limit on how many workers a task starts. |
| `task_ask` / `task_report` | `text`, `claims` (`task_report`, a queue item's worker only: what it ran; §13.9, "What they ran") | From a worker: logs it, sets the worker's status to `waiting on lead` / `reported`, and gives it to the lead once (§13.2): in the lead's live `wait_children`, as a `question` / `report` event with the whole `text`, or else typed into the lead as `<cortland from="tk3f9.2 reviewer" task="tk3f9" kind="question|report">`. Replies `{task, delivered}`; `delivered` is true when a wait took it. A report also looks at the files the worker changed (see "Proof"). |
| `task_note` | `task` (a worker's own task when omitted), `text` | Adds to "Plan and decisions". From the task's lead, its own workers, or a caller that is no task's worker (the person); another task's worker gets `"Only the task's lead, its workers, or you can add notes to it"`. |
| `task_proof` | `proof`: `{summary, parts:[{asked, proof, kind, run?, expect?, steps?}], want?}`, `sent?` (the text `cortland-ctl proof` read, as the agent wrote it, for the person to open: "The raw material" below) | `cortland-ctl proof` (JSON on stdin; from a file in a repository, the reply also says to delete it and use `$CORTLAND_PROOF_DIR`). `summary` is one sentence; `parts` lists every part of the request in the person's words (1–50), `proof` `""` for one not proved; `kind` is `test`, `command`, `note` (default) or `screenshot`; `run` (only with `command`) is a shell command Cortland runs itself, and `expect` (only with `run`) what its exit code and output must show (see "Command proof" below); `steps` (only with `screenshot`) are what Cortland does and checks in a browser (see "Screenshot proof" below); `want` may only be `"card"`. Other keys, a part's `result`, and `asked`/`askedFrom` at the top (Cortland sets those) are ignored. Bad input fails with what's wrong. From a queue task's worker or reviewer it fails (see "Proof" below). From any other task's worker it's kept on the worker (`workers[].proof` in the task JSON, and logged as kind `proof`), and replies `{task, stored}`; from any other pane it's kept for that pane and windows hear a `proof` StateEvent `{paneId, proof}`; replies `{stored}`. Either reply adds `commands` (how many it started) and `skipped`/`maxCommands` when some were over the limit, `screenshots` (how many screenshot parts it started) and `screenshotsNote` (why none can be taken, when they can't). See "Proof" below. |
| `task_status` | `task` (the caller's task when omitted) | `{task, title, file, done, lead, workers:[{id, role, part, done_when, status, pane_id, agent_status, running, proof?, proof_asked?}]}`. `proof` is the worker's current proof, judged as the proof card judges it (`proof::results`, see "Proof for the lead" below); `proof_asked` is true once Cortland asked it for proof. Neither is ever there for a queue task. |
| `task_send_back` | `pane_id` (the worker), `text` (the feedback: the parts marked not fine with their notes, those marked fine, then the general note; just the note when no part is marked) | The proof card's Send it back, after it pasted the feedback to the worker: from the lead or the person (not a queue task's worker, not another task's worker). Logs it as `sent back`, sets a worker that `reported`, was `waiting on lead` or `accepted` back to `working`, and sets its proof aside (below). Replies like `task_status`. |
| `task_accept` | `pane_id` (the worker), `text` | Status `accepted`; logged. |
| `task_close` | `pane_id` (the worker), `force` | Closes its pane, unless it's working or waiting on an answer (without `force`). A worker alone in its tab closes with its tab. |
| `task_done` | `task`, `text` (summary), `force` | Refuses, listing why, while a worker is working or waiting on an answer; otherwise records the outcome, marks the task done, and closes every worker's pane (one alone in its tab with its tab). Worktrees stay. |

### Proof

Cortland decides how loudly a worker's finished work is shown, from its own
signals, once the worker has reported (or, for any other pane, once its turn
is done and it sent proof):

- **nothing**: no files changed (the agent's proof raises it to a line);
- **line** (default): the proof's summary, else the report's first line, then
  the checks;
- **card**: the changed files include interface files (`*.html *.htm *.css
  *.scss *.tsx *.jsx *.vue *.svelte *.qml`, `**/templates/**` and template
  extensions: `src/proof.cpp`, `interfaceGlobs`), the repository's `[proof]`
  `always` globs match one, the request or the worker's part asks for proof
  ("show me it works", "prove it", "with proof"; not a bare "show me"), the risky change alarm has a warning on the pane, or
  the proof has `want: "card"`. For a task's worker, skipping proof never
  lowers it: a card with none sent stays a card, titled "Proof ready — no
  proof sent", with the line as its text.

The agent can raise the level, never lower it. Files changed are the worker's
working tree against its oldest turn snapshot (committed changes count), kept
on the worker as `changed` once looked at. `[proof]` in `.cortland/verify.toml`
(beside `[verify]`; read whether or not its commands were allowed) has
`always = [globs]` and `never = [globs]`: `always` beats `never`; `never` takes
files off the interface list, and when it covers every changed file the risky
change signal is off too (`never = ["**"]` turns cards off for changed files).
Globs: `*` and `?` within a folder, `**` across; one without `/` matches a
file name anywhere.

When a worker reports with files changed and no proof, Cortland asks it once,
as mail `<cortland kind="proof">…</cortland>`, and sets `proofAsked` on the
worker; it never asks again. An agent working in its own pane (not a task's
worker, nor the queue's) is never asked for proof, and shows no row or card
unless it sent one. Inbox rows carry `proofLevel` (`line`/`card`),
`proofLine`, `proofWhy`, `proof` (the stored proof), `proofAsked` and
`proofAskedFrom` (below), `proofNoSite` (interface files changed, no
screenshots were taken, and `[proof]` lacks `serve` or `url`:
`proof::missingSite`; the card says how to set them), and for a card `proofTitle` ("Proof ready") and
`proofText`: the summary, then a line per part, `<mark> asked: <what> —
<judgment>` (`~ dates: test feed_dates (test) — the agent's word`, `✓ dates:
$ ./feed show 1 → exit 0 — verified`, `✗ links: not proved`), then `✗ item:
asked for, no part shows it` for each checklist item no part covers. Marks:
`✓` verified, `~` seen or the agent's word, `…` still running, `✗` the rest.

**Judging the parts** (`proof::evidence`). Each part's source (the agent's
`proof` text, or what Cortland ran: `run`, `steps`), its execution (`result`)
and the judgment are kept apart; the judgment is computed from the other two
whenever it's shown, never stored, so proofs stored before it (no `expect`, no
assertion steps) load as they were and are judged the same way:

| judgment | `evidenceName` | when |
|---|---|---|
| verified | `verified` | `run` with `expect`: every expected result held and a `contains` text that isn't in the command was found; `steps` that all worked, with an `expect` step that counts |
| seen, not checked | `observed` | it ran (or the steps worked) but nothing that counts was checked: no `expect`, `exit` only, a `contains` text from the command itself, an `expect` reading back what was typed (the typed-into field's value or text, any part of it, or text that is part of what was typed or holds it, whitespace and case aside) with no fresh document between (a `reload`, or an `open` of another page: an `open` that only changes the `#fragment` of the page that's open keeps the typing), or one that can't be judged because the output's middle was cut |
| the agent's word | `reported` | no `run` or `steps`, and `proof` isn't empty |
| not proved | `unverified` | no `run` or `steps`, and `proof` is empty |
| failed | `failed` | `failed`, `timedOut`, a different exit code, a missing or forbidden text, a step or check that didn't hold |
| couldn't run | `blocked` | `error` or `skipped` |
| still running | `pending` | `""`, `running` or `waiting` |

**Negative checks need a positive one.** A `gone` step, or a `lacks` text,
passes on any wrong page or output (an error page, a login redirect, a blank
load, the wrong program), so it counts toward verified only beside a positive
check that held and counts on the same page or output: for `gone`, an
`expect` (visible, `text` or `value`) between the same `open`/`reload`
boundaries; for `lacks`, a `contains` of the same command. Otherwise it's
shown as held but not counted, with why, and a part whose only passing checks
are negative stays unverified.

`proof::proved` is "verified". `proof::assertions` lists each expected result
(`{what, state: held|failed|unknown|notRun|pending, counts, why}`) for the card.

**What was asked** (`proof::requirementsIn`). The row's `proofAsked` is the
person's checklist, from the task, never from the agent: the top-level items
of the one list (`- `, `* `, `+ `, `1.`, `1)`, `- [ ] `; outside code fences)
(`proof::askedFor`). A task's sole worker answers for the whole `request`: its
items, then every item of the worker's `part` the request doesn't already
have (two of the part's own that read the same are both kept, and ambiguous), so a part
listing less never drops the rest; another worker gets its `part`'s.
`proofAskedFrom` is `request`, `part` or `both`. An item keeps its indented
wrapped lines and nested items (`- Export CSV` over `  and PDF` is `Export CSV
and PDF`); a line that isn't indented straight after an item may or may not
be part of it, so that text has no reliable checklist. A sole worker's request
with lists but no reliable checklist (two lists, such a line, or too many
items) leaves coverage unknown: the worker's own list, perhaps a piece of it,
doesn't stand in for it. Text with no list or more than one has
no reliable checklist: both are empty, and the card says coverage is unknown.
A plain pane has none. A part covers an item (`proof::covers`) when its
`asked` is the item (ignoring case and punctuation, except `+` and `#` in a
word, and a word's leading `-` or `--` with the flag's case: `C`, `C++` and
`C#` differ, and so do `-v` and `-V`), or has every one of the item's words but
short common ones (`the`, `a`, `to`, …), however short, and the same
negations (`not`, `no`, `never`, `don't`, …). `proof::coverage` is conservative: a part that is an
item covers only that item, never another it contains or shares words with
("Cancel must not save settings" leaves "Save settings" missing; "Export
invoices as CSV" leaves "Export invoices as PDF" missing), and a match that
fits more than one item covers none: a partial match of several, or two items
that read the same once case and punctuation are gone.

**The verdict** (`proofcard::verdict`): `Doesn't work.` when the checks failed
or can't run, or a part failed; `Not checked yet.` while the checks or a part
run; `Needs a look.` for a risky change, no proof, a part that isn't verified,
or a checklist item no part covers; `Works.` only when the checks passed and
every part is verified and every item covered; with no checklist, `Works as
far as shown.`; with no checks, `Looks done.`. The text goes on to say the
checks, the risky changes, how many parts are verified and what each kind of
short is (`1 of 3 parts verified, 1 seen but not checked, 1 only the agent's
word`), and `N of M things asked for have no part`. That coverage is
unknown is said once, under "What was asked", not in the verdict. After "Proof saved.", `cortland-ctl proof` lists
each part that can't be verified as sent (`proof::hints`); it's sent anyway.

The queue's tasks (`taskboard::isQueueTask`: `leadPane` is `queue:<root>`, or
the task has a `queueItem`; never read from the title) are left out of all of
this: their workers' and reviewers' briefs have no proof paragraph, they're
never asked, `task_proof` from one fails ("proof isn't for queue items: …")
and stores nothing, and their inbox rows carry no proof fields, so no proof
card opens for them. The queue's own `queue_accept` and `queue_send_back`
act on its items.

**Proof for the lead.** A worker's current proof is in `task_status`
(`cortland-ctl task status <task>`, the read a lead already has: a sandboxed
pane sees only tasks it leads or works on) as `workers[].proof`, judged by the
same code as the card (`proof::results`), with the person's checklist from the
task, never the worker's list:

```json
{"summary": "Saves the name", "at": "2026-12-13T14:02:11.120Z", "atMs": 1797170531120,
 "outcome": "failed", "coverage": "known", "asked_from": "request",
 "counts": {"parts": 2, "verified": 1, "observed": 0, "reported": 0, "unverified": 0,
            "failed": 1, "blocked": 0, "pending": 0, "missing": 0},
 "asked": [{"requirement": "Save the name", "state": "weak", "parts": [1]}, …],
 "parts": [{"asked": "Save the name", "kind": "command", "source": "cortland", "claim": "",
            "run": "./app show", "expect": {"exit": 0, "contains": ["Ada"]},
            "outcome": "failed", "state": "passed", "status": "exit 0", "exit_code": 0,
            "duration_ms": 41, "output": "name: \n",
            "assertions": [{"what": "output contains \"Ada\"", "state": "failed", "counts": true, "why": "…"}],
            "covers": [0]},
           {"asked": "Show it on reload", "kind": "screenshot", "steps": ["open /", "…"],
            "outcome": "verified", "state": "passed", "shots": [{"label": "Saved", "path": "/home/…/proof-shots/….png", "failure": false}], …}]}
```

`outcome` is `failed` (a part failed), `pending` (one still runs), `verified`
(every part verified, `coverage` `known` and no checklist item `missing`),
else `needs_a_look`. With `coverage` `unknown` nothing says the parts are all
that was asked, so every part verified still gives `needs_a_look`, as the card
says only "Works as far as shown.". Each part has the requirement it answers (`asked`), its
source (`agent`: the worker's word; `cortland`: what Cortland ran), its
outcome (`proof::evidenceName`), and for what Cortland ran its `state`,
`status`, `exit_code`, `duration_ms`, `error` (why it failed or didn't run),
`failed_step`, `output` (`cut` when its middle was dropped), `shots` (PNG
paths) and `assertions`. The checks aren't in it: they're the checkout's
(`verify --pane <worker> --wait`).

**Rounds.** Proof is for the work as it was when the worker sent it. A newer
`cortland-ctl proof` from the worker replaces it (results still running for the
older one are dropped when they land). A message to the worker from its lead
(`cortland-ctl send`), or from the person (no pane: the proof card's Send it
back, recorded with `task_send_back`), before it's accepted starts a new
round: the proof is set aside, the task log says "Set its proof aside…", and
neither `task_status` nor the card shows it until the worker sends proof
again; the log keeps every attempt. Cortland still asks for proof only once.
A worker's own new turns don't set it aside (it sends proof, then reports, often
in a later turn); a plain pane's proof lasts one turn (below). The proof is
saved in the task file, so it's the same after cortlandd restarts or a window
reattaches; runs it was waiting on come back `error`, "Cortland restarted
before it finished".

**Standalone proof and the queue.** Proof is for a lead's own workers
(`task spawn`, the delegate skill) and for plain panes: the agent sends it,
Cortland runs what it can and judges it, the lead reads it in `task_status`,
and the person sees the card (Merge it, Try it, Send it back). The queue is
the other way to check work, and the two don't mix: its items are checked by
the repository's checks when the worker reports, then by its reviewer and the
person in the queue panel, which has its own Accept and Send back. A queue
task's worker or reviewer can't send proof, has no card row and no `proof` in
`task_status`, and `task_send_back` refuses it.

**Command proof.** A part with `kind: "command"` and `run` is run by whoever
handles `task_proof` (cortlandd, or a window with none), through
`VerifyModel::runProofCommands`: the checks' runner, in the caller's checkout
(its repository root, else its directory), with the checks' environment plus
`CORTLAND_PROOF=1`, in the caller's sandbox when it is sandboxed (or another
sandboxed pane works in that checkout; never outside it, and not at all
without bubblewrap). The first `[proof] max_commands` (default 5) run one after
another, each stopped after `[proof] command_timeout` seconds (default 60); the
rest are `skipped`. Stored, each such part has `run`, `expect?: {exit, contains?,
lacks?}` and `result: {state, exitCode?, durationMs?, timeoutSeconds?, output?,
note?, cut?, kept?}`; `cut` is true when the middle of the output was dropped,
and `kept` then holds what the command printed that was kept, `[head, tail]`,
without the `[… cut …]` line `output` shows between them. `expect`
is `{"exit": 0–255 (default 0), "contains": text or [text…], "lacks": text or
[text…]}`, at least one key, at most 10 texts each, a `contains` text never
blank (spaces alone are in almost any output; one stored before this was
refused doesn't count); it's judged on what the
command printed: `output` when nothing was cut, else each of `kept` on its own
(never the mark, nor a text across the two), so a `contains` text missing from
a `cut` output is `unknown`, not failed, and a cut proof stored with no `kept`
finds nothing. `state` is `waiting`,
`running`, `passed`, `failed`, `timedOut`, `skipped` or `error` (couldn't run:
`note`). A proof run and the checks never run at once in one checkout: a run
that comes while that checkout's checks run is `waiting` ("Waiting for the
checks" on the card) until they finish, passed, failed or stopped, and checks
that start while a run is going wait for it. Other checkouts aren't held up.
So that both are in one process, cortlandd has a pane a local window shows
(whose checks that window runs) run its commands in that window: a
ForwardRequest `{action: "proof_run", pane_id, commands, files, timeout, atMs}` (`files`:
where each command's whole output goes, "The raw material" below),
sent only to a window that attached with `proofRuns: true`. The window says
`{kind: "proof_waiting", paneId, atMs, waiting}` as a WindowUpdate when they
start waiting and when they start, and answers with `{results: [result…]}`.
A window that goes before answering leaves the parts `error`, "the window
running it closed before it finished". Parts still `running` or `waiting`
in a task cortlandd loads when it starts again (it restarted mid-run) become
`error`, "Cortland restarted before it finished".
`output` is at most 16 KB: its head and tail at line ends, with a
`[… N KB cut …]` line between. `state` is what came of running it (`passed` is
exit 0); whether the part is verified is the judgment's (above). Results land
on the proof they were started for (matched by `atMs`; a newer proof from the
pane replaces the run), the worker's task log gets "Ran the proof's commands:"
with a `<mark> $ command → exit N (judgment)` line each, and a plain pane's
`proof` StateEvent is pushed again. `proofText` shows such a part as
`✓ asked: $ command → exit 0 — verified`.

**Screenshot proof.** A part with `kind: "screenshot"` and `steps` is run by
whoever handles `task_proof`, through `VerifyModel::runProofShots` and
`src/proofsite.h`. `steps` is 1–30 objects, each one of `{"open": "/path"}`
(a path on the site: no scheme, host or `//`), `{"click": sel}`, `{"type":
text, "into"?: sel}`, `{"wait": sel}` or `{"wait": ms}` (0–10000), `{"shot":
caption}`, `{"reload": true}` (reloads and waits for the new page to load), or
one of the checks: `{"expect": sel}` (a visible match), `{"expect": sel,
"text": t}` (a visible match whose shown text, what the person reads,
contains `t`: an input's or textarea's text (a password shows none, a button
its label), a select's chosen option labels, never their hidden values, else
the rendered text, list items included; whitespace is collapsed, so `t` can't
be blank), `{"expect": sel, "value": v}` (a visible form field, an input,
textarea or select (its chosen option's value), whose underlying value is
exactly `v`, which may be `""`: an empty field; `"value"` on anything else is
an error, refused when the proof is read if the selector names another tag,
such as `li#first`, and otherwise failing the step at once when the page's
match isn't a field), `{"gone": sel}`
(no visible match); a selector is CSS or `text=…`, never `text=` with nothing
(or only spaces or quotes) after it, which would match anything. Visible
means a box of some size, with neither the element nor an ancestor hidden,
undisplayed or at opacity 0 (`checkVisibility`), and rendered text leaves out
hidden descendants: a "Saved" toast in a transparent wrapper isn't shown, by
`#toast` or by `text=Saved`. A select's rendered text is its chosen
option labels only, so `text=Draft` doesn't find a select (or a label around
it) where Draft is an option not chosen. A check is retried until it
holds or the step's time is up, then fails the part with what the page had
(`expected #name to have the value "Ada"; it has ""`, `#x is still on the
page`). An `open` or `reload` whose document answers an HTTP error (400 or
more) fails at that step (`… answered HTTP 500`), before any later check runs. With `[proof] serve` and `url` set,
the first 5 such parts run (the rest `skipped`), only once that checkout's
verify.toml may run, as the checks decide (`VerifyModel::siteRefusal`: a
fetched file not yet allowed, or declined, is refused with "Approve this
repository's checks to let Cortland start its site" and no `site`; `serve`
is listed among the file's commands in the question, and a file with only
`serve` asks too). The file is judged as it is when the part starts, even
while the checks run on the copy they started with, and the `serve`, `url`
and `serve_timeout` used are that judged copy's, never what the caller read
earlier: a verify.toml pulled in meanwhile can't start a `serve` nobody
allowed. While that file's provenance is still being looked up the part
waits, up to 30 s, then is refused with "Cortland couldn't check this
repository's settings in time"; a newer proof from the pane drops the wait,
and the pane closing or Cortland stopping answers it with an error. `serve` starts in the
caller's checkout as a proof command would (its sandbox, refused when that
sandbox has no network or only listed hosts; the checks' environment plus `CORTLAND_PROOF=1`, its
own process group), after checking nothing answers at `url` already;
`[proof] serve_timeout` (default 60 s, 1–600) bounds the wait for `url` to
answer any HTTP response. A headless Chrome, Chromium, Brave or Edge (first
found on PATH; `CORTLAND_PROOF_BROWSER` names one, or `none`) is driven over
`--remote-debugging-pipe` with a fresh profile (a private temporary folder,
`cortland-browser-<pid>-<start>-…`) at 1280×800; each step has 10 s and each
screenshot 15 s. A screenshot that doesn't come in time fails its part with
"the screenshot timed out", and the browser dying fails the running part with
its error at once; either way the parts after it are `error` and don't run.
One pane's parts run at a time. Then the browser, the server and their process
groups are killed; groups are recorded in `$XDG_RUNTIME_DIR/cortland/proof-procs`
while they run, and ones whose Cortland died are killed the next time, and
their profile folders removed. Stored,
each such part has `steps` and `result: {state, durationMs?, note?, output?,
shots?: [{label, path, failure?}], failedStep?}`: `state` `passed`, `failed`
(`failedStep` from 0 and `note` the error; its last shot, `failure: true`, is
the page then), `error` (no serve/url, no browser, the site didn't start:
`note`), `skipped` or `running`; `output` lists errors thrown on the page.
Screenshots are PNGs under `$XDG_CACHE_HOME/cortland/proof-shots/` (removed
after 14 days). The stored proof gets `site` (the `[proof] url`, when `serve`
and `url` are set), for Try it. The task log gets "Took the proof's
screenshots:" with a `<mark> asked → result (judgment)` line each.

**The raw material.** What a proof was made from is kept as files in
`$XDG_STATE_HOME/cortland/proofs/<pane id>-<atMs>/` (`~/.local/state` when
unset; `proofs/` in Cortland's own folder on a managed remote host;
`/tmp/cortland-proofs-<uid>/` if that would be in a repository), folders 0700
and files 0600:

- `proof.json`: `sent`, byte for byte, up to 1 MB. Without it (an older
  `cortland-ctl`), or when it doesn't read as the same proof as `proof`,
  `proof` as it arrived.
- `part-<n>.txt` (from 1): all a command part printed, written as it comes. At
  64 MB it stops, and its last line says so. The card, `output` and `expect`
  still go by the capped output. None for a command that printed nothing or
  didn't run.
- `site.txt`: what `serve` printed for the screenshot parts, likewise.

The path is worked out from the pane and `atMs` by whoever needs it
(`prooffiles::directory`): it's never stored with the proof, nor read from the
agent. The card lists them below the parts with their paths
(`prooffiles::list`), as links that open the file; one that has gone is shown
as not on disk. A remote window has no list, since the files are on that host.
Run again writes beside the old output (`.new`) and takes its place once
everything has run; a run that's stopped leaves the old. The files stay while
the proof can be opened: from an open pane, its task or a kept proof. Hourly,
whoever took the proof (cortlandd, or a window with none) deletes those that
can't be, an hour or more after they last could; ones no Cortland still
running knows of go after 14 days.

`task_proof_try` (`pane_id`, `stop?`; not from a sandboxed pane) is the proof
card's **Try it**: it starts that pane's site the same way (refused the same way until allowed) and replies `{url}`
once it answers (or fails with why); with `stop` it stops it and replies
`{stopped}`. The card stops it when it closes, shows another pane's proof, or
its proof goes out of date (sent back, or a new turn), so the agent's next
proof can start the site at the same `url`. A site left running is stopped
after two hours, or when its pane closes or Cortland quits.

`task_proof_again` (`pane_id`, `root`, `proof`) is the proof card's **Run
again**: it runs the proof's commands and screenshots again in `root`, the
agent's checkout as it is now, the way the first run does (the same config,
`[proof]` trust rule, sandbox, timeouts and wait for the checkout's checks). `proof`
is the one the card shows, as stored but without its results, and is checked as
one just sent is. The reply comes once everything has run, with `{proof}`: the
proof and its new results. New screenshots go in a folder of their own. If the
pane, its task's worker or its kept proof still has the same proof (the same
`atMs`), its stored results are replaced and the task log gets "Run again from
the proof card." with the usual result lines. No turn starts or ends. `pane_id`
may be a pane that has closed. Errors:

- "Only the proof card runs a proof again; an agent sends a new one", from any
  agent's pane or a sandboxed one
- "It's already running again", "The agent's proof is still running"
- "the agent's checkout isn't here", or "That folder isn't this agent's
  checkout" for one that isn't known as that pane's
- "Nothing in this proof is run by Cortland"
- "Cortland no longer knows whether this agent ran in a sandbox, so it can't
  run its proof again": Cortland remembers who sent the newest 100 proofs, and
  whether each sender was sandboxed, through its pane closing and a takeover;
  a proof it doesn't know the sender of is never run
- "This agent ran in a sandbox that Cortland can't set up again, so its proof
  can't run again"
- "The agent sent a new proof", when one from that pane arrives meanwhile; it
  stops this run

A run going when cortlandd restarts ends, and the results from before it stay.
Without cortlandd, the window handles it the same way.

A pane that isn't a task's worker keeps only its latest proof, for the turn it
was sent in: when its next turn starts (working from done or idle, by hooks)
cortlandd drops it and pushes `proof` with an empty `proof`; the window drops
it too when the pane closes. The WindowAttachAck snapshot has `proofs`
(`{paneId: proof}`) for a window that attaches later.

**Kept proof.** A lead often accepts a worker and closes its pane seconds
after it reports, and the pane's inbox row goes with it. So when a pane
closes, cortlandd keeps its finished proof: a task's worker that has
reported (not a queue task's worker or reviewer), with the proof it sent, or
with none when Cortland called for a card anyway; or the proof a pane that
isn't a worker sent for its last turn. An entry has `id`
(`<paneId>@<closedAtMs>`), `paneId`, `closedAtMs`, `root`, `branch?`,
`name?`, `agent?` (which one ran there, by its command, as "claude"; known
when it sends the proof, as it may exit before its pane closes), `tab?` (its
tab's title), and for a worker `task`, `taskTitle`, `worker`, `role`, `report?`,
`changed`, `requestAsks`, `asked`, `askedFrom?`; and `proof`. The newest 20
are kept, newest first, through a takeover (a proof command still running
then shows as not run), until the person dismisses one: `task_proof_dismiss`
(`id`; only from outside an agent's pane) replies `{dismissed}`. Windows get
the whole list as the `kept_proofs` state event (`kept`) and in the snapshot
(`keptProofs`). In the Agents panel a worker's is a line on its lead's row,
"impl · Move the button" (role and task title), newest first, for as long as
cortlandd has the task and the lead is listed; it changes nothing else about
that row. Any other has a row of its own below the agents, "Closed · proof
kept", with the task's title, or for a plain pane its agent and tab ("Claude ·
tab Fix feeds"); an entry saved before those were recorded shows neither. A
click opens its proof card, where Send it back and Try it are off,
Run again works while its checkout is there (and updates the entry), and Merge
it only merges a worktree's branch; Dismiss (or Delete on the selected line or row) removes that one.
A plain pane's changed files aren't known once it has closed, so its entry
is a line unless the agent asked for a card. Without cortlandd, the window
keeps its own panes' the same way, for as long as it runs.

**The brief.** When the command's program is an agent CLI (`claude`, `codex`,
`pi`, `agy`, `antigravity`, `opencode`, `gemini`, `amp`, `droid`, `cursor-agent`, `copilot`), or
`brief:true`, Cortland appends one argument: a prompt naming the worker and
task, the request verbatim between `<<<` and `>>>` (cut at 20000 characters,
the rest being in the file), its part and "done when", the task file's
path, how to `ask` and `report`, and that `<cortland …>` messages don't come
from the person. `brief:false` leaves the command as given. An agent worker
must have a part.

**Statuses.** `starting`, `working`, `waiting on lead` (after `ask`, until the
lead sends it a message), `reported`, `accepted`, `exited N` / `ended`
(unless accepted), and `closed` / `accepted, closed`.

**Messages within a task** carry `task="<id>"`; the lead signs as
`<id> lead`, a worker as `<worker id> <role>`. Every message, question,
report, exit, acceptance, and note between a task's panes is logged in its
file. PaneInfo gains `task`, `worker`, `role`, and `task_status` for a
worker, and `leads` for a lead of an open task; `wait_children` events gain
`task` and `worker`.

CLI: `task new <request | -> [--title t]`, `task spawn <task> [--role r]
[--part text] [--done-when text] [--name n] [--direction d] [--cwd dir]
[--worktree branch] [--brief | --no-brief] [--headless | --pane] -- command…`, `task status
[task]`, `task note <task> <text | ->`, `task accept <worker> [message]`,
`task close <worker> [--force]`, `task done <task> [--summary text]
[--force]`, `ask <text | ->`, `report <text | ->` (`-` reads the text from
stdin).

### 13.4 Approval actions

Parked `show_diff` requests (§3.3, §6) can be listed and answered over the
control socket, so `cortland-ctl`, MCP, or a remote client can approve or
reject edits without clicking in the window. Both actions are **refused on
the sandbox socket** (`"Not allowed from a sandboxed pane: …"`), so a
sandboxed agent cannot inspect or approve its own edits.

**`approval_list`** returns every currently parked approval card:

| Field | Type | Req | Notes |
|---|---|---|---|
| `pane_id` | string | no | Filter to one pane (an id, short id, name, or single-pane tab title; §13.1). |

Reply `{"ok":true,"result":{"approvals":[…]}}`. Each item is an object:

| Field | Type | Notes |
|---|---|---|
| `id` | int | Monotonic approval id (`1`, `2`, …). |
| `pane_id` | string | The requesting pane's lowercase UUID; omitted when the `show_diff` request had no valid pane id. |
| `path` | string | Canonical absolute path of the file being edited. |
| `name` | string | File basename. |
| `directory` | string | Parent directory with `$HOME` shortened to `~`. |
| `is_new` | bool | `true` when `old` was empty. |
| `added` | int | Added line count. |
| `removed` | int | Removed line count. |
| `lines` | array | Diff lines: `{"kind":"add"|"del"|"hunk"|"ctx","text":string,"old_line":int,"new_line":int}`. |
| `always_ask` | bool | `true` when the path always asks, so nothing can be remembered for it: it matches `[approval] always_ask`, or its `..` follows a link (§3.3). |
| `reason` | string | The rule that made it ask: `ambiguous` (its `..` follows a link), `always_ask`, `ask_mode` (the mode is `ask`), `outside_project` or `no_project` (`auto` and `review`: outside the pane's project, or the pane has none). |
| `project` | string | The name of the pane's project folder; only with `outside_project`. |
| `requested_at` | string | ISO 8601 UTC with milliseconds (same format as event `at`). |

**`approval_resolve`** answers one parked request, unblocking its `show_diff`
caller:

| Field | Type | Req | Notes |
|---|---|---|---|
| `id` | int | **yes** | The parked approval id from `approval_list` or a `diff` event. |
| `accepted` | bool | **yes** | `true` to accept the edit, `false` to reject it. |
| `remember` | string | no | `"none"` (default), `"file"`, `"folder"`, or `"session"`. Ignored when `accepted` is `false`, for `always_ask` entries, or for unscoped entries with no `pane_id` (nothing is recorded). |

Reply `{"ok":true}`. Errors:

- `"No pending approval <id>"` when `id` is unknown or already resolved/withdrawn.
- `"Invalid remember value \"<v>\": expected none, file, folder, or session"` for any other `remember` string.

**`diff` event extensions.** Linux adds `id` (int, omitted for edits allowed
without parking) and `approval_pane_id` (string, omitted when unscoped) to
`diff` events (§4.2). The pane key is named `approval_pane_id` rather than
`pane_id` so pane-filtered subscribers keep not receiving `diff` events (§4.1).

CLI: `cortland-ctl approval list [--pane <pane>]` prints the `approvals`
array as JSON; `cortland-ctl approval accept <id> [--remember file|folder|session]`
and `cortland-ctl approval reject <id>` send `approval_resolve`.

### 13.5 HTTP API (`cortland-api`)

`cortland-api` is an optional helper (off by default, managed by the
`cortland-api.service` systemd user unit) that exposes the control socket over
HTTP/1.1 on a private Unix socket, intended to be published over a tailnet with
`sudo tailscale serve --bg --https=8443 unix:$XDG_RUNTIME_DIR/cortland/api.sock`
(with the path expanded; Tailscale only lets root, or an operator who can run
`sudo tailscale`, publish a Unix socket).

**Socket and peer check.** Listens on `$XDG_RUNTIME_DIR/cortland/api.sock`
(mode `0600`, parent folder `0700`; exits with an error if `XDG_RUNTIME_DIR` is
unset, never falling back to `~/.config/cortland/`). Unlinks a stale socket on
startup and unlinks on clean shutdown. Every connection is checked with
`SO_PEERCRED`: any peer whose uid is not `0` (`tailscaled`) is closed
immediately with no response.

**Request framing and limits.** HTTP/1.1 with `Connection: close`, supporting
both `Content-Length` and `Transfer-Encoding: chunked` request bodies. Request
bodies are capped at 4 MiB (`413`), and incomplete requests time out after 10 s.

**Security checks (before any route).**

- `Tailscale-User-Login` must be present and match `[remote] allowed_logins`
  (compared trimmed and lowercased), else `403`. When `allowed_logins` is
  empty, the desktop owner's login is resolved asynchronously via
  `tailscale status --json` (retried every 10 s until it succeeds); all
  requests are refused (`403`) until resolved.
- `X-Forwarded-For` (set by `tailscale serve` to the client's address) must
  be present and every comma-separated entry must be an IP address that is
  not loopback, unspecified (`0.0.0.0`, `::`), or one of this host's own
  interface addresses (`QNetworkInterface::allAddresses`, asked on each
  request; IPv4-mapped IPv6 compared as IPv4), else `403`. A request from the
  machine itself, such as a sandboxed pane reaching its tailnet name, is
  refused.
- `Origin`: if present, must match an entry in `[remote] allowed_origins`, else
  `403`. `Origin: null` is never allowed, even if listed. When
  `allowed_origins` is empty, any request carrying `Origin` is refused;
  requests without `Origin` are allowed.
- CORS: for an allowed `Origin`, `OPTIONS` preflights return `204` with
  `Access-Control-Allow-Origin: <origin>`, `Access-Control-Allow-Methods: GET, POST`,
  `Access-Control-Allow-Headers: Authorization, Content-Type`, and
  `Vary: Origin`. All other replies carry `Access-Control-Allow-Origin: <origin>`
  and `Vary: Origin`. Preflights (with or without `Origin`) need no token.
- `Authorization: Bearer <token>` (scheme case-insensitive) must match the
  device token, compared in constant time, else `401` with
  `WWW-Authenticate: Bearer`. The token is 32 random bytes in hex, kept in
  `~/.local/state/cortland/api-token` (mode `0600`, owned by the user, not a
  link; the folder is made `0700` if it isn't there), which no sandboxed pane
  mounts. `cortland-api` makes it
  on start if there is none (or replaces one others could read) and refuses
  to start if it can't; the file is read on each request, so
  `cortland-api --rotate-token` takes effect at once.
  `cortland-api --print-token` prints it, making it the first time.
- `POST` requests must have media type `application/json` (before any `;`,
  trimmed and lowercased), else `415`.

**Routes.**

| Route | Behavior |
|---|---|
| `POST /v1/command` | Body is one control-socket JSON request; forwarded asynchronously on its own connection to `cortland.sock` (`$CORTLAND_SOCKET_PATH` or `~/.config/cortland/cortland.sock`) and the socket's reply is returned unchanged (`200`). `events` and `show_diff` are refused (`400`). `wait_*` actions have `timeout_ms` capped at 600000 ms (10 minutes). |
| `GET /v1/events` | Server-Sent Events (`text/event-stream`). Opens a dedicated upstream `events` subscription per client (cap: 16 concurrent streams, else `503`), forwarding optional `pane_id` and `type` query parameters. Sends one `data: <json>\n\n` message per event and `: keepalive\n\n` every 20 s. |
| `GET /v1/health` | Returns `200` `{"ok":true,"cortland_running":true|false}`. |
| anything else | `404` `{"ok":false,"error":"Not found"}`. |

**Errors.** When Cortland is not running or refuses `cortland.sock`,
`/v1/command` and `/v1/events` return `503`
`{"ok":false,"error":"Cortland is not running"}`.

**Configuration and audit log.** Configured in `~/.config/cortland/config.toml`
under `[remote]`:

```toml
[remote]
enabled = false
allowed_logins = []
allowed_origins = []
```

Every forwarded `/v1/command` request is appended to
`~/.local/state/cortland/api.log` with UTC timestamp, login, action, and pane.

### 13.6 Agent summary (`agent_summary`)

`agent_summary` extends `agent_list` with the context a remote UI needs to
render an agent's status, last reply, and pending prompt in one call.

**Request:**

```json
{"action":"agent_summary"}
{"action":"agent_summary","pane_id":"<pane>"}
```

`pane_id` is optional and accepts a pane UUID, short id, pane name, or unique
tab title (§13.1). Without `pane_id`, `agent_summary` returns the same non-idle
agent panes as `agent_list`. With `pane_id`, it returns that single pane (or
fails with `"Pane not found"`).

**Reply:** `{"ok":true,"result":{"agents":[…]}}`. Each entry carries every
`agent_list` field (`pane_id`, `tab_id`, `tab`, `state`, `since_s`, and when
present `agent`, `cost_usd`, `name`, `worktree`) plus:

| Field | Value | Omitted when |
|---|---|---|
| `title` | Session title computed for the pane's reported session log. | No title is known for the pane's log. |
| `cwd` | The pane's working directory. | Empty or `"~"`. |
| `repo` | Basename of the pane's git repository root, else basename of `cwd`. | Neither yields a basename. |
| `branch` | The pane's current git branch. | Outside a repository or branch is empty. |
| `last_message` | Text of the last non-empty `Assistant` turn in the pane's reported session log (read asynchronously off the GUI thread), trimmed and cut to 8000 characters. | The pane has no reported session log, or the log has no assistant turn. |
| `question` | `{"text":"…","detail":"…","choices":[{"key":"1","label":"…"},…]}` parsed conservatively from the pane's visible screen: box-drawing borders stripped, last contiguous `1, 2, …` block with one cursor marker (`❯`, `›`, `>`). `text` is the question line(s); `detail` (omitted when empty) is the context block being approved (between the question and choices, or above the question when the question sits directly on the choices, up to 12 lines with internal blank lines collapsed to one, stopping at a border-only top line). | `state` is not `"ready"`, or the visible screen does not clearly match a prompt with numbered choices. |

**Sandbox socket.** Follows `agent_list` visibility (`maySee`): without
`pane_id`, only panes the caller may see are included; with `pane_id`, requests
targeting a pane the caller may not see are refused.

**CLI.** `cortland-ctl agent-summary [pane]` sends `agent_summary` and prints
the `agents` array as formatted JSON.

### 13.7 Project checks (`verify_run`)

Runs a repository's checks, the same ones Cortland runs after an agent turn
that changed files: `[verify] commands` in config.toml, or the repository's
`.cortland/verify.toml` (its commands replace the global list). A
verify.toml made on that machine (untracked, edited and not committed, or
last committed there, as a reflog's `commit` entry shows, and on no
remote-tracking ref) runs without asking; one that came from a remote, or
whose last commit no reflog shows being made there (a fetch or pull straight
into a branch, or an expired entry), runs only once the person has answered Cortland's
dialog with Allow once (until the next turn) or Always allow (for that
content: any change asks again). Each command
runs through `sh -c` in the pane's repository or worktree root, one after
another, all of them; a sandboxed agent's checks run in its sandbox.

**Request:**

```json
{"action":"verify_run"}
{"action":"verify_run","pane_id":"<pane>","wait":true}
```

| Field | Type | Required | Notes |
|---|---|---|---|
| `pane_id` | string | no | Whose repository: a pane id, short id, name, or tab title (§13.1). Without it, the calling pane; from outside a pane it fails with `"verify needs a pane: run it inside one, or name one with --pane"`. |
| `wait` | bool | no | Default `false`: reply as soon as the run starts. `true`: reply when every command has finished. |
| `full` | bool | no | Default `false`. `true`: every command, even where a queue item's change would run only its `narrow` check (docs/queue.md, "Narrowed checks"). |

A run already in progress for that root is joined rather than restarted. An
agent turn that finishes while it runs restarts it; a waiting request then
gets the restarted run's results.

**Heavy checks.** `cortlandd` lets `[queue] heavy_checks` runs (1 by default)
go at once per repository, its main checkout and every linked worktree
together (the identity is the main checkout's canonical root); the rest wait
their turn, first asked first run, and another repository isn't held up.
This is apart from `[queue] max_running`. One worktree has one run at a time:
a request for a worktree whose run waits joins it, and one whose run is going
joins that run (as above). A wait that lasts `[queue] check_wait` (`1h`;
`off`: no limit) gives up with the error `"gave up after waiting Ns for
<repo>'s heavy checks (check_wait)"`; nothing ran. A waiting `wait` request
whose client hangs up leaves the line; one without `wait` stays (the run was
asked for). `queue_status`'s `heavy_checks` shows the line.

**Reply without `wait`:** `{"ok":true,"result":{"root":"/repo","status":"running"}}`,
or, while it waits its turn, `{"ok":true,"result":{"status":"waiting","reason":"waiting for heavy checks: 1 of 1 at once in repo running (q7k2m); 1 of 1 in line, 0s so far, gives up after 3600s"}}`;
it starts when its turn comes.

**Reply with `wait`:**

```json
{"ok":true,"result":{"root":"/repo","status":"done","passed":1,"failed":1,
 "checks":[{"name":"test","command":"cargo test","state":"passed","exit_code":0,
            "duration_ms":5120,"output_tail":"…"},
           {"name":"lint","command":"cargo clippy","state":"failed","exit_code":1,
            "duration_ms":2300,"output_tail":"…"}]}}
```

`checks_wait_ms`: how long it waited for its heavy-check permit (0 for a
narrowed run, which needs none). `evidence.narrow`, only on such a run:
`{base, head, check, paths, files}`, the check that ran instead of the
commands, and the commits and number of changed files it was decided on.
`state` is `passed`, `failed`, `timed_out` (it ran past `[verify]
timeout_seconds`, 600 by default; `exit_code` is then -1) or `wait_timed_out`
(it waited for a lock past `lock_wait_seconds`, 1800 by default, and was
stopped: a busy checkout, not a failure in the code). `output_tail` is the
command's last 200 lines of output, stdout and stderr together, ANSI escapes
removed. `unchanged: true`, only on a check that passed: its last line said it
had nothing to run (docs/queue.md, "Checks that had nothing to run"). A check that waited for a lock also has `lock_wait_ms` (of
`duration_ms`), `run_ms` (the rest) and `lock` (`"build/.lock"`); `reason`
says in words how a timeout or wait ended.

Evidence, on each check: `exit_kind` (`passed`, `exit`, `crashed`,
`timeout`, `wait_timeout`, `cancelled`); `tests`, the failing tests read
from its output when its entry sets `tests = "qtest"`; `replay` when one of
them ran again alone (`{test, state, exit_code, duration_ms, output_tail}`,
the test in `CORTLAND_REPLAY_TEST`), else `replay_unavailable` saying why not;
`intermittent: true` when that replay passed (the check's `state` is still
`failed`, and `failed` counts it). Output is masked for secrets (values of
variables named like TOKEN, SECRET, PASSWORD, KEY; `password=…`,
`Authorization: …`). On the result, `evidence`: `{revision, tree,
revision_after?, tree_after?, inputs_changed?, config, environment,
environment_keys, started_ms}`: the commit (`git rev-parse HEAD`) and
working tree (a git tree id, uncommitted files included) when the run
started and ended, a sha256 of the commands (with `tests`, `replay`, the
timeout and lock budget) and of a fixed list of environment variables
(`environment_keys` names those set; no value is kept). Both are empty in a
sandboxed agent's checkout. `inputs_changed: true`: the tree or commit
changed while it ran, so the result is stale (`stale: true`, and a `note`
saying so): it isn't kept for reuse, recorded as a pass for the pane, sent
to an agent, or taken as a queue item's checks. A last pass is reused only
for the same tree and commit, commands and environment.

**Lock waits.** Each command runs with `CORTLAND_LOCK_FD`, the number of a
pipe's write end. A command about to block on a lock another process holds
writes the line `waiting <lock>` there, and `acquired <lock>` once it has it
(`bin/checkout-lock` does, for `build/.lock`). While it waits, its
`timeout_seconds` clock stands still; its waits together may last
`lock_wait_seconds`. Nothing a command prints is read for this, and one that
writes nothing to the pipe is timed as before. A queue worker whose checks
only gave up waiting isn't sent them to fix: the item goes to the person.

**Errors:** `"Terminal pane not found"`; `"That pane isn't in a git
repository"`; `"No checks for this repository: …"` when no commands are
configured; `"This repository's .cortland/verify.toml came from its remote
and hasn't been allowed: …"` when it waits for the person's answer (the
request also brings up the dialog in that window); `"Checks are off for this
repository …"` after Don't run; a parse error
in verify.toml; why a sandboxed agent's checks can't run (no bubblewrap, or
the repository isn't its sandbox's workspace); `"Checks don't run in a remote
window"`.

**Headless workers and queue workers.** `cortlandd` runs the checks of a session
with no pane, and of a queue item's worker in a tab or not, and answers for it,
window or not, on a remote host too. It can't bring up the dialog: the worker's
row in the Agents panel asks instead, and for a tab its window opens it.

**Sandbox socket.** Only for a pane the caller may drive (`mayDrive`).

**CLI.** `cortland-ctl verify [--pane pane] [--full] [--wait]` sends `verify_run` for
`$CORTLAND_PANE_ID` unless `--pane` names one, prints the result as JSON, and
with `--wait` exits 1 when any check failed.


**Checks on a queue item's base (`verify_baseline`).** cortlandd's own
ForwardRequest, refused from any client (a forwarded client request carries
its restriction or pid): `{action: "verify_baseline", pane_id (the worker's),
dir (a detached worktree of the item's pinned base commit), through (how many
of the checks, in order)}` runs the checks `pane_id`'s checkout runs, only
those allowed to run there, in `dir`, in that pane's sandbox (with `dir`
bound in, its `.git` file read-only) or plain `sh`, with the checks'
environment, timeout and lock budget, and replies `{status, passed, failed,
checks, evidence: {revision, clean, revision_after, clean_after,
inputs_changed, config, environment, environment_keys, started_ms,
sandboxed}}`: `config` is the fingerprint of all its checks, as on the
item's own result; `clean` that the worktree had no changes (untracked files
too) when they started. Nothing is replayed, reused, kept or sent. `{action:
"verify_baseline_stop", dir, why}` stops one (`{stopped}`), which then
answers with `why` as its error. When cortlandd runs the worker's checks, it
runs these itself. docs/queue.md, "The base".

**Narrowed checks (`verify_narrow`).** Also cortlandd's own, to the window
that checks the worker's pane, if one does: `{action: "verify_narrow", pane_id, base (the item's
pinned commit)}` runs the one `narrow` check that covers the change and
replies as `verify_run` does with `wait`. It fails, having run nothing, when
the change isn't shown to be covered; cortlandd then asks for the full checks
under a permit, as it does when a window doesn't know the action. Such a
check's failure is compared on the base with `{action:
"verify_narrow_baseline", narrow (the check's path), …}`, otherwise as
`verify_baseline`.

### 13.8 Risky change alarm

No control-socket action reads or ignores its warnings: they are for the
person, and an agent could otherwise silence its own. Windows and `cortlandd`
exchange them on the window control channel (`docs/cortlandd.md`, "Risky Change
Alarm"). They're also not in `agent_list` or `agent_summary`.

### 13.9 The queue (`queue_*`, experimental)

The queue (`docs/queue.md`) is a per-repository backlog of specs, one
Markdown file per item in `<repo>/.cortland/queue/<id>.md`, that `cortlandd`
runs one task each. Every action fails with `"The queue is experimental and
off: set [queue] enabled = true in config.toml"` unless that is set.

**Which repository.** `repo` (an absolute directory; `cortland-ctl queue …
--repo`) names it, else `cwd` (an absolute directory; `cortland-ctl` sends its
own), else the calling pane's directory. A worktree's queue is its main
checkout's (`git rev-parse --git-common-dir`), so either may be inside any
worktree. Outside any repository the error names the folder: from a pane,
`"No queue for this pane: its folder, <dir>, isn't in a git repository …
--repo <that repository>"`; with `repo`, `"No queue: --repo <dir> isn't in a
git repository …"`; `repo` that isn't a folder, `"--repo <dir> isn't a
folder"`. From the sandbox socket it is always the caller's workspace's
repository, found without running git (`queue::sandboxedRoot`): the workspace
itself when its `.git` is a folder; when it's a worktree, its main checkout's
only if that checkout's `.git/worktrees/<name>/gitdir`, outside the
workspace, names the workspace's `.git` back; anything else (a `.git` link
from inside the workspace, a `.git` file the main checkout doesn't confirm)
fails with `"No queue for this sandboxed pane: <why> …"`. A `repo` there
other than that repository or a folder in the workspace fails with `"A
sandboxed pane can only use its own repository's queue (<root>), not
<repo>"`; it is never followed.

**Who may do what.** From an agent's pane (the sandbox socket, a sandboxed
pane, any task's worker, or a pane running an agent) only `queue_add`,
`queue_propose`, `queue_list`, `queue_show`, `queue_status` and (unsandboxed, and not the queue's own
workers) `queue_overview` work; `queue_add` there always
makes drafts, whatever `ready` says, and replies with a `note` saying so.
Everything else fails with `"Not from an agent's pane: …"`, except
`queue_verdict`, which works only from the pane of the item's current
reviewer (and from nowhere else), and `queue_answer` / `queue_escalate`,
which work only from the item's lead's pane (its `lead`; through the sandbox
socket too), as do `queue_send_back` and `queue_accept` with `for` (a verdict's
key), and `queue_draft`, which works only from the pane Cortland asked
for a draft (`queue_ask_agent`; through the sandbox socket too). A `queue_add` from a pane running an agent (not a queue
worker's or reviewer's) records that pane as the `lead` of what it adds,
unless the text's front matter has `lead:` (a pane id or anything pane
commands resolve: name, short id, worker id; `none` for no lead; from the
sandbox socket only the caller's pane or `none`). A fix item (`fix_of`) has
its owner's lead. The reply adds `lead` when there is one. Beside it the
stack file and each item get `lead_conversation` (`claude:<id>`,
`codex:<id>`, `agy:<id>`, `grok:<id>`: from the lead pane's launch argv, else its own
telemetry's transcript path; never from the text) and, for a sandboxed lead,
`lead_workspace` (its sandbox root). When another agent takes the lead over,
`lead_discussion` keeps the first one's conversation. When a question comes and the lead's
pane is closed, exactly one other live agent pane that cortlandd launched
into that conversation (its `meta.argv`; not a task worker's or reviewer's,
and in the same sandbox workspace for a sandboxed lead) becomes the lead:
`lead` is rewritten on the stack and its unfinished items, the answers get
`{by: "Cortland", kind: "lead_moved", text: "lead moved from pane <old> to
pane <new>: same conversation", from, to, question}`, and it's asked.

**Items** come back as `{id, title, state, file, worker?, after?, after_mode?
("checks" | "merged"), paths? (planned, repository-relative), overlap? (below), stack?, done_when? (when not "verify"), order?, sandbox? (false),
created, task?, worker_id?, branch?, base?, worktree?, started?, reported?,
checks? ("pass" | "fail" | "none"), checked?, checks_detail?, reason?,
finished?, worktree_note?, auto_rounds?, commit_rounds? (reports sent
back for uncommitted changes this run), uncommitted? (files still uncommitted
when the checks ran anyway), commit_note? ("couldn't check for uncommitted
changes: …"), fixes?, fix_of?, timeout?,
budget_usd?, sandbox_allow? (paths), blocked_kind? ("question" | "prompt" |
"limit" | "sandbox" | "api_error" | "login" | "idle", while blocked), behind?, behind_text? ("behind main by
3"), waiting? (why a ready item can't start yet, a full `max_running` aside), review_by?, review?
("suggest" | "send_back" | "accept" | "off"), weakened_tests? ("allow"),
weakened_text? (the weakened tests Cortland's scan found in its change, with
file and line, or why it couldn't scan all of it), reviewer? (its worker id),
review_model? (the reviewer's model: "opus", "gemini-4-neon-medium"),
review_pending? (checks passed, its reviewer starting), review_started?, review_round?, review_head? (the commit it reviewed), verdict? ("accept" | "follow_ups" |
"send_back" | "needs_you"), verdict_label? ("accepted", "accepted with
follow-ups", "send back", "needs you"), verdict_text? (the sign-off or
feedback, on one line, at most 2000 characters), verdict_given? (what the reviewer itself said, whatever
`verdict` became: "accept" | "follow_ups" | "send_back" | "needs_you", or "none" when it gave no verdict; absent
with a `verdict` on an item reviewed before this field), verdict_held? (why what it said wasn't acted on:
"tests_removed" | "tests_unchecked" | "files_changed" | "other_checkout"), ask? (what the person is asked, in
review and theirs: `{kind ("approved" | "asks" | "send_back" | "unreviewed" | "before" (no `verdict_given`)),
headline, todo? (what to do), said? (the reviewer's own words, when it asks), why? (why it's theirs, when an
approval was held), pictures? (how many the worker left), full? (the whole review), more? (the label of the link
to it), lead? (the lead's note, whole)}`; docs/queue.md, "What you're asked"), followups? (fix item ids
the reviewer added), agent_review? ("reviewing", while the agent review
runs), accepted_by? ("you" | "agent" | "lead": who accepted it; cleared by retry),
accepted_commit? (the branch's commit when it was accepted, or a fix's commit you
accepted since with Update PR; cleared by retry),
fix_started? (when you started the fix under way on its branch, `queue_start_fix`;
cleared when you accept its commits, and by retry),
reviewed_commit? (the commit accepted before you first accepted a fix's commits:
nobody reviewed what's between it and `accepted_commit`; cleared by retry),
merge_target? (on an item the old Fix conflicts button made: the commit its worker merges in),
pr_repair? (on an item the old Repair PR button made: the PR's commit whose checks failed),
pr? (a loose item's PR URL, once `queue_stack_pr` made or found it),
published_commit?, published_at? (a loose item's: the commit origin's PR head
was confirmed to have after `queue_stack_pr`, and when; kept by retry),
lead? (its lead's pane id), lead_conversation? (its lead's agent
conversation, `claude:<id>`), lead_asked? (while blocked, or in review with a
verdict: when its question or that verdict went to the lead), lead_delivered? (with lead_asked: when the lead's agent took it,
i.e. started its turn on it; absent, it's still on its way), lead_note? (likewise:
why the question or verdict is yours and not the lead's: "The lead escalated: …",
"Not asked the lead: its pane is closed", "The lead didn't answer within 10m",
"Not sent to the lead (pane …): …", …), unsent?, unsent_pane?, unsent_note?
(Cortland's message to an agent's pane for this item that it couldn't confirm
was sent, or that waits on you: `question`, `verdict`, `answer`, `feedback` or
`proposal`, the pane, and why; until `queue_unsent_clear`, or by itself once it's
moot: the pane's input box is empty again, the question is settled, or the
item moves on), unsent_stage? (with `unsent`: `held`, never typed
and waiting on you, or `unconfirmed`, typed but not seen taken),
worker_conversation?, worker_workspace?,
reviewer_conversation?, reviewer_workspace? (the run's worker's and reviewer's
agent conversations, `claude:<id>` | `codex:<id>` | `agy:<id>` | `grok:<id>`, and their sandbox
workspaces: from the pane's launch argv, else its transcript telemetry; cleared
by retry), auto_resumes? (times this run's gone worker was resumed by itself,
`[queue] auto_resume`; cleared by retry), review_restarted? (true once this
review's gone reviewer was replaced by a fresh one), resumable? (`queue_list` only: in review or blocked, its worker's
session gone, and `queue_resume` would go), resume_note? (`queue_list` only: its
worker's session gone, and why it can't be resumed), step? (the step going on, of a started item that isn't
done or dropped: `{text ("Fixing what the reviewer found"), round, since? (when it began), less_ms? (time in it
that counts as a wait), began (the item's), progress? (while checks run, the queue's or the worker's own `verify`:
`{passed, failed, total}`, how many of them so far; for show only, absent when it isn't known)}`, so its time is now less `since` and `less_ms`, and the item's now less
`began`; docs/queue.md, "The timeline")}`. A stack file has `lead` and `lead_conversation` too. States: `draft`, `ready`, `running`, `checking`, `review`,
`blocked`, `stale`, `done`, `dropped`.

| Action | Fields | Does |
|---|---|---|
| `queue_add` | `text` (a spec, or a whole item or stack-plan file, required), `title`, `after` (array of item ids), `after_mode` (`accept` \| `checks` \| `merged`), `paths` (array, one item only: what it plans to change, repository-relative), `worker` (command line), `done_when`, `ready` (bool), `fix_of` (item id); with `fix_of` only: `tests` (array, the failing tests it's for), `distinct` or `uncertain` (a reason, one of them), `check` (bool) | A `stack: true` file becomes a stack: one item per `## ` section, each after the one before; replies `{stack, items, state, dir}`. Otherwise one item (a file's front matter is kept; only `draft` or `ready` states come in), replies `{id, state, file, stack?, after?}`. `ready` checks the ready rule (no checks in the repo needs a sentence `done_when`). `fix_of` makes a draft fix item at the end of the owner's stack (after its last item), or after the owner when it has none, and adds it to the owner's `fixes`. It's first compared with the queue's items and the default branch (docs/queue.md, "Before a fix item is added"; git and origin are asked off the event loop, so the reply waits, bounded). What's found is `checked` in the reply: `{related?: [{id, title, state, fix_of?, where ("queued" \| "branch" \| "target" \| "elsewhere" \| "unknown" \| "dropped"), tests? \| names?, summary}], commits?: [{commit, subject, tests?, files?}], new_tests?, unchecked?}`. From an agent's pane, when there's anything in `related` or `commits` and no `distinct` or `uncertain` reason naming every related id, nothing is added: `{ok: false, error (what was found and what to do), held (as "checked")}`. With one, the draft's spec ends with a "Checked before it was added" section. `check`: compares only, for anyone: replies `{held, added: false, message?, …checked's fields}`. |
| `queue_propose` | `text` (a plan: one item's spec or file, or a `stack: true` plan, required; nothing else) | A proposed plan for the person to preview (docs/queue.md, "Proposed plans"). Validated as `queue_add` would take it from this pane (the same errors), then kept as `.cortland/queue/proposals/<id>.json` (`{id, pane?, restricted?, text, created}`): no items, nothing runnable. Records the calling pane (as `queue_add` records a lead: a pane running an agent, not a queue worker's or reviewer's); a newer proposal from the same pane replaces its older one. Replies `{proposal (p…), title, phases (n), file, note, replaced? ([ids])}`. |
| `queue_proposal_add` | `id` (p…), `mode` (`check` \| `signoff` \| `overnight`), `review`, `after_mode`, `sandbox` (bool, default true), `worker`, `review_by`, `phases` (`[{worker?, review_by?}]`, by phase) | The person's Add: the plan becomes items as `queue_add` from the proposing pane would make them (what an agent may not set is left out), then the person's choices go on every item: `worker` and `review_by` per phase from `phases[i]`, else the request's, else what the plan suggested (`""` is `[queue]`'s), `sandbox`, and `review` and `after_mode` from `mode` unless given. A phase the plan has at after_mode `merged` keeps it unless `after_mode` is given. `mode` `check`: review `suggest`, after_mode `accept`; `signoff`: review `accept`, after_mode `accept`; `overnight`: review `accept`, after_mode `checks`, and every item marked ready (ready rule as `queue_add`'s `ready`; without a mode, `ready` decides). The proposing pane leads it while it's open (the plan's `lead:` still applies), else nobody. The proposal is removed and the pane gets `<cortland from="the person" proposal=… kind="proposal_added">`. Replies as `queue_add`, plus `proposal` and `mode`. Not from an agent's pane. |
| `queue_proposal_change` | `id`, `text` (optional) | Types "The person wants changes: <text>" (or "The person wants changes.") into the proposing pane (`<cortland from="the person" proposal=… kind="proposal_change">`). The proposal stays until the agent proposes again. Fails when that pane is closed. Replies `{proposal, sent: true, pane}`. Not from an agent's pane. |
| `queue_proposal_discard` | `id` | Removes the proposal. Replies `{proposal, discarded: true}`. Not from an agent's pane. |
| `queue_list` | `state`, `stack`, `refresh` | `{root, default_branch, items: [Item…], stacks: [Stack…], integration?: [Integration…], proposals?, errors?}` in panel order (`order`, then `created`). A Stack is `{id, title, items (its order), pr? (its PR URL, once `queue_stack_pr` made or found it), lead_pane?, ready?, held?, loose?}` for each stack an item listed belongs to. `lead_pane` is where its first unfinished item's questions would go now (docs/queue.md, "The lead"): `{pane, label (its name, else "#<short id>"), open (the pane is open), agent (an agent runs in it), moved? (true: the lead's own pane is closed, and this is the one other pane its conversation is open in), new_lead? (true: it can't be asked, and `queue_new_lead` can replace it), starting? (`{step ("gathering": its pane isn't open yet; "reading": its first turn), discussion (bool: the original discussion was found), items (how many it leads), since (when the step began)}` while a new lead takes over from it; from "reading", `pane` and `label` are the new one's)}`; with `open` or `agent` false, questions come to the person. Reading it moves nothing. Absent when that item has no lead, when nothing is unfinished, and for a sandboxed caller that may not see that pane. While a window or an event subscriber is connected, a `queue` event follows within about a second of it changing (the pane closed, its agent ended, its conversation opened elsewhere); the agent's working or idle isn't in it. Items of a finished run (a stack whose items are all done or dropped, or a loose item done or dropped) come without git's fields (`behind`, `behind_text`, `diff`): Past runs doesn't show them, and asking git for each on every refresh would slow the list as runs pile up; `queue_show` still has them. `proposals` lists the pending proposed plans, oldest first, each as its preview: `{id, title, stack (bool), intro?, created, pane?, pane_open (the proposing pane is still open: Change works), pane_label?, phases: [{index, title, label ("1 · title"), body, done_when, after_mode, after?, timeout?, budget_usd?, suggested: {worker?, review_by?, review?, sandbox? (false)}}], default_worker, default_reviewer, default_review, hands_off (the preselected mode), modes: [{key, label, detail, review, after_mode, ready}], choices (worker and reviewer commands whose CLI is installed), auto_reviewer ({worker command: the reviewer it gets by default})}`. `ready` is there once every phase of the stack is done and every fix of it too (accepted; dropped ones don't count). While a fix is open, a draft included, the same object is `held` instead, with `held: true`, and `pending` and `reason` on each draft in `fixes`: nothing is published from it. An accepted loose item that isn't merged has an entry too (`loose: true`, `id` the item's), by the same rule over its fixes at any depth. `ready` is the stack's review as a whole: `{branch (the newest done item's branch in the stack's order, which holds every phase before it: the branch for one PR), base (its first phase's base, else the default branch), dismissed (the stack file's `dismissed` is this branch), open_fixes (n), phases: [{id, title, label ("1 · title"), branch?, verdict?, verdict_label?, verdict_text?, review_model? (its reviewer's model), accepted_by?, accepted_commit?, finished?, evidence (files in its evidence folder), exceptions? (its `verification.exceptions`, below, less those every phase has)}], exceptions? (those every phase has), fixes: [{id, title, state, fix_of, from_review (a reviewer's follow-up), open (not done: not on `branch` yet), accepted_commit?}], commit? (the accepted commit of the item whose branch `branch` is: what a PR publishes), published_commit? (with `pr_url`: the commit origin's PR head was confirmed to have; `pr_current` is it equalling `commit`), uncommitted: [{id, label ("Phase 2 · title", or "Fix · title")}] (each phase and fix accepted with uncommitted changes left in its worktree: `worktree_note` is "left in place: it has uncommitted changes"; not on `branch`), exists (the branch is there), merged (into the default branch), pushed (git has `refs/remotes/origin/<branch>`: a local ref check, no network call; false with no `origin`), behind?, behind_text?, diff? ("+12 −3", base...branch), evidence (all phases')}`. |
| `queue_overview` | none (no `cwd`) | Every repository with open work (docs/queue.md, "Every repository"): `{repos: [Repo…], needs_you (all of them), gh (the GitHub CLI is on cortlandd's PATH)}`, by folder name. A Repo is `{root, name (its folder's), label (the same, with folders above it when another has that name: "work/api"), runner: {running, why?, paused_why?} (as `queue_status`), needs_you (what the rail's badge counts there), items: [Open…], ready?: [{id (stack or loose item), title, loose, text, pr?, integration? (with no open PR: its integration view, as in `prs`; absent until it's been looked at)}] (accepted work that waits for its PR or needs you on it), prs?: [{id (stack or loose item), title, loose, pr, integration (its integration view, as `queue_list` has it, without `items` and `evidence`, and with `fix_pane` while its fix's agent is open), known?: {integration, at?} (when it can't be asked about now, so `integration` only says to refresh: the last view that said more, and when origin and GitHub last answered), error? (why it can't)}] (the open PRs the queue made; one may be in `ready` too), proposals?: [{id, title}], errors?}`. An Open is an item not done or dropped, in panel order: `{id, title, state, stack?: {id, title}, phase?: {number, total} (a fix's: the phase it fixes), fix_of?, step? (as `queue_list`'s), needs?: {kind ("review" \| "stale" \| a `blocked_kind`), text}, unsent? (why a message of Cortland's wasn't confirmed), pr?: {url, number?, state?, checks? ("none" \| "pending" \| "pass" \| "fail"), checked_at?}}`. `pr` is its stack's or loose item's, as last known, absent once it's known to be merged or closed. `needs_you` is the number of items with `needs`, `ready` and `proposals`. Reads only: no git, no `gh`; a change is read before the answer, and a `queue` event (`{kind: "queue", root}`) says one repository changed. Refused from a sandboxed pane and from a queue worker's, reviewer's or fix's pane. |
| `queue_show` | `id`, `refresh` | `{item}`: the Item plus `integration?` (its stack's, or its loose item's, the same object `queue_list` gives for that unit), `lead_pane?` (when it has a lead: the same object as a Stack's, for this item), `head?` (the full commit id the item's branch is at now, for an item in review whose branch exists; pass it back as `queue_accept`'s `expect_commit`; not in `queue_list`), `timeline?` (its steps in order, each with how long it took, once it started or while it waits for the item it's after; docs/queue.md, "The timeline"): `{headline ("Fixing what the reviewer found · round 3 · 2h 19m so far", "Accepted · 3 rounds · 2h 18m in all"), round, began?, ended?, total_ms?, now? (as `step`), steps: [{key (the same from one look to the next), state ("done" \| "failed" (sent back, failed or stopped) \| "wait" \| "now" \| "next"), text, ms? (absent when it wasn't recorded, and on "now" and "next"), at?, since? and less_ms? (on "now", as in `step`), worker? (true on "now" when its worker is at it), doing? (then: `{text ("Running tests"), since}`, what the worker is doing, absent when its agent doesn't say, §7.7; "Running the checks" while its own `verify` runs, whatever its agent says), tests_ms? (how much of a worker's turn it ran tests, absent under a minute or when it isn't known), reason? (why, in one line), body? (the whole feedback, report, or question and answer, Markdown), checks? ([{name, state, ms?}]), who? ("lead" \| "you", who answered)}, or earlier ones folded: {key, state: "fold", text ("2 earlier rounds"), ms?, steps}]}`; an unknown `state` is to be shown as its `text`. `spec` (the body), `report` (the worker's last report), `report_claims` (the list it came with, as kept: "What they ran" below; absent without one, and once the worker works on), `answers` (the lead's answers and escalations, the fallbacks to the person and their overrules, in order: `{by ("lead" \| "you" \| "Cortland"), kind ("answer" \| "escalate" \| "fallback" \| "overrule" \| "lead_moved"), text, question?, question_at? (which question: when it was asked, from the task log, ISO with ms), reply? (an escalation's proposed reply), overrules?, drafted_by? (on your answer sent with an agent's draft), at}`, from `.cortland/queue/reports/<id>.answers.json`; a retry starts it over), `draft` while it's blocked on a question that's yours and an agent was asked to draft its answer (`queue_ask_agent`) for that question: `{by ("lead", or the worker command's short name), state ("asking" \| "in" \| "gone": its pane closed without a draft), asked_at, text?, why?, yours?, at?, earlier? (the drafts of this question before it: `[{by, text?, why?, yours?, at}]`)}`, `question_at` while it's blocked on a question (which one: the same words asked again have another), `lead_advice` while that question is yours and the lead escalated this very one: `{text (whole), background? (what followed a line "Background:"), reply? (what it proposes you send; not sent), at}`, and in review, while its verdict is yours and the lead escalated it: `{text, reply? (the feedback it proposes), at}`, `reviews` (every agent review of this run, in order: `{round, verdict, label, text (whole), said? (the reviewer's own words, when Cortland added to them in `text`), by, mode, action ("accepted" \| "sent_back" \| "for_lead" (its lead has it) \| "for_you" \| "stopped"; or, in an entry of the lead's own, `by` "lead" with an empty `verdict`: "lead_sent_back" \| "lead_accepted" \| "lead_escalated"), reply? (the feedback an escalating lead proposed), review_model? (the reviewer's model), why? (for you: why), followups?, readied?, claims?, not_shown? (the list it came with, "What they ran" below), at}`), `evidence` when its evidence folder (`.cortland/queue/reports/<id>/`) has files: `[{path (absolute), name (relative to the folder), kind ("image" \| "video" \| "text" \| "file"), size (bytes)}]`, by name, regular files only (no links), its subfolders too, at most 200, `check_attempts` (every run of its checks this item had, oldest first, from `.cortland/queue/reports/<id>.attempts.jsonl`: `{n, at, outcome ("pass" \| "fail" (a regression went to the worker) \| "not_new" (failures, none new against the base) \| "unknown" (failures the base couldn't be compared for) \| "intermittent" \| "waited" \| "stale" \| "couldnt_run" \| "none"), report, branch, base, base_commit, worktree, wait_ms, evidence?, reused?, error?, baseline?, checks}`, each check as `verify_run` gives it with `output_tail` cut to its last 16 KiB, `output_cut: true` then; `baseline` when checks failed in a way the worker could fix (docs/queue.md, "The base"): `{state ("compared" \| "reused" \| "unknown"), commit (the pinned base), why? (unknown: why), failures: [{check, test?, class ("regression" \| "baseline" \| "intermittent" \| "environment" \| "unknown"), why}], base? ({status, passed, failed, checks, evidence}: the base's result)}`; never rewritten, the oldest after the first dropped past 200), `question` while it's blocked on the worker's question (`blocked_kind` `question`, or `sandbox` when the worker asked about a denial): the whole latest question from the task log, where `reason` keeps it cut to 500 characters at a word with an ellipsis, and, while it's blocked on something in its pane (`blocked_kind` other than `question`), `screen`: the pane's last lines, such as the prompt it waits at. For a sandboxed worker, and not on the sandbox socket, `network_mode`, `refused_hosts?` and `refused_dropped?` as in `pane_sandbox_info` (§3.12a), and `denied_host?` while it's blocked on a host its sandbox refused (`reason` is "sandbox denied: <host>"; `refused_hosts` then has that host even once the pane is gone). |
| `queue_item_diff` | `id`, `path?` (one file of `files`) | The item's own changes, for a client reviewing it without the desktop: from where its branch left its base (`base...branch`, the range of the Item's `diff`) to the branch's commit. `{commit, base, files: [{path, old_path?, status, added, deleted, binary}], patch, truncated, files_total?}`. `commit` is the full commit id the diff was made from (compare it with `queue_show`'s `head`; pass it to `queue_accept` as `expect_commit`); `base` is the base branch's name, the Item's `base`. `status` is `added`, `modified`, `deleted`, `renamed` (with `old_path`) or `type_changed` (a file that became a link, say); a copied file is `added`; a `binary` file's `added` and `deleted` are 0. `patch` is git's unified diff (`a/`, `b/`), at most 512 KiB, cut after a whole line with `truncated: true`. `path` limits `patch` to that file, by its exact name (a renamed file by its new one); `files` is still the whole list. Only for a very large change is `files` cut (5000 files, or 1 MiB of paths): then `files_total` says how many there are, and `path` may still name any of them. Fails when the item has no branch, its branch or base is gone, or `path` isn't a file it changes. Read-only: no checkout, worktree or fetch, and no external diff or textconv program is run. Not from an agent's pane. |
| `queue_evidence_read` | `id`, `name` (an entry's `name` in `queue_show`'s `evidence`) | One file the item's worker saved to show its work: `{name, kind, size, mime, data}`, `data` in base64 and `size` its bytes before that. Only kinds `image` and `text`, at most 8 MiB. `mime` is `image/png`, `image/jpeg`, `image/gif`, `image/webp` or `text/plain`, by the file's extension; SVG and HTML are kind `text`, given as `text/plain`. An agent wrote the file: show it as that type and nothing else. A name that isn't listed, a path, a link (even one put in the file's place after it was listed), another kind or a larger file fails. Not from an agent's pane. |
| `queue_ready` | `id` (item or stack) | draft → ready (a stack: each draft in it). Replies `{ready: [ids]}`. |
| `queue_unready` | `id` (an item) | Move to draft: ready → draft for an item that has never started and that the runner isn't starting (decided against both as they are now; refused with why otherwise, nothing changed). Not from an agent's pane. Replies `{id, state: "draft"}`. `queue_list` marks such items `unready: true`, else `unready_note` on a ready item says why not. |
| `queue_accept` | `id`, `expect_commit?` (a full commit id: the one you were looking at, `queue_show`'s `head`) | review → done, recording the branch's commit as `accepted_commit` (read off the event loop; the reply adds it): the worker's pane closes, its task is done, and its worktree is removed if it has no uncommitted or untracked changes (the branch stays); otherwise it's left and `worktree_note` says why. Never merges. With `expect_commit`, only that commit is accepted: if the branch is at another one, or its commit can't be read, nothing is accepted, the item is unchanged, and the error names the commit expected and the one found (if any). An `expect_commit` that isn't a full commit id (40 or 64 hex digits) is refused as an invalid argument. Without it, whatever the branch is at is accepted. |
| `queue_send_back` | `id`, `text` (feedback) | review → running: `text` is typed into the same worker's pane (`<cortland from="you" kind="feedback">`). When the worker's session is gone, it's resumed first (as `queue_resume`), then the feedback is typed into its new pane; the reply waits for that pane and adds `resumed: true`. Fails when the worker has ended and can't be resumed (the reason, from `queue_resume`): retry instead. Refused while the agent review runs (`agent_review: "reviewing"`), as `queue_accept` is: `queue_decide` first. |
| `queue_send_back`, `queue_accept` with `for` | `id`, `for` (the verdict's key, as its message to the lead gives it), `text` (the feedback, or why it's done; required, under 20000 characters) | Only from the item's lead's pane, while the lead has its verdict (`lead_asked`, in review); once. Refused from any other pane (`"Only <id>'s lead decides a verdict it was sent …"`), with another key (`"That key isn't for the verdict <id> waits on now: …"`), and once the verdict isn't the lead's (`"<id>'s verdict is the person's now (…)"`, `"<id> has no verdict waiting on you (it's …)"`). Send back: as `queue_send_back`, `from="lead"`; replies `{id, state}`. Accept: only when the item's review mode is `accept` (`"Accepting <id> is the person's: escalate it."`), its branch is at the commit reviewed and no weakened tests hold it; done with `accepted_by` `lead`; replies `{id, state, branch, accepted_commit?}`. |
| `queue_decide` | `id` | While the agent reviews the item: stop its reviewer (its pane closes, the task file logs "Review stopped: you decide without the reviewer.", its reviews get an entry with `action: "stopped"`); the item stays in review and is the person's. Fails when it isn't under agent review. Not from agent panes. |
| `queue_verdict` | `id`, `verdict` (`accept` \| `follow_ups` \| `send_back` \| `needs_you`; dashes work too), `text` (required: the sign-off, the feedback, or what the person must decide; under 20000 characters), `claims` (what it ran; "What they ran", below) | Only from the pane of the item's current reviewer, while its review runs: anything else fails (`"A verdict comes only from the pane of <id>'s reviewer …"`, `"<id> has its verdict already"`, …). `follow_ups` needs a fix item of `id` added since the review started (`queue_add` with `fix_of`). The branch and worktree are compared with the item's `review_head` / `review_tree` first (git, off the event loop, so the reply waits for it): if the reviewer changed them, the verdict is recorded as `needs_you` with the text "The reviewer changed the worktree (<new commits; modified: files>), so its verdict (<label>) isn't acted on." and then the reviewer's text, nothing else happens, and the reply adds `changed` (the reason); the reviews entry has `not_acted_on: true`. Records the verdict on the item, in its reviews file and in its task log, closes the reviewer's pane, marks the follow-ups ready with `[queue] followups = "ready"`, and acts as the review mode lets (the runner, below). Replies `{id, verdict, action ("accepted" \| "sent_back" \| "for_lead" \| "for_you"), state, note? (for you: why), followups?, claims?, claims_note?}`. |
| `queue_answer` | `id`, `text` (the answer, under 20000 characters), `for?` (the question's key, as its message to the lead gives it: the reply is refused once the worker has asked another question, `"<id>'s worker has asked another question since: …"`) | Only from the item's lead's pane, while its worker's question waits on the lead (`lead_asked`): anything else fails (`"Only <id>'s lead answers or escalates its questions, from its own pane …"`, `"<id> isn't waiting on a question …"`, `"<id>'s question is the person's now (…)"`). Types the answer into the worker's pane (`<cortland from="lead" task=… kind="answer">`), logs it in the task file and the item's answers, and the item runs again. Replies `{id, answered: true}`, with `held: true` and `why` when the answer has to wait to be typed, as for `pane_message` (§13.2, "Delivery"). |
| `queue_escalate` | `id`, `text` (why it's the person's), `reply?` (the answer the lead proposes the person sends, under 20000 characters), `for?` (as `queue_answer`) | As `queue_answer`, but the question becomes the person's: `lead_note` "The lead escalated: <text>" (cut to 300 characters; `queue_show`'s `lead_advice` has all of it, and `reply`), logged, and a needs-you event (kind `question`). On an item in review whose verdict the lead has, the same for that verdict: `for` is required, `reply` is the feedback it proposes, and the event's kind is `review`. Replies `{id, escalated: true, note}`. |
| `queue_unsent_clear` | `id`, `look?`, `seen?` | Not from an agent's pane. You looked at the pane named in the item's `unsent_pane` and its input box is empty: clears `unsent`, `unsent_pane` and `unsent_note`, and lets mail go to that pane again (its input box counts as empty; a message never typed is typed once the agent is at its prompt, one typed before never again). With `look: true` nothing changes: replies `{id, seen, draft}`, what Cortland knows of the box as you look (`draft`: it may hold text). Send that `seen` with the confirm: it fails ("… Look again, then say it's empty.") when the box may hold text that came in since, yours or Cortland's. Without `seen` it fails when your own typing may be in the box. Replies `{id, cleared}` (`false`: nothing to clear). |
| `queue_overrule` | `id`, `text` (your correction) | Not from an agent's pane. Needs a lead answer in the item's answers and its worker's pane open. Types "Correction from the person, overruling the lead: <text>" into the worker's pane (`<cortland from="the person" kind="correction">`), logs it (task file, answers: `{by: "you", kind: "overrule", text, overrules}`), and answers a blocked item. Replies `{id, sent: true}`. |
| `queue_set_lead` | `id` (an item or a stack), `pane` (anything pane commands take, or `none`) | Yours (not from an agent's pane). The pane must be live, run an agent, and not be a task's worker or reviewer (`"No pane <x>: …"`, `"Pane <x> is closed"`, `"Pane <x> is <worker> of task <t>: a task's worker or reviewer can't lead"`, `"No agent runs in pane <x>: …"`). Sets `lead` (and `lead_conversation`, `lead_workspace`, from the new pane) on the stack (an item's own, or the one named) and each of its unfinished items, or on a loose item; done and dropped items keep theirs (a done loose item fails). Each item whose lead changed gets `{by: "you", kind: "lead_moved", text: "lead moved from pane <old> to pane <new>: set by you", from, to}` in its answers and its task file. A question waiting on the old lead (`lead_asked`) is asked of the new lead, or with `none` falls back to you (`lead_note` "Not asked the lead: you set the lead to none"); one already yours stays yours. Replies `{id, lead, moved: [ids], stack?, lead_conversation?, asked?: [ids re-asked], yours?: [ids now yours]}`. |
| `queue_lead_panes` | — | Yours (not from an agent's pane). The panes `queue_set_lead` takes: live, running an agent, no task's worker or reviewer. Replies `{panes: [{pane, label (its name, else "#<short id>"), short_id, tab?}]}`. |
| `queue_new_lead` | `id` (an item, or a stack: its first unfinished item's lead) | Yours (not from an agent's pane). Opens an agent that reads the original discussion and the items, and leads every unfinished item in this repository's queue that had the same closed lead (docs/queue.md, "New lead"). Replies once its pane is open: `{id, pane, items (how many), discussion (bool: it was found)}`; the lead is its once its agent runs. `lead_pane`'s `starting` says how far it is. Errors: "No worker command to start ([queue] worker)", "Couldn't write the new lead's brief", "Couldn't open an agent's pane: <why>", "<id> has a lead already". |
| `queue_ask_agent` | `id`, `another?` (bool: a second opinion, so a new pane and never the lead) | Yours (not from an agent's pane). For an item blocked on its worker's question that's yours (`lead_asked` empty), with its worker's pane open: asks for a draft of your answer. To the lead's pane when it's live and runs an agent, or the one pane its `lead_conversation` moved to (which becomes the lead, as for a question): `<cortland from="the person" task=… queue="<id>" kind="draft">` with the answers so far and the question. Otherwise a new pane: `[queue] worker` with a prompt naming its brief, `.cortland/queue/reports/<id>.draft/brief.md` (the stack's intro, the item's spec, the earlier phases' specs and reports, the answers so far, the question), a worker of the item's task with role `drafter`, sandboxed in the item's worktree with that folder read-only, below the worker's pane. The request is `.cortland/queue/reports/<id>.draft.json`. Fails while an earlier request still drafts (`"Already asked <agent>: …"`); one whose draft is in, or whose pane closed, is replaced (its pane closes; a draft that was in stays in `draft`'s `earlier`, and comes back if no pane could be opened). Replies `{id, asked ("lead" or the worker's short name), pane}` (for a new pane, once it's open). |
| `queue_draft` | `id`, `text` and `why`, or `yours` | Only from the pane `queue_ask_agent` asked for this item (else `"Only the pane Cortland asked to draft <id>'s answer sends its draft"`), only while the item is still blocked on that question and it's yours (else `"<id> doesn't wait on the question you were asked about any more …"`), and once (`"Your draft for <id> is in already …"`). `text` (under 20000 characters) needs `why` (one or two lines); `yours` (why only the person can decide, and the trade-off) has no `text`. Keeps it for `queue_show`'s `draft`, logs it in the task file, and sends a `queue` event; it doesn't unblock the item or reach the worker. A pane Cortland opened for it closes. Replies `{id, drafted: true, note}`. |
| `queue_retry` | `id`, `unsandboxed` (bool) | review \| blocked \| stale → ready: the pane closes, the task ends, a clean worktree is removed, and the next run starts on a fresh branch (`queue/<id>-<slug>-2`, …). Started items after it go stale, and their workers are told to stop. `unsandboxed` sets the item's `sandbox: false` first (after a sandbox denial). Replies `{id, state, sandbox?, sandbox_allow?}`. |
| `queue_recheck` | `id` | Yours (not from an agent's pane). review → checking: the item's checks again, on its worktree as it is, as for a report (the heavy-check permit, the base comparison), the attempt's `trigger` `"recheck"`. Refused unless it's in review with checks to run, no agent reviewing it, its worktree there with no uncommitted or untracked files, and its worker's pane open (the checks run there). What they found stays (`checks: "fail"`) until they end; their result is yours (no automatic round). Replies `{id, state: "checking", rechecking: true}`. |
| `queue_audit` | `id`? (a stack; an item, for its stack or loose item; none: the whole queue) | Whether every accepted commit reached origin's default branch (docs/queue.md, "Landed work"). Read-only, allowed from an agent's pane; asks origin and GitHub on a background thread, which can take most of a minute. `{root, scope {kind ("repository" \| "stack" \| "item"), id?, title?}, outcome ("all_clear" \| "landed_open" (some items unresolved) \| "outstanding" \| "unverified" \| "nothing_accepted"), all_clear, headline, tone, target {branch, commit?, local_default? (when this repository's differs)}, evidence {state ("fresh" \| "offline" \| "stale" \| "missing" \| "moved"), problem?, checked_at?}, counts, accepted: [{id, title, kind ("phase" \| "item" \| "fix"), unit, state, fix_of?, under_dropped?, dismissed?, accepted_commit?, status ("landed" \| "absent" \| "no_record" \| "unverifiable" \| "unknown"), how? ("ancestry" \| "pr"), why, pr_record ("recorded" \| "missing" \| "unit_missing"), prs: [url], line}], unresolved, excluded: [the same item fields, line], gaps: [{kind ("missing_unit" \| "missing_item" \| "unreadable" \| "conflict"), text}], prs: [{url, number?, units, covers: [ids], state?, base?, head?, merge_commit?, problem?, line}], missing_prs: [{unit, items, line}], next: [{text, command?, url?}], note}`. |
| `queue_merge_output` | `id` (stack or item) | Reads only; an agent's pane may ask. What the unit's merge check's running command has printed so far: `{unit, running, head?, step?, step_index?, steps?, line?, output? (its last 200 KB, tidied to plain text, secrets redacted), cut? (true when the start was dropped)}`; `running` false, and nothing else, when no command of a check is running. |
| `queue_merge_check` | `id` (stack or item), `wait`?, `cancel`? | Yours (not from an agent's pane). Runs the checks on the unit's accepted commit combined with its target's, both as they are now (origin and the PR are asked first), in a disposable detached worktree; docs/queue.md, "Merge readiness". Moves no ref, and fetches, pushes and merges nothing. Replies `{unit, candidate, started}`: `started` false when there's nothing to run (a conflict, or these two passed already) or the same check is running. `wait`: replies once it ends, with `{unit, head, target, target_branch, commit, outcome ("passed" \| "failed" \| "error"), why?, checks?, evidence?, at}`, or an error if it was stopped (cancelled, or either commit moved). `cancel`: stops it, `{unit, cancelled: true}`. Refused when nothing is accepted to merge, or the target's commit isn't here. |
| `queue_start_fix` | `id` (stack, or a loose item) | Yours (not from an agent's pane). For Fix with an agent: starts a fix on the unit's own branch (docs/queue.md, "Fix with an agent"): finds the conflict with the branch its PR goes onto, else (with a PR) the checks that failed on GitHub, asked now, and makes sure there's a worktree on the branch at the accepted commit (or, when the PR's head is that with only its base merged in, fast-forwarded to that head, which `commit` then is). Opens no pane, adds no item and pushes nothing. Replies `{unit, existing: false, worktree, branch, commit, command (`[queue] worker`), argv (that command with the brief as its last argument: run it in `worktree`), brief, target_branch, problem ("conflict" \| "checks"), conflict_files? and target_commit? (a conflict's), failed_checks? ([names])}`; while its agent's pane is open, `{unit, existing: true, pane, worktree, branch}` instead. Refused when the unit isn't ready or an open fix holds it, nothing is wrong with it, its branch already has commits from a fix you haven't accepted, a worktree on the branch has uncommitted changes (the error says where and which), a fix of it is being started or its PR is being published, the PR lacks accepted work or has somebody else's commits, or origin or GitHub can't be asked. |
| `queue_rerun_ci` | `id` (stack, or a loose item) | Yours (not from an agent's pane). For Re-run CI: asks origin and GitHub about the unit's PR again, then has GitHub re-run its failed and cancelled jobs, `gh run rerun <run> --failed -R <host/repo>` once for each GitHub Actions run with a failing check (docs/queue.md, "A check GitHub stopped"). Replies `{unit, ci (what the checks come to now: "pending" once something was re-run), runs: [the runs re-run]}`; with nothing failing any more, `runs` is empty and nothing was re-run. Fails with "Nothing was re-run: …" when the unit isn't ready or has no PR, one is under way for it, GitHub can't be asked, the PR isn't open or isn't at the accepted commit, or no failing check is a GitHub Actions job of the PR's repository; with "Re-run CI failed: <GitHub's message>" when GitHub refuses a run (the others are still re-run), which the check then carries as `rerun_error`. |
| `queue_update_branch` | `id` (stack, or a loose item) | Yours (not from an agent's pane). For Update branch: asks origin and GitHub about the unit's PR again, then has GitHub merge the PR's base into its branch, `gh api --hostname <host> repos/<owner>/<repo>/pulls/<n>/update-branch -X PUT` (docs/queue.md, "Update branch"). Replies `{unit, updating: true}`: GitHub makes the merge after it answers, so the PR is looked up often until its head moves, for 5 minutes at most, and the view's `pr` has `updating` meanwhile. Fails with "Nothing was updated: …" when the unit isn't ready or has no PR, one is under way for it, its PR is being published or a fix of it is under way, GitHub can't be asked, the PR isn't open, isn't at the accepted work (or that with only its base merged in) or isn't behind its base any more; with "Update branch failed: <GitHub's message>" when GitHub refuses, which the view's `pr` then carries as `update_error`. |
| `queue_update_base` | `id`, `expect_head`, `expect_onto` (both required) | Yours (not from an agent's pane). For `checks_explain.update`: rebases the item's branch, in its worktree, from its pinned `base_commit` onto `expect_onto`, which must be its base branch's commit now (`base`, else the default branch), from `expect_head`, which must be the branch's commit now (`git rebase --no-update-refs --onto <expect_onto> <base_commit>`, no autostash); then `base_commit` is `expect_onto` and the checks run again as `queue_recheck`'s (`trigger: "update"`). Refused, nothing changed, when either commit moved ("look again"), the worktree has uncommitted or untracked files ("Cortland never discards them"), it isn't on the branch, the item has a PR or isn't in review, an agent reviews it, another item started on its branch, its worker's pane is gone, or the base branch doesn't hold the pinned base. A conflict is aborted (`git rebase --abort`) and fails with the conflicting files and the branch's commit, unchanged. Updates and conflicts are kept in `base_updates` and logged in the task file. Replies `{id, state: "checking", rechecking: true, base_commit, head_before, head_after}`. |
| `queue_resume` | `id` | Yours (not from an agent's pane). review \| blocked → running, for an item whose worker's session is gone and whose `worker_conversation` is known: a new worker of the item's task, role `<id>`, launched in the queue's tab with the worker command's agent resume command (`claude … --resume <id>`, `codex … resume <id>`, `agy … --conversation <id>`, `grok … --resume <id>`) and, as its prompt, "Cortland restarted and your session ended. Carry on where you left off: queue item <id>, "<title>". Report with cortland-ctl report when done.", in the item's worktree and branch with its sandbox settings. Logged in the task file and the answers (`kind: "resume"`). The reply waits for the pane: `{id, state: "running", resumed: true}`. Refused with the reason when the conversation is unknown, the worktree or task is gone, the worker is live, the agent is reviewing it, a sandboxed worker's recorded workspace isn't its worktree, or a `grok` worker's conversation was begun with the item's sandbox the other way (on, now off, or off, now on). |
| `queue_allow` | `id`, `path` (absolute, existing) | After a sandbox denial: adds `path` to the item's `sandbox_allow` (mounted read-write on its runs) and retries it, as `queue_retry`. Refused for home itself, anything holding it, or `/`. Not from an agent's pane. |
| `queue_drop` | `id` (item or stack), `remove_worktree` (bool) | → dropped (a stack: everything in it not done). Closes the pane and ends the task; `remove_worktree` removes the worktree even with changes. Started items after it go stale. |
| `queue_order` | `ids` (item ids, in their new panel order) | Drag to reorder: the items get `order` 1, 2, 3, … in that order (others keep theirs). Replies `{order, changed}`. Not from an agent's pane. |
| `queue_template` | | "+ Add": writes a new spec from the template to `new-item.md` (`new-item-2.md`, …) in the queue folder and replies `{file, root}` for the editor. The folder watcher leaves it alone until it's saved with changes. Not from an agent's pane. |
| `queue_start` / `queue_stop` | | Turns this repository's runner on or off (off at first; kept across restarts). Stopping starts nothing new; workers at work carry on. Replies as `queue_status`. |
| `queue_stack_dismiss` | `id` (stack, or a loose item: its Ready for PR card) | A ready stack's card goes: the stack file records `dismissed: <branch>`. It's back (and a new `needs` event is sent) only when the stack's branch changes, a fix item accepted later. A loose item records `pr_dismissed: <branch>` instead. Fails unless the stack (or loose item) is ready: every fix accepted or dropped. Replies `{id, dismissed (the branch)}`. Not from an agent's pane. |
| `queue_stack_diff` | `id` (stack, or a loose item: its Ready for PR card) | For Open diff on the whole stack: a checkout of its branch, the worktree already on it or a new one (`worktree::ensure`, as `pane_split --worktree`). Replies `{worktree, base, branch}`; the window opens a changes pane on `worktree` against `base`. Fails unless the stack (or loose item) is ready and its branch exists. Not from an agent's pane. |
| `queue_stack_pr` | `id` (stack, or a loose item: its Ready for PR card), `preview`?, `expect_remote`?, `expect_commit`? | For Open PR / Push to PR, which you clicked; never merges. One at a time per head branch, with `queue_update_base`: a different unit targeting a busy branch waits its turn (at most 10 minutes, then it fails with nothing done), then starts over from what that one left; not run if its client is gone by then. A preview doesn't wait. It publishes the card's accepted commit (`ready.commit`), never the branch as it is later: first it checks that the branch still points at exactly that commit and that every other accepted phase and fix is in it, else it fails with why and what to do (commits added or rewritten under the same name; no accepted commit recorded: retry that item), nothing pushed. With no PR recorded: origin's branch of that name (`git ls-remote`) must be absent or an ancestor of the commit; the commit is pushed to it (leased on what origin had), read back, then an open PR for the branch (`gh pr view <branch>`) is answered (`existing: true`), else one is created onto the stack's base with `gh pr create` (title: the stack's; body: `queue::stackPrBody`, each phase with its verdict, who accepted it and its sign-off, then the fixes), `existing: false`. With a PR recorded (`pr_url`, `pr_branch`): Push to PR, which never creates: the PR is looked up by its head branch and must be the recorded one, open, from origin (not a fork) and onto the card's base; origin's head branch must be an ancestor of the commit and still the recorded `published_commit` (else "someone else pushed to it", unless a preview showed it); then that branch alone is fast-forwarded to the commit, leased. With a fix started on the unit's branch (`queue_start_fix`), an `expect_commit` that isn't the accepted commit accepts the fix's commits up to it: it must be the branch's commit now, contain the accepted one, and leave no uncommitted changes in a worktree on the branch; it's pushed, and only then recorded as `accepted_commit` (`accepted_by: you`, `reviewed_commit` the one before), so a failed push leaves the old one accepted. The reply adds `accepted_commit` and `fix_commits` (how many). `preview: true` does every check, pushes and creates nothing, and replies `{preview: true, plan ("push_and_create_pr" \| "create_pr" \| "update" \| "none"), commit, remote_head, foreign_push?, foreign_note?, …}`. `expect_remote` (origin's head as the preview showed it; "" for none) and `expect_commit` make the push fail, with nothing pushed, if either changed since; so does an open fix of the stack or loose item (a draft included), or another accepted commit, found when the queue's files are read again after a wait for the branch and right before the push; `expect_base` (where the card showed the PR going: the next step's `expect_base`) makes it fail, nothing pushed, when the PR would go anywhere else ("the PR would go onto X now, not Y as shown"). Once a request that isn't a preview ends, succeeded or failed, origin's heads and the PR (recorded or just made) are looked up again in the background (the integration view's lookups), and a `queue` event follows if they tell something new. On success the stack (on a loose item, the item) keeps the PR's identity (`pr_url`, `pr_branch`, `pr_pushed`: the local branch whose commit its head got) and, once origin was read back with it, the confirmed `published_commit` and `published_at`; `ready` then has `pr_url`, `pr_number` (from the URL, when it has one), `published_commit` and `pr_current` (`published_commit` is `ready.commit`; for records from before commits were kept, `pr_branch` is the card's branch). Needs `gh` on `cortlandd`'s PATH. A failed push fails with "Couldn't push <branch>: <git's reason>" and creates nothing. Replies `{url, existing, pushed, branch, base, pr_branch, commit, remote_head, published? (the commit origin was read back with), unconfirmed? (why it couldn't be), hooks_skipped? ("The hooks in .husky were skipped.": the push left out a pre-push hook a sandboxed agent can change)}`. A failure after the push says that in its error. Before anything is pushed or a preview answered, the commit is tried against its target branch as origin has it now (asked, and fetched if its commit isn't here; `git merge-tree`): in conflict it fails with `code: "conflict"`, `conflict_files` (paths), `target_branch` and `target_commit`, nothing pushed or created, and the unit's `candidate` says `conflict` from then on. One at a time per unit: while one is at work, another for the same `id` (a preview too) fails with `code: "publishing"` and nothing is sent, and the unit's integration view has `publishing: true`; if it fails after its caller hung up, the view has `publish_error` until the next try or accept. Not from an agent's pane. |
| `queue_status` | | `{root, running, busy, max_running, counts: {state: n}, has_checks, default_worker, review, reviewer, gh, why?, paused_why?}`. `gh`: the GitHub CLI is on `cortlandd`'s PATH (the panel shows Open PR only then). `review` is `[queue] review`, `reviewer` the default reviewer's command. `why` says why nothing is starting; `paused_why` why the runner paused itself (a worker hit a usage limit), until `queue_start`. `busy` leaves out checking items whose checks wait for a permit or a window. `integrating`, while there are any: `[{branch, label (the stack or item), state ("running" \| "waiting"), waited_ms}]`, the Open PR, Push to PR and Update operations by the branch each changes (one at a time per branch). `heavy_checks`: `{repo, limit, check_wait_secs, active, waiting, peak, granted, expired, cancelled, total_wait_ms, longest_wait_ms, tickets: [{label, worktree, state ("running" \| "waiting"), waited_ms, position?, reason?}]}` for the repository's heavy checks (§13.7), since `cortlandd` started: `peak` is the most that ran at once. |

`integration` (docs/queue.md, "Integration"): one Integration per stack with items, and per loose item that's
done or has a PR (with `stack`: that stack's only), also on its `stacks[]` entry as `integration`. Read-only:
derived from the queue files, git's ancestry here, and the kept answers of `git ls-remote --heads origin` and
`gh pr view <pr_url>`; nothing is fetched, pushed or written. `refresh: true` looks those up first (on the
request's background thread); otherwise an answer that's due is looked up in the background after the reply,
and a `queue` event follows when it tells something new. An Integration is `{unit (the stack's id, or the loose
item's), kind ("stack" | "loose"), title, status ("in_progress" | "waiting" | "not_published" | "published" |
"fix_commits" (a fix you started has commits you haven't accepted: `fix`) | "outstanding" | "merged" | "closed" | "diverged" | "unknown"), reason, next_action ("none" | "wait" | "refresh" |
"open_pr" | "push_to_pr" | "open_new_pr" | "retry" | "resolve"), accepted? {item, branch, commit?} (the newest
accepted item: what a PR publishes), published? {commit, at?} (Cortland's record), pr? {url, number?, branch
(its head branch, recorded), state?, base?, head_branch?, head? (GitHub's answer: OPEN | CLOSED | MERGED, its
base, head branch and the head's commit), mergeable?, merge_state? (its `mergeable` and `mergeStateStatus`), updating? (true: GitHub was asked to update the branch, and its merge isn't there yet), update_error? (why GitHub refused to), ci?
{state ("none" | "pending" | "pass" | "fail"), checks: [{name, state ("pending" | "pass" | "skipped" | "fail"), summary, url?, stopped? ("cancelled" | "no_runner": GitHub cancelled it or couldn't start it, its state still "fail"), runner? ("macOS" | "Linux" | "Windows", with "no_runner"), rerun_error? (why GitHub refused to re-run it)}]}
(the checks on that head, those that failed first, and of these the stopped ones last)}, base {branch, onto?, waits?, note?} (where Open PR aims, from git's
record of origin), target {branch (the default branch), local? (this repository's copy: origin/<it>, else it),
head? (origin's, when known)}, remote_head? (with a PR and origin answering: its head branch's commit there, ""
when origin has none), external_push? (origin's head isn't the published commit, or that with only the PR's base merged in), updated_head? (with status `published`: origin's head, when it's the accepted commit with only the PR's base merged in), evidence {state ("fresh" |
"stale" | "missing" | "offline": the worst of origin's and, with a PR, GitHub's), origin, github?, checked_at?,
age_secs?, error?, complete (fresh)}, fix? {tip, commits (how many), text ("1 new commit from your fix")} (commits on top of the accepted one, on a branch you started a fix on), fix_pane? (the open pane of the agent that fix was started with; a `queue` event follows when it opens or closes), fix_agent? (with `fix_pane`, what that agent is doing: {state: "working", text ("Working", "Running tests", "Running the checks", "Waiting for a checks slot"), since}, {state: "waiting", since, ended? (its turn is over; else it asked something)} or {state: "unknown"} when no hook has said; changes come as `queue_activity`), publishing? (its PR is being opened or updated now), publish_error? (that failed after its caller hung up), items: [{id, kind ("phase" | "fix"), title, state, accepted_commit?, in
("merged" | "other_branch" (in a PR merged into another branch than the default one) | "on_pr" | "published" (by the record, while origin isn't fresh) | "no" | "unknown" |
"not_accepted"), why?}] (every phase and fix not dropped, fixes of fixes included, in the stack's order),
outstanding: [the items not merged, on the PR or published]}`. A merged PR's answer is kept for good once it
names the head's commit; any other answer is fresh for 2 minutes, or 6.5 for a unit with a PR, which cortlandd
asks about by itself while it's open.

An Integration's `candidate?` (docs/queue.md, "Merge readiness"), for accepted work still to be merged: `{state
("ready" | "passed" | "unchecked" | "waiting" | "checking" | "failed" | "conflict" | "unknown"), ready (true only
for "ready"), headline, reason, tone, head (the accepted commit), target, target_branch, files? (a conflict's:
[{path, kind?, why, target?: [commits], accepted?: [commits], line}], the commits for the first 20 files), checks?
(those that failed), commit? (the combined one), checked_at?, outdated? {head, target, outcome, moved ("target" |
"accepted" | "both")} (the last check was of other commits), action? ("check" | "cancel" | "refresh" |
"start_fix"), label?,
note?, started? (checking: when its checks began, after the heavy-check wait), step?, step_index?, steps? (checking:
the verify.toml command running, its 1-based place and how many there are), line? (checking: that command's last line
of output, plain text, as last sent), expected? (waiting and checking: "The
last check took about 6 min.", from the last saved result's check times, or that it builds and tests from scratch),
last_ms? (those times added up)}`. `status` and `next_action` don't depend on it.

`overlap` (docs/queue.md, "Overlapping work"), on each open item of `queue_list` and on `queue_show`'s, when there's
another open item with no `after` order to compare it with: `{with: [{id, title, state, paths: [{path, this, other
("changed" | "planned": what this item and the other did)}] (the first 20), more? (how many others), files (the
paths in a few words), text, advice}], unknown? ([ids] whose paths aren't all known, so it can't be ruled out),
self_unknown? (why this item's own aren't), summary? (a line: what can't be told, or that none was found in what's
planned and changed so far)}`. Read-only and advice: nothing that starts an item reads it.

The next step (docs/queue.md, "The next step") is derived from an Integration on the client, the same way by
the panel, the drawer and cortland-ctl (`queue::nextStep`, src/queuenext.cpp), and isn't on the wire from
cortlandd: `{status, headline, tone ("done" | "needs" | "blocked" | "sub"), reason, pr? {label, url, branch?,
onto?, state?}, onto?, remains: [{id, kind ("phase" | "fix"), title, in, why?, line}], action ("open_pr" |
"push_to_pr" | "preview_push" | "start_fix" (in place of those three while `merge` is in conflict, and for an open PR in conflict or with a check that ran and failed) | "rerun_ci" (an open PR with checks GitHub stopped and none that ran and failed) | "go_to_agent" (in place of `start_fix` while the Integration has `fix_pane`) | "refresh" | "view_pr" | "wait" | "resolve" | "open_new_pr" | "retry" |
"publishing" | "none"), label (the button's text, "" for none), enabled, note?, problem? (`publish_error`, in words; with `rerun_ci`, why GitHub refused the last re-run), also? (beside `start_fix` for a check that failed, a second button: {action ("rerun_ci"), label, enabled, problem?}), update? (beside any of them, for an open PR with everything accepted that's behind its base: {action ("update_branch"), label, enabled, problem?}), view_url?, expect_commit? (the accepted commit; with status `fix_commits`, the fix's `tip`, which publishing accepts), expect_base?, pane? (go_to_agent's), merge? (the Integration's `candidate`; its `start_fix` is `go_to_agent` too, with `pane`), ci? (the
Integration's `pr.ci`, only while the PR's head is the accepted commit, or `updated_head`)}`. Only
`open_pr`, `push_to_pr` and `preview_push` publish (with `queue_stack_pr`, passing `expect_commit` and
`expect_base`); they're disabled without `gh`, as `rerun_ci` is. `cortland-ctl queue integration [stack|id] [--refresh] [--json]`
prints the views as text, or with `--json` as JSON with each one's `next`; it reads with `queue_list` (or
`queue_show` for an item id) and `queue_status` (for `gh`).

**Items** also carry `pane` (the worker's pane, while it exists) and
`reviewer_pane` (its reviewer's, the same) in `queue_list` and `queue_show`,
for the panel's Open and Go to pane.

**How it was verified (`verification`).** Items in `queue_list` and
`queue_show` carry `verification` (src/queueverification.h,
`queue::verification`; docs/queue.md, "The reviewer"), so every client says
the same: `{summary ("5 checks passed · reviewed by Neon · 2 files"; "" with
nothing to say), exceptions: [text] (what to know before accepting it, each
once: checks that failed or don't clear it, no checks in the repo, no agent
review when one was due, weakened tests, uncommitted changes left behind,
commits accepted after the review; [] for none), groups: [{by ("cortland" |
"reviewer" | "worker" | "not_shown"), lines: [{mark ("ok" | "bad" | "ask" |
"note"), text, open?: [what a click opens: "checks" | "review" | "evidence" |
"report"], file? (the `name` in `evidence` of the file the line is about)}]}]}`.
What an agent listed ("What they ran", below) is a line each after its
group's first, always `note`, and its gaps are in `not_shown`, starting
"Worker: " or "Reviewer: ". The summary leaves out what an exception says. `queue_list`
gives only `summary`, without the number of files, and `exceptions`: it
reads no report or evidence folder and asks git nothing for them. A group
with nothing to say is left out, and an unknown `by`, `mark` or `open` is to
be ignored. The texts can quote an agent or a file name: show them as plain
text.

**What they ran (`claims`).** `task_report` from a queue item's worker and
`queue_verdict` take `claims`, the text of a JSON object: `{claims?: [{what,
result, file?}], not_shown?: [text]}`, at most 5 and 3, one line each of up
to 120 characters (`what` and `result` together); `file` is a regular file in
the item's evidence folder, by its name there or its absolute path. It never
fails the call: the reply has `claims` (how many lines were kept, gaps
included) and, when something was wrong, `claims_note` (what, and what became
of it). What's kept is `report_claims` on the item in `queue_show`, and
`claims` and `not_shown` on the verdict's entry in `reviews`, with `file` as
its `name` in `evidence`. From anyone but the item's worker `task_report`
takes the report and says in `claims_note` that the list wasn't kept. It's an
agent's word: show it as plain text, and never as something Cortland ran.

**Why checks failed (`checks_explain`).** Items of a run not finished, in
`queue_list` and `queue_show`, once checked (or checking), carry
`checks_explain`, worked out by cortlandd (src/queueexplain.h,
`queue::checksExplain`) from the item, its last kept attempt and git now
(for items in review: the branch's commit, its worktree's uncommitted
files, the base branch's commit and how far past the pinned `base_commit`
it is, items started on its branch; and whether the worker's pane is open):
`{status ("unchecked" | "waiting" | "running" | "none" | an attempt's
outcome), tone ("done" | "danger" | "needs" | "blocked" | "sub"), headline,
reason, next: {action ("none" | "wait" | "worker" | "recheck" |
"update_recheck" | "review"), label?, text, enabled, why_not?}, timing?:
{wait_ms (the heavy-check permit), lock_wait_ms, run_ms, text}, failures:
[{check, test?, class, label, why}], counts: {regression, baseline,
intermittent, environment, unknown}, attempt?: {n, of, at, outcome,
trigger?, revision?, base_commit?}, current? (the attempt was for the
branch's commit now), cleared (a pass of every check on that commit:
nothing else), recheck: {safe, why?}, update: {offered, enabled?, branch?,
from?, onto?, ahead?, expect_head?, expect_onto?, label?, why_not?}}`.
The panel and `cortland-ctl queue why <id> [--json]` say it from this
object (`queue::checksExplainText` for the terminal). A Needs you card for
an item whose checks fail carries it too. Each check attempt has `trigger`
(`"report"`, `"recheck"`, `"update"`). `queue_show` adds `base_updates`:
`[{at, by, branch, from, onto, head_before, head_after?, outcome ("updated"
| "conflict"), files?, why?}]`, from `reports/<id>.base-updates.jsonl`,
never rewritten.

**The folder watcher.** Any queue action makes `cortlandd` watch that
repository's queue folder (made if missing) and its item files. A visible
`*.md` whose name isn't an item id is adopted: it gets an id and becomes
`<id>.md` (a `stack: true` plan becomes its stack and items), a draft unless
it says `state: ready` and the ready rule allows it; the original file is
removed. One that can't be adopted stays, and `queue_list`'s `errors` says
why. After every change to the folder (an edit, a drop, the runner saving an
item) and when the runner starts, stops or its `why` changes, attached
windows get the state event `{kind: "queue", root, renamed?: [{from, to, id,
stack?}], needs?}`. `needs` is set when an item just came to need you
(blocked, stale, stopped by a limit, or a reviewer's verdict left for you,
`kind` `review`; or its reviewer waits at a prompt in its pane, `kind`
`reviewer_prompt`, the item still under review): `{id, title, state, kind?, reason, repo, pane?}`, for the window's desktop notification (`[notifications]
needs_input`). When a `queue_accept` (yours or the reviewer's) or `queue_drop` leaves a stack ready with a branch it didn't
have ready before (its last phase accepted, or a fix item accepted after), and you haven't dismissed that branch, `needs` is
`{kind: "stack_ready", id (the stack), stack, title (the stack's), state: "done", branch, base, open_fixes, reason, repo}`,
once; the window notifies "Queue: stack <title> is ready for a PR"; the panel refreshes on it, and an editor showing a renamed file
follows it to its new name. Each of these also goes to `events` subscribers
(§4.3) as `{type: "queue", root, repo, needs?, at}`, without `renamed`, so a
follower such as cortland-api's `GET /v1/events` hears queue changes and
needs-you notices without a window.
When what an item's worker is doing changes (§7.7), attached windows get
`{kind: "queue_activity", root, id, doing: {text, since} | {}}`, at most every
200 ms; the drawer shows it without refreshing. `{}`: it no longer says, so the
line goes. While its own `cortland-ctl verify` runs, `doing` is that run
("Running the checks", since it began), for any agent; a `queue` event goes out
too when it begins, when it ends, and as each check of it, or of the queue's own
run, ends; likewise when tests or a build the worker runs directly begin and end, as
its `step` says those. `queue_activity` isn't sent to `events` subscribers.
What a fix's agent is doing goes out the same way and at the same rate, as
`{kind: "queue_activity", root, unit (the stack or loose item), agent}`: `agent`
is an integration view's `fix_agent`, or `{}` once its pane closed. No `queue`
event goes with it, so nothing is read again.
While a merge check's command runs, its new last line of output goes to
attached windows as `{kind: "queue_merge_line", root, unit, head, step_index,
line}`, at most once a second per check and only when the line changed; the
drawer shows it without refreshing (docs/queue.md, "Merge readiness"). It
doesn't go to `events` subscribers.

**The runner** (in `cortlandd`) starts the first ready item, in panel
order, whose dependencies are met and whose base can be decided, while
fewer than `[queue] max_running` hold a slot (running, checking, blocked; a
checking item whose checks wait for their heavy-check permit, §13.7, or for
a window, holds none).
It creates the branch `queue/<id>-<slug>` on the base (the default branch,
or the one unmerged dependency's branch), a task whose `leadPane` is
`queue:<repo root>` and whose request is the spec plus a handoff note per
dependency, and starts the worker with `task_spawn` (`role` = the item id,
`brief`, `worktree` = the branch, `sandbox` = the item's, default true, and,
passed on to `pane_split` only for a queue-led task, `sandbox_trust`, `env`
with the person's git identity as `GIT_AUTHOR_*` / `GIT_COMMITTER_*` from the
repository's git config, `sandbox_ro` with the main checkout's task folder,
and `sandbox_rw` with the item's `sandbox_allow`),
in the window's tab for its queue: one per stack (`Queue · <stack title>`),
and one per item in no stack (`Queue · <item title>`, which its fixes join).
It splits beside the newest worker pane of the same stack (or loose item)
still open (`task_spawn`'s `split_from`, only it sends), else, with none open
(the first worker, or you closed the tab), as the only pane of a new
background tab of that name (`pane_split`'s `new_tab_title`, §3.12). A worker
that starts while another is opening the same tab waits for it and splits
beside it; another queue's worker opens its own tab meanwhile.
There is no other pane in the tab, so it closes with its last worker
(`pane_close` with `close_tab`). With no window attached nothing starts, and
`why` says so.

For a task led by `queue:<root>` nothing is typed into a lead: `report` moves
the item to checking and runs `verify_run` on the worker's pane, in cortlandd
(once the worker's program has ended, in a window: with none attached, the item
stays checking, with `waiting` and
`waits_for_window: true` in `queue_list` and `queue_show`, and it runs once
one attaches; failures go
back to the worker once, as `<cortland from="Cortland" kind="checks">`, then
the item goes to review marked failing); `question` blocks it (an answer by
`pane_message` to the worker unblocks it, and ends a draft request for it, closing a pane opened for that); the worker's exit puts it in
review with the reason; agent state `ready` blocks it with "waiting on a
prompt in pane N" until the agent works again. Agent state `done` while it's
still running (its turn ended with no report) reads the pane: a usage or
rate limit blocks it with "usage limit: <line>" and pauses the runner
(`paused_why`); a line where its CLI says it isn't logged in ("Not logged in ·
Please run /login") blocks it with "Not logged in in pane N: run /login there,
then send it a message" (for a CLI other than Claude, "log in there, …") until
it's messaged or the agent works again, and the runner stays on; in a sandboxed
item, a denial (a read-only file system,
permission denied, `bwrap:`) blocks it with "sandbox denied: <line>"; a line
starting "API Error:" blocks it with "API error in pane N: <line>" until it's
answered or the agent works again, and the runner stays on. A question
starting "sandbox denied" is a denial too. `timeout` (`2h`, `90m`,
`1h30m`, `45s`) counted from `started` while running, and `budget_usd`
against the worker's cost from its telemetry and the rate card, stop the
worker's process (the pane stays) and put the item in review with the
reason. `task_ask` / `task_report` reply `delivered: true` with a `note`.

**The reviewer.** Once checks pass (or the repo has none), unless the item's
`review` (else `[queue] review`) is `off`, the runner records a new
`review_round` and `review_started`, the branch's commit as `review_head` and
the worktree's state as `review_tree` (`clean`, or a hash of every changed or
untracked file's status and content, and its HEAD when that isn't the branch
tip; the files themselves in `reports/<id>.review-state.json`; both kept in
the item file only), and starts a reviewer with `task_spawn`
in the item's task: `role` `reviewer`, the item's `review_by` (else `[queue]
reviewer`, else the default reviewer: docs/queue.md, "Who reviews") as its command, `brief`, `worktree` = the item's branch,
`direction` `down` and `split_from` = the worker's pane (else as a worker
opens), the item's `sandbox`, `sandbox_trust` and the task folder in
`sandbox_ro`. Its part says to read `git diff <base>...<branch>`, not the
report, change nothing, and give one verdict with `queue_verdict`. The item
stays in review (`agent_review: "reviewing"`) until it does. What the
verdict leads to: `needs_you` is always the person's; `accept` and
`follow_ups` accept only with `review: accept` (`queue_accept`'s path, logged
from the reviewer; never a merge), and not while the change weakens tests or
couldn't be scanned for it (`weakened_text`; then it's recorded as
`needs_you`, unless the item has an approved `weakened_tests: allow`); `send_back` goes to the worker as
`queue_send_back` does (`<cortland from="<task>.<n> reviewer"
kind="feedback">`) with `review: send_back` or `accept` while `review_round`
≤ `[queue] max_review_rounds` (default 2), and past them goes to the item's
lead first (below); anything else is left for the
person with a `needs` event of `kind` `review`. A send back clears
`verdict`, `verdict_text`, `followups`, `reviewer` and `review_started` (the
round counts on); retry clears them all with `review_round`. For the
reviewer, `report` gets a reminder typed into its pane; `question` becomes
`needs_you` with the question; its exit, or a second turn ending
(`agent_state done`) without a verdict, becomes `needs_you`; agent state
`ready` sends a `needs` event of `kind` `reviewer_prompt` (the reviewer
waits at a prompt in its pane; the item stays under review). `queue_accept` and `queue_send_back` while it
reviews are refused; `queue_decide` stops it (its pane closes) and leaves the
item to the person (a reviewer whose `task_spawn` is still in flight gets its
pane closed and its worker marked `stopped` once it opens). The item counts
as reviewing (`agent_review: "reviewing"`, refusals and all) from the moment
its checks pass: `review_pending` is saved with the review state and cleared
when the reviewer spawns (`review_started`), or when it can't start (then
it's the person's). With no window attached to show the reviewer's pane, or
when the window goes before the pane is open, it stays pending, with
`waits_for_window: true` in `queue_list` and `queue_show`, and the reviewer
starts once a window attaches. `queue_decide` clears `review_pending`,
`review_started`, `reviewer` and `review_model`. A verdict counts only for
the review it was given in (the same `review_started` and `review_round`
once its worktree snapshot is done). The first queue action for a repository
after `cortlandd` starts records `needs_you` ("The reviewer stopped: Cortland
restarted before its verdict. …", why "the reviewer stopped: Cortland
restarted") for every review started before it whose reviewer's pane isn't
live.

A worker's `question` (not "sandbox denied: …") on an item with a `lead`
goes to the lead first when its pane is live and runs an agent (or, with its
pane closed, to the one pane launched into its `lead_conversation`, which
becomes the lead as above): typed into it
as `<cortland from="<task>.<n> <id>" task=… queue="<id>" kind="question">`
(the item, the spec's title, the whole question, how to answer or escalate),
with `lead_asked` set, a task-log note, and a `queue` event with no `needs`
(the panel's `counts.with_lead`; the station's status "Blocked · asked the
lead"; no card). Otherwise, and for prompts, limits and denials, it's the
person's as before (`needs`), with `lead_note` saying why when there was a
lead ("Not asked the lead: its pane is closed" / "…: no agent runs in its
pane" / "…: its pane is closed, and 2 panes have its conversation"). While the lead has it, the runner's clock (every 5 s) hands it to the
person when the lead's pane is gone ("The lead's pane closed before it
answered") or after `[queue] lead_timeout` (a duration, default `10m`; "The
lead didn't answer within 10m"), logged as `fallback` in the answers. An
answer to the worker by any path (the person's `pane_message`, the lead's
`queue_answer`) clears `lead_asked` and `lead_note`, as do a new question and
a retry. A new question while the item is still blocked on one replaces it
(`reason`) and is routed the same way, with a new `lead_asked` and key; if the
one it replaces was the person's, so is the new one (`lead_note` "Not asked the
lead: the worker's last question was already yours").

A `send_back` verdict with `review: send_back` or `accept` and `review_round` >
`max_review_rounds` goes to the lead the same way, while the run's `reviews`
have fewer than `max_review_rounds` `lead_sent_back` entries and the worker is
there (or can be resumed): typed as `<cortland from="<task>.<n> reviewer" task=…
queue="<id>" kind="verdict">`, with `lead_asked` set (its key is that time in
ms, base 36), no `needs`, the station's status "Waiting for the lead to decide" and
`counts.with_lead`. The lead replies with `for`: `queue_send_back`,
`queue_accept` or `queue_escalate`. Otherwise, and when the lead's pane closes
or `lead_timeout` passes, it's the person's with a `needs` event of `kind`
`review` and `lead_note` saying why. Accepting, sending back, dropping or
retrying the item clears `lead_asked`.

### 13.10 Web links (`open_url`)

Opens a link in the person's browser. `cortland-ctl open-url <url>`.

| Field | Type | Required | Meaning |
|---|---|---|---|
| `url` | string | yes | the link |

Replies `{"ok":true}` once the desktop has been asked to open it. Only `http` and
`https` links (in any case) with `://` and a host, at most 8192 bytes of UTF-8.
Refused: a user name or password (any `@` before the first `/`, `?` or `#`), a
`\` in that part, control characters (C0, DEL, C1), and a port above 65535.

An ordinary pane, or a program outside Cortland, may open any such link. For a
sandboxed pane the link may only go where its own network does, as a link can
carry data out. `cortlandd` decides this from the pane's own sandbox, and the
window decides again before it opens the link.

| When | `error` |
|---|---|
| `url` missing or not a string | `Invalid arguments for command: open_url` |
| Not such a link | `Only web links can be opened: http or https with a host, no user name or password, no control characters, and at most 8192 bytes` |
| From an offline pane | `Not allowed from an offline pane: open_url` |
| From a pane limited to listed hosts, to another host or port (80 for `http` and 443 for `https` when the link has none) | `Not allowed from this pane: its sandbox reaches only the hosts in allow_hosts, and <host>:<port> isn't one` |
| On the sandbox socket, from no pane Cortland finds | `Not allowed from a sandboxed pane Cortland can't find: open_url` |
| No window is open | `Couldn't open the link: Cortland has no window open.` (with `no_window`) |
| The desktop can't open it | `Couldn't open the link: <why>` |
| The window is a remote one (`--remote`) | `Not available in remote windows: the link is from a program on <host>.` |

Programs in a sandboxed pane get here without knowing about it. A script,
`~/.config/cortland/shell-integration/xdg-open`, is their `BROWSER`, and is mounted
read-only over the system's `/usr/bin/xdg-open` (or the file that links to) when
there is one. Given one `http` or `https` link it runs `cortland-ctl open-url`;
given anything else it says so and exits 1.
