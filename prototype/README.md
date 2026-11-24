# Engine prototype

Throwaway Phase 0 code: one Qt Quick window running your shell through
libghostty-vt. It exists to prove the engine (see `../docs/engine-checklist.md`),
not to become the app.

```sh
../bin/fetch-ghostty-vt          # once: download, verify, and build libghostty-vt
qmake6 && make -j"$(nproc)"
./build/cortland-proto            # your shell
./build/cortland-proto --exec "claude"
```

Keys: `Ctrl+Shift+V` paste, `Ctrl+Shift+C` copies the visible screen (no
mouse selection yet), `Shift+PageUp`/`PageDown` scroll, `Ctrl+Shift+Up`/`Down`
jump between shell prompts.

`--script FILE` drives the window headless for tests (run with
`QT_QPA_PLATFORM=offscreen`); the commands are listed at the top of `main.cpp`.
