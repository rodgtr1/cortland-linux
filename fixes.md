# Cortland Linux — Review Fixes Tracker

Tracks the findings from the codebase review. Status legend: `[ ]` pending, `[~]` in progress, `[x]` fixed & verified.

---

## 1. Security & Sandboxing

- [x] **PTY master FD leak (`FD_CLOEXEC` missing)** — `src/ptyprocess.cpp:79-98`
  Set `FD_CLOEXEC` on `m_fd` immediately after `forkpty()` and close inherited FDs `>= 3` in the child before `execvp()`.
  _Fixed:_ `FD_CLOEXEC` set on the master right after `forkpty()`; the child calls `close_range(3, ~0U)` (loop fallback) before Landlock/`execvp`. Test: `CortlandTests::ptyChildInheritsOnlyStdio` (fails on the old code).
- [x] **Unbounded IPC request buffer (OOM DoS) & connection limits** — `src/ipcserver.cpp:48-59, 209-228`
  Reply and close immediately when `m_buffer.size() > kMaxRequest`, avoid $O(N^2)$ full-buffer newline rescans, cap concurrent connections, and add an idle/request timeout.
  _Fixed:_ newline searched only in each new chunk (`memchr`); oversize refused as soon as it crosses 16 MiB; at most 256 connections (extra ones closed on accept); 30 s to send the request line, then dropped (no limit once a request is in: approvals and event streams wait). `IpcServer::setLimits()` for tests. Tests: `ipcRequestsAreBounded`, `ipcConnectionsAreLimited`.
- [x] **Sandbox placeholder drift, writable `~/.npm`/`~/.antigravity`, and `gitDir` containment** — `src/sandbox.cpp:40-90, 361-371, 406-443`
  Unify `kAgentConfig` and `kAgentPlaceholders`, remove `.npm` from `kHomeReadWrite`, protect `.antigravity` config/hooks, protect missing `.mcp.json`/`.envrc` placeholders where appropriate, and verify `gitDir` is inside `common` or `workspace`.
  _Fixed:_ one `kAgentConfig` table where each entry is a File/Folder stand-in or `NoStandIn` (paths whose mere presence changes the agent, e.g. `.pi/agent/SYSTEM.md`, `.codex/AGENTS.override.md`, `.claude/local`, installs). `.npm` dropped (tmpfs home holds a throwaway cache). `.antigravity` settings/hooks/mcp_config/argv.json/extensions/skills protected, and its top-level scripts too. The worktree `gitdir` is canonicalized and mounted rw only inside the common dir or the workspace. **Decision (lead):** no stand-ins for a missing workspace `.mcp.json`/`.envrc`, because an untracked file dirties `git status` and a new `.envrc` trips direnv. They stay ro-bound when present, and direnv's allow-list plus Claude's project-MCP approval gate them outside (documented in `sandbox.cpp`). Tests: `sandboxStandInsMatchProtectedConfig`, `sandboxWorktreeGitDirMustBeContained`.
- [x] **Sandbox bypass on `show_diff` & `worktree_list`** — `src/automation.cpp:1499-1505, 1819-1844, 1860-1889`
  Require a valid `mayDrive` `pane_id` and sandbox-root path confinement for restricted `show_diff` requests; require `gitConfigProtected(sandboxed)` and `sandboxRoot()` confinement for restricted `worktree_list`.
  _Fixed:_ restricted `show_diff` needs a UUID `pane_id` for an existing pane it may drive, and a path inside its workspace (diffs as well as plain opens). Restricted `worktree_list` needs `gitConfigProtected` and always runs at `sandboxRoot()`, so a `.git` planted deeper with a writable config is never used. `docs/protocol.md` §1.1a updated. Verified end to end against a scratch dev instance: unscoped, bad-id and outside-path diffs refused, in-workspace diff and `worktree_list` allowed. There's no unit harness for `Automation`.
- [x] **Missing `core.fsmonitor=false` in Session Recall `ledger::gitBranch()`** — `src/sessionrecall_scan.cpp:874-888`
  Pass `-c core.fsmonitor=false` and set `GIT_TERMINAL_PROMPT=0` / `GIT_ASKPASS=""`.
  _Fixed:_ also clears `SSH_ASKPASS`. Test: `ledgerGitBranchRunsNoRepositoryHooks` (a stand-in git on PATH records the argv and env).
- [x] **Git option injection via missing `--end-of-options`** — `src/gitservice.cpp:548, 609-613`, `src/worktrees.cpp:368`
  Pass `--end-of-options` (and validate branch/ref names against leading `-`) before rev arguments in `git diff` / `git rev-list`.
  _Fixed:_ `diffAgainstCommit`, `diffAgainstDefaultBranch` and `changedFilesAgainstDefaultBranch` refuse a leading-`-` revision (`InvalidArgument`) and pass `--end-of-options`. `defaultBranch` ignores an `origin/HEAD` that looks like an option. `commitsAhead` returns 0 for such names, and `rev-list` and `merge` get `--end-of-options`. Tests: `revisionsThatLookLikeOptionsAreRefused`, plus extra asserts in `worktreeLifecycle`.
- [x] **Unquoted shell command in `buildResumeCommand()` & option injection in `resumeArgv()`** — `src/sessionrecall_scan.cpp:103-108, 383-390`
  Shell-quote `cwd` and `resumeId` in `buildResumeCommand()` and reject leading `-` in `resumeId` for `resumeArgv()`.
  _Fixed:_ words are quoted only when needed, so plain commands read the same. A leading-`-` cwd gets `cd --`. A leading-`-` or empty id gives an empty command and argv, and `SessionRecallModel::resume` ignores an empty argv. Test: `resumeCommandIsShellSafe`.
- [x] **Symlink / FIFO / device handling in `readableTextForDiff()`** — `src/gitservice.cpp:33-43, 652-689`
  Check `info.isFile() && !info.isSymLink()` and cap reads to `kMaxDiffFileBytes + 1` instead of `readAll()`.
  _Fixed:_ as specified. Anything over the cap after the read is rejected too. Test: `untrackedLinksAndFifosAreNotRead`.
- [x] **Shared `/tmp/cortland-pastes` for clipboard screenshots** — `src/droppaths.cpp:23-40`
  Move to a private user directory (`RuntimeLocation` or `~/.cache/cortland/pastes`) with `0700` dir / `0600` files and `QIODevice::NewOnly`.
  _Fixed:_ `$XDG_RUNTIME_DIR/cortland/pastes`, used only when that variable is set (Qt otherwise falls back to `/tmp/runtime-<user>`), else the cache folder. New `ensurePrivateDirectory()` creates it 0700 and refuses a symlinked or foreign-owned dir. It's used by `storePng` and by the sandbox setup in `terminalview.cpp`. Files are `NewOnly` and 0600. Tests: `pastedImagesArePrivate`, plus updates to `pastedImagesAreStoredAndPruned`.
- [x] **Repo-local `node_modules/.bin/prettier` execution** — `src/editor/formatter.cpp:36-43`
  Avoid auto-executing untrusted repo-local binaries (or gate behind explicit opt-in / PATH-only lookup).
  _Fixed:_ PATH-only lookup for every tool, and relative PATH entries are skipped. Test: `projectPrettierIsNotRun` (replaces `projectPrettierWins`). _Residual:_ Prettier on PATH still loads the project's config, and a `.prettierrc.js` or `plugins` entry is project code. Not in scope here.

---

## 2. Bugs & Correctness

- [x] **Scrollback silently capped at 10,000 bytes** — `src/terminalcore.cpp:123-132`
  _Fixed:_ a line limit now also lifts `SCROLLBACK_MAX_BYTES` to `SIZE_MAX`, so lines are the only limit. Test: `coreKeepsScrollbackToTheLineLimit`.
- [x] **Dragging pane divider destroys active `MouseArea` & `std::clamp` UB in `PaneLayout::resize`** — `src/PaneGrid.qml:20, 657-685`, `src/panelayout.cpp:138-145`
  _Fixed:_ the divider Repeater's model is now the count (`dividerList.length`) and each delegate reads `dividerList[index]`, so a resize no longer rebuilds the delegates mid-drag. A drag with `parentExtent <= 0` is ignored. `resizeAt` returns the node unchanged for a non-finite fraction or pair, and `minShare` is `min(0.08, pair/2)`, so the clamp bounds never cross. Test: `layoutResizesNarrowPairsAndIgnoresNaN`.
- [x] **Wide-character cursor width inverted & unguarded `viewport_x`/`viewport_y`** — `src/terminalcore.cpp:556-560`, `src/terminalview.cpp:646, 844, 958`
  _Fixed:_ `viewport_x/y/wide_tail` are read only when `viewport_has_value` is set. The cursor is two cells wide when it sits on a wide head, and on a tail it moves back to the head and is two wide. This is resolved after the rows are copied, including the clean-frame early return. The view reads only the guarded `Frame` fields. Test: `coreCursorCoversWideCharacters`.
- [x] **Mouse reporting & selection drag drift on HiDPI** — `src/terminalview.cpp:467-495, 1004-1080`
  _Fixed:_ the engine is sized in device pixels (cells are whole device pixels already) through a new `TerminalView::resizeCore()`, which also re-sizes it when only the scale changes. Mouse reports, wheel reports, selection press and drag positions, cell width, padding and screen height are all `* m_dpr`. View-only change (no `TerminalView` test harness); covered by the build.
- [x] **Premature PTY launch before `componentComplete()`** — `src/terminalview.cpp:478-488`
  _Fixed:_ `relayout()` records the size but doesn't `start()` until `isComponentComplete()`; `componentComplete()` already calls `relayout()`. View-only (no harness).
- [x] **Async-signal-unsafe `setenv`/`putenv` after `forkpty()` & zombie leak in `~Pty()`** — `src/ptyprocess.cpp:46-54, 79-85`
  _Fixed:_ the full envp is built in the parent: inherited env, then TERM/COLORTERM, then the pane's entries (later wins, a bare `NAME` unsets, as putenv did). HOME for the chdir fallback and the program's path on the *pane's* PATH are resolved in the parent too. The child calls `execvpe` with that envp. `~Pty()` sends SIGHUP and waits up to 50 ms on the pidfd. A child still alive after that is reaped by a detached thread that holds only the pid, so the window never blocks and no zombie is left. Tests: `ptyEnvironmentIsBuiltBeforeFork`, `ptyReapsItsChildOnDestruction`.
- [x] **`RepositoryWatcher` repo-switch ignore race & directory rename stale `m_watchedPaths`** — `src/gitwatch.cpp:124-255`
  _Fixed:_ `stop()` bumps a generation, and each ignore load records the generation it started under. A result from an older generation is dropped and the pending reload starts instead. A directory `IN_MOVED_FROM` removes its watches (`inotify_rm_watch`) and paths, including descendants; the new name is added on `IN_MOVED_TO`. `addDirectory` also drops a stale path when inotify returns an existing wd. Tests: `watcherSwitchDropsTheOldIgnoreList`, `watcherFollowsDirectoryRenames`.
- [x] **Stale tab index in `Main.qml` `closeTab(i)`** — `src/Main.qml:216-221`
  _Fixed:_ the confirm action captures `tabId` and looks up its current index (`tabIndexOf`) when it runs. QML only, no harness.
- [x] **In-place `views` mutation in `PaneGrid.qml`** — `src/PaneGrid.qml:17-21`
  _Fixed:_ `setView(id, view)` replaces `views` with a copy (adds, or deletes on `null`). It's used by all three delegates and `removePane`, so `activeView`/`title` bindings update. QML only, no harness.
- [x] **Focus trap in Markdown read mode when closing `askDialog`** — `src/EditorPane.qml:755`
  _Fixed:_ `askDialog.onClosed` focuses `reader` in read mode, else `edit`. QML only, no harness.
- [x] **Stale `m_bulkSpans` & missing `rehighlight()` on `kMaxLength` crossing** — `src/editor/syntaxhighlighter.cpp:66-84`
  _Fixed:_ `resync()` drops the bulk spans. Crossing `kMaxLength` in either direction queues a `rehighlight()`, deferred out of `contentsChange`. The mismatch-resync path uses the same `queueRehighlight()` with its own flag, so a queued `flushChanged` no longer swallows it. Tests: `highlighterRecolorsAcrossTheSizeLimit`, `highlighterDropsBulkSpansOnResync`.
- [x] **Symlink loop stack overflow in `collectCodexLogs()` & `grep -R` fallback** — `src/sessionrecall_scan.cpp:342-348`, `src/searchmodel.cpp:237`
  _Fixed:_ subdirectories are listed with `QDir::NoSymLinks`, and the walk stops at depth 8 (the layout is YYYY/MM/DD). The grep fallback uses `-r`. Test: `codexDiscoverySkipsSymlinkLoops` (the old code hangs on it).
- [x] **OSC 7 `$PWD` not URL-encoded** — `src/shellintegration.cpp:101, 152`, `src/terminalview.cpp:195-196`
  _Fixed:_ bash and zsh percent-encode the path byte by byte (`LC_ALL=C`; unreserved chars and `/` kept), with a fast path for plain paths. The view already decodes it (`QUrl::FullyDecoded`). Test: `bashReportsAnEncodedDirectory` runs the real bash script and feeds its output to the engine. zsh isn't installed here, so the zsh version is untested.
- [x] **`StreamScanner` split `ESC ]` drop & colon-SGR / Kitty keyboard leak** — `src/streamscanner.cpp:18-35, 71`
  _Fixed:_ a chunk that ends in a lone ESC carries it into the next feed. `stripCsi` accepts the full ECMA-48 parameter range `0x30-0x3F` (`: ; < = > ?`). Tests: `scannerJoinsASplitIntroducer`, more asserts in `scannerTextHelpers`.
- [x] **`linkTargetAt()` offset after wide chars & split UTF-8 in `CommandRecord::output`** — `src/terminalview.cpp:1010-1030, 1371-1375`
  _Fixed:_ `TerminalCore::rowText(row, &cellStarts)` returns each cell's QChar offset. A wide char's tail adds no text and maps to its head. `linkTargetAt` uses those offsets. `CommandRecord::output` is decoded through a stateful `m_outputDecoder`, reset on each C mark and whenever bytes are skipped. Test: `coreRowTextMapsCellsToText` (CJK, emoji, combining mark).
- [x] **Destruction-order dangling pointers in `main.cpp`** — `src/main.cpp:201-252`
  _Fixed:_ `LiveTitleQueue` and `ApprovalDesk` are declared before `Automation` and the two `IpcServer`s, so they outlive both. No harness; build only.
- [x] **Detached thread UAF on exit in `cortland-mcp`** — `tools/cortland-mcp.cpp:112-116`
  _Fixed:_ tool calls are tracked (`std::list<Worker>`), and finished ones are joined as new calls start. At EOF, calls get 2 s to finish and are then joined. If one is still blocked (an hour-long wait has no client left to reply to), the process `fflush`es and `_Exit(0)`s, so static destructors never run under it. Checked by hand: a call blocked on a silent fake socket exits 0 after the grace period, and a fast call replies before exit.
- [x] **Memory leak in `HandoffCoordinator`** — `src/handoffcoordinator.h:40`
  _Fixed:_ added a destructor that frees the `Running` entries still waiting (their timers are children). No harness (needs `Automation`).

---

## 3. Performance & UI Responsiveness

- [x] **Main-thread blocking in `Pty::write()`, `IpcConnection::writeAll()`, `WorktreeModel::removeCheck()`, `Integrations::installBarWidget()`, `SearchModel::stop()`, and `EditorDocument::reload()`**
  _Fixed:_ `Pty::write()` writes what the fd takes and queues the rest (in order, at most 64 MiB, more is dropped with a warning), drained by a `QSocketNotifier::Write`; no `usleep` loop. `IpcConnection` queues replies and stream lines the same way: `reply()` returns at once and closes once the client has read it all, or after 10 s with no progress; a subscriber more than 4 MiB behind (or stalled 10 s) is dropped. `closed()` is true once replied. `removeCheck()` runs on the thread pool and emits `removeChecked`; the Remove dialog opens at once with "Checking…" and Remove waits for the answer. `installBarWidget()`/`removeBarWidget()` run Omarchy's commands as async `QProcess`es, each killed after 8 s, with enable retried on a 250 ms timer (`barWidgetBusy` disables the button, `barWidgetFinished` reports the result); the launch-time rescan in `refreshBarWidget()` is async too. `SearchModel::stop()` disconnects, kills, and deletes the process when it reports finishing, never waiting. `reload()` refuses a non-file or a file over `kMaxFileSize` and caps the read at the limit + 1. Tests: `ptyQueuesWritesWithoutBlocking`, `ipcReplyDoesNotWaitForTheClient`, `ipcSlowReadersAreDropped`, `barWidgetInstallRunsInTheBackground` (fake Omarchy on PATH; a hung rescan is killed), `worktreeRemoveCheckIsAsynchronous`, `searchModelStopsWithoutWaiting`, `reloadRefusesAnOversizeFile`.
- [x] **1 Hz `hyprctl` subprocess polling & 4× `colors.toml` reads in `Theme`** — `src/theme.cpp:52-55, 147-158`
  _Fixed:_ the poll timer is gone. Rounding is read at startup, on a theme change, and when Hyprland's socket2 (`$XDG_RUNTIME_DIR/hypr/$HYPRLAND_INSTANCE_SIGNATURE/.socket2.sock`, then `/tmp/hypr/…`) sends `configreloaded>>`; it's a raw non-blocking AF_UNIX socket (no QtNetwork), lines reassembled across reads, reconnecting every 5 s if Hyprland goes away (and re-reading rounding on reconnect). `reload()` reads colors.toml once and parses it in one pass with static regexes; `readAccent`/`readPalette` share that parser (accent keeps its spelling, first wins, as before). Tests: `themeFollowsHyprlandReloadsWithoutPolling` (fake hyprctl + socket: no calls while idle, split event handled, disconnect noticed), `themeParsesColorsInOnePass`.
- [x] **Hot PTY-read / rendering overhead in `TerminalView`** — `src/terminalview.cpp:247-253, 648-786, 1338-1366`
  _Fixed:_ `setFontSize` (so a pane's zoom survives unrelated config changes), `setCursorBlink`, `setCursorShape`, `setBackgroundOpacity` and `setScrollbackLines` return early on the same value; the constructor now sets the engine's default cursor itself. `handleOutput()` counts UTF-8 bytes without encoding (`StreamScanner::utf8Length`) and trims the ring with `remove()` at a cut that never splits a surrogate pair (`StreamScanner::tailStart`), adding only the dropped head's bytes to `m_dropped`; the agent detector's 16K tail uses the same cut. The selection check formats the selection once per chunk: its text is kept from the previous check while `TerminalCore::selectionGeneration()` (bumped by every gesture, clear and find) is unchanged. `updatePaintNode()` keeps the grid's background and decoration geometry keyed on a frame serial plus the metrics, and draws the cursor (and the decorations of the cell under it) in separate nodes, so a blink refills a few quads; dimming has its own node too. Row text compares (fg, bold, italic, faint) before building a `QTextCharFormat`. Tests: `streamScannerCountsUtf8WithoutEncoding` (counts match `toUtf8()`, including lone surrogates, which Qt drops; a trimmed ring stays in step; selection generation). `TerminalView` itself has no unit harness; the paint path was checked by build and an offscreen launch.
- [x] **Synchronous `git::headAt()` on every OSC 133 mark** — `src/terminalview.cpp:209-210`
  _Fixed:_ only prompt-start (A) and command-end (D) refresh the branch. `refreshBranch()` runs `headAt` on the thread pool through a `QFutureWatcher`, one at a time; asks while one runs fold into one more read. `ringBell()` resolves the player and its arguments once (static). No unit test: `TerminalView` isn't in a test target.
- [x] **Unbounded inotify watches & UI-thread walk in `RepositoryWatcher`** — `src/gitwatch.cpp:176-214`
  _Fixed:_ at most 8192 watches (`setWatchLimit` for tests); past it, or on `ENOSPC`, the rest go unwatched, `watchesTruncated()` is set and one warning is logged; the panel's own refreshes cover the rest. The initial walk is the new pure `statusDirectories()` run on the thread pool after the ignore list loads (generation-checked like the ignore load); only `inotify_add_watch` runs on the GUI thread, then `ready`. **Decision:** a directory created later is still walked where its event arrives (usually small, and bounded by the remaining room), so its watches are in place before the debounced `changed`, which the rename test relies on. Test: `watcherCapsItsWatches`.
- [x] **$O(N)$ `pointAt()` in `TreeSitterDocument::edit()`** — `src/editor/treesitter.cpp:211-242`
  _Fixed:_ a line-start table (`m_lineStarts`), rebuilt on `reset()` and patched on each edit (starts inside the removed text dropped, later ones shifted, the added text's newlines inserted; same-count edits overwrite in place). `pointAt()` is an `upper_bound` binary search. Test: `treeSitterLineTableFollowsEdits` (300 random edits checked against a scan at every offset, and the incremental parse against a fresh one).

---

## 4. Packaging, Scripts & Cleanups

- [x] **`pkgbuild/PKGBUILD` network download & `$startdir/..` mutation** — `pkgbuild/PKGBUILD:17-35`
  _Fixed:_ added `url=`, listed `cortland.png`, `cortland.desktop`, `libghostty-vt` tarballs/sigs/`SHA256SUMS`, and all 6 pinned tree-sitter grammar tarballs in `source=()` / `noextract=()` with verified `sha256sums=()`, copied the repo into `$srcdir/cortland` in `prepare()`, and built offline in `$srcdir/cortland` with `CORTLAND_DOWNLOAD_DIR="$srcdir"`. `package()` installs solely from `$srcdir`.
- [x] **Non-atomic `curl` downloads in `bin/fetch-*`** — `bin/fetch-ghostty-vt:38-40`, `bin/fetch-tree-sitter-grammars:35-36`
  _Fixed:_ downloads write to `.tmp` and `mv -f` on completion, both scripts honor `CORTLAND_DOWNLOAD_DIR`, and `bin/fetch-tree-sitter-grammars` splits `dirs` safely via `IFS=',' read -ra`.
- [x] **Headless `bin/test` `QT_QPA_PLATFORMTHEME=` & `-Wunused-result` warning** — `bin/test:10`, `tests/cortland_tests.cpp:2082`
  _Fixed:_ `bin/test` ensures `libghostty-vt.a` and `libgrammars.a` exist on a fresh checkout and sets `QT_QPA_PLATFORMTHEME=` alongside `QT_QPA_PLATFORM=offscreen`. Checked `f.open()` return value in `cortland_tests.cpp` to clear the `-Wunused-result` warning.
- [x] **Deduplicate `expandHome`/`within`, remove unused `m_cursorBlinkGeneration`, lazy `scriptSocketDir`, reactive `PreferencesDialog.qml`**
  _Fixed:_ added header-only `src/pathutil.h` (`expandHome`, `isWithin` with empty-root guard) used by `approvals.cpp`, `sandbox.cpp`, `cortland-ctl.cpp`, and `cortland-agent-status.cpp`; removed unused `m_cursorBlinkGeneration` from `TerminalView`; made `scriptSocketDir` lazy (`std::optional<QTemporaryDir>`) in `main.cpp`; added `configRevision` + `Connections` in `PreferencesDialog.qml` so controls stay in sync with external `config.toml` edits.
