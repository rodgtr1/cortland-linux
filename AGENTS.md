# Notes for agents

- Build with `bin/build` and test with `bin/test <suite>`, not bare make. They fetch the gitignored libraries in third_party/ that a new worktree lacks.
- Run only the suites your change touches. Run `daemon` when you touch cortlandd: it is slow and not in the per-turn checks, so otherwise only CI catches it.
- Someone's real Cortland is usually running. Start a dev build with CORTLAND_SOCKET_PATH unset and a scratch HOME (also set XDG_CONFIG_HOME and XDG_STATE_HOME), or it can take over their socket and break their session. The default socket lives under $HOME/.config/cortland, so HOME is the one that matters most. A `--script` run gets a private socket on its own, but only if CORTLAND_SOCKET_PATH is unset or points at the real socket.
- Stop processes by PID, never `pkill -f`, which can match your own shell.
- In tests that fake a command on PATH, keep that PATH until the test ends. Background processes look names up late and would run the real command.
- Keep Unix socket paths short: the limit is 107 bytes.
- Don't add AI attribution to commits or PRs.
- The macOS app is a separate repository. Don't change it from here.
