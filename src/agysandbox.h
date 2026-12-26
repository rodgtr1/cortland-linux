#pragma once

#include "codexsandbox.h"

#include <QString>
#include <QStringList>

// agy (Antigravity's CLI) in a sandboxed pane. ~/.gemini/antigravity-cli holds
// every project's conversations, so a sandbox gets a folder of its workspace's
// in its place, as with Codex (codexsandbox.h). But an agy conversation is a
// database and a folder of files, which can't have two names safely. So one
// begun in a sandbox stays in the workspace's folder, and ~/.gemini/
// antigravity-cli gets links to it: conversations/<id>.db and brain/<id>.
//
// agy outside follows whatever is in there, and a sandbox could swap a file for
// a link to any other. So the links are there only while no sandbox has the
// folder: they're removed before one starts, and put back when the last has
// ended and the folder holds nothing but plain files and folders. Whether one
// runs shows in a lock that bwrap itself holds (--lock-file), not the program
// in it: nothing depends on cortlandd living to see the end.
//
// When agy outside has one of the conversations open, a sandbox gets another
// folder of the workspace's. The conversations of all are brought into one again
// when none is in use.
namespace agysandbox {

using codexsandbox::MountPoint;
using codexsandbox::Workspace;

struct Prepared {
    QString folder;  // what takes the place of ~/.gemini/antigravity-cli
    QString lock;    // for bwrap to hold while the sandbox runs
    QString notice;  // for the person; may be set without a folder too
};
// For a pane that is about to start. Without a folder when agy isn't used here,
// or with a notice why none could be made.
Prepared prepare(const QString& base, const Workspace& workspace, const QString& paneId, const QList<MountPoint>& mounts);

// The sandbox of `paneId` has ended, or never started: puts the workspace's
// links back. False when a sandbox still has them, or is just ending.
bool ended(const QString& base, const QString& root, const QString& paneId);
// The same for every workspace, as after a crash. Then deletes the folders
// without conversations of workspaces that are gone from disk and not used for
// `maxAgeSeconds`.
void refresh(const QString& base, const QString& home, qint64 maxAgeSeconds = 24 * 60 * 60);
// Brings each workspace's copy of agy's login up to date, as
// codexsandbox::syncLogins does. Only ever copied in: agy inside renews its own
// copy, which leaves the person's as good as it was.
void syncLogins(const QString& base, const QString& home);

// Session Recall: each workspace's folders, which are read directly.
QStringList folders(const QString& base);
// The workspace of a file in one of them; empty when it's in none.
QString workspaceOf(const QString& base, const QString& path);
// Where a sandboxed pane's file under ~/.gemini/antigravity-cli really is;
// `path` itself when it isn't in the workspace's folder.
QString outsidePath(const QString& base, const Workspace& workspace, const QString& path);

// Whether a conversation can be resumed outside a sandbox now, having put its
// links back if they can be. Empty when it can; else why not, and what to do.
QString whyNotOutside(const QString& base, const QString& home, const QString& conversationId);

}  // namespace agysandbox
