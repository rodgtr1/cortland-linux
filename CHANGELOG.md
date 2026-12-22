# Changelog

What changed in each release, newest first. Add a line under Unreleased for any
change someone using Cortland would notice, under one of these headings: "New
features", "Changes and fixes", "Removed". `bin/release` turns that section into
the next release's.

## Unreleased

### Changes and fixes

- Saying "prove it" or "show me it works" gets a proof card more reliably: agents now see that the Cortland skill covers it
- "Prove it" gets a proof card from Codex too: when you ask Codex or Claude Code for proof, Cortland's hook now tells the agent to send one
- "Prove it" counts only in your own words: a subagent's report, a failed check's output or a review comment that quotes it no longer has the agent send a proof card, and your own "prove it" beside such a message is no longer missed
- A task file you drop into the queue folder is no longer lost when the disk is full: it stays where it is, the queue shows why it couldn't be added, and it's added once there's room. A stack is added whole or not at all
- `cortland --version` works with no display, such as over SSH or in a script
- Open PR and Update PR in the queue no longer give up on a push after 60 seconds: a slow pre-push hook, such as one that runs your tests, gets 30 minutes, as a push from the Git panel does. If it runs out, the error says how long it waited
- When a pull request conflicts with its target or its CI fails, its Queue card offers Fix with an agent, which opens an agent on the pull request's branch in a new tab to fix it with you. It replaces Fix conflicts and Repair PR
- A lead agent reading a worker's proof no longer sees "verified" when Cortland has no checklist of what was asked: it gets "needs a look", matching the card's "Works as far as shown."
- Pull in the Changes panel works when your branch and its upstream both have new commits: it merges them, where git used to stop with "Need to specify how to reconcile divergent branches". If your git config says how to pull (`pull.rebase`, `pull.ff` or the branch's own `rebase`), Pull still follows it
- Remote clients using `cortland-api` can now read a queue item's diff and the screenshots and text files its worker saved, so you can review it away from the desktop
- End All Sessions in the command palette asks first, with how many sessions are running, and says so when none are or when it couldn't end them. Afterwards it closes the panes whose sessions it ended; editors stay
- Closing a pane or tab, or quitting, with unsaved edits offers Save: it saves every edited file, then closes. If a save fails or you cancel its question, nothing closes. When quitting, you still choose whether to keep or end your sessions, after saving
- Picking a session in Session Recall that's still running goes to its pane, or opens its worker in the agent view, instead of starting a second copy in a new tab
- Going to a pane in a split in another tab puts the cursor in that pane, not in the half you used last
- A queue item keeps a file, folder or test name that has a comma in it whole: it used to come back as two after a save, so allowing the sandbox a folder with a comma in its name kept the item from starting
- A queue item's worker waiting in line to run its checks (`cortland-ctl verify --wait`) no longer uses up the item's time limit, so an item isn't stopped with its work finished because other checks ran first. The time its own checks run still counts
- When a Claude Code turn ends on an API error (no network, a server error), its pane no longer stays on "working". A queue item whose worker hits one is blocked at once as "Blocked · API error" and you're notified, where it used to sit until its time limit. Answer it to try again; the queue keeps running

## 1.0.0 (2026-12-20)

### New features

- Work queue: write down tasks, one at a time or as a stack, and Cortland runs each in its own worktree, runs your checks, has another agent review it, and brings it back for you to accept or send back. It opens the pull request when you ask, checks for conflicts first, and tracks its CI. Workers survive a restart
- Plan work for the queue with an agent, or say "add it to my queue" in any conversation. Agents only propose: you decide what runs
- Proof cards: a delegated worker shows that its work does what you asked. Cortland runs its commands and takes its website screenshots itself, and says which parts it verified. An agent you work with directly sends proof when you ask: say "prove it"
- A guided first run that connects the agents you have. You can skip it
- `cortland doctor`, and Preferences → About → Copy diagnostics, give a report that's safe to paste into an issue
- Open images as pictures in the editor
- Optional small characters in pane headers that show what each agent is doing (Preferences → General)

### Changes and fixes

- Sandboxed panes are stricter about Cortland's control socket, git config and git hooks, and they survive an upgrade
- Reports, questions and messages from workers reach the lead agent once, and don't mix with what you're typing
- Agents panel: the agent in the pane you're working in is marked
- An agent running inside another agent's pane no longer changes that pane's status
- Closing a remote or paused window asks about unsaved files
- `cortland-ctl status --follow` no longer uses a full CPU core after a few quiet minutes
- Remove an agent's hooks from Preferences, with a preview, and uninstall cleans up Cortland's helpers

### Removed

- `cortland-mcp`: use `cortland-ctl` or `cortland-api` instead
- The commit message generator

## 0.1.5 (2026-12-08)

### New features

- Risky change alarm: after each agent turn, Cortland looks for leaked keys, edited git hooks and CI files, new install scripts, and weakened tests, and says so on the agent's row. It only warns, with no AI, and you can ignore a warning once, for a file, or for a project
- Checks for workers with no pane: they run with or without a window open, and failures go back to the worker to fix
- The Agents panel moves up workers whose checks failed or need your approval
- Quitting asks whether to keep your sessions running or end them
- Session Recall sorts by last activity and previews a session beside the list

### Changes and fixes

- A task worker's checks wait until it reports
- Opening a pull request pushes to the branch's own name, never to the branch it was made from
- Checks work again in a sandboxed pane after reopening Cortland
- Closing a pane ends what was running in it
- Clicking the Omarchy bar widget goes to the agents it counts
- Click Checks in the changes pane to open where they're defined
- Cortland is now licensed under Apache 2.0

## 0.1.4 (2026-12-07)

- One Changes panel (Ctrl+Shift+G) in place of the Git and Worktrees panels: pick a worktree, then review its changes, commit, run checks, open a pull request, and merge
- Checks: a worktree without its own `verify.toml` uses the main checkout's, and the panel says where your checks are defined
- The delegate skill is on by default
- This turn, in the changes pane, stays on the working agent's live changes
- Agents in a worktree inside the repository's folder are matched to that worktree
- Removed the SSH hosts panel: use Connect to Remote Host, or `cortland --remote`

## 0.1.3 (2026-12-05)

- AppImage for x86_64, tested on Ubuntu 22.04 and 24.04, Debian 12 and Fedora 41
- Pull requests from the Git panel, with CI checks and review comments
- Checks: your tests and linters after every agent turn (.cortland/verify.toml)

## 0.1.0 to 0.1.2 (2026-12-04)

The first releases. They had no notes.
