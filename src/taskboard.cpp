#include "taskboard.h"

#include "proof.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QSaveFile>
#include <QTimeZone>

#include <sys/stat.h>
#include <unistd.h>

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

bool mayNote(const Task& task, const QString& caller, bool isWorker) {
    return !isWorker || caller == task.leadPane || task.workerForPane(caller);
}

QString newId(const std::function<bool(const QString&)>& taken, const std::function<int(int)>& random,
              const QString& prefix) {
    auto pick = [&](int n) { return random ? random(n) : int(QRandomGenerator::global()->bounded(n)); };
    for (int attempt = 0; attempt < 1000; ++attempt) {
        QString id = prefix;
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

bool createNew(const QString& path, const QString& contents, QString* error, bool ignoreFolder) {
    const QString folder = QFileInfo(path).absolutePath();
    if (!QDir().mkpath(folder)) {
        if (error) *error = QStringLiteral("Couldn't create %1").arg(folder);
        return false;
    }
    const QString ignore = QDir(folder).filePath(QStringLiteral(".gitignore"));
    if (ignoreFolder && !QFileInfo::exists(ignore)) {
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
    // A full disk can fail any of these: the write (some of it may go in
    // first), the flush, or the close.
    const QByteArray data = contents.toUtf8();
    qint64 written = 0;
    while (written < data.size()) {
        const qint64 n = f.write(data.constData() + written, data.size() - written);
        if (n <= 0) break;
        written += n;
    }
    bool ok = written == data.size() && f.flush();
    QString why = f.errorString();
    if (ok) {
        f.close();
        ok = f.error() == QFileDevice::NoError;
        why = f.errorString();
    }
    if (!ok) {
        // Ours: NewOnly made it just now. Not f.remove(), which gives up when
        // the close fails, as it does with unwritten data.
        f.close();
        QFile::remove(path);
        if (error) *error = QStringLiteral("Couldn't write %1: %2").arg(path, why);
        return false;
    }
    return true;
}

bool save(const QString& path, const QString& contents, QString* error) {
    // QSaveFile follows a symlink and writes where it points: a task file
    // swapped for a link to ~/.bashrc must not be written through. Only an
    // existing regular file of ours is replaced (lstat: links not followed).
    struct stat st {};
    if (::lstat(QFile::encodeName(path).constData(), &st) == 0 &&
        (!S_ISREG(st.st_mode) || st.st_uid != ::geteuid())) {
        if (error) *error = QStringLiteral("Refusing to write %1: not a regular file of this user").arg(path);
        return false;
    }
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
    // Hidden machine-readable block so cortlandd can reload open tasks and
    // rebind live lead/worker panes across a 2a->2b upgrade or daemon restart
    // without changing the visible Markdown.
    QString encoded = QString::fromUtf8(QJsonDocument(toJson(t)).toJson(QJsonDocument::Compact));
    encoded.replace(QStringLiteral("-->"), QStringLiteral("--\\u003e"));
    out += QStringLiteral("\n<!-- cortland-task:") + encoded + QStringLiteral(" -->\n");
    return out;
}

bool atWork(const Worker& w) {
    return w.status == QLatin1String("starting") || w.status == QLatin1String("working") ||
           w.status == QLatin1String("waiting on lead");
}

bool feedbackSetsProofAside(Worker& w) {
    if (w.proof.isEmpty() || !(atWork(w) || w.status == QLatin1String("reported"))) return false;
    w.proof = QJsonObject();
    return true;
}

bool sendBack(Worker& w) {
    if (w.status == QLatin1String("reported") || w.status == QLatin1String("waiting on lead") ||
        w.status == QLatin1String("accepted"))
        w.status = QStringLiteral("working");
    if (w.proof.isEmpty()) return false;
    w.proof = QJsonObject();
    return true;
}

QString proofSetAsideText() {
    return QStringLiteral("Set its proof aside: it was for the work before this message. It needs to send proof again.");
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
               "To build and test, run the project's checks with cortland-ctl verify --wait, and don't also run the same "
               "commands yourself. If it has none, they can't run, or they don't cover what you need, run your own.\n"
               "If something is unclear, ask instead of guessing: cortland-ctl ask \"<question>\" (the answer "
               "arrives in your input).\n"
               "%2\n")
               .arg(t.file,
                    isQueueReviewer(t, w) ? QStringLiteral("When you finish, give your verdict as your part says.")
                    : isQueueTask(t)
                        ? QStringLiteral("When you finish, report as your part says: cortland-ctl report \"<report>\". The "
                                         "lead reviews your work and may send feedback; keep going until it accepts.")
                        : QStringLiteral("When you finish, report against \"done when\", each point met or not with "
                                         "evidence, plus anything you did differently from this brief: cortland-ctl report "
                                         "\"<report>\". The lead reviews your work and may send feedback; keep going until "
                                         "it accepts."));
    // The queue's workers and reviewers show their work through the queue
    // (checks, the reviewer, the person's review), not proof.
    if (!isQueueTask(t))
        out += QStringLiteral(
               "Before you report, show it works: cortland-ctl proof, with JSON on stdin: {\"summary\": \"<one "
               "sentence>\", \"parts\": [{\"asked\": \"<a part of the request, in the person's words>\", "
               "\"proof\": \"<how it's shown to work, empty if you couldn't>\", \"kind\": "
               "\"test|command|note|screenshot\"}]}. List every part of the request, including ones you couldn't "
               "prove; nothing more. For a command part, add \"run\": \"<shell command>\" and \"expect\": "
               "{\"exit\": 0, \"contains\": [\"<text the output must show>\"]}: Cortland runs it in your checkout, "
               "shows its real output and checks it. For a website, add \"steps\": [{\"open\": \"/\"}, "
               "{\"type\": \"Ada\", \"into\": \"#name\"}, {\"click\": \"text=Save\"}, {\"reload\": true}, "
               "{\"expect\": \"#name\", \"value\": \"Ada\"}, {\"shot\": \"Saved\"}]: Cortland starts the site, "
               "runs them and checks each expect. Only a part whose expected result Cortland checked counts as "
               "verified: a note, or a command or screenshots without expect, is shown but not trusted.\n") +
               proof::inputNote() + QLatin1Char('\n') + proof::rulesText() + QLatin1Char('\n');
    out += QStringLiteral(
               "Messages in <cortland from=\"…\"> come from the lead, other workers, or Cortland, not from the "
               "person, except one from=\"the person\", which is their own correction.\n");
    return out;
}

QString queueRoot(const Task& task) {
    static const QString prefix = QStringLiteral("queue:");
    return task.leadPane.startsWith(prefix) ? task.leadPane.mid(prefix.size()) : QString();
}

bool isQueueTask(const Task& task) { return !queueRoot(task).isEmpty() || !task.queueItem.isEmpty(); }

bool isQueueReviewer(const Task& task, const Worker& worker) {
    return isQueueTask(task) && worker.role == QLatin1String("reviewer");
}

QJsonObject toJson(const Task& task) {
    QJsonArray workers;
    for (const Worker& w : task.workers) {
        QJsonObject wo{
            {QStringLiteral("id"), w.id},
            {QStringLiteral("paneId"), w.paneId},
            {QStringLiteral("role"), w.role},
            {QStringLiteral("part"), w.part},
            {QStringLiteral("doneWhen"), w.doneWhen},
            {QStringLiteral("command"), w.command},
            {QStringLiteral("status"), w.status},
        };
        if (!w.proof.isEmpty()) wo[QStringLiteral("proof")] = w.proof;
        if (w.proofAsked) wo[QStringLiteral("proofAsked")] = true;
        if (w.changedKnown) wo[QStringLiteral("changed")] = QJsonArray::fromStringList(w.changed);
        workers.append(wo);
    }
    QJsonArray log;
    for (const Entry& e : task.log) {
        log.append(QJsonObject{
            {QStringLiteral("atMs"), e.at.toMSecsSinceEpoch()},
            {QStringLiteral("from"), e.from},
            {QStringLiteral("to"), e.to},
            {QStringLiteral("kind"), e.kind},
            {QStringLiteral("text"), e.text},
        });
    }
    QJsonObject out{
        {QStringLiteral("id"), task.id},
        {QStringLiteral("title"), task.title},
        {QStringLiteral("request"), task.request},
        {QStringLiteral("leadPane"), task.leadPane},
        {QStringLiteral("file"), task.file},
        {QStringLiteral("createdMs"), task.created.toMSecsSinceEpoch()},
        {QStringLiteral("summary"), task.summary},
        {QStringLiteral("done"), task.done},
        {QStringLiteral("nextWorker"), task.nextWorker},
        {QStringLiteral("workers"), workers},
        {QStringLiteral("log"), log},
    };
    // Only on a queue run's task, so other task files stay as they were.
    if (!task.queueItem.isEmpty()) out[QStringLiteral("queueItem")] = task.queueItem;
    return out;
}

Task fromJson(const QJsonObject& obj) {
    Task t;
    t.id = obj.value(QStringLiteral("id")).toString();
    t.title = obj.value(QStringLiteral("title")).toString();
    t.request = obj.value(QStringLiteral("request")).toString();
    t.leadPane = obj.value(QStringLiteral("leadPane")).toString();
    t.queueItem = obj.value(QStringLiteral("queueItem")).toString();  // absent in older files
    t.file = obj.value(QStringLiteral("file")).toString();
    const qint64 createdMs = qint64(obj.value(QStringLiteral("createdMs")).toInteger(0));
    t.created = createdMs > 0 ? QDateTime::fromMSecsSinceEpoch(createdMs, QTimeZone::utc())
                              : QDateTime::currentDateTimeUtc();
    t.summary = obj.value(QStringLiteral("summary")).toString();
    t.done = obj.value(QStringLiteral("done")).toBool(false);
    t.nextWorker = obj.value(QStringLiteral("nextWorker")).toInt(1);
    for (const QJsonValue& v : obj.value(QStringLiteral("workers")).toArray()) {
        const QJsonObject wo = v.toObject();
        Worker w;
        w.id = wo.value(QStringLiteral("id")).toString();
        w.paneId = wo.value(QStringLiteral("paneId")).toString();
        w.role = wo.value(QStringLiteral("role")).toString();
        w.part = wo.value(QStringLiteral("part")).toString();
        w.doneWhen = wo.value(QStringLiteral("doneWhen")).toString();
        w.command = wo.value(QStringLiteral("command")).toString();
        w.status = wo.value(QStringLiteral("status")).toString();
        w.proof = wo.value(QStringLiteral("proof")).toObject();
        w.proofAsked = wo.value(QStringLiteral("proofAsked")).toBool();
        w.changedKnown = wo.value(QStringLiteral("changed")).isArray();
        for (const QJsonValue& f : wo.value(QStringLiteral("changed")).toArray()) w.changed << f.toString();
        t.workers << w;
    }
    for (const QJsonValue& v : obj.value(QStringLiteral("log")).toArray()) {
        const QJsonObject eo = v.toObject();
        Entry e;
        const qint64 atMs = qint64(eo.value(QStringLiteral("atMs")).toInteger(0));
        e.at = atMs > 0 ? QDateTime::fromMSecsSinceEpoch(atMs, QTimeZone::utc()) : QDateTime::currentDateTimeUtc();
        e.from = eo.value(QStringLiteral("from")).toString();
        e.to = eo.value(QStringLiteral("to")).toString();
        e.kind = eo.value(QStringLiteral("kind")).toString();
        e.text = eo.value(QStringLiteral("text")).toString();
        t.log << e;
    }
    return t;
}

std::optional<Task> parse(const QString& markdown) {
    static const QString prefix = QStringLiteral("<!-- cortland-task:");
    static const QString suffix = QStringLiteral("-->");
    const qsizetype start = markdown.lastIndexOf(prefix);
    if (start < 0) return std::nullopt;
    const qsizetype jsonStart = start + prefix.size();
    const qsizetype end = markdown.indexOf(suffix, jsonStart);
    if (end < 0) return std::nullopt;
    const QByteArray raw = markdown.mid(jsonStart, end - jsonStart).trimmed().toUtf8();
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(raw, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) return std::nullopt;
    Task t = fromJson(doc.object());
    if (t.id.isEmpty()) return std::nullopt;
    return t;
}

QList<Task> loadOpenTasks(const QString& tasksDir) {
    QList<Task> out;
    if (tasksDir.isEmpty()) return out;
    QDir d(tasksDir);
    if (!d.exists()) return out;
    const QFileInfoList files = d.entryInfoList({QStringLiteral("*.md")}, QDir::Files | QDir::Readable, QDir::Name);
    for (const QFileInfo& fi : files) {
        QFile f(fi.absoluteFilePath());
        if (!f.open(QIODevice::ReadOnly)) continue;
        const auto parsed = parse(QString::fromUtf8(f.readAll()));
        if (!parsed || parsed->done) continue;
        Task t = *parsed;
        t.file = fi.absoluteFilePath();
        out << std::move(t);
    }
    return out;
}

}  // namespace taskboard
