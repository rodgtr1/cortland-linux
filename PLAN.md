# Cortland for Linux: Plan

Cortland is a native macOS terminal built for AI agents (Claude Code, Codex,
Pi). This project brings it to Linux. Omarchy (Arch + Hyprland) is the main
target, but nothing in the core depends on it: the app is Qt on Wayland, and
every Omarchy integration falls back to something sensible when Omarchy isn't
there. Hence `cortland-linux`, not `cortland-omarchy`.

The Mac app lives in `~/Repos/cortland` (Swift/AppKit, about 58k lines). It is
the reference for behavior; none of its UI code ports directly.

## Where we left off (2026-11-25, late)

Phases 1, 2, and 3 are done; extensions (Phase 3 item 10) are deferred
for now. Landed on 2026-11-25: the Git panel, turn snapshots, the changes
pane, the Files, Search, and Hosts panels, the full Preferences window
(with Interface size and Sidebar text size), quick open, the command
palette (with tagged skills), the shortcuts overlay, Ctrl+click on file
paths, image paste and file drops, every gap the audit against the Mac
found, the built-in editor (Phase 3 item 9, described there), and the
Linux and Omarchy integrations (Preferences → Integrations, described
under "Linux and Omarchy additions"). The built-in editor is off by
default, as on the Mac: Preferences → Editor → Files open in → Built-in
editor (`[editor] file_open_mode = "builtin"`). Late in the day: the rail
icons became vector shapes (sharp at any Interface size, with the Mac's
Git and Worktrees icons), and the build and package compile with no
warnings.

The code is on GitHub, private: https://github.com/rodgtr1/cortland-linux
(`main`). Build with `bin/build` (it fetches the editor's tree-sitter
grammars on first run, like libghostty-vt), run `build/cortland`, test
with `bin/test` (six suites, 405 tests; they never touch the real Omarchy
bar), install to the launcher with `bin/install` (it asks for sudo).
Installing while Cortland is open is safe; quit and reopen it to switch,
and never run the old and new builds side by side (the newer takes over
the control socket, cutting the older window's panes off from hooks,
cortland-ctl, and the bar widget). A scripted test run on the real
display needs a short `CORTLAND_SOCKET_PATH` (under `$XDG_RUNTIME_DIR`):
past 107 bytes the socket can't be created and the run has none.

Next, in order:

1. **Use it on the real display** and note what's off: typing latency, a
   side-by-side with foot, whether the Git panel keeps refreshing while
   minimized, and the built-in editor with `file_open_mode = "builtin"`
   (fonts next to the terminal's, scrolling a long file, IME input, Format
   Document with a real Prettier or gofmt, which this machine doesn't
   have).
2. **The double prompt at start** (reported 2026-11-25): a new pane
   sometimes shows starship's two-line prompt twice, as if Enter were
   pressed. The shape is bash redrawing a multi-line prompt after a
   resize; a resize right after the shell starts reproduces it offscreen.
   It did not reproduce on the real display (fresh window, new tab with
   the sidebar open, the person's config, session, and launch
   environment), so no change was kept. Needed: when it happens (launcher,
   Super+Return, new tab, split) and whether foot does it too. A candidate
   fix, starting the shell only after the window's first frame at its
   tiled size, was tried and reverted for lack of a repro.
3. **Integrations follow-ups:** the live theme check; and an update that
   changes the bar widget's QML isn't picked up until omarchy-shell
   restarts (its hot reload keeps the component it first loaded; `omarchy-
   restart-shell` loads the new one), so a refreshed widget should ask the
   shell to load it fresh, or say a restart is needed. Hide-while-idle is
   the widget's default; check it reads well over a day of use.
4. **Phase 4:** themes beyond Omarchy, translations, README and release.
   The README needs the Codicons notice (the rail's Git icon is
   microsoft/vscode-codicons, CC BY 4.0; credited only in
   `ActivityRail.qml` so far) and an Omarchy section.
5. The open nits at the bottom of this file. (Every icon is now a vector
   shape, `VectorIcon.qml`, sharp at any Interface size; terminal
   selections clear on a plain click and when the text under them is
   redrawn.)

Skills for this machine: `~/.claude/skills/delegate` (the person's own
`/delegate`, unchanged from the Mac) and `cortland-panes` are installed;
`delegate` needs Claude running inside a Cortland pane.

Notes from testing on the real machine:

- Session restore reopens the last tabs and splits by default
  (`[behavior] restore_session`).
- Edits stop at the approval desk whenever Cortland's `[approval] mode` is
  `ask`, even if Claude itself is in its auto mode; this matches the Mac
  app. Pick Review or Auto in Preferences → Approvals to change it.
- Font and colors follow Omarchy by choice (`[font] family`, `[theme] name`).
- On the 3840×2560 display at Hyprland scale 1.67, the sidebar text read
  small next to a larger terminal font; Interface size and Sidebar text
  size (Preferences → General) are the fix.
- The `delegate` skill (the person's own, not bundled with Cortland) works
  unchanged from the Mac: installed at `~/.claude/skills/delegate`, with
  `cortland-panes` beside it. A scripted run of its split / wait / read /
  feedback loop against a test instance passed; it needs Claude running in
  a Cortland pane (`CORTLAND_ENV=1`), not foot. `pane read --source visible`
  now skips blank rows below the text, so a pane that hasn't filled its
  screen doesn't read as empty.

## Goals

- **Full Cortland, not a cut-down version.** Every feature listed below is in
  scope. The phases set the order things are built in, not what gets dropped.
- **Modern and minimal look.** Clean, crisp, very little chrome, in the spirit
  of Ghostty's look (the look only, not its code or design).
- **Fast and light.** GPU-rendered text, few dependencies, no Electron, no web
  views.
- **Compatible with the Mac app.** The same control socket protocol, agent
  hooks, `config.toml` schema, and `cortland-ctl`/`cortland-mcp` commands, so
  the `cortland-panes` skill, the hook scripts, and dotfiles work on both.
- **An Omarchy app.** Follows Omarchy's app conventions (see the `omarchy-app`
  skill): C++ and Qt Quick, qmake6, one binary, live theme following, keyboard
  first, an Arch package in the launcher.

## Architecture

| Layer | Choice | Why |
|---|---|---|
| Terminal emulation | **libghostty-vt** (Ghostty's VT core, C API, MIT, stable ABI from 1.0) | Covers nearly everything Cortland's terminal layer needs (see the table below). Its only dependency is libc. Builds as one static library. |
| Rendering | Our own Qt Quick item: Qt's scene graph (GPU), glyph atlas, HarfBuzz shaping through Qt, ligatures | The modern look comes from here, not from the engine. libghostty-vt doesn't draw. |
| App and UI | C++ and Qt Quick (QML), `QGuiApplication`, Material style themed from Omarchy | Omarchy convention; Qt is already on the system. |
| Pseudo-terminal | `forkpty`, read on a worker thread, bytes copied to both the engine and Cortland's own stream parsers | Cortland already parses some of the raw stream itself (shell integration, output matchers, server banner detection). |
| Control socket | Unix socket, newline-framed JSON, same messages as the Mac app | The protocol is defined in `Sources/CortlandIPCCore` in the Mac repo. |
| Helpers | C++ ports of `cortland-ctl`, `cortland-agent-status`, `cortland-mcp`, `cortland-telemetry` | One language, one package. The Swift versions are about 1.4k lines plus the MCP tool catalog and telemetry parsers. |
| Git | `git` command line through `QProcess` | Same approach as the Mac app. |
| Syntax highlighting | tree-sitter (already on the system) | Same grammars as the Mac app. |
| Build and packaging | qmake6 + make; libghostty-vt as a vendored static library; PKGBUILD | Omarchy convention. |

### The terminal engine sits behind our own interface

The rest of the app talks to a small `TerminalCore` interface (feed bytes,
read cells, cursor, scrollback, resize, modes, events), never to
libghostty-vt directly. The renderer, `pane read`, agent detection, and find
all sit on top of it. If libghostty-vt ever falls short, libvterm can be
swapped in behind the same interface.

### What Cortland needs from the engine

Checked against the libghostty-vt C headers (`include/ghostty/vt/*.h`):

| Cortland needs | Used by | libghostty-vt |
|---|---|---|
| Screen model: cells, styles, cursor, alternate screen | `pane read`, agent detection, ghost-text detection | `ghostty_terminal_grid_ref`, `ghostty_cell_get`, `ghostty_terminal_get` (cursor, `ACTIVE_SCREEN`) |
| Scrollback with absolute positions | `pane read --source recent --since`, find | `TOTAL_ROWS`, `SCROLLBACK_ROWS`, `SCROLL_VIEWPORT_ROW`, tracked grid refs |
| Rewrap on resize | Splits resizing | `ghostty_terminal_resize` reflows the primary screen |
| OSC 133 prompt marks and prompt jumps | Command records, prompt navigation | Per-row semantic prompt data, `SCROLL_VIEWPORT_DELTA_PROMPT` |
| Custom OSC 666 (agent status) | Agents panel | Unknown-sequence callback |
| OSC 52 clipboard, OSC 7 cwd | Clipboard, tab titles, cwd tracking | Clipboard read/write and pwd-changed callbacks |
| OSC 8 hyperlinks per cell | Clickable links | `HAS_HYPERLINK`, `ghostty_grid_ref_hyperlink_uri` |
| Kitty keyboard protocol, mouse encoding | Agent CLIs, mouse | Key and mouse encoders synced from terminal state |
| Synchronized output (2026), bracketed paste | Flicker-free agent redraws, paste | Mode queries, render-hold callback |
| Grapheme clusters, wide characters | Emoji, CJK | `ghostty_grid_ref_graphemes`, wide-cell flags |
| Notifications, progress, title | Notifications, tab titles | OSC 9/777, OSC 9;4, title callbacks |

The three items that were open before the prototype (Zig version and build
artifacts, stable scrollback positions, release status) are resolved in
`docs/engine-checklist.md`.

## Keyboard mapping

Hyprland owns Super, so the Mac's `⌘` shortcuts move to `Ctrl+Shift`, as in
other Linux terminals. Plain `Ctrl` combinations stay with the program in the
pane. The full list comes from the Mac app's `KeyboardCommandRouter.swift`
and is checked against Omarchy's default Hyprland bindings for conflicts.

| Mac | Linux | Action |
|---|---|---|
| `⌘T` / `⌘W` | `Ctrl+Shift+T` / `Ctrl+Shift+W` | New tab / close tab |
| `⌘1`–`⌘9` | `Alt+1`–`Alt+9` | Switch tab |
| `⌘D` / `⇧⌘D` | `Ctrl+Shift+D` / `Ctrl+Shift+Alt+D` | Split right / down |
| `⌘P` / `⇧⌘P` | `Ctrl+Shift+O` / `Ctrl+Shift+P` | Quick open / command palette |
| `⇧⌘J` | `Ctrl+Shift+J` | Next agent needing attention |
| `⌃⇧S` | `Ctrl+Shift+S` | Session Recall |
| `⌘B` | `Ctrl+Shift+B` | Toggle sidebar |
| `⌘C` / `⌘V` | `Ctrl+Shift+C` / `Ctrl+Shift+V` | Copy / paste |
| `⌘=` / `⌘-` / `⌘0` | `Ctrl+=` / `Ctrl+-` / `Ctrl+0` | Font zoom |
| `⌘[` / `⌘]` | `Ctrl+Shift+[` / `Ctrl+Shift+]` | Focus previous / next pane |
| `⌘F` | `Ctrl+Shift+F` | Find in the pane's scrollback |
| `⇧⌘E` / `⇧⌘G` / `⇧⌘F` | `Ctrl+Shift+E` / `Ctrl+Shift+G` / `Ctrl+Shift+Alt+F` | Files / Git / Search panel |
| `⇧⌘.` | `Ctrl+Shift+.` | Show / hide hidden files |
| `⇧⌘M` | `Ctrl+Shift+M` | Markdown: reader / editor |
| `⇧⌥F` | `Ctrl+Shift+Alt+I` | Format Document |
| `⌘L` | `Ctrl+Shift+L` | Send Selection to Agent (editor) |
| `⌘S` | `Ctrl+S` | Save (editor) |
| `⌘,` | `Ctrl+,` | Preferences |
| `⌘K` | `Ctrl+Shift+K` | Keyboard shortcuts |
| `⇧⌘H` | `Ctrl+Shift+H` | Hosts panel |

These are fixed for now, as on the Mac (which has no keybindings setting
either); `Ctrl+Shift+K` lists them all. Rebinding through a
`[keybindings]` section is an open nit below.

Inside the Git panel's commit box, `Ctrl+Enter` commits. Inside a changes
pane, single keys review: `j`/`k` next/previous change block, `J`/`K`
next/previous file, `v` Viewed, `x` collapse, `s` stage or unstage, `o`
open in the editor, `c` comment; `Ctrl+Enter` sends the review comments.
These match the Mac app, with `Ctrl` in place of `⌘`. Inside the built-in
editor: `Ctrl+/` comments or uncomments the lines, `Ctrl+]` / `Ctrl+[`
indent and outdent, `Tab` / `Shift+Tab` indent or outdent a multi-line
selection, and `Ctrl+Shift+F` finds in the file; all editor-only, since
the terminal never sees them.

## Phases

### Phase 0: Prototype the engine (done 2026-11-24)

libghostty-vt 1.0.2 is confirmed as the engine. The prototype in
`prototype/` runs a shell in a Qt Quick window and passed every engine
check: Claude Code (including Shift+Enter), Codex, Pi, nvim, btop, rewrap,
wide characters, OSC 7/52/133/666, and bracketed paste. The engine alone
parses 234 MB/s. Full results and the renderer issues it found are in
`docs/engine-checklist.md`; `prototype/terminalcore.h` is the seed of the
`TerminalCore` interface.

Still to do by hand on a real display: input latency, the look of
synchronized-output redraws, and a side-by-side with foot.

### Phase 1: A terminal that knows about agents

The first version good enough to use every day.

**Status (2026-11-24):** items 1–12 are built and tested headless (offscreen
with the GPU renderer, against real Claude Code, Codex, Pi, nvim, and btop),
and the agent hooks are installed on the development machine. Done since the
first pass:

- ~~Find in scrollback~~ (`Ctrl+Shift+F`, the engine's own search, k of n).
- ~~Drag-to-reorder tabs.~~
- ~~Installing the `cortland-panes` skill for each agent~~ (with the hooks;
  refreshed on launch, symlinks left alone).
- Throughput: two regexes filtering every output chunk were replaced, which
  halved the time to print 160 MB (6.1 s to 3.0 s). Still open: moving the
  engine onto a worker thread, for the rest of the gap to the engine's
  234 MB/s.

Still open:

- Moving the pty and engine onto a worker thread (see throughput above).
- A careful pass on a real Wayland display: input latency, crisp text at
  fractional scaling, the rail, sidebar, and tabs, and now the Git panel
  and the changes pane (scopes, Rewind, review comments, conflicts, the
  split that opens when an agent finishes). Everything so far was checked
  through offscreen screenshots and a first launch.

1. ~~Scaffold per the Omarchy layout: `bin/build`, `bin/test`, `bin/install`,
   PKGBUILD, `.desktop` file, icon, `Theme` and `Translator` classes.~~
2. ~~Terminal pane, complete:~~
   - ~~Scene-graph renderer with a glyph atlas, ligatures, crisp text at
     fractional scaling, frames synced to the display.~~ (Crispness at
     fractional scaling still needs the real-display check.)
   - ~~Scrollback, mouse selection, copy and paste, bracketed paste.~~
   - ~~OSC 7, 8, 52, 133, 666; find in scrollback; font zoom.~~
   - ~~Colors from Omarchy's `colors.toml`, following theme switches live.~~
3. ~~Tabs and up to 4 splits per tab; drag to reorder tabs; session restore of
   tabs, panes, and working directories.~~
4. ~~`config.toml` with the Mac schema (Linux-relevant keys), reloaded live,
   ignored while it fails to parse.~~
5. ~~Shell integration for zsh and bash (prompt marks, cwd, agent-exit cleanup).~~
6. ~~Control socket server and the C++ `cortland-agent-status` and
   `cortland-ctl` (pane list/current/split/focus/close/run/send/read, `wait`,
   `events --follow`).~~
7. ~~Preferences → Agents installer for Claude Code, Codex, and Pi, using the
   same hook contract and scripts as the Mac app, and refreshing installed
   helpers on launch the same way.~~
8. ~~Agents panel: live state per pane, context-usage bar, cost (port of
   `CortlandTelemetryCore`), jump to the next agent needing attention.~~
9. ~~Notifications through the freedesktop notification service (mako on
   Omarchy) with an action that focuses the pane; the window is marked urgent
   when an agent needs input.~~
10. ~~Failed commands join the attention cycle: a non-zero exit in a pane you
    aren't viewing shows a "Command failed" row in the Agents panel and joins
    `Ctrl+Shift+J`; it clears when you visit the pane or its next command
    succeeds.~~
11. ~~Git branch in the tab title, beside the directory, as on the Mac.~~
12. ~~The Mac app's look: icon rail with the Agents badge, sidebar header,
    one Agents row per tab, equal-width tabs with state dots, Rename Tab.~~

### Phase 2: Agent features

**Status (2026-11-25):** all seven items are built and tested. The Git
panel (`src/gitpanelmodel`, `GitPanel.qml`) is a rail icon with
`Ctrl+Shift+G`. `TurnCoordinator` takes turn snapshots on hooked turn
starts, counts each turn's changed files, and reports finished turns. The
changes pane (`src/changesmodel`, `ChangesPane.qml`) is a pane type in the
grid beside terminals. On Linux, review comments start from a gutter click
(Shift+click extends to a range) or `c`, since diff text is not a
selectable text view as on the Mac; Ctrl+Enter sends.

1. ~~Approval desk: Claude and Pi edits routed to inline diff cards; accept,
   reject, or remember for file, folder, or session. The four approval modes
   and `auto_allow`/`always_ask`/`worktree_auto_approve`.~~
2. ~~Worktrees panel and `pane split --worktree`.~~
3. ~~`cortland-mcp`, the MCP server, with the same tool catalog.~~
4. ~~Session Recall: search, deep search inside transcripts, read-only
   preview, resume in the right directory. Local titles for Codex sessions via
   Ollama when installed.~~
5. ~~Continue in Fresh Session (handoff files in `.cortland/handoffs/`).~~
6. ~~Git panel: status, stage, unstage, discard, commit, push, pull.~~
   Also Stage All / Unstage All, ahead/behind counts, the read-only
   "Changes vs main" list, `Ctrl+Enter` to commit, and a refresh that
   pauses while the panel is hidden.
7. ~~Changes pane:~~
   - ~~Uncommitted, This turn, and This session scopes from turn snapshots
     under `refs/worktree/cortland/turns/`, and Rewind with Undo.~~
   - ~~Gutter line numbers, collapsible files, Viewed checkboxes, file list.~~
   - ~~Keyboard review (`j`/`k`/`J`/`K`/`v`/`x`/`s`/`o`).~~
   - ~~Comments on diff lines sent to the agent as one prompt.~~
   - ~~Opens when an agent finishes a turn that changed files; "N files
     changed" in the Agents panel.~~ Linux change (2026-11-25): a checkout
     has one changes pane. Whichever agent finishes refreshes it wherever it
     is; a new one opens in the tab being looked at when an agent there
     works in that checkout, else beside the agent that finished. When
     several open panes have turns in the checkout, it shows Uncommitted,
     the whole diff, since one turn's diff would hold the other agents'
     edits and still miss the rest.
   - ~~Merge conflicts: Use current / incoming / both per conflict, then
     Stage (mark resolved).~~

### Phase 3: Files, editor, and the rest

**Status (2026-11-25):** items 1–9 are built and tested (each is described
under its item below); item 10, extensions, is deferred for now. Item 1 in more detail: the Files panel
(`src/filetreemodel`, `FilesPanel.qml`, `Ctrl+Shift+E`) shows the focused
pane's repository, or its folder outside one. Folders load as they open,
gitignored and hidden entries are dimmed when hidden files are on
(`Ctrl+Shift+.`, saved as `[editor] show_hidden_files`), and inotify
watches the open folders. Search (`src/searchmodel`, `SearchPanel.qml`,
`Ctrl+Shift+Alt+F`) runs ripgrep, or grep without it, and stops at 1000
matches or 8 seconds, saying so. Files open in `$EDITOR` in a new tab,
search results at their line (`+N`). The Mac's single "Open in Finder" item
is several here: Open Terminal Here, Show in File Manager (through
`org.freedesktop.FileManager1`), and Copy Path / Copy Relative Path.

1. ~~Sidebar: Files (git status, hidden-file toggle, refresh) and Search.~~
2. ~~Quick open and the command palette (including skill commands).~~
   `src/palette` (fuzzy scorer, skill scanner, `QuickOpenModel`),
   `FilterList.qml`, `CommandPalette.qml`. Quick open (`Ctrl+Shift+O`) runs
   `fd` (or `find`) over the focused pane's project and opens the pick in
   `$EDITOR`. The palette (`Ctrl+Shift+P`) lists the window's commands with
   their shortcuts, plus skills tagged `cortland-palette: true` in
   `~/.claude/skills` or the project's `.claude/skills`, which type their
   slash command into the focused pane. Editor-only entries (Format
   Document, Markdown read mode, Send Selection to Agent) come with item 9;
   "Show Uncommitted Changes" is a Linux addition.
3. ~~Editor, terminal mode: files open in `$EDITOR`/nvim in a pane.~~ A new
   tab beside the current one, at a line with `+N` (Files, Search, Git,
   quick open, Edit Config File).
4. ~~Clicking a file path in a pane opens it in the editor (`:line:column`,
   `~`, relative paths, and paths wrapped across rows resolved).~~
   Ctrl+click (the Mac's ⌘+click), handled before mouse reporting so it
   works inside full-screen programs too; `src/links` is the Mac's
   TerminalLinkNormalizer. Files win over URLs, a `:line[:column]` suffix
   comes off only when the bare path exists, `file://` links count, and a
   token is retried split at `=`/`,` and without git's `a/`/`b/` prefixes.
   The pointer becomes a hand only over something that will open. Links
   that aren't web or mail (ssh://, custom schemes) ask first, as on the
   Mac. The editor gets the line (`+N`); the column has nowhere to go
   until the built-in editor (item 9).
5. ~~Paste an image as a temp-file path; drop files and images on a pane.~~
   `src/droppaths` is the Mac's TerminalDropPaths and ImagePasteStore.
   Ctrl+Shift+V with an image and no text: at a shell prompt the image is
   saved to `<tmp>/cortland-pastes/paste-<id>.png` and its quoted path
   pasted; with a program running (Claude Code, Codex) the program gets
   Ctrl+V, which is how those CLIs read a clipboard image on Linux (the
   Mac's ⌘V passing through). Files dropped on a pane, or copied in a file
   manager and pasted, become quoted paths; an image dragged from a browser
   is saved first. Linux additions: a space after typed paths (iTerm2 and
   Ghostty do the same, so two drops are two arguments), and pasting
   copied files. Pastes older than a day are deleted at launch.
6. ~~A full Preferences window like the Mac app's.~~ Pages for General,
   Terminal, Editor, Agents, Approvals, and Notifications, each control
   writing its one line of `config.toml`. Appearance (themes) waits for
   Phase 4, and the Editor page gains the built-in editor's settings with
   item 9. Linux additions: **Interface size** (`[window] ui_scale`, 75–200%)
   scales the rail, sidebar, tabs, dialogs, and changes pane through Qt's
   high-DPI factor, live, while the terminal divides it back out so its text
   stays at `[font] size`. **Sidebar text size** (`[sidebar] font_size`,
   10–24 pt, default 13) enlarges the Files, Search, Git, Agents, and
   Worktrees panels' text on top of that, with their rows, icons, and the
   commit box growing to fit. `[diff] font_size` (unset follows
   `[editor] font_size`) sizes the changes pane's diff, and
   `[font] bold_is_bright` is now drawn.
7. ~~Keyboard shortcuts overlay (`?` and the palette).~~ `Ctrl+Shift+K`
   (the Mac's ⌘K; a bare `?` would be typed into the terminal) and the
   palette's "Keyboard Shortcuts": `ShortcutsOverlay.qml`, every binding by
   category with the changes pane's keys, and a filter field.
8. ~~Hosts in the sidebar (from `~/.ssh/config`, opening an `ssh` session).~~
   `src/sshhosts`, `HostsPanel.qml`, a rail icon and `Ctrl+Shift+H` (the
   Mac's ⇧⌘H). Wildcard and negated patterns and aliases that aren't safe
   shell tokens are left out, as on the Mac; double-click or Enter opens a
   tab running `ssh <alias>`. Linux additions: `Include` lines are followed
   (relative to `~/.ssh`, globs allowed), and each host shows the
   user@hostname it reaches.
9. ~~Built-in editor: tree-sitter highlighting, live reload with Reload/Keep
   Mine, Format Document, send a selection to an agent, Markdown read mode
   with wikilinks.~~ A pane type beside terminals and changes panes
   (`EditorPane.qml`, `src/editor/`), used when `[editor] file_open_mode`
   is `"builtin"`: files from the Files, Search, and Git panels, quick
   open, the changes pane's `o`, Edit Config File, `cortland-ctl
   open-diff`, and Ctrl+click (now with the column) open in a split
   beside the focused pane, or a new tab at the pane limit; a file already
   open anywhere is focused instead. Editor panes are restored with the
   session. Closing a pane or tab, or quitting, with unsaved edits asks
   first, whatever `confirm_close` says.
   - Highlighting: the Mac's grammars at its pinned revisions (Swift, Go,
     Rust, Python, TSX for all of JS/TS, Markdown's block grammar), built
     by `bin/fetch-tree-sitter-grammars` into a static library against the
     system's `tree-sitter`; the Mac's queries as `src/editor/queries/`.
     The parse is kept between edits: each edit reparses incrementally and
     recolors the lines below whose parse changed. Unlike the Mac, query
     predicates (`#match?`, `#eq?`, `#any-of?`) are evaluated, so Python's
     all-caps-only constant rule no longer colors every name. Other files
     get the Mac's regex rules (C/C++, Java, HTML, CSS, JSON, generic).
   - Files: the file's encoding is kept (UTF-8, BOMs, UTF-16, Latin-1
     fallback, with a question before a save turns Latin-1 into UTF-8) and
     CRLF line endings too; writes go through symlinks to their target and
     keep permissions; binary and over-10 MB files show a message instead.
     A save that would overwrite a change made on disk asks first.
   - Live reload (`[editor] live_reload`): inotify on the file's folder,
     so an agent's atomic replace is seen. A clean buffer follows the file
     in place (caret and scroll kept, the bottom followed); a dirty one
     shows the Reload / Keep Mine bar.
   - Format Document (`Ctrl+Shift+Alt+I`, the Format button, the context
     menu, the palette): the Mac's formatters (Prettier, preferring the
     project's own; rustfmt; gofmt; ruff or black), with `swift-format`
     straight from PATH in place of `xcrun`, the login shell's PATH, one
     undo step, caret kept.
   - Send Selection to Agent (`Ctrl+Shift+L`, the Mac's ⌘L; context menu;
     palette): a prompt with the `path:first-last` reference and an
     instruction field; Copy, Send to the one agent in the repository, or
     a menu of several, with the Mac's message format.
   - Markdown read mode (`Ctrl+Shift+M`, the Read/Edit button,
     `[editor] markdown_read_mode`): Qt's GitHub-dialect Markdown reader,
     styled from the theme in a 760 px reading column, with front matter
     dimmed on top, wikilinks to neighbouring notes, local images scaled to
     fit, and filled code blocks. A local link opens in the same pane and,
     as a Linux change, stays in read mode.
   - Linux additions: a find bar (`Ctrl+Shift+F`, matches highlighted), a
     line and column readout, Enter keeps the line's indentation, and
     `Ctrl+/` on a bare caret keeps the caret where it was.
   - Preferences → Editor: Files open in, font family, text size, wrap,
     live reload, and Markdown read mode. The palette lists Save File,
     Format Document, Send Selection to Agent, and Toggle Markdown Read
     Mode while an editor has focus.
10. Extensions: **deferred for now** (2026-11-25), not dropped. When it's
    picked up: the same `extension.toml` manifest and JSON protocol as the
    Mac, so extensions work on both; install, enable, update, remove.
    Until then `cortland-ctl extension …` still parses and the app replies
    "not supported" instead of an unknown command.

### Phase 4: Extras and release

1. Themes away from Omarchy: `[theme] name` with the four Catppuccin
   flavors and custom JSON palettes in `~/.config/cortland/themes/`. On
   Omarchy the default stays "follow the Omarchy theme".
2. Translations (Omarchy's 50 languages).
3. README with screenshots, a GitHub release, and a package in
   `omarchy-pkgs`.

## Linux and Omarchy additions

Things the Mac app can't do, all optional. Preferences → Integrations
(`src/integrations`) offers each only where it applies, and nothing is
installed or changed until its button is pressed (built 2026-11-25):

- ~~**Bar widget:**~~ Omarchy's bar is now omarchy-shell (Quickshell), not
  Waybar, so the widget is an omarchy-shell plugin
  (`src/integrations/omarchy/`, id `cortland.agents`): "Add to Bar" copies
  it to `~/.config/omarchy/plugins/cortland/` and runs `omarchy plugin
  enable`; Remove undoes both. It shows agents needing you (an agent
  waiting for input or an edit waiting for review) and working, each
  agent in the tooltip, hides while Cortland isn't running, and a click
  runs `cortland-ctl attention`. An installed widget is refreshed at
  launch, like the agent hooks. Its feed, `cortland-ctl status
  [--follow]`, prints Waybar-style JSON (`tools/barstatus`) from a new
  `status_summary` request, so Waybar users get a module to copy instead.
- ~~**Hyprland focus:**~~ `cortland-ctl attention` (`focus_attention`)
  raises the window on the next pane needing you (the Agents panel too
  when edits wait). Raising also asks Hyprland directly (`hl.dsp.focus`,
  then the classic `focuswindow`), since a request from the bar or a
  global key has no activation token; notification clicks use it too.
  Nothing changes off Hyprland. The global key is a line to copy, not an
  edit to the person's config: `o.bind("SUPER + SHIFT + J", ...)` for
  Omarchy's bindings.lua, else a hyprland.conf `bind`.
- ~~**Default terminal:**~~ "Make Cortland the Default Terminal" puts
  `cortland.desktop` first in `~/.config/xdg-terminals.list` (which
  `xdg-terminal-exec`, Omarchy's Super+Return, reads), keeping other
  entries and writing a stowed file through its link. The file is one
  line, so keeping it in dotfiles works just as well. `omarchy default
  terminal` only knows four terminals and overwrites it.
- **Finding them:** on Omarchy, a card shows once at first launch (bottom
  right, a few seconds in) with Set Up… (opens the page) and Not now;
  either answer is remembered in `~/.local/state/cortland/integrations-offered`,
  and it isn't shown when everything is already set up. The palette has
  "Set Up Desktop Integrations" wherever any applies, and the package's
  post-install message points at the page. The README's Omarchy section
  comes with Phase 4.
- **Bar widget details (2026-11-25, on the real bar):** the icon is
  Cortland's logo drawn as a shape (a tile with `>_` cut out, the bar's
  color, the urgent color when an agent needs you), sized to the icon and
  count so it spaces like its neighbours, hidden while nothing is working
  or waiting (`hideWhenIdle`, default on). Add to Bar retries the enable
  while Omarchy's background rescan finishes, since enabling at once
  failed with "unknown plugin".
- **Live theme:** `omarchy-theme-set` recolors every open pane immediately
  (not yet checked).
- ~~**Interface size and sidebar text size:**~~ `[window] ui_scale` and
  `[sidebar] font_size`, in Preferences → General, since Linux has no
  system-wide text size setting the way macOS does.

## Dropped from the Mac app

- Sparkle updates (pacman updates the package).
- Code signing and notarization scripts.
- Dock bounce (replaced by window urgency and notifications).
- macOS paths. Logs go to `~/.local/state/cortland/`; config stays in
  `~/.config/cortland/`.
- `[window] enable_blur`: Hyprland owns blur.
- The Arcade panel and its games (left out by choice).
- The Commands timeline panel, which the Mac app has since removed; its data
  stays available as `pane read --json`.

## Testing

- `bin/test`: Qt Test, run offscreen, for the backend: protocol encoding,
  hook installer, telemetry parsers, session log scanning, approval policy,
  git parsing, and the editor (`tests/editor_tests.cpp`: grammars and
  queries, incremental highlighting, line editing, encodings, live
  reload, formatting, the selection prompt, Markdown rendering).
- Reuse the Mac repo's fixtures (`Tests/Fixtures/SessionRecall`) and port the
  tests that check contracts (IPC messages, hook entries, transcript parsing).
- A protocol compatibility test: the Mac app's `cortland-ctl` and the Linux
  one send identical messages.
- An offscreen QML harness for interaction and screenshots.
- The engine checklist from phase 0, rerun before each release.

## Risks

1. **Terminal quality.** Throughput, Unicode width, input methods, and
   full-screen programs need the checklist and benchmarks from the start.
2. **Renderer polish.** Crisp text at fractional scaling and smooth scrolling
   in Qt Quick are real work. Budget for it in phase 1.
3. **Protocol drift from the Mac app.** A shared protocol document and the
   compatibility test keep them in step.
4. **Keybinding conflicts with Hyprland.** Check the mapping against the
   user's bindings, and keep everything configurable.
5. **libghostty-vt maturity.** 1.0 is recent. The `TerminalCore` interface
   keeps the fallback open.

## Open decisions

- Socket path: keep `~/.config/cortland/cortland.sock` (shared with the Mac
  app's hooks and skill), or move to `$XDG_RUNTIME_DIR`. Leaning: keep it.
- Binary and package name: `cortland` (matching the Mac app's helpers) is
  the leaning.

## Nits, for later

Small gaps against the Mac app, found by checking this plan against its
README, CHANGELOG, and default `config.toml`. None blocks daily use; pick
them up between phases.

- [x] ~~New tabs open next to the current tab, not at the end.~~
- [x] ~~`[behavior]` keys that were accepted but did nothing:
      `scroll_on_output`, `scroll_on_keystroke`, `mouse_autohide`,
      `audible_bell`.~~ All four work, in Preferences → Terminal too. The
      bell plays the sound theme's bell (libcanberra, else pw-play or
      paplay); it and the pointer hiding are unchecked on the real display.
- [x] ~~Links that aren't http, https, or mailto ask before opening.~~
      (With Ctrl+click on paths, Phase 3 item 4.)
- [x] ~~Session cost history~~ in `~/.config/cortland/session-costs.jsonl`,
      in the Mac's format: a line when a tab whose agents billed closes,
      one at quit, newest 500 kept.
- [x] ~~Git panel: long pull and push output in a height-capped scroller.~~
- [x] ~~Git panel and changes pane: preview changed images.~~ As on the
      Mac: the working-tree picture (at most 360 px tall, never wider than
      the pane) with "PNG · 800×500 · 2.3 kB" under it, and no +N −M. A
      deleted image, or one that won't decode, keeps "Binary file not
      shown". SVG needs `qt6-svg`, WebP/HEIC/TIFF `qt6-imageformats`
      (optdepends).
- [x] ~~Changes pane: long lines are clipped.~~ They soft-wrap, as on the
      Mac, with the line numbers and comment icon on the first line.
- [x] ~~Changes pane: select diff text and copy it, and comment from a
      selection.~~ By whole lines: drag over the code (Shift+click
      extends), Ctrl+C or Ctrl+Shift+C copies their code, `c` or the
      right-click menu comments on them, Esc or a click clears.
      Within-line selection isn't there (rows are separate Text items).
- [x] ~~The see-through band in dialogs.~~ Material's dialog background
      blends wrongly in a translucent window (`[window] opacity` below 1);
      every dialog is now a `ThemedDialog` with a plain background.
- [x] ~~Built-in editor: search results carry the search term~~ into the
      editor, which highlights it (Esc clears).
- [ ] Built-in editor: opening a very large file takes about 0.8 s for
      24,000 lines (was 0.9; one tree-sitter query now serves the whole
      document). What's left is Qt's own: about 0.3 s laying out the text
      and the rest QSyntaxHighlighter applying formats line by line.
      Coloring in slices after opening was tried and doesn't help: the
      TextEdit's cost per recolored line grows with the document (about
      3 ms a line here). Going further means a custom text view. Editing
      is fine (about 15 ms an edit).
- [ ] Rebindable shortcuts (`[keybindings]` in `config.toml`); neither app
      has them yet.
- [x] ~~Audit of finished items against the Mac (2026-11-25)~~, all fixed:
      notifications are replaced per pane and withdrawn when stale (agent
      working or idle again, failed mark cleared, pane closed, Cortland
      active), and "Command failed" waits for the failed-command mark;
      approval cards show the pane and how long it has waited, every new
      request flags the window and (with needs_input) notifies; a
      session-only "Auto-approve Agent Edits" in the palette and on the
      Approvals page; `agent_list` carries `worktree`; the changes pane
      won't mark a conflicted file Viewed and offers a menu for a line with
      several comments; the Worktrees panel has agent state, changed and
      conflicted counts, the Mac's ordering, Diff, and confirm dialogs for
      Merge and Remove (with a fresh status read); Session Recall takes
      Ctrl+1/2/3; the terminal scrollbar drags; the Git panel list takes
      Up/Down, Enter, and Space; Continue in Fresh Session on a pane with
      no agent says so.
- [ ] Unverified from the audit: the Git panel may keep refreshing while
      the window is minimized (the Mac also checks occlusion).
- [ ] Session Recall: confirm the Ollama model tag for Codex titles
      (`gemma4:12b` is a guess; the Mac app's is Apple-only).
