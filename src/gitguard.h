#pragma once

#include <QByteArray>
#include <QList>
#include <QString>
#include <QStringList>
#include <optional>

class QProcessEnvironment;

// Keeps git, run by Cortland outside any sandbox, from running a program a
// sandboxed agent supplied: a filter `.gitattributes` names, or a hook defined
// in git config. Every place that starts git asks forCommand first
// (git::runGit, worktrees.cpp, cortlandd's git and its RPC for remote windows,
// verify.cpp). What may run is one rule, shared with the commands that write a
// worktree (worktree::safeCheckoutArgs).
//
// It applies only where a sandboxed agent works or has worked: panelaunch
// records each sandbox's workspace in a file no sandbox can write, so it still
// does once the pane has closed or cortlandd has restarted.
namespace gitguard {

// MARK: - The checkouts sandboxed agents have worked in

// Remembers that `path` is a sandbox's workspace. False when that couldn't be
// saved; this process remembers it all the same.
bool recordSandbox(const QString& path);
// The file (sandboxed-checkouts.json in Cortland's state folder); "" for the
// default again. A managed remote host keeps its own elsewhere.
void setRecordFile(const QString& path);
QString recordFile();
// Whether the checkout holding `dir` is one of those.
bool isSandboxed(const QString& dir);

// MARK: - Before a git command

struct Guard {
    QStringList args;     // to go before the subcommand
    QString refusal;      // why the command mustn't run at all; empty: it may
    QStringList filters;  // the filters `args` turn off
};
// What to add to `git <args>` run in `dir`. Nothing for a checkout no sandbox
// has been in, for a command that never reads files through a filter, and for
// one that stages, commits or writes the person's files: with a filter off,
// git would store or write the wrong form of a file. `privateIndex`: it works
// on an index of Cortland's own (GIT_INDEX_FILE), so `add` only looks.
Guard forCommand(const QString& dir, const QStringList& args, bool privateIndex = false);
// The same for a program that runs git itself (gh), through its environment.
// Returns why it mustn't run, or empty.
QString guardEnvironment(const QString& dir, QProcessEnvironment& env);

// The files among `paths` (relative to the top of the checkout at `dir`) that
// use a filter that's off there; nullopt when that can't be told.
std::optional<QStringList> filteredFiles(const QString& dir, const QStringList& paths);
// All of the checkout's tracked ones.
std::optional<QStringList> filteredFiles(const QString& dir);
// The files among `modified` (which git, with filters off, calls modified in
// the work tree) that may not be: they use a filter that's off, and nothing
// but running it would tell. One whose size or mode isn't what git recorded
// when it was staged has changed, so it isn't here.
QStringList maybeUnchanged(const QString& dir, const QStringList& modified);
// "a, b, c, d, e and 3 more".
QString fileList(const QStringList& files);

// MARK: - The rule (shared with worktree::safeCheckoutArgs)

struct Git {
    bool ok = false;
    QString out;
    QString err;
    int code = -1;
};
// Git as it is, on this host. Only for questions that run nothing.
Git ask(const QString& directory, const QStringList& args, int timeoutMs = 10000, const QByteArray& input = {});

// `path` with its links resolved, those of the nearest existing folder when
// it isn't there yet.
QString resolved(const QString& path);
bool within(const QString& path, const QString& dir);
// <parent>/<name>.worktrees of the checkout `root`, resolved.
QString worktreesFolder(const QString& root);
QString commonDirOf(const QString& root);

// Where an agent can write, as far as git's config and programs go.
struct AgentPlaces {
    QStringList dirs;  // links resolved
    QString common;    // the git directory, among them: its config is protected
    AgentPlaces(const QString& root, const QString& worktree);
    bool inside(const QString& path) const;
    // The config files sandboxes mount read-only (addGitDir in sandbox.cpp).
    bool isProtectedConfig(const QString& path) const;
    // Whether an agent could choose what's at `path`, there now or not: it's
    // in one of these folders, or reached through something in them.
    bool holds(const QString& path) const;
};

struct ConfigEntry {
    QString file;     // absolute; empty when it's from no file (the environment)
    QString section;  // lower case, as is `name`
    QString sub;
    QString name;
    QString value;
};
// Git's config as a command run in `dir` with `gitArgs` reads it.
struct ConfigView {
    QString dir;
    QStringList gitArgs;
    QList<ConfigEntry> entries;
    QString error;
    bool has(const QString& section, const QString& subPrefix = {}) const;
};
ConfigView readConfig(const QString& dir, const QStringList& gitArgs = {});
// Why no git command may run with this config: it's read from a file an agent
// can write, or would be if that existed. Empty when it may.
QString configRefusal(const ConfigView& v, const AgentPlaces& agent);

// The filters and config hooks that must not run.
struct Unsafe {
    QStringList filters;
    QStringList hooks;
    // `every`: whichever of the values set would count. `noHooks`: no config
    // hook is safe, not even the person's own.
    void add(const ConfigView& v, const AgentPlaces& agent, bool every = false, bool noHooks = false);
    // Why they can't be turned off; empty when they can.
    QString refusal() const;
    // The `-c …` that turn them off. `required`: git then fails rather than
    // store or write a file that uses one; else it takes the file as it is.
    QStringList args(bool required) const;
};

}  // namespace gitguard
