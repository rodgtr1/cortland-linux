// The local Ollama titler, the SessionIndex facade the panel calls, and the
// background titling queue.

#include "sessionrecall.h"
#include "sessionrecall_p.h"

#include <QDir>
#include <QFileInfo>
#include <QMetaObject>
#include <QProcess>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QThreadPool>

namespace sessionrecall {

// MARK: - Titler

QString Titler::defaultModel() {
    // The Mac app uses gemma4:12b-mlx; MLX builds run only on Apple silicon, so
    // Linux asks for the same model's portable build.
    return QStringLiteral("gemma4:12b");
}

Titler::Titler(Runner runner) : m_runner(std::move(runner)) {
    if (!m_runner) {
        m_runner = [](const QString& prompt) -> std::optional<QString> {
            const QString binary = findOllama();
            if (binary.isEmpty()) return std::nullopt;
            return runOllama(prompt, binary, defaultModel(), kTimeoutMs);
        };
    }
}

std::optional<QString> Titler::title(const QString& rawTitle) const {
    const QString trimmed = rawTitle.trimmed();
    if (trimmed.isEmpty()) return std::nullopt;
    const auto raw = m_runner(buildPrompt(trimmed));
    if (!raw) return std::nullopt;
    return clean(*raw, trimmed);
}

QString Titler::buildPrompt(const QString& rawTitle) {
    // The gist is in the opening of a request, and a short prompt keeps the
    // call fast.
    const QString input = detail::leftGraphemes(rawTitle, kMaxPromptChars);
    return QStringLiteral(
               "You are labeling a past coding-assistant session for a list. Given the user's first request "
               "below, write a concise 3-8 word title that names the task. Output ONLY the title text: no "
               "quotes, no surrounding punctuation, no preamble, no trailing period.\n\nRequest:\n%1\n\nTitle:")
        .arg(input);
}

QString Titler::stripControlSequences(const QString& raw) {
    // The CLI interleaves cursor moves (ESC[3D), line erases (ESC[K) and spinner
    // redraws into stdout. Newlines and tabs stay so lines still split.
    static const QRegularExpression csi(QStringLiteral("\\x1B\\[[0-9;?]*[ -/]*[@-~]"));
    static const QRegularExpression esc(QStringLiteral("\\x1B."));
    QString text = raw;
    text.remove(csi);
    text.remove(esc);
    QString out;
    out.reserve(text.size());
    for (const QChar c : text)
        if (c == QLatin1Char('\n') || c == QLatin1Char('\t') || c.unicode() >= 0x20) out.append(c);
    return out;
}

std::optional<QString> Titler::clean(const QString& raw, const QString& original) {
    QString text = stripControlSequences(raw);
    // A reasoning model streams its trace first, ending in "...done thinking.";
    // only what follows the last such marker is the answer.
    static const QString marker = QStringLiteral("done thinking");
    if (const qsizetype at = text.lastIndexOf(marker, -1, Qt::CaseInsensitive); at >= 0) {
        text = text.mid(at + marker.size());
        qsizetype i = 0;
        while (i < text.size() && (text[i] == QLatin1Char('.') || text[i].isSpace())) ++i;
        text = text.mid(i);
    }
    static const QRegularExpression newlines(QStringLiteral("[\\n\\r\\x{0B}\\x{0C}\\x{85}\\x{2028}\\x{2029}]"));
    QString title;
    for (const QString& line : text.split(newlines)) {
        if (const QString t = line.trimmed(); !t.isEmpty()) {
            title = t;
            break;
        }
    }
    // Models wrap the title in quotes or backticks despite being asked not to.
    static const QString quotes = QStringLiteral("\"'`");
    while (!title.isEmpty() && quotes.contains(title.front())) title.remove(0, 1);
    while (!title.isEmpty() && quotes.contains(title.back())) title.chop(1);
    title = detail::collapse(title);
    while (title.endsWith(QLatin1Char('.'))) title.chop(1);
    title = title.trimmed();
    if (title.isEmpty()) return std::nullopt;
    if (title.size() > kMaxTitleChars) title = detail::leftGraphemes(title, kMaxTitleChars).trimmed();
    // A title that parrots the prompt adds nothing over the prompt.
    if (title.compare(detail::collapse(original), Qt::CaseInsensitive) == 0) return std::nullopt;
    return title;
}

QString Titler::findOllama() {
    // A desktop launch may not carry the PATH a shell would, so look where the
    // install script and the distro packages put it too.
    const QString found = QStandardPaths::findExecutable(QStringLiteral("ollama"));
    if (!found.isEmpty()) return found;
    return QStandardPaths::findExecutable(QStringLiteral("ollama"),
                                          {QStringLiteral("/usr/local/bin"), QStringLiteral("/usr/bin")});
}

std::optional<QString> Titler::runOllama(const QString& prompt, const QString& binary, const QString& model,
                                         int timeoutMs) {
    if (!QFileInfo(binary).isExecutable()) return std::nullopt;
    QProcess p;
    p.setStandardInputFile(QProcess::nullDevice());
    // --think=false turns off the reasoning trace, which is slower and would
    // otherwise be streamed to stdout. The prompt is one argv element and no
    // shell is involved, so its text can't be read as a command.
    p.start(binary, {QStringLiteral("run"), model, QStringLiteral("--think=false"), prompt});
    if (!p.waitForStarted(5000)) return std::nullopt;
    // QProcess drains both pipes as it waits, so a chatty stderr can't stall
    // the child against a full buffer.
    if (!p.waitForFinished(timeoutMs)) {
        p.kill();
        p.waitForFinished(1000);
        return std::nullopt;
    }
    if (p.exitStatus() != QProcess::NormalExit || p.exitCode() != 0) return std::nullopt;
    return QString::fromUtf8(p.readAllStandardOutput());
}

// MARK: - SessionIndex

SessionIndex::SessionIndex(const QString& home, const QString& cachePath, const QString& ledgerPath)
    : m_home(home.isEmpty() ? QDir::homePath() : home),
      m_roots(Roots::forHome(m_home)),
      // An injected home gets its own cache under it; only the real home reads
      // XDG_CACHE_HOME.
      m_cachePath(!cachePath.isEmpty() ? cachePath : defaultCachePath(home)),
      m_ledgerPath(!ledgerPath.isEmpty() ? ledgerPath : defaultLedgerPath(home)) {}

QList<Record> SessionIndex::scan() const {
    QList<Record> records = cache::refresh(m_roots, m_cachePath);
    // Logs that never recorded a cwd get it from the launch Cortland made.
    records = ledger::backfillCwds(records, ledger::entries(m_ledgerPath));
    // One row per session before anything else sees them, then newest first.
    return query::run(query::dedupeSessions(records));
}

SessionIndex::Filtered SessionIndex::filter(const QList<Record>& records, const QString& queryText, bool deepMode,
                                            const deep::Index* index, std::optional<Agent> agent, int limit) {
    Filtered f;
    auto shallowFooter = [&f] {
        if (f.rows.size() < f.total)
            f.footer = QStringLiteral("%1 of %2 · keep typing to narrow").arg(f.rows.size()).arg(f.total);
        else if (f.total == 0)
            f.footer = QStringLiteral("no matches");
    };
    auto take = [&f, limit](const QList<Record>& list) {
        for (const Record& r : list) {
            if (limit >= 0 && f.rows.size() >= limit) break;
            f.rows.append({r, {}});
        }
    };

    if (!deepMode) {
        const QList<Record> matches = query::run(records, agent, {}, queryText);
        f.total = int(matches.size());
        if (queryText.isEmpty()) {
            take(matches);
        } else {
            // Title hits rank above path-only hits: typing "mac" matches every
            // session under a repo with "mac" in its path, and those shouldn't
            // bury the sessions actually about it.
            QList<Record> titleHits, pathOnly;
            for (const Record& r : matches) {
                const bool hit = r.title.contains(queryText, Qt::CaseInsensitive) ||
                                 r.aiTitle.contains(queryText, Qt::CaseInsensitive);
                (hit ? titleHits : pathOnly).append(r);
            }
            take(titleHits + pathOnly);
        }
        shallowFooter();
        return f;
    }

    if (!index) {
        // Stay responsive while the index builds: shallow rows, and a note.
        take(query::run(records, agent, {}, queryText, limit));
        f.total = int(f.rows.size());
        f.footer = QStringLiteral("loading deep search…");
        f.needsDeepIndex = true;
        return f;
    }

    const QList<Record> ordered = query::run(records, agent);
    if (queryText.isEmpty()) {
        // Nothing to look for inside bodies yet: newest first.
        take(ordered);
        f.total = int(ordered.size());
        f.footer = deep::footer(int(f.rows.size()), f.total, false, *index);
        return f;
    }
    // One more than fits, so "exactly a screenful" and "more" read differently.
    const deep::Results results = deep::search(queryText, ordered, *index, limit < 0 ? -1 : limit + 1);
    for (const deep::Match& m : results.matches) {
        if (limit >= 0 && f.rows.size() >= limit) break;
        f.rows.append({m.record, m.snippet});
    }
    f.total = int(results.matches.size());
    f.capped = results.capped;
    f.footer = deep::footer(int(f.rows.size()), f.total, f.capped, *index);
    return f;
}

deep::Index SessionIndex::buildDeepIndex(const QList<Record>& records) { return deep::buildIndex(records); }

QList<transcript::Turn> SessionIndex::transcript(const Record& record) { return transcript::turns(record.logPath); }

ResumeCommand SessionIndex::resumeCommand(const Record& record) { return {record.resumeArgv(), record.cwd}; }

void SessionIndex::storeGeneratedTitle(const Record& record, const QString& title) const {
    cache::storeGeneratedTitle(title, record.logPath, m_cachePath);
}

// MARK: - SessionTitleQueue

SessionTitleQueue::SessionTitleQueue(SessionIndex index, Titler titler, QObject* parent)
    : QObject(parent), m_index(std::move(index)), m_titler(std::move(titler)), m_pool(new QThreadPool(this)) {
    m_pool->setMaxThreadCount(1);
}

SessionTitleQueue::~SessionTitleQueue() {
    // Queued titles are dropped; one already running is waited for, because it
    // reports back through this object.
    m_pool->clear();
    m_pool->waitForDone();
}

void SessionTitleQueue::enqueue(const QList<Record>& records) {
    for (const Record& r : records) {
        if (r.agent == Agent::Claude || !r.aiTitle.isEmpty() || !r.generatedTitle.isEmpty() ||
            m_attempted.contains(r.logPath))
            continue;
        // Attempted once whether it works or not, so a stopped Ollama or a
        // useless answer isn't retried on every refresh.
        m_attempted.insert(r.logPath);
        const QString logPath = r.logPath;
        const QString rawTitle = r.title;
        m_pool->start([this, logPath, rawTitle] {
            const auto title = m_titler.title(rawTitle);
            if (!title) return;
            cache::storeGeneratedTitle(*title, logPath, m_index.cachePath());
            const QString t = *title;
            QMetaObject::invokeMethod(this, [this, logPath, t] { emit titled(logPath, t); }, Qt::QueuedConnection);
        });
    }
}

bool SessionTitleQueue::waitForDone(int msecs) { return m_pool->waitForDone(msecs); }

} // namespace sessionrecall
