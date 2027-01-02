#pragma once

#include "codexsandbox.h"

#include <QByteArray>
#include <QList>
#include <QString>
#include <QStringList>

#include <optional>

// Grok in a sandboxed pane. ~/.grok holds every project's conversations, its
// memory and the login, so a sandbox gets a folder of its workspace's in its
// place, as with Codex (codexsandbox.h), with the person's settings mounted over
// it read-only.
//
// A Grok conversation is a folder of files that are replaced as it goes on, so it
// can't have two names as Codex's do. One begun in a sandbox stays in the
// workspace's folder and resumes only in a sandboxed pane there: ~/.grok never
// gets a link to what a sandbox can write.
//
// The login is only ever copied in, without what could renew it. cortlandd has
// the person's own Grok renew theirs (tools/daemon/groklogin.h).
//
// Everything in the workspace's folder is taken as written by the sandbox.
namespace groksandbox {

using codexsandbox::MountPoint;
using codexsandbox::Workspace;

// What takes the place of ~/.grok for the sandboxes of `root`: ends like the
// real one, by which a log's agent is known (keptproof.cpp).
QString grokFolder(const QString& base, const QString& root);

// Something mounted read-only inside ~/.grok.
struct Setting {
    QString path;  // from ~/.grok
    QString source;
    bool folder = false;
};
// The person's settings, and what Grok runs or loads. For one that isn't there an
// empty stand-in from `standIns` (standInFolder), or else a sandbox could make it
// and have Grok, or the edit gate's check, go by it. Unlike other agents' it's
// not made in the real folder, which is Grok's alone; Grok takes an empty one
// as it does none.
QList<Setting> settings(const QString& home, const QString& standIns);
QString standInFolder(const QString& base);
// Private and empty in each sandbox: with the sockets of Grok's background server
// in a folder they share, one pane's Grok would run in another's sandbox.
const QStringList& privateFolders();

struct Prepared {
    QString folder;  // grokFolder; empty when Grok isn't used here, or it can't be made
    QString notice;  // for the person
};
// For a pane that is about to start.
Prepared prepare(const QString& base, const Workspace& workspace);

// Brings every workspace's copy of the login up to date: replaced when the
// person's changed, deleted when they signed out, or when theirs can't be read or
// isn't as Cortland knows it. Never writes in ~/.grok.
void syncLogins(const QString& base, const QString& home);
// Deletes the folders without conversations of workspaces that are gone from
// disk, not in `liveRoots` and not used for `maxAgeSeconds`.
void tidy(const QString& base, const QStringList& liveRoots, qint64 maxAgeSeconds = 24 * 60 * 60);

// Whether Grok has run in the workspace's sandboxes.
bool used(const QString& base, const QString& root);

// What a sandbox gets of a saved login: all of it but the refresh tokens.
// nullopt when `saved` isn't a login, or has one where Cortland doesn't know it.
std::optional<QByteArray> loginForSandbox(const QByteArray& saved);
// Whether it holds something to renew it with.
bool canRenew(const QByteArray& saved);
// When it expires (seconds since 1970); nullopt for one that doesn't.
std::optional<qint64> loginExpiry(const QByteArray& saved);
// The person's own, as saved; null when there is none.
QByteArray savedLogin(const QString& home, bool* gone = nullptr);

// Where a sandboxed pane's file under ~/.grok really is; `path` itself when it's
// somewhere else, or the workspace has no such folder.
QString outsidePath(const QString& base, const Workspace& workspace, const QString& path);
// Why a conversation can't be resumed in an ordinary pane, and where it can.
// Empty when it isn't a sandbox's.
QString whyNotOutside(const QString& base, const QString& home, const QString& conversationId);

}  // namespace groksandbox
