#include "sessionrecallmodel.h"

#include <QPointer>
#include <QProcess>
#include <QtConcurrent>

using namespace sessionrecall;

SessionRecallModel::SessionRecallModel(const QString& home, QObject* parent)
    : QObject(parent), m_index(home), m_titles(new SessionTitleQueue(m_index, Titler(), this)) {
    m_deepDelay.setSingleShot(true);
    m_deepDelay.setInterval(200);
    connect(&m_deepDelay, &QTimer::timeout, this, &SessionRecallModel::runDeepSearch);
    m_tailDelay.setSingleShot(true);
    m_tailDelay.setInterval(120);
    connect(&m_tailDelay, &QTimer::timeout, this, &SessionRecallModel::loadTail);
    // A Codex session titled by Ollama: show the new title in place.
    connect(m_titles, &SessionTitleQueue::titled, this, [this](const QString& logPath, const QString& title) {
        for (Record& r : m_records)
            if (r.logPath == logPath) r.generatedTitle = title;
        refilter();
    });
}

SessionRecallModel::~SessionRecallModel() = default;

void SessionRecallModel::setQuery(const QString& query) {
    if (query == m_query) return;
    m_query = query;
    emit queryChanged();
    refilter();
}

void SessionRecallModel::setDeep(bool deep) {
    if (deep == m_deep) return;
    m_deep = deep;
    emit deepChanged();
    refilter();
}

void SessionRecallModel::setAgentFilter(const QString& agent) {
    if (agent == m_agentFilter) return;
    m_agentFilter = agent;
    emit agentFilterChanged();
    refilter();
}

void SessionRecallModel::setLoading(bool loading) {
    if (loading == m_loading) return;
    m_loading = loading;
    emit loadingChanged();
}

void SessionRecallModel::reload() {
    const int generation = ++m_scanGeneration;
    setLoading(true);
    QPointer<SessionRecallModel> self(this);
    const SessionIndex index = m_index;
    QtConcurrent::run([index] { return index.scan(); })
        .then(this, [self, generation](const QList<Record>& records) {
            if (!self || generation != self->m_scanGeneration) return;
            // Logs changed, so an index built from the old ones is stale.
            if (records != self->m_records) self->m_deepIndex.reset();
            self->m_records = records;
            self->m_tailStale = true;
            self->setLoading(false);
            self->refilter();
        });
}

QString SessionRecallModel::relativeAge(const QDateTime& when, const QDateTime& now) {
    if (!when.isValid()) return {};
    const qint64 secs = std::max<qint64>(0, when.secsTo(now));
    if (secs < 60) return tr("just now");
    if (secs < 3600) return tr("%n minute(s) ago", "", int(secs / 60));
    if (secs < 86400) return tr("%n hour(s) ago", "", int(secs / 3600));
    if (secs < 7 * 86400) return tr("%n day(s) ago", "", int(secs / 86400));
    if (secs < 30 * 86400) return tr("%n week(s) ago", "", int(secs / (7 * 86400)));
    if (secs < 365 * 86400) return tr("%n month(s) ago", "", int(secs / (30 * 86400)));
    return tr("%n year(s) ago", "", int(secs / (365 * 86400)));
}

void SessionRecallModel::apply(const SessionIndex::Filtered& f) {
    m_shown = f.rows;
    m_footer = f.footer;
    const QDateTime now = QDateTime::currentDateTimeUtc();
    QVariantList rows;
    QList<Record> visible;
    for (const SessionIndex::Row& row : f.rows) {
        const Record& r = row.record;
        QStringList parts{agentName(r.agent)};
        if (!r.repo.isEmpty()) parts << r.repo;
        if (const QString age = relativeAge(r.activity(), now); !age.isEmpty()) parts << age;
        // A deep hit shows the matching line in place of agent, repo, and age.
        rows << QVariantMap{{"path", r.logPath},
                            {"title", r.displayTitle()},
                            {"lastMessage", r.lastMessage()},
                            {"subtitle", row.snippet.isEmpty() ? parts.join(QStringLiteral(" \u00b7 ")) : row.snippet},
                            {"agent", agentName(r.agent)}};
        visible << r;
    }
    m_rows = rows;
    emit rowsChanged();
    m_titles->enqueue(visible);
}

void SessionRecallModel::refilter() {
    if (m_deep && !m_query.trimmed().isEmpty()) {
        if (m_deepIndex) {
            // Deep search walks whole transcripts: wait for typing to pause,
            // then search on a worker; the current rows stand until then.
            m_deepDelay.start();
            return;
        }
        // No index yet: show the plain matches while it builds.
        apply(SessionIndex::filter(m_records, m_query, true, nullptr, agentFromName(m_agentFilter)));
        buildDeepIndex();
        return;
    }
    ++m_searchGeneration;  // a deep search still running is now stale
    m_deepDelay.stop();
    apply(SessionIndex::filter(m_records, m_query, false, nullptr, agentFromName(m_agentFilter)));
}

void SessionRecallModel::buildDeepIndex() {
    if (m_buildingIndex) return;
    m_buildingIndex = true;
    QPointer<SessionRecallModel> self(this);
    const QList<Record> records = m_records;
    QtConcurrent::run([records] { return std::make_shared<const deep::Index>(SessionIndex::buildDeepIndex(records)); })
        .then(this, [self](std::shared_ptr<const deep::Index> index) {
            if (!self) return;
            self->m_buildingIndex = false;
            self->m_deepIndex = index;
            if (self->m_deep) self->refilter();
        });
}

void SessionRecallModel::runDeepSearch() {
    if (!m_deepIndex || !m_deep) return;
    const int generation = ++m_searchGeneration;
    QPointer<SessionRecallModel> self(this);
    const QList<Record> records = m_records;
    const auto index = m_deepIndex;
    const QString query = m_query;
    const std::optional<Agent> agent = agentFromName(m_agentFilter);
    QtConcurrent::run([records, index, query, agent] {
        return SessionIndex::filter(records, query, true, index.get(), agent);
    }).then(this, [self, generation](const SessionIndex::Filtered& f) {
        if (!self || generation != self->m_searchGeneration) return;
        self->apply(f);
    });
}

void SessionRecallModel::resume(int row, const QString& fallbackCwd) {
    if (row < 0 || row >= m_shown.size()) return;
    const Record& r = m_shown[row].record;
    if (m_runningPane && !r.logPath.isEmpty()) {
        if (const QString pane = m_runningPane(r.logPath); !pane.isEmpty()) {
            emit showRequested(pane);
            return;
        }
    }
    const ResumeCommand c = SessionIndex::resumeCommand(r);
    if (c.argv.isEmpty()) return;  // an id that can't be resumed safely
    if (const QString why = m_whyNot ? m_whyNot(r) : QString(); !why.isEmpty()) {
        emit resumeRefused(why);
        return;
    }
    const QString cwd = c.workingDirectory.isEmpty() ? fallbackCwd : c.workingDirectory;
    if (r.agent != Agent::Claude) {
        emit resumeRequested(cwd, c.argv, QString());
        return;
    }
    // A Claude session still running in Claude's background daemon has to be
    // attached, not resumed (see SessionIndex::claudeAttachArgv). Asking takes
    // about 100 ms; if `claude agents` fails or hangs, resume as before.
    auto* proc = new QProcess(this);
    auto* timeout = new QTimer(proc);
    timeout->setSingleShot(true);
    auto done = std::make_shared<bool>(false);
    const QString sessionId = r.sessionId.isEmpty() ? r.resumeId : r.sessionId;
    auto finish = [this, proc, done, cwd, argv = c.argv, sessionId](bool ok) {
        if (*done) return;
        *done = true;
        QStringList launch = argv;
        if (ok) {
            const QStringList attach = SessionIndex::claudeAttachArgv(proc->readAllStandardOutput(), sessionId);
            if (!attach.isEmpty()) launch = attach;
        }
        proc->disconnect();
        if (proc->state() != QProcess::NotRunning) proc->kill();
        proc->deleteLater();
        emit resumeRequested(cwd, launch, QString());
    };
    connect(proc, &QProcess::finished, this, [finish](int code, QProcess::ExitStatus status) {
        finish(status == QProcess::NormalExit && code == 0);
    });
    connect(proc, &QProcess::errorOccurred, this, [finish](QProcess::ProcessError) { finish(false); });
    connect(timeout, &QTimer::timeout, this, [finish] { finish(false); });
    proc->setStandardInputFile(QProcess::nullDevice());
    proc->setStandardErrorFile(QProcess::nullDevice());
    timeout->start(3000);
    proc->start(QStringLiteral("claude"), {QStringLiteral("agents"), QStringLiteral("--json")});
}

void SessionRecallModel::preview(int row) {
    if (row < 0 || row >= m_shown.size()) return;
    const Record r = m_shown[row].record;
    const int generation = ++m_previewGeneration;
    m_previewTitle = r.displayTitle();
    m_previewTurns.clear();
    m_previewLoading = true;
    emit previewChanged();
    QPointer<SessionRecallModel> self(this);
    QtConcurrent::run([r] { return SessionIndex::transcript(r); })
        .then(this, [self, generation, r](const QList<transcript::Turn>& turns) {
            if (!self || generation != self->m_previewGeneration) return;
            QVariantList out;
            for (const transcript::Turn& t : turns)
                out << QVariantMap{{"label", transcript::roleLabel(t.role, r.agent)},
                                   {"tool", t.role == transcript::Role::Tool},
                                   {"user", t.role == transcript::Role::User},
                                   {"text", t.text}};
            self->m_previewTurns = out;
            self->m_previewLoading = false;
            emit self->previewChanged();
        });
}

void SessionRecallModel::select(int row) {
    const bool any = row >= 0 && row < m_shown.size();
    const QString path = any ? m_shown[row].record.logPath : QString();
    if (path == m_tailPath && !(any && m_tailStale)) return;
    m_tailStale = false;
    ++m_tailGeneration;  // a load still running is now out of date
    if (path != m_tailPath) {
        m_tailPath = path;
        if (any) m_tailAgent = m_shown[row].record.agent;
        // Nothing rather than another session's words while it loads.
        m_tailTurns.clear();
        m_tailLoading = any;
        emit tailChanged();
    }
    if (any) m_tailDelay.start();
    else m_tailDelay.stop();
}

void SessionRecallModel::loadTail() {
    const int generation = m_tailGeneration;
    const QString path = m_tailPath;
    const Agent agent = m_tailAgent;
    if (path.isEmpty()) return;
    QPointer<SessionRecallModel> self(this);
    QtConcurrent::run([path, agent] { return transcript::tail(path, agent); })
        .then(this, [self, generation, agent](const QList<transcript::Turn>& turns) {
            if (!self || generation != self->m_tailGeneration) return;
            const QDateTime now = QDateTime::currentDateTimeUtc();
            QVariantList out;
            for (const transcript::Turn& t : turns)
                out << QVariantMap{{"label", transcript::roleLabel(t.role, agent)},
                                   {"user", t.role == transcript::Role::User},
                                   {"age", relativeAge(t.when, now)},
                                   {"text", t.text}};
            self->m_tailTurns = out;
            self->m_tailLoading = false;
            emit self->tailChanged();
        });
}
