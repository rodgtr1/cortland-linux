// Why an item's checks came to what they did, and what to do next
// (queueexplain.h; docs/queue.md, "Why checks failed").
#include "queueexplain.h"

#include <QJsonArray>
#include <QStringList>

#include <optional>

namespace queue {

namespace {

QString str(const QJsonObject& o, const char* key) { return o.value(QLatin1String(key)).toString(); }
QString shortSha(const QString& sha) { return sha.left(12); }

QString plural(qsizetype n, const QString& one, const QString& many) {
    return QStringLiteral("%1 %2").arg(n).arg(n == 1 ? one : many);
}

const QStringList kClasses{QStringLiteral("regression"), QStringLiteral("baseline"), QStringLiteral("intermittent"),
                           QStringLiteral("environment"), QStringLiteral("unknown")};

QString classLabel(const QString& kind) {
    if (kind == QLatin1String("regression")) return QStringLiteral("new: passes on the base");
    if (kind == QLatin1String("baseline")) return QStringLiteral("fails on the base too");
    if (kind == QLatin1String("intermittent")) return QStringLiteral("suspected intermittent: passed alone");
    if (kind == QLatin1String("environment")) return QStringLiteral("couldn't finish: not the code");
    return QStringLiteral("unknown");
}

// Each failure of the attempt with its class: the base comparison's, or,
// without one, what the checks themselves say (a replay that passed, a lock
// wait that gave up).
QJsonArray failuresOf(const QJsonObject& last) {
    QJsonArray out;
    auto add = [&](const QString& check, const QString& test, const QString& kind, const QString& why) {
        QJsonObject f{{QStringLiteral("check"), check}, {QStringLiteral("class"), kind},
                      {QStringLiteral("label"), classLabel(kind)}, {QStringLiteral("why"), why}};
        if (!test.isEmpty()) f[QStringLiteral("test")] = test;
        out << f;
    };
    const QJsonObject base = last.value(QStringLiteral("baseline")).toObject();
    const QJsonArray verdicts = base.value(QStringLiteral("failures")).toArray();
    if (!verdicts.isEmpty()) {
        for (const QJsonValue& v : verdicts) {
            const QJsonObject f = v.toObject();
            add(str(f, "check"), str(f, "test"), str(f, "class"), str(f, "why"));
        }
        return out;
    }
    for (const QJsonValue& v : last.value(QStringLiteral("checks")).toArray()) {
        const QJsonObject c = v.toObject();
        const QString state = str(c, "state");
        if (state.isEmpty() || state == QLatin1String("passed")) continue;
        const QString name = str(c, "name");
        if (c.value(QStringLiteral("intermittent")).toBool()) {
            const QString test = c.value(QStringLiteral("replay")).toObject().value(QStringLiteral("test")).toString();
            add(name, test, QStringLiteral("intermittent"),
                QStringLiteral("%1 failed in the run and passed when run again alone").arg(test.isEmpty() ? name : test));
        } else if (state == QLatin1String("wait_timed_out") || str(c, "exit_kind") == QLatin1String("cancelled")) {
            add(name, {}, QStringLiteral("environment"),
                str(c, "reason").isEmpty() ? QStringLiteral("it never finished") : str(c, "reason"));
        } else {
            const QJsonArray tests = c.value(QStringLiteral("tests")).toArray();
            if (tests.isEmpty()) add(name, {}, QStringLiteral("unknown"), QStringLiteral("not compared with the base"));
            for (const QJsonValue& t : tests)
                add(name, t.toString(), QStringLiteral("unknown"), QStringLiteral("not compared with the base"));
        }
    }
    return out;
}

QJsonObject timingOf(const QJsonObject& last) {
    const qint64 wait = qint64(last.value(QStringLiteral("wait_ms")).toDouble());
    qint64 lock = 0, run = 0;
    QStringList locks;
    for (const QJsonValue& v : last.value(QStringLiteral("checks")).toArray()) {
        const QJsonObject c = v.toObject();
        const qint64 l = qint64(c.value(QStringLiteral("lock_wait_ms")).toDouble());
        const qint64 d = qint64(c.value(QStringLiteral("duration_ms")).toDouble());
        lock += l;
        run += c.contains(QStringLiteral("run_ms")) ? qint64(c.value(QStringLiteral("run_ms")).toDouble()) : qMax<qint64>(0, d - l);
        if (l > 0 && !str(c, "lock").isEmpty() && !locks.contains(str(c, "lock"))) locks << str(c, "lock");
    }
    QStringList parts;
    parts << QStringLiteral("waited %1 for its turn").arg(durationText(wait));
    if (lock > 0)
        parts << QStringLiteral("%1 for %2").arg(durationText(lock),
                                                 locks.isEmpty() ? QStringLiteral("a lock") : locks.join(QStringLiteral(", ")));
    parts << QStringLiteral("ran %1").arg(durationText(run));
    return {{QStringLiteral("wait_ms"), wait}, {QStringLiteral("lock_wait_ms"), lock}, {QStringLiteral("run_ms"), run},
            {QStringLiteral("text"), parts.join(QStringLiteral(" · "))}};
}

QString labelsOf(const QJsonArray& failures, const QString& kind) {
    QStringList out;
    for (const QJsonValue& v : failures) {
        const QJsonObject f = v.toObject();
        if (str(f, "class") != kind) continue;
        out << (str(f, "test").isEmpty() ? str(f, "check") : str(f, "check") + QStringLiteral(": ") + str(f, "test"));
    }
    return out.join(QStringLiteral(", "));
}

}  // namespace

QString durationText(qint64 ms) {
    if (ms < 1000) return QStringLiteral("%1ms").arg(qMax<qint64>(0, ms));
    const qint64 s = ms / 1000;
    if (s < 60) return QStringLiteral("%1s").arg(s);
    if (s < 3600) return QStringLiteral("%1m %2s").arg(s / 60).arg(s % 60);
    return QStringLiteral("%1h %2m").arg(s / 3600).arg((s % 3600) / 60);
}

QJsonObject checksExplain(const QJsonObject& item, const QJsonObject& last, int attempts, const QJsonObject& facts) {
    const QString state = str(item, "state");
    const QString checks = str(item, "checks");
    const bool reviewing = str(item, "agent_review") == QLatin1String("reviewing");
    const QString baseCommit = str(item, "base_commit");
    QJsonObject out;
    QJsonObject next{{QStringLiteral("action"), QStringLiteral("none")}, {QStringLiteral("enabled"), true}};
    auto say = [&](const QString& status, const QString& tone, const QString& headline, const QString& reason) {
        out[QStringLiteral("status")] = status;
        out[QStringLiteral("tone")] = tone;
        out[QStringLiteral("headline")] = headline;
        out[QStringLiteral("reason")] = reason;
    };
    auto setNext = [&](const QString& action, const QString& text, const QString& label = {}) {
        next = {{QStringLiteral("action"), action}, {QStringLiteral("text"), text}, {QStringLiteral("enabled"), true}};
        if (!label.isEmpty()) next[QStringLiteral("label")] = label;
    };

    // What the last attempt was for, and whether that's the branch now.
    const QJsonObject evidence = last.value(QStringLiteral("evidence")).toObject();
    const QString revision = str(evidence, "revision");
    const QString head = str(facts, "head");
    std::optional<bool> current;
    if (!last.isEmpty() && !head.isEmpty() && !revision.isEmpty()) current = revision == head;
    const QString outcome = str(last, "outcome");

    // Facts that decide what's safe.
    const bool worktree = facts.value(QStringLiteral("worktree")).toBool(true);
    const QJsonArray dirty = facts.value(QStringLiteral("dirty")).toArray();
    const bool workerPane = facts.value(QStringLiteral("worker_pane")).toBool(true);
    const bool updating = facts.value(QStringLiteral("updating")).toBool();

    QJsonArray failures = failuresOf(last);
    QJsonObject counts;
    for (const QString& k : kClasses) counts[k] = 0;
    for (const QJsonValue& v : failures) {
        const QString k = str(v.toObject(), "class");
        counts[k] = counts.value(k).toInt() + 1;
    }

    // Recheck: the checks again on the worktree as it is. Safe when it
    // changes nothing and its result can stand for the commit: yours to
    // decide (in review, no agent reviewing), its worker's pane there to run
    // them in, its worktree there and clean.
    QString recheckWhy;
    if (state != QLatin1String("review")) recheckWhy = QStringLiteral("only for an item in review");
    else if (reviewing) recheckWhy = QStringLiteral("the agent is reviewing it");
    else if (updating) recheckWhy = QStringLiteral("an update onto its base is under way");
    else if (!worktree) recheckWhy = QStringLiteral("its worktree is gone");
    else if (!workerPane) recheckWhy = QStringLiteral("its worker's pane is gone, and the checks run there: resume it first");
    else if (!dirty.isEmpty())
        recheckWhy = QStringLiteral("its worktree has uncommitted changes (%1): a result wouldn't stand for its commit")
                         .arg(dirty.first().toString() + (dirty.size() > 1 ? QStringLiteral(" and %1 more").arg(dirty.size() - 1) : QString()));
    else if (checks == QLatin1String("pass") && current.value_or(true))
        recheckWhy = QStringLiteral("its checks pass for its commit");
    else if (checks.isEmpty() || checks == QLatin1String("none")) recheckWhy = QStringLiteral("nothing to check again");
    QJsonObject recheck{{QStringLiteral("safe"), recheckWhy.isEmpty()}};
    if (!recheckWhy.isEmpty()) recheck[QStringLiteral("why")] = recheckWhy;

    // Update onto the base branch where it is now, and recheck: offered when
    // a failure fails on the pinned base too (or couldn't be told apart) and
    // the base branch has moved on from it, which may hold the fix. Never
    // done by itself: you press it, with what you were shown.
    QJsonObject update{{QStringLiteral("offered"), false}};
    const QJsonObject up = facts.value(QStringLiteral("upstream")).toObject();
    const int ahead = up.value(QStringLiteral("ahead")).toInt(-1);
    const bool baseFailures = counts.value(QStringLiteral("baseline")).toInt() > 0 ||
                              outcome == QLatin1String("not_new") || outcome == QLatin1String("unknown");
    if (state == QLatin1String("review") && checks == QLatin1String("fail") && baseFailures && !baseCommit.isEmpty() &&
        !up.isEmpty() && ahead > 0 && up.value(QStringLiteral("contains_base")).toBool()) {
        const QString branch = str(up, "branch");
        update = {{QStringLiteral("offered"), true},
                  {QStringLiteral("branch"), branch},
                  {QStringLiteral("from"), baseCommit},
                  {QStringLiteral("onto"), str(up, "commit")},
                  {QStringLiteral("ahead"), ahead},
                  {QStringLiteral("expect_head"), head},
                  {QStringLiteral("expect_onto"), str(up, "commit")},
                  {QStringLiteral("label"), QStringLiteral("Update onto %1 and recheck").arg(branch)}};
        QString whyNot;
        const QJsonArray builds = facts.value(QStringLiteral("builds_on")).toArray();
        if (reviewing) whyNot = QStringLiteral("the agent is reviewing it");
        else if (updating) whyNot = QStringLiteral("an update is under way");
        else if (!str(item, "pr_url").isEmpty())
            whyNot = QStringLiteral("it has a PR: update the PR's branch there, not under it");
        else if (!builds.isEmpty())
            whyNot = QStringLiteral("%1 started on its branch already: updating it would leave %2 behind")
                         .arg(builds.first().toString(), builds.size() == 1 ? QStringLiteral("it") : QStringLiteral("them"));
        else if (!worktree) whyNot = QStringLiteral("its worktree is gone");
        else if (!dirty.isEmpty())
            whyNot = QStringLiteral("its worktree has uncommitted changes (%1): commit or remove them first; Cortland "
                                    "never discards them")
                         .arg(dirty.first().toString() + (dirty.size() > 1 ? QStringLiteral(" and %1 more").arg(dirty.size() - 1) : QString()));
        else if (!workerPane) whyNot = QStringLiteral("its worker's pane is gone, and the checks run there: resume it first");
        else if (head.isEmpty()) whyNot = QStringLiteral("its branch's commit isn't known");
        update[QStringLiteral("enabled")] = whyNot.isEmpty();
        if (!whyNot.isEmpty()) update[QStringLiteral("why_not")] = whyNot;
    }

    const QString baseText = baseCommit.isEmpty() ? QStringLiteral("(none pinned)") : shortSha(baseCommit);
    const QString upNote =
        update.value(QStringLiteral("offered")).toBool()
            ? QStringLiteral(" %1 has %2 since the pinned base; one may fix what fails there.")
                  .arg(str(up, "branch"), plural(ahead, QStringLiteral("new commit"), QStringLiteral("new commits")))
            : QString();

    if (state == QLatin1String("checking")) {
        const QString waiting = str(item, "waiting");
        if (item.value(QStringLiteral("waits_for_window")).toBool()) {
            say(QStringLiteral("waiting"), QStringLiteral("sub"), QStringLiteral("Checks wait for a window"),
                QStringLiteral("No Cortland window is open to run them."));
            setNext(QStringLiteral("wait"), QStringLiteral("They start by themselves once a Cortland window is open."));
        } else if (!waiting.isEmpty()) {
            say(QStringLiteral("waiting"), QStringLiteral("sub"), QStringLiteral("Checks wait their turn"),
                waiting.left(1).toUpper() + waiting.mid(1) + QLatin1Char('.'));
            setNext(QStringLiteral("wait"), QStringLiteral("Nothing to do: they start when the checks before them end."));
        } else {
            say(QStringLiteral("running"), QStringLiteral("sub"), QStringLiteral("Checks running"),
                QStringLiteral("The checks run on the reported work (and, if they fail, on the pinned base %1 to tell "
                               "what's new).")
                    .arg(baseText));
            setNext(QStringLiteral("wait"), QStringLiteral("Nothing to do yet."));
        }
        failures = {};
    } else if (checks == QLatin1String("none")) {
        say(QStringLiteral("none"), QStringLiteral("sub"), QStringLiteral("No checks in this repo"),
            QStringLiteral("The repository has no checks: the review reads the report alone."));
    } else if (checks.isEmpty()) {
        // Not checked yet, or not since it went back to the worker (sent
        // back, resumed): an earlier attempt isn't about the work now.
        say(QStringLiteral("unchecked"), QStringLiteral("sub"),
            last.isEmpty() ? QStringLiteral("Not checked yet") : QStringLiteral("Not checked since it went back to the worker"),
            last.isEmpty() ? QStringLiteral("The checks run when the worker reports.")
                           : QStringLiteral("The checks run again when the worker reports; attempt %1 (%2) was before that.")
                                 .arg(last.value(QStringLiteral("n")).toInt(attempts))
                                 .arg(outcome));
        failures = {};
        if (state == QLatin1String("running")) setNext(QStringLiteral("wait"), QStringLiteral("The worker is at work."));
    } else if (last.isEmpty()) {
        // Checks from before attempts were kept: only the item's own words.
        const bool pass = checks == QLatin1String("pass");
        say(checks, pass ? QStringLiteral("done") : QStringLiteral("danger"),
            pass ? QStringLiteral("Checks pass") : QStringLiteral("Checks failed"),
            pass ? QStringLiteral("All checks passed.")
                 : (str(item, "checks_detail").isEmpty() ? QStringLiteral("Checks failed.") : str(item, "checks_detail")));
        if (!pass && recheck.value(QStringLiteral("safe")).toBool())
            setNext(QStringLiteral("recheck"), QStringLiteral("Run the checks again: no attempt of them is kept to explain it."),
                    QStringLiteral("Recheck"));
    } else if (outcome == QLatin1String("pass")) {
        if (current.value_or(true)) {
            say(QStringLiteral("pass"), QStringLiteral("done"), QStringLiteral("Checks pass"),
                QStringLiteral("Every check passed on %1, the branch as it is.").arg(shortSha(revision)));
            out[QStringLiteral("cleared")] = true;
        } else {
            say(QStringLiteral("pass"), QStringLiteral("needs"), QStringLiteral("Checks passed on an earlier commit"),
                QStringLiteral("They passed on %1; the branch is at %2 now, which wasn't checked.")
                    .arg(shortSha(revision), shortSha(head)));
            if (recheck.value(QStringLiteral("safe")).toBool())
                setNext(QStringLiteral("recheck"), QStringLiteral("Check the branch as it is now."), QStringLiteral("Recheck"));
            else
                setNext(QStringLiteral("review"), QStringLiteral("Look at what changed since."));
        }
    } else if (outcome == QLatin1String("fail")) {
        const QString fresh = labelsOf(failures, QStringLiteral("regression"));
        const int n = counts.value(QStringLiteral("regression")).toInt();
        const int rest = int(failures.size()) - n;
        say(QStringLiteral("fail"), QStringLiteral("danger"),
            QStringLiteral("%1 against the base").arg(plural(n, QStringLiteral("new failure"), QStringLiteral("new failures"))),
            QStringLiteral("%1 %2 here and %3 on the pinned base %4.%5")
                .arg(fresh, n == 1 ? QStringLiteral("fails") : QStringLiteral("fail"),
                     n == 1 ? QStringLiteral("passes") : QStringLiteral("pass"), baseText,
                     rest > 0 ? QStringLiteral(" %1 kept for review, not sent.").arg(plural(rest, QStringLiteral("other failure"),
                                                                                           QStringLiteral("other failures")))
                              : QString()));
        if (state == QLatin1String("running"))
            setNext(QStringLiteral("worker"), QStringLiteral("The worker has the new failures (its automatic round)."));
        else
            setNext(QStringLiteral("review"),
                    QStringLiteral("The automatic round is used: send it back with what to fix, or retry or drop it."));
    } else if (outcome == QLatin1String("not_new") || outcome == QLatin1String("unknown")) {
        const QString old = labelsOf(failures, QStringLiteral("baseline"));
        const QString unknown = labelsOf(failures, QStringLiteral("unknown"));
        const QString why = last.value(QStringLiteral("baseline")).toObject().value(QStringLiteral("why")).toString();
        QStringList parts;
        if (!old.isEmpty()) parts << QStringLiteral("%1 fails on the pinned base %2 too, so it isn't this change's.").arg(old, baseText);
        if (!unknown.isEmpty())
            parts << QStringLiteral("%1 couldn't be compared%2.").arg(unknown, why.isEmpty() ? QString() : QStringLiteral(": ") + why);
        if (const QString flaky = labelsOf(failures, QStringLiteral("intermittent")); !flaky.isEmpty())
            parts << QStringLiteral("%1 passed when run again alone.").arg(flaky);
        if (const QString env = labelsOf(failures, QStringLiteral("environment")); !env.isEmpty())
            parts << QStringLiteral("%1 never finished.").arg(env);
        parts << QStringLiteral("Nothing went to the worker.");
        say(outcome, QStringLiteral("needs"),
            outcome == QLatin1String("not_new") ? QStringLiteral("Checks failed: nothing new against the base")
                                                : QStringLiteral("Checks failed: can't tell what's new"),
            parts.join(QLatin1Char(' ')) + upNote);
        if (update.value(QStringLiteral("offered")).toBool()) {
            setNext(QStringLiteral("update_recheck"),
                    QStringLiteral("Update the branch onto %1 (%2) and run the checks again; a conflict or uncommitted "
                                   "change stops it with nothing changed.")
                        .arg(str(up, "branch"), shortSha(str(up, "commit"))),
                    str(update, "label"));
            if (!update.value(QStringLiteral("enabled")).toBool()) {
                next[QStringLiteral("enabled")] = false;
                next[QStringLiteral("why_not")] = str(update, "why_not");
            }
        } else {
            setNext(QStringLiteral("review"),
                    QStringLiteral("Yours: accept it knowing these fail, send it back, or retry it. It isn't green."));
        }
    } else if (outcome == QLatin1String("intermittent") || outcome == QLatin1String("waited") ||
               outcome == QLatin1String("stale") || outcome == QLatin1String("couldnt_run")) {
        QString headline, reason;
        if (outcome == QLatin1String("intermittent")) {
            headline = QStringLiteral("Checks failed: suspected intermittent");
            reason = QStringLiteral("%1 failed in the full run and passed when run again alone: evidence of a flaky "
                                    "test, never a pass. Nothing went to the worker.")
                         .arg(labelsOf(failures, QStringLiteral("intermittent")));
        } else if (outcome == QLatin1String("waited")) {
            headline = QStringLiteral("Checks couldn't finish: the checkout was busy");
            reason = QStringLiteral("%1. Not the code: nothing went to the worker.")
                         .arg(labelsOf(failures, QStringLiteral("environment")).isEmpty()
                                  ? QStringLiteral("A lock wait gave up")
                                  : str(failures.first().toObject(), "why"));
        } else if (outcome == QLatin1String("stale")) {
            headline = QStringLiteral("Checks' result is stale");
            reason = QStringLiteral("The worktree changed while they ran (%1 to %2): the result is for neither, so it "
                                    "wasn't used.")
                         .arg(shortSha(revision), shortSha(str(evidence, "revision_after")));
            failures = {};
        } else {
            headline = QStringLiteral("Checks couldn't run");
            reason = QStringLiteral("%1. Not the worker's to fix.").arg(str(last, "error").isEmpty() ? str(item, "checks_detail")
                                                                                                   : str(last, "error"));
            failures = {};
        }
        say(outcome, outcome == QLatin1String("intermittent") ? QStringLiteral("needs") : QStringLiteral("blocked"),
            headline, reason);
        if (recheck.value(QStringLiteral("safe")).toBool())
            setNext(QStringLiteral("recheck"),
                    QStringLiteral("Run every check again; only a full pass of the branch as it is clears this."),
                    QStringLiteral("Recheck"));
        else
            setNext(QStringLiteral("review"), QStringLiteral("Yours: %1.").arg(recheckWhy.isEmpty() ? QStringLiteral("decide")
                                                                                                 : QStringLiteral("no recheck now, ") + recheckWhy));
    } else {
        say(outcome.isEmpty() ? checks : outcome, QStringLiteral("sub"), QStringLiteral("Checks: %1").arg(outcome),
            str(item, "checks_detail"));
    }
    // A pass needs nothing; anything else not passing isn't cleared.
    if (!out.contains(QStringLiteral("cleared"))) out[QStringLiteral("cleared")] = false;
    if (str(next, "text").isEmpty() && str(next, "action") == QLatin1String("none"))
        next[QStringLiteral("text")] = QStringLiteral("Nothing to do here.");

    out[QStringLiteral("next")] = next;
    out[QStringLiteral("failures")] = failures;
    out[QStringLiteral("counts")] = counts;
    out[QStringLiteral("recheck")] = recheck;
    out[QStringLiteral("update")] = update;
    if (current) out[QStringLiteral("current")] = *current;
    if (!last.isEmpty() && state != QLatin1String("checking")) {
        out[QStringLiteral("timing")] = timingOf(last);
        QJsonObject a{{QStringLiteral("n"), last.value(QStringLiteral("n")).toInt(attempts)},
                      {QStringLiteral("of"), attempts},
                      {QStringLiteral("at"), str(last, "at")},
                      {QStringLiteral("outcome"), outcome}};
        if (!str(last, "trigger").isEmpty()) a[QStringLiteral("trigger")] = str(last, "trigger");
        if (!revision.isEmpty()) a[QStringLiteral("revision")] = revision;
        if (!str(last, "base_commit").isEmpty()) a[QStringLiteral("base_commit")] = str(last, "base_commit");
        out[QStringLiteral("attempt")] = a;
    }
    return out;
}

QString checksExplainText(const QString& id, const QJsonObject& e) {
    QString t = QStringLiteral("%1 · %2\n").arg(id, str(e, "headline"));
    auto line = [&](const QString& label, const QString& text) {
        if (!text.isEmpty()) t += QStringLiteral("  %1 %2\n").arg(label + QLatin1Char(':'), -9).arg(text);
    };
    line(QStringLiteral("why"), str(e, "reason"));
    line(QStringLiteral("time"), e.value(QStringLiteral("timing")).toObject().value(QStringLiteral("text")).toString());
    const QJsonArray failures = e.value(QStringLiteral("failures")).toArray();
    if (!failures.isEmpty()) {
        t += QStringLiteral("  failures:\n");
        for (const QJsonValue& v : failures) {
            const QJsonObject f = v.toObject();
            const QString what = str(f, "test").isEmpty() ? str(f, "check") : str(f, "check") + QStringLiteral(": ") + str(f, "test");
            t += QStringLiteral("    [%1] %2 — %3\n")
                     .arg(str(f, "class"), what, str(f, "why").isEmpty() ? str(f, "label") : str(f, "why"));
        }
    }
    const QJsonObject a = e.value(QStringLiteral("attempt")).toObject();
    if (!a.isEmpty()) {
        QString at = QStringLiteral("%1 of %2, %3").arg(a.value(QStringLiteral("n")).toInt()).arg(a.value(QStringLiteral("of")).toInt())
                         .arg(str(a, "outcome"));
        if (!str(a, "trigger").isEmpty()) at += QStringLiteral(" (%1)").arg(str(a, "trigger"));
        if (!str(a, "revision").isEmpty()) at += QStringLiteral(", commit %1").arg(shortSha(str(a, "revision")));
        if (!str(a, "base_commit").isEmpty()) at += QStringLiteral(", base %1").arg(shortSha(str(a, "base_commit")));
        if (e.contains(QStringLiteral("current")) && !e.value(QStringLiteral("current")).toBool())
            at += QStringLiteral(" (not the branch now)");
        line(QStringLiteral("attempt"), at + QStringLiteral(" · every attempt: queue show ") + id);
    }
    const QJsonObject n = e.value(QStringLiteral("next")).toObject();
    QString next = str(n, "text");
    if (!str(n, "label").isEmpty()) next = str(n, "label") + QStringLiteral(": ") + next;
    if (!n.value(QStringLiteral("enabled")).toBool(true)) next += QStringLiteral(" Not now: %1.").arg(str(n, "why_not"));
    else if (str(n, "action") == QLatin1String("recheck")) next += QStringLiteral(" (cortland-ctl queue recheck %1)").arg(id);
    else if (str(n, "action") == QLatin1String("update_recheck")) next += QStringLiteral(" (cortland-ctl queue update %1)").arg(id);
    line(QStringLiteral("next"), next);
    return t;
}

}  // namespace queue
