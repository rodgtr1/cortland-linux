# Cutting a release

Merging to `main` reaches nobody. `install.sh` installs the latest published
GitHub release, so people get a change when a release is published and not
before. Keep `main` releasable, and release when there is enough to be worth it.

**Agents:** prepare a release only when the person asks for one, and ask them
before you push the tag and again before you publish. Publishing can't be taken
back: people install it at once.

## Between releases

Any change someone using Cortland would notice gets a line under Unreleased in
`CHANGELOG.md`, in the same pull request. Write it for them, not for the repo:
leave out tests, CI and refactors.

## Pick the version

- **Patch** (1.0.1): fixes only.
- **Minor** (1.1.0): new features.
- **Major** (2.0.0): something people have set up stops working until they
  change it.

The Mac app is released separately and its version can differ.

## Release

1. **Prepare.** On a branch from an up-to-date `main`:

   ```sh
   bin/release 1.0.1
   ```

   It sets the version in every file that holds it, moves Unreleased into a
   dated section, and prints the steps below for that version. It edits files
   and nothing else, and stops before the first edit if something is wrong.
   Read `git diff`, commit, and merge to `main`.

2. **Wait for "Build and test" to pass on `main`.**

3. **Tag that commit** and push the tag:

   ```sh
   git switch main && git pull
   git tag v1.0.1 && git push origin v1.0.1
   ```

   The tag starts two workflows, "AppImage" and "Package cortlandd". They build
   the files, test the AppImage on four distros, and attach everything to a
   draft release.

4. **Add the notes** once both workflows have passed:

   ```sh
   bin/release --notes 1.0.1 | gh release edit v1.0.1 --notes-file -
   ```

5. **Check the draft.** It has seven files: the AppImage, a `cortlandd` tarball
   for x86_64 and one for aarch64, a `.sha256` for each of the three, and
   `manifest.json`. Read the notes once more.

6. **Publish.** This is when people get it:

   ```sh
   gh release edit v1.0.1 --draft=false --latest
   ```

   The download links can give a 404 for the first minute or two.

7. **Fill in the Arch checksums**, on an Arch machine, and commit the result to
   `main`:

   ```sh
   bin/release --checksums
   ```

   The files don't exist until the release does, so the tag's own PKGBUILD has
   `SKIP` for them. Leave the tag alone; this is for `main`'s copy.

8. **Try it:** run the one-line install from the README. Arch builds from
   source, which the AppImage tests don't cover, so try it there first.

## When something is wrong

- **Before publishing**, the draft is private. Fix `main`, then move the tag
  to the new commit and push it with `--force-with-lease`; the workflows replace
  the draft's files.
- **After publishing**, never move the tag or replace its files: people have
  them, and the Arch package is built from the tag. Release the next patch
  version.

## An urgent fix when main isn't ready

Release it from the last release instead of from `main`:

```sh
git switch -c release/1.0.1 v1.0.0
```

Fix it there, add its changelog line, and run `bin/release 1.0.1`. Push the
branch and run "Build and test" on it from the Actions tab, since only `main`
and pull requests run it on their own. Then tag that branch's commit and carry
on from step 4. Merge the branch into `main` afterwards, so the fix and the new
version are there too.

`bin/release` came after v1.0.0: on a branch from that tag, bring over
`bin/release` and `CHANGELOG.md` from `main` first, and commit them.
