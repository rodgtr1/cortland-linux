// queue_add with fix_of (docs/queue.md, "Before a fix item is added"): what
// git and the queue already have of the finding, then the item. Read-only
// until it's added: nothing here fetches, merges or moves a branch, and
// nothing drops an item or marks one ready. The comparison is
// queue::checkFollowUp (queuefollowup.h).

#include "daemonserver.h"
#include "daemonqueue_p.h"

#include "ipcserver.h"
#include "queue.h"
#include "queuefollowup.h"

#include <QDeadlineTimer>
#include <QJsonArray>
#include <QJsonObject>
#include <QPointer>
#include <QRegularExpression>

#include <algorithm>

namespace cortlandd {

using namespace daemonqueue;

namespace {

constexpr int kAskOriginMs = 8000;       // to ask origin where its default branch is
constexpr int kSearchMs = 15000;         // for all the searches of the default branch's history
constexpr int kMaxAccepted = 24;         // accepted items looked for in git

// The branch the finder is on: its item's (a worker's or its reviewer's),
// else the last one started in the stack of what it's a fix of, else that
// item's own.
QString finderBranch(const QList<queue::Item>& items, const QString& fromItem, const QString& fixOf) {
    const queue::Item *from = nullptr, *owner = nullptr;
    for (const queue::Item& it : items) {
        if (it.id == fromItem) from = &it;
        if (it.id == fixOf) owner = &it;
    }
    if (from && !from->branch.isEmpty()) return from->branch;
    if (!owner) return {};
    QString branch = owner->branch, started = owner->started;
    if (!owner->stack.isEmpty())
        for (const queue::Item& it : items)
            if (it.stack == owner->stack && it.state != queue::State::Dropped && !it.branch.isEmpty() && it.started > started) {
                branch = it.branch;
                started = it.started;
            }
    return branch;
}

// Off the event loop. `ask`: ask origin whether its default branch has moved
// past the copy here.
queue::FollowUpFacts followUpFacts(const QString& root, const queue::FollowUp& finding, bool ask, IntegrationCache& cache) {
    const QList<queue::Item> items = queue::loadItems(queue::queueDir(root));
    const QStringList given = finding.tests.isEmpty() ? queue::testsIn(finding.spec) : finding.tests;
    const QStringList tests = given.mid(0, queue::kFollowUpTests);
    const QStringList allFiles = queue::sourcesIn(finding.spec);
    const QStringList files = allFiles.mid(0, queue::kFollowUpTests);
    queue::FollowUpFacts f;
    const QStringList over = given.mid(tests.size()) + allFiles.mid(files.size());

    // The default branch as far as this repository knows: origin's copy,
    // unless the local one has all of that and more.
    const QString def = defaultBranch(root);
    const QString local = branchCommit(root, QStringLiteral("refs/heads/") + def);
    const QString origin = branchCommit(root, QStringLiteral("refs/remotes/origin/") + def);
    auto contains = [&](const QString& a, const QString& b) {
        return git(root, {QStringLiteral("merge-base"), QStringLiteral("--is-ancestor"), a, b}).code;  // 0 yes, 1 no
    };
    const bool useLocal = origin.isEmpty() || (!local.isEmpty() && contains(origin, local) == 0);
    f.target = useLocal ? def : QStringLiteral("origin/") + def;
    f.targetCommit = useLocal ? local : origin;
    if (f.targetCommit.isEmpty()) f.unchecked << QStringLiteral("the default branch (no commit of %1 here)").arg(def);
    if (!over.isEmpty()) f.unchecked << QStringLiteral("%1's history for %2 (too many at once)").arg(f.target, over.join(QStringLiteral(", ")));
    if (ask && !origin.isEmpty()) {
        const QString ref = QStringLiteral("refs/heads/") + def;
        const Git g = git(root, {QStringLiteral("ls-remote"), QStringLiteral("origin"), ref}, kAskOriginMs);
        const QString there = g.out.section(QLatin1Char('\t'), 0, 0).trimmed();
        if (!g.ok || there.isEmpty())
            f.unchecked << QStringLiteral("whether origin's %1 has moved since it was last fetched (%2)")
                               .arg(def, g.ok ? QStringLiteral("it has no such branch") : g.err.trimmed().section(QLatin1Char('\n'), -1));
        else if (contains(there, f.targetCommit) != 0)
            f.unchecked << QStringLiteral("what origin's %1 has gained since it was last fetched: it's at %2, the copy here at %3")
                               .arg(def, there.left(9), f.targetCommit.left(9));
    }

    f.branch = finderBranch(items, finding.fromItem, finding.fixOf);
    const QString head = f.branch.isEmpty() ? QString() : branchCommit(root, QStringLiteral("refs/heads/") + f.branch);
    if (head.isEmpty()) f.unchecked << QStringLiteral("which fixes the branch it was found on has (no such branch here yet)");

    // Where each accepted item's work that may be about this is. A squash or
    // rebase merge leaves no ancestry, so the finder's branch is asked the
    // same as the default one: whether it has the commit that merged the PR.
    const queue::Landed landed = landedCheck(root, items, def, f.targetCommit, cache, false, nullptr);
    const queue::Landed landedHere = landedCheck(root, items, def, head, cache, false, nullptr);
    int looked = 0;
    for (const queue::Item& it : items) {
        if (it.state != queue::State::Done) continue;
        const QStringList theirs = queue::testsOf(it);
        const bool about = it.id == finding.fixOf || std::any_of(given.cbegin(), given.cend(), [&](const QString& t) {
                               return std::any_of(theirs.cbegin(), theirs.cend(), [&](const QString& o) { return queue::sameTest(t, o); });
                           });
        if (!about || ++looked > kMaxAccepted) continue;
        const QString commit = it.acceptedCommit.isEmpty() ? branchCommit(root, QStringLiteral("refs/heads/") + it.branch) : it.acceptedCommit;
        if (commit.isEmpty()) continue;
        const int here = head.isEmpty() ? -1 : contains(commit, head);
        if (here == 0 || (!head.isEmpty() && landedHere(it).landed)) f.fixedIn.insert(it.id, queue::FixedIn::Branch);
        else if (!f.targetCommit.isEmpty() && landed(it).landed) f.fixedIn.insert(it.id, queue::FixedIn::Target);
        else if (here == 1 && !f.targetCommit.isEmpty()) f.fixedIn.insert(it.id, queue::FixedIn::Elsewhere);
    }

    // Commits the default branch has and the finder's branch doesn't, that
    // name one of the tests or change a source file the spec names.
    if (head.isEmpty() || f.targetCommit.isEmpty() || head == f.targetCommit) return f;
    const QDeadlineTimer deadline(kSearchMs);
    const QStringList log{QStringLiteral("--literal-pathspecs"), QStringLiteral("log"), QStringLiteral("--no-merges"),
                          QStringLiteral("--max-count=%1").arg(queue::kFollowUpCommits), QStringLiteral("--format=%H%x09%s")};
    const QString range = head + QStringLiteral("..") + f.targetCommit;
    auto search = [&](const QString& what, const QStringList& by, const QStringList& paths, auto add) {
        const int leftMs = int(deadline.remainingTime());
        const Git g = leftMs > 0 ? git(root, log + by + QStringList{range, QStringLiteral("--")} + paths, leftMs) : Git{};
        if (!g.ok) {
            f.unchecked << QStringLiteral("%1's history for %2 (git didn't answer in time)").arg(f.target, what);
            return;
        }
        for (const QString& line : g.out.split(QLatin1Char('\n'), Qt::SkipEmptyParts)) {
            const QString commit = line.section(QLatin1Char('\t'), 0, 0);
            auto at = std::find_if(f.commits.begin(), f.commits.end(), [&](const queue::UpstreamCommit& c) { return c.commit == commit; });
            if (at == f.commits.end()) at = f.commits.insert(f.commits.end(), {commit, line.section(QLatin1Char('\t'), 1), {}, {}});
            add(*at);
        }
    };
    static const QRegularExpression identifier(QStringLiteral("^\\w+$"));
    for (const QString& test : tests) {
        const QString name = test.section(QStringLiteral("::"), -1);
        auto add = [&](queue::UpstreamCommit& c) {
            if (!c.tests.contains(test)) c.tests << test;
        };
        search(test, {QStringLiteral("--fixed-strings"), QStringLiteral("--grep=") + name}, {}, add);
        search(test, {identifier.match(name).hasMatch() ? QStringLiteral("-G\\b%1\\b").arg(name) : QStringLiteral("-S") + name}, {}, add);
    }
    for (const QString& file : files)
        search(file, {}, {file}, [&](queue::UpstreamCommit& c) {
            if (!c.files.contains(file)) c.files << file;
        });
    f.unchecked.removeDuplicates();
    return f;
}

}  // namespace

void DaemonServer::queueAddFix(IpcConnection* conn, const QJsonObject& r, const QString& root, bool agent, const QString& adder,
                               bool restricted) {
    auto fail = [conn](const QString& e) { conn->reply(qFail(e)); };
    auto text = [&r](const char* k) { return r.value(QLatin1String(k)).toString().trimmed(); };
    queue::FollowUp finding;
    finding.fixOf = text("fix_of").toLower();
    finding.fromItem = text("_from_item");
    finding.distinct = text("distinct");
    finding.uncertain = text("uncertain");
    if (finding.fixOf.isEmpty())
        return fail(QStringLiteral("--test, --distinct, --uncertain and --check go with --fix-of <id>: they're about a fix item"));
    for (const char* k : {"distinct", "uncertain"}) {
        if (r.contains(QLatin1String(k)) && text(k).isEmpty()) return fail(QStringLiteral("--%1 needs your reason").arg(QLatin1String(k)));
        if (text(k).size() > 4000) return fail(QStringLiteral("Keep --%1's reason under 4000 characters").arg(QLatin1String(k)));
    }
    if (!finding.distinct.isEmpty() && !finding.uncertain.isEmpty())
        return fail(QStringLiteral("Give --distinct or --uncertain, not both: either you can tell it's another problem or you can't"));
    for (const QJsonValue& v : r.value(QStringLiteral("tests")).toArray())
        if (const QString t = v.toString().simplified(); !t.isEmpty() && !finding.tests.contains(t)) finding.tests << t;
    // A spec file's own front matter isn't its spec.
    const QString raw = r.value(QStringLiteral("text")).toString();
    finding.spec = raw;
    if (raw.startsWith(QLatin1String("---")))
        if (const auto parsed = queue::parseItem(raw, QString(), nullptr)) {
            finding.spec = parsed->body;
            if (finding.tests.isEmpty()) finding.tests = parsed->tests;
        }
    const bool checkOnly = r.value(QStringLiteral("check")).toBool();

    const QPointer<IpcConnection> c(conn);
    inBackground(
        this, [root, finding, ask = agent || checkOnly, cache = queueIntegrationCache()] { return followUpFacts(root, finding, ask, *cache); },
        [this, c, r, root, agent, adder, restricted, finding, checkOnly, raw](const queue::FollowUpFacts& facts) {
            // Its asker is gone: adding it now would surprise whoever tries again.
            if (!c || c->closed()) return;
            // Against the queue as it is now, and added in the same step: of
            // two reports of one failure, the second sees the first.
            const queue::FollowUpCheck check = queue::checkFollowUp(finding, queue::loadItems(queue::queueDir(root)), facts);
            if (checkOnly) {
                QJsonObject out = check.json;
                out[QStringLiteral("held")] = check.held;
                out[QStringLiteral("added")] = false;
                if (!check.message.isEmpty()) out[QStringLiteral("message")] = check.message;
                return c->reply(qOk(out));
            }
            // What you add is added: you're told, not asked.
            if (agent && check.held) {
                QJsonObject out = qFail(check.message);
                out[QStringLiteral("held")] = check.json;
                return c->reply(out);
            }
            QJsonObject add = r;
            if (agent && !check.note.isEmpty()) add[QStringLiteral("text")] = raw.trimmed() + QStringLiteral("\n\n") + check.note;
            QJsonObject res = queueAdd(root, add, agent, false, adder, restricted);
            if (res.value(QStringLiteral("ok")).toBool() && !check.json.isEmpty()) {
                QJsonObject out = res.value(QStringLiteral("result")).toObject();
                out[QStringLiteral("checked")] = check.json;
                res[QStringLiteral("result")] = out;
            }
            c->reply(res);
        });
}

}  // namespace cortlandd
