// risktrial <folder> [most commits per repository]
//
// Runs the risky change rules over the history of every repository directly
// in a folder or one level down, taking each non-merge commit by the
// repository's own git user as one agent turn. Only reads. Prints one line
// per warning (rule, repository, commit, file:line, message, tab separated),
// never the line it's about, then the commits per repository on stderr.

#include "riskscan.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QSet>
#include <QTextStream>

namespace {

git::ProcessResult run(const QString& root, const QStringList& args) {
    git::RunOptions o;
    o.optionalLocks = false;
    // A partial clone would otherwise fetch what's missing.
    o.env = {{"GIT_NO_LAZY_FETCH", "1"}};
    return git::runGit(root, QStringList{"-c", "log.showSignature=false"} + args, o);
}

QString line(const QString& root, const QStringList& args) { return run(root, args).out().trimmed(); }

}  // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    QTextStream out(stdout), err(stderr);
    const QStringList args = app.arguments();
    if (args.size() < 2) {
        err << "usage: risktrial <folder> [most commits per repository]\n";
        return 2;
    }
    const int most = args.size() > 2 ? args[2].toInt() : 1000;

    QStringList roots;
    const auto folders = [](const QString& path) {
        return QDir(path).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks, QDir::Name);
    };
    for (const QFileInfo& a : folders(args[1])) {
        // A linked worktree's .git is a file: its history is the main one's.
        if (QFileInfo(a.filePath() + "/.git").isDir()) {
            roots << a.filePath();
            continue;
        }
        for (const QFileInfo& b : folders(a.filePath()))
            if (QFileInfo(b.filePath() + "/.git").isDir()) roots << b.filePath();
    }

    QSet<QString> seen;  // commits, so a second clone doesn't count twice
    int total = 0, warned = 0, unread = 0;
    qint64 slowest = 0;
    for (const QString& root : roots) {
        const QString email = line(root, {"config", "user.email"}), user = line(root, {"config", "user.name"});
        const auto log = run(root, {"log", "--no-merges", "--format=%H%x1f%ae%x1f%an", "HEAD"});
        if (!log.succeeded()) {
            err << root << ": no history\n";
            continue;
        }
        int commits = 0;
        for (const QString& entry : log.out().split('\n', Qt::SkipEmptyParts)) {
            const QStringList f = entry.split(QChar(0x1f));
            if (f.size() != 3 || (f[1].compare(email, Qt::CaseInsensitive) != 0 && f[2] != user)) continue;
            if (commits >= most) break;
            if (seen.contains(f[0])) continue;
            seen.insert(f[0]);
            ++commits;
            const QStringList base{"diff-tree", "--root", "-r", "--no-commit-id", "--no-renames", "--no-color", "--no-ext-diff", "--no-textconv"};
            const auto names = run(root, base + QStringList{"--name-status", f[0]});
            const auto patch = run(root, base + QStringList{"-p", "--src-prefix=a/", "--dst-prefix=b/", f[0]});
            if (!names.succeeded() || !patch.succeeded()) {
                ++unread;
                continue;
            }
            const auto byPath = git::splitDiffByFile(patch.out());
            QList<turns::Change> changes;
            for (const git::BranchDiffEntry& e : git::parseNameStatusOutput(names.out()))
                changes << turns::Change{e.path, e.status == 'D'   ? git::FileStatus::Deleted
                                                 : e.status == 'A' ? git::FileStatus::Added
                                                                   : git::FileStatus::Modified,
                                         byPath.value(e.path)};
            QElapsedTimer timer;
            timer.start();
            bool complete = true;
            const QList<risk::Finding> findings = risk::scan(changes, {}, &complete);
            slowest = std::max(slowest, timer.elapsed());
            if (!complete) err << root << ' ' << f[0].left(9) << ": too big to scan all of it\n";
            warned += !findings.isEmpty();
            for (const risk::Finding& w : findings)
                out << w.rule << '\t' << QDir(args[1]).relativeFilePath(root) << '\t' << f[0].left(12) << '\t' << w.path << ':'
                    << w.line << '\t' << w.message << '\n';
        }
        total += commits;
        err << QDir(args[1]).relativeFilePath(root) << '\t' << commits << " commits\n";
        err.flush();
    }
    err << "total\t" << total << " commits, " << warned << " with a warning, " << unread << " unreadable; slowest scan " << slowest
        << " ms\n";
    return 0;
}
