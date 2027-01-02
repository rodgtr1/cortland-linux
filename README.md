# Cortland for Linux

A terminal built for AI agents (Claude Code, Codex, Pi, and Antigravity),
native on Linux. It's a port of the [Cortland macOS
app](https://github.com/rodgtr1/cortland): the same control
socket, agent hooks, `config.toml`, and `cortland-ctl`, so scripts, skills,
and dotfiles work on both.

It's written in C++ and Qt Quick on Wayland, with
[libghostty-vt](https://github.com/ghostty-org/ghostty) as the terminal
engine and a GPU-drawn renderer of its own.

It was built on and for [Omarchy](https://omarchy.org) (Arch + Hyprland), and
that's the only setup it has been tested on so far. Nothing requires Omarchy:
every Omarchy integration is optional and only offered where it applies. Other
Wayland desktops and distros should work, but expect rough edges, and please
open an issue when you hit one.

Install it on any distro with one line:

```sh
curl -fsSL https://cortland.app/install.sh | sh
```

Run it again to upgrade. [Install](#install) has the details, Omarchy notes,
and building from source.

## What it does

- **Agents at a glance.** The Agents panel is an inbox sorted by what needs
  you, with a task's workers grouped under its lead (see [Agent
  inbox](#agent-inbox)). It shows each agent's state (working,
  waiting for you, done), what it's doing ("Running tests · 6m", when it says)
  and which queue work it's for, context usage, and cost, under the pane's name
  or a worker's role, else the agent's own title for the session (Claude Code,
  Antigravity and Grok write one, and a Pi session has the name you give it),
  else the tab's title.
  `Ctrl+Shift+J` jumps to the next agent that needs you, and a desktop
  notification focuses that pane when you click it. A command that fails in a
  pane you aren't looking at joins the same cycle. What each closed tab's
  agents cost is kept in `~/.config/cortland/session-costs.jsonl`.
- **Review agent edits.** Choose to approve each edit, review them in the
  changes pane, or let them through (Preferences → Approvals). Claude Code, Pi,
  Antigravity and Grok show their edits as cards; Codex asks in its own pane.
  A pending approval can also be answered from outside the window with
  `cortland-ctl approval list | accept <id> | reject <id>`, over SSH or the
  remote API (below), but never from a sandboxed pane. After a turn that changed
  files, the changes pane opens with the turn's diff: review it with the keyboard
  (`j`/`k`, `v` Viewed, `s` stage, `c` comment), send comments back to the
  agent, or rewind the turn. Merge conflicts get Accept Current / Incoming /
  Both per conflict.
- **Agents outlive the window.** Quit, crash, or update Cortland and every
  agent keeps working; reopen it and they're back with their output. Run them
  on another machine with `cortland --remote <host>`. See
  [Persistent sessions](#persistent-sessions) below.
- **Panes and workers.** Up to 16 panes per tab, and session restore.
  Every pane has a short id (`#482`) on its tab or header, accepted anywhere a
  pane is named. A pane header (task panes, queue leads and workers, and panes in split tabs) can
  start with a small character that shows its agent's state; see
  [Configuration](#configuration) to turn it on. Agents can start and drive other panes through `cortland-ctl`
  (`run`, `wait`, `pane read`), and the `cortland-panes` skill teaches them
  how. `run` and `task` are primitives for agents and scripts, not workflows
  you pick between; the `delegate` skill and the work queue build
  on them. A worker started with `run` reports back to the pane that started it,
  and agents can message each other with `send`; Cortland writes the sender on
  each message, so it can be trusted. `task …` goes further: a lead pane
  splits a request among workers, each briefed with the request verbatim and
  its part, and the task file under `.cortland/tasks/` logs their questions
  and reports. Workers can run with no pane at all (see [Agent
  inbox](#agent-inbox)), so a task can fan out as wide as the work needs.
- **Checks after every turn.** List your project's test and lint commands and
  Cortland runs them after each agent turn that changes files, shows the
  results with the diff, and can hand failures back to the agent. See
  [Checks](#checks).
- **Risky change alarm.** After each turn Cortland looks for leaked keys,
  edited git hooks and CI files, new install scripts, and weakened tests, and
  says so on the agent's row. See [Risky changes](#risky-changes).
- **Pull requests.** Open a PR from the Changes panel or the changes pane, watch
  its CI checks, and send failing logs or review comments back to the agent.
  Uses your `gh` login; see [Pull requests](#pull-requests).
- **Continue in Fresh Session** (right-click a tab): the agent writes a
  handoff file, and a new tab starts a fresh session of the same CLI that
  picks up from it. Works with Claude Code, Codex, Pi, Antigravity and Grok. The
  original tab is left alone.
- **Worktrees and git in one panel.** The Changes panel (Ctrl+Shift+G) lists
  the repository's worktrees with each one's agent, changed files, checks and
  PR. It shows the focused pane's; click another to see its files, stage,
  commit, push and pull there, and double-click to go to its pane. **+** opens
  a branch as a new worktree, and **Finish** opens its PR, merges it, or
  removes it.
- **Sandboxed panes.** A pane can run in a bubblewrap sandbox: read-write in
  its repository or worktree, read-only system, and a home holding only what
  shells and agents need, without `~/.ssh`, `~/.aws`, or your other files.
  Agent and git settings that could run code later on your machine are
  read-only inside it. Needs `bwrap` (the `bubblewrap` package). Ordinary
  panes aren't sandboxed unless you set `[sandbox] enabled = true`; queue
  workers are by default. What a sandboxed pane can still reach:
  - **Agents' own folders** (`~/.claude`, `~/.codex`, and the like), with
    their logins (Codex's and Grok's without the part that can renew them).
    Claude Code, Pi, Codex, Grok and Antigravity's `agy` see only this project's
    conversations there
    (see below). What can still be read: the old Gemini CLI's own files,
    conversations included (all of `~/.gemini` but Antigravity's folders); a few
    files that name your other projects without their content (Codex's
    `config.toml`, Pi's `trust.json`, Claude Code's list of plugins, agy's
    `settings.json` and `~/.gemini/config`); and the memory your own Claude Code
    subagents keep for all projects (`~/.claude/agent-memory`).
  - **The network**, on by default, so an agent misled by something it reads
    could send out anything it can read. It also reaches services on this
    machine's localhost and your local network, such as databases, dev
    servers and Ollama. `allow_network = false` stops all of this, but a
    cloud agent then can't work. `allow_hosts` is the way between: only the
    hosts you list (see [Only the hosts you list](#only-the-hosts-you-list)).
    Web links open in your browser through Cortland, except from an offline
    pane. A pane limited to listed hosts can open only links to those.
  - **Secrets in shell and tool settings.** Shell startup files are readable,
    so secrets exported in them are too. So are tools' settings files, such as
    `~/.config/git/config` and `~/.cargo/config.toml`, with any token written
    in them, and a token embedded in a git remote's URL. Logins that git,
    Cargo, mise and npm save in a file of their own (such as
    `~/.config/git/credentials` and `~/.cargo/credentials.toml`) can't be read
    inside. To allow one, name that file in `extra_ro` or `extra_rw`; naming
    the folder it's in isn't enough.
  - **Your user-level MCP servers.** Claude Code gets a private copy of
    `~/.claude.json` with only this project's entry. The MCP servers you added
    for all projects (`claude mcp add --scope user`) stay in it, with their
    `env` and headers, since you chose them for every project.
  - **The repository's other branches.** A linked worktree shares its
    repository's `.git`. Config and hooks there are read-only, but an agent
    can still change other branches.

  Edits inside the workspace are approved without review by default; set
  `auto_approve = false` to change that.

  Claude Code and Pi keep a folder of conversations for each directory they're
  started in. A sandboxed pane has those of its workspace and the directories
  inside it, and writes to the real ones, so Session Recall and `--resume` work
  as they do outside:
  - **In a linked worktree**, the main checkout's conversations stay hidden. Of
    its folder only Claude Code's memory is there, since that is where Claude
    Code keeps a worktree's memory.
  - **When a folder could be another project's, it's hidden.** The names are
    ambiguous: `app-old` and `app/old` get the same one. What an agent writes in
    `app/old` then goes to the workspace's own folder. If another project's path
    gives exactly the workspace's name (`w/app` and `w-app`), the two share a
    folder. The pane then sees only the conversations in it that say they began
    in the workspace, and its own new ones. It doesn't see the other project's,
    even ones started later, or those that don't say where they began. Claude
    Code's memory in that folder is still shared. Cortland looks for such a
    project when the pane starts: if the first sign of one comes later, its
    conversations can be read until the pane is restarted.
  - **An agent started in a directory with no conversations yet** has its
    transcript put in the real folder when it reports to Cortland, or at the
    latest when the pane closes. Until then it's under
    `~/.local/state/cortland/sandbox-sessions`.
  - **The rest of what Claude Code keeps for all projects together** is private
    to the pane, starts empty and is discarded with it: file checkpoints, pasted
    text and images, plans, task lists, running sessions, editor connections,
    logs and usage reports. So `/rewind` in a resumed conversation can't restore
    files from before the pane started. Prompt history starts with this
    project's prompts, and those typed in the pane aren't added to it.

  Codex keeps every project's conversations, prompts and databases together.
  So a sandboxed pane has another folder in place of `~/.codex`, shared by the
  sandboxed panes of its workspace and kept between them, under
  `~/.local/state/cortland/sandbox-agents`:
  - **Conversations** started in the workspace are there, and stay in
    `~/.codex/sessions` too: each is one file with two names. Session Recall and
    `codex resume <id>` find them inside and outside. One begun in a sandbox is
    put in the real folder when Codex reports to Cortland, or at the latest when
    the pane closes. The list that `codex resume` shows may leave one out until
    it has been resumed once by its id.
  - **Hidden even though they're this project's:** conversations that Codex has
    compressed (it does so to ones unused for a week; resume one outside to
    unpack it) and archived ones. Prompts you type in sandboxed panes stay in
    that workspace's own history. If you delete a conversation outside, the
    workspace's sandboxed panes still have it.
  - **Your settings** (`config.toml`, `AGENTS.md`, rules, prompts, skills,
    hooks, plugins, and scripts right in `~/.codex`) are there, read-only. Codex
    can't add or update a plugin in a sandbox.
  - **Your login** is copied in without its refresh token, so nothing inside can
    renew it or change the one you use. When it's about to expire (about every
    10 days) and a sandboxed pane uses Codex, Cortland starts your own Codex in
    the background, outside the sandbox and away from any project, to renew it.
    It does nothing else there and is then stopped. After three failures it
    stops trying until you sign in again. Codex inside then says that its access
    token couldn't be refreshed: sign in in an ordinary pane, and it carries on.
    A sign-in inside a sandbox isn't kept, and signing out outside removes the
    copies. Logins to MCP servers that Codex saved in a file are copied the same
    way, but Cortland doesn't renew those.

  Antigravity's `agy` keeps each conversation in a database and a folder, which
  can't be in two places at once. So in place of `~/.gemini/antigravity-cli`,
  the sandboxed panes of a workspace share a folder of their own, also under
  `~/.local/state/cortland/sandbox-agents`:
  - **Conversations begun in a sandboxed pane** stay in that folder. Session
    Recall finds them at any time, and another sandboxed pane of the workspace
    can resume them. In an ordinary pane they can be resumed once all of the
    workspace's sandboxed panes are closed: only then does
    `~/.gemini/antigravity-cli` have links to them, so that a sandbox can't
    change where a link leads while your own agy uses it. Until then Session
    Recall and `agy --conversation <id>` say which panes to close. One in which a
    sandbox left a link, or anything else that isn't a plain file, is never
    linked.
  - **Older conversations, and those begun in ordinary panes,** resume only in
    ordinary panes. Sandboxed ones don't see them, not even this project's.
  - **If agy in an ordinary pane has one of the workspace's conversations open**
    when a sandboxed pane starts, that pane gets an empty folder, and a notice
    says so. What is begun there is kept, and joins the others once that agy is
    closed and another sandboxed pane starts.
  - **Your settings** are read-only inside, and your login is copied in, never
    out: signing in or out inside a sandbox changes nothing outside, and signing
    out outside removes the copies within a minute. Conversations of the
    Antigravity editor are hidden.
  - **Deleting one outside** (`agy conversations clean`) removes only the link,
    which comes back. Delete it in a sandboxed pane of the workspace.

  xAI's Grok keeps every project's conversations, its memory and the login in
  `~/.grok`. So the sandboxed panes of a workspace share a folder of their own in
  its place, under `~/.local/state/cortland/sandbox-agents` too:
  - **Conversations begun in a sandboxed pane** stay in that folder. Session
    Recall finds them, and any sandboxed pane of the workspace can resume them.
    An ordinary pane can't: Session Recall and `grok --resume <id>` then say
    which workspace's sandboxed pane to use. Conversations begun in ordinary
    panes, and Grok's memory, aren't visible inside.
  - **Your settings** (`config.toml`, trusted folders, hooks, skills, commands,
    plugins, MCP servers, and scripts right in `~/.grok`) are there, read-only.
    One you don't have is there empty, so a sandbox can't make its own. What you
    change inside, such as trusting a folder or adding a plugin, isn't kept.
  - **Your login** is copied in without its refresh token, and never out. Grok's
    lasts six hours. Shortly before it ends, if a sandboxed pane uses Grok,
    Cortland runs your own `grok models` in the background, outside the sandbox
    and away from any project, to renew it. After three failures it stops trying
    until the login changes. Grok inside then says it isn't signed in: use Grok
    once in an ordinary pane, and it carries on. Signing out outside removes the
    copies. A login file Cortland can't read, or whose format it doesn't know,
    isn't copied, and the pane says so.

  Name a hidden folder in `extra_ro` or `extra_rw` to open it, for example
  `~/.claude/projects`, `~/.claude/plans`, `~/.claude/history.jsonl` or
  `~/.codex/sessions`; naming `~/.claude` isn't enough. Naming `~/.codex` or
  `~/.grok` in `extra_rw` gives sandboxed panes the real one, with everything in it.

  One more limit: the read-only settings files sit in folders the sandbox can
  write to (`.git`, `~/.claude`, `~/.gemini`, and the like), and each is kept
  read-only by its own mount. A program outside the sandbox that replaces such
  a file rather than editing it in place (as `git config`, `git push -u` and
  many editors do) removes that mount in sandboxes already running, so the new
  file is writable in them until they restart. Cortland's own pushes leave
  `.git/config` alone when the branch already tracks the right place. The same
  goes for a saved login in a folder you add with `extra_ro` or `extra_rw`, or
  that is part of the workspace, and for npm's (in a Node install's
  `etc/npmrc`): one replaced or first saved while a sandbox runs can be read in
  it until it restarts.

  Git can run programs named in a checkout's files: a filter in
  `.gitattributes`, a hook in a folder of the checkout (`core.hooksPath`, as
  Husky sets up), or one defined in git config. An agent could write
  those, and Cortland's own git runs outside the sandbox. So where a sandboxed
  agent works or has worked, when Cortland looks at it (the Changes panel,
  snapshots of turns, the queue), it runs no filter but Git LFS's, git-crypt's
  and `cat`, and no such hook unless it's a program outside the checkout. A
  file that uses another filter can then show as changed when it isn't, which
  the Changes panel says. Staging, committing all of a worktree, discarding,
  pulling, merging, rewinding a turn and undoing that run no other filter
  there either. As git would then store or write the wrong form of a file that
  uses one, Cortland refuses, before anything changes, when such a file is
  among those it would touch, and names it: run it in a terminal. Other files
  work as usual.

  Hooks an agent can change are skipped there, and the command still runs:
  staging, unstaging, discarding, committing, pushing, pulling, fetching and
  merging, and the queue's own pushes. Those are the hooks in a folder of the
  checkout or its worktrees, and those defined in git config that aren't a
  program outside it. Merging an agent's branch into the main checkout counts
  too. Hooks in `.git/hooks`, which a sandbox can't write, and in an absolute
  `core.hooksPath` outside the checkout still run, unless one of them is a
  link into the checkout: then none in that folder do. `.git/hooks` is skipped
  too in a repository an agent could have made itself: one below the folder
  the sandbox was opened on, or in that folder if it became a repository
  later. So if you open a folder of several repositories as one sandbox, your
  own hooks are skipped in each of them. The Changes panel says
  by the Commit box which hooks Commit and Push would skip, and Open PR and
  Update PR say so when they skipped one. To run them, commit or push in a
  terminal.

  An agent can also write replacement refs (`git replace`), the old
  `.git/info/grafts` file and git's commit graph (a cache of the history),
  which can make git show other commits than those a push sends. Cortland's own
  git, and the queue's reviewer, ignore all three in every repository, so a diff in Cortland shows the commit that ships; git in your
  terminal still follows them.

  This doesn't cover what a hook that still runs goes on to read. One in
  `.git/hooks` that runs a tool configured in the checkout runs what an agent
  wrote there: pre-commit reads `.pre-commit-config.yaml`, and Lefthook reads
  `lefthook.yml`. Look at changes to those files before you commit. And a
  repository an agent made has a `.git/config` the agent wrote, which can name
  other programs git runs, such as the one that signs commits (`gpg.program`).
  Once its sandbox has closed, Cortland's git goes by that config, as git in a
  terminal does. Read it before you commit there.

  If git would read config from a file an agent can write, Cortland doesn't
  run it, and says why. Cortland keeps the list of those checkouts in
  `~/.local/state/cortland/sandboxed-checkouts.json`, which sandboxes can't
  write. Sandboxes from before Cortland kept it aren't in it, unless they were
  still running when Cortland was updated.
- **The rest of an editor's sidebar.** Files (with git status), Search
  (ripgrep), quick open (`Ctrl+Shift+O`), and a command palette
  (`Ctrl+Shift+P`) that also runs your tagged skills.
- **A built-in editor, if you want one.** Off by default: files open in
  `$EDITOR` in a new tab. With `[editor] file_open_mode = "builtin"` they open
  in a pane with tree-sitter highlighting, live reload while an agent edits
  them, Format Document, Send Selection to Agent (`Ctrl+Shift+L`), and a
  Markdown reader. Formatters run in a sandbox with no network, and can't
  change files. Unsaved edits to local files survive a crash: open the file
  again to recover or discard them.
- **Session Recall** (`Ctrl+Shift+S`): search past Claude, Codex, Pi,
  Antigravity, and Grok sessions, most recently used first. Each shows the last thing
  you asked; arrow through them to read their last few exchanges beside the
  list, and resume one in the right directory, or go to it where it's still
  running. A session is listed under the agent's own title; one without (Codex
  never writes one, and Pi has only the name you give it) shows its first
  prompt.

`Ctrl+Shift+K` lists every shortcut. The Mac's `⌘` shortcuts are
`Ctrl+Shift` here, since Hyprland owns Super; plain `Ctrl` keys go to the
program in the pane.

## Only the hosts you list

By default a sandboxed pane has the whole network. To limit it, list the hosts
it may reach in `~/.config/cortland/config.toml`:

```toml
[sandbox]
allow_hosts = ["api.anthropic.com", "platform.claude.com", "registry.npmjs.org"]

[[sandbox.profile]]
path = "~/Repos/site"
allow_hosts = ["api.netlify.com"]    # these too, in this repository
```

- An entry is `example.com` (port 443), `example.com:8443`, or `*.example.com`
  for every name below it but not `example.com` itself. Addresses such as
  `10.0.0.1` aren't accepted. A bad entry allows nothing, and the pane says so.
- A profile's list adds to the one under `[sandbox]`. If only one of them has
  `allow_hosts`, that is the whole list. Without the key in either, nothing
  changes; an empty list (`[]`) allows no host. `allow_network = false` in either
  still means offline. Only this file sets the list, never a file in a project.
- It applies to panes started from then on, queue workers and checks included.
  A running pane keeps the list it started with, and its checks get the same one.
- The pane has no network of its own, so this machine's localhost, your local
  network and everything unlisted are out of reach, also for a program that
  ignores the proxy settings. If the proxy can't start, neither does the pane.

**A listed host can still receive data.** Anything the agent can read, it can
send to a host on the list: a package registry, a code host and a model's API all
take uploads. Cortland doesn't look inside the encrypted connection either, so a
listed host on a shared service (a CDN, say) may pass data to another site there.
List as few as you can, and avoid wide wildcards such as `*.googleapis.com`.

**What doesn't work.** Programs reach the hosts through an HTTPS proxy that
`HTTP_PROXY` and `HTTPS_PROXY` (and their lowercase forms) point to. Plain
`http://` addresses, SSH (so `git@github.com:` remotes), and programs that ignore
those variables get nothing. A proxy your own network needs isn't supported, and
proof screenshots of a site the agent serves aren't taken.

Hosts each agent needs. All use the proxy; Grok's row hasn't been tried with it yet:

| Agent | To work | To sign in | Optional |
|---|---|---|---|
| Claude Code | `api.anthropic.com`, `platform.claude.com` (renews the login) | `claude.ai` | `mcp-proxy.anthropic.com` (claude.ai connectors), `downloads.claude.ai` (updates, plugins) |
| Codex, ChatGPT login | `chatgpt.com`, `auth.openai.com` (renews the login) | `auth.openai.com` | `ab.chatgpt.com` (metrics) |
| Codex, API key | `api.openai.com` | | |
| Antigravity (`agy`), personal account | `daily-cloudcode-pa.googleapis.com`, `www.googleapis.com`, `oauth2.googleapis.com` (renews the login) | `accounts.google.com`, `antigravity.google` | `aicode.googleapis.com` |
| Grok | `cli-chat-proxy.grok.com` | `auth.x.ai` (also renews the login, which Cortland does outside the sandbox) | |
| Pi | its provider's: `api.anthropic.com`, `api.openai.com`, `chatgpt.com` or `generativelanguage.googleapis.com` | Anthropic: `platform.claude.com`, `claude.ai`. OpenAI: `auth.openai.com`. Google: `accounts.google.com`, `oauth2.googleapis.com` | `pi.dev` (version check) |

Sign in from an ordinary pane: most sign-ins end with the browser calling back to
`localhost`, which isn't the pane's, and sandboxed panes use the same login.
Agents change their hosts now and then. If one stops working after an update,
look at what its pane was refused.

**What was refused.** The label at the top of a sandboxed pane says how far its
network goes: open, listed hosts, or offline. Once a host is refused it says how
many were. Click it to see each host, its port, how often it was refused, and the
`allow_hosts` line that would allow it, to copy into `config.toml`. Nothing else
of a request is kept, and only the 50 hosts refused last. `cortland-ctl pane
sandbox-info` prints the same. An agent can read it, but only you can add a host,
and it counts for panes started after that.

## Persistent sessions

Every pane runs in `cortlandd`, a small per-user service that Cortland starts
when it needs it. The window only draws the panes, so it can go away without
taking your work with it:

- **Quit mid-turn and reopen.** The agent is still working, with its
  scrollback. Panes running something keep running; shells idle at their
  prompt close when you quit. On launch, every running session reopens in its
  split layout, even with `restore_session = false`. A program that finished
  while the window was closed reopens with its final output (kept 24 hours).
- **Nothing needs the window.** Agent status, hooks, edit approvals, tasks,
  and the control socket live in `cortlandd`, so `cortland-ctl`,
  and `cortland-api` keep working with no window open, and a
  pending approval waits for your answer.
- **Updates don't stop anything.** A new build's `cortlandd --takeover` takes
  over every running terminal, its output, and agent state.
- **Remote hosts.** `cortland --remote <host>` attaches a window to
  `cortlandd` on another machine over SSH, so agents run there and keep going
  with your laptop shut. The first connect asks before installing `cortlandd`
  under `~/.local/share/cortland/remote/` on the host (no root, nothing else
  touched; updates ask too). Files, Search, the editor, and the changes panel and
  pane work against the host, and agents there report to your window with
  their approvals. Remove it with **Remove cortlandd from <host>** in the
  palette, or `cortland --remote <host> --uninstall`. Every install, update,
  and removal is logged to `~/.local/state/cortland/remote-install.log`.
- **Several windows.** When another machine's window already has the
  sessions, choose **Take over here** (the other window pauses, with **Take
  back here**) or **Attach alongside** (both live; the first answer to an
  approval wins). `--takeover` and `--alongside` skip the question.

```toml
[sessions]
keep_running_on_quit = true   # false: quitting stops every session

[[remote.hosts]]              # optional; ~/.ssh/config hosts work as-is
name = "buildbox"
host = "me@10.0.0.12"
always_update = false
```

Quitting with something running asks whether to **keep** the sessions or **end**
them, background workers included. **End All Sessions** in the command palette
asks first, then ends them without quitting and closes their panes.

The service's socket is `$XDG_RUNTIME_DIR/cortland/cortlandd.sock` (mode `0600`)
and its log is `~/.local/state/cortland/cortlandd.log`. The macOS app has
`cortlandd` too, since 0.12.0.
[`docs/cortlandd.md`](docs/cortlandd.md) has the design and protocol.

## Agent inbox

Running ten agents shouldn't mean watching ten terminals. A task's workers
can run with no pane, and the Agents panel tells you which ones need you.

- **Workers with no pane.** `cortland-ctl task spawn <task> --headless --
  claude` starts a worker in `cortlandd` without opening anything, even with
  the window open. Its questions, reports, and edit approvals reach you as
  usual, and `send`, `pane read`, and `wait` work by its worker id
  (`t4tuw.2`). There's no limit on how many a task starts. Set `[tasks]
  headless_workers = true` to make it the default; `--pane` overrides it for
  one worker.
- **Sorted by what needs you.** The inbox lists every agent: asking, approval
  waiting, failed, done, then working. A task's workers sit indented under
  its lead, by name, and the group moves up when any of them needs you. A
  finished worker whose checks are still failing, or an agent that made a
  [risky change](#risky-changes), counts as failed. The badge on the Agents
  icon counts what's waiting.
- **Open one at full size.** Click a row or press `Enter`. An agent in a pane
  is focused; a worker with no pane opens in a tab of its own, a real
  terminal you can type in and approve from. Leave it (another tab, **Close**,
  or `Esc` in the inbox) and it goes back to running with no pane. **Keep as
  tab** (or `Ctrl+Enter`) keeps it as an ordinary tab.
- **More panes when you want them.** A tab holds up to 16 panes; a split
  stops when a pane would get too small to use.

`Ctrl+Shift+A` opens the inbox with the keys in it (`↑`/`↓` to move). The
macOS app doesn't have this yet.

## Checks

Put your project's checks in `.cortland/verify.toml`, or in `[verify]` in
`~/.config/cortland/config.toml` for every repository:

```toml
commands = [
  "cargo test",
  { name = "lint", run = "cargo clippy -- -D warnings" },
]
```

- **Worktrees** without a `verify.toml` of their own use the main checkout's,
  so a git-ignored one covers them all. The commands run in the worktree.
- **After every turn that changes files**, Cortland runs them one after
  another in the repository (or worktree) root and shows each result: in the
  changes pane, under Checks in the Changes panel, and on the agent's row in the
  Agents panel. Click a check to read its output, or **Checks** in the changes
  pane to open the file they're defined in. When everything passes it
  folds to one green line.
- **A task's worker** is checked once it reports to its lead, not after every
  turn, so the checks and its own builds don't run at once.
- **A worker with no pane** is checked too, in the background by `cortlandd`,
  with or without a window open and on a remote host as well. Failures go back
  to it by themselves, at most `max_auto_rounds` times in a row; set
  `headless_auto_send = false` to turn that off (`auto_send` is for panes
  only). Its row in the Agents panel says where the checks stand: running,
  passed, still failing after 3 tries, or need approval. Workers sharing a
  checkout are checked together: each row shows the same run, and a failure
  goes to the one whose turn started it. Start them with `--worktree` for
  separate results. Click **checks need
  approval** to answer. How they ended is also in the task's log.
- **A queue worker** is checked by `cortlandd` too, though it has a tab, so
  closing the window doesn't stop its checks. Its row shows the result, and
  `auto_send` decides about sending, as for any pane, also once its window is
  closed; what the queue itself sends back is separate. The Changes panel
  shows only the checks you run there yourself, which wait for a run already
  going in that checkout. A `verify.toml` that needs your OK is asked about
  after its turn, with **Always allow** or **Don't run**: **Allow once** is
  only for checks you run yourself.
- **Send failures to agent** sends each failed command with its exit code and
  the end of its output. Set `auto_send = true` to send a pane's without asking,
  at most `max_auto_rounds` times in a row (2 by default).
- **Only your own file runs unasked.** A `verify.toml` you made on this
  machine runs as it is. One that came with a clone or pull opens a dialog
  listing its commands: **Allow once**, **Always allow for this repo**, or
  **Don't run**. If the file changes, Cortland asks again.
- **Sandboxed panes** run their checks inside the same sandbox.
- **Agents can run them too:** `cortland-ctl verify --wait` prints the results
  as JSON and exits 1 when a check fails.

Each command has `timeout_seconds` (600 by default). A command that waits for
another build in the same checkout (this repository's `bin/build` and
`bin/test` share `build/.lock`) can say so on `CORTLAND_LOCK_FD`
(`bin/checkout-lock` shows how; see `docs/protocol.md`): the wait shows on the
check, doesn't count against its timeout, and is bounded by
`lock_wait_seconds` (1800 by default). A check that gives up waiting is shown
as **lock busy** and isn't sent to the agent to fix. Panes on a remote host
don't run checks; workers there with no pane do.

A command that passed because nothing had changed can end its output with the
line `cortland-check: unchanged since last pass`, as `bin/test --changed-only`
does here: the check still passes, and the queue says it was unchanged instead
of only "pass" (see [docs/queue.md](docs/queue.md), "Checks that had nothing to
run").

A repository with a part that stands alone can name the one check that covers
it, so a [queue](docs/queue.md) item that changes nothing else skips the rest:

```toml
commands = ["make test"]
narrow = [{ paths = ["docs/site"], check = "docs/site/check" }]
```

`check` is an executable file of the repository, run from its root. It runs
instead of `commands`, without waiting for the queue's heavy checks, only when
everything the item changed since its pinned base commit is inside `paths`
and the check itself is unchanged. In any other case, or when that can't be
shown, all of `commands` run. It applies only to a queue item's report and its
worker's `cortland-ctl verify`; `cortland-ctl verify --full`, **Run checks**
and **Recheck** always run everything. `docs/queue.md`, "Narrowed checks", has
the rules.

A command can say how to replay a failing test on its own, to tell a flaky
test from a real failure:

```toml
commands = [{ name = "daemon", run = "bin/test daemon", tests = "qtest",
              replay = "cd build/daemon-tests && ./daemon_tests \"${CORTLAND_REPLAY_TEST##*::}\"" }]
```

`tests` is the output format failing tests are read in (`qtest`: QtTest's
`FAIL!  : Class::function()` lines, named `Class::function`; QtTest itself
takes the function alone, hence `##*::`). When the command fails with exactly one
such test, `replay` runs once, in the same sandbox, environment, timeout and
lock budget, with the test's name in `CORTLAND_REPLAY_TEST` (a plain
identifier, never put into the command line; nothing else from the output is
used). If it passes, the check is a **suspected intermittent** failure: it
still failed, and it isn't sent to the agent to fix. Otherwise each failed
check says why it wasn't replayed. Each run also records what it ran on: the
commit, the working tree before and after (a run whose files changed under it
is stale, never a pass, and sent nowhere), and fingerprints of the commands and environment.
Output is kept with secrets masked.

A queue item's failing checks are also run on the commit its branch started
from, in a throwaway worktree, the same way: only a test that passes there is
sent back to its worker; one that fails there too, or that can't be compared,
is left for you (docs/queue.md, "The base").

## Proof

When an agent finishes, Cortland shows *that it works* instead of asking you to
read the diff: the agent sends a short checklist mapping each part of your
request to its proof. Cortland, not the agent, decides how loudly to show it
on the agent's row in the Agents panel:

- **Nothing** when no files changed.
- **One line** by default: `Fixed RSS dates · checks passed`.
- **Proof ready**, with the summary and each part and how it was judged, when the
  change touched interface files (`*.html *.css *.scss *.tsx *.jsx *.vue
  *.svelte *.qml` and templates), the project says so, your request asked
  ("show me it works", "prove it"), the risky change alarm flagged it, or the agent
  asked for it. The agent can raise the level, never lower it.

When an agent's pane closes (a lead accepting a worker often closes it seconds
after), its proof stays at the bottom of the Agents panel, "Closed · proof
kept", and still opens its card, until you dismiss it.

A task's worker that changed files and reports without proof is asked once to
send it; if it still doesn't, its row gets the line from its report and the
checks, as a "Proof ready — no proof sent" card when Cortland called for one.
An agent in a plain pane (one you talk to yourself) is never asked, and shows
no card unless it sends proof: ask it ("prove it", "show me it works") when
you want one. In Claude Code and Codex, Cortland's prompt hook then tells the
agent to send a card. Which files call for a card is set per repository in
`.cortland/verify.toml`; `always` beats `never`, and `never = ["**"]` turns
cards off for changed files and risky changes alike:

```toml
[proof]
always = ["migrations/**"]   # these call for a card too
never = ["docs/**"]          # these don't, even when they're interface files
```

Agents send proof with `cortland-ctl proof`, as JSON on stdin:

```sh
cortland-ctl proof <<'JSON'
{"summary": "Fixed RSS dates",
 "parts": [{"asked": "dates in RFC 822", "kind": "command", "run": "./feed show 1",
            "expect": {"contains": ["Tue, 01 Dec 2026 10:00:00 +0000"]}},
           {"asked": "old links keep working", "proof": "", "kind": "note"}]}
JSON
```

An agent that needs a file for it (the JSON, a script) puts it in
`$CORTLAND_PROOF_DIR`, its pane's own scratch folder outside your repositories.
Writes there never ask, whatever the approval mode or `always_ask` says, and a
folder unused for a week is deleted. One agent is an exception in part: Codex
still asks before running `cortland-ctl` itself.

`kind` is `test`, `command`, `note` or `screenshot`; `"proof": ""` marks a part
it couldn't prove, and `"want": "card"` asks for the full card.

**Evidence, not claims.** Cortland keeps three things apart for each part:
where its proof comes from (the agent's words, or something Cortland ran
itself), what came of running it, and the judgment. Only one judgment counts:

| Judgment | When |
|---|---|
| **verified** | Cortland ran it, and an expected result it checked held (`expect` on a command, an `expect` or `gone` step in a browser) |
| **seen, not checked** | Cortland ran the command or took the screenshots and nothing failed, but there was nothing to check them against |
| **the agent's word** | a note, a test the agent says passes, a command it didn't give Cortland to run |
| **not proved** | no proof at all |
| **failed** | it ran and failed, or what it expected didn't hold |
| **couldn't run** | no site or browser, over the limit, not allowed, Cortland restarted |

So a note, a command that merely exits 0, screenshots of a success toast, or a
part left out never earn **Works** on their own. `cortland-ctl proof` says
which parts can't be verified as sent (and still sends them). It works from a
task's worker (kept with the worker, in the task file) and from any other pane.
The queue's workers and reviewers are left out: their briefs don't mention
proof, they're never asked for it, `cortland-ctl proof` from one is refused,
and their rows get no proof line or card. The queue panel is where their work
is checked, reviewed, accepted and sent back. A task counts as the queue's by
its fields (led by the queue, or carrying a queue item), not its title.

### Command proof

For a command-line tool or an API, the strongest proof is the command and its
real output. A `command` part can carry `run`, and Cortland runs it itself, in
the agent's checkout, instead of taking the agent's word for what it printed:

```sh
cortland-ctl proof <<'JSON'
{"summary": "Added --json to feed list",
 "parts": [{"asked": "feed list prints JSON", "kind": "command", "run": "./feed list --json | head -5"}]}
JSON
```

It runs the way the checks run, through the same code: `sh -c` in the agent's
repository or worktree, with the checks' environment (plus `CORTLAND_PROOF=1`),
in its own process group. The commands come from the agent, so they get the
care a fetched `verify.toml` does: for a sandboxed agent they run inside its
sandbox, with its own mounts, never on your machine outside it (and not at all
without bubblewrap); for an agent that isn't sandboxed they run as its checks
would, which is no more than the agent could run itself. A `command` part
without `run` is the agent's word, like any other part, and a `result` the
agent sends is ignored.

Exiting 0 only shows that something ran. To verify the part, say what the
output must show with `expect`:

```sh
cortland-ctl proof <<'JSON'
{"summary": "Added --json to feed list",
 "parts": [{"asked": "feed list prints JSON", "kind": "command", "run": "./feed list --json",
            "expect": {"exit": 0, "contains": ["\"title\": \"Hacker News\""], "lacks": ["Traceback"]}},
           {"asked": "a bad flag says how to use it", "kind": "command", "run": "./feed list --nope",
            "expect": {"exit": 2, "contains": "usage: feed"}}]}
JSON
```

`exit` (default 0) is the exit code it must end with, `contains` text (or a
list) its output must have, `lacks` text it mustn't. The part is verified
when all of them hold and at least one `contains` text was found; a timeout,
another exit code, a missing text or a forbidden one fails it. A `contains`
text that's in the command itself (`echo Saved`, expecting `Saved`) doesn't
count, and neither does `exit` alone. The card lists each expected result
with ✓ or ✗ beside the command.

Limits, in `[proof]` in `.cortland/verify.toml`:

```toml
[proof]
command_timeout = 60   # seconds per command (default 60, at most 3600)
max_commands = 5       # commands run per proof (default 5, at most 20); the rest aren't run, and count as unproven
```

Each command's output is kept up to 16 KB: past that, its first and last 8 KB,
with a `[… 93 KB cut …]` line between them. `expect` is checked on what the
command printed and was kept, the first and last parts each on their own
(never the `[… cut …]` line, nor across it): a `contains` text that isn't
there when the middle was cut can't be judged, so that part is only seen, not verified (put what you expect near the
end, or print less). On the card each command shows under its part in a
monospace block, with how it ended (`Ran · exit 0`, `Ran · exit 2`, `Ran ·
timed out after 60 s`) and its output, folded after 20 lines with **Show all**. The task's log gets a line per command once
they've run.

### Screenshot proof

For an interface change, a picture is the proof people trust. An agent's
sandbox often can't run a server or a browser, so Cortland takes the
screenshots itself. A `screenshot` part can carry `steps`:

```sh
cortland-ctl proof <<'JSON'
{"summary": "Settings save the display name",
 "parts": [{"asked": "the new name is kept after saving", "kind": "screenshot",
            "steps": [{"open": "/settings"}, {"type": "Ada", "into": "#name"},
                      {"click": "text=Save"}, {"wait": "text=Saved"}, {"gone": ".error"},
                      {"reload": true}, {"expect": "#name", "value": "Ada"},
                      {"shot": "After a reload"}]}]}
JSON
```

The steps: `open` a path on the site, `click` and `wait` for a selector
(CSS, or `text=Save` for the smallest visible element with that text; `wait`
also takes milliseconds), `type` text, into a field or wherever the focus is,
`reload` the page and wait for it, and `shot` a screenshot with a caption.
Two steps check the page instead of driving it: `expect` a selector to be
visible (with `"text": "…"`, that it shows that text; with `"value": "…"`,
that a field holds exactly that), and `gone`, that nothing visible matches.
Each is retried until it holds or its time is up, and then the part fails,
saying what the page had (`expected #name to have the value "Ada"; it has ""`).
A part with no `shot` gets one after its last step. Each step has 10 seconds.

A part is verified only when every step worked and an `expect` or `gone`
held. A "Saved" toast proves a toast: steps that type, click Save and wait for
"Saved" are only seen, not verified, and so is reading a value back where it
was typed with no `reload` or `open` between (the page still holds it, saved
or not). To show something was kept, reload and expect it.

Cortland needs to know how to start the site, once per project, in
`.cortland/verify.toml`:

```toml
[proof]
serve = "npm run dev"            # started in the agent's checkout
url = "http://localhost:5173"    # where it answers
serve_timeout = 60               # seconds to wait for url to answer (default 60, at most 600)
```

`serve` is a command from the repository, so it's treated like its checks: in
a verify.toml that came with a cloned repository it starts nothing until you
allow that file (it's listed in the same question as the checks' commands,
and **Always allow** or **Allow once** covers both). Until then a screenshot
part says "Approve this repository's checks to let Cortland start its site"
and the card has no Try it.

It starts `serve` in the agent's repository or worktree, the way proof
commands run (in the agent's sandbox when it has one, and not at all when
that sandbox has no network), waits until `url` answers, runs each part's
steps in a headless browser, then stops the browser, the server and
everything they started. If something already answers at `url` (your own
dev server, say), it doesn't start a second one there. It's said on the card
instead, so screenshots never come from another checkout. If Cortland is
killed while they run, whatever was left is cleaned up the next time.

The browser is an installed **Chrome, Chromium, Brave or Edge**, found on
your PATH and driven headless over the Chrome DevTools Protocol. Only
Chromium-family browsers work. With no browser, or no `serve` and `url`, the
part has no screenshots and the card says why; nothing else changes.

On the card, a part's screenshots sit under it to flip through, each with its
caption; click one to open it full size. A step that fails (nothing matches,
an error page, a page that doesn't load, an `expect` that doesn't hold) ends
that part: the card shows the steps with the failed one marked, the error,
and a screenshot of the page as it was then, and the part has failed. Errors thrown on the page are
listed under it. Up to 5 screenshot parts run per proof.

**Try it.** When the project has `serve` and `url`, the card has a **Try it**
button. It starts the site in the agent's checkout the same way and opens
`url` in your own browser. The site keeps running until you close the card,
open another one, or its proof goes out of date (Send it back, or the agent's
next turn), so the agent's next proof can start the site again.

Pages behind a login need a test account the steps can log in with (`type`
into the login form, `click` its button). Cortland has no login handling of
its own.

### The proof card

Click a **Proof ready** row, or a proof line, and the proof card opens over
the tabs in Cortland's own theme (Esc or ✕ closes it). Top to bottom:

- **The summary** the agent sent.
- **A verdict** from the checks, the risky change alarm and how each part was
  judged: `Works. All 3 checks passed, no risky changes found, both parts
  verified.` only when the checks passed, the alarm found nothing, every part
  is verified and nothing you asked for is left out. `Doesn't work.` when the
  checks or a part failed; `Not checked yet.` while either runs; `Needs a
  look.` for anything else: a risky change, a part that's only seen or only the
  agent's word, one that couldn't run, one you asked for that no part shows.
  With no checklist in your request it says `Works as far as shown.` at best.
  Click the ⚠ line to see what the alarm found.
- **What was asked**: when your request (or the worker's part) has one list of
  items, `- like this`, each item with ✓ when a verified part shows it, ~ when
  only weaker proof does, and ✗ **no part shows it**. That list comes from the
  task, not from what the agent sent, so a part it left out still shows. A
  request in prose, or with several lists, has no reliable checklist: the card
  says **Coverage unknown** instead, and compare the parts with your request
  yourself.
- **What the agent showed**: each part it listed, with its judgment as a chip
  (`command · verified`, `screenshot · seen, not checked`, `note · the agent's
  word`, …), the agent's own words, what Cortland ran (a command's exit status
  and output, see Command proof; screenshots, see Screenshot proof), and each
  expected result with ✓ or ✗. When a command's output is right below, the
  results that passed fold into one line (**Show** lists them); failed and
  unchecked ones are always shown in full. A part with no proof says **No proof**, in red.
  When interface files changed, no screenshots were taken and the project has
  no `[proof] serve` and `url`, a note says so and how to set them.
- **The raw material**: links that open the proof as the agent sent it, each
  command's whole output (the card shows its first and last 8 KB) and what the
  site printed for screenshots. The files are in
  `~/.local/state/cortland/proofs`, never in your repository, and only you can
  read them. They go once the proof can't be opened any more. A window on a
  remote host doesn't list them.
- **Merge it**, by the path that already finishes that agent's work: a linked
  worktree opens the Changes panel's Merge dialog for its branch (and a task's
  worker is accepted once the merge lands); a task's worker in the main
  checkout is accepted (`cortland-ctl task accept`). An agent in the main
  checkout that isn't a worker has nothing to merge, so there's no **Merge it**.
- **Try it**, when the project sets `[proof] serve` and `url`: the site,
  started in the agent's checkout, opens in your browser, and stops when the
  card closes or its proof goes out of date.
- **Run again**, when the proof has commands or screenshots: Cortland runs them
  again in the agent's checkout as it is now, under the same rules as the first
  time (a sandboxed agent's in its sandbox, or not at all), and the card shows
  the new results. The agent isn't asked anything and no turn starts. If you
  close the card meanwhile, the results are there when you open it again.
- **Send it back**, with your note. It's typed into the agent's pane the way
  review comments and failed checks are, with the parts that aren't verified
  (and why) and what you asked for that no part shows listed under it. Mark
  parts **Fine** or **Not fine** first, each with a note if you like, and the
  message says which are which, by the number on the card, before your general
  note; parts you don't mark aren't mentioned as either. A part marked not fine
  is enough to send without a general note. What you haven't sent is kept if you
  close the card (**Cancel** discards it), but marks go when the agent sends
  another proof, since they were about the old one's parts.

Once the agent starts its next turn the card says its proof is out of date, and
only **Run again** still works. It also works for a proof kept after its pane
closed, as long as the checkout is still there. For a task's worker, Send it back also tells its task: the
worker is working again, what you said about each part is in its task for the lead
to read, and its proof is set aside, so neither the card nor its
lead takes the old results for the fixed work.

### Proof for the lead

A lead agent sees what you see. `cortland-ctl task status <task>` gives each
worker that sent proof a `proof` object with the same judgments as the card:
an overall `outcome` (`verified`, `needs_a_look`, `failed`, `pending`), each
requirement from your request and whether a verified part covers it, and each
part with its source (the agent's word, or what Cortland ran), its outcome,
errors, expected results and screenshot files. The delegate and
cortland-panes skills tell leads to read it before `task accept` and to send
the worker back with what's wrong otherwise. The lead's feedback, like your
Send it back, sets that proof aside until the worker sends proof for the fixed
work; a new attempt replaces the old, and the task file keeps them all.

The standalone flow, then: a lead starts workers (`task spawn`, or "delegate
this"), each sends `cortland-ctl proof` before it reports, Cortland runs and
judges it, the lead reads `task status` and accepts or sends feedback, and you
get the card. Queue items don't take part: the queue checks, reviews,
accepts and sends back its own items in the queue panel (docs/queue.md).

What this can't tell: Cortland checks what the agent's `expect` says to
check, not whether that is the right thing to check (a toast still proves only
a toast), and it matches parts to your checklist by their words: a part covers an item
when it is the item, or has every one of its words, however short, and says
"not" or "never" alike; "+" and "#" count, so "Support C" isn't "Support C++",
and a flag keeps its case, so "-v" isn't "-V". A part that is one item never covers another it contains or shares
words with ("Cancel must not save settings" doesn't cover "Save settings",
"Export invoices as CSV" doesn't cover "… as PDF"), and one that fits several
items, or two items that read the same, covers none. So a part worded very differently from your item
counts as missing, and one that merely repeats its words counts as covering
it. Text in the middle of a long cut
output can't be checked, and a page behind a login needs steps that log in.

## Risky changes

When an agent's turn ends, Cortland scans what it changed and puts a line on
its row in the Agents panel, like `possible Stripe key in pay.ts:14`. It looks
for:

- keys and private keys
- edited git hooks, including ones set in git config
- CI files
- install scripts
- weakened tests: deleted, skipped, or with fewer assertions

It only warns. Nothing is blocked, the agent isn't told, and an ordinary turn
shows nothing. The rules are fixed and run on your machine, with no AI. Files
the turn only pulled are checked just for keys, so pulling someone else's key
warns too. Telling what was pulled relies on git's own history, which an agent
could fake to hide the other kinds of change: this catches mistakes, not an
agent set on getting around it.

- **Click the line** (or press `W` in the inbox) to list the warnings, with
  **Show change** and **Ignore**. Each says its file and line; **Show change**
  (or `S`, `Enter`) opens that turn's changes at the line and highlights it.
  For a warning about a whole file, a line the diff doesn't show, or a file
  that isn't changed any more, the changes pane says so instead.
- **Ignore** this one, the rule in this file, or the rule in this project.
  **Preferences > Agents** lists what you ignore, and **Remove** undoes it.
  Agents can't ignore a warning.
- **A warning stays** until you ignore it or the change is undone, even after
  you quit the window or the worker ends. A key that may have been committed
  stays until you ignore it.
- **A finished agent moves up** and counts in the badge, except when its only
  warnings are about weakened tests.

Turns that end with no window open are scanned too. Panes on a remote host
aren't while a window has them open; workers there with no pane are. To turn it
off:

```toml
[alarm]
enabled = false
```

## Pull requests

Cortland works with GitHub through the GitHub CLI, so there's nothing to log
in to: install `gh` and run `gh auth login` once. Without it, the Changes panel
says so and nothing else changes.

- **Open a PR.** On a branch other than the default, the Changes panel's Pull
  request section (and a worktree's **Finish** menu, and the changes pane's
  header) has **Open PR…**. The title
  comes from your last commit and the description lists the branch's commits;
  tick **Draft** if it isn't ready. A branch that hasn't been pushed is pushed
  first. A PR opened anywhere else shows up too.
- **Follow it.** The section shows the PR's number and title (click to open it
  in the browser), whether it's open, draft, merged, or closed, its CI checks
  (✓ passed, ✗ failed, ● running), and the review decision. Cortland checks
  again while checks are running and the panel is open, less often the longer
  they take, and stops once they finish or the PR closes.
- **Hand it to the agent.** **Send failures to agent** sends each failed check
  with its link and the end of its GitHub Actions log. **Send review comments
  to agent** sends the reviews and the comments on specific lines. They go to
  the agent working in that repository or worktree, or to the clipboard if
  there isn't one.

GitHub only for now. Panes on a remote host (`cortland --remote`) don't show
the section, since `gh` runs on this machine.

## Install

### One line, any distro

The command [at the top](#cortland-for-linux) works on any distro. On Arch and Arch-based distros it builds the latest release with `makepkg`
from [`aur/cortland`](aur/cortland/PKGBUILD) (makepkg asks for your password
to install the package). Everywhere else (Ubuntu 22.04+, Debian 12+, Fedora,
...) it downloads the release's AppImage, checks its SHA-256, and unpacks it
into `~/.local/share/cortland/app/`, with `cortland` in `~/.local/bin` and an
entry in the app launcher. No root and no FUSE needed; Qt is bundled.

Run it again to upgrade. `sh -s -- --version v1.1.1` installs a given
release, `--uninstall` removes Cortland (settings stay; so do agent hooks,
which it lists first: remove them in Preferences → Agents → Remove), `--appimage` uses
the AppImage on Arch too, and `--help` lists the rest. The AppImage also runs
on its own (`chmod +x Cortland-*.AppImage`, then open it); x86_64 only for
now.

From an AppImage, `cortlandd` and the hook helpers don't run from the
AppImage itself, which is gone once the window closes: Cortland copies them
(static builds, no Qt needed) to `~/.local/share/cortland/runtime/<build>/`
and puts `cortland-ctl` and the helpers in `~/.local/bin`. To build the
AppImage yourself: `bin/build-appimage` (needs Docker or Podman).

### Omarchy

Cortland was made on Omarchy, which already ships most of what it needs: Qt 6
(Omarchy's shell runs on it), Hyprland, git, and the JetBrains Mono Nerd
font. `bin/install` installs whatever is still missing (typically
`tree-sitter`, `tomlplusplus`, `zig`, `minisign`, and the emoji font), so on
Omarchy it's just:

```sh
git clone --branch v1.1.1 https://github.com/rodgtr1/cortland-linux
cd cortland-linux
bin/install        # installs missing packages, builds, and installs Cortland (asks for sudo)
```

`v1.1.1` is the latest [release](https://github.com/rodgtr1/cortland-linux/releases).
At a release tag, `bin/install` also downloads that release's `cortlandd`
package, which Cortland installs on remote hosts for `cortland --remote HOST`
(see [Persistent sessions](#persistent-sessions)). To update, fetch the next
tag (`git fetch --tags && git checkout vX.Y.Z`) and run `bin/install` again.

#### Building the latest yourself

To run the newest code instead of a release, clone `main`:

```sh
git clone https://github.com/rodgtr1/cortland-linux
cd cortland-linux
bin/package-cortlandd   # optional: the remote-host package (needs Docker)
bin/install
```

Everything works the same except remote hosts. A release's `cortlandd`
package only matches that release's build, so on `main` you build it
yourself with `bin/package-cortlandd` (it runs in Docker; set
`DOCKER="sudo docker"` if your Docker needs sudo). It goes into `dist/`,
and `bin/install` ships it. Without it, everything but remote hosts works.

### Other Arch-based distros

The same `bin/install`. It builds an Arch package with `makepkg -si`, which
installs the dependencies first: Qt 6 (`qt6-base`, `qt6-declarative`,
`qt6-wayland`), `tree-sitter`, `git`, `ttf-jetbrains-mono-nerd`,
`noto-fonts-emoji`, and for the build `gcc`, `make`, `curl`, `tomlplusplus`,
`zig`, and `minisign`. You need `base-devel` for makepkg itself:

```sh
sudo pacman -S --needed base-devel git
```

### Other distros

The [one-line install](#one-line-any-distro) is the easy way. To build
from source instead, run it from the build
directory (or copy `build/cortland` and `build/tools/cortland-*` onto your
`PATH`). Install your distro's packages for:

- Qt 6 (developed against 6.12; older 6.x releases are untested): base,
  declarative (QML), and the Wayland platform plugin
- the tree-sitter library and headers
- [toml++](https://marzer.github.io/tomlplusplus/) (header-only, v3)
- git, gcc/g++, make, curl
- [Zig](https://ziglang.org) at the version in `mise.toml` (0.17), and
  [minisign](https://jedisct1.github.io/minisign/). If your distro's Zig is a
  different version, install [mise](https://mise.jdx.dev) instead: the build
  uses it to fetch the pinned Zig and minisign.
- a monospace font (JetBrains Mono Nerd Font is the default look) and an
  emoji font

Then `bin/build` (below). For remote hosts, also put the remote-host
package in `dist/`, where a build-directory Cortland looks for it: at a
release tag run `bin/fetch-cortlandd-release`, on `main` run
`bin/package-cortlandd`.

### After installing

It shows up in the app launcher as Cortland. Installing while Cortland is open
is safe; quit and reopen it to switch to the new build. One Cortland runs at a
time: launching it again (the launcher, Super+Return, `cortland -d DIR -e
CMD`) opens a new tab in the running window instead.

Run each agent once to create its settings folder. In first-run setup or
**Preferences → Agents** (`Ctrl+,`), check the command, settings folder and
hook status separately. Choose the agents to connect, or run
`cortland --install-agent-hooks` for all supported agents with settings
folders (Claude Code, Codex, Pi, Antigravity and Grok).

Connecting installs status hooks and the [shipped skills](#shipped-skills).
Cortland refreshes installed hooks and skills at startup. Use
**Preferences → Agents → Remove…** to preview removal before uninstalling.
See the [Linux walkthrough](docs/linux-first-run.md) for details.

### Upgrade and roll back

Upgrade the way you installed, so you keep one copy. `install.sh` picks the
channel itself: on Arch (pacman and makepkg found) it builds the Arch
package, anywhere else (or with `--appimage`) it installs the AppImage. An
AppImage install on Arch needs `--appimage` every time, or the next run adds
the package beside it. **Preferences → About** shows which one you have.

| | Upgrade to the latest | Roll back to a release |
|---|---|---|
| Arch package | `curl -fsSL https://cortland.app/install.sh \| sh` | `… \| sh -s -- --version vX.Y.Z` |
| AppImage | `… \| sh -s -- --appimage` | `… \| sh -s -- --appimage --version vX.Y.Z` |
| `bin/install` checkout | `git fetch --tags && git checkout vX.Y.Z`, then `bin/install` | the same, with the older tag |

- **Arch:** `--version` builds that release's PKGBUILD. If the installer says
  there's no PKGBUILD for it, that release can't be built as a package this
  way.
- **AppImage:** older builds in `~/.local/share/cortland/app/` are deleted
  once nothing runs from them, so rolling back downloads that release again.
- **Which version you have:** `cortland --version`, or `cortland doctor` and
  **Preferences → About**, which add the build id.
- **Sessions:** installing while Cortland is open is safe; quit and reopen it
  to switch. On reopening, the new build takes over `cortlandd` and keeps
  your panes. If the hand-over fails, Cortland keeps the running `cortlandd`
  and `cortland doctor` reports it as a different build. A `cortlandd` from
  before protocol v2 asks whether to keep or end its sessions. Rolling back
  to a release with an older `cortlandd` protocol may not keep panes: finish
  or save the work in them first.
- **Back up first:** an older build may not understand settings a newer one
  added. Settings are in `~/.config/cortland` and the saved layout in
  `~/.local/state/cortland`; `--uninstall` keeps both, and agent hooks stay
  in each agent's own settings.
  `cp -a ~/.config/cortland ~/.config/cortland.bak` is enough for settings.

Something wrong after an upgrade? **Preferences → About → Copy diagnostics**
(or `cortland doctor`) gives a report that's safe to paste into an issue: no
paths, names, keys or logs, and nothing is sent anywhere.

### Shipped skills

- **`cortland-panes`** (always installed with an agent integration): teaches
  the agent to open and read panes, run workers, and coordinate tasks through
  `cortland-ctl`. These are the low-level primitives (`pane`, `run`, `task`).
- **`delegate`** (on by default, installed beside `cortland-panes`; turn off in
  Preferences → Agents or with `[skills] delegate = false`): quick, in-place
  handoff: hands a task to one worker agent in a split pane as a Cortland
  task, working in your current checkout, then independently reviews the diff
  and checks before accepting. The worker runs the lead's own model unless you
  say "cheap" or name another Claude, Codex or Gemini model (looked up in each
  CLI's model list). Only runs when you ask; each delegation starts a second
  agent session. Cortland marks the copies it installs and never overwrites or
  removes a `delegate` skill directory you already have.
- **`second-opinion`** (on by default, installed beside `cortland-panes`; turn
  off in Preferences → Agents or with `[skills] second-opinion = false`): say
  "get a second opinion" and the agent hands its conclusion and the code
  behind it to another agent (a different model or CLI) in a split pane, reads
  back its verdict, and weighs each point itself. Only runs when you ask; each
  review starts a second agent session. Like `delegate`, Cortland never
  overwrites or removes a `second-opinion` skill directory you already have.
- **`cortland-queue`** (always installed beside `cortland-panes`; it has no
  switch of its own): drives the [work queue](docs/queue.md).
  It teaches a planning agent to turn a discussion into specs and stacked
  phases and `cortland-ctl queue propose` them for your preview in the queue
  panel ("add it to my queue", or **Plan work with an agent** from the panel),
  answers queue workers' questions as the stack's lead. Queue workers and
  reviewers don't load it: their briefs say when to ask and when to add a fix
  item. Cortland keeps it up to date
  on every start; point the skill directory at your own copy with a symlink
  and Cortland leaves it alone.

  It differs from `delegate` in where and how the work runs. `delegate` is a
  quick one-off in your current checkout, supervised and reviewed by the agent
  you are talking to. The queue is tracked, isolated and asynchronous: each
  item gets its own worktree and branch. Queue runs the repository's
  configured checks and can request an independent review. By default,
  you decide whether to accept each item. With `review: accept`, the
  reviewer can accept work automatically, including in **Agent signs off**
  and **Overnight** plans. Work that deletes, skips or thins out tests still
  comes to you, unless you allow it (`weakened_tests: allow`). Acceptance can unblock the next phase. Pushing
  and merging still require your explicit action.

  The work queue is on by default. To hide it, uncheck Preferences → Agents →
  Work queue, or set `[queue] enabled = false` in `config.toml`; it takes
  effect at once. While it is off, every queue request fails with "The queue
  is off", so the skill can plan but not propose.

Optional extras: `ripgrep` (faster Search), `fd` (faster quick open),
`bubblewrap` (sandboxed panes, and Format Document, which needs it), `qt6-svg`
and `qt6-imageformats` (more image types in diffs), and Prettier, ruff, gofmt,
or rustfmt for Format Document.

### Building without installing

```sh
bin/build          # fetches libghostty-vt and the tree-sitter grammars on first run
build/cortland
bin/test           # the test suites, offscreen (bin/test git app for some;
                   # --changed-only skips a suite unchanged since it passed,
                   # and says so to Cortland when that's all of them)
bin/pre-publish    # both, in full: run it before opening a pull request
```

`bin/pre-publish` runs `bin/build` and then every suite in `bin/test`, as the
build and test job on GitHub does, and ends with each suite's result, the
skipped tests with their reasons, and the time taken. It stops at the first
failure with that command's exit code, and never commits, pushes or opens
anything. Every suite runs each time; `bin/pre-publish --changed-only` reuses
the last pass of suites that haven't changed, and lists those as `reused`, not
`ran`. It compiles on top of what's in `build/`; delete that folder first to
build from nothing, as GitHub does. It takes far longer than a check after a
turn should, so keep it out of `.cortland/verify.toml`.

`bin/test` splits its large suites (`app`, `daemon`) over parallel processes: a
third of the CPUs, rounded up, and at most 4. `CORTLAND_TEST_JOBS=<n>` sets how
many; `1` runs each suite in one process. Tests that start a real sandbox are
skipped where `bwrap` can't make one; `CORTLAND_REQUIRE_BWRAP=1` fails them
instead, as the job on GitHub does.

With `ccache` installed, `bin/build` and `bin/test` use it automatically, so
a new git worktree reuses what another one compiled (`CCACHE_DISABLE=1` turns
it off).

A build started while the installed Cortland is running hands its tab to that
one. To run it on its own, give it its own socket:
`CORTLAND_SOCKET_PATH=$XDG_RUNTIME_DIR/cortland-dev.sock build/cortland` (this
automatically derives a matching `cortland-dev-cortlandd.sock` so the dev build
uses its own `cortlandd` instead of the installed one; set
`CORTLAND_DAEMON_SOCKET` to override it explicitly).

## On Omarchy

Cortland follows your Omarchy theme and font. Preferences → Integrations offers three extras, none of which
are installed until you press their button (Cortland also asks once, on first
launch):

- **Bar widget.** An omarchy-shell plugin showing how many agents need you
  and how many are working. Click it to jump to the next one needing you, or
  else one that's working. It hides while nothing is going on.
- **A global shortcut** to the agent needing you, as a line to add to your
  Hyprland bindings (Super+Shift+J, say). Cortland doesn't edit your config.
- **Default terminal.** Makes Super+Return open Cortland, through
  `~/.config/xdg-terminals.list`. It records the list first, and
  **Restore …** undoes only Cortland's line, keeping your later edits.

Off Omarchy, the same page offers a Waybar module (`cortland-ctl status
--follow`) and the Hyprland shortcut where they apply.

## Configuration

Settings live in `~/.config/cortland/config.toml`, with the same schema as
the Mac app, and are reloaded as soon as the file changes. Preferences writes
the same file, and the palette's "Edit Config File" opens it. Logs go to
`~/.local/state/cortland/`.

The control socket is `~/.config/cortland/cortland.sock`. Run `cortland-ctl`
with no arguments for its commands. `docs/protocol.md` describes the protocol.

## Remote control

`cortland-api` lets an app on your phone, a homelab service, or a script
watch and drive Cortland over [Tailscale](https://tailscale.com). It's off by
default. It speaks the control socket's own protocol over HTTP, so there's no
second API to learn:

| Route | What it does |
|---|---|
| `POST /v1/command` | One control-socket request as JSON (`{"action":"agent_summary"}`); the reply is the socket's, unchanged. |
| `GET /v1/events` | Server-sent events: agent state changes, commands, edit approvals. Optional `pane_id` and `type` filters. |
| `GET /v1/health` | Whether Cortland is running. |

`agent_summary` is the call meant for a phone: each agent's state, session
title, repo and branch, last reply, and, while it's waiting, its question with
the numbered choices and what it's asking to run. Answer it with
`pane_send_key` or `pane_send_text`, and answer edit approvals with
`approval_list` and `approval_resolve`.

A request has to pass all of these:

- **Socket.** The API listens only on `$XDG_RUNTIME_DIR/cortland/api.sock`
  (mode `0600`, never mounted into a sandboxed pane) and accepts connections
  only from root (`tailscaled`).
- **Login.** Tailscale's `Tailscale-User-Login` must be one of
  `[remote] allowed_logins`, by default the desktop's own.
- **Where it came from.** `X-Forwarded-For`, which `tailscale serve` sets to
  the client's tailnet address, must be there and must not be loopback or any
  of this machine's own addresses (its Tailscale and LAN ones included). A
  sandboxed pane can still reach your machine's tailnet name over the
  network, and Tailscale would vouch for it as you; this refuses it.
- **Device token.** `Authorization: Bearer <token>`, compared in constant
  time. The token is made the first time `cortland-api` starts and kept in
  `~/.local/state/cortland/api-token` (mode `0600`), a folder no sandboxed
  pane mounts, so an agent in one can't read it. Print it to pair a
  phone or script, and replace it to unpair every device at once (the running
  service picks up the new one):

  ```sh
  cortland-api --print-token
  cortland-api --rotate-token
  ```

- **Origin.** Browser requests must come from an origin in
  `[remote] allowed_origins`. CORS preflights (`OPTIONS`) need no token, and
  allow the `Authorization` header.

Every command is logged to `~/.local/state/cortland/api.log`.

To turn it on, switch it on in Preferences → Remote (that starts the
`cortland-api` systemd user service), then publish it on your tailnet once
and print the token, with the commands that page shows (the package installs the service; on a
source build, copy `pkgbuild/cortland-api.service` to
`~/.config/systemd/user/` and point its `ExecStart` at `build/tools/cortland-api`):

```sh
sudo tailscale serve --bg --https=8443 unix:/run/user/1000/cortland/api.sock
cortland-api --print-token
```

Then, from another device on your tailnet (from the machine itself it's
refused), with the token it printed:

```sh
curl -H "Authorization: Bearer <token>" https://<your-machine>.<tailnet>.ts.net:8443/v1/health
```

Any device signed in to Tailscale as you that has the token can then run
commands, which includes starting programs, so keep those devices locked.
`docs/protocol.md` §13.5 and §13.6 have the details.

## Credits

- [libghostty-vt](https://github.com/ghostty-org/ghostty), Ghostty's terminal
  core (MIT).
- [tree-sitter](https://tree-sitter.github.io) and the grammars for Swift, Go,
  Rust, Python, TypeScript, and Markdown, at the revisions the Mac app pins.
- The Changes icon in the rail is "source-control" from
  [VS Code's Codicons](https://github.com/microsoft/vscode-codicons), by
  Microsoft, licensed under
  [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/).

## License

Copyright 2026 Travis Rodgers. [Apache License 2.0](LICENSE). Parts from other
projects are listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
