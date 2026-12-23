#!/bin/sh
# Tests bin/release on a copy of this checkout's real files, so it also fails
# when a file that holds the version changes in a way the script can't follow.
# Downloads come from a folder and makepkg is a stub: nothing uses the network.
#
#   sh tests/release_test.sh
set -eu

SRC="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
trap 'exit 1' HUP INT TERM

bad=0
fail() { bad=1; echo "FAIL: $*" >&2; }
has() { grep -qF -- "$2" "$1" || fail "$name: $1 lacks: $2"; }

root="$WORK/checkout"
held="src/doctor.h src/remoteinstaller.cpp tools/daemon/main.cpp bin/build-id
    bin/package-cortlandd pkgbuild/PKGBUILD README.md"
aur=aur/cortland/PKGBUILD
for f in $held $aur aur/cortland/.SRCINFO aur/cortland/cortland.install bin/release; do
    mkdir -p "$root/$(dirname "$f")"
    cp -p "$SRC/$f" "$root/$f"
done
cd "$root"
cat > CHANGELOG.md <<'LOG'
# Changelog

## Unreleased

## 0.0.1 (2020-01-01)

- An old change
LOG
g() { git -c user.name=t -c user.email=t@example.invalid -c commit.gpgsign=false "$@"; }
g init -q
g add -A
g commit -qm start
old="$(sed -n 's/^pkgver=//p' pkgbuild/PKGBUILD)"
oldre="$(printf '%s' "$old" | sed 's/\./\\./g')"
new="$((${old%%.*} + 1)).0.0"

refused() {  # what it says, arguments...
    want="$1"; shift
    if bin/release "$@" > "$WORK/out" 2>&1; then fail "$name: it went ahead"; fi
    has "$WORK/out" "$want"
    [ -z "$(git status --porcelain)" ] || fail "$name: it edited files"
}

name="changes without the tag"; refused "fetch --tags" --changes
g tag "v$old"
name="changes"
g commit -q --allow-empty -m "Not noticeable"
g commit -q --allow-empty -m "One

Why it was done.

Changelog: A first change
that wraps

Reviewed-by: someone"
g commit -q --allow-empty -m "Two

Changelog: A second change"
bin/release --changes > "$WORK/out"
[ "$(cat "$WORK/out")" = "- A first change that wraps
- A second change" ] || fail "$name: got $(cat "$WORK/out")"

name="nothing under Unreleased"; refused "nothing is listed" "$new"
sed -i 's/^## Unreleased$/&\n\n### Fixes\n\n- A new fix/' CHANGELOG.md
name="uncommitted changes"
bin/release "$new" > "$WORK/out" 2>&1 && fail "$name: it went ahead"
has "$WORK/out" "commit or undo"
g commit -qam changes

name="not a version"; refused usage 1.0; refused usage 1.0.0-rc1; refused usage 01.0.0
name="same version"; refused "already $old" "$old"
name="older version"; refused "older than" 0.0.1
g tag "v$new"
name="tag exists"; refused "already exists" "$new"
g tag -d "v$new" >/dev/null
sed -i 's/^VERSION=/VERSION_=/' bin/package-cortlandd
g commit -qam moved
name="a version it can't find"; refused "bin/package-cortlandd, found 0" "$new"
g revert --no-edit HEAD >/dev/null

name="bump"
# As after --checksums: the old release's sums must not survive.
awk '/^sha256sums/ { on = 1 } on && /SKIP/ && ++n > 1 { sub(/SKIP/, "0123abc") } { print }' $aur > "$WORK/p"
sed -i 's/^pkgrel=.*/pkgrel=3/' "$WORK/p"
cat "$WORK/p" > $aur
g commit -qam sums --allow-empty
bin/release "$new" > "$WORK/out" 2>&1 || { fail "$name: $(cat "$WORK/out")"; }
has "$WORK/out" "  - A first change that wraps"
for f in $held $aur; do
    has "$f" "$new"
    ! grep -qE "(VERSION|ersion|pkgver|v)[^0-9]*$oldre([^0-9.]|\$)" "$f" || fail "$name: $f still has $old"
done
[ "$(git diff --name-only | wc -l)" = 9 ] || fail "$name: changed $(git diff --name-only | tr '\n' ' ')"
[ "$(git diff --summary)" = "" ] || fail "$name: file modes changed"
has $aur pkgrel=1
! grep -q 0123abc $aur || fail "$name: the old checksums are still there"
[ "$(sed -n '/^sha256sums/,/^)/p' $aur | grep -c SKIP)" = 6 ] || fail "$name: wrong number of SKIPs"
[ "$(grep '^## ' CHANGELOG.md | head -n 2)" = "## Unreleased
## $new ($(date +%Y-%m-%d))" ] || fail "$name: changelog headings"
g commit -qam bump

name="notes"
bin/release --notes "v$new" > "$WORK/out"
has "$WORK/out" "- A new fix"
has "$WORK/out" "install.sh | sh"
! grep -q "An old change" "$WORK/out" || fail "$name: another release's changes"
refused "no section" --notes 9.9.9

name="checksums"
mkdir -p "$WORK/stubs" "$WORK/net/v$new"
printf '#!/bin/sh\n[ -f cortland.install ] || exit 1\necho "srcinfo from $(sed -n s/^pkgver=//p PKGBUILD)"\n' > "$WORK/stubs/makepkg"
chmod +x "$WORK/stubs/makepkg"
export PATH="$WORK/stubs:$PATH" CORTLAND_RELEASE_URL="file://$WORK/net"
refused "is the release published" --checksums
want=''
for f in manifest.json "cortlandd-$new-linux-x86_64.tar.gz" "cortlandd-$new-linux-x86_64.tar.gz.sha256" \
    "cortlandd-$new-linux-aarch64.tar.gz" "cortlandd-$new-linux-aarch64.tar.gz.sha256"; do
    echo "$f" > "$WORK/net/v$new/$f"
    want="$want  '$(sha256sum < "$WORK/net/v$new/$f" | cut -d' ' -f1)'
"
done
bin/release --checksums > "$WORK/out" 2>&1 || fail "$name: $(cat "$WORK/out")"
got="$(sed -n '/^sha256sums/,/^)/p' $aur | sed -n 3,7p)
"
[ "$got" = "$want" ] || fail "$name: got
$got"
[ "$(cat aur/cortland/.SRCINFO)" = "srcinfo from $new" ] || fail "$name: .SRCINFO"
[ "$(git diff --name-only | wc -l)" = 2 ] || fail "$name: changed $(git diff --name-only)"

[ "$bad" = 0 ] && echo "bin/release: all cases pass"
exit "$bad"
