#!/bin/sh
# Tests bin/test itself: what it builds and runs, in which order, and when it
# stops; bin/pre-publish, which runs it after bin/build; and bin/ccache-env,
# which both source. Runs copies in a temporary checkout with stub qmake6, make,
# ccache and bin/build, so nothing is compiled.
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
export STUB_LOG="$WORK/log" STUB_DIRS="$WORK/dirs" STUB_LOCK="$root/build/.lock"
mkdir -p "$root/bin" "$root/tests/fixtures" "$WORK/stubs" \
    "$root/third_party/ghostty-vt/lib" "$root/third_party/tree-sitter-grammars" \
    "$root/third_party/rapidcheck"
cp "$SCRIPT" "$root/bin/test"
cp "$SRC/bin/checkout-lock" "$SRC/bin/pre-publish" "$root/bin/"
# The wrappers' folder is a stub one, whatever this machine has installed.
wrappers="$WORK/ccache-wrappers"
sed "s|/usr/lib/ccache/bin|$wrappers|g" "$SRC/bin/ccache-env" > "$root/bin/ccache-env"
cat > "$root/bin/build" <<'STUB'
#!/bin/sh
echo "bin/build in $PWD" >> "$STUB_LOG"
exit "${STUB_FAIL_BUILD:-0}"
STUB
chmod +x "$root/bin/build"
echo fixture > "$root/tests/fixtures/one"
# There already, so nothing is fetched.
: > "$root/third_party/ghostty-vt/lib/libghostty-vt.a"
: > "$root/third_party/tree-sitter-grammars/libgrammars.a"
: > "$root/third_party/rapidcheck/librapidcheck.a"

cat > "$WORK/stubs/qmake6" <<'STUB'
#!/bin/sh
basename "$1" .pro > Makefile
[ -z "${STUB_ENV:-}" ] || env > "$STUB_ENV"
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
# With STUB_FUNCTIONS (a count), as a QtTest binary with that many tests.
if [ -n "\${STUB_FUNCTIONS:-}" ]; then
    if [ "\$*" = -functions ]; then
        i=0
        while [ "\$i" -lt "\$STUB_FUNCTIONS" ]; do i=\$((i + 1)); echo "test\$i()"; done
        exit 0
    fi
    exec stub-qttest "$t" "\$@"
fi
# Without: one that doesn't know -functions.
if [ "\$*" = -functions ]; then echo "probe $t" >> "\$STUB_LOG"; echo "no such option"; exit 1; fi
echo "run $t" >> "\$STUB_LOG"
[ "\$QT_QPA_PLATFORM" = offscreen ] || echo "$t: not offscreen" >> "\$STUB_LOG"
[ -z "\${CORTLAND_SOCKET_PATH+set}" ] || echo "$t: has the real socket" >> "\$STUB_LOG"
if (: >&9) 2>/dev/null; then echo "$t: has the lock's fd" >> "\$STUB_LOG"; fi
if flock -n "\$STUB_LOCK" true; then echo "$t: lock not held" >> "\$STUB_LOG"; fi
# As QtTest prints it.
echo "********* Start testing of $t *********"
[ "$t" != "\${STUB_DIE_RUN:-}" ] || { sleep 30 & echo "\$!" > "\$STUB_LOG.left"; exit 9; }
[ "$t" != "\${STUB_SKIP:-}" ] || echo "SKIP   : $t::needsTool() no tool"
if [ "$t" = "\${STUB_FAIL_RUN:-}" ]; then
    echo "FAIL!  : $t::broken() 'ok' returned FALSE. ()"
    echo "Totals: 4 passed, 1 failed, 0 skipped, 0 blacklisted, 3ms"
    exit 7
fi
echo "Totals: 5 passed, 0 failed, 0 skipped, 0 blacklisted, 3ms"
BIN
chmod +x "$t"
STUB
# Runs the functions it's given (none: all) and prints what QtTest does.
cat > "$WORK/stubs/stub-qttest" <<'STUB'
#!/bin/sh
t=$1
shift
echo "run $t $*" >> "$STUB_LOG"
echo "dirs ${TMPDIR:-none} ${XDG_RUNTIME_DIR:-none}" >> "$STUB_DIRS"
if (: >&9) 2>/dev/null; then echo "$t: has the lock's fd" >> "$STUB_LOG"; fi
if flock -n "$STUB_LOCK" true; then echo "$t: lock not held" >> "$STUB_LOG"; fi
[ -z "${STUB_HANG:-}" ] || { echo $$ >> "$STUB_HANG"; exec sleep 60; }
if [ "$#" = 0 ]; then
    i=0
    while [ "$i" -lt "$STUB_FUNCTIONS" ]; do i=$((i + 1)); set -- "$@" "test$i"; done
fi
# As many as were asked for at once, or it isn't parallel.
if [ -n "${STUB_TOGETHER:-}" ]; then
    n=0
    until [ "$(grep -c '^run' "$STUB_LOG")" -ge "$STUB_TOGETHER" ]; do
        n=$((n + 1))
        [ "$n" -lt 100 ] || { echo "$t: ran alone" >> "$STUB_LOG"; break; }
        sleep 0.1
    done
fi
echo "********* Start testing of $t *********"
echo "Config: Using QtTest library"
echo "PASS   : $t::initTestCase()"
passed=2 broken=0
for f in "$@"; do
    [ "$f" != "${STUB_DIE_IN:-}" ] || exit 9
    if [ "$f" = "${STUB_FAIL_IN:-}" ]; then
        echo "FAIL!  : $t::$f() 'ok' returned FALSE. ()"
        broken=1
    else
        echo "PASS   : $t::$f()"
        passed=$((passed + 1))
    fi
done
echo "PASS   : $t::cleanupTestCase()"
echo "Totals: $passed passed, $broken failed, 0 skipped, 0 blacklisted, 3ms"
echo "********* Finished testing of $t *********"
exit $((broken * 7))
STUB
# The default number of shards comes from this.
cat > "$WORK/stubs/nproc" <<'STUB'
#!/bin/sh
echo "${STUB_CPUS:-1}"
STUB
chmod +x "$WORK/stubs/qmake6" "$WORK/stubs/make" "$WORK/stubs/stub-qttest" "$WORK/stubs/nproc"
export PATH="$WORK/stubs:$PATH"
unset CORTLAND_LOCK_FD CORTLAND_TEST_JOBS
# CI sets some of these for its own build, as may whoever runs this.
for v in $(env | sed -n 's/^\(CCACHE_[A-Za-z0-9_]*\)=.*/\1/p'); do unset "$v"; done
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
go() { start test "$@"; }
start() {  # script argument…
    script=$1
    shift
    : > "$STUB_LOG"
    : > "$STUB_DIRS"
    code=0
    "$root/bin/$script" "$@" 9>&- > "$WORK/out" 2>&1 || code=$?
    log="$(cat "$STUB_LOG")"
}
fresh() {  # name
    name=$1
    rm -rf "$root/build"
    unset STUB_FAIL_LINK STUB_FAIL_QMAKE STUB_FAIL_RUN STUB_VERSION \
        STUB_FAIL_BUILD STUB_DIE_RUN STUB_SKIP STUB_CPUS STUB_FUNCTIONS \
        STUB_TOGETHER STUB_FAIL_IN STUB_DIE_IN STUB_HANG CORTLAND_TEST_JOBS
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
# The line Cortland reads (docs/queue.md): only when nothing ran, and last.
marker="cortland-check: unchanged since last pass"
same "all skipped: the last line" "$(tail -n 1 "$WORK/out")" "$marker"
rm "$root/build/queue-tests/.last-pass"
go --changed-only git queue
same "one skipped: steps" "$log" "$(lines build git_tests queue_tests; lines run queue_tests)"
says "git tests: unchanged since they last passed, skipped"
same "one skipped: no marker" "$(grep -cF "$marker" "$WORK/out")" 0
go git
same "none skipped: no marker" "$(grep -cF "$marker" "$WORK/out")" 0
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

# The tests each process ran, one a line, as "test1 test5" (sorted).
shards() { echo "$log" | sed -n 's/^run daemon_tests //p' | sort; }

fresh "shards: every function runs exactly once, in parallel"
export CORTLAND_TEST_JOBS=3 STUB_FUNCTIONS=10 STUB_TOGETHER=3
go daemon
same "exit code" "$code" 0
same "shards" "$(shards)" "test1 test4 test7 test10
test2 test5 test8
test3 test6 test9"
same "lock and parallel" "$(echo "$log" | grep -v '^run ')" "build daemon_tests"
same "stamps" "$(stamps)" 1
same "one result for the suite" "$(grep -E '^(Totals|\*)' "$WORK/out")" \
"********* Start testing of daemon_tests *********
Totals: 12 passed, 0 failed, 0 skipped, 0 blacklisted, 3ms
********* Finished testing of daemon_tests *********"
same "each test passed once" "$(grep '^PASS' "$WORK/out" | sort | uniq -d)" ""
dirs="$(sed 's/^dirs //' "$STUB_DIRS" | tr ' ' '\n')"
same "own folders" "$(echo "$dirs" | sort -u | wc -l | tr -d ' ')" 6
for d in $dirs; do [ ! -e "$d" ] || fail "left behind: $d"; done

fresh "shards: as many as a third of the CPUs, rounded up, 4 at most"
export STUB_FUNCTIONS=10
for want in 1:1 2:1 3:1 4:2 8:3 12:4 64:4; do
    export STUB_CPUS="${want%:*}"
    go daemon
    same "$STUB_CPUS CPUs: processes" "$(echo "$log" | grep -c '^run')" "${want#*:}"
done

fresh "shards: no more than there are functions"
export CORTLAND_TEST_JOBS=8 STUB_FUNCTIONS=2
go daemon
same "exit code" "$code" 0
same "shards" "$(shards)" "test1
test2"

fresh "shards: CORTLAND_TEST_JOBS=1 runs the suite whole, whatever the CPUs"
export CORTLAND_TEST_JOBS=1 STUB_CPUS=12 STUB_FUNCTIONS=10
go daemon
same "exit code" "$code" 0
same "steps" "$log" "build daemon_tests
run daemon_tests "
same "stamps" "$(stamps)" 1

fresh "shards: only the large suites"
export CORTLAND_TEST_JOBS=2 STUB_FUNCTIONS=2
go app git
same "steps" "$(echo "$log" | sort)" "build cortland_tests
build git_tests
run cortland_tests test1
run cortland_tests test2
run git_tests "

fresh "shards: one fails: the suite does, with no stamp, its log last"
export CORTLAND_TEST_JOBS=3 STUB_FUNCTIONS=10
go daemon
same "passed first: stamps" "$(stamps)" 1
export STUB_FAIL_IN=test4
go daemon git
same "exit code" "$code" 7
same "shards: the others still ran, git didn't" "$(echo "$log" | grep -c '^run')" 3
same "stamps" "$(stamps)" 0
says "daemon tests (daemon_tests) failed (exit 7)"
says "Totals: 11 passed, 1 failed"
same "shards in order" "$(grep '^== ' "$WORK/out")" "== daemon tests, shard 2 of 3: passed (exit 0)
== daemon tests, shard 3 of 3: passed (exit 0)
== daemon tests, shard 1 of 3: failed (exit 7)"
same "failures" "$(grep -c '^FAIL!  : daemon_tests::test4()' "$WORK/out")" 1

fresh "shards: one dies: its exit code, no totals, no stamp"
export CORTLAND_TEST_JOBS=3 STUB_FUNCTIONS=10 STUB_DIE_IN=test5
go daemon
same "exit code" "$code" 9
same "stamps" "$(stamps)" 0
same "totals" "$(grep '^Totals' "$WORK/out")" ""

fresh "shards: a binary that doesn't know -functions runs whole"
export CORTLAND_TEST_JOBS=3
go daemon
same "exit code" "$code" 0
same "steps" "$log" "build daemon_tests
probe daemon_tests
run daemon_tests"
same "stamps" "$(stamps)" 1

fresh "shards: stopped: none left running"
export CORTLAND_TEST_JOBS=2 STUB_FUNCTIONS=4 STUB_HANG="$WORK/hung"
rm -f "$STUB_HANG"
: > "$STUB_LOG"
"$root/bin/test" daemon 9>&- > "$WORK/out" 2>&1 &
pid=$!
n=0
until [ "$(wc -l 2>/dev/null < "$STUB_HANG")" = 2 ] || [ "$n" = 100 ]; do n=$((n + 1)); sleep 0.1; done
kill "$pid"
code=0
wait "$pid" || code=$?
same "exit code" "$code" 143
for p in $(cat "$STUB_HANG"); do
    n=0
    while kill -0 "$p" 2>/dev/null && [ "$n" -lt 50 ]; do n=$((n + 1)); sleep 0.1; done
    [ "$n" -lt 50 ] || { fail "shard $p still runs"; kill "$p"; }
done

fresh "CORTLAND_TEST_JOBS that isn't a count: nothing built"
for jobs in 0 -1 two 1x 1000; do
    export CORTLAND_TEST_JOBS="$jobs"
    go daemon
    same "$jobs: exit code" "$code" 2
    same "$jobs: steps" "$log" ""
done

built="bin/build in $root"

fresh "pre-publish: a sharded suite counts as one"
export CORTLAND_TEST_JOBS=3 STUB_FUNCTIONS=10
start pre-publish
same "exit code" "$code" 0
says "Suites: 9 ran to the end, 0 reused"
says "ran     daemon_tests: 12 passed, 0 failed"

fresh "pre-publish: bin/build, then every suite, again each time"
export STUB_SKIP=git_tests
cd "$WORK"
for time in first second; do
    start pre-publish
    same "$time: exit code" "$code" 0
    same "$time: steps" "$log" "$(echo "$built"; lines build $all; lines run $all)"
    says "Suites: 9 ran to the end, 0 reused"
done
says "ran     queue_ui_tests: 5 passed, 0 failed, 0 skipped"
says "  git_tests::needsTool() no tool"
says "PASSED"

name="pre-publish --changed-only: reused suites are told from ones that ran"
rm "$root/build/git-tests/.last-pass"
start pre-publish --changed-only
same "exit code" "$code" 0
same "steps" "$log" "$(echo "$built"; lines build $all; lines run git_tests)"
says "Suites: 1 ran to the end, 8 reused"
says "ran     git_tests: 5 passed"
says "reused  queueui: not run, unchanged since it last passed"

fresh "pre-publish: bin/build fails: its exit code, bin/test not started"
export STUB_FAIL_BUILD=5
start pre-publish
same "exit code" "$code" 5
same "steps" "$log" "$built"
says "FAILED: bin/build; no tests were run (exit 5)"

fresh "pre-publish: a test target doesn't link: its exit code, no suite run"
export STUB_FAIL_LINK=queue_ui_tests
start pre-publish
same "exit code" "$code" 2
same "steps" "$log" "$(echo "$built"; lines build $all)"
says "Suites: 0 ran to the end, 0 reused"
says "FAILED: bin/test (exit 2)"

fresh "pre-publish: a suite fails: its exit code, the failing test named"
export STUB_FAIL_RUN=telemetry_tests
start pre-publish
same "exit code" "$code" 7
says "ran     telemetry_tests: 4 passed, 1 failed"
says "  telemetry_tests::broken()"
says "Suites: 2 ran to the end, 0 reused"
says "FAILED: bin/test (exit 7)"

fresh "pre-publish: a suite dies, leaving a process with its output open"
export STUB_DIE_RUN=telemetry_tests
before=$(date +%s)
start pre-publish
same "exit code" "$code" 9
says "died    telemetry_tests: stopped before its totals"
[ $(($(date +%s) - before)) -lt 20 ] || fail "waited for the process left behind"
kill "$(cat "$STUB_LOG.left")" 2>/dev/null || true

fresh "pre-publish: anything but --changed-only is refused"
for args in git "--changed-only git" ""; do
    if [ -n "$args" ]; then start pre-publish $args; else start pre-publish ""; fi
    same "'$args': exit code" "$code" 2
    same "'$args': steps" "$log" ""
done

# Sources bin/ccache-env as the scripts do, with only the given PATH and
# settings; sets got to the PATH and CCACHE_* a command run after it is given.
sh=$(command -v sh) env=$(command -v env)
ccache_env() {  # PATH [NAME=value…]
    path=$1
    shift
    got="$("$env" -i PATH="$path" ROOT="$root" "$@" "$sh" -euc \
        '. "$ROOT/bin/ccache-env"; "$0"' "$env" | grep -E '^(PATH|CCACHE_[A-Z]+)=' | sort)"
}
with="$WORK/with-ccache" without="$WORK/without-ccache"
mkdir -p "$with" "$without" "$wrappers"
printf '#!/bin/sh\n' > "$with/ccache"
chmod +x "$with/ccache"

name="ccache-env: no ccache: nothing changes"
ccache_env "$without"
same "environment" "$got" "PATH=$without"

name="ccache-env: CCACHE_DISABLE=1: nothing changes"
ccache_env "$with" CCACHE_DISABLE=1
same "environment" "$got" "CCACHE_DISABLE=1
PATH=$with"

defaults="CCACHE_BASEDIR=$root
CCACHE_COMPRESS=1
CCACHE_NOHASHDIR=1"

name="ccache-env: ccache and its wrappers: wrappers first, defaults set, no CCACHE_DIR"
ccache_env "$with"
same "environment" "$got" "$defaults
PATH=$wrappers:$with"

name="ccache-env: wrappers already on PATH: not added again"
ccache_env "$with:$wrappers"
same "environment" "$got" "$defaults
PATH=$with:$wrappers"

name="ccache-env: what's already set is kept"
ccache_env "$with" CCACHE_DIR=/my/cache CCACHE_BASEDIR=/my/base CCACHE_NOHASHDIR=yes CCACHE_COMPRESS=yes
same "environment" "$got" "CCACHE_BASEDIR=/my/base
CCACHE_COMPRESS=yes
CCACHE_DIR=/my/cache
CCACHE_NOHASHDIR=yes
PATH=$wrappers:$with"

# The real bin/build, stopped at its first make.
cp "$SRC/bin/build" "$root/bin/real-build"
for script in real-build test; do
    fresh "$script: compiles with ccache-env's settings"
    export STUB_FAIL_LINK=cortland STUB_ENV="$WORK/env"
    rm -f "$STUB_ENV"
    oldpath=$PATH
    PATH="$with:$PATH"
    if [ "$script" = test ]; then start test git; else start "$script"; fi
    PATH=$oldpath
    same "environment" "$(grep -E '^(PATH|CCACHE_[A-Z]+)=' "$STUB_ENV" | sort)" "$defaults
PATH=$wrappers:$with:$PATH"
    unset STUB_ENV
done

rmdir "$wrappers"
name="ccache-env: ccache without the wrappers' folder: PATH left alone"
ccache_env "$with"
same "environment" "$got" "$defaults
PATH=$with"

[ "$bad" = 0 ] && echo "bin/test, bin/pre-publish and bin/ccache-env: all cases pass"
exit "$bad"
