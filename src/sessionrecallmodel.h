#pragma once

#include <QObject>
#include <QTimer>
#include <QVariantList>
#include <functional>
#include <memory>

#include "sessionrecall.h"

// What the Session Recall panel binds to: past Claude Code, Codex, agy, and
// Pi sessions, filtered as the person types, with a read-only preview and a
// resume that opens a new tab, or goes to the session where it still runs.
// All reading of logs happens off the GUI thread; a result that arrives after
// the query moved on is dropped.
class SessionRecallModel : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString query READ query WRITE setQuery NOTIFY queryChanged)
    Q_PROPERTY(bool deep READ deep WRITE setDeep NOTIFY deepChanged)
    // "" for every agent, or "claude" / "codex" / "agy" / "pi".
    Q_PROPERTY(QString agentFilter READ agentFilter WRITE setAgentFilter NOTIFY agentFilterChanged)
    Q_PROPERTY(QVariantList rows READ rows NOTIFY rowsChanged)
    Q_PROPERTY(QString footer READ footer NOTIFY rowsChanged)
    Q_PROPERTY(bool loading READ loading NOTIFY loadingChanged)
    Q_PROPERTY(QString previewTitle READ previewTitle NOTIFY previewChanged)
    Q_PROPERTY(QVariantList previewTurns READ previewTurns NOTIFY previewChanged)
    Q_PROPERTY(bool previewLoading READ previewLoading NOTIFY previewChanged)
    // The selected row's last few exchanges, shown beside the list.
    Q_PROPERTY(QVariantList tailTurns READ tailTurns NOTIFY tailChanged)
    Q_PROPERTY(bool tailLoading READ tailLoading NOTIFY tailChanged)

public:
    explicit SessionRecallModel(const QString& home = {}, QObject* parent = nullptr);
    ~SessionRecallModel() override;

    QString query() const { return m_query; }
    void setQuery(const QString& query);
    bool deep() const { return m_deep; }
    void setDeep(bool deep);
    QString agentFilter() const { return m_agentFilter; }
    void setAgentFilter(const QString& agent);
    QVariantList rows() const { return m_rows; }
    QString footer() const { return m_footer; }
    bool loading() const { return m_loading; }
    QString previewTitle() const { return m_previewTitle; }
    QVariantList previewTurns() const { return m_previewTurns; }
    bool previewLoading() const { return m_previewLoading; }
    QVariantList tailTurns() const { return m_tailTurns; }
    bool tailLoading() const { return m_tailLoading; }

    // Re-reads the logs (cheap when the cache is warm); call when the panel opens.
    Q_INVOKABLE void reload();
    // Names the pane or headless worker a session runs in now, by its log
    // (Automation::paneRunningSession); empty when it isn't in exactly one.
    void setRunningPane(std::function<QString(const QString& logPath)> find) { m_runningPane = std::move(find); }
    // Says why a session can't be resumed in an ordinary pane now, for one that
    // is kept in a sandbox's folder; empty when it can.
    void setWhyNot(std::function<QString(const sessionrecall::Record&)> why) { m_whyNot = std::move(why); }
    // Goes to row `row`'s session where it runs now; else opens it in a new
    // tab, in the session's directory or, when the log never recorded one, in
    // `fallbackCwd`.
    Q_INVOKABLE void resume(int row, const QString& fallbackCwd);
    Q_INVOKABLE void preview(int row);
    // Loads tailTurns for row `row` once the selection has rested there a
    // moment; -1 for no row. Selecting the session already shown does nothing.
    Q_INVOKABLE void select(int row);
    // "5 minutes ago", for a row's age.
    static QString relativeAge(const QDateTime& when, const QDateTime& now);

signals:
    void queryChanged();
    void deepChanged();
    void agentFilterChanged();
    void rowsChanged();
    void loadingChanged();
    void previewChanged();
    void tailChanged();
    void resumeRequested(const QString& cwd, const QStringList& argv, const QString& title);
    // The session picked can't be resumed, for the reason given.
    void resumeRefused(const QString& reason);
    // The session picked is running in this pane or headless worker.
    void showRequested(const QString& paneId);

private:
    void refilter();
    void apply(const sessionrecall::SessionIndex::Filtered& f);
    void runDeepSearch();
    void buildDeepIndex();
    void setLoading(bool loading);
    void loadTail();

    std::function<QString(const QString&)> m_runningPane;
    std::function<QString(const sessionrecall::Record&)> m_whyNot;
    sessionrecall::SessionIndex m_index;
    sessionrecall::SessionTitleQueue* m_titles;
    QList<sessionrecall::Record> m_records;
    QList<sessionrecall::SessionIndex::Row> m_shown;
    std::shared_ptr<const sessionrecall::deep::Index> m_deepIndex;
    bool m_buildingIndex = false;
    QString m_query;
    bool m_deep = false;
    QString m_agentFilter;
    QVariantList m_rows;
    QString m_footer;
    bool m_loading = false;
    QString m_previewTitle;
    QVariantList m_previewTurns;
    bool m_previewLoading = false;
    // The session select() was last given; a load that finishes for another is
    // stale.
    QString m_tailPath;
    sessionrecall::Agent m_tailAgent = sessionrecall::Agent::Claude;
    QVariantList m_tailTurns;
    bool m_tailLoading = false;
    // The logs were read again since, so the session on show may have more.
    bool m_tailStale = false;
    // Bumped by every new scan, search, and preview; work that finishes
    // under an older number is stale and dropped.
    int m_scanGeneration = 0;
    int m_searchGeneration = 0;
    int m_previewGeneration = 0;
    int m_tailGeneration = 0;
    // Deep search walks whole transcripts, so it waits for typing to pause.
    QTimer m_deepDelay;
    // Holding an arrow key passes rows faster than this and loads none of them.
    QTimer m_tailDelay;
};
