#pragma once

#include <QDateTime>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>
#include <functional>
#include <optional>

// Tasks: a lead agent's job, split among workers in panes. Each task has an
// id (`tk3f9`), each worker an id under it (`tk3f9.2`), and the task keeps a
// file, <repo>/.cortland/tasks/<id>.md, holding the person's request word for
// word, every worker's part, the decisions made, and every message between
// the lead and its workers. Cortland writes the file; agents read it.
namespace taskboard {

struct Worker {
    QString id;      // "tk3f9.2"
    QString paneId;
    QString role;    // "reviewer"
    QString part;    // what it's responsible for
    QString doneWhen;
    QString command; // what it runs, for the record
    QString status;  // working, waiting on lead, reported, accepted, exited N, closed
    // Proof (proof.h): what `cortland-ctl proof` sent (proof::toJson), empty
    // for none; whether Cortland asked for it (it asks once, never twice);
    // and the files it changed, repository-relative, as looked at when it
    // reported or sent proof (`changedKnown`).
    QJsonObject proof;
    bool proofAsked = false;
    QStringList changed;
    bool changedKnown = false;
};

struct Entry {
    QDateTime at;
    QString from;  // "lead", "tk3f9.2 reviewer", "Cortland"
    QString to;
    QString kind;  // message, question, report, note, exit
    QString text;
};

struct Task {
    QString id;
    QString title;
    QString request;  // verbatim
    QString leadPane;   // a pane id, or "queue:<root>" for a queue run's task
    QString queueItem;  // the queue item a queue run's task is for ("q1a2b"), else empty
    QString file;
    QDateTime created;
    QList<Worker> workers;
    QList<Entry> log;
    QString summary;
    bool done = false;
    int nextWorker = 1;

    Worker* worker(const QString& id);
    const Worker* workerForPane(const QString& paneId) const;
};

// A new task id: "t" and four characters from an alphabet without look-alikes
// (no 0/o, 1/l/i), retried until `taken` says it's free. `random` returns
// indexes into the alphabet (tests pass a fixed sequence). `prefix` replaces
// the "t" for other id kinds (the queue's "q" and "s").
QString newId(const std::function<bool(const QString&)>& taken, const std::function<int(int)>& random = {},
              const QString& prefix = QStringLiteral("t"));

// Whether `s` looks like a task id ("tk3f9") or a worker id ("tk3f9.2").
bool isTaskId(const QString& s);
bool isWorkerId(const QString& s);

// The folder task files go in: the repository holding `dir`, else `dir`.
QString tasksDir(const QString& repoRoot, const QString& dir);

// Creates `path` with `contents` only if no file is there yet (O_EXCL), so a
// task file is never overwritten by a new task. Creates the folder, and a
// .gitignore in it so task files stay out of commits (unless `ignoreFolder`
// is false, as for the queue's folder). False on failure.
bool createNew(const QString& path, const QString& contents, QString* error, bool ignoreFolder = true);

// Replaces the file's contents atomically.
bool save(const QString& path, const QString& contents, QString* error);

// The task file as Markdown.
QString render(const Task& task);

// The prompt a worker starts with: who it is, the request verbatim, its part,
// when it's done, where the task file is, and how to ask and report.
QString brief(const Task& task, const Worker& worker);

// The worker is at work: it hasn't reported, or got feedback since. Its checks
// wait meanwhile, as it builds and tests in the same checkout (VerifyModel).
bool atWork(const Worker& worker);

// A message from the lead, or from the person, to a worker that hasn't been
// accepted starts a new round: its proof was for the work before, so it's
// set aside (cleared; the task log keeps it) and the card and `task_status`
// show none until the worker sends proof again. True when there was proof.
bool feedbackSetsProofAside(Worker& worker);
// Send it back (the proof card's, or `task_send_back`): a worker that reported,
// asked, or was accepted goes back to "working", and its proof is set aside
// as above, whatever its status. True when there was proof.
bool sendBack(Worker& worker);
// The task log's note when proof is set aside.
QString proofSetAsideText();

// How a worker or lead is shown in envelopes and the log: "tk3f9.2 reviewer".
QString label(const Worker& worker);

// The repository whose queue leads the task (its lead is "queue:<root>"), else
// empty.
QString queueRoot(const Task& task);

// A task the queue runs (its worker and reviewer are the queue's): its lead is
// the queue ("queue:<root>") or it carries its queue item. Read from these
// fields, never the title, which the person may rename and an ordinary task
// may happen to share ("Queue q1a2b: …"). Proof (proof.h) leaves these out:
// the queue has its own checks, review, Accept and Send back.
bool isQueueTask(const Task& task);

// A queue item's reviewer: no agent's pane may type into it or send it mail
// (pane_run, pane_send_text, pane_send_key, pane_message), not even its
// worker's, which shares its worktree and sandbox. Its verdict is its own.
bool isQueueReviewer(const Task& task, const Worker& worker);
inline const char* const kQueueReviewerRefusal =
    "Not allowed: %1 into a queue reviewer's pane from an agent's pane (the reviewer judges the work on its own)";

// Whether `caller` (a pane id, empty when the request came from no pane) may
// add notes to `task`: its lead, its own workers, and a caller that is no
// task's worker (the person) may; another task's worker may not.
// `isWorker`: whether `caller` works on any task.
bool mayNote(const Task& task, const QString& caller, bool isWorker);
inline const char* const kNoteRefusal = "Only the task's lead, its workers, or you can add notes to it";

// Serialization for daemon/window sync, task file persistence, and live takeover handoff.
QJsonObject toJson(const Task& task);
Task fromJson(const QJsonObject& obj);

// Parses a task file written by render() (reading the trailing hidden
// `<!-- cortland-task:... -->` JSON block). Returns nullopt if not present or invalid.
std::optional<Task> parse(const QString& markdown);

// Loads all open (not done) tasks from `<tasksDir>/*.md`.
QList<Task> loadOpenTasks(const QString& tasksDir);

}  // namespace taskboard
