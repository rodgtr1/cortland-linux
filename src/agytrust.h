#pragma once

#include <QJsonObject>
#include <QString>
#include <QStringList>

// agy (Antigravity's CLI) asks "is this folder safe?" in any folder not
// listed, by exact path, in trustedWorkspaces of
// ~/.gemini/antigravity-cli/settings.json; a trusted parent doesn't count. So
// each worktree Cortland makes would stop an agy worker or reviewer at that
// prompt. cortlandd's queue adds an item's worktree, which it made, there
// before an agy worker or reviewer starts in it (daemonqueue.cpp), only when
// the repository's main checkout is already listed (the same repository: no
// new trust), and takes out again only the entries it added (kept in a ledger
// under Cortland's state folder) once their folder is gone.
//
// Paths follow HOME (QDir::homePath()) unless a test points them elsewhere
// (setHomeForTesting).
namespace agytrust {

// The pure edit, on the parsed settings.
enum class Added { Added, AlreadyThere, MainNotTrusted, NoList, BadPath };
// Appends `worktree` to trustedWorkspaces if `mainCheckout` is in it and the
// worktree isn't. NoList: trustedWorkspaces is missing or not a list of
// strings; BadPath: either path is empty or relative. Either way nothing is
// changed.
Added addTrusted(QJsonObject& settings, const QString& mainCheckout, const QString& worktree);
// Removes each of `paths` from trustedWorkspaces; every other entry, key and
// the list's order stay. Returns how many it removed.
int removeTrusted(QJsonObject& settings, const QStringList& paths);

// agy also asks before it reads a `.git`, trusted folder or not, and a
// worktree's is a file: one line naming its folder in the repository. An agent
// looks there when git fails. The rule that allows reading that one file;
// empty for a path a rule can't name (agy's rules have `(`, `)` and `*`).
QString gitFileRule(const QString& worktree);
// Adds `rule` to permissions.allow, making either if missing. False, and
// nothing changed, if it's there or either isn't what it should be.
bool addAllowRule(QJsonObject& settings, const QString& rule);
// Removes each of `rules` from permissions.allow. Returns how many.
int removeAllowRules(QJsonObject& settings, const QStringList& rules);

// Whether argv starts agy (by its program's name).
bool isAgyCommand(const QStringList& argv);

QString settingsPath();  // ~/.gemini/antigravity-cli/settings.json
QString ledgerPath();    // ~/.local/state/cortland/agy-trusted.json
// Tests: both files under `home` in place of HOME (empty: HOME again). The
// daemon tests set it for the whole suite, so none touches the real files.
void setHomeForTesting(const QString& home);
QString homeForTesting();

// The file-level steps, safe to call from any thread (one at a time). They
// never create the settings file, skip (with a line in `log`) a file that is
// missing or doesn't parse, and write it atomically (temp file and rename;
// through a symlink to the file it points at, so the link stays). Only the
// settings edit is between the read and the write; the ledger is read before
// and written after.

// Trusts `worktree` for agy if `mainCheckout` is trusted, with its
// gitFileRule (also where it's trusted already), recording what it added as
// Cortland's once settings.json is saved: an entry recorded but never written
// could later take out the same path trusted by the person, while one written
// but not recorded is only left behind. True if it's trusted now.
bool trustWorktree(const QString& mainCheckout, const QString& worktree, QString* log = nullptr);
// Takes out the entries and rules Cortland added whose folder is gone, and
// forgets them; an entry or rule someone else added is never touched.
void forgetGone(QString* log = nullptr);

}  // namespace agytrust
