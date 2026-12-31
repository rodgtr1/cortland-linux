#include "sandboxsessions.h"

#include "pathutil.h"
#include "privatefiles.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QSet>

#include <algorithm>
#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

using privatefiles::Fd;

namespace sandboxsessions {
namespace {

constexpr int kClaudeNameLimit = 200;
// A workspace with more folders than this shows only the newest: each is a
// mount, and bwrap takes a limited number of arguments.
constexpr int kMaxFolders = 300;
// How much of Claude Code's prompt history is read, and the longest line taken
// from it. Far more than years of prompts come to (a few MB), so only a file
// that isn't really a history loses anything.
constexpr qint64 kMaxHistory = 64 * 1024 * 1024;
constexpr qint64 kMaxPromptLine = 8 * 1024 * 1024;

const QString kClaude = QStringLiteral("claude");
const QString kPi = QStringLiteral("pi");
const QString kWorkspaceFile = QStringLiteral("/workspace.json");

QString claudeName(const QString& directory) {
    QString name = directory;
    for (QChar& c : name)
        if (c.unicode() > 127 || !c.isLetterOrNumber()) c = QLatin1Char('-');
    return name;
}

QString piName(const QString& directory) {
    QString name = directory.startsWith(QLatin1Char('/')) ? directory.mid(1) : directory;
    for (QChar& c : name)
        if (c == QLatin1Char('/') || c == QLatin1Char('\\') || c == QLatin1Char(':')) c = QLatin1Char('-');
    return name;
}

// One agent's way of naming folders.
struct Naming {
    bool claude;
    QString folder(const QString& dir) const { return claude ? claudeFolderName(dir) : piFolderName(dir); }
    // What the folder name of every directory inside `dir` starts with.
    QString inside(const QString& dir) const {
        return claude ? claudeName(dir) + QLatin1Char('-') : QStringLiteral("--") + piName(dir) + QLatin1Char('-');
    }
};

// Where a conversation began: the first `cwd` in its transcript, which each
// agent writes within the first lines. Empty when it has none, and for what
// isn't a regular file: a link could lead anywhere, and opening a named pipe
// waits for a writer. A sandboxed program can make either, or swap one in at any
// moment, so the file is held first, and what's held is read.
QString startedIn(const Fd& held) {
    if (!held.ok()) return {};
    QFile f(QStringLiteral("/proc/self/fd/%1").arg(held.get()));
    if (!f.open(QIODevice::ReadOnly)) return {};
    for (int line = 0; line < 200 && !f.atEnd() && f.pos() < 16 * 1024 * 1024; ++line) {
        const QByteArray raw = f.readLine(8 * 1024 * 1024);
        if (!raw.contains("\"cwd\"")) continue;
        const QString cwd = QJsonDocument::fromJson(raw).object().value(QStringLiteral("cwd")).toString();
        if (!cwd.isEmpty()) return QDir::cleanPath(cwd);
    }
    return {};
}
QString startedIn(const QString& transcript) {
    return startedIn(privatefiles::holdRegular(AT_FDCWD, QFile::encodeName(transcript)));
}

// The workspace's own among the prompts typed to Claude Code. The person may keep
// the file as a link to one elsewhere, so links are followed; but a sandboxed
// program can make the file when there's none yet, and opening a named pipe
// waits for a writer. So what it leads to is held first (O_PATH waits for
// nothing), and read only when that's a regular file. That can be of any size,
// with or without line breaks (a sparse one takes no disk space), so only its
// last kMaxHistory are read, where the newest prompts are, and a line longer
// than kMaxPromptLine is skipped.
QByteArray promptsIn(const Workspace& w) {
    if (w.root.isEmpty()) return {};
    const Fd held(::open(QFile::encodeName(w.home + QStringLiteral("/.claude/history.jsonl")).constData(), O_PATH | O_CLOEXEC));
    struct stat st{};
    if (!held.ok() || ::fstat(held.get(), &st) != 0 || !S_ISREG(st.st_mode)) return {};
    QFile history(QStringLiteral("/proc/self/fd/%1").arg(held.get()));
    if (!history.open(QIODevice::ReadOnly)) return {};
    // From the byte before, so that a line starting right there is still whole.
    const qint64 start = qMax<qint64>(0, st.st_size - kMaxHistory - 1);
    if (!history.seek(start)) return {};
    QByteArray own, buffer(kMaxPromptLine + 1, Qt::Uninitialized);
    bool midLine = start > 0;  // what's read next continues a line that isn't taken
    while (history.pos() - start <= kMaxHistory) {
        const qint64 size = history.readLine(buffer.data(), buffer.size());
        if (size <= 0) break;
        const bool ends = buffer.at(size - 1) == '\n' || history.atEnd();
        const bool whole = ends && !midLine;
        midLine = !ends;
        if (!whole) continue;
        const QByteArray line = QByteArray::fromRawData(buffer.constData(), size);
        if (!line.contains("\"project\"")) continue;
        const QString project = QJsonDocument::fromJson(line).object().value(QStringLiteral("project")).toString();
        if (pathutil::isWithin(QDir::cleanPath(project), w.root)) own.append(buffer.constData(), size);
    }
    return own;
}

QStringList transcripts(const QString& folder) {
    QStringList out;
    const auto files = QDir(folder).entryInfoList({QStringLiteral("*.jsonl")}, QDir::Files | QDir::Hidden | QDir::System);
    for (const QFileInfo& f : files) out << f.filePath();
    return out;
}

// What the transcripts in a folder say about whose it is.
enum class Owner { Unknown, Workspace, Other };
Owner ownerOf(const QString& folder, const Workspace& w) {
    Owner owner = Owner::Unknown;
    for (const QString& file : transcripts(folder)) {
        const QString cwd = startedIn(file);
        if (cwd.isEmpty()) continue;
        if (!pathutil::isWithin(cwd, w.root)) return Owner::Other;
        owner = Owner::Workspace;
    }
    return owner;
}

// Whether `name` may be a directory's inside the workspace, and not that of a
// neighbour, or of a directory in one, whose name continues the workspace's:
// app-old beside app has the name of app/old.
bool couldBeInside(const QString& name, const Workspace& w, const Naming& naming, const QStringList& neighbours) {
    if (w.root.isEmpty() || !name.startsWith(naming.inside(w.root))) return false;
    return std::none_of(neighbours.cbegin(), neighbours.cend(), [&](const QString& dir) {
        return name == naming.folder(dir) || name.startsWith(naming.inside(dir));
    });
}

// The folders beside the workspace whose names could be taken for ones in it.
QStringList neighboursOf(const Workspace& w, const Naming& naming) {
    QStringList out;
    if (w.root.isEmpty()) return out;
    const QString own = naming.inside(w.root).chopped(1);
    const QDir around(QFileInfo(w.root).path());
    for (const QString& name : around.entryList(QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot)) {
        const QString dir = around.filePath(name);
        if (dir != w.root && naming.inside(dir).startsWith(own)) out << dir;
    }
    return out;
}

// Whether a directory other than the workspace has the workspace's own name.
// Only directories whose names lead up to it are listed, from `around` down.
bool hasTwin(const Workspace& w, const Naming& naming, const QString& around = QStringLiteral("/")) {
    auto spelled = [&](const QString& dir) { return naming.claude ? claudeName(dir) : piName(dir); };
    const QString own = spelled(w.root);
    const QDir here(around);
    for (const QString& name : here.entryList(QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot | QDir::NoSymLinks)) {
        const QString dir = here.filePath(name);
        if (dir == w.root) continue;
        if (naming.folder(dir) == naming.folder(w.root)) return true;
        if (own.startsWith(spelled(dir) + QLatin1Char('-')) && hasTwin(w, naming, dir)) return true;
    }
    return false;
}

// Whether another project is known to keep its conversations in the folder
// named for the workspace's root.
bool isShared(const QString& rootFolder, const Workspace& w, const Naming& naming) {
    return ownerOf(rootFolder, w) == Owner::Other || hasTwin(w, naming);
}

struct Place {
    Naming naming;
    QString name;
    QString parent;
};
QList<Place> places(const Workspace& w) {
    QList<Place> out;
    if (QFileInfo(w.home + QStringLiteral("/.claude")).isDir())
        out.append({{true}, kClaude, w.home + QStringLiteral("/.claude/projects")});
    if (QFileInfo(w.home + QStringLiteral("/.pi/agent")).isDir())
        out.append({{false}, kPi, w.home + QStringLiteral("/.pi/agent/sessions")});
    return out;
}

// For a home on another file system than the agents' folders: a hard link can't
// cross, so the file is copied once the pane is done with it. With its times:
// agents continue the conversation changed last.
bool copyFile(const Fd& held, int to, const char* name) {
    // The held file itself, whatever its name leads to now.
    const Fd in(::open(("/proc/self/fd/" + QByteArray::number(held.get())).constData(), O_RDONLY | O_CLOEXEC));
    if (!in.ok()) return false;
    const Fd out(::openat(to, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (!out.ok()) return false;
    char buffer[65536];
    ssize_t n;
    while ((n = ::read(in.get(), buffer, sizeof buffer)) > 0) {
        for (ssize_t done = 0; done < n;) {
            const ssize_t wrote = ::write(out.get(), buffer + done, size_t(n - done));
            if (wrote <= 0) {
                ::unlinkat(to, name, 0);
                return false;
            }
            done += wrote;
        }
    }
    if (n == 0) {
        struct stat st{};
        if (::fstat(in.get(), &st) == 0) {
            const timespec times[] = {st.st_atim, st.st_mtim};
            ::futimens(out.get(), times);
        }
        return true;
    }
    ::unlinkat(to, name, 0);
    return false;
}

// Where `to` has a separate copy of the file: adds what the held one has after
// the same beginning. True when nothing in the held file is missing there;
// false, changing nothing, when the two differ.
bool addNewPart(const Fd& held, int to, const QByteArray& name) {
    const Fd there = privatefiles::holdRegular(to, name);
    if (!there.ok()) return false;
    QFile from(QStringLiteral("/proc/self/fd/%1").arg(held.get())), into(QStringLiteral("/proc/self/fd/%1").arg(there.get()));
    if (!from.open(QIODevice::ReadOnly) || !into.open(QIODevice::ReadOnly)) return false;
    const qint64 common = qMin(from.size(), into.size());
    constexpr qint64 kPart = 65536;
    while (from.pos() < common) {
        const qint64 size = qMin(kPart, common - from.pos());
        const QByteArray part = from.read(size);
        if (part.size() != size || part != into.read(size)) return false;
    }
    if (from.size() <= common) return true;
    if (common == 0) return false;  // an empty file is no copy of this one
    into.close();
    if (!into.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::ExistingOnly | QIODevice::Unbuffered)) return false;
    while (!from.atEnd()) {
        const QByteArray part = from.read(kPart);
        if (part.isEmpty() || into.write(part) != part.size()) return false;
    }
    return true;
}

// Gives the held file (`here` is its stat) the name in folder `to` as well.
// Copies, or adds to a copy, only when `closing`. Never replaces anything.
bool putInto(const Fd& held, const struct stat& here, int to, const QByteArray& name, bool closing) {
    if (privatefiles::linkHeld(held, to, name)) return true;
    const bool otherFileSystem = errno == EXDEV;
    struct stat there{};
    if (::fstatat(to, name.constData(), &there, AT_SYMLINK_NOFOLLOW) == 0 && there.st_ino == here.st_ino &&
        there.st_dev == here.st_dev)
        return true;
    if (!closing) return false;
    // Another file of that name is left as it is: neither is lost.
    return (otherFileSystem && copyFile(held, to, name.constData())) || addNewPart(held, to, name);
}

// Hard links everything in folder `from` into folder `to`. By descriptor and
// never through a link: a program in the sandbox can change either while this
// runs, and a link of its making mustn't bring in, or write to, a file it
// can't reach itself. Nor may the link get a name in `to`, where an agent
// outside would follow it: so a file is held, checked, and linked as held.
bool linkInto(int from, int to, bool closing, int depth = 0) {
    if (depth > 16) return false;
    const int listing = ::dup(from);
    DIR* dir = listing < 0 ? nullptr : ::fdopendir(listing);
    if (!dir) {
        if (listing >= 0) ::close(listing);
        return false;
    }
    ::rewinddir(dir);
    bool complete = true;
    while (const dirent* e = ::readdir(dir)) {
        const QByteArray name(e->d_name);
        if (name == "." || name == "..") continue;
        struct stat here{};
        if (::fstatat(from, name.constData(), &here, AT_SYMLINK_NOFOLLOW) != 0) continue;
        if (S_ISDIR(here.st_mode)) {
            const Fd source = privatefiles::openFolderAt(from, name);
            if (::mkdirat(to, name.constData(), 0700) != 0 && errno != EEXIST) complete = false;
            const Fd target = privatefiles::openFolderAt(to, name);
            if (!source.ok() || !target.ok() || !linkInto(source.get(), target.get(), closing, depth + 1)) complete = false;
        } else if (S_ISREG(here.st_mode)) {
            const Fd held = privatefiles::holdRegular(from, name, &here);
            if (!held.ok()) {
                complete = false;  // swapped or gone since
                continue;
            }
            if (!putInto(held, here, to, name, closing)) complete = false;
        }
    }
    ::closedir(dir);
    return complete;
}

// Puts the conversations in `shared` that surely began in the workspace, with
// the folders beside them, into the pane's own folder `name` in `store`. Each is
// held first, so what was checked is what's put there; by hard link, so what's
// added to one is in the real file at once. (On another file system it's a
// copy, and that happens when the pane closes.)
void showOwn(const QString& shared, const QString& store, const QString& name, const Workspace& w) {
    const Fd from = privatefiles::openFolder(shared);
    const Fd to = privatefiles::openFolderAt(privatefiles::openFolder(store).get(), QFile::encodeName(name), true);
    if (!from.ok() || !to.ok()) return;
    for (const QString& file : transcripts(shared)) {
        const QByteArray transcript = QFile::encodeName(QFileInfo(file).fileName());
        struct stat here{};
        const Fd held = privatefiles::holdRegular(from.get(), transcript, &here);
        const QString cwd = held.ok() ? startedIn(held) : QString();
        if (cwd.isEmpty() || !pathutil::isWithin(cwd, w.root)) continue;
        if (!putInto(held, here, to.get(), transcript, true)) continue;
        const QByteArray beside = transcript.chopped(int(qstrlen(".jsonl")));
        // A sandboxed program can name a file "..jsonl" or "...jsonl": that's
        // this folder, and the one with every project's. Memory is mounted.
        if (beside.isEmpty() || beside == "." || beside == ".." || beside == "memory") continue;
        const Fd source = privatefiles::openFolderAt(from.get(), beside);
        if (!source.ok()) continue;
        const Fd target = privatefiles::openFolderAt(to.get(), beside, true);
        if (target.ok()) linkInto(source.get(), target.get(), true);
    }
}

bool isEmptyFolder(const QString& path) {
    return QDir(path).isEmpty(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
}

bool privateFolder(const QString& path) {
    if (!QDir().mkpath(path) || QFileInfo(path).isSymLink()) return false;
    return QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
}

bool save(const QString& path, const QByteArray& data) {
    QSaveFile out(path);
    if (!out.open(QIODevice::WriteOnly)) return false;
    out.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    out.write(data);
    return out.commit();
}

}  // namespace

QString claudeFolderName(const QString& directory) {
    const QString name = claudeName(directory);
    if (name.size() <= kClaudeNameLimit) return name;
    quint32 hash = 0;
    for (const QChar c : directory) hash = hash * 31 + c.unicode();
    const qint64 value = qint64(qint32(hash));
    return name.left(kClaudeNameLimit) + QLatin1Char('-') + QString::number(value < 0 ? -value : value, 36);
}

QString piFolderName(const QString& directory) {
    return QStringLiteral("--") + piName(directory) + QStringLiteral("--");
}

QList<Store> stores(const Workspace& w) {
    QList<Store> out;
    for (const Place& place : places(w)) {
        Store store{place.name, place.parent, {}, {}};
        if (w.root.isEmpty()) {
            out.append(store);  // no workspace, so no project's conversations
            continue;
        }
        const QString prefix = place.parent + QLatin1Char('/');
        const QString rootName = place.naming.folder(w.root);
        const QStringList neighbours = neighboursOf(w, place.naming);
        // The agent itself uses the root's folder, whoever else does. When
        // another project does, the pane has its own in that place
        // (preparePane), with only Claude Code's memory from the real one.
        const QString rootFolder = prefix + rootName;
        // Never a link: it could lead anywhere, and one made by a sandboxed
        // program would choose what the next sandbox mounts.
        if (!QFileInfo(rootFolder).isSymLink()) {
            const QString memory = rootFolder + QStringLiteral("/memory");
            if (!isShared(rootFolder, w, place.naming)) store.folders << rootFolder;
            else if (place.naming.claude && !QFileInfo(memory).isSymLink()) store.folders << memory;
        }
        if (place.naming.claude && !w.mainCheckout.isEmpty()) {
            const QString main = prefix + place.naming.folder(w.mainCheckout);
            const QString memory = main + QStringLiteral("/memory");
            if (main != rootFolder && !QFileInfo(main).isSymLink() && !QFileInfo(memory).isSymLink()) store.folders << memory;
        }
        const QString startName = place.naming.folder(w.workingDirectory);
        if (pathutil::isWithin(w.workingDirectory, w.root) && startName != rootName) {
            const QFileInfo start(prefix + startName);
            if (!start.exists() && !start.isSymLink() && couldBeInside(startName, w, place.naming, neighbours))
                store.folders << start.filePath();
        }
        int left = kMaxFolders;
        for (const QFileInfo& f : QDir(place.parent).entryInfoList(QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot | QDir::NoSymLinks, QDir::Time)) {
            if (left == 0) break;
            const QString path = prefix + f.fileName();
            if (path == rootFolder || store.folders.contains(path) || !couldBeInside(f.fileName(), w, place.naming, neighbours)) continue;
            const bool own = ownerOf(path, w) == Owner::Workspace ||
                             // Made for this directory, and nothing in it yet.
                             (f.fileName() == startName && isEmptyFolder(path));
            if (!own) continue;
            store.folders << path;
            --left;
            for (const QString& file : transcripts(path))
                if (startedIn(file).isEmpty()) store.foreign << file;
        }
        out.append(store);
    }
    return out;
}

QString historyCopy(const QString& paneFolder) { return paneFolder + QStringLiteral("/history.jsonl"); }

QString preparePane(const QString& base, const QString& paneId, const Workspace& w) {
    if (paneId.isEmpty() || paneId.contains(QLatin1Char('/')) || paneId.startsWith(QLatin1Char('.'))) return {};
    const QString dir = base + QLatin1Char('/') + paneId;
    if (!privateFolder(base) || !privateFolder(dir)) return {};
    for (const QString& name : {kClaude, kPi})
        if (!privateFolder(dir + QLatin1Char('/') + name)) return {};
    const QJsonObject about{{QStringLiteral("home"), w.home},
                            {QStringLiteral("root"), w.root},
                            {QStringLiteral("workingDirectory"), w.workingDirectory},
                            {QStringLiteral("mainCheckout"), w.mainCheckout}};
    if (!save(dir + kWorkspaceFile, QJsonDocument(about).toJson())) return {};

    if (!save(historyCopy(dir), promptsIn(w))) return {};
    if (w.root.isEmpty()) return dir;
    for (const Place& place : places(w)) {
        const QString name = place.naming.folder(w.root), real = place.parent + QLatin1Char('/') + name;
        if (isShared(real, w, place.naming)) showOwn(real, dir + QLatin1Char('/') + place.name, name, w);
    }
    return dir;
}

bool publish(const QString& paneFolder, bool closing) {
    QFile about(paneFolder + kWorkspaceFile);
    if (!about.open(QIODevice::ReadOnly)) return false;
    const QJsonObject o = QJsonDocument::fromJson(about.readAll()).object();
    const Workspace w{o.value(QStringLiteral("home")).toString(), o.value(QStringLiteral("root")).toString(),
                      o.value(QStringLiteral("workingDirectory")).toString(), o.value(QStringLiteral("mainCheckout")).toString()};
    if (w.home.isEmpty()) return false;

    bool complete = true;
    for (const Place& place : places(w)) {
        const QString pane = paneFolder + QLatin1Char('/') + place.name;
        const QString fallback = place.naming.folder(w.root.isEmpty() ? w.workingDirectory : w.root);
        const QStringList neighbours = neighboursOf(w, place.naming);
        for (const QString& name : QDir(pane).entryList(QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot | QDir::NoSymLinks)) {
            const QString from = pane + QLatin1Char('/') + name;
            if (isEmptyFolder(from)) continue;  // where one was mounted, most often
            const Owner owner = ownerOf(from, w);
            if (owner == Owner::Unknown && !closing) {
                complete = false;
                continue;
            }
            const QString real = place.parent + QLatin1Char('/') + name;
            const bool own = owner == Owner::Workspace && couldBeInside(name, w, place.naming, neighbours) &&
                             (!QFileInfo::exists(real) || isEmptyFolder(real) || ownerOf(real, w) == Owner::Workspace);
            const QString target = own ? real : place.parent + QLatin1Char('/') + fallback;
            if (!QFileInfo::exists(target) && !privateFolder(target)) {
                complete = false;
                continue;
            }
            const Fd source = privatefiles::openFolder(from);
            const Fd destination = privatefiles::openFolder(target);
            if (!source.ok() || !destination.ok() || !linkInto(source.get(), destination.get(), closing)) complete = false;
        }
    }
    return complete;
}

bool publishPane(const QString& base, const QString& paneId, bool closing) {
    if (paneId.isEmpty() || paneId.contains(QLatin1Char('/'))) return false;
    return publish(base + QLatin1Char('/') + paneId, closing);
}

int tidy(const QString& base, const QStringList& livePanes, qint64 maxAgeSeconds) {
    if (QFileInfo(base).isSymLink()) return 0;
    const QDateTime cutoff = QDateTime::currentDateTimeUtc().addSecs(-maxAgeSeconds);
    int removed = 0;
    for (const QFileInfo& f : QDir(base).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks)) {
        const bool live = livePanes.contains(f.fileName(), Qt::CaseInsensitive);
        // The workspace file is written anew at each start.
        const QDateTime used = QFileInfo(f.filePath() + kWorkspaceFile).lastModified().toUTC();
        const bool old = !live && used < cutoff;
        const bool complete = publish(f.filePath(), old);
        if (!old) continue;
        if (complete && QDir(f.filePath()).removeRecursively()) ++removed;
        else if (!complete) qWarning("Conversations from a sandboxed pane are still in %s", qPrintable(f.filePath()));
    }
    return removed;
}

}  // namespace sandboxsessions
