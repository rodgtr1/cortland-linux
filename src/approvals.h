#pragma once

#include <QDateTime>
#include <QDir>
#include <QHash>
#include <QObject>
#include <QSet>
#include <QStringList>
#include <QVariantList>
#include <functional>
#include <optional>

// The approval desk: agent file edits (show_diff from Claude Code's edit gate
// or Pi's extension) that need a person, decided by the same policy as the
// Mac app (docs/protocol.md §3.3, §6).
namespace approval {

// "Approve and remember" scopes, for one pane while it's open: with cortlandd
// they outlast the window, as its panes do. A cortlandd upgrade forgets them,
// so the pane is asked again.
enum class Remember { None, File, Folder, Session };
// Empty or "none", "file", "folder", "session"; nullopt for anything else.
std::optional<Remember> parseRemember(const QString& text);

// Allowances granted through "approve & remember", per pane.
struct SessionApprovals {
    bool sessionWide = false;
    QSet<QString> files;
    QStringList folders;
    void record(Remember scope, const QString& path);
    bool allows(const QString& path) const;
};

enum class GlobResult { Match, NoMatch, Invalid };

// `**` spans directories, `*` stays within a segment, `?` is one character.
// A pattern starting with `/` or `~` is anchored to the full path; any other
// matches on a `/` boundary anywhere in it (`.env`, `Sources/**`).
GlobResult globMatch(const QString& pattern, const QString& canonicalPath, bool caseInsensitive);
// ~ expanded, symlinks resolved (one to a file that isn't there yet too),
// then . and .. collapsed, as on disk: `link/..` is the parent of where the
// link leads.
QString canonical(const QString& path);
// Where a write to `path` can land: canonical(path), and when it differs, where
// it leads with .. collapsed in the text first, as some agents' file tools do.
QStringList readings(const QString& path);
// Those two differ, so what would be written can't be told: always asks.
bool isAmbiguous(const QString& path);
bool isWithin(const QString& path, const QString& root);
// An auto_allow pattern that would match every path is ignored, so a typo
// can never become a blanket approval.
bool isOverBroad(const QString& pattern);

// The last step of the policy, from the mode agents start with.
enum class Global {
    Ask,          // ask: every edit asks
    AutoProject,  // auto, review: allowed inside the pane's project, asks outside it
    FullAccess,   // bypass: allowed anywhere
};
Global globalFor(const QString& mode);

// What AutoProject covers for a pane. The default, no project, covers
// nothing: a request with no pane, or whose pane is gone.
struct Project {
    // A sandboxed pane: any path, as the sandbox decides what can be written.
    bool anywhere = false;
    // Its project's root (empty when it has none), then any folder it's told
    // to write in besides.
    QStringList roots;
};
// The project of a pane working in `folder`: the root of the git checkout
// holding it (a linked worktree's own root), or the folder itself when there's
// no repository. Never the home folder or one that holds it (`/`), which would
// cover everything the person has: such a checkout is passed over, and a pane
// there gets an empty root. Reads the file system only; no git.
QString projectRoot(const QString& folder, const QString& home = QDir::homePath());

struct Policy {
    Global global = Global::Ask;
    QStringList autoAllow;
    QStringList alwaysAsk;
    bool worktreeAutoApprove = false;
    // [sandbox] auto_approve: edits inside a sandboxed pane's workspace.
    bool sandboxAutoApprove = true;
};

enum class Decision { Ask, Allow };
// The rule that made an edit ask, which its card says.
enum class Reason {
    None,            // it was allowed
    Ambiguous,       // isAmbiguous
    AlwaysAsk,       // an always_ask pattern matches
    AskMode,         // the mode is ask
    OutsideProject,  // auto, review: outside the pane's project
    NoProject,       // auto, review: the pane has no project
};
// As sent to a window and in approval_list (docs/protocol.md §13.4).
QString reasonName(Reason reason);
struct Ruling {
    Decision decision = Decision::Ask;
    Reason reason = Reason::None;
    // OutsideProject: the name of the project's folder.
    QString project;
    operator Decision() const { return decision; }
};
// Whether canonical `path` is inside a pane's proof folder (proofdir.h), given
// as Cortland assigned it. The folder isn't resolved again: replaced by a link,
// it covers nothing, as what's written through it resolves to somewhere else.
bool inProofDir(const QString& path, const QString& proofDir);
// Highest precedence first: an ambiguous path (always asks), the pane's own proof folder (always allowed, so
// always_ask doesn't apply there), always_ask, remembered allowances, a sandboxed
// pane's workspace (when enabled), the pane's worktree (when enabled),
// auto_allow, then the global mode, which in auto and review allows only what
// is inside `project`. `sandboxRoot` is empty for a pane that isn't sandboxed.
Ruling decide(const QString& path, const Policy& policy, const SessionApprovals& session,
              const QString& worktreeRoot = {}, const QString& sandboxRoot = {}, const Project& project = {},
              const QString& proofDir = {});
bool isAlwaysAsk(const QString& path, const Policy& policy);

} // namespace approval

// The queue of parked requests, shown as review cards in the Agents panel.
class ApprovalDesk : public QObject {
    Q_OBJECT
    // [{id, paneId, path, name, directory, added, removed, lines: [{kind, text, oldLine, newLine}], alwaysAsk,
    //   reason (approval::reasonName), project (its folder's name, for outside_project), requestedAt}]
    Q_PROPERTY(QVariantList pending READ pending NOTIFY pendingChanged)
    Q_PROPERTY(int count READ count NOTIFY pendingChanged)
    // "Auto-approve agent edits" for this session only, as the Mac's View
    // menu toggle: raises an `ask` config mode to `auto` until turned off or
    // Cortland quits. Nothing is written to config.toml.
    Q_PROPERTY(bool sessionAutoApprove READ sessionAutoApprove WRITE setSessionAutoApprove NOTIFY sessionAutoApproveChanged)

public:
    using Completion = std::function<void(bool accepted)>;

    explicit ApprovalDesk(QObject* parent = nullptr);

    void setPolicy(const approval::Policy& policy) { m_policy = policy; }
    bool sessionAutoApprove() const { return m_sessionAutoApprove; }
    void setSessionAutoApprove(bool on) {
        if (on == m_sessionAutoApprove) return;
        m_sessionAutoApprove = on;
        emit sessionAutoApproveChanged();
    }
    // The mode agents start with: the config's, raised from ask to auto by
    // the session toggle, or in a sandboxed pane with [sandbox] auto_approve
    // (review and bypass already go further).
    static QString effectiveMode(const QString& configMode, bool sessionAuto, bool sandboxAuto = false) {
        return (sessionAuto || sandboxAuto) && configMode == QStringLiteral("ask") ? QStringLiteral("auto")
                                                                                   : configMode;
    }
    void setContextLines(int lines) { m_context = lines; }
    // Where a pane's worktree root is, for worktree-scoped auto-approve.
    void setWorktreeResolver(std::function<QString(const QString& paneId)> resolver) {
        m_worktreeRoot = std::move(resolver);
    }
    // A sandboxed pane's workspace root; empty when the pane isn't sandboxed.
    void setSandboxResolver(std::function<QString(const QString& paneId)> resolver) {
        m_sandboxRoot = std::move(resolver);
    }

    // The proof folder Cortland assigned to a pane; empty when it has none.
    void setProofDirResolver(std::function<QString(const QString& paneId)> resolver) {
        m_proofDir = std::move(resolver);
    }

    // What auto and review modes cover for a pane.
    void setProjectResolver(std::function<approval::Project(const QString& paneId)> resolver) {
        m_project = std::move(resolver);
    }

    // Decides now (allowed silently) or parks the request; `completion` runs
    // exactly once with the decision, unless the request is withdrawn.
    // Returns the parked entry's id, or 0 when decided immediately. `mustAsk`
    // parks it as an always_ask path is, whatever the policy says: for a path
    // that was ambiguous (approval::isAmbiguous) as the agent gave it, which is
    // the reason its card gives.
    // `paneId` is what the request says; `callerPane` is the pane its process
    // really runs in (empty when unknown). Only the caller's proof folder
    // counts, so naming another pane doesn't open that pane's.
    // With `unanswered`, a request only counts as decided if it was: should
    // Cortland close while it's parked, that runs in place of `completion`.
    int request(const QString& paneId, const QString& path, const QString& oldText, const QString& newText,
                Completion completion, bool mustAsk = false, const QString& callerPane = {},
                std::function<void()> unanswered = {});
    // The client went away: drop the entry without answering it.
    void withdraw(int id);
    // Resolves every parked request as Cortland closes: normal paths are
    // accepted (fail open), always_ask paths rejected (fail closed), and those
    // with an `unanswered` withdrawn.
    // No-op in daemon-proxy mode (cortlandd keeps approvals queued).
    void drainAll();
    // The last part of drainAll alone, for while their clients can still be told.
    void withdrawUndecided();

    // Daemon-proxy mode (when cortlandd owns ApprovalDesk): hydrate pending
    // cards from daemon snapshots/events and forward UI resolve() calls.
    void setRemoteMode(bool on);
    bool remoteMode() const { return m_remoteMode; }
    void setRemotePending(const QVariantList& entries);
    void setRemoteResolver(std::function<bool(int id, bool accepted, const QString& remember)> resolver) {
        m_remoteResolver = std::move(resolver);
    }
    void setRemoteSessionAutoApprove(bool on);

    // Resolves a parked request; returns false when `id` isn't pending or
    // `remember` isn't a known scope.
    Q_INVOKABLE bool resolve(int id, bool accepted, const QString& remember = QString());
    // Approve or reject the oldest request, for keyboard shortcuts.
    Q_INVOKABLE void resolveFirst(bool accepted);

    QVariantList pending() const;
    int count() const { return m_remoteMode ? int(m_remotePending.size()) : int(m_entries.size()); }
    int countForPane(const QString& paneId) const;

signals:
    void pendingChanged();
    void sessionAutoApproveChanged();
    // pending, accepted, rejected, or withdrawn; for the `diff` event.
    // `id` is 0 when the edit was allowed without parking.
    void decision(int id, const QString& paneId, const QString& path, const QString& decision);
    // A pane gained its first, or lost its last, parked request.
    void parkedChanged(const QString& paneId, bool parked);

private:
    struct Entry {
        int id;
        QString paneId;
        QString path;
        QString oldText;
        QString newText;
        bool alwaysAsk;  // no remembered allowance covers it
        approval::Reason reason;
        QString project;
        QString callerPane;
        Completion completion;
        std::function<void()> unanswered;
        QDateTime requestedAt = QDateTime::currentDateTimeUtc();
    };
    approval::Ruling decideFor(const QString& paneId, const QString& path, const QString& callerPane) const;
    void finish(int index, bool accepted);

    approval::Policy m_policy;
    bool m_sessionAutoApprove = false;
    bool m_remoteMode = false;
    QVariantList m_remotePending;
    std::function<bool(int, bool, const QString&)> m_remoteResolver;
    QHash<QString, approval::SessionApprovals> m_session;
    QList<Entry> m_entries;
    std::function<QString(const QString&)> m_worktreeRoot;
    std::function<QString(const QString&)> m_sandboxRoot;
    std::function<QString(const QString&)> m_proofDir;
    std::function<approval::Project(const QString&)> m_project;
    int m_nextId = 1;
    int m_context = 3;
};
