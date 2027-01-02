#pragma once

#include <QByteArray>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

#include <optional>

// Codex in a sandboxed pane (sandbox.h). ~/.codex holds every project's
// conversations, prompts and databases, so a sandbox gets another in its
// place: a folder that all the sandboxes of one workspace share, kept between
// them, with the person's settings mounted over it read-only.
//
// Conversations are one file each (sessions/YYYY/MM/DD/rollout-*.jsonl), and
// stay in ~/.codex/sessions: the workspace's are hard linked into its folder,
// and ones begun there are linked out. What Codex adds is then in both.
// Codex makes its databases again from them.
//
// The login is only ever copied in, without its refresh token: nothing in a
// sandbox can renew it, or put another account's in its place outside.
// cortlandd has the person's own Codex renew it (codexlogin.h).
//
// Everything in the workspace's folder is taken as written by the sandbox.
namespace codexsandbox {

struct Workspace {
    QString home;
    // The workspace mounted read-write; empty when none is.
    QString root;
};

// Something mounted inside ~/.codex, which the folder must have a place for.
struct MountPoint {
    QString path;  // from ~/.codex
    bool folder = false;
};

// The folder for `root` in `base` (panelaunch::sandboxAgentsBase), and what
// takes the place of ~/.codex in it.
QString workspaceFolder(const QString& base, const QString& root);
QString codexFolder(const QString& base, const QString& root);

// Whose folder that is, from the note Cortland keeps beside what a sandbox can write.
std::optional<Workspace> workspaceOf(const QString& folder);
// A file of the person's own, as a login; a link is followed. `gone` is set only
// when it surely isn't there.
QByteArray readOwnFile(const QString& path, bool* gone = nullptr);

// Moves what a sandbox put where a mount in `inside` goes, and that can't take
// it, out of the way, into `folder`: a link, or a file for a folder. bwrap
// wouldn't start.
void clearMountPoints(const QString& folder, const QString& inside, const QList<MountPoint>& mounts);
// Deletes a workspace's folder (workspaceFolder) once no agent has anything in it.
void removeIfUnused(const QString& folder);

// Gets the workspace's folder ready for a pane, with its conversations and the
// login, and returns codexFolder. Empty when Codex isn't used here (no
// ~/.codex), or with `problem` saying why it can't be made.
QString prepare(const QString& base, const Workspace& workspace, const QList<MountPoint>& mounts, QString* problem = nullptr);

// Links conversations begun in the workspace's sandboxes into ~/.codex/sessions.
// Only a regular file named as Codex does, whose own first line says it is that
// conversation and began in the workspace; never over or beside one that's
// there. One that was there once and is gone was deleted: it isn't put back.
// `closing`: no more is coming (a copy is made where a link can't be).
void publish(const QString& base, const QString& root, bool closing);

// Publishes for every workspace, and deletes the folders of those that are gone
// from disk, not in `liveRoots` and not used for `maxAgeSeconds`, once each
// conversation in them is in ~/.codex too. Returns how many went.
int tidy(const QString& base, const QStringList& liveRoots, qint64 maxAgeSeconds = 24 * 60 * 60);

// Brings every workspace's copies of Codex's logins (auth.json, and the MCP
// servers' .credentials.json) up to date: replaced when the person's changed,
// deleted when they signed out. One that can't be read, or isn't a whole login,
// changes nothing. Never writes in ~/.codex.
void syncLogins(const QString& base, const QString& home);

// Whether Codex has run in the workspace's sandboxes.
bool used(const QString& base, const QString& root);

// What a sandbox gets of a saved login: all of it but the refresh tokens.
// nullopt when `saved` isn't a usable login.
std::optional<QByteArray> loginForSandbox(const QByteArray& saved);
// When a login's access token expires (seconds since 1970); nullopt for one
// that doesn't, such as an API key, or that doesn't say.
std::optional<qint64> loginExpiry(const QByteArray& saved);
// The person's own, as saved; null when there is none.
QByteArray savedLogin(const QString& home);

}  // namespace codexsandbox
