#include "queue.h"

#include "taskboard.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QProcess>
#include <QRegularExpression>

#include <algorithm>
#include <climits>

namespace queue {

namespace {

struct StateName {
    State state;
    const char* name;
};
const StateName kStates[] = {
    {State::Draft, "draft"},       {State::Ready, "ready"},   {State::Running, "running"},
    {State::Checking, "checking"}, {State::Review, "review"}, {State::Blocked, "blocked"},
    {State::Stale, "stale"},       {State::Done, "done"},     {State::Dropped, "dropped"},
};

// The known front matter keys, in the order a new file gets them.
const QStringList kItemKeys = {
    QStringLiteral("title"),    QStringLiteral("state"),     QStringLiteral("worker"),     QStringLiteral("after"),
    QStringLiteral("after_mode"), QStringLiteral("stack"),   QStringLiteral("done_when"),  QStringLiteral("timeout"),
    QStringLiteral("budget_usd"), QStringLiteral("order"),   QStringLiteral("sandbox"),    QStringLiteral("created"),
    QStringLiteral("task"),     QStringLiteral("worker_id"), QStringLiteral("branch"),     QStringLiteral("base"),
    QStringLiteral("worktree"), QStringLiteral("started"),   QStringLiteral("reported"),   QStringLiteral("checks"),
    QStringLiteral("reason"),   QStringLiteral("auto_rounds"), QStringLiteral("fixes"),    QStringLiteral("fix_of"),
    QStringLiteral("checked"),  QStringLiteral("checks_detail"), QStringLiteral("finished"), QStringLiteral("worktree_note"),
};
const QStringList kStackKeys = {QStringLiteral("title"), QStringLiteral("items")};
// What a phase of a stack plan may set under its heading.
const QStringList kPhaseKeys = {QStringLiteral("worker"),  QStringLiteral("done_when"),  QStringLiteral("after_mode"),
                                QStringLiteral("timeout"), QStringLiteral("budget_usd"), QStringLiteral("sandbox")};

const QRegularExpression& keyLine() {
    static const QRegularExpression re(QStringLiteral("^([A-Za-z_][A-Za-z0-9_-]*):(?:\\s|$)"));
    return re;
}

QString unquote(QString v) {
    v = v.trimmed();
    if (v.size() >= 2 && v.startsWith(QLatin1Char('"')) && v.endsWith(QLatin1Char('"'))) {
        QString out;
        const QString in = v.mid(1, v.size() - 2);
        for (int i = 0; i < in.size(); ++i) {
            if (in.at(i) == QLatin1Char('\\') && i + 1 < in.size()) ++i;
            out += in.at(i);
        }
        return out;
    }
    if (v.size() >= 2 && v.startsWith(QLatin1Char('\'')) && v.endsWith(QLatin1Char('\'')))
        return v.mid(1, v.size() - 2).replace(QStringLiteral("''"), QStringLiteral("'"));
    return v;
}

// The value of a field's text: what follows "key:" with a trailing " # …"
// comment removed (a '#' not after a space, as in "issue #42", stays), and
// an indented "- x" list under the key read as [x, …].
QString valueOf(const QString& raw) {
    const QStringList lines = raw.split(QLatin1Char('\n'));
    QString v = lines.first().mid(lines.first().indexOf(QLatin1Char(':')) + 1).trimmed();
    if (v.startsWith(QLatin1Char('"')) || v.startsWith(QLatin1Char('\''))) {
        // A quoted value ends at its closing quote; a comment may follow.
        const QChar q = v.at(0);
        for (int i = 1; i < v.size(); ++i) {
            if (q == QLatin1Char('"') && v.at(i) == QLatin1Char('\\')) {
                ++i;
                continue;
            }
            if (v.at(i) != q) continue;
            if (q == QLatin1Char('\'') && i + 1 < v.size() && v.at(i + 1) == q) {
                ++i;
                continue;
            }
            v.truncate(i + 1);
            break;
        }
    } else {
        static const QRegularExpression comment(QStringLiteral("(^|\\s+)#(\\s.*)?$"));
        v.remove(comment);
    }
    if (v.isEmpty() && lines.size() > 1) {
        QStringList entries;
        for (int i = 1; i < lines.size(); ++i) {
            const QString l = lines.at(i).trimmed();
            if (l.startsWith(QLatin1String("- "))) entries << l.mid(2).trimmed();
        }
        if (!entries.isEmpty()) return QLatin1Char('[') + entries.join(QStringLiteral(", ")) + QLatin1Char(']');
    }
    return v.trimmed();
}

QStringList listOf(const QString& value) {
    QString v = value.trimmed();
    if (v.startsWith(QLatin1Char('[')) && v.endsWith(QLatin1Char(']'))) v = v.mid(1, v.size() - 2);
    QStringList out;
    for (const QString& part : v.split(QLatin1Char(','))) {
        const QString s = unquote(part);
        if (!s.isEmpty()) out << s;
    }
    return out;
}

QString formatString(QString s) {
    s.replace(QLatin1Char('\n'), QLatin1Char(' '));
    if (s.isEmpty()) return s;
    static const QRegularExpression risky(QStringLiteral("(^[\\[\\]{}#&*!|>'\"%@,`-])|(:\\s)|(:$)|(\\s#)|(^\\s)|(\\s$)"));
    if (!risky.match(s).hasMatch()) return s;
    s.replace(QLatin1Char('\\'), QStringLiteral("\\\\"));
    s.replace(QLatin1Char('"'), QStringLiteral("\\\""));
    return QLatin1Char('"') + s + QLatin1Char('"');
}

QString formatList(const QStringList& l) {
    if (l.isEmpty()) return {};
    QStringList parts;
    for (const QString& s : l) parts << formatString(s);
    return QLatin1Char('[') + parts.join(QStringLiteral(", ")) + QLatin1Char(']');
}

bool isFalse(const QString& v) {
    const QString s = v.trimmed().toLower();
    return s == QLatin1String("false") || s == QLatin1String("no") || s == QLatin1String("off") || s == QLatin1String("0");
}

// Splits "---\n<fields>---\n<body>". No front matter: no fields, all body.
bool splitFrontMatter(const QString& text, QList<Field>* fields, QString* body, QString* error) {
    fields->clear();
    if (!text.startsWith(QLatin1String("---\n")) && text != QLatin1String("---")) {
        *body = text;
        return true;
    }
    int pos = 4;
    while (pos <= text.size()) {
        int end = text.indexOf(QLatin1Char('\n'), pos);
        const bool last = end < 0;
        if (last) end = text.size();
        QString line = text.mid(pos, end - pos);
        if (line.endsWith(QLatin1Char('\r'))) line.chop(1);
        if (line == QLatin1String("---")) {
            *body = last ? QString() : text.mid(end + 1);
            return true;
        }
        const auto m = keyLine().match(line);
        if (m.hasMatch())
            fields->append({m.captured(1), line});
        else if (!fields->isEmpty() && (line.isEmpty() || line.at(0).isSpace()) && !fields->last().key.isEmpty())
            fields->last().raw += QLatin1Char('\n') + line;
        else
            fields->append({QString(), line});  // a comment or stray line, kept as it was
        if (last) break;
        pos = end + 1;
    }
    if (error) *error = QStringLiteral("front matter has no closing ---");
    return false;
}

// Front matter for `keys`: lines from the file stay as they were while their
// value hasn't changed (comments and all), changed ones are rewritten in
// place, cleared ones go, unknown ones stay, and new ones follow in `keys`
// order. `current(key)` is the value to write ("" for absent or default),
// `normalize(key, raw)` the same for a line from the file.
QString renderFrontMatter(const QStringList& keys, const QList<Field>& fields,
                          const std::function<QString(const QString&)>& current,
                          const std::function<QString(const QString&, const QString&)>& normalize) {
    QString out = QStringLiteral("---\n");
    QStringList written;
    for (const Field& f : fields) {
        if (f.key.isEmpty() || !keys.contains(f.key)) {
            out += f.raw + QLatin1Char('\n');
            continue;
        }
        if (written.contains(f.key)) continue;
        written << f.key;
        const QString now = current(f.key);
        if (normalize(f.key, f.raw) == now)
            out += f.raw + QLatin1Char('\n');
        else if (!now.isEmpty())
            out += f.key + QStringLiteral(": ") + now + QLatin1Char('\n');
    }
    for (const QString& key : keys) {
        if (written.contains(key)) continue;
        const QString now = current(key);
        if (!now.isEmpty()) out += key + QStringLiteral(": ") + now + QLatin1Char('\n');
    }
    return out + QStringLiteral("---\n");
}

bool setItemField(Item& it, const QString& key, const QString& value, QString* error) {
    const QString v = unquote(value);
    if (key == QLatin1String("title")) it.title = v;
    else if (key == QLatin1String("state")) {
        if (v.isEmpty()) {
            it.state = State::Draft;
        } else if (const auto s = stateFromName(v)) {
            it.state = *s;
        } else {
            if (error) *error = QStringLiteral("unknown state '%1'").arg(v);
            return false;
        }
    } else if (key == QLatin1String("worker")) it.worker = v;
    else if (key == QLatin1String("after")) it.after = listOf(value);
    else if (key == QLatin1String("after_mode")) {
        if (v.isEmpty() || v == QLatin1String("accept")) it.afterMode = AfterMode::Accept;
        else if (v == QLatin1String("checks")) it.afterMode = AfterMode::Checks;
        else {
            if (error) *error = QStringLiteral("after_mode is accept or checks, not '%1'").arg(v);
            return false;
        }
    } else if (key == QLatin1String("stack")) it.stack = v;
    else if (key == QLatin1String("done_when")) it.doneWhen = v.isEmpty() ? QStringLiteral("verify") : v;
    else if (key == QLatin1String("timeout")) it.timeout = v;
    else if (key == QLatin1String("budget_usd")) it.budgetUsd = v;
    else if (key == QLatin1String("order")) {
        bool ok = false;
        const int n = v.toInt(&ok);
        it.order = ok ? std::optional<int>(n) : std::nullopt;
    } else if (key == QLatin1String("sandbox")) it.sandbox = !isFalse(v);
    else if (key == QLatin1String("created")) it.created = v;
    else if (key == QLatin1String("task")) it.task = v;
    else if (key == QLatin1String("worker_id")) it.workerId = v;
    else if (key == QLatin1String("branch")) it.branch = v;
    else if (key == QLatin1String("base")) it.base = v;
    else if (key == QLatin1String("worktree")) it.worktree = v;
    else if (key == QLatin1String("started")) it.started = v;
    else if (key == QLatin1String("reported")) it.reported = v;
    else if (key == QLatin1String("checks")) it.checks = v;
    else if (key == QLatin1String("reason")) it.reason = v;
    else if (key == QLatin1String("auto_rounds")) it.autoRounds = qMax(0, v.toInt());
    else if (key == QLatin1String("fixes")) it.fixes = listOf(value);
    else if (key == QLatin1String("fix_of")) it.fixOf = v;
    else if (key == QLatin1String("checked")) it.checked = v;
    else if (key == QLatin1String("checks_detail")) it.checksDetail = v;
    else if (key == QLatin1String("finished")) it.finished = v;
    else if (key == QLatin1String("worktree_note")) it.worktreeNote = v;
    return true;
}

QString itemField(const Item& it, const QString& key) {
    if (key == QLatin1String("title")) return formatString(it.title);
    if (key == QLatin1String("state")) return stateName(it.state);
    if (key == QLatin1String("worker")) return formatString(it.worker);
    if (key == QLatin1String("after")) return formatList(it.after);
    if (key == QLatin1String("after_mode")) return it.afterMode == AfterMode::Checks ? QStringLiteral("checks") : QString();
    if (key == QLatin1String("stack")) return formatString(it.stack);
    if (key == QLatin1String("done_when"))
        return it.doneWhen == QLatin1String("verify") ? QString() : formatString(it.doneWhen);
    if (key == QLatin1String("timeout")) return formatString(it.timeout);
    if (key == QLatin1String("budget_usd")) return formatString(it.budgetUsd);
    if (key == QLatin1String("order")) return it.order ? QString::number(*it.order) : QString();
    if (key == QLatin1String("sandbox")) return it.sandbox ? QString() : QStringLiteral("false");
    if (key == QLatin1String("created")) return formatString(it.created);
    if (key == QLatin1String("task")) return formatString(it.task);
    if (key == QLatin1String("worker_id")) return formatString(it.workerId);
    if (key == QLatin1String("branch")) return formatString(it.branch);
    if (key == QLatin1String("base")) return formatString(it.base);
    if (key == QLatin1String("worktree")) return formatString(it.worktree);
    if (key == QLatin1String("started")) return formatString(it.started);
    if (key == QLatin1String("reported")) return formatString(it.reported);
    if (key == QLatin1String("checks")) return formatString(it.checks);
    if (key == QLatin1String("reason")) return formatString(it.reason);
    if (key == QLatin1String("auto_rounds")) return it.autoRounds ? QString::number(it.autoRounds) : QString();
    if (key == QLatin1String("fixes")) return formatList(it.fixes);
    if (key == QLatin1String("fix_of")) return formatString(it.fixOf);
    if (key == QLatin1String("checked")) return formatString(it.checked);
    if (key == QLatin1String("checks_detail")) return formatString(it.checksDetail);
    if (key == QLatin1String("finished")) return formatString(it.finished);
    if (key == QLatin1String("worktree_note")) return formatString(it.worktreeNote);
    return {};
}

QString normalizeItemField(const QString& key, const QString& raw) {
    Item tmp;
    if (!setItemField(tmp, key, valueOf(raw), nullptr)) return QStringLiteral("\x01invalid");
    return itemField(tmp, key);
}

QHash<QString, const Item*> index(const QList<Item>& items) {
    QHash<QString, const Item*> byId;
    for (const Item& it : items) byId.insert(it.id, &it);
    return byId;
}

QString trimBlankLines(const QStringList& lines) {
    int from = 0, to = int(lines.size());
    while (from < to && lines.at(from).trimmed().isEmpty()) ++from;
    while (to > from && lines.at(to - 1).trimmed().isEmpty()) --to;
    if (from == to) return {};
    return lines.mid(from, to - from).join(QLatin1Char('\n')) + QLatin1Char('\n');
}

}  // namespace

// ---- States ----

QString stateName(State s) {
    for (const auto& n : kStates)
        if (n.state == s) return QString::fromLatin1(n.name);
    return {};
}

std::optional<State> stateFromName(const QString& name) {
    const QString n = name.trimmed().toLower();
    for (const auto& s : kStates)
        if (n == QLatin1String(s.name)) return s.state;
    return std::nullopt;
}

QString eventName(Event e) {
    switch (e) {
    case Event::MarkReady: return QStringLiteral("ready");
    case Event::Start: return QStringLiteral("start");
    case Event::Report: return QStringLiteral("report");
    case Event::ChecksPass: return QStringLiteral("pass checks");
    case Event::ChecksFail: return QStringLiteral("fail checks");
    case Event::Accept: return QStringLiteral("accept");
    case Event::SendBack: return QStringLiteral("send back");
    case Event::Retry: return QStringLiteral("retry");
    case Event::Ask: return QStringLiteral("block");
    case Event::Answer: return QStringLiteral("answer");
    case Event::Exit: return QStringLiteral("exit");
    case Event::Timeout: return QStringLiteral("time out");
    case Event::DependencyChanged: return QStringLiteral("go stale");
    case Event::Drop: return QStringLiteral("drop");
    }
    return {};
}

bool holdsSlot(State s) { return s == State::Running || s == State::Checking || s == State::Blocked; }

bool started(State s) {
    return s == State::Running || s == State::Checking || s == State::Blocked || s == State::Review;
}

Transition next(State s, Event e, int autoRoundsUsed) {
    auto to = [](State t) { return Transition{t, {}}; };
    switch (e) {
    case Event::MarkReady:
        if (s == State::Draft) return to(State::Ready);
        break;
    case Event::Start:
        if (s == State::Ready) return to(State::Running);
        break;
    case Event::Report:
        if (s == State::Running) return to(State::Checking);
        break;
    case Event::ChecksPass:
        if (s == State::Checking) return to(State::Review);
        break;
    case Event::ChecksFail:
        if (s == State::Checking) return to(autoRoundsUsed < kMaxAutoRounds ? State::Running : State::Review);
        break;
    case Event::Accept:
        if (s == State::Review) return to(State::Done);
        break;
    case Event::SendBack:
        if (s == State::Review) return to(State::Running);
        break;
    case Event::Retry:
        if (s == State::Review || s == State::Blocked || s == State::Stale) return to(State::Ready);
        break;
    case Event::Ask:
        if (s == State::Running) return to(State::Blocked);
        break;
    case Event::Answer:
        if (s == State::Blocked) return to(State::Running);
        break;
    case Event::Exit:
    case Event::Timeout:
        if (s == State::Running) return to(State::Review);
        break;
    case Event::DependencyChanged:
        if (started(s)) return to(State::Stale);
        break;
    case Event::Drop:
        if (s != State::Dropped) return to(State::Dropped);
        return {std::nullopt, QStringLiteral("already dropped")};
    }
    return {std::nullopt, QStringLiteral("can't %1 an item that's %2").arg(eventName(e), stateName(s))};
}

bool apply(Item& it, Event e, QString* error, const QString& reason) {
    const Transition t = next(it.state, e, it.autoRounds);
    if (!t.ok()) {
        if (error) *error = t.error;
        return false;
    }
    it.state = *t.state;
    switch (e) {
    case Event::ChecksPass:
        it.checks = QStringLiteral("pass");
        it.reason.clear();
        break;
    case Event::ChecksFail:
        it.checks = QStringLiteral("fail");
        if (it.state == State::Running) ++it.autoRounds;
        else it.reason = reason.isEmpty() ? QStringLiteral("checks failed") : reason;
        break;
    case Event::SendBack:
        it.checks.clear();
        it.reason.clear();
        it.autoRounds = 0;
        break;
    case Event::Retry:
        it.task.clear();
        it.workerId.clear();
        it.branch.clear();
        it.base.clear();
        it.worktree.clear();
        it.started.clear();
        it.reported.clear();
        it.checks.clear();
        it.checksDetail.clear();
        it.checked.clear();
        it.finished.clear();
        it.worktreeNote.clear();
        it.reason.clear();
        it.autoRounds = 0;
        break;
    case Event::Ask: it.reason = reason; break;
    case Event::Answer:
    case Event::Start: it.reason.clear(); break;
    case Event::Exit: it.reason = reason.isEmpty() ? QStringLiteral("worker exited") : reason; break;
    case Event::Timeout: it.reason = reason.isEmpty() ? QStringLiteral("timed out") : reason; break;
    case Event::DependencyChanged: it.reason = reason.isEmpty() ? QStringLiteral("base changed") : reason; break;
    default: break;
    }
    return true;
}

// ---- Ids and paths ----

QString newItemId(const std::function<bool(const QString&)>& taken, const std::function<int(int)>& random) {
    return taskboard::newId(taken, random, QStringLiteral("q"));
}

QString newStackId(const std::function<bool(const QString&)>& taken, const std::function<int(int)>& random) {
    return taskboard::newId(taken, random, QStringLiteral("s"));
}

bool isItemId(const QString& s) {
    static const QRegularExpression re(QStringLiteral("^q[a-z2-9]{4}$"));
    return re.match(s).hasMatch();
}

bool isStackId(const QString& s) {
    static const QRegularExpression re(QStringLiteral("^s[a-z2-9]{4}$"));
    return re.match(s).hasMatch();
}

QString queueDir(const QString& repoRoot) { return QDir(repoRoot).filePath(QStringLiteral(".cortland/queue")); }

QString itemPath(const QString& dir, const QString& id) { return QDir(dir).filePath(id + QStringLiteral(".md")); }

QString stackPath(const QString& dir, const QString& id) {
    return QDir(dir).filePath(QStringLiteral("stacks/") + id + QStringLiteral(".md"));
}

// ---- Files ----

std::optional<Item> parseItem(const QString& text, const QString& id, QString* error) {
    Item it;
    it.id = id;
    if (!splitFrontMatter(text, &it.fields, &it.body, error)) return std::nullopt;
    for (const Field& f : it.fields) {
        if (!kItemKeys.contains(f.key)) continue;
        if (!setItemField(it, f.key, valueOf(f.raw), error)) return std::nullopt;
    }
    return it;
}

QString renderItem(const Item& it) {
    return renderFrontMatter(
               kItemKeys, it.fields, [&](const QString& k) { return itemField(it, k); }, normalizeItemField) +
           it.body;
}

std::optional<Stack> parseStackFile(const QString& text, const QString& id, QString* error) {
    Stack st;
    st.id = id;
    if (!splitFrontMatter(text, &st.fields, &st.body, error)) return std::nullopt;
    for (const Field& f : st.fields) {
        if (f.key == QLatin1String("title")) st.title = unquote(valueOf(f.raw));
        else if (f.key == QLatin1String("items")) st.items = listOf(valueOf(f.raw));
    }
    return st;
}

QString renderStack(const Stack& st) {
    auto current = [&](const Stack& s, const QString& k) {
        if (k == QLatin1String("title")) return formatString(s.title);
        if (k == QLatin1String("items")) return formatList(s.items);
        return QString();
    };
    auto normalize = [&](const QString& k, const QString& raw) {
        Stack tmp;
        if (k == QLatin1String("title")) tmp.title = unquote(valueOf(raw));
        else tmp.items = listOf(valueOf(raw));
        return current(tmp, k);
    };
    return renderFrontMatter(kStackKeys, st.fields, [&](const QString& k) { return current(st, k); }, normalize) +
           st.body;
}

bool isStackPlan(const QString& text) {
    QList<Field> fields;
    QString body;
    if (!splitFrontMatter(text, &fields, &body, nullptr)) return false;
    for (const Field& f : fields)
        if (f.key == QLatin1String("stack")) return unquote(valueOf(f.raw)).toLower() == QLatin1String("true");
    return false;
}

std::optional<ParsedStack> parseStackPlan(const QString& text, const std::function<bool(const QString&)>& taken,
                                          const std::function<int(int)>& random, QString* error) {
    auto plan = parseItem(text, QString(), error);
    if (!plan) return std::nullopt;

    // Split the body at "## " headings outside code fences.
    QStringList preamble;
    struct Section {
        QString title;
        QStringList lines;
    };
    QList<Section> sections;
    bool fenced = false;
    for (const QString& line : plan->body.split(QLatin1Char('\n'))) {
        const QString t = line.trimmed();
        if (t.startsWith(QLatin1String("```")) || t.startsWith(QLatin1String("~~~"))) fenced = !fenced;
        if (!fenced && line.startsWith(QLatin1String("## "))) {
            QString title = line.mid(3).trimmed();
            while (title.endsWith(QLatin1Char('#'))) title.chop(1);
            sections.append({title.trimmed(), {}});
            continue;
        }
        (sections.isEmpty() ? preamble : sections.last().lines) << line;
    }
    if (sections.isEmpty()) {
        if (error) *error = QStringLiteral("a stack: true file needs one \"## \" section per phase");
        return std::nullopt;
    }

    QStringList made;
    auto isTaken = [&](const QString& id) { return made.contains(id) || (taken && taken(id)); };
    ParsedStack out;
    out.stack.id = newStackId(isTaken, random);
    made << out.stack.id;
    out.stack.title = plan->title;
    out.stack.body = trimBlankLines(preamble);

    // Every phase starts from the plan's fields, less what's the plan's own.
    Item templ = *plan;
    templ.fields.clear();
    for (const Field& f : plan->fields)
        if (!f.key.isEmpty() && f.key != QLatin1String("title") && f.key != QLatin1String("stack") &&
            f.key != QLatin1String("after"))
            templ.fields << f;

    QStringList previous = plan->after;
    for (const Section& sec : sections) {
        Item it = templ;
        it.id = newItemId(isTaken, random);
        made << it.id;
        it.title = sec.title;
        it.stack = out.stack.id;
        it.after = previous;
        int i = 0;
        while (i < sec.lines.size() && sec.lines.at(i).trimmed().isEmpty()) ++i;
        for (; i < sec.lines.size(); ++i) {
            const auto m = keyLine().match(sec.lines.at(i));
            if (!m.hasMatch() || !kPhaseKeys.contains(m.captured(1))) break;
            if (!setItemField(it, m.captured(1), valueOf(sec.lines.at(i)), error)) return std::nullopt;
        }
        it.body = trimBlankLines(sec.lines.mid(i));
        out.stack.items << it.id;
        previous = {it.id};
        out.items << it;
    }
    return out;
}

// ---- Rules ----

bool canMarkReady(const Item& it, bool repoHasChecks, QString* why) {
    const Transition t = next(it.state, Event::MarkReady);
    if (!t.ok()) {
        if (why) *why = t.error;
        return false;
    }
    if (!repoHasChecks) {
        const QString dw = it.doneWhen.trimmed();
        const bool sentence = dw.compare(QLatin1String("verify"), Qt::CaseInsensitive) != 0 &&
                              dw.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts).size() >= 2;
        if (!sentence) {
            if (why)
                *why = QStringLiteral("this repo has no checks: done_when must be a sentence the worker reports "
                                      "against");
            return false;
        }
    }
    return true;
}

bool depsMet(const Item& it, const Lookup& lookup, QString* why) {
    for (const QString& id : it.after) {
        const Item* d = lookup ? lookup(id) : nullptr;
        QString wait;
        if (!d) wait = QStringLiteral("%1 not found").arg(id);
        else if (d->state == State::Dropped) wait = QStringLiteral("%1 was dropped").arg(id);
        else if (d->state == State::Done) continue;
        else if (it.afterMode == AfterMode::Checks && d->state == State::Review && d->checks == QLatin1String("pass"))
            continue;
        else if (it.afterMode == AfterMode::Checks) wait = QStringLiteral("waits for %1 to pass its checks").arg(id);
        else wait = QStringLiteral("waits for %1 to be accepted").arg(id);
        if (why) *why = wait;
        return false;
    }
    return true;
}

Base decideBase(const Item& it, const Lookup& lookup, const IsMerged& isMerged, const QString& defaultBranch) {
    QList<const Item*> unmerged;
    QStringList unmergedIds;
    for (const QString& id : it.after) {
        const Item* d = lookup ? lookup(id) : nullptr;
        if (d && !d->branch.isEmpty() && isMerged && isMerged(d->branch)) continue;
        unmerged << d;
        unmergedIds << id;
    }
    Base b;
    if (unmerged.isEmpty()) {
        b.kind = Base::Default;
        b.branch = defaultBranch;
    } else if (unmerged.size() == 1) {
        if (unmerged.first() && !unmerged.first()->branch.isEmpty()) {
            b.kind = Base::Dependency;
            b.branch = unmerged.first()->branch;
        } else {
            b.kind = Base::Wait;
            b.waitReason = QStringLiteral("%1 has no branch yet").arg(unmergedIds.first());
        }
    } else {
        b.kind = Base::Wait;
        if (unmergedIds.size() == 2) {
            b.waitReason = QStringLiteral("merge %1 or %2 first").arg(unmergedIds.at(0), unmergedIds.at(1));
        } else {
            const QString last = unmergedIds.takeLast();
            b.waitReason = QStringLiteral("merge all but one of %1 and %2 first")
                               .arg(unmergedIds.join(QStringLiteral(", ")), last);
        }
    }
    return b;
}

QList<const Item*> panelOrder(const QList<Item>& items) {
    QList<const Item*> out;
    for (const Item& it : items) out << &it;
    std::stable_sort(out.begin(), out.end(), [](const Item* a, const Item* b) {
        const int oa = a->order.value_or(INT_MAX), ob = b->order.value_or(INT_MAX);
        if (oa != ob) return oa < ob;
        if (a->created != b->created) return a->created < b->created;
        return a->id < b->id;
    });
    return out;
}

Pick pickNext(const QList<Item>& items, int maxRunning, const IsMerged& isMerged, const QString& defaultBranch) {
    Pick pick;
    const auto byId = index(items);
    const Lookup lookup = [&](const QString& id) { return byId.value(id, nullptr); };
    int busy = 0;
    for (const Item& it : items)
        if (holdsSlot(it.state)) ++busy;
    const QList<const Item*> ordered = panelOrder(items);
    if (busy >= maxRunning) {
        for (const Item* it : ordered)
            if (it->state == State::Ready)
                pick.waiting.insert(it->id, QStringLiteral("no free slot (%1 running of %2)").arg(busy).arg(maxRunning));
        return pick;
    }
    for (const Item* it : ordered) {
        if (it->state != State::Ready) continue;
        QString why;
        if (!depsMet(*it, lookup, &why)) {
            pick.waiting.insert(it->id, why);
            continue;
        }
        const Base base = decideBase(*it, lookup, isMerged, defaultBranch);
        if (base.kind == Base::Wait) {
            pick.waiting.insert(it->id, base.waitReason);
            continue;
        }
        pick.id = it->id;
        pick.base = base;
        break;
    }
    return pick;
}

QStringList staleAfter(const QList<Item>& items, const QString& depId) {
    QStringList out;
    for (const Item& it : items)
        if (it.after.contains(depId) && started(it.state)) out << it.id;
    return out;
}

void addFix(Item& owner, Item& fix, Stack* stack) {
    fix.fixOf = owner.id;
    fix.state = State::Draft;
    if (fix.title.isEmpty()) fix.title = QStringLiteral("Fix: %1").arg(owner.title.isEmpty() ? owner.id : owner.title);
    if (!owner.fixes.contains(fix.id)) owner.fixes << fix.id;
    if (stack && !stack->items.isEmpty()) {
        fix.stack = stack->id;
        fix.after = {stack->items.last()};
        if (!stack->items.contains(fix.id)) stack->items << fix.id;
    } else {
        fix.stack.clear();
        fix.after = {owner.id};
    }
}

bool createItem(const QString& dir, const Item& it, QString* error) {
    return taskboard::createNew(itemPath(dir, it.id), renderItem(it), error, false);
}

bool saveItem(const QString& dir, const Item& it, QString* error) {
    return taskboard::save(itemPath(dir, it.id), renderItem(it), error);
}

bool createStack(const QString& dir, const Stack& st, QString* error) {
    return taskboard::createNew(stackPath(dir, st.id), renderStack(st), error, false);
}

bool saveStack(const QString& dir, const Stack& st, QString* error) {
    return taskboard::save(stackPath(dir, st.id), renderStack(st), error);
}

QList<Item> loadItems(const QString& dir, QStringList* errors) {
    QList<Item> out;
    const QFileInfoList files =
        QDir(dir).entryInfoList({QStringLiteral("*.md")}, QDir::Files | QDir::NoDotAndDotDot, QDir::Name);
    for (const QFileInfo& fi : files) {
        if (!isItemId(fi.completeBaseName())) continue;  // the folder watcher names those (phase 3)
        QFile f(fi.filePath());
        if (!f.open(QIODevice::ReadOnly)) {
            if (errors) *errors << QStringLiteral("%1: can't read").arg(fi.fileName());
            continue;
        }
        QString why;
        if (auto it = parseItem(QString::fromUtf8(f.readAll()), fi.completeBaseName(), &why))
            out << *it;
        else if (errors)
            *errors << QStringLiteral("%1: %2").arg(fi.fileName(), why);
    }
    return out;
}

std::optional<Item> loadItem(const QString& dir, const QString& id, QString* error) {
    if (!isItemId(id)) {
        if (error) *error = QStringLiteral("'%1' isn't a queue item id").arg(id);
        return std::nullopt;
    }
    QFile f(itemPath(dir, id));
    if (!f.open(QIODevice::ReadOnly)) {
        if (error) *error = QStringLiteral("No queue item %1").arg(id);
        return std::nullopt;
    }
    return parseItem(QString::fromUtf8(f.readAll()), id, error);
}

std::optional<Stack> loadStack(const QString& dir, const QString& id, QString* error) {
    QFile f(stackPath(dir, id));
    if (!isStackId(id) || !f.open(QIODevice::ReadOnly)) {
        if (error) *error = QStringLiteral("No stack %1").arg(id);
        return std::nullopt;
    }
    return parseStackFile(QString::fromUtf8(f.readAll()), id, error);
}

// ---- The runner's helpers ----

QString reportPath(const QString& dir, const QString& id) {
    return QDir(dir).filePath(QStringLiteral("reports/") + id + QStringLiteral(".md"));
}

QString slug(const QString& title) {
    QString out;
    bool dash = false;
    for (const QChar c : title.toLower()) {
        if ((c >= QLatin1Char('a') && c <= QLatin1Char('z')) || (c >= QLatin1Char('0') && c <= QLatin1Char('9'))) {
            if (dash && !out.isEmpty()) out += QLatin1Char('-');
            out += c;
            dash = false;
        } else {
            dash = true;
        }
        if (out.size() >= 40) break;
    }
    while (out.endsWith(QLatin1Char('-'))) out.chop(1);
    return out.isEmpty() ? QStringLiteral("item") : out;
}

QString branchFor(const Item& it, const std::function<bool(const QString&)>& taken) {
    const QString base = QStringLiteral("queue/%1-%2").arg(it.id, slug(it.title));
    if (!taken || !taken(base)) return base;
    for (int n = 2; n < 1000; ++n) {
        const QString b = base + QLatin1Char('-') + QString::number(n);
        if (!taken(b)) return b;
    }
    return base;
}

QStringList workerArgv(const Item& it, const QString& fallback) {
    const QString cmd = it.worker.trimmed().isEmpty() ? fallback.trimmed() : it.worker.trimmed();
    return QProcess::splitCommand(cmd);
}

QString taskRequest(const Item& it, const QList<Handoff>& deps) {
    QString out = QStringLiteral("Queue item %1: %2\n\n").arg(it.id, it.title.isEmpty() ? it.id : it.title);
    out += it.body.trimmed() + QLatin1Char('\n');
    if (!deps.isEmpty()) {
        out += QStringLiteral(
            "\n## Handoff\n\nThis item builds on the work below. Read each one's spec and report first, so you know "
            "what already exists; don't redo or change it here (if it has a bug that blocks you, ask).\n");
        for (const Handoff& d : deps) {
            out += QStringLiteral("\n### %1: %2\n").arg(d.id, d.title.isEmpty() ? d.id : d.title);
            if (!d.branch.isEmpty()) out += QStringLiteral("Branch: %1\n").arg(d.branch);
            if (!d.file.isEmpty()) out += QStringLiteral("Spec: %1\n").arg(d.file);
            QString report = d.report.trimmed();
            if (report.size() > 4000) report = report.left(4000) + QStringLiteral("\n[… cut]");
            out += report.isEmpty() ? QStringLiteral("Report: none\n") : QStringLiteral("Report:\n%1\n").arg(report);
        }
    }
    return out;
}

QString workerPart(const Item& it) {
    QString part = QStringLiteral("Do queue item %1, as the request above describes, in this worktree").arg(it.id);
    if (!it.branch.isEmpty()) part += QStringLiteral(" (branch %1").arg(it.branch);
    if (!it.base.isEmpty()) part += QStringLiteral(", started from %1").arg(it.base);
    if (!it.branch.isEmpty()) part += QLatin1Char(')');
    part += QStringLiteral(". Commit your work on this branch; never merge, rebase or push. Cortland runs the "
                           "repository's checks when you report, and a person reviews the result. A bug outside "
                           "your item that doesn't block you: note it in your report.");
    return part;
}

QString workerDoneWhen(const Item& it) {
    const QString dw = it.doneWhen.trimmed();
    if (dw.isEmpty() || dw.compare(QLatin1String("verify"), Qt::CaseInsensitive) == 0)
        return QStringLiteral("The repository's checks pass (cortland-ctl verify --wait) and your work is committed.");
    return dw;
}

QString failureMessage(const QString& detail, const QString& tail) {
    QString out = QStringLiteral("The checks failed after your report:\n%1").arg(detail.trimmed());
    if (!tail.trimmed().isEmpty()) out += QStringLiteral("\n\nLast output:\n%1").arg(tail.trimmed().right(3000));
    out += QStringLiteral("\n\nFix it, commit, and report again with cortland-ctl report.");
    return out;
}

QJsonObject toJson(const Item& it, bool body) {
    QJsonObject o{{QStringLiteral("id"), it.id}, {QStringLiteral("title"), it.title},
                  {QStringLiteral("state"), stateName(it.state)}};
    auto put = [&](const char* k, const QString& v) {
        if (!v.isEmpty()) o[QLatin1String(k)] = v;
    };
    put("worker", it.worker);
    if (!it.after.isEmpty()) o[QStringLiteral("after")] = QJsonArray::fromStringList(it.after);
    if (it.afterMode == AfterMode::Checks) o[QStringLiteral("after_mode")] = QStringLiteral("checks");
    put("stack", it.stack);
    if (it.doneWhen != QLatin1String("verify")) o[QStringLiteral("done_when")] = it.doneWhen;
    if (it.order) o[QStringLiteral("order")] = *it.order;
    if (!it.sandbox) o[QStringLiteral("sandbox")] = false;
    put("created", it.created);
    put("task", it.task);
    put("worker_id", it.workerId);
    put("branch", it.branch);
    put("base", it.base);
    put("worktree", it.worktree);
    put("started", it.started);
    put("reported", it.reported);
    put("checks", it.checks);
    put("checked", it.checked);
    put("checks_detail", it.checksDetail);
    put("reason", it.reason);
    put("finished", it.finished);
    put("worktree_note", it.worktreeNote);
    if (it.autoRounds) o[QStringLiteral("auto_rounds")] = it.autoRounds;
    if (!it.fixes.isEmpty()) o[QStringLiteral("fixes")] = QJsonArray::fromStringList(it.fixes);
    put("fix_of", it.fixOf);
    if (body) o[QStringLiteral("spec")] = it.body;
    return o;
}

bool agentMay(const QString& action) {
    return action == QLatin1String("queue_add") || action == QLatin1String("queue_list") ||
           action == QLatin1String("queue_show") || action == QLatin1String("queue_status");
}

}  // namespace queue
