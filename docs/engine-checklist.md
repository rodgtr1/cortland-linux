# Engine checklist (Phase 0)

Results of running the Phase 0 prototype (since removed; see the git history) with **libghostty-vt 1.0.2**,
built with Zig 0.17.1, on Omarchy (Hyprland, Arch, Ryzen 5 5600X), 2026-11-24.
Rerun these before each release.

The prototype runs headless (`QT_QPA_PLATFORM=offscreen`) under a script
driver (`--script`) that types, sends key events through the real input path,
resizes the window, takes screenshots, and dumps the visible text.

**Verdict: libghostty-vt passes every engine check. It is the engine.**

## Programs

| Check | Result | Notes |
|---|---|---|
| Shell (bash, Omarchy prompt) | Pass | Prompt colors, title from the shell's own escape codes. |
| Claude Code 2.1 | Pass | Renders fully; typing works; Ctrl+C twice exits cleanly. |
| Shift+Enter in Claude Code | Pass | Inserts a new line in the prompt instead of submitting, so the kitty keyboard protocol works end to end. |
| Codex | Pass | Sign-in screen renders correctly. Codex isn't signed in on this machine, so a full session wasn't tested. |
| Pi 1.6 | Pass | Startup screen, footer, and status bar render; Ctrl+C and Ctrl+D work. |
| nvim | Pass | Alternate screen, syntax colors, `G`, `:q` restores the shell screen. |
| btop | Pass | Full-screen layout, box drawing, graphs, colors. |

## Escape sequences and engine features

| Check | Result | Notes |
|---|---|---|
| Bold, italic, underline, faint, strikethrough, inverse | Pass | |
| 256 colors and truecolor | Pass | |
| Omarchy palette | Pass | Read from the theme's `foot.ini`. |
| Wide characters (CJK) | Pass | Occupy two cells; the rest of the row stays aligned. |
| Grapheme clusters (emoji with skin tone, ZWJ family, flags) | Pass (engine) | The engine keeps each cluster in one cell. The prototype painter draws them badly; see Renderer below. |
| Rewrap on resize | Pass | A 153-character line rewraps narrower and back again, with no loss. |
| OSC 7 (working directory) | Pass | Callback fires with the URL. |
| OSC 52 (clipboard write) | Pass | Text reaches the system clipboard. |
| OSC 133 (prompt marks) | Pass | Prompt, output, and command-end events arrive; Ctrl+Shift+Up jumps between prompts. |
| OSC 666 (agent status) | Pass | Unknown OSCs reach the app through the unknown-sequence callback (tested with a made-up payload; the real one is `666;vte.ext.cortland.agent=<token>`, see `docs/protocol.md`). |
| Title (OSC 0/2) | Pass | |
| Bracketed paste | Pass | Encoded by the engine from the current mode. |
| Synchronized output (2026) | Wired | Render-hold callback connected; Claude Code's redraws showed no tearing in screenshots. Needs a visual check on a real display. |

## Speed and size

| Measure | Result |
|---|---|
| Engine alone, 100 MB of mixed text (30% colored lines, some CJK and emoji) | **234 MB/s** (0.43 s) |
| Full prototype: pty, engine, and QPainter painting, `cat` of the same 100 MB | about **65 MB/s** (1.54 s, after 0.1 s startup) |
| Startup to first frame and exit | about 0.1 s |
| Idle memory, one pane (whole process including Qt Quick) | about 115 MB RSS |

The prototype painter is the bottleneck, not the engine. The Phase 1
scene-graph renderer should close most of that gap.

## Open items from the plan, resolved

1. **Zig version and build artifacts.** Zig 0.17.x (pinned in `mise.toml`).
   The build installs a static library, a shared library, headers under
   `include/ghostty/`, and pkg-config and CMake files. `bin/fetch-ghostty-vt`
   downloads the signed release tarballs, verifies them with minisign and
   SHA256SUMS, and builds offline. It takes about 2.5 minutes.
2. **Stable scrollback positions for `pane read --since`.** Not needed from the
   engine. The Mac app's cursor is `generation:total` over its own rolling
   buffer of raw pty bytes (`TerminalText.recentReadSnapshot`), so it is
   engine-independent and ports as-is. For anything that does need a line
   reference, tracked grid refs report `GHOSTTY_NO_VALUE` once their line has
   been evicted, so staleness is detectable.
3. **Release and stability.** Tags `vt-1.0.0`, `vt-1.0.1`, `vt-1.0.2` exist;
   the headers state "The C ABI is stable from 1.0"; signed release tarballs
   are published at `release.files.ghostty.org/libghostty-vt/`.

## Renderer issues found (Phase 1 work, not engine problems)

The prototype draws with QPainter, one string per run. It shows what the real
renderer must handle:

- **Emoji sequences.** Skin-tone modifiers, ZWJ sequences, and flags are drawn
  as separate glyphs. The renderer must shape each cluster as a unit with a
  color emoji font.
- **Box drawing and block characters.** Some line characters don't join between
  rows when they come from a fallback font. Terminals draw these procedurally
  (Ghostty, foot, and kitty all do); ours should too.
- **Fallback font advances.** Non-ASCII glyphs are placed cell by cell to stay
  on the grid; the glyph atlas makes this the normal path.
- **Not yet built:** mouse selection, mouse reporting to programs, IME input,
  cursor blink, the scrollbar, and focus reporting.
- **Key input** maps Qt key codes on a US layout. The real version should map
  physical keys from the native scan code so the kitty protocol reports the
  right key on other layouts.
