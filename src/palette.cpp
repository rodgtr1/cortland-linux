#include "palette.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMap>
#include <QRegularExpression>
#include <QStandardPaths>

#include <algorithm>

namespace fuzzy {

std::optional<int> score(const QString& candidate, const QString& query) {
    const QString c = candidate.toLower(), q = query.toLower();
    if (c == q) return 1000;
    if (c.startsWith(q)) return 800;
    if (c.contains(q)) return 600;
    int at = 0, total = 0;
    for (const QChar ch : c) {
        if (at < q.size() && ch == q[at]) {
            total += 10;
            ++at;
        }
    }
    if (at < q.size()) return std::nullopt;
    return total;
}

}  // namespace fuzzy

namespace paletteskills {

namespace {

const QString kTag = QStringLiteral("cortland-palette");
// The keys under the app's former name: they live in files people wrote, so
// the rename can't reach them.
const QString kLegacyTag = QStringLiteral("sidekick-palette");

QString defaultTitle(const QString& name) {
    QStringList words = name.split('-', Qt::SkipEmptyParts);
    for (QString& w : words) w[0] = w[0].toUpper();
    return words.join(' ');
}

}  // namespace

bool isValidName(const QString& name) {
    if (name.isEmpty()) return false;
    for (const QChar ch : name) {
        const char16_t u = ch.unicode();
        const bool ok = (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') || u == '_' ||
                        u == ':' || u == '.' || u == '-';
        if (!ok) return false;
    }
    return true;
}

std::optional<Skill> parse(const QString& contents, const QString& fallbackName) {
    QMap<QString, QString> fields;
    bool inside = false;
    for (const QString& raw : contents.split('\n')) {
        const QString line = raw.trimmed();
        if (line == "---") {
            if (inside) break;
            inside = true;
            continue;
        }
        // Anything before the opening fence means no frontmatter at all.
        if (!inside) return std::nullopt;
        // Only top-level `key: value`; indented lines are nested YAML.
        if (raw.startsWith(' ') || raw.startsWith('\t')) continue;
        const int colon = line.indexOf(':');
        if (colon < 0) continue;
        fields.insert(line.left(colon).trimmed(), line.mid(colon + 1).trimmed());
    }
    const auto value = [&](const QString& key) {
        if (fields.contains(key)) return fields.value(key);
        QString legacy = key;
        return fields.value(legacy.replace(kTag, kLegacyTag));
    };
    if (value(kTag) != "true") return std::nullopt;
    const QString named = fields.value("name");
    const QString name = named.isEmpty() ? fallbackName : named;
    if (!isValidName(name)) return std::nullopt;
    const QString label = value(kTag + "-label");
    return Skill{name, label.isEmpty() ? defaultTitle(name) : label, value(kTag + "-submit") == "true"};
}

QVector<Skill> scan(const QStringList& roots) {
    QMap<QString, Skill> byName;
    for (const QString& root : roots) {
        const QFileInfoList dirs = QDir(root).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
        for (const QFileInfo& dir : dirs) {
            QFile f(dir.absoluteFilePath() + "/SKILL.md");
            if (!f.open(QIODevice::ReadOnly)) continue;
            if (const auto skill = parse(QString::fromUtf8(f.readAll()), dir.fileName())) byName.insert(skill->name, *skill);
        }
    }
    QVector<Skill> out(byName.begin(), byName.end());
    std::sort(out.begin(), out.end(), [](const Skill& a, const Skill& b) { return a.title < b.title; });
    return out;
}

QStringList roots(const QString& cwd, const QString& home) {
    QStringList out{home + "/.claude/skills"};
    QStringList workspace;
    // Up from the pane's folder, which may be deep in a repository; stops at
    // home so the user root isn't read twice.
    QString dir = QDir::cleanPath(cwd);
    const QString cleanHome = QDir::cleanPath(home);
    while (!cwd.isEmpty() && dir != "/" && dir != cleanHome && !dir.isEmpty()) {
        if (QFileInfo(dir + "/.claude/skills").isDir()) workspace.prepend(dir + "/.claude/skills");
        const QString parent = QFileInfo(dir).path();
        if (parent == dir) break;
        dir = parent;
    }
    return out + workspace;
}

}  // namespace paletteskills

namespace quickopen {

QString fuzzyRegex(const QString& query) {
    QStringList parts;
    for (const QChar ch : query) parts << QRegularExpression::escape(QString(ch));
    return parts.join(".*");
}

QStringList findArguments(const QString& root) {
    QStringList args{root, "("};
    const QStringList pruned{".git", "node_modules", ".build", "target", ".*"};
    for (int i = 0; i < pruned.size(); ++i) {
        if (i > 0) args << "-o";
        args << "-name" << pruned[i];
    }
    // The root itself may be a dot-folder; -mindepth keeps it from pruning itself.
    args << ")" << "-prune" << "-o" << "-type" << "f" << "-print";
    args.insert(1, "-mindepth");
    args.insert(2, "1");
    return args;
}

QVector<Result> scored(const QStringList& paths, const QString& query, const QString& root) {
    QVector<Result> out;
    const QString prefix = root.endsWith('/') ? root : root + '/';
    int scanned = 0;
    for (const QString& raw : paths) {
        const QString path = raw.trimmed();
        if (path.isEmpty()) continue;
        if (++scanned > kCandidateScanCap) break;
        const QString fileName = path.mid(path.lastIndexOf('/') + 1);
        const QString relative = path.startsWith(prefix) ? path.mid(prefix.size()) : path;
        // A match only in a directory still counts, below file name matches.
        const int name = fuzzy::score(fileName, query).value_or(0);
        const int full = fuzzy::score(relative, query).value_or(0);
        const int best = std::max(name, full / 2);
        if (best <= 0) continue;
        out.push_back({path, relative, fileName, best});
    }
    std::stable_sort(out.begin(), out.end(), [](const Result& a, const Result& b) {
        if (a.score != b.score) return a.score > b.score;
        return a.relativePath.size() < b.relativePath.size();
    });
    if (out.size() > kMaxResults) out.resize(kMaxResults);
    return out;
}

}  // namespace quickopen

// --- Palette ---------------------------------------------------------------------------------

int Palette::score(const QString& candidate, const QString& query) const {
    return fuzzy::score(candidate, query).value_or(-1);
}

QVariantList Palette::skills(const QString& cwd) const {
    QVariantList out;
    for (const auto& s : paletteskills::scan(paletteskills::roots(cwd, QDir::homePath())))
        out << QVariantMap{{"name", s.name}, {"title", s.title}, {"submit", s.submit}};
    return out;
}

// --- QuickOpenModel --------------------------------------------------------------------------

QuickOpenModel::QuickOpenModel(QObject* parent) : QAbstractListModel(parent) {
    m_debounce.setSingleShot(true);
    m_debounce.setInterval(quickopen::kDebounceMs);
    connect(&m_debounce, &QTimer::timeout, this, &QuickOpenModel::start);
    m_timeout.setSingleShot(true);
    m_timeout.setInterval(quickopen::kTimeoutMs);
    // A walk somewhere enormous is cut off and what it printed is ranked.
    connect(&m_timeout, &QTimer::timeout, this, [this] {
        if (m_process) m_process->kill();
    });
}

QuickOpenModel::~QuickOpenModel() { stop(); }

int QuickOpenModel::rowCount(const QModelIndex& parent) const { return parent.isValid() ? 0 : int(m_results.size()); }

QVariant QuickOpenModel::data(const QModelIndex& index, int role) const {
    if (!index.isValid() || index.row() >= m_results.size()) return {};
    const auto& r = m_results[index.row()];
    switch (role) {
    case PathRole: return r.path;
    case Qt::DisplayRole:
    case FileNameRole: return r.fileName;
    case RelativePathRole: return r.relativePath;
    }
    return {};
}

QHash<int, QByteArray> QuickOpenModel::roleNames() const {
    return {{PathRole, "path"}, {FileNameRole, "fileName"}, {RelativePathRole, "relativePath"}};
}

void QuickOpenModel::setRoot(const QString& root) {
    if (root == m_root) return;
    m_root = root;
    emit rootChanged();
}

void QuickOpenModel::setQuery(const QString& query) {
    if (query == m_query) return;
    m_query = query;
    emit queryChanged();
    // A newer query, or an emptied field, retires the running search so its
    // rows can't land under it.
    stop();
    if (query.trimmed().isEmpty()) {
        m_debounce.stop();
        apply({});
        return;
    }
    m_debounce.start();
}

QString QuickOpenModel::pathAt(int row) const {
    return row >= 0 && row < m_results.size() ? m_results[row].path : QString();
}

void QuickOpenModel::reset() {
    m_debounce.stop();
    stop();
    if (!m_query.isEmpty()) {
        m_query.clear();
        emit queryChanged();
    }
    apply({});
}

void QuickOpenModel::searchNow() {
    m_debounce.stop();
    start();
}

void QuickOpenModel::start() {
    stop();
    const QString query = m_query.trimmed();
    if (query.isEmpty() || m_root.isEmpty()) {
        apply({});
        return;
    }
    QString program;
    QStringList args;
    const QString fd = m_useFd ? QStandardPaths::findExecutable("fd") : QString();
    if (!fd.isEmpty()) {
        // fd matches the query as a subsequence of the whole path and caps
        // the candidates, so the file typed is in the set; scoring ranks it.
        program = fd;
        args << "--type" << "f" << "--full-path" << "--ignore-case" << "--max-results"
             << QString::number(quickopen::kFdCandidateCap) << "--exclude" << ".git" << "--exclude" << "node_modules"
             << "--exclude" << ".build" << "--exclude" << "target" << quickopen::fuzzyRegex(query) << m_root;
    } else {
        program = QStringLiteral("find");
        args = quickopen::findArguments(m_root);
    }
    m_runningQuery = query;
    m_buffer.clear();
    m_paths.clear();
    auto* p = new QProcess(this);
    m_process = p;
    p->setStandardErrorFile(QProcess::nullDevice());
    connect(p, &QProcess::readyReadStandardOutput, this, [this, p] {
        if (p == m_process) readOutput();
    });
    connect(p, &QProcess::finished, this, [this, p] {
        if (p == m_process) done();
    });
    connect(p, &QProcess::errorOccurred, this, [this, p](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart && p == m_process) done();
    });
    p->start(program, args);
    m_timeout.start();
    emit searchingChanged();
}

void QuickOpenModel::stop() {
    m_timeout.stop();
    if (!m_process) return;
    QProcess* p = m_process;
    m_process = nullptr;
    p->disconnect(this);
    if (p->state() != QProcess::NotRunning) {
        p->kill();
        p->waitForFinished(500);
    }
    p->deleteLater();
    emit searchingChanged();
}

void QuickOpenModel::readOutput() {
    m_buffer += m_process->readAllStandardOutput();
    int from = 0;
    for (int nl = m_buffer.indexOf('\n'); nl >= 0; nl = m_buffer.indexOf('\n', from)) {
        m_paths << QString::fromUtf8(m_buffer.mid(from, nl - from));
        from = nl + 1;
        // The walk stops at the cap instead of filling a pipe nobody reads.
        if (m_paths.size() >= quickopen::kCandidateScanCap) {
            m_process->kill();
            break;
        }
    }
    m_buffer.remove(0, from);
}

void QuickOpenModel::done() {
    QProcess* p = m_process;
    if (!p) return;
    if (p->error() != QProcess::FailedToStart) readOutput();
    if (!m_buffer.isEmpty() && m_paths.size() < quickopen::kCandidateScanCap) m_paths << QString::fromUtf8(m_buffer);
    m_buffer.clear();
    m_timeout.stop();
    m_process = nullptr;
    p->deleteLater();
    emit searchingChanged();
    apply(quickopen::scored(m_paths, m_runningQuery, m_root));
    m_paths.clear();
    emit finished();
}

void QuickOpenModel::apply(const QVector<quickopen::Result>& results) {
    const bool sizeChanged = results.size() != m_results.size();
    beginResetModel();
    m_results = results;
    endResetModel();
    if (sizeChanged) emit countChanged();
}
