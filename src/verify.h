#pragma once

#include "proof.h"
#include "proofsite.h"
#include "sandbox.h"

#include <QByteArray>
#include <QElapsedTimer>
#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>
#include <functional>
#include <memory>
#include <optional>

class QProcess;
class QProcessEnvironment;
class QTimer;

// Per-project checks: after an agent turn that changed files, Cortland runs
// the project's test and lint commands in the repository (or worktree) and
// shows the results in the changes pane, where failures can go back to the
// agent.
//
// Where the commands come from:
//   - config.toml `[verify]`: commands, timeout_seconds, lock_wait_seconds,
//     auto_send (panes),
//     headless_auto_send (headless workers, whose checks cortlandd runs),
//     max_auto_rounds. These are the person's own and run without asking.
//   - `.cortland/verify.toml` in the repository, with the same keys at the
//     top level or under `[verify]`. Its `commands` replace the global list
//     for that repository. A file made on this machine runs without asking
//     (see `provenance`); one that came from a remote (a clone, a pull) runs
//     nothing until the person answers a dialog: Allow once, Always allow
//     (for that exact content: any change asks again) or Don't run. Answers
//     live in $XDG_STATE_HOME/cortland/verify-trust.json, keyed by the main
//     repository (its worktrees share the answer). A worktree without the
//     file uses the main checkout's; the commands still run in the worktree.
//
// `commands` is a list whose entries are either a shell string, named after
// its first word ("cargo test" is "cargo"), or an inline table naming it:
//   commands = ["cargo test", { name = "lint", run = "cargo clippy -- -D warnings" }]
//
// Each command runs through `sh -c` with the root as its directory, one after
// another, all of them whatever the earlier ones did.
//
// A table entry may also say how to read and replay its failing tests:
//   { name = "app", run = "bin/test app", tests = "qtest",
//     replay = "build/tests/cortland_tests \"${CORTLAND_REPLAY_TEST##*::}\"" }
// `tests` names the output format its failing tests are read from ("qtest":
// QtTest's "FAIL!  : Class::function(...)" lines; nothing else is read).
// `replay` is a command of the same trusted file: when the run fails with
// exactly one test so named, it runs once more, on its own, in the same
// sandbox, environment, timeout and lock budget, with the test in
// CORTLAND_REPLAY_TEST. The name is only ever handed over in that variable,
// and only when it is a plain identifier (safeTestId): nothing read from the
// output is run or put into a command line. A replay that passes marks the
// failure a suspected intermittent one; the check still failed.
//
// `narrow` (verify.toml only) names folders whose changes one check of the
// repository's own covers, so a queue item that touches nothing else runs
// that check in place of `commands`:
//   narrow = [{ paths = ["docs/site/"], check = "docs/site/check" }]
// See narrowFor for what has to be shown first; anything short of it runs
// `commands`.
namespace verify {

struct Command {
    QString name;
    QString command;
    QString tests = {};   // the format failing tests are read in ("qtest"); empty: none
    QString replay = {};  // runs one failing test alone (CORTLAND_REPLAY_TEST); empty: no replay
    bool operator==(const Command&) const = default;
};

// One `narrow` entry: a change wholly inside `paths` is covered by `check`.
struct NarrowRule {
    QString name;       // the check's, as a command is named (its file name by default)
    QStringList paths;  // folders from the repository's root, each ending in "/"
    QString check;      // an executable file of the repository, from its root
    Command command() const { return {name, QStringLiteral("./") + check}; }
    bool operator==(const NarrowRule&) const = default;
};

struct Settings {
    QList<Command> commands;
    QList<NarrowRule> narrow;  // from the repository's verify.toml, never config.toml
    int timeoutSeconds = 600;
    // How long a command may wait, in all, for a lock it says it waits on
    // (bin/checkout-lock): that time doesn't count against timeoutSeconds.
    int lockWaitSeconds = 1800;
    bool autoSend = false;         // panes
    bool headlessAutoSend = true;  // headless workers
    bool paneAutoSend = false;     // autoSend as set, when cortlandd's model puts the headless one there
    int maxAutoRounds = 2;
    bool hasCommands = false;  // the source set `commands` (possibly empty)
};

constexpr int kDefaultTimeoutSeconds = 600;
constexpr int kDefaultLockWaitSeconds = 1800;

// Waiting for a lock, told rather than guessed: each command runs with
// CORTLAND_LOCK_FD naming the write end of a pipe. A command that waits for a
// lock another process holds (bin/checkout-lock waits on build/.lock) writes
// "waiting <lock>\n" there before it blocks and "acquired <lock>\n" once it
// has it. While anything waits, the command's timeout stands still; the
// waits together may last lockWaitSeconds, after which the command is
// stopped as WaitTimedOut. Nothing it prints is read for this, and a
// command that writes nothing is timed as it always was.
constexpr const char* kLockFdVariable = "CORTLAND_LOCK_FD";
// The test a replay runs (Command::replay), and nothing else.
constexpr const char* kReplayTestVariable = "CORTLAND_REPLAY_TEST";
struct LockEvent {
    enum Kind { None, Waiting, Acquired } kind = None;
    QString lock;
};
// One line written to the pipe; None for anything else.
LockEvent parseLockLine(const QByteArray& line);
constexpr int kTailLines = 200;
constexpr int kPromptLines = 150;
// Output kept per command while it runs (the tail is cut from this).
constexpr int kMaxOutputBytes = 512 * 1024;

// The commands list: strings and {name, run} tables; duplicate names get
// " 2", " 3". Entries that are neither, or are empty, are skipped.
QList<Command> parseCommands(const QVariant& list);
// The `narrow` list. An entry that isn't {paths, check} in plain relative
// paths (no "..", globs or shell characters) is left out, so it narrows nothing.
QList<NarrowRule> parseNarrow(const QVariant& list);
// Settings from a `[verify]` table (or a verify.toml's top level).
Settings settingsFrom(const QVariantMap& table);
// The repository's verify settings beat the global ones key by key; its
// commands replace the global list.
Settings merge(const Settings& global, const Settings& repo, const QVariantMap& repoTable);

// `.cortland/verify.toml` under a root.
struct RepoFile {
    bool exists = false;
    QByteArray content;
    QString hash;   // sha256 of content, hex
    QString error;  // a parse error; nothing from the file is used then
    QVariantMap table;  // the [verify] table, or the top level
    Settings settings;
    // `[proof]`: which changed files call for a full proof card (proof.h).
    // Only what's shown depends on it, so it's read whether or not the file's
    // commands were allowed to run.
    proof::Config proof;
};
QString repoFilePath(const QString& root);
RepoFile parseRepoFile(const QByteArray& content);
RepoFile readRepoFile(const QString& root);

// A starter .cortland/verify.toml (the queue's "Set up checks"): what the
// file is for and examples, every command commented out, so it has none.
QByteArray starterFile();

// Whether `root` has checks to run: at least one command from its
// verify.toml (its own, or the main checkout's for a worktree) over
// config.toml's `[verify]` table, merged as a run merges them. Trust aside:
// a fetched file's commands count. A file that doesn't parse yields none, as
// does one whose commands are all commented out or an explicit empty list.
bool hasCommands(const QString& root, const QVariantMap& globalTable);

// The main repository a worktree belongs to (its .git file's gitdir, up to
// the `.git` directory's parent); the root itself otherwise.
QString mainRepository(const QString& root);
// The checkout whose verify.toml a root uses: its own, or the main checkout's
// for a worktree without one (an ignored .cortland isn't in a new worktree).
QString repoFileRoot(const QString& root, const QString& repository);
// The `[proof]` settings a checkout uses: its verify.toml's, or the main
// checkout's (repoFileRoot); empty when there's none or it doesn't parse.
proof::Config proofConfig(const QString& root);

// Where a repository's verify.toml content came from.
//
// Only a file that arrived from somewhere else is asked about. One made on
// this machine is trusted without asking: not tracked by git (untracked or
// ignored), tracked with uncommitted edits (the working-tree content is
// local), or tracked with its latest commit on no remote-tracking ref and
// made here: a reflog shows git commit (or commit --amend, or the first
// commit) creating it. Asked: its latest commit is on a remote ref, so it came
// with a clone, pull or fetch; or it's on none but no reflog shows it
// committed here (fetched or pulled straight into a branch, or its entry
// expired or went with a deleted branch). Commit authors aren't consulted
// (anyone can write any name in one).
//
// An agent writing the file gains nothing from this: an unsandboxed agent can
// already run any command itself, and a sandboxed pane's checks run in its
// own sandbox.
struct Provenance {
    bool fetched = false;  // came from a remote: ask
    QString remote;        // where from, for the dialog ("github.com/o/r"); may be empty
    QString why;           // "no git", "untracked", "modified", "local commit", "remote commit", "fetched commit", "unknown"
};
Provenance provenance(const QString& root);
// A remote URL as host/owner/repo (scp-like, ssh:// and https:// forms); a
// local path as itself.
QString describeRemote(const QString& url);

// The answers about verify.toml content, by main repository: one per
// repository (a new answer replaces the old one), for that content's hash.
class TrustStore {
public:
    enum class Answer { None, Allowed, Denied };
    // Empty: $XDG_STATE_HOME/cortland/verify-trust.json.
    explicit TrustStore(const QString& path = {});
    static QString defaultPath();
    QString path() const { return m_path; }
    Answer answer(const QString& repository, const QString& hash) const;
    bool isAllowed(const QString& repository, const QString& hash) const {
        return answer(repository, hash) == Answer::Allowed;
    }
    // Records the answer. False, with `error` saying why, when it couldn't
    // be written.
    bool allow(const QString& repository, const QString& hash, QString* error = nullptr);
    bool deny(const QString& repository, const QString& hash, QString* error = nullptr);

private:
    bool record(const QString& repository, const QString& hash, const QString& key, QString* error);
    QHash<QString, QVariantMap> load() const;
    QString m_path;
};

// Terminal output made readable: UTF-8, ANSI/OSC escapes removed, a line
// rewritten with \r keeps its last version, the last `maxLines` lines with
// trailing blank lines dropped.
QString stripAnsi(const QString& text);
QString tidyOutput(const QByteArray& raw, int maxLines = kTailLines);

// What one command of a merge check has printed so far, for the drawer's
// last line and Show output: its last `cap` bytes, the rest dropped from the
// front. Bytes as they came; what's shown is tidied (tidyOutput), so it's
// always plain text.
constexpr qsizetype kStepOutputBytes = 200 * 1024;
class StepOutput {
public:
    explicit StepOutput(qsizetype cap = kStepOutputBytes) : m_cap(cap) {}
    void append(const QByteArray& more);
    void clear();
    QByteArray bytes() const { return m_bytes; }
    // Bytes dropped from the front to keep within the cap.
    qint64 dropped() const { return m_dropped; }
    // All that's kept, tidied; once some was dropped, from the first whole
    // line kept (or, in a line longer than 4 KB, the first whole character).
    QString text() const;
    // The last line with anything on it (a line redrawn with \r: as last
    // drawn), at most kStepLineChars; empty before any.
    QString lastLine() const;

private:
    qsizetype m_cap;
    QByteArray m_bytes;
    qint64 m_dropped = 0;
};
constexpr int kStepLineChars = 300;

// When a line that changes as output comes may be sent again: at most once
// per `intervalMs`, so a command printing thousands of lines a second sends
// one a second. Told each time output arrives (at `nowMs`), it says to send
// it now, to look again after waitMs() (once, however much more arrives
// meanwhile), or nothing.
class LineThrottle {
public:
    explicit LineThrottle(qint64 intervalMs = 1000) : m_interval(intervalMs) {}
    enum Act { Nothing, Now, Later };
    Act arrived(qint64 nowMs);
    // The look Later asked for: call at or after `nowMs + waitMs()`. True:
    // send it now.
    bool due(qint64 nowMs);
    // How long until a Later is due, from `nowMs`.
    qint64 waitMs(qint64 nowMs) const;
    bool pending() const { return m_pending; }
    // A new command: the next output sends at once.
    void reset();

private:
    qint64 m_interval;
    qint64 m_sentMs = -1;
    bool m_pending = false;
};

// TimedOut: it ran past timeoutSeconds (time it spent waiting for a lock
// not counted). WaitTimedOut: it waited for a lock past lockWaitSeconds and
// was stopped: a busy checkout, not something in the change to fix.
enum class State { Queued, Running, Passed, Failed, TimedOut, Cancelled, WaitTimedOut };
QString stateName(State s);
// Whether a check that ended so says something about the code: failed or
// ran too long. Waiting too long for a lock doesn't, so it isn't handed to
// an agent to fix.
bool repairable(State s);
// Didn't pass: failed, timed out, or gave up waiting.
bool failedState(State s);

struct CheckResult {
    QString name;
    QString command;
    State state = State::Queued;
    int exitCode = -1;
    qint64 durationMs = 0;  // from start to end, waits included
    QString outputTail = {};
    qint64 lockWaitMs = 0;  // of durationMs, how long it waited for a lock
    QString lockName = {};  // the lock it waited for last ("build/.lock")
    bool waiting = false;   // running, and waiting for lockName now
    QString reason = {};    // how it ended, when that needs saying (a timeout)
    // It passed, and said it had nothing to run (kUnchangedMarker).
    bool unchanged = false;
    // Failing tests read from its output (Command::tests), when that format
    // is known; safe identifiers only.
    QStringList tests = {};
    // The replay of one failing test (Command::replay): the test, and how
    // it ended (Queued: none ran; Running: running now).
    QString replayTest = {};
    State replayState = State::Queued;
    int replayExitCode = -1;
    qint64 replayDurationMs = 0;
    QString replayTail = {};
    // Why it failed and wasn't replayed (replayUnavailable).
    QString replayNote = {};
};
// A check that passed without running anything, because nothing it covers has
// changed since it last passed, says so with this as the last line it prints
// (docs/queue.md, "Checks that had nothing to run"). Last, so that a check
// which goes on to run something after such a step isn't taken for one.
inline constexpr char kUnchangedMarker[] = "cortland-check: unchanged since last pass";
// Whether `output` (tidied) ends with that line, blank lines aside.
bool saysUnchanged(const QString& output);
// How a check ended, as evidence: "passed", "exit" (a non-zero exit code),
// "crashed" (a signal, or it couldn't start), "timeout", "wait_timeout",
// "cancelled"; empty while it hasn't ended.
QString exitKind(State s, int exitCode);
// Failed, and its one failing test passed when replayed alone: a suspected
// intermittent failure. Evidence of that, never a pass: it still failed.
bool intermittent(const CheckResult& c);
// Whether it goes to an agent to fix: it failed or ran too long, and isn't
// a suspected intermittent failure (nor a wait for a lock that gave up).
bool repairable(const CheckResult& c);

// The failing tests named in a command's output, in a known `format`
// ("qtest"), in order and once each; empty for an unknown format. Only safe
// identifiers (safeTestId) are returned.
QStringList failingTests(const QString& output, const QString& format);
// A test name that can be handed to a replay: letters, digits and _, in
// parts joined by "::", at most 200 characters.
bool safeTestId(const QString& id);
// Why a failed check can't be replayed; empty when it can (exactly one safe
// failing test, a replay command, a plain failure: not a timeout or a crash).
QString replayUnavailable(const Command& command, const CheckResult& c);

// Output with secrets masked: values of the environment's variables whose
// names say they're secret (TOKEN, SECRET, PASSWORD, KEY, ...), and
// "password=...", "Authorization: ..." and the like.
QString redact(const QString& text, const QProcessEnvironment& env);
// A fingerprint of what in the environment can change a check's result:
// a sha256 over the values of a fixed list of variables (PATH, LANG, CC,
// QT_QPA_PLATFORM, ...). `keys` gets which of them were set. No value is
// kept, so a secret in one is never recorded.
QString environmentFingerprint(const QProcessEnvironment& env, QStringList* keys = nullptr);
// A fingerprint of what the checks run: each command (name, run, tests,
// replay), the timeout and the lock budget.
QString configFingerprint(const QList<Command>& commands, int timeoutSeconds, int lockWaitSeconds);

// Whether one `narrow` check covers everything a checkout changed.
struct Narrowed {
    bool ok = false;
    QString why;  // not ok: what wasn't shown
    NarrowRule rule;
    QString base;
    QString head;
    int files = 0;  // changed since the base
};
QVariantMap toVariant(const Narrowed& n);
// Looks at all that differs from the commit `base` (a full id) in `root`:
// committed, staged, unstaged and untracked, a rename as both its paths. Ok
// only when every path is in one rule's folders and that rule's check is an
// executable file of `base` that the change leaves alone. Not ok whenever
// that can't be shown: no base or HEAD not made from it, nothing changed, a
// link or a nested repository in the change, index entries git was told to
// overlook, a git call that failed, or `fileRoot` (where the verify.toml was
// read) being this checkout without the file being the base's own.
// Runs git in `root`, off the GUI thread; not for a checkout whose git config
// a sandboxed agent can write.
Narrowed narrowFor(const QString& root, const QString& base, const QList<NarrowRule>& rules, const QString& fileRoot);

// What a run's results are for, kept with them: the commit checked out and
// the working tree (a git tree id of every file, uncommitted ones included)
// when the run started and when it ended, and fingerprints of the commands
// and the environment. Empty revision or tree: unknown (a sandboxed agent's
// checkout isn't read from out here).
struct Evidence {
    QString revision;
    QString tree;
    QString revisionAfter;
    QString treeAfter;
    // The revision or tree at the end isn't what it was at the start: the
    // results are for neither, and are stale.
    bool inputsChanged = false;
    QString config;
    QString environment;
    QStringList environmentKeys;
    qint64 startedMs = 0;
    // Only a `narrow` check ran (toVariant(Narrowed)); empty: every command.
    QVariantMap narrow = {};
};
QVariantMap toVariant(const Evidence& e);
// How a check ended, in words, when that takes more than its state: a
// timeout's budget and what of it was waiting, a wait that gave up.
QString endReason(const CheckResult& c, int timeoutSeconds, int lockWaitSeconds);

// The prompt that hands failures to an agent: each failed or timed-out
// command with its exit code and the tail of its output, at most
// `maxLines` lines of output across all of them. Empty when none failed.
// A check that gave up waiting for a lock is left out: there's nothing in
// the code to fix. So is a suspected intermittent failure (intermittent):
// it goes to the person, not back to the agent to "fix".
QString failurePrompt(const QList<CheckResult>& checks, int timeoutSeconds, int maxLines = kPromptLines);

// Whether a run whose checks failed is handed to the agent on its own,
// given how many consecutive automatic rounds that agent has had.
bool shouldAutoSend(const Settings& s, int roundsSoFar);

// What sandboxedArgs needs of a pane's own bwrap arguments, to keep once the
// pane is gone: its mounts and the hosts it was limited to, without its
// environment or its program. Empty when
// they aren't bwrap's.
QStringList sandboxMounts(const QStringList& paneArgs);
// bwrap arguments for running `sh -c command` in `root` inside the same
// sandbox as a pane, from the pane's own bwrap arguments: its mounts and
// environment, with --chdir set to root. When the pane may reach only listed
// hosts (Sandbox::listedHosts), the command goes through `net`, a proxy with
// that same list; without one it has no network at all. Empty (and `error` set) when root
// isn't inside the pane's sandbox workspace or the arguments aren't bwrap's.
QStringList sandboxedArgs(const QStringList& paneArgs, const QString& sandboxRoot, const QString& root,
                          const QString& command, QString* error = nullptr,
                          const Sandbox::ListedNetwork* net = nullptr);

QVariantMap toVariant(const CheckResult& c);
// A check as cortland-ctl verify prints it (snake_case keys), from toVariant.
QJsonObject checkJson(const QVariantMap& check);
// A run's evidence as cortland-ctl verify prints it, from toVariant.
QJsonObject evidenceJson(const QVariantMap& evidence);
// A run's results (VerifyModel::runForPane, runNarrow) as verify_run answers them.
QJsonObject resultJson(const QVariantMap& result);
// VerifyModel::runBaseline's result as verify_baseline answers it: {status,
// passed, failed, checks (checkJson), evidence (evidenceJson, plus clean,
// clean_after and sandboxed)}.
QJsonObject baselineJson(const QVariantMap& result);

} // namespace verify

// The checks of every repository root the window has seen: what runs, the
// question about a fetched verify.toml, the results, and handing failures to
// the agent. One run per root at a time; a turn finishing while one runs
// cancels it and starts again.
//
// The question: when a repository's verify.toml came from a remote and has
// no answer, the root joins a queue and `prompt` describes the first one; the
// window shows it as a dialog, one at a time. It's asked when a turn there
// finishes (unless dismissed this turn), and when Run checks, cortland-ctl
// verify or Review… needs it. The answers:
//   Allow once   - runs until the next turn finishes, then asks again.
//   Always allow - saved for this content; a change to the file asks again.
//   Don't run    - saved for this content: no checks, no question, until the
//                  file changes (Change… in the changes pane asks again).
//   dismiss      - Escape / closing it: nothing runs, and it asks again
//                  when the next turn finishes.
class VerifyModel : public QObject {
    Q_OBJECT
    // Bumped on every change, for QML bindings on stateFor.
    Q_PROPERTY(int revision READ revision NOTIFY changed)
    // Panes whose last checks failed: {paneId: true}.
    Q_PROPERTY(QVariantMap failedPanes READ failedPanes NOTIFY changed)
    // Each pane's checks, for the Agents panel: {paneId: "running" | "passed"
    // | "failed"}; panes whose turn hasn't been checked aren't in it.
    Q_PROPERTY(QVariantMap paneChecks READ paneChecks NOTIFY changed)
    // The question to show now: {root, repoName, file, commands, remote,
    // hash, note}; empty when nothing waits for an answer.
    Q_PROPERTY(QVariantMap prompt READ prompt NOTIFY changed)

public:
    struct PaneInfo {
        QString id;
        QString directory;
        QString root;  // the repository or worktree root it is in
        bool sandboxed = false;
        QString sandboxRoot;
        QStringList sandboxArgs;
        bool runsAgent = false;
        QString label;
    };
    struct Environment {
        // The [verify] table of config.toml.
        std::function<QVariantMap()> globalTable;
        // Every open pane.
        std::function<QList<PaneInfo>()> panes;
        std::function<bool(const QString& paneId, const QString& text)> sendToAgent;
        std::function<void(const QString& text)> copyToClipboard;
        // The window works on a remote host: its files aren't here.
        std::function<bool()> isRemote;
        // bwrap's path; empty when it isn't installed.
        std::function<QString()> bwrapPath;
        // The pane's checks wait: it's a task's worker that hasn't reported.
        std::function<bool(const QString& paneId)> holds;
        // cortlandd's model, for sessions with no pane: headless_auto_send
        // decides about sending, and only to the agent whose turn it was.
        bool headless = false;
        // The environment commands run in ("KEY=VALUE"); this process's when
        // unset or empty.
        std::function<QStringList()> commandEnvironment = {};
        // The working tree's fingerprint: a git tree id of every file as it is
        // now, the real index untouched; empty when it can't be had. Called
        // off the GUI thread when a run starts. A run whose fingerprint and
        // commands match the last run that passed reuses its results instead
        // of running anything. Unset: every run runs.
        // It's taken again (with the commit checked out, git rev-parse HEAD)
        // once the commands have run: a run during which either changed is
        // stale (Evidence::inputsChanged), and kept for nothing.
        std::function<QString(const QString& root)> fingerprint = {};
        // Where a verify.toml came from (verify::provenance when unset).
        // Called off the GUI thread. For tests.
        std::function<verify::Provenance(const QString& fileRoot)> provenance = {};
        // Whether another process (cortlandd) checks a pane's turns in this
        // checkout: here, only what the person asks for runs.
        std::function<bool(const QString& root)> elsewhere = {};
        // cortlandd's model: this session is in a tab (a queue worker), so
        // auto_send decides about sending, as for any pane.
        std::function<bool(const QString& paneId)> inTab = {};
    };

    explicit VerifyModel(QObject* parent = nullptr, const QString& trustPath = {});
    ~VerifyModel() override;
    void setEnvironment(const Environment& e) { m_env = e; }

    int revision() const { return m_revision; }
    QVariantMap failedPanes() const;
    QVariantMap paneChecks() const;
    QVariantMap prompt();
    // A pane's checks in full, for a headless worker's inbox row: {state,
    // tries, root, trigger, reason}, or empty when there's nothing to say.
    // state: "running"; "passed"; "fixing" (failed, and sent back to the
    // agent); "failed" (and nothing more is sent); "approval" (the
    // verify.toml came from a remote and hasn't been allowed); "error" (they
    // can't run: `reason`). `tries` counts the runs after turns, up to the
    // one shown, since the checks last passed.
    QVariantMap paneStatus(const QString& paneId) const;

    // A root's checks: {root, status, reason, commands, file, checks, running,
    // stale, passed, failed, repairable (of failed, those an agent can fix), pane, note, trigger, runs, source, inherited,
    // evidence (verify::Evidence: what the shown checks ran on)}.
    // `runs` names the commands Run checks runs; `source` is where they're
    // defined: "file" (`file`, which is the main checkout's when `inherited`)
    // or "config" (config.toml); empty with none. status is "off" (nothing
    // to run), "checking" (looking up, off the GUI thread, whether the
    // repository's verify.toml was made here or fetched: nothing runs yet, and
    // a turn, Run checks or cortland-ctl verify meanwhile waits for it),
    // "untrusted" (the repository's verify.toml waits for an answer:
    // `commands` lists what would run, `asked` whether the dialog is up or
    // queued), "declined" (Don't run), "error" (verify.toml doesn't parse),
    // "unavailable" (`reason` says why), "idle" (never ran), "running" or "done".
    Q_INVOKABLE QVariantMap stateFor(const QString& root);
    // Re-reads a root's settings (the changes pane calls it when it shows).
    Q_INVOKABLE void refresh(const QString& root);
    // Re-reads every root's settings (config.toml changed).
    void reloadAll();
    // Run checks now (the button). False when they can't run (status says why).
    Q_INVOKABLE bool run(const QString& root);
    // The dialog's answers, for the content it showed (`hash`): when the file
    // has changed since, nothing is decided and the dialog shows the new
    // content instead.
    Q_INVOKABLE void allowOnce(const QString& root, const QString& hash);
    Q_INVOKABLE void allowAlways(const QString& root, const QString& hash);
    Q_INVOKABLE void deny(const QString& root, const QString& hash);
    // Escape: nothing runs; asked again when the next turn finishes.
    Q_INVOKABLE void dismiss(const QString& root);
    // Shows the question again (Review… / Change…).
    // `answerOnly`: for checks that run elsewhere (a headless worker's, in
    // cortlandd), so an answer is saved and nothing runs here.
    Q_INVOKABLE void review(const QString& root, bool answerOnly = false);
    Q_INVOKABLE void sendFailures(const QString& root);
    Q_INVOKABLE void clearNote(const QString& root);

    // TurnCoordinator::turnFinishedWithChanges.
    // A worker that hasn't reported yet (Environment::holds) is still building
    // and testing in this checkout: its turn marks the results stale, and the
    // checks wait for releaseHeld.
    void turnFinished(const QString& paneId, const QString& root);
    // The same for a pane whose checks run elsewhere: nothing runs, and the
    // results shown here are stale.
    void turnFinishedElsewhere(const QString& root);
    // A turn ended, with changes or not (TurnCoordinator::turnChecked): starts
    // the pane's held checks once it has reported, unless a run since covers them.
    void releaseHeld(const QString& paneId);

    // cortland-ctl verify: runs the checks for the pane's root (or joins the
    // run in progress). `done` gets {ok, error}, or without `wait` "running"
    // once the commands start; with `wait`, or when the last passing run's
    // results are reused (`reused`), the results.
    void runForPane(const QString& paneId, bool wait, std::function<void(const QVariantMap& result)> done);

    // The pane's checks as a queue item's, narrowed (verify::narrowFor against
    // `base`, its pinned commit): the one `narrow` check runs instead of the
    // commands, and `done` gets what runForPane gives with `wait`. Nothing
    // runs, and `done` gets {ok: false, error}, whenever the change isn't
    // shown to be covered now; the caller then asks for the full checks.
    // It's looked at again when the check ends: no longer covered, or on
    // another commit, the result is stale (Evidence::inputsChanged). Full
    // checks asked for meanwhile (runForPane) run after it, not joined to it.
    void runNarrow(const QString& paneId, const QString& base, std::function<void(const QVariantMap& result)> done);

    // The pane is gone: its run is stopped, its process group killed (unless
    // it's for other headless workers too), and everything kept about it dropped.
    void paneClosed(const QString& paneId);
    // Stops every run (the process is ending); `why` answers whoever waits.
    void stopAll(const QString& why);
    // Tries again what waits for an answer about a verify.toml, after one was
    // saved by another process.
    void recheckAnswers();
    // A run, or a finished turn still to be checked.
    bool busy() const;
    // What's known about a pane's checks, to move them to another process
    // (cortlandd's --takeover, or to a window that keeps the session as a
    // tab): its result, its counts, and whether a run is due there.
    QVariantMap savePane(const QString& paneId) const;
    void restorePane(const QString& paneId, const QVariantMap& saved);

    // Commands from an agent's proof (proof.h: a "command" part's `run`),
    // run as the checks run: in `root` through `sh -c`, with the checks'
    // environment, in their own process group, in `paneId`'s sandbox when it
    // is sandboxed (or another sandboxed pane works in that checkout), never
    // outside it. One after another, each stopped after `timeoutSeconds`.
    // They come from the agent, so they're treated like a fetched
    // verify.toml's commands, but there's no question to ask: unsandboxed,
    // the agent could run them itself; sandboxed, they run where it does.
    // `done` gets one Ran per command (output capped by proof::capOutput);
    // "error" ones, with `note` saying why, when they can't run here. A newer
    // call for the same pane stops this one, and `done` isn't called for it;
    // a pane closing or stopAll ends it with "error".
    // A proof run and the checks never run at once in one checkout (they
    // share its build output): a run that comes while that checkout's checks
    // run waits, and starts when they finish (passed, failed or stopped);
    // `waiting` gets true then, and false as its commands start. Checks that
    // start while a run is going wait for it the same way. Other checkouts
    // aren't held up.
    using ProofDone = std::function<void(const QList<proof::Ran>& results)>;
    using ProofWaiting = std::function<void(bool waiting)>;
    // `files`: where each command's whole output goes as it comes
    // (OutputFile, prooffiles::commandFiles); without one, or for an empty
    // path, only what a Ran has is kept.
    // `sender`, for a proof run again (proofagain.h): the pane as it was when
    // it sent the proof. Its sandbox is the one used, whether or not that
    // pane is still here, and `paneId` is only a name for the run.
    void runProofCommands(const QString& paneId, const QString& root, const QStringList& commands,
                          int timeoutSeconds, ProofDone done, ProofWaiting waiting = {},
                          const std::optional<PaneInfo>& sender = {}, const QStringList& files = {});
    // Stops a pane's proof commands and screenshots, going or waiting; their
    // `done` isn't called.
    void dropProof(const QString& paneId);
    // An open pane, as Environment::panes has it.
    std::optional<PaneInfo> paneInfo(const QString& paneId) const;
    // A queue item's checks, run once more on its pinned base commit, to
    // tell a new failure from one the base has too (queue.h, "Comparing
    // failures with the pinned base"). `dir` is a disposable detached
    // worktree of that commit, which the caller made and removes. What runs is
    // what `paneId`'s checkout runs (config.toml's [verify], and its
    // verify.toml only when that may run: untrusted, declined or still being
    // looked up, nothing runs and `done` gets why), its first `through`
    // commands in order, each as its checks would: in `paneId`'s sandbox
    // (with `dir` bound into it, its .git file read-only) or plain sh, with
    // the checks' environment, timeout and lock budget. Nothing is replayed,
    // reused, kept or sent to anyone, and nothing it does is a run of any
    // root's checks. `done` gets {ok: false, error}, or {ok: true, status:
    // "done", checks (toVariant), passed, failed, evidence: {revision, clean,
    // revision_after, clean_after, inputs_changed, config, environment,
    // environment_keys, started_ms, sandboxed}}: `clean` when the checkout
    // had no changes (untracked files too) as they started. A newer call for
    // the same `dir` replaces this one, which gets an error. `narrow`: the
    // item's failure was that `narrow` rule's check (NarrowRule::check), so
    // it's what runs there too, in place of the commands.
    using BaselineDone = std::function<void(const QVariantMap& result)>;
    void runBaseline(const QString& paneId, const QString& dir, int through, BaselineDone done,
                     const QString& narrow = {});
    // Every check on accepted work combined with its target (docs/queue.md,
    // "Merge readiness"), in `dir`: a disposable detached worktree of that
    // commit, the caller's to make and remove. No pane: its work is accepted,
    // so its worker's is gone. What runs is what `dir` itself may run (its
    // verify.toml, or the main checkout's, only once that's allowed), in
    // `sandboxArgs` (bwrap's, with `dir` as the workspace; empty: plain sh).
    // As runBaseline otherwise: its evidence, answers and stopBaseline.
    // `step`, when given, hears each command as it starts: its name, its
    // 1-based place and how many there are (runBaseline's never do).
    using BaselineStep = std::function<void(const QString& name, int index, int count)>;
    // `output`, when given, hears that the running command printed more
    // (as often as it comes: the caller throttles); candidateLine and
    // candidateOutput say what.
    using BaselineOutput = std::function<void()>;
    void runCandidate(const QString& dir, const QStringList& sandboxArgs, BaselineDone done, BaselineStep step = {},
                      BaselineOutput output = {});
    // What the command runCandidate's run in `dir` is running has printed
    // so far (its last kStepOutputBytes), secrets redacted, as plain text:
    // its last line, or all of it (`cut`: the start was dropped). Empty
    // when none runs there.
    QString candidateLine(const QString& dir) const;
    QString candidateOutput(const QString& dir, bool* cut = nullptr) const;
    // Stops the base run in `dir`: its `done` gets `why`. False when none ran.
    bool stopBaseline(const QString& dir, const QString& why);
    bool runningBaseline(const QString& dir) const;
    // Stops every base run (the cortlandd that asked for them went away).
    void stopBaselines(const QString& why);

    // Running or waiting.
    bool runningProof(const QString& paneId) const { return m_proofRuns.contains(paneId); }
    bool proofWaiting(const QString& paneId) const;

    // A proof's screenshot parts (proof.h: a "screenshot" part's `steps`),
    // through proofsite::Shoot: the repository's `[proof] serve` starts in
    // `root` as a proof command would (its sandbox, its environment, plus
    // CORTLAND_PROOF=1), `[proof] url` is waited for, and a headless
    // Chromium-family browser runs the steps. One pane's at a time (sites
    // share a port): the rest wait their turn. `done` gets one Ran per part;
    // "error" ones, with `note`, when there's no browser, the site doesn't
    // start, or it can't run here. A newer call for the same pane replaces
    // this one, and `done` isn't called for it; a pane closing or stopAll
    // ends it with "error".
    // The serve that starts, its url and serve_timeout are always the
    // `[proof]` of the verify.toml whose answer was looked at (read when it
    // was), never `config`'s: a file that changes on the way (a pull while
    // the checks run) can't slip in a command nobody allowed. `config` only
    // says what the caller read; it may be out of date. `sender` as in
    // runProofCommands.
    void runProofShots(const QString& paneId, const QString& root, const QList<QList<proof::Step>>& parts,
                       const proof::Config& config, ProofDone done, const std::optional<PaneInfo>& sender = {},
                       const QString& log = {});
    // Running, waiting its turn, or waiting for the verify.toml's answer.
    bool runningShots(const QString& paneId) const;

    // Why `[proof] serve` can't start in `root` now: its verify.toml came
    // from a remote and hasn't been allowed (or was declined), or doesn't
    // parse; empty when it may (or there's no serve). It takes the checks'
    // answer, as its commands do. `checking`, when given, is set while
    // that's still being looked up (nothing is refused yet). The file is
    // read as it is now, even while the checks run on what they started
    // with. `approved`, when given, gets that file's `[proof]` (empty with
    // no file), which is what may start when nothing is refused.
    QString siteRefusal(const QString& root, bool* checking = nullptr, proof::Config* approved = nullptr);

    // Try it, on the proof card: the site started the same way and left
    // running for the person; `done` once `url` answers (ok, the URL) or
    // it can't (the error). Stopped by stopProofSite, the pane closing,
    // stopAll, or after two hours.
    using SiteDone = std::function<void(bool ok, const QString& url, const QString& error)>;
    void startProofSite(const QString& paneId, const QString& root, const proof::Config& config, SiteDone done);
    // False when none ran for the pane.
    bool stopProofSite(const QString& paneId);
    bool proofSiteRunning(const QString& paneId) const;

    // How far the run going in `root` is: {passed, failed, total}, or {} with
    // none going. Counts only, never which checks.
    QJsonObject progress(const QString& root) const;

    // For tests.
    bool isRunning(const QString& root) const;
    // How long screenshots and Try it wait for a verify.toml's lookup.
    void setCheckWaitMs(int ms) { m_checkWaitMs = ms; }
    int autoRounds(const QString& paneId) const { return m_autoRounds.value(paneId); }

    enum class Trigger { Turn, Manual, Control };

signals:
    void changed();
    // A run ended with every command finished (not cancelled).
    void finished(const QString& root, const QVariantMap& state);
    // Failures went somewhere; `note` says where.
    void handedOff(const QString& root, const QString& note);
    // An answer couldn't be saved to the trust file; `message` says why.
    void trustSaveFailed(const QString& root, const QString& message);
    // An answer about a verify.toml is in the trust file: cortlandd may have
    // checks waiting for it.
    void trustAnswered();

private:
    struct Run;
    class Job;
    struct ProofRun;
    struct BaselineRun;
    void startBaselineCommand(const QString& dir);
    void endBaseline(const QString& dir, const QVariantMap& result);
    // How code an agent wrote runs in a checkout: plain `sh`, or bwrap with
    // a sandboxed pane's arguments.
    struct Launch {
        QString program;
        QStringList sandboxArgs;
        QString sandboxRoot;
    };
    // The turn's pane when it is sandboxed, else any sandboxed pane in this
    // checkout; plain sh otherwise. False, with `error`, when it can't run.
    // `sender` stands for the turn's pane when given.
    bool launchFor(const QString& paneId, const QString& root, Launch* out, QString* error,
                   const std::optional<PaneInfo>& sender = {}) const;
    struct Root;
    // Runs `r`'s first `through` commands in `dir`, a disposable worktree;
    // stopped when `paneId`, if any, closes.
    void beginBaseline(const QString& paneId, const Root& r, const QList<verify::Command>& commands,
                       const QString& dir, const Launch& launch, int through,
                       BaselineDone done, BaselineStep step = {}, BaselineOutput output = {});
    // runCandidate's, until its verify.toml's lookup is done.
    struct Candidate {
        quint64 id = 0;
        QStringList sandboxArgs;
        BaselineDone done;
        BaselineStep step;
        BaselineOutput output;
    };
    QHash<QString, Candidate> m_candidates;  // by dir
    void pollCandidate(const QString& dir, quint64 id, int msLeft);
    // A disposable worktree's settings, dropped with it.
    void forgetRoot(const QString& dir);
    void startProofCommand(const QString& paneId);
    // Whether `root`'s checks have a run (started or queued), or a proof run
    // there is going (not waiting).
    bool checksRunning(const QString& root) const;
    bool proofRunGoing(const QString& root) const;
    // After `root`'s checks or a proof run there ended: what waited for it
    // starts, later in the event loop (a new run may start first).
    void checksEnded(const QString& root);
    void proofRunEnded(const QString& root);
    struct ShotRun;
    // How `[proof] serve` starts for a pane: false, with `error`, when it can't.
    bool serveOptions(const QString& paneId, const QString& root, const proof::Config& config,
                      proofsite::ServeOptions* out, QString* error,
                      const std::optional<PaneInfo>& sender = {}) const;
    void startShots();
    // Runs `then` once root's verify.toml is no longer being looked up
    // (provenance), or `timedOut` after m_checkWaitMs. One wait per `key`
    // ("shots:<pane>", "site:<pane>"): a newer one drops the older, and so
    // does dropWaits.
    void whenChecked(const QString& key, const QString& root, std::function<void()> then,
                     std::function<void(const QString& why)> timedOut);
    void pollChecked(const QString& key, quint64 generation, const QString& root, int msLeft);
    static QString checkTimedOutText();
    // Drops a pending wait: with `why`, it's answered with that (as an
    // error); without, quietly (it was replaced or stopped).
    void dropWait(const QString& key, const QString& why = {});
    // Every pending wait of a pane (every pane's when empty), answered with `why`.
    void dropWaits(const QString& pane, const QString& why);
    // Ends a pane's screenshots (every pane's when empty): "error" with `why`.
    void endShots(const QString& paneId, const QString& why);
    // Ends a pane's proof run: what hasn't run is "error" with `why`.
    void endProofRun(const QString& paneId, const QString& why);
    // What the commands run with ("KEY=VALUE" from the environment, or this
    // process's), plus NO_COLOR and CORTLAND_VERIFY.
    QProcessEnvironment commandEnvironment() const;
    struct Root {
        QString root;
        QString repository;
        verify::Settings settings;
        QString status = "off";
        QString reason;
        QString fileHash;       // the verify.toml content the status is for
        QStringList fileCommands;  // for the prompt
        QString fileServe;         // its [proof] serve, which needs the same answer as its commands
        bool fromFile = false;
        QString fileRoot;       // the checkout the verify.toml is in (repoFileRoot)
        QString remote;         // where a fetched file came from
        QString onceHash;       // Allow once: until the next turn finishes
        QString dismissedHash;  // dismissed: until the next turn finishes
        QString localHash;      // content found to be made here (provenance)
        QString checkedHash;    // content whose provenance was looked up
        QString checkingHash;   // content whose provenance is being looked up
        // What waits for the lookup: a finished turn (its pane), Run checks,
        // Review…, cortland-ctl verify calls.
        bool pendingTurn = false;
        QString pendingTurnPane;
        bool pendingRun = false;
        bool pendingReview = false;
        QList<std::function<void()>> pendingControl;
        bool answerOnly = false;  // the answer is for checks run elsewhere
        QString promptNote;     // shown in the dialog (the file changed)
        QList<verify::CheckResult> checks;
        int checksTimeout = verify::kDefaultTimeoutSeconds;
        QString pane;           // whose turn it was
        // Headless: workers whose reported turns the run (or what keeps it from
        // starting) is for. Those in one checkout share it, `pane` among them.
        QStringList due;
        Trigger trigger = Trigger::Manual;
        int changeSeq = 0;      // turns that changed files
        int ranSeq = -1;        // the changeSeq the shown checks are for
        qint64 finishedMs = 0;  // when the shown checks finished (epoch ms); 0 for never
        QString note;
        std::unique_ptr<Run> run;
        QList<std::function<void(const QVariantMap&)>> waiters;
        // cortland-ctl verify without --wait, until the run's fingerprint is
        // known: then it gets "running", or the reused results.
        QList<std::function<void(const QVariantMap&)>> startWaiters;
        // Asked for while a narrowed run was going: started when it ends.
        QList<std::function<void()>> afterNarrow;
        // The last run that passed, for reuse while nothing has changed. Set
        // when a run passes; dropped when commands start running.
        struct LastPass {
            QString tree;
            QList<verify::Command> commands;
            QList<verify::CheckResult> checks;
            int timeoutSeconds = verify::kDefaultTimeoutSeconds;
            verify::Evidence evidence;
        };
        std::optional<LastPass> lastPass;
        verify::Evidence evidence;  // what the shown checks are for
        bool reused = false;  // the checks shown are the last pass's, run again for nothing
    };

    Root& load(const QString& root);
    // What a verify.toml's answer is for this content: "trusted", "checking"
    // (its provenance lookup is started if it isn't running), "untrusted"
    // or "declined".
    QString trustFor(Root& r, const verify::RepoFile& file, const QString& fileRoot);
    bool start(Root& r, const QString& paneId, Trigger trigger, QString* error = nullptr,
               const verify::Narrowed* narrow = nullptr);
    void startAfterNarrow(Root& r);
    void cancel(Root& r);
    void startNext(const QString& root);
    // One run per checkout at a time, in any process: a run begins once it
    // has the checkout's lock (runLockPath), until when it's queued.
    void beginRun(const QString& root, quint64 runId);
    QString runLockPath(const QString& root) const;
    bool elsewhere(const QString& root) const { return m_env.elsewhere && m_env.elsewhere(root); }
    static QString lockNote();
    // The run's fingerprint is known: reuse the last pass, or run the commands.
    void fingerprinted(const QString& root, quint64 runId, const QString& tree, const QString& revision);
    // Every command ran: the tree is looked at again, then complete().
    void finishRun(Root& r);
    // A failed command's one failing test runs again alone (Command::replay).
    bool startReplay(Root& r, int index, const QString& test);
    void finishCommand(const QString& root, int index, verify::State state, int exitCode);
    void complete(Root& r);
    void completeHeadless(Root& r, bool failed);
    // The finished run's result, for one pane.
    void record(Root& r, const QString& pane, bool failed);
    // A turn's result for these headless workers; with `send`, r.pane is told.
    void settle(Root& r, const QStringList& panes, bool failed, bool send);
    // Hands a turn's failures to r.pane, within the round limit.
    void autoSend(Root& r);
    static QString staleNote();
    bool holding(const QString& paneId) const;
    // Answers waiting cortland-ctl verify --wait calls when no run follows.
    void failWaiters(Root& r);
    QVariantMap stateOf(const Root& r) const;
    void ask(Root& r);
    // The provenance lookup for `hash` ended: record it and do what waited.
    void checked(const QString& root, const QString& hash, const verify::Provenance& p);
    void afterTurn(Root& r, const QString& paneId);
    void checkTurn(const QString& paneId, const QString& root, bool changed);
    // The root the dialog answered, still showing `hash`; null (and the
    // dialog updated) when the file changed since.
    Root* answering(const QString& root, const QString& hash);
    QString deliver(Root& r, bool automatic);
    void bump();

    Environment m_env;
    std::unique_ptr<verify::TrustStore> m_trust;
    QHash<QString, Root*> m_roots;
    QHash<QString, std::shared_ptr<ProofRun>> m_proofRuns;  // by pane
    QHash<QString, std::shared_ptr<BaselineRun>> m_baselines;  // by dir
    QList<std::shared_ptr<ShotRun>> m_shotRuns;  // in turn; the first may be running
    QHash<QString, QPointer<proofsite::Server>> m_sites;  // Try it, by pane
    // Screenshots and Try it waiting for a verify.toml's lookup, by
    // whenChecked's key: its generation, and how to answer it if it's dropped.
    struct CheckWait {
        quint64 generation = 0;
        QString pane;
        std::function<void()> then;
        std::function<void(const QString& why)> fail;
    };
    QHash<QString, CheckWait> m_checkWaits;
    quint64 m_nextWait = 0;
    int m_checkWaitMs = 30000;
    QHash<QString, QString> m_held;    // roots with checks to run, by the pane they wait for
    QHash<QString, int> m_autoRounds;  // consecutive automatic sends per pane
    quint64 m_nextRunId = 0;
    QSet<QString> m_failedPanes;
    struct PaneResult {
        bool passed = false;
        bool sent = false;  // failed, and the agent was told
        int tries = 1;
        QString root;
        QString trigger;
        int triesBefore = 0;  // m_tries, which passing resets
    };
    QHash<QString, PaneResult> m_paneResults;
    QHash<QString, int> m_tries;  // runs after turns since the pane's checks passed
    QStringList m_askQueue;                 // roots waiting for an answer
    int m_revision = 0;
};
