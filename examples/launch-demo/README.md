# Launch demo

A small made-up project for recording Cortland: Trailhead, a one-page board of
hiking trails. It runs offline and needs only Python 3.11 or newer and Git.

```sh
./new-demo      # a fresh copy; prints where it is
./check-demo    # tests the demo itself, without an agent
```

**To reset, run `./new-demo` again** and use the new copy. Each copy is its own
Git repository in a new `cortland-demo.…` folder under `/tmp` (or `TMPDIR`),
with one commit, under your own Git name, and no remote. Earlier copies are
never changed or deleted. On Omarchy `/tmp` is emptied at a restart, so set
`TMPDIR` to keep one.

| File | What |
|---|---|
| [`WALKTHROUGH.md`](WALKTHROUGH.md) | the recording, scene by scene |
| `template/` | what goes into each copy |
| `template/prompts/` | the two tasks: one changes the template and CSS, the other a Python file and its test |
| `solutions/` | a working answer to each task; not in the copies, so agents don't find it |

Both checks pass in a fresh copy. The second task adds a test that always fails
the same way (`'2 h 00' != '3 h 30'`) until `trailhead/times.py` is fixed.
`check-demo` goes through that on two fresh copies, in a temporary folder it
removes afterwards.
