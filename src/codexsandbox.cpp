#include "codexsandbox.h"

#include "pathutil.h"
#include "privatefiles.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSet>

#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace codexsandbox {
namespace {

using privatefiles::Fd;

constexpr qint64 kMaxFirstLine = 8 * 1024 * 1024;
constexpr qint64 kMaxLogin = 4 * 1024 * 1024;

const QString kCodex = QStringLiteral("/codex");
const QString kAbout = QStringLiteral("/workspace.json");
const char* const kLogins[] = {"auth.json", ".credentials.json"};

QString lockPath(const QString& base) { return base + QStringLiteral("/codex.lock"); }

// The id in a conversation's file name; empty when Codex doesn't name one so.
QString idOf(const QString& name, bool compressed = false) {
    static const QRegularExpression plain(QStringLiteral(
        "\\Arollout-\\d{4}-\\d\\d-\\d\\dT[\\d-]+-([0-9a-f]{8}(?:-[0-9a-f]{4}){3}-[0-9a-f]{12})\\.jsonl(\\.zst)?\\z"));
    const auto m = plain.match(name);
    return m.hasMatch() && (compressed || m.capturedLength(2) == 0) ? m.captured(1) : QString();
}

struct Conversation {
    QByteArray folder[3];  // YYYY, MM, DD
    QString name;
};

QStringList entries(const Fd& folder, QDir::Filters filters) {
    return QDir(QStringLiteral("/proc/self/fd/%1").arg(folder.get())).entryList(filters | QDir::Hidden | QDir::NoDotAndDotDot);
}

// The files three folders of digits down from `sessions`, by descriptor.
template <typename Visit>
void eachConversation(const Fd& sessions, Visit visit) {
    static const QRegularExpression digits(QStringLiteral("\\A\\d{2,4}\\z"));
    Conversation c;
    auto walk = [&](auto&& self, const Fd& at, int depth) -> void {
        if (depth == 3) {
            for (const QString& name : entries(at, QDir::Files | QDir::System)) {
                c.name = name;
                if (!idOf(name).isEmpty()) visit(at, c);
            }
            return;
        }
        for (const QString& name : entries(at, QDir::Dirs)) {
            if (!digits.match(name).hasMatch()) continue;
            c.folder[depth] = QFile::encodeName(name);
            const Fd next = privatefiles::openFolderAt(at.get(), c.folder[depth]);
            if (next.ok()) self(self, next, depth + 1);
        }
    };
    if (sessions.ok()) walk(walk, sessions, 0);
}

Fd folderFor(const Fd& sessions, const Conversation& c) {
    Fd year = privatefiles::openFolderAt(sessions.get(), c.folder[0], true);
    if (!year.ok()) return {};
    Fd month = privatefiles::openFolderAt(year.get(), c.folder[1], true);
    if (!month.ok()) return {};
    return privatefiles::openFolderAt(month.get(), c.folder[2], true);
}

// ~/.codex/sessions, which may itself be a link (someone's dotfiles).
Fd realSessions(const QString& home, bool create) {
    const QString path = home + QStringLiteral("/.codex/sessions");
    if (create && !QFileInfo::exists(path) && !QFileInfo(path).isSymLink()) privatefiles::makePrivateFolder(path);
    const QString real = QFileInfo(path).canonicalFilePath();
    return real.isEmpty() ? Fd() : privatefiles::openFolder(real);
}

// Where the conversation in `file` began, when its first line says that it's
// the one called `id`. Empty otherwise, as while that line is being written.
QString startedIn(const Fd& file, const QString& id) {
    const QJsonObject line = QJsonDocument::fromJson(privatefiles::firstLine(file, kMaxFirstLine)).object();
    const QJsonObject meta = line.value(QStringLiteral("payload")).toObject();
    if (line.value(QStringLiteral("type")).toString() != QLatin1String("session_meta") ||
        meta.value(QStringLiteral("id")).toString() != id)
        return {};
    const QString cwd = meta.value(QStringLiteral("cwd")).toString();
    return cwd.startsWith(QLatin1Char('/')) ? QDir::cleanPath(cwd) : QString();
}

// Whether a conversation begun in `cwd` is the workspace's. With no workspace,
// only what began where a pane without one starts: home, or a folder holding it.
bool belongs(const QString& cwd, const Workspace& w) {
    if (cwd.isEmpty()) return false;
    return w.root.isEmpty() ? pathutil::isWithin(w.home, cwd) : pathutil::isWithin(cwd, w.root);
}

// Each conversation that is or was in ~/.codex/sessions: where it began, as it
// said when first seen there. A sandbox can rewrite the first line of one it
// has, so what a file says later isn't asked again, or it could pass one off
// as another project's and be read into that project's sandboxes.
class Ledger {
public:
    explicit Ledger(const QString& base) : m_path(base + QStringLiteral("/codex-conversations.json")) {
        QFile f(m_path);
        if (!f.open(QIODevice::ReadOnly)) return;
        const QJsonObject o = QJsonDocument::fromJson(f.readAll()).object();
        for (auto it = o.begin(); it != o.end(); ++it) m_startedIn.insert(it.key(), it.value().toString());
    }
    bool has(const QString& id) const { return m_startedIn.contains(id); }
    QString startedIn(const QString& id) const { return m_startedIn.value(id); }
    void add(const QString& id, const QString& cwd) {
        m_startedIn.insert(id, cwd);
        m_changed = true;
    }
    bool save() {
        if (!m_changed) return true;
        QJsonObject o;
        for (auto it = m_startedIn.cbegin(); it != m_startedIn.cend(); ++it) o.insert(it.key(), it.value());
        m_changed = !privatefiles::save(m_path, QJsonDocument(o).toJson(QJsonDocument::Compact));
        return !m_changed;
    }

private:
    QString m_path;
    QHash<QString, QString> m_startedIn;
    bool m_changed = false;
};

bool sameFile(const struct stat& a, const struct stat& b) { return a.st_dev == b.st_dev && a.st_ino == b.st_ino; }

// Whether `longer` begins with all of `shorter`.
bool continues(const Fd& longer, const Fd& shorter) {
    QFile a(QStringLiteral("/proc/self/fd/%1").arg(longer.get())), b(QStringLiteral("/proc/self/fd/%1").arg(shorter.get()));
    if (!a.open(QIODevice::ReadOnly) || !b.open(QIODevice::ReadOnly)) return false;
    while (true) {
        const QByteArray part = b.read(1024 * 1024);
        if (part.isEmpty()) return b.atEnd();
        if (a.read(part.size()) != part) return false;
    }
}

// Links the workspace's conversations into its folder, and notes where every
// one in ~/.codex/sessions began.
void linkIn(const QString& folder, const Workspace& w, Ledger& ledger, bool* otherFileSystem) {
    const Fd real = realSessions(w.home, false);
    const Fd codex = privatefiles::openFolder(folder + kCodex);
    const Fd own = privatefiles::openFolderAt(codex.get(), "sessions", true);
    if (!real.ok() || !own.ok()) return;
    eachConversation(real, [&](const Fd& at, const Conversation& c) {
        const QByteArray name = QFile::encodeName(c.name);
        const QString id = idOf(c.name);
        struct stat there {}, here {};
        const Fd file = privatefiles::holdRegular(at.get(), name, &there);
        if (!file.ok()) return;
        if (!ledger.has(id)) {
            const QString cwd = startedIn(file, id);
            if (cwd.isEmpty()) return;
            ledger.add(id, cwd);
        }
        if (w.root.isEmpty() || !belongs(ledger.startedIn(id), w)) return;
        const Fd to = folderFor(own, c);
        if (!to.ok()) return;
        if (privatefiles::linkHeld(file, to.get(), name)) return;
        if (errno == EXDEV) {
            *otherFileSystem = true;
            privatefiles::copyHeld(file, to.get(), name);
            return;
        }
        // Codex outside writes a new file when it unpacks an old conversation.
        // The one here then gives way if that has all of it.
        const Fd mine = privatefiles::holdRegular(to.get(), name, &here);
        if (!mine.ok() || sameFile(there, here)) return;
        if (!continues(file, mine)) {
            qWarning("Codex conversation %s continued both in a sandbox and outside it: each keeps its own", qPrintable(id));
            return;
        }
        const Fd staging = privatefiles::openFolder(folder);
        ::unlinkat(staging.get(), ".linking", 0);
        if (privatefiles::linkHeld(file, staging.get(), ".linking"))
            ::renameat(staging.get(), ".linking", to.get(), name.constData());
    });
}

// Without anything called refresh_token, however deep. `blank` keeps the field,
// empty: Codex takes an auth.json that lacks it for no login at all.
QJsonValue withoutRefreshTokens(const QJsonValue& value, bool blank) {
    if (value.isArray()) {
        QJsonArray out;
        for (const QJsonValue& v : value.toArray()) out.append(withoutRefreshTokens(v, blank));
        return out;
    }
    if (!value.isObject()) return value;
    QJsonObject out;
    const QJsonObject o = value.toObject();
    for (auto it = o.begin(); it != o.end(); ++it) {
        if (it.key() != QLatin1String("refresh_token")) out.insert(it.key(), withoutRefreshTokens(it.value(), blank));
        else if (blank) out.insert(it.key(), QString());
    }
    return out;
}

std::optional<QByteArray> credentialsForSandbox(const QByteArray& saved) {
    const QJsonDocument doc = QJsonDocument::fromJson(saved);
    if (!doc.isObject()) return std::nullopt;
    return QJsonDocument(withoutRefreshTokens(doc.object(), false).toObject()).toJson(QJsonDocument::Compact);
}

// One of the person's login files.
QByteArray savedFile(const QString& home, const char* name, bool* gone = nullptr) {
    return readOwnFile(home + QStringLiteral("/.codex/") + QLatin1String(name), gone);
}

void syncLoginsInto(const QString& folder, const QString& home) {
    const Fd codex = privatefiles::openFolder(folder + kCodex);
    if (!codex.ok()) return;
    for (const char* name : kLogins) {
        bool gone = false;
        const QByteArray saved = savedFile(home, name, &gone);
        if (gone) {
            ::unlinkat(codex.get(), name, 0);
            continue;
        }
        const auto copy = qstrcmp(name, "auth.json") == 0 ? loginForSandbox(saved) : credentialsForSandbox(saved);
        if (!copy) continue;
        struct stat st {};
        const Fd now = privatefiles::holdRegular(codex.get(), name, &st);
        if (now.ok() && (st.st_mode & 0777) == 0600 && privatefiles::read(now, kMaxLogin) == *copy) continue;
        if (!privatefiles::saveInto(codex.get(), name, *copy, folder))
            qWarning("Couldn't update Codex's login for the sandboxes in %s", qPrintable(folder));
    }
}

QStringList workspaceFolders(const QString& base) {
    QStringList out;
    if (QFileInfo(base).isSymLink()) return out;
    for (const QFileInfo& f : QDir(base).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks))
        if (QFileInfo(f.filePath() + kCodex).isDir()) out << f.filePath();
    return out;
}

// Every conversation's id in ~/.codex, whatever file it's in.
QSet<QString> knownOutside(const QString& home) {
    QSet<QString> out;
    for (const char* rel : {"sessions", "archived_sessions"}) {
        const QString top = QFileInfo(home + QStringLiteral("/.codex/") + QLatin1String(rel)).canonicalFilePath();
        if (top.isEmpty()) continue;
        QStringList pending{top};
        while (!pending.isEmpty()) {
            const QDir dir(pending.takeLast());
            for (const QString& name : dir.entryList(QDir::Files | QDir::System | QDir::Hidden))
                if (const QString id = idOf(name, true); !id.isEmpty()) out.insert(id);
            for (const QString& name : dir.entryList(QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot | QDir::NoSymLinks))
                pending << dir.filePath(name);
        }
    }
    return out;
}

// True once every conversation in the folder is in ~/.codex/sessions.
bool publishFolder(const QString& base, const QString& folder, bool closing) {
    const auto w = workspaceOf(folder);
    if (!w || !QFileInfo(w->home + QStringLiteral("/.codex")).isDir()) return false;
    const privatefiles::Lock lock(lockPath(base));
    if (!lock.ok()) return false;
    const Fd codex = privatefiles::openFolder(folder + kCodex);
    const Fd own = privatefiles::openFolderAt(codex.get(), "sessions");
    if (!own.ok()) return true;  // none yet
    const Fd real = realSessions(w->home, true);
    if (!real.ok()) return false;
    Ledger ledger(base);
    std::optional<QSet<QString>> outside;
    bool complete = true;
    eachConversation(own, [&](const Fd& at, const Conversation& c) {
        const QByteArray name = QFile::encodeName(c.name);
        const QString id = idOf(c.name);
        struct stat here {}, there {};
        const Fd file = privatefiles::holdRegular(at.get(), name, &here);
        if (!file.ok()) return;  // not a conversation
        if (ledger.has(id)) {
            const QString path = QStringLiteral("/proc/self/fd/%1/%2/%3/%4/%5")
                                     .arg(real.get())
                                     .arg(QString::fromLatin1(c.folder[0]), QString::fromLatin1(c.folder[1]),
                                          QString::fromLatin1(c.folder[2]), c.name);
            // Codex packs old ones, and gives the packed file the time of the one it was.
            const bool same = ::lstat(QFile::encodeName(path).constData(), &there) == 0
                                  ? sameFile(here, there)
                                  : ::lstat(QFile::encodeName(path + QStringLiteral(".zst")).constData(), &there) == 0 &&
                                        here.st_mtim.tv_sec <= there.st_mtim.tv_sec;
            complete = complete && same;
            return;
        }
        const QString cwd = startedIn(file, id);
        if (!outside) outside = knownOutside(w->home);
        if (!belongs(cwd, *w) || outside->contains(id)) {
            complete = false;
            return;
        }
        const Fd to = folderFor(real, c);
        const bool placed = to.ok() && (privatefiles::linkHeld(file, to.get(), name) ||
                                        (errno == EXDEV && closing && privatefiles::copyHeld(file, to.get(), name)));
        if (placed) ledger.add(id, cwd);
        else complete = false;
    });
    return ledger.save() && complete;
}

}  // namespace

QString workspaceFolder(const QString& base, const QString& root) {
    if (root.isEmpty()) return base + QStringLiteral("/none");
    return base + QLatin1Char('/') +
           QString::fromLatin1(QCryptographicHash::hash(QDir::cleanPath(root).toUtf8(), QCryptographicHash::Sha256).toHex().left(24));
}

std::optional<Workspace> workspaceOf(const QString& folder) {
    QFile f(folder + kAbout);
    if (!f.open(QIODevice::ReadOnly)) return std::nullopt;
    const QJsonObject o = QJsonDocument::fromJson(f.readAll()).object();
    const Workspace w{o.value(QStringLiteral("home")).toString(), o.value(QStringLiteral("root")).toString()};
    if (w.home.isEmpty()) return std::nullopt;
    return w;
}

QByteArray readOwnFile(const QString& path, bool* gone) {
    const Fd fd(::open(QFile::encodeName(path).constData(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
    if (gone) *gone = !fd.ok() && errno == ENOENT;
    QFile f;
    if (!fd.ok() || !f.open(fd.get(), QIODevice::ReadOnly)) return {};
    return f.read(kMaxLogin);
}

QString codexFolder(const QString& base, const QString& root) { return workspaceFolder(base, root) + kCodex; }

void clearMountPoints(const QString& folder, const QString& inside, const QList<MountPoint>& mounts) {
    const Fd staging = privatefiles::openFolder(folder);
    auto aside = [&](int at, const QByteArray& name) {
        const Fd kept = privatefiles::openFolderAt(staging.get(), "aside", true);
        for (int i = 0; kept.ok() && i < 1000; ++i)
            if (::renameat2(at, name.constData(), kept.get(), QByteArray::number(i).constData(), RENAME_NOREPLACE) == 0 ||
                errno != EEXIST)
                return;
    };
    for (const MountPoint& mount : mounts) {
        Fd at = privatefiles::openFolder(inside);
        const QStringList parts = mount.path.split(QLatin1Char('/'), Qt::SkipEmptyParts);
        for (qsizetype i = 0; i < parts.size() && at.ok(); ++i) {
            const QByteArray name = QFile::encodeName(parts[i]);
            const bool folderHere = i + 1 < parts.size() || mount.folder;
            struct stat st {};
            if (::fstatat(at.get(), name.constData(), &st, AT_SYMLINK_NOFOLLOW) != 0) break;
            if (folderHere ? !S_ISDIR(st.st_mode) : !S_ISREG(st.st_mode)) {
                aside(at.get(), name);
                break;
            }
            if (i + 1 < parts.size()) at = privatefiles::openFolderAt(at.get(), name);
        }
    }
}

void removeIfUnused(const QString& folder) {
    static const QStringList ours{QStringLiteral("workspace.json"), QStringLiteral("aside")};
    for (const QString& name : QDir(folder).entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot))
        if (!ours.contains(name)) return;
    QDir(folder).removeRecursively();
}

QString prepare(const QString& base, const Workspace& w, const QList<MountPoint>& mounts, QString* problem) {
    if (!QFileInfo(w.home + QStringLiteral("/.codex")).isDir()) return {};
    const QString folder = workspaceFolder(base, w.root);
    const QJsonObject about{{QStringLiteral("home"), w.home}, {QStringLiteral("root"), w.root}};
    const bool made = privatefiles::makePrivateFolder(base) && privatefiles::makePrivateFolder(folder) &&
                      privatefiles::makePrivateFolder(folder + kCodex) &&
                      privatefiles::save(folder + kAbout, QJsonDocument(about).toJson());
    const privatefiles::Lock lock(made ? lockPath(base) : QString());
    if (!lock.ok()) {
        if (problem)
            *problem = QStringLiteral("Codex has no login or earlier conversations here, and new ones won't be kept: %1 "
                                      "can't be written.").arg(folder);
        return {};
    }
    clearMountPoints(folder, folder + kCodex, mounts);
    Ledger ledger(base);
    bool otherFileSystem = false;
    linkIn(folder, w, ledger, &otherFileSystem);
    ledger.save();
    if (otherFileSystem && problem)
        *problem = QStringLiteral("What you add to an earlier Codex conversation here stays in sandboxed panes: ~/.codex "
                                  "is on another file system than %1.").arg(base);
    syncLoginsInto(folder, w.home);
    // So that Codex isn't a new installation in each workspace, and doesn't ask
    // there again about an update the person put off.
    const Fd codex = privatefiles::openFolder(folder + kCodex);
    for (const char* name : {"installation_id", "version.json"}) {
        struct stat st {};
        if (::fstatat(codex.get(), name, &st, AT_SYMLINK_NOFOLLOW) == 0 && qstrcmp(name, "installation_id") == 0) continue;
        if (const QByteArray data = savedFile(w.home, name); !data.isEmpty()) privatefiles::saveInto(codex.get(), name, data, folder);
    }
    return folder + kCodex;
}

void publish(const QString& base, const QString& root, bool closing) {
    const QString folder = workspaceFolder(base, root);
    if (QFileInfo(folder + kCodex).isDir()) publishFolder(base, folder, closing);
}

int tidy(const QString& base, const QStringList& liveRoots, qint64 maxAgeSeconds) {
    const QDateTime cutoff = QDateTime::currentDateTimeUtc().addSecs(-maxAgeSeconds);
    int removed = 0;
    for (const QString& folder : workspaceFolders(base)) {
        const auto w = workspaceOf(folder);
        if (!w) continue;
        const bool live = liveRoots.contains(w->root);
        const bool complete = publishFolder(base, folder, !live);
        // The workspace file is written anew at each start.
        const bool old = QFileInfo(folder + kAbout).lastModified().toUTC() < cutoff;
        if (live || !old || !complete || w->root.isEmpty() || QFileInfo::exists(w->root)) continue;
        if (!QDir(folder + kCodex).removeRecursively()) continue;
        removeIfUnused(folder);
        ++removed;
    }
    return removed;
}

void syncLogins(const QString& base, const QString& home) {
    const QStringList folders = workspaceFolders(base);
    if (folders.isEmpty()) return;
    const privatefiles::Lock lock(lockPath(base));
    if (!lock.ok()) return;
    for (const QString& folder : folders)
        if (const auto w = workspaceOf(folder); w && w->home == home) syncLoginsInto(folder, home);
}

bool used(const QString& base, const QString& root) {
    return !QDir(codexFolder(base, root)).entryList({QStringLiteral("*.sqlite")}, QDir::Files).isEmpty();
}

std::optional<QByteArray> loginForSandbox(const QByteArray& saved) {
    const QJsonObject o = QJsonDocument::fromJson(saved).object();
    const QJsonValue tokens = o.value(QStringLiteral("tokens"));
    if (tokens.isObject()) {
        // A ChatGPT login, whole.
        const QJsonObject t = tokens.toObject();
        for (const char* name : {"id_token", "access_token"})
            if (t.value(QLatin1String(name)).toString().isEmpty()) return std::nullopt;
    } else {
        bool any = false;
        for (const char* name : {"OPENAI_API_KEY", "personal_access_token", "agent_identity", "bedrock_api_key", "bedrock_access_keys"}) {
            const QJsonValue v = o.value(QLatin1String(name));
            any = any || !v.toString().isEmpty() || !v.toObject().isEmpty();
        }
        if (!any) return std::nullopt;
    }
    return QJsonDocument(withoutRefreshTokens(o, true).toObject()).toJson(QJsonDocument::Compact);
}

std::optional<qint64> loginExpiry(const QByteArray& saved) {
    const QByteArray token = QJsonDocument::fromJson(saved).object().value(QStringLiteral("tokens")).toObject()
                                 .value(QStringLiteral("access_token")).toString().toLatin1();
    const QList<QByteArray> parts = token.split('.');
    if (parts.size() != 3) return std::nullopt;
    const QJsonObject claims = QJsonDocument::fromJson(QByteArray::fromBase64(parts[1], QByteArray::Base64UrlEncoding)).object();
    const qint64 exp = claims.value(QStringLiteral("exp")).toInteger(0);
    return exp > 0 ? std::optional(exp) : std::nullopt;
}

QByteArray savedLogin(const QString& home) { return savedFile(home, "auth.json"); }

}  // namespace codexsandbox
