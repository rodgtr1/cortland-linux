#pragma once

#include <QList>
#include <QString>
#include <QStringList>

// Which of Claude Code's and Pi's conversations a sandboxed pane sees
// (sandbox.h): its workspace's, and no other project's.
//
// Both agents keep a folder per working directory, all in one parent:
//   ~/.claude/projects/<name>      the path with every character but an ASCII
//                                  letter or digit as "-"; past 200, cut there
//                                  with "-" and a hash of the path after it
//   ~/.pi/agent/sessions/<name>    the path with "/" and ":" as "-", in "--"
// So a name can stand for several paths (/w/app/old and /w/app-old), and a
// folder is taken for the workspace's only when nothing says otherwise.
//
// The parent is covered by a folder of the pane's own on the host (`paneFolder`),
// and the workspace's folders are mounted back over that. A conversation begun
// where no folder is mounted (a directory without one yet) lands in the pane's
// folder, and `publish` links it into the real one: the same file, so what the
// agent adds later is there too.
namespace sandboxsessions {

struct Workspace {
    QString home;
    // The workspace mounted read-write; empty when none is.
    QString root;
    QString workingDirectory;
    // Of a linked worktree, the main checkout (a bare repository's own folder).
    QString mainCheckout;
};

QString claudeFolderName(const QString& directory);
QString piFolderName(const QString& directory);

// One agent's conversations, as a pane sees them.
struct Store {
    QString name;    // its folder inside the pane's
    QString parent;  // the real folder holding every project's
    // The workspace's own folders in `parent`, whether or not they exist yet.
    // Claude Code keeps a linked worktree's memory with the main checkout, so
    // that one folder of the main checkout's is here, not its conversations.
    QStringList folders;
    // In those, conversations of a project whose path has the same name.
    QStringList foreign;
};
// Only for the agents that have been used here (their folder in home exists).
QList<Store> stores(const Workspace& workspace);

// Makes the pane's own folder in `base` (panelaunch::sandboxSessionsBase), with a copy of Claude Code's prompt history that
// has only the workspace's prompts, and returns it; empty when it can't be made.
QString preparePane(const QString& base, const QString& paneId, const Workspace& workspace);
QString historyCopy(const QString& paneFolder);

// Links what the pane's agents wrote in its own folder into the real ones: the
// folder it is named for when that is surely the workspace's, else the
// workspace root's. Never replaces anything. While the pane runs, a
// conversation that doesn't yet say where it began is left for `closing`.
// False when something couldn't be put in place; it stays in the pane's folder.
bool publish(const QString& paneFolder, bool closing);
bool publishPane(const QString& base, const QString& paneId, bool closing);

// Publishes what panes left behind (after a crash, say), and deletes the folders
// of those not in `livePanes` once everything in them is in place and they
// haven't been used for `maxAgeSeconds`. Returns how many went.
int tidy(const QString& base, const QStringList& livePanes, qint64 maxAgeSeconds = 24 * 60 * 60);

}  // namespace sandboxsessions
