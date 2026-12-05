#pragma once

#include <QByteArray>
#include <QElapsedTimer>
#include <QHash>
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
class QTimer;

// Per-project checks: after an agent turn that changed files, Cortland runs
// the project's test and lint commands in the repository (or worktree) and
// shows the results in the changes pane, where failures can go back to the
// agent.
//
// Where the commands come from:
//   - config.toml `[verify]`: commands, timeout_seconds, auto_send,
//     max_auto_rounds. These are the person's own and run without asking.
//   - `.cortland/verify.toml` in the repository, with the same keys at the
//     top level or under `[verify]`. Its `commands` replace the global list
//     for that repository. A repository's file runs code on this machine, so
//     it never runs until the person allows it, and allowing is for that exact
//     content: any change to the file (an agent editing it, a pull) asks
//     again. Allowed hashes live in $XDG_STATE_HOME/cortland/verify-trust.json,
//     keyed by the main repository (its worktrees share the answer).
//
// `commands` is a list whose entries are either a shell string, named after
// its first word ("cargo test" is "cargo"), or an inline table naming it:
//   commands = ["cargo test", { name = "lint", run = "cargo clippy -- -D warnings" }]
//
// Each command runs through `sh -c` with the root as its directory, one after
// another, all of them whatever the earlier ones did.
namespace verify {

struct Command {
    QString name;
    QString command;
    bool operator==(const Command&) const = default;
};

struct Settings {
    QList<Command> commands;
    int timeoutSeconds = 600;
    bool autoSend = false;
    int maxAutoRounds = 2;
    bool hasCommands = false;  // the source set `commands` (possibly empty)
};

constexpr int kDefaultTimeoutSeconds = 600;
constexpr int kTailLines = 200;
constexpr int kPromptLines = 150;
// Output kept per command while it runs (the tail is cut from this).
constexpr int kMaxOutputBytes = 512 * 1024;

// The commands list: strings and {name, run} tables; duplicate names get
// " 2", " 3". Entries that are neither, or are empty, are skipped.
QList<Command> parseCommands(const QVariant& list);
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
};
QString repoFilePath(const QString& root);
RepoFile parseRepoFile(const QByteArray& content);
RepoFile readRepoFile(const QString& root);

// The main repository a worktree belongs to (its .git file's gitdir, up to
// the `.git` directory's parent); the root itself otherwise.
QString mainRepository(const QString& root);

// The allowed verify.toml hashes, by main repository.
class TrustStore {
public:
    // Empty: $XDG_STATE_HOME/cortland/verify-trust.json.
    explicit TrustStore(const QString& path = {});
    static QString defaultPath();
    QString path() const { return m_path; }
    bool isAllowed(const QString& repository, const QString& hash) const;
    // Records the hash for the repository (one per repository: allowing a
    // new content forgets the old). False when it couldn't be written.
    bool allow(const QString& repository, const QString& hash);

private:
    QHash<QString, QString> load() const;
    QString m_path;
};

// Terminal output made readable: UTF-8, ANSI/OSC escapes removed, a line
// rewritten with \r keeps its last version, the last `maxLines` lines with
// trailing blank lines dropped.
QString stripAnsi(const QString& text);
QString tidyOutput(const QByteArray& raw, int maxLines = kTailLines);

enum class State { Queued, Running, Passed, Failed, TimedOut, Cancelled };
QString stateName(State s);

struct CheckResult {
    QString name;
    QString command;
    State state = State::Queued;
    int exitCode = -1;
    qint64 durationMs = 0;
    QString outputTail;
};

// The prompt that hands failures to an agent: each failed or timed-out
// command with its exit code and the tail of its output, at most
// `maxLines` lines of output across all of them. Empty when none failed.
QString failurePrompt(const QList<CheckResult>& checks, int timeoutSeconds, int maxLines = kPromptLines);

// Whether a run whose checks failed is handed to the agent on its own,
// given how many consecutive automatic rounds that agent has had.
bool shouldAutoSend(const Settings& s, int roundsSoFar);

// bwrap arguments for running `sh -c command` in `root` inside the same
// sandbox as a pane, from the pane's own bwrap arguments: its mounts and
// environment, with --chdir set to root. Empty (and `error` set) when root
// isn't inside the pane's sandbox workspace or the arguments aren't bwrap's.
QStringList sandboxedArgs(const QStringList& paneArgs, const QString& sandboxRoot, const QString& root,
                          const QString& command, QString* error = nullptr);

QVariantMap toVariant(const CheckResult& c);

} // namespace verify

// The checks of every repository root the window has seen: what runs, its
// trust prompt, the results, and handing failures to the agent. One run per
// root at a time; a turn finishing while one runs cancels it and starts again.
class VerifyModel : public QObject {
    Q_OBJECT
    // Bumped on every change, for QML bindings on stateFor.
    Q_PROPERTY(int revision READ revision NOTIFY changed)
    // Panes whose last checks failed: {paneId: true}, for the Agents panel.
    Q_PROPERTY(QVariantMap failedPanes READ failedPanes NOTIFY changed)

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
    };

    explicit VerifyModel(QObject* parent = nullptr, const QString& trustPath = {});
    ~VerifyModel() override;
    void setEnvironment(const Environment& e) { m_env = e; }

    int revision() const { return m_revision; }
    QVariantMap failedPanes() const;

    // A root's checks: {root, status, reason, commands, file, checks, running,
    // stale, passed, failed, pane, note, trigger}. status is "off" (nothing
    // to run), "untrusted" (the trust prompt: `commands` lists what would
    // run), "declined" (Not now), "error" (verify.toml doesn't parse),
    // "unavailable" (`reason` says why), "idle" (never ran), "running" or "done".
    Q_INVOKABLE QVariantMap stateFor(const QString& root);
    // Re-reads a root's settings (the changes pane calls it when it shows).
    Q_INVOKABLE void refresh(const QString& root);
    // Re-reads every root's settings (config.toml changed).
    void reloadAll();
    // Run checks now (the button). False when they can't run (status says why).
    Q_INVOKABLE bool run(const QString& root);
    Q_INVOKABLE void allow(const QString& root);
    Q_INVOKABLE void notNow(const QString& root);
    // Back to the prompt after Not now.
    Q_INVOKABLE void reconsider(const QString& root);
    Q_INVOKABLE void sendFailures(const QString& root);
    Q_INVOKABLE void clearNote(const QString& root);

    // TurnCoordinator::turnFinishedWithChanges.
    void turnFinished(const QString& paneId, const QString& root);

    // cortland-ctl verify: runs the checks for the pane's root. `done` gets
    // {ok, error} at once without `wait`, or the results when the run ends.
    void runForPane(const QString& paneId, bool wait, std::function<void(const QVariantMap& result)> done);

    // For tests.
    bool isRunning(const QString& root) const;
    int autoRounds(const QString& paneId) const { return m_autoRounds.value(paneId); }

    enum class Trigger { Turn, Manual, Control };

signals:
    void changed();
    // A run ended with every command finished (not cancelled).
    void finished(const QString& root, const QVariantMap& state);
    // Failures went somewhere; `note` says where.
    void handedOff(const QString& root, const QString& note);

private:
    struct Run;
    struct Root {
        QString root;
        QString repository;
        verify::Settings settings;
        QString status = "off";
        QString reason;
        QString fileHash;       // the verify.toml content the status is for
        QStringList fileCommands;  // for the prompt
        bool fromFile = false;
        QString declinedHash;
        QList<verify::CheckResult> checks;
        int checksTimeout = verify::kDefaultTimeoutSeconds;
        QString pane;           // whose turn it was
        Trigger trigger = Trigger::Manual;
        int changeSeq = 0;      // turns that changed files
        int ranSeq = -1;        // the changeSeq the shown checks are for
        QString note;
        std::unique_ptr<Run> run;
        QList<std::function<void(const QVariantMap&)>> waiters;
    };

    Root& load(const QString& root);
    bool start(Root& r, const QString& paneId, Trigger trigger, QString* error = nullptr);
    void cancel(Root& r);
    void startNext(const QString& root);
    void finishCommand(const QString& root, int index, verify::State state, int exitCode);
    void complete(Root& r);
    // Answers waiting cortland-ctl verify --wait calls when no run follows.
    void failWaiters(Root& r);
    QVariantMap stateOf(const Root& r) const;
    QString deliver(Root& r, bool automatic);
    std::optional<PaneInfo> paneInfo(const QString& paneId) const;
    void bump();

    Environment m_env;
    std::unique_ptr<verify::TrustStore> m_trust;
    QHash<QString, Root*> m_roots;
    QHash<QString, int> m_autoRounds;  // consecutive automatic sends per pane
    QSet<QString> m_failedPanes;
    int m_revision = 0;
};
