#!/bin/sh
# Tests bin/test itself: what it builds and runs, in which order, and when it
# stops. Runs a copy in a temporary checkout with stub qmake6 and make, so
# nothing is compiled.
#
#   sh tests/bin_test.sh
set -eu

SRC="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
# Or another version of the script, to see this fail on it.
SCRIPT="${BIN_TEST:-$SRC/bin/test}"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
trap 'exit 1' HUP INT TERM

root="$WORK/checkout"
export STUB_LOG="$WORK/log" STUB_LOCK="$root/build/.lock"
mkdir -p "$root/bin" "$root/tests/fixtures" "$WORK/stubs" \
    "$root/third_party/ghostty-vt/lib" "$root/third_party/tree-sitter-grammars"
cp "$SCRIPT" "$root/bin/test"
cp "$SRC/bin/checkout-lock" "$root/bin/"
echo fixture > "$root/tests/fixtures/one"
# There already, so nothing is fetched.
: > "$root/third_party/ghostty-vt/lib/libghostty-vt.a"
: > "$root/third_party/tree-sitter-grammars/libgrammars.a"

cat > "$WORK/stubs/qmake6" <<'STUB'
#!/bin/sh
basename "$1" .pro > Makefile
[ "$(cat Makefile)" != "${STUB_FAIL_QMAKE:-}" ] || exit 3
STUB
# "Links" a binary that logs its run, and what bin/test should have set up.
cat > "$WORK/stubs/make" <<'STUB'
#!/bin/sh
t=$(cat Makefile)
echo "build $t" >> "$STUB_LOG"
if [ "$t" = "${STUB_FAIL_LINK:-}" ]; then
    echo "ld: undefined reference in $t" >&2
    exit 2
fi
cat > "$t" <<BIN
#!/bin/sh
# version ${STUB_VERSION:-1}
echo "run $t" >> "\$STUB_LOG"
[ "\$QT_QPA_PLATFORM" = offscreen ] || echo "$t: not offscreen" >> "\$STUB_LOG"
[ -z "\${CORTLAND_SOCKET_PATH+set}" ] || echo "$t: has the real socket" >> "\$STUB_LOG"
if (: >&9) 2>/dev/null; then echo "$t: has the lock's fd" >> "\$STUB_LOG"; fi
if flock -n "\$STUB_LOCK" true; then echo "$t: lock not held" >> "\$STUB_LOG"; fi
[ "$t" != "\${STUB_FAIL_RUN:-}" ] || exit 7
BIN
chmod +x "$t"
STUB
chmod +x "$WORK/stubs/qmake6" "$WORK/stubs/make"
export PATH="$WORK/stubs:$PATH"
unset CORTLAND_LOCK_FD
export CORTLAND_SOCKET_PATH=/nonexistent

bad=0
fail() {
    echo "FAIL: $name: $1" >&2
    bad=1
}
same() {  # what actual expected
    [ "$2" = "$3" ] || fail "$1
--- expected
$3
--- got
$2"
}
# Runs bin/test with the given arguments; sets code and log. Its output is in
# $WORK/out. Settings for the stubs go in front: STUB_FAIL_LINK=x go …
go() {
    : > "$STUB_LOG"
    code=0
    "$root/bin/test" "$@" 9>&- > "$WORK/out" 2>&1 || code=$?
    log="$(cat "$STUB_LOG")"
}
fresh() {  # name
    name=$1
    rm -rf "$root/build"
    unset STUB_FAIL_LINK STUB_FAIL_QMAKE STUB_FAIL_RUN STUB_VERSION
}
says() { grep -qF -- "$1" "$WORK/out" || fail "output doesn't say: $1
$(cat "$WORK/out")"; }
stamps() { find "$root/build" -name .last-pass 2>/dev/null | wc -l | tr -d ' '; }
lines() {  # verb target…
    verb=$1
    shift
    for t in "$@"; do echo "$verb $t"; done
}

all="cortland_tests telemetry_tests sessionrecall_tests git_tests editor_tests
     api_tests daemon_tests queue_tests queue_ui_tests"

fresh "default: all nine built, then all nine run, in order"
go
same "exit code" "$code" 0
same "steps" "$log" "$(lines build $all; lines run $all)"
same "stamps" "$(stamps)" 9

fresh "last target fails to link: no tests run, no stamps"
export STUB_FAIL_LINK=queue_ui_tests
go
same "exit code" "$code" 2
same "steps" "$log" "$(lines build $all)"
same "stamps" "$(stamps)" 0
says "queueui tests (queue_ui_tests) failed to build"

fresh "qmake6 fails: its exit code, no tests run"
export STUB_FAIL_QMAKE=git_tests
go queue git
same "exit code" "$code" 3
same "steps" "$log" "build queue_tests"
same "stamps" "$(stamps)" 0
says "git tests (git_tests) failed to build"

fresh "subset: only those, in the order given"
go queueui git
same "exit code" "$code" 0
same "steps" "$log" "$(lines build queue_ui_tests git_tests; lines run queue_ui_tests git_tests)"
same "stamps" "$(stamps)" 2

fresh "unknown suite: nothing built"
go git nope
same "exit code" "$code" 2
same "steps" "$log" ""
says "unknown suite 'nope' (one of: app telemetry sessionrecall git editor api daemon queue queueui)"

fresh "a suite fails: its exit code, later ones not run, only earlier ones stamped"
export STUB_FAIL_RUN=git_tests
go queue git api
same "exit code" "$code" 7
same "steps" "$log" "$(lines build queue_tests git_tests api_tests; lines run queue_tests git_tests)"
same "stamps" "$(stamps)" 1
says "git tests (git_tests) failed (exit 7)"

fresh "--changed-only"
go --changed-only git queue
same "never passed: steps" "$log" "$(lines build git_tests queue_tests; lines run git_tests queue_tests)"
go --changed-only git queue
same "unchanged: exit code" "$code" 0
same "unchanged: steps" "$log" "$(lines build git_tests queue_tests)"
says "git tests: unchanged since they last passed, skipped"
says "queue tests: unchanged since they last passed, skipped"
go git
same "without the flag: steps" "$log" "$(lines build git_tests; lines run git_tests)"
export STUB_VERSION=2
go --changed-only git
same "new binary: steps" "$log" "$(lines build git_tests; lines run git_tests)"
export STUB_VERSION=1
go --changed-only queue
same "other suite's change: steps" "$log" "build queue_tests"
echo changed >> "$root/tests/fixtures/one"
go --changed-only queue
same "new fixture: steps" "$log" "$(lines build queue_tests; lines run queue_tests)"
echo again >> "$root/tests/fixtures/one"
export STUB_FAIL_RUN=queue_tests
go --changed-only queue
same "failed: exit code" "$code" 7
same "failed: its old stamp is gone" "$(find "$root/build/queue-tests" -name .last-pass)" ""

[ "$bad" = 0 ] && echo "bin/test: all cases pass"
exit "$bad"
