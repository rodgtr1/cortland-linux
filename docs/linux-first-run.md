# Linux first run

From a clean install to a first visible agent result, on Omarchy and on other
Wayland desktops, plus a ten-minute acceptance walkthrough.

This walkthrough targets the Linux build on `main`. The one-line installer
downloads the latest release, which may have an earlier setup flow. For
release testing, use the candidate build and record its version. If you
don't see the setup dialog, follow the Preferences path in [§1.3](#13-connect-an-agent-sign-in-vs-hooks).

## 1. Quickstart

### Before you start: what you need

| | Required? | Notes |
|---|---|---|
| A Wayland session | Required | Built and tested on Omarchy (Arch + Hyprland). Other Wayland desktops should work, but nobody has tested them. |
| `curl` | Required for the command below | The AppImage path also needs `sha256sum` or `shasum`. |
| Arch: `git`, `base-devel` | Required on Arch | The one-line install builds the package with `makepkg`. Omarchy already has these. Anywhere else: `sudo pacman -S --needed base-devel git`. |
| An agent CLI: `claude`, `codex`, `pi`, `agy` or `grok` | Required for an agent result | You install it and sign in to it yourself. Cortland never installs one. Without one, Cortland is a plain terminal. |
| `bubblewrap`, `ripgrep`, `fd`, `github-cli`, `qt6-svg`, `qt6-imageformats`, formatters | Optional | See "Optional extras" in the README's [Shipped skills](../README.md#shipped-skills) section and the PKGBUILD's `optdepends`. Nothing on the first run needs them. |
| Omarchy bar, Waybar, Hyprland, `xdg-terminal-exec` | Optional | Only for the desktop extras ([§1.5](#15-desktop-extras-optional-skippable)). |

**Cost.** Cortland is free (Apache-2.0) and has no account. Each agent uses
its own subscription or API key, and Cortland shows the cost the agent reports
once hooks are installed. Some features start extra agent sessions, and each
of those uses tokens: the delegate and second-opinion skills (on by default,
but they only run when you ask for them), tasks, and the work queue (its reviewer is
another model). Session titles are the agent's own, so they use no extra
tokens; a session without one shows the tab's title in the Agents panel and
its first prompt in Session Recall. The remote API is off by default.

### 1.1 Install

Any distro:

```sh
curl -fsSL https://cortland.app/install.sh | sh
```

- **On Arch and Omarchy**, it builds the latest release with `makepkg -si`
  from `aur/cortland/PKGBUILD`, and makepkg asks for your sudo password. When
  the package installs, it prints a one-time note pointing to
  **Preferences (Ctrl+,) → Integrations**.
- **On other distros**, it downloads the release's AppImage, checks its
  SHA-256, unpacks it into `~/.local/share/cortland/app/`, and adds
  `~/.local/bin/cortland` and a launcher entry. It needs no root and no FUSE.
  It's x86_64 only. If `~/.local/bin` isn't on your `PATH`, it prints the line
  that adds it, and a new login shell picks that up.
- **Options:** `--version vX.Y.Z`, `--appimage` (use the AppImage on Arch
  too), `--uninstall` (your settings stay), `--yes`, `--url URL` and
  `--help`. Run it again to upgrade.

The README's [Install](../README.md#install) section covers installing from
source (`bin/install` at a release tag).

### 1.2 First launch

1. Open **Cortland** from the app launcher, or run `cortland`. Only one
   Cortland runs at a time: launching it again opens a new tab in the window
   that's already open.
2. On a fresh local launch, choose **Get started** in **Welcome to
   Cortland**, or **Skip setup** to go straight to the terminal. Reopen
   setup with `Ctrl+Shift+P` → **Show First-Run Setup** or **Preferences →
   General → Show first-run setup…**.
3. In **Connect your agents**, check the command on `PATH`, the
   settings folder and hook status separately. Select the agents you want and
   press **Connect**, or continue without connecting any. If a CLI has
   never run, follow §1.3 and use **Check again**.
4. **Fit it into your desktop** appears only when desktop options apply.
   **Next** leaves desktop settings alone. In **Start working**, open a
   project, recall a session, start a detected agent or press **Done**.

### 1.3 Connect an agent: sign-in vs hooks

These are two separate steps, and neither one does the other.

- **Sign-in** belongs to the agent CLI. Run `claude`, `codex`, `pi`, `agy`
  or `grok` in a pane and follow its own login. Cortland never sees or stores your
  credentials.
- **Hooks** are lines Cortland adds to the agent's own settings, so the agent
  can report its state, context usage and cost live (Grok's only its state so
  far). With hooks, Claude Code's
  and agy's file edits can also go through Cortland's approvals and changes
  pane. Installing hooks also installs the `cortland-panes`, `cortland-queue`
  and (unless you turn them off) `delegate` and `second-opinion` skills, and copies `cortland-ctl`
  and the hook helpers into `~/.local/bin`.

To install hooks, open **Preferences** (`Ctrl+,`) → **Agents** → **Agent
integrations** and press **Install** next to each agent, or run:

```sh
cortland --install-agent-hooks     # prints "<agent>: installed" or "<agent>: not detected, skipped"
                                   # (with "…is on PATH but ~/.<dir> doesn't exist yet: run it once" when that's why)
```

The command works while Cortland is open, and you can run it more than once.

To see what Cortland finds without changing anything, run `cortland doctor`
(exactly that, with no other arguments). It needs no display and no running
Cortland, and it never opens a window, starts cortlandd, runs an agent, writes
settings or hooks, or uses the network. It prints one line per check (app
version and build, cortlandd, display and renderer, each agent's CLI, settings
and hooks, Git, the sandbox, desktop integrations) as `ok`, `warn`, `FAIL`,
`unavailable`, `unknown` or `optional`, with a remedy under anything you can
fix. The report holds no paths, names, keys or logs, so it's safe to paste
into a bug report. It exits 1 when any check is `FAIL`, else 0.
`cortland -e doctor` still runs a program named `doctor` in a new pane.
Each agent's row shows three separate facts, for example
`claude on PATH · ~/.claude found · No hooks`:

- **The CLI on PATH**: `claude`, `codex`, `pi`, `agy` or `grok` is an executable
  on Cortland's `PATH`. Cortland only looks it up; it never runs it.
- **The settings folder**: `~/.claude`, `~/.codex`, `~/.pi`, `~/.grok`, or
  `~/.gemini/antigravity-cli` for agy. This is what "detected" has always
  meant, and **Install** needs it.
- **Hooks**: Cortland's entries are in that agent's settings.
- **Skills** (once the hooks are in): the cortland-panes and cortland-queue
  skills are there. **Skills missing** means **Reinstall** will add them; a
  launch doesn't put back a skill set whose cortland-panes was deleted.

**Install** and **Reinstall** say in the agent's row what happened and when.

Under the facts, a line says what to do:

| Situation | Guidance | Button |
|---|---|---|
| No CLI, no folder | Install the agent, run it once, then check again | **Install** (disabled) |
| CLI on PATH, no folder yet (installed but never launched) | Run it once in a terminal (signing in can wait), then check again | **Install** (disabled) |
| CLI and folder, no hooks | Installing adds Cortland's hooks there | **Install** |
| CLI and hooks | None: connected | **Reinstall** |
| Folder (or hooks) but no CLI on PATH (stale config) | It may be left over from an uninstall; if the agent is installed elsewhere, hooks can still be installed, and adding its folder to `PATH` lets new panes start it | **Install** / **Reinstall** |

A freshly installed CLI usually creates its folder the first time it runs, so
run it once, then install the hooks. You don't need to sign in first, and
Cortland never says whether you are: the CLI asks when you start it. First
run's **Connect your agents** step shows the same three facts and guidance.

Hooks go into `~/.claude/settings.json`, `~/.codex/config.toml`,
`~/.pi/agent/extensions/cortland-status.ts`, the `cortland` set in
`~/.gemini/config/hooks.json` and `~/.grok/hooks/cortland.json`. Cortland refreshes hooks that are already
installed every time it starts, but never creates new ones on launch. They
stay silent while Cortland isn't running.

**Removing hooks.** **Remove…** (on any agent with Cortland's hooks or skills)
first shows what will change and what stays, and changes nothing until you
press its **Remove**. It takes out only what Cortland wrote: the hook entries
whose commands are exactly Cortland's (the edit gate included), Pi's
`cortland-status.ts`, agy's `cortland` hook set, Grok's `cortland.json`, and the `cortland-panes`,
`cortland-queue` and Cortland-marked `delegate` and `second-opinion` skill
folders. It keeps your
own hooks and settings, Codex's `[features] hooks = true`, any skill that's a
link or contains modified or extra files, and unmarked delegate and
second-opinion directories.
It edits linked settings through the link and keeps the shared helpers in
`~/.local/bin`. If a settings file doesn't parse, or something runs
`cortland-agent-status` or `cortland-telemetry` in a way Cortland didn't write,
it refuses, says where, and changes nothing. Removal also stops if the Pi
extension or Antigravity hook set differs from the bundled version, or Grok's
`cortland.json` holds anything else. Once
the hooks are gone, startup refresh leaves that agent alone until you press
**Install**.

`install.sh --uninstall` checks for the hooks before it removes anything,
lists where they are, and points at **Preferences → Agents → Remove** (asking
whether to go on when it can). Cortland removed, it says which files still
have them.

**Without hooks**, Cortland guesses the agent's state from its output
(prompt phrases, spinner text, and a quiet spell after working). You get no
cost, no context usage, no edit approvals, and the changes pane doesn't open
after a turn.

### 1.4 First visible agent result

1. Open a tab in a git repository (`Ctrl+Shift+T`, then `cd` into it) and run
   your agent, for example `claude`.
2. Ask it for something small that edits a file, such as "add a line to
   NOTES.md".
3. Open the **Agents** panel (`Ctrl+Shift+A`). The session's row shows
   working, then done (or needs you), with its context usage and cost.
4. With hooks installed, the turn's diff opens beside the agent. That's the
   default setting **Show the changes beside the agent**, under **When an
   agent finishes a turn that changed files**. If the agent asks for approval,
   `Ctrl+Shift+J` jumps to it.

That's the first result.

### 1.5 Desktop extras (optional, skippable)

They're all in **Preferences → Integrations**, which you can also reach with
the command palette (`Ctrl+Shift+P`) → **Set Up Desktop Integrations**. That
palette entry only appears when at least one extra applies. Each section shows
only where it applies, and nothing changes until you press its button:

| Section | Shown when | What it changes | Undo |
|---|---|---|---|
| **Omarchy bar** → **Add to Bar** | `omarchy-shell` is on `PATH` | Writes `~/.config/omarchy/plugins/cortland/` and runs `omarchy plugin enable cortland.agents right` | Press **Remove** |
| **Waybar** | `waybar` is on `PATH` | Nothing: it shows a `custom/cortland` module for you to paste | Delete what you pasted, then restart Waybar |
| **Keyboard shortcut** | Hyprland is running or installed | Nothing: it shows a line for `~/.config/hypr/bindings.lua` (Omarchy) or `~/.config/hypr/hyprland.conf` | Delete the line |
| **Default terminal** → **Make Cortland the Default Terminal…** | `xdg-terminal-exec` is on `PATH`; the button is disabled until `cortland.desktop` is installed | Shows what it will change, then puts `cortland.desktop` first in `~/.config/xdg-terminals.list` and records the list as it was in `~/.local/state/cortland/default-terminal.json` | Press **Restore …** (see below) |

**Restoring the default terminal.** The first time Cortland makes itself
the default, it records the list as it was; clicking again later keeps that
first record. **Restore …** shows a preview, then takes Cortland's line off the
top and nothing else: entries, comments, blank lines and order you changed
since stay as they are. A `cortland.desktop` line that was already in the list
goes back between the same neighbours, the two header comments Cortland added
to an empty list go, and a list Cortland created is deleted if nothing else
was added to it. A stowed (symlinked) list is edited through its link.
Restore changes nothing and says why when the list now leads to a different
file, when the old place of `cortland.desktop` is ambiguous, or when it can't
write. If Cortland isn't first any more, there is nothing of its to undo. A
list changed by an older build has no record, so Cortland doesn't guess what
came before: move or delete the `cortland.desktop` line yourself. On Omarchy,
`omarchy default terminal <alacritty|foot|ghostty|kitty>` also switches, but
rewrites the whole list with one entry. `xdg-terminal-exec` reads
`~/.config/<desktop>-xdg-terminals.list` (for each name in
`XDG_CURRENT_DESKTOP`) before `xdg-terminals.list`; Cortland never changes
that file and the page warns when it exists.

**Before uninstalling**, undo what Cortland added outside its own files:
the bar widget (**Remove**), the default terminal (**Restore …**) and agent
hooks (**Preferences → Agents → Remove…**). The bottom of the Integrations
page lists them, with a button to the Agents page.

On a desktop with none of these, the page says **No Omarchy bar, Waybar,
Hyprland, or xdg-terminal-exec was found on this machine.**

Opening **Preferences → Integrations** alone leaves desktop settings
unchanged. If you skip setup, Omarchy may still offer its separate
integrations card on a later launch. Choose **Not now** to dismiss it.

**Restart needs:**

| After | Restart needed |
|---|---|
| Installing or upgrading while Cortland runs | Quit and reopen Cortland. Agents keep running in `cortlandd`. |
| Installing hooks | Start a **new** agent session. Agent CLIs read their settings when a session starts. This is the agent CLIs' behavior, not Cortland's, and the walkthrough checks it. |
| Bar widget | None. Cortland asks the bar to rescan. |
| Default terminal | None. The next launch through `xdg-terminal-exec` (Super+Return on Omarchy) uses it. |
| Hyprland line | Hyprland reloads its config on save. If it doesn't, run `hyprctl reload`. |
| Waybar module | Restart Waybar. |
| `config.toml` and most Preferences | None. They reload live. **Load Cortland's shell integration** applies to new panes, and **Agent permissions** apply to the next agent you start. |
| `~/.local/bin` added to `PATH` | Open a new login shell. |

### 1.6 Other Wayland desktops

The same one-line install works. Without both pacman and makepkg it uses
the AppImage. Then:

- The same setup dialog appears on a fresh local launch. Without desktop
  extras it goes straight from **Connect your agents** to **Start working**.
- **Integrations** shows only what's present: Waybar, Hyprland, or the default
  terminal when `xdg-terminal-exec` is installed. On GNOME or KDE without
  these, it shows the "No Omarchy bar…" line.
- On Omarchy, the theme and font follow Omarchy's. Elsewhere, set **Font family** and
  **Font size** under **Preferences → Terminal**.
- Hooks, the Agents panel and the first agent result work the same as on
  Omarchy ([§1.3](#13-connect-an-agent-sign-in-vs-hooks), [§1.4](#14-first-visible-agent-result)).

## 2. Ten-minute acceptance walkthrough

Use a **separate test user** with Cortland installed. Start the desktop
session as that user before step A. Changing `HOME` inside
a pane affects commands launched there, but Preferences still uses the
home directory of the running application. Keep a
second, non-Omarchy session ready (a VM or another machine) for step F. The
times are targets. If a step runs over, note that as a finding, not a failure.

| Time | Step | Do | Pass when |
|---|---|---|---|
| 0:00–1:30 | **A. Launch** | Start the candidate from the launcher with a fresh profile and no restored sessions. | **Welcome to Cortland** appears without a second desktop prompt. |
| 1:30–3:00 | **B. Skip / reopen** | Press **Skip setup**. Quit and reopen. Use `Ctrl+Shift+P` → **Show First-Run Setup**, then **Get started**. | The terminal is usable after skipping. Setup stays closed until requested. No hooks, widget or default terminal changes were applied. **Connect your agents** opens with nothing selected. |
| 3:00–4:30 | **C. No CLI** | With no `~/.claude`, `~/.codex`, `~/.pi`, `~/.grok` or `~/.gemini/antigravity-cli`, skip setup, open **Preferences → Agents**, then close Preferences and run `cortland --install-agent-hooks`. | Every agent shows `No ~/.claude` (for Claude) and **No hooks**, with **Install** disabled; one whose CLI is installed shows `claude on PATH` (for Claude) and says to run it once. The command prints five `not detected, skipped` lines (with "run it once" for a CLI on `PATH`) and exits 0. |
| 4:30–6:30 | **D. Signed-out CLI** | Run the agent CLI once without signing in (Ctrl+C at its login screen), then reopen **Preferences → Agents** and press **Install**. | The row now shows `~/.claude found · No hooks` (for Claude), then **Hooks installed · Skills installed** and **Reinstall**. No sign-in was needed, and the CLI still asks you to log in when started. Nothing in Cortland asked for credentials. |
| 6:30–8:30 | **E. Configured agent** | Use a signed-in agent with hooks, in a **new** session in a test repo. Ask for a one-line file edit. Open the **Agents** panel (`Ctrl+Shift+A`). | The row goes from working to done (or needs you) and shows cost and context. The changes pane opens beside the agent with the diff. Also record whether a session started *before* the hooks were installed reports live state. |
| 8:30–10:00 | **F. Non-Omarchy** | In the prepared non-Omarchy session, launch Cortland and open **Preferences → Integrations**. | Setup works without Omarchy. Only the sections that apply are shown, or the **No Omarchy bar, Waybar, Hyprland, or xdg-terminal-exec was found on this machine.** line. Steps C–E behave the same. |

Before step C, I checked the commands it uses offline, in a scratch HOME. In
the evidence folder for queue item `qtgy9` (`.cortland/queue/reports/qtgy9/` in the main checkout), `install-agent-hooks-scratch-home.txt`
shows `--install-agent-hooks` with no agent folders (all four skipped) and with
only an empty `~/.claude` (Claude Code installed, with no `claude` binary and
no sign-in), and `help-output.txt` has `install.sh --help` and
`cortland --help`.

## 3. Removal checks

- Preview removal and cancel. Check that the settings and skills are unchanged.
- Add a local edit to a bundled skill. Confirm removal keeps the edited
  directory and its contents while removing the unmodified hooks.
- Change the body of the Pi extension, or add a handler inside Antigravity's
  `cortland` set or Grok's `cortland.json`. Confirm removal stops and identifies the file for review.
- Restore the original content, remove the integration and restart.
  Confirm the hooks stay absent and other agents still work.

## 4. Proposed UI checks

- Mark a session started before its hooks were installed as "restart to see
  live state" in the Agents panel.

## 5. To verify on cortland.app before launch

Check these against the live site. Nothing here assumes what the site says
now, and nothing was published.

- [ ] `https://cortland.app/install.sh` serves the same script as
      [`install.sh`](../install.sh) on the release tag (compare checksums).
- [ ] The install command shown on the site matches the README:
      `curl -fsSL https://cortland.app/install.sh | sh`.
- [ ] The site states that Linux is tested only on Omarchy (Arch + Hyprland),
      that other Wayland desktops are untested, and that the AppImage is
      x86_64 only.
- [ ] The site says agent CLIs are installed and signed into separately, and
      that agent usage is billed by the agent's provider, not by Cortland.
- [ ] The version on the site matches the newest Linux release tag.
- [ ] Setup screenshots match the release, including **Get started**,
      **Skip setup**, **Connect your agents** and the optional desktop step.
- [ ] The site's links to the README, releases and issues resolve to
      `github.com/rodgtr1/cortland-linux`.
