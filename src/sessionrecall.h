#pragma once

#include <QDateTime>
#include <QHash>
#include <QList>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVariantMap>
#include <atomic>
#include <functional>
#include <memory>
#include <optional>

class QThreadPool;

// Session Recall (Ctrl+Shift+S): every past Claude Code, Codex, agy
// (Antigravity), and Pi session on the machine, read straight from the agents' own logs behind an mtime-keyed
// cache. Nothing here touches the network except the optional local Ollama
// titler, and nothing is kept but the cache and the launch ledger.
//
// Everything in this namespace is free of shared mutable state (the cache file
// is guarded by an in-process lock), so any of it can run on a worker thread;
// the scans and the deep index build block and should. SessionTitleQueue is the
// one QObject: it owns the background titling thread and reports back by signal.
namespace sessionrecall {

enum class Agent { Claude, Codex, Agy, Pi };

QString agentName(Agent agent);                 // "claude" / "codex" / "agy" / "pi"
QString agentLabel(Agent agent);                // "Claude" / "Codex" / "Antigravity" / "Pi"
std::optional<Agent> agentFromName(const QString& name);

// One past agent session, unified across Claude Code and Codex CLI logs. An
// empty string or an invalid QDateTime means the log never recorded the value.
struct Record {
    Agent agent = Agent::Claude;
    // The working directory, taken ONLY from a field inside the log (or the
    // launch ledger). The encoded Claude project directory name turns '/' into
    // '-', which a hyphenated repo name makes impossible to undo, so it is never
    // decoded back into a path.
    QString cwd;
    // Last path component of cwd; empty when cwd is.
    QString repo;
    // The agent's own session id: the Claude file stem, Codex's session_id,
    // agy's conversation id, Pi's session id. Codex writes one rollout per thread, all sharing
    // this id; an agy subagent conversation carries its parent's.
    QString sessionId;
    // What resumes the session: the Claude file stem, the Codex rollout uuid,
    // the agy conversation id, the Pi session id.
    QString resumeId;
    // Session start, from the log, falling back to the file's mtime. UTC.
    QDateTime timestamp;
    // The first genuine human prompt (injected wrappers skipped), whitespace
    // collapsed and cut to 100 characters, or "(no prompt found)".
    QString title;
    // The agent's own generated title: Claude's `ai-title` line, agy's
    // conversation summary title, the name given to a Pi session (/name).
    // Always empty for Codex.
    QString aiTitle;
    // A title made locally by Ollama for a session with none of its own; empty until titled.
    QString generatedTitle;
    // The last thing the person asked: their last typed prompt of more than a
    // few words ("yes, fix it" says nothing in a list), or else their last one.
    // Whitespace collapsed and cut to 200 characters; empty when none was found.
    QString lastPrompt;
    // When they last typed anything, short prompts included. Invalid when the
    // log doesn't say; see activity().
    QDateTime lastActivity;
    // A shell line that resumes the session, with `cd <cwd> && ` only when the
    // cwd is known. For the clipboard; launching uses resumeArgv().
    QString resumeCommand;
    // Absolute path of the source log. Unique per record, so it is the key the
    // cache, the deep index and the titler use.
    QString logPath;
    // False for Codex subagent rollouts, which share a sessionId with their
    // root thread; dedupeSessions() keeps the root.
    bool isRootThread = true;

    // What a row shows: Claude's title, then the local one, then the prompt.
    QString displayTitle() const;
    // What the list sorts by and shows the age of: lastActivity, or else the
    // start. Never the log's mtime, which moves without the person.
    QDateTime activity() const { return lastActivity.isValid() ? lastActivity : timestamp; }
    // lastPrompt, or empty when it would only repeat displayTitle().
    QString lastMessage() const;
    // The bare argv that resumes the session, with no `cd`: the working
    // directory goes to the new tab separately.
    QStringList resumeArgv() const;
    // Every field, for handing a row to QML. `timestamp` is a QDateTime (or
    // absent), plus `displayTitle`, `agentName`, and `resumeArgv`.
    QVariantMap toVariantMap() const;

    bool operator==(const Record&) const = default;
};

// Where the agents keep their logs.
struct Roots {
    QString claudeProjects;  // <home>/.claude/projects
    QString codexSessions;   // <home>/.codex/sessions
    QString agyRoot;         // <home>/.gemini/antigravity-cli
    QString piSessions;      // <home>/.pi/agent/sessions
    // <home>/.local/state/cortland/sandbox-agents: the agy folders of sandboxed
    // panes, one or more for each workspace (agysandbox.h). agyRoot has links to
    // their conversations while no sandbox runs; those are read here instead.
    QString agySandboxes;
    static Roots forHome(const QString& home);
};

// The agent whose log `path` is: a .jsonl under its root in `roots` (symlinks
// resolved; the file itself may not exist yet). Nullopt when it's nobody's.
std::optional<Agent> agentForLog(const QString& path, const Roots& roots);
// Whether it is any agent's. Guards a log path a pane reports before Cortland
// reads it.
bool isAgentLog(const QString& path, const Roots& roots);

// The log of `conversation` ("claude:<id>", "codex:<id>", "agy:<id>"), held open:
// found by its id under that agent's own folders in `roots`. Not ok when there's
// none, or it's not a plain file there (nothing in the way is a link). Read it at
// path(); `logPath` is where it is.
struct HeldLog {
    std::shared_ptr<int> fd;
    Agent agent = Agent::Claude;
    QString logPath;
    bool ok() const { return !!fd; }
    QString path() const { return QStringLiteral("/proc/self/fd/%1").arg(*fd); }
};
HeldLog findConversation(const QString& conversation, const Roots& roots);
// The folder it began in, as its log says; for agy, its sandbox's workspace.
// Empty when that isn't known.
QString conversationFolder(const HeldLog& log);

// $XDG_CACHE_HOME/cortland, or <home>/.cache/cortland. `home` defaults to the
// real one; tests pass their own.
QString defaultCacheDirectory(const QString& home = {});
QString defaultCachePath(const QString& home = {});   // .../session-recall-cache.json
QString defaultLedgerPath(const QString& home = {});  // .../session-launch-ledger.jsonl

// MARK: - Reading logs

// Streams a newline-delimited file in 64 KiB chunks so a 400 MB transcript
// costs a chunk plus one line of memory. Past `maxLineBytes` the rest of a line
// is read and dropped rather than buffered; `handle` gets the kept bytes, the
// line's full size on disk including its newline, and whether bytes were
// dropped. Returning false from `handle` stops the read. Returns false only if
// the file can't be opened.
bool forEachLine(const QString& path, qint64 maxLineBytes,
                 const std::function<bool(const QByteArray& line, qint64 bytesConsumed, bool truncated)>& handle);

// The same, from the end of the file: the last line first. Reads only as much
// as `handle` asks for, and at most `byteBudget` bytes; a line the budget cuts
// off, or one longer than `maxLineBytes`, is left out.
bool forEachLineFromEnd(const QString& path, qint64 maxLineBytes, qint64 byteBudget,
                        const std::function<bool(const QByteArray& line)>& handle);

namespace scanner {

// How far back from a log's end to look for the last prompt: an agent can work
// for a long time, and log a lot, on one.
inline constexpr qint64 kMaxLastPromptBytes = qint64(64) << 20;

// Lines read per file while hunting for cwd, timestamp and the first prompt.
inline constexpr int kMaxLinesPerFile = 2000;
// Records larger than 4 MiB are skipped: tool output inlined into a log can be
// tens of MB per record, and half a JSON record is not a record.
inline constexpr qint64 kMaxBytesPerLine = qint64(4) << 20;

struct DiscoveredLog {
    QString path;
    Agent agent = Agent::Claude;
    bool operator==(const DiscoveredLog&) const = default;
};

std::optional<Record> parseClaudeSession(const QString& path);
std::optional<Record> parseCodexRollout(const QString& path);
// <agyRoot>/brain/<conversation>/.system_generated/logs/transcript_full.jsonl.
// The transcript has no cwd, so it and agy's own title come from
// <agyRoot>/conversation_summaries.db, read-only, when that is readable.
std::optional<Record> parseAgyTranscript(const QString& path);
// <sessions>/<folder per directory>/<timestamp>_<id>.jsonl. The name given to
// the session is its aiTitle.
std::optional<Record> parsePiSession(const QString& path);
std::optional<Record> parse(const DiscoveredLog& log);

// Every Claude log (<projects>/<dir>/*.jsonl), then every Codex rollout
// (rollout-*.jsonl anywhere under the sessions root), then every agy
// conversation's transcript, then every Pi log (<sessions>/<dir>/*.jsonl).
// Missing roots add nothing.
QList<DiscoveredLog> discoverLogs(const Roots& roots);
// discoverLogs + parse, uncached.
QList<Record> scan(const Roots& roots);

// Shared helpers, exposed for the tests.
QByteArray trimmedAsciiWhitespace(const QByteArray& line);
QDateTime parseTimestamp(const QString& raw);
QString repoFromCwd(const QString& cwd);
QString buildResumeCommand(Agent agent, const QString& resumeId, const QString& cwd);

} // namespace scanner

// MARK: - The incremental cache

namespace cache {

// One cached session and its log's mtime at parse time, the freshness key.
struct Entry {
    QString path;
    qint64 mtimeNs = 0;
    Record record;
    // Kept apart from `record` so a re-parse doesn't lose it; overlaid onto
    // record.generatedTitle when records are handed out.
    QString generatedTitle;
};

// Re-parses only what changed since the last call: files whose mtime matches
// the cache reuse their record, new or modified files are parsed (every file,
// when the cache was written by a version that recorded less), and files that
// are gone drop out. Writes the cache back and returns every record.
QList<Record> refresh(const Roots& roots, const QString& cachePath);
// Sets the local title for the entry at `logPath` and saves. A log the cache
// doesn't hold yet (a live session Session Recall hasn't scanned) is parsed as
// `agent` and added, so its title isn't lost; with no agent that is a no-op.
void storeGeneratedTitle(const QString& title, const QString& logPath, const QString& cachePath,
                         std::optional<Agent> agent = std::nullopt);
// The local title stored for `logPath`, or nullopt.
std::optional<QString> generatedTitle(const QString& logPath, const QString& cachePath);
// The persisted entries, or none when the file is missing or unreadable: a bad
// cache degrades to a full re-parse.
QList<Entry> load(const QString& cachePath);
bool save(const QList<Entry>& entries, const QString& cachePath);

// The file's modification time in nanoseconds, or nullopt when it can't be stat'ed.
std::optional<qint64> modificationTimeNs(const QString& path);

} // namespace cache

// MARK: - The launch ledger

// An append-only record of every claude/codex/agy/pi process Cortland starts,
// with the directory it started in. It fills in the cwd of sessions whose log never
// recorded one, which the scanner alone cannot recover.
namespace ledger {

inline constexpr int kMaxEntries = 2000;  // a read above this trims the file...
inline constexpr int kTrimTo = 1000;      // ...to this many newest entries
inline constexpr qint64 kMatchWindowSecs = 180;

struct Entry {
    QString agent;  // "claude", "codex", "agy", or "pi"
    QString cwd;
    QString branch;  // empty when unknown
    QDateTime timestamp;
    bool operator==(const Entry&) const = default;
};

// "claude"/"codex"/"agy"/"pi" from argv[0]'s basename, else empty.
QString agentNameForCommand(const QStringList& argv);

// Records a launch on a background thread (one at a time, in order) and returns
// at once; a no-op for anything but claude/codex/agy/pi. Call it where a pane spawns
// its command.
void record(const QStringList& argv, const QString& cwd, const QString& ledgerPath = {});
// The synchronous core of record(), for tests: resolves the branch with
// `resolveBranch` (git by default) and appends one line.
std::optional<Entry> recordSync(const QStringList& argv, const QString& cwd, const QString& ledgerPath,
                                const QDateTime& now = QDateTime::currentDateTimeUtc(),
                                const std::function<QString(const QString&)>& resolveBranch = {});
// Every entry, skipping malformed lines; rewrites the file to the newest
// kTrimTo when it holds more than kMaxEntries.
QList<Entry> entries(const QString& ledgerPath);
// Gives each record with no cwd the cwd of the one launch of the same agent
// within ±window of its timestamp. Ambiguous or missing matches leave it be.
QList<Record> backfillCwds(const QList<Record>& records, const QList<Entry>& entries,
                           qint64 windowSecs = kMatchWindowSecs);
// `git rev-parse --abbrev-ref HEAD` in `cwd` with a 2 s ceiling; empty on
// failure or a detached HEAD.
QString gitBranch(const QString& cwd);

// Waits for record() calls still in flight. For tests and shutdown.
void waitForPendingWrites();

} // namespace ledger

// MARK: - Querying

namespace query {

// Filters, sorts by last activity, newest first (no time sinks), then caps.
// `repo` matches repo or cwd; `search` matches title, aiTitle, lastPrompt or cwd; both case-insensitive
// substrings. A negative limit means none.
QList<Record> run(const QList<Record>& records, std::optional<Agent> agent = std::nullopt,
                  const QString& repo = {}, const QString& search = {}, int limit = -1);

// One row per logical session: Codex's root and subagent rollouts share a
// sessionId, so each group keeps its root thread, or else its newest record,
// dated by the group's latest activity.
// First-seen order is kept.
QList<Record> dedupeSessions(const QList<Record>& records);

} // namespace query

// MARK: - Deep search

namespace body {

// Raw jsonl bytes read from one transcript before it is cut short: 64 MiB.
inline constexpr qint64 kMaxBytesPerFile = qint64(64) << 20;

struct Extraction {
    // Lowercased, whitespace-collapsed lines, one per message or command.
    QStringList lines;
    qint64 bytesRead = 0;
    qint64 characters = 0;  // UTF-16 code units in `lines`
    bool truncated = false;
    bool operator==(const Extraction&) const = default;
};

// The searchable text of a log: user and assistant prose and the commands the
// agent ran, never tool output.
Extraction extract(const QString& path, qint64 byteBudget = kMaxBytesPerFile);

} // namespace body

namespace deep {

// Ceiling on the text one index holds, about 64 MB resident. Sessions are
// indexed in the order given, so pass them newest first.
inline constexpr qint64 kMaxIndexCharacters = 32'000'000;
// Ceiling on the sessions one search looks at.
inline constexpr int kMaxSessionsPerSearch = 20'000;

// An in-memory body-text index keyed by log path. Built once off the UI thread,
// searched per keystroke, never written to disk.
struct Index {
    QHash<QString, QStringList> linesByPath;
    QSet<QString> truncatedPaths;  // logs whose own budget ran out
    int skippedSessions = 0;       // logs the index-wide budget left out
    bool isPartial() const { return skippedSessions > 0 || !truncatedPaths.isEmpty(); }
};

struct Match {
    Record record;
    QString snippet;  // ~80 characters around the first hit
};

struct Results {
    QList<Match> matches;
    int scanned = 0;
    // A limit ended the scan with sessions unexamined, so the count is a floor.
    bool capped = false;
};

Index buildIndex(const QList<Record>& records, qint64 characterBudget = kMaxIndexCharacters);
// Records whose body contains the whitespace-collapsed, lowercased phrase as one
// contiguous run, in input order, each with a snippet. A negative limit is none.
Results search(const QString& phrase, const QList<Record>& records, const Index& index, int limit = -1,
               int sessionLimit = kMaxSessionsPerSearch);

// "searched all but 2 sessions not indexed and 1 transcript truncated", or
// empty when the index is complete.
QString indexNote(const Index& index);
// The footer under a deep search: "50 of 51+ · keep typing to narrow", "no
// matches", plus the index note; empty when there is nothing to say.
QString footer(int shown, int total, bool capped, const Index& index);

} // namespace deep

// MARK: - Transcript preview

namespace transcript {

enum class Role { User, Assistant, Tool };

// One turn, with case and line breaks kept. A tool turn is the command the
// agent ran, never its output.
struct Turn {
    Role role = Role::User;
    QString text;
    QDateTime when{};  // set by tail() and discussion() only
    bool operator==(const Turn&) const = default;
};

QList<Turn> turns(const QString& logPath);

// What was said, for an agent that takes the conversation over (docs/queue.md,
// "New lead"): as turns(), with no tool calls, plus what the preview leaves out
// and it needs: messages sent while Claude was working, workers' questions and
// verdicts (<cortland …>), and pasted text. No subagents' lines.
QList<Turn> discussion(const QString& logPath);
// As text: who spoke, when, and what they said.
QString discussionText(const QList<Turn>& turns, Agent agent);
// Its first `first` and last `last` characters when it's longer than both, with
// a line between that says how much was left out.
QString cutMiddle(const QString& text, qsizetype first, qsizetype last);

// A session's opening exchange: the first genuine prompt (injected wrappers
// skipped) and the agent's first prose reply after it, each cut to `maxChars`.
// Reads only as far as it needs to. Either is empty when the log doesn't have it.
struct Opening {
    QString prompt;
    QString reply;
};
Opening opening(const QString& logPath, qsizetype maxChars = 800);
// How far back from a log's end tail() reads before settling for what it has.
inline constexpr qint64 kMaxTailBytes = qint64(64) << 20;

// A session's last few exchanges, oldest first: each thing the person asked and
// the last thing the agent said to it, with no tool calls. Reads back from the
// end of the log until it has them. Text past `maxChars` is cut with an ellipsis.
QList<Turn> tail(const QString& logPath, Agent agent, int exchanges = 4, qsizetype maxChars = 1000);
// "You", "Claude"/"Codex"/"Antigravity"/"Pi", "› tool": the header the Mac preview
// puts on a turn.
QString roleLabel(Role role, Agent agent);

} // namespace transcript

// MARK: - Local titles

// Turns a session's opening into a 3-8 word title with the local Ollama CLI,
// and never anything but the local one. The runner is a seam: it maps a
// finished prompt to the model's raw output, or nullopt on any failure; tests
// inject a fake one. Blocks. Copies share one cancel flag.
class Titler {
public:
    using Runner = std::function<std::optional<QString>(const QString& prompt)>;

    static constexpr int kMaxPromptChars = 800;
    static constexpr int kMaxReplyChars = 500;
    static constexpr int kMaxTitleChars = 60;
    static constexpr int kTimeoutMs = 60'000;  // sized for a cold model load
    static QString defaultModel();
    // The model asked for first ([session_titles] ollama_model); empty means
    // defaultModel(). Process-wide; set once at startup.
    static void setPreferredModel(const QString& model);
    static QString preferredModel();

    // With no runner, finds Ollama and an installed model (resolveModel) and
    // runs `ollama run <model> --think=false` with the prompt on stdin.
    explicit Titler(Runner runner = {});

    // A cleaned title for a past session's first prompt, or nullopt to keep the raw one.
    std::optional<QString> title(const QString& rawTitle) const;
    // A cleaned title for a live session from its first prompt and the agent's
    // first reply, or nullopt.
    std::optional<QString> titleSession(const QString& prompt, const QString& reply) const;
    // Whether a title could be made now: a test runner, or Ollama with a model
    // installed. Cheap enough to ask before each title.
    bool canRun() const;
    // Stops a running Ollama call (it returns nullopt) and every later one.
    void cancel() const { m_cancelled->store(true); }

    static QString buildPrompt(const QString& rawTitle);
    static QString buildSessionPrompt(const QString& prompt, const QString& reply);
    static std::optional<QString> clean(const QString& raw, const QString& original);
    static QString stripControlSequences(const QString& raw);

    // The ollama binary on PATH (or in /usr/local/bin, /usr/bin), or empty.
    static QString findOllama();
    // The model to run: `preferred` if it is installed, else defaultModel() if
    // it is, else the first installed one; empty when `ollama list` lists none.
    // Never names a model that isn't installed, so `ollama run` can't start a
    // multi-GB download.
    static QString resolveModel(const QString& binary, const QString& preferred);
    // Model names from `ollama list` output.
    static QStringList parseModelList(const QString& output);
    static std::optional<QString> runOllama(const QString& prompt, const QString& binary, const QString& model,
                                            int timeoutMs, const std::atomic<bool>* cancelled = nullptr);

private:
    Runner m_runner;
    bool m_customRunner = false;
    std::shared_ptr<std::atomic<bool>> m_cancelled = std::make_shared<std::atomic<bool>>(false);
};

// MARK: - Resuming

struct ResumeCommand {
    QStringList argv;          // ["claude", "--resume", id], ["codex", "resume", id], ["agy", "--conversation", id], ["pi", "--session", id]
    QString workingDirectory;  // the session's cwd; empty means the caller picks
};

// MARK: - The facade the panel uses

// Ties the pieces together for one home directory. Cheap to copy; holds only
// paths, so a copy can be handed to a worker thread.
class SessionIndex {
public:
    // Empty arguments mean the real home and the default cache and ledger paths.
    explicit SessionIndex(const QString& home = {}, const QString& cachePath = {}, const QString& ledgerPath = {});

    QString home() const { return m_home; }
    Roots roots() const { return m_roots; }
    QString cachePath() const { return m_cachePath; }
    QString ledgerPath() const { return m_ledgerPath; }

    // Blocking; call it on a worker thread. Refreshes the cache, fills missing
    // cwds from the launch ledger, collapses Codex subagent rollouts, and sorts
    // most recently active first.
    QList<Record> scan() const;

    // What the panel shows for a query. Shallow: title/aiTitle/lastPrompt/cwd
    // substring matches, title and prompt hits ranked above path-only hits, newest first within each.
    // Deep: phrase matches inside transcript bodies, with snippets, which needs
    // `index`; without one it falls back to shallow rows and says
    // "loading deep search…". Pure and fast in shallow mode; a deep search walks
    // the index, so run it off the UI thread for large ones.
    struct Row {
        Record record;
        QString snippet;  // deep hits only: shown in place of "agent · repo · age"
    };
    struct Filtered {
        QList<Row> rows;  // at most `limit`
        int total = 0;    // matches before the limit
        bool capped = false;
        QString footer;   // "12 of 80 · keep typing to narrow", "no matches", ...
        bool needsDeepIndex = false;  // deep asked for, no index given: build one
    };
    static Filtered filter(const QList<Record>& records, const QString& query, bool deep,
                           const deep::Index* index = nullptr, std::optional<Agent> agent = std::nullopt,
                           int limit = 50);

    // Blocking; the deep index for `records` (pass scan()'s newest-first list).
    static deep::Index buildDeepIndex(const QList<Record>& records);

    // Blocking; the read-only preview's turns.
    static QList<transcript::Turn> transcript(const Record& record);

    static ResumeCommand resumeCommand(const Record& record);

    // Claude Code can keep a session running in its own background daemon
    // (`claude --bg`, or one sent there from agent view). `claude --resume`
    // only opens such a session when it is given no other flags; Cortland's
    // approval shim adds --permission-mode, so Claude refuses and exits. Given
    // what `claude agents --json` printed, this returns `claude attach <id>`
    // when `sessionId` is a live background session, and {} otherwise.
    static QStringList claudeAttachArgv(const QByteArray& agentsJson, const QString& sessionId);

    // Persists a generated title so the session is never titled again.
    void storeGeneratedTitle(const Record& record, const QString& title) const;

private:
    QString m_home;
    Roots m_roots;
    QString m_cachePath;
    QString m_ledgerPath;
};

// Titles rows in the background, one Ollama call at a time (the model is
// several GB, so overlapping calls would thrash). Each log is attempted once per
// queue lifetime, success or not, and a success is stored in the cache before
// `titled` is emitted on the queue's thread. Without Ollama nothing happens.
class SessionTitleQueue : public QObject {
    Q_OBJECT
public:
    explicit SessionTitleQueue(SessionIndex index, Titler titler = Titler(), QObject* parent = nullptr);
    ~SessionTitleQueue() override;

    // Queues the records that want a title: not Claude's, no aiTitle, no
    // generatedTitle, not yet attempted. Pass the visible rows.
    void enqueue(const QList<Record>& records);
    // Waits for queued work. For tests.
    bool waitForDone(int msecs = -1);

signals:
    void titled(const QString& logPath, const QString& title);

private:
    SessionIndex m_index;
    Titler m_titler;
    QThreadPool* m_pool;
    QSet<QString> m_attempted;
};

// Titles live agent sessions for the Agents panel, in the background, once
// each. A session's title is, in order: one stored in the cache, the agent's
// own (Claude's ai-title, agy's summary, a Pi session's name), or one Titler makes from the opening
// exchange, which is then stored. Once a log has a title it keeps it.
// A log with nothing to title yet (no prompt, or no Ollama) may be asked
// again; one Ollama tried and failed on is not.
class LiveTitleQueue : public QObject {
    Q_OBJECT
public:
    explicit LiveTitleQueue(QString cachePath = {}, Titler titler = Titler(), QObject* parent = nullptr);
    ~LiveTitleQueue() override;

    // Asks for the title of the session logged at `logPath`. Emits `titled`
    // (later, on this object's thread) when there is one; a known title is
    // emitted again.
    void request(const QString& logPath, Agent agent);
    // The title found for `logPath`, or empty.
    QString title(const QString& logPath) const { return m_titles.value(logPath); }
    bool waitForDone(int msecs = -1);

signals:
    void titled(const QString& logPath, const QString& title);

private:
    enum class Outcome { Titled, NothingYet, Failed };
    QString m_cachePath;
    Titler m_titler;
    QThreadPool* m_pool;
    QSet<QString> m_inFlight;   // queued or running
    QSet<QString> m_finished;   // titled or failed: never again
    QHash<QString, QString> m_titles;
};

} // namespace sessionrecall
