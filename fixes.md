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

- [ ] **Scrollback silently capped at 10,000 bytes** — `src/terminalcore.cpp:123-132`
- [ ] **Dragging pane divider destroys active `MouseArea` & `std::clamp` UB in `PaneLayout::resize`** — `src/PaneGrid.qml:20, 657-685`, `src/panelayout.cpp:138-145`
- [ ] **Wide-character cursor width inverted & unguarded `viewport_x`/`viewport_y`** — `src/terminalcore.cpp:556-560`, `src/terminalview.cpp:646, 844, 958`
- [ ] **Mouse reporting & selection drag drift on HiDPI** — `src/terminalview.cpp:467-495, 1004-1080`
- [ ] **Premature PTY launch before `componentComplete()`** — `src/terminalview.cpp:478-488`
- [ ] **Async-signal-unsafe `setenv`/`putenv` after `forkpty()` & zombie leak in `~Pty()`** — `src/ptyprocess.cpp:46-54, 79-85`
- [ ] **`RepositoryWatcher` repo-switch ignore race & directory rename stale `m_watchedPaths`** — `src/gitwatch.cpp:124-255`
- [ ] **Stale tab index in `Main.qml` `closeTab(i)`** — `src/Main.qml:216-221`
- [ ] **In-place `views` mutation in `PaneGrid.qml`** — `src/PaneGrid.qml:17-21`
- [ ] **Focus trap in Markdown read mode when closing `askDialog`** — `src/EditorPane.qml:755`
- [ ] **Stale `m_bulkSpans` & missing `rehighlight()` on `kMaxLength` crossing** — `src/editor/syntaxhighlighter.cpp:66-84`
- [ ] **Symlink loop stack overflow in `collectCodexLogs()` & `grep -R` fallback** — `src/sessionrecall_scan.cpp:342-348`, `src/searchmodel.cpp:237`
- [ ] **OSC 7 `$PWD` not URL-encoded** — `src/shellintegration.cpp:101, 152`, `src/terminalview.cpp:195-196`
- [ ] **`StreamScanner` split `ESC ]` drop & colon-SGR / Kitty keyboard leak** — `src/streamscanner.cpp:18-35, 71`
- [ ] **`linkTargetAt()` offset after wide chars & split UTF-8 in `CommandRecord::output`** — `src/terminalview.cpp:1010-1030, 1371-1375`
- [ ] **Destruction-order dangling pointers in `main.cpp`** — `src/main.cpp:201-252`
- [ ] **Detached thread UAF on exit in `cortland-mcp`** — `tools/cortland-mcp.cpp:112-116`
- [ ] **Memory leak in `HandoffCoordinator`** — `src/handoffcoordinator.h:40`

---

## 3. Performance & UI Responsiveness

- [ ] **Main-thread blocking in `Pty::write()`, `IpcConnection::writeAll()`, `WorktreeModel::removeCheck()`, `Integrations::installBarWidget()`, `SearchModel::stop()`, and `EditorDocument::reload()`**
- [ ] **1 Hz `hyprctl` subprocess polling & 4× `colors.toml` reads in `Theme`** — `src/theme.cpp:52-55, 147-158`
- [ ] **Hot PTY-read / rendering overhead in `TerminalView`** — `src/terminalview.cpp:247-253, 648-786, 1338-1366`
- [ ] **Synchronous `git::headAt()` on every OSC 133 mark** — `src/terminalview.cpp:209-210`
- [ ] **Unbounded inotify watches & UI-thread walk in `RepositoryWatcher`** — `src/gitwatch.cpp:176-214`
- [ ] **$O(N)$ `pointAt()` in `TreeSitterDocument::edit()`** — `src/editor/treesitter.cpp:211-242`

---

## 4. Packaging, Scripts & Cleanups

- [ ] **`pkgbuild/PKGBUILD` network download & `$startdir/..` mutation** — `pkgbuild/PKGBUILD:17-35`
- [ ] **Non-atomic `curl` downloads in `bin/fetch-*`** — `bin/fetch-ghostty-vt:38-40`, `bin/fetch-tree-sitter-grammars:35-36`
- [ ] **Headless `bin/test` `QT_QPA_PLATFORMTHEME=` & `-Wunused-result` warning** — `bin/test:10`, `tests/cortland_tests.cpp:2082`
- [ ] **Deduplicate `expandHome`/`within`, remove unused `m_cursorBlinkGeneration`, lazy `scriptSocketDir`, reactive `PreferencesDialog.qml`**
