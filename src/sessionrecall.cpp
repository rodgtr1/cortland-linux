// The SessionIndex facade the panel calls, and the background queue that reads
// live sessions' titles.

#include "sessionrecall.h"
#include "sessionrecall_p.h"

#include <QDir>
#include <QMetaObject>
#include <QThreadPool>

namespace sessionrecall {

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
    // One row per session before anything else sees them, then most recently
    // active first.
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
            // Title and last-prompt hits rank above path-only hits: typing "mac" matches every
            // session under a repo with "mac" in its path, and those shouldn't
            // bury the sessions actually about it.
            QList<Record> titleHits, pathOnly;
            for (const Record& r : matches) {
                const bool hit = r.title.contains(queryText, Qt::CaseInsensitive) ||
                                 r.aiTitle.contains(queryText, Qt::CaseInsensitive) ||
                                 r.lastPrompt.contains(queryText, Qt::CaseInsensitive);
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

// MARK: - LiveTitleQueue

LiveTitleQueue::LiveTitleQueue(QObject* parent) : QObject(parent), m_pool(new QThreadPool(this)) {
    m_pool->setMaxThreadCount(1);
}

LiveTitleQueue::~LiveTitleQueue() {
    // Queued reads are dropped; one already running is waited for, because it
    // reports back through this object.
    m_pool->clear();
    m_pool->waitForDone();
}

void LiveTitleQueue::request(const QString& logPath, Agent agent) {
    if (logPath.isEmpty()) return;
    if (const auto it = m_titles.constFind(logPath); it != m_titles.constEnd()) {
        const QString t = *it;
        QMetaObject::invokeMethod(this, [this, logPath, t] { emit titled(logPath, t); }, Qt::QueuedConnection);
        if (agent != Agent::Grok) return;
    }
    if (m_inFlight.contains(logPath)) return;
    m_inFlight.insert(logPath);
    m_pool->start([this, logPath, agent] {
        QString title;
        if (agent == Agent::Grok) title = scanner::grokTitle(logPath);
        else if (const auto record = scanner::parse({logPath, agent})) title = record->aiTitle;
        title = detail::leftGraphemes(title, kMaxTitleChars).trimmed();
        QMetaObject::invokeMethod(
            this,
            [this, logPath, title] {
                m_inFlight.remove(logPath);
                // Nothing yet: a later turn asks again. Or the one already told.
                if (title.isEmpty() || m_titles.value(logPath) == title) return;
                m_titles.insert(logPath, title);
                emit titled(logPath, title);
            },
            Qt::QueuedConnection);
    });
}

bool LiveTitleQueue::waitForDone(int msecs) { return m_pool->waitForDone(msecs); }

} // namespace sessionrecall
