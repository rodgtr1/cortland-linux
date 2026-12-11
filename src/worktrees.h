#pragma once

#include <QHash>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <optional>

// Git worktrees for parallel agents (docs/protocol.md §3.12, §3.21–3.23).
// The functions in `worktree` block on git and are meant to run off the main
// thread; WorktreeModel runs them in the background for the Changes panel.
namespace worktree {

struct Info {
    QString path;
    QString branch;  // without refs/heads/; empty when detached
    QString head;
    bool detached = false;
    bool locked = false;
    bool bare = false;
};

// Either a value or the protocol's error message.
template <typename T>
struct Result {
    std::optional<T> value;
    QString error;
    static Result ok(T v) { return {std::move(v), {}}; }
    static Result fail(QString e) { return {std::nullopt, std::move(e)}; }
};

inline const QString kNotARepository =
    QStringLiteral("Not a git repository — worktree commands need a directory inside one");

QString repositoryRoot(const QString& directory);
// The main checkout of the repository holding `directory`, a worktree's too
// (canonical), or empty.
QString mainCheckout(const QString& directory);
bool isValidBranchName(const QString& branch);
QList<Info> parsePorcelain(const QString& output);
// <parent of repo>/<repo name>.worktrees/<branch with / as ->
QString pathForBranch(const QString& branch, const QString& repoRoot);

Result<QList<Info>> list(const QString& directory);
// The worktree for `branch`, created (with the branch, if it doesn't exist)
// when there isn't one yet.
Result<QString> ensure(const QString& branch, const QString& directory);
Result<QString> remove(const QString& branch, const QString& directory, bool force);
Result<QString> prune(const QString& directory);
// Merges `branch` into the primary checkout, which must be clean; a failed
// merge is aborted so the primary checkout is left as it was.
Result<QString> merge(const QString& branch, const QString& directory);
// Stages all changes in `path` (`git add -A`) and commits with `message`.
Result<QString> commitAll(const QString& path, const QString& message);
// [commit_message] in config.toml; set from the GUI thread, read by the
// generator wherever it runs.
struct CommitMessageSettings {
    QString provider = QStringLiteral("auto");  // auto | ollama | claude | gemini | codex | off
    QString ollamaModel;
};
void setCommitMessageSettings(const CommitMessageSettings& settings);
CommitMessageSettings commitMessageSettings();
// Generates a concise single-line commit message from the diff in `directory`
// (staged changes when `stagedOnly` is true, else all uncommitted changes),
// with the provider from the settings ("auto": local Ollama, then the
// Claude, Gemini and Codex CLIs, run with their tools off, within one 60 s
// budget).
Result<QString> generateCommitMessage(const QString& directory, bool stagedOnly = false);
// Commits on `branch` not yet reachable from `target` (0 on error or equal).
int commitsAhead(const QString& directory, const QString& target, const QString& branch);
// commitsAhead for every local branch at once, by branch name; empty when
// git can't (before 2.41).
QHash<QString, int> commitsAheadOf(const QString& directory, const QString& target);
// The primary checkout's branch ("HEAD" when detached); empty outside a
// repository.
QString primaryBranch(const QString& directory);
// `git status --porcelain` lines for `path`, at most `limit`: what
// "Stage all" would take.
QStringList uncommittedFiles(const QString& path, int limit = 50);
// True when the checkout at `path` has uncommitted changes.
bool isDirty(const QString& path);
// Changed and conflicted file counts from `git status`; nothing when git
// can't read the checkout (which callers treat as dirty).
struct StatusSummary {
    int changed = 0;
    int conflicted = 0;
    bool clean() const { return changed == 0 && conflicted == 0; }
};
std::optional<StatusSummary> statusSummary(const QString& path);
// The Remove dialog's text and whether Remove Anyway forces, as on the Mac:
// only a worktree the dialog warned about is forced. `ahead` commits on the
// branch that `target` lacks are named, since the branch (and they) stay.
QString removeMessage(const QString& name, const std::optional<StatusSummary>& summary, bool hasPane,
                      int ahead = 0, const QString& target = {});

// A CLI's path: on PATH, else in the usual user and system bin folders (mise's
// shims, ~/.local/bin, /usr/local/bin, /usr/bin), as a desktop launch's PATH
// may lack them. Empty when it isn't installed.
QString findTool(const QString& name);

} // namespace worktree

// The Changes panel's list of worktrees. Which of them is selected is
// ChangesSelection's business; the operations here name the worktree and
// repository they are for, since either may no longer be the one shown.
class WorktreeModel : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString repositoryRoot READ repositoryRoot NOTIFY changed)
    // [{path, branch, head, detached, locked, primary, dirty, name}]
    Q_PROPERTY(QVariantList worktrees READ worktrees NOTIFY changed)
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    Q_PROPERTY(QString message READ message NOTIFY messageChanged)
    // Git's own output behind `message`, shown smaller beneath it.
    Q_PROPERTY(QString messageDetail READ messageDetail NOTIFY messageChanged)
    // "ok", "error", or "" for a plain note.
    Q_PROPERTY(QString messageKind READ messageKind NOTIFY messageChanged)
    // What the running command is doing, e.g. "Merging 'x' into 'main'…".
    Q_PROPERTY(QString activity READ activity NOTIFY busyChanged)
    Q_PROPERTY(bool generatingMessage READ generatingMessage NOTIFY generatingMessageChanged)
    Q_PROPERTY(QString gitMissingMessage READ gitMissingMessage NOTIFY changed)

public:
    explicit WorktreeModel(QObject* parent = nullptr);

    QString repositoryRoot() const { return m_root; }
    QVariantList worktrees() const { return m_items; }
    bool busy() const { return m_busy > 0; }
    QString message() const { return m_message; }
    QString messageDetail() const { return m_messageDetail; }
    QString messageKind() const { return m_messageKind; }
    QString activity() const { return m_activity; }
    bool generatingMessage() const { return m_generatingMessage; }
    QString gitMissingMessage() const;

    // Lists the worktrees of the repository containing `directory`.
    Q_INVOKABLE void refresh(const QString& directory);
    // `agent` is "", "claude", or "codex": the command the new tab runs.
    // `sandbox`: open it in a sandboxed tab; `network`: whether that keeps the
    // network.
    Q_INVOKABLE void create(const QString& branch, const QString& agent, bool sandbox = false, bool network = true);
    // `path` and `primary`: the worktree and its main checkout, as the list
    // gave them when the question was asked.
    Q_INVOKABLE void remove(const QString& path, const QString& branch, bool force, const QString& primary);
    // Merges into `target`, the branch of the checkout at `primary`.
    Q_INVOKABLE void merge(const QString& path, const QString& branch, const QString& primary, const QString& target);
    Q_INVOKABLE void commitAndMerge(const QString& path, const QString& branch, const QString& message,
                                    const QString& primary, const QString& target);
    Q_INVOKABLE void generateCommitMessage(const QString& path);
    Q_INVOKABLE void prune();
    // A fresh status read for the Remove dialog (the row's is from the
    // last refresh), off the GUI thread: emits
    // removeChecked({path, branch, message, force, warn}); `warn` is whether
    // the message is a warning (Remove Anyway) rather than a plain question.
    Q_INVOKABLE void removeCheck(const QString& path, const QString& name, bool hasPane, const QString& target = {});
    // A fresh status read for the Merge dialog, off the GUI thread: emits
    // mergeChecked({path, branch, canMerge, message, ahead, uncommitted, files}).
    Q_INVOKABLE void checkMerge(const QString& path, const QString& branch, const QString& target);
    Q_INVOKABLE void clearMessage();

signals:
    void changed();
    void busyChanged();
    void messageChanged();
    void generatingMessageChanged();
    // `path`: the worktree it was drafted for, so a late answer can't fill a
    // dialog opened since for another one.
    void commitMessageGenerated(const QString& path, const QString& message, const QString& error);
    void mergeChecked(const QVariantMap& check);
    void removeChecked(const QVariantMap& check);
    // A merge landed; the panel offers to remove the worktree.
    // The worktree at `path` is gone.
    void removed(const QString& path, const QString& primary);
    void mergeSucceeded(const QString& branch, const QString& path);
    // A worktree to open in a tab, running `command` when it isn't empty.
    void openRequested(const QString& path, const QString& command, bool sandbox, bool network);

private:
    template <typename Work, typename Done>
    void runInBackground(Work work, Done done, const QString& activity = {});
    // `root` is the repository the message is about; the message is
    // dropped once the panel shows a different repository.
    void setMessage(const QString& m, const QString& root, const QString& kind = {}, const QString& detail = {});
    // The primary checkout's path: what a message's repository is known by,
    // so it stays up while the panel moves between worktrees.
    QString primaryPath() const;
    void connectToBackend();

    QString m_directory;
    QString m_root;
    QVariantList m_items;
    int m_busy = 0;
    int m_refreshGeneration = 0;
    QString m_message;
    QString m_messageRoot;
    QString m_messageDetail;
    QString m_messageKind;
    QString m_activity;
    bool m_generatingMessage = false;
    QMetaObject::Connection m_backendReconnectConn;
    QMetaObject::Connection m_backendGitMissingConn;
};
