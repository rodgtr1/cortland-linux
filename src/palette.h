#pragma once

#include <QAbstractListModel>
#include <QObject>
#include <QPointer>
#include <QProcess>
#include <QTimer>
#include <QVariantList>
#include <QVector>

#include <optional>

// Quick open (Ctrl+Shift+O) and the command palette (Ctrl+Shift+P), ported
// from the Mac app's QuickOpenPanel, CommandPalettePanel, FuzzyScorer, and
// PaletteSkillScanner. The palette's commands live in QML beside the window
// functions they call; this side scores titles and finds tagged skills.

namespace fuzzy {

// Exact 1000, prefix 800, substring 600, else 10 per character of an
// in-order subsequence; nothing when the query isn't a subsequence.
// Case-insensitive.
std::optional<int> score(const QString& candidate, const QString& query);

}  // namespace fuzzy

namespace paletteskills {

// An agent skill tagged `cortland-palette: true` in its SKILL.md. The palette
// only types `/name` into the focused pane; the skill runs in the agent.
struct Skill {
    QString name;
    QString title;
    // `cortland-palette-submit: true`: Enter follows, for skills without
    // arguments. Otherwise the cursor stays after `/name `.
    bool submit = false;
    bool operator==(const Skill&) const = default;
};

// The skill a SKILL.md describes when it carries the tag (or the former
// `sidekick-palette` spelling); nothing otherwise.
std::optional<Skill> parse(const QString& contents, const QString& fallbackName);
// Letters, digits, and `_ : . -` only: the name is typed into a pane that
// may be a shell, so `;` or `$(` can't ride in on it.
bool isValidName(const QString& name);
// `<root>/<skill>/SKILL.md` across `roots`, sorted by title; a later root
// wins a name collision.
QVector<Skill> scan(const QStringList& roots);
// ~/.claude/skills, then each `.claude/skills` from `cwd` up to (not
// including) home, nearest last so it wins.
QStringList roots(const QString& cwd, const QString& home);

}  // namespace paletteskills

namespace quickopen {

struct Result {
    QString path;
    QString relativePath;
    QString fileName;
    int score = 0;
};

constexpr int kMaxResults = 50;
constexpr int kFdCandidateCap = 500;
constexpr int kCandidateScanCap = 20000;
constexpr int kTimeoutMs = 5000;
constexpr int kDebounceMs = 150;

// A case-insensitive subsequence regex for fd: "edsyn" → "e.*d.*s.*y.*n".
QString fuzzyRegex(const QString& query);
// The `find` fallback's arguments: .git, node_modules, .build, target, and
// dot-names are pruned, not walked.
QStringList findArguments(const QString& root);
// The best `kMaxResults`: the file name's score, or half the relative
// path's when only a directory matches.
QVector<Result> scored(const QStringList& paths, const QString& query, const QString& root);

}  // namespace quickopen

// The palette's helpers for QML.
class Palette : public QObject {
    Q_OBJECT
public:
    using QObject::QObject;
    // fuzzy::score, or -1 for no match.
    Q_INVOKABLE int score(const QString& candidate, const QString& query) const;
    // Tagged skills for a pane in `cwd`: [{name, title, submit}].
    Q_INVOKABLE QVariantList skills(const QString& cwd) const;
};

// Quick open's results: fd (or find) over `root`, fuzzy-ranked.
class QuickOpenModel : public QAbstractListModel {
    Q_OBJECT
    Q_PROPERTY(QString root READ root WRITE setRoot NOTIFY rootChanged)
    Q_PROPERTY(QString query READ query WRITE setQuery NOTIFY queryChanged)
    Q_PROPERTY(bool searching READ searching NOTIFY searchingChanged)
    Q_PROPERTY(int count READ rowCount NOTIFY countChanged)

public:
    enum Role { PathRole = Qt::UserRole + 1, FileNameRole, RelativePathRole };

    explicit QuickOpenModel(QObject* parent = nullptr);
    ~QuickOpenModel() override;

    int rowCount(const QModelIndex& parent = {}) const override;
    QVariant data(const QModelIndex& index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    QString root() const { return m_root; }
    void setRoot(const QString& root);
    QString query() const { return m_query; }
    void setQuery(const QString& query);
    bool searching() const { return m_process != nullptr; }

    Q_INVOKABLE QString pathAt(int row) const;
    // Drops the query, the rows, and any running search (on open and close).
    Q_INVOKABLE void reset();
    // Runs now, skipping the debounce (tests).
    void searchNow();
    // For tests: force the find fallback.
    void setUseFd(bool use) { m_useFd = use; }

signals:
    void rootChanged();
    void queryChanged();
    void searchingChanged();
    void countChanged();
    void finished();

private:
    void start();
    void stop();
    void readOutput();
    void done();
    void apply(const QVector<quickopen::Result>& results);

    QString m_root;
    QString m_query;
    QString m_runningQuery;
    QVector<quickopen::Result> m_results;
    QPointer<QProcess> m_process;
    QByteArray m_buffer;
    QStringList m_paths;
    bool m_useFd = true;
    QTimer m_debounce;
    QTimer m_timeout;
};
