#include "gitbranch.h"

#include "gitwatch.h"
#ifndef CORTLANDD_DAEMON
#include "workspacebackend.h"
#endif

#include <QDir>
#include <QFile>
#include <QFileInfo>

namespace git {

HeadInfo headAtLocal(const QString& directory) {
    if (directory.isEmpty()) return {};
    QDir dir(directory);
    // Walk up to the first directory holding a .git (a directory, or the
    // file a linked worktree or submodule has).
    while (!QFileInfo::exists(dir.filePath(".git"))) {
        if (!dir.cdUp()) return {};
    }
    const QString root = dir.absolutePath();
    const bool linked = QFileInfo(dir.filePath(".git")).isFile();
    const QString gitDir = gitwatch::gitDirectory(root);
    if (gitDir.isEmpty()) return {root, {}, linked};
    QFile head(gitDir + "/HEAD");
    if (!head.open(QIODevice::ReadOnly)) return {root, {}, linked};
    const QByteArray text = head.readLine(512).trimmed();
    if (text.startsWith("ref: ")) {
        QString ref = QString::fromUtf8(text.mid(5));
        // A reftable repository keeps a placeholder here; the branch then
        // isn't readable without git, so show none rather than a wrong one.
        if (ref == "refs/heads/.invalid") return {root, {}, linked};
        if (ref.startsWith("refs/heads/")) ref = ref.mid(11);
        return {root, ref, linked};
    }
    // Detached: HEAD holds the commit itself.
    return {root, QString::fromLatin1(text.left(7)), linked};
}

HeadInfo headAt(const QString& directory) {
    if (directory.isEmpty()) return {};
#ifndef CORTLANDD_DAEMON
    if (WorkspaceBackend* b = WorkspaceBackend::current(); b && b->isRemote()) {
        const workspace::HeadResult r = b->headAt(directory, directory);
        return r.ok ? HeadInfo{r.root, r.branch, r.linkedWorktree} : HeadInfo{};
    }
#endif
    return headAtLocal(directory);
}

} // namespace git
