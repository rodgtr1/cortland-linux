# Changelog

What changed in each release, newest first. Written at release time from the
`Changelog: ` lines in commit messages, as docs/release.md says: don't edit it in
other changes. Headings: "New features", "Changes and fixes", "Removed".
`bin/release` turns the Unreleased section into the next release's.

## Unreleased

## 1.1.1 (2026-12-25)

### Changes and fixes

- Continue in Fresh Session now sends its prompt to Codex, instead of leaving it in its box

## 1.1.0 (2026-12-24)

### New features

- Fix with an agent: when a pull request conflicts with its target or its CI fails, its Queue card opens an agent on the pull request's branch in a new tab to fix it with you. It replaces Fix conflicts and Repair PR
- Update branch, on the Queue card of a pull request that GitHub says is behind its base. Updating a branch there or on github.com no longer reads as changed outside Cortland
- Re-run CI, on the Queue card of a pull request whose checks failed. When GitHub cancelled the checks or couldn't find a runner for them, the card says so instead of "CI failed"
- Run again on the proof card: it runs the proof's commands and screenshots again in the agent's checkout as it is now and shows the new results, without asking the agent. It also works once the agent's pane has closed
- Session Recall finds, previews and resumes Pi sessions (Ctrl+5 shows only those), Continue in Fresh Session works for Pi, and a new worktree can start with Pi
- When a local server starts in a pane, a small bar offers to open it in your browser. It goes away after 20 seconds, or when you click ✕
- Closing a pane or tab, or quitting, with unsaved edits offers Save: it saves every edited file, then closes. If a save fails or you cancel its question, nothing closes. When quitting, you still choose whether to keep or end your sessions, after saving
- A tab shows ● while a file open in it has unsaved edits. Hover over a tab to see how its last command ended and how long it took
- Open, or a double click on a queue item, shows its worker and reviewer side by side in one tab. An item whose worker hit its time limit now has Resume on its card
- A blocked queue item's card shows the answer an agent drafted for you, and Answer starts from it. An item's details list any risk warnings about its worker's changes
- The queue panel shows each item's and stack's id, and its pull request's number, on cards, tracks and past runs
- Remote clients using `cortland-api` can now read a queue item's diff and the screenshots and text files its worker saved, so you can review it away from the desktop
- Cortland now installs a second-opinion skill with each agent: say "get a second opinion" and another agent in a split pane reviews the conclusion. Turn it off in Preferences > Agents
- On the proof card you can mark each part fine or not fine, with a note of its own, and Send it back tells the agent which is which
- The proof card links to the proof exactly as the agent sent it and to the full output of each command it ran, kept in Cortland's own data and never in your repository

### Changes and fixes

Agents and panes

- Auto mode now asks before an agent edits a file outside its project, as Preferences says. To let agents edit certain folders outside it without asking, list them in `auto_allow`
- The approval card in the Agents panel always says why it's asking, such as a file outside the pane's project. Accept is now Approve, as on the Mac
- Clicking another pane to switch to it no longer also clicks in the program running there, such as an option in an agent's menu. The next click goes to the program
- Going to a pane in a split in another tab puts the cursor in that pane, not in the half you used last
- When a Claude Code turn ends on an API error (no network, a server error), its pane no longer stays on "working"
- Reopening Cortland no longer shows a red "Command failed" row in the Agents panel for a command that failed before you quit, such as in a tab where a dev server is still running
- Antigravity's row goes back to working once you answer its question. More agents can run inside another agent's pane without changing its status
- Text in a terminal pane no longer goes missing now and then when Cortland or an agent reads the pane as it changes, and what they read is no longer out of date
- End All Sessions in the command palette asks first, with how many sessions are running, and says so when none are or when it couldn't end them. Afterwards it closes the panes whose sessions it ended; editors stay
- Picking a session in Session Recall that's still running goes to its pane, or opens its worker in the agent view, instead of starting a second copy in a new tab
- Session Recall uses more of a narrow window's width, so its agent filter and Deep checkbox don't overlap
- Pi loads Cortland's queue skill again instead of warning about it at startup, and agents see the whole description of the panes skill

Work queue

- A queue worker's checks no longer need a Cortland window: close it before the worker reports, or while they run, and they still finish and the item moves on. The worker's row in Agents shows the result
- A queue item whose worker hits an API error is blocked at once as "Blocked · API error" and you're notified, where it used to sit until its time limit. Answer it to try again; the queue keeps running
- A queue item's worker waiting in line to run its checks (`cortland-ctl verify --wait`) no longer uses up the item's time limit, so an item isn't stopped with its work finished because other checks ran first. The time its own checks run still counts
- Open PR and Update PR no longer give up on a push after 60 seconds: a slow pre-push hook, such as one that runs your tests, gets 30 minutes, as a push from the Git panel does. If it runs out, the error says how long it waited
- A task file you drop into the queue folder is no longer lost when the disk is full: it stays where it is, the queue shows why it couldn't be added, and it's added once there's room. A stack is added whole or not at all
- A queue item keeps a file, folder or test name that has a comma or ` # ` in it whole: it used to be split or cut off after a save, so allowing the sandbox a folder with a comma in its name kept the item from starting
- When the queue is running as many workers as it may, the panel no longer lists every waiting item with "no free slot". The running count at the top says it, and waiting cards read Ready
- In a repository that uses git's reftable format, an open Queue panel no longer keeps showing a card as an open pull request after its work is merged
- In a narrow sidebar with large text, long words on a queue card waiting for its fixes no longer run past the card's edge

Proof

- Saying "prove it" or "show me it works" gets a proof card more reliably, and from Codex too: Cortland's hook now tells Codex and Claude Code to send one
- "Prove it" counts only in your own words: a subagent's report, a failed check's output or a review comment that quotes it no longer has the agent send a proof card, and your own "prove it" beside such a message is no longer missed
- A lead agent reading a worker's proof no longer sees "verified" when Cortland has no checklist of what was asked: it gets "needs a look", matching the card's "Works as far as shown."
- A proof's text check no longer reads or shows what's typed in a password field, and checking the value of something that isn't a form field fails at once with the reason
- Agents can build proof without asking you or leaving files in your repository: each pane has its own scratch folder for it, outside your projects
- Proof from a task's closed worker now shows on its lead's row in the Agents panel. Proof from other closed panes says which agent and tab it came from, and Dismiss works with the mouse again
- The proof as sent now matches what the agent wrote even when it starts with a UTF-8 byte order mark

Git and command line

- Pull in the Changes panel works when your branch and its upstream both have new commits: it merges them, where git used to stop with "Need to specify how to reconcile divergent branches". If your git config says how to pull (`pull.rebase`, `pull.ff` or the branch's own `rebase`), Pull still follows it
- `cortland --version` works with no display, such as over SSH or in a script
- `cortland-ctl events` starts with each pane's current state and includes finished shell commands. `events` and `wait event` now fail with the reason when Cortland refuses them
- Renaming a pane from the command line now refuses a name another pane has, or one that isn't a valid pane name. An agent working on one task can no longer add notes to another
- `cortland doctor` says when an agent's Cortland skills are missing and how to put them back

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
