#include "searchmodel.h"

#include <QCollator>
#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>

#include <algorithm>

namespace search {

namespace {

// Very long lines (minified code) are cut to a window around the match, so
// a row never lays out a megabyte of text.
constexpr int kContextBefore = 40;
constexpr int kMaxText = 240;

Match finish(QString path, int line, QString text, int start, int length) {
    while (!text.isEmpty() && text.back().isSpace()) text.chop(1);
    int lead = 0;
    while (lead < text.size() && text[lead].isSpace()) ++lead;
    text.remove(0, lead);
    start = std::max(0, start - lead);
    if (text.size() > kMaxText) {
        const int from = std::max(0, start - kContextBefore);
        text = (from > 0 ? QStringLiteral("…") : QString()) + text.mid(from, kMaxText);
        start = start - from + (from > 0 ? 1 : 0);
    }
    length = std::max(0, std::min(length, int(text.size()) - start));
    return {std::move(path), line, start, length, std::move(text)};
}

}  // namespace

std::optional<Match> parseRipgrepLine(const QByteArray& line) {
    if (!line.contains("\"type\":\"match\"")) return std::nullopt;
    const QJsonObject root = QJsonDocument::fromJson(line).object();
    if (root.value("type").toString() != "match") return std::nullopt;
    const QJsonObject data = root.value("data").toObject();
    // Paths and lines that aren't UTF-8 come as base64 "bytes"; skipped.
    const QString path = data.value("path").toObject().value("text").toString();
    const QString text = data.value("lines").toObject().value("text").toString();
    const int lineNumber = data.value("line_number").toInt();
    if (path.isEmpty() || lineNumber <= 0) return std::nullopt;
    // Submatch offsets are bytes into the line's UTF-8.
    int start = 0, length = 0;
    const QJsonArray subs = data.value("submatches").toArray();
    if (!subs.isEmpty()) {
        const QJsonObject first = subs.first().toObject();
        const QByteArray utf8 = text.toUtf8();
        const int from = std::clamp(first.value("start").toInt(), 0, int(utf8.size()));
        const int to = std::clamp(first.value("end").toInt(), from, int(utf8.size()));
        start = int(QString::fromUtf8(utf8.left(from)).size());
        length = int(QString::fromUtf8(utf8.mid(from, to - from)).size());
    }
    return finish(path, lineNumber, text, start, length);
}

std::optional<Match> parseGrepLine(const QByteArray& line, const QString& query) {
    // `grep -Z` ends the file name with a NUL, so a ':' in it is harmless.
    const int nul = line.indexOf('\0');
    if (nul <= 0) return std::nullopt;
    const int colon = line.indexOf(':', nul + 1);
    if (colon < 0) return std::nullopt;
    bool ok = false;
    const int number = line.mid(nul + 1, colon - nul - 1).toInt(&ok);
    if (!ok || number <= 0) return std::nullopt;
    const QString text = QString::fromUtf8(line.mid(colon + 1));
    const int start = std::max(0, int(text.indexOf(query)));
    return finish(QString::fromUtf8(line.left(nul)), number, text, start, int(query.size()));
}

QVector<FileResult> group(const QVector<Match>& matches) {
    QVector<FileResult> files;
    QHash<QString, int> at;
    for (const Match& m : matches) {
        auto it = at.constFind(m.path);
        if (it == at.constEnd()) {
            it = at.insert(m.path, int(files.size()));
            files.push_back({m.path, {}});
        }
        files[*it].matches.push_back(m);
    }
    // The C locale (LANG unset, as in containers) makes QCollator ignore
    // numeric mode, so b10 would sort before b2; collate as English there.
    const QLocale system = QLocale::system();
    QCollator collator(system.language() == QLocale::C ? QLocale(QLocale::English) : system);
    collator.setNumericMode(true);
    collator.setCaseSensitivity(Qt::CaseInsensitive);
    std::sort(files.begin(), files.end(),
              [&](const FileResult& a, const FileResult& b) { return collator.compare(a.path, b.path) < 0; });
    for (FileResult& f : files)
        std::stable_sort(f.matches.begin(), f.matches.end(), [](const Match& a, const Match& b) {
            return a.line != b.line ? a.line < b.line : a.start < b.start;
        });
    return files;
}

QString summary(int fileCount, int matchCount, Outcome outcome) {
    const auto tr = [](const char* s) { return QCoreApplication::translate("SearchModel", s); };
    const QString files = fileCount == 1 ? tr("1 file") : tr("%1 files").arg(fileCount);
    const QString matches = matchCount == 1 ? tr("1 match") : tr("%1 matches").arg(matchCount);
    const int seconds = kTimeoutMs / 1000;
    switch (outcome) {
    case Outcome::Failed: return tr("Search failed");
    case Outcome::Complete: return matchCount > 0 ? files + ", " + matches : tr("No results");
    case Outcome::CappedAtLimit: return tr("%1, first %2 (limit reached)").arg(files, matches);
    case Outcome::StoppedByTimeout:
        return matchCount > 0 ? tr("Stopped after %1s: %2, %3 so far").arg(seconds).arg(files, matches)
                              : tr("Stopped after %1s: no matches yet").arg(seconds);
    }
    return {};
}

}  // namespace search

namespace {

QString idleStatus() { return QCoreApplication::translate("SearchModel", "Type to search files"); }

bool isBroadRoot(const QString& path) {
    const QString clean = QDir::cleanPath(path);
    return clean == QDir::homePath() || clean == "/";
}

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
    QString program = m_program;
    bool ripgrep = m_programIsRipgrep;
    if (program.isEmpty()) {
        program = QStandardPaths::findExecutable("rg");
        ripgrep = !program.isEmpty();
        if (!ripgrep) program = QStandardPaths::findExecutable("grep");
    }
    if (program.isEmpty()) {
        clear(QCoreApplication::translate("SearchModel", "Search failed: grep not found"));
        return;
    }
    // grep has no ignore files, so the home folder would take forever.
    if (!ripgrep && isBroadRoot(m_directory)) {
        clear(QCoreApplication::translate("SearchModel", "Install ripgrep to search this folder"));
        return;
    }

    QStringList args;
    if (ripgrep)
        args << "--json" << "--line-number" << "--column" << "--fixed-strings" << "--max-count" << "10"
             << "--max-filesize" << "2M" << "--" << query << m_directory;
    else
        // -r, not -R: a symlinked directory isn't followed (a loop, or a
        // link out of the folder), as ripgrep doesn't by default.
        args << "-r" << "-n" << "-I" << "-F" << "-Z" << "-m" << "1000" << "--exclude-dir=.git"
             << "--exclude-dir=node_modules" << "--exclude-dir=.build" << "--exclude-dir=target" << "--" << query
             << m_directory;

    m_ripgrep = ripgrep;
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
    p->start(program, args);
    m_timeout.start();
}

void SearchModel::stop() {
    m_timeout.stop();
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
