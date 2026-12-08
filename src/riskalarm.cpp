#include "riskalarm.h"

#include "verify.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QJsonArray>
#include <QRegularExpression>
#include <QtConcurrent/QtConcurrentRun>
#include <algorithm>
#include <optional>

namespace risk {
namespace {

constexpr int kMaxWarnings = 500;  // kept for one session
constexpr int kMaxCommits = 50;    // looked at to tell what was pulled

git::ProcessResult run(const git::Runner& runner, const QString& root, const QStringList& args) {
    git::RunOptions options;
    options.optionalLocks = false;
    options.timeoutMs = 30000;
    return runner(root, args, options);
}

QStringList lines(const git::ProcessResult& r) { return r.out().split('\n', Qt::SkipEmptyParts); }

QString currentHead(const QString& root, const git::Runner& runner) {
    const auto r = run(runner, root, {"rev-parse", "--verify", "-q", "HEAD"});
    return r.succeeded() ? r.out().trimmed() : QString();
}

struct Move {
    QString commit, subject;
};
// A ref's reflog, newest first; nullopt when it can't be read.
std::optional<QList<Move>> reflog(const QString& root, const QString& ref, const git::Runner& runner) {
    const auto r = run(runner, root, {"reflog", "show", "--format=%H%x1f%gs", ref, "--"});
    if (!r.succeeded()) return std::nullopt;
    QList<Move> out;
    for (const QString& l : lines(r)) out << Move{l.section(QChar(0x1f), 0, 0), l.section(QChar(0x1f), 1)};
    return out;
}

int headMoves(const QString& root, const git::Runner& runner) {
    // A repository with no commits has no reflog yet.
    if (currentHead(root, runner).isEmpty()) return 0;
    const auto moves = reflog(root, QStringLiteral("HEAD"), runner);
    return moves ? int(moves->size()) : -1;
}

std::optional<QMap<QString, QString>> remoteTips(const QString& root, const git::Runner& runner) {
    const auto r = run(runner, root, {"for-each-ref", "--format=%(refname) %(objectname)", "refs/remotes"});
    if (!r.succeeded()) return std::nullopt;
    QMap<QString, QString> out;
    for (const QString& l : lines(r)) out.insert(l.section(' ', 0, 0), l.section(' ', 1, 1));
    return out;
}

QStringList nulSplit(const git::ProcessResult& r) {
    QStringList out;
    for (const QByteArray& p : r.stdoutBytes.split('\0'))
        if (!p.isEmpty()) out << QString::fromUtf8(p);
    return out;
}

struct Blob {
    QByteArray mode, id;
};
// Whether a file on disk is exactly this blob.
bool sameAs(const QString& file, const Blob& blob) {
    const QFileInfo info(file);
    if (info.isSymLink() || !info.isFile() || !blob.mode.startsWith("100")) return false;
    if (info.isExecutable() != (blob.mode == "100755")) return false;
    QFile f(file);
    if (!f.open(QIODevice::ReadOnly)) return false;
    QCryptographicHash h(blob.id.size() == 64 ? QCryptographicHash::Sha256 : QCryptographicHash::Sha1);
    h.addData("blob " + QByteArray::number(f.size()) + '\0');
    return h.addData(&f) && h.result().toHex() == blob.id;
}

}  // namespace

// MARK: - The start of a turn

QJsonObject toJson(const Baseline& b) {
    QJsonObject o{{"commit", b.commit}, {"headMoves", b.headMoves}};
    if (b.hasTips) {
        QJsonObject tips;
        for (auto it = b.tips.begin(); it != b.tips.end(); ++it) tips.insert(it.key(), it.value());
        o.insert("tips", tips);
    }
    if (b.hooks.ok) o.insert("hooks", toJson(b.hooks));
    return o;
}

Baseline baselineFromJson(const QJsonObject& o) {
    Baseline b;
    b.commit = o.value("commit").toString();
    b.headMoves = o.value("headMoves").toInt(-1);
    b.hasTips = o.value("tips").isObject();
    const QJsonObject tips = o.value("tips").toObject();
    for (auto it = tips.begin(); it != tips.end(); ++it) b.tips.insert(it.key(), it->toString());
    b.hooks = hooksFromJson(o.value("hooks").toObject());
    return b;
}

Baseline captureBaseline(const QString& root, const git::Runner& runner) {
    Baseline b;
    b.hooks = captureHooks(root, runner);
    b.headMoves = headMoves(root, runner);
    if (const auto tips = remoteTips(root, runner)) {
        b.hasTips = true;
        b.tips = *tips;
    }
    return b;
}

// MARK: - The end of a turn

QSet<QString> pulledFiles(const QString& root, const QString& headBefore, const Baseline& before,
                          const QStringList& changed, const git::Runner& runner) {
    if (!before.hasTips || before.headMoves < 0 || changed.isEmpty() || headBefore.isEmpty()) return {};
    const QString head = currentHead(root, runner);
    if (head.isEmpty() || head == headBefore) return {};

    // Remote tips: those there at the start, plus what a fetch moved one to
    // since. Where a push moved one is the agent's own work.
    const auto tipsNow = remoteTips(root, runner);
    if (!tipsNow) return {};
    QSet<QString> fetched(before.tips.cbegin(), before.tips.cend()), own;
    for (auto it = tipsNow->begin(); it != tipsNow->end(); ++it) {
        const QString was = before.tips.value(it.key());
        if (it.value() == was) continue;
        const auto moves = reflog(root, it.key(), runner);
        if (!moves) continue;
        for (const Move& m : *moves) {
            if (m.commit == was) break;
            if (m.subject.startsWith(QLatin1String("fetch")) || m.subject.startsWith(QLatin1String("pull"))) fetched.insert(m.commit);
            else if (m.subject.startsWith(QLatin1String("update by push"))) own.insert(m.commit);
        }
    }

    // Commits made here during the turn: everywhere HEAD went that isn't
    // just a move to a commit that existed.
    static const QRegularExpression moved(QStringLiteral(
        "^(?:checkout|reset|clone):|^(?:pull|merge)\\b.*: Fast-forward$|^(?:pull|rebase)[^:]*\\((?:start|finish|abort)\\):"));
    const auto headLog = reflog(root, QStringLiteral("HEAD"), runner);
    if (!headLog || headLog->size() <= before.headMoves) return {};
    for (const Move& m : headLog->first(headLog->size() - before.headMoves))
        if (!moved.match(m.subject).hasMatch()) own.insert(m.commit);
    if (own.size() > kMaxCommits) return {};

    // Which of the tips HEAD came to contain.
    const auto fresh = run(runner, root, {"rev-list", head, "^" + headBefore});
    if (!fresh.succeeded()) return {};
    const QStringList freshList = lines(fresh);
    fetched.subtract(own);
    fetched.intersect(QSet<QString>(freshList.begin(), freshList.end()));
    if (fetched.isEmpty() || fetched.size() > kMaxCommits) return {};

    // A file the turn's own commits touched isn't pulled, even when what was
    // pulled agrees: it came back (a squashed pull request).
    QSet<QString> candidates(changed.begin(), changed.end());
    for (const QString& c : std::as_const(own)) {
        const auto touched = run(runner, root, {"diff-tree", "-r", "-c", "-z", "--root", "--no-renames", "--no-commit-id", "--name-only", c});
        if (!touched.succeeded()) return {};
        for (const QString& p : nulSplit(touched)) candidates.remove(p);
    }

    QSet<QString> out;
    for (const QString& tip : std::as_const(fetched)) {
        // Nor does a tip count that has the turn's own commits in it.
        const bool hasOwn = std::any_of(own.begin(), own.end(), [&](const QString& c) {
            const auto r = run(runner, root, {"merge-base", "--is-ancestor", c, tip});
            return !r.started || r.timedOut || r.exitCode != 1;
        });
        if (hasOwn) continue;
        // What it changed since the histories parted.
        const auto base = run(runner, root, {"merge-base", headBefore, tip});
        if (!base.succeeded()) continue;
        const auto diff = run(runner, root, {"diff-tree", "-r", "-z", "--no-renames", "--name-only", base.out().trimmed(), tip});
        const auto tree = run(runner, root, {"ls-tree", "-r", "-z", "--full-tree", tip});
        if (!diff.succeeded() || !tree.succeeded()) continue;
        QHash<QString, Blob> blobs;
        for (const QByteArray& entry : tree.stdoutBytes.split('\0')) {
            const qsizetype tab = entry.indexOf('\t');
            const QList<QByteArray> fields = entry.left(tab).split(' ');
            if (tab > 0 && fields.size() == 3) blobs.insert(QString::fromUtf8(entry.mid(tab + 1)), {fields[0], fields[2]});
        }
        for (const QString& path : nulSplit(diff)) {
            if (!candidates.contains(path)) continue;
            const QString file = root + '/' + path;
            const auto blob = blobs.constFind(path);
            const bool same = blob == blobs.cend() ? !QFileInfo::exists(file) && !QFileInfo(file).isSymLink()
                                                   : sameAs(file, *blob);
            if (same) out.insert(path);
        }
    }
    return out;
}

TurnScan scanTurn(const QString& root, const turns::Snapshot& snapshot, const Baseline& baseline,
                  const QList<turns::Change>& changes, const git::Runner& runner) {
    TurnScan out{root, snapshot, baseline, {}};
    const Baseline none;
    // Another turn's says nothing about this one.
    if (baseline.commit != snapshot.commit) out.baseline = none;
    out.baseline.commit = snapshot.commit;
    QStringList paths;
    for (const turns::Change& c : changes) paths << c.path;
    QList<Finding> hooks;
    if (out.baseline.hooks.ok) hooks = compareHooks(out.baseline.hooks, captureHooks(root, runner));
    Options options;
    QList<Finding> found = scan(changes);
    if (found.isEmpty() && hooks.isEmpty()) return out;
    const QSet<QString> pulled = pulledFiles(root, snapshot.head, out.baseline, paths, runner);
    if (!pulled.isEmpty()) {
        options.isPulled = [&](const QString& path) { return pulled.contains(path); };
        found = scan(changes, options);
        hooks.removeIf([&](const Finding& f) { return pulled.contains(f.path); });
    }
    out.findings = merged(found, hooks);
    return out;
}

bool countsAsNeedingYou(Category c) { return c != Category::WeakenedTest; }

namespace {

QJsonObject warningToJson(const Warning& w) {
    QJsonObject o = risk::toJson(w.finding);
    o.insert("root", w.root);
    o.insert("repository", w.repository);
    o.insert("commit", w.commit);
    o.insert("head", w.head);
    o.insert("headMoves", w.headMoves);
    if (w.ignored) o.insert("ignored", true);
    return o;
}

bool warningFromJson(const QJsonObject& o, Warning& w) {
    if (!risk::fromJson(o, w.finding)) return false;
    w.root = o.value("root").toString();
    w.repository = o.value("repository").toString();
    w.commit = o.value("commit").toString();
    w.head = o.value("head").toString();
    w.headMoves = o.value("headMoves").toInt(-1);
    w.ignored = o.value("ignored").toBool();
    return !w.root.isEmpty() && !w.repository.isEmpty();
}

// Two findings about the same thing as a whole file.
bool sameThing(const Finding& a, const Finding& b) {
    // Two warnings share .git/config.
    return a.rule == b.rule && a.path == b.path && (a.rule != QLatin1String("git-hook-config") || a.message == b.message);
}

// Looks again at warnings found against one snapshot in one checkout: each
// one's finding as it is now, or nullopt when it was undone. An empty list
// when that can't be told.
QList<std::optional<Finding>> lookAgain(const QList<Warning>& warnings, const HooksState& hooksBefore) {
    const QString root = warnings.first().root;
    const auto changes = turns::SnapshotService().changesSinceSnapshot(warnings.first().commit, root);
    if (!changes.ok()) return {};
    bool complete = true;
    QList<Finding> now = scan(*changes, {}, &complete);
    const HooksState hooksNow = hooksBefore.ok ? captureHooks(root) : HooksState{};
    const bool hooksKnown = hooksBefore.ok && hooksNow.ok;
    if (hooksKnown) now = merged(now, compareHooks(hooksBefore, hooksNow));
    QHash<QString, Finding> byFingerprint;
    for (const Finding& f : std::as_const(now)) byFingerprint.insert(f.fingerprint, f);
    QSet<QString> taken;
    for (const Warning& w : warnings)
        if (byFingerprint.contains(w.finding.fingerprint)) taken.insert(w.finding.fingerprint);
    std::optional<bool> headStayed;

    QList<std::optional<Finding>> out;
    for (const Warning& w : warnings) {
        const Finding& f = w.finding;
        std::optional<Finding> is = f;
        if (const auto it = byFingerprint.constFind(f.fingerprint); it != byFingerprint.cend()) {
            is = *it;
        } else if (f.category == Category::Secret) {
            // Once HEAD moved it may be in a commit, and taking it out of the
            // file doesn't take it back.
            if (!headStayed)
                headStayed = w.headMoves >= 0 && currentHead(root, git::runGit) == w.head && headMoves(root, git::runGit) == w.headMoves;
            if (*headStayed && complete) is.reset();
        } else {
            const auto other = std::find_if(now.cbegin(), now.cend(), [&](const Finding& n) {
                return sameThing(n, f) && !taken.contains(n.fingerprint);
            });
            if (other != now.cend()) {
                is = *other;
                taken.insert(other->fingerprint);
            } else if (complete && (f.category != Category::GitHook || hooksKnown)) {
                is.reset();
            }
        }
        out << is;
    }
    return out;
}

}  // namespace
}  // namespace risk

using namespace risk;

RiskAlarm::RiskAlarm(QObject* parent, const QString& ignorePath) : QObject(parent), m_store(ignorePath) {
    m_pool.setMaxThreadCount(1);
}

RiskAlarm::~RiskAlarm() { m_pool.waitForDone(); }

void RiskAlarm::setEnabled(bool on) {
    if (m_enabled == on) return;
    m_enabled = on;
    for (const QString& key : keys()) emit changed(key);
}

void RiskAlarm::tidy(Session& s) {
    while (s.warnings.size() > kMaxWarnings) {
        const auto ignored = std::find_if(s.warnings.begin(), s.warnings.end(), [](const Warning& w) { return w.ignored; });
        s.warnings.erase(ignored != s.warnings.end() ? ignored : s.warnings.end() - 1);
    }
    QSet<QString> used;
    for (const Warning& w : std::as_const(s.warnings))
        if (w.finding.category == Category::GitHook) used.insert(w.commit);
    s.hooks.removeIf([&](const auto& it) { return !used.contains(it.key()); });
}

void RiskAlarm::turnEnded(const QString& key, const TurnScan& scan) {
    if (!m_enabled) return;
    if (!scan.root.isEmpty()) {
        Session s = m_sessions.value(key);
        const Session before = s;
        s.lastCommit = scan.snapshot.commit;
        mark(s);
        for (const Finding& f : scan.findings) {
            const bool known = std::any_of(s.warnings.cbegin(), s.warnings.cend(), [&](const Warning& w) {
                return w.root == scan.root && w.finding.fingerprint == f.fingerprint;
            });
            if (known) continue;
            // A file warned about as a whole has one warning, however often it
            // changes. Looking at it again compares it with the first turn.
            const auto same = f.line > 0 ? s.warnings.end()
                                         : std::find_if(s.warnings.begin(), s.warnings.end(), [&](const Warning& w) {
                                               return !w.ignored && w.root == scan.root && w.commit != scan.snapshot.commit
                                                      && w.finding.line == 0 && sameThing(w.finding, f);
                                           });
            if (same != s.warnings.end()) same->finding = f;
            else s.warnings << Warning{f, scan.root, verify::mainRepository(scan.root), scan.snapshot.commit,
                                       scan.snapshot.head, scan.baseline.headMoves};
        }
        if (scan.baseline.hooks.ok) s.hooks.insert(scan.snapshot.commit, scan.baseline.hooks);
        mark(s);
        tidy(s);
        if (!s.warnings.isEmpty() || m_sessions.contains(key)) {
            m_sessions.insert(key, s);
            if (s.warnings != before.warnings || s.lastCommit != before.lastCommit) emit changed(key);
        }
    }
    startRecheck(key, scan.snapshot.commit);
}

void RiskAlarm::recheck(const QString& key) {
    if (m_enabled) startRecheck(key, {});
}

void RiskAlarm::startRecheck(const QString& key, const QString& exceptCommit) {
    struct Group {
        QList<Warning> warnings;
        HooksState hooks;
        QList<std::optional<Finding>> now;
    };
    const Session s = m_sessions.value(key);
    QList<Group> groups;
    for (const Warning& w : s.warnings) {
        // One that's ignored stays as it was ignored, in case that's undone.
        if (w.ignored || w.commit == exceptCommit || (m_rechecks && !m_rechecks(key, w.root))) continue;
        auto g = std::find_if(groups.begin(), groups.end(), [&](const Group& g) {
            return g.warnings.first().commit == w.commit && g.warnings.first().root == w.root;
        });
        if (g == groups.end()) g = groups.insert(groups.end(), Group{{}, s.hooks.value(w.commit), {}});
        g->warnings << w;
    }
    if (groups.isEmpty()) return;
    ++m_rechecking[key];
    auto* watcher = new QFutureWatcher<QList<Group>>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, key] {
        const QList<Group> done = watcher->result();
        watcher->deleteLater();
        if (--m_rechecking[key] <= 0) m_rechecking.remove(key);
        const auto it = m_sessions.find(key);
        if (it == m_sessions.end()) return;
        bool any = false;
        for (const Group& g : done) {
            for (qsizetype i = 0; i < g.now.size(); ++i) {
                const Warning& was = g.warnings[i];
                // Unless it changed or was ignored meanwhile.
                const auto at = std::find(it->warnings.begin(), it->warnings.end(), was);
                if (at == it->warnings.end() || (g.now[i] && *g.now[i] == was.finding)) continue;
                any = true;
                if (g.now[i]) at->finding = *g.now[i];
                else it->warnings.erase(at);
            }
        }
        if (!any) return;
        mark(*it);
        tidy(*it);
        emit changed(key);
    });
    watcher->setFuture(QtConcurrent::run(&m_pool, [groups]() mutable {
        for (Group& g : groups) g.now = lookAgain(g.warnings, g.hooks);
        return groups;
    }));
}

bool RiskAlarm::mark(Session& s) const {
    if (!m_usesStore) return false;
    QMap<QString, QList<Finding>> byRepository;
    for (const Warning& w : std::as_const(s.warnings)) byRepository[w.repository] << w.finding;
    QMap<QString, QSet<QString>> left;
    for (auto it = byRepository.begin(); it != byRepository.end(); ++it)
        for (const Finding& f : m_store.filter(it.key(), it.value())) left[it.key()].insert(f.fingerprint);
    bool any = false;
    for (Warning& w : s.warnings) {
        const bool ignored = !left.value(w.repository).contains(w.finding.fingerprint);
        any = any || ignored != w.ignored;
        w.ignored = ignored;
    }
    return any;
}

void RiskAlarm::refilter() {
    for (const QString& key : keys())
        if (mark(m_sessions[key])) emit changed(key);
}

QList<Warning> RiskAlarm::shown(const QString& key) const {
    const auto it = m_sessions.constFind(key);
    if (!m_enabled || it == m_sessions.cend() || it->off) return {};
    QList<Warning> out;
    for (const Warning& w : it->warnings)
        if (!w.ignored) out << w;
    auto seriousness = [](const Warning& w) {
        switch (w.finding.category) {
        case Category::Secret: return 0;
        case Category::GitHook: return 1;
        case Category::InstallScript: return 2;
        case Category::Ci: return 3;
        case Category::WeakenedTest: break;
        }
        return 4;
    };
    std::stable_sort(out.begin(), out.end(), [&](const Warning& a, const Warning& b) { return seriousness(a) < seriousness(b); });
    return out;
}

bool RiskAlarm::fromLastTurn(const QString& key, const Warning& w) const {
    const auto it = m_sessions.constFind(key);
    return it != m_sessions.cend() && !w.commit.isEmpty() && it->lastCommit == w.commit;
}

bool RiskAlarm::ignore(const QString& key, const QString& fingerprint, Scope scope, QString* error) {
    for (const Warning& w : shown(key)) {
        if (w.finding.fingerprint != fingerprint) continue;
        if (!m_store.add(w.repository, w.finding, scope, error)) return false;
        refilter();
        return true;
    }
    if (error) *error = tr("That warning has changed or is gone.");
    return false;
}

bool RiskAlarm::removeIgnore(const QString& repository, const QString& id, QString* error) {
    if (!m_store.remove(repository, id, error)) return false;
    refilter();
    return true;
}

QJsonObject RiskAlarm::ignores() const {
    QString error;
    QJsonArray list;
    for (const auto& [repository, i] : m_store.all(&error))
        list << QJsonObject{{"id", i.id}, {"repository", repository}, {"label", i.label},
                            {"scope", scopeName(i.scope)}, {"at", i.at.toString(Qt::ISODate)}};
    QJsonObject out{{"ignores", list}};
    if (!error.isEmpty()) out.insert("error", error);
    return out;
}

QJsonObject RiskAlarm::save(const QString& key) const {
    const auto it = m_sessions.constFind(key);
    if (it == m_sessions.cend()) return {};
    QJsonArray warnings;
    for (const Warning& w : it->warnings) warnings << warningToJson(w);
    QJsonObject hooks;
    for (auto h = it->hooks.begin(); h != it->hooks.end(); ++h) hooks.insert(h.key(), risk::toJson(h.value()));
    QJsonObject out{{"warnings", warnings}, {"turn", it->lastCommit}};
    if (!hooks.isEmpty()) out.insert("hooks", hooks);
    if (!m_enabled || it->off) out.insert("off", true);
    return out;
}

void RiskAlarm::restore(const QString& key, const QJsonObject& saved) {
    if (key.isEmpty()) return;
    Session s;
    for (const QJsonValue& v : saved.value("warnings").toArray()) {
        Warning w;
        if (warningFromJson(v.toObject(), w)) s.warnings << w;
    }
    const QJsonObject hooks = saved.value("hooks").toObject();
    for (auto it = hooks.begin(); it != hooks.end(); ++it) s.hooks.insert(it.key(), hooksFromJson(it->toObject()));
    s.lastCommit = saved.value("turn").toString();
    // Here it's this process's own setting that says so.
    s.off = !m_usesStore && saved.value("off").toBool();
    mark(s);
    tidy(s);
    m_sessions.insert(key, s);
}

void RiskAlarm::merge(const QString& key, const QJsonObject& saved) {
    if (!knows(key)) {
        restore(key, saved);
        return;
    }
    RiskAlarm other;
    other.setUsesStore(false);
    other.restore(key, saved);
    const Session theirs = other.m_sessions.value(key);
    Session& s = m_sessions[key];
    bool any = false;
    for (const Warning& w : theirs.warnings) {
        const bool known = std::any_of(s.warnings.cbegin(), s.warnings.cend(), [&](const Warning& mine) {
            return mine.root == w.root && mine.finding.fingerprint == w.finding.fingerprint;
        });
        if (known) continue;
        s.warnings << w;
        any = true;
    }
    for (auto it = theirs.hooks.begin(); it != theirs.hooks.end(); ++it) s.hooks.insert(it.key(), it.value());
    any = mark(s) || any;
    tidy(s);
    if (any) emit changed(key);
}

void RiskAlarm::forget(const QString& key) { m_sessions.remove(key); }
