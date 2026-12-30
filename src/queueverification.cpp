// How an item's work was verified (queueverification.h; docs/queue.md, "How it
// was verified").
#include "queueverification.h"

#include "queue.h"

#include <QJsonArray>

#include <algorithm>

namespace queue {

namespace {

QString str(const QJsonObject& o, const char* key) { return o.value(QLatin1String(key)).toString(); }

QString plural(qsizetype n, const char* one, const char* many) {
    return QStringLiteral("%1 %2").arg(n).arg(QLatin1String(n == 1 ? one : many));
}

bool decided(const QJsonObject& item) { return str(item, "agent_review") != QLatin1String("reviewing") && !str(item, "verdict").isEmpty(); }

// A pass or failure being run again: its last result isn't news.
bool underWay(const QJsonObject& explain) {
    const QString s = str(explain, "status");
    return s == QLatin1String("running") || s == QLatin1String("waiting");
}

// What the last run of the checks came to, counted. An exception says what's
// wrong with it, so this doesn't.
QString checksText(const QJsonObject& item, const QJsonObject& last) {
    const QJsonObject explain = item.value(QStringLiteral("checks_explain")).toObject();
    const QString checks = str(item, "checks");
    if (checks.isEmpty() || underWay(explain)) return str(explain, "headline");
    const QJsonArray ran = last.value(QStringLiteral("checks")).toArray();
    if (checks == QLatin1String("pass")) {
        const QString passed = ran.isEmpty() || str(last, "outcome") != QLatin1String("pass")
                                   ? QStringLiteral("Checks passed")
                                   : QStringLiteral("%1 passed").arg(plural(ran.size(), "check", "checks"));
        const QString on = str(last.value(QStringLiteral("evidence")).toObject(), "revision").left(7);
        return checksException(item).isEmpty() || on.isEmpty() ? passed : QStringLiteral("%1 on %2").arg(passed, on);
    }
    const auto bad = std::count_if(ran.begin(), ran.end(), [](const QJsonValue& v) {
        const QString s = v.toObject().value(QStringLiteral("state")).toString();
        return !s.isEmpty() && s != QLatin1String("passed");
    });
    if (!bad) return QStringLiteral("Its last run");
    return QStringLiteral("%1 of %2 didn't pass").arg(bad).arg(plural(ran.size(), "check", "checks"));
}

// How many of a pass's checks said they had nothing to run
// (verify::kUnchangedMarker): ", 4 unchanged since last pass"; empty for none.
QString unchangedText(const QJsonObject& item, const QJsonObject& last) {
    if (str(item, "checks") != QLatin1String("pass") || str(last, "outcome") != QLatin1String("pass") ||
        underWay(item.value(QStringLiteral("checks_explain")).toObject()))
        return {};
    const QJsonArray ran = last.value(QStringLiteral("checks")).toArray();
    const auto n = std::count_if(ran.begin(), ran.end(), [](const QJsonValue& v) { return v[QStringLiteral("unchanged")].toBool(); });
    return n ? QStringLiteral(", %1 unchanged since last pass").arg(n) : QString();
}

// "3 screenshots", "1 screenshot and 2 files", "2 files"; empty without any.
QString evidenceText(const QJsonArray& evidence) {
    const auto shots = std::count_if(evidence.begin(), evidence.end(), [](const QJsonValue& v) {
        return v.toObject().value(QStringLiteral("kind")).toString() == QLatin1String("image");
    });
    const auto files = evidence.size() - shots;
    QStringList parts;
    if (shots) parts << plural(shots, "screenshot", "screenshots");
    if (files) parts << plural(files, "file", "files");
    return parts.join(QStringLiteral(" and "));
}

QJsonObject line(const char* mark, const QString& text, const QStringList& open = {}) {
    QJsonObject o{{QStringLiteral("mark"), QLatin1String(mark)}, {QStringLiteral("text"), text}};
    if (!open.isEmpty()) o[QStringLiteral("open")] = QJsonArray::fromStringList(open);
    return o;
}

// A review was due and no agent gave one. While it's yours to review, a
// reviewer that couldn't start says so itself, in the verdict's text.
bool missedReview(const QJsonObject& item, const QString& reviewMode) {
    const QString state = str(item, "state"), checks = str(item, "checks"), verdict = str(item, "verdict");
    const bool done = state == QLatin1String("done");
    if (reviewMode.isEmpty() || reviewMode == QLatin1String("off")) return false;
    if (str(item, "agent_review") == QLatin1String("reviewing")) return false;
    // Only checked work is reviewed; and one finished before Cortland kept who
    // accepted it doesn't say what was due.
    if (checks != QLatin1String("pass") && checks != QLatin1String("none")) return false;
    if (done ? str(item, "accepted_by").isEmpty() : state != QLatin1String("review")) return false;
    return verdict.isEmpty() || (done && verdict == QLatin1String("needs_you") && str(item, "review_model").isEmpty());
}

QStringList exceptionsOf(const QJsonObject& item, const QString& reviewMode) {
    QStringList out{checksException(item), str(item, "weakened_text")};
    // Why it got none, when Cortland said ("no agent review: …").
    const QString reason = str(item, "reason");
    if (str(item, "state") == QLatin1String("review") && !decided(item) && reason.startsWith(QLatin1String("no agent review: ")))
        out << QLatin1Char('N') + reason.mid(1);
    else if (missedReview(item, reviewMode))
        out << QStringLiteral("Not reviewed by an agent");
    if (const QString reviewed = str(item, "reviewed_commit"); !reviewed.isEmpty())
        out << QStringLiteral("Commits since %1 are from a fix, not reviewed").arg(reviewed.left(7));
    QStringList files;
    for (const QJsonValue& v : item.value(QStringLiteral("uncommitted")).toArray()) files << v.toString();
    if (!files.isEmpty()) out << QStringLiteral("Uncommitted, so not on the branch: %1").arg(files.join(QStringLiteral(", ")));
    else if (str(item, "worktree_note") == QLatin1String(kUncommittedNote))
        out << QStringLiteral("Uncommitted changes left in its worktree");
    out.removeAll(QString());
    return out;
}

QString reviewing(const QJsonObject& item, const QString& model) {
    if (item.value(QStringLiteral("waits_for_window")).toBool()) return QStringLiteral("review waits for a window");
    return model.isEmpty() ? QStringLiteral("agent reviewing\u2026") : QStringLiteral("%1 reviewing\u2026").arg(model);
}

// The review in a line: "gemini-4-neon-medium approved 5fb73d5, round 2".
QJsonObject reviewerLine(const QJsonObject& item) {
    const QString model = str(item, "review_model");
    if (str(item, "agent_review") == QLatin1String("reviewing")) {
        const QString text = reviewing(item, model);
        return line("note", model.isEmpty() ? text.left(1).toUpper() + text.mid(1) : text);
    }
    const QJsonArray reviews = item.value(QStringLiteral("reviews")).toArray();
    const QStringList open{QStringLiteral("review")};
    if (!decided(item)) {
        // Earlier reviews, of work that went back or is checked again.
        if (reviews.isEmpty()) return {};
        const QJsonObject r = reviews.last().toObject();
        const QString by = str(r, "review_model"), said = str(r, "label");
        QString text = QStringLiteral("Review %1").arg(r.value(QStringLiteral("round")).toInt(1));
        if (!by.isEmpty()) text += QStringLiteral(" (%1)").arg(by);
        if (!said.isEmpty()) text += QStringLiteral(" · ") + said;
        return line("note", text, open);
    }
    const QString verdict = str(item, "verdict"), head = str(item, "review_head").left(7);
    const QString who = model.isEmpty() ? QStringLiteral("An agent") : model;
    const QString what = head.isEmpty() ? QStringLiteral("it") : head;
    const int round = item.value(QStringLiteral("review_round")).toInt();
    const QString after = round > 1 ? QStringLiteral(", round %1").arg(round) : QString();
    if (verdict == QLatin1String("accept")) return line("ok", QStringLiteral("%1 approved %2%3").arg(who, what, after), open);
    if (verdict == QLatin1String("follow_ups"))
        return line("ok", QStringLiteral("%1 approved %2 with follow-ups%3").arg(who, what, after), open);
    if (verdict == QLatin1String("send_back"))
        return line("bad", QStringLiteral("%1 says send %2 back%3").arg(who, what, after), open);
    if (model.isEmpty()) return line("ask", QStringLiteral("No agent reviewed it: it's yours"), open);
    return line("ask", QStringLiteral("%1 left %2 to you%3").arg(who, what, after), open);
}

// The current review's entry in the item's reviews, {} for none: an earlier
// round's isn't it, nor what the lead said of it.
QJsonObject reviewNow(const QJsonObject& item) {
    if (!decided(item)) return {};
    const int round = std::max(1, item.value(QStringLiteral("review_round")).toInt());
    const QJsonArray reviews = item.value(QStringLiteral("reviews")).toArray();
    for (qsizetype i = reviews.size() - 1; i >= 0; --i) {
        const QJsonObject r = reviews.at(i).toObject();
        if (!str(r, "verdict").isEmpty() && str(r, "by") != QLatin1String("lead"))
            return r.value(QStringLiteral("round")).toInt(1) == round ? r : QJsonObject();
    }
    return {};
}

// What `from` (report_claims, or a review) says was run or looked at, a line
// each: never marked as checked. `file` only while it's in the evidence.
QJsonArray claimLines(const QJsonObject& from, const QJsonArray& evidence) {
    QJsonArray out;
    for (const QJsonValue& v : from.value(QStringLiteral("claims")).toArray()) {
        const QJsonObject c = v.toObject();
        QJsonObject l = line("note", QStringLiteral("%1: %2").arg(str(c, "what"), str(c, "result")));
        const QString file = str(c, "file");
        if (!file.isEmpty() && std::any_of(evidence.begin(), evidence.end(), [&](const QJsonValue& e) {
                return e[QStringLiteral("name")].toString() == file;
            }))
            l[QStringLiteral("file")] = file;
        out << l;
    }
    return out;
}

}  // namespace

QString modelName(const QString& model) {
    static const QStringList plain{QStringLiteral("claude"), QStringLiteral("gemini"), QStringLiteral("gpt"),
                                   QStringLiteral("low"),    QStringLiteral("medium"), QStringLiteral("high"),
                                   QStringLiteral("latest"), QStringLiteral("preview")};
    for (const QString& w : model.split(QLatin1Char('-'), Qt::SkipEmptyParts))
        if (!plain.contains(w) && std::all_of(w.cbegin(), w.cend(), [](QChar c) { return c.isLetter(); }))
            return w.left(1).toUpper() + w.mid(1);
    return model;
}

QString checksException(const QJsonObject& item) {
    const QString checks = str(item, "checks");
    const QJsonObject explain = item.value(QStringLiteral("checks_explain")).toObject();
    const QString headline = str(explain, "headline");
    if (checks == QLatin1String("none")) return QStringLiteral("No checks in this repo");
    if (underWay(explain)) return {};
    if (checks == QLatin1String("fail")) return headline.isEmpty() ? QStringLiteral("Checks failed") : headline;
    // A pass from before attempts were kept isn't known to be an old one.
    if (checks == QLatin1String("pass") && !explain.isEmpty() && !explain.value(QStringLiteral("cleared")).toBool() &&
        (str(explain, "status") != QLatin1String("pass") || !explain.value(QStringLiteral("current")).toBool(true)))
        return headline;
    return {};
}

namespace {

// Why an approval didn't count, by verdict_held.
QString whyYours(const QString& held) {
    if (held == QLatin1String("tests_removed"))
        return QStringLiteral("Why you: it removes some of the project's automatic tests, so an agent can't accept it alone.");
    if (held == QLatin1String("tests_unchecked"))
        return QStringLiteral("Why you: Cortland couldn't check whether it removes tests, so an agent can't accept it alone.");
    if (held == QLatin1String("files_changed"))
        return QStringLiteral("Why you: its files changed while it was being reviewed, so an agent can't accept it alone.");
    if (held == QLatin1String("other_checkout"))
        return QStringLiteral("Why you: its folder was switched to another version of the code during the review, so an "
                              "agent can't accept it alone.");
    return {};
}

// The lead's note as the item keeps it, its end cut to fit there, with the
// lead's whole text from the reviews in place of the cut one.
QString leadWhole(const QString& note, const QJsonArray& reviews) {
    for (auto v = reviews.end(); v != reviews.begin();) {
        const QJsonObject o = (--v)->toObject();
        if (str(o, "by") != QLatin1String("lead")) continue;
        const QString text = str(o, "text").trimmed(), kept = shortReason(text, kLeadNoteMax);
        for (const QString& end : {kept, kept.simplified()})
            if (kept != text && note.endsWith(end)) return note.chopped(end.size()) + text;
        break;
    }
    return note;
}

}  // namespace

QJsonObject reviewAsk(const QJsonObject& item, const QJsonArray& reviews, int pictures) {
    if (str(item, "state") != QLatin1String("review") || str(item, "agent_review") == QLatin1String("reviewing") ||
        !str(item, "lead_asked").isEmpty() || !str(item, "timed_out").isEmpty())
        return {};
    const QString verdict = str(item, "verdict"), checks = str(item, "checks");
    if (verdict.isEmpty() && checks != QLatin1String("none") &&
        (checks != QLatin1String("pass") || !checksException(item).isEmpty()))
        return {};

    // The reviewer's words: this round's entry, else the line the item keeps.
    QString full = str(item, "verdict_text"), own = full;
    const int round = std::max(1, item.value(QStringLiteral("review_round")).toInt());
    for (auto v = reviews.end(); v != reviews.begin();) {
        const QJsonObject r = (--v)->toObject();
        if (str(r, "verdict").isEmpty() || str(r, "by") == QLatin1String("lead")) continue;
        if (str(r, "verdict") == verdict && r.value(QStringLiteral("round")).toInt(1) == round) {
            full = str(r, "text").trimmed();
            own = r.contains(QStringLiteral("said")) ? str(r, "said").trimmed() : full;
        }
        break;
    }

    const bool left = verdict == QLatin1String("needs_you");
    const QString given = left ? str(item, "verdict_given") : verdict;
    QString kind = QStringLiteral("approved");
    if (given == QLatin1String("send_back")) kind = given;
    else if (given == QLatin1String("needs_you")) kind = QStringLiteral("asks");
    else if (verdict.isEmpty() || given == QLatin1String("none")) kind = QStringLiteral("unreviewed");
    else if (given != QLatin1String("accept") && given != QLatin1String("follow_ups")) kind = QStringLiteral("before");

    QJsonObject out{{QStringLiteral("kind"), kind}};
    auto put = [&](const char* key, const QString& v) {
        if (!v.isEmpty()) out[QLatin1String(key)] = v;
    };
    put("full", full);
    put("lead", leadWhole(str(item, "lead_note"), reviews));
    if (!full.isEmpty())
        put("more", kind == QLatin1String("unreviewed") ? QStringLiteral("Read why no agent reviewed it") : QStringLiteral("Read the full review"));
    if (kind == QLatin1String("send_back")) {
        put("headline", QStringLiteral("Agent says send it back"));
        return out;
    }
    if (pictures > 0) out[QStringLiteral("pictures")] = pictures;
    put("headline", pictures > 0 ? QStringLiteral("Does this look right to you?") : QStringLiteral("Is this OK to accept?"));
    if (kind == QLatin1String("approved")) {
        put("todo", QStringLiteral("The work is finished and the reviewer approved it. %1, then accept it or say what to change.")
                        .arg(pictures > 0 ? QStringLiteral("Look at the pictures") : QStringLiteral("Look over the changes")));
        if (left) put("why", whyYours(str(item, "verdict_held")));
    } else if (kind == QLatin1String("asks")) {
        put("todo", QStringLiteral("The work is finished, but the reviewer wants you to decide:"));
        put("said", own);
    } else {
        put("todo", QStringLiteral("The work is finished. Look it over, then accept it or say what to change."));
    }
    return out;
}

QJsonObject verification(const QJsonObject& item, const QJsonObject& last, const QString& reviewMode, bool whole) {
    const QString verdict = decided(item) ? str(item, "verdict") : QString();
    const QString model = modelName(str(item, "review_model"));
    const bool wasChecked = !str(item, "checks").isEmpty();

    QStringList says;
    if (wasChecked && checksException(item).isEmpty()) says << checksText(item, last);
    if (str(item, "agent_review") == QLatin1String("reviewing")) says << reviewing(item, model);
    // needs_you: it left the call to you, or no agent got to it.
    else if (!verdict.isEmpty() && verdict != QLatin1String("needs_you"))
        says << (model.isEmpty() ? QStringLiteral("reviewed by an agent") : QStringLiteral("reviewed by %1").arg(model));
    const QString evidence = whole ? evidenceText(item.value(QStringLiteral("evidence")).toArray()) : QString();
    says << evidence;
    says.removeAll(QString());

    QJsonObject out{{QStringLiteral("summary"), says.join(QStringLiteral(" · "))},
                    {QStringLiteral("exceptions"), QJsonArray::fromStringList(exceptionsOf(item, reviewMode))}};
    if (!whole) return out;

    QJsonArray groups;
    auto group = [&](const char* by, const QJsonObject& l, const QJsonArray& more = {}) {
        QJsonArray lines;
        if (!str(l, "text").isEmpty()) lines << l;
        for (const QJsonValue& m : more) lines << m;
        if (!lines.isEmpty())
            groups << QJsonObject{{QStringLiteral("by"), QLatin1String(by)}, {QStringLiteral("lines"), lines}};
    };
    const QJsonArray files = item.value(QStringLiteral("evidence")).toArray();
    const QJsonObject review = reviewNow(item), worker = item.value(QStringLiteral("report_claims")).toObject();
    const QJsonObject explain = item.value(QStringLiteral("checks_explain")).toObject();
    const QString checks = str(item, "checks");
    if (checks != QLatin1String("none") && (wasChecked || !explain.isEmpty())) {
        const bool excepted = !checksException(item).isEmpty();
        const bool passed = checks == QLatin1String("pass") && !excepted && !underWay(explain);
        group("cortland", line(passed ? "ok" : checks == QLatin1String("fail") && excepted ? "bad" : "note",
                               checksText(item, last) + unchangedText(item, last), {QStringLiteral("checks")}));
    }
    group("reviewer", reviewerLine(item), claimLines(review, files));
    const bool report = !str(item, "report").trimmed().isEmpty();
    const QString state = str(item, "state");
    QStringList open;
    if (!evidence.isEmpty()) open << QStringLiteral("evidence");
    if (report) open << QStringLiteral("report");
    if (!open.isEmpty())
        group("worker",
              line("note",
                   evidence.isEmpty() ? QStringLiteral("Its report")
                   : report           ? QStringLiteral("%1, and its report").arg(evidence)
                                      : evidence,
                   open),
              claimLines(worker, files));
    else if (state == QLatin1String("review") || state == QLatin1String("done"))
        group("worker", line("note", QStringLiteral("No report")));
    QJsonArray gaps;
    for (const auto& [who, from] : {std::pair{QStringLiteral("Worker"), worker}, {QStringLiteral("Reviewer"), review}})
        for (const QJsonValue& g : from.value(QStringLiteral("not_shown")).toArray())
            gaps << line("note", QStringLiteral("%1: %2").arg(who, g.toString()));
    group("not_shown", {}, gaps);
    out[QStringLiteral("groups")] = groups;
    return out;
}

}  // namespace queue
