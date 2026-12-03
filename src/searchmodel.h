#pragma once

#include "searchcore.h"

#include <QAbstractListModel>
#include <QPointer>
#include <QProcess>
#include <QTimer>
#include <QVector>

#include <atomic>
#include <memory>

class WorkspaceBackend;

class SearchModel : public QAbstractListModel {
    Q_OBJECT
    Q_PROPERTY(QString directory READ directory WRITE setDirectory NOTIFY directoryChanged)
    Q_PROPERTY(QString query READ query WRITE setQuery NOTIFY queryChanged)
    Q_PROPERTY(QString status READ status NOTIFY statusChanged)
    Q_PROPERTY(bool searching READ searching NOTIFY statusChanged)
    Q_PROPERTY(int count READ rowCount NOTIFY statusChanged)

public:
    enum Role { PathRole = Qt::UserRole + 1, FileNameRole, RelativePathRole, LineRole, TextRole, StartRole, LengthRole,
                CountRole };

    explicit SearchModel(QObject* parent = nullptr);
    ~SearchModel() override;

    int rowCount(const QModelIndex& parent = {}) const override;
    QVariant data(const QModelIndex& index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    QString directory() const { return m_directory; }
    // The folder searched; a query already typed runs again there.
    void setDirectory(const QString& directory);
    QString query() const { return m_query; }
    // Searches 200ms after the last keystroke; empty clears the results.
    void setQuery(const QString& query);
    QString status() const { return m_status; }
    bool searching() const { return m_process != nullptr || m_remoteSearching; }

    // Runs the current query now, skipping the debounce (tests, Enter).
    Q_INVOKABLE void searchNow();

    // For tests: the program used instead of looking up rg and grep, and
    // whether it speaks ripgrep's JSON.
    void setProgram(const QString& program, bool ripgrep) {
        m_program = program;
        m_programIsRipgrep = ripgrep;
    }

    // Optional override for tests; defaults to WorkspaceBackend::current().
    void setBackend(WorkspaceBackend* backend) { m_backend = backend; }
    WorkspaceBackend* backend() const;

signals:
    void directoryChanged();
    void queryChanged();
    void statusChanged();
    void finished();

private:
    void start();
    void stop();
    void readOutput();
    void processDone();
    void show(const QVector<search::Match>& matches, search::Outcome outcome);
    void clear(const QString& status);
    void setStatus(const QString& status);

    QString m_directory;
    QString m_query;
    QString m_runningQuery;
    QString m_status;
    QVector<search::FileResult> m_files;

    QString m_program;
    bool m_programIsRipgrep = true;

    QPointer<QProcess> m_process;
    bool m_ripgrep = true;
    QByteArray m_buffer;
    QVector<search::Match> m_matches;
    bool m_capped = false;
    bool m_timedOut = false;
    QTimer m_debounce;
    QTimer m_timeout;

    WorkspaceBackend* m_backend = nullptr;
    bool m_remoteSearching = false;
    quint64 m_remoteGen = 0;
    std::shared_ptr<std::atomic<bool>> m_remoteCancel;
};
