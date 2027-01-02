#include "groksandbox.h"

#include "pathutil.h"
#include "privatefiles.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSet>

#include <algorithm>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace groksandbox {
namespace {

using privatefiles::Fd;

const QString kGrok = QStringLiteral("/grok");
const QString kReal = QStringLiteral("/.grok");
const QString kAbout = QStringLiteral("/workspace.json");
const char* const kLogin = "auth.json";
constexpr qint64 kMaxLogin = 4 * 1024 * 1024;

// What Grok 1.0.116 loads settings or code from in ~/.grok. An empty file, `{}`
// or an empty folder stands in for a missing one.
enum class Kind { File, Json, Folder };
struct Known {
    const char* name;
    Kind kind;
};
const Known kSettings[] = {
    {"config.toml", Kind::File}, {"trusted_folders.toml", Kind::File}, {"sandbox.toml", Kind::File},
    {"requirements.toml", Kind::File}, {"managed_config.toml", Kind::File}, {"disabled-hooks", Kind::File},
    {"hooks-paths", Kind::File}, {"permission.toml", Kind::File}, {"pager.toml", Kind::File},
    {"keybindings.toml", Kind::File}, {"workspaced.toml", Kind::File}, {"AGENTS.md", Kind::File},
    {"CLAUDE.md", Kind::File},
    // An organization's policies, signed.
    {"managed_config.sig.json", Kind::File}, {"managed_identity.sig.json", Kind::File},
    {"managed_config.expired.sig.json", Kind::File}, {"team_hooks.json", Kind::File}, {"team_hooks.sig.json", Kind::File},
    {"mcp.json", Kind::Json}, {"lsp.json", Kind::Json}, {"settings.json", Kind::Json},
    {"hooks", Kind::Folder}, {"skills", Kind::Folder}, {"commands", Kind::Folder}, {"plugins", Kind::Folder},
    {"installed-plugins", Kind::Folder}, {"marketplace-cache", Kind::Folder}, {"bundled", Kind::Folder},
    {"bundles", Kind::Folder}, {"docs", Kind::Folder}, {"vendor", Kind::Folder}, {"bin", Kind::Folder},
    {"agents", Kind::Folder}, {"roles", Kind::Folder}, {"rules", Kind::Folder}, {"personas", Kind::Folder},
    {"workflows", Kind::Folder}, {"extensions", Kind::Folder},
};
// Parts of an install, where its programs run from: only when they're there.
const char* const kInstalled[] = {"downloads", "runtime", "completions", "local-admission", "package.json", "node_modules"};

QString lockPath(const QString& base) { return base + QStringLiteral("/grok.lock"); }

QStringList workspaceFolders(const QString& base) {
    QStringList out;
    if (QFileInfo(base).isSymLink()) return out;
    for (const QFileInfo& f : QDir(base).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks))
        if (QFileInfo(f.filePath() + kGrok + kReal).isDir()) out << f.filePath();
    return out;
}

// The conversations in a workspace's folder, by id. Links aren't followed.
QSet<QString> conversationsIn(const QString& folder) {
    QSet<QString> out;
    const auto folders = QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot | QDir::NoSymLinks;
    const QString sessions = folder + kGrok + kReal + QStringLiteral("/sessions");
    if (QFileInfo(sessions).isSymLink()) return out;
    for (const QString& cwd : QDir(sessions).entryList(folders))
        for (const QFileInfo& f : QDir(sessions + QLatin1Char('/') + cwd).entryInfoList(folders))
            if (const QFileInfo log(f.filePath() + QStringLiteral("/updates.jsonl")); log.isFile() && !log.isSymLink())
                out.insert(f.fileName());
    return out;
}

// A name for something that renews a login, however it's written.
bool isRefreshToken(const QString& key) {
    QString plain;
    for (const QChar c : key)
        if (c.isLetterOrNumber()) plain += c.toLower();
    return plain.contains(QLatin1String("refreshtoken"));
}

void stringsIn(const QJsonValue& v, QStringList& out) {
    if (v.isString() && !v.toString().isEmpty()) out << v.toString();
    for (const QJsonValue& e : v.toArray()) stringsIn(e, out);
    const QJsonObject o = v.toObject();
    for (auto it = o.begin(); it != o.end(); ++it) stringsIn(it.value(), out);
}

// `value` without its refresh tokens, which are added to `taken`.
QJsonValue withoutRefreshTokens(const QJsonValue& value, QStringList& taken) {
    if (value.isArray()) {
        QJsonArray out;
        for (const QJsonValue& v : value.toArray()) out.append(withoutRefreshTokens(v, taken));
        return out;
    }
    if (!value.isObject()) return value;
    QJsonObject out;
    const QJsonObject o = value.toObject();
    for (auto it = o.begin(); it != o.end(); ++it) {
        if (isRefreshToken(it.key())) stringsIn(it.value(), taken);
        else out.insert(it.key(), withoutRefreshTokens(it.value(), taken));
    }
    return out;
}

// An entry's `expires_at`. False when there is one that can't be read.
bool readExpiry(const QJsonObject& entry, std::optional<qint64>* expires) {
    const QJsonValue v = entry.value(QStringLiteral("expires_at"));
    if (v.isUndefined() || v.isNull()) return true;
    // Grok writes more digits of a second than Qt reads.
    static const QRegularExpression fraction(QStringLiteral("(\\.\\d{1,3})\\d*"));
    const QDateTime at = QDateTime::fromString(v.toString().replace(fraction, QStringLiteral("\\1")), Qt::ISODateWithMs);
    if (!at.isValid()) return false;
    *expires = at.toSecsSinceEpoch();
    return true;
}

// The logins in a saved file, by who issued them; nullopt when it isn't as Grok
// writes it. Empty when signed out.
std::optional<QJsonObject> loginsIn(const QByteArray& saved) {
    const QJsonDocument doc = QJsonDocument::fromJson(saved);
    if (!doc.isObject()) return std::nullopt;
    const QJsonObject logins = doc.object();
    for (const QJsonValue& v : logins) {
        std::optional<qint64> expires;
        if (v.toObject().value(QStringLiteral("key")).toString().isEmpty() || !readExpiry(v.toObject(), &expires)) return std::nullopt;
    }
    return logins;
}

// The copy for a saved login. `known`: false when that can't be read or used.
std::optional<QByteArray> copyOf(const QString& home, bool* known) {
    bool gone = false;
    const QByteArray saved = savedLogin(home, &gone);
    const auto logins = gone ? std::optional(QJsonObject()) : loginsIn(saved);
    const auto copy = logins && !logins->isEmpty() ? loginForSandbox(saved) : std::nullopt;
    if (known) *known = copy || (logins && logins->isEmpty());
    return copy;
}

// Puts the copy in a workspace's folder, or takes it away when there is none.
void syncLoginInto(const QString& folder, const std::optional<QByteArray>& copy) {
    const Fd grok = privatefiles::openFolder(folder + kGrok + kReal);
    if (!grok.ok()) return;
    if (!copy) {
        ::unlinkat(grok.get(), kLogin, 0);
        return;
    }
    struct stat st {};
    const Fd now = privatefiles::holdRegular(grok.get(), kLogin, &st);
    if (now.ok() && (st.st_mode & 0777) == 0600 && privatefiles::read(now, kMaxLogin) == *copy) return;
    if (!privatefiles::saveInto(grok.get(), kLogin, *copy, folder))
        qWarning("Couldn't update Grok's login for the sandboxes in %s", qPrintable(folder));
}

bool makeStandIns(const QString& base) {
    const QString folder = standInFolder(base);
    return privatefiles::makePrivateFolder(folder + QStringLiteral("/folder")) &&
           privatefiles::save(folder + QStringLiteral("/file"), {}) && privatefiles::save(folder + QStringLiteral("/json"), "{}\n");
}

QString shown(const QString& path, const QString& home) {
    return pathutil::isWithin(path, home) ? QLatin1Char('~') + path.mid(home.size()) : path;
}

}  // namespace

QString grokFolder(const QString& base, const QString& root) { return codexsandbox::workspaceFolder(base, root) + kGrok + kReal; }

QString standInFolder(const QString& base) { return base + QStringLiteral("/grok-empty"); }

const QStringList& privateFolders() {
    static const QStringList out{QStringLiteral("daemon")};
    return out;
}

QList<Setting> settings(const QString& home, const QString& standIns) {
    const QString grok = home + kReal + QLatin1Char('/');
    QList<Setting> out;
    QSet<QString> names;
    for (const Known& k : kSettings) {
        const QString name = QLatin1String(k.name);
        names.insert(name);
        // A link that leads nowhere counts as missing.
        if (const QFileInfo f(grok + name); f.exists()) {
            out.append({name, f.filePath(), f.isDir()});
            continue;
        }
        const QString empty = standIns + QLatin1String(k.kind == Kind::Folder ? "/folder" : k.kind == Kind::Json ? "/json" : "/file");
        if (!standIns.isEmpty() && QFileInfo::exists(empty)) out.append({name, empty, k.kind == Kind::Folder});
    }
    for (const char* name : kInstalled)
        if (const QFileInfo f(grok + QLatin1String(name)); f.exists()) out.append({QLatin1String(name), f.filePath(), f.isDir()});
    // Scripts such as a status line's, and settings and instructions a later Grok
    // may have. Its own data there is never one of these, but for a readme.
    for (const QFileInfo& f : QDir(grok).entryInfoList(QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot)) {
        static const QSet<QString> kinds{QStringLiteral("toml"), QStringLiteral("md"), QStringLiteral("sh"), QStringLiteral("bash"),
                                         QStringLiteral("zsh"), QStringLiteral("fish"), QStringLiteral("py"), QStringLiteral("js"),
                                         QStringLiteral("mjs"), QStringLiteral("cjs"), QStringLiteral("ts"), QStringLiteral("rb"),
                                         QStringLiteral("pl")};
        if (names.contains(f.fileName()) || f.fileName() == QLatin1String("README.md") || f.fileName() == QLatin1String(kLogin)) continue;
        if (f.fileName() != QLatin1String("package.json") && (f.isExecutable() || kinds.contains(f.suffix().toLower())))
            out.append({f.fileName(), f.filePath(), false});
    }
    return out;
}

Prepared prepare(const QString& base, const Workspace& w) {
    if (!QFileInfo(w.home + kReal).isDir()) return {};
    const QString folder = codexsandbox::workspaceFolder(base, w.root), grok = folder + kGrok + kReal;
    const QJsonObject about{{QStringLiteral("home"), w.home}, {QStringLiteral("root"), w.root}};
    const bool made = privatefiles::makePrivateFolder(base) && privatefiles::makePrivateFolder(folder) &&
                      privatefiles::makePrivateFolder(folder + kGrok) && privatefiles::makePrivateFolder(grok) &&
                      privatefiles::save(folder + kAbout, QJsonDocument(about).toJson());
    const privatefiles::Lock lock(made ? lockPath(base) : QString());
    if (!lock.ok() || !makeStandIns(base))
        return {{}, QStringLiteral("Grok isn't signed in here, and its conversations won't be kept: %1 can't be written.").arg(folder)};
    QList<MountPoint> mounts;
    for (const Setting& s : settings(w.home, standInFolder(base))) mounts.append({s.path, s.folder});
    for (const QString& name : privateFolders()) mounts.append({name, true});
    codexsandbox::clearMountPoints(folder, grok, mounts);

    Prepared out{grok, {}};
    bool known = true;
    const auto copy = copyOf(w.home, &known);
    syncLoginInto(folder, copy);
    if (!known)
        out.notice = QStringLiteral("Grok isn't signed in here: Cortland couldn't read your Grok login in ~/.grok/auth.json, or doesn't "
                                    "know its format. Ordinary panes aren't affected.");
    else if (const auto expires = copy ? loginExpiry(*copy) : std::nullopt; expires && *expires <= QDateTime::currentSecsSinceEpoch())
        out.notice = QStringLiteral("Grok's login has expired. Cortland tries to renew it; if Grok still isn't signed in here, use it "
                                    "once in an ordinary pane, as a sign-in inside a sandbox isn't kept.");
    // So that Grok isn't a new installation in each workspace, and doesn't ask
    // there again about an update the person put off.
    const Fd own = privatefiles::openFolder(grok);
    for (const char* name : {"agent_id", "version.json"}) {
        struct stat st {};
        if (qstrcmp(name, "agent_id") == 0 && ::fstatat(own.get(), name, &st, AT_SYMLINK_NOFOLLOW) == 0) continue;
        if (const QByteArray data = codexsandbox::readOwnFile(w.home + kReal + QLatin1Char('/') + QLatin1String(name)); !data.isEmpty())
            privatefiles::saveInto(own.get(), name, data, folder);
    }
    return out;
}

void syncLogins(const QString& base, const QString& home) {
    const QStringList folders = workspaceFolders(base);
    if (folders.isEmpty()) return;
    const privatefiles::Lock lock(lockPath(base));
    if (!lock.ok()) return;
    const auto copy = copyOf(home, nullptr);
    for (const QString& folder : folders)
        if (const auto w = codexsandbox::workspaceOf(folder); w && w->home == home) syncLoginInto(folder, copy);
}

void tidy(const QString& base, const QStringList& liveRoots, qint64 maxAgeSeconds) {
    const QStringList folders = workspaceFolders(base);
    if (folders.isEmpty()) return;
    const QDateTime cutoff = QDateTime::currentDateTimeUtc().addSecs(-maxAgeSeconds);
    const privatefiles::Lock lock(lockPath(base));
    if (!lock.ok()) return;
    for (const QString& folder : folders) {
        const auto w = codexsandbox::workspaceOf(folder);
        if (!w || w->root.isEmpty() || liveRoots.contains(w->root) || QFileInfo::exists(w->root)) continue;
        // The workspace file is written anew at each start. Conversations are only
        // here, so a folder with any is kept.
        if (QFileInfo(folder + kAbout).lastModified().toUTC() >= cutoff || !conversationsIn(folder).isEmpty()) continue;
        if (QDir(folder + kGrok).removeRecursively()) codexsandbox::removeIfUnused(folder);
    }
}

bool used(const QString& base, const QString& root) {
    const QString grok = grokFolder(base, root);
    return QFileInfo::exists(grok + QStringLiteral("/logs")) || QFileInfo::exists(grok + QStringLiteral("/sessions"));
}

std::optional<QByteArray> loginForSandbox(const QByteArray& saved) {
    const auto logins = loginsIn(saved);
    if (!logins || logins->isEmpty()) return std::nullopt;
    QStringList taken, left;
    const QJsonObject copy = withoutRefreshTokens(*logins, taken).toObject();
    // The same token under a name Cortland doesn't know would still renew it.
    stringsIn(copy, left);
    for (const QString& token : std::as_const(taken))
        for (const QString& s : std::as_const(left))
            if (s.contains(token)) return std::nullopt;
    return QJsonDocument(copy).toJson(QJsonDocument::Compact);
}

bool canRenew(const QByteArray& saved) {
    QStringList taken;
    withoutRefreshTokens(QJsonDocument::fromJson(saved).object(), taken);
    return !taken.isEmpty();
}

std::optional<qint64> loginExpiry(const QByteArray& saved) {
    const auto logins = loginsIn(saved);
    if (!logins) return std::nullopt;
    std::optional<qint64> last;
    for (const QJsonValue& v : *logins) {
        std::optional<qint64> expires;
        readExpiry(v.toObject(), &expires);
        if (!expires) return std::nullopt;
        last = std::max(last.value_or(0), *expires);
    }
    return last;
}

QByteArray savedLogin(const QString& home, bool* gone) {
    return codexsandbox::readOwnFile(home + kReal + QLatin1Char('/') + QLatin1String(kLogin), gone);
}

QString outsidePath(const QString& base, const Workspace& w, const QString& reported) {
    const QString path = QDir::cleanPath(reported), real = w.home + kReal + QLatin1Char('/');
    const QString grok = grokFolder(base, w.root);
    return path.startsWith(real) && QFileInfo(grok).isDir() ? grok + QLatin1Char('/') + path.mid(real.size()) : reported;
}

QString whyNotOutside(const QString& base, const QString& home, const QString& conversationId) {
    if (conversationId.isEmpty() || conversationId.contains(QLatin1Char('/'))) return {};
    // A sandbox can give a folder of its own the name of any.
    const QString outside = home + kReal + QStringLiteral("/sessions");
    for (const QString& cwd : QDir(outside).entryList(QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot))
        if (QFileInfo(outside + QLatin1Char('/') + cwd + QLatin1Char('/') + conversationId).isDir()) return {};
    for (const QString& folder : workspaceFolders(base)) {
        if (!conversationsIn(folder).contains(conversationId)) continue;
        const auto w = codexsandbox::workspaceOf(folder);
        if (!w || w->home != home) continue;
        return QStringLiteral("This Grok conversation was begun in a sandboxed pane %1, and can only be resumed in one. Open a "
                              "sandboxed pane there and run: grok --resume %2")
            .arg(w->root.isEmpty() ? QStringLiteral("without a project folder") : QStringLiteral("of ") + shown(w->root, home),
                 conversationId);
    }
    return {};
}

}  // namespace groksandbox
