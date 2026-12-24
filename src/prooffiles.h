#pragma once

#include "proof.h"

#include <QJsonObject>
#include <QList>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVariantList>

// What a proof was made from, for the person to open from the card: the proof
// as the agent sent it, and the whole output of what Cortland ran for it. One
// folder per proof in Cortland's own data, never in a repository, readable by
// this user only (protocol.md, "The raw material").
//
// A folder's path comes from the pane that sent the proof and when Cortland
// got it, so whoever shows a proof finds its files without being told: no path
// is stored with the proof, or read from the agent.
namespace prooffiles {

// The most of a proof's own text that's kept: as much as cortland-ctl reads.
constexpr qsizetype kMaxSent = 1024 * 1024;

// $XDG_STATE_HOME/cortland/proofs (~/.local/state when unset; on a managed
// remote host, Cortland's own folder there). If that's inside a repository,
// /tmp/cortland-proofs-<uid>.
QString baseDirectory();
// The folder of the proof `paneId` sent at `atMs`. Empty without either.
QString directory(const QString& paneId, qint64 atMs, const QString& base = baseDirectory());
// Makes it, owner-only. Empty when it can't be, or would be in a repository.
QString ensure(const QString& paneId, qint64 atMs, const QString& base = baseDirectory());

QString sentPath(const QString& dir);           // the proof as sent
QString partPath(const QString& dir, int part);  // a command part's output, from 0
QString sitePath(const QString& dir);           // the site's, for the screenshot parts

// Saves the proof as sent in `dir`. `text` is what the agent wrote, when its
// cortland-ctl passed it on; `arrived` is the proof Cortland was given, saved
// instead when there's no text, it's over kMaxSent, or it says something else.
bool saveSent(const QString& dir, const QString& text, const QJsonObject& arrived);

// Where the output of the commands about to run goes, in prepareCommands'
// order: one path for each part it made "running". Empty paths without a `dir`.
QStringList commandFiles(const QString& dir, const proof::Proof& p);
// They ran, and `p` has the results: what each printed takes the place of what
// the run before left. A part that didn't run, or printed nothing, has no file.
void takeOutput(const QString& dir, const proof::Proof& p, bool commands, bool shots);
// The run was stopped: what it had printed goes, and the files before it stay.
void discardOutput(const QString& dir);

// For the card: [{label, path, exists}], the proof as sent and then each part
// with output or a site log. `exists` is false for one that has gone.
QVariantList list(const QString& paneId, const proof::Proof& p, const QString& base = baseDirectory());
// A plain file of this user's, not a link.
bool isThere(const QString& path);

// Deletes the folders of proofs that can't be opened any more. Whoever keeps
// proofs has one, and tells it hourly which can still be opened.
class Keeper {
public:
    // This Cortland's to delete: a proof it took, or was handed.
    void track(const QString& dir);
    // Marks `live` as in use, then deletes the tracked ones that aren't live
    // and weren't in use for `unusedSeconds`. One no Cortland tracks any more
    // (it was killed) goes after `maxAgeSeconds`.
    void tidy(const QSet<QString>& live, const QString& base = baseDirectory(), qint64 unusedSeconds = 60 * 60,
              qint64 maxAgeSeconds = 14 * 24 * 60 * 60);

private:
    QSet<QString> m_mine;
};

}  // namespace prooffiles
