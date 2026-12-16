// Merge readiness from git's and the checks' answers (queuecandidate.h;
// docs/queue.md, "Merge readiness").

#include "queuecandidate.h"

#include <QHash>
#include <QStringList>

#include <utility>

namespace queue {

namespace {

QString str(const QJsonObject& o, const char* k) { return o.value(QLatin1String(k)).toString(); }
QString sha7(const QString& s) { return s.isEmpty() ? QStringLiteral("nothing") : s.left(7); }

// git's conflict type ("CONFLICT (modify/delete)") in words; empty for one
// not known here, which git's own message explains.
QString conflictWhy(const QString& kind) {
    if (kind == QLatin1String("contents")) return QStringLiteral("both changed the same lines");
    if (kind == QLatin1String("add/add")) return QStringLiteral("both added it, differently");
    if (kind == QLatin1String("modify/delete")) return QStringLiteral("one changed it, the other deleted it");
    if (kind == QLatin1String("rename/delete")) return QStringLiteral("one renamed it, the other deleted it");
    if (kind == QLatin1String("rename/rename")) return QStringLiteral("both renamed it, differently");
    if (kind == QLatin1String("binary")) return QStringLiteral("both changed it, and git can't merge a binary file");
    return {};
}

}  // namespace

MergeTrial mergeTrialFrom(const QString& out, int exitCode, const QString& err) {
    MergeTrial t;
    const QStringList parts = out.split(QChar(u'\0'));
    if ((exitCode != 0 && exitCode != 1) || parts.value(0).trimmed().isEmpty()) {
        const QString why = err.trimmed().section(QLatin1Char('\n'), 0, 0);
        t.error = why.isEmpty() ? QStringLiteral("git merge-tree failed") : why;
        t.tooOld = exitCode == 129;  // git's own code for a command line it doesn't know
        return t;
    }
    t.ok = true;
    t.clean = exitCode == 0;
    if (t.clean) {
        t.tree = parts.value(0).trimmed();
        return t;
    }
    // <tree> NUL <file> NUL … NUL (an empty one ends them), then messages:
    // <how many paths> NUL <path> NUL … <type> NUL <text> NUL.
    QStringList paths;
    qsizetype i = 1;
    for (; i < parts.size() && !parts[i].isEmpty(); ++i)
        if (!paths.contains(parts[i])) paths << parts[i];
    ++i;
    QHash<QString, QString> kinds, texts;
    while (i < parts.size()) {
        bool number = false;
        const int n = parts[i].trimmed().toInt(&number);
        if (!number || n < 0 || i + n + 2 >= parts.size()) break;
        const QStringList about = parts.mid(i + 1, n);
        const QString type = parts[i + n + 1], text = parts[i + n + 2].trimmed();
        i += n + 3;
        if (!type.startsWith(QLatin1String("CONFLICT"))) continue;
        const QString kind = type.section(QLatin1Char('('), 1).section(QLatin1Char(')'), 0, 0);
        for (const QString& p : about) {
            if (kinds.contains(p)) continue;
            kinds.insert(p, kind);
            texts.insert(p, text);
        }
    }
    for (const QString& p : std::as_const(paths)) {
        const QString kind = kinds.value(p);
        QString why = conflictWhy(kind);
        if (why.isEmpty()) why = texts.value(p);
        if (why.isEmpty()) why = QStringLiteral("git couldn't merge it");
        QJsonObject f{{QStringLiteral("path"), p}, {QStringLiteral("why"), why}};
        if (!kind.isEmpty()) f[QStringLiteral("kind")] = kind;
        t.files << f;
    }
    return t;
}

QString conflictLine(const QJsonObject& f, const QString& targetBranch) {
    QString line = QStringLiteral("%1: %2").arg(str(f, "path"), str(f, "why"));
    auto side = [&](const char* key, const QString& name) {
        QStringList commits;
        for (const QJsonValue& c : f.value(QLatin1String(key)).toArray()) commits << c.toString();
        if (!commits.isEmpty()) line += QStringLiteral(" · %1: %2").arg(name, commits.join(QStringLiteral(", ")));
    };
    side("target", targetBranch);
    side("accepted", QStringLiteral("accepted"));
    return line;
}

QString conflictFixSpec(const QString& title, const QString& targetBranch, const QString& target, const QString& head,
                        const QStringList& files) {
    QString list;
    for (const QString& f : files) list += QStringLiteral("- `%1`\n").arg(f);
    return QStringLiteral(
               "Resolve the conflicts between \"%1\" and `origin/%2`, so its pull request can be merged.\n\n"
               "The accepted work (`%3`, which this branch starts from) doesn't merge into `origin/%2` as it was at "
               "`%4`. These files conflict:\n\n%5\n"
               "1. Merge that exact commit into this branch: `git merge %4`. It's in this repository already. Merge "
               "nothing else, and don't rebase.\n"
               "2. Resolve every conflict so both sides keep what they meant: what %2 changed and what the accepted "
               "work changed. Read each side's commits first (`git log --merge -p`). Don't drop one side to make it "
               "merge; if the two can't both hold, ask.\n"
               "3. Look for what merged cleanly but no longer fits together, such as a name one side changed and the "
               "other still uses.\n"
               "4. Commit the merge, and make the repository's checks pass.\n\n"
               "Don't push: the person opens or updates the pull request once this is accepted. In the report, say how "
               "each file was resolved.\n\n"
               "To review it: the diff against the base also has everything %2 gained. `git show --remerge-diff <the "
               "merge commit>` shows the resolution alone.\n")
        .arg(title, targetBranch, head, target, list);
}

QString candidateOutcome(const QString& commit, const QJsonObject& resp, QString* why) {
    auto is = [&](const char* outcome, const QString& text) {
        if (why) *why = text;
        return QString::fromLatin1(outcome);
    };
    if (!resp.value(QStringLiteral("ok")).toBool()) {
        const QString e = str(resp, "error");
        return is("error", e.isEmpty() ? QStringLiteral("no answer") : e);
    }
    const QJsonObject res = resp.value(QStringLiteral("result")).toObject();
    const QJsonObject ev = res.value(QStringLiteral("evidence")).toObject();
    const QJsonArray checks = res.value(QStringLiteral("checks")).toArray();
    if (checks.isEmpty()) return is("error", QStringLiteral("there are no checks to run"));
    // What they ran on must be the combination, whole and left as it was.
    const QString after = str(ev, "revision_after");
    if (commit.isEmpty() || str(ev, "revision") != commit || after != commit)
        return is("error", QStringLiteral("they ran on %1, not on the combined commit %2")
                               .arg(sha7(str(ev, "revision") == commit ? after : str(ev, "revision")), sha7(commit)));
    if (!ev.value(QStringLiteral("clean")).toBool())
        return is("error", QStringLiteral("the combined checkout had changes before they started"));
    QStringList failed;
    for (const QJsonValue& v : checks)
        if (str(v.toObject(), "state") != QLatin1String("passed")) failed << str(v.toObject(), "name");
    if (!failed.isEmpty()) return is("failed", QStringLiteral("%1 didn't pass").arg(failed.join(QStringLiteral(", "))));
    if (!ev.value(QStringLiteral("clean_after")).toBool() || ev.value(QStringLiteral("inputs_changed")).toBool())
        return is("error", QStringLiteral("the checks changed the files they ran on, so what they found isn't for the combination"));
    return is("passed", {});
}

QJsonObject candidateView(const CandidateFacts& f) {
    const QString onto = f.targetBranch;
    const QString at = QStringLiteral("%1 at %2").arg(onto, sha7(f.target));
    QJsonObject out{{QStringLiteral("head"), f.head},
                    {QStringLiteral("target"), f.target},
                    {QStringLiteral("target_branch"), onto},
                    {QStringLiteral("ready"), false}};
    auto set = [&](const char* state, const char* tone, const QString& headline, const QString& reason) {
        out[QStringLiteral("state")] = QString::fromLatin1(state);
        out[QStringLiteral("tone")] = QString::fromLatin1(tone);
        out[QStringLiteral("headline")] = headline;
        out[QStringLiteral("reason")] = reason;
    };
    auto action = [&](const char* what, const QString& label) {
        out[QStringLiteral("action")] = QString::fromLatin1(what);
        out[QStringLiteral("label")] = label;
    };
    auto unknown = [&](const QString& why) {
        set("unknown", "blocked", QStringLiteral("Can't tell whether it merges into %1").arg(onto), why);
        action("refresh", QStringLiteral("Refresh"));
        return out;
    };

    // A result for other commits than these says nothing about them.
    const bool mine = !f.last.isEmpty() && str(f.last, "head") == f.head && str(f.last, "target") == f.target;
    QString moved;
    if (!f.last.isEmpty() && !mine) {
        const bool head = str(f.last, "head") != f.head, target = str(f.last, "target") != f.target;
        const QString outcome = str(f.last, "outcome");
        out[QStringLiteral("outdated")] =
            QJsonObject{{QStringLiteral("head"), str(f.last, "head")},
                        {QStringLiteral("target"), str(f.last, "target")},
                        {QStringLiteral("outcome"), outcome},
                        {QStringLiteral("moved"), head && target ? QStringLiteral("both")
                                                  : head         ? QStringLiteral("accepted")
                                                                 : QStringLiteral("target")}};
        QStringList what;
        if (target && !f.target.isEmpty())
            what << QStringLiteral("%1 moved from %2 to %3").arg(onto, sha7(str(f.last, "target")), sha7(f.target));
        if (head)
            what << QStringLiteral("the accepted commit changed from %1 to %2").arg(sha7(str(f.last, "head")), sha7(f.head));
        if (!what.isEmpty())
            moved = QStringLiteral(" An earlier check (%1) no longer counts: %2.")
                        .arg(outcome == QLatin1String("passed")   ? QStringLiteral("it passed")
                             : outcome == QLatin1String("failed") ? QStringLiteral("it failed")
                                                                  : QStringLiteral("it couldn't finish"),
                             what.join(QStringLiteral(", and ")));
    }

    if (!f.branchTip.isEmpty() && f.branchTip != f.head)
        return unknown(QStringLiteral("%1 is at %2 now, not at the accepted %3. Only what was accepted can be called "
                                      "ready: move the branch back, or put the new commits in a fix item and accept that.")
                           .arg(f.branch, sha7(f.branchTip), sha7(f.head)) + moved);
    if (f.target.isEmpty()) return unknown(QStringLiteral("%1's latest commit isn't known yet.").arg(onto) + moved);
    if (!f.targetHere)
        return unknown(QStringLiteral("%1 is at %2, which this repository doesn't have yet: run git fetch origin, then "
                                      "refresh.").arg(onto, sha7(f.target)) + moved);
    if (!f.trial.ok)
        return unknown(QStringLiteral("git couldn't try the merge: %1.").arg(f.trial.error) + moved);

    if (!f.trial.clean) {
        QJsonArray files;
        for (const QJsonValue& v : f.trial.files) {
            QJsonObject file = v.toObject();
            file[QStringLiteral("line")] = conflictLine(file, onto);
            files << file;
        }
        out[QStringLiteral("files")] = files;
        set("conflict", "blocked",
            files.size() == 1 ? QStringLiteral("Conflict with %1 · 1 file").arg(onto)
                              : QStringLiteral("Conflict with %1 · %2 files").arg(onto).arg(files.size()),
            QStringLiteral("The accepted %1 can't be merged into %2 as it is. It stays accepted, and nothing was changed.")
                    .arg(sha7(f.head), at) + moved);
        if (f.hasOrigin) {
            out[QStringLiteral("note")] = QStringLiteral("Fix conflicts adds a fix item that merges %1 in and settles these "
                                                         "files. Nothing is pushed until you accept it and publish.")
                                              .arg(onto);
            action("fix_conflicts", QStringLiteral("Fix conflicts"));
        } else {
            out[QStringLiteral("note")] =
                QStringLiteral("To resolve it, add a fix item that merges %1 into %2 and settles these files, accept it, "
                               "then check again.").arg(onto, f.branch);
        }
        return out;
    }

    if (str(f.running, "head") == f.head && str(f.running, "target") == f.target && !f.running.isEmpty()) {
        const bool waits = str(f.running, "state") == QLatin1String("waiting");
        const QString why = str(f.running, "reason");
        set(waits ? "waiting" : "checking", "sub",
            waits ? QStringLiteral("Waiting to be checked with %1").arg(onto)
                  : QStringLiteral("Being checked with %1").arg(onto),
            QStringLiteral("The accepted %1 and %2 combined, in a checkout of their own%3.")
                .arg(sha7(f.head), at, waits && !why.isEmpty() ? QStringLiteral(" (%1)").arg(why) : QString()));
        action("cancel", QStringLiteral("Stop checking"));
        return out;
    }

    const QString outcome = mine ? str(f.last, "outcome") : QString();
    if (mine) {
        out[QStringLiteral("checked_at")] = str(f.last, "at");
        out[QStringLiteral("commit")] = str(f.last, "commit");
    }
    if (outcome == QLatin1String("passed")) {
        const QString pair = QStringLiteral("The accepted %1 merges cleanly into %2, and every check passed on the two combined.")
                                 .arg(sha7(f.head), at);
        if (f.fresh && f.headOnPr) {
            out[QStringLiteral("ready")] = true;
            set("ready", "done", QStringLiteral("Ready to merge into %1").arg(onto), pair);
            return out;
        }
        set("passed", "sub", QStringLiteral("Passed its checks with %1").arg(at),
            pair + (f.fresh ? QStringLiteral(" It isn't ready: the PR doesn't have the accepted commit yet.")
                            : QStringLiteral(" It isn't called ready until origin is asked again: %1 may have moved.").arg(onto)));
        if (!f.fresh) action("refresh", QStringLiteral("Refresh"));
        return out;
    }
    if (outcome == QLatin1String("failed")) {
        QJsonArray failing;
        for (const QJsonValue& v : f.last.value(QStringLiteral("checks")).toArray())
            if (str(v.toObject(), "state") != QLatin1String("passed")) failing << v;
        out[QStringLiteral("checks")] = failing;
        set("failed", "blocked", QStringLiteral("Merges cleanly, but fails its checks with %1").arg(onto),
            QStringLiteral("The accepted %1 and %2 combined: %3.").arg(sha7(f.head), at, str(f.last, "why")));
        action("check", QStringLiteral("Check again"));
        return out;
    }
    if (outcome == QLatin1String("error")) {
        set("unchecked", "needs", QStringLiteral("Merges cleanly, but couldn't be checked with %1").arg(onto),
            QStringLiteral("The checks on the accepted %1 and %2 combined say nothing: %3.")
                .arg(sha7(f.head), at, str(f.last, "why")));
        action("check", QStringLiteral("Check again"));
        return out;
    }
    set("unchecked", "needs", QStringLiteral("Merges cleanly, not checked with %1 yet").arg(onto),
        QStringLiteral("The accepted %1 has no conflicts with %2, but its checks haven't run on the two combined.")
                .arg(sha7(f.head), at) + moved);
    action("check", QStringLiteral("Check with %1").arg(onto));
    return out;
}

}  // namespace queue
