# Linux first run

From a clean install to a first visible agent result, on Omarchy and on other
Wayland desktops, plus a ten-minute acceptance walkthrough.

What's here was checked against the source on `main` (the README,
[`install.sh`](../install.sh), [`aur/cortland/`](../aur/cortland/PKGBUILD),
[`src/PreferencesDialog.qml`](../src/PreferencesDialog.qml),
[`src/integrations.cpp`](../src/integrations.cpp),
[`src/agentinstaller.cpp`](../src/agentinstaller.cpp) and
[`src/main.cpp`](../src/main.cpp)). Labels in **bold** are the strings the
app shows today. Parts 1–3 describe what ships now. Part 4 lists UI checks
that are only proposals. Part 5 covers the website.

## 1. Quickstart (shipped)

### Before you start: what you need

| | Required? | Notes |
|---|---|---|
| A Wayland session | Required | Built and tested on Omarchy (Arch + Hyprland). Other Wayland desktops should work, but nobody has tested them. |
| `curl` or `wget`, `sha256sum` | Required for the one-line install | `install.sh` stops if it can't find them. |
| Arch: `git`, `base-devel` | Required on Arch | The one-line install builds the package with `makepkg`. Omarchy already has these. Anywhere else: `sudo pacman -S --needed base-devel git`. |
| An agent CLI: `claude`, `codex`, `pi` or `agy` | Required for an agent result | You install it and sign in to it yourself. Cortland never installs one. Without one, Cortland is a plain terminal. |
| `bubblewrap`, `ripgrep`, `fd`, `github-cli`, `ollama`, `qt6-svg`, `qt6-imageformats`, formatters | Optional | See "Optional extras" in the README's [Shipped skills](../README.md#shipped-skills) section and the PKGBUILD's `optdepends`. Nothing on the first run needs them. |
| Omarchy bar, Waybar, Hyprland, `xdg-terminal-exec` | Optional | Only for the desktop extras ([§1.5](#15-desktop-extras-optional-skippable)). |

**Cost.** Cortland is free (Apache-2.0) and has no account. Each agent uses
its own subscription or API key, and Cortland shows the cost the agent reports
once hooks are installed. Some features start extra agent sessions, and each
of those uses tokens: the delegate skill (on by default, but it only runs when
you ask for it), tasks, and the work queue (off by default; its reviewer is
another model). Session titles come only from a local Ollama, never a cloud
model. The remote API is off by default.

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
2. **Omarchy only:** after about 2.5 s, a card appears at the bottom right:
   **Cortland works with your Omarchy desktop**, with the buttons **Not now**
   and **Set Up…**. Either button dismisses it for good, and nothing changes
   until you press a button on the Integrations page. See [§1.5](#15-desktop-extras-optional-skippable).
3. Off Omarchy, no card appears.

### 1.3 Connect an agent: sign-in vs hooks

These are two separate steps, and neither one does the other.

- **Sign-in** belongs to the agent CLI. Run `claude`, `codex`, `pi` or `agy`
  in a pane and follow its own login. Cortland never sees or stores your
  credentials.
- **Hooks** are lines Cortland adds to the agent's own settings, so the agent
  can report its state, context usage and cost live. With hooks, Claude Code's
  and agy's file edits can also go through Cortland's approvals and changes
  pane. Installing hooks also installs the `cortland-panes`, `cortland-queue`
  and (unless you turn it off) `delegate` skills, and copies `cortland-ctl`
  and the hook helpers into `~/.local/bin`.

To install hooks, open **Preferences** (`Ctrl+,`) → **Agents** → **Agent
integrations** and press **Install** next to each agent, or run:

```sh
cortland --install-agent-hooks     # prints "<agent>: installed" or "<agent>: not detected, skipped"
                                   # (with "…is on PATH but ~/.<dir> doesn't exist yet: run it once" when that's why)
```

The command works while Cortland is open, and you can run it more than once.
Each agent's row shows three separate facts, for example
`claude on PATH · ~/.claude found · No hooks`:

- **The CLI on PATH**: `claude`, `codex`, `pi` or `agy` is an executable on
  Cortland's `PATH`. Cortland only looks it up; it never runs it.
- **The settings folder**: `~/.claude`, `~/.codex`, `~/.pi`, or
  `~/.gemini/antigravity-cli` for agy. This is what "detected" has always
  meant, and **Install** needs it.
- **Hooks**: Cortland's entries are in that agent's settings.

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
`~/.pi/agent/extensions/cortland-status.ts` and the `cortland` set in
`~/.gemini/config/hooks.json`. Cortland refreshes hooks that are already
installed every time it starts, but never creates new ones on launch. They
stay silent while Cortland isn't running.

**Removing hooks.** **Remove…** (on any agent with Cortland's hooks or skills)
first shows what will change and what stays, and changes nothing until you
press its **Remove**. It takes out only what Cortland wrote: the hook entries
whose commands are exactly Cortland's (the edit gate included), Pi's
`cortland-status.ts`, agy's `cortland` hook set, and the `cortland-panes`,
`cortland-queue` and Cortland-marked `delegate` skill folders. It keeps your
own hooks and settings, Codex's `[features] hooks = true`, any skill that's a
link, unmarked, or has files Cortland didn't write, symlinked settings files
(edited through the link), and the helpers in `~/.local/bin`, which panes and
other agents still use. If a settings file doesn't parse, or something runs
`cortland-agent-status` or `cortland-telemetry` in a way Cortland didn't write,
it refuses, says where, and changes nothing. Once the hooks are gone the
launch refresh leaves that agent alone, so nothing comes back until you press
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
| **Default terminal** → **Make Cortland the Default Terminal** | `xdg-terminal-exec` is on `PATH`; the button is disabled until `cortland.desktop` is installed | Puts `cortland.desktop` first in `~/.config/xdg-terminals.list` | Run `omarchy default terminal`, or edit the list |

On a desktop with none of these, the page says **No Omarchy bar, Waybar,
Hyprland, or xdg-terminal-exec was found on this machine.**

**To skip every desktop change**, press **Not now**. Both **Not now** and
**Set Up…** write `~/.local/state/cortland/integrations-offered` so the
card won't return. Ignoring the card leaves it eligible to appear again.
Opening Integrations alone doesn't change desktop settings.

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

The same one-line install works. On distros other than Arch it uses the
AppImage. Then:

- No first-launch card appears.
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
| 0:00–1:30 | **A. Launch** | Start Cortland from the launcher. Wait 3 s. | The window opens. On Omarchy, the **Cortland works with your Omarchy desktop** card appears at the bottom right. |
| 1:30–3:00 | **B. Skip / reopen** | Press **Not now**. Quit and reopen Cortland. Then use `Ctrl+Shift+P` → **Set Up Desktop Integrations**. | The card doesn't return. `~/.local/state/cortland/integrations-offered` exists. The palette opens **Preferences → Integrations**. No file under `~/.config/omarchy/plugins/` or `~/.config/xdg-terminals.list` has changed. |
| 3:00–4:30 | **C. No CLI** | With no `~/.claude`, `~/.codex`, `~/.pi` or `~/.gemini/antigravity-cli`, open **Preferences → Agents** and run `cortland --install-agent-hooks`. | Every agent shows **No ~/.<folder>** and **No hooks**, with **Install** disabled; one whose CLI is installed shows **<cli> on PATH** and says to run it once. The command prints four `not detected, skipped` lines (with "run it once" for a CLI on `PATH`) and exits 0. |
| 4:30–6:30 | **D. Signed-out CLI** | Run the agent CLI once without signing in (Ctrl+C at its login screen), then reopen **Preferences → Agents** and press **Install**. | The row now shows **~/.<folder> found · No hooks**, then **Hooks installed** and **Reinstall**. No sign-in was needed, and the CLI still asks you to log in when started. Nothing in Cortland asked for credentials. |
| 6:30–8:30 | **E. Configured agent** | Use a signed-in agent with hooks, in a **new** session in a test repo. Ask for a one-line file edit. Open the **Agents** panel (`Ctrl+Shift+A`). | The row goes from working to done (or needs you) and shows cost and context. The changes pane opens beside the agent with the diff. Also record whether a session started *before* the hooks were installed reports live state. |
| 8:30–10:00 | **F. Non-Omarchy** | In the prepared non-Omarchy session, launch Cortland and open **Preferences → Integrations**. | No first-launch card. Only the sections that apply are shown, or the **No Omarchy bar, Waybar, Hyprland, or xdg-terminal-exec was found on this machine.** line. Steps C–E behave the same. |

Before step C, I checked the commands it uses offline, in a scratch HOME. In
the evidence folder for queue item `qtgy9` (`.cortland/queue/reports/qtgy9/` in the main checkout), `install-agent-hooks-scratch-home.txt`
shows `--install-agent-hooks` with no agent folders (all four skipped) and with
only an empty `~/.claude` (Claude Code installed, with no `claude` binary and
no sign-in), and `help-output.txt` has `install.sh --help` and
`cortland --help`.

## 3. Audit findings (current instructions vs source)

- **No way to remove hooks** (fixed by queue item `q33kx`). `install.sh
  --uninstall` said to remove the hooks in Preferences → Agents, which only
  had **Install** and **Reinstall**, and said it after removing Cortland.
  Preferences now has **Remove…** with a preview, and the script says it
  before removing anything (see "Removing hooks" above).
- **"Detected" could mislead** (fixed by queue item `qyfut`). It checks for
  the config folder, not the binary. Preferences and first run now show the
  CLI on `PATH` as its own fact beside the folder and the hooks, and say when
  a folder looks left over or a CLI hasn't run yet.
- **The README's skill list is incomplete.** Its "Shipped skills" section
  lists `cortland-panes` and `delegate`, but installing hooks also installs
  `cortland-queue`.
- **Ollama wording differs.** The PKGBUILD's `optdepends` says Ollama is for
  "local commit messages and Session Recall titles". The README and
  Preferences say it's for session titles.
- **Off-Omarchy wording.** After **Make Cortland the Default Terminal**, the
  message says "Omarchy's Super+Return now opens it", even on desktops that
  aren't Omarchy.
- **The README skips running the CLI once.** Its "After installing" section
  says to hook up agents but doesn't say the CLI must have run once before
  Cortland detects it.

## 4. Proposed UI checks (not shipped, ideas only)

None of these exist today. They're listed so the walkthrough can grow into
them.

- In Preferences → Agents, tell "CLI not on PATH" apart from "never run".
  Today both show as "Not detected".
- Add a first-run hint in an empty window: "Run `claude` (or codex, pi, agy)
  in a pane", with a link to Preferences → Agents when no integration is
  installed.
- Mark a session started before its hooks were installed as "restart to see
  live state" in the Agents panel.
- Offer a first-launch card off Omarchy too, when Waybar, Hyprland or
  `xdg-terminal-exec` is found.
- Add a palette entry to show the first-launch card again, instead of
  deleting `~/.local/state/cortland/integrations-offered`.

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
- [ ] The latest version named on the site matches the newest
      `cortland-linux` release tag (currently `v0.1.5` in the README).
- [ ] Any screenshot of Preferences or the first-launch card matches the
      current labels (**Integrations**, **Add to Bar**, **Make Cortland the
      Default Terminal**, **Not now** / **Set Up…**).
- [ ] The site's links to the README, releases and issues resolve to
      `github.com/rodgtr1/cortland-linux`.
