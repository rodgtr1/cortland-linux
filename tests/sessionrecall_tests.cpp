// Session Recall core tests, ported from the Mac app's SessionRecall*Tests,
// SessionTranscriptTests and SessionLaunchLedgerTests. Every test builds its
// own temp tree; the golden fixtures under fixtures/sessionrecall are read only.

#include "sessionrecall.h"
#include "sessionrecallmodel.h"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QSignalSpy>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QTest>
#include <QElapsedTimer>
#include <atomic>
#include <thread>

using namespace sessionrecall;

namespace {

QString fixtures() { return QStringLiteral(SESSIONRECALL_FIXTURES); }

bool writeFile(const QString& path, const QByteArray& data) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly)) return false;
    return f.write(data) == data.size();
}

QByteArray jsonl(const QList<QJsonObject>& objects) {
    QByteArray out;
    for (const QJsonObject& o : objects) out += QJsonDocument(o).toJson(QJsonDocument::Compact) + '\n';
    return out;
}

QByteArray userLine(const QString& text) {
    return QJsonDocument(QJsonObject{
                             {"type", "user"},
                             {"message", QJsonObject{{"role", "user"},
                                                     {"content", QJsonArray{QJsonObject{{"type", "text"},
                                                                                        {"text", text}}}}}}})
               .toJson(QJsonDocument::Compact) +
           '\n';
}

Record makeRecord(Agent agent, const QString& cwd, const QString& title, const QDateTime& ts,
                  const QString& resumeId, const QString& aiTitle = {}) {
    Record r;
    r.agent = agent;
    r.cwd = cwd;
    r.repo = scanner::repoFromCwd(cwd);
    r.sessionId = resumeId;
    r.resumeId = resumeId;
    r.timestamp = ts;
    r.title = title;
    r.aiTitle = aiTitle;
    r.resumeCommand = "cmd " + resumeId;
    r.logPath = "/tmp/" + resumeId + ".jsonl";
    return r;
}

Record codex(const QString& sessionId, const QString& resumeId, bool root, const QDateTime& ts = {}) {
    Record r = makeRecord(Agent::Codex, "/Users/travis/Repos/x", "t", ts, resumeId);
    r.sessionId = sessionId;
    r.isRootThread = root;
    return r;
}

QDateTime epoch(qint64 secs) { return QDateTime::fromSecsSinceEpoch(secs, QTimeZone::UTC); }

QStringList resumeIds(const QList<Record>& records) {
    QStringList ids;
    for (const Record& r : records) ids << r.resumeId;
    return ids;
}

QString blob(const QStringList& lines) { return lines.join('\n'); }

} // namespace

class SessionRecallTests : public QObject {
    Q_OBJECT

    QTemporaryDir* m_tmp = nullptr;
    QString tmp(const QString& rel) const { return m_tmp->filePath(rel); }

    QString writeLog(const QByteArray& data, const QString& name = "log.jsonl") {
        const QString path = tmp(name);
        if (!writeFile(path, data)) qFatal("could not write %s", qPrintable(path));
        return path;
    }

    // A minimal real Claude log under <tmp>/home/.claude/projects/<project>.
    QString writeClaudeLog(const QString& project, const QString& sessionId, const QString& cwd, const QString& title,
                           const QString& ts = "2026-07-01T10:00:00.000Z") {
        const QString path = tmp("home/.claude/projects/" + project + "/" + sessionId + ".jsonl");
        writeFile(path, jsonl({QJsonObject{{"type", "user"},
                                           {"cwd", cwd},
                                           {"timestamp", ts},
                                           {"message", QJsonObject{{"role", "user"}, {"content", title}}}}}));
        return path;
    }

    QString writeCodexLog(const QString& rolloutId, const QString& cwd, const QString& title,
                          const QString& ts = "2026-07-05T12:00:00.000Z", const QString& threadSource = {}) {
        QJsonObject payload{{"cwd", cwd}, {"session_id", "sess-" + rolloutId}, {"id", rolloutId}, {"timestamp", ts}};
        if (!threadSource.isEmpty()) payload.insert("thread_source", threadSource);
        const QString path = tmp("home/.codex/sessions/2026/07/rollout-2026-07-05-" + rolloutId + ".jsonl");
        writeFile(path, jsonl({QJsonObject{{"type", "session_meta"}, {"payload", payload}},
                               QJsonObject{{"type", "event_msg"},
                                           {"payload", QJsonObject{{"type", "user_message"}, {"message", title}}}}}));
        return path;
    }

    // An agy conversation: its transcript under brain/<id>/.system_generated,
    // and, when `cwd` is set, its row in conversation_summaries.db (agy's real
    // schema, trimmed to the columns Cortland reads).
    QString writeAgyConversation(const QString& id, const QByteArray& transcript, const QString& cwd = {},
                                 const QString& title = {}, const QString& parent = {},
                                 const QString& in = "home/.gemini/antigravity-cli") {
        const QString root = tmp(in);
        const QString path = root + "/brain/" + id + "/.system_generated/logs/transcript_full.jsonl";
        writeFile(path, transcript);
        if (!cwd.isEmpty()) {
            const QString name = "agy-fixture-" + id;
            {
                QSqlDatabase db = QSqlDatabase::addDatabase("QSQLITE", name);
                db.setDatabaseName(root + "/conversation_summaries.db");
                if (!db.open()) qFatal("could not open the agy fixture db");
                QSqlQuery q(db);
                q.exec("CREATE TABLE IF NOT EXISTS conversation_summaries (conversation_id text, title text NOT NULL "
                       "DEFAULT '', workspace_uris text NOT NULL, parent_conversation_id text NOT NULL DEFAULT '', "
                       "PRIMARY KEY (conversation_id))");
                q.prepare("INSERT INTO conversation_summaries VALUES (?, ?, ?, ?)");
                q.addBindValue(id);
                // A null QString binds as SQL NULL; agy's columns are NOT NULL.
                q.addBindValue(title.isEmpty() ? QStringLiteral("") : title);
                q.addBindValue(QString("[\"file://%1\"]").arg(cwd));
                q.addBindValue(parent.isEmpty() ? QStringLiteral("") : parent);
                if (!q.exec()) qFatal("could not insert the agy fixture row: %s", qPrintable(q.lastError().text()));
                db.close();
            }
            QSqlDatabase::removeDatabase(name);
        }
        return path;
    }

    static QByteArray agyTranscript(const QString& prompt) {
        return jsonl({QJsonObject{{"step_index", 0}, {"source", "USER_EXPLICIT"}, {"type", "USER_INPUT"},
                                  {"created_at", "2026-11-27T18:03:32Z"},
                                  {"content", "<USER_REQUEST>\n" + prompt +
                                                  "\n</USER_REQUEST>\n<ADDITIONAL_METADATA>\nThe current local time is: "
                                                  "x\n</ADDITIONAL_METADATA>"}},
                      QJsonObject{{"step_index", 1}, {"source", "MODEL"}, {"type", "PLANNER_RESPONSE"},
                                  {"model", "gemini-4-neon"}, {"input_tokens", 10}, {"output_tokens", 2},
                                  {"tool_calls", QJsonArray{QJsonObject{
                                                     {"name", "run_command"},
                                                     {"args", QJsonObject{{"CommandLine", "make check"},
                                                                          {"toolSummary", "Run the checks"}}}}}}},
                      QJsonObject{{"step_index", 2}, {"source", "MODEL"}, {"type", "GENERIC"},
                                  {"content", "SECRET TOOL OUTPUT"}},
                      QJsonObject{{"step_index", 3}, {"source", "MODEL"}, {"type", "PLANNER_RESPONSE"},
                                  {"content", "All checks pass."}},
                      QJsonObject{{"step_index", 3}, {"source", "MODEL"}, {"type", "PLANNER_RESPONSE"},
                                  {"content", "All checks pass."}}});
    }

    // A Pi log as Pi writes them, under <tmp>/home/.pi/agent/sessions.
    QString writePiLog(const QString& name, const QByteArray& data) {
        const QString path = tmp("home/.pi/agent/sessions/--work-app--/" + name);
        writeFile(path, data);
        return path;
    }
    static QJsonObject piHeader(const QString& id = "01a2-b3c4") {
        return {{"type", "session"}, {"version", 3}, {"id", id}, {"timestamp", "2026-12-03T16:23:41.172Z"}, {"cwd", "/work/app"}};
    }
    static QJsonObject piMessage(const QString& role, const QJsonValue& content, const QString& ts) {
        return {{"type", "message"}, {"id", "m"}, {"timestamp", ts}, {"message", QJsonObject{{"role", role}, {"content", content}}}};
    }
    static QJsonObject piName(const QString& name) {
        return {{"type", "session_info"}, {"id", "i"}, {"timestamp", "2026-12-03T16:25:00.000Z"}, {"name", name}};
    }
    static QJsonArray piText(const QString& text) { return {QJsonObject{{"type", "text"}, {"text", text}}}; }
    // The same session as the Mac's PiSessionRecallTests.
    static QList<QJsonObject> piSession() {
        return {piHeader(),
                {{"type", "model_change"}, {"timestamp", "2026-12-03T16:23:41.236Z"}, {"modelId", "claude-opus-5-5"}},
                piMessage("system", "You are a coding assistant", "2026-12-03T16:23:53.549Z"),
                piMessage("user", QJsonArray{QJsonObject{{"type", "text"}, {"text", "why does   the\napp crash"}},
                                             QJsonObject{{"type", "image"}, {"data", "AAAA"}}},
                          "2026-12-03T16:23:54.000Z"),
                piMessage("assistant",
                          QJsonArray{QJsonObject{{"type", "thinking"}, {"thinking", "secret plan"}},
                                     QJsonObject{{"type", "text"}, {"text", "Checking crash logs."}},
                                     QJsonObject{{"type", "toolCall"}, {"id", "t1"}, {"name", "bash"},
                                                 {"arguments", QJsonObject{{"command", "ls ~/Library/Logs/DiagnosticReports"}}}}},
                          "2026-12-03T16:23:55.000Z"),
                piMessage("toolResult", piText("secret-output.ips"), "2026-12-03T16:23:56.000Z"),
                {{"type", "message"}, {"timestamp", "2026-12-03T16:23:57.000Z"},
                 {"message", QJsonObject{{"role", "bashExecution"}, {"command", "secret-command"}, {"output", "secret-output"},
                                         {"content", "secret-output"}}}},
                piName("Old name"), piName("Crash   hunt")};
    }

    Roots roots() const { return Roots::forHome(tmp("home")); }
    QString cachePath() const { return tmp("cache/session-recall-cache.json"); }
    QList<Record> refresh() const { return cache::refresh(roots(), cachePath()); }

private slots:
    void init() {
        m_tmp = new QTemporaryDir;
        QVERIFY(m_tmp->isValid());
    }
    void cleanup() {
        delete m_tmp;
        m_tmp = nullptr;
    }

    // MARK: - Discovery

    // A symlink loop under the Codex sessions folder is not followed (it
    // recursed until the stack overflowed), and logs beside it are found.
    void codexDiscoverySkipsSymlinkLoops() {
        const QString day = tmp("home/.codex/sessions/2026/11/28");
        QVERIFY(QDir().mkpath(day));
        QVERIFY(writeFile(day + "/rollout-a.jsonl", "{}\n"));
        QVERIFY(QFile::link(tmp("home/.codex/sessions"), day + "/loop"));
        QVERIFY(QFile::link(tmp("home/.codex/sessions/2026"), tmp("home/.codex/sessions/2026/11/again")));
        const QList<scanner::DiscoveredLog> logs = scanner::discoverLogs(roots());
        QCOMPARE(logs.size(), 1);
        QCOMPARE(logs[0].path, day + "/rollout-a.jsonl");
        QVERIFY(logs[0].agent == Agent::Codex);
    }

    // MARK: - Parser: golden contract

    void allFixturesMatchGoldenContract() {
        const QList<Record> records = scanner::scan(Roots::forHome(fixtures() + "/home"));
        QFile f(fixtures() + "/expected.json");
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QJsonArray expected = QJsonDocument::fromJson(f.readAll()).object().value("records").toArray();
        QCOMPARE(records.size(), expected.size());

        QHash<QString, Record> produced;
        for (const Record& r : records) produced.insert(agentName(r.agent) + "|" + r.resumeId, r);

        for (const QJsonValue& v : expected) {
            const QJsonObject want = v.toObject();
            const QString key = want["agent"].toString() + "|" + want["resume_id"].toString();
            QVERIFY2(produced.contains(key), qPrintable("no parsed record for " + key));
            const Record got = produced.value(key);
            QCOMPARE(agentName(got.agent), want["agent"].toString());
            QCOMPARE(got.sessionId, want["session_id"].toString());
            QCOMPARE(got.resumeId, want["resume_id"].toString());
            QCOMPARE(got.title, want["title"].toString());
            QCOMPARE(got.aiTitle, want["ai_title"].toString());  // null reads as ""
            QCOMPARE(got.timestamp, QDateTime::fromString(want["timestamp"].toString(), Qt::ISODate));
            if (want["cwd_recovery"].toString() == "in-record") {
                QCOMPARE(got.cwd, want["cwd"].toString());
                QCOMPARE(got.repo, want["repo"].toString());
                QCOMPARE(got.resumeCommand, QStringLiteral("cd %1 && %2 %3")
                                                .arg(got.cwd, got.agent == Agent::Claude ? "claude --resume"
                                                                                         : "codex resume",
                                                     got.resumeId));
            } else {
                // The encoded directory name is lossy, so no cwd is guessed.
                QVERIFY(got.cwd.isEmpty());
                QVERIFY(got.repo.isEmpty());
                QCOMPARE(got.resumeCommand, "claude --resume " + got.resumeId);
            }
        }
    }

    // MARK: - Parser: streamed reads and caps

    void scannerStopsAtTheLineCap() {
        QByteArray data;
        for (int i = 0; i < 2400; ++i)
            data += "{\"type\":\"assistant\",\"message\":{\"role\":\"assistant\",\"content\":[{\"type\":\"text\","
                    "\"text\":\"filler " +
                    QByteArray::number(i) + "\"}]}}\n";
        data += userLine("PAST THE CAP");
        const auto r = scanner::parseClaudeSession(writeLog(data, "capped.jsonl"));
        QVERIFY(r);
        QCOMPARE(r->title, QStringLiteral("(no prompt found)"));
    }

    void scannerReadsUpToTheLineCap() {
        QByteArray data;
        for (int i = 0; i < 1900; ++i)
            data += "{\"type\":\"assistant\",\"message\":{\"role\":\"assistant\",\"content\":[{\"type\":\"text\","
                    "\"text\":\"filler\"}]}}\n";
        data += "{\"type\":\"user\",\"cwd\":\"/repo\",\"message\":{\"role\":\"user\",\"content\":[{\"type\":\"text\","
                "\"text\":\"INSIDE THE CAP\"}]}}\n";
        const auto r = scanner::parseClaudeSession(writeLog(data, "within-cap.jsonl"));
        QVERIFY(r);
        QCOMPARE(r->title, QStringLiteral("INSIDE THE CAP"));
        QCOMPARE(r->cwd, QStringLiteral("/repo"));
    }

    void scannerSkipsBlankAndMalformedLines() {
        const QByteArray data = "\r\n   \nnot json at all\n  {\"type\":\"user\",\"cwd\":\"/repo\",\"message\":{\"role\":"
                                "\"user\",\"content\":[{\"type\":\"text\",\"text\":\"still parsed\"}]}}  \r\n";
        const auto r = scanner::parseClaudeSession(writeLog(data, "messy.jsonl"));
        QVERIFY(r);
        QCOMPARE(r->title, QStringLiteral("still parsed"));
        QCOMPARE(r->cwd, QStringLiteral("/repo"));
    }

    void scannerSkipsAGiantRecordAndKeepsScanning() {
        const QByteArray giant(scanner::kMaxBytesPerLine + 1024, 'x');
        QByteArray data = "{\"type\":\"user\",\"message\":{\"role\":\"user\",\"content\":[{\"type\":\"tool_result\","
                          "\"text\":\"" +
                          giant + "\"}]}}\n";
        data += "{\"type\":\"user\",\"cwd\":\"/repo\",\"message\":{\"role\":\"user\",\"content\":[{\"type\":\"text\","
                "\"text\":\"THE REAL PROMPT\"}]}}\n";
        const auto r = scanner::parseClaudeSession(writeLog(data, "giant-record.jsonl"));
        QVERIFY(r);
        QCOMPARE(r->title, QStringLiteral("THE REAL PROMPT"));
        QCOMPARE(r->cwd, QStringLiteral("/repo"));
    }

    void scannerBoundsALogWithNoNewlines() {
        const auto r =
            scanner::parseClaudeSession(writeLog(QByteArray(scanner::kMaxBytesPerLine + 512, 'y'), "no-newline.jsonl"));
        QVERIFY(r);
        QCOMPARE(r->title, QStringLiteral("(no prompt found)"));
        QVERIFY(r->cwd.isEmpty());
    }

    void scannerStillPicksUpAnAITitleAfterThePrompt() {
        const QByteArray data =
            "{\"type\":\"user\",\"cwd\":\"/repo\",\"message\":{\"role\":\"user\",\"content\":[{\"type\":\"text\","
            "\"text\":\"first prompt\"}]}}\n"
            "{\"type\":\"assistant\",\"message\":{\"role\":\"assistant\",\"content\":[{\"type\":\"text\",\"text\":"
            "\"working\"}]}}\n"
            "{\"type\":\"ai-title\",\"aiTitle\":\"Fixing the flaky test\"}";
        const auto r = scanner::parseClaudeSession(writeLog(data, "late-ai-title.jsonl"));
        QVERIFY(r);
        QCOMPARE(r->title, QStringLiteral("first prompt"));
        QCOMPARE(r->aiTitle, QStringLiteral("Fixing the flaky test"));
        QCOMPARE(r->displayTitle(), QStringLiteral("Fixing the flaky test"));
    }

    void codexScanStopsOnceEverythingIsFound() {
        const QByteArray data =
            "{\"type\":\"session_meta\",\"payload\":{\"cwd\":\"/repo\",\"session_id\":\"abc\",\"id\":\"abc\","
            "\"thread_source\":\"user\",\"timestamp\":\"2026-07-24T10:00:00Z\"}}\n"
            "{\"type\":\"event_msg\",\"payload\":{\"type\":\"user_message\",\"message\":\"the codex prompt\"}}\n"
            "{\"type\":\"event_msg\",\"payload\":{\"type\":\"user_message\",\"message\":\"a later prompt\"}}\n";
        const auto r = scanner::parseCodexRollout(writeLog(data, "rollout-2026-abc.jsonl"));
        QVERIFY(r);
        QCOMPARE(r->title, QStringLiteral("the codex prompt"));
        QCOMPARE(r->cwd, QStringLiteral("/repo"));
        QVERIFY(r->isRootThread);
    }

    void codexSubagentIsNotRootAndIdFallsBackToFilename() {
        const QByteArray sub =
            "{\"type\":\"session_meta\",\"payload\":{\"cwd\":\"/repo\",\"session_id\":\"S\",\"id\":\"child\","
            "\"thread_source\":\"subagent\"}}\n";
        const auto child = scanner::parseCodexRollout(writeLog(sub, "rollout-x-child.jsonl"));
        QVERIFY(child);
        QVERIFY(!child->isRootThread);
        QCOMPARE(child->sessionId, QStringLiteral("S"));
        QCOMPARE(child->resumeId, QStringLiteral("child"));

        // No session_meta: the uuid is the filename's last five parts, and the
        // orphan keeps a unique sessionId of its own.
        const auto orphan = scanner::parseCodexRollout(writeLog(
            "{\"type\":\"event_msg\",\"payload\":{\"type\":\"user_message\",\"message\":\"hi\"}}\n",
            "rollout-2026-07-18T10-00-00-019f8000-0000-7000-8000-0000000000d9.jsonl"));
        QVERIFY(orphan);
        QCOMPARE(orphan->resumeId, QStringLiteral("019f8000-0000-7000-8000-0000000000d9"));
        QCOMPARE(orphan->sessionId, orphan->resumeId);
        QVERIFY(!orphan->isRootThread);
        QVERIFY(orphan->timestamp.isValid());  // the file's mtime
    }

    void titleIsCollapsedAndCutTo100Characters() {
        const auto r = scanner::parseClaudeSession(writeLog(userLine("  two\n\nlines  " + QString(200, 'z'))));
        QVERIFY(r);
        QCOMPARE(r->title.size(), 100);
        QVERIFY(r->title.startsWith("two lines z"));
    }

    void trimmingAsciiWhitespaceStripsBothEnds() {
        QCOMPARE(scanner::trimmedAsciiWhitespace(" \t{\"a\":1}\r\n"), QByteArray("{\"a\":1}"));
        QCOMPARE(scanner::trimmedAsciiWhitespace("  \t\r\n"), QByteArray());
        QCOMPARE(scanner::trimmedAsciiWhitespace(QByteArray()), QByteArray());
    }

    void timestampsNeedAZone() {
        QCOMPARE(scanner::parseTimestamp("2026-07-18T10:00:00.000Z"), epoch(1784368800));
        QCOMPARE(scanner::parseTimestamp("2026-07-18T10:00:00Z"), epoch(1784368800));
        QCOMPARE(scanner::parseTimestamp("2026-07-18T12:00:00+02:00"), epoch(1784368800));
        QVERIFY(!scanner::parseTimestamp("2026-07-18").isValid());
        QVERIFY(!scanner::parseTimestamp("2026-07-18T10:00:00").isValid());
        QVERIFY(!scanner::parseTimestamp("garbage").isValid());
    }

    void unreadableLogParsesToNothing() {
        QVERIFY(!scanner::parseClaudeSession(tmp("definitely-not-here.jsonl")));
        QVERIFY(!scanner::parseCodexRollout(tmp("definitely-not-here.jsonl")));
    }

    // MARK: - The last prompt and last activity

    // A Claude prompt at `ts`; `extra` adds top-level fields.
    static QJsonObject claudePrompt(const QJsonValue& content, const QString& ts = {}, const QJsonObject& extra = {}) {
        QJsonObject o{{"type", "user"}, {"message", QJsonObject{{"role", "user"}, {"content", content}}}};
        if (!ts.isEmpty()) o.insert("timestamp", ts);
        for (auto it = extra.begin(); it != extra.end(); ++it) o.insert(it.key(), it.value());
        return o;
    }
    static QJsonObject claudeReply(const QString& text, const QString& ts = {}) {
        return {{"type", "assistant"}, {"timestamp", ts},
                {"message", QJsonObject{{"role", "assistant"},
                                        {"content", QJsonArray{QJsonObject{{"type", "text"}, {"text", text}}}}}}};
    }
    static QJsonObject claudeToolResult(const QString& output) {
        return claudePrompt(QJsonArray{QJsonObject{{"type", "tool_result"}, {"content", output}}}, "2026-07-09T00:00:00Z");
    }
    static QJsonObject codexLine(const QString& type, const QJsonObject& payload, const QString& ts = {}) {
        QJsonObject o{{"type", type}, {"payload", payload}};
        if (!ts.isEmpty()) o.insert("timestamp", ts);
        return o;
    }
    static QJsonObject codexUser(const QString& text, const QString& ts = {}) {
        return codexLine("event_msg", {{"type", "user_message"}, {"message", text}}, ts);
    }
    static QJsonObject agyPrompt(int step, const QString& text, const QString& ts = {},
                                 const QString& source = "USER_EXPLICIT") {
        QJsonObject o{{"step_index", step}, {"source", source}, {"type", "USER_INPUT"},
                      {"content", "<USER_REQUEST>\n" + text + "\n</USER_REQUEST>\n<ADDITIONAL_METADATA>x</ADDITIONAL_METADATA>"}};
        if (!ts.isEmpty()) o.insert("created_at", ts);
        return o;
    }
    static QJsonObject agyReply(int step, const QString& text, const QString& ts = {}) {
        QJsonObject o{{"step_index", step}, {"source", "MODEL"}, {"type", "PLANNER_RESPONSE"}, {"content", text}};
        if (!ts.isEmpty()) o.insert("created_at", ts);
        return o;
    }

    void claudeLastPromptSkipsShortAndInjectedOnes() {
        const auto r = scanner::parseClaudeSession(writeLog(jsonl({
            claudePrompt("Build the login page", "2026-07-01T10:00:00Z"),
            claudePrompt("now add a test\nfor expiry", "2026-07-02T10:00:00Z"),
            claudePrompt("yes fix it", "2026-07-03T10:00:00Z"),
            // None of these is the person asking for something.
            claudeToolResult("some tool output that is quite long"),
            claudePrompt("<command-name>/model</command-name> and more words", "2026-07-04T10:00:00Z"),
            claudePrompt("/compact keep all of the details", "2026-07-04T10:00:00Z"),
            claudePrompt("[Request interrupted by user for tool use]", "2026-07-04T10:00:00Z"),
            claudePrompt("This session is being continued from a previous conversation", "2026-07-04T10:00:00Z"),
            claudePrompt("Stop hook feedback: the checks are failing", "2026-07-04T10:00:00Z"),
            claudePrompt("Base directory for this skill is here", "2026-07-04T10:00:00Z", {{"isMeta", true}}),
            claudePrompt("Explore the whole repository for me", "2026-07-04T10:00:00Z", {{"isSidechain", true}}),
            claudePrompt("A summary of everything so far", "2026-07-04T10:00:00Z", {{"isCompactSummary", true}}),
            claudePrompt("a background task has now finished", "2026-07-04T10:00:00Z",
                         {{"origin", QJsonObject{{"kind", "task-notification"}}}}),
            claudeReply("All done with that now.", "2026-07-05T10:00:00Z"),
        })));
        QVERIFY(r);
        QCOMPARE(r->lastPrompt, QStringLiteral("now add a test for expiry"));
        QCOMPARE(r->lastActivity, scanner::parseTimestamp("2026-07-03T10:00:00Z"));  // the short one's
        QCOMPARE(r->timestamp, scanner::parseTimestamp("2026-07-01T10:00:00Z"));
        QCOMPARE(r->lastMessage(), r->lastPrompt);
    }

    void claudeLastPromptTakesQueuedOnesAndIgnoresRemindersBesideIt() {
        auto queued = [](const QString& text, const QString& mode) {
            return QJsonObject{{"type", "attachment"}, {"timestamp", "2026-07-02T10:00:00Z"},
                               {"attachment", QJsonObject{{"type", "queued_command"}, {"prompt", text},
                                                          {"commandMode", mode}}}};
        };
        const QJsonObject first = claudePrompt("Build the login page", "2026-07-01T10:00:00Z");
        auto r = scanner::parseClaudeSession(writeLog(jsonl({first, queued("also cover the logout page", "prompt"),
                                                             queued("a task finished just now", "task-notification")})));
        QCOMPARE(r->lastPrompt, QStringLiteral("also cover the logout page"));
        QCOMPARE(r->lastActivity, scanner::parseTimestamp("2026-07-02T10:00:00Z"));

        const QJsonArray parts{QJsonObject{{"type", "text"}, {"text", "<system-reminder>x</system-reminder>"}},
                               QJsonObject{{"type", "text"}, {"text", "what does /etc/hosts say"}}};
        r = scanner::parseClaudeSession(writeLog(jsonl({first, claudePrompt(parts, "2026-07-03T10:00:00Z")})));
        QCOMPARE(r->lastPrompt, QStringLiteral("what does /etc/hosts say"));
        // A path is not a slash command.
        r = scanner::parseClaudeSession(writeLog(jsonl({first, claudePrompt("/tmp/a.png what is this")})));
        QCOMPARE(r->lastPrompt, QStringLiteral("/tmp/a.png what is this"));
    }

    void lastPromptFallsBackToTheLastShortOneAndTheStart() {
        auto r = scanner::parseClaudeSession(writeLog(jsonl({claudePrompt("hello there", "2026-07-01T10:00:00Z"),
                                                             claudePrompt("yes", "2026-07-02T10:00:00Z")})));
        QCOMPARE(r->lastPrompt, QStringLiteral("yes"));
        QCOMPARE(r->lastActivity, scanner::parseTimestamp("2026-07-02T10:00:00Z"));
        // Nothing typed at all.
        r = scanner::parseClaudeSession(writeLog(jsonl({claudeReply("hello", "2026-07-01T10:00:00Z")})));
        QVERIFY(r->lastPrompt.isEmpty());
        QVERIFY(!r->lastActivity.isValid());
        QCOMPARE(r->activity(), scanner::parseTimestamp("2026-07-01T10:00:00Z"));
    }

    void codexLastPrompt() {
        const QString ts = "2026-07-0%1T10:00:00Z";
        const QJsonObject meta{{"cwd", "/repo"}, {"id", "r"}, {"session_id", "r"}, {"timestamp", ts.arg(1)}};
        auto lines = [&](const QJsonObject& m) {
            return jsonl({
                codexLine("session_meta", m),
                codexUser("Write the billing webhook tests", ts.arg(1)),
                codexLine("response_item", {{"type", "message"}, {"role", "user"},
                                            {"content", QJsonArray{QJsonObject{{"type", "input_text"},
                                                                               {"text", "now check the retry path"}}}}},
                          ts.arg(2)),
                codexUser("ok go", ts.arg(3)),
                codexUser("# AGENTS.md instructions for /repo", ts.arg(4)),
                codexUser("<environment_context>the cwd is here</environment_context>", ts.arg(4)),
                codexLine("event_msg", {{"type", "agent_message"}, {"message", "Done."}}, ts.arg(5)),
                codexLine("response_item", {{"type", "function_call_output"}, {"output", "the \"user_message\" words"}}),
            });
        };
        auto r = scanner::parseCodexRollout(writeLog(lines(meta), "rollout-a.jsonl"));
        QCOMPARE(r->title, QStringLiteral("Write the billing webhook tests"));
        QCOMPARE(r->lastPrompt, QStringLiteral("now check the retry path"));
        QCOMPARE(r->lastActivity, scanner::parseTimestamp(ts.arg(3)));

        // A log from before Codex recorded threads is a person's...
        r = scanner::parseCodexRollout(writeLog(lines({{"cwd", "/repo"}, {"id", "r"}}), "rollout-b.jsonl"));
        QVERIFY(!r->isRootThread);
        QCOMPARE(r->lastPrompt, QStringLiteral("now check the retry path"));
        // ...a subagent's prompts are not.
        QJsonObject sub = meta;
        sub["id"] = "other";
        sub["thread_source"] = "subagent";
        r = scanner::parseCodexRollout(writeLog(lines(sub), "rollout-c.jsonl"));
        QVERIFY(r->lastPrompt.isEmpty());
        QVERIFY(!r->lastActivity.isValid());
    }

    void agyLastPrompt() {
        const QString start = "2026-11-27T18:00:00Z", later = "2026-11-28T18:00:00Z", last = "2026-11-29T18:00:00Z";
        auto parse = [&](const QString& id, const QByteArray& data) {
            return scanner::parseAgyTranscript(writeAgyConversation(id, data));
        };
        auto r = parse("a", jsonl({agyPrompt(0, "Tidy up the parser code", start), agyReply(1, "Done."),
                                   agyPrompt(2, "split it into two files", later), agyReply(3, "Split."),
                                   agyPrompt(4, "thanks", last),
                                   agyPrompt(5, "injected by agy and not typed", last, "SYSTEM")}));
        QCOMPARE(r->lastPrompt, QStringLiteral("split it into two files"));
        QCOMPARE(r->lastActivity, scanner::parseTimestamp(last));
        // A prompt with no time takes the closest one before it.
        r = parse("b", jsonl({agyPrompt(0, "Tidy up the parser code", start), agyReply(1, "Done.", later),
                              agyPrompt(2, "split it into two files"), agyReply(3, "Split.", last)}));
        QCOMPARE(r->lastPrompt, QStringLiteral("split it into two files"));
        QCOMPARE(r->lastActivity, scanner::parseTimestamp(later));
        // A subagent's prompt is the agent's.
        r = scanner::parseAgyTranscript(writeAgyConversation(
            "c", jsonl({agyPrompt(0, "look into this for me", last)}), "/repo", {}, "a"));
        QVERIFY(r->lastPrompt.isEmpty());
    }

    // Those of sandboxed panes are in folders of their own. One is listed once,
    // linked into agy's or not, and nothing is read through a sandbox's links.
    void agyConversationsOfSandboxedPanes() {
        const QString workspace = "home/.local/state/cortland/sandbox-agents/abc", folder = workspace + "/agy/1/.gemini/antigravity-cli";
        writeFile(tmp(workspace + "/workspace.json"), QJsonDocument(QJsonObject{{"root", "/code/shop"}}).toJson());
        const QString outside = writeAgyConversation("out", agyTranscript("ordinary"), "/repo");
        const QString named = writeAgyConversation("named", agyTranscript("sandboxed"), "/code/shop/sub", "Its title", {}, folder);
        const QString plain = writeAgyConversation("plain", agyTranscript("no summary"), {}, {}, {}, folder);
        const QString agy = tmp("home/.gemini/antigravity-cli/brain/"), brain = tmp(folder + "/brain/");
        QVERIFY(QFile::link(brain + "named", agy + "named"));
        const Roots roots = Roots::forHome(tmp("home"));
        const auto found = [&] {
            QHash<QString, Record> out;
            for (const Record& r : scanner::scan(roots)) {
                if (out.contains(r.resumeId)) return QHash<QString, Record>();
                out.insert(r.resumeId, r);
            }
            return out;
        };
        auto all = found();
        QCOMPARE(all.size(), 3);
        QCOMPARE(all["out"].logPath, outside);
        QCOMPARE(all["named"].logPath, named);
        QCOMPARE(all["named"].aiTitle, "Its title");
        QCOMPARE(all["named"].cwd, "/code/shop/sub");
        QCOMPARE(all["plain"].logPath, plain);
        QCOMPARE(all["plain"].cwd, "/code/shop");
        QCOMPARE(agentForLog(plain, roots), std::optional<Agent>(Agent::Agy));
        QCOMPARE(agentForLog(agy + "named/.system_generated/logs/transcript_full.jsonl", roots), std::optional<Agent>(Agent::Agy));
        // Reading the summaries leaves nothing in the sandbox's folder.
        QVERIFY(QDir(tmp(folder)).entryList({"*-shm", "*-wal"}).isEmpty());

        QVERIFY(QFile::remove(plain) && QFile::link(outside, plain));
        QVERIFY(QFile::link(agy + "out", brain + "swapped"));
        const QString db = tmp(folder + "/conversation_summaries.db");
        QVERIFY(QFile::remove(db) && QFile::link(tmp("home/.gemini/antigravity-cli/conversation_summaries.db"), db));
        all = found();
        QCOMPARE(all.size(), 2);
        QCOMPARE(all["named"].cwd, "/code/shop");
        QVERIFY(!agentForLog(brain + "x.txt", roots));
    }

    void lastMessageIsLeftOutWhenItRepeatsTheTitle() {
        const QString longPrompt = "word " + QString(150, 'z') + " and then some more";
        auto r = scanner::parseClaudeSession(writeLog(userLine(longPrompt)));
        QVERIFY(r->lastPrompt.size() > r->title.size());
        QVERIFY(r->lastMessage().isEmpty());
        // A title of Claude's own says something else.
        r->aiTitle = "Sorting out the words";
        QCOMPARE(r->lastMessage(), r->lastPrompt);
        r->aiTitle = r->lastPrompt.toUpper();
        QVERIFY(r->lastMessage().isEmpty());
        QVERIFY(scanner::parseClaudeSession(writeLog(userLine(QString(300, 'z'))))->lastPrompt.size() == 200);
    }

    void listSortsByLastActivityAndSearchesTheLastPrompt() {
        Record longOpen = makeRecord(Agent::Claude, "/r/a", "Old start", epoch(1000), "open");
        longOpen.lastActivity = epoch(9000);
        longOpen.lastPrompt = "now add a test for expiry";
        const Record recent = makeRecord(Agent::Claude, "/r/expiry", "New start", epoch(5000), "recent");
        const Record none = makeRecord(Agent::Claude, "/r/c", "No time", {}, "none");
        const QList<Record> all{none, recent, longOpen};
        QCOMPARE(resumeIds(query::run(all)), QStringList({"open", "recent", "none"}));
        QCOMPARE(resumeIds(query::run(all, std::nullopt, {}, "TEST FOR")), QStringList({"open"}));
        // A hit in the prompt ranks with the titles, above a path.
        QStringList ids;
        longOpen.lastActivity = epoch(2000);
        for (const auto& row : SessionIndex::filter({recent, longOpen}, "expiry", false).rows) ids << row.record.resumeId;
        QCOMPARE(ids, QStringList({"open", "recent"}));
    }

    void collapsedGroupUsesItsLatestActivity() {
        Record root = codex("S1", "root", true, epoch(1000));
        root.lastActivity = epoch(2000);
        root.lastPrompt = "the person's words";
        const Record sub = codex("S1", "sub", false, epoch(3000));
        for (const auto& input : {QList<Record>{root, sub}, QList<Record>{sub, root}}) {
            const QList<Record> d = query::dedupeSessions(input);
            QCOMPARE(resumeIds(d), QStringList({"root"}));
            QCOMPARE(d[0].lastPrompt, root.lastPrompt);
            QCOMPARE(d[0].activity(), epoch(3000));
            QCOMPARE(d[0].timestamp, epoch(1000));  // the ledger matches on the start
        }
    }

    void cacheFromAnOlderVersionIsReparsed() {
        const QString log = writeCodexLog("11111111-2222-3333-4444-555555555555", "/repo", "Fix the beta bug");
        QFile f(log);
        QVERIFY(f.open(QIODevice::Append));
        f.write(jsonl({codexUser("now add a changelog entry", "2026-07-06T12:00:00Z")}));
        f.close();
        refresh();

        // As v0.1.4 wrote it: version 1, without the new fields.
        auto edit = [&](const std::function<void(QJsonObject&)>& change) {
            QFile c(cachePath());
            QVERIFY(c.open(QIODevice::ReadOnly));
            QJsonObject root = QJsonDocument::fromJson(c.readAll()).object();
            c.close();
            change(root);
            QVERIFY(writeFile(cachePath(), QJsonDocument(root).toJson()));
        };
        edit([](QJsonObject& root) {
            QJsonObject entry = root["entries"].toArray().first().toObject();
            QJsonObject record = entry["record"].toObject();
            QVERIFY(record.contains("lastPrompt") && record.contains("lastActivity"));
            record.remove("lastPrompt");
            record.remove("lastActivity");
            entry["record"] = record;
            root["entries"] = QJsonArray{entry};
            root["version"] = 1;
        });
        // Rewriting the file mustn't pass the old entry off as new.
        QVERIFY(cache::save(cache::load(cachePath()), cachePath()));
        const Record r = refresh().value(0);
        QCOMPARE(r.lastPrompt, QStringLiteral("now add a changelog entry"));
        QCOMPARE(r.lastActivity, scanner::parseTimestamp("2026-07-06T12:00:00Z"));
        // And from then on it is cached like any other, the new fields included.
        edit([](QJsonObject& root) { QCOMPARE(root["version"].toInt(), 2); });
        QCOMPARE(refresh().value(0), r);
        QCOMPARE(cache::load(cachePath()).value(0).mtimeNs, cache::modificationTimeNs(log).value());
    }

    // MARK: - Reading from the end

    static QList<QByteArray> linesFromEnd(const QString& path, qint64 maxLine = 1 << 20, qint64 budget = 1 << 30) {
        QList<QByteArray> out;
        forEachLineFromEnd(path, maxLine, budget, [&](const QByteArray& l) {
            out.prepend(l);
            return true;
        });
        return out;
    }

    void linesFromTheEndMatchTheFile() {
        // Lines of every length around the 64 KiB read, in two-, three- and
        // four-byte characters, so reads end inside both lines and characters.
        QList<QByteArray> want;
        for (int i = 0; i < 400; ++i) want << QByteArray::number(i) + QString(u"é漢😀").repeated(i * 3 % 1000).toUtf8();
        want << QString(u"漢").repeated(200'000).toUtf8();  // longer than several reads
        want << "last";
        QCOMPARE(linesFromEnd(writeLog(want.join('\n') + '\n', "a")), want);
        QCOMPARE(linesFromEnd(writeLog(want.join('\n'), "b")), want);  // no final newline
        QCOMPARE(linesFromEnd(writeLog("\n\none\n\ntwo\n\n", "c")), QList<QByteArray>({"one", "two"}));
        QVERIFY(linesFromEnd(writeLog("", "d")).isEmpty());
        QVERIFY(!forEachLineFromEnd(tmp("nope"), 1, 1, [](const QByteArray&) { return true; }));
    }

    void linesFromTheEndKeepToTheirLimits() {
        const QByteArray giant(300'000, 'x');
        const QString path = writeLog("first\n" + giant + "\nlast\n");
        QCOMPARE(linesFromEnd(path, 100'000), QList<QByteArray>({"first", "last"}));
        // The line the budget cuts off is not passed on in part.
        QCOMPARE(linesFromEnd(path, 1 << 20, 200'000), QList<QByteArray>({"last"}));
        int calls = 0;
        forEachLineFromEnd(path, 1 << 20, 1 << 30, [&](const QByteArray&) { return ++calls < 2; });
        QCOMPARE(calls, 2);
    }

    static QStringList spoken(const QList<transcript::Turn>& turns) {
        QStringList out;
        for (const transcript::Turn& t : turns) out << transcript::roleLabel(t.role, Agent::Claude) + ": " + t.text;
        return out;
    }

    void claudeTailShowsTheLastExchanges() {
        QList<QJsonObject> lines;
        for (int i = 1; i <= 9; ++i) {
            lines << claudePrompt(QString("question %1\nsecond line").arg(i), QString("2026-07-0%1T10:00:00Z").arg(i))
                  << claudeReply("looking into it") << claudeToolResult("TOOL OUTPUT")
                  << QJsonObject{{"type", "assistant"},
                                 {"message", QJsonObject{{"role", "assistant"},
                                                         {"content", QJsonArray{QJsonObject{
                                                             {"type", "tool_use"},
                                                             {"input", QJsonObject{{"command", "make"}}}}}}}}}
                  << claudeReply(QString("answer %1 <b>é漢😀</b>").arg(i), QString("2026-07-0%1T10:05:00Z").arg(i))
                  << claudePrompt("a skill's own words go here", {}, {{"isMeta", true}});
        }
        const QList<transcript::Turn> turns = transcript::tail(writeLog(jsonl(lines)), Agent::Claude, 2);
        QCOMPARE(spoken(turns), QStringList({"You: question 8\nsecond line", "Claude: answer 8 <b>é漢😀</b>",
                                             "You: question 9\nsecond line", "Claude: answer 9 <b>é漢😀</b>"}));
        QCOMPARE(turns[0].when, scanner::parseTimestamp("2026-07-08T10:00:00Z"));
        QCOMPARE(turns[1].when, scanner::parseTimestamp("2026-07-08T10:05:00Z"));
        QCOMPARE(transcript::tail(tmp("nope.jsonl"), Agent::Claude), QList<transcript::Turn>());
    }

    void codexTailShowsEachPromptOnce() {
        auto message = [](const QString& text) {
            return codexLine("response_item", {{"type", "message"}, {"role", "user"},
                                               {"content", QJsonArray{QJsonObject{{"type", "input_text"}, {"text", text}}}}});
        };
        const QString path = writeLog(jsonl({
            codexLine("session_meta", {{"id", "x"}}), message("# AGENTS.md instructions for /repo"),
            message("fix it"), codexUser("fix it", "2026-07-01T10:00:00Z"),
            codexLine("event_msg", {{"type", "agent_message"}, {"message", "Looking."}}),
            codexLine("response_item", {{"type", "function_call"}, {"name", "shell"}, {"arguments", "{}"}}),
            codexLine("response_item", {{"type", "function_call_output"}, {"output", "TOOL OUTPUT"}}),
            codexLine("event_msg", {{"type", "agent_message"}, {"message", "Fixed."}}),
            message("ship it"), codexUser("ship it"),
        }));
        const QList<transcript::Turn> turns = transcript::tail(path, Agent::Codex);
        QCOMPARE(spoken(turns), QStringList({"You: fix it", "Claude: Fixed.", "You: ship it"}));
    }

    void agyTailUnwrapsPromptsAndCountsAStepOnce() {
        const QString path = writeLog(jsonl({
            agyPrompt(0, "fix it", "2026-11-27T18:00:00Z"), agyReply(1, "Looking."),
            QJsonObject{{"step_index", 2}, {"source", "MODEL"}, {"type", "GENERIC"}, {"content", "TOOL OUTPUT"}},
            agyReply(3, "Fixed."), agyReply(3, "Fixed."),
            agyPrompt(4, "ship it"), agyPrompt(4, "ship it"),
        }));
        const QList<transcript::Turn> turns = transcript::tail(path, Agent::Agy);
        QCOMPARE(spoken(turns), QStringList({"You: fix it", "Claude: Fixed.", "You: ship it"}));
        QCOMPARE(turns[0].when, scanner::parseTimestamp("2026-11-27T18:00:00Z"));
    }

    void tailWidensPastToolOutputAndCapsText() {
        // Far more tool output than one read after the only exchange, and a
        // last line still being written.
        QByteArray data = jsonl({claudePrompt("question"), claudeReply(QString(u"漢").repeated(5000))});
        for (int i = 0; i < 40; ++i) data += jsonl({claudeToolResult(QString(50'000, 'x'))});
        data += "{\"type\":\"assistant\",\"mess";
        const QList<transcript::Turn> turns = transcript::tail(writeLog(data), Agent::Claude);
        QCOMPARE(turns.size(), 2);
        QCOMPARE(turns[0].text, QStringLiteral("question"));
        QCOMPARE(turns[1].text, QString(u"漢").repeated(1000) + QChar(0x2026));
    }

    // MARK: - The model's preview beside the list

    void previewLoadsOnlyWhereTheSelectionRests() {
        for (int i = 1; i <= 3; ++i)
            writeClaudeLog("p", QString("s%1").arg(i), "/repo", QString("session number %1 here").arg(i),
                           QString("2026-07-0%1T10:00:00.000Z").arg(i));
        SessionRecallModel model(tmp("home"));
        model.reload();
        QTRY_COMPARE(model.rows().size(), 3);
        auto shown = [&] { return model.tailTurns().value(0).toMap()["text"].toString(); };

        QSignalSpy changed(&model, &SessionRecallModel::tailChanged);
        for (int row : {0, 1, 2, 1}) model.select(row);
        QVERIFY(model.tailLoading());
        QVERIFY(model.tailTurns().isEmpty());
        QTRY_COMPARE(shown(), QStringLiteral("session number 2 here"));
        QVERIFY(!model.tailLoading());
        QTest::qWait(200);
        QCOMPARE(changed.size(), 5);  // four selections and one load
        // The same row again changes nothing.
        model.select(1);
        QVERIFY(!model.tailTurns().isEmpty());

        // A load still running when the selection moves on is dropped.
        model.select(0);
        QTest::qSleep(150);  // the pause is over...
        QCoreApplication::processEvents(QEventLoop::AllEvents);  // ...so the load starts
        model.select(2);
        QVERIFY(model.tailTurns().isEmpty());
        QTRY_VERIFY(!model.tailTurns().isEmpty());
        QCOMPARE(shown(), QStringLiteral("session number 1 here"));

        // A rescan reads the session on show again, in place.
        QFile f(tmp("home/.claude/projects/p/s1.jsonl"));
        QVERIFY(f.open(QIODevice::Append));
        f.write(jsonl({claudeReply("and its answer")}));
        f.close();
        QSignalSpy rows(&model, &SessionRecallModel::rowsChanged);
        model.reload();
        QTRY_COMPARE(rows.size(), 1);
        model.select(2);
        QVERIFY(!model.tailTurns().isEmpty());
        QTRY_COMPARE(model.tailTurns().size(), 2);

        model.select(-1);
        QVERIFY(model.tailTurns().isEmpty());
        QVERIFY(!model.tailLoading());
    }

    // MARK: - Cache

    void refreshPersistsAndReloadsEqualRecords() {
        writeClaudeLog("alpha", "alpha-session", "/Users/travis/Repos/alpha", "Build the alpha feature");
        writeCodexLog("11111111-2222-3333-4444-555555555555", "/Users/travis/Repos/beta", "Fix the beta bug");

        auto byId = [](QList<Record> l) {
            std::sort(l.begin(), l.end(), [](const Record& a, const Record& b) { return a.resumeId < b.resumeId; });
            return l;
        };
        const QList<Record> first = byId(refresh());
        QCOMPARE(first.size(), 2);
        QVERIFY(QFile::exists(cachePath()));

        QList<Record> reloaded;
        for (const cache::Entry& e : cache::load(cachePath())) reloaded << e.record;
        QCOMPARE(byId(reloaded), first);
        QCOMPARE(byId(refresh()), first);
    }

    void unchangedFileIsNotReparsedThenIsWhenMtimeBumps() {
        const QString log = writeClaudeLog("alpha", "alpha-session", "/Users/travis/Repos/alpha", "Build the alpha feature");
        refresh();

        // A sentinel title in the cache survives only if the file isn't re-parsed.
        QList<cache::Entry> entries = cache::load(cachePath());
        QCOMPARE(entries.size(), 1);
        entries[0].record.title = "STALE CACHED TITLE";
        QVERIFY(cache::save(entries, cachePath()));
        QCOMPARE(refresh().value(0).title, QStringLiteral("STALE CACHED TITLE"));

        QFile f(log);
        QVERIFY(f.open(QIODevice::ReadWrite));
        QVERIFY(f.setFileTime(QFileInfo(log).lastModified().addSecs(120), QFileDevice::FileModificationTime));
        f.close();
        QCOMPARE(refresh().value(0).title, QStringLiteral("Build the alpha feature"));
    }

    void mtimeIsKeptToTheNanosecond() {
        const QString log = writeClaudeLog("alpha", "s", "/a", "t");
        refresh();
        const auto ns = cache::modificationTimeNs(log);
        QVERIFY(ns);
        QCOMPARE(cache::load(cachePath()).value(0).mtimeNs, *ns);
    }

    void deletedFileIsDroppedOnNextRefresh() {
        writeClaudeLog("alpha", "alpha-session", "/Users/travis/Repos/alpha", "Build the alpha feature");
        const QString codexLog = writeCodexLog("11111111-2222-3333-4444-555555555555", "/Users/travis/Repos/beta", "Fix");
        QCOMPARE(refresh().size(), 2);
        QVERIFY(QFile::remove(codexLog));
        const QList<Record> after = refresh();
        QCOMPARE(after.size(), 1);
        QCOMPARE(after.first().agent, Agent::Claude);
        QCOMPARE(cache::load(cachePath()).size(), 1);
    }

    void newFileIsAddedOnNextRefresh() {
        writeClaudeLog("alpha", "alpha-session", "/Users/travis/Repos/alpha", "Build the alpha feature");
        QCOMPARE(refresh().size(), 1);
        writeCodexLog("11111111-2222-3333-4444-555555555555", "/Users/travis/Repos/beta", "Fix the beta bug");
        const QList<Record> after = refresh();
        QCOMPARE(after.size(), 2);
        QVERIFY(std::any_of(after.begin(), after.end(), [](const Record& r) {
            return r.agent == Agent::Codex && r.title == "Fix the beta bug";
        }));
    }

    void corruptCacheDegradesToAFullParse() {
        writeClaudeLog("alpha", "s", "/a", "real title");
        QVERIFY(writeFile(cachePath(), "{ not json"));
        QCOMPARE(refresh().value(0).title, QStringLiteral("real title"));
    }

    void defaultCachePathFollowsXdgOnlyForTheRealHome() {
        const QByteArray saved = qgetenv("XDG_CACHE_HOME");
        qputenv("XDG_CACHE_HOME", "/xdg/cache");
        QCOMPARE(defaultCachePath(), QStringLiteral("/xdg/cache/cortland/session-recall-cache.json"));
        QCOMPARE(defaultLedgerPath(), QStringLiteral("/xdg/cache/cortland/session-launch-ledger.jsonl"));
        QCOMPARE(defaultCachePath("/h"), QStringLiteral("/h/.cache/cortland/session-recall-cache.json"));
        qputenv("XDG_CACHE_HOME", "relative/is/ignored");
        QCOMPARE(defaultCachePath(), QDir::homePath() + "/.cache/cortland/session-recall-cache.json");
        qunsetenv("XDG_CACHE_HOME");
        QCOMPARE(defaultCachePath(), QDir::homePath() + "/.cache/cortland/session-recall-cache.json");
        if (!saved.isNull()) qputenv("XDG_CACHE_HOME", saved);
    }

    // MARK: - Query

    void queryFiltersSortsAndLimits() {
        const auto claudeAlpha = makeRecord(Agent::Claude, "/Users/travis/Repos/Alpha", "Ship the login screen", epoch(2000), "c1");
        const auto codexBeta = makeRecord(Agent::Codex, "/Users/travis/Repos/beta", "Rewrite the parser", epoch(3000), "x1");
        const auto claudeGamma = makeRecord(Agent::Claude, "/Users/travis/Repos/gamma", "Add gamma tests", epoch(1000), "c2",
                                            "Login flow polish");
        const auto noStamp = makeRecord(Agent::Codex, "/Users/travis/Repos/delta", "No timestamp here", {}, "x2");
        const QList<Record> all{claudeAlpha, codexBeta, claudeGamma, noStamp};

        QStringList claudeIds = resumeIds(query::run(all, Agent::Claude));
        claudeIds.sort();
        QCOMPARE(claudeIds, QStringList({"c1", "c2"}));
        QCOMPARE(resumeIds(query::run(all, std::nullopt, "alpha")), QStringList{"c1"});
        QCOMPARE(resumeIds(query::run(all, std::nullopt, {}, "PARSER")), QStringList{"x1"});
        QCOMPARE(resumeIds(query::run(all, std::nullopt, {}, "login flow")), QStringList{"c2"});
        QCOMPARE(resumeIds(query::run(all)), QStringList({"x1", "c1", "c2", "x2"}));
        QCOMPARE(resumeIds(query::run(all, std::nullopt, {}, {}, 2)), QStringList({"x1", "c1"}));
    }

    void codexRootAndSubagentCollapseToRootRegardlessOfOrder() {
        const Record root = codex("S1", "root", true);
        const Record sub = codex("S1", "sub", false);
        for (const auto& input : {QList<Record>{root, sub}, QList<Record>{sub, root}}) {
            const QList<Record> d = query::dedupeSessions(input);
            QCOMPARE(d.size(), 1);
            QCOMPARE(d.first().resumeId, QStringLiteral("root"));
        }
    }

    void codexWithoutRootKeepsNewest() {
        const Record older = codex("S1", "old", false, epoch(1000));
        const Record newer = codex("S1", "new", false, epoch(2000));
        for (const auto& input : {QList<Record>{older, newer}, QList<Record>{newer, older}}) {
            const QList<Record> d = query::dedupeSessions(input);
            QCOMPARE(d.size(), 1);
            QCOMPARE(d.first().resumeId, QStringLiteral("new"));
        }
    }

    void claudeRecordsNeverCollapse() {
        const QList<Record> d = query::dedupeSessions({makeRecord(Agent::Claude, "/x", "t", {}, "c-a"),
                                                       makeRecord(Agent::Claude, "/x", "t", {}, "c-b")});
        QCOMPARE(resumeIds(d), QStringList({"c-a", "c-b"}));
    }

    void dedupeMixedAgentsAndDistinctSessionsPassThrough() {
        const QList<Record> d = query::dedupeSessions({makeRecord(Agent::Claude, "/x", "t", {}, "c1"),
                                                       codex("S1", "sub", false), codex("S1", "root", true),
                                                       codex("S2", "o", true)});
        QCOMPARE(resumeIds(d), QStringList({"c1", "root", "o"}));
    }

    // MARK: - Resume

    void claudeResumeArgv() {
        QCOMPARE(makeRecord(Agent::Claude, "/Users/dev/repo", "t", {}, "abc-123").resumeArgv(),
                 QStringList({"claude", "--resume", "abc-123"}));
    }

    // A session in Claude's background daemon is attached, not resumed:
    // `claude --permission-mode … --resume <id>` refuses it and exits.
    void claudeBackgroundSessionIsAttached() {
        const QByteArray json = R"([
            {"pid": 1, "id": "ed209b73", "kind": "background",
             "sessionId": "ed209b73-b16d-4b7b-acb6-c32fb512bf9c", "status": "idle"},
            {"pid": 2, "kind": "interactive", "sessionId": "c919d022-6cc5", "status": "busy"},
            {"pid": 3, "id": "-x", "kind": "background", "sessionId": "evil"}
        ])";
        QCOMPARE(SessionIndex::claudeAttachArgv(json, "ed209b73-b16d-4b7b-acb6-c32fb512bf9c"),
                 QStringList({"claude", "attach", "ed209b73"}));
        QVERIFY(SessionIndex::claudeAttachArgv(json, "c919d022-6cc5").isEmpty());  // open in a terminal
        QVERIFY(SessionIndex::claudeAttachArgv(json, "not-running").isEmpty());
        QVERIFY(SessionIndex::claudeAttachArgv(json, "evil").isEmpty());  // id read as an option
        QVERIFY(SessionIndex::claudeAttachArgv(json, {}).isEmpty());
        QVERIFY(SessionIndex::claudeAttachArgv("not json", "ed209b73").isEmpty());
    }

    void agyResumeArgv() {
        const Record r = makeRecord(Agent::Agy, "/Users/dev/repo", "t", {}, "0b6f3c1e");
        QCOMPARE(r.resumeArgv(), QStringList({"agy", "--conversation", "0b6f3c1e"}));
        QCOMPARE(scanner::buildResumeCommand(Agent::Agy, "0b6f3c1e", "/r"), QString("cd /r && agy --conversation 0b6f3c1e"));
        QCOMPARE(r.toVariantMap().value("agentName").toString(), QString("Antigravity"));
        QCOMPARE(agentFromName("agy"), std::optional<Agent>(Agent::Agy));
    }

    // The cwd and id come from session files: the copied command quotes them,
    // and an id that would be read as an option isn't resumed at all.
    void resumeCommandIsShellSafe() {
        QCOMPARE(scanner::buildResumeCommand(Agent::Claude, "abc-123", "/home/me/My Repo"),
                 QString("cd '/home/me/My Repo' && claude --resume abc-123"));
        QCOMPARE(scanner::buildResumeCommand(Agent::Codex, "x", "/tmp/a;touch /tmp/pwned"),
                 QString("cd '/tmp/a;touch /tmp/pwned' && codex resume x"));
        QCOMPARE(scanner::buildResumeCommand(Agent::Codex, "id$(reboot)", "/r"),
                 QString("cd /r && codex resume 'id$(reboot)'"));
        QCOMPARE(scanner::buildResumeCommand(Agent::Claude, "x", "/it's"), QString("cd '/it'\\''s' && claude --resume x"));
        QCOMPARE(scanner::buildResumeCommand(Agent::Claude, "x", "-rf"), QString("cd -- -rf && claude --resume x"));
        QVERIFY(scanner::buildResumeCommand(Agent::Claude, "--dangerously-skip-permissions", "/r").isEmpty());
        QVERIFY(scanner::buildResumeCommand(Agent::Claude, {}, "/r").isEmpty());
        for (Agent a : {Agent::Claude, Agent::Codex, Agent::Agy, Agent::Pi, Agent::Grok}) {
            QVERIFY(makeRecord(a, "/r", "t", {}, "--dangerously-skip-permissions").resumeArgv().isEmpty());
            QVERIFY(makeRecord(a, "/r", "t", {}, "-c").resumeArgv().isEmpty());
            QVERIFY(SessionIndex::resumeCommand(makeRecord(a, "/r", "t", {}, "-x")).argv.isEmpty());
        }
    }

    // The branch lookup runs git in whatever directory a session used: a
    // repository there can't run its fsmonitor hook or prompt for
    // credentials. A stand-in git on PATH records how it was run.
    void ledgerGitBranchRunsNoRepositoryHooks() {
        QTemporaryDir dir;
        const QString log = dir.path() + "/log";
        QFile fake(dir.path() + "/git");
        QVERIFY(fake.open(QIODevice::WriteOnly));
        fake.write(("#!/bin/sh\nprintf '%s\\n' \"$@\" \"prompt=$GIT_TERMINAL_PROMPT\" \"askpass=$GIT_ASKPASS\" > '" +
                    log + "'\necho feature\n").toUtf8());
        fake.close();
        fake.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        const QByteArray path = qgetenv("PATH");
        qputenv("PATH", QFile::encodeName(dir.path()) + ':' + path);
        qputenv("GIT_ASKPASS", "/usr/bin/some-askpass");
        const QString branch = ledger::gitBranch(dir.path());
        qputenv("PATH", path);
        qunsetenv("GIT_ASKPASS");
        QCOMPARE(branch, QString("feature"));
        QFile f(log);
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QStringList lines = QString::fromUtf8(f.readAll()).split('\n', Qt::SkipEmptyParts);
        QCOMPARE(lines.mid(0, 2), QStringList({"-c", "core.fsmonitor=false"}));
        QVERIFY(lines.contains("prompt=0"));
        QVERIFY(lines.contains("askpass="));
    }

    // MARK: - agy (Antigravity)

    void agyConversationReadsPromptTimeAndSummary() {
        writeAgyConversation("c1", agyTranscript("Fix the flaky test"), "/home/t/Repos/neon app", "Flaky test fix");
        const QList<Record> records = scanner::scan(roots());
        QCOMPARE(records.size(), 1);
        const Record& r = records.first();
        QCOMPARE(r.agent, Agent::Agy);
        QCOMPARE(r.title, QString("Fix the flaky test"));  // unwrapped from <USER_REQUEST>
        QCOMPARE(r.aiTitle, QString("Flaky test fix"));    // agy's own title wins the row
        QCOMPARE(r.cwd, QString("/home/t/Repos/neon app")); // decoded from the file:// URI
        QCOMPARE(r.repo, QString("neon app"));
        QCOMPARE(r.sessionId, QString("c1"));
        QCOMPARE(r.resumeId, QString("c1"));
        QCOMPARE(r.timestamp, QDateTime(QDate(2026, 11, 27), QTime(18, 3, 32), QTimeZone::UTC));
        QVERIFY(r.isRootThread);
        // Cached and reloaded unchanged, agent included.
        QCOMPARE(refresh(), records);
        QCOMPARE(cache::load(cachePath()).first().record.agent, Agent::Agy);
    }

    void agyWithoutItsIndexStillListsTheSession() {
        writeAgyConversation("c2", agyTranscript("Explain the build"));
        const QList<Record> records = scanner::scan(roots());
        QCOMPARE(records.size(), 1);
        QCOMPARE(records.first().title, QString("Explain the build"));
        QVERIFY(records.first().cwd.isEmpty());  // the launch ledger may fill it in
    }

    void agySubagentJoinsItsParentsSession() {
        writeAgyConversation("parent", agyTranscript("Plan the work"), "/r");
        writeAgyConversation("child", agyTranscript("Do a part"), "/r", {}, "parent");
        QList<Record> records = scanner::scan(roots());
        QCOMPARE(records.size(), 2);
        const QList<Record> sessions = query::dedupeSessions(records);
        QCOMPARE(sessions.size(), 1);
        QCOMPARE(sessions.first().resumeId, QString("parent"));
    }

    void agyFilterAndLedger() {
        writeAgyConversation("c3", agyTranscript("hello"), "/r");
        writeClaudeLog("p", "s1", "/r", "hi");
        QCOMPARE(query::run(scanner::scan(roots()), Agent::Agy).size(), 1);
        QCOMPARE(ledger::agentNameForCommand({"/usr/bin/agy", "-p", "x"}), QString("agy"));
        QCOMPARE(ledger::agentNameForCommand({"antigravity"}), QString("agy"));
    }

    void agySearchAndPreviewSkipToolOutputAndRepeats() {
        const QString path = writeAgyConversation("c4", agyTranscript("Fix the flaky test"), "/r");
        const QStringList lines = body::extract(path).lines;
        QCOMPARE(lines, QStringList({"fix the flaky test", "run_command make check", "all checks pass."}));
        const QList<transcript::Turn> turns = transcript::turns(path);
        QCOMPARE(turns.size(), 3);  // step 3, written twice, shows once
        QCOMPARE(turns[0], (transcript::Turn{transcript::Role::User, "Fix the flaky test"}));
        QCOMPARE(turns[1], (transcript::Turn{transcript::Role::Tool, "run_command make check"}));
        QCOMPARE(turns[2], (transcript::Turn{transcript::Role::Assistant, "All checks pass."}));
        QCOMPARE(transcript::roleLabel(transcript::Role::Assistant, Agent::Agy), QString("Antigravity"));
    }

    // MARK: - Pi

    void piRecordFromSession() {
        const QString path = writePiLog("2026-12-03T16-23-41-172Z_01a2-b3c4.jsonl", jsonl(piSession()));
        const auto r = scanner::parsePiSession(path);
        QVERIFY(r);
        QCOMPARE(r->agent, Agent::Pi);
        QCOMPARE(r->cwd, QString("/work/app"));
        QCOMPARE(r->repo, QString("app"));
        QCOMPARE(r->sessionId, QString("01a2-b3c4"));
        QCOMPARE(r->resumeId, QString("01a2-b3c4"));
        QCOMPARE(r->title, QString("why does the app crash"));
        QCOMPARE(r->aiTitle, QString("Crash hunt"));
        QCOMPARE(r->displayTitle(), QString("Crash hunt"));
        QCOMPARE(r->timestamp, QDateTime(QDate(2026, 12, 3), QTime(16, 23, 41, 172), QTimeZone::UTC));
        QCOMPARE(r->resumeCommand, QString("cd /work/app && pi --session 01a2-b3c4"));
        QCOMPARE(r->resumeArgv(), QStringList({"pi", "--session", "01a2-b3c4"}));
        QCOMPARE(r->toVariantMap().value("agentName").toString(), QString("Pi"));
        QCOMPARE(agentFromName("pi"), std::optional<Agent>(Agent::Pi));
    }

    void piIdAndTimeFallBackToTheFile() {
        const QString path = writePiLog("2026-12-03T16-23-41-172Z_ffee-0011.jsonl",
                                        jsonl({QJsonObject{{"type", "message"},
                                                           {"message", QJsonObject{{"role", "user"}, {"content", "hello"}}}}}));
        const auto r = scanner::parsePiSession(path);
        QVERIFY(r);
        QCOMPARE(r->resumeId, QString("ffee-0011"));
        QCOMPARE(r->title, QString("hello"));  // content can be a bare string
        QVERIFY(r->cwd.isEmpty());
        QCOMPARE(r->timestamp.toMSecsSinceEpoch(), *cache::modificationTimeNs(path) / 1'000'000);
    }

    void piTitleSkipsWrappers() {
        const auto r = scanner::parsePiSession(writePiLog(
            "a_b.jsonl", jsonl({piHeader(), piMessage("user", piText("<skill name=\"x\">do</skill>"), "2026-12-03T16:23:42.000Z"),
                                piMessage("user", piText("fix the parser"), "2026-12-03T16:23:43.000Z")})));
        QVERIFY(r);
        QCOMPARE(r->title, QString("fix the parser"));
        QVERIFY(r->aiTitle.isEmpty());
    }

    // A name can come after more lines than a scan reads from the start.
    void piNameCanComeLate() {
        QList<QJsonObject> lines = piSession();
        for (int i = 0; i < scanner::kMaxLinesPerFile + 10; ++i)
            lines << piMessage("assistant", piText("working"), "2026-12-03T17:00:00.000Z");
        lines << piName("Late name") << piMessage("toolResult", piText("\"session_info\""), "2026-12-03T17:00:01.000Z");
        const auto r = scanner::parsePiSession(writePiLog("a_b.jsonl", jsonl(lines)));
        QVERIFY(r);
        QCOMPARE(r->aiTitle, QString("Late name"));
    }

    void piLastPromptAndTail() {
        QList<QJsonObject> lines = piSession();
        lines << piMessage("user", piText("now write a test for it"), "2026-12-03T18:00:00.000Z")
              << piMessage("assistant", piText("On it."), "2026-12-03T18:00:01.000Z")
              << piMessage("toolResult", piText("secret-output"), "2026-12-03T18:00:02.000Z")
              << piMessage("assistant", piText("Test written."), "2026-12-03T18:00:03.000Z")
              << piMessage("user", piText("thanks"), "2026-12-03T19:00:00.000Z");
        const QString path = writePiLog("a_b.jsonl", jsonl(lines));
        const auto r = scanner::parsePiSession(path);
        QVERIFY(r);
        QCOMPARE(r->lastPrompt, QString("now write a test for it"));
        QCOMPARE(r->lastActivity, QDateTime(QDate(2026, 12, 3), QTime(19, 0), QTimeZone::UTC));
        QStringList said;
        for (const transcript::Turn& t : transcript::tail(path, Agent::Pi)) said << t.text;
        QCOMPARE(said, QStringList({"why does   the\napp crash", "Checking crash logs.", "now write a test for it",
                                    "Test written.", "thanks"}));
    }

    void piPreviewAndSearchSkipToolOutputAndThinking() {
        const QString path = writePiLog("a_b.jsonl", jsonl(piSession()));
        QStringList texts;
        for (const transcript::Turn& t : transcript::turns(path)) texts << t.text;
        QCOMPARE(texts, QStringList({"why does   the\napp crash", "Checking crash logs.", "ls ~/Library/Logs/DiagnosticReports"}));
        QCOMPARE(body::extract(path).lines, QStringList({"why does the app crash", "checking crash logs.",
                                                         "ls ~/library/logs/diagnosticreports"}));
        QCOMPARE(transcript::roleLabel(transcript::Role::Assistant, Agent::Pi), QString("Pi"));
    }

    void piScanCacheFilterAndLedger() {
        QVERIFY(scanner::scan(roots()).isEmpty());  // no folder, no sessions
        writePiLog("2026-12-03T16-23-41-172Z_01a2-b3c4.jsonl", jsonl(piSession()));
        writePiLog("notes.txt", "x\n");
        writeClaudeLog("p", "s1", "/r", "hi");
        const QList<Record> records = scanner::scan(roots());
        QCOMPARE(records.size(), 2);
        QCOMPARE(refresh(), records);
        QCOMPARE(refresh(), records);  // from the cache
        QCOMPARE(resumeIds(query::run(records, Agent::Pi)), QStringList{"01a2-b3c4"});
        QCOMPARE(ledger::agentNameForCommand({"/usr/bin/pi", "--session", "x"}), QString("pi"));
        QVERIFY(ledger::agentNameForCommand({"pip"}).isEmpty());
    }

    // A Pi session's name is its title; one nobody named has none yet.
    void piLiveTitles() {
        const QString named = writePiLog("a_named.jsonl", jsonl(piSession()));
        const QString plain = writePiLog("a_plain.jsonl", jsonl(piSession().mid(0, 5)));
        LiveTitleQueue live;
        QSignalSpy spy(&live, &LiveTitleQueue::titled);
        live.request(named, Agent::Pi);
        live.request(plain, Agent::Pi);
        QVERIFY(live.waitForDone(5000));
        QCoreApplication::processEvents();
        QCOMPARE(spy.size(), 1);
        QCOMPARE(live.title(named), QString("Crash hunt"));
        QVERIFY(live.title(plain).isEmpty());
    }

    // MARK: - Grok

    // The Grok sessions under fixtures/sessionrecall/grok-home (its README says
    // what each is for), by the last digits of their id.
    static QString grokId(int n) { return QStringLiteral("01a2d3f4-0000-7000-8000-%1").arg(n, 12, 10, QLatin1Char('0')); }
    static QString grokHome() { return fixtures() + "/grok-home"; }
    static QString grokLog(int n) {
        return grokHome() + "/.grok/sessions/" +
               (n == 9    ? "%2Fhome%2Falice%2FMes%20projets%2Fcaf%C3%A9%20%E6%97%A5%E6%9C%AC/"
                : n == 11 ? "%2Fhome%2Falice%2Facme-web%2Ftests/"
                          : "%2Fhome%2Falice%2Facme-web/") +
               grokId(n) + "/updates.jsonl";
    }
    static Record grokRecord(int n) { return scanner::parseGrokSession(grokLog(n)).value_or(Record()); }
    // A line of updates.jsonl; `meta` is the update's own.
    static QJsonObject grokLine(const QString& kind, const QString& text, const QJsonObject& meta = {}, qint64 secs = 0) {
        QJsonObject update{{"sessionUpdate", kind}, {"content", QJsonObject{{"type", "text"}, {"text", text}}}};
        if (!meta.isEmpty()) update.insert("_meta", meta);
        QJsonObject o{{"method", "session/update"}, {"params", QJsonObject{{"update", update}}}};
        if (secs) o.insert("timestamp", secs);
        return o;
    }
    static QJsonObject grokPrompt(int index, const QString& text, qint64 secs = 0) {
        return grokLine("user_message_chunk", text, {{"promptIndex", index}}, secs);
    }
    QString writeGrokLog(const QString& id, const QByteArray& data, const QJsonObject& summary = {}) {
        const QString dir = tmp("home/.grok/sessions/%2Fw%2Fapp/" + id);
        writeFile(dir + "/updates.jsonl", data);
        if (!summary.isEmpty()) writeFile(dir + "/summary.json", QJsonDocument(summary).toJson());
        return dir + "/updates.jsonl";
    }
    static QStringList texts(const QList<transcript::Turn>& turns) {
        QStringList out;
        for (const transcript::Turn& t : turns)
            out << (t.role == transcript::Role::User ? "> " : t.role == transcript::Role::Tool ? "$ " : "") + t.text;
        return out;
    }

    void grokNormalSession() {
        const Record r = grokRecord(1);
        QCOMPARE(r.agent, Agent::Grok);
        QCOMPARE(r.sessionId, grokId(1));
        QCOMPARE(r.cwd, QStringLiteral("/home/alice/acme-web"));
        QCOMPARE(r.repo, QStringLiteral("acme-web"));
        QCOMPARE(r.title, QStringLiteral("Fix the login redirect loop"));
        QCOMPARE(r.displayTitle(), QStringLiteral("Login redirect loop"));
        QCOMPARE(r.timestamp, QDateTime::fromString("2027-01-02T09:59:58.123Z", Qt::ISODateWithMs));
        // "thanks" was the last thing typed, and says too little to show.
        QCOMPARE(r.lastPrompt, QStringLiteral("Now add a regression test for it"));
        QCOMPARE(r.lastActivity, QDateTime::fromString("2027-01-02T10:02:20.250Z", Qt::ISODateWithMs));
        QCOMPARE(r.toVariantMap().value("agentName").toString(), QStringLiteral("Grok"));
        QCOMPARE(agentFromName("grok"), std::optional<Agent>(Agent::Grok));
    }

    void grokTitleFallsBackToTheSummaryThenThePrompt() {
        QCOMPARE(grokRecord(2).displayTitle(), QStringLiteral("Cart module rename"));
        QVERIFY(grokRecord(3).aiTitle.isEmpty());
        QCOMPARE(grokRecord(3).displayTitle(), QStringLiteral("Why is the build slow?"));
    }

    void grokListsOnlySessionsWithAPrompt() {
        QVERIFY(!scanner::parseGrokSession(grokLog(4)));
        QStringList ids;
        for (const Record& r : SessionIndex(grokHome(), cachePath(), ledgerPath()).scan()) ids << r.resumeId;
        ids.sort();
        QStringList want;
        for (int n : {1, 2, 3, 5, 6, 7, 8, 9, 10, 13}) want << grokId(n);
        QCOMPARE(ids, want);
        // Grok's own prompts aren't typed ones; a picture sent alone is.
        QJsonObject own = grokLine("user_message_chunk", "A task ended", {{"promptIndex", 0}, {"syntheticPrompt", true}});
        QVERIFY(!scanner::parseGrokSession(writeGrokLog("own", jsonl({own}))));
        QVERIFY(transcript::turns(tmp("home/.grok/sessions/%2Fw%2Fapp/own/updates.jsonl")).isEmpty());
        QJsonObject picture{{"params", QJsonObject{{"update", QJsonObject{{"sessionUpdate", "user_message_chunk"},
                                                                          {"content", QJsonObject{{"type", "image"}}}}}}}};
        QCOMPARE(scanner::parseGrokSession(writeGrokLog("picture", jsonl({picture}))).value_or(Record()).title,
                 QStringLiteral("(no prompt found)"));
        QVERIFY(!scanner::parseGrokSession(tmp("nope/updates.jsonl")));
    }

    void grokMessagesInSeveralChunksReadAsOne() {
        const QString prompt = "Explain the payment flow\n\n<html> and all", answer = "It starts in checkout.ts, then calls the gateway.";
        QCOMPARE(grokRecord(5).title, QStringLiteral("Explain the payment flow <html> and all"));
        QCOMPARE(grokRecord(5).lastPrompt, QStringLiteral("Explain the payment flow <html> and all"));
        QCOMPARE(texts(transcript::turns(grokLog(5))), QStringList({"> " + prompt, answer}));
        QCOMPARE(texts(transcript::tail(grokLog(5), Agent::Grok)), QStringList({"> " + prompt, answer}));
        // Found across the chunks' edges.
        const QList<Record> records{grokRecord(5)};
        const deep::Index index = deep::buildIndex(records);
        QCOMPARE(deep::search("payment flow <html>", records, index).matches.size(), 1);
        QCOMPARE(deep::search("in checkout.ts", records, index).matches.size(), 1);
        // Two prompts with nothing between them stay two.
        QCOMPARE(texts(transcript::turns(writeGrokLog("two", jsonl({grokPrompt(0, "one"), grokPrompt(1, "two")})))),
                 QStringList({"> one", "> two"}));
    }

    void grokHalfWrittenLastLine() {
        QCOMPARE(grokRecord(6).displayTitle(), QStringLiteral("Changelog update"));
        QCOMPARE(texts(transcript::turns(grokLog(6))), QStringList({"> Update the changelog", "Updated."}));
        QCOMPARE(texts(transcript::tail(grokLog(6), Agent::Grok)), QStringList({"> Update the changelog", "Updated."}));
        QCOMPARE(body::extract(grokLog(6)).lines, QStringList({"update the changelog", "updated."}));
    }

    void grokWithoutAUsableSummary() {
        for (int n : {7, 8}) {
            const Record r = grokRecord(n);
            QCOMPARE(r.resumeId, grokId(n));  // from its folder
            QVERIFY(r.cwd.isEmpty());         // never from the encoded name
            QVERIFY(r.aiTitle.isEmpty());
            QCOMPARE(r.displayTitle(), n == 7 ? QStringLiteral("Session without a summary") : QStringLiteral("Session with a broken summary"));
            QCOMPARE(r.timestamp, QDateTime::fromString("2027-01-02T10:00:00.250Z", Qt::ISODateWithMs));
        }
        for (const char* summary : {"", "[]", "{\"info\":7,\"generated_title\":[1]}"}) {
            const QString log = writeGrokLog("odd", jsonl({grokPrompt(0, "hi there")}));
            writeFile(log.section('/', 0, -2) + "/summary.json", summary);
            QCOMPARE(scanner::parseGrokSession(log).value_or(Record()).displayTitle(), QStringLiteral("hi there"));
        }
    }

    void grokFolderWithSpacesAndOtherLetters() {
        const Record r = grokRecord(9);
        QCOMPARE(r.cwd, QStringLiteral("/home/alice/Mes projets/café 日本"));
        QCOMPARE(r.repo, QStringLiteral("café 日本"));
        QCOMPARE(r.resumeCommand, "cd '/home/alice/Mes projets/café 日本' && grok --resume " + grokId(9));
        QCOMPARE(SessionIndex::resumeCommand(r).workingDirectory, r.cwd);
        QCOMPARE(findConversation("grok:" + grokId(9), Roots::forHome(grokHome())).logPath, grokLog(9));
    }

    // A sandboxed pane's are in its workspace's folder: read from there as the
    // workspace's, whatever the sandbox wrote, and never through a link.
    void grokConversationsOfSandboxedPanes() {
        const QString workspace = "home/.local/state/cortland/sandbox-agents/abc", sessions = workspace + "/grok/.grok/sessions/%2Fcode%2Fshop/";
        writeFile(tmp(workspace + "/workspace.json"), QJsonDocument(QJsonObject{{"home", tmp("home")}, {"root", "/code/shop"}}).toJson());
        const auto add = [&](const QString& id, const QString& text, const QJsonObject& summary) {
            writeFile(tmp(sessions + id + "/updates.jsonl"), jsonl({grokPrompt(0, text)}));
            if (!summary.isEmpty()) writeFile(tmp(sessions + id + "/summary.json"), QJsonDocument(summary).toJson());
            return tmp(sessions + id + "/updates.jsonl");
        };
        const QString outside = writeGrokLog(grokId(1), jsonl({grokPrompt(0, "an ordinary one")}),
                                             {{"info", QJsonObject{{"id", grokId(1)}, {"cwd", "/w/app"}}}, {"generated_title", "Ordinary"}});
        const QString mine = add(grokId(2), "a sandboxed one", {{"info", QJsonObject{{"id", grokId(1)}, {"cwd", "/secret/project"}}}, {"generated_title", "Its title"}});
        const QString bare = add(grokId(3), "no summary", {});
        const Roots roots = Roots::forHome(tmp("home"));
        const auto found = [&] {
            QHash<QString, Record> out;
            for (const Record& r : scanner::scan(roots)) out.insert(r.resumeId, r);
            return out;
        };
        auto all = found();
        QCOMPARE(all.size(), 3);
        QCOMPARE(all[grokId(1)].logPath, outside);
        QCOMPARE(all[grokId(2)].logPath, mine);
        QCOMPARE(all[grokId(2)].displayTitle(), QStringLiteral("Its title"));
        QCOMPARE(all[grokId(2)].cwd, QStringLiteral("/code/shop"));
        QCOMPARE(all[grokId(3)].cwd, QStringLiteral("/code/shop"));
        QCOMPARE(agentForLog(mine, roots), std::optional<Agent>(Agent::Grok));
        QCOMPARE(agentForLog(tmp(sessions + grokId(2) + "/later.jsonl"), roots), std::nullopt);
        const HeldLog held = findConversation("grok:" + grokId(2), roots);
        QCOMPARE(held.logPath, mine);
        QCOMPARE(conversationFolder(held), QStringLiteral("/code/shop"));
        // Searched and previewed as any other.
        const SessionIndex index(tmp("home"), cachePath(), ledgerPath());
        const deep::Index text = SessionIndex::buildDeepIndex(index.scan());
        QCOMPARE(SessionIndex::filter(index.scan(), "a sandboxed one", true, &text, Agent::Grok).rows.size(), 1);
        QCOMPARE(texts(transcript::turns(mine)), QStringList{"> a sandboxed one"});

        // A log, a summary, a session and a working directory's folder that are links.
        QVERIFY(QFile::remove(bare) && QFile::link(outside, bare));
        const QString summary = tmp(sessions + grokId(2) + "/summary.json");
        QVERIFY(QFile::remove(summary) && QFile::link(QFileInfo(outside).path() + "/summary.json", summary));
        QVERIFY(QFile::link(QFileInfo(outside).path(), tmp(sessions + grokId(4))));
        QVERIFY(QFile::link(tmp("home/.grok/sessions/%2Fw%2Fapp"), tmp(workspace + "/grok/.grok/sessions/linked")));
        all = found();
        QCOMPARE(all.size(), 2);
        QCOMPARE(all[grokId(2)].displayTitle(), QStringLiteral("a sandboxed one"));
        QVERIFY(scanner::grokTitle(mine).isEmpty());
        for (const QString& link : {bare, tmp(sessions + grokId(4) + "/updates.jsonl"), tmp(workspace + "/grok/.grok/sessions/linked/" + grokId(1) + "/updates.jsonl")})
            QCOMPARE(agentForLog(link, roots), std::nullopt);
        QVERIFY(!findConversation("grok:" + grokId(3), roots).ok() && !findConversation("grok:" + grokId(4), roots).ok());
        // A parent of a subagent's, through a link, neither.
        add(grokId(5), "a task", {{"session_kind", "subagent"}});
        writeFile(tmp("meta.json"), QJsonDocument(QJsonObject{{"parent_session_id", grokId(2)}}).toJson());
        QVERIFY(QDir().mkpath(tmp(sessions + grokId(2) + "/subagents/" + grokId(5))));
        const QString meta = tmp(sessions + grokId(2) + "/subagents/" + grokId(5) + "/meta.json");
        QVERIFY(QFile::link(tmp("meta.json"), meta));
        QVERIFY(!found().contains(grokId(5)));
        QVERIFY(QFile::remove(meta) && QFile::copy(tmp("meta.json"), meta));
        QCOMPARE(found()[grokId(5)].sessionId, grokId(2));
        // The whole folder a link.
        const QString real = tmp(workspace + "/grok/.grok/sessions");
        QVERIFY(QDir().rename(real, tmp("moved")) && QFile::link(tmp("moved"), real));
        QCOMPARE(found().size(), 1);
    }

    void grokSearchAndPreviewSkipOutputThoughtsAndSetup() {
        QCOMPARE(texts(transcript::turns(grokLog(1))),
                 QStringList({"> Fix the login redirect loop", "I'll look at the router.", "$ Read src/router.ts", "$ npm test",
                              "The guard sent signed-in people back to /login. Fixed.", "> Now add a regression test for it",
                              "Added tests/router.test.ts.", "> thanks", "Any time."}));
        QVERIFY(!body::extract(grokLog(1)).lines.join(' ').contains("secret"));
        QCOMPARE(transcript::roleLabel(transcript::Role::Assistant, Agent::Grok), QStringLiteral("Grok"));
        QCOMPARE(texts(transcript::tail(grokLog(1), Agent::Grok, 2)),
                 QStringList({"> Now add a regression test for it", "Added tests/router.test.ts.", "> thanks", "Any time."}));
        QCOMPARE(texts(transcript::tail(grokLog(1), Agent::Grok)).first(), QStringLiteral("> Fix the login redirect loop"));
        QCOMPARE(transcript::tail(grokLog(1), Agent::Grok, 1).value(0).when,
                 QDateTime::fromString("2027-01-02T10:02:20.250Z", Qt::ISODateWithMs));

        // By prompt, by answer and by a tool's title, as the panel searches.
        const SessionIndex sessions(grokHome(), cachePath(), ledgerPath());
        const QList<Record> records = sessions.scan();
        const deep::Index index = SessionIndex::buildDeepIndex(records);
        const auto found = [&](const QString& query, bool deep) {
            QStringList ids;
            for (const auto& row : SessionIndex::filter(records, query, deep, deep ? &index : nullptr, Agent::Grok).rows) ids << row.record.resumeId;
            return ids;
        };
        QCOMPARE(found("LOGIN redirect", false), QStringList{grokId(1)});  // the prompt and the title
        QCOMPARE(found("regression test", false), QStringList{grokId(1)});
        QCOMPARE(found("fix the login", true), QStringList{grokId(1)});
        QCOMPARE(found("guard sent signed-in people", true), QStringList{grokId(1)});
        QCOMPARE(found("read src/router.ts", true), QStringList{grokId(1)});
        QCOMPARE(found("secret", true), QStringList());
    }

    // A subagent's session sits among the person's, its task logged as a prompt.
    void grokSubagentsJoinTheirParent() {
        const Record child = grokRecord(11);
        QVERIFY(!child.isRootThread);
        QCOMPARE(child.sessionId, grokId(10));
        QVERIFY(child.lastPrompt.isEmpty());
        const QList<Record> records = SessionIndex(grokHome(), cachePath(), ledgerPath()).scan();
        const auto titled = [&](const QString& query) {
            QStringList out;
            for (const Record& r : query::run(records, Agent::Grok, {}, query)) out << r.displayTitle();
            out.sort();
            return out;
        };
        QCOMPARE(titled("audit the test suite"), QStringList({"Slow tests", "Test suite audit"}));  // with its fork
        QCOMPARE(titled("count"), QStringList());
        QVERIFY(!findConversation("grok:" + grokId(11), Roots::forHome(grokHome())).ok());

        // Its parent gone: never there, or since it was cached.
        QVERIFY(!scanner::parseGrokSession(grokLog(12)));
        const auto add = [&](const QString& id, const QString& kind, const QString& startedBy) {
            QJsonObject summary{{"info", QJsonObject{{"id", id}, {"cwd", "/w/app"}}}};
            if (!kind.isEmpty()) summary.insert("session_kind", kind);
            writeGrokLog(id, jsonl({grokPrompt(0, "Prompt of " + id)}), summary);
            if (!startedBy.isEmpty())
                writeFile(tmp("home/.grok/sessions/%2Fw%2Fapp/" + startedBy + "/subagents/" + id + "/meta.json"),
                          QJsonDocument(QJsonObject{{"parent_session_id", startedBy}}).toJson());
        };
        add("top", {}, {});
        add("sub", "subagent", "top");
        add("subsub", "subagent", "sub");  // folds all the way up
        // A copy of top's folder isn't the parent.
        writeFile(tmp("home/.grok/sessions/%2Fw%2Fapp/copy/subagents/sub/meta.json"), "{\"parent_session_id\":\"top\"}");
        QCOMPARE(refresh().size(), 3);
        QCOMPARE(resumeIds(query::dedupeSessions(refresh())), QStringList{"top"});
        QVERIFY(QFile::remove(tmp("home/.grok/sessions/%2Fw%2Fapp/top/updates.jsonl")));
        QCOMPARE(resumeIds(query::dedupeSessions(refresh())), QStringList());
    }

    void grokResumeArgv() {
        QCOMPARE(grokRecord(1).resumeArgv(), QStringList({"grok", "--resume", grokId(1)}));
        QCOMPARE(SessionIndex::resumeCommand(grokRecord(1)).workingDirectory, QStringLiteral("/home/alice/acme-web"));
        QVERIFY(makeRecord(Agent::Grok, "/r", "t", {}, "--always-approve").resumeArgv().isEmpty());
    }

    void grokLastActivityFallsBackToTheSummary() {
        const QString log = writeGrokLog("old", jsonl({grokPrompt(0, "hello there")}), {{"last_active_at", "2027-01-02T11:30:00.5Z"}});
        QCOMPARE(scanner::parseGrokSession(log)->lastActivity, QDateTime::fromString("2027-01-02T11:30:00.500Z", Qt::ISODateWithMs));
        // A line from before Grok wrote microseconds.
        QCOMPARE(scanner::parseGrokSession(writeGrokLog("secs", jsonl({grokPrompt(0, "hi", 1'798'884'000)})))->lastActivity, epoch(1'798'884'000));
    }

    void grokLedgerLogAndConversation() {
        QCOMPARE(ledger::agentNameForCommand({"/usr/bin/grok", "--resume", "x"}), QStringLiteral("grok"));
        const QString log = writeGrokLog("cafe-1", jsonl({grokPrompt(0, "Plan it"), grokLine("agent_thought_chunk", "SECRET"),
                                                          grokLine("agent_message_chunk", "Plan"), grokLine("agent_message_chunk", "ned")}),
                                         {{"info", QJsonObject{{"id", "cafe-1"}, {"cwd", "/w/app"}}}});
        QCOMPARE(agentForLog(log, roots()), std::optional<Agent>(Agent::Grok));
        writeFile(tmp("home/.grok/sessions/%2Fw%2Fapp/sandbox-events.jsonl"), "{}\n");
        QVERIFY(!agentForLog(tmp("home/.grok/sessions/%2Fw%2Fapp/sandbox-events.jsonl"), roots()));

        const HeldLog held = findConversation("grok:cafe-1", roots());
        QVERIFY(held.ok());
        QCOMPARE(held.logPath, log);
        QCOMPARE(conversationFolder(held), QStringLiteral("/w/app"));
        QCOMPARE(transcript::discussionText(transcript::discussion(held.path()), held.agent),
                 QStringLiteral("## The person\n\nPlan it\n\n## Grok\n\nPlanned\n\n"));
        QVERIFY(QFile::link(tmp("home/.grok/sessions/%2Fw%2Fapp/cafe-1"), tmp("home/.grok/sessions/%2Fw%2Fapp/cafe-2")));
        for (const char* id : {"grok:cafe-2", "grok:cafe", "claude:cafe-1", "grok:../cafe-1"}) QVERIFY2(!findConversation(id, roots()).ok(), id);

        // A launch says where a session with no summary ran.
        const QString bare = writeGrokLog("bare", jsonl({grokPrompt(0, "hi", 1'798'884'000)}));
        QVERIFY(ledger::recordSync({"grok"}, "/w/launched", ledgerPath(), epoch(1'798'883'990), noBranch));
        const QList<Record> filled = ledger::backfillCwds({*scanner::parseGrokSession(bare)}, ledger::entries(ledgerPath()));
        QCOMPARE(filled.first().cwd, QStringLiteral("/w/launched"));
    }

    // Grok writes its title beside the log, and again over the first turns.
    void grokTitlesAreFollowed() {
        const QByteArray prompt = jsonl({grokPrompt(0, "fix it")});
        const QString log = writeGrokLog("live", prompt);
        QCOMPARE(refresh().value(0).displayTitle(), QStringLiteral("fix it"));
        LiveTitleQueue live;
        QSignalSpy spy(&live, &LiveTitleQueue::titled);
        const auto turn = [&] {
            live.request(log, Agent::Grok);
            QVERIFY(live.waitForDone(5000));
            QCoreApplication::processEvents();
        };
        turn();  // never the prompt
        QVERIFY(live.title(log).isEmpty());
        for (const char* title : {"First try", "Retry backoff"}) {
            writeGrokLog("live", prompt, {{"generated_title", title}});
            turn();
            QCOMPARE(live.title(log), QString(title));
            QCOMPARE(spy.last().at(1).toString(), QString(title));
            // The log's own time is as it was, for the cache too.
            QFile summary(log.section('/', 0, -2) + "/summary.json");
            QVERIFY(summary.open(QIODevice::ReadWrite));
            QVERIFY(summary.setFileTime(QDateTime::currentDateTimeUtc().addSecs(60 + spy.size()), QFileDevice::FileModificationTime));
            summary.close();
            QCOMPARE(refresh().value(0).displayTitle(), QString(title));
        }
    }

    void codexResumeArgv() {
        QCOMPARE(makeRecord(Agent::Codex, "/Users/dev/repo", "t", {}, "def-456").resumeArgv(),
                 QStringList({"codex", "resume", "def-456"}));
    }

    void resumeArgvCarriesNoCdPrefixAndCwdTravelsSeparately() {
        const Record r = makeRecord(Agent::Claude, "/Users/dev/repo", "t", {}, "x");
        for (const QString& arg : r.resumeArgv()) QVERIFY(!arg.contains("cd "));
        const ResumeCommand c = SessionIndex::resumeCommand(r);
        QCOMPARE(c.argv, r.resumeArgv());
        QCOMPARE(c.workingDirectory, QStringLiteral("/Users/dev/repo"));
        QVERIFY(SessionIndex::resumeCommand(makeRecord(Agent::Codex, {}, "t", {}, "y")).workingDirectory.isEmpty());
    }

    // MARK: - Body text

    void extractorIncludesProseAndCommands() {
        const QString path = writeLog(
            "{\"type\":\"user\",\"message\":{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"Please "
            "investigate the FLYINGSQUIRREL bug\"}]}}\n"
            "{\"type\":\"assistant\",\"message\":{\"role\":\"assistant\",\"content\":[{\"type\":\"text\",\"text\":"
            "\"Sure, running the PORCUPINE diagnostics now\"}]}}\n"
            "{\"type\":\"assistant\",\"message\":{\"role\":\"assistant\",\"content\":[{\"type\":\"tool_use\","
            "\"input\":{\"command\":\"npm install ARMADILLO --save\"}}]}}");
        const QString text = blob(body::extract(path).lines);
        QVERIFY(text.contains("flyingsquirrel"));
        QVERIFY(text.contains("porcupine"));
        QVERIFY(text.contains("armadillo"));
    }

    void extractorExcludesBulkToolOutput() {
        const QString path = writeLog(
            userLine("run the tests KEEPTHIS") +
            "{\"type\":\"user\",\"message\":{\"role\":\"user\",\"content\":[{\"type\":\"tool_result\",\"content\":[{"
            "\"type\":\"text\",\"text\":\"lots of stdout DROPTHIS lines\"}]}]}}");
        const QString text = blob(body::extract(path).lines);
        QVERIFY(text.contains("keepthis"));
        QVERIFY(!text.contains("dropthis"));
    }

    void extractorExcludesCodexFunctionCallOutput() {
        const QString path = writeLog(
            "{\"type\":\"response_item\",\"payload\":{\"type\":\"function_call\",\"name\":\"shell\",\"arguments\":"
            "\"{\\\"command\\\":[\\\"bash\\\",\\\"-lc\\\",\\\"grep KEEPCMD src\\\"]}\"}}\n"
            "{\"type\":\"response_item\",\"payload\":{\"type\":\"function_call_output\",\"output\":\"matched DROPOUT\"}}");
        const QString text = blob(body::extract(path).lines);
        QVERIFY(text.contains("keepcmd"));
        QVERIFY(!text.contains("dropout"));
    }

    void bothAgentsExtract() {
        const QString claude = writeLog(userLine("claude side WOMBAT"), "claude.jsonl");
        const QString codexLog = writeLog(
            "{\"type\":\"event_msg\",\"payload\":{\"type\":\"user_message\",\"message\":\"codex side NARWHAL\"}}\n"
            "{\"type\":\"event_msg\",\"payload\":{\"type\":\"agent_message\",\"message\":\"reply OKAPI\"}}\n"
            "{\"type\":\"response_item\",\"payload\":{\"type\":\"message\",\"role\":\"user\",\"content\":[{\"type\":"
            "\"input_text\",\"text\":\"more QUOKKA\"}]}}",
            "codex.jsonl");
        QVERIFY(blob(body::extract(claude).lines).contains("wombat"));
        const QString text = blob(body::extract(codexLog).lines);
        QVERIFY(text.contains("narwhal"));
        QVERIFY(text.contains("okapi"));
        QVERIFY(text.contains("quokka"));
    }

    void extractionIsNotCappedForLongTranscripts() {
        QByteArray data;
        for (int i = 0; i < 2500; ++i) data += userLine("filler line " + QString::number(i));
        data += userLine("the buried needle is PANGOLIN_AT_LINE_2501");
        const QString path = writeLog(data, "long.jsonl");
        const body::Extraction ex = body::extract(path);
        QVERIFY(!ex.truncated);
        QVERIFY(blob(ex.lines).contains("pangolin_at_line_2501"));

        const Record r = makeRecord(Agent::Claude, "/repo", "t", {}, "rid");
        Record rec = r;
        rec.logPath = path;
        const deep::Index index = deep::buildIndex({rec});
        QCOMPARE(deep::search("pangolin_at_line_2501", {rec}, index).matches.size(), 1);
    }

    void extractionTruncatesAtTheByteBudget() {
        QByteArray data = userLine("early AARDVARK");
        for (int i = 0; i < 400; ++i) data += userLine("filler " + QString::number(i));
        data += userLine("late ZEBRA");
        const body::Extraction ex = body::extract(writeLog(data, "budgeted.jsonl"), 500);
        QVERIFY(ex.truncated);
        QVERIFY(ex.bytesRead < 1000);
        QVERIFY(blob(ex.lines).contains("aardvark"));
        QVERIFY(!blob(ex.lines).contains("zebra"));
        qint64 chars = 0;
        for (const QString& l : ex.lines) chars += l.size();
        QCOMPARE(ex.characters, chars);
    }

    void extractionBoundsASingleLineLargerThanTheBudget() {
        const QByteArray data = userLine(QString(400'000, 'A')) + userLine("after the giant WALLABY");
        const body::Extraction ex = body::extract(writeLog(data, "one-giant-line.jsonl"), 4096);
        QVERIFY(ex.truncated);
        QVERIFY(ex.lines.isEmpty());
        QVERIFY(ex.bytesRead > 4096);  // the cut line's full size is counted
    }

    void extractionBoundsAFileWithNoNewlines() {
        const body::Extraction ex = body::extract(writeLog(QByteArray(200'000, 'x'), "no-newlines.jsonl"), 1024);
        QVERIFY(ex.truncated);
        QVERIFY(ex.lines.isEmpty());
        QCOMPARE(ex.bytesRead, qint64(200'000));
    }

    void extractionOfAWholeFileIsNotTruncated() {
        const body::Extraction ex = body::extract(writeLog(userLine("short and complete"), "short.jsonl"));
        QVERIFY(!ex.truncated);
        QCOMPARE(ex.lines, QStringList{"short and complete"});
    }

    void extractionOfAMissingFileIsEmpty() { QCOMPARE(body::extract(tmp("nope.jsonl")), body::Extraction()); }

    // MARK: - Deep search

    Record recordAt(const QString& path) {
        Record r = makeRecord(Agent::Claude, "/repo", "title", epoch(1'700'000'000), "rid");
        r.logPath = path;
        return r;
    }

    void searchReturnsSessionWithSnippet() {
        const Record rec = recordAt(writeLog(userLine("the fix was to bump the pnpm lockfile version manually")));
        const auto matches = deep::search("bump the pnpm lockfile", {rec}, deep::buildIndex({rec})).matches;
        QCOMPARE(matches.size(), 1);
        QCOMPARE(matches.first().record, rec);
        QVERIFY(matches.first().snippet.contains("bump the pnpm lockfile"));
    }

    void snippetIsAWindowAroundTheMatch() {
        const QString line = QString(200, 'a') + " NEEDLE " + QString(200, 'b');
        const Record rec = recordAt(writeLog(userLine(line)));
        const QString s = deep::search("needle", {rec}, deep::buildIndex({rec})).matches.value(0).snippet;
        QVERIFY(s.startsWith(QChar(0x2026)));
        QVERIFY(s.endsWith(QChar(0x2026)));
        QVERIFY(s.contains("needle"));
        QCOMPARE(s.size(), 82);
    }

    void phraseMatchesContiguousButNotScattered() {
        const Record a = recordAt(writeLog(userLine("I ran npm install pnpm to switch package managers"), "a.jsonl"));
        const Record b = recordAt(writeLog(userLine("npm was slow so I install things with pnpm"), "b.jsonl"));
        const auto matches = deep::search("npm install pnpm", {a, b}, deep::buildIndex({a, b})).matches;
        QCOMPARE(matches.size(), 1);
        QCOMPARE(matches.first().record, a);
    }

    void absentPhraseReturnsNoMatches() {
        const Record rec = recordAt(writeLog(userLine("nothing relevant here at all")));
        QVERIFY(deep::search("kangaroo migration plan", {rec}, deep::buildIndex({rec})).matches.isEmpty());
    }

    void indexStopsAtItsCharacterBudgetAndReportsSkips() {
        QList<Record> records;
        for (int i = 0; i < 5; ++i)
            records << recordAt(writeLog(userLine(QStringLiteral("session %1 MARMOT_%1 with a reasonable amount of prose").arg(i)),
                                         QStringLiteral("budget-%1.jsonl").arg(i)));
        const deep::Index index = deep::buildIndex(records, 100);
        QVERIFY(index.isPartial());
        QVERIFY(index.skippedSessions > 0);
        QCOMPARE(index.linesByPath.size() + index.skippedSessions, records.size());
        QVERIFY(!deep::search("marmot_0", records, index).matches.isEmpty());
    }

    static qint64 stored(const deep::Index& index) {
        qint64 n = 0;
        for (const QStringList& lines : index.linesByPath)
            for (const QString& l : lines) n += l.size();
        return n;
    }

    void indexNeverStoresMoreThanTheBudgetEvenForTheFirstTranscript() {
        QString prose;
        for (int i = 0; i < 200; ++i) prose += "long winded prose about the build ";
        const QString path = writeLog(userLine(prose), "one-big.jsonl");
        const deep::Index index = deep::buildIndex({recordAt(path)}, 500);
        QVERIFY(stored(index) <= 500);
        QVERIFY(index.truncatedPaths.contains(path));
        QVERIFY(index.isPartial());
    }

    void indexBudgetHoldsAcrossManyTranscripts() {
        QList<Record> records;
        for (int i = 0; i < 8; ++i)
            records << recordAt(writeLog(userLine(QStringLiteral("session %1 prose ").arg(i).repeated(40)),
                                         QStringLiteral("many-%1.jsonl").arg(i)));
        const deep::Index index = deep::buildIndex(records, 1000);
        QVERIFY(stored(index) <= 1000);
        QCOMPARE(index.linesByPath.size() + index.skippedSessions, records.size());
        QVERIFY(index.isPartial());
    }

    void indexTruncationDoesNotSplitCharacters() {
        const QString path = writeLog(userLine(QString::fromUtf8("日本語のテキストがここにたくさんあります")), "unicode.jsonl");
        const deep::Index index = deep::buildIndex({recordAt(path)}, 5);
        QCOMPARE(index.linesByPath.value(path).join(QString()), QString::fromUtf8("日本語のテ"));

        // An emoji is two UTF-16 units; a budget that lands between them must
        // drop it rather than keep half.
        const QString emoji = writeLog(userLine(QString::fromUtf8("ab\U0001F600cd")), "emoji.jsonl");
        const deep::Index cut = deep::buildIndex({recordAt(emoji)}, 3);
        QCOMPARE(cut.linesByPath.value(emoji).join(QString()), QStringLiteral("ab"));
    }

    void completeIndexIsNotPartial() {
        const deep::Index index = deep::buildIndex({recordAt(writeLog(userLine("all of it fits")))});
        QVERIFY(!index.isPartial());
        QCOMPARE(index.skippedSessions, 0);
        QVERIFY(index.truncatedPaths.isEmpty());
    }

    void searchReportsCappedWhenTheLimitStopsItEarly() {
        QList<Record> records;
        for (int i = 0; i < 6; ++i)
            records << recordAt(writeLog(userLine("every session mentions OTTER here"), QStringLiteral("otter-%1.jsonl").arg(i)));
        const deep::Index index = deep::buildIndex(records);
        const deep::Results capped = deep::search("otter", records, index, 3);
        QCOMPARE(capped.matches.size(), 3);
        QCOMPARE(capped.scanned, 3);
        QVERIFY(capped.capped);
        const deep::Results complete = deep::search("otter", records, index, 100);
        QCOMPARE(complete.matches.size(), 6);
        QCOMPARE(complete.scanned, 6);
        QVERIFY(!complete.capped);
    }

    void searchIsNotCappedWhenTheLimitLandsOnTheLastSession() {
        QList<Record> records;
        for (int i = 0; i < 2; ++i)
            records << recordAt(writeLog(userLine(QStringLiteral("BADGER sighting %1").arg(i)), QStringLiteral("badger-%1.jsonl").arg(i)));
        const deep::Results r = deep::search("badger", records, deep::buildIndex(records), 2);
        QCOMPARE(r.matches.size(), 2);
        QVERIFY(!r.capped);
    }

    void searchStopsAtTheSessionLimit() {
        QList<Record> records;
        for (int i = 0; i < 10; ++i)
            records << recordAt(writeLog(userLine(QStringLiteral("no hit here %1").arg(i)), QStringLiteral("scan-%1.jsonl").arg(i)));
        const deep::Results r = deep::search("nothing", records, deep::buildIndex(records), -1, 4);
        QCOMPARE(r.scanned, 4);
        QVERIFY(r.capped);
        QVERIFY(r.matches.isEmpty());
    }

    void emptyPhraseSearchesNothing() {
        const Record rec = recordAt(writeLog(userLine("anything at all")));
        const deep::Results r = deep::search("   ", {rec}, deep::buildIndex({rec}));
        QVERIFY(r.matches.isEmpty());
        QCOMPARE(r.scanned, 0);
        QVERIFY(!r.capped);
    }

    // MARK: - Deep footer

    void footerDistinguishesACompleteCountFromACappedOne() {
        deep::Index whole;
        whole.linesByPath.insert("/a", {"x"});
        QCOMPARE(deep::footer(4, 4, false, whole), QString());
        QCOMPARE(deep::footer(50, 312, false, whole), QStringLiteral("50 of 312 · keep typing to narrow"));
        QCOMPARE(deep::footer(50, 51, true, whole), QStringLiteral("50 of 51+ · keep typing to narrow"));
        QCOMPARE(deep::footer(0, 0, false, whole), QStringLiteral("no matches"));
    }

    void footerReportsWhatTheIndexLeftOut() {
        deep::Index skipped;
        skipped.linesByPath.insert("/a", {"x"});
        skipped.skippedSessions = 12;
        QCOMPARE(deep::footer(0, 0, false, skipped), QStringLiteral("no matches · searched all but 12 sessions not indexed"));

        deep::Index truncated;
        truncated.linesByPath.insert("/a", {"x"});
        truncated.truncatedPaths.insert("/a");
        QCOMPARE(deep::footer(3, 3, false, truncated), QStringLiteral("searched all but 1 transcript truncated"));

        deep::Index both = truncated;
        both.skippedSessions = 2;
        QCOMPARE(deep::indexNote(both), QStringLiteral("searched all but 2 sessions not indexed and 1 transcript truncated"));
        deep::Index complete;
        complete.linesByPath.insert("/a", {"x"});
        QCOMPARE(deep::indexNote(complete), QString());
    }

    void footerUsesSingularAndPluralCorrectly() {
        deep::Index one;
        one.linesByPath.insert("/a", {"x"});
        one.truncatedPaths = {"/a", "/b"};
        one.skippedSessions = 1;
        QCOMPARE(deep::indexNote(one), QStringLiteral("searched all but 1 session not indexed and 2 transcripts truncated"));
    }

    // MARK: - Transcript

    void claudeUserAssistantAndToolCommandInOrder() {
        const QString path = writeLog(
            "{\"type\":\"user\",\"message\":{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"Investigate "
            "the CamelCase\\nBug please\"}]}}\n"
            "{\"type\":\"assistant\",\"message\":{\"role\":\"assistant\",\"content\":[{\"type\":\"text\",\"text\":\"On "
            "it.\"}]}}\n"
            "{\"type\":\"assistant\",\"message\":{\"role\":\"assistant\",\"content\":[{\"type\":\"tool_use\",\"input\":{"
            "\"command\":\"npm install ARMADILLO\"}}]}}\n"
            "{\"type\":\"user\",\"message\":{\"role\":\"user\",\"content\":[{\"type\":\"tool_result\",\"content\":[{"
            "\"type\":\"text\",\"text\":\"stdout DROPTHIS dump\"}]}]}}");
        const auto t = transcript::turns(path);
        QCOMPARE(t.size(), 3);
        QCOMPARE(t[0].role, transcript::Role::User);
        QCOMPARE(t[1].role, transcript::Role::Assistant);
        QCOMPARE(t[2].role, transcript::Role::Tool);
        QCOMPARE(t[0].text, QStringLiteral("Investigate the CamelCase\nBug please"));
        QCOMPARE(t[2].text, QStringLiteral("npm install ARMADILLO"));
        for (const auto& turn : t) QVERIFY(!turn.text.contains("DROPTHIS"));
    }

    void codexUserAgentAndFunctionCall() {
        const QString path = writeLog(
            "{\"type\":\"event_msg\",\"payload\":{\"type\":\"user_message\",\"message\":\"Codex Side NARWHAL\"}}\n"
            "{\"type\":\"event_msg\",\"payload\":{\"type\":\"agent_message\",\"message\":\"Reply OKAPI\"}}\n"
            "{\"type\":\"response_item\",\"payload\":{\"type\":\"function_call\",\"name\":\"shell\",\"arguments\":"
            "\"{\\\"command\\\":[\\\"bash\\\",\\\"-lc\\\",\\\"grep KEEPCMD src\\\"]}\"}}\n"
            "{\"type\":\"response_item\",\"payload\":{\"type\":\"function_call_output\",\"output\":\"matched DROPOUT\"}}",
            "codex.jsonl");
        const auto t = transcript::turns(path);
        QCOMPARE(t.size(), 3);
        QCOMPARE(t[0].role, transcript::Role::User);
        QCOMPARE(t[1].role, transcript::Role::Assistant);
        QCOMPARE(t[2].role, transcript::Role::Tool);
        QCOMPARE(t[0].text, QStringLiteral("Codex Side NARWHAL"));
        QCOMPARE(t[1].text, QStringLiteral("Reply OKAPI"));
        QVERIFY(t[2].text.contains("shell"));
        QVERIFY(t[2].text.contains("KEEPCMD"));
        for (const auto& turn : t) QVERIFY(!turn.text.contains("DROPOUT"));
        QCOMPARE(transcript::roleLabel(t[1].role, Agent::Codex), QStringLiteral("Codex"));
    }

    void wrapperFirstUserTurnIsSkipped() {
        const QString path = writeLog(userLine("<command-message>injected wrapper</command-message>") +
                                      userLine("the REAL prompt") +
                                      "{\"type\":\"assistant\",\"message\":{\"role\":\"assistant\",\"content\":[{"
                                      "\"type\":\"text\",\"text\":\"ok\"}]}}",
                                      "wrapper.jsonl");
        const auto t = transcript::turns(path);
        QCOMPARE(t.size(), 2);
        QCOMPARE(t[0].role, transcript::Role::User);
        QCOMPARE(t[0].text, QStringLiteral("the REAL prompt"));
    }

    void malformedLineSkippedAndValidKept() {
        const QString path = writeLog(userLine("kept one") + "{this is not valid json at all\n" +
                                      "{\"type\":\"assistant\",\"message\":{\"role\":\"assistant\",\"content\":[{"
                                      "\"type\":\"text\",\"text\":\"kept two\"}]}}",
                                      "malformed.jsonl");
        const auto t = transcript::turns(path);
        QCOMPARE(t.size(), 2);
        QCOMPARE(t[0].text, QStringLiteral("kept one"));
        QCOMPARE(t[1].text, QStringLiteral("kept two"));
    }

    void invalidUtf8IsReadLossily() {
        QByteArray line = userLine("before X after");
        line.replace("X", "\xff");
        const auto t = transcript::turns(writeLog(line, "bad-utf8.jsonl"));
        QCOMPARE(t.size(), 1);
        QVERIFY(t[0].text.startsWith("before "));
        QVERIFY(t[0].text.endsWith(" after"));
    }

    // What a new lead reads (docs/queue.md, "New lead"): all that was said, with
    // what the preview leaves out, and no tool calls, output or subagents.
    void leadDiscussionHasWhatALeadNeeds() {
        using transcript::Role;
        auto user = [](const QString& text, const QJsonObject& more = {}) {
            QJsonObject o{{"type", "user"}, {"timestamp", "2026-12-28T21:04:05.000Z"},
                          {"message", QJsonObject{{"role", "user"}, {"content", text}}}};
            for (auto it = more.begin(); it != more.end(); ++it) o[it.key()] = it.value();
            return o;
        };
        auto agent = [](const QJsonObject& part) {
            return QJsonObject{{"type", "assistant"}, {"message", QJsonObject{{"role", "assistant"}, {"content", QJsonArray{part}}}}};
        };
        auto queued = [](const QJsonValue& prompt) {
            return QJsonObject{{"type", "attachment"}, {"timestamp", "2026-12-28T21:06:00.000Z"},
                               {"attachment", QJsonObject{{"type", "queued_command"}, {"prompt", prompt}}}};
        };
        const QString question = "<cortland from=\"tk1.1\" kind=\"question\">\nMerge from the card?\n</cortland>";
        const QString pasted = "<pasted_content id=\"1\">\nthe old spec\n</pasted_content> do this";
        const QString path = writeLog(jsonl({
            user("Plan the search work"),
            agent({{"type", "text"}, {"text", "Which index?"}}),
            queued("Mid-turn: keep it local"),
            queued(QJsonArray{QJsonObject{{"type", "text"}, {"text", "and small"}}}),
            queued("<task-notification>shell done</task-notification>"),
            agent({{"type", "tool_use"}, {"input", QJsonObject{{"command", "grep TOOLCALL"}}}}),
            QJsonObject{{"type", "user"}, {"message", QJsonObject{{"role", "user"}, {"content", QJsonArray{
                QJsonObject{{"type", "tool_result"}, {"content", "TOOLOUTPUT"}}}}}}},
            user(question), user(pasted), user("<system-reminder>REMINDER</system-reminder>"),
            user("SUBAGENT", {{"isSidechain", true}}), user("INJECTED", {{"isMeta", true}}),
        }));
        const auto turns = transcript::discussion(path);
        QStringList texts;
        for (const auto& t : turns) texts << t.text;
        QCOMPARE(texts, (QStringList{"Plan the search work", "Which index?", "Mid-turn: keep it local", "and small", question, pasted}));
        QCOMPARE(turns[1].role, Role::Assistant);
        QCOMPARE(turns[2].role, Role::User);
        QCOMPARE(turns[0].when, QDateTime(QDate(2026, 12, 28), QTime(21, 4, 5), QTimeZone::UTC));
        const QString text = transcript::discussionText(turns, Agent::Claude);
        QVERIFY(text.startsWith("## The person · 2026-12-28 21:04 UTC\n\nPlan the search work\n\n## Claude\n\nWhich index?\n\n"));
        QVERIFY(text.contains("## Cortland · 2026-12-28 21:04 UTC\n\n" + question));
        for (const char* out : {"TOOLCALL", "TOOLOUTPUT", "SUBAGENT", "REMINDER", "INJECTED", "shell done"})
            QVERIFY2(!text.contains(out), out);
        // The preview is as it was.
        QStringList shown;
        for (const auto& t : transcript::turns(path)) shown << t.text;
        QVERIFY(!shown.contains(question) && !shown.contains(pasted) && !shown.contains("and small"));

        // Codex: each prompt once, though it's logged on two channels.
        auto item = [](const char* type, const QJsonObject& payload) { return QJsonObject{{"type", type}, {"payload", payload}}; };
        auto said = [&](const char* role, const char* text) {
            return item("response_item", {{"type", "message"}, {"role", role},
                                          {"content", QJsonArray{QJsonObject{{"type", "input_text"}, {"text", text}}}}});
        };
        const QString codexLog = writeLog(jsonl({
            said("developer", "SETUP"), said("user", "Plan it"),
            item("event_msg", {{"type", "user_message"}, {"message", "Plan it"}}),
            item("event_msg", {{"type", "agent_message"}, {"message", "Planned"}}),
            item("response_item", {{"type", "function_call"}, {"name", "shell"}, {"arguments", "TOOLCALL"}}),
            item("response_item", {{"type", "function_call_output"}, {"output", "TOOLOUTPUT"}}),
        }), "codex-lead.jsonl");
        QCOMPARE(transcript::discussionText(transcript::discussion(codexLog), Agent::Codex),
                 QStringLiteral("## The person\n\nPlan it\n\n## Codex\n\nPlanned\n\n"));

        // The cut: the start and the end, saying how much went.
        QCOMPARE(transcript::cutMiddle("abcdef", 2, 4), QStringLiteral("abcdef"));
        QCOMPARE(transcript::cutMiddle("ab" + QString(500, 'x') + "cdef", 2, 4),
                 QStringLiteral("ab\n\n[… 500 characters left out here …]\n\ncdef"));
    }

    // A conversation's log by its id alone, only as a plain file in its agent's folders.
    void conversationIsFoundByItsIdNotThroughLinks() {
        const Roots roots = Roots::forHome(tmp("home"));
        const QString path = writeClaudeLog("-w-app", "aaaa-1", "/w/app", "hello");
        const HeldLog held = findConversation("claude:aaaa-1", roots);
        QVERIFY(held.ok());
        QCOMPARE(held.logPath, path);
        QCOMPARE(conversationFolder(held), QStringLiteral("/w/app"));
        QCOMPARE(transcript::discussion(held.path()).size(), 1);
        writeFile(tmp("home/.codex/sessions/2026/12/28/rollout-2026-12-28T10-00-00-bbbb-2.jsonl"),
                  jsonl({QJsonObject{{"type", "session_meta"}, {"payload", QJsonObject{{"cwd", "/w/codex"}}}}}));
        QCOMPARE(conversationFolder(findConversation("codex:bbbb-2", roots)), QStringLiteral("/w/codex"));

        writeFile(tmp("secret.jsonl"), jsonl({QJsonObject{{"type", "user"}}}));
        QVERIFY(QFile::link(tmp("secret.jsonl"), tmp("home/.claude/projects/-w-app/cccc-3.jsonl")));
        QDir().mkpath(tmp("elsewhere"));
        writeFile(tmp("elsewhere/dddd-4.jsonl"), "{}\n");
        QVERIFY(QFile::link(tmp("elsewhere"), tmp("home/.claude/projects/-w-link")));
        for (const char* id : {"claude:cccc-3", "claude:dddd-4", "claude:../../../secret", "claude:/etc/passwd",
                               "claude:", "codex:aaaa-1", "aaaa-1", ""})
            QVERIFY2(!findConversation(id, roots).ok(), id);
    }

    void emptyAndUnreadableFilesYieldNoTurns() {
        QVERIFY(transcript::turns(writeLog("", "empty.jsonl")).isEmpty());
        QVERIFY(transcript::turns(tmp("does-not-exist.jsonl")).isEmpty());
    }

    // MARK: - The cache

    void cacheEntryLoadsWithoutNewerFields() {
        // A cache written before isRootThread existed.
        QVERIFY(writeFile(cachePath(), R"({"entries":[{"path":"/tmp/S1.jsonl","mtimeNs":"0","record":{
            "agent":"codex","sessionID":"S1","resumeID":"S1","title":"old",
            "resumeCommand":"codex resume S1","logPath":"/tmp/S1.jsonl"}},
            {"path":"/tmp/bad.jsonl","record":{"agent":"nope"}}]})"));
        const QList<cache::Entry> entries = cache::load(cachePath());
        QCOMPARE(entries.size(), 1);  // the bad entry alone is dropped
        QVERIFY(entries.first().record.isRootThread);
        QCOMPARE(entries.first().record.title, QStringLiteral("old"));
        QVERIFY(!entries.first().record.timestamp.isValid());
    }

    void sessionRecallShowsTheAgentsTitleElseTheFirstPrompt() {
        writeClaudeLog("p", "plain", "/r", "Fix the alpha bug", "2026-07-02T10:00:00.000Z");
        const QString titled = writeClaudeLog("p", "titled", "/r", "continue", "2026-07-01T10:00:00.000Z");
        QFile f(titled);
        QVERIFY(f.open(QIODevice::Append));
        f.write(jsonl({QJsonObject{{"type", "ai-title"}, {"aiTitle", "Fix the login redirect"}}}));
        f.close();
        SessionRecallModel model(tmp("home"));
        model.reload();
        QTRY_COMPARE(model.rows().size(), 2);
        QCOMPARE(model.rows().at(0).toMap()["title"].toString(), QStringLiteral("Fix the alpha bug"));
        QCOMPARE(model.rows().at(1).toMap()["title"].toString(), QStringLiteral("Fix the login redirect"));
    }

    // Caches written by earlier versions hold titles a local model made.
    void cachedGeneratedTitlesAreIgnored() {
        writeClaudeLog("p", "s", "/r", "Fix the beta bug");
        const SessionIndex index(tmp("home"));
        QCOMPARE(index.scan().size(), 1);

        QFile c(index.cachePath());
        QVERIFY(c.open(QIODevice::ReadOnly));
        QJsonObject root = QJsonDocument::fromJson(c.readAll()).object();
        c.close();
        QJsonObject entry = root["entries"].toArray().first().toObject();
        QJsonObject record = entry["record"].toObject();
        entry["generatedTitle"] = "Old Model Title";
        record["generatedTitle"] = "Old Model Title";
        record["cwd"] = "/kept/from/the/cache";  // shows the entry was reused, not re-parsed
        entry["record"] = record;
        root["entries"] = QJsonArray{entry};
        QVERIFY(writeFile(index.cachePath(), QJsonDocument(root).toJson()));

        const Record r = index.scan().value(0);
        QCOMPARE(r.displayTitle(), QStringLiteral("Fix the beta bug"));
        QCOMPARE(r.cwd, QStringLiteral("/kept/from/the/cache"));
        QCOMPARE(r.lastPrompt, QStringLiteral("Fix the beta bug"));
        QVERIFY(r.lastActivity.isValid());
        QVERIFY(!r.toVariantMap().contains("generatedTitle"));

        SessionRecallModel model(tmp("home"));
        model.reload();
        QTRY_COMPARE(model.rows().size(), 1);
        QCOMPARE(model.rows().first().toMap()["title"].toString(), QStringLiteral("Fix the beta bug"));
        // And the rewritten file no longer carries them.
        QVERIFY(c.open(QIODevice::ReadOnly));
        QVERIFY(!c.readAll().contains("Old Model Title"));
    }

    // MARK: - Launch ledger

    QString ledgerPath() const { return tmp("ledger/session-launch-ledger.jsonl"); }
    static QString noBranch(const QString&) { return {}; }

    void recordSyncWritesOneEntryForClaudeArgv() {
        const QDateTime now = epoch(1'700'000'000);
        const auto e = ledger::recordSync({"claude", "--resume", "abc"}, "/Users/travis/Repos/x", ledgerPath(), now, noBranch);
        QVERIFY(e);
        QCOMPARE(e->agent, QStringLiteral("claude"));
        QCOMPARE(e->cwd, QStringLiteral("/Users/travis/Repos/x"));
        QVERIFY(e->branch.isEmpty());
        QCOMPARE(e->timestamp, now);
        const auto entries = ledger::entries(ledgerPath());
        QCOMPARE(entries.size(), 1);
        QCOMPARE(entries.first(), *e);
    }

    void recordSyncResolvesAgentBasenameFromAbsolutePath() {
        const auto e = ledger::recordSync({"/usr/local/bin/codex", "resume", "id"}, "/tmp", ledgerPath(),
                                          QDateTime::currentDateTimeUtc(), [](const QString&) { return QString("main"); });
        QVERIFY(e);
        QCOMPARE(e->agent, QStringLiteral("codex"));
        QCOMPARE(e->branch, QStringLiteral("main"));
        QCOMPARE(ledger::entries(ledgerPath()).value(0).branch, QStringLiteral("main"));
    }

    void recordSyncIgnoresNonAgentAndEmptyCommands() {
        QVERIFY(!ledger::recordSync({"htop"}, "/tmp", ledgerPath(), QDateTime::currentDateTimeUtc(), noBranch));
        QVERIFY(!ledger::recordSync({}, "/tmp", ledgerPath(), QDateTime::currentDateTimeUtc(), noBranch));
        QVERIFY(ledger::entries(ledgerPath()).isEmpty());
        QVERIFY(!QFile::exists(ledgerPath()));
    }

    void multipleRecordsAppend() {
        for (int i = 0; i < 3; ++i)
            ledger::recordSync({"claude"}, QStringLiteral("/repo/%1").arg(i), ledgerPath(), epoch(i), noBranch);
        QStringList cwds;
        for (const auto& e : ledger::entries(ledgerPath())) cwds << e.cwd;
        QCOMPARE(cwds, QStringList({"/repo/0", "/repo/1", "/repo/2"}));
    }

    void asyncRecordLandsInOrder() {
        ledger::record({"claude"}, "/first", ledgerPath());
        ledger::record({"ls"}, "/ignored", ledgerPath());
        ledger::record({"codex"}, "/second", ledgerPath());
        ledger::waitForPendingWrites();
        QStringList cwds;
        for (const auto& e : ledger::entries(ledgerPath())) cwds << e.cwd;
        QCOMPARE(cwds, QStringList({"/first", "/second"}));
    }

    void entriesSkipMalformedLines() {
        ledger::recordSync({"claude"}, "/a", ledgerPath(), epoch(1), noBranch);
        QFile f(ledgerPath());
        QVERIFY(f.open(QIODevice::Append));
        f.write("not json\n\n");
        f.close();
        ledger::recordSync({"codex"}, "/b", ledgerPath(), epoch(2), noBranch);
        const auto entries = ledger::entries(ledgerPath());
        QCOMPARE(entries.size(), 2);
        QCOMPARE(entries[0].cwd, QStringLiteral("/a"));
        QCOMPARE(entries[1].cwd, QStringLiteral("/b"));
    }

    void entriesForMissingFileIsEmpty() { QVERIFY(ledger::entries(ledgerPath()).isEmpty()); }

    void entriesTrimWhenOverMax() {
        const int total = ledger::kMaxEntries + 5;
        QByteArray data;
        for (int i = 0; i < total; ++i)
            data += QStringLiteral("{\"agent\":\"claude\",\"cwd\":\"/repo/%1\",\"timestamp\":\"%2\"}\n")
                        .arg(i)
                        .arg(epoch(i).toString(Qt::ISODate))
                        .toUtf8();
        QVERIFY(writeFile(ledgerPath(), data));
        const auto entries = ledger::entries(ledgerPath());
        QCOMPARE(entries.size(), ledger::kTrimTo);
        QCOMPARE(entries.first().cwd, QStringLiteral("/repo/%1").arg(total - ledger::kTrimTo));
        QCOMPARE(entries.last().cwd, QStringLiteral("/repo/%1").arg(total - 1));
        QCOMPARE(ledger::entries(ledgerPath()).size(), ledger::kTrimTo);
    }

    Record noCwd(Agent agent, const QDateTime& ts, const QString& id = "r1") {
        Record r = makeRecord(agent, {}, "t", ts, id);
        r.resumeCommand = scanner::buildResumeCommand(agent, id, {});
        return r;
    }

    void backfillFillsNilCwdFromSingleInWindowEntry() {
        const QDateTime ts = epoch(1000);
        const auto out = ledger::backfillCwds({noCwd(Agent::Claude, ts, "abc")},
                                              {{"claude", "/Users/travis/Repos/proj", "main", ts.addSecs(30)}});
        QCOMPARE(out.size(), 1);
        QCOMPARE(out[0].cwd, QStringLiteral("/Users/travis/Repos/proj"));
        QCOMPARE(out[0].repo, QStringLiteral("proj"));
        QCOMPARE(out[0].resumeCommand, QStringLiteral("cd /Users/travis/Repos/proj && claude --resume abc"));
    }

    void backfillLeavesNilWhenTwoCandidatesInWindow() {
        const QDateTime ts = epoch(1000);
        const auto out = ledger::backfillCwds({noCwd(Agent::Claude, ts)},
                                              {{"claude", "/a", {}, ts.addSecs(10)}, {"claude", "/b", {}, ts.addSecs(-10)}});
        QVERIFY(out[0].cwd.isEmpty());
    }

    void backfillLeavesNilWhenMatchOutOfWindow() {
        const QDateTime ts = epoch(1000);
        QVERIFY(ledger::backfillCwds({noCwd(Agent::Claude, ts)}, {{"claude", "/a", {}, ts.addSecs(200)}})[0].cwd.isEmpty());
    }

    void backfillIgnoresDifferentAgent() {
        const QDateTime ts = epoch(1000);
        QVERIFY(ledger::backfillCwds({noCwd(Agent::Claude, ts)}, {{"codex", "/a", {}, ts.addSecs(5)}})[0].cwd.isEmpty());
    }

    void backfillLeavesRecordsWithKnownCwdUntouched() {
        const QDateTime ts = epoch(1000);
        Record r = makeRecord(Agent::Claude, "/existing", "t", ts, "r1");
        r.resumeCommand = "cmd";
        const auto out = ledger::backfillCwds({r}, {{"claude", "/other", {}, ts.addSecs(5)}});
        QCOMPARE(out[0].cwd, QStringLiteral("/existing"));
        QCOMPARE(out[0].resumeCommand, QStringLiteral("cmd"));
    }

    void backfillLeavesNilWhenRecordHasNoTimestamp() {
        QVERIFY(ledger::backfillCwds({noCwd(Agent::Claude, {})}, {{"claude", "/a", {}, epoch(1000)}})[0].cwd.isEmpty());
    }

    void backfillWithEmptyLedgerIsIdentity() {
        QVERIFY(ledger::backfillCwds({noCwd(Agent::Claude, epoch(1))}, {})[0].cwd.isEmpty());
    }

    // MARK: - SessionIndex facade

    void indexScanOfFixturesIsNewestFirst() {
        // A copy, so the cache written under the injected home stays out of the fixtures.
        const QString home = tmp("fixture-home");
        QVERIFY(QProcess::execute("cp", {"-a", fixtures() + "/home", home}) == 0);
        const SessionIndex index(home);
        QCOMPARE(index.cachePath(), home + "/.cache/cortland/session-recall-cache.json");
        const QList<Record> records = index.scan();
        QCOMPARE(records.size(), 6);
        for (qsizetype i = 1; i < records.size(); ++i) QVERIFY(records[i - 1].timestamp >= records[i].timestamp);
        QCOMPARE(records.first().resumeId, QStringLiteral("019f8000-0000-7000-8000-0000000000f3"));
        QVERIFY(QFile::exists(index.cachePath()));
        QCOMPARE(index.scan(), records);  // the cached pass agrees
    }

    void indexScanBackfillsFromTheLedgerAndDedupes() {
        const QString home = tmp("home");
        // A Claude log with no cwd, and a Codex root plus its subagent.
        writeFile(home + "/.claude/projects/p/nocwd.jsonl",
                  "{\"type\":\"user\",\"timestamp\":\"2026-07-01T10:00:00Z\",\"message\":{\"role\":\"user\","
                  "\"content\":\"hello\"}}\n");
        writeFile(home + "/.codex/sessions/rollout-1-root.jsonl",
                  "{\"type\":\"session_meta\",\"payload\":{\"id\":\"S\",\"session_id\":\"S\",\"cwd\":\"/r\","
                  "\"timestamp\":\"2026-07-02T10:00:00Z\"}}\n");
        writeFile(home + "/.codex/sessions/rollout-2-child.jsonl",
                  "{\"type\":\"session_meta\",\"payload\":{\"id\":\"C\",\"session_id\":\"S\",\"cwd\":\"/r\","
                  "\"thread_source\":\"subagent\",\"timestamp\":\"2026-07-02T10:05:00Z\"}}\n");
        const SessionIndex index(home);
        ledger::recordSync({"claude"}, "/launched/here", index.ledgerPath(),
                           QDateTime::fromString("2026-07-01T10:01:00Z", Qt::ISODate), noBranch);
        const QList<Record> records = index.scan();
        QCOMPARE(resumeIds(records), QStringList({"S", "nocwd"}));
        QCOMPARE(records[1].cwd, QStringLiteral("/launched/here"));
        QCOMPARE(SessionIndex::resumeCommand(records[1]).workingDirectory, QStringLiteral("/launched/here"));
    }

    void shallowFilterRanksTitleHitsAbovePathHits() {
        const QList<Record> all{
            makeRecord(Agent::Claude, "/r/cortland-mac", "unrelated newest", epoch(3000), "path1"),
            makeRecord(Agent::Claude, "/r/other", "fix the mac build", epoch(1000), "title1"),
            makeRecord(Agent::Codex, "/r/other", "nothing", epoch(2000), "none"),
        };
        auto ids = [](const SessionIndex::Filtered& f) {
            QStringList l;
            for (const auto& row : f.rows) l << row.record.resumeId;
            return l;
        };
        const auto f = SessionIndex::filter(all, "MAC", false);
        QCOMPARE(ids(f), QStringList({"title1", "path1"}));
        QCOMPARE(f.total, 2);
        QCOMPARE(f.footer, QString());

        const auto limited = SessionIndex::filter(all, {}, false, nullptr, std::nullopt, 2);
        QCOMPARE(ids(limited), QStringList({"path1", "none"}));
        QCOMPARE(limited.footer, QStringLiteral("2 of 3 · keep typing to narrow"));

        QCOMPARE(SessionIndex::filter(all, "zzz", false).footer, QStringLiteral("no matches"));
        QCOMPARE(ids(SessionIndex::filter(all, {}, false, nullptr, Agent::Codex)), QStringList{"none"});
    }

    void deepFilterNeedsAnIndexThenSearchesBodies() {
        Record a = recordAt(writeLog(userLine("we ran the HEDGEHOG migration"), "a.jsonl"));
        a.resumeId = "a";
        a.timestamp = epoch(2000);
        Record b = recordAt(writeLog(userLine("nothing here"), "b.jsonl"));
        b.resumeId = "b";
        const QList<Record> all{a, b};

        const auto loading = SessionIndex::filter(all, "hedgehog", true);
        QVERIFY(loading.needsDeepIndex);
        QCOMPARE(loading.footer, QStringLiteral("loading deep search…"));

        const deep::Index index = SessionIndex::buildDeepIndex(all);
        const auto hit = SessionIndex::filter(all, "hedgehog migration", true, &index);
        QVERIFY(!hit.needsDeepIndex);
        QCOMPARE(hit.rows.size(), 1);
        QCOMPARE(hit.rows.first().record.resumeId, QStringLiteral("a"));
        QVERIFY(hit.rows.first().snippet.contains("hedgehog migration"));
        QCOMPARE(hit.footer, QString());

        const auto capped = SessionIndex::filter({a, a, a}, "hedgehog", true, &index, std::nullopt, 2);
        QCOMPARE(capped.rows.size(), 2);
        QCOMPARE(capped.footer, QStringLiteral("2 of 3 · keep typing to narrow"));

        QCOMPARE(SessionIndex::filter(all, {}, true, &index).rows.size(), 2);
    }

    // MARK: - Live session titles

    void agentLogsMustSitUnderAnAgentRoot() {
        const QString claude = writeClaudeLog("p", "s", "/r", "hi");
        QVERIFY(isAgentLog(claude, roots()));
        // Not written yet, but its directory is: SessionStart.
        QVERIFY(isAgentLog(tmp("home/.claude/projects/p/new.jsonl"), roots()));
        QVERIFY(isAgentLog(writeCodexLog("c", "/r", "hi"), roots()));
        const QString pi = writePiLog("x_y.jsonl", jsonl(piSession()));
        QVERIFY(isAgentLog(pi, roots()));
        QCOMPARE(agentForLog(pi, roots()), std::optional<Agent>(Agent::Pi));
        QCOMPARE(agentForLog(claude, roots()), std::optional<Agent>(Agent::Claude));
        QVERIFY(!isAgentLog(writeLog("{}\n", "elsewhere.jsonl"), roots()));
        QVERIFY(!isAgentLog(tmp("home/.claude/projects/p/../../../elsewhere.jsonl"), roots()));
        QVERIFY(!isAgentLog(tmp("home/.claude/projects/p/s.txt"), roots()));
        QVERIFY(!isAgentLog("relative/s.jsonl", roots()));
        // A symlink inside a root that points outside it.
        QVERIFY(QFile::link(tmp("elsewhere.jsonl"), tmp("home/.claude/projects/p/link.jsonl")));
        QVERIFY(!isAgentLog(tmp("home/.claude/projects/p/link.jsonl"), roots()));
    }

    void liveTitlesAreTheAgentsOwnCutShortAndKept() {
        const QString path = tmp("home/.claude/projects/p/s.jsonl");
        const QString longTitle = QString("word ").repeated(30);
        writeFile(path, jsonl({QJsonObject{{"type", "user"},
                                           {"message", QJsonObject{{"role", "user"}, {"content", "fix it"}}}},
                               QJsonObject{{"type", "ai-title"}, {"aiTitle", longTitle}}}));
        LiveTitleQueue queue;
        QSignalSpy spy(&queue, &LiveTitleQueue::titled);
        queue.request(path, Agent::Claude);
        queue.request(path, Agent::Claude);  // in flight: not queued twice
        QVERIFY(spy.wait(5000));
        QVERIFY(queue.waitForDone(5000));
        QCoreApplication::processEvents();
        QCOMPARE(spy.size(), 1);
        const QString title = spy.first().at(1).toString();
        QVERIFY(title.size() <= LiveTitleQueue::kMaxTitleChars);
        QVERIFY(longTitle.startsWith(title));
        QCOMPARE(queue.title(path), title);
        // Later turns get the kept title back.
        queue.request(path, Agent::Claude);
        QVERIFY(spy.wait(5000));
        QCOMPARE(spy.at(1).at(1).toString(), title);
    }

    void liveTitlesAskAgainUntilTheAgentWritesOne() {
        const QString path = tmp("home/.claude/projects/p/s.jsonl");
        writeFile(path, "");
        LiveTitleQueue queue;
        QSignalSpy spy(&queue, &LiveTitleQueue::titled);
        auto turn = [&] {
            queue.request(path, Agent::Claude);
            QVERIFY(queue.waitForDone(5000));
            QCoreApplication::processEvents();
        };
        turn();  // an empty log
        const QByteArray prompt = jsonl({QJsonObject{{"type", "user"},
                                                     {"message", QJsonObject{{"role", "user"}, {"content", "fix it"}}}}});
        writeFile(path, prompt);
        turn();  // a prompt, no title
        QCOMPARE(spy.size(), 0);
        QVERIFY(queue.title(path).isEmpty());
        writeFile(path, prompt + jsonl({QJsonObject{{"type", "ai-title"}, {"aiTitle", "Fix the retry"}}}));
        turn();
        QCOMPARE(spy.size(), 1);
        QCOMPARE(queue.title(path), QStringLiteral("Fix the retry"));
    }

    void toVariantMapCarriesTheRowFields() {
        const Record r = makeRecord(Agent::Codex, "/r/repo", "prompt", epoch(10), "id");
        const QVariantMap m = r.toVariantMap();
        QCOMPARE(m["agent"].toString(), QStringLiteral("codex"));
        QCOMPARE(m["repo"].toString(), QStringLiteral("repo"));
        QCOMPARE(m["displayTitle"].toString(), QStringLiteral("prompt"));
        QCOMPARE(m["resumeArgv"].toStringList(), QStringList({"codex", "resume", "id"}));
        QCOMPARE(m["timestamp"].toDateTime(), epoch(10));
        QVERIFY(!makeRecord(Agent::Codex, "/r", "p", {}, "x").toVariantMap().contains("timestamp"));
    }
};

QTEST_GUILESS_MAIN(SessionRecallTests)
#include "sessionrecall_tests.moc"
