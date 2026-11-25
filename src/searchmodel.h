#pragma once

#include <QAbstractListModel>
#include <QPointer>
#include <QProcess>
#include <QTimer>
#include <QVector>

#include <optional>

// The Search sidebar, as on the Mac: a fixed-string search of the project
// with ripgrep (grep when it's missing), one row per file with its first
// match. Runs stop at 1000 matches or after 8 seconds, and the status line
// says so, so a cut-short search never reads as a complete one.
namespace search {

struct Match {
    QString path;
    int line = 0;
    // Where the match starts in `text`, in characters, and its length.
    int start = 0;
    int length = 0;
    QString text;
};

struct FileResult {
    QString path;
    QVector<Match> matches;
};

enum class Outcome { Complete, CappedAtLimit, StoppedByTimeout, Failed };

constexpr int kMaxResults = 1000;
constexpr int kTimeoutMs = 8000;
constexpr int kDebounceMs = 200;

// One line of `rg --json`; nothing unless it is a match.
std::optional<Match> parseRipgrepLine(const QByteArray& line);
// One line of `grep -n` output (`path:line:text`).
std::optional<Match> parseGrepLine(const QByteArray& line, const QString& query);
// Matches grouped by file, files in path order, matches by line.
QVector<FileResult> group(const QVector<Match>& matches);
// The status line under the field.
QString summary(int fileCount, int matchCount, Outcome outcome);

}  // namespace search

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
    bool searching() const { return m_process != nullptr; }

    // Runs the current query now, skipping the debounce (tests, Enter).
    Q_INVOKABLE void searchNow();

    // For tests: the program used instead of looking up rg and grep, and
    // whether it speaks ripgrep's JSON.
    void setProgram(const QString& program, bool ripgrep) {
        m_program = program;
        m_programIsRipgrep = ripgrep;
    }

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
};
