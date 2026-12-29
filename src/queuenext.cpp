// The next step from an integration view (queuenext.h; docs/queue.md, "The
// next step"): the one action the panel's card, the drawer and cortland-ctl
// offer for a stack's or loose item's accepted work, and why.

#include "queuenext.h"

#include <QDateTime>
#include <QHash>
#include <QJsonArray>
#include <QList>
#include <QSet>
#include <QStringList>

namespace queue {

namespace {

QString str(const QJsonObject& o, const char* k) { return o.value(QLatin1String(k)).toString(); }

QString short7(const QString& s) { return s.isEmpty() ? QStringLiteral("nothing") : s.left(7); }

// Where an item's accepted commit is, in words.
QString whereText(const QString& in, bool hasPr) {
    if (in == QLatin1String("merged")) return QStringLiteral("merged");
    if (in == QLatin1String("other_branch")) return QStringLiteral("merged into another branch");
    if (in == QLatin1String("on_pr")) return QStringLiteral("on the PR");
    if (in == QLatin1String("published")) return QStringLiteral("published, by Cortland's record");
    if (in == QLatin1String("no")) return hasPr ? QStringLiteral("not on the PR") : QStringLiteral("not published");
    if (in == QLatin1String("unknown")) return QStringLiteral("unknown");
    if (in == QLatin1String("not_accepted")) return QStringLiteral("not accepted yet");
    return in;
}

// What happened to checks GitHub cancelled or couldn't start, when none
// failed: a headline, and what more there is to say.
struct Stopped {
    QString headline, note;
};
Stopped stoppedText(const QList<QJsonObject>& stopped) {
    QSet<QString> systems;
    QStringList others;
    for (const QJsonObject& c : stopped) {
        if (str(c, "stopped") == QLatin1String("no_runner")) systems.insert(str(c, "runner"));
        else others << str(c, "name");
    }
    if (systems.isEmpty())
        return {QStringLiteral("CI was cancelled · %1").arg(others.value(0)) +
                    (others.size() > 1 ? QStringLiteral(" +%1").arg(others.size() - 1) : QString()), {}};
    const QString system = systems.size() == 1 ? *systems.cbegin() : QString();
    return {system.isEmpty() ? QStringLiteral("GitHub couldn't find a runner") : QStringLiteral("GitHub couldn't find a %1 runner").arg(system),
            others.isEmpty() ? QStringLiteral("Your tests never started. Nothing is wrong with the code.")
                             : QStringLiteral("Also cancelled: %1").arg(others.join(QStringLiteral(", ")))};
}

}  // namespace

QJsonObject fixAgentLine(const QJsonObject& agent, bool commits) {
    if (agent.isEmpty()) return {};
    const QString state = str(agent, "state");
    QJsonObject out{{QStringLiteral("state"), state}};
    if (state == QLatin1String("working")) {
        const QString doing = str(agent, "text");
        QString text = commits ? QStringLiteral("The fix's agent is still working") : QStringLiteral("An agent is fixing it");
        if (!doing.isEmpty() && !(commits && doing == QLatin1String("Working"))) text += QStringLiteral(" · ") + doing;
        out[QStringLiteral("text")] = text;
        out[QStringLiteral("tone")] = QStringLiteral("run");
    } else if (state == QLatin1String("waiting")) {
        if (commits && agent.value(QStringLiteral("ended")).toBool()) return {};
        out[QStringLiteral("text")] = QStringLiteral("The fix's agent is waiting for you");
        out[QStringLiteral("tone")] = QStringLiteral("needs");
    } else {
        return {{QStringLiteral("state"), QStringLiteral("unknown")}, {QStringLiteral("text"), QStringLiteral("An agent is open on this fix")},
                {QStringLiteral("tone"), QStringLiteral("sub")}};
    }
    if (const QString since = str(agent, "since"); !since.isEmpty()) out[QStringLiteral("since")] = since;
    return out;
}

QJsonObject nextStep(const QJsonObject& v, bool gh) {
    const QString status = str(v, "status");
    const QString next = str(v, "next_action");
    const QJsonObject pr = v.value(QStringLiteral("pr")).toObject();
    const QJsonObject base = v.value(QStringLiteral("base")).toObject();
    const bool hasPr = !str(pr, "url").isEmpty();
    const int number = pr.value(QStringLiteral("number")).toInt();
    const QString prLabel = number ? QStringLiteral("PR #%1").arg(number) : QStringLiteral("the PR");
    QJsonObject out{{QStringLiteral("status"), status}, {QStringLiteral("reason"), str(v, "reason")}};

    if (hasPr) {
        QJsonObject p{{QStringLiteral("label"), number ? QStringLiteral("PR #%1").arg(number) : QStringLiteral("PR")},
                      {QStringLiteral("url"), str(pr, "url")}};
        if (!str(pr, "branch").isEmpty()) p[QStringLiteral("branch")] = str(pr, "branch");
        if (!str(pr, "base").isEmpty()) p[QStringLiteral("onto")] = str(pr, "base");
        if (!str(pr, "state").isEmpty()) p[QStringLiteral("state")] = str(pr, "state");
        out[QStringLiteral("pr")] = p;
    }
    // Where Open PR aims: what the card shows is what the push must find.
    const QString onto = hasPr && !str(pr, "base").isEmpty() ? str(pr, "base") : str(base, "onto");
    if (!onto.isEmpty()) out[QStringLiteral("onto")] = onto;

    // What remains: every phase or fix whose accepted work isn't on the PR
    // or merged, accepted or not.
    QJsonArray remains;
    int missing = 0;  // of those, the ones its PR didn't have
    for (const QJsonValue& x : v.value(QStringLiteral("outstanding")).toArray()) {
        const QJsonObject o = x.toObject();
        const QString kind = str(o, "kind") == QLatin1String("fix") ? QStringLiteral("fix") : QStringLiteral("phase");
        QJsonObject r{{QStringLiteral("id"), str(o, "id")},
                      {QStringLiteral("kind"), kind},
                      {QStringLiteral("title"), str(o, "title")},
                      {QStringLiteral("in"), str(o, "in")}};
        if (!str(o, "why").isEmpty()) r[QStringLiteral("why")] = str(o, "why");
        QString line = str(o, "title").isEmpty() ? str(o, "id") : QStringLiteral("%1 · %2").arg(str(o, "id"), str(o, "title"));
        if (kind == QLatin1String("fix")) line += QStringLiteral(" (fix)");
        const bool elsewhere = str(o, "in") == QLatin1String("other_branch");
        if (!elsewhere) ++missing;
        line += QStringLiteral(": ") + ((elsewhere || str(o, "in") == QLatin1String("not_accepted")) && !str(o, "why").isEmpty()
                                            ? str(o, "why")
                                            : whereText(str(o, "in"), hasPr));
        r[QStringLiteral("line")] = line;
        remains << r;
    }
    out[QStringLiteral("remains")] = remains;
    auto accepted = [&](int n) { return n == 1 ? QStringLiteral("1 accepted item") : QStringLiteral("%1 accepted items").arg(n); };

    QString headline, tone, action, label, note;
    bool enabled = false, ciFailed = false, behind = false;
    QString rerunProblem;  // why GitHub refused to re-run a check
    if (status == QLatin1String("in_progress")) {
        headline = QStringLiteral("In progress");
        tone = QStringLiteral("sub");
    } else if (status == QLatin1String("waiting")) {
        // With a PR: it was merged, into a branch that isn't the default one.
        headline = hasPr ? QStringLiteral("%1 was merged into %2, not %3")
                               .arg(prLabel, str(pr, "base").isEmpty() ? QStringLiteral("an unknown branch") : str(pr, "base"),
                                    str(v.value(QStringLiteral("target")).toObject(), "branch"))
                         : QStringLiteral("Waiting for its base");
        tone = QStringLiteral("blocked");
    } else if (status == QLatin1String("not_published")) {
        headline = onto.isEmpty() ? QStringLiteral("Not on a PR yet") : QStringLiteral("Not on a PR yet · onto %1").arg(onto);
        tone = QStringLiteral("needs");
    } else if (status == QLatin1String("published")) {
        headline = QStringLiteral("%1 has everything accepted").arg(prLabel);
        tone = QStringLiteral("done");
    } else if (status == QLatin1String("outstanding")) {
        headline = next == QLatin1String("open_new_pr")
                       ? QStringLiteral("%1 merged without %2").arg(prLabel, accepted(missing))
                       : QStringLiteral("%1 is missing %2").arg(prLabel, accepted(missing));
        tone = next == QLatin1String("open_new_pr") ? QStringLiteral("blocked") : QStringLiteral("needs");
    } else if (status == QLatin1String("fix_commits")) {
        headline = str(v.value(QStringLiteral("fix")).toObject(), "text");
        tone = QStringLiteral("needs");
    } else if (status == QLatin1String("merged")) {
        headline = QStringLiteral("Merged");
        tone = QStringLiteral("done");
    } else if (status == QLatin1String("closed")) {
        headline = QStringLiteral("%1 was closed without merging").arg(prLabel);
        tone = QStringLiteral("blocked");
    } else if (status == QLatin1String("diverged")) {
        headline = QStringLiteral("%1 changed outside Cortland").arg(hasPr ? prLabel : QStringLiteral("Its branch"));
        tone = QStringLiteral("blocked");
    } else {
        headline = next == QLatin1String("retry")     ? QStringLiteral("No record of what was accepted")
                   : next == QLatin1String("refresh") ? QStringLiteral("Unknown until checked")
                                                      : QStringLiteral("Unknown: this repository can't tell");
        tone = QStringLiteral("blocked");
    }

    if (next == QLatin1String("open_pr")) {
        action = QStringLiteral("open_pr");
        label = QStringLiteral("Open PR");
        enabled = gh;
    } else if (next == QLatin1String("push_to_pr")) {
        const bool foreign = v.value(QStringLiteral("external_push")).toBool();
        action = foreign ? QStringLiteral("preview_push") : QStringLiteral("push_to_pr");
        label = foreign ? QStringLiteral("Preview update") : QStringLiteral("Update PR");
        enabled = gh;
        if (foreign) note = QStringLiteral("Someone else pushed to %1's branch: preview what's there before updating it").arg(prLabel);
    } else if (next == QLatin1String("refresh")) {
        action = QStringLiteral("refresh");
        label = QStringLiteral("Refresh");
        enabled = true;
    } else if (next == QLatin1String("none")) {
        action = hasPr ? QStringLiteral("view_pr") : QStringLiteral("none");
        if (hasPr) {
            label = QStringLiteral("View PR");
            enabled = true;
        }
    } else if (next == QLatin1String("wait")) {
        action = QStringLiteral("wait");
    } else if (next == QLatin1String("open_new_pr")) {
        action = QStringLiteral("open_new_pr");
        note = QStringLiteral("%1 is merged: Update PR can't add to it, and Cortland doesn't open a second PR for the same "
                              "work. Open a new PR for what remains yourself.")
                   .arg(prLabel);
    } else if (next == QLatin1String("retry")) {
        action = QStringLiteral("retry");
        note = QStringLiteral("Retry the item named, then accept it again: nothing is published without a recorded commit");
    } else if (next == QLatin1String("resolve")) {
        action = QStringLiteral("resolve");
        note = QStringLiteral("Cortland won't update it: look at %1 and origin yourself, then refresh")
                   .arg(hasPr ? prLabel : QStringLiteral("the branch"));
    } else {
        action = QStringLiteral("none");
    }
    // It conflicts with its target, so a push would open or leave a PR nobody
    // can merge: resolving that comes first (gh isn't needed for it).
    QJsonObject merge = v.value(QStringLiteral("candidate")).toObject();
    if (str(merge, "action") == QLatin1String("start_fix") &&
        (action == QLatin1String("open_pr") || action == QLatin1String("push_to_pr") || action == QLatin1String("preview_push"))) {
        headline = str(merge, "headline");
        tone = QStringLiteral("blocked");
        action = QStringLiteral("start_fix");
        label = str(merge, "label");
        enabled = true;
        note.clear();
    }
    // Its PR is open with everything accepted: one line says how that does on
    // GitHub, and the button is what to do about it. GitHub's checks count
    // only for the accepted commit, or that with its base merged in since:
    // just after a push it may still answer for the one before.
    if (status == QLatin1String("published")) {
        const QString into = onto.isEmpty() ? str(v.value(QStringLiteral("target")).toObject(), "branch") : onto;
        const QString head = str(pr, "head"), tried = str(merge, "state");
        const QString updated = str(v, "updated_head");
        const bool current =
            !head.isEmpty() && head == (updated.isEmpty() ? str(v.value(QStringLiteral("accepted")).toObject(), "commit") : updated);
        const QJsonObject ci = current ? pr.value(QStringLiteral("ci")).toObject() : QJsonObject();
        if (!ci.isEmpty()) out[QStringLiteral("ci")] = ci;
        const QString ciState = str(ci, "state"), github = str(pr, "merge_state");
        behind = github == QLatin1String("BEHIND") && (current || pr.value(QStringLiteral("updating")).toBool());
        // git's own try decides; GitHub's word where it couldn't.
        const bool conflict = tried == QLatin1String("conflict") ||
                              ((merge.isEmpty() || tried == QLatin1String("unknown")) && current &&
                               str(pr, "mergeable") == QLatin1String("CONFLICTING"));
        if (conflict) {
            headline = tried == QLatin1String("conflict") ? str(merge, "headline") : QStringLiteral("Conflict with %1").arg(into);
            tone = QStringLiteral("blocked");
            action = QStringLiteral("start_fix");
            label = QStringLiteral("Fix with an agent");
        } else if (ciState == QLatin1String("fail")) {
            // Those GitHub stopped say nothing of the code: one that failed comes first.
            QStringList failed;
            QList<QJsonObject> stopped;
            for (const QJsonValue& x : ci.value(QStringLiteral("checks")).toArray()) {
                const QJsonObject c = x.toObject();
                if (str(c, "state") != QLatin1String("fail")) continue;
                if (str(c, "stopped").isEmpty()) failed << str(c, "name");
                else stopped << c;
                if (rerunProblem.isEmpty() && !str(c, "rerun_error").isEmpty())
                    rerunProblem = QStringLiteral("Re-run CI failed: %1").arg(str(c, "rerun_error"));
            }
            tone = QStringLiteral("blocked");
            enabled = gh;
            if (failed.isEmpty() && !stopped.isEmpty()) {
                const Stopped s = stoppedText(stopped);
                headline = s.headline;
                note = s.note;
                action = QStringLiteral("rerun_ci");
                label = QStringLiteral("Re-run CI");
            } else {
                ciFailed = true;
                headline = QStringLiteral("CI failed · %1").arg(failed.value(0));
                if (failed.size() > 1) headline += QStringLiteral(" +%1").arg(failed.size() - 1);
                action = QStringLiteral("start_fix");
                label = QStringLiteral("Fix with an agent");
                if (github == QLatin1String("BEHIND") && !into.isEmpty())
                    note = QStringLiteral("%1 has moved since this run and may have fixed it already: try updating %2's branch from %1 first")
                               .arg(into, prLabel);
            }
        } else if (ciState == QLatin1String("pending")) {
            headline = QStringLiteral("CI running");
            tone = QStringLiteral("run");
        } else if (ciState == QLatin1String("pass")) {
            headline = QStringLiteral("All checks passed · %1")
                           .arg(github == QLatin1String("BLOCKED")  ? QStringLiteral("GitHub blocks the merge")
                                : github == QLatin1String("BEHIND") ? QStringLiteral("Behind %1").arg(into)
                                : github == QLatin1String("DRAFT")  ? QStringLiteral("Draft")
                                                                    : QStringLiteral("Ready to merge"));
        }
    }
    // The fix's agent is open already: that's where to go, from here and from
    // the merge's own button.
    if (const QString pane = str(v, "fix_pane"); !pane.isEmpty()) {
        const QString go = QStringLiteral("go_to_agent"), goLabel = QStringLiteral("Go to agent");
        if (action == QLatin1String("start_fix")) {
            action = go;
            label = goLabel;
            enabled = true;
            out[QStringLiteral("pane")] = pane;
        }
        if (str(merge, "action") == QLatin1String("start_fix")) {
            merge[QStringLiteral("action")] = go;
            merge[QStringLiteral("label")] = goLabel;
            merge[QStringLiteral("pane")] = pane;
        }
        // Not once there's nothing for it to fix.
        const bool fixing = action == go || str(merge, "action") == go;
        if (fixing || status == QLatin1String("fix_commits")) {
            QJsonObject agent = v.value(QStringLiteral("fix_agent")).toObject();
            if (agent.isEmpty()) agent[QStringLiteral("state")] = QStringLiteral("unknown");  // an older cortlandd
            out[QStringLiteral("agent")] = fixAgentLine(agent, !fixing);
        }
    }
    // A conflict needs no gh to be fixed; a failed check does.
    if ((action == QLatin1String("open_pr") || action == QLatin1String("push_to_pr") ||
         action == QLatin1String("preview_push") || action == QLatin1String("rerun_ci") ||
         (action == QLatin1String("start_fix") && !enabled)) && !gh)
        note = (action == QLatin1String("rerun_ci") && !note.isEmpty() ? note + QLatin1Char(' ') : QString()) +
               QStringLiteral("%1 needs the GitHub CLI (gh) on cortlandd's PATH").arg(label);
    // cortlandd is publishing it now (any window's click): nothing to click
    // until it ends. A failure nobody was told of stays until the next try.
    if (v.value(QStringLiteral("publishing")).toBool()) {
        action = QStringLiteral("publishing");
        label = hasPr ? QStringLiteral("Updating PR\u2026") : QStringLiteral("Opening PR\u2026");
        enabled = false;
        note = QStringLiteral("Cortland is pushing the branch and asking GitHub. This shows the PR when it's done");
    } else if (enabled && action != QLatin1String("view_pr") && !str(v, "publish_error").isEmpty()) {
        out[QStringLiteral("problem")] = QStringLiteral("The last try failed: %1").arg(str(v, "publish_error"));
    }
    if (action == QLatin1String("rerun_ci")) {
        if (rerunProblem.isEmpty()) out.remove(QStringLiteral("problem"));
        else out[QStringLiteral("problem")] = rerunProblem;
    }
    // A check that failed may only be flaky: you choose, and the fix comes first.
    if (ciFailed && action == QLatin1String("start_fix")) {
        QJsonObject also{{QStringLiteral("action"), QStringLiteral("rerun_ci")},
                         {QStringLiteral("label"), QStringLiteral("Re-run CI")},
                         {QStringLiteral("enabled"), gh}};
        if (!rerunProblem.isEmpty()) also[QStringLiteral("problem")] = rerunProblem;
        out[QStringLiteral("also")] = also;
    }
    // Not while an agent works on a fix: that couldn't be pushed over GitHub's merge.
    if (behind && gh && str(v, "fix_pane").isEmpty() && action != QLatin1String("publishing")) {
        const bool updating = pr.value(QStringLiteral("updating")).toBool();
        QJsonObject update{{QStringLiteral("action"), QStringLiteral("update_branch")},
                           {QStringLiteral("label"), updating ? QStringLiteral("Updating branch\u2026") : QStringLiteral("Update branch")},
                           {QStringLiteral("enabled"), !updating}};
        if (const QString why = str(pr, "update_error"); !why.isEmpty())
            update[QStringLiteral("problem")] = QStringLiteral("Update branch failed: %1").arg(why);
        out[QStringLiteral("update")] = update;
    }
    // What the update must still find when it runs.
    if (action == QLatin1String("open_pr") || action == QLatin1String("push_to_pr") ||
        action == QLatin1String("preview_push")) {
        // A fix's commits: the tip it's shown with is what gets accepted.
        const QString commit = status == QLatin1String("fix_commits") ? str(v.value(QStringLiteral("fix")).toObject(), "tip")
                                                                      : str(v.value(QStringLiteral("accepted")).toObject(), "commit");
        if (!commit.isEmpty()) out[QStringLiteral("expect_commit")] = commit;
        if (!onto.isEmpty()) out[QStringLiteral("expect_base")] = onto;
    }
    if (hasPr && (action == QLatin1String("view_pr") || status == QLatin1String("published") ||
                  status == QLatin1String("merged")))
        out[QStringLiteral("view_url")] = str(pr, "url");

    // Whether it merges into its target as both are now: apart from what's
    // accepted or on the PR (queuecandidate.h's candidateView).
    if (!merge.isEmpty()) out[QStringLiteral("merge")] = merge;
    out[QStringLiteral("headline")] = headline;
    out[QStringLiteral("tone")] = tone;
    out[QStringLiteral("action")] = action;
    out[QStringLiteral("label")] = label;
    out[QStringLiteral("enabled")] = enabled;
    if (!note.isEmpty()) out[QStringLiteral("note")] = note;
    return out;
}

QString integrationText(const QJsonObject& v, bool gh) {
    const QJsonObject n = nextStep(v, gh);
    const QString kind = str(v, "kind") == QLatin1String("loose") ? QStringLiteral("item") : QStringLiteral("stack");
    QString out = QStringLiteral("%1 (%2 %3): %4\n").arg(str(v, "title"), kind, str(v, "unit"), str(n, "headline"));
    auto line = [&out](const QString& key, const QString& text) {
        if (text.isEmpty()) return;
        out += QStringLiteral("  %1 %2\n").arg(key.isEmpty() ? QString() : key + QLatin1Char(':'), -10).arg(text);
    };
    line(QStringLiteral("Status"), str(v, "status"));
    const QJsonObject pr = v.value(QStringLiteral("pr")).toObject();
    if (!str(pr, "url").isEmpty()) {
        QStringList bits;
        if (!str(pr, "branch").isEmpty()) bits << QStringLiteral("head %1").arg(str(pr, "branch"));
        if (!str(pr, "base").isEmpty()) bits << QStringLiteral("onto %1").arg(str(pr, "base"));
        if (!str(pr, "state").isEmpty()) bits << str(pr, "state").toLower();
        const int number = pr.value(QStringLiteral("number")).toInt();
        line(QStringLiteral("PR"), QStringLiteral("%1%2%3")
                                       .arg(number ? QStringLiteral("#%1 ").arg(number) : QString(), str(pr, "url"),
                                            bits.isEmpty() ? QString() : QStringLiteral(" (%1)").arg(bits.join(QStringLiteral(", ")))));
    } else if (!str(n, "onto").isEmpty()) {
        line(QStringLiteral("PR"), QStringLiteral("none yet; Open PR goes onto %1").arg(str(n, "onto")));
    } else if (const QString waits = str(v.value(QStringLiteral("base")).toObject(), "waits"); !waits.isEmpty()) {
        line(QStringLiteral("PR"), QStringLiteral("none yet: %1").arg(waits));
    }
    if (const QJsonObject a = v.value(QStringLiteral("accepted")).toObject(); !a.isEmpty())
        line(QStringLiteral("Accepted"), QStringLiteral("%1 at %2 (%3)").arg(str(a, "branch"), short7(str(a, "commit")), str(a, "item")));
    if (const QJsonObject p = v.value(QStringLiteral("published")).toObject(); !p.isEmpty())
        line(QStringLiteral("Published"), str(p, "at").isEmpty() ? short7(str(p, "commit"))
                                                                 : QStringLiteral("%1 at %2").arg(short7(str(p, "commit")), str(p, "at")));
    if (v.contains(QStringLiteral("remote_head")))
        line(QStringLiteral("Origin"), QStringLiteral("%1 is at %2%3")
                                           .arg(str(pr, "branch"), short7(str(v, "remote_head")),
                                                v.value(QStringLiteral("external_push")).toBool()
                                                    ? QStringLiteral(" (pushed from elsewhere)")
                                                    : QString()));
    const QJsonArray remains = n.value(QStringLiteral("remains")).toArray();
    for (qsizetype i = 0; i < remains.size(); ++i)
        line(i == 0 ? QStringLiteral("Remains") : QString(), str(remains[i].toObject(), "line"));
    if (remains.isEmpty()) line(QStringLiteral("Remains"), QStringLiteral("nothing"));
    line(QStringLiteral("Why"), str(v, "reason"));
    const QJsonArray ci = n.value(QStringLiteral("ci")).toObject().value(QStringLiteral("checks")).toArray();
    for (qsizetype i = 0; i < ci.size(); ++i)
        line(i == 0 ? QStringLiteral("CI") : QString(),
             QStringLiteral("- %1: %2").arg(str(ci[i].toObject(), "name"), str(ci[i].toObject(), "summary")));
    if (const QJsonObject m = n.value(QStringLiteral("merge")).toObject(); !m.isEmpty()) {
        line(QStringLiteral("Merge"), str(m, "headline"));
        for (const QJsonValue& f : m.value(QStringLiteral("files")).toArray()) line(QString(), QStringLiteral("- ") + str(f.toObject(), "line"));
        for (const QJsonValue& c : m.value(QStringLiteral("checks")).toArray()) {
            const QString reason = str(c.toObject(), "reason");
            line(QString(), QStringLiteral("- %1: %2").arg(str(c.toObject(), "name"), reason.isEmpty() ? str(c.toObject(), "state") : reason));
        }
        line(QString(), str(m, "reason"));
        line(QString(), str(m, "expected"));
        line(QString(), str(m, "note"));
        const QString unit = str(v, "unit"), act = str(m, "action");
        if (act == QLatin1String("check")) line(QString(), QStringLiteral("%1: cortland-ctl queue check-merge %2").arg(str(m, "label"), unit));
        else if (act == QLatin1String("cancel")) line(QString(), QStringLiteral("%1: cortland-ctl queue check-merge %2 --cancel").arg(str(m, "label"), unit));
        else if (act == QLatin1String("refresh")) line(QString(), QStringLiteral("Refresh: cortland-ctl queue integration %1 --refresh").arg(unit));
        else if (act == QLatin1String("start_fix") || act == QLatin1String("go_to_agent"))
            line(QString(), QStringLiteral("%1: from its card in the Queue panel").arg(str(m, "label")));
    }
    const QString action = str(n, "action");
    QString nextText;
    if (action == QLatin1String("open_pr") || action == QLatin1String("push_to_pr") || action == QLatin1String("preview_push"))
        nextText = QStringLiteral("%1, from its card in the Queue panel (cortland-ctl doesn't publish)").arg(str(n, "label"));
    else if (action == QLatin1String("rerun_ci"))
        nextText = QStringLiteral("Re-run CI, from its card in the Queue panel (cortland-ctl doesn't re-run it)");
    else if (action == QLatin1String("start_fix") && n.contains(QStringLiteral("also")))
        nextText = QStringLiteral("Fix with an agent or Re-run CI, from its card in the Queue panel (nothing is pushed)");
    else if (action == QLatin1String("start_fix"))
        nextText = QStringLiteral("Fix with an agent, from its card in the Queue panel (nothing is pushed)");
    else if (action == QLatin1String("go_to_agent"))
        nextText = QStringLiteral("Go to agent, from its card in the Queue panel: its fix is under way in pane %1").arg(str(n, "pane"));
    else if (action == QLatin1String("refresh"))
        nextText = QStringLiteral("Refresh: cortland-ctl queue integration %1 --refresh").arg(str(v, "unit"));
    else if (action == QLatin1String("view_pr"))
        nextText = QStringLiteral("nothing to do (View PR: %1)").arg(str(pr, "url"));
    else if (action == QLatin1String("publishing"))
        nextText = QStringLiteral("wait: its PR is being opened or updated now");
    else if (action == QLatin1String("wait"))
        nextText = QStringLiteral("wait: %1").arg(str(v, "reason"));
    else if (action == QLatin1String("none"))
        nextText = QStringLiteral("nothing to do");
    else if (action == QLatin1String("open_new_pr"))
        nextText = QStringLiteral("a new PR for what remains, by hand (nothing is pushed)");
    else if (action == QLatin1String("retry"))
        nextText = QStringLiteral("retry the item named, then accept it again (nothing is pushed)");
    else
        nextText = QStringLiteral("resolve it by hand (nothing is pushed)");
    line(QStringLiteral("Next"), nextText);
    line(QString(), str(n, "note"));
    line(QString(), str(n, "problem"));
    line(QString(), str(n.value(QStringLiteral("also")).toObject(), "problem"));
    line(QString(), str(n.value(QStringLiteral("update")).toObject(), "problem"));
    const QJsonObject ev = v.value(QStringLiteral("evidence")).toObject();
    if (!ev.isEmpty()) {
        QString e = str(ev, "state");
        if (ev.contains(QStringLiteral("age_secs")))
            e += QStringLiteral(", checked %1 s ago").arg(qint64(ev.value(QStringLiteral("age_secs")).toDouble()));
        else if (e == QLatin1String("missing"))
            e += QStringLiteral(", not checked yet");
        if (!str(ev, "error").isEmpty()) e += QStringLiteral(": ") + str(ev, "error");
        line(QStringLiteral("Evidence"), e);
    }
    return out;
}

QString auditText(const QJsonObject& a) {
    QString out;
    const QJsonObject scope = a.value(QStringLiteral("scope")).toObject();
    const QString id = str(scope, "id");
    out += QStringLiteral("%1: %2\n").arg(id.isEmpty() ? QStringLiteral("Whole queue")
                                          : QStringLiteral("%1 (%2 %3)").arg(str(scope, "title"), str(scope, "kind"), id),
                                          str(a, "headline"));
    const QJsonObject target = a.value(QStringLiteral("target")).toObject(), ev = a.value(QStringLiteral("evidence")).toObject();
    out += QStringLiteral("  Target:   origin's %1 at %2\n")
               .arg(str(target, "branch"), str(target, "commit").isEmpty() ? QStringLiteral("an unknown commit") : str(target, "commit"));
    out += QStringLiteral("  Evidence: %1%2\n").arg(str(ev, "state"), str(ev, "checked_at").isEmpty() ? QString()
                                                                        : QStringLiteral(", checked ") + str(ev, "checked_at"));
    auto section = [&out](const QString& title, const QStringList& lines) {
        if (lines.isEmpty()) return;
        out += QStringLiteral("\n%1 (%2)\n").arg(title).arg(lines.size());
        for (const QString& l : lines) out += QStringLiteral("  %1\n").arg(l);
    };
    auto lines = [&a](const char* key, const char* field = "line", const QString& status = {}) {
        QStringList l;
        for (const QJsonValue& v : a.value(QLatin1String(key)).toArray())
            if (status.isEmpty() || str(v.toObject(), "status") == status) l << str(v.toObject(), field);
        return l;
    };
    section(QStringLiteral("Not landed"), lines("accepted", "line", QStringLiteral("absent")));
    section(QStringLiteral("Not found, no PR recorded"), lines("accepted", "line", QStringLiteral("no_record")));
    section(QStringLiteral("Can't be verified"), lines("accepted", "line", QStringLiteral("unverifiable")));
    section(QStringLiteral("Unknown"), lines("accepted", "line", QStringLiteral("unknown")));
    section(QStringLiteral("Records missing"), lines("gaps", "text"));
    section(QStringLiteral("Unresolved"), lines("unresolved"));
    section(QStringLiteral("Landed"), lines("accepted", "line", QStringLiteral("landed")));
    section(QStringLiteral("Left out"), lines("excluded"));
    section(QStringLiteral("PRs (having a commit isn't landing it)"), lines("prs"));
    section(QStringLiteral("No PR recorded"), lines("missing_prs"));
    QStringList next;
    for (const QJsonValue& v : a.value(QStringLiteral("next")).toArray()) {
        const QJsonObject o = v.toObject();
        next << str(o, "text");
        if (!str(o, "url").isEmpty()) next.last() += QStringLiteral("\n      ") + str(o, "url");
        if (!str(o, "command").isEmpty()) next.last() += QStringLiteral("\n      $ ") + str(o, "command");
    }
    section(QStringLiteral("Next, yours to do"), next);
    out += QStringLiteral("\n%1\n").arg(str(a, "note"));
    return out;
}

// ---- A timeline's current step ----

QString stepTime(qint64 ms) {
    const qint64 mins = qMax<qint64>(0, ms) / (60 * 1000);
    if (mins < 1) return QStringLiteral("<1m");
    if (mins < 60) return QStringLiteral("%1m").arg(mins);
    return QStringLiteral("%1h %2m").arg(mins / 60).arg(mins % 60, 2, 10, QLatin1Char('0'));
}

namespace {
qint64 msOf(const QString& iso) {
    QDateTime t = QDateTime::fromString(iso, Qt::ISODateWithMs);
    if (!t.isValid()) t = QDateTime::fromString(iso, Qt::ISODate);
    return t.isValid() ? t.toMSecsSinceEpoch() : 0;
}
// How long the step `now` has gone on; -1 when that isn't known.
qint64 ownTime(const QJsonObject& now, qint64 nowMs) {
    const qint64 since = msOf(str(now, "since"));
    return since ? qMax<qint64>(0, nowMs - since - qint64(now.value(QStringLiteral("less_ms")).toDouble())) : -1;
}
QString stepName(const QJsonObject& now) {
    const int round = now.value(QStringLiteral("round")).toInt();
    return round > 1 ? QStringLiteral("%1 · round %2").arg(str(now, "text")).arg(round) : str(now, "text");
}
}  // namespace

QString doingText(const QJsonObject& doing, qint64 nowMs) {
    const QString text = str(doing, "text");
    const qint64 since = msOf(str(doing, "since"));
    return text.isEmpty() || !since || nowMs - since < 60 * 1000 ? text : text + QStringLiteral(" · ") + stepTime(nowMs - since);
}

QString workForText(const QJsonObject& work, qint64 nowMs) {
    const QJsonObject on = work.value(QStringLiteral("for")).toObject();
    const QString as = str(on, "as"), id = str(on, "id"), title = str(on, "title");
    QString out;
    if (as == QLatin1String("fixing")) out = QStringLiteral("Fixing ");
    else if (as == QLatin1String("working")) out = QStringLiteral("Working on ");
    else if (as == QLatin1String("reviewing")) out = QStringLiteral("Reviewing ");
    else if (as == QLatin1String("leads")) out = QStringLiteral("Leads ");
    if (out.isEmpty() || id.isEmpty()) return {};
    out += id;
    if (const int more = on.value(QStringLiteral("more")).toInt(); more > 0) out += QStringLiteral(" and %1 more").arg(more);
    if (QString doing = doingText(work.value(QStringLiteral("worker")).toObject(), nowMs); !doing.isEmpty()) {
        doing[0] = doing[0].toLower();
        return out + QStringLiteral(" · its worker is ") + doing;
    }
    return title.isEmpty() || title == id ? out : out + QStringLiteral(" · ") + title;
}

QString stepLine(const QJsonObject& now, qint64 nowMs) {
    if (now.isEmpty()) return {};
    QString out = stepName(now);
    const qint64 own = ownTime(now, nowMs), began = msOf(str(now, "began"));
    if (own >= 0) out += QStringLiteral(" · ") + stepTime(own);
    // The first step's own time is all there is.
    if (began && (own < 0 || stepTime(nowMs - began) != stepTime(own)))
        out += (own < 0 ? QStringLiteral(" · %1 in all") : QStringLiteral(" (%1 in all)")).arg(stepTime(nowMs - began));
    return out;
}

QString stepHeadline(const QJsonObject& now, qint64 nowMs) {
    if (now.isEmpty()) return {};
    const qint64 began = msOf(str(now, "began"));
    return stepName(now) + (began ? QStringLiteral(" · %1 so far").arg(stepTime(nowMs - began)) : QString());
}

namespace {
// An open item in its one line: what the person has to do, else its step.
QString entryStatus(const QJsonObject& item, qint64 nowMs) {
    if (const QJsonObject needs = item.value(QStringLiteral("needs")).toObject(); !needs.isEmpty()) {
        const QString kind = str(needs, "kind");
        if (kind == QLatin1String("review")) return QStringLiteral("Needs your review");
        if (kind == QLatin1String("stale")) return QStringLiteral("Its base changed");
        if (kind == QLatin1String("prompt")) return QStringLiteral("Stopped at a prompt");
        if (kind == QLatin1String("sandbox")) return QStringLiteral("The sandbox denied something");
        if (kind == QLatin1String("limit")) return QStringLiteral("Stopped by a usage limit");
        if (kind == QLatin1String("api_error")) return QStringLiteral("Stopped by an API error");
        if (kind == QLatin1String("login")) return QStringLiteral("Not logged in");
        if (kind == QLatin1String("idle")) return QStringLiteral("Went idle without reporting");
        return QStringLiteral("Needs your answer");
    }
    if (item.contains(QStringLiteral("unsent"))) return QStringLiteral("A message to its agent wasn't confirmed");
    if (const QJsonObject now = item.value(QStringLiteral("step")).toObject(); !str(now, "text").isEmpty()) {
        const qint64 own = ownTime(now, nowMs);
        // A round says more than its time, and there's one line.
        return now.value(QStringLiteral("round")).toInt() > 1 || own < 0 ? stepName(now)
                                                                        : stepName(now) + QStringLiteral(" · ") + stepTime(own);
    }
    const QString state = str(item, "state");
    if (state == QLatin1String("checking")) return QStringLiteral("Checking");
    if (state == QLatin1String("review")) return QStringLiteral("Being reviewed");
    if (state == QLatin1String("blocked")) return QStringLiteral("With its lead");
    return QStringLiteral("Running");
}

// "less than a minute ago", "12m ago", "3h ago", "2 days ago".
QString agoText(qint64 ms) {
    const qint64 mins = qMax<qint64>(0, ms) / (60 * 1000);
    if (mins < 1) return QStringLiteral("less than a minute ago");
    if (mins < 60) return QStringLiteral("%1m ago").arg(mins);
    if (mins < 48 * 60) return QStringLiteral("%1h ago").arg(mins / 60);
    return QStringLiteral("%1 days ago").arg(mins / (24 * 60));
}

// More about an entry's next step than its status and button say.
QStringList moreAbout(const QJsonObject& next) {
    QStringList out;
    for (const char* k : {"reason", "note"})
        if (const QString s = str(next, k); !s.isEmpty()) out << s;
    return out;
}
// An entry's next step, without what the drawer has.
QJsonObject entryStep(QJsonObject next) {
    for (const char* k : {"merge", "remains", "ci"}) next.remove(QLatin1String(k));
    return next;
}

// Accepted work that waits for its PR, or needs the person on it
// (queue_overview's `ready`), as its entry in overviewList.
QJsonObject readyEntry(const QJsonObject& r, bool gh) {
    QJsonObject e{{QStringLiteral("id"), r[QStringLiteral("id")]}, {QStringLiteral("title"), r[QStringLiteral("title")]},
                  {QStringLiteral("status"), r.contains(QStringLiteral("pr")) ? QStringLiteral("Accepted, and its PR needs you")
                                                                              : QStringLiteral("Accepted, ready for a PR")},
                  {QStringLiteral("role"), QStringLiteral("needs")}, {QStringLiteral("action"), QStringLiteral("review")}};
    const QJsonObject integration = r.value(QStringLiteral("integration")).toObject();
    if (integration.isEmpty()) return e;  // not looked at yet, or an older cortlandd
    const QJsonObject next = nextStep(integration, gh), merge = next.value(QStringLiteral("merge")).toObject();
    if (str(next, "status") != QLatin1String("not_published")) e[QStringLiteral("status")] = str(next, "headline");
    else if (str(merge, "state") == QLatin1String("conflict")) e[QStringLiteral("status")] = str(merge, "headline");
    e[QStringLiteral("role")] = str(next, "tone");
    if (const QStringList tip = moreAbout(next); !tip.isEmpty()) e[QStringLiteral("tip")] = tip.join(QLatin1Char('\n'));
    // With no button on its card, Review opens it.
    if (!str(next, "label").isEmpty()) e[QStringLiteral("next")] = entryStep(next);
    return e;
}

// An open PR (queue_overview's `prs`) as its entry in overviewList.
QJsonObject prEntry(const QJsonObject& p, bool gh, qint64 nowMs) {
    const QJsonObject integration = p.value(QStringLiteral("integration")).toObject(), pr = p.value(QStringLiteral("pr")).toObject(),
                      known = p.value(QStringLiteral("known")).toObject();
    const int number = pr.value(QStringLiteral("number")).toInt();
    const QString label = number ? QStringLiteral("PR #%1").arg(number) : QStringLiteral("PR");
    const QJsonObject next = nextStep(integration, gh);
    // Known from before while it can't be asked about: what it said then,
    // with the step there is now.
    const QJsonObject said = known.isEmpty() ? next : nextStep(known.value(QStringLiteral("integration")).toObject(), gh);
    // The title has the number, as a card's first line does.
    QString status = str(said, "headline");
    if (number && status.startsWith(label + QLatin1Char(' '))) status = QStringLiteral("PR") + status.mid(label.size());
    const QString tone = str(said, "tone");
    QJsonObject about = next;
    if (const QString e = str(p, "error"); !e.isEmpty()) about[QStringLiteral("reason")] = QStringLiteral("Couldn't be checked: %1").arg(e);
    const QStringList tip = moreAbout(about);
    QJsonObject e{{QStringLiteral("id"), p[QStringLiteral("id")]},
                  {QStringLiteral("title"), QStringLiteral("%1 · %2").arg(label, str(p, "title"))},
                  {QStringLiteral("status"), status},
                  {QStringLiteral("role"), tone == QLatin1String("run") ? QStringLiteral("running") : tone},
                  {QStringLiteral("action"), QStringLiteral("pr")},
                  {QStringLiteral("next"), entryStep(next)},
                  {QStringLiteral("url"), str(pr, "url")}};
    if (!tip.isEmpty()) e[QStringLiteral("tip")] = tip.join(QLatin1Char('\n'));
    if (const qint64 at = msOf(str(known, "at"))) e[QStringLiteral("checked")] = QStringLiteral("Last checked %1").arg(agoText(nowMs - at));
    else if (!known.isEmpty()) e[QStringLiteral("checked")] = QStringLiteral("Not checked lately");
    return e;
}
}  // namespace

QJsonArray overviewList(const QJsonObject& overview, qint64 nowMs) {
    QJsonArray out;
    const bool gh = overview.value(QStringLiteral("gh")).toBool(true);
    for (const QJsonValue& v : overview.value(QStringLiteral("repos")).toArray()) {
        const QJsonObject repo = v.toObject();
        QJsonArray entries, prs;
        QSet<QString> withPr;  // units an open PR's entry stands for
        for (const QJsonValue& p : repo.value(QStringLiteral("prs")).toArray()) {
            prs << prEntry(p.toObject(), gh, nowMs);
            withPr.insert(str(p.toObject(), "id"));
        }
        for (const QJsonValue& p : repo.value(QStringLiteral("proposals")).toArray())
            entries << QJsonObject{{QStringLiteral("id"), p[QStringLiteral("id")]}, {QStringLiteral("title"), p[QStringLiteral("title")]},
                                   {QStringLiteral("status"), QStringLiteral("A proposed plan")},
                                   {QStringLiteral("role"), QStringLiteral("needs")}, {QStringLiteral("action"), QStringLiteral("plan")}};
        const QJsonArray items = repo.value(QStringLiteral("items")).toArray();
        auto moves = [](const QJsonObject& it) {
            const QString state = str(it, "state");
            return it.contains(QStringLiteral("needs")) || it.contains(QStringLiteral("unsent")) ||
                   (state != QLatin1String("draft") && state != QLatin1String("ready"));
        };
        auto stackOf = [](const QJsonObject& it) { return str(it.value(QStringLiteral("stack")).toObject(), "id"); };
        // Each stack's entry: its first item that needs the person, else its
        // first at work.
        QHash<QString, QString> shownOf;
        for (const bool needing : {true, false})
            for (const QJsonValue& i : items) {
                const QJsonObject it = i.toObject();
                const QString stack = stackOf(it);
                if (!stack.isEmpty() && !shownOf.contains(stack) && moves(it) && (!needing || it.contains(QStringLiteral("needs"))))
                    shownOf.insert(stack, str(it, "id"));
            }
        for (const QJsonValue& r : repo.value(QStringLiteral("ready")).toArray()) {
            if (shownOf.contains(str(r.toObject(), "id")) || withPr.contains(str(r.toObject(), "id"))) continue;
            entries << readyEntry(r.toObject(), gh);
        }
        for (const QJsonValue& p : std::as_const(prs)) entries << p;
        int waiting = 0, drafts = 0;
        for (const QJsonValue& i : items) {
            const QJsonObject it = i.toObject();
            const QString stack = stackOf(it), id = str(it, "id");
            if (shownOf.contains(stack) && shownOf.value(stack) != id) continue;  // its stack's entry stands for it
            if (!moves(it)) {
                ++(str(it, "state") == QLatin1String("draft") ? drafts : waiting);
                continue;
            }
            const bool needs = it.contains(QStringLiteral("needs"));
            const bool blocked = needs && str(it, "state") == QLatin1String("blocked");
            const bool unsent = !needs && it.contains(QStringLiteral("unsent"));
            QJsonObject e{{QStringLiteral("id"), id}, {QStringLiteral("title"), str(it, "title")},
                          {QStringLiteral("status"), entryStatus(it, nowMs)},
                          {QStringLiteral("role"), blocked || unsent ? QStringLiteral("blocked")
                                                   : needs           ? QStringLiteral("needs")
                                                                     : QStringLiteral("running")}};
            if (needs) e[QStringLiteral("action")] = blocked ? QStringLiteral("answer") : QStringLiteral("review");
            if (const QJsonObject phase = it.value(QStringLiteral("phase")).toObject(); !phase.isEmpty())
                e[QStringLiteral("count")] = QStringLiteral("%1 of %2")
                                                 .arg(phase.value(QStringLiteral("number")).toInt())
                                                 .arg(phase.value(QStringLiteral("total")).toInt());
            if (!stack.isEmpty()) e[QStringLiteral("stack")] = str(it.value(QStringLiteral("stack")).toObject(), "title");
            entries << e;
        }
        QJsonObject o{{QStringLiteral("root"), str(repo, "root")}, {QStringLiteral("label"), str(repo, "label")},
                      {QStringLiteral("entries"), entries}};
        QStringList idle;
        if (waiting) idle << QStringLiteral("%1 waiting").arg(waiting);
        if (drafts) idle << (drafts == 1 ? QStringLiteral("1 draft") : QStringLiteral("%1 drafts").arg(drafts));
        if (!idle.isEmpty()) o[QStringLiteral("idle")] = idle.join(QStringLiteral(" · "));
        out << o;
    }
    return out;
}

QString overviewText(const QJsonObject& overview, qint64 nowMs) {
    const QJsonArray repos = overview.value(QStringLiteral("repos")).toArray();
    const bool gh = overview.value(QStringLiteral("gh")).toBool(true);
    if (repos.isEmpty()) return QStringLiteral("Nothing is open in any repository's queue.\n");
    auto prText = [](const QJsonObject& pr) -> QString {
        if (pr.isEmpty()) return {};
        const int n = pr.value(QStringLiteral("number")).toInt();
        return n ? QStringLiteral(" · PR #%1").arg(n) : QStringLiteral(" · PR %1").arg(str(pr, "url"));
    };
    QString out;
    for (const QJsonValue& v : repos) {
        const QJsonObject repo = v.toObject(), runner = repo.value(QStringLiteral("runner")).toObject();
        const int needs = repo.value(QStringLiteral("needs_you")).toInt();
        if (!out.isEmpty()) out += QLatin1Char('\n');
        out += QStringLiteral("%1 · runner %2%3\n  %4\n")
                   .arg(str(repo, "label"),
                        !str(runner, "paused_why").isEmpty()                     ? QStringLiteral("paused")
                        : runner.value(QStringLiteral("running")).toBool() ? QStringLiteral("on")
                                                                           : QStringLiteral("off"),
                        needs == 0   ? QString()
                        : needs == 1 ? QStringLiteral(" · 1 needs you")
                                     : QStringLiteral(" · %1 need you").arg(needs),
                        str(repo, "root"));
        if (!str(runner, "paused_why").isEmpty()) out += QStringLiteral("  Paused: %1\n").arg(str(runner, "paused_why"));
        for (const QJsonValue& p : repo.value(QStringLiteral("proposals")).toArray())
            out += QStringLiteral("  %1  %2\n         Needs you: a proposed plan to look at\n")
                       .arg(str(p.toObject(), "id"), str(p.toObject(), "title"));
        QSet<QString> needing;
        for (const QJsonValue& r : repo.value(QStringLiteral("ready")).toArray()) needing.insert(str(r.toObject(), "id"));
        for (const QJsonValue& p : repo.value(QStringLiteral("prs")).toArray()) {
            const QJsonObject e = prEntry(p.toObject(), gh, nowMs);
            const QString id = str(e, "id"), checked = str(e, "checked");
            out += QStringLiteral("  %1  %2\n         %3%4%5\n")
                       .arg(id, str(e, "title"), needing.contains(id) ? QStringLiteral("Needs you: ") : QString(), str(e, "status"),
                            checked.isEmpty() ? QString() : QStringLiteral(" · ") + checked);
            needing.remove(id);
        }
        for (const QJsonValue& r : repo.value(QStringLiteral("ready")).toArray())
            if (needing.contains(str(r.toObject(), "id"))) out += QStringLiteral("  %1  %2%3\n         Needs you: %4\n")
                       .arg(str(r.toObject(), "id"), str(r.toObject(), "title"),
                            prText(r.toObject().value(QStringLiteral("pr")).toObject()),
                            r.toObject().contains(QStringLiteral("integration")) ? str(readyEntry(r.toObject(), gh), "status")
                                                                                 : str(r.toObject(), "text"));
        for (const QJsonValue& i : repo.value(QStringLiteral("items")).toArray()) {
            const QJsonObject it = i.toObject(), phase = it.value(QStringLiteral("phase")).toObject();
            QString line = QStringLiteral("  %1  %2").arg(str(it, "id"), str(it, "title"));
            if (const QJsonObject st = it.value(QStringLiteral("stack")).toObject(); !st.isEmpty()) {
                line += QStringLiteral(" · %1").arg(str(st, "title"));
                if (!phase.isEmpty())
                    line += QStringLiteral(", phase %1 of %2")
                                .arg(phase.value(QStringLiteral("number")).toInt())
                                .arg(phase.value(QStringLiteral("total")).toInt());
            }
            const QString step = stepLine(it.value(QStringLiteral("step")).toObject(), nowMs);
            QString state = str(it, "state");
            if (!state.isEmpty()) state[0] = state[0].toUpper();
            out += line + prText(it.value(QStringLiteral("pr")).toObject()) + QStringLiteral("\n         ") +
                   (step.isEmpty() ? state : step) + QLatin1Char('\n');
            if (const QJsonObject n = it.value(QStringLiteral("needs")).toObject(); !n.isEmpty())
                out += QStringLiteral("         Needs you: %1\n")
                           .arg(str(n, "text").isEmpty() ? str(n, "kind") : str(n, "text"));
        }
        for (const QJsonValue& e : repo.value(QStringLiteral("errors")).toArray())
            out += QStringLiteral("  Can't be read: %1\n").arg(e.toString());
    }
    return out;
}

}  // namespace queue
