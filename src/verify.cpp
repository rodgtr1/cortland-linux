#include "verify.h"
#include "config.h"
#include "gitguard.h"
#include "gitservice.h"
#include "outputfile.h"
#include "sandboxnet.h"
#include "sandboxproxy.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QtConcurrent/QtConcurrentRun>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QSaveFile>
#include <QScopeGuard>
#include <QSocketNotifier>
#include <QUrl>
#include <QUuid>
#include <QTimer>
#include <algorithm>
#include <csignal>
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

namespace verify {

// --- settings ------------------------------------------------------------------------

QList<Command> parseCommands(const QVariant& value) {
    QList<Command> out;
    QHash<QString, int> seen;
    for (const QVariant& entry : value.toList()) {
        Command c;
        if (entry.typeId() == QMetaType::QString) {
            c.command = entry.toString().trimmed();
            c.name = c.command.section(QRegularExpression(QStringLiteral("\\s+")), 0, 0);
        } else if (entry.typeId() == QMetaType::QVariantMap) {
            const QVariantMap m = entry.toMap();
            c.command = m.value(QStringLiteral("run")).toString().trimmed();
            c.name = m.value(QStringLiteral("name")).toString().trimmed();
            c.tests = m.value(QStringLiteral("tests")).toString().trimmed().toLower();
            c.replay = m.value(QStringLiteral("replay")).toString().trimmed();
            if (c.name.isEmpty()) c.name = c.command.section(QRegularExpression(QStringLiteral("\\s+")), 0, 0);
        }
        if (c.command.isEmpty()) continue;
        // A path as the first word names it by the file: ./scripts/check.sh is check.sh.
        if (c.name.contains('/')) c.name = c.name.section('/', -1);
        const int n = ++seen[c.name];
        if (n > 1) c.name += QStringLiteral(" %1").arg(n);
        out << c;
    }
    return out;
}

QList<NarrowRule> parseNarrow(const QVariant& value) {
    // Plain names only: the check goes into a command line as it is, and a
    // path is compared with git's, not matched.
    static const QRegularExpression plain(QStringLiteral("^[A-Za-z0-9_][A-Za-z0-9._+-]*\\z"));
    auto parts = [](const QString& path) -> QStringList {
        const QStringList all = path.split('/');
        for (const QString& p : all)
            if (!plain.match(p).hasMatch()) return {};
        return all;
    };
    QList<NarrowRule> out;
    for (const QVariant& entry : value.toList()) {
        const QVariantMap m = entry.toMap();
        NarrowRule r;
        r.check = m.value(QStringLiteral("check")).toString();
        r.name = m.value(QStringLiteral("name")).toString().trimmed();
        if (r.name.isEmpty()) r.name = r.check.section('/', -1);
        bool ok = !parts(r.check).isEmpty();
        for (const QVariant& p : m.value(QStringLiteral("paths")).toList()) {
            QString path = p.toString();
            if (path.endsWith('/')) path.chop(1);
            ok = ok && !parts(path).isEmpty();
            r.paths << path + '/';
        }
        if (ok && !r.paths.isEmpty()) out << r;
    }
    return out;
}

Settings settingsFrom(const QVariantMap& table) {
    Settings s;
    if (table.contains(QStringLiteral("commands"))) {
        s.hasCommands = true;
        s.commands = parseCommands(table.value(QStringLiteral("commands")));
    }
    bool ok = false;
    const int t = table.value(QStringLiteral("timeout_seconds")).toInt(&ok);
    if (ok && t > 0) s.timeoutSeconds = std::min(t, 24 * 3600);
    const int w = table.value(QStringLiteral("lock_wait_seconds")).toInt(&ok);
    if (ok && w > 0) s.lockWaitSeconds = std::min(w, 24 * 3600);
    if (table.contains(QStringLiteral("auto_send"))) s.autoSend = table.value(QStringLiteral("auto_send")).toBool();
    if (table.contains(QStringLiteral("headless_auto_send")))
        s.headlessAutoSend = table.value(QStringLiteral("headless_auto_send")).toBool();
    const int rounds = table.value(QStringLiteral("max_auto_rounds")).toInt(&ok);
    if (ok && rounds >= 0) s.maxAutoRounds = std::min(rounds, 20);
    return s;
}

Settings merge(const Settings& global, const Settings& repo, const QVariantMap& repoTable) {
    Settings s = global;
    s.narrow = repo.narrow;
    if (repo.hasCommands) {
        s.commands = repo.commands;
        s.hasCommands = true;
    }
    if (repoTable.contains(QStringLiteral("timeout_seconds"))) s.timeoutSeconds = repo.timeoutSeconds;
    if (repoTable.contains(QStringLiteral("lock_wait_seconds"))) s.lockWaitSeconds = repo.lockWaitSeconds;
    if (repoTable.contains(QStringLiteral("auto_send"))) s.autoSend = repo.autoSend;
    if (repoTable.contains(QStringLiteral("headless_auto_send"))) s.headlessAutoSend = repo.headlessAutoSend;
    if (repoTable.contains(QStringLiteral("max_auto_rounds"))) s.maxAutoRounds = repo.maxAutoRounds;
    return s;
}

QString repoFilePath(const QString& root) { return QDir(root).filePath(QStringLiteral(".cortland/verify.toml")); }

RepoFile parseRepoFile(const QByteArray& content) {
    RepoFile f;
    f.exists = true;
    f.content = content;
    f.hash = QString::fromLatin1(QCryptographicHash::hash(content, QCryptographicHash::Sha256).toHex());
    QVariantMap top;
    QString error;
    if (!Config::parse(content, top, error)) {
        f.error = error;
        return f;
    }
    f.table = top.value(QStringLiteral("verify")).typeId() == QMetaType::QVariantMap
                  ? top.value(QStringLiteral("verify")).toMap()
                  : top;
    f.settings = settingsFrom(f.table);
    f.settings.narrow = parseNarrow(f.table.value(QStringLiteral("narrow")));
    f.proof = proof::configFrom(top.value(QStringLiteral("proof")).toMap());
    return f;
}

RepoFile readRepoFile(const QString& root) {
    QFile file(repoFilePath(root));
    if (root.isEmpty() || !file.open(QIODevice::ReadOnly)) return {};
    // A verify.toml is a few lines; anything huge isn't one.
    return parseRepoFile(file.read(256 * 1024));
}

QByteArray starterFile() {
    return QByteArrayLiteral(
        "# Checks: the commands Cortland runs on an agent's work, after each turn\n"
        "# that changes files and on every queue item before it comes back for\n"
        "# review. Each runs in the item's worktree and passes when it exits 0.\n"
        "# Uncomment the ones this project uses, or write your own.\n"
        "commands = [\n"
        "  # \"make test\",\n"
        "  # { name = \"tests\", run = \"npm test\" },\n"
        "  # { name = \"lint\", run = \"cargo clippy -- -D warnings\" },\n"
        "]\n");
}

bool hasCommands(const QString& root, const QVariantMap& globalTable) {
    const Settings global = settingsFrom(globalTable);
    const RepoFile file = readRepoFile(repoFileRoot(root, mainRepository(root)));
    if (!file.exists) return !global.commands.isEmpty();
    if (!file.error.isEmpty()) return false;
    return !merge(global, file.settings, file.table).commands.isEmpty();
}

QString mainRepository(const QString& root) {
    const QString dotGit = QDir(root).filePath(QStringLiteral(".git"));
    const QFileInfo info(dotGit);
    if (!info.isFile()) return QDir::cleanPath(root);
    QFile f(dotGit);
    if (!f.open(QIODevice::ReadOnly)) return QDir::cleanPath(root);
    const QString line = QString::fromUtf8(f.readLine()).trimmed();
    if (!line.startsWith(QStringLiteral("gitdir:"))) return QDir::cleanPath(root);
    QString gitdir = line.mid(7).trimmed();
    if (QDir::isRelativePath(gitdir)) gitdir = QDir(root).filePath(gitdir);
    gitdir = QDir::cleanPath(gitdir);
    // <main>/.git/worktrees/<name>
    const int at = gitdir.lastIndexOf(QStringLiteral("/.git/worktrees/"));
    if (at < 0) return QDir::cleanPath(root);
    return gitdir.left(at);
}

QString repoFileRoot(const QString& root, const QString& repository) {
    const QFileInfo own(repoFilePath(root));
    // A dangling link is still the worktree's own.
    if (own.exists() || own.isSymLink() || !QFileInfo::exists(repoFilePath(repository))) return root;
    return repository;
}

proof::Config proofConfig(const QString& root) {
    if (root.isEmpty()) return {};
    const RepoFile f = readRepoFile(repoFileRoot(root, mainRepository(root)));
    return f.error.isEmpty() ? f.proof : proof::Config{};
}

// --- trust ---------------------------------------------------------------------------

// --- provenance ----------------------------------------------------------------------

QString describeRemote(const QString& urlIn) {
    QString url = urlIn.trimmed();
    if (url.isEmpty()) return {};
    QString host, path;
    if (url.contains(QStringLiteral("://"))) {
        const QUrl u(url);
        if (u.scheme() == QLatin1String("file")) return QDir::cleanPath(u.path());
        host = u.host();
        path = u.path();
    } else {
        // scp-like: [user@]host:path, where the colon comes before any slash.
        const int colon = url.indexOf(':');
        const int slash = url.indexOf('/');
        if (colon > 0 && (slash < 0 || colon < slash)) {
            host = url.left(colon).section('@', -1);
            path = url.mid(colon + 1);
        } else {
            return QDir::cleanPath(url);  // a local path
        }
    }
    while (path.startsWith('/')) path.remove(0, 1);
    while (path.endsWith('/')) path.chop(1);
    if (path.endsWith(QLatin1String(".git"))) path.chop(4);
    if (host.isEmpty()) return path;
    return path.isEmpty() ? host : host + '/' + path;
}

Provenance provenance(const QString& root) {
    Provenance p;
    const QString rel = QStringLiteral(".cortland/verify.toml");
    git::RunOptions opts;
    opts.timeoutMs = 5000;
    opts.optionalLocks = false;
    auto run = [&](const QStringList& args) { return git::runGit(root, args, opts); };
    // When git can't tell, ask: never trust by accident.
    auto unsure = [&] {
        p.fetched = true;
        p.why = QStringLiteral("unknown");
        return p;
    };

    const git::ProcessResult inside = run({QStringLiteral("rev-parse"), QStringLiteral("--is-inside-work-tree")});
    if (!inside.started || inside.timedOut) return unsure();
    if (!inside.succeeded()) {
        p.why = QStringLiteral("no git");  // not a repository: nothing was fetched
        return p;
    }
    // Not tracked (untracked or ignored): made on this machine.
    const git::ProcessResult tracked = run({QStringLiteral("ls-files"), QStringLiteral("--error-unmatch"),
                                            QStringLiteral("--"), rel});
    if (!tracked.started || tracked.timedOut) return unsure();
    if (!tracked.succeeded()) {
        p.why = QStringLiteral("untracked");
        return p;
    }
    // Tracked with edits not committed (in the index or the working tree):
    // what's there now was written here.
    const git::ProcessResult diff = run({QStringLiteral("diff"), QStringLiteral("--quiet"), QStringLiteral("HEAD"),
                                         QStringLiteral("--"), rel});
    if (!diff.started || diff.timedOut) return unsure();
    if (diff.exitCode == 1) {
        // Through a filter that's off there, one that was fetched looks edited.
        const auto filtered = gitguard::filteredFiles(root, {rel});
        if (!filtered || !filtered->isEmpty()) return unsure();
        p.why = QStringLiteral("modified");
        return p;
    }
    if (diff.exitCode != 0) {
        // No HEAD yet: staged in a new repository.
        if (!run({QStringLiteral("rev-parse"), QStringLiteral("--verify"), QStringLiteral("--quiet"),
                  QStringLiteral("HEAD")}).succeeded()) {
            p.why = QStringLiteral("modified");
            return p;
        }
        return unsure();
    }
    const git::ProcessResult log = run({QStringLiteral("log"), QStringLiteral("-1"), QStringLiteral("--format=%H"),
                                        QStringLiteral("--"), rel});
    const QString commit = QString::fromUtf8(log.stdoutBytes).trimmed();
    if (!log.succeeded() || commit.isEmpty()) return unsure();
    // On a remote-tracking ref: it came with a clone, pull or fetch.
    const git::ProcessResult refs = run({QStringLiteral("for-each-ref"), QStringLiteral("--contains"), commit,
                                         QStringLiteral("--format=%(refname)"), QStringLiteral("refs/remotes")});
    if (!refs.succeeded()) return unsure();
    const QStringList names = QString::fromUtf8(refs.stdoutBytes).split('\n', Qt::SkipEmptyParts);
    if (names.isEmpty()) {
        // On no remote ref is not enough: a fetch or pull straight into a
        // branch (refs/pull/<n>/head:pr, git pull <url>) leaves none. Local
        // only if a reflog shows git commit creating it here; fetched, pulled,
        // reset to, or gone from the reflogs (expired, branch deleted): ask.
        const git::ProcessResult reflog = run({QStringLiteral("log"), QStringLiteral("--walk-reflogs"),
                                               QStringLiteral("--all"), QStringLiteral("--format=%H%x09%gs")});
        if (!reflog.started || reflog.timedOut) return unsure();
        static const QRegularExpression made(QStringLiteral("^commit( \\((initial|amend)\\))?: "));
        if (reflog.succeeded()) {
            for (const QString& line : QString::fromUtf8(reflog.stdoutBytes).split('\n', Qt::SkipEmptyParts)) {
                if (line.section('\t', 0, 0) == commit && made.match(line.section('\t', 1)).hasMatch()) {
                    p.why = QStringLiteral("local commit");
                    return p;
                }
            }
        }
        p.fetched = true;
        p.why = QStringLiteral("fetched commit");
        return p;
    }
    p.fetched = true;
    p.why = QStringLiteral("remote commit");
    // refs/remotes/<remote>/<branch>: the remote's URL, preferring origin.
    QString remote = names.first().section('/', 2, 2);
    for (const QString& n : names)
        if (n.section('/', 2, 2) == QLatin1String("origin")) remote = QStringLiteral("origin");
    const git::ProcessResult url = run({QStringLiteral("remote"), QStringLiteral("get-url"), remote});
    if (url.succeeded()) p.remote = describeRemote(QString::fromUtf8(url.stdoutBytes));
    return p;
}

// --- narrowing -----------------------------------------------------------------------

Narrowed narrowFor(const QString& root, const QString& base, const QList<NarrowRule>& rules, const QString& fileRoot) {
    Narrowed n;
    n.base = base;
    auto no = [&n](const QString& why) {
        n.why = why;
        return n;
    };
    static const QRegularExpression fullId(QStringLiteral("^([0-9a-f]{40}|[0-9a-f]{64})$"));
    if (rules.isEmpty()) return no(QStringLiteral("its verify.toml narrows nothing"));
    if (!fullId.match(base).hasMatch()) return no(QStringLiteral("there's no pinned base commit"));

    git::RunOptions opts;
    opts.timeoutMs = 30000;
    opts.optionalLocks = false;
    auto run = [&](const QStringList& args) {
        return git::runGit(root, QStringList{QStringLiteral("-c"), QStringLiteral("core.fsmonitor=false"), QStringLiteral("-c"),
                                             QStringLiteral("core.untrackedCache=false")} + args, opts);
    };
    const QString unread = QStringLiteral("git couldn't say what changed");

    const git::ProcessResult head = run({QStringLiteral("rev-parse"), QStringLiteral("--verify"), QStringLiteral("--quiet"),
                                         QStringLiteral("HEAD^{commit}")});
    if (!head.succeeded()) return no(unread);
    n.head = head.out().trimmed();
    if (!run({QStringLiteral("merge-base"), QStringLiteral("--is-ancestor"), base, n.head}).succeeded())
        return no(QStringLiteral("its branch isn't made from the pinned base commit"));

    // Entries marked assume-unchanged (lower case) or skip-worktree (S) hide
    // their edits from a diff, and unmerged ones (M) have no one content.
    // A nested repository in the index (a gitlink, mode 160000) is refused
    // before any diff looks at the files: the diffs below never look inside
    // one, so its uncommitted edits would go unseen, and looking would run
    // its own config (a clean filter the sandboxed agent wrote) out here.
    const git::ProcessResult index =
        run({QStringLiteral("ls-files"), QStringLiteral("-s"), QStringLiteral("-v"), QStringLiteral("-z")});
    if (!index.succeeded()) return no(unread);
    for (const QByteArray& entry : index.stdoutBytes.split('\0')) {
        if (entry.isEmpty()) continue;
        // "<tag> <mode> <id> <stage>\t<path>"
        if (entry[0] != 'H') return no(QStringLiteral("its index has entries a diff doesn't show"));
        if (entry.mid(2, 7) == "160000 ") return no(QStringLiteral("its index has a nested repository"));
    }

    // Each change as git records it, both sides of a rename on their own.
    QSet<QString> changed;
    const QStringList diff{QStringLiteral("--raw"), QStringLiteral("-z"), QStringLiteral("--no-renames"), QStringLiteral("--no-ext-diff"),
                           QStringLiteral("--no-relative"),
                           // A gitlink's commit still shows (and is refused below as
                           // a mode that isn't a file); its work tree is never looked
                           // at. The index check above already refused any.
                           QStringLiteral("--ignore-submodules=dirty")};
    const QList<QStringList> sides{
        QStringList{QStringLiteral("diff")} + diff + QStringList{base, n.head, QStringLiteral("--")},             // committed
        QStringList{QStringLiteral("diff"), QStringLiteral("--cached")} + diff + QStringList{base, QStringLiteral("--")},  // staged
        QStringList{QStringLiteral("diff")} + diff + QStringList{base, QStringLiteral("--")}};                    // in the files
    for (const QStringList& args : sides) {
        const git::ProcessResult r = run(args);
        if (!r.succeeded()) return no(unread);
        // ":<old mode> <new mode> <old id> <new id> <letter>", then its path.
        QList<QByteArray> fields = r.stdoutBytes.split('\0');
        if (!fields.isEmpty() && fields.last().isEmpty()) fields.removeLast();
        if (fields.size() % 2) return no(unread);
        for (qsizetype i = 0; i < fields.size(); i += 2) {
            const QList<QByteArray> meta = fields[i].split(' ');
            if (meta.size() != 5 || !meta[0].startsWith(':')) return no(unread);
            const QString path = QString::fromUtf8(fields[i + 1]);
            for (const QByteArray& mode : {meta[0].mid(1), meta[1]})
                if (mode != "000000" && mode != "100644" && mode != "100755")
                    return no(QStringLiteral("%1 is a link or a nested repository").arg(path));
            changed.insert(path);
        }
    }
    // Only the repository's own .gitignore files count: what the person's
    // excludes or .git/info/exclude hide is a change like any other.
    const git::ProcessResult untracked = run({QStringLiteral("ls-files"), QStringLiteral("--others"), QStringLiteral("-z"),
                                              QStringLiteral("--exclude-per-directory=.gitignore")});
    if (!untracked.succeeded()) return no(unread);
    for (const QByteArray& entry : untracked.stdoutBytes.split('\0')) {
        if (entry.isEmpty()) continue;
        const QString path = QString::fromUtf8(entry);
        if (path.endsWith('/') || QFileInfo(QDir(root).filePath(path)).isSymLink())
            return no(QStringLiteral("%1 is a link or a nested repository").arg(path));
        changed.insert(path);
    }
    if (changed.isEmpty()) return no(QStringLiteral("nothing changed since the pinned base commit"));
    n.files = int(changed.size());

    // What the base has at a path: "<mode> blob <id>\t<path>".
    auto inBase = [&](const QString& path, bool executable) {
        const git::ProcessResult r = run({QStringLiteral("ls-tree"), QStringLiteral("-z"), QStringLiteral("--full-tree"), base,
                                          QStringLiteral("--"), path});
        return r.succeeded() && (r.stdoutBytes.startsWith("100755 blob ") ||
                                 (!executable && r.stdoutBytes.startsWith("100644 blob ")));
    };
    const QString config = QStringLiteral(".cortland/verify.toml");
    if (changed.contains(config) || (QDir::cleanPath(fileRoot) == QDir::cleanPath(root) && !inBase(config, false)))
        return no(QStringLiteral("its verify.toml isn't the pinned base's"));

    QString why;
    for (const NarrowRule& rule : rules) {
        const auto outside = std::find_if(changed.cbegin(), changed.cend(), [&rule](const QString& path) {
            return std::none_of(rule.paths.cbegin(), rule.paths.cend(), [&path](const QString& p) { return path.startsWith(p); });
        });
        if (outside != changed.cend()) {
            if (why.isEmpty()) why = QStringLiteral("%1 is outside %2").arg(*outside, rule.paths.join(QStringLiteral(", ")));
        } else if (changed.contains(rule.check)) {
            why = QStringLiteral("it changes %1 itself").arg(rule.check);
        } else if (!inBase(rule.check, true)) {
            why = QStringLiteral("%1 isn't an executable file of the pinned base commit").arg(rule.check);
        } else {
            n.rule = rule;
            n.ok = true;
            return n;
        }
    }
    return no(why);
}

QVariantMap toVariant(const Narrowed& n) {
    return {{QStringLiteral("base"), n.base},
            {QStringLiteral("head"), n.head},
            {QStringLiteral("check"), n.rule.check},
            {QStringLiteral("paths"), n.rule.paths},
            {QStringLiteral("files"), n.files}};
}

// --- trust ---------------------------------------------------------------------------

TrustStore::TrustStore(const QString& path) : m_path(path.isEmpty() ? defaultPath() : path) {}

QString TrustStore::defaultPath() {
    const QString state = qEnvironmentVariable("XDG_STATE_HOME");
    // A relative XDG_STATE_HOME is invalid by the spec: use the default.
    const QString base = state.isEmpty() || QDir::isRelativePath(state) ? QDir::homePath() + QStringLiteral("/.local/state")
                                                                        : state;
    return base + QStringLiteral("/cortland/verify-trust.json");
}

// {repository: {"allowed": hash} | {"denied": hash}}; a plain string is an
// allowed hash (the first format).
QHash<QString, QVariantMap> TrustStore::load() const {
    QHash<QString, QVariantMap> out;
    QFile f(m_path);
    if (!f.open(QIODevice::ReadOnly)) return out;
    const QJsonObject o = QJsonDocument::fromJson(f.readAll()).object();
    for (auto it = o.begin(); it != o.end(); ++it) {
        if (it.value().isString()) out.insert(it.key(), {{QStringLiteral("allowed"), it.value().toString()}});
        else if (it.value().isObject()) out.insert(it.key(), it.value().toObject().toVariantMap());
    }
    return out;
}

TrustStore::Answer TrustStore::answer(const QString& repository, const QString& hash) const {
    if (repository.isEmpty() || hash.isEmpty()) return Answer::None;
    const QVariantMap m = load().value(QDir::cleanPath(repository));
    if (m.value(QStringLiteral("allowed")).toString() == hash) return Answer::Allowed;
    if (m.value(QStringLiteral("denied")).toString() == hash) return Answer::Denied;
    return Answer::None;
}

bool TrustStore::allow(const QString& repository, const QString& hash, QString* error) {
    return record(repository, hash, QStringLiteral("allowed"), error);
}

bool TrustStore::deny(const QString& repository, const QString& hash, QString* error) {
    return record(repository, hash, QStringLiteral("denied"), error);
}

bool TrustStore::record(const QString& repository, const QString& hash, const QString& key, QString* error) {
    auto fail = [&](const QString& why) {
        if (error) *error = why;
        return false;
    };
    if (repository.isEmpty() || hash.isEmpty()) return fail(QStringLiteral("nothing to record"));
    QHash<QString, QVariantMap> all = load();
    all.insert(QDir::cleanPath(repository), {{key, hash}});
    QJsonObject o;
    for (auto it = all.cbegin(); it != all.cend(); ++it) o.insert(it.key(), QJsonObject::fromVariantMap(it.value()));
    const QString dir = QFileInfo(m_path).absolutePath();
    if (!QDir().mkpath(dir)) return fail(QStringLiteral("couldn't create the folder %1").arg(dir));
    QSaveFile f(m_path);
    if (!f.open(QIODevice::WriteOnly)) return fail(QStringLiteral("couldn't write %1: %2").arg(m_path, f.errorString()));
    f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    f.write(QJsonDocument(o).toJson(QJsonDocument::Indented));
    if (!f.commit()) return fail(QStringLiteral("couldn't write %1: %2").arg(m_path, f.errorString()));
    if (error) error->clear();
    return true;
}

// --- output --------------------------------------------------------------------------

QString stripAnsi(const QString& text) {
    // CSI (colours, cursor moves), OSC (titles, hyperlinks) ended by BEL or
    // ST, charset selection, other two-character escapes, then any control
    // character left but tab and newline.
    static const QRegularExpression csi(QStringLiteral("\x1b\\[[0-?]*[ -/]*[@-~]"));
    static const QRegularExpression osc(QStringLiteral("\x1b\\][^\x07\x1b]*(?:\x07|\x1b\\\\)?"));
    static const QRegularExpression charset(QStringLiteral("\x1b[()*+][0-9A-Za-z]"));
    static const QRegularExpression other(QStringLiteral("\x1b[@-Z\\\\-_=>78]?"));
    static const QRegularExpression controls(QStringLiteral("[\\x00-\\x08\\x0b\\x0c\\x0e-\\x1f\\x7f]"));
    QString s = text;
    s.remove(csi);
    s.remove(osc);
    s.remove(charset);
    s.remove(other);
    s.remove(controls);
    return s;
}

QString tidyOutput(const QByteArray& raw, int maxLines) {
    QString text = QString::fromUtf8(raw);
    text.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
    QStringList out;
    for (const QString& line : text.split('\n')) {
        QString kept = line;
        if (kept.contains('\r')) {
            // A progress line rewritten in place: what was last drawn.
            const QStringList parts = kept.split('\r');
            kept.clear();
            for (auto it = parts.crbegin(); it != parts.crend(); ++it)
                if (!stripAnsi(*it).trimmed().isEmpty()) {
                    kept = *it;
                    break;
                }
        }
        kept = stripAnsi(kept);
        while (kept.endsWith(' ') || kept.endsWith('\t')) kept.chop(1);
        out << kept;
    }
    while (!out.isEmpty() && out.last().isEmpty()) out.removeLast();
    while (!out.isEmpty() && out.first().isEmpty()) out.removeFirst();
    if (maxLines > 0 && out.size() > maxLines) out = out.mid(out.size() - maxLines);
    return out.join('\n');
}

void StepOutput::append(const QByteArray& more) {
    m_bytes += more;
    if (m_bytes.size() > m_cap) {
        m_dropped += m_bytes.size() - m_cap;
        m_bytes = m_bytes.right(m_cap);
    }
}

void StepOutput::clear() {
    m_bytes.clear();
    m_dropped = 0;
}

namespace {
// `bytes` whose front may be cut: from the next line when one starts near
// (a cut line's tail, or half an escape, says nothing), else from the next
// whole character of the very long line it's in.
QByteArray wholeLines(const QByteArray& bytes) {
    const qsizetype nl = bytes.indexOf('\n');
    if (nl >= 0 && nl < 4096) return bytes.mid(nl + 1);
    qsizetype at = 0;
    while (at < bytes.size() && at < 4 && (uchar(bytes[at]) & 0xC0) == 0x80) ++at;
    return bytes.mid(at);
}
}  // namespace

QString StepOutput::text() const { return tidyOutput(m_dropped > 0 ? wholeLines(m_bytes) : m_bytes, 0); }

QString StepOutput::lastLine() const {
    // The end is enough for a line; whole lines of it, so a cut never splits
    // a character or an escape.
    constexpr qsizetype kLook = 8192;
    const QByteArray end = m_bytes.size() > kLook || m_dropped > 0 ? wholeLines(m_bytes.right(kLook)) : m_bytes;
    const QString line = tidyOutput(end, 1).trimmed();
    return line.size() > kStepLineChars ? line.left(kStepLineChars - 1) + QChar(0x2026) : line;
}

LineThrottle::Act LineThrottle::arrived(qint64 nowMs) {
    if (m_pending) return Nothing;
    if (m_sentMs < 0 || nowMs - m_sentMs >= m_interval) {
        m_sentMs = nowMs;
        return Now;
    }
    m_pending = true;
    return Later;
}

bool LineThrottle::due(qint64 nowMs) {
    if (!m_pending || nowMs - m_sentMs < m_interval) return false;
    m_pending = false;
    m_sentMs = nowMs;
    return true;
}

qint64 LineThrottle::waitMs(qint64 nowMs) const { return std::max<qint64>(0, m_interval - (nowMs - m_sentMs)); }

void LineThrottle::reset() {
    m_sentMs = -1;
    m_pending = false;
}

QString stateName(State s) {
    switch (s) {
    case State::Queued: return QStringLiteral("queued");
    case State::Running: return QStringLiteral("running");
    case State::Passed: return QStringLiteral("passed");
    case State::Failed: return QStringLiteral("failed");
    case State::TimedOut: return QStringLiteral("timedOut");
    case State::Cancelled: return QStringLiteral("cancelled");
    case State::WaitTimedOut: return QStringLiteral("waitTimedOut");
    }
    return {};
}

bool repairable(State s) { return s == State::Failed || s == State::TimedOut; }
bool failedState(State s) { return repairable(s) || s == State::WaitTimedOut; }

bool saysUnchanged(const QString& output) {
    return output.trimmed().section(QLatin1Char('\n'), -1).trimmed() == QLatin1String(kUnchangedMarker);
}

QString exitKind(State s, int exitCode) {
    switch (s) {
    case State::Passed: return QStringLiteral("passed");
    case State::Failed: return exitCode >= 0 ? QStringLiteral("exit") : QStringLiteral("crashed");
    case State::TimedOut: return QStringLiteral("timeout");
    case State::WaitTimedOut: return QStringLiteral("wait_timeout");
    case State::Cancelled: return QStringLiteral("cancelled");
    default: return {};
    }
}

bool intermittent(const CheckResult& c) {
    return c.state == State::Failed && !c.replayTest.isEmpty() && c.replayState == State::Passed;
}

bool repairable(const CheckResult& c) { return repairable(c.state) && !intermittent(c); }

// --- failing tests and their replay ------------------------------------------------------

bool safeTestId(const QString& id) {
    static const QRegularExpression re(QStringLiteral("^[A-Za-z_][A-Za-z0-9_]*(::[A-Za-z_][A-Za-z0-9_]*)*$"));
    return !id.isEmpty() && id.size() <= 200 && re.match(id).hasMatch();
}

QStringList failingTests(const QString& output, const QString& format) {
    QStringList out;
    if (format != QLatin1String("qtest")) return out;
    // QtTest: "FAIL!  : DaemonTests::queueDecideThenSendBack() Compared ..."
    // (a data row: "...::name(row) ..."). Only the class and function are
    // taken, and only when they're plain identifiers.
    static const QRegularExpression re(QStringLiteral("^FAIL!\\s+:\\s+([A-Za-z_][A-Za-z0-9_]*)::([A-Za-z_][A-Za-z0-9_]*)\\("),
                                       QRegularExpression::MultilineOption);
    for (auto it = re.globalMatch(output); it.hasNext();) {
        const QRegularExpressionMatch m = it.next();
        const QString id = m.captured(1) + QStringLiteral("::") + m.captured(2);
        if (safeTestId(id) && !out.contains(id)) out << id;
        if (out.size() >= 50) break;
    }
    return out;
}

QString replayUnavailable(const Command& command, const CheckResult& c) {
    if (c.state == State::Passed) return {};
    if (c.state == State::TimedOut) return QStringLiteral("it timed out: a replay is only for a test that failed");
    if (c.state == State::WaitTimedOut) return QStringLiteral("it gave up waiting for a lock: nothing ran to replay");
    if (c.state == State::Cancelled) return QStringLiteral("it was stopped");
    if (c.state != State::Failed) return QStringLiteral("it hasn't ended");
    if (c.exitCode < 0) return QStringLiteral("it crashed or couldn't start: a replay is only for a test that failed");
    if (command.tests.isEmpty())
        return QStringLiteral("its failing tests can't be read: its entry in the checks sets no `tests` format");
    if (command.tests != QLatin1String("qtest"))
        return QStringLiteral("its `tests` format \"%1\" isn't one Cortland reads (qtest)").arg(command.tests);
    if (c.tests.isEmpty()) return QStringLiteral("no failing test could be read from its output");
    if (c.tests.size() > 1)
        return QStringLiteral("%1 tests failed: a replay is for one suspected intermittent test").arg(c.tests.size());
    if (command.replay.isEmpty()) return QStringLiteral("its entry in the checks sets no `replay` command");
    return {};
}

// --- evidence ----------------------------------------------------------------------------

namespace {
bool secretName(const QString& name) {
    static const QRegularExpression re(
        QStringLiteral("(TOKEN|SECRET|PASSWORD|PASSWD|PASSPHRASE|API_?KEY|PRIVATE_?KEY|ACCESS_?KEY|CREDENTIAL|AUTH|COOKIE|SESSION)"),
        QRegularExpression::CaseInsensitiveOption);
    return re.match(name).hasMatch();
}
}  // namespace

QString redact(const QString& text, const QProcessEnvironment& env) {
    QString out = text;
    QStringList values;
    for (const QString& key : env.keys()) {
        if (!secretName(key)) continue;
        const QString v = env.value(key);
        if (v.size() >= 6) values << v;
    }
    // Longest first, so one that contains another goes whole.
    std::sort(values.begin(), values.end(), [](const QString& a, const QString& b) { return a.size() > b.size(); });
    for (const QString& v : std::as_const(values)) out.replace(v, QStringLiteral("[redacted]"));
    static const QRegularExpression pairs(
        QStringLiteral("((?:password|passwd|secret|token|api[_-]?key|access[_-]?key|private[_-]?key)[\"']?\\s*[:=]\\s*)[\"']?[^\\s\"']+"),
        QRegularExpression::CaseInsensitiveOption);
    out.replace(pairs, QStringLiteral("\\1[redacted]"));
    static const QRegularExpression auth(QStringLiteral("(Authorization:\\s*\\w+\\s+)\\S+"),
                                         QRegularExpression::CaseInsensitiveOption);
    out.replace(auth, QStringLiteral("\\1[redacted]"));
    return out;
}

QString environmentFingerprint(const QProcessEnvironment& env, QStringList* keys) {
    // What can change how a build or a test behaves; never a secret's name.
    static const QStringList kKeys{
        QStringLiteral("PATH"), QStringLiteral("LANG"), QStringLiteral("LC_ALL"), QStringLiteral("LC_CTYPE"),
        QStringLiteral("TZ"), QStringLiteral("SHELL"), QStringLiteral("CC"), QStringLiteral("CXX"),
        QStringLiteral("CFLAGS"), QStringLiteral("CXXFLAGS"), QStringLiteral("LDFLAGS"), QStringLiteral("MAKEFLAGS"),
        QStringLiteral("QMAKESPEC"), QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("QT_QPA_PLATFORMTHEME"),
        QStringLiteral("NO_COLOR"), QStringLiteral("CORTLAND_VERIFY"), QStringLiteral("CI")};
    QCryptographicHash h(QCryptographicHash::Sha256);
    QStringList set;
    for (const QString& k : kKeys) {
        if (!env.contains(k)) continue;
        set << k;
        h.addData((k + QLatin1Char('=') + env.value(k)).toUtf8());
        h.addData(QByteArrayView("\0", 1));
    }
    if (keys) *keys = set;
    return QString::fromLatin1(h.result().toHex());
}

QString configFingerprint(const QList<Command>& commands, int timeoutSeconds, int lockWaitSeconds) {
    QCryptographicHash h(QCryptographicHash::Sha256);
    for (const Command& c : commands)
        for (const QString& part : {c.name, c.command, c.tests, c.replay}) {
            h.addData(part.toUtf8());
            h.addData(QByteArrayView("\0", 1));
        }
    h.addData(QStringLiteral("timeout=%1;lock_wait=%2").arg(timeoutSeconds).arg(lockWaitSeconds).toUtf8());
    return QString::fromLatin1(h.result().toHex());
}

QVariantMap toVariant(const Evidence& e) {
    return {{QStringLiteral("revision"), e.revision},
            {QStringLiteral("tree"), e.tree},
            {QStringLiteral("revisionAfter"), e.revisionAfter},
            {QStringLiteral("treeAfter"), e.treeAfter},
            {QStringLiteral("inputsChanged"), e.inputsChanged},
            {QStringLiteral("config"), e.config},
            {QStringLiteral("environment"), e.environment},
            {QStringLiteral("environmentKeys"), e.environmentKeys},
            {QStringLiteral("startedMs"), e.startedMs},
            {QStringLiteral("narrow"), e.narrow}};
}

QJsonObject evidenceJson(const QVariantMap& m) {
    QJsonObject o{{QStringLiteral("revision"), m.value(QStringLiteral("revision")).toString()},
                  {QStringLiteral("tree"), m.value(QStringLiteral("tree")).toString()},
                  {QStringLiteral("config"), m.value(QStringLiteral("config")).toString()},
                  {QStringLiteral("environment"), m.value(QStringLiteral("environment")).toString()},
                  {QStringLiteral("environment_keys"),
                   QJsonArray::fromStringList(m.value(QStringLiteral("environmentKeys")).toStringList())},
                  {QStringLiteral("started_ms"), m.value(QStringLiteral("startedMs")).toLongLong()}};
    if (const QString v = m.value(QStringLiteral("revisionAfter")).toString(); !v.isEmpty())
        o[QStringLiteral("revision_after")] = v;
    if (const QString v = m.value(QStringLiteral("treeAfter")).toString(); !v.isEmpty()) o[QStringLiteral("tree_after")] = v;
    if (m.value(QStringLiteral("inputsChanged")).toBool()) o[QStringLiteral("inputs_changed")] = true;
    if (const QVariantMap n = m.value(QStringLiteral("narrow")).toMap(); !n.isEmpty())
        o[QStringLiteral("narrow")] = QJsonObject::fromVariantMap(n);
    return o;
}

QJsonObject resultJson(const QVariantMap& result) {
    QJsonObject out{{QStringLiteral("root"), result.value(QStringLiteral("root")).toString()},
                    {QStringLiteral("status"), result.value(QStringLiteral("status")).toString()}};
    if (!result.contains(QStringLiteral("checks"))) return out;
    QJsonArray checks;
    for (const QVariant& v : result.value(QStringLiteral("checks")).toList()) checks << checkJson(v.toMap());
    out[QStringLiteral("checks")] = checks;
    if (result.value(QStringLiteral("reused")).toBool()) out[QStringLiteral("reused")] = true;
    if (result.contains(QStringLiteral("evidence")))
        out[QStringLiteral("evidence")] = evidenceJson(result.value(QStringLiteral("evidence")).toMap());
    out[QStringLiteral("passed")] = result.value(QStringLiteral("passed")).toInt();
    out[QStringLiteral("failed")] = result.value(QStringLiteral("failed")).toInt();
    return out;
}

QJsonObject baselineJson(const QVariantMap& result) {
    QJsonArray checks;
    for (const QVariant& v : result.value(QStringLiteral("checks")).toList()) checks << checkJson(v.toMap());
    const QVariantMap e = result.value(QStringLiteral("evidence")).toMap();
    QJsonObject evidence = evidenceJson(e);
    evidence[QStringLiteral("clean")] = e.value(QStringLiteral("clean")).toBool();
    if (e.contains(QStringLiteral("cleanAfter"))) evidence[QStringLiteral("clean_after")] = e.value(QStringLiteral("cleanAfter")).toBool();
    evidence[QStringLiteral("sandboxed")] = e.value(QStringLiteral("sandboxed")).toBool();
    return {{QStringLiteral("status"), result.value(QStringLiteral("status")).toString()},
            {QStringLiteral("passed"), result.value(QStringLiteral("passed")).toInt()},
            {QStringLiteral("failed"), result.value(QStringLiteral("failed")).toInt()},
            {QStringLiteral("checks"), checks},
            {QStringLiteral("evidence"), evidence}};
}

LockEvent parseLockLine(const QByteArray& raw) {
    const QByteArray line = raw.trimmed();
    const qsizetype space = line.indexOf(' ');
    const QByteArray word = space < 0 ? line : line.left(space);
    LockEvent e;
    if (word == "waiting") e.kind = LockEvent::Waiting;
    else if (word == "acquired") e.kind = LockEvent::Acquired;
    else return {};
    e.lock = space < 0 ? QString() : QString::fromUtf8(line.mid(space + 1)).trimmed().left(200);
    return e;
}

namespace {
QString seconds(qint64 ms) { return QString::number((ms + 500) / 1000); }
QString lockOf(const CheckResult& c) { return c.lockName.isEmpty() ? QStringLiteral("a lock") : c.lockName; }
}

QString endReason(const CheckResult& c, int timeoutSeconds, int lockWaitSeconds) {
    switch (c.state) {
    case State::WaitTimedOut:
        return QStringLiteral("gave up after waiting %1 s for %2, which something else held "
                              "(lock_wait_seconds = %3); it had run %4 s")
            .arg(seconds(c.lockWaitMs), lockOf(c))
            .arg(lockWaitSeconds)
            .arg(seconds(std::max<qint64>(0, c.durationMs - c.lockWaitMs)));
    case State::TimedOut:
        if (c.lockWaitMs < 1000) return QStringLiteral("timed out after %1 s").arg(timeoutSeconds);
        return QStringLiteral("timed out after %1 s running, besides %2 s waiting for %3")
            .arg(timeoutSeconds)
            .arg(seconds(c.lockWaitMs), lockOf(c));
    default:
        if (c.lockWaitMs < 1000) return {};
        return QStringLiteral("waited %1 s for %2 first").arg(seconds(c.lockWaitMs), lockOf(c));
    }
}

// --- prompts -------------------------------------------------------------------------

QString failurePrompt(const QList<CheckResult>& checks, int timeoutSeconds, int maxLines) {
    QList<const CheckResult*> failed;
    for (const CheckResult& c : checks)
        if (repairable(c)) failed << &c;
    if (failed.isEmpty()) return {};
    const int each = std::max(1, maxLines / int(failed.size()));
    QStringList p;
    p << (failed.size() == 1 ? QStringLiteral("This project's check failed after your changes. Please fix it:")
                             : QStringLiteral("%1 of this project's checks failed after your changes. Please fix them:")
                                   .arg(failed.size()));
    for (const CheckResult* c : failed) {
        p << QString();
        const QString how = c->state == State::TimedOut
                                ? QStringLiteral("timed out after %1 s").arg(timeoutSeconds)
                                : QStringLiteral("exit code %1").arg(c->exitCode);
        p << QStringLiteral("%1: `%2` (%3)").arg(c->name, c->command, how);
        QStringList lines = c->outputTail.split('\n');
        if (c->outputTail.isEmpty()) lines.clear();
        const bool cut = lines.size() > each;
        if (cut) lines = lines.mid(lines.size() - each);
        if (lines.isEmpty()) {
            p << QStringLiteral("(no output)");
            continue;
        }
        p << (cut ? QStringLiteral("Last %1 lines of its output:").arg(each) : QStringLiteral("Its output:"));
        p << QStringLiteral("```");
        p << lines;
        p << QStringLiteral("```");
    }
    p << QString();
    p << QStringLiteral("Run the failing commands yourself to check your fix.");
    return p.join('\n');
}

bool shouldAutoSend(const Settings& s, int roundsSoFar) { return s.autoSend && roundsSoFar < s.maxAutoRounds; }

// --- sandbox -------------------------------------------------------------------------

namespace {

// A pane's mounts as they stand now. Binds are made when the pane starts; by
// the time its checks run, what one made read-only may be gone (another
// worktree's pointers in .git/worktrees/<name>/, removed when that worktree
// was), and bwrap won't start over a missing source. Such a bind is left out
// only when the nearest mount holding it is read-only too, so nothing inside
// can put something there. Anything else that's gone still fails the run.
QStringList withoutVanishedProtects(const QStringList& args) {
    QMap<QString, bool> writable;  // destination → read-write
    for (qsizetype i = 0; i + 2 < args.size(); ++i) {
        if (args[i] == QLatin1String("--bind") || args[i] == QLatin1String("--ro-bind")) {
            writable.insert(args[i + 2], args[i] == QLatin1String("--bind"));
            i += 2;
        }
    }
    auto enclosingReadOnly = [&](const QString& path) {
        for (QString p = QFileInfo(path).path(); p.size() > 1; p = QFileInfo(p).path()) {
            const auto it = writable.constFind(p);
            if (it != writable.cend()) return !*it;
        }
        return false;
    };
    QStringList out;
    for (qsizetype i = 0; i < args.size(); ++i) {
        // The cover over a credential file (Sandbox::buildArgs) that was removed
        // or logged out of since: nothing to cover, and nowhere to put it.
        if (args[i] == QLatin1String("--ro-bind-try") && i + 2 < args.size() &&
            args[i + 1] == QLatin1String("/dev/null") && !QFileInfo::exists(args[i + 2])) {
            i += 2;
            continue;
        }
        if (args[i] == QLatin1String("--ro-bind") && i + 2 < args.size() && args[i + 1] == args[i + 2] &&
            args[i + 1].startsWith(QLatin1Char('/')) && !QFileInfo::exists(args[i + 1]) &&
            enclosingReadOnly(args[i + 2])) {
            i += 2;
            continue;
        }
        out << args[i];
    }
    return out;
}

// The pane's proof folder (proofdir.h), once deleted as old: a check needn't
// have it, and bwrap won't start with a mount whose source is gone.
QStringList withoutVanishedProofDir(QStringList args) {
    for (qsizetype i = 0; i + 2 < args.size(); ++i) {
        if (args[i] == QLatin1String("--bind") && args[i + 1] == args[i + 2] &&
            !QFileInfo::exists(args[i + 1])) {
            const QString in = QFileInfo(args[i + 1]).path();
            if (!in.endsWith(QLatin1String("/cortland/proof")) && !in.endsWith(QLatin1String("/cortland/remote/shell/proof")) &&
                !in.startsWith(QLatin1String("/tmp/cortland-proof-")))
                continue;
            args.remove(i, 3);
            break;
        }
    }
    return args;
}

// Agents' conversations (sandboxsessions.h). A pane's own folder for them is
// deleted some time after it: an empty one does for a check. A folder of the
// workspace's that the agent tidied away since has nothing to show.
QStringList withoutVanishedSessions(const QStringList& args) {
    QStringList out;
    for (qsizetype i = 0; i < args.size(); ++i) {
        if (args[i] != QLatin1String("--bind") || i + 2 >= args.size() || QFileInfo::exists(args[i + 1])) {
            out << args[i];
            continue;
        }
        const QString &from = args[i + 1], &to = args[i + 2];
        const bool inStore = to.contains(QLatin1String("/.claude/projects/")) ||
                             to.contains(QLatin1String("/.pi/agent/sessions/"));
        if (from.contains(QLatin1String("/sandbox-sessions/"))) {
            if (from.endsWith(QLatin1String("/history.jsonl")))
                out << QStringLiteral("--ro-bind") << QStringLiteral("/dev/null") << to;
            else out << QStringLiteral("--tmpfs") << to;
        } else if (from.contains(QLatin1String("/sandbox-agents/"))) {
            out << QStringLiteral("--tmpfs") << to;  // the workspace's own (codexsandbox.h)
        } else if (from != to || !inStore) {
            out << args[i] << from << to;
        }
        i += 2;
    }
    return out;
}

// The pane's own variables (--setenv NAME VALUE, from its request's env)
// taken out: the checks don't get them, as they don't in a sandbox built
// again after a takeover, and no value is left to be read as a flag.
QStringList withoutPaneEnv(const QStringList& args) {
    QStringList out;
    for (qsizetype i = 0; i < args.size(); ++i) {
        const QString& flag = args[i];
        int operands = 0;
        if (flag == QLatin1String("--bind") || flag == QLatin1String("--ro-bind") ||
            flag == QLatin1String("--ro-bind-try") || flag == QLatin1String("--symlink") || flag == QLatin1String("--setenv"))
            operands = 2;
        else if (flag == QLatin1String("--tmpfs") || flag == QLatin1String("--dev") || flag == QLatin1String("--proc") ||
                 flag == QLatin1String("--chdir") || flag == QLatin1String("--unsetenv"))
            operands = 1;
        if (flag == QLatin1String("--setenv")) {
            i += operands;
            continue;
        }
        for (int k = 0; k <= operands && i < args.size(); ++k, ++i) out << args[i];
        --i;
    }
    return out;
}

}  // namespace

QStringList sandboxMounts(const QStringList& paneArgs) {
    const qsizetype end = paneArgs.indexOf(QStringLiteral("--"));
    if (end <= 0) return {};
    QStringList out = withoutPaneEnv(Sandbox::withoutAgy(Sandbox::withoutListedNetwork(paneArgs.mid(0, end))));
    // The one variable kept: without it the sandbox would only be offline.
    if (const auto hosts = Sandbox::listedHosts(paneArgs))
        out << QStringLiteral("--setenv") << QLatin1String(kSandboxHostsVariable) << hosts->join(QLatin1Char(' '));
    return out << QStringLiteral("--");
}

QStringList sandboxedArgs(const QStringList& paneArgs, const QString& sandboxRoot, const QString& root,
                          const QString& command, QString* error, const Sandbox::ListedNetwork* net) {
    auto fail = [&](const QString& why) {
        if (error) *error = why;
        return QStringList{};
    };
    const QString ws = QDir::cleanPath(sandboxRoot);
    const QString r = QDir::cleanPath(root);
    if (sandboxRoot.isEmpty())
        return fail(QStringLiteral("its sandbox has no workspace mounted"));
    if (!(r == ws || r.startsWith(ws + '/')))
        return fail(QStringLiteral("this repository isn't its sandbox's workspace"));
    const qsizetype end = paneArgs.indexOf(QStringLiteral("--"));
    if (end < 0) return fail(QStringLiteral("its sandbox arguments are unreadable"));
    QStringList out = withoutVanishedProtects(
        withoutVanishedSessions(withoutVanishedProofDir(withoutPaneEnv(Sandbox::withoutAgy(Sandbox::withoutListedNetwork(paneArgs.mid(0, end)))))));
    bool chdir = false;
    for (qsizetype i = 0; i + 1 < out.size(); ++i) {
        if (out[i] == QLatin1String("--chdir")) {
            out[i + 1] = r;
            chdir = true;
            ++i;
        }
    }
    if (!chdir) out << QStringLiteral("--chdir") << r;
    if (net) out += Sandbox::listedNetworkArgs(*net);
    out << QStringLiteral("--");
    if (net) out += Sandbox::listedNetworkCommand();
    out << QStringLiteral("sh") << QStringLiteral("-c") << command;
    if (error) error->clear();
    return out;
}

QVariantMap toVariant(const CheckResult& c) {
    return {{QStringLiteral("name"), c.name},
            {QStringLiteral("command"), c.command},
            {QStringLiteral("state"), stateName(c.state)},
            {QStringLiteral("exitCode"), c.exitCode},
            {QStringLiteral("durationMs"), c.durationMs},
            {QStringLiteral("lockWaitMs"), c.lockWaitMs},
            {QStringLiteral("runMs"), std::max<qint64>(0, c.durationMs - c.lockWaitMs)},
            {QStringLiteral("lockName"), c.lockName},
            {QStringLiteral("waiting"), c.waiting},
            {QStringLiteral("reason"), c.reason},
            {QStringLiteral("outputTail"), c.outputTail},
            {QStringLiteral("exitKind"), exitKind(c.state, c.exitCode)},
            {QStringLiteral("tests"), c.tests},
            {QStringLiteral("replayTest"), c.replayTest},
            {QStringLiteral("replayState"), c.replayTest.isEmpty() ? QString() : stateName(c.replayState)},
            {QStringLiteral("replayExitCode"), c.replayExitCode},
            {QStringLiteral("replayDurationMs"), c.replayDurationMs},
            {QStringLiteral("replayTail"), c.replayTail},
            {QStringLiteral("replayNote"), c.replayNote},
            {QStringLiteral("unchanged"), c.unchanged},
            {QStringLiteral("intermittent"), intermittent(c)}};
}

QJsonObject checkJson(const QVariantMap& m) {
    QString state = m.value(QStringLiteral("state")).toString();
    if (state == QLatin1String("timedOut")) state = QStringLiteral("timed_out");
    else if (state == QLatin1String("waitTimedOut")) state = QStringLiteral("wait_timed_out");
    QJsonObject o{{QStringLiteral("name"), m.value(QStringLiteral("name")).toString()},
                  {QStringLiteral("command"), m.value(QStringLiteral("command")).toString()},
                  {QStringLiteral("state"), state},
                  {QStringLiteral("exit_code"), m.value(QStringLiteral("exitCode")).toInt()},
                  {QStringLiteral("duration_ms"), m.value(QStringLiteral("durationMs")).toLongLong()},
                  {QStringLiteral("output_tail"), m.value(QStringLiteral("outputTail")).toString()}};
    // Time spent waiting for a lock, apart from time spent running.
    if (const qint64 wait = m.value(QStringLiteral("lockWaitMs")).toLongLong(); wait > 0) {
        o[QStringLiteral("lock_wait_ms")] = wait;
        o[QStringLiteral("run_ms")] = m.value(QStringLiteral("runMs")).toLongLong();
        o[QStringLiteral("lock")] = m.value(QStringLiteral("lockName")).toString();
    }
    if (const QString why = m.value(QStringLiteral("reason")).toString(); !why.isEmpty())
        o[QStringLiteral("reason")] = why;
    if (const QString kind = m.value(QStringLiteral("exitKind")).toString(); !kind.isEmpty())
        o[QStringLiteral("exit_kind")] = kind;
    if (const QStringList tests = m.value(QStringLiteral("tests")).toStringList(); !tests.isEmpty())
        o[QStringLiteral("tests")] = QJsonArray::fromStringList(tests);
    if (const QString test = m.value(QStringLiteral("replayTest")).toString(); !test.isEmpty()) {
        QString rs = m.value(QStringLiteral("replayState")).toString();
        if (rs == QLatin1String("timedOut")) rs = QStringLiteral("timed_out");
        else if (rs == QLatin1String("waitTimedOut")) rs = QStringLiteral("wait_timed_out");
        o[QStringLiteral("replay")] = QJsonObject{{QStringLiteral("test"), test},
                                                  {QStringLiteral("state"), rs},
                                                  {QStringLiteral("exit_code"), m.value(QStringLiteral("replayExitCode")).toInt()},
                                                  {QStringLiteral("duration_ms"), m.value(QStringLiteral("replayDurationMs")).toLongLong()},
                                                  {QStringLiteral("output_tail"), m.value(QStringLiteral("replayTail")).toString()}};
    }
    if (const QString note = m.value(QStringLiteral("replayNote")).toString(); !note.isEmpty())
        o[QStringLiteral("replay_unavailable")] = note;
    // It passed with nothing to run.
    if (m.value(QStringLiteral("unchanged")).toBool()) o[QStringLiteral("unchanged")] = true;
    // Evidence of an intermittent failure: it still failed (state).
    if (m.value(QStringLiteral("intermittent")).toBool()) o[QStringLiteral("intermittent")] = true;
    return o;
}

} // namespace verify

// --- VerifyModel -------------------------------------------------------------------------

using namespace verify;

// One command, as a check runs: `sh -c` (or bwrap with a sandboxed pane's
// arguments) in the root, in its own process group so a timeout or a stop
// ends what it started too, killed after the timeout. The checks and a
// proof's commands both run through this.
class VerifyModel::Job : public QObject {
public:
    // Called once, when it ends by itself or times out (not after stop()).
    std::function<void(State state, int exitCode)> done;
    // It started or stopped waiting for a lock (waiting(), lockName()).
    std::function<void()> waitChanged;
    // Each piece of output as it comes, when set.
    std::function<void(const QByteArray&)> printed;
    int headCap = 0;  // bytes kept from the start of the output
    QByteArray head;  // the first headCap bytes
    QByteArray tail;  // the rest, its last kMaxOutputBytes
    qint64 dropped = 0;  // cut from between them
    QElapsedTimer clock;

    ~Job() override { stop(); }

    // `timeoutSeconds` is how long it may run; time it says it spends waiting
    // for a lock (verify.h, kLockFdVariable) doesn't count, and may add up to
    // `lockWaitSeconds`.
    void start(const Launch& how, const QString& root, const QString& command, QProcessEnvironment env,
               int timeoutSeconds, int lockWaitSeconds = kDefaultLockWaitSeconds) {
        // In a sandbox limited to listed hosts: the same limit, or no run.
        std::optional<Sandbox::ListedNetwork> net;
        if (const auto hosts = Sandbox::listedHosts(how.sandboxArgs)) {
            QString why;
            net = Sandbox::ListedNetwork{
                *hosts, Sandbox::proxySocketPath(QUuid::createUuid().toString(QUuid::WithoutBraces)), Sandbox::netHelperPath()};
            if (net->helper.isEmpty()) why = VerifyModel::tr("cortland-sandbox-net isn't installed beside cortlandd");
            else m_proxy = SandboxProxy::open(net->socketPath, net->hosts, &why);
            if (!m_proxy) {
                clock.start();
                take(VerifyModel::tr("Couldn't start: its sandbox reaches only the hosts in allow_hosts, and the proxy "
                                     "for them isn't there (%1)").arg(why).toUtf8());
                // Once whoever started it is done setting up, as if it had run.
                QTimer::singleShot(0, this, [this] { finish(State::Failed, -1); });
                return;
            }
            m_proxy->removeFolderToo();
            m_proxy->watch([this](const QString& host, quint16 port) { m_refused.add(host, port); });
        }
        auto* p = new QProcess;
        m_process = p;
        m_runLeftMs = qint64(timeoutSeconds) * 1000;
        m_waitBudgetMs = qint64(std::max(1, lockWaitSeconds)) * 1000;
        // The pipe a cooperating command says it waits on: the read end
        // here, the write end in the command only (close-on-exec everywhere
        // else, so no other process this one starts holds it).
        int fds[2];
        int writeEnd = -1;
        if (::pipe2(fds, O_CLOEXEC | O_NONBLOCK) == 0) {
            m_lockRead = fds[0];
            writeEnd = fds[1];
            // Never below 10: bin/checkout-lock takes fd 9 for build/.lock
            // (exec 9>), and in a process with few fds open the pipe could
            // land there and be closed before the command says it waits.
            if (writeEnd < 10) {
                const int high = ::fcntl(writeEnd, F_DUPFD_CLOEXEC, 10);
                if (high >= 0) {
                    ::close(writeEnd);
                    writeEnd = high;
                }
            }
            m_lockNotifier = new QSocketNotifier(m_lockRead, QSocketNotifier::Read, this);
            connect(m_lockNotifier, &QSocketNotifier::activated, this, [this] { readLock(); });
            env.insert(QString::fromLatin1(kLockFdVariable), QString::number(writeEnd));
            // Blocking for the writer: a line is never dropped (they're
            // shorter than PIPE_BUF, and this end reads as they come).
            ::fcntl(writeEnd, F_SETFL, ::fcntl(writeEnd, F_GETFL) & ~O_NONBLOCK);
        } else {
            env.remove(QString::fromLatin1(kLockFdVariable));
        }
        p->setWorkingDirectory(root);
        p->setProcessChannelMode(QProcess::MergedChannels);
        p->setStandardInputFile(QProcess::nullDevice());
        p->setProcessEnvironment(env);
        // Its own process group, so a timeout or a restart stops what it
        // started too; the lock pipe's write end stays open across exec.
        p->setChildProcessModifier([writeEnd] {
            ::setpgid(0, 0);
            if (writeEnd >= 0) ::fcntl(writeEnd, F_SETFD, 0);
        });
        QStringList args;
        if (how.sandboxArgs.isEmpty()) args = {QStringLiteral("-c"), command};
        else args = sandboxedArgs(how.sandboxArgs, how.sandboxRoot, root, command, nullptr, net ? &*net : nullptr);
        connect(p, &QProcess::readyRead, this, [this, p] {
            if (m_process == p) take(p->readAll());
        });
        connect(p, &QProcess::finished, this, [this, p](int code, QProcess::ExitStatus status) {
            if (m_process != p) return;
            take(p->readAll());
            readLock();
            const State s = m_waitExpired ? State::WaitTimedOut
                            : m_timedOut  ? State::TimedOut
                            : status == QProcess::NormalExit && code == 0 ? State::Passed
                                                                          : State::Failed;
            finish(s, status == QProcess::NormalExit ? code : -1);
        });
        connect(p, &QProcess::errorOccurred, this, [this, p](QProcess::ProcessError e) {
            if (e != QProcess::FailedToStart || m_process != p) return;
            take(VerifyModel::tr("Couldn't start: %1").arg(p->errorString()).toUtf8());
            finish(State::Failed, -1);
        });
        m_timer.setSingleShot(true);
        connect(&m_timer, &QTimer::timeout, this, [this, p] {
            if (m_process != p) return;
            m_timedOut = true;
            killGroup(p);
        });
        m_waitTimer.setSingleShot(true);
        // Never early: a coarse timer may fire 5% before the budget is spent.
        m_waitTimer.setTimerType(Qt::PreciseTimer);
        connect(&m_waitTimer, &QTimer::timeout, this, [this, p] {
            if (m_process != p) return;
            m_waitExpired = true;
            killGroup(p);
        });
        clock.start();
        p->start(how.program, args);
        m_pgid = pid_t(p->processId());
        // The command has its copy; with this one closed, the pipe ends when it does.
        if (writeEnd >= 0) ::close(writeEnd);
        m_timer.start(std::chrono::milliseconds(m_runLeftMs));
    }

    // Stops it (and what it started), without calling done.
    void stop() {
        m_timer.stop();
        m_waitTimer.stop();
        closeLock();
        m_proxy.reset();
        if (!m_process) return;
        QProcess* p = m_process;
        m_process = nullptr;
        QObject::disconnect(p, nullptr, nullptr, nullptr);
        // Kept from its start: once it has ended, processId() is 0, and what
        // it left behind would stay.
        if (const pid_t group = std::exchange(m_pgid, 0); group > 0) ::kill(-group, SIGKILL);
        if (p->state() != QProcess::NotRunning) p->kill();
        QObject::connect(p, &QProcess::finished, p, &QObject::deleteLater);
        if (p->state() == QProcess::NotRunning) p->deleteLater();
    }
    bool running() const { return m_process; }
    // Waiting for a lock now.
    bool waiting() const { return m_waits > 0; }
    // How long it has waited for locks, in all, so far.
    qint64 waitedMs() const { return m_waitedMs + (m_waits > 0 ? m_waitClock.elapsed() : 0); }
    QString lockName() const { return m_lockName; }

private:
    static void killGroup(QProcess* p) {
        const qint64 pid = p->processId();
        if (pid > 0) ::kill(-pid_t(pid), SIGKILL);
        p->kill();
    }
    void take(QByteArray more) {
        if (more.isEmpty()) return;
        if (printed) printed(more);
        if (head.size() < headCap) {
            const qsizetype n = std::min<qsizetype>(headCap - head.size(), more.size());
            head += more.left(n);
            more.remove(0, n);
        }
        tail += more;
        if (tail.size() > kMaxOutputBytes) {
            dropped += tail.size() - kMaxOutputBytes;
            tail = tail.right(kMaxOutputBytes);
        }
    }
    void readLock() {
        if (m_lockRead < 0) return;
        char buf[512];
        for (;;) {
            const ssize_t n = ::read(m_lockRead, buf, sizeof buf);
            if (n > 0) {
                m_lockBuffer.append(buf, n);
                continue;
            }
            // Every writer gone (0), or nothing more for now.
            if (n == 0) closeLock();
            break;
        }
        qsizetype at;
        while ((at = m_lockBuffer.indexOf('\n')) >= 0) {
            const LockEvent e = parseLockLine(m_lockBuffer.left(at));
            m_lockBuffer.remove(0, at + 1);
            lockEvent(e);
        }
        // Not a line of the protocol, and growing: drop it.
        if (m_lockBuffer.size() > 4096) m_lockBuffer.clear();
    }
    void lockEvent(const LockEvent& e) {
        if (!m_process || e.kind == LockEvent::None) return;
        if (e.kind == LockEvent::Waiting) {
            if (!e.lock.isEmpty()) m_lockName = e.lock;
            if (m_waits++ > 0) return;
            // The run's clock stops; the wait's starts, with what's left of its budget.
            m_runLeftMs = std::max(0, m_timer.remainingTime());
            m_timer.stop();
            m_waitClock.start();
            m_waitTimer.start(std::chrono::milliseconds(std::max<qint64>(0, m_waitBudgetMs - m_waitedMs)));
        } else {
            if (m_waits == 0) return;
            if (--m_waits > 0) return;
            m_waitedMs += m_waitClock.elapsed();
            m_waitTimer.stop();
            m_timer.start(std::chrono::milliseconds(m_runLeftMs));
        }
        if (waitChanged) waitChanged();
    }
    void closeLock() {
        // Possibly from its own signal: let it go once that's over.
        if (m_lockNotifier) {
            m_lockNotifier->setEnabled(false);
            m_lockNotifier->deleteLater();
        }
        m_lockNotifier = nullptr;
        if (m_lockRead >= 0) ::close(m_lockRead);
        m_lockRead = -1;
    }
    void finish(State s, int exitCode) {
        // A wait it never ended is over with it.
        if (m_waits > 0) {
            m_waitedMs += m_waitClock.elapsed();
            m_waits = 0;
        }
        // A command seldom says why the network failed.
        if (s != State::Passed && !m_refused.isEmpty()) {
            QStringList names;
            for (const RefusedHosts::Host& h : m_refused.hosts()) names << h.entry();
            take(VerifyModel::tr("\nCortland: its sandbox refused %1 (allow_hosts in config.toml).\n").arg(names.join(QStringLiteral(", "))).toUtf8());
        }
        // Whatever it left behind in its group goes with it.
        stop();
        if (done) done(s, exitCode);
    }

    QPointer<QProcess> m_process;
    std::unique_ptr<SandboxProxy> m_proxy;
    RefusedHosts m_refused;  // by it
    pid_t m_pgid = 0;    // its process group, while there may be anything in it
    QTimer m_timer;      // the run's budget, stopped while it waits
    QTimer m_waitTimer;  // the waits' budget, running while it waits
    bool m_timedOut = false;
    bool m_waitExpired = false;
    qint64 m_runLeftMs = 0;
    qint64 m_waitBudgetMs = 0;
    qint64 m_waitedMs = 0;
    QElapsedTimer m_waitClock;
    int m_waits = 0;  // waits started and not yet ended
    QString m_lockName;
    int m_lockRead = -1;
    QSocketNotifier* m_lockNotifier = nullptr;
    QByteArray m_lockBuffer;
};

namespace {
// A checkout's lock between processes: checks hold it alone, proof commands
// share it. Let go with its holder.
class RunLock {
public:
    RunLock() = default;
    ~RunLock() {
        if (m_fd >= 0) ::close(m_fd);
    }
    Q_DISABLE_COPY_MOVE(RunLock)
    // False only while another holds it: with no lock file to be had, the
    // run goes on without one.
    bool take(const QString& path, bool shared = false) {
        if (m_fd >= 0) return true;
        QDir().mkpath(QFileInfo(path).path());
        const int fd = ::open(QFile::encodeName(path).constData(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd < 0) return true;
        if (::flock(fd, (shared ? LOCK_SH : LOCK_EX) | LOCK_NB) != 0) {
            const bool busy = errno == EWOULDBLOCK;
            ::close(fd);
            return !busy;
        }
        m_fd = fd;
        return true;
    }

private:
    int m_fd = -1;
};
constexpr int kRunLockPollMs = 200;
}  // namespace

struct VerifyModel::Run {
    RunLock lock;                // let go last, once its job is gone
    bool locked = false;         // queued: other checks have the checkout
    quint64 id = 0;
    QList<Command> commands;
    bool reuse = false;          // may take the last pass's results
    bool canFingerprint = false; // the tree's fingerprint can be taken (at the start and the end)
    bool fingerprinting = false; // the tree's fingerprint is being taken
    bool closing = false;        // every command ran; the tree is being looked at again
    QString tree;                // the fingerprint; empty without one
    Launch launch;               // sh, or bwrap with the pane's arguments
    QProcessEnvironment env;     // what every command (and replay) of the run gets
    Evidence evidence;
    int index = -1;
    int seq = 0;
    std::unique_ptr<Job> job;
    bool replaying = false;      // job is checks[index]'s replay
    std::optional<Narrowed> narrow;  // only its check runs, for this base
    QList<NarrowRule> narrowRules;   // what it was decided with
};

namespace {
// The commit checked out in `root`; empty when there's none or no git.
QString headRevision(const QString& root) {
    QProcess p;
    p.setWorkingDirectory(root);
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    gitguard::readRealCommits(env);
    p.setProcessEnvironment(env);
    p.start(QStringLiteral("git"), {QStringLiteral("rev-parse"), QStringLiteral("--verify"), QStringLiteral("-q"),
                                    QStringLiteral("HEAD")});
    if (!p.waitForFinished(10000) || p.exitStatus() != QProcess::NormalExit || p.exitCode() != 0) return {};
    return QString::fromLatin1(p.readAllStandardOutput()).trimmed();
}
struct Identity {
    QString tree;
    QString revision;
    Narrowed narrow;  // a narrowed run's, looked at again
};
}  // namespace

// A proof's commands for one pane, one after another.
struct VerifyModel::ProofRun {
    QString root;
    Launch launch;
    QStringList commands;
    QStringList files;  // where each one's whole output goes
    int timeoutSeconds = proof::kDefaultCommandTimeout;
    QList<proof::Ran> results;
    ProofDone done;
    ProofWaiting waiting;
    bool held = false;  // waiting for the checkout's checks
    RunLock lock;
    bool locked = false;  // waiting for another process's checks there
    std::unique_ptr<Job> job;
};

// A proof's screenshot parts for one pane, waiting or running.
struct VerifyModel::ShotRun {
    QString paneId;
    proofsite::ShootOptions options;
    QList<QList<proof::Step>> parts;
    ProofDone done;
    std::unique_ptr<proofsite::Shoot> shoot;
};

VerifyModel::VerifyModel(QObject* parent, const QString& trustPath)
    : QObject(parent), m_trust(std::make_unique<TrustStore>(trustPath)) {}

VerifyModel::~VerifyModel() {
    for (Root* r : std::as_const(m_roots)) delete r;
    // Servers and browsers go with it, everything they started too.
    m_shotRuns.clear();
    for (const QPointer<proofsite::Server>& site : std::as_const(m_sites)) delete site.data();
}

void VerifyModel::bump() {
    ++m_revision;
    emit changed();
}

QVariantMap VerifyModel::failedPanes() const {
    QVariantMap out;
    for (const QString& p : m_failedPanes) out.insert(p, true);
    return out;
}

bool VerifyModel::isRunning(const QString& root) const {
    const Root* r = m_roots.value(QDir::cleanPath(root));
    return r && r->run;
}

QJsonObject VerifyModel::progress(const QString& root) const {
    const Root* r = root.isEmpty() ? nullptr : m_roots.value(QDir::cleanPath(root));
    if (!r || !r->run) return {};
    int passed = 0, failed = 0;
    for (const CheckResult& c : r->checks) {
        if (c.state == State::Passed) ++passed;
        else if (failedState(c.state)) ++failed;
    }
    return {{QStringLiteral("passed"), passed}, {QStringLiteral("failed"), failed}, {QStringLiteral("total"), int(r->checks.size())}};
}

std::optional<VerifyModel::PaneInfo> VerifyModel::paneInfo(const QString& paneId) const {
    if (paneId.isEmpty() || !m_env.panes) return std::nullopt;
    for (const PaneInfo& p : m_env.panes())
        if (p.id == paneId) return p;
    return std::nullopt;
}

VerifyModel::Root& VerifyModel::load(const QString& rootIn) {
    const QString root = QDir::cleanPath(rootIn);
    Root*& slot = m_roots[root];
    if (!slot) {
        slot = new Root;
        slot->root = root;
        slot->repository = mainRepository(root);
    }
    Root& r = *slot;
    if (r.run) return r;  // settings stay as the run started with them

    r.reason.clear();
    r.fromFile = false;
    r.fileRoot = root;
    r.fileHash.clear();
    r.fileCommands.clear();
    r.fileServe.clear();
    if (m_env.isRemote && m_env.isRemote()) {
        r.status = "off";
        r.settings = {};
        return r;
    }
    const Settings global = settingsFrom(m_env.globalTable ? m_env.globalTable() : QVariantMap{});
    r.fileRoot = repoFileRoot(root, r.repository);
    const RepoFile file = readRepoFile(r.fileRoot);
    r.settings = global;
    QString status;
    if (file.exists) {
        r.fileHash = file.hash;
        if (!file.error.isEmpty()) {
            status = "error";
            r.reason = tr(".cortland/verify.toml: %1").arg(file.error);
            r.settings = {};
        } else if ((file.settings.hasCommands && !file.settings.commands.isEmpty()) || !file.proof.serve.isEmpty() ||
                   !file.settings.narrow.isEmpty()) {
            // Its commands, or the command that starts its site for the
            // proof's screenshots: either runs only once it's allowed.
            r.fromFile = file.settings.hasCommands && !file.settings.commands.isEmpty();
            for (const Command& c : file.settings.commands) r.fileCommands << c.command;
            for (const NarrowRule& n : file.settings.narrow)
                r.fileCommands << n.command().command +
                                      QStringLiteral("    # narrow: alone, for a change only in %1").arg(n.paths.join(QStringLiteral(", ")));
            r.fileServe = file.proof.serve;
            if (!r.fileServe.isEmpty())
                r.fileCommands << r.fileServe + QStringLiteral("    # [proof] serve: starts the site for proof screenshots");
            const QString trust = trustFor(r, file, r.fileRoot);
            const bool trusted = trust == QLatin1String("trusted");
            if (trusted) {
                r.settings = merge(global, file.settings, file.table);
            } else {
                status = trust;
                r.settings = {};
            }
        } else {
            // No commands of its own (or an explicit empty list): nothing in
            // it runs anything, so it applies without asking.
            r.settings = merge(global, file.settings, file.table);
        }
    }
    r.settings.paneAutoSend = r.settings.autoSend;
    if (m_env.headless) r.settings.autoSend = r.settings.headlessAutoSend;
    if (status.isEmpty()) status = r.settings.commands.isEmpty() ? "off" : r.checks.isEmpty() ? "idle" : "done";
    r.status = status;
    // Answered (here, in another window, or the file changed): no question.
    if (status != "untrusted" && status != "declined") {
        m_askQueue.removeAll(r.root);
        r.promptNote.clear();
    }
    return r;
}

QString VerifyModel::trustFor(Root& r, const RepoFile& file, const QString& fileRoot) {
    const TrustStore::Answer answer = m_trust->answer(r.repository, file.hash);
    if (answer == TrustStore::Answer::Allowed || r.onceHash == file.hash) return QStringLiteral("trusted");
    if (answer == TrustStore::Answer::Denied) return QStringLiteral("declined");
    // Made here or fetched (verify::provenance)? Looked up once per content,
    // off the GUI thread: git can take seconds to answer in a big
    // repository. Nothing runs until it has.
    if (r.checkedHash != file.hash) {
        if (r.checkingHash != file.hash) {
            r.checkingHash = file.hash;
            const QString root = r.root;
            const QString hash = file.hash;
            auto* watcher = new QFutureWatcher<Provenance>(this);
            connect(watcher, &QFutureWatcher<Provenance>::finished, this, [this, watcher, root, hash] {
                watcher->deleteLater();
                checked(root, hash, watcher->result());
            });
            watcher->setFuture(QtConcurrent::run([from = fileRoot, lookup = m_env.provenance] {
                return lookup ? lookup(from) : provenance(from);
            }));
        }
        return QStringLiteral("checking");
    }
    return r.localHash == file.hash ? QStringLiteral("trusted") : QStringLiteral("untrusted");
}

void VerifyModel::refresh(const QString& root) {
    if (root.isEmpty()) return;
    load(root);
    bump();
}

void VerifyModel::reloadAll() {
    for (Root* r : std::as_const(m_roots)) load(r->root);
    bump();
}

QVariantMap VerifyModel::stateFor(const QString& root) {
    if (root.isEmpty()) return {{QStringLiteral("status"), QStringLiteral("off")}};
    const QString key = QDir::cleanPath(root);
    if (!m_roots.contains(key)) load(key);
    return stateOf(*m_roots.value(key));
}

QVariantMap VerifyModel::stateOf(const Root& r) const {
    QVariantList checks;
    int passed = 0, failed = 0, fixable = 0;
    for (const CheckResult& c : r.checks) {
        checks << toVariant(c);
        if (c.state == State::Passed) ++passed;
        if (failedState(c.state)) ++failed;
        if (repairable(c)) ++fixable;
    }
    QStringList runs;
    for (const Command& c : r.settings.commands) runs << c.name;
    const QString source = r.fromFile || r.status == "error" ? QStringLiteral("file")
                           : runs.isEmpty()                  ? QString()
                                                             : QStringLiteral("config");
    QString trigger = r.trigger == Trigger::Turn ? "turn" : r.trigger == Trigger::Control ? "control" : "manual";
    return {{QStringLiteral("root"), r.root},
            {QStringLiteral("status"), r.run ? QStringLiteral("running") : r.status},
            {QStringLiteral("reason"), r.reason},
            {QStringLiteral("commands"), r.fileCommands},
            {QStringLiteral("file"), repoFilePath(r.fileRoot)},
            {QStringLiteral("runs"), runs},
            {QStringLiteral("source"), source},
            {QStringLiteral("inherited"), source == QLatin1String("file") && r.fileRoot != r.root},
            {QStringLiteral("checks"), checks},
            {QStringLiteral("running"), bool(r.run)},
            // Files changed since it ran, or while it ran.
            {QStringLiteral("stale"),
             !r.run && ((r.ranSeq >= 0 && r.ranSeq < r.changeSeq) || r.evidence.inputsChanged)},
            {QStringLiteral("finishedMs"), r.finishedMs},
            {QStringLiteral("passed"), passed},
            {QStringLiteral("failed"), failed},
            // Of those, what an agent can fix (not a wait for a lock that gave up).
            {QStringLiteral("repairable"), fixable},
            {QStringLiteral("timeoutSeconds"), r.checksTimeout},
            {QStringLiteral("pane"), r.pane},
            {QStringLiteral("note"), r.note},
            {QStringLiteral("remote"), r.remote},
            {QStringLiteral("hash"), r.fileHash},
            {QStringLiteral("asked"), m_askQueue.contains(r.root)},
            {QStringLiteral("trigger"), trigger},
            {QStringLiteral("reused"), r.reused},
            // A worker here is checked by cortlandd: these are only what the
            // person ran.
            {QStringLiteral("elsewhere"), elsewhere(r.root)},
            {QStringLiteral("evidence"), toVariant(r.evidence)}};
}

QVariantMap VerifyModel::paneChecks() const {
    QVariantMap out;
    for (auto it = m_paneResults.cbegin(); it != m_paneResults.cend(); ++it) out.insert(it.key(), it->passed ? QStringLiteral("passed") : QStringLiteral("failed"));
    for (const Root* r : std::as_const(m_roots))
        if (r->run && !r->pane.isEmpty()) out.insert(r->pane, QStringLiteral("running"));
    return out;
}

QVariantMap VerifyModel::prompt() {
    for (const QString& root : std::as_const(m_askQueue)) {
        const Root* r = m_roots.value(root);
        if (!r || (r->status != "untrusted" && r->status != "declined")) continue;
        QString name = QFileInfo(r->repository).fileName();
        if (name.isEmpty()) name = r->repository;
        return {{QStringLiteral("root"), r->root},
                {QStringLiteral("repoName"), name},
                {QStringLiteral("file"), repoFilePath(r->fileRoot)},
                {QStringLiteral("commands"), r->fileCommands},
                {QStringLiteral("remote"), r->remote},
                {QStringLiteral("hash"), r->fileHash},
                {QStringLiteral("declined"), r->status == "declined"},
                {QStringLiteral("answerOnly"), r->answerOnly},
                {QStringLiteral("note"), r->promptNote}};
    }
    return {};
}

void VerifyModel::ask(Root& r) {
    if (!m_askQueue.contains(r.root)) m_askQueue << r.root;
}

void VerifyModel::checked(const QString& root, const QString& hash, const Provenance& p) {
    Root* r = m_roots.value(root);
    if (!r || r->checkingHash != hash) return;
    r->checkingHash.clear();
    r->checkedHash = hash;
    r->localHash = p.fetched ? QString() : hash;
    r->remote = p.remote;
    // Remembered, so pushing it later doesn't make it ask. A failed save only
    // means looking again next session.
    if (!p.fetched) m_trust->allow(r->repository, hash);
    if (r->run) {  // a run of other content started meanwhile; it reloads later
        bump();
        return;
    }
    Root& now = load(root);
    // If the file changed meanwhile, load() started another lookup: what
    // waits keeps waiting for that one.
    if (now.status != "checking") {
        const bool turn = std::exchange(now.pendingTurn, false);
        const QString turnPane = std::exchange(now.pendingTurnPane, {});
        const bool runNow = std::exchange(now.pendingRun, false);
        const bool review = std::exchange(now.pendingReview, false);
        const auto control = std::exchange(now.pendingControl, {});
        if (turn) afterTurn(now, turnPane);
        else if (runNow) run(root);
        if (review && (now.status == "untrusted" || now.status == "declined")) ask(now);
        for (const auto& c : control) c();
    }
    bump();
}

// What a finished turn does once the root's settings are known.
void VerifyModel::afterTurn(Root& r, const QString& paneId) {
    r.answerOnly = false;
    if (r.status == "idle" || r.status == "done") start(r, paneId, Trigger::Turn);
    else if (r.status == "untrusted") ask(r);
    else if (r.status == "checking") {
        r.pendingTurn = true;
        r.pendingTurnPane = paneId;
    }
    if (!r.run && r.status != "checking") failWaiters(r);
    if (r.status == "off" || r.status == "declined") r.due.clear();  // nothing will run
}

bool VerifyModel::holding(const QString& paneId) const { return m_env.holds && m_env.holds(paneId); }

void VerifyModel::turnFinished(const QString& paneId, const QString& rootIn) {
    if (rootIn.isEmpty()) return;
    if (m_env.isRemote && m_env.isRemote()) return;
    const QString root = QDir::cleanPath(rootIn);
    if (holding(paneId)) {
        m_held.insert(paneId, root);
        Root& r = load(root);
        ++r.changeSeq;
        if (!r.run && !m_env.headless) r.pane = paneId;
        bump();
        return;
    }
    m_held.remove(paneId);
    checkTurn(paneId, root, true);
}

void VerifyModel::turnFinishedElsewhere(const QString& rootIn) {
    Root* r = m_roots.value(QDir::cleanPath(rootIn));
    if (rootIn.isEmpty() || !r) return;
    ++r->changeSeq;
    bump();
}

void VerifyModel::releaseHeld(const QString& paneId) {
    // A headless worker told about failures ended its turn without changing
    // anything: that's where they stand.
    if (const auto result = m_paneResults.find(paneId);
        m_env.headless && result != m_paneResults.end() && result->sent && !m_held.contains(paneId)) {
        const Root* r = m_roots.value(result->root);
        if (!r || !r->due.contains(paneId)) {
            result->sent = false;
            bump();
        }
    }
    const auto held = m_held.constFind(paneId);
    if (held == m_held.cend() || holding(paneId)) return;
    const QString root = *held;
    m_held.erase(held);
    Root* r = m_roots.value(root);
    if (!r) return;
    if ((r->run ? r->run->seq : r->ranSeq) < r->changeSeq) return checkTurn(paneId, root, false);
    if (!m_env.headless) return;
    // A run covers the change already: another worker's, or one that was
    // asked for, which becomes this turn's. The result is its result too.
    if (r->run) {
        if (r->due.isEmpty()) {
            r->pane = paneId;
            r->trigger = Trigger::Turn;
        }
        if (!r->due.contains(paneId)) r->due << paneId;
        return bump();
    }
    bool failed = false;
    for (const CheckResult& c : std::as_const(r->checks)) {
        // Cancelled since: those aren't the results of that run.
        if (c.state != State::Passed && !failedState(c.state))
            return checkTurn(paneId, root, false);
        if (c.state != State::Passed) failed = true;
    }
    // Its failures went to whoever's turn started it, unless they're gone.
    const bool send = r->trigger != Trigger::Turn || r->pane.isEmpty();
    if (send) {
        // It was recorded as asked for: the count goes on from before it.
        if (const auto it = m_paneResults.constFind(paneId);
            it != m_paneResults.cend() && it->root == root && it->trigger != QLatin1String("turn") && it->triesBefore > 0) {
            m_tries.insert(paneId, it->triesBefore);
        }
        r->pane = paneId;
        r->trigger = Trigger::Turn;
    }
    settle(*r, {paneId}, failed, send);
    bump();
}

void VerifyModel::checkTurn(const QString& paneId, const QString& root, bool changed) {
    // A run in progress tests code this turn has changed: start over.
    if (Root* existing = m_roots.value(root); existing && existing->run) cancel(*existing);
    // Allow once and a dismissed question last until the next turn.
    if (Root* existing = m_roots.value(root)) {
        existing->onceHash.clear();
        existing->dismissedHash.clear();
    }
    Root& r = load(root);
    if (changed) ++r.changeSeq;
    r.pane = paneId;
    if (m_env.headless) {
        r.due.removeAll(paneId);
        r.due << paneId;
    }
    afterTurn(r, paneId);
    bump();
}

void VerifyModel::failWaiters(Root& r) {
    auto waiters = std::exchange(r.waiters, {});
    waiters += std::exchange(r.startWaiters, {});
    const QString why = r.reason.isEmpty() ? tr("The checks stopped before finishing (status: %1)").arg(r.status)
                                           : r.reason;
    for (const auto& w : waiters) w({{QStringLiteral("ok"), false}, {QStringLiteral("error"), why}});
}

bool VerifyModel::run(const QString& rootIn) {
    if (rootIn.isEmpty()) return false;
    const QString root = QDir::cleanPath(rootIn);
    if (Root* existing = m_roots.value(root); existing && existing->run) cancel(*existing);
    Root& r = load(root);
    r.answerOnly = false;
    bool started = false;
    if (r.status == "idle" || r.status == "done") started = start(r, r.pane, Trigger::Manual);
    else if (r.status == "untrusted") ask(r);  // asked for: the question comes back
    else if (r.status == "checking") r.pendingRun = true;
    if (!r.run && r.status != "checking") failWaiters(r);
    bump();
    return started;
}

VerifyModel::Root* VerifyModel::answering(const QString& rootIn, const QString& hash) {
    Root* r = m_roots.value(QDir::cleanPath(rootIn));
    if (!r || r->run) return nullptr;
    // Decide only about what the dialog showed: if the file changed since,
    // show the new content instead.
    const RepoFile now = readRepoFile(repoFileRoot(r->root, r->repository));
    if (hash.isEmpty() || now.hash != hash || r->fileHash != hash) {
        load(r->root);
        if (r->status == "checking") {
            r->pendingReview = true;
            r->promptNote = tr("The file changed while this was open. This is its new content.");
        } else if (r->status == "untrusted" || r->status == "declined") {
            ask(*r);
            r->promptNote = tr("The file changed while this was open. This is its new content.");
        }
        bump();
        return nullptr;
    }
    m_askQueue.removeAll(r->root);
    r->promptNote.clear();
    return r;
}

void VerifyModel::allowOnce(const QString& root, const QString& hash) {
    Root* r = answering(root, hash);
    if (!r) return;
    if (r->answerOnly) return bump();  // nothing here to run once
    r->onceHash = hash;
    r->dismissedHash.clear();
    load(r->root);
    // The turn that asked is still waiting for its checks.
    if (r->status == "idle" || r->status == "done")
        start(*r, r->pane, r->changeSeq > 0 && !elsewhere(r->root) ? Trigger::Turn : Trigger::Manual);
    bump();
}

void VerifyModel::allowAlways(const QString& root, const QString& hash) {
    Root* r = answering(root, hash);
    if (!r) return;
    QString error;
    if (r->answerOnly) {
        r->answerOnly = false;
        if (m_trust->allow(r->repository, hash, &error)) {
            emit trustAnswered();
        } else {
            emit trustSaveFailed(r->root, tr("Couldn't save “Always allow” (%1), so the checks still wait.").arg(error));
        }
        load(r->root);
        return bump();
    }
    if (!m_trust->allow(r->repository, hash, &error)) {
        // Runs now anyway, as Allow once, and says so where it's seen.
        r->onceHash = hash;
        r->note = tr("Couldn't save “Always allow” (%1), so it applies until the next turn and Cortland will ask "
                     "again.").arg(error);
        emit trustSaveFailed(r->root, r->note);
    } else {
        emit trustAnswered();
    }
    r->dismissedHash.clear();
    load(r->root);
    if (r->status == "idle" || r->status == "done")
        start(*r, r->pane, r->changeSeq > 0 && !elsewhere(r->root) ? Trigger::Turn : Trigger::Manual);
    bump();
}

void VerifyModel::deny(const QString& root, const QString& hash) {
    Root* r = answering(root, hash);
    if (!r) return;
    r->onceHash.clear();
    QString error;
    if (!m_trust->deny(r->repository, hash, &error)) {
        r->dismissedHash = hash;
        r->note = tr("Couldn't save “Don't run” (%1): nothing runs, but Cortland will ask again after the next turn.")
                      .arg(error);
        emit trustSaveFailed(r->root, r->note);
    } else {
        emit trustAnswered();
    }
    load(r->root);
    failWaiters(*r);
    bump();
}

void VerifyModel::dismiss(const QString& rootIn) {
    Root* r = m_roots.value(QDir::cleanPath(rootIn));
    if (!r) return;
    m_askQueue.removeAll(r->root);
    r->promptNote.clear();
    if (r->status == "untrusted") r->dismissedHash = r->fileHash;
    bump();
}

void VerifyModel::review(const QString& rootIn, bool answerOnly) {
    if (rootIn.isEmpty()) return;
    const QString root = QDir::cleanPath(rootIn);
    if (Root* existing = m_roots.value(root); existing && existing->run) return;
    Root& r = load(root);
    if (r.status == "untrusted" || r.status == "declined") ask(r);
    else if (r.status == "checking") r.pendingReview = true;
    else if (answerOnly) emit trustAnswered();  // it has its answer
    r.answerOnly = answerOnly;
    bump();
}

void VerifyModel::clearNote(const QString& rootIn) {
    Root* r = m_roots.value(QDir::cleanPath(rootIn));
    if (!r || r->note.isEmpty()) return;
    r->note.clear();
    bump();
}

bool VerifyModel::start(Root& r, const QString& paneId, Trigger trigger, QString* error, const Narrowed* narrow) {
    auto unavailable = [&](const QString& why) {
        r.status = "unavailable";
        r.reason = why;
        if (error) *error = why;
        return false;
    };
    if (r.settings.commands.isEmpty()) return false;

    Launch launch;
    QString why;
    if (!launchFor(paneId, r.root, &launch, &why)) return unavailable(why);
    auto run = std::make_unique<Run>();
    run->commands = r.settings.commands;
    if (narrow) {
        run->commands = {narrow->rule.command()};
        run->narrow = *narrow;
        run->narrowRules = r.settings.narrow;
        run->evidence.narrow = toVariant(*narrow);
    }
    run->seq = r.changeSeq;
    run->launch = launch;
    run->env = commandEnvironment();
    run->evidence.config = configFingerprint(run->commands, r.settings.timeoutSeconds, r.settings.lockWaitSeconds);
    run->evidence.environment = environmentFingerprint(run->env, &run->evidence.environmentKeys);
    run->evidence.startedMs = QDateTime::currentMSecsSinceEpoch();

    r.reason.clear();
    r.reused = false;
    r.trigger = trigger;
    r.pane = paneId.isEmpty() ? r.pane : paneId;
    r.checksTimeout = r.settings.timeoutSeconds;
    r.checks.clear();
    for (const Command& c : run->commands) r.checks << CheckResult{c.name, c.command, State::Queued, -1, 0, {}};
    run->id = ++m_nextRunId;
    // Run checks always runs: the person asked. A sandboxed agent's checkout
    // isn't fingerprinted: git out here would read a config it can write.
    run->reuse = trigger != Trigger::Manual;
    run->canFingerprint = bool(m_env.fingerprint) && run->launch.sandboxArgs.isEmpty();
    const quint64 id = run->id;
    r.run = std::move(run);
    r.evidence = r.run->evidence;
    r.status = "running";
    beginRun(r.root, id);
    return true;
}

QString VerifyModel::lockNote() {
    return tr("Other checks are running in this checkout. These start when they finish.");
}

QString VerifyModel::runLockPath(const QString& root) const {
    const QString canonical = QFileInfo(root).canonicalFilePath();
    const QByteArray key = QCryptographicHash::hash((canonical.isEmpty() ? root : canonical).toUtf8(), QCryptographicHash::Sha256);
    // Beside the saved answers, where no sandboxed agent can hold it.
    return QFileInfo(m_trust->path()).dir().filePath(QStringLiteral("check-locks/") + QString::fromLatin1(key.toHex().left(32)));
}

void VerifyModel::beginRun(const QString& root, quint64 id) {
    Root* found = m_roots.value(root);
    if (!found || !found->run || found->run->id != id) return;  // stopped, or another run since
    Root& r = *found;
    Run* run = r.run.get();
    const bool waited = run->locked;
    run->locked = !run->lock.take(runLockPath(root));
    if (run->locked) {
        if (!waited) {
            r.note = lockNote();
            bump();
        }
        QTimer::singleShot(kRunLockPollMs, this, [this, root, id] { beginRun(root, id); });
        return;
    }
    if (waited) {
        if (r.note == lockNote()) r.note.clear();
        bump();
    }
    run->fingerprinting = run->canFingerprint;
    if (!run->fingerprinting) {
        QTimer::singleShot(0, this, [this, root] { startNext(root); });
        return;
    }
    auto* watcher = new QFutureWatcher<Identity>(this);
    connect(watcher, &QFutureWatcher<Identity>::finished, this, [this, watcher, root, id] {
        watcher->deleteLater();
        const Identity got = watcher->result();
        fingerprinted(root, id, got.tree, got.revision);
    });
    watcher->setFuture(QtConcurrent::run([fingerprint = m_env.fingerprint, root] {
        return Identity{fingerprint(root), headRevision(root), {}};
    }));
}

void VerifyModel::fingerprinted(const QString& root, quint64 runId, const QString& tree, const QString& revision) {
    Root* r = m_roots.value(root);
    if (!r || !r->run || r->run->id != runId) return;  // stopped, or another run since
    Run* run = r->run.get();
    run->fingerprinting = false;
    run->tree = tree;
    run->evidence.tree = tree;
    run->evidence.revision = revision;
    r->evidence = run->evidence;
    if (run->reuse && !tree.isEmpty() && r->lastPass && r->lastPass->tree == tree &&
        r->lastPass->commands == run->commands && r->lastPass->evidence.config == run->evidence.config &&
        r->lastPass->evidence.environment == run->evidence.environment &&
        r->lastPass->evidence.revision == run->evidence.revision) {
        // Nothing changed since they passed: that run is the answer.
        r->checks = r->lastPass->checks;
        r->checksTimeout = r->lastPass->timeoutSeconds;
        r->evidence = r->lastPass->evidence;
        r->evidence.narrow = run->evidence.narrow;
        r->reused = true;
        complete(*r);
        return;
    }
    startNext(root);
}

void VerifyModel::finishRun(Root& r) {
    Run* run = r.run.get();
    const bool identify = run->canFingerprint && !run->tree.isEmpty();
    if (!identify && !run->narrow) {
        complete(r);
        return;
    }
    // What the results are for: the tree and commit as they are now, which
    // must be what they were when the run started.
    run->closing = true;
    const quint64 id = run->id;
    const QString root = r.root;
    auto* watcher = new QFutureWatcher<Identity>(this);
    connect(watcher, &QFutureWatcher<Identity>::finished, this, [this, watcher, root, id, identify] {
        watcher->deleteLater();
        const Identity got = watcher->result();
        Root* r = m_roots.value(root);
        if (!r || !r->run || r->run->id != id) return;  // stopped, or another run since
        Evidence& e = r->run->evidence;
        if (identify) {
            e.treeAfter = got.tree;
            e.revisionAfter = got.revision;
            e.inputsChanged = got.tree != e.tree || got.revision != e.revision;
        }
        // Its one check says nothing about a change it no longer covers.
        if (const auto& n = r->run->narrow; n && (!got.narrow.ok || got.narrow.head != n->head || got.narrow.rule != n->rule))
            e.inputsChanged = true;
        complete(*r);
    });
    watcher->setFuture(QtConcurrent::run([fingerprint = identify ? m_env.fingerprint : nullptr, root, narrow = run->narrow,
                                          rules = run->narrowRules, fileRoot = r.fileRoot] {
        Identity now;
        if (fingerprint) now = {fingerprint(root), headRevision(root), {}};
        if (narrow) now.narrow = narrowFor(root, narrow->base, rules, fileRoot);
        return now;
    }));
}

void VerifyModel::cancel(Root& r) {
    if (!r.run) return;
    r.run.reset();
    if (r.note == lockNote()) r.note.clear();
    startAfterNarrow(r);
    checksEnded(r.root);
    for (CheckResult& c : r.checks) {
        if (c.state == State::Queued || c.state == State::Running) {
            c.state = State::Cancelled;
            c.waiting = false;
        }
        if (c.replayState == State::Running) c.replayState = State::Cancelled;
    }
    r.status = r.checks.isEmpty() ? "idle" : "done";
}

void VerifyModel::startNext(const QString& root) {
    Root* r = m_roots.value(root);
    if (!r || !r->run) return;
    Run* run = r->run.get();
    if (run->job || run->locked || run->fingerprinting || run->closing) return;  // already started (a duplicate singleShot), or not yet
    // A proof run is going here: they'd share the build output. It starts
    // these when it ends (proofRunEnded).
    if (run->index < 0 && proofRunGoing(root)) return;
    if (run->index < 0) {
        // Commands run from here: what passed before may not hold any more,
        // and verify without --wait has its answer.
        r->lastPass.reset();
        const auto waiters = std::exchange(r->startWaiters, {});
        for (const auto& w : waiters)
            w({{QStringLiteral("ok"), true}, {QStringLiteral("root"), root}, {QStringLiteral("status"), "running"}});
        if (r->run.get() != run) return;  // a waiter started something else
    }
    const int index = run->index + 1;
    if (index >= run->commands.size()) {
        finishRun(*r);
        return;
    }
    run->index = index;
    r->checks[index].state = State::Running;

    run->job = std::make_unique<Job>();
    run->job->done = [this, root, run, index](State s, int exitCode) {
        Root* r = m_roots.value(root);
        if (!r || r->run.get() != run) return;
        finishCommand(root, index, s, exitCode);
    };
    run->job->waitChanged = [this, root, run, index] {
        Root* r = m_roots.value(root);
        if (!r || r->run.get() != run || !run->job) return;
        CheckResult& c = r->checks[index];
        c.waiting = run->job->waiting();
        c.lockName = run->job->lockName();
        c.lockWaitMs = run->job->waitedMs();
        bump();
    };
    run->job->start(run->launch, root, run->commands[index].command, run->env, r->settings.timeoutSeconds,
                    r->settings.lockWaitSeconds);
    bump();
}

bool VerifyModel::startReplay(Root& r, int index, const QString& test) {
    Run* run = r.run.get();
    const Command& command = run->commands[index];
    // Never a name from the output in a command line: only in the variable,
    // and only a plain identifier.
    if (!safeTestId(test) || command.replay.isEmpty()) return false;
    CheckResult& c = r.checks[index];
    c.replayTest = test;
    c.replayState = State::Running;
    QProcessEnvironment env = run->env;
    env.insert(QString::fromLatin1(kReplayTestVariable), test);
    const QString root = r.root;
    run->replaying = true;
    run->job = std::make_unique<Job>();
    run->job->done = [this, root, run, index](State s, int exitCode) {
        Root* r = m_roots.value(root);
        if (!r || r->run.get() != run) return;
        CheckResult& c = r->checks[index];
        c.replayState = s;
        c.replayExitCode = exitCode;
        if (run->job) {
            c.replayDurationMs = run->job->clock.elapsed();
            c.replayTail = redact(tidyOutput(run->job->tail, kTailLines), run->env);
            run->job->stop();
            run->job.release()->deleteLater();
        }
        run->replaying = false;
        bump();
        QTimer::singleShot(0, this, [this, root] { startNext(root); });
    };
    run->job->start(run->launch, root, command.replay, env, r.settings.timeoutSeconds, r.settings.lockWaitSeconds);
    bump();
    return true;
}

QProcessEnvironment VerifyModel::commandEnvironment() const {
    QProcessEnvironment env;
    const QStringList given = m_env.commandEnvironment ? m_env.commandEnvironment() : QStringList{};
    for (const QString& entry : given)
        if (const qsizetype at = entry.indexOf('='); at > 0) env.insert(entry.left(at), entry.mid(at + 1));
    if (given.isEmpty()) env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("NO_COLOR"), QStringLiteral("1"));
    env.insert(QStringLiteral("CORTLAND_VERIFY"), QStringLiteral("1"));
    return env;
}

bool VerifyModel::launchFor(const QString& paneId, const QString& rootIn, Launch* out, QString* error,
                            const std::optional<PaneInfo>& sender) const {
    const QString root = QDir::cleanPath(rootIn);
    // Code a sandboxed agent wrote runs in its sandbox: the turn's pane when
    // it is sandboxed, else any sandboxed pane in this checkout.
    std::optional<PaneInfo> sandbox;
    if (sender && sender->sandboxed) sandbox = sender;
    const QList<PaneInfo> panes = m_env.panes ? m_env.panes() : QList<PaneInfo>{};
    if (!sender)
        for (const PaneInfo& p : panes)
            if (p.id == paneId && p.sandboxed) sandbox = p;
    if (!sandbox)
        for (const PaneInfo& p : panes)
            if (p.sandboxed && (QDir::cleanPath(p.root) == root || QDir::cleanPath(p.sandboxRoot) == root)) {
                sandbox = p;
                break;
            }
    *out = Launch{QStringLiteral("sh"), {}, {}};
    if (!sandbox) return true;
    const QString bwrap = m_env.bwrapPath ? m_env.bwrapPath() : QString();
    if (bwrap.isEmpty()) {
        if (error) *error = tr("Checks don't run for a sandboxed agent without bubblewrap installed.");
        return false;
    }
    QString why;
    if (sandboxedArgs(sandbox->sandboxArgs, sandbox->sandboxRoot, root, QStringLiteral("true"), &why).isEmpty()) {
        if (error) *error = tr("Checks don't run here: a sandboxed agent works in this repository, and %1.").arg(why);
        return false;
    }
    *out = Launch{bwrap, sandbox->sandboxArgs, sandbox->sandboxRoot};
    return true;
}

void VerifyModel::finishCommand(const QString& root, int index, State state, int exitCode) {
    Root* r = m_roots.value(root);
    if (!r || !r->run) return;
    Run* run = r->run.get();
    CheckResult& c = r->checks[index];
    c.state = state;
    c.exitCode = exitCode;
    c.waiting = false;
    if (run->job) {
        c.durationMs = run->job->clock.elapsed();
        c.lockWaitMs = run->job->waitedMs();
        c.lockName = run->job->lockName();
        c.outputTail = redact(tidyOutput(run->job->tail, kTailLines), run->env);
        c.unchanged = state == State::Passed && saysUnchanged(c.outputTail);
        // The failing tests, from all the output kept (its start and its end).
        if (state == State::Failed && !run->commands[index].tests.isEmpty())
            c.tests = failingTests(stripAnsi(QString::fromUtf8(run->job->head + run->job->tail)),
                                   run->commands[index].tests);
        // Let it go once its signal is over.
        run->job->stop();
        run->job.release()->deleteLater();
    }
    c.reason = endReason(c, r->settings.timeoutSeconds, r->settings.lockWaitSeconds);
    // A failure with one test named may be an intermittent one: that test
    // runs once more, alone, before the next command. Otherwise, why not.
    if (state != State::Passed) {
        c.replayNote = replayUnavailable(run->commands[index], c);
        if (c.replayNote.isEmpty() && startReplay(*r, index, c.tests.constFirst())) return;
    }
    bump();
    QTimer::singleShot(0, this, [this, root] { startNext(root); });
}

// --- a queue item's checks on its pinned base ---------------------------------------

namespace {
// No changes in `dir`, untracked files included (files git ignores, such as
// build output, don't count). False when git can't say. fsmonitor and optional
// index locks are off, and nested repositories are not recursed into: no hook
// or clean filter in a checkout runs from here.
bool cleanCheckout(const QString& dir) {
    const QStringList status{QStringLiteral("status"), QStringLiteral("--porcelain"), QStringLiteral("--untracked-files=normal"),
                             QStringLiteral("--ignore-submodules=dirty")};
    const gitguard::Guard guard = gitguard::forCommand(dir, status);
    if (!guard.refusal.isEmpty()) return false;
    QProcess p;
    p.setWorkingDirectory(dir);
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("GIT_TERMINAL_PROMPT"), QStringLiteral("0"));
    env.insert(QStringLiteral("GIT_OPTIONAL_LOCKS"), QStringLiteral("0"));
    gitguard::readRealCommits(env);
    p.setProcessEnvironment(env);
    p.start(QStringLiteral("git"), QStringList{QStringLiteral("-c"), QStringLiteral("core.fsmonitor=false")} + guard.args + status);
    if (!p.waitForFinished(60000) || p.exitStatus() != QProcess::NormalExit || p.exitCode() != 0) return false;
    return p.readAllStandardOutput().trimmed().isEmpty();
}
struct BaseIdentity {
    QString revision;
    bool clean = false;
};
}  // namespace

struct VerifyModel::BaselineRun {
    quint64 id = 0;
    QString dir;
    QString pane;  // empty: runCandidate's
    Launch launch;
    QList<Command> commands;
    int timeoutSeconds = kDefaultTimeoutSeconds;
    int lockWaitSeconds = kDefaultLockWaitSeconds;
    QProcessEnvironment env;
    QList<CheckResult> checks;
    Evidence evidence;
    bool clean = false;
    bool sandboxed = false;
    int index = -1;
    bool closing = false;
    std::unique_ptr<Job> job;
    BaselineDone done;
    BaselineStep step;  // runCandidate's alone
    BaselineOutput output;  // likewise
    StepOutput printed;     // the running command's, when `output` hears it
};

bool VerifyModel::runningBaseline(const QString& dir) const { return m_baselines.contains(QDir::cleanPath(dir)); }

void VerifyModel::runBaseline(const QString& paneId, const QString& dirIn, int through, BaselineDone done,
                              const QString& narrow) {
    const QString dir = QDir::cleanPath(dirIn);
    auto fail = [&](const QString& why) {
        QTimer::singleShot(0, this, [done, why] {
            done({{QStringLiteral("ok"), false}, {QStringLiteral("error"), why}});
        });
    };
    stopBaseline(dir, tr("a newer run of the base's checks replaced it"));
    if (m_env.isRemote && m_env.isRemote()) return fail(tr("checks don't run in a remote window"));
    const std::optional<PaneInfo> info = paneInfo(paneId);
    if (!info) return fail(tr("the worker's pane is gone"));
    if (info->root.isEmpty()) return fail(tr("the worker's pane isn't in a git repository"));
    if (dir.isEmpty() || !QFileInfo(dir).isDir() || !QFileInfo(dir + QStringLiteral("/.git")).isFile())
        return fail(tr("the base's checkout %1 isn't a worktree").arg(dir));
    // Only the checks this checkout may run, as they'd run for it now.
    Root& r = load(info->root);
    if (r.status == "checking")
        return fail(tr("whether its .cortland/verify.toml may run is still being looked up"));
    if (r.status == "untrusted")
        return fail(tr("its .cortland/verify.toml came from the repository's remote and hasn't been allowed"));
    if (r.status == "declined") return fail(tr("its .cortland/verify.toml is declined (Don't run)"));
    if (r.status == "error") return fail(r.reason);
    QList<Command> commands = r.settings.commands;
    if (!narrow.isEmpty()) {
        commands.clear();
        for (const NarrowRule& n : std::as_const(r.settings.narrow))
            if (n.check == narrow && commands.isEmpty()) commands << n.command();
    }
    if (commands.isEmpty()) return fail(tr("there are no checks to run"));
    Launch launch;
    QString why;
    if (!launchFor(paneId, info->root, &launch, &why)) return fail(why);
    const bool sandboxed = !launch.sandboxArgs.isEmpty();
    if (sandboxed) {
        // The worker's sandbox, with the base's checkout bound in, writable,
        // and the file that says where its git data is read-only, so nothing
        // in it can point git out here at a config it wrote.
        QStringList args = launch.sandboxArgs;
        const qsizetype end = args.indexOf(QStringLiteral("--"));
        if (end < 0) return fail(tr("its sandbox arguments are unreadable"));
        const QString dotGit = dir + QStringLiteral("/.git");
        const QStringList binds{QStringLiteral("--bind"), dir, dir, QStringLiteral("--ro-bind"), dotGit, dotGit};
        for (qsizetype i = 0; i < binds.size(); ++i) args.insert(end + i, binds[i]);
        launch.sandboxArgs = args;
        launch.sandboxRoot = dir;
        gitguard::recordSandbox(dir);
    }
    beginBaseline(paneId, r, commands, dir, launch, through, std::move(done));
}

void VerifyModel::runCandidate(const QString& dirIn, const QStringList& sandboxArgs, BaselineDone done, BaselineStep step,
                               BaselineOutput output) {
    const QString dir = QDir::cleanPath(dirIn);
    stopBaseline(dir, tr("a newer run of the same checks replaced it"));
    m_candidates.insert(dir, {++m_nextRunId, sandboxArgs, std::move(done), std::move(step), std::move(output)});
    pollCandidate(dir, m_nextRunId, m_checkWaitMs);
}

void VerifyModel::pollCandidate(const QString& dir, quint64 id, int msLeft) {
    const auto it = m_candidates.constFind(dir);
    if (it == m_candidates.cend() || it->id != id) return;  // stopped
    auto fail = [&](const QString& why) {
        QTimer::singleShot(0, this, [this, dir, id, why] {
            if (m_candidates.value(dir).id == id) stopBaseline(dir, why);
        });
    };
    if (m_env.isRemote && m_env.isRemote()) return fail(tr("checks don't run in a remote window"));
    if (!QFileInfo(dir).isDir() || !QFileInfo(dir + QStringLiteral("/.git")).isFile())
        return fail(tr("the checkout %1 isn't a worktree").arg(dir));
    // What this checkout may run, by the same question as any other's.
    Root& r = load(dir);
    if (r.status == "checking") {
        if (msLeft <= 0) return fail(checkTimedOutText());
        const int step = std::min(200, msLeft);
        QTimer::singleShot(step, this, [this, dir, id, msLeft, step] { pollCandidate(dir, id, msLeft - step); });
        return;
    }
    if (r.status == "untrusted")
        return fail(tr("its .cortland/verify.toml came from the repository's remote and hasn't been allowed"));
    if (r.status == "declined") return fail(tr("its .cortland/verify.toml is declined (Don't run)"));
    if (r.status == "error") return fail(r.reason);
    if (r.settings.commands.isEmpty()) return fail(tr("there are no checks to run"));
    Launch launch{QStringLiteral("sh"), {}, {}};
    if (!it->sandboxArgs.isEmpty()) {
        const QString bwrap = m_env.bwrapPath ? m_env.bwrapPath() : QString();
        if (bwrap.isEmpty()) return fail(tr("Checks don't run for a sandboxed agent's work without bubblewrap installed."));
        QString why;
        if (sandboxedArgs(it->sandboxArgs, dir, dir, QStringLiteral("true"), &why).isEmpty())
            return fail(tr("they can't run in a sandbox here: %1").arg(why));
        launch = Launch{bwrap, it->sandboxArgs, dir};
    }
    const Candidate c = m_candidates.take(dir);
    beginBaseline({}, r, r.settings.commands, dir, launch, int(r.settings.commands.size()), [this, dir, done = c.done](const QVariantMap& result) {
        forgetRoot(dir);
        done(result);
    }, c.step, c.output);
}

QString VerifyModel::candidateLine(const QString& dir) const {
    const auto it = m_baselines.constFind(QDir::cleanPath(dir));
    if (it == m_baselines.cend() || !(*it)->output) return {};
    return redact((*it)->printed.lastLine(), (*it)->env);
}

QString VerifyModel::candidateOutput(const QString& dir, bool* cut) const {
    const auto it = m_baselines.constFind(QDir::cleanPath(dir));
    if (cut) *cut = it != m_baselines.cend() && (*it)->printed.dropped() > 0;
    if (it == m_baselines.cend() || !(*it)->output) return {};
    return redact((*it)->printed.text(), (*it)->env);
}

void VerifyModel::forgetRoot(const QString& dir) {
    m_askQueue.removeAll(dir);
    delete m_roots.take(dir);
}

void VerifyModel::beginBaseline(const QString& paneId, const Root& r, const QList<Command>& commands,
                                const QString& dir, const Launch& launch, int through,
                                BaselineDone done, BaselineStep step, BaselineOutput output) {
    auto run = std::make_shared<BaselineRun>();
    run->id = ++m_nextRunId;
    run->dir = dir;
    run->pane = paneId;
    run->launch = launch;
    run->sandboxed = !launch.sandboxArgs.isEmpty();
    run->commands = commands.mid(0, std::clamp<int>(through, 1, int(commands.size())));
    run->timeoutSeconds = r.settings.timeoutSeconds;
    run->lockWaitSeconds = r.settings.lockWaitSeconds;
    run->env = commandEnvironment();
    // The fingerprint of every command the checkout runs, as its own run's
    // evidence has it: what the item's result is compared with.
    run->evidence.config = configFingerprint(commands, r.settings.timeoutSeconds, r.settings.lockWaitSeconds);
    run->evidence.environment = environmentFingerprint(run->env, &run->evidence.environmentKeys);
    run->evidence.startedMs = QDateTime::currentMSecsSinceEpoch();
    for (const Command& c : std::as_const(run->commands)) run->checks << CheckResult{c.name, c.command, State::Queued, -1, 0, {}};
    run->done = std::move(done);
    run->step = std::move(step);
    run->output = std::move(output);
    m_baselines.insert(dir, run);
    const quint64 id = run->id;
    auto* watcher = new QFutureWatcher<BaseIdentity>(this);
    connect(watcher, &QFutureWatcher<BaseIdentity>::finished, this, [this, watcher, dir, id] {
        watcher->deleteLater();
        const auto it = m_baselines.constFind(dir);
        if (it == m_baselines.cend() || (*it)->id != id) return;
        const BaseIdentity got = watcher->result();
        (*it)->evidence.revision = got.revision;
        (*it)->clean = got.clean;
        startBaselineCommand(dir);
    });
    watcher->setFuture(QtConcurrent::run([dir] { return BaseIdentity{headRevision(dir), cleanCheckout(dir)}; }));
    bump();
}

void VerifyModel::startBaselineCommand(const QString& dir) {
    const auto found = m_baselines.constFind(dir);
    if (found == m_baselines.cend()) return;
    std::shared_ptr<BaselineRun> run = *found;
    if (run->job || run->closing) return;
    const int index = run->index + 1;
    if (index >= run->commands.size()) {
        // Every command ran: the checkout is looked at again.
        run->closing = true;
        const quint64 id = run->id;
        auto* watcher = new QFutureWatcher<BaseIdentity>(this);
        connect(watcher, &QFutureWatcher<BaseIdentity>::finished, this, [this, watcher, dir, id] {
            watcher->deleteLater();
            const auto it = m_baselines.constFind(dir);
            if (it == m_baselines.cend() || (*it)->id != id) return;
            BaselineRun& b = **it;
            const BaseIdentity got = watcher->result();
            b.evidence.revisionAfter = got.revision;
            b.evidence.inputsChanged = got.revision != b.evidence.revision || got.clean != b.clean;
            int passed = 0, failed = 0;
            QVariantList checks;
            for (const CheckResult& c : std::as_const(b.checks)) {
                if (c.state == State::Passed) ++passed;
                else if (failedState(c.state)) ++failed;
                checks << toVariant(c);
            }
            QVariantMap evidence = toVariant(b.evidence);
            evidence.insert(QStringLiteral("clean"), b.clean);
            evidence.insert(QStringLiteral("cleanAfter"), got.clean);
            evidence.insert(QStringLiteral("sandboxed"), b.sandboxed);
            endBaseline(dir, {{QStringLiteral("ok"), true},
                              {QStringLiteral("status"), QStringLiteral("done")},
                              {QStringLiteral("passed"), passed},
                              {QStringLiteral("failed"), failed},
                              {QStringLiteral("checks"), checks},
                              {QStringLiteral("evidence"), evidence}});
        });
        watcher->setFuture(QtConcurrent::run([dir] { return BaseIdentity{headRevision(dir), cleanCheckout(dir)}; }));
        return;
    }
    run->index = index;
    run->checks[index].state = State::Running;
    run->job = std::make_unique<Job>();
    const quint64 id = run->id;
    run->job->done = [this, dir, id, index](State state, int exitCode) {
        const auto it = m_baselines.constFind(dir);
        if (it == m_baselines.cend() || (*it)->id != id) return;
        BaselineRun& b = **it;
        CheckResult& c = b.checks[index];
        c.state = state;
        c.exitCode = exitCode;
        if (b.job) {
            c.durationMs = b.job->clock.elapsed();
            c.lockWaitMs = b.job->waitedMs();
            c.lockName = b.job->lockName();
            c.outputTail = redact(tidyOutput(b.job->tail, kTailLines), b.env);
            if (state == State::Failed && !b.commands[index].tests.isEmpty())
                c.tests = failingTests(stripAnsi(QString::fromUtf8(b.job->head + b.job->tail)), b.commands[index].tests);
            b.job->stop();
            b.job.release()->deleteLater();
        }
        c.reason = endReason(c, b.timeoutSeconds, b.lockWaitSeconds);
        QTimer::singleShot(0, this, [this, dir] { startBaselineCommand(dir); });
    };
    run->printed.clear();
    if (run->output)
        run->job->printed = [this, dir, id](const QByteArray& more) {
            const auto it = m_baselines.constFind(dir);
            if (it == m_baselines.cend() || (*it)->id != id) return;
            (*it)->printed.append(more);
            if ((*it)->output) (*it)->output();
        };
    run->job->start(run->launch, dir, run->commands[index].command, run->env, run->timeoutSeconds, run->lockWaitSeconds);
    if (run->step) run->step(run->commands[index].name, index + 1, int(run->commands.size()));
}

void VerifyModel::endBaseline(const QString& dir, const QVariantMap& result) {
    const std::shared_ptr<BaselineRun> run = m_baselines.take(dir);
    if (!run) return;
    if (run->job) run->job->stop();
    if (run->done) run->done(result);
    bump();
}

void VerifyModel::stopBaselines(const QString& why) {
    for (const QString& dir : m_candidates.keys()) stopBaseline(dir, why);
    for (const QString& dir : m_baselines.keys()) stopBaseline(dir, why);
}

bool VerifyModel::stopBaseline(const QString& dirIn, const QString& why) {
    const QString dir = QDir::cleanPath(dirIn);
    if (m_candidates.contains(dir)) {
        // Not started: whether its verify.toml may run was still looked up.
        const BaselineDone done = m_candidates.take(dir).done;
        forgetRoot(dir);
        done({{QStringLiteral("ok"), false}, {QStringLiteral("error"), why}});
        return true;
    }
    if (!m_baselines.contains(dir)) return false;
    endBaseline(dir, {{QStringLiteral("ok"), false}, {QStringLiteral("error"), why}});
    return true;
}

// --- a proof's commands -------------------------------------------------------------

void VerifyModel::runProofCommands(const QString& paneId, const QString& root, const QStringList& commands,
                                   int timeoutSeconds, ProofDone done, ProofWaiting waiting,
                                   const std::optional<PaneInfo>& sender, const QStringList& files) {
    // A newer proof from the pane replaces what its last one ran.
    if (const std::shared_ptr<ProofRun> old = m_proofRuns.take(paneId)) proofRunEnded(old->root);
    auto unable = [&](const QString& why) {
        QList<proof::Ran> out;
        for (qsizetype i = 0; i < commands.size(); ++i) out << proof::Ran{.state = QStringLiteral("error"), .note = why};
        // Never from within the call: the caller stores the proof first.
        if (done) QTimer::singleShot(0, this, [done, out] { done(out); });
    };
    if (commands.isEmpty()) return unable({});
    if (m_env.isRemote && m_env.isRemote())
        return unable(tr("this window works on a remote host, and its files aren't here"));
    if (root.isEmpty() || !QFileInfo(root).isDir()) return unable(tr("the agent's checkout isn't here"));
    Launch launch;
    QString why;
    if (!launchFor(paneId, root, &launch, &why, sender)) return unable(why);
    auto run = std::make_shared<ProofRun>();
    run->root = QDir::cleanPath(root);
    run->launch = launch;
    run->commands = commands;
    run->files = files;
    run->timeoutSeconds = std::max(1, timeoutSeconds);
    run->done = std::move(done);
    run->waiting = std::move(waiting);
    m_proofRuns.insert(paneId, run);
    if (checksRunning(run->root)) {
        // checksEnded starts it.
        run->held = true;
        if (run->waiting) QTimer::singleShot(0, this, [cb = run->waiting] { cb(true); });
        return;
    }
    startProofCommand(paneId);
}

void VerifyModel::dropProof(const QString& paneId) {
    if (const std::shared_ptr<ProofRun> old = m_proofRuns.take(paneId)) proofRunEnded(old->root);
    dropWait(QStringLiteral("shots:") + paneId);
    m_shotRuns.removeIf([&](const std::shared_ptr<ShotRun>& r) { return r->paneId == paneId; });
    startShots();
}

bool VerifyModel::proofWaiting(const QString& paneId) const {
    const std::shared_ptr<ProofRun> run = m_proofRuns.value(paneId);
    return run && (run->held || run->locked);
}

bool VerifyModel::checksRunning(const QString& root) const {
    const Root* r = m_roots.value(root);
    return r && r->run;
}

bool VerifyModel::proofRunGoing(const QString& root) const {
    for (const std::shared_ptr<ProofRun>& run : m_proofRuns)
        if (run->root == root && !run->held && !run->locked) return true;
    return false;
}

void VerifyModel::checksEnded(const QString& root) {
    QTimer::singleShot(0, this, [this, root] {
        if (checksRunning(root)) return;  // another run started meanwhile
        QStringList panes;
        for (auto it = m_proofRuns.cbegin(); it != m_proofRuns.cend(); ++it)
            if (it.value()->root == root && it.value()->held) panes << it.key();
        for (const QString& paneId : std::as_const(panes)) {
            const std::shared_ptr<ProofRun> run = m_proofRuns.value(paneId);
            if (!run || !run->held) continue;
            run->held = false;
            if (run->waiting) run->waiting(false);
            startProofCommand(paneId);
        }
    });
}

void VerifyModel::proofRunEnded(const QString& root) {
    QTimer::singleShot(0, this, [this, root] {
        if (!proofRunGoing(root)) startNext(root);
    });
}

void VerifyModel::startProofCommand(const QString& paneId) {
    const std::shared_ptr<ProofRun> run = m_proofRuns.value(paneId);
    if (!run || run->job || run->held) return;
    const int index = int(run->results.size());
    if (index >= run->commands.size()) {
        m_proofRuns.remove(paneId);
        proofRunEnded(run->root);
        if (run->done) run->done(run->results);
        return;
    }
    if (index == 0) {
        const bool waited = run->locked;
        run->locked = !run->lock.take(runLockPath(run->root), true);
        if (run->locked) {
            // Not from within runProofCommands: its caller stores the proof first.
            if (!waited && run->waiting) QTimer::singleShot(0, this, [cb = run->waiting] { cb(true); });
            QTimer::singleShot(kRunLockPollMs, this, [this, paneId, again = std::weak_ptr<ProofRun>(run)] {
                if (const auto run = again.lock(); run && m_proofRuns.value(paneId) == run) startProofCommand(paneId);
            });
            return;
        }
        if (waited && run->waiting) run->waiting(false);
    }
    run->job = std::make_unique<Job>();
    run->job->headCap = proof::kMaxCommandOutput / 2;
    run->job->printed = [file = std::make_shared<OutputFile>(run->files.value(index))](const QByteArray& more) {
        file->write(more);
    };
    ProofRun* raw = run.get();
    run->job->done = [this, paneId, raw](State s, int exitCode) {
        const std::shared_ptr<ProofRun> run = m_proofRuns.value(paneId);
        if (run.get() != raw) return;
        Job* job = run->job.release();
        proof::Ran ran;
        ran.state = stateName(s);
        ran.exitCode = exitCode;
        ran.durationMs = job->clock.elapsed();
        ran.timeoutSeconds = run->timeoutSeconds;
        if (s == State::WaitTimedOut) {
            // Never got to run for the lock it waited on: not run, rather than failed.
            ran.state = QStringLiteral("error");
            ran.note = tr("gave up after waiting %1 s for %2")
                           .arg((job->waitedMs() + 500) / 1000)
                           .arg(job->lockName().isEmpty() ? tr("a lock") : job->lockName());
        }
        // Capped first, so tidying never reads more than the card keeps.
        ran.output = tidyOutput(proof::capOutput(job->head, job->tail, job->dropped).toUtf8(), 0);
        // Some of the middle is gone: an expected text missing from what's
        // kept may have been there (proof::assertions says "unknown").
        ran.cut = job->dropped > 0 || job->head.size() + job->tail.size() > proof::kMaxCommandOutput;
        // What the process printed, without the mark: expectations are
        // judged on it, never on Cortland's "[… cut …]".
        if (ran.cut)
            for (const QByteArray& piece : proof::keptOutput(job->head, job->tail, job->dropped))
                ran.kept << tidyOutput(piece, 0);
        job->deleteLater();
        run->results << ran;
        QTimer::singleShot(0, this, [this, paneId] { startProofCommand(paneId); });
    };
    QProcessEnvironment env = commandEnvironment();
    env.insert(QStringLiteral("CORTLAND_PROOF"), QStringLiteral("1"));
    run->job->start(run->launch, run->root, run->commands[index], env, run->timeoutSeconds);
}

void VerifyModel::endProofRun(const QString& paneId, const QString& why) {
    const std::shared_ptr<ProofRun> run = m_proofRuns.take(paneId);
    if (!run) return;
    run->job.reset();
    proofRunEnded(run->root);
    while (run->results.size() < run->commands.size())
        run->results << proof::Ran{.state = QStringLiteral("error"), .timeoutSeconds = run->timeoutSeconds, .note = why};
    if (run->done) run->done(run->results);
}

// --- a proof's screenshots ------------------------------------------------------------

QString VerifyModel::siteRefusal(const QString& rootIn, bool* checking, proof::Config* approved) {
    if (checking) *checking = false;
    if (approved) *approved = {};
    if (rootIn.isEmpty() || (m_env.isRemote && m_env.isRemote())) return {};
    // The file as it is now: load() keeps a running check's settings as they
    // started, and a pull meanwhile may have brought another serve.
    Root& r = load(rootIn);
    const QString fileRoot = repoFileRoot(r.root, r.repository);
    const RepoFile file = readRepoFile(fileRoot);
    if (!file.exists) return {};
    if (!file.error.isEmpty()) return tr(".cortland/verify.toml: %1").arg(file.error);
    if (file.proof.serve.isEmpty()) {
        if (approved) *approved = file.proof;
        return {};
    }
    const QString trust = trustFor(r, file, fileRoot);
    if (trust == QLatin1String("checking")) {
        if (checking) *checking = true;
        return {};
    }
    if (trust != QLatin1String("trusted")) return proof::siteNotAllowedText();
    if (approved) *approved = file.proof;
    return {};
}

QString VerifyModel::checkTimedOutText() {
    return tr("Cortland couldn't check this repository's settings in time");
}

void VerifyModel::whenChecked(const QString& key, const QString& root, std::function<void()> then,
                              std::function<void(const QString& why)> timedOut) {
    dropWait(key);
    const quint64 generation = ++m_nextWait;
    const qsizetype colon = key.indexOf(QLatin1Char(':'));
    CheckWait wait;
    wait.generation = generation;
    wait.pane = key.mid(colon + 1);
    wait.fail = std::move(timedOut);
    wait.then = std::move(then);
    m_checkWaits.insert(key, std::move(wait));
    pollChecked(key, generation, root, m_checkWaitMs);
}

void VerifyModel::pollChecked(const QString& key, quint64 generation, const QString& root, int msLeft) {
    const auto it = m_checkWaits.constFind(key);
    if (it == m_checkWaits.cend() || it->generation != generation) return;  // replaced or dropped
    bool checking = false;
    siteRefusal(root, &checking);
    if (!checking) {
        const CheckWait wait = m_checkWaits.take(key);
        if (wait.then) wait.then();
        return;
    }
    if (msLeft <= 0) {
        // The lookup goes on; a later proof or Try it waits for it again.
        const CheckWait wait = m_checkWaits.take(key);
        if (wait.fail) wait.fail(checkTimedOutText());
        return;
    }
    const int step = std::min(200, msLeft);
    QTimer::singleShot(step, this, [this, key, generation, root, msLeft, step] {
        pollChecked(key, generation, root, msLeft - step);
    });
}

void VerifyModel::dropWait(const QString& key, const QString& why) {
    const auto it = m_checkWaits.find(key);
    if (it == m_checkWaits.end()) return;
    const CheckWait wait = std::move(*it);
    m_checkWaits.erase(it);
    if (!why.isEmpty() && wait.fail) wait.fail(why);
}

void VerifyModel::dropWaits(const QString& pane, const QString& why) {
    QStringList keys;
    for (auto it = m_checkWaits.cbegin(); it != m_checkWaits.cend(); ++it)
        if (pane.isEmpty() || it->pane == pane) keys << it.key();
    for (const QString& key : std::as_const(keys)) dropWait(key, why);
}

bool VerifyModel::serveOptions(const QString& paneId, const QString& root, const proof::Config& config,
                               proofsite::ServeOptions* out, QString* error,
                               const std::optional<PaneInfo>& sender) const {
    auto fail = [error](const QString& why) {
        if (error) *error = why;
        return false;
    };
    if (config.serve.isEmpty())
        return fail(tr("no [proof] serve in .cortland/verify.toml, so Cortland can't start the site"));
    if (config.url.isEmpty())
        return fail(tr("no [proof] url in .cortland/verify.toml, so Cortland doesn't know where the site answers"));
    if (m_env.isRemote && m_env.isRemote())
        return fail(tr("this window works on a remote host, and its files aren't here"));
    if (root.isEmpty() || !QFileInfo(root).isDir()) return fail(tr("the agent's checkout isn't here"));
    // Its sandbox decides how the site runs: an agent still here, or one
    // whose sandbox was kept (`sender`).
    if (!sender && !paneInfo(paneId))
        return fail(tr("the agent's session has closed"));
    Launch launch;
    QString why;
    if (!launchFor(paneId, root, &launch, &why, sender)) return fail(why);
    if (Sandbox::listedHosts(launch.sandboxArgs))
        return fail(tr("the agent's sandbox reaches only the hosts in allow_hosts, on a network of its own, so a "
                       "browser out here couldn't reach its site"));
    if (launch.sandboxArgs.contains(QStringLiteral("--unshare-net")))
        return fail(tr("the agent's sandbox has no network, so a browser couldn't reach its site (allow_network)"));
    out->program = launch.program;
    out->args = launch.sandboxArgs.isEmpty()
                    ? QStringList{QStringLiteral("-c"), config.serve}
                    : sandboxedArgs(launch.sandboxArgs, launch.sandboxRoot, QDir::cleanPath(root), config.serve);
    out->workDir = QDir::cleanPath(root);
    out->env = commandEnvironment();
    out->env.insert(QStringLiteral("CORTLAND_PROOF"), QStringLiteral("1"));
    out->url = QUrl(config.url);
    out->readyTimeoutSeconds = config.serveTimeout;
    return true;
}

void VerifyModel::runProofShots(const QString& paneId, const QString& root, const QList<QList<proof::Step>>& parts,
                                const proof::Config& callerConfig, ProofDone done,
                                const std::optional<PaneInfo>& sender, const QString& log) {
    // A newer proof from the pane replaces what its last one was taking, or
    // waiting to take.
    const QString waitKey = QStringLiteral("shots:") + paneId;
    dropWait(waitKey);
    for (qsizetype i = m_shotRuns.size() - 1; i >= 0; --i)
        if (m_shotRuns[i]->paneId == paneId) m_shotRuns.removeAt(i);
    // Whichever way this goes, the queue moves on: the run just removed may
    // have been the one going.
    auto next = qScopeGuard([this] { startShots(); });
    auto unable = [this, n = parts.size()](const ProofDone& done, const QString& why) {
        QList<proof::Ran> out;
        for (qsizetype i = 0; i < n; ++i) {
            proof::Ran r;
            r.state = QStringLiteral("error");
            r.note = why;
            out << r;
        }
        if (done) QTimer::singleShot(0, this, [done, out] { done(out); });
    };
    if (parts.isEmpty()) return unable(done, {});
    // Only once its verify.toml may run: the checks' answer, for the file as
    // it is now. What starts is that file's serve.
    bool checking = false;
    proof::Config config;
    const QString refused = siteRefusal(root, &checking, &config);
    if (checking) {
        QPointer<VerifyModel> self(this);
        whenChecked(
            waitKey, root,
            [self, paneId, root, parts, callerConfig, done, sender, log] {
                if (self) self->runProofShots(paneId, root, parts, callerConfig, done, sender, log);
            },
            [unable, done](const QString& why) { unable(done, why); });
        return;
    }
    if (!refused.isEmpty()) return unable(done, refused);
    auto run = std::make_shared<ShotRun>();
    QString why;
    if (!serveOptions(paneId, root, config, &run->options.serve, &why, sender)) return unable(done, why);
    run->options.serve.log = log;
    run->paneId = paneId;
    run->options.browser = proofsite::findBrowser(run->options.serve.env);
    const QString shots = proof::shotsDirectory();
    proofsite::pruneShots(shots);
    QString name = paneId;
    name.replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9_.-]")), QStringLiteral("_"));
    run->options.outDir =
        QDir(shots).filePath(name.left(60) + QLatin1Char('-') + QString::number(QDateTime::currentMSecsSinceEpoch()));
    run->parts = parts;
    run->done = std::move(done);
    m_shotRuns << run;
}

void VerifyModel::startShots() {
    if (m_shotRuns.isEmpty() || m_shotRuns.first()->shoot) return;
    const std::shared_ptr<ShotRun> run = m_shotRuns.first();
    // Whatever a Cortland killed outright left behind goes first.
    proofsite::sweepOrphans(run->options.serve.registry);
    run->shoot = std::make_unique<proofsite::Shoot>();
    ShotRun* raw = run.get();
    connect(run->shoot.get(), &proofsite::Shoot::finished, this, [this, raw](const QList<proof::Ran>& results) {
        if (m_shotRuns.isEmpty() || m_shotRuns.first().get() != raw) return;
        const std::shared_ptr<ShotRun> run = m_shotRuns.takeFirst();
        run->shoot.release()->deleteLater();
        if (run->done) run->done(results);
        QTimer::singleShot(0, this, [this] { startShots(); });
    });
    run->shoot->start(run->options, run->parts);
}

void VerifyModel::endShots(const QString& paneId, const QString& why) {
    QList<std::shared_ptr<ShotRun>> ended;
    for (qsizetype i = m_shotRuns.size() - 1; i >= 0; --i)
        if (paneId.isEmpty() || m_shotRuns[i]->paneId == paneId) ended.prepend(m_shotRuns.takeAt(i));
    for (const std::shared_ptr<ShotRun>& run : ended) {
        run->shoot.reset();  // stops its server and browser now
        QList<proof::Ran> out;
        for (qsizetype i = 0; i < run->parts.size(); ++i) {
            proof::Ran r;
            r.state = QStringLiteral("error");
            r.note = why;
            out << r;
        }
        if (run->done) run->done(out);
    }
    if (!ended.isEmpty()) QTimer::singleShot(0, this, [this] { startShots(); });
}

bool VerifyModel::runningShots(const QString& paneId) const {
    if (m_checkWaits.contains(QStringLiteral("shots:") + paneId)) return true;
    return std::any_of(m_shotRuns.cbegin(), m_shotRuns.cend(),
                       [&](const std::shared_ptr<ShotRun>& r) { return r->paneId == paneId; });
}

void VerifyModel::startProofSite(const QString& paneId, const QString& root, const proof::Config& callerConfig,
                                 SiteDone done) {
    if (proofsite::Server* site = m_sites.value(paneId); site && site->isReady()) {
        const QString url = site->url().toString();
        QTimer::singleShot(0, this, [done, url] { done(true, url, {}); });
        return;
    }
    stopProofSite(paneId);
    // Only once its verify.toml may run, and that file's serve.
    bool checking = false;
    proof::Config config;
    QString why = siteRefusal(root, &checking, &config);
    if (checking) {
        QPointer<VerifyModel> self(this);
        whenChecked(
            QStringLiteral("site:") + paneId, root,
            [self, paneId, root, callerConfig, done] {
                if (self) self->startProofSite(paneId, root, callerConfig, done);
            },
            [this, done](const QString& why) { QTimer::singleShot(0, this, [done, why] { done(false, {}, why); }); });
        return;
    }
    proofsite::ServeOptions options;
    if (!why.isEmpty() || !serveOptions(paneId, root, config, &options, &why)) {
        QTimer::singleShot(0, this, [done, why] { done(false, {}, why); });
        return;
    }
    proofsite::sweepOrphans(options.registry);
    auto* site = new proofsite::Server(this);
    m_sites.insert(paneId, site);
    const QString url = options.url.toString();
    auto gone = [this, paneId, site] {
        if (m_sites.value(paneId) == site) m_sites.remove(paneId);
        site->deleteLater();
    };
    connect(site, &proofsite::Server::ready, this, [done, url] { done(true, url, {}); });
    connect(site, &proofsite::Server::failed, this, [done, gone](const QString& why) {
        gone();
        done(false, {}, why);
    });
    connect(site, &proofsite::Server::ended, this, gone);
    // It doesn't run for ever if nobody stops it.
    QTimer::singleShot(2 * 60 * 60 * 1000, site, [this, paneId, site] {
        if (m_sites.value(paneId) == site) stopProofSite(paneId);
    });
    site->start(options);
}

bool VerifyModel::stopProofSite(const QString& paneId) {
    dropWait(QStringLiteral("site:") + paneId);  // not started yet: it won't be
    const QPointer<proofsite::Server> site = m_sites.take(paneId);
    if (!site) return false;
    site->disconnect(this);
    site->stop();
    // Its group gets a moment to stop cleanly; deleting it kills what's left.
    QTimer::singleShot(2000, site, &QObject::deleteLater);
    return true;
}

bool VerifyModel::proofSiteRunning(const QString& paneId) const {
    const QPointer<proofsite::Server> site = m_sites.value(paneId);
    return site && !site.isNull();
}

void VerifyModel::complete(Root& r) {
    const int seq = r.run ? r.run->seq : r.changeSeq;
    const QString tree = r.run ? r.run->tree : QString();
    const QList<Command> commands = r.run ? r.run->commands : QList<Command>{};
    if (r.run && !r.reused) r.evidence = r.run->evidence;
    r.run.reset();
    startAfterNarrow(r);
    checksEnded(r.root);
    r.ranSeq = seq;
    r.finishedMs = QDateTime::currentMSecsSinceEpoch();
    r.status = "done";
    int failed = 0;
    for (const CheckResult& c : r.checks)
        if (failedState(c.state)) ++failed;
    // A pass is kept for the next run on the same files; a failure keeps
    // nothing, and nor does a run whose files changed under it.
    if (failed == 0 && !r.reused && !tree.isEmpty() && !r.evidence.inputsChanged)
        r.lastPass = Root::LastPass{tree, commands, r.checks, r.checksTimeout, r.evidence};
    if (failed == 0 && r.evidence.inputsChanged) r.note = staleNote();
    if (m_env.headless) {
        completeHeadless(r, failed > 0);
    } else {
        // A pass on files that changed under it is a pass for neither
        // version: not recorded for the pane.
        if (!r.pane.isEmpty() && (failed > 0 || !r.evidence.inputsChanged)) {
            if (r.trigger == Trigger::Turn) ++m_tries[r.pane];
            record(r, r.pane, failed > 0);
        }
        if (failed == 0) {
            if (!r.evidence.inputsChanged) r.note.clear();
        } else if (r.trigger == Trigger::Turn && !r.pane.isEmpty()) {
            autoSend(r);
        }
    }
    const QVariantMap state = stateOf(r);
    auto waiters = std::exchange(r.waiters, {});
    waiters += std::exchange(r.startWaiters, {});
    for (const auto& w : waiters) {
        QVariantMap m = state;
        m.insert(QStringLiteral("ok"), true);
        w(m);
    }
    bump();
    emit finished(r.root, state);
}

void VerifyModel::record(Root& r, const QString& pane, bool failed) {
    m_paneResults.insert(pane, {!failed, false, std::max(1, m_tries.value(pane)), r.root,
                                stateOf(r).value(QStringLiteral("trigger")).toString(), m_tries.value(pane)});
    if (failed) {
        m_failedPanes.insert(pane);
        return;
    }
    m_failedPanes.remove(pane);
    m_autoRounds.remove(pane);
    m_tries.remove(pane);
}

QString VerifyModel::staleNote() {
    return tr("The files changed while the checks ran, so their results are stale and don't count as a pass. Run "
              "them again.");
}

void VerifyModel::autoSend(Root& r) {
    Settings settings = r.settings;
    if (m_env.inTab && m_env.inTab(r.pane)) settings.autoSend = settings.paneAutoSend;
    if (!settings.autoSend) return;
    // The files changed while they ran: they're about neither version.
    if (r.evidence.inputsChanged) {
        r.note = tr("The files changed while the checks ran, so their results are stale; nothing was sent to the "
                    "agent. Run them again.");
        return;
    }
    // Only a wait for a lock that gave up, or a suspected intermittent
    // failure: nothing in the code to fix, and no round used up.
    if (std::none_of(r.checks.cbegin(), r.checks.cend(), [](const CheckResult& c) { return repairable(c); })) {
        const auto flaky = std::find_if(r.checks.cbegin(), r.checks.cend(),
                                        [](const CheckResult& c) { return intermittent(c); });
        const auto waited = std::find_if(r.checks.cbegin(), r.checks.cend(),
                                         [](const CheckResult& c) { return c.state == State::WaitTimedOut; });
        if (flaky != r.checks.cend())
            r.note = tr("%1 failed, but %2 passed when run again alone: a suspected intermittent failure, not a pass. "
                        "Nothing was sent to the agent.")
                         .arg(flaky->name, flaky->replayTest);
        else if (waited != r.checks.cend())
            r.note = tr("Checks gave up waiting for %1, which something else in this checkout held; nothing was sent "
                        "to the agent. Run them again once it's free.")
                         .arg(waited->lockName.isEmpty() ? tr("a lock") : waited->lockName);
        return;
    }
    const int rounds = m_autoRounds.value(r.pane);
    if (shouldAutoSend(settings, rounds)) {
        m_autoRounds[r.pane] = rounds + 1;
        m_paneResults[r.pane].sent = !deliver(r, true).isEmpty();
    } else {
        r.note = tr("Checks failed again after %n automatic round(s); send them yourself when you're ready.", "",
                    r.settings.maxAutoRounds);
    }
}

void VerifyModel::completeHeadless(Root& r, bool failed) {
    const QStringList due = std::exchange(r.due, {});
    if (!r.pane.isEmpty() && !due.contains(r.pane)) {
        // Asked for, by or for a worker no turn of which waits for it.
        r.trigger = Trigger::Control;
        if (failed || !r.evidence.inputsChanged) record(r, r.pane, failed);
    }
    if (due.isEmpty()) return;
    r.trigger = Trigger::Turn;
    QStringList panes;
    for (const QString& pane : due) {
        if (failed && holding(pane)) {
            // It got feedback while this ran, so it's at work again: a failure
            // now says nothing about what it will report.
            m_held.insert(pane, r.root);
            m_paneResults.remove(pane);
        } else {
            panes << pane;
        }
    }
    if (panes.size() < due.size()) ++r.changeSeq;
    if (panes.isEmpty()) return;
    if (!panes.contains(r.pane)) r.pane = panes.last();
    settle(r, panes, failed, true);
}

void VerifyModel::settle(Root& r, const QStringList& panes, bool failed, bool send) {
    if (!failed && r.evidence.inputsChanged) {
        // Its files changed while it ran: no pass for anyone.
        r.note = staleNote();
        return;
    }
    for (const QString& pane : panes) {
        ++m_tries[pane];
        record(r, pane, failed);
    }
    if (failed) {
        if (send) autoSend(r);
        return;
    }
    r.note.clear();
    // The checkout passes, with the earlier work in it of those whose own
    // checks failed (and who haven't gone back to work).
    for (const QString& pane : m_paneResults.keys()) {
        const PaneResult was = m_paneResults.value(pane);
        if (was.passed || was.root != r.root || was.trigger != QLatin1String("turn") || m_held.contains(pane) ||
            holding(pane)) {
            continue;
        }
        ++m_tries[pane];
        record(r, pane, false);
    }
}

QString VerifyModel::deliver(Root& r, bool automatic) {
    const QString text = failurePrompt(r.checks, r.checksTimeout);
    if (text.isEmpty()) return {};
    // The agent whose turn it was, else any agent in this checkout.
    const QList<PaneInfo> panes = m_env.panes ? m_env.panes() : QList<PaneInfo>{};
    QList<PaneInfo> targets;
    for (const PaneInfo& p : panes)
        if (p.id == r.pane && p.runsAgent) targets << p;
    for (const PaneInfo& p : panes)
        if (!m_env.headless && p.id != r.pane && p.runsAgent && QDir::cleanPath(p.root) == r.root) targets << p;
    for (const PaneInfo& p : targets) {
        if (m_env.sendToAgent && m_env.sendToAgent(p.id, text)) {
            const QString who = p.label.isEmpty() ? tr("the agent") : p.label;
            r.note = automatic ? tr("Sent the failures to %1 automatically (round %2 of %3).")
                                     .arg(who)
                                     .arg(m_autoRounds.value(r.pane))
                                     .arg(r.settings.maxAutoRounds)
                               : tr("Sent the failures to %1.").arg(who);
            emit handedOff(r.root, r.note);
            return p.id;
        }
    }
    if (automatic) {
        r.note = tr("Checks failed, and no agent is running here to send them to.");
    } else {
        if (m_env.copyToClipboard) m_env.copyToClipboard(text);
        r.note = tr("No agent is running in this repository, so the failures were copied to the clipboard.");
    }
    emit handedOff(r.root, r.note);
    return {};
}

void VerifyModel::sendFailures(const QString& rootIn) {
    Root* r = m_roots.value(QDir::cleanPath(rootIn));
    if (!r || r->run) return;
    deliver(*r, false);
    bump();
}

void VerifyModel::runForPane(const QString& paneId, bool wait, std::function<void(const QVariantMap&)> done) {
    auto fail = [&](const QString& why) { done({{QStringLiteral("ok"), false}, {QStringLiteral("error"), why}}); };
    if (m_env.isRemote && m_env.isRemote()) return fail(tr("Checks don't run in a remote window"));
    const std::optional<PaneInfo> info = paneInfo(paneId);
    if (!info) return fail(tr("Terminal pane not found"));
    if (info->root.isEmpty()) return fail(tr("That pane isn't in a git repository"));
    const QString root = QDir::cleanPath(info->root);
    Root* existing = m_roots.value(root);
    if (existing && existing->run && existing->run->narrow) {
        // That run is one check, not these: they start when it ends.
        if (!wait) {
            done({{QStringLiteral("ok"), true}, {QStringLiteral("root"), root}, {QStringLiteral("status"), "running"}});
            done = [](const QVariantMap&) {};
        }
        existing->afterNarrow << [this, paneId, wait, done = std::move(done)] { runForPane(paneId, wait, done); };
        return;
    }
    if (!existing || !existing->run) {
        Root& r = load(root);
        if (r.status == "checking") {
            // Answered once the lookup ends, as if asked then.
            r.pendingControl << [this, paneId, wait, done = std::move(done)]() mutable {
                runForPane(paneId, wait, std::move(done));
            };
            return;
        }
        if (r.status == "untrusted") {
            r.answerOnly = false;
            ask(r);
            bump();
            return fail(tr("This repository's .cortland/verify.toml came from its remote and hasn't been allowed: "
                           "answer the question in Cortland's window (Allow once or Always allow) first"));
        }
        if (r.status == "declined")
            return fail(tr("Checks are off for this repository (Don't run was chosen for its .cortland/verify.toml): "
                           "change that from the changes pane"));
        if (r.status == "error") return fail(r.reason);
        if (r.status == "off")
            return fail(tr("No checks for this repository: set [verify] commands in config.toml or the repository's "
                           ".cortland/verify.toml"));
        QString error;
        if (!start(r, paneId, Trigger::Control, &error)) {
            bump();
            return fail(error.isEmpty() ? tr("The checks couldn't start") : error);
        }
        bump();
    }
    Root& r = *m_roots.value(root);
    if (!wait) {
        // Until the fingerprint is known, it may be no run at all but the last pass.
        if (r.run && r.run->fingerprinting) {
            r.startWaiters << std::move(done);
            return;
        }
        done({{QStringLiteral("ok"), true}, {QStringLiteral("root"), root}, {QStringLiteral("status"), "running"}});
        return;
    }
    r.waiters << std::move(done);
}

void VerifyModel::startAfterNarrow(Root& r) {
    for (const auto& next : std::exchange(r.afterNarrow, {})) QTimer::singleShot(0, this, next);
}

void VerifyModel::runNarrow(const QString& paneId, const QString& base, std::function<void(const QVariantMap&)> done) {
    auto fail = [&done](const QString& why) { done({{QStringLiteral("ok"), false}, {QStringLiteral("error"), why}}); };
    if (m_env.isRemote && m_env.isRemote()) return fail(tr("Checks don't run in a remote window"));
    const std::optional<PaneInfo> info = paneInfo(paneId);
    if (!info) return fail(tr("Terminal pane not found"));
    if (info->root.isEmpty()) return fail(tr("That pane isn't in a git repository"));
    const QString root = QDir::cleanPath(info->root);
    auto again = [this, paneId, base, done] { runNarrow(paneId, base, done); };
    if (Root* existing = m_roots.value(root); existing && existing->run) {
        if (!existing->run->narrow) return fail(tr("its full checks are running"));
        existing->afterNarrow << again;
        return;
    }
    Root& r = load(root);
    if (r.status == "checking") {
        r.pendingControl << again;
        return;
    }
    if (r.status != "idle" && r.status != "done") return fail(tr("its checks can't run (status: %1)").arg(r.status));
    const QList<NarrowRule> rules = r.settings.narrow;
    auto* watcher = new QFutureWatcher<Narrowed>(this);
    connect(watcher, &QFutureWatcher<Narrowed>::finished, this, [this, watcher, paneId, root, rules, done, again] {
        watcher->deleteLater();
        const Narrowed got = watcher->result();
        auto fail = [&done](const QString& why) { done({{QStringLiteral("ok"), false}, {QStringLiteral("error"), why}}); };
        if (!got.ok) return fail(got.why);
        if (checksRunning(root)) return again();  // started meanwhile
        Root& r = load(root);
        if ((r.status != "idle" && r.status != "done") || r.settings.narrow != rules)
            return fail(tr("its verify.toml changed"));
        QString error;
        if (!start(r, paneId, Trigger::Control, &error, &got)) {
            bump();
            return fail(error.isEmpty() ? tr("The checks couldn't start") : error);
        }
        r.waiters << done;
        bump();
    });
    watcher->setFuture(QtConcurrent::run([root, base, rules, fileRoot = r.fileRoot] { return narrowFor(root, base, rules, fileRoot); }));
}

// --- headless sessions (cortlandd) -------------------------------------------------------

QVariantMap VerifyModel::paneStatus(const QString& paneId) const {
    auto status = [](const char* state, const QString& root, int tries, const QString& trigger,
                     const QString& reason = {}) -> QVariantMap {
        return {{QStringLiteral("state"), QString::fromLatin1(state)},
                {QStringLiteral("root"), root},
                {QStringLiteral("tries"), tries},
                {QStringLiteral("trigger"), trigger},
                {QStringLiteral("reason"), reason}};
    };
    if (paneId.isEmpty()) return {};
    const int tries = m_tries.value(paneId);
    for (const Root* r : std::as_const(m_roots)) {
        const bool due = r->due.contains(paneId);
        if (r->run && (due || r->pane == paneId)) {
            const bool turn = m_env.headless ? due : r->trigger == Trigger::Turn;
            return status("running", r->root, tries + 1, turn ? QStringLiteral("turn") : QStringLiteral("control"));
        }
        if (!due || r->run) continue;
        if (r->status == "untrusted" && m_askQueue.contains(r->root))
            return status("approval", r->root, tries, QStringLiteral("turn"));
        if (r->status == "error" || r->status == "unavailable")
            return status("error", r->root, tries, QStringLiteral("turn"), r->reason);
    }
    const auto it = m_paneResults.constFind(paneId);
    if (it == m_paneResults.cend()) return {};
    return status(it->passed ? "passed" : it->sent ? "fixing" : "failed", it->root, it->tries, it->trigger);
}

void VerifyModel::paneClosed(const QString& paneId) {
    if (paneId.isEmpty()) return;
    for (const auto& b : m_baselines.values())
        if (b->pane == paneId) stopBaseline(b->dir, tr("the worker's pane closed"));
    endProofRun(paneId, tr("its pane closed"));
    dropWaits(paneId, tr("its pane closed"));
    endShots(paneId, tr("its pane closed"));
    stopProofSite(paneId);
    m_held.remove(paneId);
    m_autoRounds.remove(paneId);
    m_tries.remove(paneId);
    m_failedPanes.remove(paneId);
    m_paneResults.remove(paneId);
    for (Root* r : std::as_const(m_roots)) {
        // Others' checks go on without it.
        r->due.removeAll(paneId);
        const QString heir = r->due.isEmpty() ? QString() : r->due.last();
        if (r->pendingTurnPane == paneId) {
            r->pendingTurn = !heir.isEmpty();
            r->pendingTurnPane = heir;
        }
        if (r->pane != paneId) continue;
        r->pane = heir;
        if (!heir.isEmpty()) continue;
        m_askQueue.removeAll(r->root);
        if (!r->run) continue;
        cancel(*r);
        failWaiters(*r);
    }
    bump();
}

void VerifyModel::stopAll(const QString& why) {
    stopBaselines(why);
    for (const QString& pane : m_proofRuns.keys()) endProofRun(pane, why);
    dropWaits({}, why);
    endShots({}, why);
    for (const QString& pane : m_sites.keys()) {
        // Killed now: the process is ending.
        if (proofsite::Server* site = m_sites.take(pane)) delete site;
    }
    for (Root* r : std::as_const(m_roots)) {
        r->afterNarrow.clear();  // before cancel, which would start them
        cancel(*r);
        r->pendingTurn = false;
        r->pendingRun = false;
        r->pendingControl.clear();
        r->due.clear();
        r->reason = why;
        failWaiters(*r);
    }
    m_held.clear();
    m_askQueue.clear();
}

void VerifyModel::recheckAnswers() {
    for (Root* known : std::as_const(m_roots)) {
        if (known->run || known->pendingTurn) continue;
        if (known->due.isEmpty() && m_held.key(known->root).isEmpty()) continue;
        Root& r = load(known->root);
        if (r.status == "declined") {  // nothing will run, and it's been answered
            r.due.clear();
            m_askQueue.removeAll(r.root);
        }
        if (r.due.isEmpty()) continue;
        if (r.status != "idle" && r.status != "done" && r.status != "checking") continue;
        const QStringList due = std::exchange(r.due, {});
        for (const QString& pane : due) {
            if (holding(pane)) m_held.insert(pane, r.root);
            else r.due << pane;
        }
        if (r.due.isEmpty()) continue;
        if (!r.due.contains(r.pane)) r.pane = r.due.last();
        afterTurn(r, r.pane);
    }
    bump();
}

bool VerifyModel::busy() const {
    if (!m_baselines.isEmpty() || !m_candidates.isEmpty()) return true;
    for (const Root* r : std::as_const(m_roots))
        if (r->run || r->pendingTurn || !r->pendingControl.isEmpty()) return true;
    return false;
}

QVariantMap VerifyModel::savePane(const QString& paneId) const {
    QVariantMap out;
    QString root = m_held.value(paneId);
    // Held for a file that was declined, it comes to nothing.
    if (const Root* r = m_roots.value(root); r && r->status == "declined") root.clear();
    if (!root.isEmpty()) {
        out.insert(QStringLiteral("due"), true);
        out.insert(QStringLiteral("held"), true);
    }
    for (const Root* r : std::as_const(m_roots)) {
        const bool turns = m_env.headless ? r->due.contains(paneId) : r->pane == paneId && r->trigger == Trigger::Turn;
        if (!turns || out.contains(QStringLiteral("held"))) continue;
        if (!r->run && !r->pendingTurn && !m_askQueue.contains(r->root) && r->status != "error" && r->status != "unavailable")
            continue;
        root = r->root;
        out.insert(QStringLiteral("due"), true);
        if (r->pane == paneId) out.insert(QStringLiteral("starter"), true);
    }
    if (const auto it = m_paneResults.constFind(paneId); it != m_paneResults.cend()) {
        out.insert(QStringLiteral("passed"), it->passed);
        out.insert(QStringLiteral("sent"), it->sent);
        out.insert(QStringLiteral("resultTries"), it->tries);
        out.insert(QStringLiteral("trigger"), it->trigger);
        if (root.isEmpty()) root = it->root;
    }
    if (const int n = m_autoRounds.value(paneId)) out.insert(QStringLiteral("rounds"), n);
    if (const int n = m_tries.value(paneId)) out.insert(QStringLiteral("tries"), n);
    if (!out.isEmpty()) out.insert(QStringLiteral("root"), root);
    return out;
}

void VerifyModel::restorePane(const QString& paneId, const QVariantMap& saved) {
    const QString root = saved.value(QStringLiteral("root")).toString();
    if (paneId.isEmpty() || saved.isEmpty()) return;
    if (!savePane(paneId).isEmpty()) return;  // what's known here is from a newer turn
    if (const int n = saved.value(QStringLiteral("rounds")).toInt(); n > 0) m_autoRounds.insert(paneId, n);
    if (const int n = saved.value(QStringLiteral("tries")).toInt(); n > 0) m_tries.insert(paneId, n);
    if (saved.contains(QStringLiteral("passed"))) {
        const bool passed = saved.value(QStringLiteral("passed")).toBool();
        m_paneResults.insert(paneId, {passed, saved.value(QStringLiteral("sent")).toBool(),
                                      std::max(1, saved.value(QStringLiteral("resultTries")).toInt()), root,
                                      saved.value(QStringLiteral("trigger")).toString()});
        if (!passed) m_failedPanes.insert(paneId);
    }
    bump();
    if (!saved.value(QStringLiteral("due")).toBool() || root.isEmpty()) return;
    if (saved.value(QStringLiteral("held")).toBool()) {
        // Until it reports and the turn it does that in ends.
        m_held.insert(paneId, QDir::cleanPath(root));
        ++load(root).changeSeq;
        return;
    }
    Root* r = m_roots.value(QDir::cleanPath(root));
    if (m_env.headless && r && !r->due.isEmpty() && !saved.value(QStringLiteral("starter")).toBool() && !holding(paneId)) {
        // Shares the run of the worker whose turn started it.
        if (!r->due.contains(paneId)) r->due.prepend(paneId);
        return bump();
    }
    turnFinished(paneId, root);
}
