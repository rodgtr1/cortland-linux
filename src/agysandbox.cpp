#include "agysandbox.h"

#include "pathutil.h"
#include "privatefiles.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QThread>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <optional>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace agysandbox {
namespace {

using privatefiles::Fd;

const QString kAgy = QStringLiteral("/agy");
// Ends like the real one, by which a log's agent is known (keptproof.cpp).
const QString kReal = QStringLiteral("/.gemini/antigravity-cli");
const QString kAbout = QStringLiteral("/workspace.json");
const char* const kLogin = "antigravity-oauth-token";
// How long a pane may take from being prepared to bwrap holding the lock.
constexpr qint64 kStartingSeconds = 60;

// One of a workspace's folders: <workspace>/agy/<n>, with what a sandbox sees,
// the lock, and a note for each pane about to start.
struct Slot {
    QString path;
    QString data() const { return path + kReal; }
    QString lock() const { return path + QStringLiteral("/lock"); }
    QString starting() const { return path + QStringLiteral("/starting"); }
};

QString mutexPath(const QString& base) { return base + QStringLiteral("/agy.lock"); }

bool isId(const QString& name) {
    static const QRegularExpression id(QStringLiteral("\\A[0-9a-f]{8}(-[0-9a-f]{4}){3}-[0-9a-f]{12}\\z"));
    return id.match(name).hasMatch();
}

QList<Slot> slotsOf(const QString& folder) {
    QList<int> numbers;
    for (const QString& name : QDir(folder + kAgy).entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks))
        if (const int n = name.toInt(); n > 0 && QFileInfo(folder + kAgy + QLatin1Char('/') + name + kReal).isDir()) numbers << n;
    std::sort(numbers.begin(), numbers.end());
    QList<Slot> out;
    for (const int n : std::as_const(numbers)) out.append({folder + kAgy + QLatin1Char('/') + QString::number(n)});
    return out;
}

QStringList workspaceFolders(const QString& base) {
    QStringList out;
    if (QFileInfo(base).isSymLink()) return out;
    for (const QFileInfo& f : QDir(base).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks))
        if (QFileInfo(f.filePath() + kAgy).isDir()) out << f.filePath();
    return out;
}

std::optional<Workspace> aboutOf(const QString& folder) {
    QFile f(folder + kAbout);
    if (!f.open(QIODevice::ReadOnly)) return std::nullopt;
    const QJsonObject o = QJsonDocument::fromJson(f.readAll()).object();
    const Workspace w{o.value(QStringLiteral("home")).toString(), o.value(QStringLiteral("root")).toString()};
    return w.home.isEmpty() ? std::nullopt : std::optional(w);
}

bool aboutToStart(const Slot& slot) {
    const QDateTime recent = QDateTime::currentDateTimeUtc().addSecs(-kStartingSeconds);
    for (const QFileInfo& f : QDir(slot.starting()).entryInfoList(QDir::Files))
        if (f.lastModified().toUTC() > recent) return true;
    return false;
}

// Holds a slot against any sandbox, while it lives: bwrap takes the same lock
// (fcntl, shared), so none runs, and none can start. Not tried when a pane is
// about to: bwrap doesn't wait for the lock, so that pane would fail.
class Hold {
public:
    explicit Hold(const Slot& slot) {
        if (aboutToStart(slot)) return;
        Fd fd(::open(QFile::encodeName(slot.lock()).constData(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600));
        struct flock l {};
        l.l_type = F_WRLCK;
        l.l_whence = SEEK_SET;
        if (fd.ok() && ::fcntl(fd.get(), F_SETLK, &l) == 0) m_fd = std::move(fd);
    }
    bool ok() const { return m_fd.ok(); }

private:
    Fd m_fd;
};

template <typename Visit>
void eachOwnProcess(Visit visit) {
    for (const QString& pid : QDir(QStringLiteral("/proc")).entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        if (!pid.front().isDigit()) continue;
        struct stat st {};
        const QString path = QStringLiteral("/proc/") + pid;
        if (::stat(QFile::encodeName(path).constData(), &st) == 0 && st.st_uid == ::getuid() && !visit(path)) return;
    }
}

// Whether any process still has the slot mounted. bwrap gives the lock up an
// instant before what else ran in the sandbox is killed.
bool mounted(const Slot& slot) {
    // As it is from the file system's own root, which may lie above ours.
    const QByteArray part = QFile::encodeName(slot.path.section(QLatin1Char('/'), -4) + kReal) + ' ';
    bool found = false;
    eachOwnProcess([&](const QString& process) {
        QFile f(process + QStringLiteral("/mountinfo"));
        found = f.open(QIODevice::ReadOnly) && f.readAll().contains(part);
        return !found;
    });
    return found;
}

// Waits a moment for a sandbox that is just ending.
bool free(const Slot& slot, const Hold& hold) {
    if (!hold.ok()) return false;
    for (int i = 0; i < 4; ++i) {
        if (!mounted(slot)) return true;
        QThread::msleep(25);
    }
    return false;
}

// Whether agy outside has one of the slot's conversations open: it holds the
// database, and a lock named for the conversation.
bool openOutside(const Slot& slot, const QString& home, const QStringList& ids) {
    const QString inside = slot.data() + QLatin1Char('/');
    bool found = false;
    eachOwnProcess([&](const QString& process) {
        const QDir fds(process + QStringLiteral("/fd"));
        for (const QString& fd : fds.entryList(QDir::AllEntries | QDir::System | QDir::NoDotAndDotDot)) {
            char target[4096];
            const ssize_t n = ::readlink(QFile::encodeName(fds.filePath(fd)).constData(), target, sizeof target);
            if (n > 0 && QFile::decodeName(QByteArray(target, n)).startsWith(inside)) found = true;
        }
        return !found;
    });
    for (const QString& id : ids) {
        if (found) break;
        const QString path = home + kReal + QStringLiteral("/presence/") + id + QStringLiteral(".lock");
        const Fd fd(::open(QFile::encodeName(path).constData(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
        if (fd.ok()) found = ::flock(fd.get(), LOCK_SH | LOCK_NB) != 0 && errno == EWOULDBLOCK;
    }
    return found;
}

QStringList conversationsIn(const Slot& slot) {
    QStringList out;
    for (const QString& name : QDir(slot.data() + QStringLiteral("/conversations")).entryList({QStringLiteral("*.db")}, QDir::Files | QDir::System))
        if (const QString id = name.chopped(3); isId(id)) out << id;
    return out;
}

// The two folders the links are in, by descriptor.
struct Outside {
    Fd conversations;
    Fd brain;
    explicit Outside(const QString& home, bool create = false) {
        const QString real = QFileInfo(home + kReal).canonicalFilePath();
        if (real.isEmpty()) return;
        for (const char* name : {"conversations", "brain"}) {
            const QString path = real + QLatin1Char('/') + QLatin1String(name);
            if (create && !QFileInfo::exists(path)) privatefiles::makePrivateFolder(path);
            const QString there = QFileInfo(path).canonicalFilePath();
            if (!there.isEmpty()) (*name == 'c' ? conversations : brain) = privatefiles::openFolder(there);
        }
    }
};

QString linkTarget(const Fd& folder, const QByteArray& name) {
    char target[4096];
    const ssize_t n = folder.ok() ? ::readlinkat(folder.get(), name.constData(), target, sizeof target) : -1;
    return n > 0 && n < ssize_t(sizeof target) ? QFile::decodeName(QByteArray(target, n)) : QString();
}

// Removes every link into the slot, whatever it's called, and names the
// conversations they were of.
QStringList removeLinks(const Slot& slot, const QString& home) {
    const Outside outside(home);
    QStringList ids;
    for (const Fd* folder : {&outside.conversations, &outside.brain}) {
        if (!folder->ok()) continue;
        const QDir dir(QStringLiteral("/proc/self/fd/%1").arg(folder->get()));
        for (const QFileInfo& f : dir.entryInfoList(QDir::AllEntries | QDir::System | QDir::Hidden | QDir::NoDotAndDotDot)) {
            if (!f.isSymLink()) continue;
            const QByteArray name = QFile::encodeName(f.fileName());
            if (!linkTarget(*folder, name).startsWith(slot.path + QLatin1Char('/'))) continue;
            ::unlinkat(folder->get(), name.constData(), 0);
            const QString id = f.fileName().endsWith(QLatin1String(".db")) ? f.fileName().chopped(3) : f.fileName();
            if (!ids.contains(id)) ids << id;
        }
    }
    return ids;
}

// Whether everything under folder `name` in `at` is a plain file with no other
// name, or a folder of those.
bool onlyPlain(int at, const QByteArray& name, int depth = 0) {
    struct stat st {};
    if (::fstatat(at, name.constData(), &st, AT_SYMLINK_NOFOLLOW) != 0) return false;
    if (S_ISREG(st.st_mode)) return st.st_nlink == 1;
    if (!S_ISDIR(st.st_mode) || depth > 64) return false;
    const Fd folder = privatefiles::openFolderAt(at, name);
    if (!folder.ok()) return false;
    const QDir dir(QStringLiteral("/proc/self/fd/%1").arg(folder.get()));
    for (const QString& entry : dir.entryList(QDir::AllEntries | QDir::System | QDir::Hidden | QDir::NoDotAndDotDot))
        if (!onlyPlain(folder.get(), QFile::encodeName(entry), depth + 1)) return false;
    return true;
}

const char* const kDatabase[] = {".db", ".db-wal", ".db-shm", ".db-journal"};

// Whether agy outside can be let into a conversation. Only while the slot is
// held: anything can change in it otherwise.
bool isSafe(const Slot& slot, const QString& id) {
    const Fd data = privatefiles::openFolder(slot.data());
    const Fd conversations = privatefiles::openFolderAt(data.get(), "conversations");
    if (!conversations.ok()) return false;
    for (const char* suffix : kDatabase) {
        const QByteArray name = id.toLatin1() + suffix;
        struct stat st {};
        const bool there = ::fstatat(conversations.get(), name.constData(), &st, AT_SYMLINK_NOFOLLOW) == 0;
        if (there ? !onlyPlain(conversations.get(), name) || !S_ISREG(st.st_mode) : qstrcmp(suffix, ".db") == 0) return false;
    }
    struct stat st {};
    if (::fstatat(data.get(), "brain", &st, AT_SYMLINK_NOFOLLOW) != 0) return errno == ENOENT;
    const Fd brain = privatefiles::openFolderAt(data.get(), "brain");
    if (!brain.ok()) return false;
    if (::fstatat(brain.get(), id.toLatin1().constData(), &st, AT_SYMLINK_NOFOLLOW) != 0) return errno == ENOENT;
    return S_ISDIR(st.st_mode) && onlyPlain(brain.get(), id.toLatin1());
}

// Links a slot's conversations into ~/.gemini/antigravity-cli, but for those
// that aren't safe, or whose name is taken there. The slot must be held.
void putLinks(const Slot& slot, const QString& home) {
    const QStringList ids = conversationsIn(slot);
    if (ids.isEmpty()) return;
    const Outside outside(home, true);
    if (!outside.conversations.ok() || !outside.brain.ok()) return;
    for (const QString& id : ids) {
        if (!isSafe(slot, id)) {
            static QStringList told;
            if (!told.contains(id))
                qWarning("The agy conversation %s in %s has links or other special files in it, so it isn't shown outside its sandboxes",
                         qPrintable(id), qPrintable(slot.data()));
            told << id;
            continue;
        }
        const QByteArray db = id.toLatin1() + ".db", name = id.toLatin1();
        const QByteArray toDb = QFile::encodeName(slot.data() + QStringLiteral("/conversations/")) + db;
        const QByteArray toBrain = QFile::encodeName(slot.data() + QStringLiteral("/brain/")) + name;
        struct stat st {};
        // Both or neither: half of each would mix two conversations.
        const auto taken = [&](const Fd& folder, const QByteArray& n, const QByteArray& target) {
            return ::fstatat(folder.get(), n.constData(), &st, AT_SYMLINK_NOFOLLOW) == 0 &&
                   linkTarget(folder, n) != QFile::decodeName(target);
        };
        if (taken(outside.conversations, db, toDb) || taken(outside.brain, name, toBrain)) continue;
        if (::stat(toBrain.constData(), &st) == 0 && ::symlinkat(toBrain.constData(), outside.brain.get(), name.constData()) != 0 &&
            errno != EEXIST)
            continue;
        ::symlinkat(toDb.constData(), outside.conversations.get(), db.constData());
    }
}

// Whether all of a slot's conversations have their links already.
bool linked(const Slot& slot, const QString& home) {
    const QStringList ids = conversationsIn(slot);
    return std::all_of(ids.cbegin(), ids.cend(), [&](const QString& id) {
        return QFileInfo(home + kReal + QStringLiteral("/conversations/") + id + QStringLiteral(".db")).isSymLink();
    });
}

// Brings the conversations of `from` into `to`, by name: nothing is copied, and
// `from` is held, so no agy has them open. One that `to` has already stays.
void merge(const Slot& from, const Slot& to) {
    const Fd source = privatefiles::openFolder(from.data()), target = privatefiles::openFolder(to.data());
    const Fd fromDb = privatefiles::openFolderAt(source.get(), "conversations");
    const Fd toDb = privatefiles::openFolderAt(target.get(), "conversations", true);
    const Fd fromBrain = privatefiles::openFolderAt(source.get(), "brain");
    const Fd toBrain = privatefiles::openFolderAt(target.get(), "brain", true);
    if (!fromDb.ok() || !toDb.ok() || !toBrain.ok()) return;
    const auto move = [](const Fd& a, const Fd& b, const QByteArray& name) {
        return ::renameat2(a.get(), name.constData(), b.get(), name.constData(), RENAME_NOREPLACE) == 0;
    };
    for (const QString& id : conversationsIn(from)) {
        struct stat st {};
        const QByteArray name = id.toLatin1();
        if (::fstatat(toDb.get(), (name + ".db").constData(), &st, AT_SYMLINK_NOFOLLOW) == 0) continue;
        // The database last: until it's there, the conversation counts as here
        // and what's left is moved the next time.
        if (fromBrain.ok()) move(fromBrain, toBrain, name);
        for (const char* suffix : {".db-journal", ".db-shm", ".db-wal", ".db"}) move(fromDb, toDb, name + suffix);
    }
}

QByteArray savedFile(const QString& path, bool* gone = nullptr) {
    const Fd fd(::open(QFile::encodeName(path).constData(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
    if (gone) *gone = !fd.ok() && errno == ENOENT;
    QFile f;
    if (!fd.ok() || !f.open(fd.get(), QIODevice::ReadOnly)) return {};
    return f.read(4 * 1024 * 1024);
}

bool isLogin(const QByteArray& saved) {
    const QJsonObject token = QJsonDocument::fromJson(saved).object().value(QStringLiteral("token")).toObject();
    return !token.value(QStringLiteral("access_token")).toString().isEmpty() ||
           !token.value(QStringLiteral("refresh_token")).toString().isEmpty();
}

// agy renews its own copy, each hour, so that is replaced only when the
// person's has changed (a digest of the one last copied is kept beside it).
void syncLogin(const Slot& slot, const QString& home) {
    const Fd data = privatefiles::openFolder(slot.data());
    if (!data.ok()) return;
    bool gone = false;
    const QByteArray saved = savedFile(home + kReal + QLatin1Char('/') + QLatin1String(kLogin), &gone);
    const QString notePath = slot.path + QStringLiteral("/login");
    if (gone) {
        ::unlinkat(data.get(), kLogin, 0);
        QFile::remove(notePath);
        return;
    }
    if (!isLogin(saved)) return;
    const QByteArray digest = QCryptographicHash::hash(saved, QCryptographicHash::Sha256).toHex();
    struct stat st {};
    const Fd now = privatefiles::holdRegular(data.get(), kLogin, &st);
    if (now.ok() && (st.st_mode & 0777) == 0600 && savedFile(notePath) == digest &&
        isLogin(privatefiles::read(now, 1024 * 1024)))
        return;
    if (privatefiles::saveInto(data.get(), kLogin, saved, slot.path)) privatefiles::save(notePath, digest);
    else qWarning("Couldn't update agy's login for the sandboxes in %s", qPrintable(slot.path));
}

// Or agy asks its first questions again, in every workspace.
void copyFirstRun(const Slot& slot, const QString& home) {
    const Fd data = privatefiles::openFolder(slot.data());
    const Fd cache = privatefiles::openFolderAt(data.get(), "cache", true);
    for (const char* rel : {"installation_id", "jetski_state.pbtxt", "cache/onboarding.json"}) {
        const QByteArray name = QByteArray(rel).split('/').last();
        const Fd& to = qstrcmp(rel, name) == 0 ? data : cache;
        struct stat st {};
        if (!to.ok() || ::fstatat(to.get(), name.constData(), &st, AT_SYMLINK_NOFOLLOW) == 0) continue;
        if (const QByteArray content = savedFile(home + kReal + QLatin1Char('/') + QLatin1String(rel)); !content.isEmpty())
            privatefiles::saveInto(to.get(), name, content, slot.path);
    }
}

bool makeSlot(const Slot& slot) {
    return privatefiles::makePrivateFolder(slot.path) && privatefiles::makePrivateFolder(slot.starting()) &&
           privatefiles::makePrivateFolder(slot.path + QStringLiteral("/.gemini")) && privatefiles::makePrivateFolder(slot.data());
}

QString shown(const QString& root, const QString& home) {
    return pathutil::isWithin(root, home) ? QLatin1Char('~') + root.mid(home.size()) : root;
}

}  // namespace

Prepared prepare(const QString& base, const Workspace& w, const QString& paneId, const QList<MountPoint>& mounts) {
    if (!QFileInfo(w.home + kReal).isDir()) return {};
    const QString folder = codexsandbox::workspaceFolder(base, w.root);
    const QJsonObject about{{QStringLiteral("home"), w.home}, {QStringLiteral("root"), w.root}};
    const auto failed = [&] {
        return Prepared{{}, {}, QStringLiteral("agy has no login here and its conversations won't be kept: %1 can't be written.").arg(folder)};
    };
    if (!privatefiles::makePrivateFolder(base) || !privatefiles::makePrivateFolder(folder) ||
        !privatefiles::makePrivateFolder(folder + kAgy) || !privatefiles::save(folder + kAbout, QJsonDocument(about).toJson()))
        return failed();
    const privatefiles::Lock lock(mutexPath(base));
    if (!lock.ok()) return failed();

    // One that a sandbox of the workspace has is shared with it: its links are
    // gone. Else the first that agy outside isn't using.
    const QList<Slot> all = slotsOf(folder);
    std::optional<Slot> chosen;
    QList<Slot> idle;
    bool busyOutside = false;
    for (const Slot& slot : all) {
        const Hold hold(slot);
        if (!free(slot, hold)) {
            if (!chosen) {
                chosen = slot;
                removeLinks(slot, w.home);
            }
            continue;
        }
        // Removed first and looked at after: from then on none can be opened.
        // One that was being opened just then shows a moment later.
        const QStringList linked = removeLinks(slot, w.home);
        if (!linked.isEmpty()) QThread::msleep(100);
        if (openOutside(slot, w.home, linked)) {
            putLinks(slot, w.home);
            busyOutside = true;
        } else {
            idle.append(slot);
        }
    }
    if (!chosen && !idle.isEmpty()) chosen = idle.takeFirst();
    if (!chosen) {
        chosen = Slot{folder + kAgy + QLatin1Char('/') + QString::number(all.isEmpty() ? 1 : all.last().path.section(QLatin1Char('/'), -1).toInt() + 1)};
        if (!makeSlot(*chosen)) return failed();
    }
    // Before anything else can let go of it: from here the links stay away.
    if (!makeSlot(*chosen) || !privatefiles::save(chosen->starting() + QLatin1Char('/') + paneId, {}) ||
        !privatefiles::Fd(::open(QFile::encodeName(chosen->lock()).constData(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600)).ok()) {
        for (const Slot& slot : slotsOf(folder))
            if (const Hold hold(slot); free(slot, hold)) putLinks(slot, w.home);
        return failed();
    }
    for (const Slot& slot : std::as_const(idle)) {
        const Hold hold(slot);
        if (free(slot, hold)) merge(slot, *chosen);
    }
    codexsandbox::clearMountPoints(chosen->path, chosen->data(), mounts);
    copyFirstRun(*chosen, w.home);
    syncLogin(*chosen, w.home);

    Prepared out{chosen->data(), chosen->lock(), {}};
    if (busyOutside)
        out.notice = QStringLiteral(
            "agy outside this sandbox has a conversation of this workspace open, so the ones begun in earlier sandboxed "
            "panes can't be resumed here. Close that agy, then open a new sandboxed pane, to have them again.");
    return out;
}

bool ended(const QString& base, const QString& root, const QString& paneId) {
    const QString folder = codexsandbox::workspaceFolder(base, root);
    const auto w = aboutOf(folder);
    if (!w || !QFileInfo(folder + kAgy).isDir()) return true;
    const privatefiles::Lock lock(mutexPath(base));
    if (!lock.ok()) return false;
    bool all = true;
    for (const Slot& slot : slotsOf(folder)) {
        if (!paneId.isEmpty()) QFile::remove(slot.starting() + QLatin1Char('/') + paneId);
        const Hold hold(slot);
        if (free(slot, hold)) putLinks(slot, w->home);
        else all = false;
    }
    return all;
}

void syncLogins(const QString& base, const QString& home) {
    const QStringList workspaces = workspaceFolders(base);
    if (workspaces.isEmpty()) return;
    const privatefiles::Lock lock(mutexPath(base));
    if (!lock.ok()) return;
    for (const QString& folder : workspaces)
        if (const auto w = aboutOf(folder); w && w->home == home)
            for (const Slot& slot : slotsOf(folder)) syncLogin(slot, home);
}

void refresh(const QString& base, const QString& home, qint64 maxAgeSeconds) {
    const QStringList workspaces = workspaceFolders(base);
    if (workspaces.isEmpty()) return;
    const QDateTime cutoff = QDateTime::currentDateTimeUtc().addSecs(-maxAgeSeconds);
    const privatefiles::Lock lock(mutexPath(base));
    if (!lock.ok()) return;
    for (const QString& folder : workspaces) {
        const auto w = aboutOf(folder);
        if (!w || w->home != home) continue;
        const bool gone = !w->root.isEmpty() && !QFileInfo::exists(w->root) && QFileInfo(folder + kAbout).lastModified().toUTC() < cutoff;
        bool empty = true;
        for (const Slot& slot : slotsOf(folder)) {
            if (!gone && linked(slot, home)) continue;
            const Hold hold(slot);
            const bool idle = free(slot, hold);
            if (idle) putLinks(slot, home);
            // Conversations are only here, so a folder with any is kept.
            if (gone && idle && conversationsIn(slot).isEmpty()) QDir(slot.path).removeRecursively();
            else empty = false;
        }
        if (gone && empty) {
            QDir().rmdir(folder + kAgy);
            codexsandbox::removeIfUnused(folder);
        }
    }
}

QStringList folders(const QString& base) {
    QStringList out;
    for (const QString& folder : workspaceFolders(base))
        for (const Slot& slot : slotsOf(folder)) out << slot.data();
    return out;
}

QString workspaceOf(const QString& base, const QString& path) {
    if (!pathutil::isWithin(path, base)) return {};
    const auto w = aboutOf(base + QLatin1Char('/') + path.mid(base.size() + 1).section(QLatin1Char('/'), 0, 0));
    return w ? w->root : QString();
}

QString outsidePath(const QString& base, const Workspace& w, const QString& reported) {
    const QString path = QDir::cleanPath(reported);
    const QString real = w.home + kReal + QLatin1Char('/');
    if (!path.startsWith(real)) return path;
    for (const Slot& slot : slotsOf(codexsandbox::workspaceFolder(base, w.root))) {
        const QString there = slot.data() + QLatin1Char('/') + path.mid(real.size());
        // Its folder will do: a log is named before it's written.
        if (QFileInfo(there).exists() || QFileInfo(QFileInfo(there).path()).isDir()) return there;
    }
    return reported;
}

QString whyNotOutside(const QString& base, const QString& home, const QString& conversationId) {
    if (!isId(conversationId)) return {};
    for (const QString& folder : workspaceFolders(base)) {
        for (const Slot& slot : slotsOf(folder)) {
            if (!conversationsIn(slot).contains(conversationId)) continue;
            const auto w = aboutOf(folder);
            if (!w) return {};
            const privatefiles::Lock lock(mutexPath(base));
            const Hold hold(slot);
            const bool idle = lock.ok() && free(slot, hold);
            if (idle) putLinks(slot, home);
            const QString link = home + kReal + QStringLiteral("/conversations/") + conversationId + QStringLiteral(".db");
            if (QFileInfo(link).isSymLink()) return {};
            const QString where = w->root.isEmpty() ? QStringLiteral("without a project folder")
                                                    : QStringLiteral("of ") + shown(w->root, home);
            if (!idle)
                return QStringLiteral("This agy conversation belongs to the sandboxed panes %1, and one is still open. "
                                      "Close them, then resume it, or resume it in a sandboxed pane there.").arg(where);
            return QStringLiteral("This agy conversation can only be resumed in a sandboxed pane %1: its files there "
                                  "aren't all plain files, or one of its name exists outside.").arg(where);
        }
    }
    return {};
}

}  // namespace agysandbox
