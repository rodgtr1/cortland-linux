#pragma once

#include "riskscan.h"

#include <QHash>
#include <QMap>
#include <QObject>
#include <QSet>
#include <QThreadPool>
#include <QVariantMap>
#include <functional>

// The risky change alarm: scans what an agent's turn changed (riskscan.h) and
// keeps the warnings until they're ignored or undone. A window has one for
// the agents in its panes, cortlandd one for the rest. It only warns.
namespace risk {

// What a turn's end is compared with besides its snapshot, taken as the turn
// starts. Commit ids and hashes, no file's content.
struct Baseline {
    QString commit;  // the turn's snapshot
    // How many times HEAD had moved (its reflog's length); -1 when unknown.
    int headMoves = -1;
    bool hasTips = false;
    QMap<QString, QString> tips;  // remote-tracking branches and their commits
    HooksState hooks;
};
QJsonObject toJson(const Baseline& b);
Baseline baselineFromJson(const QJsonObject& o);
// Both block on git: call them off the GUI thread.
Baseline captureBaseline(const QString& root, const git::Runner& runner = git::runGit);

// The files among `changed` that the turn pulled rather than wrote: changed by
// a remote-tracking tip that a fetch brought (or that was there when the turn
// began) and that HEAD came to contain during the turn, and still as they are
// there. Not what the turn committed or pushed itself. When unsure, not pulled.
// It goes by git's reflogs, which an agent can write, so it's no proof: keys are
// looked for in these files too.
QSet<QString> pulledFiles(const QString& root, const QString& headBefore, const Baseline& before,
                          const QStringList& changed, const git::Runner& runner = git::runGit);

// What a turn that ended did. No root: it wasn't scanned (no snapshot).
struct TurnScan {
    QString root;
    turns::Snapshot snapshot;
    Baseline baseline;
    QList<Finding> findings;
};
TurnScan scanTurn(const QString& root, const turns::Snapshot& snapshot, const Baseline& baseline,
                  const QList<turns::Change>& changes, const git::Runner& runner = git::runGit);

struct Warning {
    Finding finding;
    QString root;        // the checkout
    QString repository;  // verify::mainRepository, which its ignores are under
    QString commit;      // the snapshot it was found against
    QString head;        // HEAD then
    int headMoves = -1;  // Baseline::headMoves then
    bool ignored = false;
    bool operator==(const Warning&) const = default;
};

// Every category but weakened tests moves its agent up and is in the badge.
bool countsAsNeedingYou(Category c);

}  // namespace risk

class RiskAlarm : public QObject {
    Q_OBJECT
public:
    // `ignorePath` is for IgnoreStore.
    explicit RiskAlarm(QObject* parent = nullptr, const QString& ignorePath = {});
    ~RiskAlarm() override;

    // [alarm] enabled. Off, nothing is shown; what's known is kept.
    void setEnabled(bool on);
    bool enabled() const { return m_enabled; }
    // Off for a window on a remote host: that host's cortlandd knows what's ignored.
    void setUsesStore(bool on) { m_usesStore = on; }

    // Sessions go by a key: the window's pane id, cortlandd's session id.

    // Adds what a turn did, and looks again at the older warnings.
    void turnEnded(const QString& key, const risk::TurnScan& scan);
    // Looks again at a session's warnings: ones that were undone go.
    void recheck(const QString& key);
    // Which checkouts sessions' warnings may be looked at again in (it runs
    // git there). Unset: all.
    void setRechecks(std::function<bool(const QString& key, const QString& root)> rechecks) { m_rechecks = std::move(rechecks); }
    // Nothing is being looked at.
    bool idle() const { return m_rechecking.isEmpty(); }

    // Not ignored, most serious first.
    QList<risk::Warning> shown(const QString& key) const;
    // Found in the session's last turn.
    bool fromLastTurn(const QString& key, const risk::Warning& w) const;

    // False, with `error` saying why and the warning kept, when it fails.
    bool ignore(const QString& key, const QString& fingerprint, risk::Scope scope, QString* error = nullptr);
    bool removeIgnore(const QString& repository, const QString& id, QString* error = nullptr);
    // {ignores: [{id, repository, label, scope, at}], error}.
    QJsonObject ignores() const;
    // The ignore list changed somewhere else.
    void refilter();

    // Everything known about a session, for another process; empty for nothing.
    QJsonObject save(const QString& key) const;
    // Replaces it. Doesn't emit changed().
    void restore(const QString& key, const QJsonObject& saved);
    // Adds to it what isn't known yet (a turn another process was still
    // scanning when it handed the session over).
    void merge(const QString& key, const QJsonObject& saved);
    void forget(const QString& key);
    bool knows(const QString& key) const { return m_sessions.contains(key); }
    QStringList keys() const { return m_sessions.keys(); }

signals:
    // A session's warnings changed.
    void changed(const QString& key);

private:
    struct Session {
        QList<risk::Warning> warnings;
        // The hooks at the start of turns that warnings about hooks come from.
        QMap<QString, risk::HooksState> hooks;
        QString lastCommit;  // its last turn's snapshot
        bool off = false;    // the host's alarm is off (a remote window)
    };
    void startRecheck(const QString& key, const QString& exceptCommit);
    // Marks what's ignored; true when that changed anything.
    bool mark(Session& s) const;
    static void tidy(Session& s);

    risk::IgnoreStore m_store;
    QThreadPool m_pool;
    QHash<QString, Session> m_sessions;
    QHash<QString, int> m_rechecking;
    std::function<bool(const QString&, const QString&)> m_rechecks;
    bool m_enabled = true;
    bool m_usesStore = true;
};
