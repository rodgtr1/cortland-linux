#include "taskboard.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QSaveFile>

namespace taskboard {

namespace {

const QString kAlphabet = QStringLiteral("abcdefghjkmnpqrstuvwxyz23456789");

QString oneLine(QString s) {
    s.replace(QLatin1Char('\n'), QLatin1Char(' '));
    s.replace(QLatin1Char('|'), QStringLiteral("\\|"));
    return s.trimmed();
}

}  // namespace

Worker* Task::worker(const QString& id) {
    for (Worker& w : workers)
        if (w.id.compare(id, Qt::CaseInsensitive) == 0) return &w;
    return nullptr;
}

const Worker* Task::workerForPane(const QString& paneId) const {
    for (const Worker& w : workers)
        if (w.paneId == paneId) return &w;
    return nullptr;
}

QString newId(const std::function<bool(const QString&)>& taken, const std::function<int(int)>& random) {
    auto pick = [&](int n) { return random ? random(n) : int(QRandomGenerator::global()->bounded(n)); };
    for (int attempt = 0; attempt < 1000; ++attempt) {
        QString id = QStringLiteral("t");
        for (int i = 0; i < 4; ++i) id += kAlphabet.at(pick(int(kAlphabet.size())) % kAlphabet.size());
        if (!taken(id)) return id;
    }
    return {};
}

bool isTaskId(const QString& s) {
    static const QRegularExpression re(QStringLiteral("^t[a-z2-9]{4}$"));
    return re.match(s).hasMatch();
}

bool isWorkerId(const QString& s) {
    static const QRegularExpression re(QStringLiteral("^t[a-z2-9]{4}\\.[0-9]{1,4}$"));
    return re.match(s).hasMatch();
}

QString tasksDir(const QString& repoRoot, const QString& dir) {
    return QDir(repoRoot.isEmpty() ? dir : repoRoot).filePath(QStringLiteral(".cortland/tasks"));
}

bool createNew(const QString& path, const QString& contents, QString* error) {
    const QString folder = QFileInfo(path).absolutePath();
    if (!QDir().mkpath(folder)) {
        if (error) *error = QStringLiteral("Couldn't create %1").arg(folder);
        return false;
    }
    const QString ignore = QDir(folder).filePath(QStringLiteral(".gitignore"));
    if (!QFileInfo::exists(ignore)) {
        QFile f(ignore);
        if (f.open(QIODevice::WriteOnly | QIODevice::NewOnly))
            f.write("# Cortland task files: working notes between agents, not part of the project.\n*\n");
    }
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
        if (error) *error = QFileInfo::exists(path) ? QStringLiteral("%1 already exists").arg(path)
                                                    : QStringLiteral("Couldn't write %1").arg(path);
        return false;
    }
    f.write(contents.toUtf8());
    return true;
}

bool save(const QString& path, const QString& contents, QString* error) {
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly)) {
        if (error) *error = QStringLiteral("Couldn't write %1").arg(path);
        return false;
    }
    f.write(contents.toUtf8());
    if (!f.commit()) {
        if (error) *error = QStringLiteral("Couldn't write %1").arg(path);
        return false;
    }
    return true;
}

QString label(const Worker& w) { return w.role.isEmpty() ? w.id : w.id + QLatin1Char(' ') + w.role; }

QString render(const Task& t) {
    QString out;
    out += QStringLiteral("# %1 · %2\n\n").arg(t.id, t.title.isEmpty() ? QStringLiteral("Task") : t.title);
    out += QStringLiteral("Started %1. Status: %2. Written by Cortland; agents read it, and add to it with "
                          "`cortland-ctl task note %3 \"…\"`.\n\n")
               .arg(t.created.toLocalTime().toString(QStringLiteral("yyyy-MM-dd HH:mm")),
                    t.done ? QStringLiteral("done") : QStringLiteral("in progress"), t.id);
    out += QStringLiteral("## Original request (verbatim)\n\n");
    for (const QString& line : t.request.split(QLatin1Char('\n'))) out += QStringLiteral("> ") + line + QLatin1Char('\n');
    out += QStringLiteral("\n## Workers\n\n");
    if (t.workers.isEmpty()) {
        out += QStringLiteral("None yet.\n");
    } else {
        out += QStringLiteral("| id | role | responsible for | done when | runs | status |\n|---|---|---|---|---|---|\n");
        for (const Worker& w : t.workers)
            out += QStringLiteral("| %1 | %2 | %3 | %4 | `%5` | %6 |\n")
                       .arg(w.id, oneLine(w.role), oneLine(w.part), oneLine(w.doneWhen), oneLine(w.command).left(80),
                            w.status);
    }
    QStringList notes;
    for (const Entry& e : t.log)
        if (e.kind == QLatin1String("note")) notes << QStringLiteral("- %1 (%2)").arg(e.text.trimmed(), e.from);
    out += QStringLiteral("\n## Plan and decisions\n\n");
    out += notes.isEmpty() ? QStringLiteral("None recorded.\n") : notes.join(QLatin1Char('\n')) + QLatin1Char('\n');
    out += QStringLiteral("\n## Conversation\n\n");
    bool any = false;
    for (const Entry& e : t.log) {
        if (e.kind == QLatin1String("note")) continue;
        any = true;
        const QString kind = e.kind == QLatin1String("message") ? QString() : QStringLiteral(" (%1)").arg(e.kind);
        const QString who = e.to.isEmpty() ? e.from : e.from + QStringLiteral(" → ") + e.to;
        out += QStringLiteral("**%1 %2%3:**\n").arg(e.at.toLocalTime().toString(QStringLiteral("HH:mm:ss")), who, kind);
        for (const QString& line : e.text.trimmed().split(QLatin1Char('\n'))) out += QStringLiteral("> ") + line + QLatin1Char('\n');
        out += QLatin1Char('\n');
    }
    if (!any) out += QStringLiteral("Nothing yet.\n");
    if (!t.summary.isEmpty()) out += QStringLiteral("\n## Outcome\n\n") + t.summary.trimmed() + QLatin1Char('\n');
    return out;
}

QString brief(const Task& t, const Worker& w) {
    QString out;
    out += QStringLiteral("You are worker %1%2 on task %3, started by its lead agent in Cortland.\n\n")
               .arg(w.id, w.role.isEmpty() ? QString() : QStringLiteral(" (%1)").arg(w.role), t.id);
    // A command-line argument has a size limit; a very long request is cut
    // here and read whole from the task file.
    QString request = t.request.trimmed();
    if (request.size() > 20000) request = request.left(20000) + QStringLiteral("\n[… the rest is in the task file]");
    out += QStringLiteral("The person's original request, verbatim:\n<<<\n%1\n>>>\n\n").arg(request);
    out += QStringLiteral("Your part: %1\n").arg(w.part.trimmed());
    if (!w.doneWhen.trimmed().isEmpty()) out += QStringLiteral("Done when: %1\n").arg(w.doneWhen.trimmed());
    out += QStringLiteral(
               "\nThe task file %1 has the plan, the decisions, and every worker's part. Read it before you start.\n"
               "Stay within your part; the other parts belong to other workers.\n"
               "If something is unclear, ask instead of guessing: cortland-ctl ask \"<question>\" (the answer "
               "arrives in your input).\n"
               "When you finish, report against \"done when\", each point met or not with evidence, plus anything you "
               "did differently from this brief: cortland-ctl report \"<report>\". The lead reviews your work and may "
               "send feedback; keep going until it accepts.\n"
               "Messages in <cortland from=\"…\"> come from the lead, other workers, or Cortland, not from the "
               "person.\n")
               .arg(t.file);
    return out;
}

}  // namespace taskboard
