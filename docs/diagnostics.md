# Diagnostics release checklist

`cortland doctor` and **Preferences → About → Copy diagnostics** print the same
report (`src/doctor.cpp`). The window runs it on a worker thread and fills in
the renderer it uses (`src/diagnostics.cpp`). Go through this list before a
release, and whenever a check is added.

## What the report covers

| Area | What a row is based on | What it can't tell |
|---|---|---|
| Build | Version, build id, kind of install (AppImage, package, or a build directory or copy) | Whether a newer release exists |
| Daemon | The binary is there; a handshake gives protocol and build; the control socket accepts connections | Whether sessions are healthy |
| Display | `WAYLAND_DISPLAY`, `DISPLAY`, `QT_QPA_PLATFORM` | Whether that display answers: a stale variable still reads as a session |
| Renderer | The window's own scene graph; from a terminal, only what the environment forces | The GPU or driver, or whether OpenGL is software (llvmpipe) |
| Hooks | Each agent's CLI, settings folder, hooks and skills; the status and telemetry helpers | Whether an agent is signed in, whether a hook runs, whether a helper is out of date |
| Git | `git --version`; `gh` is on `PATH` | Whether `gh` is signed in |
| Sandbox | `bwrap` is on `PATH`; kernel settings for user namespaces; `cortland-sandbox-net` is beside `cortlandd`; every `allow_hosts` in `config.toml` parses (how many entries don't, never which) | Whether a sandboxed pane starts: `bwrap` is never run. Whether a listed host is the right one, or reachable |
| Desktop | Launcher entry, default terminal, Omarchy bar widget, Hyprland | Whether the bar widget is enabled; Waybar has no row |
| Settings | `config.toml` exists and is readable | Whether it parses: an invalid file reads as present here (Allowed hosts, under Sandbox, says so) |

## Automated

These use temporary homes, fake tools, fake daemons and the offscreen
platform, whose clipboard is private to the test process.

```sh
bin/build && bin/test app     # or cortland-ctl verify --wait in a Cortland pane
```

- [ ] `doctorHeadlessCommand` passes and isn't skipped: the built binary with
      no display opens nothing and writes nothing to its home.
- [ ] `doctorMissingTools`, `doctorUnavailableDaemon`: missing, hung and
      silent tools and daemons get the right status, in bounded time.
- [ ] `doctorNamesMissingSkills`: hooks without their skills warn, and the
      command the row names puts the skills back.
- [ ] `doctorChecksAllowedHosts`: a missing helper, a bad entry, a value that
      isn't a list and an invalid file are told apart, with no host named.
- [ ] `doctorSaysWhatItCantTell`: a failed probe reads `unknown`, not a guess.
- [ ] `doctorRedactsSecrets`: seeded keys, paths and raw errors stay out.
- [ ] `diagnosticsReportIsWhatIsCopied`,
      `preferencesAboutShowsAndCopiesDiagnostics`: preview, report and
      clipboard are the same text. `CORTLAND_ABOUT_SHOT_DIR=<dir>` saves
      screenshots.

## By hand

On a real desktop, with the release build:

- [ ] `cortland doctor` with Cortland open: the daemon row says `same build`.
- [ ] About names the renderer in use and shows the Copy diagnostics button.
      (In the offscreen screenshots, drawn in software, it works but isn't
      painted.) Press it, paste into another app, and compare with the
      preview (Wayland and, if you can, X11).
- [ ] Read the pasted report: no user name, host name, path, key or pane text.
- [ ] AppImage: `Install` says AppImage. Package: it says package.
- [ ] Upgrade with the old `cortlandd` still running: the row says
      `a different build` until Cortland is reopened.
- [ ] Without `bwrap`, and where AppArmor restricts user namespaces (Ubuntu),
      the sandbox rows match what a sandboxed pane does.

## Last run: 2026-12-15, 0.1.5 on Omarchy (Arch), Qt 6.12.1

Automated: all of the above passed. The built binary was also run in scratch
homes with keys, paths and a user name seeded in settings, the environment,
tool output, a daemon's error, Cortland's log and Claude and Codex
transcripts. None reached the report, and no home was changed.

Fixed in this run:

- A key-shaped build id, from the environment or the daemon, was printed. Only
  ids that start with a version are now.
- A daemon that gave no build id was reported as `same build`.
- A failing `git` was said to have timed out; a failing or hung
  `xdg-terminal-exec` was reported as "another terminal".
- A missing `cortland-telemetry` helper went unnoticed with hooks installed.
- Every install but the AppImage was called an "installed build".
- `QSG_RHI_BACKEND=gl` was called unrecognized.
- The `pkill -x cortlandd` remedy didn't say it ends running sessions.

Not done: everything under By hand. This run was offscreen and kept away from
the real clipboard, daemon and settings.
