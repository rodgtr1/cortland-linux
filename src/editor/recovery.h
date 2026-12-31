#pragma once

#include "editortext.h"

#include <QDateTime>
#include <QList>
#include <QString>

// Snapshots of unsaved editor buffers, so a crash doesn't lose them: one
// private file each, in $XDG_STATE_HOME/cortland/recovery (~/.local/state when
// unset).
//
// A snapshot's name is <hash of the file's canonical path>-<who writes it>.json.
// Each open editor writes only its own, so neither a second window with the
// same file nor typing before a found snapshot is recovered or discarded can
// overwrite another's edits. One whose editor is gone (its process ended, or
// the editor closed without saving or discarding) is an orphan, which opening
// the file offers.
//
// For the GUI thread. Writes happen on a thread of their own, in order;
// everything else waits for those under way.
namespace editorrecovery {

struct Snapshot {
    QString file;            // the snapshot's own file
    QString path;            // the canonical path of the file it's of
    editorfile::Stamp base;  // that file, as the buffer was last read or saved
    QDateTime savedAt;
    QString text;
};

QString folder();

// A name for a new editor's snapshots of `path`, its own until released.
QString claim(const QString& path);
// The editor is gone: what it left, if anything, is an orphan now.
void release(const QString& file);

void write(const Snapshot& snapshot);
// The same, done when it returns; false when it couldn't be written.
bool writeNow(const Snapshot& snapshot);
void remove(const QString& file);
// Waits for the writes under way.
void flush();

// The snapshots of `path` that no editor is writing, newest first.
QList<Snapshot> orphans(const QString& path);

}  // namespace editorrecovery
