#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QTemporaryDir>
#include <QtTest>

#include "queue.h"

using namespace queue;

namespace {

Item make(const QString& id, State state, const QStringList& after = {}, const QString& branch = {}) {
    Item it;
    it.id = id;
    it.title = id;
    it.state = state;
    it.after = after;
    it.branch = branch;
    return it;
}

Lookup lookupIn(const QList<Item>& items) {
    return [&items](const QString& id) -> const Item* {
        for (const Item& it : items)
            if (it.id == id) return &it;
        return nullptr;
    };
}

QString readFile(const QString& path) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return {};
    return QString::fromUtf8(f.readAll());
}

}  // namespace

class QueueTests : public QObject {
    Q_OBJECT

private slots:
    // ---- Ids ----
    void ids_useTaskAlphabetWithPrefix() {
        int n = 0;
        const QString q = newItemId([](const QString& id) { return id == "qaaaa"; }, [&](int) { return n++ < 4 ? 0 : 1; });
        QCOMPARE(q, QStringLiteral("qbbbb"));
        QVERIFY(isItemId(q));
        QVERIFY(!isStackId(q));
        const QString s = newStackId([](const QString&) { return false; }, [](int) { return 2; });
        QCOMPARE(s, QStringLiteral("scccc"));
        QVERIFY(isStackId(s));
        for (int i = 0; i < 50; ++i) {
            const QString r = newItemId([](const QString&) { return false; });
            QVERIFY2(isItemId(r), qPrintable(r));
            QVERIFY(!r.mid(1).contains(QRegularExpression("[01ilo]")));
        }
        QVERIFY(!isItemId("tabcd"));
        QVERIFY(!isItemId("qabc"));
        QVERIFY(!isItemId("qABCD"));
    }

    void paths() {
        const QString dir = queueDir("/r");
        QCOMPARE(dir, QStringLiteral("/r/.cortland/queue"));
        QCOMPARE(itemPath(dir, "q7k2m"), QStringLiteral("/r/.cortland/queue/q7k2m.md"));
        QCOMPARE(stackPath(dir, "s9qd2"), QStringLiteral("/r/.cortland/queue/stacks/s9qd2.md"));
    }

    // ---- Parse / render ----
    void parse_docExample() {
        const QString text =
            "---\n"
            "title: Sort search results by updated_at\n"
            "state: ready            # see States\n"
            "worker: claude --model opus\n"
            "after: [q7k2m]          # optional: items this builds on\n"
            "after_mode: accept      # accept (default) | checks\n"
            "stack: s9qd2            # set when the item belongs to a stack\n"
            "done_when: verify       # default; or a sentence the worker reports against\n"
            "timeout: 2h             # phase 4\n"
            "budget_usd: 10          # phase 4\n"
            "---\n"
            "Do the thing.\n\n## Not a heading of ours\n";
        QString err;
        const auto it = parseItem(text, "qabcd", &err);
        QVERIFY2(it, qPrintable(err));
        QCOMPARE(it->id, QStringLiteral("qabcd"));
        QCOMPARE(it->title, QStringLiteral("Sort search results by updated_at"));
        QCOMPARE(it->state, State::Ready);
        QCOMPARE(it->worker, QStringLiteral("claude --model opus"));
        QCOMPARE(it->after, QStringList{"q7k2m"});
        QCOMPARE(it->afterMode, AfterMode::Accept);
        QCOMPARE(it->stack, QStringLiteral("s9qd2"));
        QCOMPARE(it->doneWhen, QStringLiteral("verify"));
        QCOMPARE(it->timeout, QStringLiteral("2h"));
        QCOMPARE(it->budgetUsd, QStringLiteral("10"));
        QCOMPARE(it->body, QStringLiteral("Do the thing.\n\n## Not a heading of ours\n"));
        // Nothing changed: the file comes back byte for byte, comments and all.
        QCOMPARE(renderItem(*it), text);
    }

    void parse_noFrontMatterIsDraftBody() {
        const auto it = parseItem("just a spec\n---\nwith a rule\n", "qabcd");
        QVERIFY(it);
        QCOMPARE(it->state, State::Draft);
        QCOMPARE(it->body, QStringLiteral("just a spec\n---\nwith a rule\n"));
        QVERIFY(it->fields.isEmpty());
        // Without state the front matter still means draft.
        const auto it2 = parseItem("---\ntitle: x\n---\nbody", "qabcd");
        QCOMPARE(it2->state, State::Draft);
        QCOMPARE(it2->body, QStringLiteral("body"));
    }

    void parse_errors() {
        QString err;
        QVERIFY(!parseItem("---\nstate: bogus\n---\n", "q", &err));
        QVERIFY(err.contains("bogus"));
        QVERIFY(!parseItem("---\nafter_mode: sometimes\n---\n", "q", &err));
        QVERIFY(err.contains("after_mode"));
        QVERIFY(!parseItem("---\ntitle: x\nno end\n", "q", &err));
        QVERIFY(err.contains("closing"));
    }

    void parse_valuesQuotesCommentsLists() {
        const auto it = parseItem("---\n"
                                  "title: \"Fix: the # thing\"   # a comment\n"
                                  "worker: 'it''s'\n"
                                  "after:\n  - qaaaa\n  - qbbbb\n"
                                  "fixes: [qcccc, \"qdddd\"]\n"
                                  "done_when: issue #42 is closed\n"
                                  "after_mode: checks\n"
                                  "order: 3\n"
                                  "sandbox: false\n"
                                  "auto_rounds: 1\n"
                                  "---\n",
                                  "qabcd");
        QVERIFY(it);
        QCOMPARE(it->title, QStringLiteral("Fix: the # thing"));
        QCOMPARE(it->worker, QStringLiteral("it's"));
        QCOMPARE(it->after, (QStringList{"qaaaa", "qbbbb"}));
        QCOMPARE(it->fixes, (QStringList{"qcccc", "qdddd"}));
        QCOMPARE(it->doneWhen, QStringLiteral("issue #42 is closed"));
        QCOMPARE(it->afterMode, AfterMode::Checks);
        QCOMPARE(it->order, std::optional<int>(3));
        QCOMPARE(it->sandbox, false);
        QCOMPARE(it->autoRounds, 1);
    }

    void render_unknownFieldsKeptOnRewrite() {
        const QString text = "---\n"
                             "# a note to myself\n"
                             "title: Old\n"
                             "priority: high   # not ours\n"
                             "labels:\n  - a\n  - b\n"
                             "state: draft\n"
                             "worker: codex   # who\n"
                             "---\nSpec body\n";
        auto it = parseItem(text, "qabcd");
        QVERIFY(it);
        it->title = "New: title";
        it->state = State::Running;
        it->branch = "queue/qabcd-new";
        it->worker.clear();
        const QString out = renderItem(*it);
        QCOMPARE(out, QStringLiteral("---\n"
                                     "# a note to myself\n"
                                     "title: \"New: title\"\n"
                                     "priority: high   # not ours\n"
                                     "labels:\n  - a\n  - b\n"
                                     "state: running\n"
                                     "branch: queue/qabcd-new\n"
                                     "---\nSpec body\n"));
        // And it reads back the same.
        const auto again = parseItem(out, "qabcd");
        QCOMPARE(again->title, QStringLiteral("New: title"));
        QCOMPARE(again->state, State::Running);
        QCOMPARE(again->branch, QStringLiteral("queue/qabcd-new"));
        QCOMPARE(renderItem(*again), out);
    }

    void render_newItemRoundTrips() {
        Item it;
        it.id = "qabcd";
        it.title = "- starts with a dash";
        it.state = State::Review;
        it.after = {"qaaaa", "qbbbb"};
        it.afterMode = AfterMode::Checks;
        it.doneWhen = "the app shows \"hello\"";
        it.order = 2;
        it.sandbox = false;
        it.checks = "pass";
        it.fixes = {"qcccc"};
        it.fixOf = "qdddd";
        it.autoRounds = 1;
        it.reason = "worker exited";
        it.body = "line 1\n\n  line 2\n";
        const QString text = renderItem(it);
        QVERIFY(text.startsWith("---\ntitle: \"- starts with a dash\"\nstate: review\n"));
        const auto back = parseItem(text, "qabcd");
        QVERIFY(back);
        QCOMPARE(back->title, it.title);
        QCOMPARE(back->state, it.state);
        QCOMPARE(back->after, it.after);
        QCOMPARE(back->afterMode, it.afterMode);
        QCOMPARE(back->doneWhen, it.doneWhen);
        QCOMPARE(back->order, it.order);
        QCOMPARE(back->sandbox, it.sandbox);
        QCOMPARE(back->checks, it.checks);
        QCOMPARE(back->fixes, it.fixes);
        QCOMPARE(back->fixOf, it.fixOf);
        QCOMPARE(back->autoRounds, it.autoRounds);
        QCOMPARE(back->reason, it.reason);
        QCOMPARE(back->body, it.body);
        // Defaults aren't written.
        Item plain;
        plain.title = "t";
        QCOMPARE(renderItem(plain), QStringLiteral("---\ntitle: t\nstate: draft\n---\n"));
    }

    void stackFile_roundTrip() {
        Stack st;
        st.id = "s9qd2";
        st.title = "Queue feature";
        st.items = {"qaaaa", "qbbbb"};
        const QString text = renderStack(st);
        QCOMPARE(text, QStringLiteral("---\ntitle: Queue feature\nitems: [qaaaa, qbbbb]\n---\n"));
        auto back = parseStackFile(text + "context\n", "s9qd2");
        QVERIFY(back);
        QCOMPARE(back->title, st.title);
        QCOMPARE(back->items, st.items);
        QCOMPARE(back->body, QStringLiteral("context\n"));
        back->items << "qcccc";
        QCOMPARE(renderStack(*back),
                 QStringLiteral("---\ntitle: Queue feature\nitems: [qaaaa, qbbbb, qcccc]\n---\ncontext\n"));
    }

    // ---- Stack plans ----
    void stackPlan_splitsSectionsChainedByAfter() {
        const QString plan = "---\n"
                             "title: Queue feature\n"
                             "stack: true\n"
                             "worker: claude --model opus   # default for every phase\n"
                             "after: [qzzzz]\n"
                             "after_mode: checks\n"
                             "custom: kept\n"
                             "---\n"
                             "Shared context.\n\n"
                             "## Phase 1: file format and state core\n"
                             "Build the core.\n"
                             "```\n## not a phase (in a fence)\n```\n\n"
                             "## Phase 2: runner and CLI\n"
                             "worker: codex\n"
                             "done_when: the runner starts an item\n"
                             "\n"
                             "Build the runner.\n"
                             "Note: not a field.\n"
                             "### Sub heading stays\n"
                             "## Phase 3: panel ##\n"
                             "Build the panel.\n";
        QVERIFY(isStackPlan(plan));
        QVERIFY(!isStackPlan("---\ntitle: x\n---\n## a\n"));
        int n = 0;
        QString err;
        const auto ps = parseStackPlan(plan, [](const QString& id) { return id == "saaaa"; },
                                       [&](int) { return (n++ / 4) % 31; }, &err);
        QVERIFY2(ps, qPrintable(err));
        QVERIFY(isStackId(ps->stack.id));
        QCOMPARE(ps->stack.id, QStringLiteral("sbbbb"));  // saaaa was taken
        QCOMPARE(ps->stack.title, QStringLiteral("Queue feature"));
        QCOMPARE(ps->stack.body, QStringLiteral("Shared context.\n"));
        QCOMPARE(ps->items.size(), 3);
        QCOMPARE(ps->stack.items.size(), 3);
        QStringList ids;
        for (const Item& it : ps->items) {
            QVERIFY(isItemId(it.id));
            QVERIFY(!ids.contains(it.id));
            ids << it.id;
            QCOMPARE(it.stack, ps->stack.id);
            QCOMPARE(it.afterMode, AfterMode::Checks);
            QCOMPARE(it.state, State::Draft);
        }
        QCOMPARE(ps->stack.items, ids);
        const Item& p1 = ps->items[0];
        const Item& p2 = ps->items[1];
        const Item& p3 = ps->items[2];
        QCOMPARE(p1.title, QStringLiteral("Phase 1: file format and state core"));
        QCOMPARE(p1.after, QStringList{"qzzzz"});
        QCOMPARE(p1.worker, QStringLiteral("claude --model opus"));
        QCOMPARE(p1.body, QStringLiteral("Build the core.\n```\n## not a phase (in a fence)\n```\n"));
        QCOMPARE(p2.title, QStringLiteral("Phase 2: runner and CLI"));
        QCOMPARE(p2.after, QStringList{p1.id});
        QCOMPARE(p2.worker, QStringLiteral("codex"));
        QCOMPARE(p2.doneWhen, QStringLiteral("the runner starts an item"));
        QCOMPARE(p2.body, QStringLiteral("Build the runner.\nNote: not a field.\n### Sub heading stays\n"));
        QCOMPARE(p3.title, QStringLiteral("Phase 3: panel"));
        QCOMPARE(p3.after, QStringList{p2.id});
        QCOMPARE(p3.worker, QStringLiteral("claude --model opus"));
        // Each phase renders as an ordinary item file, with the plan's unknown
        // fields and without its title/stack: true/after.
        const QString text = renderItem(p2);
        const auto back = parseItem(text, p2.id);
        QVERIFY(back);
        QCOMPARE(back->stack, ps->stack.id);
        QCOMPARE(back->after, QStringList{p1.id});
        QCOMPARE(back->title, p2.title);
        QCOMPARE(back->worker, QStringLiteral("codex"));
        QVERIFY(text.contains("custom: kept\n"));
        QVERIFY(!text.contains("stack: true"));
        QVERIFY(!text.contains("qzzzz"));
    }

    void stackPlan_needsSections() {
        QString err;
        QVERIFY(!parseStackPlan("---\nstack: true\n---\nno phases\n", {}, {}, &err));
        QVERIFY(err.contains("##"));
    }

    // ---- State machine ----
    void stateMachine_everyArrow_data() {
        QTest::addColumn<State>("from");
        QTest::addColumn<Event>("event");
        QTest::addColumn<int>("rounds");
        QTest::addColumn<State>("to");
        QTest::newRow("draft ready") << State::Draft << Event::MarkReady << 0 << State::Ready;
        QTest::newRow("ready start") << State::Ready << Event::Start << 0 << State::Running;
        QTest::newRow("running report") << State::Running << Event::Report << 0 << State::Checking;
        QTest::newRow("checking pass") << State::Checking << Event::ChecksPass << 0 << State::Review;
        QTest::newRow("checking fail, auto round") << State::Checking << Event::ChecksFail << 0 << State::Running;
        QTest::newRow("checking fail again") << State::Checking << Event::ChecksFail << 1 << State::Review;
        QTest::newRow("review accept") << State::Review << Event::Accept << 0 << State::Done;
        QTest::newRow("review send back") << State::Review << Event::SendBack << 0 << State::Running;
        QTest::newRow("review retry") << State::Review << Event::Retry << 0 << State::Ready;
        QTest::newRow("blocked retry") << State::Blocked << Event::Retry << 0 << State::Ready;
        QTest::newRow("stale retry") << State::Stale << Event::Retry << 0 << State::Ready;
        QTest::newRow("running ask") << State::Running << Event::Ask << 0 << State::Blocked;
        QTest::newRow("blocked answer") << State::Blocked << Event::Answer << 0 << State::Running;
        QTest::newRow("running exit") << State::Running << Event::Exit << 0 << State::Review;
        QTest::newRow("running timeout") << State::Running << Event::Timeout << 0 << State::Review;
        QTest::newRow("running stale") << State::Running << Event::DependencyChanged << 0 << State::Stale;
        QTest::newRow("checking stale") << State::Checking << Event::DependencyChanged << 0 << State::Stale;
        QTest::newRow("blocked stale") << State::Blocked << Event::DependencyChanged << 0 << State::Stale;
        QTest::newRow("review stale") << State::Review << Event::DependencyChanged << 0 << State::Stale;
        const State all[] = {State::Draft,   State::Ready, State::Running, State::Checking, State::Review,
                             State::Blocked, State::Stale, State::Done};
        for (State s : all)
            QTest::newRow(qPrintable("drop from " + stateName(s))) << s << Event::Drop << 0 << State::Dropped;
    }
    void stateMachine_everyArrow() {
        QFETCH(State, from);
        QFETCH(Event, event);
        QFETCH(int, rounds);
        QFETCH(State, to);
        const Transition t = next(from, event, rounds);
        QVERIFY2(t.ok(), qPrintable(t.error));
        QCOMPARE(*t.state, to);
    }

    void stateMachine_rejectsTheRest() {
        // Exactly the arrows above are allowed; everything else is an error.
        const State states[] = {State::Draft,   State::Ready, State::Running, State::Checking, State::Review,
                                State::Blocked, State::Stale, State::Done,    State::Dropped};
        const Event events[] = {Event::MarkReady, Event::Start,  Event::Report, Event::ChecksPass,
                                Event::ChecksFail, Event::Accept, Event::SendBack, Event::Retry,
                                Event::Ask,       Event::Answer, Event::Exit,   Event::Timeout,
                                Event::DependencyChanged, Event::Drop};
        int allowed = 0;
        for (State s : states)
            for (Event e : events) {
                const Transition t = next(s, e);
                if (t.ok()) {
                    ++allowed;
                } else {
                    QVERIFY(!t.error.isEmpty());
                }
            }
        // 18 single arrows (fail-again is the same arrow with a used round)
        // plus drop from 8 states.
        QCOMPARE(allowed, 18 + 8);
        QVERIFY(!next(State::Draft, Event::Start).ok());
        QCOMPARE(next(State::Draft, Event::Start).error, QStringLiteral("can't start an item that's draft"));
        QVERIFY(!next(State::Done, Event::Retry).ok());
        QVERIFY(!next(State::Running, Event::Accept).ok());
        QVERIFY(!next(State::Stale, Event::DependencyChanged).ok());
        QVERIFY(!next(State::Ready, Event::DependencyChanged).ok());
        QVERIFY(!next(State::Done, Event::DependencyChanged).ok());
        QCOMPARE(next(State::Dropped, Event::Drop).error, QStringLiteral("already dropped"));
    }

    void apply_checksAutoRoundThenFailing() {
        Item it = make("qaaaa", State::Checking);
        QVERIFY(apply(it, Event::ChecksFail));
        QCOMPARE(it.state, State::Running);
        QCOMPARE(it.autoRounds, 1);
        QVERIFY(apply(it, Event::Report));
        QVERIFY(apply(it, Event::ChecksFail));
        QCOMPARE(it.state, State::Review);
        QCOMPARE(it.checks, QStringLiteral("fail"));
        QCOMPARE(it.reason, QStringLiteral("checks failed"));
        // Send back starts a fresh automatic round.
        QVERIFY(apply(it, Event::SendBack));
        QCOMPARE(it.state, State::Running);
        QCOMPARE(it.autoRounds, 0);
        QVERIFY(it.checks.isEmpty());
        QVERIFY(apply(it, Event::Report));
        QVERIFY(apply(it, Event::ChecksPass));
        QCOMPARE(it.state, State::Review);
        QCOMPARE(it.checks, QStringLiteral("pass"));
        QVERIFY(apply(it, Event::Accept));
        QCOMPARE(it.state, State::Done);
    }

    void apply_reasonsAndRetryClears() {
        Item it = make("qaaaa", State::Running, {}, "queue/qaaaa-x");
        it.task = "tabcd";
        it.workerId = "tabcd.1";
        it.base = "main";
        it.worktree = "/wt";
        it.started = "2026-12-09T10:00";
        it.fixes = {"qffff"};
        QVERIFY(apply(it, Event::Ask, nullptr, "which API?"));
        QCOMPARE(it.state, State::Blocked);
        QCOMPARE(it.reason, QStringLiteral("which API?"));
        QVERIFY(apply(it, Event::Answer));
        QVERIFY(it.reason.isEmpty());
        QVERIFY(apply(it, Event::Timeout));
        QCOMPARE(it.reason, QStringLiteral("timed out"));
        QVERIFY(apply(it, Event::DependencyChanged));
        QCOMPARE(it.state, State::Stale);
        QCOMPARE(it.reason, QStringLiteral("base changed"));
        QVERIFY(apply(it, Event::Retry));
        QCOMPARE(it.state, State::Ready);
        QVERIFY(it.branch.isEmpty() && it.task.isEmpty() && it.workerId.isEmpty() && it.base.isEmpty() &&
                it.worktree.isEmpty() && it.started.isEmpty() && it.reason.isEmpty());
        QCOMPARE(it.fixes, QStringList{"qffff"});  // fixes outlive a retry
        Item ex = make("qbbbb", State::Running);
        QVERIFY(apply(ex, Event::Exit, nullptr, "last lines"));
        QCOMPARE(ex.reason, QStringLiteral("last lines"));
        QString err;
        QVERIFY(!apply(ex, Event::Start, &err));
        QCOMPARE(ex.state, State::Review);  // unchanged on error
        QVERIFY(!err.isEmpty());
    }

    // ---- Ready rule ----
    void readyRule() {
        Item it = make("qaaaa", State::Draft);
        QString why;
        QVERIFY(canMarkReady(it, true, &why));
        QVERIFY(!canMarkReady(it, false, &why));
        QVERIFY(why.contains("no checks"));
        it.doneWhen = "Verify";
        QVERIFY(!canMarkReady(it, false));
        it.doneWhen = "done";
        QVERIFY(!canMarkReady(it, false));
        it.doneWhen = "The page loads without errors.";
        QVERIFY(canMarkReady(it, false));
        Item running = make("qbbbb", State::Running);
        QVERIFY(!canMarkReady(running, true, &why));
        QVERIFY(why.contains("running"));
    }

    // ---- Dependency rule ----
    void depsRule_acceptMode() {
        QList<Item> items{make("qaaaa", State::Review), make("qbbbb", State::Done)};
        items[0].checks = "pass";
        Item it = make("qcccc", State::Ready, {"qaaaa", "qbbbb"});
        QString why;
        QVERIFY(!depsMet(it, lookupIn(items), &why));
        QCOMPARE(why, QStringLiteral("waits for qaaaa to be accepted"));
        items[0].state = State::Done;
        QVERIFY(depsMet(it, lookupIn(items)));
        QVERIFY(depsMet(make("qdddd", State::Ready), lookupIn(items)));  // no deps
    }

    void depsRule_checksMode() {
        QList<Item> items{make("qaaaa", State::Checking), make("qbbbb", State::Done)};
        Item it = make("qcccc", State::Ready, {"qaaaa", "qbbbb"});
        it.afterMode = AfterMode::Checks;
        QString why;
        QVERIFY(!depsMet(it, lookupIn(items), &why));
        QCOMPARE(why, QStringLiteral("waits for qaaaa to pass its checks"));
        items[0].state = State::Review;
        items[0].checks = "fail";  // reached review failing: not passed
        QVERIFY(!depsMet(it, lookupIn(items)));
        items[0].checks = "pass";
        QVERIFY(depsMet(it, lookupIn(items)));
    }

    void depsRule_missingOrDropped() {
        QList<Item> items{make("qaaaa", State::Dropped)};
        QString why;
        QVERIFY(!depsMet(make("qcccc", State::Ready, {"qaaaa"}), lookupIn(items), &why));
        QCOMPARE(why, QStringLiteral("qaaaa was dropped"));
        QVERIFY(!depsMet(make("qcccc", State::Ready, {"qzzzz"}), lookupIn(items), &why));
        QCOMPARE(why, QStringLiteral("qzzzz not found"));
    }

    // ---- Base rule ----
    void baseRule() {
        QList<Item> items{make("qaaaa", State::Done, {}, "queue/qaaaa-a"), make("qbbbb", State::Done, {}, "queue/qbbbb-b"),
                          make("qcccc", State::Done, {}, "queue/qcccc-c")};
        QStringList merged;
        const IsMerged isMerged = [&](const QString& b) { return merged.contains(b); };
        // No deps: the default branch.
        Base b = decideBase(make("qx", State::Ready), lookupIn(items), isMerged, "main");
        QCOMPARE(b.kind, Base::Default);
        QCOMPARE(b.branch, QStringLiteral("main"));
        // All merged: default branch.
        merged = {"queue/qaaaa-a", "queue/qbbbb-b"};
        b = decideBase(make("qx", State::Ready, {"qaaaa", "qbbbb"}), lookupIn(items), isMerged, "main");
        QCOMPARE(b.kind, Base::Default);
        QCOMPARE(b.branch, QStringLiteral("main"));
        // One unmerged: its branch.
        merged = {"queue/qaaaa-a"};
        b = decideBase(make("qx", State::Ready, {"qaaaa", "qbbbb"}), lookupIn(items), isMerged, "main");
        QCOMPARE(b.kind, Base::Dependency);
        QCOMPARE(b.branch, QStringLiteral("queue/qbbbb-b"));
        // Two unmerged: wait.
        merged.clear();
        b = decideBase(make("qx", State::Ready, {"qaaaa", "qbbbb"}), lookupIn(items), isMerged, "main");
        QCOMPARE(b.kind, Base::Wait);
        QVERIFY(b.branch.isEmpty());
        QCOMPARE(b.waitReason, QStringLiteral("merge qaaaa or qbbbb first"));
        b = decideBase(make("qx", State::Ready, {"qaaaa", "qbbbb", "qcccc"}), lookupIn(items), isMerged, "main");
        QCOMPARE(b.waitReason, QStringLiteral("merge all but one of qaaaa, qbbbb and qcccc first"));
        // An unmerged dependency without a branch can't be built on.
        items[0].branch.clear();
        b = decideBase(make("qx", State::Ready, {"qaaaa"}), lookupIn(items), isMerged, "main");
        QCOMPARE(b.kind, Base::Wait);
        QCOMPARE(b.waitReason, QStringLiteral("qaaaa has no branch yet"));
    }

    // ---- Pick-next ----
    void pickNext_panelOrderFirst() {
        QList<Item> items{make("qaaaa", State::Ready), make("qbbbb", State::Ready), make("qcccc", State::Ready)};
        items[0].created = "2026-12-09T10:00";
        items[1].created = "2026-12-09T09:00";
        items[2].created = "2026-12-09T11:00";
        Pick p = pickNext(items, 2, {}, "main");
        QCOMPARE(p.id, QStringLiteral("qbbbb"));  // oldest
        QCOMPARE(p.base.kind, Base::Default);
        QCOMPARE(p.base.branch, QStringLiteral("main"));
        items[2].order = 1;  // dragged to the top
        items[0].order = 2;
        QCOMPARE(pickNext(items, 2, {}, "main").id, QStringLiteral("qcccc"));
        QCOMPARE(panelOrder(items).at(0)->id, QStringLiteral("qcccc"));
        QCOMPARE(panelOrder(items).at(1)->id, QStringLiteral("qaaaa"));
        QCOMPARE(panelOrder(items).at(2)->id, QStringLiteral("qbbbb"));  // unordered last
    }

    void pickNext_skipsUnmetDepsAndUndecidableBase() {
        QList<Item> items{make("qaaaa", State::Review, {}, "queue/a"), make("qbbbb", State::Done, {}, "queue/b"),
                          make("qcccc", State::Done, {}, "queue/c"), make("qdddd", State::Ready, {"qaaaa"}),
                          make("qeeee", State::Ready, {"qbbbb", "qcccc"}), make("qffff", State::Ready, {"qbbbb"}),
                          make("qgggg", State::Ready)};
        for (int i = 0; i < items.size(); ++i) items[i].order = i;
        const Pick p = pickNext(items, 2, [](const QString&) { return false; }, "main");
        QCOMPARE(p.id, QStringLiteral("qffff"));
        QCOMPARE(p.base.kind, Base::Dependency);
        QCOMPARE(p.base.branch, QStringLiteral("queue/b"));
        QCOMPARE(p.waiting.value("qdddd"), QStringLiteral("waits for qaaaa to be accepted"));
        QCOMPARE(p.waiting.value("qeeee"), QStringLiteral("merge qbbbb or qcccc first"));
        QVERIFY(!p.waiting.contains("qgggg"));  // never looked at: qffff came first
    }

    void pickNext_underMaxRunning() {
        QList<Item> items{make("qaaaa", State::Running), make("qbbbb", State::Checking), make("qcccc", State::Ready)};
        Pick p = pickNext(items, 2, {}, "main");
        QVERIFY(p.id.isEmpty());
        QCOMPARE(p.waiting.value("qcccc"), QStringLiteral("no free slot (2 running of 2)"));
        items[1].state = State::Blocked;  // still holds its slot
        QVERIFY(pickNext(items, 2, {}, "main").id.isEmpty());
        items[1].state = State::Review;  // review doesn't
        QCOMPARE(pickNext(items, 2, {}, "main").id, QStringLiteral("qcccc"));
        QVERIFY(pickNext({make("qaaaa", State::Draft), make("qbbbb", State::Stale)}, 2, {}, "main").id.isEmpty());
        QVERIFY(holdsSlot(State::Running) && holdsSlot(State::Checking) && holdsSlot(State::Blocked));
        QVERIFY(!holdsSlot(State::Review) && !holdsSlot(State::Ready) && !holdsSlot(State::Stale));
    }

    // ---- Stale rule ----
    void staleRule() {
        const QList<Item> items{make("qaaaa", State::Review),
                                make("qr", State::Running, {"qaaaa"}),
                                make("qc", State::Checking, {"qaaaa"}),
                                make("qb", State::Blocked, {"qaaaa"}),
                                make("qv", State::Review, {"qzzzz", "qaaaa"}),
                                make("qready", State::Ready, {"qaaaa"}),
                                make("qdraft", State::Draft, {"qaaaa"}),
                                make("qdone", State::Done, {"qaaaa"}),
                                make("qother", State::Running, {"qzzzz"})};
        const QStringList stale = staleAfter(items, "qaaaa");
        QCOMPARE(stale, (QStringList{"qr", "qc", "qb", "qv"}));
        // And each of those may go stale.
        for (const Item& it : items)
            if (stale.contains(it.id)) QVERIFY(next(it.state, Event::DependencyChanged).ok());
    }

    // ---- Fix items ----
    void fixItems_joinEndOfOwnersStack() {
        Stack st;
        st.id = "s9qd2";
        st.items = {"qaaaa", "qbbbb", "qcccc"};
        Item owner = make("qaaaa", State::Done);
        owner.title = "Phase 1";
        owner.stack = st.id;
        Item fix;
        fix.id = "qffff";
        fix.state = State::Ready;
        addFix(owner, fix, &st);
        QCOMPARE(fix.fixOf, QStringLiteral("qaaaa"));
        QCOMPARE(fix.state, State::Draft);
        QCOMPARE(fix.stack, QStringLiteral("s9qd2"));
        QCOMPARE(fix.after, QStringList{"qcccc"});  // the newest branch, not under phase 2
        QCOMPARE(fix.title, QStringLiteral("Fix: Phase 1"));
        QCOMPARE(st.items, (QStringList{"qaaaa", "qbbbb", "qcccc", "qffff"}));
        QCOMPARE(owner.fixes, QStringList{"qffff"});
        // A second fix goes after the first.
        Item fix2;
        fix2.id = "qgggg";
        fix2.title = "Own title";
        addFix(owner, fix2, &st);
        QCOMPARE(fix2.after, QStringList{"qffff"});
        QCOMPARE(fix2.title, QStringLiteral("Own title"));
        QCOMPARE(owner.fixes, (QStringList{"qffff", "qgggg"}));
        // Both written to the owner's file.
        const auto back = parseItem(renderItem(owner), owner.id);
        QCOMPARE(back->fixes, (QStringList{"qffff", "qgggg"}));
        QCOMPARE(parseItem(renderItem(fix), fix.id)->fixOf, QStringLiteral("qaaaa"));
    }

    void fixItems_looseOwner() {
        Item owner = make("qaaaa", State::Review);
        Item fix;
        fix.id = "qffff";
        addFix(owner, fix, nullptr);
        QVERIFY(fix.stack.isEmpty());
        QCOMPARE(fix.after, QStringList{"qaaaa"});
        QCOMPARE(fix.fixOf, QStringLiteral("qaaaa"));
        QCOMPARE(owner.fixes, QStringList{"qffff"});
    }

    // ---- Files ----
    void files_createExclusiveSaveAtomicNoGitignore() {
        QTemporaryDir tmp;
        const QString dir = queueDir(tmp.path());
        Item it = make("qaaaa", State::Draft);
        it.body = "spec\n";
        QString err;
        QVERIFY2(createItem(dir, it, &err), qPrintable(err));
        QVERIFY(!createItem(dir, it, &err));  // O_EXCL: never overwritten
        QVERIFY(err.contains("already exists"));
        QVERIFY(!QFile::exists(QDir(dir).filePath(".gitignore")));  // the queue is committable
        it.state = State::Ready;
        QVERIFY(saveItem(dir, it, &err));
        QVERIFY(readFile(itemPath(dir, "qaaaa")).contains("state: ready\n"));

        Stack st;
        st.id = "s9qd2";
        st.title = "S";
        st.items = {"qaaaa"};
        QVERIFY2(createStack(dir, st, &err), qPrintable(err));
        QVERIFY(!createStack(dir, st, &err));
        QVERIFY(!QFile::exists(QDir(dir).filePath("stacks/.gitignore")));
        st.items << "qbbbb";
        QVERIFY(saveStack(dir, st, &err));
        QCOMPARE(parseStackFile(readFile(stackPath(dir, st.id)), st.id)->items, (QStringList{"qaaaa", "qbbbb"}));

        // Saving refuses a symlink (taskboard::save's guard).
        QVERIFY(QFile::link(tmp.filePath("elsewhere"), itemPath(dir, "qlink")));
        QVERIFY(!saveItem(dir, make("qlink", State::Draft), &err));
    }

    void files_loadItems() {
        QTemporaryDir tmp;
        const QString dir = queueDir(tmp.path());
        QVERIFY(createItem(dir, make("qaaaa", State::Ready)));
        QVERIFY(createItem(dir, make("qbbbb", State::Review)));
        QFile bad(itemPath(dir, "qcccc"));
        QVERIFY(bad.open(QIODevice::WriteOnly));
        bad.write("---\nstate: nope\n---\n");
        bad.close();
        QFile dropped(QDir(dir).filePath("my idea.md"));
        QVERIFY(dropped.open(QIODevice::WriteOnly));
        dropped.write("an idea\n");
        dropped.close();
        QStringList errors;
        const QList<Item> items = loadItems(dir, &errors);
        QCOMPARE(items.size(), 2);
        QCOMPARE(items[0].id, QStringLiteral("qaaaa"));
        QCOMPARE(items[1].state, State::Review);
        QCOMPARE(errors.size(), 1);
        QVERIFY(errors[0].startsWith("qcccc.md: "));
    }
    // ---- Phase 2: the runner's helpers ----

    void runnerFields_roundTrip() {
        Item it = make(QStringLiteral("qab23"), State::Done);
        it.checked = QStringLiteral("2026-12-09T10:00:00Z");
        it.checksDetail = QStringLiteral("tests: failed (exit 1)");
        it.finished = QStringLiteral("2026-12-09T11:00:00Z");
        it.worktreeNote = QStringLiteral("left in place: it has uncommitted changes");
        const auto back = parseItem(renderItem(it), it.id);
        QVERIFY(back);
        QCOMPARE(back->checked, it.checked);
        QCOMPARE(back->checksDetail, it.checksDetail);
        QCOMPARE(back->finished, it.finished);
        QCOMPARE(back->worktreeNote, it.worktreeNote);
    }

    void retry_clearsRunnerFields() {
        Item it = make(QStringLiteral("qab23"), State::Review);
        it.checked = it.checksDetail = it.finished = it.worktreeNote = QStringLiteral("x");
        QVERIFY(apply(it, Event::Retry));
        QVERIFY(it.checked.isEmpty() && it.checksDetail.isEmpty() && it.finished.isEmpty() && it.worktreeNote.isEmpty());
    }

    void slug_andBranch() {
        QCOMPARE(slug(QStringLiteral("Sort results by updated_at!")), QStringLiteral("sort-results-by-updated-at"));
        QCOMPARE(slug(QStringLiteral("  ")), QStringLiteral("item"));
        QVERIFY(slug(QString(100, QLatin1Char('a'))).size() <= 40);
        Item it = make(QStringLiteral("q7k2m"), State::Ready);
        it.title = QStringLiteral("Fix the thing");
        QCOMPARE(branchFor(it), QStringLiteral("queue/q7k2m-fix-the-thing"));
        const QStringList taken = {QStringLiteral("queue/q7k2m-fix-the-thing"), QStringLiteral("queue/q7k2m-fix-the-thing-2")};
        QCOMPARE(branchFor(it, [&](const QString& b) { return taken.contains(b); }),
                 QStringLiteral("queue/q7k2m-fix-the-thing-3"));
    }

    void workerArgv_itemThenFallback() {
        Item it = make(QStringLiteral("q7k2m"), State::Ready);
        QCOMPARE(workerArgv(it, QStringLiteral("claude")), QStringList{QStringLiteral("claude")});
        it.worker = QStringLiteral("claude --model \"opus 5\"");
        QCOMPARE(workerArgv(it, QStringLiteral("codex")),
                 (QStringList{QStringLiteral("claude"), QStringLiteral("--model"), QStringLiteral("opus 5")}));
        it.worker.clear();
        QVERIFY(workerArgv(it, QString()).isEmpty());
    }

    void taskRequest_specThenHandoff() {
        Item it = make(QStringLiteral("q2222"), State::Ready, {QStringLiteral("q1111")});
        it.title = QStringLiteral("Phase two");
        it.body = QStringLiteral("Build on phase one.\n");
        const QString plain = taskRequest(it, {});
        QVERIFY(plain.startsWith(QStringLiteral("Queue item q2222: Phase two\n\nBuild on phase one.")));
        QVERIFY(!plain.contains(QStringLiteral("Handoff")));
        const QString withDep = taskRequest(
            it, {{QStringLiteral("q1111"), QStringLiteral("Phase one"), QStringLiteral("queue/q1111-phase-one"),
                  QStringLiteral("/r/.cortland/queue/q1111.md"), QStringLiteral("Wrote the parser.")}});
        QVERIFY(withDep.contains(QStringLiteral("## Handoff")));
        QVERIFY(withDep.contains(QStringLiteral("### q1111: Phase one")));
        QVERIFY(withDep.contains(QStringLiteral("Branch: queue/q1111-phase-one")));
        QVERIFY(withDep.contains(QStringLiteral("Wrote the parser.")));
        QVERIFY(withDep.indexOf(QStringLiteral("Build on phase one.")) < withDep.indexOf(QStringLiteral("## Handoff")));
        const QString noReport = taskRequest(it, {{QStringLiteral("q1111"), {}, {}, {}, {}}});
        QVERIFY(noReport.contains(QStringLiteral("Report: none")));
    }

    void workerPartAndDoneWhen() {
        Item it = make(QStringLiteral("q7k2m"), State::Ready);
        it.branch = QStringLiteral("queue/q7k2m-x");
        it.base = QStringLiteral("main");
        const QString part = workerPart(it);
        QVERIFY(part.startsWith(QStringLiteral("Do queue item q7k2m")));  // the fake worker reads the id from here
        QVERIFY(part.contains(QStringLiteral("branch queue/q7k2m-x, started from main")));
        QVERIFY(part.contains(QStringLiteral("never merge")));
        QVERIFY(workerDoneWhen(it).contains(QStringLiteral("checks pass")));
        it.doneWhen = QStringLiteral("The README says how to run it.");
        QCOMPARE(workerDoneWhen(it), it.doneWhen);
    }

    void failureMessage_detailAndTail() {
        const QString m = failureMessage(QStringLiteral("tests: failed (exit 1)"), QStringLiteral("boom\n"));
        QVERIFY(m.contains(QStringLiteral("tests: failed (exit 1)")));
        QVERIFY(m.contains(QStringLiteral("Last output:\nboom")));
        QVERIFY(m.contains(QStringLiteral("cortland-ctl report")));
        QVERIFY(!failureMessage(QStringLiteral("x"), QString()).contains(QStringLiteral("Last output")));
    }

    void toJson_fields() {
        Item it = make(QStringLiteral("q7k2m"), State::Review, {QStringLiteral("q1111")}, QStringLiteral("queue/q7k2m-x"));
        it.checks = QStringLiteral("fail");
        it.autoRounds = 1;
        it.sandbox = false;
        it.body = QStringLiteral("spec\n");
        const QJsonObject o = toJson(it);
        QCOMPARE(o.value(QStringLiteral("state")).toString(), QStringLiteral("review"));
        QCOMPARE(o.value(QStringLiteral("branch")).toString(), QStringLiteral("queue/q7k2m-x"));
        QCOMPARE(o.value(QStringLiteral("after")).toArray().first().toString(), QStringLiteral("q1111"));
        QCOMPARE(o.value(QStringLiteral("auto_rounds")).toInt(), 1);
        QCOMPARE(o.value(QStringLiteral("sandbox")).toBool(true), false);
        QVERIFY(!o.contains(QStringLiteral("spec")));
        QVERIFY(!o.contains(QStringLiteral("done_when")));  // the default isn't listed
        QCOMPARE(toJson(it, true).value(QStringLiteral("spec")).toString(), QStringLiteral("spec\n"));
    }

    void agentMay_onlyDraftsAndReads() {
        for (const char* a : {"queue_add", "queue_list", "queue_show", "queue_status"}) QVERIFY(agentMay(QLatin1String(a)));
        for (const char* a : {"queue_ready", "queue_accept", "queue_send_back", "queue_retry", "queue_drop", "queue_start",
                              "queue_stop"})
            QVERIFY(!agentMay(QLatin1String(a)));
    }

    void loadItemAndStack_andReportPath() {
        QTemporaryDir dir;
        Item it = make(QStringLiteral("q7k2m"), State::Draft);
        QVERIFY(createItem(dir.path(), it));
        QVERIFY(loadItem(dir.path(), QStringLiteral("q7k2m")));
        QString why;
        QVERIFY(!loadItem(dir.path(), QStringLiteral("q9999"), &why));
        QVERIFY(why.contains(QStringLiteral("No queue item")));
        QVERIFY(!loadItem(dir.path(), QStringLiteral("../x"), &why));
        Stack st;
        st.id = QStringLiteral("s9qd2");
        st.items = {QStringLiteral("q7k2m")};
        QVERIFY(createStack(dir.path(), st));
        QCOMPARE(loadStack(dir.path(), QStringLiteral("s9qd2"))->items, st.items);
        QVERIFY(!loadStack(dir.path(), QStringLiteral("s2222")));
        QCOMPARE(reportPath(dir.path(), QStringLiteral("q7k2m")), dir.path() + QStringLiteral("/reports/q7k2m.md"));
    }
};

QTEST_GUILESS_MAIN(QueueTests)
#include "queue_tests.moc"
