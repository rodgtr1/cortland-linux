#include "queuetimeline.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSet>
#include <QTimeZone>
#include <algorithm>

namespace queue {

namespace {

constexpr qint64 kMinute = 60000;
constexpr int kMaxSteps = 8;           // past this, earlier rounds fold
constexpr int kMaxRoundSteps = 12;     // one round alone: its earlier steps fold
// Records of one moment are written one after the other, some to the second.
constexpr qint64 kSlack = 2500;

QString str(const QJsonObject& o, const char* k) { return o.value(QLatin1String(k)).toString(); }

qint64 msOf(const QString& iso) {
    QDateTime t = QDateTime::fromString(iso, Qt::ISODateWithMs);
    if (!t.isValid()) t = QDateTime::fromString(iso, Qt::ISODate);
    return t.isValid() ? t.toMSecsSinceEpoch() : 0;
}
QString isoOf(qint64 ms) {
    return QDateTime::fromMSecsSinceEpoch(ms, QTimeZone::UTC).toString(QStringLiteral("yyyy-MM-dd'T'HH:mm:ss.zzz'Z'"));
}

void appendLine(const QString& path, const QJsonObject& o) {
    QDir().mkpath(QFileInfo(path).path());
    QFile f(path);
    if (!f.open(QIODevice::Append)) return;
    f.write(QJsonDocument(o).toJson(QJsonDocument::Compact) + '\n');
}

}  // namespace

// ---- The journal ----

QString timelinePath(const QString& dir, const QString& id) {
    return QDir(dir).filePath(QStringLiteral("reports/") + id + QStringLiteral(".timeline.jsonl"));
}

QJsonObject timelineMark(const Item& it) {
    QJsonObject m{{QStringLiteral("state"), stateName(it.state)}};
    auto put = [&m](const char* k, const QString& v) {
        if (!v.isEmpty()) m[QLatin1String(k)] = v;
    };
    put("task", it.task);
    put("worker", it.workerId);
    const QString decides = it.leadAsked.isEmpty() ? QStringLiteral("you") : QStringLiteral("lead");
    switch (it.state) {
    case State::Checking: put("report", it.reported); break;
    case State::Blocked:
        put("kind", blockedKind(it));
        put("with", decides);
        put("reason", shortReason(it.reason, 300));
        break;
    case State::Review:
        if (reviewing(it)) {
            put("with", QStringLiteral("agent"));
            put("reviewer", it.reviewer);
            break;
        }
        put("with", decides);
        // Not from its checks or a verdict: its worker stopped or went.
        if (!it.timedOut.isEmpty() || (!it.reason.isEmpty() && !it.reason.startsWith(QLatin1String("checks")))) {
            put("kind", QStringLiteral("stopped"));
            put("reason", shortReason(it.reason, 300));
        }
        break;
    case State::Stale: put("reason", shortReason(it.reason, 300)); break;
    case State::Done: put("by", it.acceptedBy); break;
    default: break;
    }
    return m;
}

QList<QJsonObject> loadTimeline(const QString& dir, const QString& id) {
    QList<QJsonObject> out;
    QFile f(timelinePath(dir, id));
    if (!f.open(QIODevice::ReadOnly)) return out;
    for (const QByteArray& line : f.readAll().split('\n'))
        if (const QJsonDocument doc = QJsonDocument::fromJson(line); doc.isObject()) out << doc.object();
    return out;
}

void noteTimeline(const QString& dir, const Item& it) {
    if (!isItemId(it.id)) return;
    const QList<QJsonObject> have = loadTimeline(dir, it.id);
    QJsonObject last;
    for (auto e = have.crbegin(); e != have.crend() && last.isEmpty(); ++e)
        if (e->contains(QStringLiteral("state"))) last = *e;
    if (last.isEmpty() && it.state == State::Draft) return;
    QJsonObject mark = timelineMark(it);
    for (const char* k : {"at", "seen"}) last.remove(QLatin1String(k));
    if (mark == last) return;
    const qint64 t = QDateTime::currentMSecsSinceEpoch();
    // The first line of an item that was under way before it had a journal:
    // it may have been where it is for a while.
    if (last.isEmpty() && it.state != State::Ready &&
        !(it.state == State::Running && qAbs(t - msOf(it.started)) < 10000))
        mark[QStringLiteral("seen")] = true;
    mark[QStringLiteral("at")] = isoOf(t);
    appendLine(timelinePath(dir, it.id), mark);
}

void noteTimelineEvent(const QString& dir, const QString& id, QJsonObject event) {
    if (!isItemId(id)) return;
    if (!event.contains(QStringLiteral("at"))) event[QStringLiteral("at")] = isoOf(QDateTime::currentMSecsSinceEpoch());
    appendLine(timelinePath(dir, id), event);
}

TimelineRecords timelineRecords(const QString& dir, const Item& it, const QList<Item>& items,
                                const QHash<QString, taskboard::Task>& known, bool deep) {
    TimelineRecords r;
    r.journal = loadTimeline(dir, it.id);
    r.attempts = loadAttempts(dir, it.id);
    auto array = [&](const char* suffix) {
        QFile f(QDir(dir).filePath(QStringLiteral("reports/") + it.id + QLatin1String(suffix)));
        return f.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(f.readAll()).array() : QJsonArray();
    };
    r.reviews = array(".reviews.json");
    r.answers = array(".answers.json");
    for (const Item& x : items)
        if (it.after.contains(x.id)) r.after << x;

    const QString root = QDir::cleanPath(dir + QStringLiteral("/../.."));
    const QDir tasks(taskboard::tasksDir(root, root));
    QStringList ids;
    bool covered = false;  // the journal has it from the start
    for (const QJsonObject& e : std::as_const(r.journal)) {
        if (!e.contains(QStringLiteral("state"))) continue;
        if (ids.isEmpty() && !covered) covered = !e.value(QStringLiteral("seen")).toBool();
        if (const QString t = str(e, "task"); !t.isEmpty() && !ids.contains(t)) ids << t;
    }
    if (!it.task.isEmpty() && !ids.contains(it.task)) ids << it.task;
    auto readFile = [&](const QString& name) {
        QFile f(tasks.filePath(name));
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
    };
    if (deep && !covered && !ids.isEmpty()) {
        const QByteArray mine = "\"queueItem\":\"" + it.id.toUtf8() + '"';
        for (const QString& name : tasks.entryList({QStringLiteral("t*.md")}, QDir::Files)) {
            const QString id = QFileInfo(name).completeBaseName();
            if (taskboard::isTaskId(id) && !ids.contains(id) && readFile(name).contains(mine)) ids << id;
        }
    }
    for (const QString& id : std::as_const(ids)) {
        if (!taskboard::isTaskId(id)) continue;
        if (const auto t = known.constFind(id); t != known.cend()) {
            r.tasks << *t;
        } else if (auto t = taskboard::parse(QString::fromUtf8(readFile(id + QStringLiteral(".md"))));
                   t && t->id == id && (t->queueItem.isEmpty() || t->queueItem == it.id)) {
            r.tasks << *t;
        }
    }
    std::stable_sort(r.tasks.begin(), r.tasks.end(),
                     [](const taskboard::Task& a, const taskboard::Task& b) { return a.created < b.created; });
    return r;
}

// ---- Its words ----

QString stepTime(qint64 ms) {
    const qint64 mins = qMax<qint64>(0, ms) / kMinute;
    if (mins < 1) return QStringLiteral("<1m");
    if (mins < 60) return QStringLiteral("%1m").arg(mins);
    return QStringLiteral("%1h %2m").arg(mins / 60).arg(mins % 60, 2, 10, QLatin1Char('0'));
}

QString firstSentence(const QString& text, int max) {
    static const QRegularExpression fence(QStringLiteral("^\\s*(```|~~~)")), heading(QStringLiteral("^\\s*#")),
        bullet(QStringLiteral("^\\s*(?:[-*+]|\\d+[.)])\\s+")), quote(QStringLiteral("^\\s*>\\s?")),
        link(QStringLiteral("\\[([^\\]]*)\\]\\([^)]*\\)")), marks(QStringLiteral("\\*\\*|__|`+")),
        // A capital, a quote or the end after it: not "e.g. this" or "daemon.cpp".
        end(QStringLiteral("(?<!\\be\\.g)(?<!\\bi\\.e)(?<!\\bvs)[.!?][\"')\\]”’]?(?=\\s+[^a-z\\s]|\\s*$)"));
    bool fenced = false;
    QString para;
    for (const QString& raw : text.split(QLatin1Char('\n'))) {
        if (fence.match(raw).hasMatch()) {
            fenced = !fenced;
            if (!para.isEmpty()) break;
            continue;
        }
        if (fenced) continue;
        QString line = raw;
        const bool item = bullet.match(line).hasMatch();
        // A paragraph's lines belong together; what follows it doesn't.
        if (!para.isEmpty() && (item || line.trimmed().isEmpty() || heading.match(line).hasMatch())) break;
        if (heading.match(line).hasMatch()) continue;
        line = line.remove(bullet).remove(quote).replace(link, QStringLiteral("\\1")).remove(marks).simplified();
        if (!line.isEmpty()) para += (para.isEmpty() ? QString() : QStringLiteral(" ")) + line;
    }
    if (const auto m = end.match(para); m.hasMatch()) para.truncate(m.capturedEnd());
    return shortReason(para, max);
}

namespace {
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

// ---- Building it ----

namespace {

enum class Phase { Ready, Running, Checking, Agent, Decide, Ask, Stuck, Stopped, Stale, Done, Dropped, Draft };

// The item from `from` on; 0 when nothing recorded when that was.
struct Mark {
    qint64 from = 0;
    Phase phase = Phase::Draft;
    QString with, kind, task, worker, reviewer, report, reason, by;
    qint64 to = 0;  // when the next one began; 0: not known, or it goes on
};

bool sameStep(const Mark& a, const Mark& b) {
    if (a.phase != b.phase || a.with != b.with || a.kind != b.kind) return false;
    if (!a.task.isEmpty() && !b.task.isEmpty() && a.task != b.task) return false;
    auto differ = [](const QString& x, const QString& y) { return !x.isEmpty() && !y.isEmpty() && x != y; };
    switch (a.phase) {
    case Phase::Running: return !differ(a.worker, b.worker);
    case Phase::Agent: return !differ(a.reviewer, b.reviewer);
    case Phase::Checking: return !differ(a.report, b.report);
    case Phase::Ask: return !differ(a.reason, b.reason);
    default: return true;
    }
}

std::optional<Mark> markOf(const QJsonObject& e) {
    const auto state = stateFromName(str(e, "state"));
    if (!state) return std::nullopt;
    Mark m;
    m.from = msOf(str(e, "at"));
    m.with = str(e, "with");
    m.kind = str(e, "kind");
    m.task = str(e, "task");
    m.worker = str(e, "worker");
    m.reviewer = str(e, "reviewer");
    m.report = str(e, "report");
    m.reason = str(e, "reason");
    m.by = str(e, "by");
    switch (*state) {
    case State::Draft: m.phase = Phase::Draft; break;
    case State::Ready: m.phase = Phase::Ready; break;
    case State::Running: m.phase = Phase::Running; break;
    case State::Checking: m.phase = Phase::Checking; break;
    case State::Blocked: m.phase = m.kind == QLatin1String("question") ? Phase::Ask : Phase::Stuck; break;
    case State::Review:
        m.phase = m.with == QLatin1String("agent")     ? Phase::Agent
                  : m.kind == QLatin1String("stopped") ? Phase::Stopped
                                                       : Phase::Decide;
        break;
    case State::Stale: m.phase = Phase::Stale; break;
    case State::Done: m.phase = Phase::Done; break;
    case State::Dropped: m.phase = Phase::Dropped; break;
    }
    return m;
}

// Marks in the order they come, one per step.
struct Marks {
    QList<Mark> list;
    Phase phase() const { return list.isEmpty() ? Phase::Draft : list.constLast().phase; }
    void add(const Mark& m) {
        if (!list.isEmpty() && sameStep(list.constLast(), m)) {
            Mark& last = list.last();
            if (last.worker.isEmpty()) last.worker = m.worker;
            if (last.reviewer.isEmpty()) last.reviewer = m.reviewer;
            if (last.reason.isEmpty()) last.reason = m.reason;
            return;
        }
        list << m;
    }
};

bool passed(const QString& outcome) { return outcome == QLatin1String("pass") || outcome == QLatin1String("none"); }

// What a task's log says happened, for before there was a journal, up to `until`.
void addLog(Marks& out, const taskboard::Task& t, const QString& id, const QList<QJsonObject>& attempts, State now,
            qint64 until) {
    struct Event {
        qint64 at;
        const taskboard::Entry* entry;
        QString outcome;  // a check run that ended
    };
    QList<Event> events;
    qint64 end = until;
    for (const taskboard::Entry& e : t.log) events << Event{e.at.toMSecsSinceEpoch(), &e, {}};
    const qint64 from = t.created.isValid() ? t.created.toMSecsSinceEpoch() : 0;
    for (const QJsonObject& a : attempts)
        if (const qint64 at = msOf(str(a, "at")); at >= from) events << Event{at, nullptr, str(a, "outcome")};
    std::stable_sort(events.begin(), events.end(), [](const Event& a, const Event& b) { return a.at < b.at; });

    auto mark = [&](qint64 at, Phase p, const QString& with = {}) {
        Mark m;
        m.from = at;
        m.phase = p;
        m.with = with;
        m.task = t.id;
        return m;
    };
    auto isWorker = [&](const QString& label) { return label.endsWith(QLatin1Char(' ') + id); };
    const QString you = QStringLiteral("you"), lead = QStringLiteral("lead");
    if (from) out.add(mark(from, Phase::Running));
    for (qsizetype i = 0; i < events.size(); ++i) {
        const Event& ev = events[i];
        if (end && ev.at > end) break;
        const Phase cur = out.phase();
        if (!ev.entry) {
            if (cur != Phase::Checking) continue;
            // Back to its worker by itself, or yours: what came next says.
            bool back = ev.outcome == QLatin1String("fail");
            if (back) {
                bool decided = false;
                for (qsizetype j = i + 1; j < events.size() && !decided; ++j) {
                    if (!events[j].entry) continue;
                    const QString& k = events[j].entry->kind;
                    if (k == QLatin1String("checks") || k == QLatin1String("report") || k == QLatin1String("question")) decided = true;
                    else if (k == QLatin1String("feedback") || k == QLatin1String("accepted")) { back = false; decided = true; }
                }
                if (!decided && now != State::Running) back = false;
            }
            out.add(mark(ev.at, back ? Phase::Running : Phase::Decide, back ? QString() : you));
            continue;
        }
        const taskboard::Entry& e = *ev.entry;
        // Checks nothing kept the end of: it isn't known when it was yours.
        auto settle = [&] {
            if (out.phase() == Phase::Checking) out.add(mark(0, Phase::Decide, you));
        };
        if (e.kind == QLatin1String("report") && isWorker(e.from)) {
            // Came back uncommitted: its turn went on.
            bool returned = false;
            for (qsizetype j = i + 1; j < events.size(); ++j)
                if (events[j].entry) {
                    returned = events[j].entry->kind == QLatin1String("uncommitted");
                    break;
                }
            if (returned) continue;
            if (cur != Phase::Running) out.add(mark(0, Phase::Running));
            Mark m = mark(ev.at, Phase::Checking);
            m.report = isoOf(ev.at);
            out.add(m);
        } else if (e.kind == QLatin1String("review") && e.text.startsWith(QLatin1String("Checks passed: review"))) {
            // From when the checks ended, if they said.
            if (cur == Phase::Decide && out.list.constLast().from && ev.at - out.list.constLast().from < 5 * kMinute) {
                out.list.last() = mark(out.list.constLast().from, Phase::Agent);
            } else {
                out.add(mark(ev.at, Phase::Agent));
            }
        } else if (e.kind == QLatin1String("review") && e.text.startsWith(QLatin1String("Review stopped"))) {
            if (cur == Phase::Agent) out.add(mark(ev.at, Phase::Decide, you));
        } else if (e.kind == QLatin1String("verdict")) {
            out.add(mark(ev.at, Phase::Decide, you));
        } else if (e.kind == QLatin1String("note") && e.text.startsWith(QLatin1String("The verdict went to the stack's lead"))) {
            if (cur == Phase::Decide) out.list.last().with = lead;
        } else if (e.kind == QLatin1String("note") && e.text.startsWith(QLatin1String("The question went to the stack's lead"))) {
            if (cur == Phase::Ask) out.list.last().with = lead;
        } else if (e.kind == QLatin1String("escalate")) {
            if (cur == Phase::Ask || cur == Phase::Decide) {
                Mark m = mark(ev.at, cur, you);
                m.kind = out.list.constLast().kind;
                out.add(m);
            }
        } else if (e.kind == QLatin1String("question") && isWorker(e.from)) {
            Mark m = mark(ev.at, Phase::Ask, you);
            m.kind = QStringLiteral("question");
            m.reason = shortReason(e.text, 300);
            out.add(m);
        } else if (e.kind == QLatin1String("answer") || e.kind == QLatin1String("message") || e.kind == QLatin1String("overrule")) {
            if (isWorker(e.to) && (cur == Phase::Ask || cur == Phase::Stuck)) out.add(mark(ev.at, Phase::Running));
        } else if (e.kind == QLatin1String("feedback")) {
            if (cur == Phase::Stopped) continue;  // for once it's resumed
            settle();
            out.add(mark(ev.at, Phase::Running));
        } else if (e.kind == QLatin1String("stopped") || (e.kind == QLatin1String("exit") && cur == Phase::Running)) {
            Mark m = mark(ev.at, Phase::Stopped, you);
            m.kind = QStringLiteral("stopped");
            m.reason = e.kind == QLatin1String("stopped") ? e.text.mid(e.text.indexOf(QLatin1String(": ")) + 2)
                                                          : QStringLiteral("worker exited");
            // Stopped while something else went on: that's over too.
            out.add(m);
        } else if (e.kind == QLatin1String("resume")) {
            Mark m = mark(ev.at, Phase::Running);
            m.worker = e.to.section(QLatin1Char(' '), 0, 0);
            if (cur == Phase::Running && !out.list.isEmpty() && out.list.constLast().worker.isEmpty())
                out.list.last().worker = QStringLiteral("earlier");
            out.add(m);
        } else if (e.kind == QLatin1String("stale")) {
            out.add(mark(ev.at, Phase::Stale, you));
        } else if (e.kind == QLatin1String("accepted")) {
            settle();
            Mark m = mark(ev.at, Phase::Done);
            m.by = e.from == you || e.from == lead ? e.from : QStringLiteral("agent");
            out.add(m);
        }
    }
}

// Its task's file gone: what the kept checks and reviews, and the item itself, say.
void addKept(Marks& out, const Item& it, const TimelineRecords& r) {
    struct Event {
        qint64 at;
        Mark mark;
    };
    QList<Event> events;
    auto add = [&](qint64 at, Phase p, const QString& with = {}, const QString& by = {}) {
        if (!at) return;
        Mark m;
        m.from = at;
        m.phase = p;
        m.with = with;
        m.by = by;
        events << Event{at, m};
    };
    const QString you = QStringLiteral("you"), lead = QStringLiteral("lead");
    for (const QJsonObject& a : r.attempts) {
        const qint64 at = msOf(str(a, "at")), report = msOf(str(a, "report"));
        if (report && report <= at) add(report, Phase::Checking);
        const QString outcome = str(a, "outcome");
        // A review that ended before the next checks was of this pass.
        bool reviewed = false;
        for (const QJsonValue& v : r.reviews) {
            const QJsonObject e = v.toObject();
            if (const qint64 t = msOf(str(e, "at")); t + kSlack >= at && str(e, "by") != lead && str(e, "action") != QLatin1String("fix_accepted")) {
                reviewed = std::none_of(r.attempts.cbegin(), r.attempts.cend(), [&](const QJsonObject& b) {
                    const qint64 other = msOf(str(b, "at"));
                    return other > at && other <= t;
                });
                break;
            }
        }
        if (passed(outcome) && (reviewed || (reviewing(it) && &a == &r.attempts.constLast()))) add(at, Phase::Agent);
        else add(at, Phase::Decide, you);
    }
    for (const QJsonValue& v : r.reviews) {
        const QJsonObject e = v.toObject();
        const QString action = str(e, "action");
        const qint64 at = msOf(str(e, "at"));
        if (action == QLatin1String("sent_back") || action == QLatin1String("lead_sent_back")) add(at, Phase::Running);
        else if (action == QLatin1String("for_lead")) add(at, Phase::Decide, lead);
        else if (action == QLatin1String("for_you") || action == QLatin1String("lead_escalated") || action == QLatin1String("stopped"))
            add(at, Phase::Decide, you);
    }
    std::stable_sort(events.begin(), events.end(), [](const Event& a, const Event& b) { return a.at < b.at; });
    Mark first;
    first.phase = Phase::Running;
    // `started` is its first start, unless it was resumed: then it's too late.
    first.from = msOf(it.started);
    if (!events.isEmpty() && events.constFirst().at < first.from) first.from = 0;
    if (first.from || !events.isEmpty()) out.add(first);
    for (Event& e : events) {
        if (e.mark.phase == Phase::Checking && out.phase() != Phase::Running) {
            Mark gap;  // sent back at some point nothing recorded
            gap.phase = Phase::Running;
            out.add(gap);
        }
        out.add(e.mark);
    }
    if (events.isEmpty() && !it.reported.isEmpty()) {
        Mark m;
        m.phase = Phase::Checking;
        m.from = msOf(it.reported);
        out.add(m);
        if (const qint64 at = msOf(it.checked)) {
            m.phase = Phase::Decide;
            m.with = you;
            m.from = at;
            out.add(m);
        }
    }
}

// The whole of it, in order: the journal, and before its first line the logs.
QList<Mark> marksOf(const Item& it, const TimelineRecords& r) {
    Marks out;
    QList<QJsonObject> lines;
    for (const QJsonObject& e : r.journal)
        if (e.contains(QStringLiteral("state"))) lines << e;
    const bool covered = !lines.isEmpty() && !lines.constFirst().value(QStringLiteral("seen")).toBool();
    const qint64 journalFrom = lines.isEmpty() ? 0 : msOf(str(lines.constFirst(), "at"));
    if (!covered) {
        for (const taskboard::Task& t : r.tasks) {
            if (journalFrom && t.created.isValid() && t.created.toMSecsSinceEpoch() > journalFrom) continue;
            if (!out.list.isEmpty() && out.phase() != Phase::Done) {
                Mark again;  // another run: retried, when isn't known
                again.phase = Phase::Ready;
                out.add(again);
            }
            const bool last = &t == &r.tasks.constLast();
            addLog(out, t, it.id, r.attempts, last ? it.state : State::Review, journalFrom ? journalFrom + kSlack : 0);
        }
        if (r.tasks.isEmpty()) addKept(out, it, r);
        if (journalFrom)
            while (!out.list.isEmpty() && out.list.constLast().from > journalFrom + kSlack) out.list.removeLast();
    }
    bool first = !covered;
    for (const QJsonObject& e : std::as_const(lines)) {
        auto m = markOf(e);
        if (!m) continue;
        if (first) {
            m->from = 0;  // it may have begun before
            if (!out.list.isEmpty() && out.phase() == m->phase) {
                first = false;
                continue;
            }
            if (m->phase == Phase::Done || m->phase == Phase::Dropped) m->from = msOf(it.finished);
        }
        first = false;
        if (m->phase == Phase::Draft && out.list.isEmpty()) continue;
        out.add(*m);
    }
    // Where it is now, whatever the records say of how it got there.
    if (it.state != State::Draft || !out.list.isEmpty()) {
        auto now = markOf(timelineMark(it));
        now->from = it.state == State::Done || it.state == State::Dropped ? msOf(it.finished) : 0;
        if (out.list.isEmpty() || out.phase() != now->phase ||
            ((now->phase == Phase::Decide || now->phase == Phase::Ask) && out.list.constLast().with != now->with)) {
            // Never before what came last.
            if (!out.list.isEmpty() && now->from < out.list.constLast().from) now->from = 0;
            out.add(*now);
        }
    }
    for (qsizetype i = 0; i + 1 < out.list.size(); ++i) out.list[i].to = out.list[i + 1].from;
    return out.list;
}

QString waitedOn(const QString& kind) {
    if (kind == QLatin1String("prompt")) return QStringLiteral("a prompt in its pane");
    if (kind == QLatin1String("sandbox")) return QStringLiteral("something its sandbox denied");
    if (kind == QLatin1String("limit")) return QStringLiteral("a usage limit");
    if (kind == QLatin1String("api_error")) return QStringLiteral("an API error");
    if (kind == QLatin1String("login")) return QStringLiteral("a login");
    if (kind == QLatin1String("idle")) return QStringLiteral("its worker, idle without a report");
    return QStringLiteral("its worker");
}

class Builder {
public:
    Builder(const Item& it, const TimelineRecords& r, const TimelineLive& live, qint64 nowMs)
        : m_it(it), m_r(r), m_live(live), m_now(nowMs), m_marks(marksOf(it, r)) {}

    QJsonObject build();

private:
    struct Step {
        QJsonObject o;
        int group = 0;  // which round it belongs to, counted over every run
        qint64 from = 0, to = 0;
    };
    enum class Fix { First, Reviewer, Lead, You, Checks };

    Step& add(const char* state, const QString& text, qint64 from, qint64 to, qint64 less = 0) {
        Step s;
        s.o = {{QStringLiteral("state"), QLatin1String(state)}, {QStringLiteral("text"), text}};
        if (from) s.o[QStringLiteral("at")] = isoOf(from);
        s.group = m_group;
        s.from = from;
        s.to = to;
        if (from && to && to >= from) s.o[QStringLiteral("ms")] = double(qMax<qint64>(0, to - from - less));
        m_steps << s;
        return m_steps.last();
    }
    // One with no time of its own: something that happened at `at`.
    Step& note(const char* state, const QString& text, qint64 at) {
        Step& s = add(state, text, at, 0);
        s.to = at;
        return s;
    }
    void current(const QString& words, const QString& text, qint64 since, qint64 less = 0) {
        Step& s = add("now", text, since, 0);
        m_nowText = words;
        m_since = since;
        m_less = less;
        if (since) s.o[QStringLiteral("since")] = isoOf(since);
        if (less) s.o[QStringLiteral("less_ms")] = double(less);
    }
    static void say(Step& s, const QString& text, const QString& whole = {}) {
        if (const QString first = firstSentence(text); !first.isEmpty()) s.o[QStringLiteral("reason")] = first;
        const QString body = (whole.isEmpty() ? text : whole).trimmed();
        if (!body.isEmpty()) s.o[QStringLiteral("body")] = body;
    }

    // The entry of the logs nearest to `when` that `is` takes, between two
    // times: quick rounds have more than one there.
    template <typename F>
    const taskboard::Entry* entry(qint64 when, qint64 from, qint64 to, F is) const {
        const taskboard::Entry* found = nullptr;
        qint64 off = 0;
        for (const taskboard::Task& t : m_r.tasks)
            for (const taskboard::Entry& e : t.log) {
                const qint64 at = e.at.toMSecsSinceEpoch();
                if (at < from || at > to || !is(e) || (found && qAbs(at - when) > off)) continue;
                found = &e;
                off = qAbs(at - when);
            }
        return found;
    }
    bool isWorker(const QString& label) const { return label.endsWith(QLatin1Char(' ') + m_it.id); }
    qint64 endOf(const Mark& m) const { return m.to ? m.to : m_now; }
    // Whether both ends of it are known (or it goes on).
    const Mark* next(qsizetype i) const { return i + 1 < m_marks.size() ? &m_marks[i + 1] : nullptr; }

    void ready(qsizetype i);
    void running(qsizetype i);
    void checking(qsizetype i);
    void agent(qsizetype i);
    void decide(qsizetype i);
    void ask(qsizetype i);
    void waitForYou(const Mark& m, const Mark* n, const QString& forWhat = {});
    void sentBack(const Mark& m, const QString& verdictText);
    // The worker's own checks waiting for a slot, within it.
    qint64 ownWaits(qint64 from, qint64 to) const;
    // How long it ran tests within it, those waits left out; 0 when that
    // isn't known for all of them.
    qint64 ownTests(qint64 from, qint64 to) const;
    using Spans = QList<std::pair<qint64, qint64>>;
    Spans spansOf(const char* event, qint64 from, qint64 to) const;
    // Its review waiting for a window, within it: from each time it was held
    // until its reviewer started, or `to`.
    Spans reviewWaits(qint64 from, qint64 to) const;
    static qint64 lengthOf(Spans spans);  // two at once count once
    void upcoming();
    QJsonArray folded() const;

    const Item& m_it;
    const TimelineRecords& m_r;
    const TimelineLive& m_live;
    const qint64 m_now;
    const QList<Mark> m_marks;

    QList<Step> m_steps;
    int m_round = 1, m_group = 0;
    Fix m_fix = Fix::First;
    bool m_began = false;     // this turn of the worker's had an earlier part
    bool m_checksNone = false;
    QString m_verdictText;    // of the review just ended
    QString m_nowText;
    qint64 m_since = 0, m_less = 0;
};

Builder::Spans Builder::spansOf(const char* event, qint64 from, qint64 to) const {
    Spans spans;
    for (const QJsonObject& e : m_r.journal)
        if (str(e, "event") == QLatin1String(event)) {
            const qint64 a = qMax(from, msOf(str(e, "from"))), b = qMin(to, msOf(str(e, "at")));
            if (b > a) spans << std::pair(a, b);
        }
    return spans;
}

Builder::Spans Builder::reviewWaits(qint64 from, qint64 to) const {
    Spans spans;
    if (!from || !to) return spans;
    qint64 held = 0;
    for (const QJsonObject& e : m_r.journal) {
        const qint64 at = msOf(str(e, "at"));
        if (at < from || at > to) continue;
        if (str(e, "event") == QLatin1String("review_held")) {
            if (!held) held = at;
        } else if (held && str(e, "event") == QLatin1String("review_started")) {
            spans << std::pair(held, at);
            held = 0;
        }
    }
    if (held) spans << std::pair(held, to);
    return spans;
}

qint64 Builder::ownWaits(qint64 from, qint64 to) const {
    return from ? lengthOf(spansOf("waited", from, to)) : 0;
}

qint64 Builder::ownTests(qint64 from, qint64 to) const {
    if (!from || !to) return 0;
    for (const QJsonObject& e : m_r.journal)
        if (str(e, "event") == QLatin1String("tests") && e.value(QStringLiteral("unknown")).toBool())
            if (const qint64 at = msOf(str(e, "from")); at >= from && at <= to) return 0;
    const Spans waits = spansOf("waited", from, to);
    return lengthOf(spansOf("tests", from, to) + waits) - lengthOf(waits);
}

qint64 Builder::lengthOf(Spans spans) {
    std::sort(spans.begin(), spans.end());
    qint64 sum = 0, upTo = 0;
    for (const auto& [a, b] : std::as_const(spans)) {
        sum += qMax<qint64>(0, b - qMax(a, upTo));
        upTo = qMax(upTo, b);
    }
    return sum;
}

void Builder::ready(qsizetype i) {
    const Mark& m = m_marks[i];
    if (i > 0 && m_marks[i - 1].phase != Phase::Draft) {
        ++m_group;
        m_round = 1;
        m_fix = Fix::First;
        m_began = false;
        note("done", QStringLiteral("You retried it"), m.from);
    }
    // For what it's after: until the last of them was done.
    const Mark* n = next(i);
    QString last;
    qint64 until = 0;
    bool open = false;
    for (const Item& x : m_r.after) {
        const bool checks = m_it.afterMode == AfterMode::Checks;
        const qint64 at = msOf(checks && !x.checked.isEmpty() ? x.checked : x.finished);
        const bool over = x.state == State::Done || x.state == State::Dropped ||
                          (checks && x.state == State::Review && x.checks == QLatin1String("pass"));
        if (!over) open = true;
        if (!over || at >= until) last = x.title.isEmpty() ? x.id : x.title;
        until = qMax(until, at);
        if (!over) break;
    }
    if (last.isEmpty()) return;
    if (!n) {
        if (open) {
            const QString text = QStringLiteral("Waiting for %1").arg(shortReason(last, 80));
            current(text, text, m.from);
        }
        return;
    }
    if (!m.from || !n->from) return;
    until = qMin(until, n->from);
    if (until - m.from >= kMinute) add("wait", QStringLiteral("Waited for %1").arg(shortReason(last, 80)), m.from, until);
}

void Builder::running(qsizetype i) {
    const Mark& m = m_marks[i];
    const Mark* n = next(i);
    const Mark* p = i > 0 ? &m_marks[i - 1] : nullptr;
    if (p && p->phase == Phase::Running) {
        note("failed", QStringLiteral("Its worker stopped and was started again"), m.from);
    } else if (p && p->phase == Phase::Stopped) {
        Step& s = note("done", QStringLiteral("You resumed it"), m.from);
        if (const auto* e = entry(m.from, m.from - 20000, m.from + 20000, [&](const taskboard::Entry& e) {
                return e.kind == QLatin1String("feedback") && isWorker(e.to);
            }))
            say(s, e->text);
    } else if (p && p->phase == Phase::Checking) {
        m_fix = Fix::Checks;
        m_began = false;
    }
    const bool fixing = m_fix != Fix::First;
    if (!n) {
        const qint64 waited = ownWaits(m.from, m_now), waitsNow = m_live.ownWaitMs;
        if (waited >= kMinute) add("wait", QStringLiteral("Waited for a checks slot"), m.from, m.from + waited);
        if (waitsNow) {
            // Its worker's own checks: what it did until then is the worker's.
            add("done", fixing ? QStringLiteral("Worker started on the fix") : QStringLiteral("Worker started on the code"),
                m.from, waitsNow, waited);
            current(QStringLiteral("Waiting for a checks slot"), QStringLiteral("Waiting for a checks slot"), waitsNow);
            return;
        }
        QString words = QStringLiteral("Writing the code");
        if (m_fix == Fix::Reviewer) words = QStringLiteral("Fixing what the reviewer found");
        else if (m_fix == Fix::Lead) words = QStringLiteral("Fixing what the lead sent back");
        else if (m_fix == Fix::You) words = QStringLiteral("Fixing what you sent back");
        else if (m_fix == Fix::Checks) words = QStringLiteral("Fixing the failed checks");
        current(words, fixing ? QStringLiteral("Worker is fixing it") : QStringLiteral("Worker is writing the code"), m.from,
                waited);
        QJsonObject& now = m_steps.last().o;
        now[QStringLiteral("worker")] = true;
        if (!m_live.doing.isEmpty()) now[QStringLiteral("doing")] = m_live.doing;
        return;
    }
    const qint64 waited = n->from ? ownWaits(m.from, n->from) : 0;
    if (waited >= kMinute) add("wait", QStringLiteral("Waited for a checks slot"), m.from, m.from + waited);
    const bool reported = n->phase == Phase::Checking;
    QString text;
    if (reported && !m_began) text = fixing ? QStringLiteral("Worker fixed it") : QStringLiteral("Worker wrote the code");
    else if (reported) text = fixing ? QStringLiteral("Worker finished the fix") : QStringLiteral("Worker finished the code");
    else if (!m_began) text = fixing ? QStringLiteral("Worker started on the fix") : QStringLiteral("Worker started on the code");
    else text = QStringLiteral("Worker carried on");
    Step& s = add("done", text, m.from, m.to, waited >= kMinute ? waited : 0);
    if (const qint64 tests = ownTests(m.from, m.to); tests >= kMinute) s.o[QStringLiteral("tests_ms")] = double(tests);
    m_began = !reported;
    if (reported && m.to)
        if (const auto* e = entry(m.to, m.from ? m.from - kSlack : m.to - kSlack, m.to + kSlack, [&](const taskboard::Entry& e) {
                return e.kind == QLatin1String("report") && isWorker(e.from);
            }))
            s.o[QStringLiteral("body")] = e->text.trimmed();
}

void Builder::checking(qsizetype i) {
    const Mark& m = m_marks[i];
    const Mark* n = next(i);
    qint64 started = 0;
    bool held = false;
    const qint64 end = n ? (n->from ? n->from : m.from) : m_now;
    if (m.from)
        for (const QJsonObject& e : m_r.journal) {
            const qint64 at = msOf(str(e, "at"));
            if (at < m.from || at > end) continue;
            if (str(e, "event") == QLatin1String("checks_held")) held = true;
            if (str(e, "event") == QLatin1String("checks_started") && (!started || held)) started = at;
        }
    const QString waitText = held || m_live.waitsForWindow ? QStringLiteral("for a window to run its checks in")
                                                           : QStringLiteral("for a checks slot");
    if (!n) {
        if (m_live.waitsForSlot || m_live.waitsForWindow) {
            current(QStringLiteral("Waiting ") + waitText, QStringLiteral("Waiting ") + waitText, m.from);
            return;
        }
        if (started - m.from >= kMinute) add("wait", QStringLiteral("Waited ") + waitText, m.from, started);
        else started = m.from;
        current(QStringLiteral("Checks are running"), QStringLiteral("Checks are running"), started);
        return;
    }
    QJsonObject attempt;
    if (m.from && n->from)
        for (const QJsonObject& a : m_r.attempts)
            if (const qint64 at = msOf(str(a, "at")); at >= m.from - kSlack && at <= n->from + kSlack) attempt = a;
    const qint64 waited = started ? started - m.from : qint64(attempt.value(QStringLiteral("wait_ms")).toDouble());
    const bool longWait = m.from && waited >= kMinute;
    if (longWait) add("wait", QStringLiteral("Waited ") + waitText, m.from, m.from + waited);
    const QString outcome = str(attempt, "outcome");
    m_checksNone = outcome == QLatin1String("none");
    if (m_checksNone) return;

    QStringList failed;
    QJsonArray each;
    for (const QJsonValue& v : attempt.value(QStringLiteral("checks")).toArray()) {
        const QJsonObject c = v.toObject();
        const QString state = str(c, "state");
        QJsonObject one{{QStringLiteral("name"), str(c, "name")}, {QStringLiteral("state"), state}};
        if (c.contains(QStringLiteral("duration_ms"))) one[QStringLiteral("ms")] = c.value(QStringLiteral("duration_ms"));
        each << one;
        if (state != QLatin1String("passed")) failed << str(c, "name");
    }
    const QString names = failed.isEmpty() ? QString() : QStringLiteral(": ") + failed.join(QStringLiteral(", "));
    // It went on to a review, or back to its worker: that says enough when no
    // attempt was kept.
    const bool ok = outcome == QLatin1String("pass") || (outcome.isEmpty() && n->phase == Phase::Agent);
    QString text = QStringLiteral("Checks failed") + names;
    if (ok) text = QStringLiteral("Checks passed");
    else if (outcome == QLatin1String("not_new")) text = QStringLiteral("Checks failed, but not because of this work") + names;
    else if (outcome == QLatin1String("intermittent")) text = QStringLiteral("Checks failed, then passed when run again") + names;
    else if (outcome == QLatin1String("waited")) text = QStringLiteral("Checks gave up waiting") + names;
    else if (outcome == QLatin1String("stale")) text = QStringLiteral("Checks don't count: the code changed while they ran");
    else if (outcome == QLatin1String("couldnt_run")) text = QStringLiteral("Checks couldn't run");
    else if (outcome.isEmpty() && n->phase != Phase::Running) text = QStringLiteral("Checks ended, with no result kept");
    Step& s = add(ok ? "done" : "failed", text, m.from, m.to, longWait ? waited : 0);
    if (!each.isEmpty()) s.o[QStringLiteral("checks")] = each;
    if (outcome == QLatin1String("couldnt_run")) say(s, str(attempt, "error"));
}

void Builder::agent(qsizetype i) {
    const Mark& m = m_marks[i];
    const Mark* n = next(i);
    m_verdictText.clear();
    // Waiting for a window to show its reviewer isn't the review's time.
    const Spans waits = reviewWaits(m.from, n ? m.to : m_now);
    const QString waitText = QStringLiteral("for a window to start its review in");
    if (!n && m_live.reviewWaitsForWindow) {
        current(QStringLiteral("Waiting ") + waitText, QStringLiteral("Waiting ") + waitText,
                waits.isEmpty() ? m.from : waits.constLast().first);
        return;
    }
    const qint64 waited = lengthOf(waits), less = waited >= kMinute ? waited : 0;
    if (less) add("wait", QStringLiteral("Waited ") + waitText, waits.constFirst().first, waits.constFirst().first + waited);
    if (!n) {
        current(QStringLiteral("The reviewer is looking at it"), QStringLiteral("Reviewer is looking at it"), m.from, less);
        return;
    }
    if (n->phase == Phase::Agent) {
        add("failed", QStringLiteral("Its reviewer stopped, and another started"), m.from, m.to, less);
        return;
    }
    // Its verdict: the task's log has it for every run, reviews.json for this one.
    QString verdict, text;
    if (m.to) {
        const qint64 from = m.from ? m.from : m.to - kSlack;
        if (const auto* e = entry(m.to, from - kSlack, m.to + kSlack, [](const taskboard::Entry& e) { return e.kind == QLatin1String("verdict"); })) {
            const QString head = e->text.section(QLatin1Char('\n'), 0, 0);
            text = e->text.section(QStringLiteral("\n\n"), 1).trimmed();
            for (const Verdict v : {Verdict::Accept, Verdict::FollowUps, Verdict::SendBack, Verdict::NeedsYou})
                if (head.contains(QStringLiteral("): ") + verdictLabel(verdictName(v)) + QLatin1Char('.'))) verdict = verdictName(v);
        }
        qint64 off = -1;
        if (verdict.isEmpty())
            for (const QJsonValue& v : m_r.reviews) {
                const QJsonObject e = v.toObject();
                const qint64 at = msOf(str(e, "at"));
                if (at >= from - kSlack && at <= m.to + kSlack && str(e, "by") != QLatin1String("lead") && !str(e, "verdict").isEmpty() &&
                    (off < 0 || qAbs(at - m.to) <= off)) {
                    off = qAbs(at - m.to);
                    verdict = str(e, "verdict");
                    text = str(e, "text");
                }
            }
    }
    if (verdict == QLatin1String("send_back")) {
        Step& s = add("failed", QStringLiteral("Reviewer sent it back"), m.from, m.to, less);
        say(s, text);
    } else if (verdict == QLatin1String("accept") || verdict == QLatin1String("follow_ups")) {
        Step& s = add("done", verdict == QLatin1String("accept") ? QStringLiteral("Reviewer approved it")
                                                                 : QStringLiteral("Reviewer approved it, with follow-ups"),
                      m.from, m.to, less);
        if (!text.isEmpty()) s.o[QStringLiteral("body")] = text;
    } else if (verdict == QLatin1String("needs_you")) {
        Step& s = add("done", QStringLiteral("Reviewer left it to you"), m.from, m.to, less);
        say(s, text);
    } else if (n->phase == Phase::Running) {
        add("failed", QStringLiteral("Reviewer sent it back"), m.from, m.to, less);
    } else {
        add("failed", QStringLiteral("Review ended without a verdict"), m.from, m.to, less);
    }
    m_verdictText = text;
    if (n->phase == Phase::Running) {
        m_fix = Fix::Reviewer;
        m_began = false;
        ++m_round;
        ++m_group;
    }
}

// How long something waited for you, when that's a minute or more.
void Builder::waitForYou(const Mark& m, const Mark* n, const QString& forWhat) {
    if (n && m.from && m.to && m.to - m.from >= kMinute)
        add("wait", QStringLiteral("Waited for you") + (forWhat.isEmpty() ? QString() : QStringLiteral(": ") + forWhat), m.from, m.to);
}

void Builder::sentBack(const Mark& m, const QString& verdictText) {
    const taskboard::Entry* e = m.to ? entry(m.to, m.to - 20000, m.to + 20000, [&](const taskboard::Entry& e) {
        return e.kind == QLatin1String("feedback") && isWorker(e.to);
    }) : nullptr;
    const QString from = e ? e->from : m.with;
    if (from.endsWith(QLatin1String(" reviewer"))) {
        m_fix = Fix::Reviewer;  // its verdict's step says so
    } else {
        const bool lead = from == QLatin1String("lead") || (e && from != QLatin1String("you") && m.with == QLatin1String("lead"));
        m_fix = lead ? Fix::Lead : Fix::You;
        Step& s = note("failed", lead ? QStringLiteral("The lead sent it back") : QStringLiteral("You sent it back"), m.to);
        // The reviewer's own words passed on: its step has them.
        if (e && e->text.simplified() != verdictText.simplified()) say(s, e->text);
        // Then what's being fixed is what the reviewer found.
        else if (e && !verdictText.isEmpty()) m_fix = Fix::Reviewer;
    }
    m_began = false;
    ++m_round;
    ++m_group;
}

void Builder::decide(qsizetype i) {
    const Mark& m = m_marks[i];
    const Mark* n = next(i);
    const bool lead = m.with == QLatin1String("lead");
    if (!n) {
        const QString text = lead ? QStringLiteral("Waiting for the lead to decide") : QStringLiteral("Waiting for you to decide");
        current(text, text, m.from);
        return;
    }
    if (n->phase == Phase::Decide) {
        if (!lead) return;
        Step& s = add("done", QStringLiteral("The lead left it to you"), m.from, m.to);
        if (const auto* e = m.to ? entry(m.to, m.to - kSlack, m.to + kSlack, [](const taskboard::Entry& e) {
                return e.kind == QLatin1String("escalate");
            }) : nullptr)
            say(s, e->text);
        return;
    }
    if (lead && m.from && m.to && m.to - m.from >= kMinute) add("wait", QStringLiteral("Waited for the lead"), m.from, m.to);
    if (!lead) waitForYou(m, n);
    if (n->phase == Phase::Running) sentBack(m, m_verdictText);
    else if (n->phase == Phase::Checking) note("done", QStringLiteral("You ran the checks again"), m.to);
}

void Builder::ask(qsizetype i) {
    const Mark& m = m_marks[i];
    const Mark* n = next(i);
    const bool lead = m.with == QLatin1String("lead");
    QString question = m.reason;
    if (m.from)
        // Asked before it went from the lead to you, maybe.
        if (const auto* e = entry(m.from, 0, m.from + kSlack, [&](const taskboard::Entry& e) {
                return e.kind == QLatin1String("question") && isWorker(e.from);
            }))
            question = e->text;
    if (!n) {
        const QString text = lead ? QStringLiteral("Waiting for the lead's answer") : QStringLiteral("Waiting for your answer");
        current(text, text, m.from);
        say(m_steps.last(), question);
        return;
    }
    if (n->phase == Phase::Ask && n->with != m.with) {
        Step& s = add("done", lead ? QStringLiteral("The lead left a question to you") : QStringLiteral("A question went to the lead"),
                      m.from, m.to);
        say(s, question);
        return;
    }
    const taskboard::Entry* a = m.to ? entry(m.to, m.to - kSlack, m.to + kSlack, [&](const taskboard::Entry& e) {
        return isWorker(e.to) && (e.kind == QLatin1String("answer") || e.kind == QLatin1String("message") || e.kind == QLatin1String("overrule"));
    }) : nullptr;
    const bool byLead = a ? a->from == QLatin1String("lead") : lead;
    if (n->phase != Phase::Running) {
        Step& s = add("failed", QStringLiteral("Its worker's question wasn't answered"), m.from, m.to);
        say(s, question);
        return;
    }
    Step& s = add("done", byLead ? QStringLiteral("The lead answered a question") : QStringLiteral("You answered a question"), m.from, m.to);
    s.o[QStringLiteral("who")] = byLead ? QStringLiteral("lead") : QStringLiteral("you");
    say(s, question, a ? question.trimmed() + QStringLiteral("\n\n**Answer:** ") + a->text.trimmed() : question);
}

void Builder::upcoming() {
    if (m_marks.isEmpty()) return;
    const Phase p = m_marks.constLast().phase;
    const bool work = p == Phase::Running || p == Phase::Ask || p == Phase::Stuck || p == Phase::Stopped;
    if (work && !m_checksNone) add("next", QStringLiteral("Checks"), 0, 0);
    if (work || p == Phase::Checking) add("next", QStringLiteral("Review"), 0, 0);
}

QJsonArray Builder::folded() const {
    QJsonArray out;
    qsizetype shown = 0;
    for (const Step& s : m_steps)
        if (str(s.o, "state") != QLatin1String("next")) ++shown;
    // The oldest rounds, as many as it takes; never the one it's in.
    const int last = m_steps.isEmpty() ? 0 : m_steps.constLast().group;
    qsizetype cut = 0;
    while (shown - cut > kMaxSteps && cut < m_steps.size() && m_steps[cut].group < last) {
        const int g = m_steps[cut].group;
        while (cut < m_steps.size() && m_steps[cut].group == g) ++cut;
    }
    auto fold = [&](qsizetype from, qsizetype to, const QString& text) {
        QJsonArray in;
        for (qsizetype i = from; i < to; ++i) in << m_steps[i].o;
        QJsonObject o{{QStringLiteral("key"), QStringLiteral("fold:%1").arg(from)}, {QStringLiteral("state"), QStringLiteral("fold")},
                      {QStringLiteral("text"), text}, {QStringLiteral("steps"), in}};
        const qint64 a = m_steps[from].from, b = m_steps[to - 1].to;
        if (a && b && b >= a) o[QStringLiteral("ms")] = double(b - a);
        out << o;
    };
    if (cut > 0) {
        QSet<int> rounds;
        for (qsizetype i = 0; i < cut; ++i) rounds.insert(m_steps[i].group);
        fold(0, cut, rounds.size() == 1 ? QStringLiteral("1 earlier round") : QStringLiteral("%1 earlier rounds").arg(rounds.size()));
    }
    // One round that goes on and on (many questions, say).
    if (shown - cut > kMaxRoundSteps) {
        const qsizetype to = shown - kMaxSteps;
        fold(cut, to, QStringLiteral("%1 earlier steps").arg(to - cut) + (cut ? QStringLiteral(" of this round") : QString()));
        cut = to;
    }
    for (qsizetype i = cut; i < m_steps.size(); ++i) out << m_steps[i].o;
    return out;
}

QJsonObject Builder::build() {
    qint64 began = 0, ended = 0;
    bool started = false;
    for (qsizetype i = 0; i < m_marks.size(); ++i) {
        const Mark& m = m_marks[i];
        const Mark* n = next(i);
        if (m.phase == Phase::Running && !started) {
            started = true;
            began = m.from;
        }
        switch (m.phase) {
        case Phase::Draft: break;
        case Phase::Ready: ready(i); break;
        case Phase::Running: running(i); break;
        case Phase::Checking: checking(i); break;
        case Phase::Agent: agent(i); break;
        case Phase::Decide: {
            // Its verdict was acted on at once: never yours, only on its way.
            const bool passing = i > 0 && m_marks[i - 1].phase == Phase::Agent && n && n->phase != Phase::Decide &&
                                 (m.from && m.to && m.to - m.from < kMinute) &&
                                 entry(m.to, m.to - kSlack, m.to + 20000, [&](const taskboard::Entry& e) {
                                     return (e.kind == QLatin1String("feedback") || e.kind == QLatin1String("accepted")) &&
                                            e.from.endsWith(QLatin1String(" reviewer"));
                                 });
            if (!passing) decide(i);
            else if (n->phase == Phase::Running) sentBack(m, m_verdictText);
            break;
        }
        case Phase::Ask: ask(i); break;
        case Phase::Stuck: {
            const QString what = waitedOn(m.kind);
            if (n) {
                waitForYou(m, n, what);
            } else {
                const QString text = QStringLiteral("Waiting for you: ") + what;
                current(text, text, m.from);
            }
            break;
        }
        case Phase::Stopped: {
            Step& s = note("failed", QStringLiteral("Its worker stopped"), m.from);
            say(s, m.reason.left(1).toUpper() + m.reason.mid(1));
            if (n) waitForYou(m, n);
            else current(QStringLiteral("Waiting for you to decide"), QStringLiteral("Waiting for you to decide"), m.from);
            break;
        }
        case Phase::Stale: {
            Step& s = note("failed", QStringLiteral("What it's built on changed"), m.from);
            say(s, m.reason);
            if (n) waitForYou(m, n);
            else current(QStringLiteral("Waiting for you to decide"), QStringLiteral("Waiting for you to decide"), m.from);
            break;
        }
        case Phase::Done: {
            const QString by = m.by.isEmpty() ? m_it.acceptedBy : m.by;
            note("done", by == QLatin1String("you")    ? QStringLiteral("You accepted it")
                         : by == QLatin1String("lead") ? QStringLiteral("The lead accepted it")
                                                       : QStringLiteral("Accepted"),
                 m.from);
            ended = m.from;
            break;
        }
        case Phase::Dropped:
            note("failed", QStringLiteral("Dropped"), m.from);
            ended = m.from;
            break;
        }
    }
    if (m_steps.isEmpty()) return {};
    upcoming();
    QSet<QString> keys;
    for (Step& s : m_steps) {
        // The same from one look to the next, so what's open stays open.
        const QString base = QStringLiteral("%1:%2").arg(s.from).arg(str(s.o, "text"));
        QString key = base;
        for (int k = 2; keys.contains(key); ++k) key = QStringLiteral("%1:%2").arg(base).arg(k);
        keys.insert(key);
        s.o[QStringLiteral("key")] = key;
    }

    QJsonObject out{{QStringLiteral("round"), m_round}, {QStringLiteral("steps"), folded()}};
    if (began) out[QStringLiteral("began")] = isoOf(began);
    if (!m_nowText.isEmpty()) {
        QJsonObject now{{QStringLiteral("text"), m_nowText}, {QStringLiteral("round"), m_round}};
        if (m_since) now[QStringLiteral("since")] = isoOf(m_since);
        if (m_less) now[QStringLiteral("less_ms")] = double(m_less);
        if (began) now[QStringLiteral("began")] = isoOf(began);
        out[QStringLiteral("now")] = now;
        out[QStringLiteral("headline")] = stepHeadline(now, m_now);
        if (began) out[QStringLiteral("total_ms")] = double(m_now - began);
        return out;
    }
    QString headline = m_it.state == State::Dropped ? QStringLiteral("Dropped") : QStringLiteral("Accepted");
    if (m_it.state != State::Done && m_it.state != State::Dropped) headline = str(m_steps.constLast().o, "text");
    if (m_round > 1) headline += QStringLiteral(" · %1 rounds").arg(m_round);
    if (ended) out[QStringLiteral("ended")] = isoOf(ended);
    if (began && ended >= began) {
        out[QStringLiteral("total_ms")] = double(ended - began);
        headline += QStringLiteral(" · %1 in all").arg(stepTime(ended - began));
    }
    out[QStringLiteral("headline")] = headline;
    return out;
}

}  // namespace

QJsonObject timeline(const Item& it, const TimelineRecords& records, const TimelineLive& live, qint64 nowMs) {
    return Builder(it, records, live, nowMs).build();
}

}  // namespace queue
