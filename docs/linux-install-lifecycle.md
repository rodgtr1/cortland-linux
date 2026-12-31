# Linux install lifecycle

How Cortland gets onto a Linux account, moves between versions and comes off
it again: fresh install, repeat install, upgrade, pinned rollback, failed
downloads, and uninstall, for the AppImage path and the Arch package. It is
written for whoever cuts or checks a release. It also covers what happens to
running windows, `cortlandd` and its sessions, helpers, settings and agent
hooks at each step. Then it describes the test harness that exercises all of
this without touching your account, what the harness can't cover, and the
checklist to run by hand on a clean account before a release.

Everything here describes `install.sh` and the release builds as they are on
`main`. The user-facing install steps are in the README and
[Linux first run](linux-first-run.md).

## 1. What goes where

### AppImage install (any distro, and Arch with `--appimage`)

`install.sh` never needs root here. `$DATA` is `$XDG_DATA_HOME` when it's an
absolute path, otherwise `~/.local/share`.

| Path | Written by | Owner | Removed by `--uninstall` |
|---|---|---|---|
| `$DATA/cortland/app/<build id>/` | install.sh (the unpacked AppImage) | install.sh | Yes |
| `$DATA/cortland/app/current` → `<build id>` | install.sh | install.sh | Yes |
| `~/.local/bin/cortland` (script: `exec "$DATA/cortland/app/current/AppRun"`) | install.sh, every run | install.sh (it contains `install.sh`) | Yes, only if it contains `install.sh` |
| `$DATA/applications/cortland.desktop` (`Exec=` rewritten to `~/.local/bin/cortland`) | install.sh | install.sh | Yes |
| `$DATA/icons/hicolor/512x512/apps/cortland.png` | install.sh | install.sh | Yes |
| `$DATA/cortland/runtime/<build id>/` (`cortlandd`, `cortland-ctl`, `cortland-agent-status`, `cortland-telemetry`, `cortland-sandbox-net`, `.complete`) | the app, at every start | the app | Yes |
| `$DATA/cortland/runtime/current` → `<build id>` | the app, at every start | the app | Yes |
| `~/.local/bin/cortland-ctl`, `cortland-agent-status`, `cortland-telemetry` | install.sh links them into `app/current/usr/bin/` if nothing is there; the app copies its own there at start if the content differs | install.sh or the app | Links into `$DATA/cortland/`, and copies identical to one in `runtime/*/` or `app/*/usr/bin/`; anything else stays, and uninstall names it |
| `~/.local/bin/cortland-mcp` (v0.1.x builds only; no release ships it now) | the v0.1.x app, at start | nothing since `038438e` | A link into `$DATA/cortland/`, or a copy identical to one there (a v0.1.x `app/*/usr/bin/` or `runtime/*/`) or to the Arch package's; anything else stays, and uninstall names it. Once the v0.1.x build it came from is pruned there is nothing to compare it with, so it stays |
| `~/.config/cortland/` (config, sockets, shims) | the app | you | **No** (settings stay) |
| `$DATA/cortland/` other than `app/` and `runtime/` (sessions and the like) | the app | you | **No** |
| `~/.local/state/cortland/` | the app | you | **No** |
| Agent hooks: `~/.claude/settings.json`, `~/.codex/config.toml`, `~/.pi/agent/extensions/cortland-status.ts`, the `cortland` set in `~/.gemini/config/hooks.json`; skills | the app (**Preferences → Agents → Install**) | the agents' files | **No**: listed before and after, never edited |
| Omarchy bar widget: `~/.config/omarchy/plugins/cortland/` | the app (**Preferences → Integrations → Add to Bar**) | you | **No** |
| Default terminal: `cortland.desktop` first in `~/.config/xdg-terminals.list` | the app (**Make Cortland the Default Terminal**) | you | **No** |

Because the app's helper copy is skipped when the content already matches, an
installed AppImage keeps install.sh's links: the helpers in `~/.local/bin`
follow `app/current` at once on upgrade and rollback. (Verified with v0.1.4
and v0.1.5, §5.)

### Arch package

`install.sh` on Arch (pacman and makepkg present, no `--appimage`) fetches
`aur/cortland/PKGBUILD` and `cortland.install` from the release's tag (or from
`main` when the tag has none and `main`'s builds the same version), then runs
`makepkg -si --needed` in a temporary folder. makepkg asks for sudo to
install. The package puts everything under `/usr`: `cortland`, `cortlandd`,
the helpers and `cortland-api` in `/usr/bin`, the desktop file, icon, license
and the `cortland-api.service` user unit.

There is no runtime folder: the window starts `/usr/bin/cortlandd`. Pressing
**Install** for an agent, or refreshing installed hooks at start, copies
`/usr/bin`'s helpers into `~/.local/bin`, and the hooks call those copies.

`--uninstall` on Arch lists the agent hooks, runs `/usr/bin/cortlandd --stop`
and `sudo pacman -R cortland`, then removes an AppImage install too if there
is one. Before `pacman -R` it compares the helpers in `~/.local/bin` with
the package's (`pacman -Qlq cortland`); once the package is gone it removes
the byte-identical copies (a `cortland-mcp` too, if a v0.1.x package shipped
an identical one) and names any it keeps. Each file is judged on its own: a
`cortland-mcp` that matches nothing stays even when the helpers beside it are
the package's. Just before removing a copy it checks the file is still the
one it compared (same link target, or same SHA-256), so a helper you replace
while `pacman -R` waits for an answer stays. If the package is still
installed afterwards (pacman refused), it leaves them.
Running `pacman -R cortland` yourself skips the hook warning and the daemon
stop: the package has no `pre_remove`, so a running `cortlandd` keeps running
from the deleted binary until it exits.

## 2. AppImage procedures

All of these take the options in `install.sh --help`. `curl … | sh -s --`
and `sh install.sh` behave the same.

### Fresh install

```sh
curl -fsSL https://cortland.app/install.sh | sh                    # latest
curl -fsSL https://cortland.app/install.sh | sh -s -- --version v1.0.0
```

1. Resolves the latest tag from where `github.com/rodgtr1/cortland-linux/releases/latest`
   redirects (skipped with `--version`).
2. Downloads `Cortland-<version>-x86_64.AppImage` and its `.sha256` into
   `$DATA/cortland/.install-XXXXXX/` (not `/tmp`, which may be `noexec`),
   checks the SHA-256, and unpacks with `--appimage-extract` (no FUSE).
3. Requires `usr/share/cortland/portable` holding a build id, moves the tree
   to `app/<build id>/` and points `app/current` at it.
4. Writes the launcher, desktop entry and icon, and links any missing helper.
5. Prunes other `app/*` folders that no process runs from.

Expected output ends with `==> Installed Cortland (<build id>)` and either
`Start it from your launcher, or run: cortland` or the line that adds
`~/.local/bin` to `PATH`.

### Repeat install

Running the same command again downloads and checks the AppImage again, then
says `build <id> is already installed` and keeps that folder as it is. It
rewrites the launcher, desktop entry and icon, so a deleted desktop entry
comes back. Helpers that exist are left alone, and dangling helper links from
a removed install are replaced.

### Upgrade

Same command, newer release. What happens to what's running:

| Running | During `install.sh` | After |
|---|---|---|
| A window from the old build | Its `app/<old>/` folder is kept (`keeping <old> (still running)`); `app/current` moves to the new build. It prints `Cortland is running: quit and reopen it to use this version.` when `pgrep -x cortland` sees one. | The next install run prunes `app/<old>/`. |
| `cortlandd` from `runtime/<old>/` | Untouched: it doesn't run from `app/`. | The first new window stages `runtime/<new>/`, takes the daemon over with the new `cortlandd` (sessions move to it), and prunes `runtime/<old>/` once nothing runs from it. |
| Agents in panes | Keep running in `cortlandd`. | They carry over through the takeover. |

The helpers in `~/.local/bin` are links into `app/current` on an installed
AppImage, so they switch to the new build at once. They are copies only when
the app ran before install.sh made the links (for example, the AppImage run
straight from Downloads first), and the new build's first start replaces
those.

### Pinned rollback

```sh
curl -fsSL https://cortland.app/install.sh | sh -s -- --version v0.9.0
```

The same as an upgrade in the other direction: `app/current` moves to the
older build, the newer `app/` folder is pruned when nothing runs from it, and
the first older window takes the daemon over from the newer one. Settings
written by a newer version are kept. Whether an older build reads them
correctly is that build's concern, so check the release notes before rolling
back across a config change.

The installer only fetches the AppImage at `releases/download/<tag>/`, which
always comes from `rodgtr1/cortland-linux`. To roll back to a build that was
never released, use `--url` with your own AppImage and its `.sha256` beside
it.

### Failed download or checksum

Every failure exits non-zero before anything outside the temporary folder
changes, and the temporary folder is removed:

| Case | Message |
|---|---|
| No such release, or the network fails | `error: download failed: <url>` |
| No `.sha256` beside the AppImage | `error: download failed: <url>.sha256` |
| SHA-256 doesn't match (truncated, corrupted, tampered) | `error: checksum mismatch: expected …, got …` |
| The file isn't a Cortland AppImage (no build id) | `error: this AppImage isn't a Cortland build` |
| The latest tag can't be resolved | `error: couldn't find the latest release at … (pass --version)` |
| `--version` isn't a tag | `error: --version wants a release tag like v0.1.2, not '…'` |

### Uninstall

```sh
curl -fsSL https://cortland.app/install.sh | sh -s -- --uninstall
```

1. If an agent's settings still run Cortland's helpers, it lists them and
   points at **Preferences → Agents → Remove**. With a terminal and no
   `--yes`, it asks `Uninstall anyway and keep the hooks? [y/N]`; anything but
   yes prints `Nothing removed.` and exits 1. Without a terminal (piped from
   a script with no tty) it goes on without asking.
2. Stops `cortlandd`: `runtime/current/cortlandd --stop` (on the default daemon
   socket), then SIGTERM to any other `cortlandd` running from
   `$DATA/cortland/` (one on a custom socket). **This closes every pane the
   daemon holds, agents included.** A window that's still open keeps running
   until you quit it. Quit Cortland first.
3. Removes what the table in §1 marks yes, including the helpers in
   `~/.local/bin` that Cortland wrote (`removed from ~/.local/bin: …`),
   among them a v0.1.x `cortland-mcp` that is still a link into, or identical
   to a copy in, an installed build. Every other helper stays, with a
   `kept ~/.local/bin/<name>: not a copy or link Cortland made` line (for
   `cortland-mcp`: `no copy or link Cortland made matches it (v0.1.x builds
   installed one; …)`). That includes a v0.1.x `cortland-mcp` whose build has
   since been pruned: nothing is left to prove it's Cortland's, so you
   decide. Then it
   lists the hook files that still mention Cortland and how to clear them by
   hand.

Running it with nothing installed prints `No Cortland AppImage install found`
and exits 0.

## 3. Arch procedures

| Step | Command | Notes |
|---|---|---|
| Install / upgrade | `curl -fsSL https://cortland.app/install.sh \| sh` | Builds the latest tag with makepkg (needs `git`, `base-devel`); sudo prompt from makepkg. `--yes` passes `--noconfirm`. |
| Repeat install | the same | makepkg builds again (minutes); `--needed` then makes pacman skip reinstalling the same version. |
| Pinned rollback | `… \| sh -s -- --version v0.9.0` | Builds that tag's PKGBUILD; pacman reports a downgrade. Tags older than `aur/cortland/` are refused unless `main`'s PKGBUILD builds that version (`no PKGBUILD for vX (main's builds vY). Use --version vY, or --appimage.`). Faster alternative: `sudo pacman -U /var/cache/pacman/pkg/cortland-<old>-*.pkg.tar.zst` if makepkg's package is still around (makepkg builds in a temporary folder, so usually it isn't). |
| Failed build or download | — | makepkg's own error, then `error: makepkg failed`; nothing installed. makepkg checks every source's checksum or signature from the PKGBUILD. |
| Uninstall | `… \| sh -s -- --uninstall` | Hook warning, `/usr/bin/cortlandd --stop`, `sudo pacman -R cortland`, then the `~/.local/bin` helper copies identical to the package's (compared before `pacman -R`, rechecked unchanged just before removal), then an AppImage install if there is one. Leaves an enabled `cortland-api.service` user unit's enablement link. |

Running windows and the daemon on Arch: pacman replaces `/usr/bin/*` under a
running window and daemon. The daemon keeps running the old (deleted) binary
until a new window, whose build id differs, takes it over. Quit and reopen
Cortland after an upgrade or rollback.

## 4. Agent hooks and uninstall

- install.sh only reads hook files (`grep`): it never edits an agent's
  settings.
- Before removal: `Cortland's agent hooks are still installed in:` and one
  line per agent, then the pointer to **Preferences → Agents → Remove**, and
  the prompt when there is a terminal.
- After removal: `Cortland's agent hooks stay in:` with the same list and how
  to remove the entries by hand.
- The hooks call `~/.local/bin/cortland-agent-status` and
  `cortland-telemetry`. Once the AppImage helpers are gone, those hooks fail
  in every agent session until they are removed. The same holds on Arch now
  that uninstall removes the helper copies (§7, D2).

## 5. Testing it: `tests/install-lifecycle/`

Two scripts run the repository's real `install.sh`. Neither needs root,
containers or the network, and neither touches your account:

```sh
tests/install-lifecycle/fixture.sh            # seconds; fixtures; AppImage + simulated Arch
tests/install-lifecycle/real.sh DIR           # minutes; two real release AppImages in DIR
```

Both build a sealed world in one temporary folder (`lib.sh`):

- `HOME` and every `XDG_*` folder are inside it.
- `XDG_RUNTIME_DIR`, `CORTLAND_SOCKET_PATH` and `CORTLAND_DAEMON_SOCKET` point
  inside it too. This matters: `cortlandd --stop`, which uninstall runs, finds
  the daemon through `CORTLAND_DAEMON_SOCKET`, then
  `$XDG_RUNTIME_DIR/cortland/cortlandd.sock`, then `/tmp/cortland-$UID/`,
  whose file name depends on `HOME` only in builds after 1.1.1. An older
  release run with only a throwaway `HOME` would stop the host's real daemon
  and close every pane in it. The same applies to Arch
  uninstall's `/usr/bin/cortlandd --stop` on a host that has the package.
- `PATH` holds links to a few system tools and fakes for `curl` (serving the
  world's files at the GitHub URLs, refusing everything else), `sudo`,
  `pacman`, `makepkg`, `git` and `gcc`. The real `sudo`, `pacman` and `curl`
  are not reachable.
- Commands run under `env -i` and `setsid`, with no terminal, so nothing
  prompts. The tests that check the prompt give install.sh a pseudo-terminal
  with `script` and type the answer.
- install.sh's `/proc` scans only kill executables under the world.
- On exit (or Ctrl-C) anything still running from the world is killed and the
  world is removed (`--keep` keeps it).

### What is real and what is simulated

| | fixture.sh | real.sh |
|---|---|---|
| install.sh | Real, unmodified | Real, unmodified |
| AppImages | Fixtures: shell scripts that unpack a tree with the real layout | Real release AppImages, checked against their `.sha256` |
| GitHub | Fake curl serving the world's files | Fake curl serving DIR |
| App start (runtime staging, helper copies) | **Simulated** (`simulate_start`, mirroring `portableruntime::stage` and `AgentInstaller::installHelpers`) | Real app, offscreen, `--script` |
| Running window / daemon | **Simulated**: `sleep` copies named `cortland` / `cortlandd` in the right folders | Real window and `cortlandd` |
| Daemon takeover | — | Real: old build → new build → old build |
| `cortlandd --stop` on uninstall | Stand-in ignores it; SIGTERM fallback exercised | Real `--stop` |
| Arch | **Simulated** makepkg, pacman, sudo (records calls, fake package database) | Not covered |
| Agent hooks | Seeded files in the world's HOME | Same |

### Results, 2026-12-14, `main` at af5fb1b

Run on an Omarchy (Arch) host from a sandboxed agent pane, x86_64. Containers
were not available there, so CI's container smoke test
(`packaging/appimage/smoke-test.sh`) wasn't re-run. Logs are in the queue
item's evidence folder.

`tests/install-lifecycle/fixture.sh`: **96 passed, 0 failed, 2 defects
reported** (D1, D2).

| Area | Checked |
|---|---|
| Fresh install, pinned | exit 0, SHA-256 checked, `app/current`, launcher contents and output, desktop `Exec=`, icon, helper links into `app/current/usr/bin`, no temporary folder left, only the pinned URL fetched, settings untouched |
| Repeat install | `already installed`, same folder (inode), still installed |
| First start (simulated) | runtime staged; helpers stay links |
| Upgrade with a window and daemon running | latest resolved through the redirect; old `app/` folder kept and reported; quit-and-reopen line; window and daemon untouched; helpers follow `current`; `runtime/current` unchanged until restart; next install prunes the old folder |
| Pinned rollback | `current` back; newer folder pruned; helpers follow; runtime and helpers older after restart (simulated) |
| Failures | missing release, checksum mismatch, missing `.sha256`, non-Cortland AppImage, no latest tag, malformed `--version`: each exits non-zero, nothing in HOME changed, no temporary folder left |
| `--url` | installs |
| Uninstall | prompt answered no: `Nothing removed.`, exit 1, untouched; answered yes: everything in §1 removed, helper copies matching `runtime/current` removed, a helper Cortland didn't write kept, daemon stand-in killed, settings, state, sessions and hooks kept, hooks listed before and after, no sudo; no terminal: proceeds with the warning; nothing installed: exit 0 |
| Reinstall over dangling helper links | replaced |
| Arch (simulated) | tag's PKGBUILD, `makepkg -si --needed --noconfirm`, `sudo pacman -U`; older tag refused with the hint; `main`'s PKGBUILD used when it matches; uninstall `sudo pacman -R --noconfirm cortland` with hook warnings; Arch plus AppImage noted and both removed |
| Containment | no URL outside the fixtures requested; nothing left running |

`tests/install-lifecycle/real.sh` with v0.1.4 and v0.1.5: see §5.1.

### 5.1 Real-release run

`tests/install-lifecycle/real.sh` with the v0.1.4 and v0.1.5 x86_64
AppImages from the GitHub releases (checksums verified), the repository's
`install.sh` from `main`: **51 passed, 0 failed, 1 defect reported** (D1).

| Step | Observed |
|---|---|
| Fresh install v0.1.4, pinned | exit 0, SHA-256 ok, `app/current` → `0.1.4-a3910b39f591-6b7ecec884b8`, launcher prints `cortland 0.1.4`, helpers linked into `app/current/usr/bin` |
| Repeat install | `already installed` |
| First start (real app, offscreen) | `cortland-ctl ping` from a pane answered; `cortlandd` outlived the window, running from `runtime/<0.1.4>/`; helpers **stayed links**; the app added `~/.local/bin/cortland-mcp` |
| Upgrade to latest (v0.1.5) with a 0.1.4 window open | `keeping 0.1.4-… (still running)` and `Cortland is running: quit and reopen it`; the 0.1.4 daemon untouched |
| First 0.1.5 window | 0.1.5's `cortlandd` took over (old pid exited), `runtime/<0.1.4>/` pruned; the next install pruned `app/<0.1.4>/` |
| Pinned rollback to v0.1.4 | `app/<0.1.5>/` pruned; the 0.1.5 daemon ran until a 0.1.4 window took it over back; `runtime/<0.1.5>/` pruned |
| Truncated AppImage (1 MiB of the real one, real `.sha256`) | `checksum mismatch`, install unchanged |
| Uninstall, daemon running, hooks present, `--yes` | `stopping cortlandd` (the real `--stop`), daemon gone, all §1 files gone, helpers gone, hooks and settings untouched, hook list printed; **`~/.local/bin/cortland-mcp` left** (D1); `$DATA/cortland/sessions` kept |

Not exercised by this run: panes or agents surviving a takeover (the
offscreen script's only pane is an idle shell, which quitting closes, so the
daemon held 0 sessions; a busy pane makes quit ask for confirmation, which
nobody can answer offscreen), a real Wayland window, a real Arch build, the
desktop integrations. Those are in §6.

## 6. Clean-account checklist for a real release

The harness can't do these: they need a real desktop session, a real account,
root on Arch, or a published release. Do them on a **spare user account**
(or a VM), never your daily one. Tick each and note the version.

**Before**

- [ ] Fresh user account (`sudo useradd -m cl-test`; log in to a graphical
      session as that user). No `~/.config/cortland`, `~/.local/share/cortland`,
      `~/.local/bin/cortland*`.
- [ ] Release assets published: `Cortland-<v>-x86_64.AppImage` and `.sha256`,
      `manifest.json` and the `cortlandd-<v>-linux-*.tar.gz` files; `releases/latest`
      redirects to the new tag; `aur/cortland/PKGBUILD` at the tag has
      `pkgver=<v>`.
- [ ] `tests/install-lifecycle/fixture.sh` passes on the release commit;
      `real.sh` passes with the previous release and the new AppImage.

**AppImage (Ubuntu or Fedora account, and Arch with `--appimage`)**

- [ ] `curl -fsSL https://cortland.app/install.sh | sh`: installs the new
      version; app in the launcher with its icon; `cortland` on PATH in a new
      login shell.
- [ ] First launch on Wayland (not offscreen): window opens, setup appears,
      a pane runs. `cortland-ctl ping` from a pane answers.
- [ ] Install the previous release with `--version`, start an agent in a
      pane, keep the window open; run the installer for the new version.
      Output says it kept the running build and to quit and reopen. Quit,
      reopen: the agent's pane is still there and still running (daemon
      takeover). `ls ~/.local/share/cortland/runtime` shows only the new build.
- [ ] Pinned rollback to the previous release, reopen: the agent pane
      survives the takeover back. Then upgrade again.

**Arch**

- [ ] `curl -fsSL https://cortland.app/install.sh | sh` on a fresh Omarchy
      account: makepkg builds the tag, sudo prompt, post-install note.
- [ ] Upgrade from the previous release with an agent running: quit and
      reopen; the pane survives.
- [ ] `--version <previous>`: pacman reports a downgrade; app starts.

**Desktop integrations, then removal (Omarchy)**

- [ ] **Preferences → Integrations → Add to Bar**: the widget shows agents.
      **Remove**: the widget is gone from the bar and
      `~/.config/omarchy/plugins/cortland/` is removed. Uninstalling Cortland
      does **not** do this: remove the widget **before** uninstalling, or
      delete that folder by hand and run `omarchy-shell shell rescanPlugins`.
- [ ] **Make Cortland the Default Terminal**: Super+Return opens Cortland.
      Restore the previous terminal with `omarchy default terminal` (or by
      moving its entry first in `~/.config/xdg-terminals.list`) **before**
      uninstalling. Uninstall leaves `cortland.desktop` in that list; after
      removal, Super+Return must still open a terminal (it falls back to the
      next entry). Check that.
- [ ] Hyprland binding or Waybar module pasted by hand: delete them.

**Uninstall with live sessions**

- [ ] With an agent running in a pane and hooks installed: run
      `--uninstall` from a terminal **outside** Cortland. It lists the hooks
      and asks; answer `n`: nothing changes. Remove the hooks in
      **Preferences → Agents → Remove**, quit Cortland, then `--uninstall`
      again: no prompt, daemon stopped (`pgrep -x cortlandd` empty), files
      in §1 gone, `~/.config/cortland` kept.
- [ ] Run `--uninstall` from **inside** a Cortland pane once, on purpose: the
      daemon stop is expected to end that pane too, cutting the output off.
      Record what happens; the files must still all be gone (check from
      another terminal). Not yet observed on a real session.
- [ ] After uninstall: `ls ~/.local/bin | grep cortland` is empty, or lists
      only files uninstall said it kept, no `cortland` in the app launcher, agent sessions
      start without hook errors once the hooks were removed. (Fixed in
      qn6us; before that D1 and D2 left helpers there.)
- [ ] Reinstall after uninstall: settings (theme, `config.toml`) are back as
      they were.
- [ ] Arch: `systemctl --user is-enabled cortland-api` after uninstall, if it
      was enabled: disable it.

## 7. Defects found by this harness

Both were filed as queue fix item qn6us and are fixed in `install.sh`
(`sort_helpers`, `remove_helpers` and `cortland_wrote`, used by
`uninstall_appimage` and `uninstall_arch`). `fixture.sh --strict` exits 0
(106 passed, 0 defects; 134 since qd9ma's checks, which fail hard rather than
print `DEFECT:`) and `real.sh` with the v0.1.4 and v0.1.5 AppImages
ends with an empty `~/.local/bin` (52 passed, 0 defects; run before qd9ma).
`fixture.sh` now fails outright if either comes back; `real.sh` prints a
`DEFECT:` line for anything left in `~/.local/bin`.

`fixture.sh` covers, as hard failures: a custom plain `cortland-mcp` beside
helpers linked into the runtime (AppImage) and beside the package's copies
(Arch), kept and named; a v0.1.x `cortland-mcp` removed while its build is
installed, and kept and named once that build is pruned; a v0.1.x Arch
package's genuine `cortland-mcp` copy removed; helpers replaced (a file, and
a link) while `pacman -R` runs, kept; and a mixed Arch and AppImage install
with a custom `cortland-mcp`, kept and named once.

- **D1. Upgrading from v0.1.x left `~/.local/bin/cortland-mcp` for good.**
  v0.1.4 and v0.1.5 starts put `cortland-mcp` in `~/.local/bin` (they listed
  it as a helper; `038438e` removed the binary and dropped it from
  `install.sh`'s `HELPERS`). Neither a newer app nor `install.sh --uninstall`
  removed it. **Fixed:** uninstall (both paths) removes a `cortland-mcp` that
  is a link into `$DATA/cortland/`, or a copy identical to one under
  `$DATA/cortland/` (or the Arch package's). Anything else (a link elsewhere,
  a plain file that matches nothing) stays and is named, whatever sits
  beside it. qn6us also removed a plain `cortland-mcp` whenever another
  helper next to it was Cortland's; qd9ma (PR 56) dropped that, since it
  deleted people's own `cortland-mcp`. So a genuine v0.1.x copy whose build
  has been pruned (any later install or start prunes it) now stays, with a
  `kept` line naming v0.1.x. The app's own helper refresh still doesn't
  remove it.
- **D2. Arch uninstall left the helper copies in `~/.local/bin`.**
  **Install** (and the hook refresh at every start) copies `/usr/bin`'s
  `cortland-ctl`, `cortland-agent-status` and `cortland-telemetry` into
  `~/.local/bin`; `uninstall_arch` ran only `pacman -R`. **Fixed:** before
  `pacman -R`, `uninstall_arch` compares each with the package's file
  (`pacman -Qlq cortland`); after the package is gone it removes the
  byte-identical ones and names the rest. Each is removed only if it is
  still what was compared (same link target or SHA-256); one replaced while
  `pacman -R` waited (it can prompt) stays, with `kept …: it changed during
  the uninstall`. With an AppImage install too, the
  AppImage pass then handles what's left and reports what it keeps. Tested
  with the simulated Arch tier (the fake package keeps its files in
  `$T/pkgroot`); not yet on a real Arch package.
