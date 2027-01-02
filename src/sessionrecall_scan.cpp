// Reading the agents' logs into records, the mtime-keyed cache over that scan,
// and the launch ledger that fills in what the logs leave out.

#include "sessionrecall.h"
#include "pathutil.h"
#include "sessionrecall_p.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QMutex>
#include <QMutexLocker>
#include <QProcess>
#include <QRegularExpression>
#include <QSaveFile>
#ifdef QT_SQL_LIB
#include <QSqlDatabase>
#include <QSqlQuery>
#endif
#include <QUrl>
#include <atomic>
#include <QTextBoundaryFinder>
#include <QThreadPool>
#include <QTimeZone>
#include <algorithm>
#include <cstring>
#include <limits>
#include <utility>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace sessionrecall {

// MARK: - Shared helpers

namespace detail {

std::optional<QJsonObject> jsonObject(const QByteArray& line) {
    const QByteArray trimmed = scanner::trimmedAsciiWhitespace(line);
    if (trimmed.isEmpty()) return std::nullopt;
    QJsonParseError error;
    const QJsonDocument doc = QJsonDocument::fromJson(trimmed, &error);
    if (error.error != QJsonParseError::NoError || !doc.isObject()) return std::nullopt;
    return doc.object();
}

bool isWrapper(const QString& text) {
    static const QStringList prefixes = {
        QStringLiteral("The following is the Codex agent history"),
        QStringLiteral("Caveat:"),
        QStringLiteral("[Request interrupted"),
        QStringLiteral("This session is being continued from a previous"),
        QStringLiteral("# AGENTS.md instructions for "),
        QStringLiteral("Another language model started to solve this problem"),
        QStringLiteral("Stop hook feedback:"),
    };
    if (text.isEmpty() || text.startsWith(QLatin1Char('<'))) return true;
    return std::any_of(prefixes.begin(), prefixes.end(), [&](const QString& p) { return text.startsWith(p); });
}

QString leftGraphemes(const QString& text, qsizetype n) {
    if (n <= 0) return {};
    if (text.size() <= n) return text;
    QTextBoundaryFinder finder(QTextBoundaryFinder::Grapheme, text);
    finder.setPosition(n);
    if (!finder.isAtBoundary()) finder.toPreviousBoundary();
    return text.left(std::max<qsizetype>(0, finder.position()));
}

QString agyUserText(const QString& content) {
    const qsizetype open = content.indexOf(QLatin1String("<USER_REQUEST>"));
    if (open < 0) return content;
    const qsizetype start = open + 14;
    const qsizetype close = content.indexOf(QLatin1String("</USER_REQUEST>"), start);
    return content.mid(start, close < 0 ? -1 : close - start);
}

QDateTime lineTime(const QJsonObject& object) {
    if (isGrokLine(object)) {
        // Since the epoch, in microseconds and whole seconds; older logs have
        // only the second.
        const QJsonValue us = object.value(QLatin1String("timestamp_us")), secs = object.value(QLatin1String("timestamp"));
        const double ms = us.isDouble() ? us.toDouble() / 1000 : secs.toDouble() * 1000;
        // Up to the year 9999: anything else isn't a time.
        return ms > 0 && ms < 253402300800000.0 ? QDateTime::fromMSecsSinceEpoch(qint64(ms), QTimeZone::UTC) : QDateTime();
    }
    QString raw = object.value(QLatin1String("timestamp")).toString();
    if (raw.isEmpty()) raw = object.value(QLatin1String("created_at")).toString();  // agy
    return scanner::parseTimestamp(raw);
}

QString askedFor(const QString& text) {
    // "/compact", "/model opus"; not "/home/me/shot.png what is this?".
    static const QRegularExpression slashCommand(QStringLiteral("^/[A-Za-z][\\w:.-]*(\\s|$)"));
    const QString trimmed = text.trimmed();
    return isWrapper(collapse(trimmed)) || slashCommand.match(trimmed).hasMatch() ? QString() : trimmed;
}

bool isGrokLine(const QJsonObject& object) {
    return object.value(QLatin1String("params")).toObject().value(QLatin1String("update")).isObject();
}

void GrokTurns::add(const QJsonObject& line) {
    const QJsonObject update = line.value(QLatin1String("params")).toObject().value(QLatin1String("update")).toObject();
    const QString kind = update.value(QLatin1String("sessionUpdate")).toString();
    const bool user = kind == QLatin1String("user_message_chunk");
    if (user || kind == QLatin1String("agent_message_chunk")) {
        const QJsonObject meta = update.value(QLatin1String("_meta")).toObject();
        // Prompts Grok sends itself, as when a background task ends.
        auto marked = [&meta](const char* key) {
            const QJsonValue v = meta.value(QLatin1String(key));
            return !v.isUndefined() && !v.isNull() && v != QJsonValue(false);
        };
        if (user && (marked("syntheticPrompt") || marked("hideFromScrollback"))) return finish();
        const QJsonValue index = meta.value(QLatin1String("promptIndex"));
        const std::optional<double> prompt = user && index.isDouble() ? std::optional(index.toDouble()) : std::nullopt;
        const transcript::Role role = user ? transcript::Role::User : transcript::Role::Assistant;
        if (!m_open || m_role != role || m_prompt != prompt) {
            finish();
            m_open = true;
            m_role = role;
            m_prompt = prompt;
            m_when = lineTime(line);
        } else if (m_backwards) {
            m_when = lineTime(line);
        }
        const QJsonObject content = update.value(QLatin1String("content")).toObject();
        const QString text = content.value(QLatin1String("text")).toString();
        m_pieces << text;
        const QString type = content.value(QLatin1String("type")).toString();
        if (user && (!text.trimmed().isEmpty() || (!type.isEmpty() && type != QLatin1String("text")))) prompted = true;
        return;
    }
    const bool call = kind == QLatin1String("tool_call");
    // What else is logged while a message is being written, such as a hook or
    // news of an earlier tool call, doesn't end it.
    if (call || kind == QLatin1String("agent_thought_chunk") || kind == QLatin1String("turn_completed")) finish();
    if (m_backwards || (!call && kind != QLatin1String("tool_call_update"))) return;
    const QString title = update.value(QLatin1String("title")).toString().trimmed();
    if (title.isEmpty()) return;
    const QString id = update.value(QLatin1String("toolCallId")).toString();
    if (const auto known = m_tools.constFind(id); !id.isEmpty() && known != m_tools.constEnd()) {
        turns[*known].text = title;
        return;
    }
    // One whose call had no title is shown where it got one.
    if (!call) finish();
    m_tools.insert(id, turns.size());
    turns.append({transcript::Role::Tool, title, lineTime(line)});
}

void GrokTurns::finish() {
    if (!m_open) return;
    m_open = false;
    if (m_backwards) std::reverse(m_pieces.begin(), m_pieces.end());
    const QString text = m_pieces.join(QString()).trimmed();
    m_pieces.clear();
    if (!text.isEmpty()) turns.append({m_role, text, m_when});
}

bool mayMatterToGrokMessages(const QByteArray& line) {
    // Quotes inside a JSON string are escaped, so these are whole values.
    for (const char* kind : {"\"agent_message_chunk\"", "\"user_message_chunk\"", "\"agent_thought_chunk\"", "\"tool_call\"",
                             "\"turn_completed\""})
        if (line.contains(kind)) return true;
    return false;
}

void forEachGrokMessageFromEnd(const QString& path, qint64 byteBudget,
                               const std::function<bool(const transcript::Turn&)>& handle) {
    GrokTurns log(true);
    bool more = true;
    auto passOn = [&] {
        for (const transcript::Turn& t : std::exchange(log.turns, {}))
            if (more) more = handle(t);
        return more;
    };
    forEachLineFromEnd(path, scanner::kMaxBytesPerLine, byteBudget, [&](const QByteArray& line) {
        if (!mayMatterToGrokMessages(line)) return true;
        if (const auto object = jsonObject(line)) log.add(*object);
        return passOn();
    });
    if (!more) return;
    log.finish();
    passOn();
}

QString typedPrompt(const QJsonObject& object, Agent agent) {
    QStringList pieces;
    auto add = [&pieces](const QString& text) {
        // Part by part: an injected reminder beside the prompt doesn't hide it.
        if (!isWrapper(collapse(text))) pieces << text.trimmed();
    };
    auto addContent = [&add](const QJsonValue& content) {
        if (content.isString()) add(content.toString());
        for (const QJsonValue& v : content.toArray()) {
            const QJsonObject part = v.toObject();
            const QString type = part.value(QLatin1String("type")).toString();
            if (type == QLatin1String("text") || type == QLatin1String("input_text"))
                add(part.value(QLatin1String("text")).toString());
        }
    };
    const QString type = object.value(QLatin1String("type")).toString();
    switch (agent) {
    case Agent::Claude: {
        for (const char* flag : {"isMeta", "isSidechain", "isCompactSummary"})
            if (object.value(QLatin1String(flag)).toBool()) return {};
        // Where Claude says where a message came from, only a person's counts.
        auto fromElsewhere = [](const QJsonObject& o) {
            const QString kind = o.value(QLatin1String("origin")).toObject().value(QLatin1String("kind")).toString();
            return !kind.isEmpty() && kind != QLatin1String("human");
        };
        if (type == QLatin1String("user")) {
            const QJsonObject message = object.value(QLatin1String("message")).toObject();
            if (fromElsewhere(object) || message.value(QLatin1String("role")).toString() != QLatin1String("user"))
                return {};
            addContent(message.value(QLatin1String("content")));
        } else if (type == QLatin1String("attachment")) {
            // A prompt typed while Claude was working.
            const QJsonObject a = object.value(QLatin1String("attachment")).toObject();
            if (a.value(QLatin1String("type")).toString() != QLatin1String("queued_command") || fromElsewhere(a) ||
                a.value(QLatin1String("isMeta")).toBool() ||
                a.value(QLatin1String("commandMode")).toString() != QLatin1String("prompt"))
                return {};
            addContent(a.value(QLatin1String("prompt")));
        }
        break;
    }
    case Agent::Codex: {
        if (type != QLatin1String("response_item") && type != QLatin1String("event_msg")) return {};
        const QJsonObject payload = object.value(QLatin1String("payload")).toObject();
        const QString payloadType = payload.value(QLatin1String("type")).toString();
        if (payloadType == QLatin1String("user_message"))
            add(payload.value(QLatin1String("message")).toString());
        else if (payloadType == QLatin1String("message") &&
                 payload.value(QLatin1String("role")).toString() == QLatin1String("user"))
            addContent(payload.value(QLatin1String("content")));
        break;
    }
    case Agent::Agy:
        if (type == QLatin1String("USER_INPUT") &&
            object.value(QLatin1String("source")).toString() == QLatin1String("USER_EXPLICIT"))
            add(agyUserText(object.value(QLatin1String("content")).toString()));
        break;
    case Agent::Pi: {
        const QJsonObject message = object.value(QLatin1String("message")).toObject();
        if (type == QLatin1String("message") && message.value(QLatin1String("role")).toString() == QLatin1String("user"))
            addContent(message.value(QLatin1String("content")));
        break;
    }
    case Agent::Grok:
        break;  // a prompt can be in several lines: see GrokTurns
    }
    return askedFor(pieces.join(QLatin1Char('\n')));
}

} // namespace detail

using detail::collapse;
using detail::isWrapper;

// MARK: - Record

QString agentName(Agent agent) {
    switch (agent) {
    case Agent::Claude: return QStringLiteral("claude");
    case Agent::Codex: return QStringLiteral("codex");
    case Agent::Agy: return QStringLiteral("agy");
    case Agent::Pi: return QStringLiteral("pi");
    case Agent::Grok: return QStringLiteral("grok");
    }
    return {};
}

QString agentLabel(Agent agent) {
    switch (agent) {
    case Agent::Claude: return QStringLiteral("Claude");
    case Agent::Codex: return QStringLiteral("Codex");
    case Agent::Agy: return QStringLiteral("Antigravity");
    case Agent::Pi: return QStringLiteral("Pi");
    case Agent::Grok: return QStringLiteral("Grok");
    }
    return {};
}

std::optional<Agent> agentFromName(const QString& name) {
    if (name == QLatin1String("claude")) return Agent::Claude;
    if (name == QLatin1String("codex")) return Agent::Codex;
    if (name == QLatin1String("agy")) return Agent::Agy;
    if (name == QLatin1String("pi")) return Agent::Pi;
    if (name == QLatin1String("grok")) return Agent::Grok;
    return std::nullopt;
}

QString Record::displayTitle() const {
    if (!aiTitle.isEmpty()) return aiTitle;
    return title;
}

QString Record::lastMessage() const {
    // A title made from the prompt is cut at 100 characters, so compare as much.
    const QString shown = displayTitle();
    const bool repeats = lastPrompt.compare(shown, Qt::CaseInsensitive) == 0 ||
                         (shown == title && detail::leftGraphemes(lastPrompt, 100) == title);
    return repeats ? QString() : lastPrompt;
}

QStringList Record::resumeArgv() const {
    // An id read from a session file that looks like an option would be
    // parsed as one (`--dangerously-skip-permissions`, say): none is run.
    if (resumeId.isEmpty() || resumeId.startsWith(QLatin1Char('-'))) return {};
    // The verbs differ: Codex takes a subcommand, the rest a flag.
    switch (agent) {
    case Agent::Claude: return {QStringLiteral("claude"), QStringLiteral("--resume"), resumeId};
    case Agent::Codex: return {QStringLiteral("codex"), QStringLiteral("resume"), resumeId};
    case Agent::Agy: return {QStringLiteral("agy"), QStringLiteral("--conversation"), resumeId};
    case Agent::Pi: return {QStringLiteral("pi"), QStringLiteral("--session"), resumeId};
    case Agent::Grok: return {QStringLiteral("grok"), QStringLiteral("--resume"), resumeId};
    }
    return {};
}

QStringList SessionIndex::claudeAttachArgv(const QByteArray& agentsJson, const QString& sessionId) {
    if (sessionId.isEmpty()) return {};
    const QJsonArray agents = QJsonDocument::fromJson(agentsJson).array();
    for (const QJsonValue& v : agents) {
        const QJsonObject a = v.toObject();
        if (a.value(QStringLiteral("sessionId")).toString() != sessionId) continue;
        if (a.value(QStringLiteral("kind")).toString() != QStringLiteral("background")) continue;
        // The short id `claude attach` takes; the full session id also works.
        QString id = a.value(QStringLiteral("id")).toString();
        if (id.isEmpty()) id = sessionId;
        if (id.startsWith(QLatin1Char('-'))) return {};
        return {QStringLiteral("claude"), QStringLiteral("attach"), id};
    }
    return {};
}

QVariantMap Record::toVariantMap() const {
    QVariantMap m{
        {QStringLiteral("agent"), agentName(agent)},
        {QStringLiteral("agentName"), agentLabel(agent)},
        {QStringLiteral("cwd"), cwd},
        {QStringLiteral("repo"), repo},
        {QStringLiteral("sessionId"), sessionId},
        {QStringLiteral("resumeId"), resumeId},
        {QStringLiteral("title"), title},
        {QStringLiteral("aiTitle"), aiTitle},
        {QStringLiteral("displayTitle"), displayTitle()},
        {QStringLiteral("resumeCommand"), resumeCommand},
        {QStringLiteral("resumeArgv"), resumeArgv()},
        {QStringLiteral("logPath"), logPath},
        {QStringLiteral("isRootThread"), isRootThread},
    };
    if (timestamp.isValid()) m.insert(QStringLiteral("timestamp"), timestamp);
    m.insert(QStringLiteral("lastPrompt"), lastPrompt);
    if (lastActivity.isValid()) m.insert(QStringLiteral("lastActivity"), lastActivity);
    return m;
}

namespace {

// Grok's log, in the session's own folder.
const QString kGrokLog = QStringLiteral("/updates.jsonl");

// The part of `path` that is the sessions folder of a workspace's sandboxed
// Grok, <sandboxes>/<workspace>/grok/.grok/sessions (groksandbox.h); empty for
// any other.
QString sandboxGrokRoot(const QString& path) {
    static const QRegularExpression root(QStringLiteral("\\A.*?/sandbox-agents/[^/]+/grok/\\.grok/sessions(?=/|\\z)"));
    return root.match(path).captured(0);
}

// Whether `path` is a plain file that no link under `root` leads to. What a
// sandbox wrote is read only where it is: not through a link in it, nor from a
// pipe, which could keep a reader waiting.
bool isPlainUnder(const QString& root, const QString& path) {
    const QFileInfo f(path);
    return f.isFile() && f.canonicalFilePath() == QFileInfo(root).canonicalFilePath() + path.mid(root.size());
}

// Whether a file of a Grok session can be read: in a sandbox's folder, only as
// above, from the workspace's own folder down.
bool isGrokFile(const QString& path) {
    const QString root = sandboxGrokRoot(path);
    return root.isEmpty() ? QFileInfo(path).isFile() : isPlainUnder(root.section(QLatin1Char('/'), 0, -4), path);
}

// What the summary.json beside a Grok log says of the session; empty fields
// when it's missing, broken, or doesn't say.
struct GrokSummary {
    QString id, cwd, title, kind;
    QDateTime created, lastActive;
};

QString grokSummaryPath(const QString& logPath) {
    return logPath.section(QLatin1Char('/'), 0, -2) + QStringLiteral("/summary.json");
}

GrokSummary grokSummary(const QString& logPath) {
    const QString path = grokSummaryPath(logPath);
    // Only the plain file Grok writes: a link leads elsewhere, and a pipe
    // would keep the reader waiting.
    QFile f(path);
    if (const QFileInfo info(path); !isGrokFile(path) || info.isSymLink() || !f.open(QIODevice::ReadOnly)) return {};
    const QJsonObject o = QJsonDocument::fromJson(f.read(scanner::kMaxBytesPerLine)).object();
    const QJsonObject info = o.value(QLatin1String("info")).toObject();
    GrokSummary s{info.value(QLatin1String("id")).toString(), info.value(QLatin1String("cwd")).toString(),
                  collapse(o.value(QLatin1String("generated_title")).toString()),
                  o.value(QLatin1String("session_kind")).toString(),
                  scanner::parseTimestamp(o.value(QLatin1String("created_at")).toString()),
                  scanner::parseTimestamp(o.value(QLatin1String("last_active_at")).toString())};
    if (s.title.isEmpty()) s.title = collapse(o.value(QLatin1String("session_summary")).toString());
    return s;
}

// Grok keeps a subagent's session among the person's, its task logged as a
// prompt is. (`grok -p` is "headless", and a fork isn't marked so.)
bool isGrokSubagent(const GrokSummary& s) { return s.kind == QLatin1String("subagent"); }

// The log of the session that started the one logged at `logPath`, or empty.
// Only the parent says so, in subagents/<the child's id>/meta.json, and it can
// be under another working directory.
QString grokParentLog(const QString& logPath) {
    const QString root = logPath.section(QLatin1Char('/'), 0, -4);
    const QString meta = QStringLiteral("/subagents/") + logPath.section(QLatin1Char('/'), -2, -2) + QStringLiteral("/meta.json");
    const auto folders = QDir::Dirs | QDir::NoDotAndDotDot;
    for (const QString& folder : QDir(root).entryList(folders, QDir::Name)) {
        const QString dir = root + QLatin1Char('/') + folder + QLatin1Char('/');
        for (const QString& id : QDir(dir).entryList(folders, QDir::Name)) {
            QFile f(dir + id + meta);
            if (!isGrokFile(f.fileName()) || !f.open(QIODevice::ReadOnly)) continue;
            // One copied along with a session names the first.
            const QString parent = QJsonDocument::fromJson(f.read(scanner::kMaxBytesPerLine)).object()
                                       .value(QLatin1String("parent_session_id")).toString();
            if (parent.isEmpty() || parent == id) return dir + id + kGrokLog;
        }
    }
    return {};
}

QString grokSessionId(const QString& logPath, const GrokSummary& summary) {
    // A sandbox could write another's there: its folder has the name it's found by.
    return summary.id.isEmpty() || !sandboxGrokRoot(logPath).isEmpty() ? logPath.section(QLatin1Char('/'), -2, -2) : summary.id;
}

// The session that a subagent's belongs to: its parent's, or that one's if it is
// a subagent's too. Empty when it can't be told.
QString grokRootSession(QString logPath) {
    for (int depth = 0; depth < 16; ++depth) {
        logPath = grokParentLog(logPath);
        if (logPath.isEmpty()) return {};
        const GrokSummary summary = grokSummary(logPath);
        if (!isGrokSubagent(summary)) return grokSessionId(logPath, summary);
    }
    return {};
}

// <sandboxes>/<workspace>/agy/<n>/.gemini/antigravity-cli
const QString kSandboxAgyRoot = QStringLiteral("/.gemini/antigravity-cli");

QStringList sandboxAgyRoots(const QString& sandboxes) {
    QStringList out;
    if (sandboxes.isEmpty()) return out;
    const auto folders = QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks;
    for (const QString& workspace : QDir(sandboxes).entryList(folders, QDir::Name)) {
        const QString agy = sandboxes + QLatin1Char('/') + workspace + QStringLiteral("/agy");
        for (const QString& n : QDir(agy).entryList(folders, QDir::Name))
            if (const QString root = agy + QLatin1Char('/') + n + kSandboxAgyRoot; QFileInfo(root).isDir()) out << root;
    }
    return out;
}

// The workspace whose sandboxes have agy's folder `root`, or Grok's sessions in
// it, from the note Cortland keeps where they can't write.
QString sandboxWorkspace(const QString& root) {
    const int below = root.endsWith(QLatin1String("/grok/.grok/sessions")) ? -4 : -5;
    QFile f(root.section(QLatin1Char('/'), 0, below) + QStringLiteral("/workspace.json"));
    if (!f.open(QIODevice::ReadOnly)) return {};
    return QJsonDocument::fromJson(f.read(64 * 1024)).object().value(QLatin1String("root")).toString();
}

bool isSandboxAgyRoot(const QString& root) { return root.section(QLatin1Char('/'), -4, -4) == QLatin1String("agy"); }

bool isPlainFile(const QString& path) { return isPlainUnder(path.section(kSandboxAgyRoot, 0, 0), path); }

// <sandboxes>/<workspace>/grok/.grok/sessions
QStringList sandboxGrokRoots(const QString& sandboxes) {
    QStringList out;
    if (sandboxes.isEmpty()) return out;
    for (const QString& workspace : QDir(sandboxes).entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks, QDir::Name)) {
        const QString grok = sandboxes + QLatin1Char('/') + workspace + QStringLiteral("/grok/.grok");
        if (const QFileInfo sessions(grok + QStringLiteral("/sessions")); sessions.isDir() && !sessions.isSymLink())
            out << sessions.filePath();
    }
    return out;
}

} // namespace

Roots Roots::forHome(const QString& home) {
    return {home + QStringLiteral("/.claude/projects"), home + QStringLiteral("/.codex/sessions"),
            home + QStringLiteral("/.gemini/antigravity-cli"), home + QStringLiteral("/.pi/agent/sessions"),
            pathutil::stateDir(home) + QStringLiteral("/sandbox-agents"), home + QStringLiteral("/.grok/sessions")};
}

std::optional<Agent> agentForLog(const QString& path, const Roots& roots) {
    if (!path.startsWith(QLatin1Char('/')) || !path.endsWith(QStringLiteral(".jsonl"))) return std::nullopt;
    const QFileInfo file(path);
    // The log may not be written yet at SessionStart; its directory must be.
    const QString dir = QFileInfo(file.absolutePath()).canonicalFilePath();
    if (dir.isEmpty()) return std::nullopt;
    const QString resolved = file.exists() ? file.canonicalFilePath() : dir + QLatin1Char('/') + file.fileName();
    // In a sandbox's folder, a link in it is no way to any log.
    for (const QString& root : sandboxGrokRoots(roots.agySandboxes)) {
        const QString clean = QDir::cleanPath(path);
        if (!clean.startsWith(root + QLatin1Char('/')) && !resolved.startsWith(QFileInfo(root).canonicalFilePath() + QLatin1Char('/')))
            continue;
        const QString real = QFileInfo(root).canonicalFilePath() + QLatin1Char('/');
        const QString rest = clean.startsWith(root + QLatin1Char('/')) ? clean.mid(root.size() + 1) : clean.mid(real.size());
        return resolved == real + rest && resolved.endsWith(kGrokLog) ? std::optional(Agent::Grok) : std::nullopt;
    }
    const std::pair<QString, Agent> all[] = {{roots.claudeProjects, Agent::Claude},
                                             {roots.codexSessions, Agent::Codex},
                                             {roots.agyRoot, Agent::Agy},
                                             {roots.piSessions, Agent::Pi},
                                             {roots.grokSessions, Agent::Grok}};
    for (const auto& [root, agent] : all) {
        const QString r = QFileInfo(root).canonicalFilePath();
        if (r.isEmpty() || !resolved.startsWith(r + QLatin1Char('/'))) continue;
        if (agent == Agent::Grok && !resolved.endsWith(kGrokLog)) return std::nullopt;
        return agent;
    }
    for (const QString& root : sandboxAgyRoots(roots.agySandboxes))
        if (resolved.startsWith(QFileInfo(root).canonicalFilePath() + QLatin1Char('/'))) return Agent::Agy;
    return std::nullopt;
}

bool isAgentLog(const QString& path, const Roots& roots) { return agentForLog(path, roots).has_value(); }

QString defaultCacheDirectory(const QString& home) {
    // XDG_CACHE_HOME is honoured only for the real home: a test that injects a
    // home must not write into the person's own cache because the variable is
    // set in their environment.
    if (home.isEmpty()) {
        const QString xdg = QString::fromLocal8Bit(qgetenv("XDG_CACHE_HOME"));
        // The spec says a relative value is invalid and must be ignored.
        if (!xdg.isEmpty() && QDir::isAbsolutePath(xdg)) return xdg + QStringLiteral("/cortland");
        return QDir::homePath() + QStringLiteral("/.cache/cortland");
    }
    return home + QStringLiteral("/.cache/cortland");
}

QString defaultCachePath(const QString& home) {
    return defaultCacheDirectory(home) + QStringLiteral("/session-recall-cache.json");
}

QString defaultLedgerPath(const QString& home) {
    return defaultCacheDirectory(home) + QStringLiteral("/session-launch-ledger.jsonl");
}

// MARK: - Line reader

bool forEachLine(const QString& path, qint64 maxLineBytes,
                 const std::function<bool(const QByteArray&, qint64, bool)>& handle) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return false;

    constexpr qint64 kChunk = 1 << 16;
    QByteArray chunk(kChunk, Qt::Uninitialized);
    // The line being assembled: `buffer` holds at most maxLineBytes of it,
    // `consumed` counts every byte of it read from disk.
    QByteArray buffer;
    qint64 consumed = 0;
    bool truncated = false;

    auto append = [&](const char* data, qint64 size) {
        const qint64 room = maxLineBytes - buffer.size();
        if (size <= room) {
            buffer.append(data, size);
            return;
        }
        truncated = true;
        if (room > 0) buffer.append(data, room);
    };

    for (;;) {
        const qint64 got = file.read(chunk.data(), kChunk);
        if (got <= 0) break;
        const char* data = chunk.constData();
        qint64 start = 0;
        while (start < got) {
            const char* nl = static_cast<const char*>(memchr(data + start, '\n', size_t(got - start)));
            if (!nl) {
                append(data + start, got - start);
                consumed += got - start;
                break;
            }
            const qint64 end = nl - data;
            append(data + start, end - start);
            consumed += end - start + 1;  // and the newline
            const bool keepGoing = handle(buffer, consumed, truncated);
            buffer.clear();
            consumed = 0;
            truncated = false;
            if (!keepGoing) return true;
            start = end + 1;
        }
    }
    // A last line with no newline (a live log mid-append) is still a record.
    if (consumed > 0) handle(buffer, consumed, truncated);
    return true;
}

bool forEachLineFromEnd(const QString& path, qint64 maxLineBytes, qint64 byteBudget,
                        const std::function<bool(const QByteArray&)>& handle) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Unbuffered)) return false;
    const qint64 size = file.size();
    qint64 pos = size;
    qint64 chunkSize = 1 << 16;
    QByteArray chunk;
    // The line whose start is still to be found, as the pieces read so far,
    // its end first. Split only at newlines, so no character is ever cut.
    QList<QByteArray> pieces;
    qint64 held = 0;
    bool tooLong = false;

    auto keep = [&](const char* data, qint64 n) {
        held += n;
        if (held > maxLineBytes) {
            tooLong = true;
            pieces.clear();
        }
        if (!tooLong && n > 0) pieces.append(QByteArray(data, n));
    };
    auto finishLine = [&] {
        QByteArray line;
        if (!tooLong) {
            line.reserve(held);
            for (auto it = pieces.crbegin(); it != pieces.crend(); ++it) line += *it;
        }
        pieces.clear();
        held = 0;
        tooLong = false;
        return line.isEmpty() || handle(line);
    };

    while (pos > 0) {
        const qint64 want = std::min({chunkSize, pos, byteBudget - (size - pos)});
        if (want <= 0) return true;
        chunk.resize(want);
        // A short read means the file changed underneath; stop with what's known.
        if (!file.seek(pos - want) || file.read(chunk.data(), want) != want) return true;
        pos -= want;
        const char* data = chunk.constData();
        qint64 end = want;
        while (const char* nl = static_cast<const char*>(memrchr(data, '\n', size_t(end)))) {
            const qint64 at = nl - data;
            keep(nl + 1, end - at - 1);
            if (!finishLine()) return true;
            end = at;
        }
        keep(data, end);
        // Most searches end in the first chunk; the rest want bigger reads.
        chunkSize = std::min<qint64>(chunkSize * 2, 1 << 20);
    }
    finishLine();
    return true;
}

// MARK: - Scanner

namespace scanner {
namespace {

// Text from a message's `content`: a bare string, or the text-bearing parts of
// a list (`text` for Claude and Pi, `input_text` for Codex), so tool results, tool
// calls and images never become a title.
QString textFromContent(const QJsonValue& content) {
    if (content.isString()) return content.toString();
    if (!content.isArray()) return {};
    QStringList pieces;
    for (const QJsonValue& v : content.toArray()) {
        const QJsonObject part = v.toObject();
        const QString type = part.value(QLatin1String("type")).toString();
        const QJsonValue text = part.value(QLatin1String("text"));
        if ((type == QLatin1String("text") || type == QLatin1String("input_text")) && text.isString())
            pieces << text.toString();
    }
    return pieces.join(QLatin1Char('\n'));
}

QDateTime timestampFrom(const QJsonValue& v) {
    return v.isString() ? parseTimestamp(v.toString()) : QDateTime();
}

QDateTime fileModificationDate(const QString& path) {
    const auto ns = cache::modificationTimeNs(path);
    if (!ns) return {};
    return QDateTime::fromMSecsSinceEpoch(*ns / 1'000'000, QTimeZone::UTC);
}

// Streams a log's objects to `handle` until it returns false or the line cap
// is reached; the cap counts every line, blank and malformed included, so it
// bounds the read. Records past kMaxBytesPerLine are skipped unparsed.
bool forEachRecord(const QString& path, const std::function<bool(const QJsonObject&)>& handle) {
    int seen = 0;
    return forEachLine(path, kMaxBytesPerLine, [&](const QByteArray& line, qint64, bool truncated) {
        ++seen;
        if (!truncated) {
            if (const auto object = detail::jsonObject(line); object && !handle(*object)) return false;
        }
        return seen < kMaxLinesPerFile;
    });
}

// True for more than a few words, so for a prompt that says what it's about.
bool isSubstantial(const QString& collapsed) {
    qsizetype words = collapsed.count(QLatin1Char(' ')) + 1;
    // Chinese and Japanese don't space their words; two characters make about one.
    qsizetype ideographs = 0;
    for (const QChar c : collapsed) {
        const QChar::Script s = c.script();
        if (s == QChar::Script_Han || s == QChar::Script_Hiragana || s == QChar::Script_Katakana) ++ideographs;
    }
    return words + ideographs / 2 > 3;
}

// Whether a raw line could hold a prompt, told without parsing it: nearly all
// of a log is replies and tool output. Text inside a JSON string has its quotes
// escaped, so a quoted word is always a key or a whole value.
bool mayHoldPrompt(const QByteArray& line, Agent agent) {
    switch (agent) {
    case Agent::Claude:
        return (line.contains("\"user\"") && !line.contains("\"tool_result\"")) || line.contains("\"queued_command\"");
    case Agent::Codex: return line.contains("\"user_message\"") || line.contains("\"user\"");
    case Agent::Agy: return line.contains("\"USER_EXPLICIT\"");
    case Agent::Pi: return line.contains("\"user\"");
    case Agent::Grok: return line.contains("\"user_message_chunk\"");
    }
    return true;
}

// Fills in lastPrompt and lastActivity, reading back from the end of the log.
void findLastPrompt(Record& r) {
    bool found = false;
    // The last one stands unless it is short and an earlier one isn't.
    auto take = [&](const QString& prompt, const QDateTime& when) {
        if (!found) r.lastActivity = when;
        if (!found || (!isSubstantial(r.lastPrompt) && isSubstantial(prompt)))
            r.lastPrompt = detail::leftGraphemes(prompt, 200);
        found = true;
    };
    if (r.agent == Agent::Grok) {
        detail::forEachGrokMessageFromEnd(r.logPath, kMaxLastPromptBytes, [&](const transcript::Turn& t) {
            if (t.role != transcript::Role::User) return true;
            if (const QString prompt = collapse(detail::askedFor(t.text)); !prompt.isEmpty()) take(prompt, t.when);
            return !isSubstantial(r.lastPrompt);
        });
        return;
    }
    forEachLineFromEnd(r.logPath, kMaxBytesPerLine, kMaxLastPromptBytes, [&](const QByteArray& line) {
        // A prompt that doesn't say when it was sent takes the time of the
        // closest line before it that does.
        const bool needsTime = found && !r.lastActivity.isValid();
        if (!needsTime && !mayHoldPrompt(line, r.agent)) return true;
        const auto object = detail::jsonObject(line);
        if (!object) return true;
        if (needsTime) r.lastActivity = detail::lineTime(*object);
        const QString prompt = collapse(detail::typedPrompt(*object, r.agent));
        if (!prompt.isEmpty()) take(prompt, detail::lineTime(*object));
        return !(r.lastActivity.isValid() && isSubstantial(r.lastPrompt));
    });
}

Record makeRecord(Agent agent, const QString& cwd, const QString& sessionId, const QString& resumeId,
                  const QDateTime& timestamp, const std::optional<QString>& title, const QString& aiTitle,
                  const QString& logPath, bool isRootThread = true) {
    Record r;
    r.agent = agent;
    r.cwd = cwd;
    r.repo = repoFromCwd(cwd);
    r.sessionId = sessionId;
    r.resumeId = resumeId;
    r.timestamp = timestamp;
    r.title = detail::leftGraphemes(title.value_or(QStringLiteral("(no prompt found)")), 100);
    r.aiTitle = aiTitle;
    r.resumeCommand = buildResumeCommand(agent, resumeId, cwd);
    r.logPath = logPath;
    r.isRootThread = isRootThread;
    return r;
}

QStringList visibleEntries(const QString& dir, QDir::Filters filters) {
    // Hidden entries are skipped, as the agents never write logs there.
    return QDir(dir).entryList(filters | QDir::NoDotAndDotDot, QDir::Name);
}

// What agy's conversation index says about one conversation.
struct AgySummary {
    QString cwd;     // the first workspace, as a local path
    QString title;   // agy's generated title; often empty
    QString parent;  // the parent conversation of a subagent
};

// One row of <root>/conversation_summaries.db, opened read-only (agy may be
// writing it; WAL lets a reader in). A private connection per call, because a
// scan runs on worker threads and a QSqlDatabase belongs to one thread.
// cortlandd, which only finds and reads conversations, is built without SQL.
#ifndef QT_SQL_LIB
std::optional<AgySummary> agySummary(const QString&, const QString&) { return std::nullopt; }
#else
std::optional<AgySummary> agySummary(const QString& root, const QString& conversationId) {
    const QString dbPath = root + QStringLiteral("/conversation_summaries.db");
    if (!QFileInfo(dbPath).isReadable()) return std::nullopt;
    // A sandbox's is read as it stands, without the files SQLite keeps beside
    // it: those are the sandbox's too, and SQLite would open or make them.
    const bool sandboxed = isSandboxAgyRoot(root);
    if (sandboxed && !isPlainFile(dbPath)) return std::nullopt;
    static std::atomic<int> serial{0};
    const QString name = QStringLiteral("cortland-agy-%1").arg(serial++);
    std::optional<AgySummary> out;
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
        db.setDatabaseName(sandboxed ? QString::fromLatin1(QUrl::fromLocalFile(dbPath).toEncoded()) + QStringLiteral("?immutable=1")
                                     : dbPath);
        db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY;QSQLITE_BUSY_TIMEOUT=1000") +
                             (sandboxed ? QStringLiteral(";QSQLITE_OPEN_URI") : QString()));
        if (db.open()) {
            QSqlQuery q(db);
            q.prepare(QStringLiteral("SELECT workspace_uris, title, parent_conversation_id FROM conversation_summaries "
                                     "WHERE conversation_id = ?"));
            q.addBindValue(conversationId);
            if (q.exec() && q.next()) {
                AgySummary s;
                // workspace_uris is a JSON array of file:// URIs.
                const QJsonArray uris = QJsonDocument::fromJson(q.value(0).toString().toUtf8()).array();
                for (const QJsonValue& v : uris) {
                    const QUrl url(v.toString());
                    if (url.isLocalFile()) {
                        s.cwd = url.toLocalFile();
                        break;
                    }
                }
                s.title = collapse(q.value(1).toString());
                s.parent = q.value(2).toString();
                out = s;
            }
            db.close();
        }
    }
    QSqlDatabase::removeDatabase(name);
    return out;
}
#endif

// Codex files logs by date (YYYY/MM/DD), three levels down. Linked
// directories are not followed, and the walk stops at a depth no layout
// reaches, so a symlink loop or a runaway tree can't recurse forever.
constexpr int kCodexMaxDepth = 8;

void collectCodexLogs(const QString& dir, QStringList& out, int depth = 0) {
    for (const QString& name : visibleEntries(dir, QDir::Files)) {
        if (name.startsWith(QLatin1String("rollout-")) && name.endsWith(QLatin1String(".jsonl")))
            out << dir + QLatin1Char('/') + name;
    }
    if (depth >= kCodexMaxDepth) return;
    for (const QString& sub : visibleEntries(dir, QDir::Dirs | QDir::NoSymLinks))
        collectCodexLogs(dir + QLatin1Char('/') + sub, out, depth + 1);
}

} // namespace

QByteArray trimmedAsciiWhitespace(const QByteArray& line) {
    // A CRLF file leaves a '\r' behind after the newline split.
    auto isSpace = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    qsizetype first = 0, last = line.size();
    while (first < last && isSpace(line[first])) ++first;
    while (last > first && isSpace(line[last - 1])) --last;
    return line.mid(first, last - first);
}

QDateTime parseTimestamp(const QString& raw) {
    const QString s = raw.trimmed();
    if (s.isEmpty()) return {};
    // RFC 3339 only, with an explicit zone, as ISO8601DateFormatter's
    // internet-date-time does; Qt alone would also take bare dates and
    // zone-less local times, which would be read in this machine's zone.
    static const QRegularExpression shape(
        QStringLiteral("^\\d{4}-\\d{2}-\\d{2}T\\d{2}:\\d{2}:\\d{2}(\\.\\d+)?(Z|[+-]\\d{2}:\\d{2})$"),
        QRegularExpression::CaseInsensitiveOption);
    if (!shape.match(s).hasMatch()) return {};
    QDateTime dt = QDateTime::fromString(s, Qt::ISODateWithMs);
    if (!dt.isValid()) return {};
    return dt.toUTC();
}

QString repoFromCwd(const QString& cwd) {
    QString trimmed = cwd;
    while (trimmed.size() > 1 && trimmed.endsWith(QLatin1Char('/'))) trimmed.chop(1);
    const QStringList parts = trimmed.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    return parts.isEmpty() ? QString() : parts.last();
}

static QString shellQuoted(const QString& word) {
    // Left bare when nothing in it means anything to a shell, so the common
    // command reads as typed.
    static const QRegularExpression plain(QStringLiteral("^[A-Za-z0-9/._+\\-@%:,=]+$"));
    if (plain.match(word).hasMatch()) return word;
    return QLatin1Char('\'') + QString(word).replace(QLatin1Char('\''), QStringLiteral("'\\''")) + QLatin1Char('\'');
}

QString buildResumeCommand(Agent agent, const QString& resumeId, const QString& cwd) {
    // The cwd and id come from session files on disk: pasted into a shell,
    // neither may run anything or pass as an option.
    if (resumeId.isEmpty() || resumeId.startsWith(QLatin1Char('-'))) return {};
    QString verb;
    switch (agent) {
    case Agent::Claude: verb = QStringLiteral("claude --resume"); break;
    case Agent::Codex: verb = QStringLiteral("codex resume"); break;
    case Agent::Agy: verb = QStringLiteral("agy --conversation"); break;
    case Agent::Pi: verb = QStringLiteral("pi --session"); break;
    case Agent::Grok: verb = QStringLiteral("grok --resume"); break;
    }
    const QString command = verb + QLatin1Char(' ') + shellQuoted(resumeId);
    // With no known cwd the person has to cd there themselves.
    if (cwd.isEmpty()) return command;
    const QString cd = cwd.startsWith(QLatin1Char('-')) ? QStringLiteral("cd -- ") : QStringLiteral("cd ");
    return cd + shellQuoted(cwd) + QStringLiteral(" && ") + command;
}

std::optional<Record> parseClaudeSession(const QString& path) {
    const QString sessionId = QFileInfo(path).completeBaseName();
    std::optional<QString> cwd, title;
    QDateTime timestamp;
    QString aiTitle;

    const bool opened = forEachRecord(path, [&](const QJsonObject& record) {
        const QString type = record.value(QLatin1String("type")).toString();
        if (!cwd) {
            if (const QJsonValue v = record.value(QLatin1String("cwd")); v.isString()) cwd = v.toString();
        }
        if (!timestamp.isValid()) timestamp = timestampFrom(record.value(QLatin1String("timestamp")));
        // Claude writes its own title on an `ai-title` line, which can come after
        // the first prompt, so the whole window is read.
        if (aiTitle.isEmpty() && type == QLatin1String("ai-title")) {
            if (const QJsonValue v = record.value(QLatin1String("aiTitle")); v.isString())
                aiTitle = collapse(v.toString());
        }
        if (!title && type == QLatin1String("user")) {
            const QJsonObject message = record.value(QLatin1String("message")).toObject();
            if (message.value(QLatin1String("role")).toString() == QLatin1String("user")) {
                const QString candidate = collapse(textFromContent(message.value(QLatin1String("content"))));
                if (!isWrapper(candidate)) title = candidate;
            }
        }
        return true;
    });
    if (!opened) return std::nullopt;

    // The cwd comes from the record field alone; see Record::cwd.
    if (!timestamp.isValid()) timestamp = fileModificationDate(path);
    Record r = makeRecord(Agent::Claude, cwd.value_or(QString()), sessionId, sessionId, timestamp, title, aiTitle,
                          path);
    findLastPrompt(r);
    return r;
}

std::optional<Record> parseCodexRollout(const QString& path) {
    std::optional<QString> cwd, title, sessionId, rolloutId, threadSource;
    QDateTime timestamp;

    const bool opened = forEachRecord(path, [&](const QJsonObject& record) {
        const QString type = record.value(QLatin1String("type")).toString();
        const QJsonValue payloadValue = record.value(QLatin1String("payload"));
        const QJsonObject payload = payloadValue.toObject();

        if (type == QLatin1String("session_meta") && payloadValue.isObject()) {
            auto take = [&](const char* key, std::optional<QString>& into) {
                if (const QJsonValue v = payload.value(QLatin1String(key)); v.isString()) into = v.toString();
            };
            take("cwd", cwd);
            take("session_id", sessionId);
            take("id", rolloutId);
            take("thread_source", threadSource);
            if (!timestamp.isValid()) {
                timestamp = timestampFrom(payload.value(QLatin1String("timestamp")));
                if (!timestamp.isValid()) timestamp = timestampFrom(record.value(QLatin1String("timestamp")));
            }
        }
        if (!timestamp.isValid()) timestamp = timestampFrom(record.value(QLatin1String("timestamp")));

        // Codex carries the human prompt on two channels, response_item/message
        // with content parts and event_msg/user_message with a plain string;
        // reading only one mislabels real sessions.
        if (!title && (type == QLatin1String("response_item") || type == QLatin1String("event_msg")) &&
            payloadValue.isObject()) {
            const QString payloadType = payload.value(QLatin1String("type")).toString();
            QString candidate;
            if (payloadType == QLatin1String("message") &&
                payload.value(QLatin1String("role")).toString() == QLatin1String("user")) {
                candidate = collapse(textFromContent(payload.value(QLatin1String("content"))));
            } else if (payloadType == QLatin1String("user_message")) {
                if (const QJsonValue m = payload.value(QLatin1String("message")); m.isString())
                    candidate = collapse(m.toString());
            }
            if (!isWrapper(candidate)) title = candidate;
        }
        // Codex has no ai-title, so once all three are in hand the rest of the
        // file can go unread.
        return !(cwd && timestamp.isValid() && title);
    });
    if (!opened) return std::nullopt;

    // Codex writes one rollout per thread. The root has thread_source "user",
    // or equivalently an id equal to its session_id; subagent threads don't.
    // Decided from the raw session_meta values, before the fallbacks below, so a
    // subagent is never mistaken for a root.
    const bool isRootThread = threadSource == QStringLiteral("user") || (rolloutId && sessionId && *rolloutId == *sessionId);

    const QString stem = QFileInfo(path).completeBaseName();
    if (!rolloutId) {
        // rollout-<timestamp>-<uuid>: the uuid is the last five dash-separated parts.
        const QStringList parts = stem.split(QLatin1Char('-'), Qt::SkipEmptyParts);
        rolloutId = parts.size() >= 5 ? parts.mid(parts.size() - 5).join(QLatin1Char('-')) : stem;
    }
    const QString resumeId = *rolloutId;
    if (!timestamp.isValid()) timestamp = fileModificationDate(path);

    Record r = makeRecord(Agent::Codex, cwd.value_or(QString()), sessionId.value_or(resumeId), resumeId, timestamp,
                          title, QString(), path, isRootThread);
    // A subagent's prompts are the agent's. Not !isRootThread: a log from
    // before Codex recorded threads isn't known to be a root, but is a person's.
    if (!threadSource || *threadSource == QLatin1String("user")) findLastPrompt(r);
    return r;
}

std::optional<Record> parseAgyTranscript(const QString& path) {
    // .../<root>/brain/<conversation>/.system_generated/logs/transcript_full.jsonl
    const QString conversationId = path.section(QLatin1Char('/'), -4, -4);
    const QString root = path.section(QLatin1Char('/'), 0, -6);
    std::optional<QString> title;
    QDateTime timestamp;

    const bool opened = forEachRecord(path, [&](const QJsonObject& step) {
        if (!timestamp.isValid()) timestamp = timestampFrom(step.value(QLatin1String("created_at")));
        // USER_EXPLICIT is typed; other sources are injected.
        if (!title && step.value(QLatin1String("type")).toString() == QLatin1String("USER_INPUT") &&
            step.value(QLatin1String("source")).toString() == QLatin1String("USER_EXPLICIT")) {
            const QString candidate =
                collapse(detail::agyUserText(step.value(QLatin1String("content")).toString()));
            if (!isWrapper(candidate)) title = candidate;
        }
        return !(timestamp.isValid() && title);
    });
    if (!opened) return std::nullopt;
    if (!timestamp.isValid()) timestamp = fileModificationDate(path);

    AgySummary summary = agySummary(root, conversationId).value_or(AgySummary());
    if (summary.cwd.isEmpty() && isSandboxAgyRoot(root)) summary.cwd = sandboxWorkspace(root);
    // A subagent's conversation joins its parent's session, so dedupeSessions
    // keeps the parent's row.
    const bool isRoot = summary.parent.isEmpty();
    Record r = makeRecord(Agent::Agy, summary.cwd, isRoot ? conversationId : summary.parent, conversationId, timestamp,
                          title, summary.title, path, isRoot);
    if (isRoot) findLastPrompt(r);  // a subagent's prompts are the agent's
    return r;
}

std::optional<Record> parsePiSession(const QString& path) {
    std::optional<QString> cwd, title;
    QString sessionId;
    QDateTime timestamp;

    const bool opened = forEachRecord(path, [&](const QJsonObject& record) {
        const QString type = record.value(QLatin1String("type")).toString();
        if (type == QLatin1String("session")) {
            if (sessionId.isEmpty()) sessionId = record.value(QLatin1String("id")).toString();
            if (const QJsonValue v = record.value(QLatin1String("cwd")); !cwd && v.isString()) cwd = v.toString();
        }
        if (!timestamp.isValid()) timestamp = timestampFrom(record.value(QLatin1String("timestamp")));
        if (!title && type == QLatin1String("message")) {
            const QJsonObject message = record.value(QLatin1String("message")).toObject();
            if (message.value(QLatin1String("role")).toString() == QLatin1String("user")) {
                const QString candidate = collapse(textFromContent(message.value(QLatin1String("content"))));
                if (!isWrapper(candidate)) title = candidate;
            }
        }
        return sessionId.isEmpty() || !cwd || !timestamp.isValid() || !title;
    });
    if (!opened) return std::nullopt;

    // The session can be named at any time, and again: the last name counts,
    // so it is looked for from the end, past the lines read above.
    QString name;
    forEachLineFromEnd(path, kMaxBytesPerLine, kMaxLastPromptBytes, [&](const QByteArray& line) {
        if (!line.contains("\"session_info\"")) return true;
        const auto object = detail::jsonObject(line);
        if (!object || object->value(QLatin1String("type")).toString() != QLatin1String("session_info")) return true;
        const QJsonValue v = object->value(QLatin1String("name"));
        if (!v.isString()) return true;
        name = collapse(v.toString());
        return false;
    });

    // <timestamp>_<id>.jsonl
    if (sessionId.isEmpty()) sessionId = QFileInfo(path).completeBaseName().section(QLatin1Char('_'), -1);
    if (!timestamp.isValid()) timestamp = fileModificationDate(path);
    Record r = makeRecord(Agent::Pi, cwd.value_or(QString()), sessionId, sessionId, timestamp, title, name, path);
    findLastPrompt(r);
    return r;
}

QString grokTitle(const QString& path) { return grokSummary(path).title; }

std::optional<Record> parseGrokSession(const QString& path) {
    detail::GrokTurns log;
    std::optional<QString> title;
    QDateTime timestamp;
    qsizetype seen = 0;
    auto findTitle = [&] {
        for (; seen < log.turns.size() && !title; ++seen)
            if (const QString text = collapse(log.turns[seen].text);
                log.turns[seen].role == transcript::Role::User && !isWrapper(text))
                title = text;
    };
    // No cap on the lines: an answer takes many, so the first prompt that counts
    // can be far in. Only those that can matter are parsed.
    const bool opened = forEachLine(path, kMaxBytesPerLine, [&](const QByteArray& line, qint64, bool truncated) {
        if (truncated || (timestamp.isValid() && !detail::mayMatterToGrokMessages(line))) return true;
        const auto object = detail::jsonObject(line);
        if (!object) return true;
        if (!timestamp.isValid()) timestamp = detail::lineTime(*object);
        log.add(*object);
        findTitle();
        return !title;
    });
    if (!opened) return std::nullopt;
    log.finish();
    findTitle();
    if (!log.prompted) return std::nullopt;

    const GrokSummary summary = grokSummary(path);
    const QString id = grokSessionId(path, summary);
    // A subagent's joins its parent's session, as agy's does; with no parent to
    // be found it's left out, never shown as the person's.
    const bool isRoot = !isGrokSubagent(summary);
    const QString session = isRoot ? id : grokRootSession(path);
    if (session.isEmpty()) return std::nullopt;
    if (summary.created.isValid()) timestamp = summary.created;
    if (!timestamp.isValid()) timestamp = fileModificationDate(path);
    // A sandbox's are its workspace's, wherever it says it was.
    const QString sandbox = sandboxGrokRoot(path);
    const QString cwd = sandbox.isEmpty() ? summary.cwd : sandboxWorkspace(sandbox);
    Record r = makeRecord(Agent::Grok, cwd, session, id, timestamp, title, summary.title, path, isRoot);
    if (!isRoot) return r;  // its prompts are the agent's
    findLastPrompt(r);
    if (!r.lastActivity.isValid()) r.lastActivity = summary.lastActive;
    return r;
}

std::optional<Record> parse(const DiscoveredLog& log) {
    switch (log.agent) {
    case Agent::Claude: return parseClaudeSession(log.path);
    case Agent::Codex: return parseCodexRollout(log.path);
    case Agent::Agy: return parseAgyTranscript(log.path);
    case Agent::Pi: return parsePiSession(log.path);
    case Agent::Grok: return parseGrokSession(log.path);
    }
    return std::nullopt;
}

QList<DiscoveredLog> discoverLogs(const Roots& roots) {
    QList<DiscoveredLog> logs;
    // Claude and Pi: a folder for each working directory, a file for each session.
    auto addFolders = [&logs](const QString& root, Agent agent) {
        if (root.isEmpty()) return;
        for (const QString& folder : visibleEntries(root, QDir::Dirs)) {
            const QString dir = root + QLatin1Char('/') + folder;
            for (const QString& name : visibleEntries(dir, QDir::Files))
                if (name.endsWith(QLatin1String(".jsonl"))) logs.append({dir + QLatin1Char('/') + name, agent});
        }
    };
    addFolders(roots.claudeProjects, Agent::Claude);
    QStringList codex;
    collectCodexLogs(roots.codexSessions, codex);
    for (const QString& p : codex) logs.append({p, Agent::Codex});
    // The transcript sits under a hidden directory, so it is named outright
    // rather than listed.
    const QString transcript = QStringLiteral("/.system_generated/logs/transcript_full.jsonl");
    if (!roots.agyRoot.isEmpty()) {
        const QString brain = roots.agyRoot + QStringLiteral("/brain");
        const QString sandboxes = QFileInfo(roots.agySandboxes).canonicalFilePath();
        for (const QString& id : visibleEntries(brain, QDir::Dirs)) {
            const QFileInfo folder(brain + QLatin1Char('/') + id);
            if (folder.isSymLink() && !sandboxes.isEmpty() && folder.canonicalFilePath().startsWith(sandboxes + QLatin1Char('/')))
                continue;
            if (const QString p = folder.filePath() + transcript; QFileInfo(p).isFile()) logs.append({p, Agent::Agy});
        }
    }
    for (const QString& root : sandboxAgyRoots(roots.agySandboxes))
        for (const QString& id : visibleEntries(root + QStringLiteral("/brain"), QDir::Dirs | QDir::NoSymLinks))
            if (const QString p = root + QStringLiteral("/brain/") + id + transcript; isPlainFile(p)) logs.append({p, Agent::Agy});
    addFolders(roots.piSessions, Agent::Pi);
    // A folder for each working directory, and in it one for each session.
    if (!roots.grokSessions.isEmpty()) {
        for (const QString& folder : visibleEntries(roots.grokSessions, QDir::Dirs)) {
            const QString dir = roots.grokSessions + QLatin1Char('/') + folder;
            for (const QString& id : visibleEntries(dir, QDir::Dirs))
                if (const QString p = dir + QLatin1Char('/') + id + kGrokLog; QFileInfo(p).isFile()) logs.append({p, Agent::Grok});
        }
    }
    for (const QString& root : sandboxGrokRoots(roots.agySandboxes)) {
        for (const QString& folder : visibleEntries(root, QDir::Dirs | QDir::NoSymLinks)) {
            const QString dir = root + QLatin1Char('/') + folder;
            for (const QString& id : visibleEntries(dir, QDir::Dirs | QDir::NoSymLinks))
                if (const QString p = dir + QLatin1Char('/') + id + kGrokLog; isGrokFile(p)) logs.append({p, Agent::Grok});
        }
    }
    return logs;
}

} // namespace scanner

HeldLog findConversation(const QString& conversation, const Roots& roots) {
    static const QRegularExpression valid(QStringLiteral("^(claude|codex|agy|grok):([A-Za-z0-9][A-Za-z0-9._-]{0,127})$"));
    const auto m = valid.match(conversation);
    if (!m.hasMatch()) return {};
    const Agent agent = *agentFromName(m.captured(1));
    const QString id = m.captured(2);
    QStringList under;
    if (agent == Agent::Claude) under << roots.claudeProjects;
    else if (agent == Agent::Codex) under << roots.codexSessions;
    else if (agent == Agent::Grok) under << roots.grokSessions << sandboxGrokRoots(roots.agySandboxes);
    else under << roots.agyRoot << sandboxAgyRoots(roots.agySandboxes);
    for (const scanner::DiscoveredLog& log : scanner::discoverLogs(roots)) {
        if (log.agent != agent) continue;
        const QString file = log.path.section(QLatin1Char('/'), -1);
        const bool named = agent == Agent::Claude  ? file == id + QStringLiteral(".jsonl")
                           : agent == Agent::Codex ? file.endsWith(QLatin1Char('-') + id + QStringLiteral(".jsonl"))
                           : agent == Agent::Grok  ? log.path.section(QLatin1Char('/'), -2, -2) == id
                                                   : log.path.section(QLatin1Char('/'), -4, -4) == id;
        if (!named || (agent == Agent::Grok && isGrokSubagent(grokSummary(log.path)))) continue;
        const int fd = ::open(QFile::encodeName(log.path).constData(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        HeldLog held{std::shared_ptr<int>(new int(fd), [](int* p) { ::close(*p); delete p; }), agent, log.path};
        // Where what was opened really is: a link on the way leads elsewhere.
        struct stat st {};
        const QString real = QFile::symLinkTarget(held.path());
        const bool plain = std::any_of(under.cbegin(), under.cend(), [&](const QString& root) {
            return log.path.startsWith(root + QLatin1Char('/')) &&
                   real == QFileInfo(root).canonicalFilePath() + log.path.mid(root.size());
        });
        if (plain && ::fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) return held;
    }
    return {};
}

QString conversationFolder(const HeldLog& log) {
    if (!log.ok()) return {};
    if (log.agent == Agent::Agy) {
        const qsizetype at = log.logPath.indexOf(kSandboxAgyRoot + QStringLiteral("/brain/"));
        return at < 0 ? QString() : sandboxWorkspace(log.logPath.left(at + kSandboxAgyRoot.size()));
    }
    if (log.agent == Agent::Grok) {
        const QString root = sandboxGrokRoot(log.logPath);
        return root.isEmpty() ? grokSummary(log.logPath).cwd : sandboxWorkspace(root);
    }
    QString cwd;
    int lines = 0;
    forEachLine(log.path(), scanner::kMaxBytesPerLine, [&](const QByteArray& line, qint64, bool) {
        if (const auto o = detail::jsonObject(line)) {
            cwd = o->value(QLatin1String("cwd")).toString();
            if (cwd.isEmpty()) cwd = o->value(QLatin1String("payload")).toObject().value(QLatin1String("cwd")).toString();
        }
        return cwd.isEmpty() && ++lines < scanner::kMaxLinesPerFile;
    });
    return cwd;
}

namespace scanner {

QList<Record> scan(const Roots& roots) {
    QList<Record> records;
    for (const DiscoveredLog& log : discoverLogs(roots)) {
        if (auto r = parse(log)) records.append(std::move(*r));
    }
    return records;
}

} // namespace scanner

// MARK: - Cache

namespace cache {
namespace {

// Scans on different threads each rewrite the whole file, so they take turns.
QMutex& cacheLock() {
    static QMutex m;
    return m;
}

// What a record holds. Bump it when records gain something only a re-parse can
// fill in. 2: lastPrompt and lastActivity.
constexpr int kVersion = 2;

QString isoMs(const QDateTime& dt) { return dt.toUTC().toString(Qt::ISODateWithMs); }

QJsonObject recordToJson(const Record& r) {
    QJsonObject o{
        {QStringLiteral("agent"), agentName(r.agent)},
        {QStringLiteral("sessionID"), r.sessionId},
        {QStringLiteral("resumeID"), r.resumeId},
        {QStringLiteral("title"), r.title},
        {QStringLiteral("resumeCommand"), r.resumeCommand},
        {QStringLiteral("logPath"), r.logPath},
        {QStringLiteral("isRootThread"), r.isRootThread},
    };
    if (!r.cwd.isEmpty()) o.insert(QStringLiteral("cwd"), r.cwd);
    if (!r.repo.isEmpty()) o.insert(QStringLiteral("repo"), r.repo);
    if (r.timestamp.isValid()) o.insert(QStringLiteral("timestamp"), isoMs(r.timestamp));
    if (!r.lastPrompt.isEmpty()) o.insert(QStringLiteral("lastPrompt"), r.lastPrompt);
    if (r.lastActivity.isValid()) o.insert(QStringLiteral("lastActivity"), isoMs(r.lastActivity));
    if (!r.aiTitle.isEmpty()) o.insert(QStringLiteral("aiTitle"), r.aiTitle);
    return o;
}

// Fields added after the first release are optional, so an older cache still
// loads: isRootThread defaults to true. Fields no longer used are ignored.
std::optional<Record> recordFromJson(const QJsonObject& o) {
    const auto agent = agentFromName(o.value(QLatin1String("agent")).toString());
    for (const char* key : {"sessionID", "resumeID", "title", "resumeCommand", "logPath"})
        if (!o.value(QLatin1String(key)).isString()) return std::nullopt;
    if (!agent) return std::nullopt;
    Record r;
    r.agent = *agent;
    r.cwd = o.value(QLatin1String("cwd")).toString();
    r.repo = o.value(QLatin1String("repo")).toString();
    r.sessionId = o.value(QLatin1String("sessionID")).toString();
    r.resumeId = o.value(QLatin1String("resumeID")).toString();
    if (const QJsonValue ts = o.value(QLatin1String("timestamp")); ts.isString())
        r.timestamp = QDateTime::fromString(ts.toString(), Qt::ISODateWithMs).toUTC();
    if (const QJsonValue ts = o.value(QLatin1String("lastActivity")); ts.isString())
        r.lastActivity = QDateTime::fromString(ts.toString(), Qt::ISODateWithMs).toUTC();
    r.lastPrompt = o.value(QLatin1String("lastPrompt")).toString();
    r.title = o.value(QLatin1String("title")).toString();
    r.aiTitle = o.value(QLatin1String("aiTitle")).toString();
    r.resumeCommand = o.value(QLatin1String("resumeCommand")).toString();
    r.logPath = o.value(QLatin1String("logPath")).toString();
    r.isRootThread = o.value(QLatin1String("isRootThread")).toBool(true);
    return r;
}

QList<Entry> loadUnlocked(const QString& cachePath) {
    QFile f(cachePath);
    if (!f.open(QIODevice::ReadOnly)) return {};
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll());
    const bool current = doc.object().value(QLatin1String("version")).toInt() == kVersion;
    QList<Entry> entries;
    for (const QJsonValue& v : doc.object().value(QLatin1String("entries")).toArray()) {
        const QJsonObject o = v.toObject();
        const QJsonValue path = o.value(QLatin1String("path"));
        const auto record = recordFromJson(o.value(QLatin1String("record")).toObject());
        // A bad entry costs only its own re-parse, not the whole cache's.
        if (!path.isString() || !record) continue;
        Entry e;
        e.path = path.toString();
        // Nanoseconds as a string: a JSON number is a double to most readers,
        // and a double can't hold a nanosecond timestamp exactly.
        // Another version's entry matches no file's mtime, so its log is
        // parsed again.
        e.mtimeNs = current ? o.value(QLatin1String("mtimeNs")).toString().toLongLong() : 0;
        e.record = *record;
        entries.append(std::move(e));
    }
    return entries;
}

bool saveUnlocked(const QList<Entry>& entries, const QString& cachePath) {
    QJsonArray array;
    for (const Entry& e : entries) {
        QJsonObject o{
            {QStringLiteral("path"), e.path},
            {QStringLiteral("mtimeNs"), QString::number(e.mtimeNs)},
            {QStringLiteral("record"), recordToJson(e.record)},
        };
        array.append(o);
    }
    QDir().mkpath(QFileInfo(cachePath).absolutePath());
    QSaveFile f(cachePath);
    if (!f.open(QIODevice::WriteOnly)) return false;
    f.write(QJsonDocument(QJsonObject{{QStringLiteral("version"), kVersion}, {QStringLiteral("entries"), array}})
                .toJson(QJsonDocument::Compact));
    return f.commit();
}

} // namespace

std::optional<qint64> modificationTimeNs(const QString& path) {
    // stat(2) rather than QFileInfo, whose times stop at milliseconds: a live
    // log appended to twice within one millisecond would otherwise look
    // unchanged to the cache.
    struct stat st;
    if (::stat(QFile::encodeName(path).constData(), &st) != 0) return std::nullopt;
    return qint64(st.st_mtim.tv_sec) * 1'000'000'000 + st.st_mtim.tv_nsec;
}

QList<Entry> load(const QString& cachePath) {
    QMutexLocker lock(&cacheLock());
    return loadUnlocked(cachePath);
}

bool save(const QList<Entry>& entries, const QString& cachePath) {
    QMutexLocker lock(&cacheLock());
    return saveUnlocked(entries, cachePath);
}

QList<Record> refresh(const Roots& roots, const QString& cachePath) {
    QMutexLocker lock(&cacheLock());
    QHash<QString, Entry> byPath;
    for (Entry& e : loadUnlocked(cachePath)) byPath.insert(e.path, std::move(e));

    QList<Entry> entries;
    for (const scanner::DiscoveredLog& log : scanner::discoverLogs(roots)) {
        auto mtime = modificationTimeNs(log.path);
        // Grok can write the title, or the person change it, after the log.
        if (log.agent == Agent::Grok && mtime)
            mtime = std::max(*mtime, modificationTimeNs(grokSummaryPath(log.path)).value_or(0));
        if (mtime) {
            const auto cached = byPath.constFind(log.path);
            if (cached != byPath.constEnd() && cached->mtimeNs == *mtime) {
                entries.append(*cached);  // unchanged since the last scan
                continue;
            }
        }
        // New, modified, or un-stat'able: parse it. An unreadable log drops out.
        auto record = scanner::parse(log);
        if (!record) continue;
        Entry e;
        e.path = log.path;
        e.mtimeNs = mtime.value_or(0);
        e.record = std::move(*record);
        entries.append(std::move(e));
    }

    saveUnlocked(entries, cachePath);
    QList<Record> records;
    records.reserve(entries.size());
    for (const Entry& e : entries) records.append(e.record);
    return records;
}

} // namespace cache

// MARK: - Launch ledger

namespace ledger {
namespace {

QThreadPool& writer() {
    // One thread, so appends land in the order the launches happened.
    static QThreadPool* pool = [] {
        auto* p = new QThreadPool;
        p->setMaxThreadCount(1);
        p->setExpiryTimeout(5000);
        return p;
    }();
    return *pool;
}

QByteArray encode(const Entry& e) {
    QJsonObject o{
        {QStringLiteral("agent"), e.agent},
        {QStringLiteral("cwd"), e.cwd},
        // Whole seconds, as the Mac app writes them; matching uses a ±3 minute window.
        {QStringLiteral("timestamp"), e.timestamp.toUTC().toString(Qt::ISODate)},
    };
    if (!e.branch.isEmpty()) o.insert(QStringLiteral("branch"), e.branch);
    return QJsonDocument(o).toJson(QJsonDocument::Compact) + '\n';
}

std::optional<Entry> decode(const QByteArray& line) {
    const auto o = detail::jsonObject(line);
    if (!o) return std::nullopt;
    const QJsonValue agent = o->value(QLatin1String("agent"));
    const QJsonValue cwd = o->value(QLatin1String("cwd"));
    const QDateTime ts = QDateTime::fromString(o->value(QLatin1String("timestamp")).toString(), Qt::ISODateWithMs);
    if (!agent.isString() || !cwd.isString() || !ts.isValid()) return std::nullopt;
    return Entry{agent.toString(), cwd.toString(), o->value(QLatin1String("branch")).toString(), ts.toUTC()};
}

void append(const Entry& e, const QString& path) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    // O_APPEND makes the one write land whole at the end.
    if (f.open(QIODevice::WriteOnly | QIODevice::Append)) f.write(encode(e));
}

} // namespace

QString agentNameForCommand(const QStringList& argv) {
    if (argv.isEmpty() || argv.first().isEmpty()) return {};
    const QString base = argv.first().section(QLatin1Char('/'), -1);
    if (agentFromName(base)) return base;
    return base == QLatin1String("antigravity") ? QStringLiteral("agy") : QString();
}

std::optional<Entry> recordSync(const QStringList& argv, const QString& cwd, const QString& ledgerPath,
                                const QDateTime& now, const std::function<QString(const QString&)>& resolveBranch) {
    const QString agent = agentNameForCommand(argv);
    if (agent.isEmpty()) return std::nullopt;
    Entry e{agent, cwd, resolveBranch ? resolveBranch(cwd) : gitBranch(cwd), now.toUTC()};
    append(e, ledgerPath.isEmpty() ? defaultLedgerPath() : ledgerPath);
    return e;
}

void record(const QStringList& argv, const QString& cwd, const QString& ledgerPath) {
    // Checked here too, so a non-agent launch doesn't even reach the thread.
    if (agentNameForCommand(argv).isEmpty()) return;
    const QDateTime now = QDateTime::currentDateTimeUtc();
    writer().start([argv, cwd, ledgerPath, now] { recordSync(argv, cwd, ledgerPath, now); });
}

void waitForPendingWrites() { writer().waitForDone(); }

QList<Entry> entries(const QString& ledgerPath) {
    const QString path = ledgerPath.isEmpty() ? defaultLedgerPath() : ledgerPath;
    QList<Entry> result;
    forEachLine(path, std::numeric_limits<qint64>::max(), [&](const QByteArray& line, qint64, bool) {
        if (auto e = decode(line)) result.append(std::move(*e));
        return true;
    });
    if (result.size() > kMaxEntries) {
        // Bound an always-appended file without rotation or an index.
        result = result.mid(result.size() - kTrimTo);
        QByteArray data;
        for (const Entry& e : result) data += encode(e);
        QSaveFile f(path);
        if (f.open(QIODevice::WriteOnly)) {
            f.write(data);
            f.commit();
        }
    }
    return result;
}

QList<Record> backfillCwds(const QList<Record>& records, const QList<Entry>& entries, qint64 windowSecs) {
    if (entries.isEmpty()) return records;
    QList<Record> out = records;
    for (Record& r : out) {
        if (!r.cwd.isEmpty() || !r.timestamp.isValid()) continue;
        const QString agent = agentName(r.agent);
        const Entry* match = nullptr;
        int count = 0;
        for (const Entry& e : entries) {
            if (e.agent == agent && qAbs(e.timestamp.msecsTo(r.timestamp)) <= windowSecs * 1000) {
                match = &e;
                ++count;
            }
        }
        // Two launches in the window could be either session; guessing would
        // resume in the wrong directory.
        if (count != 1) continue;
        r.cwd = match->cwd;
        r.repo = scanner::repoFromCwd(r.cwd);
        r.resumeCommand = scanner::buildResumeCommand(r.agent, r.resumeId, r.cwd);
    }
    return out;
}

QString gitBranch(const QString& cwd) {
    QProcess p;
    p.setStandardInputFile(QProcess::nullDevice());
    p.setStandardErrorFile(QProcess::nullDevice());
    // The cwd is any directory a session ran in: a repository there mustn't
    // run its fsmonitor hook, or ask for credentials.
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("GIT_TERMINAL_PROMPT"), QStringLiteral("0"));
    env.insert(QStringLiteral("GIT_ASKPASS"), QString());
    env.insert(QStringLiteral("SSH_ASKPASS"), QString());
    p.setProcessEnvironment(env);
    p.start(QStringLiteral("git"), {QStringLiteral("-c"), QStringLiteral("core.fsmonitor=false"), QStringLiteral("-C"),
                                    cwd, QStringLiteral("rev-parse"), QStringLiteral("--abbrev-ref"),
                                    QStringLiteral("HEAD")});
    if (!p.waitForFinished(2000)) {
        p.kill();
        p.waitForFinished(1000);
        return {};
    }
    if (p.exitStatus() != QProcess::NormalExit || p.exitCode() != 0) return {};
    const QString branch = QString::fromUtf8(p.readAllStandardOutput()).trimmed();
    return branch == QLatin1String("HEAD") ? QString() : branch;  // HEAD means detached
}

} // namespace ledger

} // namespace sessionrecall
