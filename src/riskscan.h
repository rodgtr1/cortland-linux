#pragma once

#include "gitservice.h"
#include "turnsnapshots.h"

#include <QByteArray>
#include <QDateTime>
#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>
#include <functional>

// Looks for risky changes in what an agent's turn changed: leaked keys, edits
// to CI files and git hooks, new install scripts, and weakened tests. Fixed
// rules over the turn's diff (the table in riskscan.cpp); no AI, and nothing
// in the project can change them. Qt Core only, so cortlandd can use it too.
namespace risk {

enum class Category { Secret, GitHook, Ci, InstallScript, WeakenedTest };

// Something worth a look. Never holds the line's text, so a leaked key isn't
// copied into the inbox, a log, or the ignore list.
struct Finding {
    QString rule;  // "secret-stripe"; stable, stored by IgnoreStore
    Category category = Category::Secret;
    QString path;     // relative to the repository
    int line = 0;     // in the file as it is now; 0: the whole file
    QString message;  // "possible Stripe key in pay.ts:14"
    // sha256 (hex) of the rule, the path, and what was flagged, without its
    // line number: the same when the line moves, different for another key.
    QString fingerprint;
    bool operator==(const Finding&) const = default;
};

struct RuleInfo {
    QString id;
    Category category;
    QString title;  // "possible Stripe key"
};
// Every rule, in the table's order.
QList<RuleInfo> rules();

// For cortlandd and the window to tell each other. False for one that isn't
// a finding of a rule this version knows.
QJsonObject toJson(const Finding& f);
bool fromJson(const QJsonObject& o, Finding& f);

struct Options {
    // Whether a file's current content looks pulled (it's already on a
    // remote-tracking branch), so the agent didn't write it: it's searched
    // only for keys, since an agent could make its own work look pulled.
    std::function<bool(const QString& path)> isPulled;
};

// More than this in one file, or in all, isn't read (characters of patch).
constexpr qsizetype kMaxFilePatch = 4 * 1024 * 1024;
constexpr qsizetype kMaxTotalPatch = 16 * 1024 * 1024;
constexpr int kMaxFindingsPerRule = 50;

// The findings in a turn's changes, by path and line. `complete` is set to
// false when a limit above cut something off.
QList<Finding> scan(const QList<turns::Change>& changes, const Options& options = {}, bool* complete = nullptr);

// Only the weakened tests among them, for the queue's review gate
// (docs/queue.md, "Weakened tests"). `incomplete` says why when not all of the
// change could be scanned: none found then doesn't mean there are none.
QList<Finding> weakenedTests(const QList<turns::Change>& changes, QString* incomplete = nullptr);

// MARK: - Hooks outside the diff

// The git hooks a repository runs: .git/hooks (shared by its worktrees), the
// directory core.hooksPath names, and the config that picks them. Hashes only.
struct HooksState {
    bool ok = false;  // false: couldn't be read, and comparing finds nothing
    // Path to hash; inside the repository relative (".git/hooks/pre-commit").
    QMap<QString, QByteArray> files;
    QByteArray hooksPath;    // core.hooksPath's values, hashed
    QByteArray configHooks;  // hook.<name>.* (hooks set in git config), hashed
};
QJsonObject toJson(const HooksState& s);
HooksState hooksFromJson(const QJsonObject& o);
// Reads only. Blocks on git: call it off the GUI thread.
HooksState captureHooks(const QString& root, const git::Runner& runner = git::runGit);
// What changed between the start of a turn and its end.
QList<Finding> compareHooks(const HooksState& before, const HooksState& after);
// Both lists, with a hook that's in both (core.hooksPath naming a folder in
// the repository) reported once.
QList<Finding> merged(const QList<Finding>& scanned, const QList<Finding>& hooks);

// MARK: - Ignoring

enum class Scope {
    Warning,  // this finding, until what it flags changes
    File,     // this rule in this file
    Project,  // this rule anywhere in the repository
};

struct Ignore {
    QString id;  // for remove()
    Scope scope = Scope::Warning;
    QString rule;
    QString path;         // empty for Project
    QString fingerprint;  // only for Warning
    QString label;        // "possible Stripe key in pay.ts:14"
    QDateTime at;         // UTC
    bool operator==(const Ignore&) const = default;
};

// Scope's name in the store and in messages ("warning", "file", "project").
QString scopeName(Scope s);
bool scopeFromName(const QString& name, Scope& s);

// What the user chose to ignore, by main repository (verify::mainRepository),
// so worktrees share it. Kept outside the project, where no file in it can
// silence the alarm. A file that can't be read ignores nothing, and is left
// as it is: changes to it fail until the user fixes or deletes it.
class IgnoreStore {
public:
    // Empty: $XDG_STATE_HOME/cortland/risk-ignores.json.
    explicit IgnoreStore(const QString& path = {});
    static QString defaultPath();
    QString path() const { return m_path; }

    // Each returns false (or the unfiltered list, or nothing) with `error`
    // saying why when the file can't be read or written. Adding what's
    // already there, or removing what isn't, succeeds.
    bool add(const QString& repository, const Finding& finding, Scope scope, QString* error = nullptr, Ignore* added = nullptr);
    bool remove(const QString& repository, const QString& id, QString* error = nullptr);
    QList<Ignore> list(const QString& repository, QString* error = nullptr) const;
    // Every repository's, newest first.
    QList<std::pair<QString, Ignore>> all(QString* error = nullptr) const;
    // The findings that aren't ignored.
    QList<Finding> filter(const QString& repository, const QList<Finding>& findings, QString* error = nullptr) const;

private:
    bool load(QJsonObject& repositories, QString* error) const;
    bool change(const QString& repository, const std::function<void(QList<Ignore>&)>& edit, QString* error);
    QString m_path;
};

}  // namespace risk
