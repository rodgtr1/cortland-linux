#include "searchmodel.h"

#include "workspacebackend.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QtConcurrent>

namespace {

QString idleStatus() { return QCoreApplication::translate("SearchModel", "Type to search files"); }

}  // namespace

SearchModel::SearchModel(QObject* parent) : QAbstractListModel(parent), m_status(idleStatus()) {
    m_debounce.setSingleShot(true);
    m_debounce.setInterval(search::kDebounceMs);
    connect(&m_debounce, &QTimer::timeout, this, &SearchModel::start);
    m_timeout.setSingleShot(true);
    m_timeout.setInterval(search::kTimeoutMs);
    connect(&m_timeout, &QTimer::timeout, this, [this] {
        // What the backend wrote by now is all there is, and it says so.
        m_timedOut = true;
        if (m_process) m_process->kill();
    });
}

SearchModel::~SearchModel() { stop(); }

WorkspaceBackend* SearchModel::backend() const {
    return m_backend ? m_backend : WorkspaceBackend::current();
}

int SearchModel::rowCount(const QModelIndex& parent) const { return parent.isValid() ? 0 : int(m_files.size()); }

QVariant SearchModel::data(const QModelIndex& index, int role) const {
    if (!index.isValid() || index.row() >= m_files.size()) return {};
    const search::FileResult& f = m_files[index.row()];
    const search::Match& first = f.matches.first();
    switch (role) {
    case PathRole: return f.path;
    case Qt::DisplayRole:
    case FileNameRole: return QFileInfo(f.path).fileName();
    case RelativePathRole: {
        const QString root = m_directory.endsWith('/') ? m_directory : m_directory + '/';
        return f.path.startsWith(root) ? f.path.mid(root.size()) : f.path;
    }
    case LineRole: return first.line;
    case TextRole: return first.text;
    case StartRole: return first.start;
    case LengthRole: return first.length;
    case CountRole: return int(f.matches.size());
    }
    return {};
}

QHash<int, QByteArray> SearchModel::roleNames() const {
    return {{PathRole, "path"},   {FileNameRole, "fileName"},     {RelativePathRole, "relativePath"},
            {LineRole, "line"},   {TextRole, "text"},             {StartRole, "matchStart"},
            {LengthRole, "matchLength"}, {CountRole, "matchCount"}};
}

void SearchModel::setDirectory(const QString& directory) {
    if (directory == m_directory) return;
    m_directory = directory;
    emit directoryChanged();
    if (!m_query.trimmed().isEmpty()) m_debounce.start();
}

void SearchModel::setQuery(const QString& query) {
    if (query == m_query) return;
    m_query = query;
    emit queryChanged();
    // Late output of the old query never shows under the new one.
    stop();
    if (query.trimmed().isEmpty()) {
        m_debounce.stop();
        clear(idleStatus());
        return;
    }
    m_debounce.start();
}

void SearchModel::searchNow() {
    m_debounce.stop();
    start();
}

void SearchModel::start() {
    stop();
    const QString query = m_query.trimmed();
    if (query.isEmpty()) {
        clear(idleStatus());
        return;
    }
    if (m_directory.isEmpty()) {
        clear(QCoreApplication::translate("SearchModel", "No folder to search"));
        return;
    }

    WorkspaceBackend* b = backend();
    if (b->isRemote()) {
        if (!b->isConnected()) {
            // Keep any stale results visible; show disconnected status.
            setStatus(b->disconnectedMessage(QStringLiteral("search")));
            emit finished();
            return;
        }
        const quint64 gen = ++m_remoteGen;
        auto cancel = std::make_shared<std::atomic<bool>>(false);
        m_remoteCancel = cancel;
        m_remoteSearching = true;
        setStatus(QCoreApplication::translate("SearchModel", "Searching…"));

        const QString dir = m_directory;
        auto* watcher = new QFutureWatcher<workspace::SearchResult>(this);
        connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, gen] {
            const workspace::SearchResult res = watcher->result();
            watcher->deleteLater();
            if (gen != m_remoteGen) return;
            m_remoteSearching = false;
            m_remoteCancel.reset();
            if (!res.ok) {
                if (res.code == QLatin1String("disconnected")) {
                    // Preserve stale view while disconnected.
                    setStatus(res.error);
                } else if (res.code == QLatin1String("search_unavailable")) {
                    clear(res.error);
                } else if (res.code != QLatin1String("cancelled")) {
                    clear(search::summary(0, 0, search::Outcome::Failed));
                }
                emit finished();
                return;
            }
            show(res.matches, res.outcome);
            emit finished();
        });
        watcher->setFuture(QtConcurrent::run([b, dir, query, cancel]() {
            return b->search(dir, dir, query, search::kMaxResults, search::kTimeoutMs, cancel);
        }));
        return;
    }

    const search::CommandSpec cmd = search::buildCommand(m_directory, query, m_program, m_programIsRipgrep);
    if (!cmd.error.isEmpty()) {
        clear(cmd.error);
        return;
    }

    m_ripgrep = cmd.ripgrep;
    m_runningQuery = query;
    m_buffer.clear();
    m_matches.clear();
    m_capped = false;
    m_timedOut = false;
    auto* p = new QProcess(this);
    m_process = p;
    p->setWorkingDirectory(m_directory);
    // Never a pipe nobody reads: a chatty stderr would fill it and stall.
    p->setStandardErrorFile(QProcess::nullDevice());
    connect(p, &QProcess::readyReadStandardOutput, this, [this, p] {
        if (p == m_process) readOutput();
    });
    connect(p, &QProcess::finished, this, [this, p] {
        if (p == m_process) processDone();
    });
    connect(p, &QProcess::errorOccurred, this, [this, p](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart && p == m_process) processDone();
    });
    setStatus(QCoreApplication::translate("SearchModel", "Searching…"));
    p->start(cmd.program, cmd.args);
    m_timeout.start();
}

void SearchModel::stop() {
    m_timeout.stop();
    if (m_remoteSearching) {
        ++m_remoteGen;
        if (m_remoteCancel) m_remoteCancel->store(true, std::memory_order_release);
        m_remoteCancel.reset();
        m_remoteSearching = false;
    }
    if (!m_process) return;
    QProcess* p = m_process;
    m_process = nullptr;
    p->disconnect(this);
    // Never wait for it here: stop() runs on every keystroke. A killed
    // process is reaped and deleted when it reports finishing (or with the
    // model, whose child it is).
    if (p->state() == QProcess::NotRunning) {
        p->deleteLater();
        return;
    }
    connect(p, &QProcess::finished, p, &QObject::deleteLater);
    connect(p, &QProcess::errorOccurred, p, [p](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart) p->deleteLater();
    });
    p->kill();
}

void SearchModel::readOutput() {
    m_buffer += m_process->readAllStandardOutput();
    int from = 0;
    for (int nl = m_buffer.indexOf('\n'); nl >= 0 && !m_capped; nl = m_buffer.indexOf('\n', from)) {
        const QByteArray line = m_buffer.mid(from, nl - from);
        from = nl + 1;
        const auto m = m_ripgrep ? search::parseRipgrepLine(line) : search::parseGrepLine(line, m_runningQuery);
        if (!m) continue;
        m_matches.push_back(*m);
        // Parsing stops at the cap; the backend may have found more.
        if (m_matches.size() >= search::kMaxResults) {
            m_capped = true;
            m_process->kill();
        }
    }
    m_buffer.remove(0, from);
}

void SearchModel::processDone() {
    QProcess* p = m_process;
    if (!p) return;
    if (p->error() != QProcess::FailedToStart) readOutput();
    m_timeout.stop();
    // Both backends exit 1 for no matches; above that is a real failure.
    const bool killed = m_capped || m_timedOut;
    const bool failed = !killed && (p->error() == QProcess::FailedToStart ||
                                    (p->exitStatus() == QProcess::NormalExit && p->exitCode() > 1 &&
                                     m_matches.isEmpty()));
    m_process = nullptr;
    p->deleteLater();
    using search::Outcome;
    show(failed ? QVector<search::Match>{} : m_matches,
         failed ? Outcome::Failed
                : m_timedOut ? Outcome::StoppedByTimeout
                : m_capped   ? Outcome::CappedAtLimit
                             : Outcome::Complete);
    m_matches.clear();
    emit finished();
}

void SearchModel::show(const QVector<search::Match>& matches, search::Outcome outcome) {
    beginResetModel();
    m_files = search::group(matches);
    endResetModel();
    setStatus(search::summary(int(m_files.size()), int(matches.size()), outcome));
}

// Every way a query can end without results goes through here, so the last
// query's rows never sit under a new status.
void SearchModel::clear(const QString& status) {
    if (!m_files.isEmpty()) {
        beginResetModel();
        m_files.clear();
        endResetModel();
    }
    setStatus(status);
}

void SearchModel::setStatus(const QString& status) {
    m_status = status;
    emit statusChanged();
}
