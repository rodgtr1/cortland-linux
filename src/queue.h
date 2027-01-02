#pragma once

#include <QDateTime>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QSet>
#include <QString>
#include <QStringList>
#include <functional>
#include <optional>

// The queue (experimental, docs/queue.md): a per-repository backlog of specs
// that Cortland runs one task each. This is the pure core: item and stack
// files, ids, the state machine, and the dependency, base, pick-next, stale
// and fix rules. Nothing here touches git, the config or the runner; whether a
// branch is merged and whether the repo has checks come in as inputs.
namespace queue {

enum class State { Draft, Ready, Running, Checking, Review, Blocked, Stale, Done, Dropped };
// Merged: opt in to wait until the default branch has each dependency's
// accepted commit, and start from there (never stacked on its branch).
enum class AfterMode { Accept, Checks, Merged };

QString stateName(State s);
std::optional<State> stateFromName(const QString& name);
// "accept", "checks" or "merged"; nullopt for any other.
QString afterModeName(AfterMode m);
std::optional<AfterMode> afterModeFromName(const QString& name);

// What happens to an item; each is an arrow in queue.md's States diagram.
enum class Event {
    MarkReady,          // draft → ready
    Start,              // ready → running (slot free, deps met)
    Report,             // running → checking (worker reports)
    ChecksPass,         // checking → review
    ChecksFail,         // checking → running (one automatic round), then → review
    Accept,             // review → done
    SendBack,           // review → running (your feedback)
    Retry,              // review | blocked | stale → ready
    Ask,                // running → blocked (worker asks / stuck at a prompt)
    Answer,             // blocked → running
    Exit,               // running → review (worker exits)
    Timeout,            // running → review (times out)
    DependencyChanged,  // started → stale (a dependency was retried or dropped)
    Drop,               // any → dropped
    Resume,             // review | blocked → running (its gone worker resumed in its conversation)
    Recheck,            // review → checking (you run its checks again, or after updating it onto its base)
    Unready,            // ready → draft (you hold an item that hasn't started: Move to draft)
};

QString eventName(Event e);

// How many automatic rounds a failed check gets before the item goes to
// review marked failing.
constexpr int kMaxAutoRounds = 1;
// How many times a report with uncommitted changes goes back to the worker
// before its checks run anyway (the leftover recorded on the item).
constexpr int kMaxCommitRounds = 2;

struct Transition {
    std::optional<State> state;  // unset: the event isn't allowed here
    QString error;               // why not
    bool ok() const { return state.has_value(); }
};

// The state machine. `autoRoundsUsed` only matters for ChecksFail: under
// kMaxAutoRounds the failure goes back to the worker, after that to review.
Transition next(State state, Event event, int autoRoundsUsed = 0);

// One field of the front matter as it was in the file: its key and its full
// text (the "key: value" line plus any indented lines under it), kept so a
// rewrite leaves unknown and unchanged fields exactly as they were.
struct Field {
    QString key;
    QString raw;
};

struct Item {
    QString id;  // from the file name, "q7k2m"
    QString title;
    State state = State::Draft;
    QString worker;
    QStringList after;
    AfterMode afterMode = AfterMode::Accept;
    // paths: the files and folders it plans to change, repository-relative
    // (queueoverlap.h). Empty: not known, which never means "none". Advice
    // only: they don't order items or limit what its worker may touch.
    QStringList paths;
    // tests: the failing tests a fix is for, as its finder gave them
    // (queuefollowup.h). Empty: those its spec names.
    QStringList tests;
    QString stack;
    QString doneWhen = QStringLiteral("verify");
    QString timeout;
    QString budgetUsd;
    std::optional<int> order;  // panel order, written by drag to reorder
    bool sandbox = true;
    QString created;
    // Added by Cortland as the item runs.
    QString task;
    QString workerId;
    QString branch;
    QString base;
    // base_commit: the commit `base` had when the branch was made from it,
    // pinned then (or, for a branch that was there already, where it left
    // `base`): what the item's checks compare against, whatever `base`
    // becomes later. Cleared by a retry, which pins it again.
    QString baseCommit;
    QString worktree;
    QString started;
    QString reported;
    QString checks;  // "pass" | "fail" | "none" (the repo has no checks) | "" (not run yet)
    QString checked;       // when the last checks finished
    QString checksDetail;  // one line per failed check, "name: exit 1"
    QString finished;      // when it was accepted or dropped
    QString worktreeNote;  // why the worktree was left in place on accept (kUncommittedNote: dirty)
    QString reason;  // why it's blocked, stale, or in review without passing
    int autoRounds = 0;
    // Reports sent back for uncommitted changes this run (commit_rounds), and
    // the files still uncommitted when the checks ran anyway (uncommitted).
    int commitRounds = 0;
    QStringList uncommitted;
    // Why that couldn't be looked at (commit_note): "couldn't check for
    // uncommitted changes: <git's error>", the checks having run as before.
    QString commitNote;
    QStringList fixes;
    QString fixOf;
    // Paths you allowed this item's sandbox to write (Allow for this item,
    // after a "sandbox denied"), mounted read-write on its next run.
    QStringList sandboxAllow;
    // The agent review (docs/queue.md, "The reviewer"). Set by you (or a
    // stack plan's front matter): who reviews and how far its verdict goes.
    QString reviewBy;  // review_by: the reviewer's command
    QString review;    // review: suggest | send_back | accept | off
    // weakened_tests: "allow", or empty: an agent's accept is held for you
    // while the change weakens tests (docs/queue.md, "Weakened tests").
    QString weakenedTests;
    // Added by Cortland as a report goes to review: the commit it scanned for
    // weakened tests, what it found ("; " between them), and why it couldn't
    // scan all of it. Cleared when the review is over.
    QString weakenedScanned;  // weakened_scanned
    QString weakenedFound;    // weakened_found
    QString weakenedNote;     // weakened_note
    // report_claims: the list its worker gave with the report (parseClaims),
    // as compact JSON; cleared when that report no longer stands.
    QString reportClaims;
    // Added by Cortland: the review of this run.
    QString reviewer;       // the reviewer's worker id ("tk3f9.2")
    QString reviewModel;    // review_model: its model as the sign-off names it ("opus", "gemini-4-neon-medium")
    QString reviewPending;  // review_pending: its reviewer is starting (checks passed, set before the item is saved in review)
    QString reviewStarted;  // when the current review started (its reviewer spawned)
    int reviewRound = 0;    // reviews of this run so far (the current one included)
    QString verdict;        // accept | follow_ups | send_back | needs_you, once given
    QString verdictText;    // its sign-off or feedback, on one line (whole in the reviews file)
    // verdict_given: what the reviewer itself said, which `verdict` isn't when
    // Cortland left the item to you instead; "none": no reviewer gave one.
    // Empty with a verdict: from before this was kept.
    QString verdictGiven;
    // verdict_held: why its verdict didn't count: tests_removed,
    // tests_unchecked, files_changed or other_checkout (heldBecause).
    QString verdictHeld;
    QStringList followups;  // fix items the reviewer added with the verdict
    // The branch's commit and the worktree's state ("clean", or a hash of its
    // changes) when the review started: a reviewer must leave both as they were.
    QString reviewHead;  // review_head
    QString reviewTree;  // review_tree
    // Who accepted it: "you", "agent" (the reviewer, with review: accept), or
    // "lead" (its lead, on a verdict that went to it, likewise).
    QString acceptedBy;  // accepted_by
    // accepted_commit: the commit its branch had when it was accepted (the
    // one reviewed, for the agent's accept), set by the accept and moved
    // after it only by you, accepting a fix's commits (acceptFix); a retry
    // clears it (a new run accepts its own).
    // A PR publishes this commit, never the branch as it is later, so
    // commits added to the branch since are never passed off as accepted.
    // Empty on items accepted before it was kept, or whose branch was gone.
    QString acceptedCommit;
    QString prDismissed; // pr_dismissed: the branch whose Ready for PR card (a loose item) you dismissed
    // pr_dismissed_commit: the commit that card had then. The dismissal holds
    // for that branch at that commit only (empty, an older record: the branch).
    QString prDismissedCommit;
    // pr_url, pr_branch: the PR its Ready for PR card's Open PR opened, and
    // the branch it pushed then: the PR's head on origin, which it keeps.
    // pr_pushed: the local branch whose commit that head last got, when Push
    // to PR fast-forwarded it to a fix accepted later (empty: pr_branch's).
    // The card says "PR opened" while that's still the card's branch.
    QString prUrl;
    QString prBranch;
    QString prPushed;
    // published_commit, published_at: the commit origin's PR head branch was
    // confirmed to have (read back from origin after Open PR or Push to PR),
    // and when: what the PR shows, apart from which PR it is (pr_url,
    // pr_branch). Kept across a retry, as a record of what origin got.
    QString publishedCommit;
    QString publishedAt;
    // The lead (docs/queue.md, "The lead"): the planning agent's pane that
    // answers the worker's questions first. Set by queue add from an agent's
    // pane, or by front matter (a pane id or name; "none": no lead).
    QString lead;
    // Set by Cortland beside `lead`: the lead's agent conversation
    // ("claude:<session id>"), so its questions can follow it into a new pane
    // (docs/queue.md, "The lead"). Empty when Cortland doesn't know it.
    QString leadConversation;  // lead_conversation
    // A sandboxed lead's workspace (its sandbox root): its conversation
    // follows only into a pane sandboxed in the same one.
    QString leadWorkspace;  // lead_workspace
    // The conversation the work was planned in, kept when another agent takes
    // the lead over (never overwritten). Empty: leadConversation is it.
    QString leadDiscussion;  // lead_discussion
    // Added by Cortland: when the worker's open question went to the lead
    // (cleared once it's answered, escalated or falls back to you), and the
    // note shown above it once it's yours (the lead's escalation, or why the
    // lead wasn't asked or didn't answer). In review: the same, for a send
    // back verdict past the automatic rounds (leadHas).
    QString leadAsked;  // lead_asked
    QString leadNote;   // lead_note
    // Added by Cortland once the lead's agent took the question (started
    // its turn on it); until then the question is still on its way.
    QString leadDelivered;  // lead_delivered
    // Added by Cortland: its message (unsent: question, verdict, answer,
    // feedback, proposal) to an agent's pane (unsent_pane) that it couldn't confirm
    // was sent, or that waits on the person, and why (unsent_note). The
    // person clears it once they've looked at the pane (queue_unsent_clear);
    // it goes by itself once that pane's input box is empty again, the
    // question is settled, or the item moves on (apply).
    QString unsent;      // unsent
    QString unsentPane;  // unsent_pane
    QString unsentNote;  // unsent_note
    // Added by Cortland once it knows them (docs/queue.md, "Resume"): the
    // worker's agent conversation ("claude:<session id>", "codex:<id>",
    // "agy:<id>", "grok:<id>", as lead_conversation) and, sandboxed, its workspace; the
    // same for this run's reviewer.
    QString workerConversation;    // worker_conversation
    QString workerWorkspace;       // worker_workspace
    QString reviewerConversation;  // reviewer_conversation
    QString reviewerWorkspace;     // reviewer_workspace
    // Added by Cortland (docs/queue.md, "Resume"): times this run's gone
    // worker was resumed automatically ([queue] auto_resume caps it; Retry
    // clears it), and whether this review's gone reviewer was replaced
    // already (once a review; cleared when another review starts).
    int autoResumes = 0;           // auto_resumes
    bool reviewRestarted = false;  // review_restarted
    // Added by Cortland (docs/queue.md, "Limits"): this run's clock, which
    // only runs while the item is running. ran_secs is what it ran before
    // its current stretch; running_since is when that stretch began (empty
    // while it isn't running). A new run (start, send back, resume, retry)
    // starts it at 0; time in checks, review or blocked never counts.
    QString runningSince;  // running_since
    qint64 ranSecs = 0;    // ran_secs
    // How long its last checks waited for the repository's heavy-check
    // permit (CheckGate) before they started, in ms (checks_wait_ms).
    qint64 checksWaitMs = 0;
    // The limit it was stopped at ("3h") when its run timed out: a pause,
    // so Resume carries it on in the same conversation (cleared by a new run).
    QString timedOut;  // timed_out

    // On a fix item made before Fix with an agent (docs/queue.md, "Fix with an
    // agent"), to settle a conflict: the target branch's commit its worker
    // merges in, the one merge a worker is told to make.
    QString mergeTarget;  // merge_target
    // On one made then for a PR's failed checks: the PR head's commit they
    // failed on.
    QString prRepair;  // pr_repair
    // When you started a fix on its branch (docs/queue.md, "Fix with an agent"), at
    // the accepted commit: what's committed there since is yours to accept
    // with Update PR. Accepting it clears this, so a later commit there isn't
    // taken for the fix's; so does a retry.
    QString fixStarted;  // fix_started
    // The commit accepted before you first accepted a fix's commits on top of
    // it: nobody reviewed what's between it and accepted_commit. A retry
    // clears it.
    QString reviewedCommit;  // reviewed_commit

    QString body;          // the spec, verbatim
    QList<Field> fields;   // front matter as parsed, in file order
};

struct Stack {
    QString id;  // "s9qd2"
    QString title;
    QStringList items;  // in order
    // The branch whose Stack ready card you dismissed: the card stays away
    // until the stack's branch for a PR changes (a fix accepted later).
    QString dismissed;
    // pr_url, pr_branch, pr_pushed: the PR its Stack ready card's Open PR
    // opened, its head branch on origin, and the local branch whose commit
    // that head last got (as on a loose item).
    QString prUrl;
    QString prBranch;
    QString prPushed;
    QString publishedCommit;  // published_commit, published_at: as on a loose item
    QString publishedAt;
    QString lead;       // the stack's lead: its plan's lead, else the pane that added it
    QString leadConversation;  // lead_conversation: its agent conversation, as on each item
    QString leadWorkspace;     // lead_workspace: a sandboxed lead's workspace, likewise
    QString leadDiscussion;    // lead_discussion: the first lead's conversation, likewise
    QString body;       // text above the first phase in the stack file
    QList<Field> fields;
};

// Ids: "q" (items) or "s" (stacks) plus four characters from the task id
// alphabet, retried until `taken` says it's free.
QString newItemId(const std::function<bool(const QString&)>& taken, const std::function<int(int)>& random = {});
QString newStackId(const std::function<bool(const QString&)>& taken, const std::function<int(int)>& random = {});
bool isItemId(const QString& s);
bool isStackId(const QString& s);

// <repo>/.cortland/queue, its item files and stacks/<id>.md.
QString queueDir(const QString& repoRoot);
QString itemPath(const QString& queueDir, const QString& id);
QString stackPath(const QString& queueDir, const QString& id);

// An item file: front matter between "---" lines, then the spec verbatim. A
// file without front matter is all spec, and a draft. Fails on a bad state or
// after_mode, or front matter that never closes.
std::optional<Item> parseItem(const QString& text, const QString& id, QString* error = nullptr);
QString renderItem(const Item& item);

std::optional<Stack> parseStackFile(const QString& text, const QString& id, QString* error = nullptr);
QString renderStack(const Stack& stack);

// A `stack: true` plan: one item per "##" section (outside code fences),
// titled by its heading, each after the one before. The first phase is after
// whatever the plan's own `after` names. The plan's other fields (worker,
// after_mode, done_when, state, …) are every phase's defaults; a phase
// overrides worker, done_when, after_mode, paths, timeout, budget_usd,
// weakened_tests or sandbox with "key: value" lines right under its heading.
struct ParsedStack {
    Stack stack;
    QList<Item> items;
};
bool isStackPlan(const QString& text);
std::optional<ParsedStack> parseStackPlan(const QString& text, const std::function<bool(const QString&)>& taken,
                                          const std::function<int(int)>& random = {}, QString* error = nullptr);

// Moves the item along `event`, keeping its fields in step: ChecksPass/Fail
// record `checks` and count the automatic round, Retry clears what the last
// run left (branch, worktree, task, …), and Ask/Exit/Timeout/
// DependencyChanged record `reason` (Ask: the question). It also keeps the
// run's clock (runSeconds) at `now` (invalid: the current time): stopped
// when the item leaves running, going again when it comes back, and back
// at 0 for a new run (Start, SendBack, Resume, Retry).
bool apply(Item& item, Event event, QString* error = nullptr, const QString& reason = {}, const QDateTime& now = {});

// How long this run has been running at `now`: ran_secs plus the current
// stretch. An item from before the clock (no running_since, ran_secs 0)
// counts from `started`.
qint64 runSeconds(const Item& item, const QDateTime& now);
// A new run of an item that stays running (its gone worker resumed by
// itself): the clock back at 0 from `now`, and no longer timed out.
void restartRun(Item& item, const QDateTime& now);
// Takes a wait in line for heavy checks (`from` to `to`) out of a running
// item's clock: running_since moves later by the part of it inside the
// current stretch (time before that is out already). Whether it changed;
// never for an item in any other state.
bool skipCheckWait(Item& item, const QDateTime& from, const QDateTime& to);

// An item an agent's pane adds (docs/queue.md, "Adding items"): the person
// runs it, so nothing in its front matter may widen what runs. Its sandbox
// stays on with no extra mounts, its worker and reviewer are [queue]'s
// (not a command of the agent's), its review is suggest or send_back at
// most, and the fields Cortland sets as it runs are cleared. Returns the
// front matter keys it dropped or changed, for a note.
QStringList limitAgentItem(Item& item);

// Trust for privileged fields (docs/queue.md, "By hand"). An item file can
// come from a clone, a pull, a checked-out branch or a direct write, none of
// which is the person saying so. The fields that widen what runs beyond the
// defaults (what limitAgentItem drops): an unsandboxed run, extra sandbox
// mounts, a worker or reviewer command of the file's own, review accept
// (the agent accepts) or off (no agent review), and weakened_tests: allow. Their names, in the front
// matter's spelling, for the item's reason; empty: nothing to trust.
QStringList privilegedFields(const Item& item);
// A sha256 (hex) of those fields, normalized: what the person approved.
QString privilegedHash(const Item& item);

// What the person approved, per main checkout and item id: the hash of its
// privileged fields when they marked it ready, added it ready, allowed a path
// or retried it. One per item (a new approval replaces the old one), in
// $XDG_STATE_HOME/cortland/queue-trust.json (written atomically, 0600).
class TrustStore {
public:
    // Empty: defaultPath().
    explicit TrustStore(const QString& path = {});
    static QString defaultPath();
    QString path() const { return m_path; }
    bool isTrusted(const QString& root, const QString& id, const QString& hash) const;
    // The item's current privileged fields, approved. False, with `error`
    // saying why, when it couldn't be written.
    bool trust(const QString& root, const Item& item, QString* error = nullptr);

private:
    QJsonObject load() const;
    QString m_path;
};
// Whether the item may run as it is: true when it has no privileged fields,
// or the person approved them as they are now. Otherwise false, with `why`
// naming the fields that need approving.
bool privilegedTrusted(const TrustStore& store, const QString& root, const Item& item, QString* why = nullptr);

// Whether a repository's runner is on, and why it paused itself (a usage
// limit; empty: it didn't), kept across restarts in <queue folder>/runner.json.
struct RunnerState {
    bool on = false;
    QString paused;
};
QString runnerPath(const QString& dir);
// Off when there's no file, or it can't be read; never on while `paused`.
RunnerState loadRunner(const QString& dir);
// Writes only a change: the folder is watched, and each write refreshes the panels.
bool saveRunner(const QString& dir, const RunnerState& state, QString* error = nullptr);

// The repositories whose runner the person started, each with the cortlandd
// (its socket) that runs it: $XDG_STATE_HOME/cortland/queue-runners.json
// (written atomically, 0600). It's how a restarted cortlandd finds them, and
// what makes a runner.json count: one that came with a clone starts nothing,
// and neither does a second cortlandd on another socket.
class RunnerStore {
public:
    // Empty: defaultPath().
    explicit RunnerStore(const QString& path = {});
    static QString defaultPath();
    QStringList roots(const QString& daemon) const;
    bool isStarted(const QString& root, const QString& daemon) const;
    bool setStarted(const QString& root, const QString& daemon, bool on, QString* error = nullptr);

private:
    QString m_path;
};

// The repositories with open work, for each cortlandd (its socket):
// $XDG_STATE_HOME/cortland/queue-roots.json (written atomically, 0600), as
// {socket: {root: what git and GitHub last said of its accepted work}}
// (queueoverview.h's facts). It's how queue_overview knows them after a
// restart. Being in it starts nothing: that's RunnerStore's.
class RootStore {
public:
    // Empty: defaultPath().
    explicit RootStore(const QString& path = {});
    static QString defaultPath();
    // root → its facts. The first time this cortlandd asks, it starts with
    // the repositories whose runner it was running (`runners`).
    QHash<QString, QJsonObject> load(const QString& daemon, const RunnerStore& runners) const;
    // Both write only a change.
    bool keep(const QString& root, const QString& daemon, const QJsonObject& facts, QString* error = nullptr);
    bool forget(const QString& root, const QString& daemon, QString* error = nullptr);

private:
    bool save(const QString& daemon, const QJsonObject& before, const QJsonObject& mine, QString* error);
    QString m_path;
};

// The repositories folded on the queue's full-width page (docs/queue.md, "Every
// repository on one page"), by root: $XDG_STATE_HOME/cortland/queue-folded.json
// (written atomically, 0600), beside the window's session. One that isn't in
// it is open.
class FoldStore {
public:
    // Empty: defaultPath().
    explicit FoldStore(const QString& path = {});
    static QString defaultPath();
    QStringList folded() const;
    // Folds or opens these, and leaves the others as the file has them.
    bool set(const QStringList& roots, bool on, QString* error = nullptr);

private:
    QString m_path;
};

// Ready rule: an item can be marked ready only from draft, and in a repo with
// no checks only if its done_when is a sentence (not "verify").
bool canMarkReady(const Item& item, bool repoHasChecks, QString* why = nullptr);

// Move to draft (docs/queue.md, "Move to draft"): a ready item that has never
// started (no task, worker, branch, worktree, start or report of this run)
// may go back to draft, a hold you lift with Mark ready. Empty when it may;
// otherwise why not. What only cortlandd knows (the runner starting it, a
// live task) it checks on top of this, at the moment it acts.
QString unreadyBlocker(const Item& item);

using Lookup = std::function<const Item*(const QString& id)>;
using IsMerged = std::function<bool(const QString& branch)>;

// Whether a done dependency's accepted commit is in the default branch, and
// if not (or it can't be told), why: a clause naming the dependency. What an
// after_mode: merged item waits on; landing() decides it.
struct Landing {
    bool landed = false;
    QString why;
};
using Landed = std::function<Landing(const Item& dependency)>;
// The commit a branch is at now; empty when there's no such branch.
using Tip = std::function<QString(const QString& branch)>;

// Dependency rule: accept mode needs every item it's after done; checks mode
// needs each done or in review with passing checks; merged mode needs each
// done and `landed` (without `landed`, nothing has: it fails closed). `why`
// names first what never clears by itself: every dependency that's missing
// or dropped, then a cycle. Then what it waits for: the first one, or in
// merged mode each one.
bool depsMet(const Item& item, const Lookup& lookup, QString* why = nullptr, const Landed& landed = {});
// The cycle `item` waits on, as "qa → qb → qa", through the `after` of items
// not started yet (draft, ready, stale); it may be one further up that `item` isn't in. Empty: none.
QStringList dependencyCycle(const Item& item, const Lookup& lookup);

// Base rule: every dependency merged → the default branch; one unmerged → its
// branch; two or more → wait, with "merge qA or qB first". In merged mode it
// is always the default branch: depsMet has proved what's in it.
struct Base {
    enum Kind { Default, Dependency, Wait } kind = Default;
    QString branch;  // what to start from (empty when waiting)
    QString commit;  // the commit of `branch` it was decided on, which the worker starts from (cortlandd pins it)
    QString waitReason;
};
Base decideBase(const Item& item, const Lookup& lookup, const IsMerged& isMerged, const QString& defaultBranch);

// A ready item could start now (slots aside): its dependencies are met and
// its base is decided. Else `why` says what it waits for. With `tip` the base
// is pinned to its branch's commit, and a done dependency it would build on
// must still be at its accepted commit: commits added or rewritten since were
// never accepted, and Open PR refuses them for the same reason.
bool canStart(const Item& item, const Lookup& lookup, const IsMerged& isMerged, const QString& defaultBranch,
              const Landed& landed, const Tip& tip, Base* base = nullptr, QString* why = nullptr);

// Whether a dependency is still the one an item was picked on: the same run
// and report, on the same base, accepted at the same commit (or accepted
// since, when the item didn't wait for that).
bool sameRevision(const Item& picked, const Item& now);

// A ready item in merged mode with something to wait on: what it waits for
// (a merge, a pull) happens outside Cortland.
bool waitsForMerge(const Item& item);

// States that hold one of the runner's slots: the worker is at work.
bool holdsSlot(State s);
// Started on its branch, so a changed dependency leaves it stale.
bool started(State s);

// Items in panel order: by `order` (unordered last), then `created`, then id.
QList<const Item*> panelOrder(const QList<Item>& items);

// Pick-next: the first ready item in panel order whose dependencies are met
// and whose base can be decided, if fewer than `maxRunning` hold a slot.
// `waiting` says why each ready item that was passed over waits. `landed` is
// depsMet's, for the items in merged mode.
struct Pick {
    QString id;  // empty: nothing to start
    Base base;
    QHash<QString, QString> waiting;
    QString full;  // every slot is taken: that, said once for all of `waiting`
};
//
// A checking item whose checks wait for the repository's heavy-check permit
// (CheckGate; its id in `waitingChecks`) holds no slot: its worker has
// nothing to do until they run, and the next item's worker can get on
// meanwhile. Once its checks start it holds one again.
Pick pickNext(const QList<Item>& items, int maxRunning, const IsMerged& isMerged, const QString& defaultBranch,
              const QSet<QString>& waitingChecks = {}, const Landed& landed = {}, const Tip& tip = {});
// The items holding a slot, as pickNext counts them.
int slotsHeld(const QList<Item>& items, const QSet<QString>& waitingChecks = {});
// Pick-next's rule for every ready item, slots aside: why each one that
// couldn't start now waits (dependencies not met, or no base yet). A ready
// item not in it would start if the runner were on with a free slot: what a
// paused runner holds back.
QHash<QString, QString> readyButWaiting(const QList<Item>& items, const IsMerged& isMerged,
                                        const QString& defaultBranch, const Landed& landed = {}, const Tip& tip = {});

// Stale rule: the ids of items after `depId` that have started, which a
// retry or drop of `depId` leaves stale.
QStringList staleAfter(const QList<Item>& items, const QString& depId);

// Fix items: `fix` becomes a fix of `owner` (fix_of; owner's fixes gets it)
// and a draft. With a stack it joins the stack's end, after its last item that
// isn't dropped; with none, after the newest fix that isn't dropped in the
// owner's chain (looseFixes), or after the owner when it's the first, so it
// builds on the newest work. `items` is the queue as it is; without it nothing
// is known to be dropped or to fix the owner already.
void addFix(Item& owner, Item& fix, Stack* stack, const QList<Item>& items = {});

// A loose fix marked ready: it runs after the newest fix in the chain that's
// ready, started or done, past drafts (they may never run) and dropped ones,
// so it starts from the latest accepted fix. A draft passed over goes after
// this one when it's marked ready in turn. `items` is the queue, with or
// without `fix` in it. True when its `after` changed.
bool chainLooseFix(Item& fix, const QList<Item>& items);

// A fix marked ready moves up its stack to run as soon as it can: in front of
// the first item after the phase it fixes that hasn't started (done, dropped,
// started items and fixes already in line are passed over). It takes that
// item's place in the chain (its `after`), and the item then runs after the
// fix. It never goes ahead of a fix that's done or started, whose branch is
// the newest work. Nothing moves when everything after the phase has started,
// or the fix is already there; its `after` is still put right when it names a
// dropped item or work older than such a fix. `before` names the item it now runs in front of,
// and `changed` the items whose `after` changed (the fix's among them).
struct FixPlace {
    QString before;
    QStringList changed;
};
FixPlace placeFix(Stack& stack, QList<Item>& items, const QString& fixId);

// Files: O_EXCL create and atomic save (taskboard's), with no .gitignore:
// the queue folder is meant to be committable.
bool createItem(const QString& queueDir, const Item& item, QString* error = nullptr);
bool saveItem(const QString& queueDir, const Item& item, QString* error = nullptr);
bool createStack(const QString& queueDir, const Stack& stack, QString* error = nullptr);
bool saveStack(const QString& queueDir, const Stack& stack, QString* error = nullptr);
// Every <id>.md in the folder that parses; the others go to `errors` as
// "file: why".
QList<Item> loadItems(const QString& queueDir, QStringList* errors = nullptr);
std::optional<Item> loadItem(const QString& queueDir, const QString& id, QString* error = nullptr);
std::optional<Stack> loadStack(const QString& queueDir, const QString& id, QString* error = nullptr);

// ---- The runner's helpers (phase 2) ----

// The worker's report, kept beside the item (reports/<id>.md) so the brief of
// an item built on it can carry it: the item file's body never changes.
QString reportPath(const QString& queueDir, const QString& id);
// The item's evidence folder (reports/<id>, beside its report): screenshots,
// recordings and other files its worker saves to show the work. Its worker's
// sandbox may write it, its reviewer's read it; a retry keeps what's there.
QString evidenceDir(const QString& queueDir, const QString& id);
// What an evidence file is, by its extension: "image" (png, jpg, jpeg, gif,
// webp), "video", "text", or "file".
QString evidenceKind(const QString& name);
// The files in an item's evidence folder, its subfolders too, by name, at
// most `max`: {path, name (relative to the folder), kind, size}. Regular
// files only: a link (to anything) isn't listed.
QJsonArray evidence(const QString& queueDir, const QString& id, int max = 200);
// An evidence file the system's own video player may open (a sandboxed agent
// wrote it, and xdg-open goes by its content, not its name): checked when you
// open it, not when it was listed. Its canonical path when it's a regular
// file (not a link) inside the item's evidence folder (itself not a link)
// whose content is a video; else empty, and `why` says why not.
QString evidenceVideo(const QString& queueDir, const QString& id, const QString& path, QString* why = nullptr);
// The type an evidence file is given to a remote client as: image/png,
// image/jpeg, image/gif or image/webp for a picture, text/plain for any text
// (SVG and HTML too: never a type a browser would run), else empty: not given.
QString evidenceMime(const QString& name);
// The bytes of the evidence file `name` (relative to the item's folder), at
// most kMaxEvidenceBytes. What's there may change after it was listed, so
// each step is opened from the one before, following no link, and what was
// opened must be a regular file inside the folder; else nothing, and `why`.
constexpr qint64 kMaxEvidenceBytes = 8 * 1024 * 1024;
std::optional<QByteArray> readEvidence(const QString& queueDir, const QString& id, const QString& name, QString* why = nullptr);

// The short list a worker's report or a reviewer's verdict can carry (--claims;
// docs/queue.md, "What they ran"), as sent:
//   {"claims": [{"what", "result", "file"?}], "not_shown": ["…"]}
// `kept`: what's right in it, in the same form ({} for nothing), `file` by its
// name in the item's evidence folder, where it's a regular file now
// (readEvidence's checks). `problems`: what was left out, and why. The report
// or verdict stands whatever they are.
constexpr int kMaxClaims = 5;
constexpr int kMaxGaps = 3;
constexpr int kMaxClaimChars = 120;  // a claim's what and result together, or a gap
struct Claims {
    QJsonObject kept;
    QStringList problems;
};
Claims parseClaims(const QString& queueDir, const QString& id, const QString& json);
// What the reply to a report or verdict with a list says of it: `claims` (how
// many lines were kept) and, when some weren't, `claims_note`.
void noteClaims(QJsonObject& reply, const Claims& claims);

// "Sort results by updated_at!" → "sort-results-by-updated-at", at most 40
// characters, "item" when nothing is left.
QString slug(const QString& title);
// The branch a run works on: queue/<id>-<slug>, with "-2", "-3", … when
// `taken` says an earlier run's branch is still there.
QString branchFor(const Item& item, const std::function<bool(const QString&)>& taken = {});

// The worker command as argv (shell-style quoting), the item's or else
// `fallback`; empty when both are.
QStringList workerArgv(const Item& item, const QString& fallback);

// "Plan work with an agent" (the queue panel): the brief a new agent pane
// starts with, and its argv: `worker` (the default worker command, "claude"
// when empty) with the brief as its first prompt.
QString planBrief();
QStringList planAgentArgv(const QString& worker);
// An agent you work with, from the queue: `worker`'s command ([queue] worker;
// claude when unset) with the brief as its first prompt.
QStringList agentArgv(const QString& worker, const QString& brief);

// The task a run becomes: its request (what the worker reads verbatim: the
// spec, then a handoff note per dependency with its report), and the
// worker's part and done-when.
struct Handoff {
    QString id;
    QString title;
    QString branch;
    QString file;    // the item file, for reference
    QString report;  // the worker's report, or empty
};
QString taskRequest(const Item& item, const QList<Handoff>& deps);
// `evidence` is the item's evidence folder, named in the brief (omitted when
// empty).
QString workerPart(const Item& item, const QString& evidence = {});
QString workerDoneWhen(const Item& item);

// The failure sent back to the worker on its automatic round.
QString failureMessage(const QString& checksDetail, const QString& outputTail);

// What the checks' results (cortland-ctl verify's `checks`) say, split by
// whose they are: `failed` (failed or timed out running) the worker's to
// fix, `waited` (gave up waiting for a lock: a busy checkout) not; `tail`
// the failed ones' output. Each entry is a line of checks_detail.
struct ChecksOutcome {
    QStringList failed;
    QStringList waited;
    // Failed, but the one failing test passed when replayed alone (verify's
    // `intermittent`): a suspected intermittent failure. Never a pass, and
    // not the worker's to fix: the review's and yours to see.
    QStringList intermittent;
    QString tail;  // of `failed` only: what the worker is shown
    // Nothing for the worker, though they didn't pass: the item is yours.
    bool onlyWaited() const { return failed.isEmpty() && !waited.isEmpty() && intermittent.isEmpty(); }
    bool nothingToFix() const { return failed.isEmpty() && (!waited.isEmpty() || !intermittent.isEmpty()); }
};
ChecksOutcome checksOutcome(const QJsonArray& checks);

// ---- Check attempts: every run of an item's checks, kept ----
//
// Each time an item's checks end (passed, failed, couldn't run, or stale),
// one line of JSON is added to reports/<id>.attempts.jsonl, beside its
// report and outside its evidence folder (which its worker's sandbox can
// write). Nothing rewrites an attempt; a retry, a restart or a refresh adds
// to them. They carry what the result is for (verify's evidence: the commit
// and working tree, the commands' and environment's fingerprints, never an
// environment value), the pinned base commit, and each check's command,
// exit kind, failing tests, replay and output, bounded (kAttemptOutputBytes)
// and already masked for secrets by verify.
constexpr int kMaxAttempts = 200;
constexpr int kAttemptOutputBytes = 16 * 1024;
QString attemptsPath(const QString& queueDir, const QString& id);
// One attempt from the checks' answer (verify_run's {ok, error, result});
// `outcome` is how the runner took it: "pass", "fail", "intermittent",
// "waited", "stale", "couldnt_run", "none".
QJsonObject checkAttempt(const Item& item, const QJsonObject& response, qint64 waitedMs, const QString& outcome);
// Adds it as the next attempt (its "n"). Past kMaxAttempts, the oldest go,
// the first one always kept. False, with `error`, when it couldn't be written.
bool appendAttempt(const QString& queueDir, const QString& id, QJsonObject attempt, QString* error = nullptr);
// Every attempt kept, oldest first; lines that don't parse are skipped.
QList<QJsonObject> loadAttempts(const QString& queueDir, const QString& id);
// The last attempt kept ({} for none), and how many there are, read without
// parsing every line (queue_list's checks_explain).
QJsonObject lastAttempt(const QString& queueDir, const QString& id, int* count = nullptr);

// Updates of an item onto its base branch (queue_update_base), each kept as
// a line of reports/<id>.base-updates.jsonl: {at, by, branch, from, onto,
// head_before, head_after?, outcome ("updated" | "conflict"), why?,
// files?}; a refusal changes nothing and isn't kept. Never rewritten.
QString baseUpdatesPath(const QString& queueDir, const QString& id);
bool appendBaseUpdate(const QString& queueDir, const QString& id, const QJsonObject& entry, QString* error = nullptr);
QJsonArray loadBaseUpdates(const QString& queueDir, const QString& id);
// ---- Comparing failures with the pinned base (docs/queue.md, "The base") ----
//
// Checks that fail in a way the worker could fix are run again on the item's
// pinned base commit (Item::baseCommit, never where its base branch is now),
// in a disposable detached worktree, with the same commands, environment,
// sandbox and heavy-check permit. Each failing test (or check, when its tests
// can't be read) then gets a class:
//   regression    fails here, and the base ran it and it passed there
//   baseline      fails on the base too
//   intermittent  failed in the run and passed alone (verify's replay)
//   environment   never finished: gave up waiting for a lock, or was stopped
//   unknown       nothing to compare it with (why says what was missing)
// Only regressions go to the worker in an automatic round; everything else
// is kept for the review and you.
struct FailureVerdict {
    QString check;  // the check's name
    QString test;   // the failing test; empty: the check as a whole
    QString kind;   // regression, baseline, intermittent, environment, unknown
    QString why;
    QString label() const { return test.isEmpty() ? check : check + QStringLiteral(": ") + test; }
};
struct BaseComparison {
    // "compared" (the base ran now), "reused" (a stored base result for the
    // same inputs), "unknown" (it couldn't be compared: `why`).
    QString state;
    QString commit;  // the pinned base commit
    QString why;
    QList<FailureVerdict> failures;
    QJsonObject base;  // the base's result as kept (evidence, checks), when it ran or was reused
    QStringList labels(const QString& kind) const;
    bool hasRegression() const { return !labels(QStringLiteral("regression")).isEmpty(); }
    // "1 new, 2 fail on the base too, 1 unknown (why)": for the item's reason.
    QString summary() const;
    QJsonObject toJson() const;
};
// How many of the checks, in order, the base must run: through the last one
// that failed in a way the worker could fix (failed or timed out, not a
// suspected intermittent failure). 0: none did, and nothing is compared.
int baselineThrough(const QJsonArray& checks);
// Why the item's own result can't be compared with any base: no pinned base
// commit, or its checks ran with uncommitted changes in its worktree (dirty
// inputs: not the commit). Empty when it can.
QString baselineRefusal(const Item& it, const QJsonObject& evidence);
// Why the base's answer (verify_baseline's {ok, error, result}) can't stand
// for `baseCommit` with the item's inputs: it couldn't run, its checkout
// wasn't that commit or wasn't clean or changed while it ran, its commands
// or environment differ from the item's (`itemEvidence`), or it stopped
// before `through` checks. Empty when it can.
QString baselineIncomparable(const QJsonObject& itemEvidence, const QJsonObject& baseResponse,
                             const QString& baseCommit, int through);
// Each failing test of the item's checks, classed against the base's checks
// (`baseResult`, verify_baseline's result). `unknownWhy` set: nothing was
// compared, and every failure the base could have explained is unknown.
BaseComparison compareWithBase(const QJsonArray& itemChecks, const QJsonObject& baseResult, const QString& baseCommit,
                               const QString& unknownWhy = {});
// What the worker is told: each regression, and its checks' output, only the
// lines of the regressions' tests where a check also failed otherwise.
QString regressionDetail(const BaseComparison& c);
QString regressionTail(const QJsonArray& itemChecks, const BaseComparison& c);
// Base results kept for reuse, by what they depend on: the commit, the
// checks' commands and limits (verify's config fingerprint), the environment
// fingerprint and whether they ran sandboxed. Kept only when comparable.
QString baselineKey(const QString& baseCommit, const QString& config, const QString& environment, bool sandboxed);
QString baselineCachePath(const QString& queueDir, const QString& key);
// The kept result for `key` that ran at least `through` checks.
std::optional<QJsonObject> loadBaseline(const QString& queueDir, const QString& key, int through);
bool saveBaseline(const QString& queueDir, const QString& key, int through, const QJsonObject& result,
                  QString* error = nullptr);
// Where the disposable base worktrees go (<queue>/baseline-runs/), each
// removed when its comparison ends, and all of them when cortlandd starts.
QString baselineRunsDir(const QString& queueDir);

// What a report with uncommitted changes gets back instead of its checks.
QString uncommittedMessage(const QStringList& files);
// The uncommitted files in a line (the first few, then how many more).
QString uncommittedList(const QStringList& files);

// An item as queue_list / queue_show return it. `body` adds the spec.
QJsonObject toJson(const Item& item, bool body = false);

// ---- The reviewer (docs/queue.md, "The reviewer") ----

// How far the reviewer's verdict goes on its own: suggest (it's drafted for
// you), send_back (feedback goes back to the worker by itself, up to
// max_review_rounds), accept (also accepts; never merges), or off (no agent
// review).
enum class ReviewMode { Suggest, SendBack, Accept, Off };
std::optional<ReviewMode> reviewModeFromName(const QString& name);
QString reviewModeName(ReviewMode m);
// The item's review:, else `configured` ([queue] review), else suggest.
ReviewMode reviewModeOf(const Item& item, const QString& configured);

enum class Verdict { Accept, FollowUps, SendBack, NeedsYou };
// "accept", "follow_ups", "send_back", "needs_you" (dashes for underscores too).
std::optional<Verdict> verdictFromName(const QString& name);
QString verdictName(Verdict v);
// As the cards say it: "approved", "approved with follow-ups", "send it back",
// "needs you" (the reviewer's call, kept apart from "accepted", which only
// an accept is); empty for an unknown name.
QString verdictLabel(const QString& verdictName);

// What the runner does with a verdict: leave it for you (drafted, with the
// feedback in Send back), send the feedback back to the worker, or accept.
enum class ReviewAction { ForYou, SendBack, Accept };
struct ReviewDecision {
    ReviewAction action = ReviewAction::ForYou;
    QString why;  // for you: why it's yours
};
// `round` is the review that gave the verdict (1 for the first); a send back
// goes by itself only while round <= maxRounds. needs_you is always yours.
ReviewDecision decideReview(Verdict verdict, ReviewMode mode, int round, int maxRounds);
// Whether that verdict, not acted on by itself, may go to the item's lead
// first (docs/queue.md, "A verdict for the lead"): a send back past the
// automatic rounds, in a mode that lets an agent send back, while the lead has
// sent back fewer than maxRounds times (`leadSendBacks`). Whether the lead can
// be reached is routeToLead's.
bool verdictForLead(Verdict verdict, ReviewMode mode, int round, int maxRounds, int leadSendBacks);
// The lead's own send backs in an item's review history (queue_show's reviews).
int leadSendBacks(const QJsonArray& reviews);
// Its latest one's text; empty without one.
QString lastLeadNote(const QJsonArray& reviews);

// The agent review is running: in review, no verdict yet, and its reviewer
// started or starting (review_pending, from the moment checks pass). It isn't
// yours until the verdict lands: off Needs you, and Accept / Send back are
// refused until then (or until you stop the reviewer: queue_decide).
bool reviewing(const Item& item);
// Its reviewer is at work: reviewing, and spawned (review_started), so a
// verdict can come.
bool reviewerStarted(const Item& item);

// Whether a CLI is installed ("agy", "codex", "claude"); the caller looks, so
// this stays pure.
using Installed = std::function<bool(const QString& program)>;
// The reviewer's command: the item's review_by, else `configured` ([queue]
// reviewer), else defaultReviewer of the worker's command. As argv.
QStringList reviewerArgv(const Item& item, const QString& configured, const QString& workerCommand,
                         const Installed& installed = {});
// Why an item's agents can't run sandboxed: one of `commands` (its worker's and
// reviewer's, as argv) runs Grok, whose login Cortland's sandbox doesn't carry
// yet. Empty when they can, or when it isn't `sandboxed`. `drafting`: for the
// agent that drafts an answer, which the item's sandbox setting doesn't change.
// The whole rule is here: once the sandbox supports Grok, this and its callers go.
QString sandboxAgentError(bool sandboxed, const QList<QStringList>& commands, bool drafting = false);
// A reviewer at least as capable as the worker, from another family when one
// is installed; never a smaller model of the worker's family. A Claude worker
// (any model, or bare claude) gets Neon via agy ("agy --model
// gemini-4-neon-medium -i"), else Codex's top model ("codex"), else "claude
// --model opus"; a Codex or agy/Gemini worker gets "claude --model opus" when
// claude is installed, else the other family that is (Codex worker: Neon via
// agy; agy/Gemini worker: codex), else "claude --model opus". Any other worker
// (Grok, a script) is treated as a Claude one. Never Grok.
// `installed` empty: nothing is known to be, so Opus.
QString defaultReviewer(const QString& workerCommand, const Installed& installed = {});
// The reviewer's model as the sign-off names it: shortWorker of its command
// ("opus", "gemini-4-neon-medium", "codex").
QString reviewerModel(const QStringList& argv);

// The reviewer's part and done-when (its brief): read the diff against the
// spec and the code, not the worker's report; the checks' result; the
// verdicts and how to give one; follow-ups as fix items. `checks` is the
// checks' result in a line.
QString reviewerPart(const Item& item, const QString& checks, const QString& evidence = {});

// Weakened tests (docs/queue.md). One found, for a list: "test skipped in
// a.test.ts:3 (web/a.test.ts:3)".
QString weakenedLabel(const QString& message, const QString& path, int line);
// Keeps a scan of `commit` on the item.
void recordWeakened(Item& item, const QString& commit, const QStringList& found, const QString& note);
// What the scan found, or why it couldn't look, as the panel, the brief and
// the person's notice say it; empty: nothing to say.
QString weakenedText(const Item& item);
bool allowsWeakenedTests(const Item& item);
// Why an agent's accept of `commit` is the person's instead: weakened tests,
// or no finished scan of that commit. Empty: nothing holds it. Doesn't look
// at weakened_tests: allow, which counts only as the person approved it.
QString weakenedHold(const Item& item, const QString& commit);
QString reviewerDoneWhen(const Item& item);
// Whether the reviewer changed what it reviews: the branch's commit or the
// worktree's state differ from when the review started. Empty when nothing
// changed (or nothing was recorded); else the reason, "the reviewer changed
// the worktree (2 new commits; modified: a.txt, b.txt)". `newCommits` and
// `files` say what changed, for the summary.
QString reviewerChange(const QString& headBefore, const QString& headNow, const QString& treeBefore,
                       const QString& treeNow, int newCommits, const QStringList& files);
// The file a worktree on another checkout than its branch counts as.
inline constexpr char kOtherCheckout[] = "(HEAD)";
// Why a verdict is held, as verdict_held keeps it: `files`, what reviewerChange
// was given, when it said the reviewer changed something; else the item's scan,
// when weakenedHold holds it.
QString heldBecause(const Item& item, bool changed, const QStringList& files);
// The fix items the reviewer added in this review: `item`'s fixes created
// since its review started (`created` of each looked up).
QStringList followupsOf(const Item& item, const Lookup& lookup);

// ---- Stack ready (docs/queue.md, "Stack ready") ----

// A stack's review as a whole, once every phase and every fix is accepted:
// the branch for one PR (the newest accepted item's, which holds every phase
// before it), what it goes onto, and its fix items. Every fix not dropped
// holds it back, a draft nobody marked ready included: with every phase
// accepted and a fix still open the stack is `held`, never ready. A held
// stack still has its branch, commits and PR filled in, to show its
// progress; nothing may be published from it.
struct StackReady {
    bool ready = false;      // every phase and every fix (not dropped) done, with a branch
    bool held = false;       // every phase done, with a branch, but a fix still open
    QStringList pendingDrafts;  // open fixes that are drafts: yours to mark ready or drop
    QString branch;          // the newest done item's branch, in the stack's order
    QString base;            // what its first phase started from (else the default branch)
    QStringList phases;      // its phases (not fixes, not dropped), in order
    QStringList fixes;       // its fix items (not dropped), in order
    QStringList openFixes;   // those not done: not on `branch` yet
    bool dismissed = false;  // you dismissed the card for this branch
    QString prUrl;           // the PR Open PR opened for it, if any
    // The commit a PR gets: the accepted_commit of `commitOf` (the item
    // whose branch `branch` is); empty when that item has none recorded.
    QString commit;
    QString commitOf;
    // Each done phase's and fix's accepted commit, by id (those recorded).
    QHash<QString, QString> accepted;
    QString publishedCommit;  // the commit origin's PR head was confirmed to have
    // That PR has `commit` (published_commit is it); for a record and card
    // from before commits were kept, its pushed branch is `branch`.
    bool prCurrent = false;
};
// The stack's items are those it lists, then any other item naming it; a fix
// item is one whose fix_of is in the stack. Items in no stack never count.
StackReady stackReady(const Stack& stack, const QList<Item>& items, const QString& defaultBranch);
// A loose item's fixes, a fix of a fix included, not dropped, in no stack,
// and none under a dropped fix; in panel order, except that none comes before
// what it builds on (fix_of, after:). The Ready for PR card, its actions and
// the loose integration view all go by this chain.
QList<const Item*> looseFixes(const Item& item, const QList<Item>& items);
// A loose item's own Ready for PR card (no stack): ready once it's accepted
// with a branch and every fix in its chain (looseFixes) is accepted too, as a
// stack of one; held while one is open, a draft included. Its branch is the newest done one of it
// and its fixes; dismissed by its pr_dismissed (and pr_dismissed_commit).
// Not ready for an item in a stack or a fix.
StackReady looseReady(const Item& item, const QList<Item>& items, const QString& defaultBranch);
// The loose item whose card a fix (at any depth) belongs to: the item itself
// for a loose item; empty for one in a stack, or a fix outside any chain.
QString looseRootOf(const Item& item, const QList<Item>& items);
// ---- Open PR's base (docs/queue.md, "Where Open PR aims") ----

// The queue item whose branch a ready card's base is: a card built on
// another item's work (after: […]) goes onto that work's branch, which only
// reaches origin once its own PR is opened.
struct BaseOwner {
    QString id;        // that item (empty: the base is no queue item's branch)
    QString title;     // its stack's title, else its own (a fix: what it fixes)
    QString prBranch;  // the branch its stack's (or its own) Open PR pushed, if any
    QString reviewedCommit;  // what was accepted before a fix's commits went on top, if any did
};
using StackLookup = std::function<std::optional<Stack>(const QString& id)>;
BaseOwner baseOwner(const QString& base, const QList<Item>& items, const StackLookup& stack);
// What git (and origin) say about that base: whether origin has it, and the
// owner's PR branch; whether it's in the default branch (an ancestor), or
// its work is there by other means (rebased or cherry-picked).
struct BaseFacts {
    bool onOrigin = false;
    bool prBranchOnOrigin = false;
    bool inDefault = false;
    bool merged = false;  // inDefault, or every commit of it has its copy there
    bool onBranch = true; // the card's branch still holds the base's commits
};
// Where the PR goes. The default branch always counts. A base merged into
// it: the default branch, with `rebase` when the base's commits aren't its
// ancestors and the card's branch still holds them (they'd show up again). A base on origin: it; else the owner's
// pushed PR branch. Else it waits (`onto` empty): never the default branch
// in its place, which would duplicate the owner's PR.
struct PrOnto {
    QString onto;    // the PR's base; empty while it waits
    QString waits;   // "Waits for <title> to have a PR: this builds on it"
    QString note;    // why it goes onto the default branch, when it's merged
    bool rebase = false;
};
PrOnto prOnto(const QString& base, const QString& defaultBranch, const BaseOwner& owner, const BaseFacts& facts);
// gh's failure, shortened to its first meaningful line: no "Creating pull
// request for …" or warnings, no "pull request create failed: GraphQL: "
// prefix, and of a GraphQL list the first error that isn't a "sha can't be
// blank" consequence.
QString ghFailure(const QString& output);

// queue_list's stacks[].ready (stacks[].held for a held stack, `held`
// true): {branch, base, dismissed, open_fixes, held,
// phases: [{id, title, label ("1 · title"), branch, verdict, verdict_label,
// verdict_text, accepted_by, finished, exceptions (queueverification.h)}],
// exceptions: [those every phase has, said once], fixes: [{id, title, state, fix_of,
// from_review, open, and on a held stack's pending draft: pending, reason}], uncommitted: [{id, label ("Phase 2 · title" or
// "Fix · title")}]}: uncommitted lists each phase and fix whose worktree was
// left on accept with changes never committed, so not on `branch`. With a
// PR opened from the card: pr_url, pr_number, pr_current (it has `branch`).
// cortlandd adds what git and the folder know. `reviewMode`: the repository's
// (reviewModeName), empty when it isn't known.
QJsonObject stackReadyJson(const StackReady& ready, const QList<Item>& items, const QString& reviewMode = {});
// A GitHub PR URL's number (…/pull/12 → 12), else 0.
int prNumber(const QString& url);
// GitHub's page for opening a PR of `branch` onto `base`:
// <repoUrl>/compare/<base>...<branch>?expand=1, each part URL-encoded but
// its slashes. Empty unless repoUrl is an https URL.
QString compareUrl(const QString& repoUrl, const QString& base, const QString& branch);
// The Stack ready card's PR (queue_stack_pr creates it): its title is the
// stack's; its body lists each phase with the agent review's verdict, who
// accepted it and the sign-off, then the fix items with their state.
QString stackPrTitle(const Stack& stack);
QString stackPrBody(const Stack& stack, const StackReady& ready, const QList<Item>& items);

// ---- Integration (docs/queue.md, "Integration") ----
//
// One read-only view of where a stack's (or a loose item's) accepted work
// stands against origin and its PR, the same in queue_list and queue_show:
// what was accepted, what Cortland published, which PR and what it goes
// onto, what origin and GitHub said and how long ago, what isn't on the PR
// or merged yet, and one next action. Nothing here changes git or publishes.

// A stack, or a loose item and its fix items: what a PR would hold.
struct IntegrationUnit {
    QString id;  // the stack's id, else the loose item's
    bool loose = false;
    QString title;
    QStringList phases;  // its phases (a loose unit: the item), not dropped, in order
    QStringList fixes;   // its fix items, not dropped, in order
    QStringList order;   // both, in the stack's order (the newest accepted is the last done)
    QString base;        // what its first phase started from (else the default branch)
    QString prUrl;       // the recorded PR: pr_url, pr_branch,
    QString prBranch;
    QString publishedCommit;  // and what origin was confirmed to have (published_commit/_at)
    QString publishedAt;
};
std::optional<IntegrationUnit> stackUnit(const Stack& stack, const QList<Item>& items, const QString& defaultBranch);
// A loose item (no stack, not a fix) and its fixes; nullopt for any other.
std::optional<IntegrationUnit> looseUnit(const Item& item, const QList<Item>& items, const QString& defaultBranch);
// The unit an item belongs to: its stack, else the loose item it (or the fix
// it's a fix of, and so on) fixes; empty when there's none.
QString unitIdOf(const Item& item, const QList<Item>& items);

// What a lookup off the event loop found, and when (ms since the epoch).
struct RemoteLook {
    bool asked = false;  // a lookup has finished
    bool ok = false;     // and was answered
    QString error;       // else why not
    qint64 at = 0;
    qint64 okAt = 0;     // when it was last answered, kept while it isn't
};
// origin's branches (git ls-remote --heads origin): branch → commit.
struct RemoteHeads : RemoteLook {
    QHash<QString, QString> heads;
};
// The recorded PR as GitHub has it (gh pr view <url>).
struct RemotePr : RemoteLook {
    QString url;
    int number = 0;
    QString state;        // OPEN | CLOSED | MERGED
    QString headRefName;
    QString headRefOid;   // the head's commit (at merge, for a merged PR)
    QString baseRefName;
    QString mergeCommit;  // the commit on its base that merged it (squash, rebase or merge)
    bool crossRepository = false;
    // GitHub's checks on that head: none | pending | pass | fail (empty: it
    // didn't say), and each, those that failed first: [{name, state (pending |
    // pass | skipped | fail), summary, url?, stopped?, runner?, rerun_error?}];
    // those GitHub stopped (queuererun.h) after the ones that ran and failed.
    QString checks;
    QJsonArray checkList;
    QString mergeable;   // MERGEABLE | CONFLICTING | UNKNOWN
    QString mergeState;  // mergeStateStatus: CLEAN, BLOCKED, BEHIND, …
    // What came of Update branch at this head (queuererun.h): asked for and
    // not there yet, or why GitHub refused.
    bool updating = false;
    QString updateError;
    // For watching it (docs/queue.md, "While a PR is open"): since when it has
    // had that head, lookups failed in a row, and when the next one is due.
    qint64 headSince = 0;
    int failures = 0;
    qint64 dueAt = 0;
    bool open() const { return ok && state == QLatin1String("OPEN"); }
};
// gh's statusCheckRollup as RemotePr's checkList, a check that ran again only
// as it last did, and what they come to (`state`).
QJsonArray prChecksFrom(const QJsonArray& rollup, QString* state);
// How long after an answer an open PR is asked about again: under a minute
// while a check is pending (or `young`: GitHub hasn't caught up with its head
// yet), about 5 minutes otherwise, and after failures longer each time, up to
// half an hour. `jitter` (0 to 1) spreads it.
qint64 prRefreshMs(const RemotePr& pr, bool young, double jitter);
// gh pr view's --json answer; not ok when it isn't a pull request.
RemotePr remotePrFromJson(const QByteArray& json, qint64 at);
// git ls-remote --heads's output.
RemoteHeads remoteHeadsFrom(const QString& lsRemote, qint64 at);

// Evidence older than this is stale: shown, never trusted for a status.
constexpr qint64 kIntegrationFreshMs = 2 * 60 * 1000;
// Except for a unit with a PR: cortlandd asks about that itself, every 5
// minutes or so (prRefreshMs), and what it said holds until the next answer.
constexpr qint64 kPrFreshMs = 390 * 1000;

struct IntegrationFacts {
    QString defaultBranch;
    PrOnto onto;          // where Open PR aims, from git's record of origin
    QString targetLocal;  // this repository's copy of the default branch (origin/<it>, else it)
    RemoteHeads heads;
    RemotePr pr;          // asked only when the unit records a PR
    qint64 now = 0;
    qint64 freshMs = kIntegrationFreshMs;
    // Whether commit `a` is in commit `b` (the same, or an ancestor); nullopt
    // when this repository doesn't have one of them.
    std::function<std::optional<bool>(const QString& a, const QString& b)> contains;
    // The branch's tip and its commits on top of the accepted one, when you
    // started a fix there (0: none).
    QString fixTip;
    int fixCommits = 0;
    // Whether commit `head` is `from` with nothing on top but merges of the
    // PR's base (Update branch, here or on GitHub). False when git can't tell.
    std::function<bool(const QString& from, const QString& head)> onlyBaseMerges;
};
// "1 new commit from your fix".
QString fixCommitsText(int n);
// The item's history entry for a fix's commits you accepted.
QString fixHistoryText(int n, const QString& from, const QString& to);
// `it` with a fix's commits, up to `tip`, accepted on top of its accepted commit.
void acceptFix(Item& it, const QString& tip);
// The view: {unit, kind, title, status, reason, next_action, accepted,
// published, pr, base, target, remote_head, updated_head?, evidence, outstanding, items,
// fix?: {tip, commits, text}} (docs/protocol.md, "integration"). status:
// in_progress, waiting, not_published, fix_commits (a fix you started has
// commits you haven't accepted), published, outstanding, merged, closed, diverged or
// unknown; next_action: none, wait, refresh, open_pr, push_to_pr,
// open_new_pr, retry or resolve.
QJsonObject integration(const IntegrationUnit& unit, const QList<Item>& items, const IntegrationFacts& facts);

// What landing() goes by, for one dependency.
struct LandingFacts {
    QString defaultBranch;
    QString target;        // the default branch's commit here: what a worker would start from
    QString originTarget;  // git's record of origin's, if any: only to say "pull"
    QString prUrl;         // the PR recorded for its stack (or loose item), if any
    RemotePr pr;           // GitHub's last answer about that PR
    std::function<std::optional<bool>(const QString& a, const QString& b)> contains;  // IntegrationFacts'
};
// Whether `target` has `dependency`'s accepted commit (docs/queue.md,
// "Waiting for the merge"). Two proofs count: the commit is in `target`; or,
// as a squash or rebase merge leaves no ancestry, its recorded PR was merged
// into the default branch with that commit in its head, and `target` has the
// commit GitHub says merged it. Anything missing, failed or unknown: not landed.
Landing landing(const Item& dependency, const LandingFacts& facts);

// ---- The panel and the folder (phase 3) ----

// The spec "+ Add" and "Queue: Add item" open in the editor, for the
// repository named `repoName`. Saved unchanged it stays a template: the folder
// watcher only adopts it once it's been edited.
QString newItemTemplate(const QString& repoName);
bool isUnchangedTemplate(const QString& text, const QString& repoName);
// A saved template's text without its note, and the title to give it when the
// title line was left empty: its first line of spec that isn't one of the
// template's headings.
QString withoutTemplateNote(const QString& text);
QString titleFromSpec(const QString& body);
// A title without its leading "Fix:"s ("Fix: Fix: Parser" → "Parser");
// `prefixes` gets how many there were.
QString withoutFix(const QString& title, int* prefixes = nullptr);
// A fix item's spec in a line, for its row in the panel (queue_list's
// `fix_summary`): its first sentence of prose, without markup, cut at a word.
QString fixSummary(const QString& body);
// The file name "+ Add" writes the template to, `n` making it unique.
QString templateFileName(int n);

// A file in the queue folder the watcher adopts: a visible "*.md" whose name
// isn't an item id (an id's file is already an item).
bool isDroppedFile(const QString& fileName);

// Drag to reorder: `ids` in their new panel order get order 1, 2, 3, …; the
// items whose order changed are returned (changed in `items`).
QStringList applyOrder(QList<Item>& items, const QStringList& ids);

// The tracks view (docs/queue.md, the approved mock), shaped from what
// queue_list returns: `items` in panel order and their `stacks`. Returns
//   needs:  stacks ready for a PR (stacks[].ready, not dismissed or merged), then review,
//           blocked and stale items, as cards {id, title, kind, role, where, meta,
//           signoff? (the reviewer's feedback, or why it left the call to you), exceptions?
//           (its verification's, less what's wrong with its checks, which starts meta)}; a
//           stack's card has role stack_ready, id and stack its id, and its `ready`.
//           A stack or loose item held by draft fixes (stacks[].held with a pending fix) gets,
//           after them, a card of role stack_held: id and stack its id, `loose`, `pr_state`
//           (GitHub's last answer, "" when not known), `held`, and
//           `drafts` [{id, title, fix_label, timing, fix_of, reason, from_review, station}], each to
//           Mark ready or drop; counts.stack_held is how many drafts that is
//   tracks: one per stack with an open item, a fix of a fix included {stack, title,
//           done, total (phases), fixes_done, fixes_total, progress (of both), worker,
//           stations}. Phases and fixes are stackReady's: dropped ones aren't counted or
//           shown. Every other fix is in its phase's `fixes` once, a flat list like a
//           loose item's, with `depth`, `fix_for` (what it fixes, "phase 3" or "the phase
//           3 fix q…"), `runs_before` and, under what its dropped owner fixed, `moved_up`.
//           One with nothing to hang off is a station with `is_fix`; a phase has its `number`
//   loose:  items in no stack, as stations. A fix of one isn't an entry of its
//           own: it's in that item's `fixes`, a flat list in display order (each
//           right after what it fixes) of stations with `depth` (1: a fix of the
//           item, 2: a fix of that fix, …). An item shows while it or any fix
//           under it is open; a fix whose owner is missing, dropped or in a
//           stack is an entry itself
//   units:  the draggable rows in display order, [{stack, items: [ids]} |
//           {item, items: [it, then its fixes]}]
//           An item the agent is reviewing (agent_review: reviewing) isn't one: it
//           isn't yours until its verdict lands, so it counts as `reviewing` instead.
//   past:   finished runs (finishedIds; not a done item still under `loose`), newest first:
//           {kind: "stack", stack, title, finished, done, dropped, total, branch, pr, stations}
//           (each phase a station, dropped ones too, with its fixes) or
//           {kind: "item", id, title, finished, branch, pr, stations: [its station]}
//   overlaps: pairs of items that touch the same files with no order between
//           them (each item's `overlap`, queueoverlap.h), once each, in panel
//           order: [{id, other, files, tip}]; not those accepted already both
//   counts: {review, reviewing, blocked, stale, running, open, stack_ready, pr_open (a card whose PR has
//           everything accepted, not in stack_ready), stack_held, past}
// A card's `where` starts with its id, then its PR ("q9z7u · PR #7 · Search sort";
// a stack's "s1abc · one PR onto main"); a station's is only where it is.
// A station is its item plus label, pr_label? ("PR #7": its stack's PR, or the
// loose item's), status, role (done | review | blocked |
// stale | running | waiting | draft) and dot (filled | halo | ring | dashed);
// a stack's and a loose item's stations carry their fix items as `fixes`. A fix
// also has `fix_label`, its name in a row, and a stack's draft fix `timing`, when
// it runs (from `after`, or where Mark ready would move it). `nowMs` is for a
// running item's elapsed time.
// `runnerOn` false: a ready item with nothing else to wait for says "Waiting
// for the runner"; counts.startable is how many ready items would start now
// (an item's `startable`, from cortlandd's queue::readyButWaiting).
// A stack's card (role stack_ready) also has, when its stack entry has an
// `integration` view, that view and its `next` (queuenext.h's nextStep,
// with `gh`: cortlandd has the GitHub CLI), and its meta says next.headline,
// without the PR's number ("PR has everything accepted"), which `where` or `kind` has.
QJsonObject panelView(const QJsonArray& items, const QJsonArray& stacks, qint64 nowMs,
                      const QString& defaultWorker = {}, bool runnerOn = true, bool gh = true);
// How far an item is, of the five steps a folded repository's rows show
// (docs/queue.md, "Every repository on one page").
enum class WorkStep {
    None = -1,  // not started: a draft, ready, or waiting
    Work,       // the worker's turn, first or sent back, a question of its included
    Checks,
    Review,     // the reviewer agent's, or its verdict with the lead
    Accept,     // waits for your decision
    Pr,         // accepted, with a PR or without
};
// Which step an item (as queue_list says it, or a station) is at now: the
// ones before it are done. By its state, never its status words. One whose run
// was cut short goes back to Work, where Resume or Retry takes it up again: at
// its time limit, by its worker's exit, or by its base changing.
WorkStep workStep(const QJsonObject& item);
// A folded repository's rows, from its panelView:
//   {rows, drafts}
//   rows: one per piece of work: the stacks, the loose items, then accepted
//         work on a card of its own: {id, title, step (WorkStep), role, dot,
//         status, item, stations}, with `stack`, `phase` and `total` for a
//         stack. `item` is the station it's at now: the first that waits for
//         you, else the first open, else the last. Accepted work has no `item`
//         and `accepted`: true
//   drafts: how many pieces have nothing but drafts, which get no row
QJsonObject foldedRows(const QJsonObject& view);
// How many things need the person, from panelView's counts and how many plans
// wait for their Add: the rail's Queue badge, and queue_overview's needs_you.
int needsYou(const QJsonObject& counts, qsizetype proposals);
// "claude --model opus" → "opus"; "codex -m gpt-6" → "gpt-6"; else the program.
QString shortWorker(const QString& command);
// "14m", "1h 05m" from an ISO time to `nowMs`.
QString elapsedText(const QString& isoStart, qint64 nowMs);

// ---- Past runs and retention (docs/queue.md, "Past runs") ----

// A finished run: a stack whose every item (phases and fixes, by `stack`)
// is done or dropped, or a loose item (no stack) that's done or dropped.
// Their ids: what the panel lists under Past runs, and what queue_list asks
// git nothing about.
QSet<QString> finishedIds(const QList<Item>& items);
// The newest `finished` among a run's items, as an ISO time ("" if none has one).
QString finishedAt(const QList<Item>& run);
// What retention removes: finished runs whose every item finished more than
// `retainDays` days before `now` (an item without `finished` is kept). A
// stack goes whole or not at all. A run that an item kept names (in after,
// fix_of, fixes or followups) is kept too, so nothing left points at a gone
// item. retainDays <= 0: nothing.
struct Prunable {
    QStringList items;   // item ids, every one of a pruned stack included
    QStringList stacks;  // stack ids
};
Prunable prunable(const QList<Item>& items, const QDateTime& now, int retainDays);
// Removes what prunable() names from the queue folder: each item's file, its
// reports/<id>.* files and reports/<id>/ evidence folder (and any reports/<id>.*
// folder, like a draft's), and each stack's file. Touches nothing else: no
// git branch, worktree or task file. Returns what it removed.
Prunable pruneQueue(const QString& queueDir, const QDateTime& now, int retainDays, QStringList* errors = nullptr);

// ---- Blocked flow and limits (phase 4) ----

// What a blocked item waits on, from the start of its reason: the runner's
// "waiting on a prompt in pane N" (an approval or menu in the pane), a
// "sandbox denied: …" (from the worker's question or its screen), a "usage
// limit: …", "Not logged in in pane N: …" (its CLI needs a login), "API error
// in pane N: …" (its turn ended on one), "idle without reporting in pane N"
// (its turn ended twice without a report, see IdleClock), or else a question
// from the worker.
// Empty unless blocked.
inline constexpr char kPromptReason[] = "waiting on a prompt";
inline constexpr char kSandboxReason[] = "sandbox denied";
inline constexpr char kLimitReason[] = "usage limit";
inline constexpr char kApiErrorReason[] = "API error in pane";
inline constexpr char kLoginReason[] = "Not logged in in pane";
inline constexpr char kIdleReason[] = "idle without reporting";
// worktree_note when Accept left the worktree in place because it has
// uncommitted or untracked changes (Stack ready warns about it).
inline constexpr char kUncommittedNote[] = "left in place: it has uncommitted changes";
// "prompt" | "sandbox" | "limit" | "api_error" | "login" | "idle" | "question" | ""
QString blockedKind(const Item& item);
// A worker's question cut to the short reason the item file and the cards
// keep: at most max characters, at a word, with an ellipsis when cut. The
// whole question is in the task log; queue_show returns it as "question".
QString shortReason(const QString& text, int max = 500);
// How much of the lead's text on a question or review its item keeps in lead_note.
inline constexpr int kLeadNoteMax = 300;

// "2h", "90m", "1h30m", "45s" → seconds; nullopt for anything else.
std::optional<qint64> durationSeconds(const QString& text);
// budget_usd as a number ("10", "$7.50"); nullopt when unset or not positive.
std::optional<double> budgetUsd(const Item& item);
// Why a running item must stop now: past its timeout in this run's running
// time (runSeconds: not checks, review or blocked), or its
// worker's cost at or over budget_usd. Empty when it may go on. An item
// whose file sets no `timeout:` gets `defaultTimeout` ([queue] timeout;
// empty, "0" or "off": none).
QString timeoutReason(const Item& item, const QDateTime& now, const QString& defaultTimeout = {});
// The limit timeoutReason applies ("3h"): the item's own, else
// `defaultTimeout`; empty when there's none.
QString timeoutLimit(const Item& item, const QString& defaultTimeout = {});
QString overBudgetReason(const Item& item, double costUsd);
// The line on a worker's screen saying it hit a usage or rate limit, or that
// the sandbox denied something; empty when there's none. Read when its turn
// ends without a report.
QString rateLimitLine(const QString& screen);
QString sandboxDenialLine(const QString& screen);
// The host a "sandbox denied: <host>" reason names, as Cortland writes it when
// the worker was stopped by one its sandbox refused ("example.com",
// "example.com:8443"); empty for any other reason.
QString deniedHost(const Item& item);
// The line on a worker's screen saying the network failed, however its agent
// or a tool puts it; empty when there's none, or when a server answered (an
// "API Error: 529 …").
QString networkErrorLine(const QString& screen);

// What the proxy of a sandbox limited to listed hosts saw during one turn of
// the agent in it, to tell a turn that a refused host stopped from one that
// got past it.
class NetworkTurn {
public:
    void refused(const QString& host);  // RefusedHosts::Host::entry
    void received() { m_received = true; }  // from a listed host
    void agentBusy();  // a hook's report: a tool about to run, or done
    // A turn is over, or it isn't known what it has seen so far.
    void restart(bool received = false);
    // The refused host this turn, over now, was stopped by; empty when none.
    // One the agent carried on after, using other tools, never counts. Of the
    // rest one does when no listed host sent anything all turn (the agent never
    // reached its model, whatever its screen says), or when the screen it ended
    // on names it or shows a network error.
    QString stoppedBy(const QString& screen) const;

private:
    struct Refusal {
        QString host;
        int count = 0;
        int busyAfter = 0;  // agentBusy() since the last time
    };
    QList<Refusal> m_refusals;  // the latest last
    bool m_received = false;
};

// The "API Error: …" its turn ended on, without the symbols before it and
// with the row it wrapped onto; empty when there's none. A 429 matches too:
// ask rateLimitLine first.
QString apiErrorLine(const QString& screen);
// The line on a worker's screen where its CLI says it isn't logged in; empty
// when there's none. It starts its row, after the CLI's own marks: the same
// words quoted, in code or in a diff don't count. A narrow pane wraps it, so
// the rows below are read with it, spaces aside.
QString loginLine(const QString& screen);
// The reason for a worker whose turn ended not logged in: `claude` when its
// CLI is Claude Code, which logs in with /login.
QString loginBlockedReason(const QString& shortPane, bool claude);
// Whether a worker's command runs Claude Code.
bool isClaudeCommand(const QStringList& argv);
// Claude Code's background shells on a worker's screen: the footer's "2
// shells still running" (or "1 shell"), or "· 2 shells" in its status line.
// 0 when none is shown. Read when its turn ends without a report.
int backgroundShells(const QString& screen);

// ---- A worker idle without reporting (docs/queue.md, "Limits") ----

// [queue] idle_timeout in seconds ("15m", as lead_timeout); 0 when it's off
// ("0", "off"). Anything else that isn't a duration means 15m.
qint64 idleTimeoutSeconds(const QString& text);
// [queue] check_wait in seconds (CheckGate's bound); 0 when it's off. Anything
// else that isn't a duration means 1h.
qint64 checkWaitSeconds(const QString& text);
// One worker's idle clock. Its turn ended without a report (and nothing
// else, a limit or a denial, took the item): the clock starts. Working
// again, a report, a question or its exit clears it. Once it has been idle
// idle_timeout it's nudged, once a run, and the clock starts over; idle that
// long again after the nudge, the item is blocked. Kept by cortlandd in
// memory: a restart starts every clock over at the worker's next turn.
struct IdleClock {
    qint64 sinceMs = 0;   // when it went idle; 0 while it works (or nothing's started it)
    bool nudged = false;  // told once this run
    enum class Due { Nothing, Nudge, Block };
    void turnEnded(qint64 nowMs) { sinceMs = nowMs; }
    void clear() { sinceMs = 0; }
    // What's due at `nowMs` with idle_timeout `limitSecs` (0: off).
    Due due(qint64 nowMs, qint64 limitSecs) const;
    // The nudge went: one a run, and the clock starts over from it.
    void nudgedAt(qint64 nowMs) {
        nudged = true;
        sinceMs = nowMs;
    }
};
// "15m", "1h 5m", "40s": a short span for the nudge.
QString spanText(qint64 secs);
// What the worker is told once it's been idle `idleSecs`.
QString idleNudgeText(qint64 idleSecs);
// The blocked reason: "idle without reporting in pane <shortPane>".
QString idleBlockedReason(const QString& shortPane);

// ---- The lead (docs/queue.md, "The lead") ----

// The item's lead pane: empty when it has none (unset, or "none").
inline constexpr char kNoLead[] = "none";
QString leadOf(const Item& item);
// What became of the message an item's unsent_note is about: "held" (never
// typed: it waits on the person) or "unconfirmed" (typed into the pane, and
// the agent wasn't seen to take it).
QString unsentStage(const QString& note);
// Added to an unconfirmed message's note while a later one waits behind it.
inline constexpr QLatin1StringView kUnsentHeldBehind{
    " A later message to that pane waits behind it and hasn't been typed yet."};
void clearUnsent(Item& item);
// Where a blocked item's worker question goes. Only a question (blockedKind
// "question") goes to a lead; prompts, sandbox denials, usage limits and API
// errors are always yours. `live`: the lead's pane is open; `agent`: an agent runs in it.
// `sameConversation`: when its pane isn't live, the other live panes running
// an agent in the lead's recorded conversation (lead_conversation), as
// Cortland itself knows it (see launchConversation); never a queue worker's
// or reviewer's pane, and for a sandboxed lead only its own workspace's.
struct LeadPane {
    bool live = false;
    bool agent = false;
    QStringList sameConversation;
};
struct LeadRoute {
    bool toLead = false;
    QString why;  // for you: why the lead wasn't asked (empty with no lead, or not a question)
    // The lead's conversation is open in this other pane, the only one: the
    // question goes there, and it's the lead from now on.
    QString movedTo;
};
LeadRoute routeQuestion(const Item& item, const LeadPane& lead);
// The same for anything else that's the lead's first (a verdict): whether its
// pane, or the one its conversation moved to, can be asked.
LeadRoute routeToLead(const Item& item, const LeadPane& lead);
// What routing to an item's lead reads of it (its lead, that one's
// conversation and workspace, and its task and worker), and back. Empty
// without a lead.
QJsonObject leadJson(const Item& item);
Item leadItem(const QJsonObject& lead);
// Whose lead a stack shows: its first unfinished item, in its order (then any
// other naming it). Null when nothing is unfinished.
const Item* firstUnfinished(const Stack& stack, const QList<Item>& items);
// Every unfinished item with a lead, for the pane headers and the Agents panel
// (docs/cortlandd.md, `queue_leads`): {id, title, state, stack?, stack_title?,
// waiting? (leadHas), _lead (leadJson)}. `stacks` need only hold the items' own.
QJsonArray ledItems(const QList<Item>& items, const QList<Stack>& stacks);
// The lead has the item now: its worker's question, or a send back verdict
// past the automatic rounds. Not the person's until it replies or falls back.
bool leadHas(const Item& item);
// The agent conversation a pane was launched into, from the argv Cortland
// started it with: "claude:<id>" for `claude --resume <id>` (also -r,
// --resume=<id>, --session-id <id>), "codex:<id>" for `codex resume <id>`,
// "agy:<id>" for `agy --conversation <id>`, "grok:<id>" for `grok --resume <id>`
// (also -r, --session-id, -s, and the long ones with =). Empty for anything
// else (a bare `claude` starts a conversation whose id Cortland doesn't choose).
QString launchConversation(const QStringList& argv);
// The argv that resumes a gone worker in `conversation` (as launchConversation
// gives it), typing `prompt` to it first: the worker's own command
// (`workerArgv`, its brief not included) when it runs that agent, without a
// conversation it named, else the bare agent; then `--resume <id>` (claude, grok),
// `resume <id>` (codex) or `--conversation <id>` (agy), then the prompt.
// Empty for a conversation that isn't one of those.
QStringList resumeArgv(const QStringList& workerArgv, const QString& conversation, const QString& prompt);
// What's typed to a resumed worker first.
QString resumePrompt(const Item& item);
// What's typed to a worker Cortland resumed by itself, its session having
// ended for `why` ("the worker's pane closed before it reported").
QString autoResumePrompt(const Item& item, const QString& why);
// A gone worker's reason for review: `why`, plus "; resumed N times already"
// when it was resumed automatically this run.
QString goneReason(const QString& why, int autoResumes);
// Why `item`'s gone worker can't be resumed, as far as the item says
// (`worktreeExists`: its worktree folder is there); empty when it can.
// Whether its session is gone, and its task, are cortlandd's to check.
QString resumeBlocker(const Item& item, bool worktreeExists);
// The conversation an agent's transcript file belongs to: "claude:<uuid>"
// for ~/.claude/projects/<dir>/<uuid>.jsonl, "codex:<uuid>" for a Codex
// rollout-…-<uuid>.jsonl, "grok:<uuid>" for
// ~/.grok/sessions/<folder>/<uuid>/updates.jsonl; empty otherwise. The pane's own telemetry reports
// the path, so it records a lead's conversation (the lead is who it says),
// but never makes another pane the lead.
QString transcriptConversation(const QString& path);
// The note logged when the lead moves to another pane:
// "lead moved from pane <from> to pane <to>: <why>" ("same conversation" when
// the question followed it, "set by you" for queue_set_lead).
QString leadMovedText(const QString& from, const QString& to, const QString& why = QStringLiteral("same conversation"));
// Why the lead's turn is over: it has had the item (leadHas) for more than
// `timeout` ("10m"; a bad value means 10m) ago. Empty while it may still answer.
QString leadTimeoutReason(const Item& item, const QDateTime& now, const QString& timeout);
// What the lead reads: the item, the spec's title, the worker's whole question,
// what to answer and what to escalate, and how to reply.
// `key` (questionKey) goes in the commands it's given, so a late reply can't
// land on the next question.
QString leadQuestion(const Item& item, const QString& question, const QString& key = {});
// What the lead reads of a send back past the automatic rounds: the item, how
// to reply (first: a very long message is cut at its end), where the work is,
// the reviewer's whole verdict, what each earlier entry of `reviews` said and
// what was done with it, and the worker's report. `reviews` ends with that
// verdict's entry; `mayAccept`: the item's review mode lets an agent accept.
QString leadVerdict(const Item& item, const QJsonArray& reviews, const QString& report, bool mayAccept,
                    const QString& key);
// The most characters of it that are typed.
inline constexpr int kLeadVerdictMax = 48000;
// The lead's escalation of the verdict the item waits on, as leadAdvice gives
// a question's: {text, reply?, at}. Empty unless it's the history's last word.
QJsonObject leadVerdictAdvice(const QJsonArray& reviews);
// A short name for the question asked at `questionAt` (ISO with ms): what
// queue answer and escalate --for take (a verdict's: its lead_asked). Empty for a bad time.
QString questionKey(const QString& questionAt);
// The lead's escalation of the question asked at `questionAt` (the task log's
// time, ISO with ms), from the item's answers: {text (its advice, whole),
// background? (what follows a line "Background:"), reply? (what it proposes
// you send), at}. Empty when that question has none: an earlier question's
// escalation never stands in, not even when the same words are asked again.
QJsonObject leadAdvice(const QJsonArray& answers, const QString& questionAt);
// What the worker gets when you overrule the lead's answer.
QString overruleText(const QString& correction);

// ---- Ask an agent: a draft of your answer (docs/queue.md, "Ask an agent") ----

// What an agent asked to draft the answer to a question that's yours reads.
struct DraftPhase {
    QString id;
    QString title;
    QString spec;    // its body
    QString report;  // its worker's report, or empty
};
struct DraftContext {
    QString stackTitle;
    QString stackIntro;          // the text above the stack's first phase
    QList<DraftPhase> earlier;   // the phases before this one, in order
    QJsonArray answers;          // reports/<id>.answers.json
    QString question;            // the worker's whole question
    QString why;                 // why it's the person's (lead_note), if it says
};
// The brief for a new agent pane: the stack's intro, the item's spec, the
// earlier phases' specs and reports, the answers so far, the question (with
// the worker's own proposal, which is part of it), and how to reply: change
// nothing, and send exactly one queue draft.
QString draftBrief(const Item& item, const DraftContext& context);

// ---- New lead (docs/queue.md, "New lead") ----

// The conversation the item was planned in ("claude:<id>"), or empty.
QString discussionOf(const Item& item);
// A stack (or, with no id, the loose items) a new lead takes over.
struct LeadUnit {
    struct Entry {
        Item item;
        QJsonArray answers;  // reports/<id>.answers.json
        QString report;
    };
    QString stack;
    QString title;
    QString intro;
    QList<Entry> items;  // what it leads, and the stack's finished phases, in order
};
// The new lead's brief. `discussionPath`: the file with the original
// discussion; empty when it wasn't found.
QString newLeadBrief(const QList<LeadUnit>& units, const QString& discussionPath);
// [queue] worker's command with a prompt naming the brief; for Claude, in a
// conversation with the id `sessionId`. Empty without a command.
QStringList newLeadArgv(const QString& worker, const QString& sessionId, const QString& briefPath);
// Where cortlandd (by its control socket) keeps new leads' files, a folder each.
QString newLeadsDir(const QString& controlSocket);

// What the lead reads when asked to draft (it knows the plan): the item, the
// answers so far, the question, and how to reply.
QString draftAskLead(const Item& item, const DraftContext& context);
// How to reply, the same for both (the last lines of each).
QString draftHowToReply(const QString& id);
// The prompt a new drafting pane starts with: read `briefPath`, then reply.
QString draftPrompt(const QString& id, const QString& briefPath);

// ---- Proposed plans (docs/queue.md, "Proposed plans") ----

// A plan an agent proposes (queue_propose) instead of adding: kept apart from
// the items (nothing runs from it) until the person previews it in the panel
// and clicks Add, which adds it as queue_add would with their choices. One per
// proposing pane: a newer one from the same pane replaces it.
struct Proposal {
    QString id;               // "p7k2m"
    QString pane;             // the proposing pane; empty from no pane
    bool restricted = false;  // proposed from a sandboxed pane (its lead: rule holds at Add)
    QString text;             // the plan, verbatim (one item, or stack: true)
    QString created;
};
QString newProposalId(const std::function<bool(const QString&)>& taken, const std::function<int(int)>& random = {});
bool isProposalId(const QString& s);
// <queue>/proposals/<id>.json: outside the folder's *.md, so the watcher and
// loadItems never take one for an item.
QString proposalPath(const QString& queueDir, const QString& id);
bool saveProposal(const QString& queueDir, const Proposal& p, QString* error = nullptr);
std::optional<Proposal> loadProposal(const QString& queueDir, const QString& id, QString* error = nullptr);
// Every proposal that reads, oldest first.
QList<Proposal> loadProposals(const QString& queueDir);
bool removeProposal(const QString& queueDir, const QString& id);

// What the panel previews: the plan parsed as queue add would (nothing is
// created), {id, pane, created, title, stack (bool), intro, phases: [{index,
// title, label ("1 · title"), body, done_when, after_mode, timeout?,
// budget_usd?, suggested: {worker?, review_by?, review?, sandbox?}}]}. What a
// phase suggests for the person's fields (worker, review_by, review,
// sandbox) is only that: the agent's suggestion, applied at Add only if the
// person keeps it. Fails as queue add would on a plan that doesn't parse.
std::optional<QJsonObject> proposalPreview(const Proposal& p, QString* error = nullptr);

// "How hands-off": one choice in the preview that sets several fields.
//   check     check each step: review suggest, after_mode accept
//   signoff   the agent reviewer signs off each phase, you review the stack at
//             the end: review accept, after_mode accept
//   overnight review accept, after_mode checks, every phase marked ready on Add
struct HandsOff {
    QString key;
    QString label;
    QString detail;
    ReviewMode review = ReviewMode::Suggest;
    AfterMode afterMode = AfterMode::Accept;
    bool ready = false;
};
QList<HandsOff> handsOffModes();
std::optional<HandsOff> handsOffMode(const QString& key);
QJsonArray handsOffJson();
// The preselected mode: signoff when [queue] review is accept, else check.
QString defaultHandsOff(const QString& configuredReview);

// The worker and reviewer commands the preview's pickers offer: Claude's
// models, Codex and Neon via agy, those whose CLI is installed (all with
// `installed` empty).
QStringList agentChoices(const Installed& installed = {});

// Whether an action may come from an agent's pane (a sandboxed pane, a task
// worker, or one with an agent running): only adding drafts and reading.
// (queue_verdict is the item's own reviewer's, queue_answer and
// queue_escalate its lead's; cortlandd checks those.)
bool agentMay(const QString& action);

// The queue a sandboxed pane reaches (docs/queue.md, "Which queue"), from
// its sandbox root `workspace` and without running git: everything inside
// the workspace is the sandbox's to write, so a pointer found there (a
// worktree's .git file) counts only when the main checkout, outside the
// sandbox, confirms it: its .git/worktrees/<name>/gitdir names this
// workspace's .git. The repository the workspace is in (its main checkout's
// root, canonical), or empty with `why` set.
QString sandboxedRoot(const QString& workspace, QString* why = nullptr);

// --- Heavy checks across worktrees ---------------------------------------------------
//
// A repository's checks (build and test suites) are heavy, and its linked
// worktrees share one machine: cortlandd lets `limit` of them run at once
// per repository (1 by default), however many workers the queue runs. The
// rest wait their turn in the order they asked.
//
// The repository a checkout belongs to, as one identity for all of its
// worktrees: the main checkout's root, canonical. A linked worktree's .git
// file names its gitdir (<main>/.git/worktrees/<name>), whose commondir
// leads to the main .git. Without git files to read, the path itself
// (canonical when it exists).
QString repositoryIdentity(const QString& checkout);
// The checkout `dir` is in: the nearest folder up from it with a .git (a
// directory, or a linked worktree's file). Reads files only, no git; empty
// when there's none.
QString checkoutOf(const QString& dir);

// The permits, by repository. Pure: time comes in as ms; cortlandd owns the
// clock, the commands and the callers.
//
//  - One writer per worktree: a worktree has at most one ticket at a time,
//    waiting or granted. Asking again for a worktree with a waiting ticket
//    joins that ticket (the checks run once, for both). Asking for one whose
//    ticket is granted joins it too when `joinRunning` (cortland-ctl verify
//    joins checks in progress, as it always has); otherwise it waits for a
//    fresh ticket, after that run, so a report never takes results that
//    started before it.
//  - Fair: waiting tickets are granted in the order they were made, per
//    repository; a worktree whose earlier ticket still holds a permit is
//    passed over until it lets go (only when limit > 1).
//  - Bounded: a ticket that waits longer than maxWaitMs is given up
//    (expire): its callers hear why; nothing ran.
//  - No leaked permits: leave() ends a ticket in any state, once; ending a
//    granted one grants the next. Unknown or ended tickets are ignored.
class CheckGate {
public:
    struct Ticket {
        quint64 id = 0;
        QString repo;
        QString worktree;
        QString label;       // who asked first (an item id, a pane's name)
        qint64 askedMs = 0;
        qint64 grantedMs = -1;  // -1: waiting
        bool granted() const { return grantedMs >= 0; }
    };
    struct Enter {
        quint64 ticket = 0;
        bool granted = false;  // holds a permit now (new, or joined a granted one)
        bool joined = false;   // an existing ticket
    };
    // Per repository, since this gate was made.
    struct Stats {
        int active = 0;
        int waiting = 0;
        int peak = 0;        // most permits held at once
        int granted = 0;     // tickets granted
        int expired = 0;     // gave up waiting
        int cancelled = 0;   // left while waiting
        qint64 totalWaitMs = 0;  // of granted tickets
        qint64 longestWaitMs = 0;
    };

    explicit CheckGate(int limit = 1, qint64 maxWaitMs = 3600 * 1000) : m_limit(qMax(1, limit)), m_maxWaitMs(maxWaitMs) {}
    void setLimit(int limit) { m_limit = qMax(1, limit); }
    int limit() const { return m_limit; }
    void setMaxWaitMs(qint64 ms) { m_maxWaitMs = ms; }
    qint64 maxWaitMs() const { return m_maxWaitMs; }

    Enter enter(const QString& repo, const QString& worktree, const QString& label, bool joinRunning, qint64 nowMs);
    // Ends a ticket (a granted one's checks ended, or a waiting one's callers
    // went). The tickets granted because of it, in order.
    QList<quint64> leave(quint64 ticket, qint64 nowMs);
    // Gives up tickets that have waited past maxWaitMs (`expired`, in order)
    // and grants what that frees, if anything (returned).
    QList<quint64> expire(qint64 nowMs, QList<quint64>* expired);
    // A raised limit: grants what it lets through.
    QList<quint64> regrant(qint64 nowMs);

    std::optional<Ticket> ticket(quint64 id) const;
    // A worktree's ticket (0 for none).
    quint64 ticketFor(const QString& worktree) const;
    // Why a waiting ticket waits, for the panel and queue status: who holds
    // the permit and where it stands in line. Empty unless it waits.
    QString reason(quint64 ticket, qint64 nowMs) const;
    // 1-based place in its repository's line; 0 unless waiting.
    int position(quint64 ticket) const;
    // When the next waiting ticket gives up (ms), or -1 when nothing waits.
    qint64 nextDeadline() const;
    Stats stats(const QString& repo) const;
    QStringList repos() const;
    QList<Ticket> tickets(const QString& repo) const;  // granted first, then waiting in order

private:
    QList<quint64> grant(const QString& repo, qint64 nowMs);
    int m_limit;
    qint64 m_maxWaitMs;
    quint64 m_next = 0;
    QHash<quint64, Ticket> m_tickets;
    QHash<QString, QList<quint64>> m_lines;  // per repo: waiting tickets in order
    QHash<QString, QList<quint64>> m_holders;  // per repo: granted tickets
    QHash<QString, Stats> m_stats;
};

}  // namespace queue
