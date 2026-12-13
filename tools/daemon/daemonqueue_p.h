// Private to tools/daemon/daemonqueue*.cpp: the helpers the queue's runner,
// requests and reviewer share (git and gh off the event loop, the item's
// report files, the reviewer's snapshot). Defined in daemonqueue.cpp; not
// part of daemonserver.h, and nothing else includes it.
#pragma once

#include "queue.h"
#include "taskboard.h"

#include <QFutureWatcher>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QtConcurrent/QtConcurrentRun>

#include <type_traits>
#include <utility>

class Config;

namespace cortlandd {
namespace daemonqueue {

extern const QString kLeadPrefix;

QJsonObject qOk(const QJsonObject& result = {});
QJsonObject qFail(const QString& error);
QString now(bool ms = false);

template <typename Work, typename Done>
void inBackground(QObject* owner, Work work, Done done) {
    using T = std::invoke_result_t<Work>;
    auto* watcher = new QFutureWatcher<T>(owner);
    QObject::connect(watcher, &QFutureWatcher<T>::finished, owner, [watcher, done = std::move(done)]() mutable {
        T result = watcher->result();
        watcher->deleteLater();
        done(result);
    });
    watcher->setFuture(QtConcurrent::run(std::move(work)));
}

// git, off the event loop only.
struct Git {
    bool ok = false;
    QString out;
    QString err;
};
Git git(const QString& dir, const QStringList& args);
Git gh(const QString& dir, const QStringList& args);

QString mainRoot(const QString& dir);
bool branchExists(const QString& root, const QString& branch);
QString defaultBranch(const QString& root);
bool merged(const QString& root, const QString& branch, const QString& into);
int behindExisting(const QString& root, const QString& branch, const QString& into);

// The local branches and origin's copies of them, from one git run (loadRefs).
struct Refs {
    QSet<QString> names;  // full ref names: refs/heads/…, refs/remotes/origin/…
    bool local(const QString& branch) const {
        return !branch.isEmpty() && names.contains(QStringLiteral("refs/heads/") + branch);
    }
    bool onOrigin(const QString& branch) const {
        return !branch.isEmpty() && names.contains(QStringLiteral("refs/remotes/origin/") + branch);
    }
};
Refs loadRefs(const QString& root);

// What git says about a ready card's base (queue::prOnto): from `refs`
// (git's record of origin, for queue_list), or, without them, origin itself
// (git ls-remote, for Open PR); `error` set when origin can't be asked.
queue::BaseFacts baseFacts(const QString& root, const QString& branch, const QString& base, const QString& def, const queue::BaseOwner& owner,
                           const Refs* refs, QString* error = nullptr);

QString shortDiff(const QString& root, const QString& base, const QString& branch);
QString readText(const QString& path);
bool writeText(const QString& path, const QString& text);
QJsonObject itemWithGit(const QString& root, const queue::Item& it, const QString& def, bool body,
                        const Refs* refs = nullptr, bool withGit = true);
QStringList gitIdentityEnv(const QString& root);
QString trustItemWorktree(const QString& root, const QString& branch, const QString& worktree);
bool repoHasChecks(const QString& root, const Config* config);
bool cliInstalled(const QString& program);

QString reviewsPath(const QString& qdir, const QString& id);
QJsonArray readReviews(const QString& qdir, const QString& id);
QString answersPath(const QString& qdir, const QString& id);
// Send back's feedback that couldn't reach a worker, kept for the next try:
// reports/<id>.unsent.txt (docs/queue.md, "Send back").
QString unsentFeedbackPath(const QString& qdir, const QString& id);
QJsonArray readAnswers(const QString& qdir, const QString& id);
void appendAnswer(const QString& qdir, const QString& id, const QJsonObject& entry);

// The worktree's changed and untracked files, as git status lists them
// (worktreeStatus).
struct WorktreeStatus {
    bool ok = false;
    QString error;
    QList<std::pair<QString, QString>> entries;  // "XY" status → path
    QStringList paths() const {
        QStringList out;
        for (const auto& e : entries) out << e.second;
        return out;
    }
};
WorktreeStatus worktreeStatus(const QString& worktree);

QString draftPath(const QString& qdir, const QString& id);
QString draftDir(const QString& qdir, const QString& id);
QJsonObject readDraft(const QString& qdir, const QString& id);
void writeDraft(const QString& qdir, const QString& id, const QJsonObject& draft);
bool draftIsIn(const QJsonObject& d);

// What a reviewer must leave as it was (snapTree).
struct TreeSnap {
    QString head;
    QString tree;
    QJsonObject files;  // path → "XY <sha1 of its content>" (and "(HEAD)" → where it points)
};
QString reviewStatePath(const QString& qdir, const QString& id);
TreeSnap snapTree(const QString& root, const QString& worktree, const QString& branch);

QString checksResult(const QString& qdir, const queue::Item& it);
QString checksSummary(const QString& qdir, const queue::Item& it);
taskboard::Worker* latestReviewer(taskboard::Task& t);

QString sandboxAllowError(const queue::Item& item);
void queueTrust(const QString& root, const queue::Item& item);

}  // namespace daemonqueue
}  // namespace cortlandd
