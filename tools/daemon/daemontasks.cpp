#include "daemonserver.h"

#include "proof.h"
#include "keptproof.h"
#include "turnsnapshots.h"

#include "agentmail.h"
#include "queue.h"
#include "agytrust.h"
#include "agentstate.h"
#include "config.h"
#include "headlessvt.h"
#include "verify.h"
#include "ipcserver.h"
#include "panelaunch.h"
#include "ptyprocess.h"
#include "sandbox.h"
#include "streamscanner.h"
#include "worktrees.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QTimer>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <functional>
#include <memory>

namespace cortlandd {
namespace {

QJsonObject ipcOk(const QJsonObject& result = {}) {
    QJsonObject r{{QStringLiteral("ok"), true}};
    if (!result.isEmpty()) r[QStringLiteral("result")] = result;
    return r;
}

QJsonObject ipcFail(const QString& error, bool noWindow = false) {
    QJsonObject r{{QStringLiteral("ok"), false}, {QStringLiteral("error"), error}};
    if (noWindow) r[QStringLiteral("no_window")] = true;
    return r;
}

QString isoNow(const QDateTime& at = QDateTime::currentDateTimeUtc()) {
    return at.toUTC().toString(QStringLiteral("yyyy-MM-dd'T'HH:mm:ss'Z'"));
}

bool isUuid(const QString& s) {
    static const QRegularExpression re(
        QStringLiteral("^[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}$"));
    return re.match(s).hasMatch();
}

QString validatedDirectory(const QString& raw) {
    if (!raw.startsWith(QLatin1Char('/'))) return {};
    const QString canonical = QFileInfo(raw).canonicalFilePath();
    return !canonical.isEmpty() && QFileInfo(canonical).isDir() ? canonical : QString();
}

template <typename Work, typename Done>
void inBackground(QObject* owner, Work work, Done done) {
    using T = std::invoke_result_t<Work>;
    auto* watcher = new QFutureWatcher<T>(owner);
    QObject::connect(watcher, &QFutureWatcher<T>::finished, owner, [watcher, done = std::move(done)]() mutable {
        T result = watcher->result();
        watcher->deleteLater();
        done(result);
    });
    watcher->setFuture(QtConcurrent::run(std::move(work)));
}

const char* const kSandboxRefusal =
    "Not allowed from a sandboxed pane: it can act only on itself and on sandboxed panes confined at least as "
    "tightly (the same workspace or one inside it, offline if it is, and limited to hosts it can reach if it is "
    "limited)";

QString confinedDirectory(const DaemonSession* caller, const QString& requested, const QString& fallback,
                          QString* error) {
    const QString root = caller ? caller->sandboxRoot() : QString();
    auto inside = [&](const QString& dir) {
        const QString canonical = QFileInfo(dir).canonicalFilePath();
        return !root.isEmpty() && !canonical.isEmpty() &&
               (canonical == root || canonical.startsWith(root + QLatin1Char('/')));
    };
    if (!requested.isEmpty()) {
        if (inside(requested)) return requested;
        if (error) {
            *error = QStringLiteral("A sandboxed pane can open panes only inside its own workspace (%1)")
                         .arg(root.isEmpty() ? QStringLiteral("it has none") : root);
        }
        return {};
    }
    if (!fallback.isEmpty() && fallback != QLatin1String("~") && inside(fallback)) return fallback;
    return root.isEmpty() ? QDir::homePath() : root;
}

} // namespace

// --- Pane directory, naming, task helpers -----------------------------------

QList<panenames::Pane> DaemonServer::paneDirectory(IpcConnection* conn, const DaemonSession* caller) const {
    const bool restricted = conn && conn->restricted();
    QList<panenames::Pane> dir;
    for (const DaemonSession* s : orderedSessions()) {
        if (s->exited) continue;
        if (restricted && !maySee(conn, s, caller)) continue;
        QString tabTitle = s->tabTitle();
        if (tabTitle.isEmpty() && !s->tabId().isEmpty()) tabTitle = m_tabTitles.value(s->tabId());
        QString alias;
        const taskboard::Worker* w = nullptr;
        if (taskOfWorkerConst(s->paneId(), &w) && w) alias = w->id;
        dir << panenames::Pane{s->paneId(), s->name(), s->tabId(), tabTitle, alias};
    }
    return dir;
}

QString DaemonServer::renameError(const DaemonSession* s, const QString& raw, QString* name) const {
    QString error;
    *name = panenames::normalized(raw, &error);
    if (name->isNull()) return error;
    const QList<panenames::Pane> dir = paneDirectory(nullptr, nullptr);
    if (const QString holder = panenames::holderOf(*name, dir, s->paneId()); !holder.isEmpty())
        return panenames::takenMessage(*name, holder, dir);
    for (const panenames::Pane& other : dir)
        if (other.id != s->paneId() && shortIdOf(other.id).compare(*name, Qt::CaseInsensitive) == 0)
            return QStringLiteral("\"%1\" is pane #%1's short id; pick another name").arg(*name);
    return {};
}

void DaemonServer::releaseName(const QString& name, const QString& replaces, const QString& keepId) {
    if (name.isEmpty()) return;
    for (DaemonSession* s : orderedSessions()) {
        if (s->paneId() == keepId || s->name().compare(name, Qt::CaseInsensitive) != 0) continue;
        if (!s->exited && !(!replaces.isEmpty() && s->paneId().compare(replaces, Qt::CaseInsensitive) == 0)) continue;
        s->meta[QStringLiteral("name")] = QString();
        pushStateEvent({{QStringLiteral("kind"), QStringLiteral("pane_renamed")},
                        {QStringLiteral("sessionId"), s->id},
                        {QStringLiteral("paneId"), s->paneId()},
                        {QStringLiteral("name"), QString()}});
    }
}

QString DaemonServer::shortIdOf(const QString& paneId) const {
    QStringList all;
    for (const DaemonSession* s : orderedSessions()) {
        if (!s->exited) all << s->paneId();
    }
    if (!all.contains(paneId)) all << paneId;
    return panenames::shortId(paneId, all);
}

QString DaemonServer::senderLabel(const QString& paneId) const {
    const taskboard::Worker* w = nullptr;
    if (taskOfWorkerConst(paneId, &w) && w) return taskboard::label(*w);
    const DaemonSession* s = findSessionByPaneId(paneId);
    return agentmail::label(s ? s->name() : QString(), shortIdOf(paneId));
}

taskboard::Task* DaemonServer::taskOfWorker(const QString& paneId, taskboard::Worker** worker) {
    if (paneId.isEmpty()) return nullptr;
    for (auto it = m_tasks.begin(); it != m_tasks.end(); ++it) {
        for (taskboard::Worker& w : it->workers) {
            if (w.paneId != paneId) continue;
            if (worker) *worker = &w;
            return &it.value();
        }
    }
    return nullptr;
}

const taskboard::Task* DaemonServer::taskOfWorkerConst(const QString& paneId, const taskboard::Worker** worker) const {
    if (paneId.isEmpty()) return nullptr;
    for (auto it = m_tasks.cbegin(); it != m_tasks.cend(); ++it) {
        for (const taskboard::Worker& w : it->workers) {
            if (w.paneId != paneId) continue;
            if (worker) *worker = &w;
            return &it.value();
        }
    }
    return nullptr;
}

void DaemonServer::writeTaskFile(const taskboard::Task& task) {
    m_dirtyTasks.remove(task.id);
    if (task.file.isEmpty()) return;
    QString error;
    ++m_taskFileWrites;
    if (!taskboard::save(task.file, taskboard::render(task), &error)) {
        logMessage(QStringLiteral("cortlandd"), QStringLiteral("saveTask(%1) failed: %2").arg(task.id, error));
    }
}

void DaemonServer::saveTask(const taskboard::Task& task) {
    writeTaskFile(task);
    pushTaskChange(&task);
    if (task.done) scheduleTaskEviction(task.id);
}

// A log entry: the file (rewritten and fsynced whole) is written once for a
// burst of entries, at most 250 ms later; windows hear at once.
void DaemonServer::markTaskDirty(const taskboard::Task& task) {
    m_dirtyTasks.insert(task.id);
    pushTaskChange(&task);
    if (!m_taskSaveTimer.isActive()) m_taskSaveTimer.start();
}

void DaemonServer::flushDirtyTasks() {
    m_taskSaveTimer.stop();
    const QSet<QString> dirty = std::exchange(m_dirtyTasks, {});
    for (const QString& id : dirty) {
        if (const auto it = m_tasks.constFind(id); it != m_tasks.cend()) writeTaskFile(it.value());
    }
}

void DaemonServer::pushTasksState() {
    if (!hasAttachedWindow()) return;
    QJsonObject ev = serializeTasksSnapshot();
    ev[QStringLiteral("kind")] = QStringLiteral("tasks");
    pushStateEvent(ev);
}

void DaemonServer::pushTaskChange(const taskboard::Task* changed, const QString& removedId) {
    agentWorkSoon();  // whose worker a pane is
    if (!hasAttachedWindow()) return;
    QJsonObject parentOf;
    for (auto it = m_parentOf.cbegin(); it != m_parentOf.cend(); ++it) parentOf[it.key()] = it.value();
    QJsonObject ev{{QStringLiteral("kind"), QStringLiteral("tasks")}, {QStringLiteral("parentOf"), parentOf}};
    if (changed) ev[QStringLiteral("task")] = taskboard::toJson(*changed);
    if (!removedId.isEmpty()) ev[QStringLiteral("removed")] = QJsonArray{removedId};
    pushStateEvent(ev);
}

void DaemonServer::scheduleTaskEviction(const QString& taskId) {
    QMetaObject::invokeMethod(this, [this, taskId] { evictTaskIfFinished(taskId); }, Qt::QueuedConnection);
}

void DaemonServer::evictTaskIfFinished(const QString& taskId) {
    const auto it = m_tasks.constFind(taskId);
    if (it == m_tasks.cend() || !it->done) return;
    for (const taskboard::Worker& w : it->workers) {
        const DaemonSession* s = w.paneId.isEmpty() ? nullptr : findSessionByPaneId(w.paneId);
        if (s && !s->exited) return;  // its exit is still to be logged
    }
    if (m_dirtyTasks.contains(taskId)) writeTaskFile(it.value());  // nothing unsaved leaves memory
    EvictedTask rec{it->id, it->file, it->leadPane, {}, {}};
    for (const taskboard::Worker& w : it->workers) {
        rec.workerIds << w.id;
        if (!w.paneId.isEmpty()) rec.workerPanes << w.paneId;
    }
    m_evictedTasks.removeIf([&](const EvictedTask& e) { return e.id == rec.id; });
    m_evictedTasks << rec;
    while (m_evictedTasks.size() > kMaxEvictedTasks) m_evictedTasks.removeFirst();
    m_tasks.erase(it);
    pushTaskChange(nullptr, taskId);
}

const DaemonServer::EvictedTask* DaemonServer::evictedTask(const QString& idOrPane) const {
    if (idOrPane.isEmpty()) return nullptr;
    const QString key = idOrPane.trimmed().toLower();
    for (auto it = m_evictedTasks.crbegin(); it != m_evictedTasks.crend(); ++it) {
        if (it->id == key || it->workerIds.contains(key) || it->workerPanes.contains(key)) return &*it;
    }
    return nullptr;
}

void DaemonServer::replyEvictedTask(IpcConnection* conn, const QString& action, const EvictedTask& t) const {
    if (action != QLatin1String("task_status")) {
        conn->reply(ipcFail(QStringLiteral("Task %1 is already done (%2)").arg(t.id, t.file)));
        return;
    }
    QJsonObject result{{QStringLiteral("task"), t.id},
                       {QStringLiteral("file"), t.file},
                       {QStringLiteral("done"), true},
                       {QStringLiteral("lead"), t.leadPane}};
    QFile f(t.file);
    if (f.size() < 4 * 1024 * 1024 && f.open(QIODevice::ReadOnly)) {
        if (const std::optional<taskboard::Task> parsed = taskboard::parse(QString::fromUtf8(f.readAll()));
            parsed && parsed->id == t.id) {
            taskboard::Task full = *parsed;
            full.file = t.file;
            full.done = true;
            result = taskJson(full);
        }
    }
    conn->reply(ipcOk(result));
}

void DaemonServer::forgetPaneTaskState(const QString& paneId) {
    // Another session can still carry the pane id (a respawn after takeover).
    if (paneId.isEmpty() || findSessionByPaneId(paneId)) return;
    bool changed = m_parentOf.remove(paneId) > 0;
    for (auto it = m_parentOf.begin(); it != m_parentOf.end();) {
        if (it.value() == paneId) {
            it = m_parentOf.erase(it);
            changed = true;
        } else {
            ++it;
        }
    }
    m_childEvents.remove(paneId);
    m_outbox.remove(paneId);  // mail held for a pane that is gone
    m_paneProofs.remove(paneId);
    for (const taskboard::Task& t : std::as_const(m_tasks)) {
        if (t.done && t.workerForPane(paneId)) scheduleTaskEviction(t.id);
    }
    if (changed) pushTaskChange(nullptr);
}

void DaemonServer::lookAtWorkerFiles(const QString& paneId, bool mayAsk) {
    // The queue's workers and reviewers aren't asked for proof, and no card
    // reads what they changed.
    if (const taskboard::Task* t = taskOfWorkerConst(paneId); t && taskboard::isQueueTask(*t)) return;
    const DaemonSession* s = findSessionByPaneId(paneId);
    if (!s || s->exited) return;
    QString root = s->repoRoot();
    if (s->isSandboxed()) {
        // git runs out here: only on a repository whose config the sandbox
        // can't write, and only on its own workspace (as for turn snapshots).
        if (s->sandboxRoot().isEmpty() || !s->sandboxGitConfigProtected()) return;
        root = s->sandboxRoot();
    }
    if (root.isEmpty()) return;
    inBackground(
        this, [root, paneId] { return turns::paneChangedFiles(turns::SnapshotService(), root, paneId); },
        [this, paneId, mayAsk](const git::Result<QStringList>& files) {
            taskboard::Worker* w = nullptr;
            taskboard::Task* t = taskOfWorker(paneId, &w);
            if (!t || !files.ok()) return;
            w->changed = *files;
            w->changedKnown = true;
            const DaemonSession* s = findSessionByPaneId(paneId);
            // Asked once, never twice; after that the inbox line stands in.
            if (mayAsk && !w->changed.isEmpty() && w->proof.isEmpty() && !w->proofAsked && s && !s->exited) {
                w->proofAsked = true;
                deliverMail(paneId, agentmail::wrap(QString(), proof::askText(),
                                                    {{QStringLiteral("kind"), QStringLiteral("proof")}}));
                logToTask(*t, QStringLiteral("Cortland"), taskboard::label(*w), QStringLiteral("note"),
                          QStringLiteral("Asked once for proof (cortland-ctl proof)."));
                return;
            }
            markTaskDirty(*t);
        });
}

void DaemonServer::keepProofOf(const DaemonSession* s) {
    const QString paneId = s ? s->paneId() : QString();
    // Another session can still carry the pane id (a respawn after takeover).
    if (paneId.isEmpty() || findSessionByPaneId(paneId)) return;
    keptproof::Pane pane;
    pane.paneId = paneId;
    pane.name = s->name();
    pane.root = !s->repoRoot().isEmpty() ? s->repoRoot() : s->meta.value(QStringLiteral("cwd")).toString();
    pane.branch = s->meta.value(QStringLiteral("worktreeBranch")).toString();
    pane.agent = !s->proofAgent.isEmpty() ? s->proofAgent : keptproof::agentName(s->logPath, {}, s->launchArgv());
    pane.tab = m_tabTitles.value(s->tabId());
    if (pane.tab.isEmpty() && !s->tabId().isEmpty()) pane.tab = s->tabTitle();
    pane.closedAtMs = QDateTime::currentMSecsSinceEpoch();
    QJsonObject entry;
    taskboard::Worker* w = nullptr;
    if (const taskboard::Task* t = taskOfWorker(paneId, &w))
        entry = keptproof::fromWorker(*t, *w, pane, pane.root.isEmpty() ? proof::Config{} : verify::proofConfig(pane.root));
    else if (m_paneProofs.contains(paneId))
        entry = keptproof::fromPane(m_paneProofs.value(paneId), pane);
    if (keptproof::add(&m_keptProofs, entry)) pushKeptProofs();
}

void DaemonServer::pushKeptProofs() {
    pushStateEvent({{QStringLiteral("kind"), QStringLiteral("kept_proofs")},
                    {QStringLiteral("kept"), keptproof::toJson(m_keptProofs)}});
}

QJsonObject DaemonServer::takeProof(const QString& caller, proof::Proof p, const QJsonObject& request) {
    // Its commands run in the agent's own checkout, as its checks do.
    DaemonSession* s = findSessionByPaneId(caller);
    const QString root = !s ? QString() : !s->repoRoot().isEmpty() ? s->repoRoot() : s->currentCwd();
    if (s)
        s->proofAgent = keptproof::agentName(s->logPath, s->pty ? s->pty->foregroundProcessName() : QString(), s->launchArgv());
    // Its last one stops running again; both would start the site at one url.
    initChecks();
    m_proofAgain->sent(caller, p, root);
    const QString files = prooffiles::ensure(caller, p.at.toMSecsSinceEpoch());
    m_proofFiles.track(files);
    prooffiles::saveSent(files, request.value(QStringLiteral("sent")).toString(),
                         request.value(QStringLiteral("proof")).toObject());
    const proof::Config config = root.isEmpty() ? proof::Config{} : verify::proofConfig(root);
    const QStringList commands = proof::prepareCommands(&p, config);
    const QStringList outputs = prooffiles::commandFiles(files, p);
    QList<QList<proof::Step>> shots = proof::prepareShots(&p, config);
    if (!p.site.isEmpty()) {
        // serve runs only once its verify.toml may, as the checks decide.
        initChecks();
        if (const QString why = m_verify->siteRefusal(root); !why.isEmpty()) {
            proof::refuseShots(&p, why);
            shots.clear();
        }
    }
    QJsonObject result{{QStringLiteral("stored"), true}};
    if (!commands.isEmpty()) result[QStringLiteral("commands")] = int(commands.size());
    if (const int skipped = proof::skippedCommands(p); skipped > 0) {
        result[QStringLiteral("skipped")] = skipped;
        result[QStringLiteral("maxCommands")] = config.maxCommands;
    }
    if (!shots.isEmpty()) result[QStringLiteral("screenshots")] = int(shots.size());
    for (const proof::Part& part : std::as_const(p.parts))
        if (proof::shoots(part) && part.ran.state == QLatin1String("error")) {
            result[QStringLiteral("screenshotsNote")] = part.ran.note;
            break;
        }
    taskboard::Worker* w = nullptr;
    if (taskboard::Task* t = taskOfWorker(caller, &w)) {
        w->proof = proof::toJson(p);
        logToTask(*t, taskboard::label(*w), QString(), QStringLiteral("proof"), proof::cardText(p));
        // Once it has reported, what it changed is looked at again.
        if (!taskboard::atWork(*w) || w->changedKnown) lookAtWorkerFiles(caller, false);
        result[QStringLiteral("task")] = t->id;
    } else {
        m_paneProofs.insert(caller, proof::toJson(p));
        pushStateEvent({{QStringLiteral("kind"), QStringLiteral("proof")},
                        {QStringLiteral("paneId"), caller},
                        {QStringLiteral("proof"), m_paneProofs.value(caller)}});
    }
    const qint64 at = p.at.toMSecsSinceEpoch();
    if (!commands.isEmpty()) initChecks();
    if (DaemonClient* window = commands.isEmpty() ? nullptr : proofWindow(s)) {
        // Results come back as the answer; a window that goes first leaves
        // them not run, so nothing stays "running".
        const QJsonObject run{{QStringLiteral("action"), QStringLiteral("proof_run")},
                              {QStringLiteral("pane_id"), caller},
                              {QStringLiteral("commands"), QJsonArray::fromStringList(commands)},
                              {QStringLiteral("files"), QJsonArray::fromStringList(outputs)},
                              {QStringLiteral("timeout"), config.commandTimeout},
                              {QStringLiteral("atMs"), at}};
        const qsizetype n = commands.size();
        forwardToWindow(
            nullptr, run, caller,
            [this, guard = QPointer<DaemonServer>(this), caller, at, n](const QJsonObject& resp) {
                if (!guard) return;
                QList<proof::Ran> results;
                if (resp.value(QStringLiteral("ok")).toBool())
                    for (const QJsonValue& v :
                         resp.value(QStringLiteral("result")).toObject().value(QStringLiteral("results")).toArray())
                        results << proof::ranFromJson(v.toObject());
                if (results.size() != n) {
                    results.clear();
                    for (qsizetype i = 0; i < n; ++i)
                        results << proof::Ran{.state = QStringLiteral("error"), .note = proof::windowGoneText()};
                }
                proofRan(caller, at, results);
            },
            window);
    } else if (!commands.isEmpty()) {
        m_verify->runProofCommands(
            caller, root, commands, config.commandTimeout,
            [this, guard = QPointer<DaemonServer>(this), caller, at](const QList<proof::Ran>& results) {
                if (guard) proofRan(caller, at, results);
            },
            [this, guard = QPointer<DaemonServer>(this), caller, at](bool waiting) {
                if (guard) proofWaiting(caller, at, waiting);
            },
            {}, outputs);
    }
    if (!shots.isEmpty()) {
        initChecks();
        m_verify->runProofShots(caller, root, shots, config,
                                [this, guard = QPointer<DaemonServer>(this), caller, at](const QList<proof::Ran>& results) {
                                    if (guard) proofRan(caller, at, results, true);
                                },
                                {}, files.isEmpty() ? QString() : prooffiles::sitePath(files));
    }
    return result;
}

void DaemonServer::proofRan(const QString& caller, qint64 atMs, const QList<proof::Ran>& results, bool shots) {
    taskboard::Worker* w = nullptr;
    taskboard::Task* t = taskOfWorker(caller, &w);
    QJsonObject* stored = t ? &w->proof : m_paneProofs.contains(caller) ? &m_paneProofs[caller] : nullptr;
    // A newer proof, or none any more: these results are for nothing shown.
    if (!stored || qint64(stored->value(QStringLiteral("atMs")).toInteger(0)) != atMs) return;
    proof::Proof p = proof::stored(*stored);
    if (shots) proof::applyShots(&p, results);
    else proof::applyRan(&p, results);
    prooffiles::takeOutput(prooffiles::directory(caller, atMs), p, !shots, shots);
    *stored = proof::toJson(p);
    if (t) {
        logToTask(*t, QStringLiteral("Cortland"), taskboard::label(*w), QStringLiteral("note"),
                  shots ? proof::shotLog(p) : proof::ranLog(p));
        return;
    }
    pushStateEvent({{QStringLiteral("kind"), QStringLiteral("proof")},
                    {QStringLiteral("paneId"), caller},
                    {QStringLiteral("proof"), *stored}});
}

void DaemonServer::proofWaiting(const QString& caller, qint64 atMs, bool waiting) {
    taskboard::Worker* w = nullptr;
    taskboard::Task* t = taskOfWorker(caller, &w);
    QJsonObject* stored = t ? &w->proof : m_paneProofs.contains(caller) ? &m_paneProofs[caller] : nullptr;
    if (!stored || qint64(stored->value(QStringLiteral("atMs")).toInteger(0)) != atMs) return;
    proof::Proof p = proof::stored(*stored);
    if (!proof::setWaiting(&p, waiting)) return;
    *stored = proof::toJson(p);
    if (t) {
        markTaskDirty(*t);
        return;
    }
    pushStateEvent({{QStringLiteral("kind"), QStringLiteral("proof")},
                    {QStringLiteral("paneId"), caller},
                    {QStringLiteral("proof"), *stored}});
}

DaemonClient* DaemonServer::proofWindow(const DaemonSession* s) const {
    if (!s || s->exited || ownsChecks(s)) return nullptr;
    DaemonClient* client = windowForSession(s, false);
    if (!client) return nullptr;
    for (const WindowAttachment& w : m_windows)
        if (w.client == client) return !w.remote && w.proofRuns ? client : nullptr;
    return nullptr;
}

bool DaemonServer::abandonProofRuns(taskboard::Task& t) {
    bool changed = false;
    for (taskboard::Worker& w : t.workers) {
        if (w.proof.isEmpty()) continue;
        if (m_verify && !w.paneId.isEmpty() && m_verify->runningProof(w.paneId)) continue;
        proof::Proof p = proof::stored(w.proof);
        if (!proof::abandonRuns(&p)) continue;
        w.proof = proof::toJson(p);
        changed = true;
    }
    if (changed) {
        m_dirtyTasks.insert(t.id);
        if (!m_taskSaveTimer.isActive()) m_taskSaveTimer.start();
    }
    return changed;
}

void DaemonServer::logToTask(taskboard::Task& task, const QString& from, const QString& to, const QString& kind,
                             const QString& text) {
    task.log << taskboard::Entry{QDateTime::currentDateTimeUtc(), from, to, kind, agentmail::clean(text)};
    if (task.done) {
        saveTask(task);  // finished: on disk now, and up for eviction
    } else {
        markTaskDirty(task);
    }
}

QJsonObject DaemonServer::taskJson(const taskboard::Task& t) const {
    QJsonArray workers;
    for (const taskboard::Worker& w : t.workers) {
        QJsonObject o{
            {QStringLiteral("id"), w.id},
            {QStringLiteral("role"), w.role},
            {QStringLiteral("part"), w.part},
            {QStringLiteral("status"), w.status},
            {QStringLiteral("pane_id"), w.paneId},
        };
        if (!w.doneWhen.isEmpty()) o[QStringLiteral("done_when")] = w.doneWhen;
        // Its proof, judged as the card judges it, for the lead to read
        // before it accepts (never for the queue's workers and reviewers).
        if (!taskboard::isQueueTask(t)) {
            if (!w.proof.isEmpty())
                o[QStringLiteral("proof")] =
                    proof::workerResults(w.proof, t.request, w.part, t.workers.size() == 1);
            if (w.proofAsked) o[QStringLiteral("proof_asked")] = true;
        }
        if (const DaemonSession* s = findSessionByPaneId(w.paneId)) {
            o[QStringLiteral("agent_status")] = s->agent ? s->agent->stateName() : QStringLiteral("idle");
            o[QStringLiteral("running")] = !s->exited && s->pty != nullptr;
        }
        workers.append(o);
    }
    QJsonObject out{
        {QStringLiteral("task"), t.id},
        {QStringLiteral("title"), t.title},
        {QStringLiteral("file"), t.file},
        {QStringLiteral("done"), t.done},
        {QStringLiteral("lead"), t.leadPane},
        {QStringLiteral("workers"), workers},
    };
    // A queue run's task: its item and repository, so nothing parses the title.
    if (!t.queueItem.isEmpty()) out[QStringLiteral("queue_item")] = t.queueItem;
    if (const QString root = taskboard::queueRoot(t); !root.isEmpty()) out[QStringLiteral("queue_root")] = root;
    return out;
}

QString DaemonServer::closeBlocker(const taskboard::Worker& w) const {
    const DaemonSession* s = findSessionByPaneId(w.paneId);
    if (!s || s->exited || !s->pty) return {};
    if (s->agent && s->agent->stateName() == QLatin1String("working")) return QStringLiteral("still working");
    if (w.status == QLatin1String("waiting on lead")) return QStringLiteral("waiting for an answer to its question");
    return {};
}

// --- Agent mail outbox & child events ---------------------------------------

// Mail is typed into the receiving agent's input box, which is the person's
// too. So it is never typed while anything else may be there (the person's
// unsent text, or earlier mail nobody confirmed), while someone types, at a
// prompt typed text would answer, or into anything but an agent. It goes as
// one paste; Enter follows only once the pane has shown it and nothing has
// changed since (the same session, the same agent state, no typing), and it
// counts as sent only when the agent starts its turn. Claude Code waiting on a
// background command (waitsAtPrompt) is at its prompt, though it counts as
// working: there its reports tell what the state can't. Nothing is typed twice:
// mail Cortland can't confirm is left where it is and its queue item says so
// (unsent), naming the pane, for the person to look at. When it's all the box
// can hold (InputBox::onlyMail), a question waiting for the pane has it sent,
// and the mail that waits follows in order.
namespace {
constexpr int kMailPollMs = 50;       // while a paste or an Enter is checked
constexpr int kMailWaitMs = 500;      // while mail waits for the pane
constexpr int kMailShowMs = 3000;     // a paste must show by then
constexpr int kMailQuietMs = 120;     // and the pane go quiet after it
// Added to an unconfirmed message's note while a later one waits for it.
constexpr QLatin1StringView kHeldBehind = queue::kUnsentHeldBehind;

// A question (permission, menu) shows on the pane's screen. Asked on each key
// at an agent's prompt, so only what's new since the last time is drawn.
bool promptOnScreen(const DaemonSession* s) {
    // The agent has gone, though its last state may stay. Not runsAgent():
    // keys at the folder-trust prompt, before the hooks, are a menu's too.
    if (!s->acceptsMessages()) {
        s->promptScreen.reset();
        return false;
    }
    const QString screen =
        s->promptScreen.readVisible(s->replay, s->totalOutputBytes, s->lastCols, s->lastRows).toLower();
    return !AgentStateDetector::promptMarkers(screen, true).isEmpty();
}
}  // namespace

bool DaemonSession::feedInputBox(const QByteArray& bytes) {
    using Box = agentmail::InputBox;
    const auto state = agent ? agent->state() : AgentStateDetector::Idle;
    if (state == AgentStateDetector::Working && !waitsAtPrompt) return inputBox.feed(bytes, Box::Busy);
    const bool menu = (state == AgentStateDetector::Ready || waitsAtPrompt) && promptOnScreen(this);
    return inputBox.feed(bytes, menu ? Box::AtMenu : Box::AtPrompt);
}

bool DaemonServer::feedInputBox(DaemonSession* s, const QByteArray& bytes) {
    const bool mail = s->inputBox.mail();
    const bool pressed = s->feedInputBox(bytes);
    // (Gone even when the same keys left a draft of their own there.)
    if (mail && !s->inputBox.mail()) mailBoxEmptied(s->paneId());
    return pressed;
}

void DaemonServer::mailBoxEmptied(const QString& paneId, bool questionsOnly) {
    // Deferred: a key goes to its pane before the queue's files are read.
    QTimer::singleShot(0, this, [this, paneId, questionsOnly] {
        for (const QString& root : m_queues.keys()) {
            const QString qdir = queue::queueDir(root);
            bool changed = false;
            for (queue::Item& it : queue::loadItems(qdir)) {
                if (it.unsentPane != paneId || queue::unsentStage(it.unsentNote) != QLatin1String("unconfirmed")) continue;
                if (questionsOnly && it.unsent != QLatin1String("question") && it.unsent != QLatin1String("verdict")) continue;
                queue::clearUnsent(it);
                queue::saveItem(qdir, it);
                changed = true;
                // Mail of its own that waited behind: said anew if it still
                // has to wait on the person.
                if (auto box = m_outbox.find(paneId); box != m_outbox.end())
                    for (OutMail& m : *box)
                        if (!m.typed() && m.tag.root == root && m.tag.item == it.id) {
                            m.heldReported = false;
                            m.heldSinceMs = 0;
                        }
            }
            if (changed) queueChanged(root);
        }
    });
}

void DaemonServer::deliverMail(const QString& paneId, const QString& envelope, const MailTag& tag,
                               const QJsonObject& event) {
    OutMail m;
    m.envelope = envelope;
    m.tag = tag;
    m.event = event;
    m_outbox[paneId] << m;
    flushOutbox(paneId);
}

void DaemonServer::agentTokenAtForTest(const QString& paneId, const QString& token, const QDateTime& at) {
    DaemonSession* s = findSessionByPaneId(paneId);
    if (!s || !s->agent) return;
    s->agentToken(token);
    s->agent->restoreState(s->agent->state(), at, true);
}

void DaemonServer::scheduleFlush(const QString& paneId, int ms) {
    if (m_flushing.contains(paneId)) return;
    m_flushing.insert(paneId);
    QTimer::singleShot(ms, this, [this, paneId] {
        m_flushing.remove(paneId);
        flushOutbox(paneId);
    });
}

DaemonServer::MailTag DaemonServer::workerMailTag(const QString& paneId, const QString& kind) {
    const QString root = queueRootOf(m_parentOf.value(paneId));
    if (root.isEmpty()) return {};
    taskboard::Worker* w = nullptr;
    if (!taskOfWorker(paneId, &w) || !w || !queue::isItemId(w->role)) return {};
    return {root, w->role, kind, {}};
}

bool DaemonServer::mailStillWanted(const QString& paneId, const MailTag& tag) const {
    if (!tag.toLead() || tag.root.isEmpty()) return true;
    // A question or verdict the lead no longer has (answered, yours, asked
    // again, or the lead moved): typing it now would only ask a stale question.
    const std::optional<queue::Item> it = queue::loadItem(queue::queueDir(tag.root), tag.item);
    return it && queue::leadHas(*it) && it->leadAsked == tag.stamp && queue::leadOf(*it) == paneId;
}

agentmail::MailGate DaemonServer::mailGate(const DaemonSession* s, const QList<OutMail>& box, qint64 nowMs, bool* own) const {
    // Only Cortland's own mail can be in the box, and the pane has shown
    // it: Enter sends it, and can't send anything of the person's.
    // It's done for a question, also one behind other mail, which would
    // otherwise wait there until lead_timeout.
    const OutMail& m = box.first();
    const auto questionWaits = [&] {
        return std::any_of(box.cbegin(), box.cend(), [&](const OutMail& w) {
            return w.tag.toLead() && mailStillWanted(s->paneId(), w.tag);
        });
    };
    const bool sendsOwn = s->inputBox.onlyMail() && s->totalOutputBytes > s->leftover.outputAt &&
                          (m.inBox || (!s->leftover.tried && (s->leftover.question || questionWaits())));
    if (own) *own = sendsOwn;
    agentmail::MailGate gate;
    gate.agent = s->runsAgent();
    gate.state = s->agent ? s->agent->stateName() : QStringLiteral("idle");
    gate.hookAuthoritative = s->agent && s->agent->hookAuthoritative();
    gate.draft = s->inputBox.draft() && !sendsOwn;
    gate.msSinceInput = s->lastUserInputMs > 0 ? nowMs - s->lastUserInputMs : -1;
    gate.waitsAtPrompt = s->waitsAtPrompt;
    if (gate.agent && (gate.state == QLatin1String("ready") || gate.waitsAtPrompt)) gate.promptOnScreen = promptOnScreen(s);
    return gate;
}

QString DaemonServer::lastMailWaits(const QString& paneId) const {
    const auto box = m_outbox.constFind(paneId);
    const DaemonSession* s = findSessionByPaneId(paneId);
    // Behind one being typed: only its turn to wait for.
    if (box == m_outbox.cend() || box->isEmpty() || box->first().stage != OutMail::Queued || !s || s->exited || !s->pty)
        return {};
    // Looked at now: the outbox's own last look (OutMail::held) may be half a
    // second old, or not have come yet.
    const agentmail::MailGate gate = mailGate(s, *box, QDateTime::currentMSecsSinceEpoch());
    return gate.agent ? agentmail::mailHold(gate).why : QString();
}

void DaemonServer::updateMailHeld(const QString& paneId) {
    DaemonSession* s = findSessionByPaneId(paneId);
    if (!s) return;
    bool held = false;
    if (const auto box = m_outbox.constFind(paneId); box != m_outbox.cend() && !box->isEmpty() &&
                                                     box->first().stage == OutMail::Queued && !s->exited && s->pty &&
                                                     s->inputBox.draft()) {
        // Only at the agent's prompt: in a turn the keys the notice names
        // would stop it, and at a permission prompt they'd answer that.
        const agentmail::MailGate gate = mailGate(s, *box, QDateTime::currentMSecsSinceEpoch());
        held = gate.agent && gate.draft && !agentmail::midTurn(gate) && !gate.promptOnScreen;
    }
    setMailHeld(s, held);
}

void DaemonServer::setMailHeld(DaemonSession* s, bool held) {
    if (s->mailHeld == held) return;
    s->mailHeld = held;
    pushStateEvent({{QStringLiteral("kind"), QStringLiteral("mail_held")},
                    {QStringLiteral("paneId"), s->paneId()},
                    {QStringLiteral("held"), held}});
}

void DaemonServer::mailTurnBegan(const DaemonSession* s, const QJsonObject& activity) {
    // Not a subagent's, nor Claude waking by itself: that one took no message.
    if (activity.value(QStringLiteral("event")).toString() != QLatin1String("turn") ||
        activity.contains(QStringLiteral("agent")) || activity.value(QStringLiteral("wake")).toBool())
        return;
    const auto box = m_outbox.find(s->paneId());
    if (box == m_outbox.end() || box->isEmpty()) return;
    OutMail& head = box->first();
    if (head.whileWaiting && head.sessionId == s->id && (head.stage == OutMail::Entered || head.stage == OutMail::Clearing))
        head.started = true;
}

void DaemonServer::flushOutbox(const QString& paneId) {
    if (m_flushing.contains(paneId)) return;
    const auto told = qScopeGuard([&] { updateMailHeld(paneId); });
    auto box = m_outbox.find(paneId);
    if (box == m_outbox.end()) return;
    if (box->isEmpty()) {
        m_outbox.erase(box);
        return;
    }
    DaemonSession* s = findSessionByPaneId(paneId);
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    if (!s || s->exited || !s->pty) {
        // Nobody left to read it. Mail already in the box went with the pane.
        const QList<OutMail> gone = m_outbox.take(paneId);
        for (const OutMail& m : gone) {
            if (m.typed()) mailOutcome(paneId, m.tag, MailOutcome::Unconfirmed, QStringLiteral("its pane closed"));
            else if (s && !m.event.isEmpty()) keepChildEvent(paneId, m.event);  // for a wait, if it runs again
        }
        return;
    }
    OutMail& m = box->first();
    auto finish = [&](MailOutcome outcome, const QString& why) {
        const MailTag tag = m.tag;
        box->removeFirst();
        if (box->isEmpty()) m_outbox.erase(box);
        mailOutcome(paneId, tag, outcome, why);
        // The next one waits for the agent to be back at its prompt.
        if (m_outbox.contains(paneId)) scheduleFlush(paneId, kMailWaitMs);
    };
    auto leftInBox = [&](const QString& why) {
        // It may sit in the input box, which counts as holding a draft from
        // the paste on: later mail never lands on it, and the person's keys
        // there say what it holds now (Ctrl-C cleared it, Enter sent it). A
        // box that isn't an agent's any more holds none.
        if (!s->runsAgent()) s->inputBox.clear();
        finish(MailOutcome::Unconfirmed, why);
    };
    const QString state = s->agent ? s->agent->stateName() : QStringLiteral("idle");

    if (m.stage == OutMail::Clearing) {
        const bool same = s->id == m.sessionId;
        const bool taken = same && (m.started || (!m.whileWaiting && s->agent && s->agent->state() == AgentStateDetector::Working &&
                                                  s->agent->changedAt().toMSecsSinceEpoch() >= m.stageMs));
        if (taken) {
            // The earlier mail went with that turn; this follows once it's over.
            s->inputBox.taken();
            mailBoxEmptied(paneId);
        } else if (same && s->runsAgent() && s->lastUserInputMs < m.stageMs && s->inputBox.draft()) {
            if (nowMs - m.stageMs < m_mailConfirmMs) return scheduleFlush(paneId, kMailPollMs);
            s->leftover.tried = true;  // can't tell what the box holds: hold
        }
        m.stage = OutMail::Queued;
        m.started = false;
        m.heldSinceMs = 0;
        scheduleFlush(paneId, kMailWaitMs);
        return;
    }

    if (m.stage == OutMail::Queued) {
        if (m.inBox && s->id != m.sessionId) m.inBox = false;  // the text went with its session
        if (!mailStillWanted(paneId, m.tag)) {
            // (Its text may be in the box: the next mail sends that first.)
            box->removeFirst();
            if (box->isEmpty()) m_outbox.erase(box);
            else scheduleFlush(paneId, 0);
            return;
        }
        if (m.inBox) {
            if (!s->runsAgent()) return leftInBox(QStringLiteral("the agent stopped before it took the message"));
            // Keys there during the lead's turn: the question stays the
            // lead's until that turn is over. Text still in the box then
            // holds it as any draft does (`own` is false, so no Enter); a box
            // without it, empty or not, means they sent or cleared it.
            if (!s->inputBox.mail() && (state != QLatin1String("working") || s->waitsAtPrompt))
                return leftInBox(QStringLiteral("someone typed in the pane before the agent took the message"));
        }
        bool own = false;
        const agentmail::MailGate gate = mailGate(s, *box, nowMs, &own);
        const agentmail::MailHold hold = agentmail::mailHold(gate);
        if (!hold.why.isEmpty()) {
            // (Reported once: the Queue's note stays until it's typed.)
            if (m.heldSinceMs == 0 || m.held != hold.why) {
                m.heldSinceMs = nowMs;
                m.held = hold.why;
            }
            // No longer on the person (they sent or cleared their text, and
            // the agent works on): the Queue's note is over, though it waits.
            // (Text still there keeps it through the agent's turns.)
            if (!hold.human && m.heldReported && !gate.draft) {
                m.heldReported = false;
                mailOutcome(paneId, m.tag, MailOutcome::Released, hold.why);
            }
            // Waiting on the person: the Queue says so, once, and a question
            // goes to the person rather than wait on them for its lead.
            if (hold.human && !m.heldReported && nowMs - m.heldSinceMs >= m_mailHumanMs && !m.tag.root.isEmpty()) {
                m.heldReported = true;
                if (m.inBox) return leftInBox(hold.why);
                if (m.tag.toLead()) {
                    finish(MailOutcome::Held, hold.why);
                    return;
                }
                mailOutcome(paneId, m.tag, MailOutcome::Held, hold.why);
            }
            // No agent there: it goes when the detector sees one
            // (onSessionAgentStateChanged). Anything else: look again soon.
            if (gate.agent) scheduleFlush(paneId, kMailWaitMs);
            else if (m.tag.toLead()) scheduleFlush(paneId, kMailWaitMs);
            return;
        }
        if (own) {
            s->pty->write(QByteArrayLiteral("\r"));
            s->inputBox.entered();
            m.stage = m.inBox ? OutMail::Entered : OutMail::Clearing;
            m.inBox = false;
            m.sessionId = s->id;
            m.stageMs = nowMs;
            m.started = false;
            m.whileWaiting = s->waitsAtPrompt;
            scheduleFlush(paneId, kMailPollMs);
            return;
        }
        if (m.heldReported) mailOutcome(paneId, m.tag, MailOutcome::Delivering, {});
        // Straight to the pty, not through the detector: its answer-key rule
        // would take Cortland's own Enter for the agent starting its turn.
        const QByteArray bytes = agentmail::pasteBytes(m.envelope, agentmail::bracketedPasteOn(s->replay.snapshot()));
        s->pty->write(bytes);
        s->inputBox.mailTyped();  // its text is in the box until the agent takes it
        s->leftover = {m.tag.toLead(), false, s->totalOutputBytes};
        m.stage = OutMail::Pasted;
        m.sessionId = s->id;
        m.stageMs = nowMs;
        m.outputAt = s->totalOutputBytes;
        m.whileWaiting = s->waitsAtPrompt;
        m.reportsAt = s->reports;
        m.changesAt = s->agent ? s->agent->changes() : 0;
        scheduleFlush(paneId, kMailPollMs);
        return;
    }

    if (m.stage == OutMail::Pasted) {
        if (s->id != m.sessionId) {
            // The session it was typed into is gone, and the text with it:
            // nothing was sent, so it waits for the new one.
            m.stage = OutMail::Queued;
            m.heldSinceMs = 0;
            scheduleFlush(paneId, kMailWaitMs);
            return;
        }
        const bool changed = (s->agent && s->agent->changes() != m.changesAt) ||
                             (m.whileWaiting && s->reports != m.reportsAt);
        const bool question = m.tag.toLead();
        // (Once a lead's turn has begun, their keys wait for its end too.)
        if (s->lastUserInputMs >= m.stageMs && !(question && changed && s->runsAgent()))
            return leftInBox(QStringLiteral("someone typed in the pane while Cortland typed the message, so it didn't press Enter"));
        if (!mailStillWanted(paneId, m.tag))
            return leftInBox(QStringLiteral("the question was settled before Cortland pressed Enter"));
        if (!s->runsAgent() || changed) {
            // A question to a lead that just got busy: Enter waits for the
            // end of that turn, as typing it would have.
            if (s->runsAgent() && question) {
                m.stage = OutMail::Queued;
                m.inBox = true;
                m.heldSinceMs = 0;
                scheduleFlush(paneId, kMailWaitMs);
                return;
            }
            return leftInBox(QStringLiteral("the agent changed state before Cortland pressed Enter"));
        }
        const bool shown = s->totalOutputBytes > m.outputAt;
        if (!shown || nowMs - s->lastOutputMs < kMailQuietMs) {
            if (nowMs - m.stageMs >= kMailShowMs)
                return leftInBox(QStringLiteral("the pane didn't show the message, so Cortland didn't press Enter"));
            scheduleFlush(paneId, kMailPollMs);
            return;
        }
        s->pty->write(QByteArrayLiteral("\r"));
        s->inputBox.entered();
        m.stage = OutMail::Entered;
        m.stageMs = QDateTime::currentMSecsSinceEpoch();
        scheduleFlush(paneId, kMailPollMs);
        return;
    }

    // Entered: sent once the agent starts its turn, and not before.
    const bool started = s->id == m.sessionId &&
                         (m.started || (!m.whileWaiting && s->agent && s->agent->state() == AgentStateDetector::Working &&
                                        s->agent->changedAt().toMSecsSinceEpoch() >= m.stageMs));
    if (started) {
        // Taken with its turn: the box holds only what the person typed
        // there since Cortland's Enter.
        s->inputBox.taken();
        return finish(MailOutcome::Confirmed, {});
    }
    if (s->id != m.sessionId) return finish(MailOutcome::Unconfirmed, QStringLiteral("the pane restarted"));
    if (s->lastUserInputMs >= m.stageMs)
        return leftInBox(QStringLiteral("someone typed in the pane before the agent took the message"));
    if (!s->runsAgent()) return leftInBox(QStringLiteral("the agent stopped before it took the message"));
    if (nowMs - m.stageMs >= m_mailConfirmMs)
        return leftInBox(QStringLiteral("the agent didn't start on it after Enter"));
    scheduleFlush(paneId, kMailPollMs);
}

void DaemonServer::mailOutcome(const QString& paneId, const MailTag& tag, MailOutcome outcome, const QString& why) {
    if (outcome != MailOutcome::Confirmed)
        logMessage(QStringLiteral("cortlandd"), QStringLiteral("agent mail to pane %1%2: %3")
                                                    .arg(shortIdOf(paneId),
                                                         tag.item.isEmpty() ? QString() : QStringLiteral(" (") + tag.item + QLatin1Char(')'),
                                                         outcome == MailOutcome::Delivering ? QStringLiteral("typed now")
                                                         : outcome == MailOutcome::Released ? QStringLiteral("no longer waits on the person")
                                                                                            : why));
    if (tag.root.isEmpty() || tag.item.isEmpty()) return;
    const QString qdir = queue::queueDir(tag.root);
    std::optional<queue::Item> it = queue::loadItem(qdir, tag.item);
    if (!it) return;
    const bool question = tag.toLead();
    const bool asked = question && queue::leadHas(*it) && it->leadAsked == tag.stamp &&
                       queue::leadOf(*it) == paneId;
    const QString pane = QStringLiteral("pane %1").arg(shortIdOf(paneId));
    const QString what = tag.kind == QLatin1String("verdict")       ? QStringLiteral("verdict to the lead")
                         : question                                 ? QStringLiteral("question to the lead")
                         : tag.kind == QLatin1String("answer")      ? QStringLiteral("lead's answer to the worker")
                         : tag.kind == QLatin1String("feedback")    ? QStringLiteral("feedback to the worker")
                         : tag.kind == QLatin1String("proposal")    ? QStringLiteral("message to the planning agent")
                                                                    : QStringLiteral("message");
    switch (outcome) {
    case MailOutcome::Confirmed:
    case MailOutcome::Released:
    case MailOutcome::Delivering: {
        bool changed = false;
        if (outcome == MailOutcome::Confirmed && asked && it->leadDelivered.isEmpty()) {
            it->leadDelivered = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
            changed = true;
        }
        // It waited on the person and doesn't now, so the Queue's note about
        // that is over. One about an earlier message nobody confirmed stays.
        if (!it->unsent.isEmpty() && it->unsentPane == paneId) {
            if (queue::unsentStage(it->unsentNote) == QLatin1String("held") && it->unsent == tag.kind) {
                queue::clearUnsent(*it);
                changed = true;
            } else if (const qsizetype at = it->unsentNote.indexOf(kHeldBehind); at > 0) {
                it->unsentNote.truncate(at);
                changed = true;
            }
        }
        if (!changed) return;
        queue::saveItem(qdir, *it);
        queueChanged(tag.root);
        return;
    }
    case MailOutcome::Held:
        if (asked) {
            queueLeadFallback(tag.root, *it,
                              QStringLiteral("Not sent to the lead (%1): %2").arg(pane, why), QStringLiteral("fallback"),
                              QStringLiteral("Cortland"));
            return;
        }
        if (question) return;
        if (it->unsentPane == paneId && queue::unsentStage(it->unsentNote) == QLatin1String("unconfirmed")) {
            // Behind one nobody confirmed: that one is what to look at.
            if (!it->unsentNote.contains(kHeldBehind)) it->unsentNote += kHeldBehind;
        } else {
            it->unsent = tag.kind;
            it->unsentPane = paneId;
            it->unsentNote = QStringLiteral("Waiting to type the %1 into %2: %3. It hasn't been typed yet.").arg(what, pane, why);
        }
        queue::saveItem(qdir, *it);
        queueNeedsYou(tag.root, *it, paneId, QStringLiteral("unsent"), it->unsentNote);
        return;
    case MailOutcome::Unconfirmed:
        if (question) {
            // Settled meanwhile: nothing of it is anyone's to look after. Its
            // text, if it's in the box, goes ahead of the next mail there.
            if (!asked) return;
            const DaemonSession* s = findSessionByPaneId(paneId);
            if (!s || s->exited || !s->inputBox.mail()) {
                // Not in the box (its pane closed, or they sent or cleared
                // it): a draft there now is all theirs.
                queueLeadFallback(tag.root, *it,
                                  QStringLiteral("Cortland couldn't confirm the %1 was sent: %2").arg(what, why),
                                  QStringLiteral("fallback"), QStringLiteral("Cortland"));
                return;
            }
        }
        it->unsent = tag.kind;
        it->unsentPane = paneId;
        it->unsentNote = QStringLiteral("Cortland couldn't confirm the %1 was sent: %2. It may sit unsent in %3's input "
                                        "box: go to the pane, then send or clear it there.")
                             .arg(what, why, pane);
        // One save (queueLeadFallback's): the item never says both that its
        // question may be unsent and that the lead has it, not to a reader in
        // between, nor after a crash there (it'd wait out lead_timeout).
        if (asked) {
            queueLeadFallback(tag.root, *it, it->unsentNote, QStringLiteral("fallback"), QStringLiteral("Cortland"));
            return;
        }
        queue::saveItem(qdir, *it);
        queueNeedsYou(tag.root, *it, paneId, QStringLiteral("unsent"), it->unsentNote);
        return;
    }
}

// The oldest wait_children on `lead` whose client is still there, no longer
// waiting; null when there is none. Ones whose client went away are dropped.
IpcConnection* DaemonServer::takeChildWaiter(const QString& lead) {
    for (qsizetype i = 0; i < m_childWaiters.size();) {
        if (m_childWaiters[i].lead != lead) {
            ++i;
            continue;
        }
        const ChildWaiter w = m_childWaiters.takeAt(i);
        if (w.timer) {
            w.timer->stop();
            w.timer->deleteLater();
        }
        if (!w.connection) continue;
        if (!w.connection->peerGone()) return w.connection;
        w.connection->reply(ipcFail(QStringLiteral("The client is gone")));  // closes it
    }
    return nullptr;
}

// A worker's news reaches its lead once: in a live wait_children's reply, or
// typed into the lead's pane. Mail not typed yet (the lead is busy, say) goes
// to the lead's next wait instead (takeChildEvents). True: a wait took it.
bool DaemonServer::tellLead(const QString& childId, const QString& lead, const QString& from, const QString& text,
                            const QString& taskId, QJsonObject event, const MailTag& tag) {
    // A queue item's worker: the runner is its lead (daemonqueue.cpp).
    if (queueWorkerEvent(childId, event) || lead.isEmpty() || isQueueLead(lead)) return false;
    const QString type = event.value(QStringLiteral("type")).toString();
    event[QStringLiteral("pane_id")] = childId;
    event[QStringLiteral("name")] = senderLabel(childId);
    event[QStringLiteral("from")] = from;
    event[QStringLiteral("text")] = agentmail::clean(text);
    if (!taskId.isEmpty()) event[QStringLiteral("task")] = taskId;
    taskboard::Worker* worker = nullptr;
    if (taskOfWorker(childId, &worker)) event[QStringLiteral("worker")] = worker->id;
    event[QStringLiteral("at")] = isoNow();

    if (IpcConnection* waiter = takeChildWaiter(lead)) {
        waiter->reply(ipcOk({{QStringLiteral("matched"), true}, {QStringLiteral("events"), QJsonArray{event}}}));
        return true;
    }
    const DaemonSession* s = findSessionByPaneId(lead);
    if (!s || s->exited) {
        keepChildEvent(lead, event);  // no pane to type it into
        return false;
    }
    QList<QPair<QString, QString>> attributes{{QStringLiteral("task"), taskId}};
    if (type != QLatin1String("message")) attributes << qMakePair(QStringLiteral("kind"), type);
    deliverMail(lead, agentmail::wrap(from, text, attributes), tag, event);
    return false;
}

void DaemonServer::keepChildEvent(const QString& lead, const QJsonObject& event) {
    QList<QJsonObject>& pending = m_childEvents[lead];
    pending << event;
    while (pending.size() > 100) pending.removeFirst();
}

// What `lead`'s workers sent that hasn't reached it, oldest first: taken out
// of its mail, so it isn't typed as well. Mail already typed stays there.
QList<QJsonObject> DaemonServer::takeChildEvents(const QString& lead) {
    QList<QJsonObject> events = m_childEvents.take(lead);
    QList<MailTag> released;
    if (auto box = m_outbox.find(lead); box != m_outbox.end()) {
        for (qsizetype i = 0; i < box->size();) {
            if (box->at(i).stage != OutMail::Queued || box->at(i).event.isEmpty()) {
                ++i;
                continue;
            }
            const OutMail m = box->takeAt(i);
            events << m.event;
            if (m.heldReported) released << m.tag;
        }
        if (box->isEmpty()) m_outbox.erase(box);
    }
    // The Queue said it waits on the person: no longer.
    for (const MailTag& tag : std::as_const(released))
        mailOutcome(lead, tag, MailOutcome::Released, QStringLiteral("its agent's wait took it"));
    std::stable_sort(events.begin(), events.end(), [](const QJsonObject& a, const QJsonObject& b) {
        return a.value(QStringLiteral("at")).toString() < b.value(QStringLiteral("at")).toString();
    });
    return events;
}

void DaemonServer::onWorkerSessionExited(DaemonSession* session, int exitCode) {
    if (!session) return;
    const QString id = session->paneId();
    const QString lead = m_parentOf.value(id);
    if (lead.isEmpty()) return;
    const QString name = session->name();
    taskboard::Worker* worker = nullptr;
    taskboard::Task* task = taskOfWorker(id, &worker);
    const QString target = worker ? worker->id : (name.isEmpty() ? id : name);
    const QString screen = headlessvt::readVisible(session->replay.snapshot(), session->lastCols, session->lastRows);
    const QString report = agentmail::exitReport(exitCode, screen, target);
    if (task && worker) {
        if (!worker->status.startsWith(QLatin1String("accepted"))) {
            worker->status = exitCode < 0 ? QStringLiteral("ended") : QStringLiteral("exited %1").arg(exitCode);
        }
        logToTask(*task, taskboard::label(*worker), QStringLiteral("lead"), QStringLiteral("exit"), report);
    }
    tellLead(id, lead, senderLabel(id), report, task ? task->id : QString(),
             {{QStringLiteral("type"), QStringLiteral("exit")}, {QStringLiteral("exit_code"), exitCode}});
}

// --- Task commands ----------------------------------------------------------

void DaemonServer::handleTask(IpcConnection* conn, const QString& action, const QJsonObject& r, const QString& paneId,
                              const QString& callerPane, const DaemonSession* callerSession) {
    auto invalid = [&] { conn->reply(ipcFail(QStringLiteral("Invalid arguments for command: %1").arg(action))); };
    const bool restricted = conn && conn->restricted();
    const QString caller = callerPane;
    const QString text = r.value(QStringLiteral("text")).toString();
    if (text.size() > 100000) return invalid();
    const QString taskId = r.value(QStringLiteral("task")).toString().trimmed().toLower();
    taskboard::Task* task = m_tasks.contains(taskId) ? &m_tasks[taskId] : nullptr;
    if (task && restricted && task->leadPane != caller && !task->workerForPane(caller)) task = nullptr;
    auto mayManage = [&](const taskboard::Task& t) {
        return caller == t.leadPane || (!restricted && !taskOfWorker(caller));
    };
    // A done task evicted from memory: answered from its record, for whoever
    // could have seen it (a sandboxed pane only for a task it led).
    auto evicted = [&](const QString& key) -> const EvictedTask* {
        const EvictedTask* e = evictedTask(key);
        return e && (!restricted || e->leadPane == caller) ? e : nullptr;
    };

    if (action == QLatin1String("task_new")) {
        if (text.trimmed().isEmpty()) return invalid();
        DaemonSession* lead = findSessionByPaneId(caller);
        if (!lead || lead->exited) {
            conn->reply(ipcFail(QStringLiteral("task new must run inside a Cortland pane; that pane becomes the task's lead")));
            return;
        }
        if (taskOfWorker(caller)) {
            conn->reply(ipcFail(QStringLiteral("A worker can't start a task of its own")));
            return;
        }
        QString cwd = lead->currentCwd();
        if (cwd.isEmpty() || cwd == QLatin1String("~")) cwd = QDir::homePath();
        auto create = [this, conn = QPointer<IpcConnection>(conn), text, caller,
                       title = r.value(QStringLiteral("name")).toString().simplified().left(80),
                       cwd](const QString& repoRoot) {
            if (!conn || conn->closed()) return;
            const QString dir = taskboard::tasksDir(repoRoot, cwd);
            taskboard::Task t;
            t.request = text;
            t.title = title;
            t.leadPane = caller;
            t.created = QDateTime::currentDateTimeUtc();
            QString error;
            for (int attempt = 0; attempt < 5; ++attempt) {
                t.id = taskboard::newId([&](const QString& id) {
                    return m_tasks.contains(id) || QFileInfo::exists(QDir(dir).filePath(id + QStringLiteral(".md")));
                });
                if (t.id.isEmpty()) break;
                t.file = QDir(dir).filePath(t.id + QStringLiteral(".md"));
                if (taskboard::createNew(t.file, taskboard::render(t), &error)) {
                    m_tasks.insert(t.id, t);
                    pushTaskChange(&m_tasks[t.id]);
                    conn->reply(ipcOk({{QStringLiteral("task"), t.id}, {QStringLiteral("file"), t.file}}));
                    return;
                }
            }
            conn->reply(ipcFail(error.isEmpty() ? QStringLiteral("Couldn't choose a task id") : error));
        };
        if (const QString repoRoot = lead->repoRoot(); !repoRoot.isEmpty()) {
            create(repoRoot);
        } else {
            // git can take seconds: never on the daemon's event loop.
            inBackground(this, [cwd] { return worktree::repositoryRoot(cwd); }, create);
        }
        return;
    }

    if (action == QLatin1String("task_spawn")) {
        if (!task) {
            conn->reply(ipcFail(QStringLiteral("No task %1").arg(taskId)));
            return;
        }
        if (task->done) {
            conn->reply(ipcFail(QStringLiteral("Task %1 is done").arg(task->id)));
            return;
        }
        if (caller != task->leadPane) {
            conn->reply(ipcFail(QStringLiteral("Only the task's lead can start its workers")));
            return;
        }
        QStringList argv;
        for (const QJsonValue& v : r.value(QStringLiteral("command")).toArray()) argv << v.toString();
        if (argv.isEmpty() || argv.first().isEmpty()) return invalid();

        taskboard::Worker w;
        w.id = QStringLiteral("%1.%2").arg(task->id).arg(task->nextWorker++);
        w.role = r.value(QStringLiteral("role")).toString().simplified().left(40);
        w.part = text.trimmed();
        w.doneWhen = r.value(QStringLiteral("done_when")).toString().trimmed();
        if (w.part.size() > 8000 || w.doneWhen.size() > 4000) {
            conn->reply(ipcFail(QStringLiteral(
                "Keep the part under 8000 characters and done-when under 4000; put longer detail "
                "in the task file with task note")));
            return;
        }
        w.command = argv.join(QLatin1Char(' '));
        w.status = QStringLiteral("starting");

        static const QStringList agents = {
            QStringLiteral("claude"),  QStringLiteral("codex"),        QStringLiteral("pi"),
            QStringLiteral("agy"),     QStringLiteral("antigravity"),  QStringLiteral("opencode"),
            QStringLiteral("gemini"),  QStringLiteral("amp"),          QStringLiteral("droid"),
            QStringLiteral("cursor-agent"), QStringLiteral("copilot"),      QStringLiteral("grok"),
        };
        const bool isAgent = agents.contains(QFileInfo(argv.first()).fileName());
        const bool brief = r.contains(QStringLiteral("brief")) ? r.value(QStringLiteral("brief")).toBool() : isAgent;
        if (brief) {
            if (w.part.isEmpty()) {
                conn->reply(ipcFail(QStringLiteral(
                    "An agent worker needs its part (--part); Cortland writes its prompt from it")));
                return;
            }
            argv << taskboard::brief(*task, w);
        }
        if (w.part.isEmpty()) w.part = w.command;

        // The queue leads with no pane of its own: its workers split from the
        // pane it names (a worker in its "Queue · <repo>" tab), or the first
        // opens that tab (new_tab_title, in cwd).
        const bool queueLead = isQueueLead(task->leadPane);
        const QString source = queueLead ? r.value(QStringLiteral("split_from")).toString() : task->leadPane;
        QJsonObject split{
            {QStringLiteral("action"), QStringLiteral("pane_split")},
            {QStringLiteral("pane_id"), source},
            {QStringLiteral("direction"), r.value(QStringLiteral("direction")).toString(QStringLiteral("right"))},
            {QStringLiteral("focus"), false},
            {QStringLiteral("report"), true},
            {QStringLiteral("command"), QJsonArray::fromStringList(argv)},
        };
        // replaces: the pane this worker stands in for (a resumed queue
        // worker's previous one), whose name it takes over. Only from
        // outside any sandbox.
        const QString replaces = conn->restricted() || (callerSession && callerSession->isSandboxed())
                                     ? QString()
                                     : r.value(QStringLiteral("replaces")).toString();
        if (!replaces.isEmpty()) split[QStringLiteral("replaces")] = replaces;
        if (r.contains(QStringLiteral("name"))) {
            split[QStringLiteral("name")] = r.value(QStringLiteral("name"));
        } else if (QString e; !w.role.isEmpty() && !panenames::normalized(w.role, &e).isNull() &&
                              panenames::holderOf(w.role, paneDirectory(nullptr, nullptr), {}, replaces).isEmpty()) {
            split[QStringLiteral("name")] = w.role;
        }
        if (r.contains(QStringLiteral("cwd"))) split[QStringLiteral("cwd")] = r.value(QStringLiteral("cwd"));
        if (r.contains(QStringLiteral("worktree"))) split[QStringLiteral("worktree")] = r.value(QStringLiteral("worktree"));
        // No pane: per request, else [tasks] headless_workers.
        if (r.contains(QStringLiteral("headless")) ? r.value(QStringLiteral("headless")).toBool()
                                                   : (m_config && m_config->headlessWorkers())) {
            split[QStringLiteral("headless")] = true;
        }
        for (const char* key : {"sandbox", "sandbox_network"}) {
            const QString k = QString::fromLatin1(key);
            if (r.contains(k)) split[k] = r.value(k);
        }
        // The queue's workers start with nobody there: their worktree trusted
        // in the sandbox's copy of ~/.claude.json, the person's git identity,
        // and the task file readable (docs/queue.md, "The runner"); the
        // worktree made in the queue's repository (worktree_repo), never in
        // the folder of the worker it's split beside.
        if (queueLead) {
            // Each worker's sandbox is its own (its worktree), not that of
            // the worker it's split beside.
            split[QStringLiteral("inherit_sandbox")] = false;
            if (source.isEmpty() && r.value(QStringLiteral("new_tab_title")).isString()) {
                split.remove(QStringLiteral("pane_id"));
                split[QStringLiteral("new_tab_title")] = r.value(QStringLiteral("new_tab_title"));
            }
            for (const char* key : {"sandbox_trust", "env", "sandbox_ro", "sandbox_rw", "worktree_repo"}) {
                const QString k = QString::fromLatin1(key);
                if (r.contains(k)) split[k] = r.value(k);
            }
        }

        task->workers << w;
        saveTask(*task);
        handleSplitOrSpawn(conn, split, source, task->id + QLatin1Char(' ') + w.id, callerPane, callerSession);
        return;
    }

    if (action == QLatin1String("task_ask") || action == QLatin1String("task_report")) {
        taskboard::Worker* w = nullptr;
        taskboard::Task* t = taskOfWorker(caller, &w);
        if (!t) {
            conn->reply(ipcFail(QStringLiteral("ask and report work only from a task's worker pane")));
            return;
        }
        if (text.trimmed().isEmpty()) return invalid();
        const bool ask = (action == QLatin1String("task_ask"));
        const QString kind = ask ? QStringLiteral("question") : QStringLiteral("report");
        w->status = ask ? QStringLiteral("waiting on lead") : QStringLiteral("reported");
        DaemonSession* leadSess = findSessionByPaneId(t->leadPane);
        logToTask(*t, taskboard::label(*w), QStringLiteral("lead"), kind, text);
        // What a queue item's worker says it ran, beside its report: no one
        // else's is kept, and what's wrong in it is said, and stops nothing.
        QJsonObject event{{QStringLiteral("type"), kind}}, listed;
        if (const QJsonValue v = r.value(QStringLiteral("claims")); !ask && !v.isUndefined()) {
            queue::Claims claims;
            const QString qdir = queue::queueDir(queueRootOf(t->leadPane));
            const auto item = isQueueLead(t->leadPane) ? queue::loadItem(qdir, w->role) : std::nullopt;
            if (item && item->task == t->id && item->workerId == w->id) claims = queue::parseClaims(qdir, item->id, v.toString());
            else claims.problems << QStringLiteral("only a queue item's worker can give one");
            if (!claims.kept.isEmpty()) event[QStringLiteral("claims")] = claims.kept;
            queue::noteClaims(listed, claims);
        }
        const bool waited = tellLead(caller, t->leadPane, taskboard::label(*w), text, t->id, event);
        const bool delivered = waited || (leadSess && leadSess->runsAgent());
        const bool queued = leadSess && !leadSess->exited && !delivered;
        if (!ask) lookAtWorkerFiles(caller, true);
        // Reported after its turn ended (from a background process): nothing
        // else starts the checks that waited for it.
        if (DaemonSession* s = findSessionByPaneId(caller);
            !ask && ownsChecks(s) && s->agent && s->agent->stateName() == QLatin1String("done")) {
            m_verify->releaseHeld(caller);
        }
        QJsonObject result{{QStringLiteral("task"), t->id}, {QStringLiteral("delivered"), delivered}};
        for (auto i = listed.begin(); i != listed.end(); ++i) result[i.key()] = i.value();
        if (isQueueLead(t->leadPane)) {
            result[QStringLiteral("delivered")] = true;
            result[QStringLiteral("note")] = ask ? QStringLiteral("Cortland's queue has your question; the answer arrives in your input")
                                                 : QStringLiteral("Cortland's queue has your report: it runs the checks once your work is committed");
        }
        if (queued) {
            result[QStringLiteral("queued")] = true;
            result[QStringLiteral("note")] =
                QStringLiteral("No agent is running in the lead's pane: the message is queued until one is");
        }
        conn->reply(ipcOk(result));
        return;
    }

    if (action == QLatin1String("task_proof")) {
        proof::Proof p;
        QString error;
        if (!proof::fromJson(r.value(QStringLiteral("proof")).toObject(), &p, &error)) {
            conn->reply(ipcFail(error));
            return;
        }
        if (caller.isEmpty()) {
            conn->reply(ipcFail(QStringLiteral("proof works only from a pane Cortland runs")));
            return;
        }
        if (const taskboard::Task* t = taskOfWorkerConst(caller); t && taskboard::isQueueTask(*t)) {
            conn->reply(ipcFail(proof::queueRefusalText()));
            return;
        }
        conn->reply(ipcOk(takeProof(caller, std::move(p), r)));
        return;
    }

    // Try it, from the proof card: the agent's site, started as its
    // screenshots are, left running until the card stops it (`stop`).
    if (action == QLatin1String("task_proof_try")) {
        if (conn->restricted()) {
            conn->reply(ipcFail(QStringLiteral("Not allowed from a sandboxed pane: %1").arg(action)));
            return;
        }
        const DaemonSession* s = findSessionByPaneId(paneId);
        if (!s || s->exited) {
            conn->reply(ipcFail(QStringLiteral("No such pane: the agent's session has closed")));
            return;
        }
        const QString root = !s->repoRoot().isEmpty() ? s->repoRoot() : s->currentCwd();
        initChecks();
        if (r.value(QStringLiteral("stop")).toBool()) {
            m_verify->stopProofSite(paneId);
            conn->reply(ipcOk({{QStringLiteral("stopped"), true}}));
            return;
        }
        QPointer<IpcConnection> c(conn);
        m_verify->startProofSite(paneId, root, verify::proofConfig(root),
                                 [c](bool ok, const QString& url, const QString& error) {
                                     if (!c || c->closed()) return;
                                     c->reply(ok ? ipcOk({{QStringLiteral("url"), url}}) : ipcFail(error));
                                 });
        return;
    }

    // Run again, from the proof card: the proof as the card has it, since a
    // pane's goes at its next turn and when it closes (proofagain.h).
    if (action == QLatin1String("task_proof_again")) {
        if (conn->restricted() || !caller.isEmpty()) {
            conn->reply(ipcFail(ProofAgain::notFromAgentsText()));
            return;
        }
        if (!isUuid(paneId)) return invalid();
        initChecks();
        QPointer<IpcConnection> c(conn);
        m_proofAgain->run(paneId, r.value(QStringLiteral("root")).toString(), r.value(QStringLiteral("proof")).toObject(),
                          [this, c](bool ok, const proof::Proof& p, const QString& error) {
                              if (c && !c->closed())
                                  c->reply(ok ? ipcOk({{QStringLiteral("proof"), proof::toJson(p)}}) : ipcFail(error));
                              if (!m_shuttingDown) updateIdleTimer();
                          });
        updateIdleTimer();
        return;
    }

    // Dismiss, from the Agents panel: a closed pane's kept proof goes
    // (keptproof.h). The person's alone: not from an agent's pane.
    if (action == QLatin1String("task_proof_dismiss")) {
        if (conn->restricted() || !caller.isEmpty()) {
            conn->reply(ipcFail(QStringLiteral("Only you can dismiss kept proof, from the Agents panel")));
            return;
        }
        const QString id = r.value(QStringLiteral("id")).toString();
        if (id.isEmpty()) return invalid();
        const bool dismissed = keptproof::dismiss(&m_keptProofs, id);
        if (dismissed) pushKeptProofs();
        conn->reply(ipcOk({{QStringLiteral("dismissed"), dismissed}}));
        return;
    }

    if (action == QLatin1String("task_note")) {
        taskboard::Task* own = taskOfWorker(caller);
        // Its own task only when it names none: one it can't have isn't swapped for it.
        taskboard::Task* t = taskId.isEmpty() ? own : task;
        if (!t) {
            if (const EvictedTask* e = evicted(taskId)) return replyEvictedTask(conn, action, *e);
            conn->reply(ipcFail(taskId.isEmpty() ? QStringLiteral("Name the task") : QStringLiteral("No task %1").arg(taskId)));
            return;
        }
        if (!taskboard::mayNote(*t, caller, own != nullptr)) {
            conn->reply(ipcFail(QString::fromLatin1(taskboard::kNoteRefusal)));
            return;
        }
        if (text.trimmed().isEmpty()) return invalid();
        const taskboard::Worker* w = own ? t->workerForPane(caller) : nullptr;
        const QString who =
            w ? taskboard::label(*w) : (caller == t->leadPane ? QStringLiteral("lead") : QStringLiteral("you"));
        logToTask(*t, who, QString(), QStringLiteral("note"), text);
        conn->reply(ipcOk({{QStringLiteral("task"), t->id}}));
        return;
    }

    if (action == QLatin1String("task_status")) {
        taskboard::Task* t = task ? task : taskOfWorker(caller);
        if (!t && taskId.isEmpty()) {
            for (taskboard::Task& x : m_tasks) {
                if (x.leadPane != caller || x.done) continue;
                if (t) {
                    conn->reply(ipcFail(QStringLiteral("This pane leads several tasks; name one")));
                    return;
                }
                t = &x;
            }
        }
        if (!t) {
            if (const EvictedTask* e = evicted(taskId)) return replyEvictedTask(conn, action, *e);
            conn->reply(ipcFail(taskId.isEmpty() ? QStringLiteral("Name the task") : QStringLiteral("No task %1").arg(taskId)));
            return;
        }
        conn->reply(ipcOk(taskJson(*t)));
        return;
    }

    // Send it back, from the proof card: the card has given the worker the
    // note (pasted, as review comments are); this records it as feedback.
    if (action == QLatin1String("task_send_back")) {
        taskboard::Worker* w = nullptr;
        taskboard::Task* t = isUuid(paneId) ? taskOfWorker(paneId, &w) : nullptr;
        if (!t) {
            conn->reply(ipcFail(QStringLiteral("That pane isn't a task's worker")));
            return;
        }
        if (taskboard::isQueueTask(*t)) {
            conn->reply(ipcFail(QStringLiteral("The queue sends back its own items, from the queue panel")));
            return;
        }
        if (!mayManage(*t)) {
            conn->reply(ipcFail(QStringLiteral("Only the task's lead, or you, can do that")));
            return;
        }
        if (text.trimmed().isEmpty()) return invalid();
        const bool setAside = taskboard::sendBack(*w);
        logToTask(*t, caller == t->leadPane ? QStringLiteral("lead") : QStringLiteral("you"), taskboard::label(*w),
                  QStringLiteral("sent back"), text);
        if (setAside)
            logToTask(*t, QStringLiteral("Cortland"), taskboard::label(*w), QStringLiteral("note"),
                      taskboard::proofSetAsideText());
        conn->reply(ipcOk(taskJson(*t)));
        return;
    }

    if (action == QLatin1String("task_accept") || action == QLatin1String("task_close")) {
        taskboard::Worker* w = nullptr;
        taskboard::Task* t = isUuid(paneId) ? taskOfWorker(paneId, &w) : nullptr;
        if (!t) {
            if (const EvictedTask* e = isUuid(paneId) ? evicted(paneId) : nullptr) {
                return replyEvictedTask(conn, action, *e);
            }
            conn->reply(ipcFail(QStringLiteral("That pane isn't a task's worker")));
            return;
        }
        if (!mayManage(*t)) {
            conn->reply(ipcFail(QStringLiteral("Only the task's lead, or you, can do that")));
            return;
        }
        if (action == QLatin1String("task_accept")) {
            w->status = QStringLiteral("accepted");
            logToTask(*t, caller == t->leadPane ? QStringLiteral("lead") : QStringLiteral("you"),
                      taskboard::label(*w), QStringLiteral("accepted"),
                      text.isEmpty() ? QStringLiteral("Accepted.") : text);
            conn->reply(ipcOk(taskJson(*t)));
            return;
        }
        if (!r.value(QStringLiteral("force")).toBool()) {
            if (const QString why = closeBlocker(*w); !why.isEmpty()) {
                conn->reply(ipcFail(QStringLiteral("%1 is %2; pass --force to close it anyway").arg(w->id, why)));
                return;
            }
        }
        if (DaemonSession* s = findSessionByPaneId(w->paneId)) {
            if (DaemonClient* targetWin = windowForSession(s)) {
                // close_tab: a worker alone in its tab goes with its tab (the
                // window otherwise won't close a tab's last pane). Asked as
                // cortlandd's own request, which may (not the caller's, which
                // may be on the sandbox socket: it was allowed by mayManage).
                QJsonObject closeReq{{QStringLiteral("action"), QStringLiteral("pane_close")},
                                     {QStringLiteral("pane_id"), w->paneId},
                                     {QStringLiteral("close_tab"), true}};
                QPointer<IpcConnection> cptr(conn);
                forwardToWindow(nullptr, closeReq, QString(), [cptr](const QJsonObject&) {
                    if (cptr && !cptr->closed()) cptr->reply(ipcOk());
                }, targetWin);
                return;
            }
            destroySession(s->id, true);
        }
        conn->reply(ipcOk());
        return;
    }

    if (action == QLatin1String("task_done")) {
        if (!task) {
            if (const EvictedTask* e = evicted(taskId)) return replyEvictedTask(conn, action, *e);
            conn->reply(ipcFail(QStringLiteral("No task %1").arg(taskId)));
            return;
        }
        if (!mayManage(*task)) {
            conn->reply(ipcFail(QStringLiteral("Only the task's lead, or you, can finish it")));
            return;
        }
        if (!r.value(QStringLiteral("force")).toBool()) {
            QStringList blockers;
            for (const taskboard::Worker& w : task->workers) {
                if (const QString why = closeBlocker(w); !why.isEmpty()) {
                    blockers << (w.id + QStringLiteral(" is ") + why);
                }
            }
            if (!blockers.isEmpty()) {
                conn->reply(ipcFail(
                    QStringLiteral("Not done: %1. Pass --force to finish anyway.").arg(blockers.join(QStringLiteral("; ")))));
                return;
            }
        }
        const QString id = task->id;
        const QString file = task->file;
        task->summary = text.trimmed();
        task->done = true;
        logToTask(*task, caller == task->leadPane ? QStringLiteral("lead") : QStringLiteral("you"), QString(),
                  QStringLiteral("done"), QStringLiteral("Task finished; its workers' panes are closed."));

        for (const taskboard::Worker& w : task->workers) {
            DaemonSession* s = findSessionByPaneId(w.paneId);
            if (!s) continue;
            // A headless worker has no pane to close, even while the Agents
            // inbox shows it (that view attaches a client): end it here.
            if (s->paneless) {
                destroySession(s->id, true);
                continue;
            }
            // close_tab: a worker alone in its tab goes with its tab, as in
            // task_close.
            if (DaemonClient* targetWin = windowForSession(s)) {
                const QString pane = w.paneId;
                forwardToWindow(nullptr,
                                {{QStringLiteral("action"), QStringLiteral("pane_close")},
                                 {QStringLiteral("pane_id"), pane},
                                 {QStringLiteral("close_tab"), true}},
                                QString(),
                                [pane](const QJsonObject& resp) {
                                    if (!resp.value(QStringLiteral("ok")).toBool())
                                        qWarning("cortlandd: task done: couldn't close worker pane %s: %s",
                                                 qPrintable(pane),
                                                 qPrintable(resp.value(QStringLiteral("error")).toString()));
                                },
                                targetWin);
            } else {
                destroySession(s->id, true);
            }
        }
        conn->reply(ipcOk({{QStringLiteral("task"), id}, {QStringLiteral("file"), file}}));
        return;
    }

    invalid();
}

// --- Agent mail & wait_children ---------------------------------------------

void DaemonServer::handlePaneMessage(IpcConnection* conn, const QJsonObject& r, const QString& paneId,
                                     const QString& callerPane, const DaemonSession* callerSession) {
    const QString text = r.value(QStringLiteral("text")).toString();
    if (!isUuid(paneId) || text.trimmed().isEmpty() || text.size() > 100000) {
        conn->reply(ipcFail(QStringLiteral("Invalid arguments for command: pane_message")));
        return;
    }
    DaemonSession* target = findSessionByPaneId(paneId);
    if (!target || target->exited) {
        conn->reply(ipcFail(QStringLiteral("Pane not found")));
        return;
    }
    if (conn->restricted() && !maySee(conn, target, callerSession)) {
        conn->reply(ipcFail(QStringLiteral("Not allowed from a sandboxed pane: pane_message")));
        return;
    }
    if (agentDrivesQueueReviewer(callerSession, target)) {
        conn->reply(ipcFail(QString::fromLatin1(taskboard::kQueueReviewerRefusal).arg(QStringLiteral("pane_message"))));
        return;
    }
    const QString sender = callerPane;
    if (sender == paneId) {
        conn->reply(ipcFail(QStringLiteral("A pane can't send a message to itself")));
        return;
    }
    bool queued = !target->runsAgent();
    bool taken = false;
    taskboard::Worker* fromWorker = nullptr;
    taskboard::Task* fromTask = taskOfWorker(sender, &fromWorker);
    taskboard::Worker* toWorker = nullptr;
    taskboard::Task* toTask = taskOfWorker(paneId, &toWorker);
    if (fromTask && paneId != fromTask->leadPane && toTask != fromTask) {
        conn->reply(ipcFail(QStringLiteral("A worker can message only its lead and the other workers on task %1")
                                .arg(fromTask->id)));
        return;
    }
    taskboard::Task* task = fromTask ? fromTask : toTask;
    QString label = findSessionByPaneId(sender) ? senderLabel(sender) : QStringLiteral("outside Cortland");
    if (task && !sender.isEmpty() && sender == task->leadPane) label = task->id + QStringLiteral(" lead");
    const QString taskId = task ? task->id : QString();
    const MailTag tag = workerMailTag(paneId, QStringLiteral("answer"));
    if (!sender.isEmpty() && m_parentOf.value(sender) == paneId) {
        // A worker writing to its lead: a wait there takes it.
        if (tellLead(sender, paneId, label, text, taskId, {{QStringLiteral("type"), QStringLiteral("message")}}, tag)) {
            queued = false;
            taken = true;
        }
    } else {
        deliverMail(paneId, agentmail::wrap(label, text, {{QStringLiteral("task"), taskId}}), tag);
    }
    const QString waits = taken ? QString() : lastMailWaits(paneId);
    if (task) {
        const QString to = (toWorker && toTask == task) ? taskboard::label(*toWorker)
                           : (paneId == task->leadPane) ? QStringLiteral("lead")
                                                        : senderLabel(paneId);
        const QString who =
            fromWorker ? taskboard::label(*fromWorker) : (sender == task->leadPane ? QStringLiteral("lead") : label);
        // The lead's answer or feedback sets the worker going again. So does
        // the person's (Send it back on the proof card: no pane of theirs).
        const bool fromLeadOrYou = sender == task->leadPane || (sender.isEmpty() && !conn->restricted());
        bool setAside = false;
        if (toWorker && toTask == task && fromLeadOrYou) {
            if (toWorker->status == QLatin1String("waiting on lead") || toWorker->status == QLatin1String("reported"))
                toWorker->status = QStringLiteral("working");
            setAside = taskboard::feedbackSetsProofAside(*toWorker);
        }
        logToTask(*task, who, to, QStringLiteral("message"), text);
        if (setAside)
            logToTask(*task, QStringLiteral("Cortland"), taskboard::label(*toWorker), QStringLiteral("note"),
                      taskboard::proofSetAsideText());
    }
    // Your answer from the queue drawer, with an agent's draft in its box:
    // logged as yours, drafted by it (only from you, not an agent's pane).
    if (const QString drafted = r.value(QStringLiteral("queue_draft")).toString().trimmed().toLower();
        !drafted.isEmpty() && !conn->restricted() && !(callerSession && (callerSession->runsAgent() || callerSession->isSandboxed())) &&
        !fromTask)
        queueDraftSent(paneId, drafted, text, r.value(QStringLiteral("queue_draft_by")).toString().trimmed());
    queueMessaged(paneId);  // a blocked queue item's answer
    QJsonObject result{{QStringLiteral("from"), label}};
    if (queued) {
        // Not typed into a shell or a non-agent program: kept until an agent runs there.
        result[QStringLiteral("queued")] = true;
        result[QStringLiteral("note")] =
            QStringLiteral("No agent is running in that pane: the message is queued until one is");
    } else if (!waits.isEmpty()) {
        result[QStringLiteral("held")] = true;
        result[QStringLiteral("why")] = waits;
    }
    conn->reply(ipcOk(result));
}

void DaemonServer::handleWaitChildren(IpcConnection* conn, const QJsonObject& r, const QString& paneId,
                                      const QString& callerPane, const DaemonSession* callerSession) {
    int t = 30000;
    if (r.contains(QStringLiteral("timeout_ms"))) {
        if (!r.value(QStringLiteral("timeout_ms")).isDouble()) {
            conn->reply(ipcFail(QStringLiteral("Invalid arguments for command: wait_children")));
            return;
        }
        t = r.value(QStringLiteral("timeout_ms")).toInt(-1);
    }
    if (t < 1 || t > 3600000) {
        conn->reply(ipcFail(QStringLiteral("Invalid arguments for command: wait_children")));
        return;
    }
    const QString lead = r.contains(QStringLiteral("pane_id")) ? paneId : callerPane;
    DaemonSession* leadSess = isUuid(lead) ? findSessionByPaneId(lead) : nullptr;
    if (!leadSess || leadSess->exited) {
        conn->reply(ipcFail(QStringLiteral("wait_children needs a pane: run it inside one, or name one")));
        return;
    }
    if (conn->restricted() && !mayDrive(conn, leadSess, callerSession)) {
        conn->reply(ipcFail(QStringLiteral("Not allowed from a sandboxed pane: wait_children")));
        return;
    }
    if (conn->peerGone()) {  // nobody to take what's pending
        conn->reply(ipcFail(QStringLiteral("The client is gone")));
        return;
    }
    if (const QList<QJsonObject> pending = takeChildEvents(lead); !pending.isEmpty()) {
        QJsonArray events;
        for (const QJsonObject& e : pending) events.append(e);
        conn->reply(ipcOk({{QStringLiteral("matched"), true}, {QStringLiteral("events"), events}}));
        return;
    }
    const bool hasWorkers =
        std::any_of(m_parentOf.cbegin(), m_parentOf.cend(), [&](const QString& p) { return p == lead; });
    if (!hasWorkers) {
        conn->reply(ipcFail(QStringLiteral("No workers report to that pane; start them with report (cortland-ctl run)")));
        return;
    }
    auto* timer = new QTimer(this);
    timer->setSingleShot(true);
    QPointer<IpcConnection> cptr(conn);
    connect(timer, &QTimer::timeout, this, [this, cptr, timer] {
        for (int i = m_childWaiters.size() - 1; i >= 0; --i) {
            if (m_childWaiters[i].timer == timer) m_childWaiters.removeAt(i);
        }
        timer->deleteLater();
        if (cptr && !cptr->closed()) {
            cptr->reply(ipcOk({{QStringLiteral("matched"), false}, {QStringLiteral("events"), QJsonArray()}}));
        }
    });
    m_childWaiters << ChildWaiter{conn, lead, timer};
    timer->start(t);
}

// --- Split & headless spawn -------------------------------------------------

DaemonSession* DaemonServer::spawnHeadlessSession(const QString& paneId, const QString& cwd, const QStringList& argv,
                                                  const QString& name, const QStringList& extraEnv, bool sandboxed,
                                                  bool sandboxAllowNetwork, const QVariantMap& sandboxConfine,
                                                  const QString& worktreeBranch, QString* error,
                                                  const SpawnExtras& extras) {
    panelaunch::Request req;
    req.paneId = paneId;
    req.argv = argv;
    req.startDirectory = cwd.isEmpty() ? QDir::homePath() : cwd;
    req.baseEnv = m_windowEnv;
    req.extraEnv = extraEnv;
    req.controlSocketPath = m_controlSocketPath;
    req.sandboxSocketPath = m_sandboxControlSocketPath;
    req.daemonSocketPath = m_socketPath;
    req.sandboxed = sandboxed;
    req.sandboxAllowNetwork = sandboxAllowNetwork;
    req.sandboxConfine = sandboxConfine;
    req.sandboxTrustWorkspace = extras.trustWorkspace;
    req.sandboxExtraRo = extras.extraRo;
    req.sandboxExtraRw = extras.extraRw;

    const panelaunch::Spec spec = panelaunch::buildSpec(panelaunch::configFields(m_config), req);
    const panelaunch::Result launch = panelaunch::prepare(spec);
    if (!launch.ok) {
        if (error) *error = launch.error;
        return nullptr;
    }

    const QString sessionId = generateSessionId();
    auto* session = new DaemonSession(m_defaultReplayCapacity);
    session->id = sessionId;
    session->spawnCwd = launch.workingDirectory;
    session->sandboxArgs = launch.sandboxArgs;
    session->createdAtMs = QDateTime::currentMSecsSinceEpoch();
    session->lastCols = 80;
    session->lastRows = 24;

    QJsonObject meta;
    meta[QStringLiteral("paneId")] = paneId;
    if (!launch.workingDirectory.isEmpty()) meta[QStringLiteral("cwd")] = launch.workingDirectory;
    if (!name.isEmpty()) meta[QStringLiteral("name")] = name;
    if (!argv.isEmpty()) meta[QStringLiteral("argv")] = QJsonArray::fromStringList(argv);
    if (!launch.proofDir.isEmpty()) meta[QStringLiteral("proofDir")] = launch.proofDir;
    meta[QStringLiteral("sandbox")] = sandboxed;
    if (sandboxed) {
        meta[QStringLiteral("sandboxAllowNetwork")] = launch.sandboxAllowNetwork;
        meta[QStringLiteral("sandboxRoot")] = launch.sandboxRoot;
        meta[QStringLiteral("sandboxGitCommonDir")] = launch.sandboxGitCommonDir;
        meta[QStringLiteral("sandboxGitConfigProtected")] = launch.sandboxGitConfigProtected;
        if (launch.sandboxHosts) {
            meta[QStringLiteral("sandboxHosts")] = QJsonArray::fromStringList(*launch.sandboxHosts);
            meta[QStringLiteral("sandboxProxySocket")] = launch.sandboxProxySocket;
        }
    }
    if (!worktreeBranch.isEmpty()) meta[QStringLiteral("worktreeBranch")] = worktreeBranch;
    meta[QStringLiteral("startedAtMs")] = session->createdAtMs;
    session->meta = meta;

    session->pty = new Pty(this);
    session->pty->setScopedToSelf(launch.scopedToSelf);
    session->pty->setReplaceEnvironment(true);

    connect(session->pty, &PtyBackend::output, this,
            [this, sessionId](const QByteArray& data) { onSessionOutput(sessionId, data); });
    connect(session->pty, &PtyBackend::finished, this,
            [this, sessionId](int exitCode) { onSessionExited(sessionId, exitCode); });

    if (QString why; !session->openProxy(&why)) {
        if (error) *error = QStringLiteral("The pane didn't start: %1").arg(why);
        delete session;
        return nullptr;
    }
    if (!session->pty->start(launch.program, launch.args, launch.workingDirectory, launch.mergedEnv, 80, 24, 0, 0)) {
        if (error) *error = QStringLiteral("failed to spawn PTY process");
        session->closeProxy();
        delete session;
        return nullptr;
    }
    session->initialPid = session->pty->pid();
    m_sessions.insert(sessionId, session);
    connectSessionAgent(session);
    updateIdleTimer();
    // The repository root comes from git, which can take seconds: found off
    // the event loop and added to the session's metadata when known.
    inBackground(this, [dir = launch.workingDirectory] { return worktree::repositoryRoot(dir); },
                 [this, sessionId](const QString& repo) {
                     DaemonSession* s = m_sessions.value(sessionId, nullptr);
                     if (s && !repo.isEmpty()) s->meta[QStringLiteral("repoRoot")] = repo;
                 });
    return session;
}

void DaemonServer::handleSplitOrSpawn(IpcConnection* conn, const QJsonObject& r, const QString& paneId,
                                      const QString& workerKey, const QString& callerPane,
                                      const DaemonSession* callerSession) {
    auto rollbackWorker = [this, workerKey] {
        if (workerKey.isEmpty()) return;
        const QString tid = workerKey.section(QLatin1Char(' '), 0, 0);
        const QString wid = workerKey.section(QLatin1Char(' '), 1, 1);
        if (!m_tasks.contains(tid)) return;
        taskboard::Task& t = m_tasks[tid];
        t.workers.removeIf([&](const taskboard::Worker& x) { return x.id == wid; });
        saveTask(t);
    };
    auto failAndRollback = [&](const QString& msg, bool noWindow = false) {
        rollbackWorker();
        if (conn && !conn->closed()) conn->reply(ipcFail(msg, noWindow));
    };

    const QString dir = r.value(QStringLiteral("direction")).toString();
    // new_tab_title (the queue's first worker, from task_spawn only): no pane
    // to split; the window opens the pane as a background tab of its own.
    // Gated here rather than left to the window's own checks: never from a
    // sandboxed caller, and only for a task's worker (workerKey).
    const bool newTab = paneId.isEmpty() && !r.contains(QStringLiteral("pane_id")) &&
                        r.value(QStringLiteral("new_tab_title")).isString() && !(conn && conn->restricted()) &&
                        !workerKey.isEmpty();
    if ((!newTab && !isUuid(paneId)) ||
        (dir != QLatin1String("right") && dir != QLatin1String("horizontal") && dir != QLatin1String("down") &&
         dir != QLatin1String("vertical"))) {
        return failAndRollback(QStringLiteral("Invalid arguments for command: pane_split"));
    }

    QString cwd;
    if (r.contains(QStringLiteral("cwd"))) {
        cwd = validatedDirectory(r.value(QStringLiteral("cwd")).toString());
        if (cwd.isEmpty()) return failAndRollback(QStringLiteral("Invalid arguments for command: pane_split"));
    }
    // worktree_repo: the repository a worktree is made in, pinned by the
    // queue (its root) in place of the source pane's folder, which a
    // sandboxed worker beside it chooses (it can cd into a repository of its
    // own, with hooks git would run here, outside the sandbox). Honored only
    // from a caller outside any sandbox, and never passed on from one.
    const bool sandboxedCaller = (conn && conn->restricted()) || (callerSession && callerSession->isSandboxed());
    QString pinnedRepo;
    if (!sandboxedCaller && r.contains(QStringLiteral("worktree_repo"))) {
        pinnedRepo = validatedDirectory(r.value(QStringLiteral("worktree_repo")).toString());
        if (pinnedRepo.isEmpty()) return failAndRollback(QStringLiteral("Invalid arguments for command: pane_split"));
    }
    QStringList argv;
    if (r.contains(QStringLiteral("command"))) {
        const QJsonArray a = r.value(QStringLiteral("command")).toArray();
        if (a.isEmpty() || a.size() > 256) {
            return failAndRollback(QStringLiteral("Invalid arguments for command: pane_split"));
        }
        for (const QJsonValue& v : a) {
            if (v.toString().size() > 32768) {
                return failAndRollback(QStringLiteral("Invalid arguments for command: pane_split"));
            }
            argv << v.toString();
        }
    }
    const QString branch = r.value(QStringLiteral("worktree")).toString();
    if (r.contains(QStringLiteral("worktree")) && !worktree::isValidBranchName(branch)) {
        return failAndRollback(QStringLiteral("Invalid arguments for command: pane_split"));
    }

    DaemonSession* source = newTab ? nullptr : findSessionByPaneId(paneId);
    if (!newTab && (!source || source->exited)) {
        return failAndRollback(QStringLiteral("Pane not found"));
    }

    // replaces: the pane the new one stands in for, which gives up its name
    // to it (as an exited pane does; panenames::holderOf).
    const QString replaces = sandboxedCaller ? QString() : r.value(QStringLiteral("replaces")).toString();
    QString name;
    if (r.contains(QStringLiteral("name"))) {
        QString err;
        name = panenames::normalized(r.value(QStringLiteral("name")).toString(), &err);
        if (name.isNull()) return failAndRollback(err);
        const QList<panenames::Pane> dir = paneDirectory(nullptr, nullptr);
        if (const QString holder = panenames::holderOf(name, dir, {}, replaces); !holder.isEmpty())
            return failAndRollback(panenames::takenMessage(name, holder, dir));
    }

    QString parent;
    if (r.value(QStringLiteral("report")).toBool()) {
        parent = callerPane;
        if (parent.isEmpty()) {
            return failAndRollback(QStringLiteral("report needs the request to come from inside a Cortland pane"));
        }
    }

    // `headless`: the new session gets no pane even with a window attached;
    // it is listed in the window's Agents inbox and opens in a pane on request.
    const bool headless = r.value(QStringLiteral("headless")).toBool(false);

    // With a window attached AND the source pane attached to it, forward the
    // visual split to the window so QML builds the split layout; intercept the
    // response to bind task worker + parentOf state inside cortlandd.
    DaemonClient* newTabWin = nullptr;
    if (newTab) {
        newTabWin = localWindowClient();
        if (!newTabWin) newTabWin = activeWindowClient(true);
        if (headless || !newTabWin) return failAndRollback(QStringLiteral("No window attached"), !newTabWin);
    }
    if (DaemonClient* targetWin = newTab ? newTabWin : headless ? nullptr : windowForSession(source)) {
        QJsonObject fwd = r;
        fwd[QStringLiteral("action")] = QStringLiteral("pane_split");
        if (!newTab) fwd[QStringLiteral("pane_id")] = paneId;
        if (pinnedRepo.isEmpty()) fwd.remove(QStringLiteral("worktree_repo"));
        else fwd[QStringLiteral("worktree_repo")] = pinnedRepo;
        if (replaces.isEmpty()) fwd.remove(QStringLiteral("replaces"));
        // Strip report so Automation doesn't duplicate daemon-owned parentOf;
        // daemon records parentOf + worker binding upon ForwardResponse.
        fwd.remove(QStringLiteral("report"));
        // The queue's own panes are told by a token should the start fail
        // with the pane open; never one the request names.
        fwd.remove(QStringLiteral("spawn_token"));
        QString token;
        if (const auto t = m_tasks.constFind(workerKey.section(QLatin1Char(' '), 0, 0));
            t != m_tasks.cend() && isQueueLead(t->leadPane)) {
            token = QUuid::createUuid().toString(QUuid::WithoutBraces);
            fwd[QStringLiteral("spawn_token")] = token;
        }
        QPointer<IpcConnection> cptr(conn);
        forwardToWindow(conn, fwd, callerPane, [this, cptr, workerKey, parent, rollbackWorker, name, replaces, token](const QJsonObject& resp) {
            if (!resp.value(QStringLiteral("ok")).toBool()) {
                queueSpawnFailed(token);  // before anything it runs on goes
                rollbackWorker();
                if (cptr && !cptr->closed()) cptr->reply(resp);
                return;
            }
            QJsonObject out = resp;
            QJsonObject res = out.value(QStringLiteral("result")).toObject();
            QJsonObject paneObj = res.value(QStringLiteral("pane")).toObject();
            const QString newPaneId = paneObj.value(QStringLiteral("pane_id")).toString();
            if (!newPaneId.isEmpty()) releaseName(name, replaces, newPaneId);
            if (!parent.isEmpty() && !newPaneId.isEmpty()) m_parentOf.insert(newPaneId, parent);
            if (!workerKey.isEmpty()) {
                const QString tid = workerKey.section(QLatin1Char(' '), 0, 0);
                const QString wid = workerKey.section(QLatin1Char(' '), 1, 1);
                taskboard::Task* t = m_tasks.contains(tid) ? &m_tasks[tid] : nullptr;
                taskboard::Worker* w = t ? t->worker(wid) : nullptr;
                if (t && w && !newPaneId.isEmpty()) {
                    w->paneId = newPaneId;
                    w->status = QStringLiteral("working");
                    saveTask(*t);
                    takeUpTurns();  // a queue worker's checks are ours from here
                    paneObj[QStringLiteral("worker")] = w->id;
                    paneObj[QStringLiteral("task")] = t->id;
                    res[QStringLiteral("pane")] = paneObj;
                    out[QStringLiteral("result")] = res;
                } else {
                    rollbackWorker();
                }
            } else if (!parent.isEmpty()) {
                pushTaskChange(nullptr);
            }
            if (cptr && !cptr->closed()) cptr->reply(out);
        }, targetWin);
        return;
    }

    // Headless spawn (no window attached, or source session is headless):
    QString from = source->currentCwd();
    QString worktreeRepo;
    bool sandboxed = r.contains(QStringLiteral("sandbox"))
                         ? r.value(QStringLiteral("sandbox")).toBool()
                         : (m_config ? m_config->sandboxEnabled() : false);
    bool sandboxAllowNetwork = r.contains(QStringLiteral("sandbox_network"))
                                   ? r.value(QStringLiteral("sandbox_network")).toBool()
                                   : (m_config ? m_config->sandboxAllowNetwork() : true);
    QVariantMap sandboxConfine;

    if (conn->restricted() || (callerSession && callerSession->isSandboxed())) {
        sandboxed = true;
        if (!callerSession || !callerSession->sandboxAllowNetwork()) sandboxAllowNetwork = false;
        if (const auto hosts = callerSession ? callerSession->sandboxHosts() : std::nullopt)
            sandboxConfine[QStringLiteral("hostsAtMost")] = *hosts;
    }

    if (conn->restricted()) {
        if (!callerSession || !mayDrive(conn, source, callerSession)) {
            return failAndRollback(QString::fromLatin1(kSandboxRefusal));
        }
        QString err;
        cwd = confinedDirectory(callerSession, cwd, from, &err);
        if (cwd.isEmpty()) return failAndRollback(err);
        from = cwd;
        if (!source->sandboxRoot().isEmpty()) {
            sandboxConfine[QStringLiteral("root")] = source->sandboxRoot();
            const QString gcd = source->meta.value(QStringLiteral("sandboxGitCommonDir")).toString();
            if (!gcd.isEmpty()) sandboxConfine[QStringLiteral("gitCommonDir")] = gcd;
        }
        if (r.contains(QStringLiteral("worktree"))) {
            if (callerSession->sandboxRoot().isEmpty()) {
                return failAndRollback(QStringLiteral("A sandboxed pane without a workspace can't open a worktree"));
            }
            if (!callerSession->sandboxGitConfigProtected()) {
                return failAndRollback(QStringLiteral(
                    "A worktree can be opened from a sandboxed pane only in the repository it was started in"));
            }
            worktreeRepo = callerSession->sandboxRoot();
        }
    }
    // Beside a sandboxed pane, whoever asks: never in the folder it's in,
    // which its agent chooses (a repository of its own, with hooks git would
    // run out here), but in its workspace, and only where the sandbox
    // couldn't write the git config.
    QString sandboxRepo = worktreeRepo;
    if (r.contains(QStringLiteral("worktree")) && worktreeRepo.isEmpty() && pinnedRepo.isEmpty() &&
        source->isSandboxed()) {
        if (source->sandboxRoot().isEmpty() || !source->sandboxGitConfigProtected()) {
            return failAndRollback(QStringLiteral(
                "A worktree can be opened beside a sandboxed pane only if that pane was started in a git repository"));
        }
        sandboxRepo = source->sandboxRoot();
    }

    const QString sourceDir = (!from.isEmpty() && from != QLatin1String("~")) ? from : QString();
    // A queue worker's (see task_spawn); never from a sandboxed caller, as
    // in the window (Automation::sandboxOptions): a pane's env could
    // otherwise reach past its sandbox (LD_PRELOAD on the launcher, say).
    QStringList extraEnv;
    SpawnExtras extras{};
    if (!conn->restricted() && !(callerSession && callerSession->isSandboxed())) {
        for (const QJsonValue& v : r.value(QStringLiteral("env")).toArray()) {
            if (const QString e = v.toString(); e.indexOf(QLatin1Char('=')) > 0 && e.size() < 4096) extraEnv << e;
        }
        extras.trustWorkspace = r.value(QStringLiteral("sandbox_trust")).toBool();
        for (const QJsonValue& v : r.value(QStringLiteral("sandbox_ro")).toArray())
            if (v.toString().startsWith(QLatin1Char('/'))) extras.extraRo << QDir::cleanPath(v.toString());
        for (const QJsonValue& v : r.value(QStringLiteral("sandbox_rw")).toArray())
            if (v.toString().startsWith(QLatin1Char('/'))) extras.extraRw << QDir::cleanPath(v.toString());
    }
    auto finishHeadless = [this, conn = QPointer<IpcConnection>(conn), argv, name, replaces, extraEnv, extras, parent, workerKey,
                           sandboxed, sandboxAllowNetwork, branch, rollbackWorker, headless](const QString& finalCwd,
                                                                                   const QVariantMap& confine) {
        if (!conn || conn->closed()) {
            rollbackWorker();
            return;
        }
        QStringList taken;
        for (const DaemonSession* s : orderedSessions()) taken << s->paneId();
        const QString newPaneId = panenames::newPaneId(taken);
        QString spawnErr;
        DaemonSession* created =
            spawnHeadlessSession(newPaneId, finalCwd, argv, name, extraEnv, sandboxed, sandboxAllowNetwork, confine,
                                 branch, &spawnErr, extras);
        if (!created) {
            rollbackWorker();
            conn->reply(ipcFail(spawnErr.isEmpty() ? QStringLiteral("Failed to spawn headless session") : spawnErr));
            return;
        }
        releaseName(name, replaces, newPaneId);
        if (!parent.isEmpty()) m_parentOf.insert(newPaneId, parent);
        created->paneless = true;
        if (headless) {
            // Asked for no pane: windows list it in the Agents inbox (not as
            // a session to reopen as a tab) until one opens it.
            created->meta[QStringLiteral("headless")] = true;
            pushStateEvent({{QStringLiteral("kind"), QStringLiteral("session_opened")},
                            {QStringLiteral("sessionId"), created->id},
                            {QStringLiteral("paneId"), newPaneId},
                            {QStringLiteral("meta"), created->meta}});
        }
        if (!workerKey.isEmpty()) {
            const QString tid = workerKey.section(QLatin1Char(' '), 0, 0);
            const QString wid = workerKey.section(QLatin1Char(' '), 1, 1);
            taskboard::Task* t = m_tasks.contains(tid) ? &m_tasks[tid] : nullptr;
            taskboard::Worker* w = t ? t->worker(wid) : nullptr;
            if (t && w) {
                w->paneId = newPaneId;
                w->status = QStringLiteral("working");
                saveTask(*t);
            }
        } else if (!parent.isEmpty()) {
            pushTaskChange(nullptr);
        }
        QJsonObject info = sessionPaneInfo(created);
        if (headless) info[QStringLiteral("headless")] = true;
        conn->reply(ipcOk({{QStringLiteral("pane"), info}}));
    };

    if (r.contains(QStringLiteral("worktree"))) {
        const QString repoDir = !sandboxRepo.isEmpty() ? sandboxRepo
                              : !pinnedRepo.isEmpty()   ? pinnedRepo
                              : !sourceDir.isEmpty()    ? sourceDir
                              : !cwd.isEmpty()          ? cwd
                                                        : QDir::currentPath();
        const bool confine = !worktreeRepo.isEmpty();
        const worktree::Source trust = !sandboxRepo.isEmpty() ? worktree::Source::SandboxWritable
                                     : !pinnedRepo.isEmpty()  ? worktree::Source::UntrustedBranch
                                                              : worktree::Source::Trusted;
        inBackground(
            this,
            [branch, repoDir, confine, trust]() -> worktree::Result<QString> {
                QString expected;
                if (confine) {
                    const QString root = worktree::repositoryRoot(repoDir);
                    if (root.isEmpty()) return worktree::Result<QString>::fail(QStringLiteral("Not a git repository"));
                    expected = worktree::pathForBranch(branch, root);
                }
                worktree::Result<QString> res = worktree::ensure(branch, repoDir, trust);
                if (confine && res.value) {
                    const QString got = QFileInfo(*res.value).canonicalFilePath();
                    if (got.isEmpty() || got != QFileInfo(expected).canonicalFilePath()) {
                        return worktree::Result<QString>::fail(
                            QStringLiteral("Branch '%1' is checked out at %2, outside where a sandboxed pane "
                                           "may open a worktree (%3)")
                                .arg(branch, *res.value, expected));
                    }
                    res.value = got;
                }
                return res;
            },
            [finishHeadless, conn = QPointer<IpcConnection>(conn), rollbackWorker, confine,
             sandboxConfine](const worktree::Result<QString>& res) mutable {
                if (!res.value) {
                    rollbackWorker();
                    if (conn && !conn->closed()) conn->reply(ipcFail(res.error));
                    return;
                }
                QVariantMap c = sandboxConfine;
                if (confine) {
                    c.remove(QStringLiteral("gitCommonDir"));
                    c[QStringLiteral("root")] = *res.value;
                }
                finishHeadless(*res.value, c);
            });
        return;
    }

    finishHeadless(cwd.isEmpty() ? sourceDir : cwd, sandboxConfine);
}

// --- Worktree commands ------------------------------------------------------

void DaemonServer::handleWorktree(IpcConnection* conn, const QString& action, const QJsonObject& r,
                                  const QString& /*callerPane*/, const DaemonSession* callerSession) {
    auto invalid = [&] { conn->reply(ipcFail(QStringLiteral("Invalid arguments for command: %1").arg(action))); };
    const bool restricted = conn && conn->restricted();

    QString dir;
    if (r.contains(QStringLiteral("cwd"))) {
        dir = validatedDirectory(r.value(QStringLiteral("cwd")).toString());
        if (dir.isEmpty()) return invalid();
    } else if (const DaemonSession* s = restricted ? callerSession : findSessionByPaneId(m_focusedPaneId)) {
        dir = s->currentCwd();
        // The focused pane's: a sandboxed one's workspace, not the folder its
        // agent is in (see handleSplitOrSpawn).
        if (!restricted && s->isSandboxed()) {
            if (s->sandboxRoot().isEmpty() || !s->sandboxGitConfigProtected()) {
                conn->reply(ipcFail(QStringLiteral(
                    "The focused pane is sandboxed and wasn't started in a git repository: name one with --cwd")));
                return;
            }
            dir = s->sandboxRoot();
        }
    }

    if (restricted) {
        QString err;
        dir = (callerSession && !callerSession->sandboxRoot().isEmpty())
                  ? confinedDirectory(callerSession, dir, {}, &err)
                  : QString();
        if (dir.isEmpty()) {
            conn->reply(ipcFail(err.isEmpty() ? QString::fromLatin1(kSandboxRefusal) : err));
            return;
        }
        if (!callerSession->sandboxGitConfigProtected()) {
            conn->reply(ipcFail(QStringLiteral(
                "Worktrees can be listed from a sandboxed pane only in the repository it was started in")));
            return;
        }
        dir = callerSession->sandboxRoot();
    }
    if (dir.isEmpty()) dir = QDir::currentPath();

    QPointer<IpcConnection> cptr(conn);
    if (action == QLatin1String("worktree_list")) {
        inBackground(this, [dir] { return worktree::list(dir); },
                     [cptr](const worktree::Result<QList<worktree::Info>>& res) {
                         if (!cptr || cptr->closed()) return;
                         if (!res.value) {
                             cptr->reply(ipcFail(res.error));
                             return;
                         }
                         QJsonArray list;
                         for (const worktree::Info& i : *res.value) {
                             QJsonObject o{
                                 {QStringLiteral("path"), i.path},
                                 {QStringLiteral("detached"), i.detached},
                                 {QStringLiteral("locked"), i.locked},
                                 {QStringLiteral("bare"), i.bare},
                             };
                             if (!i.branch.isEmpty()) o[QStringLiteral("branch")] = i.branch;
                             if (!i.head.isEmpty()) o[QStringLiteral("head")] = i.head;
                             list.append(o);
                         }
                         cptr->reply(ipcOk({{QStringLiteral("worktrees"), list}}));
                     });
        return;
    }

    if (action == QLatin1String("worktree_remove")) {
        const QString branch = r.value(QStringLiteral("worktree")).toString();
        if (!worktree::isValidBranchName(branch)) return invalid();
        const bool force = r.value(QStringLiteral("force")).toBool(false);
        inBackground(this,
                     [branch, dir, force] {
                         const auto res = worktree::remove(branch, dir, force);
                         QString log;
                         agytrust::forgetGone(&log);
                         if (!log.isEmpty()) qInfo("cortlandd: %s", qPrintable(log));
                         return res;
                     },
                     [cptr](const worktree::Result<QString>& res) {
                         if (cptr && !cptr->closed()) cptr->reply(res.value ? ipcOk() : ipcFail(res.error));
                     });
        return;
    }

    inBackground(this, [dir] { return worktree::prune(dir); }, [cptr](const worktree::Result<QString>& res) {
        if (cptr && !cptr->closed()) {
            cptr->reply(res.value ? ipcOk({{QStringLiteral("text"), *res.value}}) : ipcFail(res.error));
        }
    });
}

// --- Headless pane_read & wait_output ---------------------------------------

void DaemonServer::handlePaneRead(IpcConnection* conn, const QJsonObject& r, const QString& paneId,
                                  const QString& callerPane, const DaemonSession* callerSession) {
    const QString source = r.contains(QStringLiteral("source")) ? r.value(QStringLiteral("source")).toString()
                                                                : QStringLiteral("visible");
    const QString format = r.contains(QStringLiteral("format")) ? r.value(QStringLiteral("format")).toString()
                                                                : QStringLiteral("text");
    const int lines = r.contains(QStringLiteral("lines")) ? r.value(QStringLiteral("lines")).toInt() : 0;
    const QString since = r.value(QStringLiteral("since")).toString();
    if (!isUuid(paneId) || (source != QLatin1String("visible") && source != QLatin1String("recent")) ||
        (format != QLatin1String("text") && format != QLatin1String("json")) ||
        (r.contains(QStringLiteral("lines")) && (lines < 1 || lines > 10000)) || since.size() > 128) {
        conn->reply(ipcFail(QStringLiteral("Invalid arguments for command: pane_read")));
        return;
    }
    DaemonSession* s = findSessionByPaneId(paneId);
    if (!s) return readExitedPane(conn, r, paneId, callerPane, callerSession, QStringLiteral("Terminal pane not found"));
    if (conn->restricted() && !mayDrive(conn, s, callerSession)) {
        conn->reply(ipcFail(QStringLiteral("Not allowed from a sandboxed pane: pane_read")));
        return;
    }
    if (DaemonClient* targetWin = windowForSession(s, /*preferSizeOwner=*/true)) {
        forwardToWindow(conn, r, callerPane, {}, targetWin);
        return;
    }

    const QByteArray replay = s->replay.snapshot();
    if (format == QLatin1String("json")) {
        QJsonArray list;
        for (const headlessvt::CommandRecord& rec : headlessvt::commandRecords(replay, lines)) {
            list.append(QJsonObject{
                {QStringLiteral("command"), rec.command},
                {QStringLiteral("exit_code"), rec.exitCode},
                {QStringLiteral("output"), rec.output},
            });
        }
        conn->reply(ipcOk({{QStringLiteral("commands"), list}}));
        return;
    }
    if (source == QLatin1String("recent")) {
        const QString gen = s->initialPid > 0 ? QString::number(s->initialPid) : s->id;
        const headlessvt::RecentRead read =
            headlessvt::readRecent(replay, s->totalOutputBytes, gen, s->lastCols, s->lastRows, lines, since);
        QJsonObject result{{QStringLiteral("text"), read.text}, {QStringLiteral("cursor"), read.cursor}};
        if (read.truncated) result[QStringLiteral("truncated")] = true;
        conn->reply(ipcOk(result));
        return;
    }
    conn->reply(ipcOk({{QStringLiteral("text"), headlessvt::readVisible(replay, s->lastCols, s->lastRows, lines)}}));
}

void DaemonServer::readExitedPane(IpcConnection* conn, QJsonObject r, const QString& target, const QString& callerPane,
                                  const DaemonSession* callerSession, const QString& notFound) {
    // One that ended with no window showing it is kept here.
    QList<panenames::Pane> kept;
    for (const DaemonSession* s : orderedSessions()) {
        if (!s->exited || !maySee(conn, s, callerSession)) continue;
        const taskboard::Worker* w = nullptr;
        taskOfWorkerConst(s->paneId(), &w);
        kept << panenames::Pane{s->paneId(), s->name(), {}, {}, w ? w->id : QString(), true};
    }
    if (const QString id = panenames::resolve(target, kept, nullptr); !id.isEmpty()) {
        r[QStringLiteral("pane_id")] = id;
        return handlePaneRead(conn, r, id, callerPane, callerSession);
    }

    // One that ended on screen is forgotten here, and only its window has the
    // text. Nothing here says which, so each is asked in turn; the window
    // checks what a sandboxed caller may read.
    r[QStringLiteral("pane_id")] = target;
    r[QStringLiteral("exited")] = true;
    auto windows = std::make_shared<QList<QPointer<DaemonClient>>>();
    for (const WindowAttachment& w : std::as_const(m_windows))
        if (w.acked && w.client) *windows << w.client;
    QString error = notFound;
    // By name, a sandboxed caller isn't told that there is such a pane.
    if (conn->restricted() && isUuid(target) && !windows->isEmpty())
        error = QStringLiteral("Not allowed from a sandboxed pane: pane_read");
    auto next = std::make_shared<std::function<void()>>();
    *next = [this, c = QPointer<IpcConnection>(conn), r, callerPane, error, windows,
             weak = std::weak_ptr<std::function<void()>>(next)] {
        if (!c || c->closed()) return;
        while (!m_shuttingDown && !windows->isEmpty()) {
            DaemonClient* window = windows->takeFirst();
            if (!window || window->isClosed()) continue;
            return forwardToWindow(c, r, callerPane, [c, again = weak.lock()](const QJsonObject& resp) {
                if (!c || c->closed()) return;
                if (resp.value(QStringLiteral("ok")).toBool()) c->reply(resp);
                else if (again) (*again)();
            }, window);
        }
        c->reply(ipcFail(error));
    };
    (*next)();
}

void DaemonServer::handleWaitOutput(IpcConnection* conn, const QJsonObject& r, const QString& paneId,
                                    const QString& callerPane, const DaemonSession* callerSession) {
    const QString match = r.value(QStringLiteral("match")).toString();
    int t = 30000;
    if (r.contains(QStringLiteral("timeout_ms"))) {
        if (!r.value(QStringLiteral("timeout_ms")).isDouble()) {
            conn->reply(ipcFail(QStringLiteral("Invalid arguments for command: wait_output")));
            return;
        }
        t = r.value(QStringLiteral("timeout_ms")).toInt(-1);
    }
    if (!isUuid(paneId) || match.isEmpty() || match.size() > 16384 || t < 1 || t > 3600000) {
        conn->reply(ipcFail(QStringLiteral("Invalid arguments for command: wait_output")));
        return;
    }
    DaemonSession* s = findSessionByPaneId(paneId);
    if (!s || s->exited) {
        conn->reply(ipcFail(QStringLiteral("Terminal pane not found")));
        return;
    }
    if (conn->restricted() && !mayDrive(conn, s, callerSession)) {
        conn->reply(ipcFail(QStringLiteral("Not allowed from a sandboxed pane: wait_output")));
        return;
    }
    if (DaemonClient* targetWin = windowForSession(s, /*preferSizeOwner=*/true)) {
        forwardToWindow(conn, r, callerPane, {}, targetWin);
        return;
    }

    const QByteArray replay = s->replay.snapshot();
    if (headlessvt::outputContains(replay, s->lastCols, s->lastRows, match)) {
        conn->reply(ipcOk({{QStringLiteral("matched"), true}}));
        return;
    }
    const QString initialTranscript = StreamScanner::transcript(QString::fromUtf8(replay));
    const QString carry = initialTranscript.right(match.size() - 1);

    auto* timer = new QTimer(this);
    timer->setSingleShot(true);
    QPointer<IpcConnection> cptr(conn);
    connect(timer, &QTimer::timeout, this, [this, cptr, timer] {
        for (int i = m_outputWaiters.size() - 1; i >= 0; --i) {
            if (m_outputWaiters[i].timer == timer) m_outputWaiters.removeAt(i);
        }
        timer->deleteLater();
        if (cptr && !cptr->closed()) cptr->reply(ipcOk({{QStringLiteral("matched"), false}}));
    });
    m_outputWaiters << OutputWaiter{conn, s->id, match, carry, timer};
    timer->start(t);
}

void DaemonServer::checkOutputWaiters(const QString& sessionId, const QByteArray& chunk) {
    if (m_outputWaiters.isEmpty() || chunk.isEmpty()) return;
    QString decoded;
    bool decodedReady = false;
    for (int i = m_outputWaiters.size() - 1; i >= 0; --i) {
        OutputWaiter& w = m_outputWaiters[i];
        if (w.sessionId != sessionId) continue;
        if (!w.connection || w.connection->closed()) {
            if (w.timer) {
                w.timer->stop();
                w.timer->deleteLater();
            }
            m_outputWaiters.removeAt(i);
            continue;
        }
        if (!decodedReady) {
            decoded = StreamScanner::transcript(QString::fromUtf8(chunk));
            decodedReady = true;
        }
        const QString text = w.carry + decoded;
        if (text.contains(w.match)) {
            QPointer<IpcConnection> conn = w.connection;
            QPointer<QTimer> timer = w.timer;
            m_outputWaiters.removeAt(i);
            if (timer) {
                timer->stop();
                timer->deleteLater();
            }
            if (conn && !conn->closed()) conn->reply(ipcOk({{QStringLiteral("matched"), true}}));
        } else {
            w.carry = text.right(w.match.size() - 1);
        }
    }
}

void DaemonServer::resolveOutputWaitersOnClose(const QString& sessionId) {
    for (int i = m_outputWaiters.size() - 1; i >= 0; --i) {
        if (m_outputWaiters[i].sessionId != sessionId) continue;
        QPointer<IpcConnection> conn = m_outputWaiters[i].connection;
        QPointer<QTimer> timer = m_outputWaiters[i].timer;
        m_outputWaiters.removeAt(i);
        if (timer) {
            timer->stop();
            timer->deleteLater();
        }
        if (conn && !conn->closed()) conn->reply(ipcFail(QStringLiteral("Pane closed while waiting")));
    }
}

void DaemonServer::failAllWaiters(const QString& error) {
    const auto statusWaiters = m_statusWaiters;
    m_statusWaiters.clear();
    for (const StatusWaiter& w : statusWaiters) {
        if (w.timer) {
            w.timer->stop();
            w.timer->deleteLater();
        }
        if (w.connection && !w.connection->closed()) w.connection->reply(ipcFail(error));
    }

    const auto outputWaiters = m_outputWaiters;
    m_outputWaiters.clear();
    for (const OutputWaiter& w : outputWaiters) {
        if (w.timer) {
            w.timer->stop();
            w.timer->deleteLater();
        }
        if (w.connection && !w.connection->closed()) w.connection->reply(ipcFail(error));
    }

    const auto childWaiters = m_childWaiters;
    m_childWaiters.clear();
    for (const ChildWaiter& w : childWaiters) {
        if (w.timer) {
            w.timer->stop();
            w.timer->deleteLater();
        }
        if (w.connection && !w.connection->closed()) w.connection->reply(ipcFail(error));
    }
}

// --- Serialization for window sync & takeover handoff -----------------------

QJsonObject DaemonServer::serializeTasksSnapshot() const {
    QJsonArray tasks;
    for (auto it = m_tasks.cbegin(); it != m_tasks.cend(); ++it) tasks.append(taskboard::toJson(it.value()));
    QJsonObject parentOf;
    for (auto it = m_parentOf.cbegin(); it != m_parentOf.cend(); ++it) parentOf[it.key()] = it.value();
    return {
        {QStringLiteral("tasks"), tasks},
        {QStringLiteral("parentOf"), parentOf},
    };
}

QJsonObject DaemonServer::serializeHandoffState() const {
    QJsonObject obj = serializeTasksSnapshot();
    QJsonObject childEvents;
    for (auto it = m_childEvents.cbegin(); it != m_childEvents.cend(); ++it) {
        QJsonArray arr;
        for (const QJsonObject& ev : it.value()) arr.append(ev);
        childEvents[it.key()] = arr;
    }
    obj[QStringLiteral("childEvents")] = childEvents;
    QJsonArray evicted;
    for (const EvictedTask& e : m_evictedTasks) {
        evicted.append(QJsonObject{{QStringLiteral("id"), e.id},
                                   {QStringLiteral("file"), e.file},
                                   {QStringLiteral("lead"), e.leadPane},
                                   {QStringLiteral("workerIds"), QJsonArray::fromStringList(e.workerIds)},
                                   {QStringLiteral("workerPanes"), QJsonArray::fromStringList(e.workerPanes)}});
    }
    obj[QStringLiteral("evictedTasks")] = evicted;

    QJsonObject outbox;
    for (auto it = m_outbox.cbegin(); it != m_outbox.cend(); ++it) {
        QJsonArray mails;
        for (const OutMail& m : it.value()) {
            QJsonObject o{{QStringLiteral("envelope"), m.envelope}};
            if (!m.tag.root.isEmpty()) {
                o[QStringLiteral("root")] = m.tag.root;
                o[QStringLiteral("item")] = m.tag.item;
                o[QStringLiteral("kind")] = m.tag.kind;
                if (!m.tag.stamp.isEmpty()) o[QStringLiteral("stamp")] = m.tag.stamp;
            }
            // Typed, but not confirmed: the next cortlandd never types it again.
            if (m.typed()) o[QStringLiteral("typed")] = true;
            // Enter is out on the mail before it: the next one waits for that.
            if (m.stage == OutMail::Clearing) {
                o[QStringLiteral("clearing")] = m.stageMs;
                if (m.started) o[QStringLiteral("started")] = true;
                if (m.whileWaiting) o[QStringLiteral("whileWaiting")] = true;
            }
            if (!m.event.isEmpty()) o[QStringLiteral("event")] = m.event;
            mails.append(o);
        }
        outbox[it.key()] = mails;
    }
    obj[QStringLiteral("outbox")] = outbox;
    if (const QJsonObject checks = serializeChecks(); !checks.isEmpty()) obj[QStringLiteral("checks")] = checks;
    if (const QJsonObject risk = serializeRisk(); !risk.isEmpty()) obj[QStringLiteral("risk")] = risk;
    if (!m_windowEnv.isEmpty()) obj[QStringLiteral("windowEnv")] = QJsonArray::fromStringList(m_windowEnv);
    // Step 4b: daemon-owned window state that must survive --takeover.
    if (!m_remoteApprovalMode.isEmpty()) obj[QStringLiteral("remoteApprovalMode")] = m_remoteApprovalMode;
    if (!m_remoteSandboxApprovalMode.isEmpty())
        obj[QStringLiteral("remoteSandboxApprovalMode")] = m_remoteSandboxApprovalMode;
    if (!m_focusedPaneId.isEmpty()) obj[QStringLiteral("focusedPaneId")] = m_focusedPaneId;
    if (!m_lastActiveWindowToken.isEmpty()) obj[QStringLiteral("lastActiveWindowToken")] = m_lastActiveWindowToken;
    if (!m_tabLayouts.isEmpty()) obj[QStringLiteral("tabLayouts")] = tabLayoutsJson();
    // Proof from panes that aren't task workers (a worker's travels in `tasks`).
    if (!m_paneProofs.isEmpty()) {
        QJsonObject proofs;
        for (auto it = m_paneProofs.cbegin(); it != m_paneProofs.cend(); ++it) proofs[it.key()] = it.value();
        obj[QStringLiteral("paneProofs")] = proofs;
    }
    if (!m_keptProofs.isEmpty()) obj[QStringLiteral("keptProofs")] = keptproof::toJson(m_keptProofs);
    // Who sent them, for Run again once their panes are gone.
    if (m_proofAgain)
        if (const QJsonArray senders = m_proofAgain->save(); !senders.isEmpty()) obj[QStringLiteral("proofSenders")] = senders;
    return obj;
}

void DaemonServer::applyHandoffState(const QJsonObject& state, bool onlyIfEmpty) {
    if (state.isEmpty()) return;
    const bool loadTasks = !onlyIfEmpty || m_tasks.isEmpty();
    if (loadTasks && state.value(QStringLiteral("tasks")).isArray()) {
        for (const QJsonValue& v : state.value(QStringLiteral("tasks")).toArray()) {
            taskboard::Task t = taskboard::fromJson(v.toObject());
            if (t.id.isEmpty()) continue;
            abandonProofRuns(t);
            m_tasks.insert(t.id, t);
        }
    }
    if ((!onlyIfEmpty || m_parentOf.isEmpty()) && state.value(QStringLiteral("parentOf")).isObject()) {
        const QJsonObject po = state.value(QStringLiteral("parentOf")).toObject();
        for (auto it = po.constBegin(); it != po.constEnd(); ++it) {
            if (!it.value().toString().isEmpty()) m_parentOf.insert(it.key(), it.value().toString());
        }
    }
    if (!onlyIfEmpty) {
        for (const QJsonValue& v : state.value(QStringLiteral("evictedTasks")).toArray()) {
            const QJsonObject o = v.toObject();
            auto strings = [&](const char* key) {
                QStringList out;
                for (const QJsonValue& s : o.value(QLatin1String(key)).toArray()) out << s.toString();
                return out;
            };
            const QString id = o.value(QStringLiteral("id")).toString();
            if (!taskboard::isTaskId(id) || m_tasks.contains(id)) continue;
            m_evictedTasks << EvictedTask{id, o.value(QStringLiteral("file")).toString(),
                                          o.value(QStringLiteral("lead")).toString(), strings("workerIds"),
                                          strings("workerPanes")};
        }
        while (m_evictedTasks.size() > kMaxEvictedTasks) m_evictedTasks.removeFirst();
    }
    if (!onlyIfEmpty && state.value(QStringLiteral("childEvents")).isObject()) {
        const QJsonObject ce = state.value(QStringLiteral("childEvents")).toObject();
        for (auto it = ce.constBegin(); it != ce.constEnd(); ++it) {
            QList<QJsonObject> list;
            for (const QJsonValue& ev : it.value().toArray()) list << ev.toObject();
            if (!list.isEmpty()) m_childEvents.insert(it.key(), list);
        }
    }
    if (!onlyIfEmpty && state.value(QStringLiteral("paneProofs")).isObject()) {
        const QJsonObject proofs = state.value(QStringLiteral("paneProofs")).toObject();
        for (auto it = proofs.constBegin(); it != proofs.constEnd(); ++it) {
            if (it.key().isEmpty() || !it.value().isObject() || it.value().toObject().isEmpty()) continue;
            // The old cortlandd's checks died with it: what was still running
            // never finishes here.
            proof::Proof p = proof::stored(it.value().toObject());
            proof::abandonRuns(&p);
            m_paneProofs.insert(it.key(), proof::toJson(p));
        }
    }
    if (!onlyIfEmpty && state.value(QStringLiteral("proofSenders")).isArray()) {
        initChecks();
        m_proofAgain->restore(state.value(QStringLiteral("proofSenders")).toArray());
    }
    if (!onlyIfEmpty && state.value(QStringLiteral("keptProofs")).isArray()) {
        m_keptProofs = keptproof::fromJson(state.value(QStringLiteral("keptProofs")).toArray());
        // Its commands died with the old cortlandd, as a pane's do above.
        for (QJsonObject& e : m_keptProofs) {
            proof::Proof p = proof::stored(e.value(QStringLiteral("proof")).toObject());
            if (p.summary.isEmpty()) continue;
            proof::abandonRuns(&p);
            e[QStringLiteral("proof")] = proof::toJson(p);
        }
    }
    if (!onlyIfEmpty && state.value(QStringLiteral("outbox")).isObject()) {
        const QJsonObject ob = state.value(QStringLiteral("outbox")).toObject();
        for (auto it = ob.constBegin(); it != ob.constEnd(); ++it) {
            const QString pane = it.key();
            QList<OutMail> mails;
            for (const QJsonValue& mv : it.value().toArray()) {
                OutMail m;
                if (mv.isString()) {
                    m.envelope = mv.toString();  // an older cortlandd's: untagged
                } else {
                    const QJsonObject o = mv.toObject();
                    m.envelope = o.value(QStringLiteral("envelope")).toString();
                    m.event = o.value(QStringLiteral("event")).toObject();
                    m.tag = {o.value(QStringLiteral("root")).toString(), o.value(QStringLiteral("item")).toString(),
                             o.value(QStringLiteral("kind")).toString(), o.value(QStringLiteral("stamp")).toString()};
                    if (const DaemonSession* s = findSessionByPaneId(pane); s && o.contains(QStringLiteral("clearing"))) {
                        m.stage = OutMail::Clearing;
                        m.sessionId = s->id;
                        m.stageMs = qint64(o.value(QStringLiteral("clearing")).toInteger(0));
                        m.started = o.value(QStringLiteral("started")).toBool();
                        m.whileWaiting = o.value(QStringLiteral("whileWaiting")).toBool();
                    }
                    if (o.value(QStringLiteral("typed")).toBool()) {
                        // The old cortlandd typed it and never saw it taken: it
                        // may sit in the input box. Never typed again.
                        // (The pane's session came over marked as holding a
                        // draft: the handoff carries it.)
                        const MailTag tag = m.tag;
                        QTimer::singleShot(0, this, [this, pane, tag] {
                            mailOutcome(pane, tag, MailOutcome::Unconfirmed,
                                        QStringLiteral("Cortland restarted before the agent took it"));
                        });
                        continue;
                    }
                }
                if (!m.envelope.isEmpty()) mails << m;
            }
            if (!mails.isEmpty()) {
                m_outbox.insert(pane, mails);
                flushOutbox(pane);
            }
        }
    }
    if (state.value(QStringLiteral("windowEnv")).isArray()) {
        QStringList env;
        for (const QJsonValue& v : state.value(QStringLiteral("windowEnv")).toArray()) env << v.toString();
        if (!env.isEmpty()) m_windowEnv = env;
    }
    if (!onlyIfEmpty) {
        // Restore the daemon-owned approval mode before any window reattaches,
        // so the first reconnecting window cannot overwrite it (Step 4b).
        const QString mode = state.value(QStringLiteral("remoteApprovalMode")).toString();
        const QString sbMode = state.value(QStringLiteral("remoteSandboxApprovalMode")).toString();
        if (!mode.isEmpty()) m_remoteApprovalMode = mode;
        if (!sbMode.isEmpty()) m_remoteSandboxApprovalMode = sbMode;
        if (!mode.isEmpty() || !sbMode.isEmpty()) applyConfig();
        const QString focused = state.value(QStringLiteral("focusedPaneId")).toString();
        if (!focused.isEmpty()) m_focusedPaneId = focused;
        const QString lastActive = state.value(QStringLiteral("lastActiveWindowToken")).toString();
        if (!lastActive.isEmpty()) m_lastActiveWindowToken = lastActive;
        // Oldest first, so a session listed by two tabs stays with the newer.
        for (const QJsonValue& v : state.value(QStringLiteral("tabLayouts")).toArray()) {
            const QJsonObject layout = v.toObject();
            setTabLayout(layout.value(QStringLiteral("tabId")).toString(), layout,
                         layout.value(QStringLiteral("updatedAtMs")).toInteger());
        }
    }
}

void DaemonServer::reloadOpenTasksFromSessions() {
    QSet<QString> candidateDirs;
    for (const DaemonSession* s : m_sessions) {
        if (!s || s->exited) continue;
        const QString cwd = s->currentCwd();
        if (cwd.isEmpty()) continue;
        if (!s->repoRoot().isEmpty()) {
            candidateDirs.insert(taskboard::tasksDir(s->repoRoot(), cwd));
        }
        // Walk up from cwd (pure filesystem check, no git subprocess on daemon thread)
        // to find .cortland/tasks at cwd or the enclosing repository root.
        QDir walk(cwd);
        for (int depth = 0; depth < 16; ++depth) {
            const QString cand = taskboard::tasksDir({}, walk.absolutePath());
            if (QFileInfo(cand).isDir()) candidateDirs.insert(cand);
            if (QFileInfo::exists(walk.filePath(QStringLiteral(".git")))) break;
            if (!walk.cdUp()) break;
        }
    }
    bool added = false;
    for (const QString& dir : candidateDirs) {
        for (const taskboard::Task& t : taskboard::loadOpenTasks(dir)) {
            if (!taskboard::isTaskId(t.id) || m_tasks.contains(t.id)) continue;
            // A task file is only text in a folder some pane may have been
            // able to write. One whose sandboxed lead names an unsandboxed
            // worker would let the sandboxed side message or close a pane
            // outside the sandbox: not loaded. (An unsandboxed lead with
            // sandboxed workers is the usual delegate setup and reloads.)
            const DaemonSession* lead = t.leadPane.isEmpty() ? nullptr : findSessionByPaneId(t.leadPane);
            bool anyLive = lead != nullptr;
            bool mixed = false;
            for (const taskboard::Worker& w : t.workers) {
                const DaemonSession* ws = w.paneId.isEmpty() ? nullptr : findSessionByPaneId(w.paneId);
                if (!ws) continue;
                anyLive = true;
                if (lead && lead->isSandboxed() && !ws->isSandboxed()) mixed = true;
            }
            if (!anyLive) continue;
            if (mixed) {
                logMessage(QStringLiteral("cortlandd"),
                           QStringLiteral("not reloading task %1 from %2: its sandboxed lead names an "
                                          "unsandboxed worker")
                               .arg(t.id, dir));
                continue;
            }
            taskboard::Task loaded = t;
            abandonProofRuns(loaded);
            m_tasks.insert(t.id, loaded);
            for (const taskboard::Worker& w : t.workers) {
                if (!w.paneId.isEmpty() && !t.leadPane.isEmpty()) m_parentOf.insert(w.paneId, t.leadPane);
            }
            added = true;
        }
    }
    if (added) pushTasksState();
    queueLoadTaskRoots();
}

} // namespace cortlandd
