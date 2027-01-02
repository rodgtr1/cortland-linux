// Tests for tools/telemetrycore, ported from the Mac app's
// TranscriptUsageTests, CodexTranscriptParserTests, PiTranscriptParserTests
// and TranscriptStreamingTests, plus the wire-format and cost-rule cases that
// protocol.md §3.24 pins down.

#include "grokturn.h"
#include "telemetrycore.h"

#include <QFile>
#include <QJsonDocument>
#include <QElapsedTimer>
#include <QTemporaryDir>
#include <QtTest>
#include <thread>

using namespace telemetry;

namespace {

// Compares doubles to the tolerance the Swift tests use.
bool near(std::optional<double> actual, double expected, double accuracy = 1e-9) {
    return actual && std::fabs(*actual - expected) <= accuracy;
}

// A representative slice of a Claude Code transcript: noise lines, a typed
// prompt, two billed responses (one with the nested cache split and one with
// only the old flat field), a tool-result user turn, and a malformed line.
const QByteArray kClaudeFixture = R"({"type":"system","subtype":"init"}
{"type":"user","message":{"role":"user","content":"hello, fix the bug"}}
{"type":"assistant","message":{"role":"assistant","model":"claude-opus-4-8","usage":{"input_tokens":1000,"output_tokens":500,"cache_read_input_tokens":2000,"cache_creation":{"ephemeral_5m_input_tokens":400,"ephemeral_1h_input_tokens":100}}}}
{"type":"user","message":{"role":"user","content":[{"type":"tool_result","tool_use_id":"x","content":"ok"}]}}
{"type":"assistant","message":{"role":"assistant","model":"claude-opus-4-8","usage":{"input_tokens":200,"output_tokens":100,"cache_creation_input_tokens":300}}}
{"type":"attachment","foo":1}
this is not json at all
{"type":"mode"})";

// A Codex rollout slice with cumulative token counts.
const QByteArray kCodexFixture = R"({"type":"session_meta","payload":{"model_provider":"openai","cwd":"/repo"}}
{"type":"turn_context","payload":{"model":"gpt-5.5","cwd":"/repo"}}
{"type":"event_msg","payload":{"type":"user_message","message":"hi"}}
{"type":"event_msg","payload":{"type":"token_count","info":{"total_token_usage":{"input_tokens":1000,"cached_input_tokens":600,"output_tokens":100,"reasoning_output_tokens":0,"total_tokens":1100}}}}
{"type":"event_msg","payload":{"type":"user_message","message":"more"}}
{"type":"event_msg","payload":{"type":"token_count","info":{"total_token_usage":{"input_tokens":5000,"cached_input_tokens":4000,"output_tokens":500,"reasoning_output_tokens":120,"total_tokens":5500}}}}
{"type":"event_msg","payload":{"type":"agent_message","message":"done"}}
this is not json
{"type":"event_msg","payload":{"type":"task_complete"}})";

// A Pi session slice with per-turn usage and Pi's own cost.
// An agy transcript_full.jsonl slice, shaped like a real run: a typed prompt,
// a model call that runs a tool, the tool step, the closing model call, the
// closing call written a second time, an injected (non-typed) input, and a
// second turn on another model.
const QByteArray kAgyFixture = R"({"step_index":0,"source":"USER_EXPLICIT","type":"USER_INPUT","status":"DONE","content":"<USER_REQUEST>run it</USER_REQUEST>"}
{"step_index":1,"source":"MODEL","type":"PLANNER_RESPONSE","status":"DONE","model":"gemini-4-hydrogen-low","input_tokens":11453,"cache_read_tokens":0,"output_tokens":72,"tool_calls":[{"name":"run_command","args":{"CommandLine":"echo hi"}}]}
{"step_index":2,"source":"MODEL","type":"GENERIC","status":"DONE","content":"hi"}
{"step_index":3,"source":"MODEL","type":"PLANNER_RESPONSE","status":"DONE","model":"gemini-4-hydrogen-low","input_tokens":2215,"cache_read_tokens":9404,"output_tokens":13,"content":"ok"}
{"step_index":3,"source":"MODEL","type":"PLANNER_RESPONSE","status":"DONE","model":"gemini-4-hydrogen-low","input_tokens":2215,"cache_read_tokens":9404,"output_tokens":13,"content":"ok"}
{"step_index":4,"source":"SYSTEM","type":"USER_INPUT","status":"DONE","content":"injected"}
{"step_index":5,"source":"USER_EXPLICIT","type":"USER_INPUT","status":"DONE","content":"again"}
{"step_index":6,"source":"MODEL","type":"PLANNER_RESPONSE","status":"DONE","model":"gemini-4-neon","input_tokens":300,"cache_read_tokens":11000,"output_tokens":40,"content":"done"})";

const QByteArray kPiFixture = R"({"type":"session","session":{"model":"gpt-5.5"}}
{"type":"model_change","provider":"openai-codex","modelId":"gpt-5.5"}
{"type":"message","message":{"role":"user","content":"hi"}}
{"type":"message","message":{"role":"assistant","model":"gpt-5.5","usage":{"input":1500,"output":60,"cacheRead":0,"cacheWrite":0,"totalTokens":1560,"cost":{"total":0.01}}}}
{"type":"message","message":{"role":"toolResult","content":[{"type":"tool_result"}]}}
{"type":"message","message":{"role":"assistant","model":"gpt-5.5","usage":{"input":300,"output":120,"cacheRead":6656,"cacheWrite":40,"totalTokens":7116,"cost":{"total":0.008}}}}
not json)";

// The streaming tests' fixtures. None ends in a newline, so each also checks
// that the last record is still read.
const QByteArray kStreamClaude = R"({"type":"mode","mode":"default"}
{"type":"user","message":{"content":"hello"}}
{"type":"assistant","message":{"model":"claude-opus-4-8","usage":{"input_tokens":100,"output_tokens":40,"cache_read_input_tokens":10,"cache_creation":{"ephemeral_5m_input_tokens":5,"ephemeral_1h_input_tokens":2}}}}
{"type":"assistant","message":{"model":"claude-opus-4-8","usage":{"input_tokens":200,"output_tokens":80,"cache_read_input_tokens":20,"cache_creation":{"ephemeral_5m_input_tokens":6,"ephemeral_1h_input_tokens":0}}}})";

const QByteArray kStreamPi = R"({"type":"message","message":{"role":"user","content":"hi"}}
{"type":"message","message":{"role":"assistant","model":"pi-1","usage":{"input":100,"output":40,"cacheRead":10,"cacheWrite":5,"cost":{"total":0.02}}}}
{"type":"message","message":{"role":"assistant","model":"pi-1","usage":{"input":200,"output":80,"cacheRead":20,"cacheWrite":6,"cost":{"total":0.03}}}})";

const QByteArray kStreamCodex = R"({"type":"turn_context","payload":{"model":"gpt-5.5"}}
{"type":"event_msg","payload":{"type":"user_message","message":"hi"}}
{"type":"event_msg","payload":{"type":"token_count","info":{"total_token_usage":{"input_tokens":5000,"cached_input_tokens":4000,"output_tokens":500},"last_token_usage":{"input_tokens":900}}}})";

// Lines of a Grok updates.jsonl, as Grok 1.0.116 writes them.
QByteArray grokPrompt(int index, const char* text = "hi") {
    return "{\"method\":\"session/update\",\"params\":{\"sessionId\":\"s\",\"update\":{\"sessionUpdate\":\"user_message_chunk\","
           "\"content\":{\"type\":\"text\",\"text\":\"" + QByteArray(text) + "\"},\"_meta\":{\"modelId\":\"grok-4.7\",\"promptIndex\":" +
           QByteArray::number(index) + "}}}}\n";
}
QByteArray grokAnswer(int contextTokens) {
    return "{\"method\":\"session/update\",\"params\":{\"sessionId\":\"s\",\"update\":{\"sessionUpdate\":\"agent_message_chunk\","
           "\"content\":{\"type\":\"text\",\"text\":\"ok\"}},\"_meta\":{\"totalTokens\":" + QByteArray::number(contextTokens) + "}}}\n";
}
QByteArray grokTurn(const char* prompt, int input, int cached, int output, int calls, qint64 ticks) {
    return "{\"method\":\"_x.ai/session/update\",\"params\":{\"sessionId\":\"s\",\"update\":{\"sessionUpdate\":\"turn_completed\","
           "\"prompt_id\":\"" + QByteArray(prompt) + "\",\"stop_reason\":\"end_turn\",\"usage\":{\"inputTokens\":" + QByteArray::number(input) +
           ",\"outputTokens\":" + QByteArray::number(output) + ",\"totalTokens\":" + QByteArray::number(input + output) +
           ",\"cachedReadTokens\":" + QByteArray::number(cached) + ",\"cacheCreationTokens\":0,\"reasoningTokens\":1,\"modelCalls\":" +
           QByteArray::number(calls) + ",\"costUsdTicks\":" + QByteArray::number(ticks) +
           ",\"modelUsage\":{\"grok-4.7-build\":{}},\"numTurns\":" + QByteArray::number(calls) + "}}}}\n";
}
QByteArray grokSignalsJson(int used) {
    return "{\"contextTokensUsed\":" + QByteArray::number(used) + ",\"contextWindowTokens\":256000,\"primaryModelId\":\"grok-4.7\"}";
}

TranscriptUsage usageWith(std::optional<QString> model, qint64 contextTokens,
                          std::optional<qint64> reportedWindow = std::nullopt) {
    TranscriptUsage u;
    u.model = std::move(model);
    u.contextTokens = contextTokens;
    u.reportedContextWindow = reportedWindow;
    return u;
}

struct LineRecord {
    QByteArray text;
    qint64 consumed;
    bool truncated;
};

} // namespace

class TelemetryTests : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    int m_files = 0;

    QString writeTemp(const QByteArray& contents) {
        const QString path = m_dir.filePath(QStringLiteral("transcript-%1.jsonl").arg(++m_files));
        QFile f(path);
        if (!f.open(QIODevice::WriteOnly)) qFatal("cannot write %s", qPrintable(path));
        f.write(contents);
        return path;
    }

    // A Grok session's folder, with what's in it; the transcript's path.
    QString grokSession(const QByteArray& lines, const QByteArray& signalsJson) {
        const QString dir = m_dir.filePath(QStringLiteral("grok-%1").arg(++m_files));
        QDir().mkpath(dir);
        put(dir + "/updates.jsonl", lines);
        if (!signalsJson.isEmpty()) put(dir + "/signals.json", signalsJson);
        return dir + "/updates.jsonl";
    }
    static void put(const QString& path, const QByteArray& data, QIODevice::OpenMode mode = QIODevice::WriteOnly) {
        QFile f(path);
        if (!f.open(mode)) qFatal("cannot write %s", qPrintable(path));
        f.write(data);
    }

private slots:
    void initTestCase() { QVERIFY(m_dir.isValid()); }

    // ---- Claude ---------------------------------------------------------------

    void claudeAggregatesUsageAndSkipsNoise() {
        const TranscriptUsage u = aggregate(Agent::Claude, kClaudeFixture);
        QCOMPARE(u.model, std::optional<QString>("claude-opus-4-8"));
        QCOMPARE(u.inputTokens, 1200);
        QCOMPARE(u.outputTokens, 600);
        QCOMPARE(u.cacheReadTokens, 2000);
        QCOMPARE(u.cacheCreation5mTokens, 700); // 400 nested + 300 flat
        QCOMPARE(u.cacheCreation1hTokens, 100);
        QCOMPARE(u.cacheCreationTokens(), 800);
        QCOMPARE(u.assistantResponses, 2);
        QCOMPARE(u.userPrompts, 1); // the tool-result line doesn't count
        QCOMPARE(u.totalInputTokens(), 1200 + 800 + 2000);
        // The last turn's footprint, not the session sum: 200 + 0 + 300.
        QCOMPARE(u.contextTokens, 500);
        QVERIFY(!u.reportedCostUSD);
        QVERIFY(!u.reportedContextWindow);
    }

    void claudeDuplicateMessageIdLinesBillOnce() {
        const QByteArray jsonl = R"({"type":"assistant","message":{"id":"msg_a","role":"assistant","model":"claude-opus-4-8","usage":{"input_tokens":100,"output_tokens":50,"cache_read_input_tokens":1000}}}
{"type":"assistant","message":{"id":"msg_a","role":"assistant","model":"claude-opus-4-8","usage":{"input_tokens":100,"output_tokens":50,"cache_read_input_tokens":1000}}}
{"type":"assistant","message":{"id":"msg_a","role":"assistant","model":"claude-opus-4-8","usage":{"input_tokens":100,"output_tokens":50,"cache_read_input_tokens":1000}}}
{"type":"assistant","message":{"id":"msg_b","role":"assistant","model":"claude-opus-4-8","usage":{"input_tokens":200,"output_tokens":25,"cache_read_input_tokens":2000}}})";
        const TranscriptUsage u = aggregate(Agent::Claude, jsonl);
        QCOMPARE(u.assistantResponses, 2);
        QCOMPARE(u.inputTokens, 300);
        QCOMPARE(u.outputTokens, 75);
        QCOMPARE(u.cacheReadTokens, 3000);
        QCOMPARE(u.contextTokens, 2200);
    }

    void claudeLinesWithoutIdsEachBill() {
        const QByteArray jsonl = R"({"type":"assistant","message":{"role":"assistant","model":"claude-opus-4-8","usage":{"input_tokens":100,"output_tokens":10}}}
{"type":"assistant","message":{"role":"assistant","model":"claude-opus-4-8","usage":{"input_tokens":100,"output_tokens":10}}})";
        const TranscriptUsage u = aggregate(Agent::Claude, jsonl);
        QCOMPARE(u.assistantResponses, 2);
        QCOMPARE(u.inputTokens, 200);
    }

    void claudeHarnessInjectedUserLinesAreNotPrompts() {
        const QByteArray jsonl = R"({"type":"user","message":{"role":"user","content":"<task-notification> <task-id>abc</task-id> done"}}
{"type":"user","message":{"role":"user","content":"<command-name>/model</command-name>"}}
{"type":"user","message":{"role":"user","content":"Caveat: The messages below were generated by the user while running local commands."}}
{"type":"user","message":{"role":"user","content":"fix the flaky test in CI"}})";
        QCOMPARE(aggregate(Agent::Claude, jsonl).userPrompts, 1);
    }

    void claudeModelIsTheLatestAndFloatCountsRound() {
        // Float-encoded integers round rather than truncate, and the model
        // follows the most recent billed response.
        const QByteArray jsonl = R"({"type":"assistant","message":{"model":"claude-sonnet-4-6","usage":{"input_tokens":1.5e3,"output_tokens":9.6}}}
{"type":"assistant","message":{"model":"claude-opus-4-8","usage":{"input_tokens":12345.0,"output_tokens":"7"}}}
{"type":"assistant","message":{"usage":{"input_tokens":1}}})";
        const TranscriptUsage u = aggregate(Agent::Claude, jsonl);
        QCOMPARE(u.model, std::optional<QString>("claude-opus-4-8"));
        QCOMPARE(u.inputTokens, 1500 + 12345 + 1);
        QCOMPARE(u.outputTokens, 10); // a string count is ignored
        QCOMPARE(u.assistantResponses, 3);
        QCOMPARE(u.contextTokens, 1);
    }

    void emptyAndAllNoiseYieldZero() {
        for (Agent agent : {Agent::Claude, Agent::Codex, Agent::Pi, Agent::Agy}) {
            QCOMPARE(aggregate(agent, ""), TranscriptUsage());
            QCOMPARE(aggregate(agent, "{\"type\":\"mode\"}\nnonsense\n\n[1,2]\n"), TranscriptUsage());
        }
    }

    // ---- Codex ----------------------------------------------------------------

    void codexAggregatesCumulativeUsageAndModel() {
        const TranscriptUsage u = aggregate(Agent::Codex, kCodexFixture);
        QCOMPARE(u.model, std::optional<QString>("gpt-5.5"));
        QCOMPARE(u.inputTokens, 1000); // 5000 - 4000 cached
        QCOMPARE(u.cacheReadTokens, 4000);
        QCOMPARE(u.outputTokens, 500);
        QCOMPARE(u.cacheCreationTokens(), 0);
        QCOMPARE(u.assistantResponses, 2);
        QCOMPARE(u.userPrompts, 2);
        QCOMPARE(u.totalInputTokens(), 1000 + 4000);
        // No last_token_usage, so the cumulative input stands in.
        QCOMPARE(u.contextTokens, 5000);
    }

    void codexNoCostForUnconfiguredModel() {
        QVERIFY(!estimatedCostUSD(aggregate(Agent::Codex, kCodexFixture)));
    }

    void codexReadsModelContextWindow() {
        const QByteArray jsonl = R"({"type":"turn_context","payload":{"model":"gpt-5.5"}}
{"type":"event_msg","payload":{"type":"token_count","info":{"total_token_usage":{"input_tokens":1000,"output_tokens":10},"last_token_usage":{"input_tokens":1000},"model_context_window":258400}}}
{"type":"event_msg","payload":{"type":"token_count","info":{"total_token_usage":{"input_tokens":36340,"output_tokens":20},"last_token_usage":{"input_tokens":35340},"model_context_window":353400}}})";
        const TranscriptUsage u = aggregate(Agent::Codex, jsonl);
        QCOMPARE(u.reportedContextWindow, std::optional<qint64>(353'400));
        QCOMPARE(u.contextWindow(), 353'400);
        QCOMPARE(u.contextTokens, 35'340);
        QVERIFY(near(u.contextFraction(), 0.1));
    }

    void codexNoModelContextWindowLeavesItUnset() {
        QVERIFY(!aggregate(Agent::Codex, kCodexFixture).reportedContextWindow);
    }

    void codexTokenCountWithoutInfoStillCounts() {
        const QByteArray jsonl = R"({"type":"event_msg","payload":{"type":"token_count","info":null}})";
        const TranscriptUsage u = aggregate(Agent::Codex, jsonl);
        QCOMPARE(u.assistantResponses, 1);
        QCOMPARE(u.inputTokens, 0);
    }

    // ---- Agy (Antigravity) ----------------------------------------------------

    void agySumsPlannerResponsesOncePerStep() {
        const TranscriptUsage u = aggregate(Agent::Agy, kAgyFixture);
        QCOMPARE(u.model, std::optional<QString>("gemini-4-neon")); // the latest call's
        QCOMPARE(u.assistantResponses, 3);                          // step 3 counts once
        QCOMPARE(u.inputTokens, 11453 + 2215 + 300);
        QCOMPARE(u.cacheReadTokens, 9404 + 11000);
        QCOMPARE(u.outputTokens, 72 + 13 + 40);
        QCOMPARE(u.userPrompts, 2); // the SYSTEM-sourced input isn't typed
        QCOMPARE(u.contextTokens, 300 + 11000);
        QCOMPARE(u.cacheCreationTokens(), 0);
        QCOMPARE(u.contextWindow(), 1'000'000);
    }

    // A model call first written with partial usage and rewritten with the
    // final numbers counts the final ones, once.
    void agyRewrittenStepKeepsItsLatestUsage() {
        const QByteArray jsonl = R"({"step_index":1,"type":"PLANNER_RESPONSE","status":"RUNNING","model":"gemini-4-neon","input_tokens":100,"cache_read_tokens":0,"output_tokens":0}
{"step_index":1,"type":"PLANNER_RESPONSE","status":"DONE","model":"gemini-4-neon","input_tokens":120,"cache_read_tokens":500,"output_tokens":40})";
        const TranscriptUsage u = aggregate(Agent::Agy, jsonl);
        QCOMPARE(u.assistantResponses, 1);
        QCOMPARE(u.inputTokens, 120);
        QCOMPARE(u.cacheReadTokens, 500);
        QCOMPARE(u.outputTokens, 40);
        QCOMPARE(u.contextTokens, 620);
    }

    void agyGeminiHasNoRateSoNoInventedCost() {
        QVERIFY(!estimatedCostUSD(aggregate(Agent::Agy, kAgyFixture)));
    }

    // ---- Pi -------------------------------------------------------------------

    void piSumsPerTurnUsageAndCarriesReportedCost() {
        const TranscriptUsage u = aggregate(Agent::Pi, kPiFixture);
        QCOMPARE(u.model, std::optional<QString>("gpt-5.5"));
        QCOMPARE(u.inputTokens, 1800);
        QCOMPARE(u.outputTokens, 180);
        QCOMPARE(u.cacheReadTokens, 6656);
        QCOMPARE(u.cacheCreation5mTokens, 40);
        QCOMPARE(u.assistantResponses, 2);
        QCOMPARE(u.userPrompts, 1); // the toolResult role isn't a prompt
        QCOMPARE(u.contextTokens, 300 + 6656 + 40);
        QVERIFY(near(u.reportedCostUSD, 0.018));
    }

    void piReportedCostWinsOverRateCard() {
        QVERIFY(near(estimatedCostUSD(aggregate(Agent::Pi, kPiFixture)), 0.018));
    }

    void piWithoutCostLeavesReportedCostUnset() {
        const QByteArray jsonl =
            R"({"type":"message","message":{"role":"assistant","model":"claude-opus-4-8","usage":{"input":1000000}}})";
        const TranscriptUsage u = aggregate(Agent::Pi, jsonl);
        QVERIFY(!u.reportedCostUSD);
        QVERIFY(near(estimatedCostUSD(u), 5.0)); // falls back to the rate card
    }

    // ---- Streaming ------------------------------------------------------------

    void streamingMatchesInMemoryForEachParser() {
        QCOMPARE(aggregateFile(Agent::Claude, writeTemp(kStreamClaude)),
                 std::optional(aggregate(Agent::Claude, kStreamClaude)));
        QCOMPARE(aggregateFile(Agent::Pi, writeTemp(kStreamPi)), std::optional(aggregate(Agent::Pi, kStreamPi)));
        QCOMPARE(aggregateFile(Agent::Codex, writeTemp(kStreamCodex)),
                 std::optional(aggregate(Agent::Codex, kStreamCodex)));
        // And the values themselves, so a shared bug can't hide behind equality.
        const TranscriptUsage pi = aggregate(Agent::Pi, kStreamPi);
        QCOMPARE(pi.inputTokens, 300);
        QVERIFY(near(pi.reportedCostUSD, 0.05));
        QCOMPARE(aggregate(Agent::Codex, kStreamCodex).contextTokens, 900);
    }

    void noTrailingNewlineStillParsesLastRecord() {
        const auto usage = aggregateFile(Agent::Claude, writeTemp(kStreamClaude));
        QVERIFY(usage);
        QCOMPARE(usage->assistantResponses, 2);
        QCOMPARE(usage->contextTokens, 200 + 20 + 6);
    }

    void recordLargerThanChunkStraddlesBoundary() {
        const QByteArray jsonl = "{\"type\":\"user\",\"message\":{\"content\":\"" + QByteArray(200'000, 'x') +
                                 "\"}}\n"
                                 R"({"type":"assistant","message":{"model":"claude-opus-4-8","usage":{"input_tokens":100,"output_tokens":40}}})";
        const auto usage = aggregateFile(Agent::Claude, writeTemp(jsonl));
        QCOMPARE(usage, std::optional(aggregate(Agent::Claude, jsonl)));
        QCOMPARE(usage->userPrompts, 1);
        QCOMPARE(usage->assistantResponses, 1);
        QCOMPARE(usage->inputTokens, 100);
    }

    void crlfLinesParse() {
        QByteArray crlf = kStreamClaude;
        crlf.replace("\n", "\r\n");
        QCOMPARE(aggregateFile(Agent::Claude, writeTemp(crlf)), std::optional(aggregate(Agent::Claude, kStreamClaude)));
    }

    void missingFileReturnsUnset() {
        for (Agent agent : {Agent::Claude, Agent::Codex, Agent::Pi, Agent::Agy})
            QVERIFY(!aggregateFile(agent, QStringLiteral("/no/such/transcript.jsonl")));
    }

    void lineCeilingTruncatesInsteadOfBuffering() {
        const QString path = writeTemp("short line\n" + QByteArray(300'000, 'x') + "\nlast\n");
        QList<LineRecord> lines;
        const bool opened = forEachLine(
            path,
            [&](QByteArrayView line, qint64 consumed, bool truncated) {
                lines.append({line.toByteArray(), consumed, truncated});
                return true;
            },
            1'000);
        QVERIFY(opened);
        QCOMPARE(lines.size(), 3);
        QCOMPARE(lines[0].text, QByteArray("short line"));
        QVERIFY(!lines[0].truncated);
        QCOMPARE(lines[0].consumed, 11);
        QVERIFY(lines[1].truncated);
        QCOMPARE(lines[1].text.size(), 1'000);
        QCOMPARE(lines[1].consumed, 300'001);
        QCOMPARE(lines[2].text, QByteArray("last"));
        QVERIFY(!lines[2].truncated);
    }

    void lineCeilingAppliesToAFileWithNoNewline() {
        const QString path = writeTemp(QByteArray(250'000, 'y'));
        QList<LineRecord> lines;
        forEachLine(
            path,
            [&](QByteArrayView line, qint64 consumed, bool truncated) {
                lines.append({line.toByteArray(), consumed, truncated});
                return true;
            },
            4'096);
        QCOMPARE(lines.size(), 1);
        QCOMPARE(lines[0].text.size(), 4'096);
        QCOMPARE(lines[0].consumed, 250'000);
        QVERIFY(lines[0].truncated);
    }

    void unboundedReaderDeliversEveryLineWhole() {
        const QString path = writeTemp("one\n" + QByteArray(200'000, 'z') + "\nthree");
        QList<QByteArray> lines;
        forEachLine(path, [&](QByteArrayView line, qint64, bool) {
            lines.append(line.toByteArray());
            return true;
        });
        QCOMPARE(lines.size(), 3);
        QCOMPARE(lines[0], QByteArray("one"));
        QCOMPARE(lines[1].size(), 200'000);
        QCOMPARE(lines[2], QByteArray("three"));
    }

    void earlyStopEndsReading() {
        const QString path = writeTemp("a\nb\nc\nd\n");
        QList<QByteArray> seen;
        forEachLine(path, [&](QByteArrayView line, qint64, bool) {
            seen.append(line.toByteArray());
            return seen.size() < 2;
        });
        QCOMPARE(seen, (QList<QByteArray>{"a", "b"}));
    }

    void incrementalAggregatorMatchesBatch() {
        // The app can feed a growing transcript line by line and read the
        // result at any point.
        TranscriptAggregator aggregator(Agent::Claude);
        for (const QByteArray& line : kClaudeFixture.split('\n')) aggregator.addLine(line);
        QCOMPARE(aggregator.result(), aggregate(Agent::Claude, kClaudeFixture));
    }

    void agentNames() {
        QCOMPARE(agentFromName("codex"), Agent::Codex);
        QCOMPARE(agentFromName("pi"), Agent::Pi);
        QCOMPARE(agentFromName("agy"), Agent::Agy);
        QCOMPARE(agentFromName("grok"), Agent::Grok);
        QCOMPARE(agentFromName("claude"), Agent::Claude);
        QCOMPARE(agentFromName(""), Agent::Claude);
        QCOMPARE(agentFromName("Codex"), Agent::Claude); // case-sensitive, as on the Mac
    }

    // ---- Grok ------------------------------------------------------------------

    void grokSumsItsTurns() {
        const QByteArray log = grokPrompt(0) + grokPrompt(0, "the same one") + grokAnswer(18000) +
                               grokTurn("p1", 95152, 84480, 359, 5, 657380000) + grokPrompt(1) + "not json\n" +
                               grokTurn("p2", 20000, 19000, 41, 2, 42620000);
        const TranscriptUsage u = *aggregateFile(Agent::Grok, grokSession(log, grokSignalsJson(19195)));
        QCOMPARE(u.model, std::optional<QString>("grok-4.7"));
        QCOMPARE(u.userPrompts, 2);  // one came in two chunks
        QCOMPARE(u.assistantResponses, 7);
        QCOMPARE(u.inputTokens, (95152 - 84480) + 1000);  // without the cached part
        QCOMPARE(u.cacheReadTokens, 84480 + 19000);
        QCOMPARE(u.totalInputTokens(), 95152 + 20000);
        QCOMPARE(u.outputTokens, 400);
        QVERIFY(near(u.reportedCostUSD, 0.07));
        QVERIFY(!rateForModel(u.model, defaultRates()));  // Grok's own cost is the one shown
        QVERIFY(near(estimatedCostUSD(u), 0.07));
        QCOMPARE(u.contextWindow(), 256000);
    }

    void grokPromptIndexUsedAgainIsAnotherPrompt() {
        const QByteArray log = grokPrompt(0) + grokTurn("p1", 10, 0, 1, 1, 1) + grokPrompt(0) + grokTurn("p2", 10, 0, 1, 1, 1);
        QCOMPARE(aggregate(Agent::Grok, log).userPrompts, 2);
    }

    void grokContextSize() {
        const auto context = [&](const QByteArray& lines, int used) {
            return aggregateFile(Agent::Grok, grokSession(lines, used ? grokSignalsJson(used) : QByteArray()))->contextTokens;
        };
        const QByteArray many = grokTurn("p", 95152, 84480, 359, 5, 1), one = grokTurn("p", 20000, 0, 30, 1, 1);
        // One call: the turn's own total, whatever signals.json says.
        QCOMPARE(context(grokAnswer(300) + one, 1274), 20030);
        // Several: the larger of the two sizes, never the sum of the calls.
        QCOMPARE(context(grokAnswer(18000) + many, 19195), 19195);
        QCOMPARE(context(grokAnswer(21000) + many, 19195), 21000);
        QCOMPARE(context(grokAnswer(90000) + grokAnswer(21000) + many, 0), 21000);  // the last, as after a compaction
        // A totalTokens that isn't the line's own context size.
        const QByteArray tool = "{\"params\":{\"update\":{\"sessionUpdate\":\"tool_call_update\",\"_meta\":{\"totalTokens\":5},"
                                "\"rawOutput\":{\"totalTokens\":99999}}}}\n";
        QCOMPARE(context(grokAnswer(21000) + tool + many, 19195), 21000);
        QCOMPARE(context(grokAnswer(21000) + many + tool, 0), 21000);
        // Only the last turn decides.
        QCOMPARE(context(many + one, 1274), 20030);
        QCOMPARE(context(one + many, 19195), 19195);
    }

    void grokHalfWrittenLastLine() {
        const QByteArray turn = grokTurn("p1", 100, 40, 7, 2, 5), next = grokTurn("p2", 100, 40, 7, 2, 5);
        const QByteArray log = grokPrompt(0) + grokAnswer(900) + turn;
        const TranscriptUsage whole = aggregate(Agent::Grok, log);
        QCOMPARE(aggregate(Agent::Grok, log + next.chopped(20)), whole);
        QCOMPARE(whole.contextTokens, 900);
        for (int cut : {2, 3, 20})  // the first two still end in a brace
            QCOMPARE(aggregate(Agent::Grok, log + grokAnswer(950).chopped(cut)), whole);
        QCOMPARE(aggregate(Agent::Grok, log + grokAnswer(950).chopped(1)).contextTokens, 950);
        QCOMPARE(aggregate(Agent::Grok, log + next.chopped(1)).outputTokens, 14);  // only its newline is missing
    }

    // The turn's line and then signals.json come after the wait began, the line
    // in two pieces.
    void grokWaitsForTheTurnAndThenTheSignals() {
        const QString path = grokSession(grokPrompt(0), grokSignalsJson(5));
        const QString signalsPath = QFileInfo(path).path() + "/signals.json";
        const grokturn::SignalsFile before = grokturn::signalsFile(path);
        const QByteArray turn = grokTurn("p1", 95152, 84480, 359, 5, 657380000);
        std::thread grok([&] {
            QThread::msleep(100);
            put(path, turn.first(60), QIODevice::Append);
            QThread::msleep(100);
            put(path, turn.sliced(60), QIODevice::Append);
            QThread::msleep(200);
            put(signalsPath, grokSignalsJson(19195));
        });
        QElapsedTimer t;
        t.start();
        const auto u = grokturn::await(path, "p1", before, 20000);
        const qint64 took = t.elapsed();
        grok.join();
        QVERIFY(u);
        QCOMPARE(u->outputTokens, 359);
        QCOMPARE(u->contextTokens, 19195);
        QVERIFY2(took >= 380 && took < 10000, qPrintable(QString::number(took)));
    }

    void grokTurnAlreadyThereNeedsNoWait() {
        const QString path = grokSession(grokPrompt(0), grokSignalsJson(5));
        const grokturn::SignalsFile before = grokturn::signalsFile(path);
        put(path, grokTurn("p1", 100, 40, 7, 2, 5), QIODevice::Append);
        QThread::msleep(20);
        put(QFileInfo(path).path() + "/signals.json", grokSignalsJson(19195));
        QElapsedTimer t;
        t.start();
        QCOMPARE(grokturn::await(path, "p1", before, 20000)->contextTokens, 19195);
        QVERIFY(t.elapsed() < 5000);
    }

    // What's there is the answer when the turn, or signals.json, never comes.
    void grokTurnThatNeverComes() {
        const QString path = grokSession(grokPrompt(0) + grokTurn("p1", 100, 40, 7, 2, 5) + grokPrompt(1), grokSignalsJson(50));
        const grokturn::SignalsFile before = grokturn::signalsFile(path);
        for (const char* prompt : {"p2", "p1"}) {
            QElapsedTimer t;
            t.start();
            const auto u = grokturn::await(path, prompt, before, 300);
            QVERIFY(u);
            QVERIFY(t.elapsed() >= 300 && t.elapsed() < 3000);
            QCOMPARE(u->outputTokens, 7);
            QCOMPARE(u->contextTokens, 50);
        }
        QVERIFY(!grokturn::await(m_dir.filePath("none/updates.jsonl"), "p1", {}, 50));
    }

    // ---- Context window -------------------------------------------------------

    void contextFractionUsesLatestTurnAgainstStandardWindow() {
        QVERIFY(near(usageWith("claude-haiku-4-5", 50'000).contextFraction(), 0.25));
    }

    void contextFractionUnsetWithoutBilledTurn() {
        QVERIFY(!usageWith("claude-opus-4-8", 0).contextFraction());
    }

    void contextWindowPromotesToExtendedOncePastStandard() {
        const TranscriptUsage u = usageWith("claude-haiku-4-5", 300'000);
        QCOMPARE(contextWindowTokens(u.model, u.contextTokens), 1'000'000);
        QVERIFY(near(u.contextFraction(), 0.3));
    }

    void contextFractionJustUnderFull() {
        QVERIFY(near(usageWith("claude-haiku-4-5", 199'999).contextFraction(), 199'999.0 / 200'000.0));
    }

    void contextFractionClampsToFull() {
        QVERIFY(near(usageWith("gpt-5.5", 500'000, 100'000).contextFraction(), 1.0));
    }

    void modernClaudeModelsDefaultToExtendedWindow() {
        QVERIFY(near(usageWith("claude-fable-5-2", 53'000).contextFraction(), 0.053));
        for (const char* id : {"claude-opus-4-8", "claude-opus-4-6", "claude-sonnet-4-6", "claude-sonnet-5-5",
                               "claude-haiku-5-5", "claude-mythos-5", "Claude-Opus-5-5", "claude-someday-9"})
            QVERIFY2(contextWindowTokens(QString(id), 1) == 1'000'000, id);
    }

    void olderClaudeModelsDefaultToStandardWindow() {
        for (const char* id : {"claude-haiku-4-5-20251001", "claude-opus-4-5", "claude-sonnet-4-5-20250929",
                               "claude-opus-4-1", "claude-opus-4-0", "claude-opus-4-20250514", "claude-sonnet-4-0",
                               "claude-sonnet-4-20250514", "claude-3-7-sonnet-latest", "CLAUDE-HAIKU-4-5"})
            QVERIFY2(contextWindowTokens(QString(id), 1) == 200'000, id);
        // The 1m marker still promotes an older id.
        QCOMPARE(contextWindowTokens(QString("claude-sonnet-4-5[1m]"), 1), 1'000'000);
    }

    void nonClaudeModelWithoutReportedWindowKeepsStandardDefault() {
        const TranscriptUsage u = usageWith("gpt-5.5", 50'000);
        QCOMPARE(u.contextWindow(), 200'000);
        QVERIFY(near(u.contextFraction(), 0.25));
        QCOMPARE(usageWith(std::nullopt, 50'000).contextWindow(), 200'000);
        QCOMPARE(usageWith("gpt-5.5-1m", 1).contextWindow(), 1'000'000);
    }

    void reportedContextWindowOverridesEstimate() {
        const TranscriptUsage u = usageWith("gpt-5.5", 25'840, 258'400);
        QCOMPARE(u.contextWindow(), 258'400);
        QVERIFY(near(u.contextFraction(), 0.1));
        // Zero means unknown.
        QCOMPARE(usageWith("gpt-5.5", 1, 0).contextWindow(), 200'000);
    }

    // ---- Cost -----------------------------------------------------------------

    void estimatedCostMatchesRateCard() {
        // 1200*5e-6 + 600*25e-6 + 2000*0.1*5e-6 + 700*1.25*5e-6 + 100*2*5e-6
        QVERIFY(near(estimatedCostUSD(aggregate(Agent::Claude, kClaudeFixture)), 0.027375));
    }

    void rateResolutionToleratesDateSuffix() {
        QCOMPARE(rateForModel(QString("claude-haiku-4-5-20251001"), defaultRates()), std::optional(Rate{1, 5}));
    }

    void rateExactMatchAndLongestPrefix() {
        RateCard rates{{"acme", {1, 1}}, {"acme-pro", {2, 2}}, {"acme-pro-2", {3, 3}}};
        QCOMPARE(rateForModel(QString("acme-pro"), rates), std::optional(Rate{2, 2}));
        QCOMPARE(rateForModel(QString("acme-pro-2-20260101"), rates), std::optional(Rate{3, 3}));
        QCOMPARE(rateForModel(QString("acme-lite"), rates), std::optional(Rate{1, 1}));
        QVERIFY(!rateForModel(QString("other"), rates));
        QVERIFY(!rateForModel(std::nullopt, rates));
        // A key that is longer than the model can't be its prefix.
        QVERIFY(!rateForModel(QString("acm"), rates));
    }

    void ratePrefixLengthWinsOverKeyOrder() {
        // Two equal-length keys can only both prefix one id if they are equal,
        // so the tie rule never changes the answer; it is exercised here with
        // distinct-length keys to confirm length wins before ordering.
        RateCard rates{{"m-b", {1, 1}}, {"m-", {2, 2}}, {"m-a", {3, 3}}};
        QCOMPARE(rateForModel(QString("m-a-1"), rates), std::optional(Rate{3, 3}));
        QCOMPARE(rateForModel(QString("m-c"), rates), std::optional(Rate{2, 2}));
    }

    void unsetForUnknownOrMissingModel() {
        TranscriptUsage u;
        u.inputTokens = 100;
        QVERIFY(!estimatedCostUSD(u));
        u.model = QStringLiteral("gpt-4o");
        QVERIFY(!estimatedCostUSD(u));
    }

    void reportedCostWinsEvenWhenZeroOrModelUnknown() {
        TranscriptUsage u;
        u.model = QStringLiteral("claude-opus-4-8");
        u.inputTokens = 1'000'000;
        u.reportedCostUSD = 0.0;
        QVERIFY(near(estimatedCostUSD(u), 0.0));
        u.model.reset();
        u.reportedCostUSD = 1.25;
        QVERIFY(near(estimatedCostUSD(u), 1.25));
    }

    void overridesLayerOverDefaults() {
        const RateCard rates = withOverrides(defaultRates(), {{"claude-opus-4-8", {7, 30}}, {"acme-1", {2, 8}}});
        QCOMPARE(rates.value("claude-opus-4-8"), (Rate{7, 30}));
        QCOMPARE(rates.value("claude-haiku-4-5"), (Rate{1, 5}));
        QCOMPARE(rates.value("acme-1"), (Rate{2, 8}));
        QCOMPARE(rates.size(), defaultRates().size() + 1);

        TranscriptUsage u;
        u.model = QStringLiteral("acme-1-mini");
        u.inputTokens = 1'000'000;
        u.outputTokens = 1'000'000;
        u.cacheCreation1hTokens = 1'000'000;
        QVERIFY(near(estimatedCostUSD(u, rates), 2 + 8 + 4));
    }

    void defaultRateCard() {
        const RateCard rates = defaultRates();
        QCOMPARE(rates.size(), 15);
        QCOMPARE(rates.value("claude-opus-5-5"), (Rate{4, 20, 0.20}));
        QCOMPARE(rates.value("claude-sonnet-5-5"), (Rate{2, 10, 0.10}));
        QCOMPARE(rates.value("claude-fable-5-2"), (Rate{8, 40, 0.20}));
        QCOMPARE(rates.value("claude-haiku-5-5"), (Rate{0.10, 0.50}));
        // A point release gets its own price, not the family prefix's.
        QCOMPARE(rateForModel(QString("claude-fable-5-2"), rates), std::optional(Rate{8, 40, 0.20}));
        QCOMPARE(rates.value("claude-opus-4-8"), (Rate{5, 25}));
        QCOMPARE(rates.value("claude-opus-4-7"), (Rate{5, 25}));
        QCOMPARE(rates.value("claude-opus-4-6"), (Rate{5, 25}));
        QCOMPARE(rates.value("claude-sonnet-4-6"), (Rate{3, 15}));
        QCOMPARE(rates.value("claude-haiku-4-5"), (Rate{1, 5}));
        QCOMPARE(rates.value("claude-fable-5"), (Rate{10, 50}));
    }

    void publishedCacheReadPriceWins() {
        TranscriptUsage u;
        u.model = QString("claude-opus-5-5");
        u.cacheReadTokens = 1'000'000;
        // $0.20 per million, not 0.1 x $4.
        QCOMPARE(*estimatedCostUSD(u), 0.20);
        u.model = QString("claude-opus-4-8");
        QCOMPARE(*estimatedCostUSD(u), 0.5);
    }

    // ---- JSON -----------------------------------------------------------------

    void decodesPersistedUsageWithoutOptionalKeys() {
        const auto u = TranscriptUsage::fromJsonString(R"({"model":"claude-opus-4-8","inputTokens":1,"outputTokens":2,"cacheReadTokens":3,
            "cacheCreation5mTokens":4,"cacheCreation1hTokens":5,"assistantResponses":6,
            "userPrompts":7,"contextTokens":8})");
        QVERIFY(u);
        QVERIFY(!u->reportedContextWindow);
        QVERIFY(!u->reportedCostUSD);
        QCOMPARE(u->model, std::optional<QString>("claude-opus-4-8"));
        QCOMPARE(u->contextTokens, 8);
        QCOMPARE(u->userPrompts, 7);
        QCOMPARE(u->cacheCreation1hTokens, 5);
    }

    void jsonRoundTrip() {
        TranscriptUsage u = aggregate(Agent::Pi, kPiFixture);
        u.reportedContextWindow = 272'000;
        QCOMPARE(TranscriptUsage::fromJsonString(u.toJsonString()), std::optional(u));
        const TranscriptUsage empty;
        QCOMPARE(TranscriptUsage::fromJsonString(empty.toJsonString()), std::optional(empty));
    }

    void jsonUsesCamelCaseAndOmitsUnsetKeys() {
        const QJsonObject o = aggregate(Agent::Claude, kClaudeFixture).toJson();
        const QStringList expected{"assistantResponses", "cacheCreation1hTokens", "cacheCreation5mTokens",
                                   "cacheReadTokens",    "contextTokens",         "inputTokens",
                                   "model",              "outputTokens",          "userPrompts"};
        QCOMPARE(o.keys(), expected);
        QCOMPARE(o.value("cacheCreation5mTokens").toInteger(), 700);
        QVERIFY(!TranscriptUsage().toJson().contains("model"));
        // The string form is one compact line, which is what goes into the
        // "telemetry" field.
        QVERIFY(!aggregate(Agent::Claude, kClaudeFixture).toJsonString().contains('\n'));
    }

    void decodingRejectsWhatSwiftRejects() {
        const QByteArray base = R"("inputTokens":1,"outputTokens":2,"cacheReadTokens":3,"cacheCreation5mTokens":4,"cacheCreation1hTokens":5,"assistantResponses":6,"userPrompts":7)";
        QVERIFY(TranscriptUsage::fromJsonString("{" + base + ",\"contextTokens\":8}"));
        // A required key missing.
        QVERIFY(!TranscriptUsage::fromJsonString("{" + base + "}"));
        // Not a whole number, a boolean, or a string where an Int belongs.
        QVERIFY(!TranscriptUsage::fromJsonString("{" + base + ",\"contextTokens\":8.5}"));
        QVERIFY(!TranscriptUsage::fromJsonString("{" + base + ",\"contextTokens\":true}"));
        QVERIFY(!TranscriptUsage::fromJsonString("{" + base + ",\"contextTokens\":\"8\"}"));
        // A whole number written as a float is still an Int.
        QCOMPARE(TranscriptUsage::fromJsonString("{" + base + ",\"contextTokens\":8.0}")->contextTokens, 8);
        // Optional keys: null is unset, a wrong type fails.
        QVERIFY(TranscriptUsage::fromJsonString("{" + base + ",\"contextTokens\":8,\"model\":null}"));
        QVERIFY(!TranscriptUsage::fromJsonString("{" + base + ",\"contextTokens\":8,\"model\":5}"));
        QVERIFY(!TranscriptUsage::fromJsonString("{" + base + ",\"contextTokens\":8,\"reportedCostUSD\":\"1\"}"));
        QVERIFY(!TranscriptUsage::fromJsonString("{" + base + ",\"contextTokens\":8,\"reportedContextWindow\":1.5}"));
        // Not an object at all.
        QVERIFY(!TranscriptUsage::fromJsonString("[]"));
        QVERIFY(!TranscriptUsage::fromJsonString("not json"));
    }

    // ---- Formatting -----------------------------------------------------------

    void shortModelNames() {
        QCOMPARE(shortModel("claude-opus-4-8"), QString("opus-4.8"));
        QCOMPARE(shortModel("claude-sonnet-4-6"), QString("sonnet-4.6"));
        QCOMPARE(shortModel("claude-haiku-4-5-20251001"), QString("haiku-4.5"));
        QCOMPARE(shortModel("claude-fable-5"), QString("fable-5"));
        QCOMPARE(shortModel("gpt-5.5"), QString("gpt-5.5"));
    }

    void compactTokenCounts() {
        QCOMPARE(compactTokens(847), QString("847"));
        QCOMPARE(compactTokens(50'483), QString("50k"));
        QCOMPARE(compactTokens(146'587'198), QString("146.6M"));
        QCOMPARE(compactTokens(1'000), QString("1k"));
        QCOMPARE(compactTokens(1'500'000), QString("1.5M"));
    }

    void costFloor() {
        QCOMPARE(formatCost(0.0001), QString("<$0.01"));
        QCOMPARE(formatCost(0.36), QString("$0.36"));
        QCOMPARE(formatCost(73.4), QString("$73.40"));
        QCOMPARE(formatCost(0), QString("$0.00"));
        QCOMPARE(formatCost(-1), QString("$0.00"));
    }
};

QTEST_GUILESS_MAIN(TelemetryTests)
#include "telemetry_tests.moc"
