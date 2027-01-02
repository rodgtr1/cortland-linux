#include "telemetrycore.h"

#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonValue>
#include <QRegularExpression>
#include <algorithm>
#include <cmath>

namespace telemetry {
namespace {

constexpr qint64 kChunkSize = 1 << 16;
constexpr double kGrokTicksPerUSD = 1e10;

// A JSON number as a token count. The Swift parsers read every number through
// NSNumber.doubleValue and round, so a float-encoded integer such as 1.5e6 or
// 12345.0 doesn't truncate, and a JSON boolean (which NSNumber also wraps)
// counts as 1 or 0. Anything else is 0. Swift would trap on a value too large
// for Int; here it is clamped instead, since a hook must never crash.
qint64 toCount(const QJsonValue& value) {
    double d;
    if (value.isDouble()) d = value.toDouble();
    else if (value.isBool()) d = value.toBool() ? 1 : 0;
    else return 0;
    d = std::round(d);
    if (std::isnan(d)) return 0;
    if (d >= 9.2e18) return std::numeric_limits<qint64>::max();
    if (d <= -9.2e18) return std::numeric_limits<qint64>::min();
    return qint64(d);
}

// A JSON number as a double, with the same NSNumber treatment of booleans.
std::optional<double> toNumber(const QJsonValue& value) {
    if (value.isDouble()) return value.toDouble();
    if (value.isBool()) return value.toBool() ? 1.0 : 0.0;
    return std::nullopt;
}

std::optional<QString> stringValue(const QJsonValue& value) {
    if (value.isString()) return value.toString();
    return std::nullopt;
}

// Swift's JSONDecoder accepts a number for an Int only when it is whole and in
// range. Booleans and strings are type mismatches.
std::optional<qint64> decodeInt(const QJsonValue& value) {
    if (!value.isDouble()) return std::nullopt;
    const double d = value.toDouble();
    if (!std::isfinite(d) || std::floor(d) != d || std::fabs(d) >= 9.2e18) return std::nullopt;
    return value.toInteger(qint64(d));
}

} // namespace

// ---- TranscriptUsage ----------------------------------------------------------

qint64 TranscriptUsage::contextWindow() const {
    if (reportedContextWindow && *reportedContextWindow > 0) return *reportedContextWindow;
    return contextWindowTokens(model, contextTokens);
}

std::optional<double> TranscriptUsage::contextFraction() const {
    if (contextTokens <= 0) return std::nullopt;
    const qint64 window = contextWindow();
    if (window <= 0) return std::nullopt;
    return std::clamp(double(contextTokens) / double(window), 0.0, 1.0);
}

QJsonObject TranscriptUsage::toJson() const {
    QJsonObject o{
        {"inputTokens", inputTokens},
        {"outputTokens", outputTokens},
        {"cacheReadTokens", cacheReadTokens},
        {"cacheCreation5mTokens", cacheCreation5mTokens},
        {"cacheCreation1hTokens", cacheCreation1hTokens},
        {"assistantResponses", assistantResponses},
        {"userPrompts", userPrompts},
        {"contextTokens", contextTokens},
    };
    if (model) o["model"] = *model;
    if (reportedCostUSD) o["reportedCostUSD"] = *reportedCostUSD;
    if (reportedContextWindow) o["reportedContextWindow"] = *reportedContextWindow;
    return o;
}

QByteArray TranscriptUsage::toJsonString() const {
    return QJsonDocument(toJson()).toJson(QJsonDocument::Compact);
}

std::optional<TranscriptUsage> TranscriptUsage::fromJson(const QJsonObject& o) {
    TranscriptUsage u;
    const std::pair<const char*, qint64*> required[] = {
        {"inputTokens", &u.inputTokens},
        {"outputTokens", &u.outputTokens},
        {"cacheReadTokens", &u.cacheReadTokens},
        {"cacheCreation5mTokens", &u.cacheCreation5mTokens},
        {"cacheCreation1hTokens", &u.cacheCreation1hTokens},
        {"assistantResponses", &u.assistantResponses},
        {"userPrompts", &u.userPrompts},
        {"contextTokens", &u.contextTokens},
    };
    for (const auto& [key, field] : required) {
        const auto value = decodeInt(o.value(QLatin1StringView(key)));
        if (!value) return std::nullopt;
        *field = *value;
    }

    // An optional key may be missing or null. Present with the wrong type, it
    // fails the whole decode, as decodeIfPresent does in Swift.
    const QJsonValue model = o.value("model");
    if (model.isString()) u.model = model.toString();
    else if (!model.isUndefined() && !model.isNull()) return std::nullopt;

    const QJsonValue cost = o.value("reportedCostUSD");
    if (cost.isDouble()) u.reportedCostUSD = cost.toDouble();
    else if (!cost.isUndefined() && !cost.isNull()) return std::nullopt;

    const QJsonValue window = o.value("reportedContextWindow");
    if (!window.isUndefined() && !window.isNull()) {
        const auto value = decodeInt(window);
        if (!value) return std::nullopt;
        u.reportedContextWindow = *value;
    }
    return u;
}

std::optional<TranscriptUsage> TranscriptUsage::fromJsonString(const QByteArray& json) {
    QJsonParseError error;
    const QJsonDocument doc = QJsonDocument::fromJson(json, &error);
    if (error.error != QJsonParseError::NoError || !doc.isObject()) return std::nullopt;
    return fromJson(doc.object());
}

qint64 askedAtMs(const QJsonObject& request) {
    QElapsedTimer now;
    now.start();
    return now.msecsSinceReference() - std::clamp<qint64>(toCount(request.value("age_ms")), 0, 60'000);
}

// ---- Transcript parsing -------------------------------------------------------

Agent agentFromName(const QString& name) {
    if (name == QLatin1StringView("codex")) return Agent::Codex;
    if (name == QLatin1StringView("pi")) return Agent::Pi;
    if (name == QLatin1StringView("agy")) return Agent::Agy;
    if (name == QLatin1StringView("grok")) return Agent::Grok;
    return Agent::Claude;
}

TranscriptAggregator::TranscriptAggregator(Agent agent) : m_agent(agent) {}

void TranscriptAggregator::addLine(QByteArrayView line) {
    if (m_agent == Agent::Grok) {
        // Most lines are pieces of an answer, which count for nothing, so only
        // those that can matter are parsed.
        const bool turn = line.contains("\"turn_completed\"");  // has a totalTokens of its own
        if (!turn && line.contains("\"totalTokens\"") && line.trimmed().endsWith('}')) m_grokSizeLine = line.toByteArray();
        if (!turn && !line.contains("\"user_message_chunk\"")) return;
    }
    // A live transcript is appended to while it is read, so a half-written or
    // malformed line is skipped rather than failing the whole parse.
    QJsonParseError error;
    const QJsonDocument doc = QJsonDocument::fromJson(line.toByteArray(), &error);
    if (error.error != QJsonParseError::NoError || !doc.isObject()) return;
    switch (m_agent) {
    case Agent::Claude: addClaude(doc.object()); break;
    case Agent::Codex: addCodex(doc.object()); break;
    case Agent::Pi: addPi(doc.object()); break;
    case Agent::Agy: addAgy(doc.object()); break;
    case Agent::Grok: addGrok(doc.object()); break;
    }
}

void TranscriptAggregator::addClaude(const QJsonObject& object) {
    const auto type = stringValue(object.value("type"));
    const QJsonValue messageValue = object.value("message");
    const QJsonObject message = messageValue.toObject();

    // A typed prompt is a user line whose content is a plain string. Array
    // content is a tool result, and harness-injected lines (task
    // notifications, command output, caveats) arrive as strings with no flag
    // to tell them apart except how they start; neither counts as a prompt.
    if (type == QStringLiteral("user") && messageValue.isObject() && message.value("content").isString()) {
        const QString content = message.value("content").toString();
        if (!content.startsWith('<') && !content.startsWith(QLatin1StringView("Caveat:"))) ++m_usage.userPrompts;
        return;
    }

    if (type != QStringLiteral("assistant") || !messageValue.isObject() || !message.value("usage").isObject())
        return;
    const QJsonObject usage = message.value("usage").toObject();

    // The transcript writes a line per content block, so a multi-block message
    // repeats the same id and the same usage on every line. Billing each line
    // would double the session totals. A message without an id can't be
    // matched up, so it bills every time.
    if (const auto id = stringValue(message.value("id"))) {
        if (m_seenMessageIds.contains(*id)) return;
        m_seenMessageIds.insert(*id);
    }

    ++m_usage.assistantResponses;
    if (const auto model = stringValue(message.value("model"))) m_usage.model = model;
    const qint64 input = toCount(usage.value("input_tokens"));
    m_usage.inputTokens += input;
    m_usage.outputTokens += toCount(usage.value("output_tokens"));
    const qint64 cacheRead = toCount(usage.value("cache_read_input_tokens"));
    m_usage.cacheReadTokens += cacheRead;

    qint64 cacheWrite;
    if (usage.value("cache_creation").isObject()) {
        const QJsonObject creation = usage.value("cache_creation").toObject();
        const qint64 write5m = toCount(creation.value("ephemeral_5m_input_tokens"));
        const qint64 write1h = toCount(creation.value("ephemeral_1h_input_tokens"));
        m_usage.cacheCreation5mTokens += write5m;
        m_usage.cacheCreation1hTokens += write1h;
        cacheWrite = write5m + write1h;
    } else {
        // Older transcripts carry only the flat total, which is billed as the
        // 5-minute kind.
        cacheWrite = toCount(usage.value("cache_creation_input_tokens"));
        m_usage.cacheCreation5mTokens += cacheWrite;
    }

    // Claude re-sends the whole conversation every turn, so this turn's input
    // footprint already is the context size. The last turn wins; it is not a
    // sum.
    m_usage.contextTokens = input + cacheRead + cacheWrite;
}

void TranscriptAggregator::addCodex(const QJsonObject& object) {
    // Codex's model is on turn_context, and its token counts ride token_count
    // events whose total_token_usage is cumulative, so the last one is the
    // session total.
    const auto type = stringValue(object.value("type"));
    const QJsonValue payloadValue = object.value("payload");
    const QJsonObject payload = payloadValue.toObject();

    // The model can change mid-session; the latest is kept.
    if (type == QStringLiteral("turn_context") && payloadValue.isObject()) {
        if (const auto model = stringValue(payload.value("model"))) m_usage.model = model;
    }

    if (type != QStringLiteral("event_msg") || !payloadValue.isObject()) return;
    const auto payloadType = stringValue(payload.value("type"));
    if (payloadType == QStringLiteral("user_message")) {
        ++m_usage.userPrompts;
    } else if (payloadType == QStringLiteral("token_count")) {
        ++m_usage.assistantResponses;
        if (!payload.value("info").isObject()) return;
        const QJsonObject info = payload.value("info").toObject();
        if (info.value("total_token_usage").isObject()) m_codexTotal = info.value("total_token_usage").toObject();
        // Per-turn usage drives context occupancy.
        if (info.value("last_token_usage").isObject()) m_codexLastTurn = info.value("last_token_usage").toObject();
        // The real window for this model.
        const QJsonValue window = info.value("model_context_window");
        if (window.isDouble() || window.isBool()) m_usage.reportedContextWindow = toCount(window);
    }
}

void TranscriptAggregator::addPi(const QJsonObject& object) {
    // Pi's usage is per message, so it sums like Claude's, and Pi prices each
    // turn itself, which is carried through as the reported cost.
    if (object.value("type") != QJsonValue(QStringLiteral("message")) || !object.value("message").isObject()) return;
    const QJsonObject message = object.value("message").toObject();
    const auto role = stringValue(message.value("role"));
    if (!role) return;

    // Tool results have their own toolResult role in Pi, so every user message
    // is a real prompt, whether its content is a string or a block array.
    if (*role == QLatin1StringView("user")) {
        ++m_usage.userPrompts;
        return;
    }

    if (*role != QLatin1StringView("assistant") || !message.value("usage").isObject()) return;
    const QJsonObject turn = message.value("usage").toObject();

    ++m_usage.assistantResponses;
    if (const auto model = stringValue(message.value("model"))) m_usage.model = model;
    // Pi's `input` is fresh input; cache reads are counted separately.
    const qint64 input = toCount(turn.value("input"));
    const qint64 cacheRead = toCount(turn.value("cacheRead"));
    const qint64 cacheWrite = toCount(turn.value("cacheWrite"));
    m_usage.inputTokens += input;
    m_usage.outputTokens += toCount(turn.value("output"));
    m_usage.cacheReadTokens += cacheRead;
    m_usage.cacheCreation5mTokens += cacheWrite;

    // The last turn's full input footprint is the context size.
    m_usage.contextTokens = input + cacheRead + cacheWrite;

    if (turn.value("cost").isObject()) {
        if (const auto total = toNumber(turn.value("cost").toObject().value("total"))) {
            m_piCost += *total;
            m_piSawCost = true;
        }
    }
}

void TranscriptAggregator::addAgy(const QJsonObject& object) {
    // agy's transcript_full.jsonl is a line per step. A step that is written
    // again (its status moving on) keeps its step_index: a prompt counts once,
    // and a model call's latest usage replaces what it counted before. A step
    // without one can't be matched up and counts every time.
    const QJsonValue index = object.value("step_index");
    const bool indexed = index.isDouble();
    const qint64 step = indexed ? toCount(index) : -1;
    const auto type = stringValue(object.value("type"));
    // USER_EXPLICIT is what the person typed; other sources are injected.
    if (type == QStringLiteral("USER_INPUT")) {
        if (indexed && m_seenAgySteps.contains(step)) return;
        if (object.value("source") != QJsonValue(QStringLiteral("USER_EXPLICIT"))) return;
        if (indexed) m_seenAgySteps.insert(step);
        ++m_usage.userPrompts;
        return;
    }
    // Each model call is a PLANNER_RESPONSE carrying its own usage.
    // input_tokens is fresh input, with cache reads counted separately.
    if (type != QStringLiteral("PLANNER_RESPONSE") || !object.contains("input_tokens")) return;
    const AgyStepUsage now{toCount(object.value("input_tokens")), toCount(object.value("output_tokens")),
                           toCount(object.value("cache_read_tokens"))};
    if (indexed && m_agyStepUsage.contains(step)) {
        const AgyStepUsage before = m_agyStepUsage.value(step);
        m_usage.inputTokens -= before.input;
        m_usage.outputTokens -= before.output;
        m_usage.cacheReadTokens -= before.cacheRead;
    } else {
        ++m_usage.assistantResponses;
    }
    if (indexed) m_agyStepUsage.insert(step, now);
    if (const auto model = stringValue(object.value("model"))) m_usage.model = model;
    m_usage.inputTokens += now.input;
    m_usage.outputTokens += now.output;
    m_usage.cacheReadTokens += now.cacheRead;
    // The last call's full input footprint is the context size.
    m_usage.contextTokens = now.input + now.cacheRead;
}

void TranscriptAggregator::addGrok(const QJsonObject& object) {
    const QJsonObject update = object.value("params").toObject().value("update").toObject();
    const QString kind = update.value("sessionUpdate").toString();
    if (kind == QLatin1StringView("user_message_chunk")) {
        const QJsonObject meta = update.value("_meta").toObject();
        if (const auto model = stringValue(meta.value("modelId"))) m_usage.model = model;
        // The chunks of one prompt share its index. Going back in the session
        // uses an index again, for another prompt.
        const QJsonValue index = meta.value("promptIndex");
        if (index.isDouble() && m_grokPrompt == toCount(index)) return;
        m_grokPrompt = index.isDouble() ? std::optional(toCount(index)) : std::nullopt;
        ++m_usage.userPrompts;
        return;
    }
    if (kind != QLatin1StringView("turn_completed")) return;
    m_grokPrompt.reset();
    if (object.value("params").toObject().value("_meta").toObject().contains("totalTokens"))
        m_grokSizeLine = QJsonDocument(object).toJson(QJsonDocument::Compact);
    if (const auto id = stringValue(update.value("prompt_id"))) m_grokTurns.insert(*id);
    if (!update.value("usage").isObject()) return;
    // One turn's usage, however many model calls it took. inputTokens includes
    // the cached part, and outputTokens the reasoning.
    const QJsonObject usage = update.value("usage").toObject();
    const qint64 input = toCount(usage.value("inputTokens"));
    const qint64 cached = toCount(usage.value("cachedReadTokens"));
    const qint64 output = toCount(usage.value("outputTokens"));
    m_usage.inputTokens += std::max<qint64>(0, input - cached);
    m_usage.cacheReadTokens += cached;
    m_usage.outputTokens += output;
    m_grokLastCalls = toCount(usage.value("modelCalls"));
    m_usage.assistantResponses += std::max<qint64>(1, m_grokLastCalls);
    m_grokLastTotal = usage.contains("totalTokens") ? toCount(usage.value("totalTokens")) : input + output;
    if (const auto ticks = toNumber(usage.value("costUsdTicks"))) {
        m_grokTicks += *ticks;
        m_grokSawCost = true;
    }
}

TranscriptUsage TranscriptAggregator::result() const {
    TranscriptUsage result = m_usage;
    switch (m_agent) {
    case Agent::Claude:
        break;
    case Agent::Codex:
        if (m_codexTotal) {
            // Codex's input_tokens already includes cached_input_tokens (its
            // cache reads), so fresh input is the difference. Reasoning tokens
            // are inside output_tokens already, and Codex doesn't bill cache
            // writes.
            const qint64 input = toCount(m_codexTotal->value("input_tokens"));
            const qint64 cached = toCount(m_codexTotal->value("cached_input_tokens"));
            result.inputTokens = std::max<qint64>(0, input - cached);
            result.cacheReadTokens = cached;
            result.outputTokens = toCount(m_codexTotal->value("output_tokens"));
        }
        // The last turn's input (which includes its cached part) is the
        // context size. Older rollouts had no last_token_usage, so the
        // cumulative input stands in for it there.
        if (m_codexLastTurn) result.contextTokens = toCount(m_codexLastTurn->value("input_tokens"));
        else if (m_codexTotal) result.contextTokens = toCount(m_codexTotal->value("input_tokens"));
        break;
    case Agent::Pi:
        if (m_piSawCost) result.reportedCostUSD = m_piCost;
        break;
    case Agent::Agy:
        break;
    case Agent::Grok:
        if (m_grokSawCost) result.reportedCostUSD = m_grokTicks / kGrokTicksPerUSD;
        if (!result.model) result.model = stringValue(m_grokSignals.value("primaryModelId"));
        if (const qint64 window = toCount(m_grokSignals.value("contextWindowTokens")); window > 0)
            result.reportedContextWindow = window;
        // A turn of several calls adds them up, so its total isn't the
        // context's size. After one of a single call it is, and the size in
        // signals.json is wrong.
        if (m_grokLastCalls == 1) {
            result.contextTokens = m_grokLastTotal;
        } else {
            const QJsonObject line = QJsonDocument::fromJson(m_grokSizeLine).object();
            result.contextTokens =
                std::max(toCount(m_grokSignals.value("contextTokensUsed")),
                         toCount(line.value("params").toObject().value("_meta").toObject().value("totalTokens")));
        }
        break;
    }
    return result;
}

TranscriptUsage aggregate(Agent agent, QByteArrayView jsonl) {
    TranscriptAggregator aggregator(agent);
    qsizetype start = 0;
    while (start < jsonl.size()) {
        qsizetype end = jsonl.indexOf('\n', start);
        if (end < 0) end = jsonl.size();
        if (end > start) aggregator.addLine(jsonl.sliced(start, end - start));
        start = end + 1;
    }
    return aggregator.result();
}

std::optional<TranscriptUsage> aggregateFile(Agent agent, const QString& path) {
    TranscriptAggregator aggregator(agent);
    const bool opened = forEachLine(path, [&](QByteArrayView line, qint64, bool) {
        aggregator.addLine(line);
        return true;
    });
    if (!opened) return std::nullopt;
    if (agent == Agent::Grok) aggregator.setGrokSignals(grokSignals(path));
    return aggregator.result();
}

QJsonObject grokSignals(const QString& transcriptPath) {
    QFile file(QFileInfo(transcriptPath).path() + QStringLiteral("/signals.json"));
    if (!file.open(QIODevice::ReadOnly)) return {};
    return QJsonDocument::fromJson(file.readAll()).object();
}

bool forEachLine(const QString& path, const LineHandler& handle, qint64 maxLineBytes) {
    // A live transcript reaches hundreds of megabytes, and a Stop hook reads
    // it every turn, so the file is never loaded whole. Memory stays at one
    // chunk plus the line being assembled, and the line itself is capped at
    // maxLineBytes so one giant record can't grow the buffer without bound.
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return false;

    QByteArray buffer;
    qint64 consumed = 0;
    bool truncated = false;
    const auto append = [&](QByteArrayView bytes) {
        const qint64 room = maxLineBytes - buffer.size();
        if (bytes.size() <= room) {
            buffer.append(bytes);
            return;
        }
        truncated = true;
        if (room > 0) buffer.append(bytes.first(room));
    };

    QByteArray chunk;
    for (;;) {
        chunk = file.read(kChunkSize);
        if (chunk.isEmpty()) break;
        const QByteArrayView view(chunk);
        qsizetype start = 0;
        while (start < view.size()) {
            const qsizetype newline = view.indexOf('\n', start);
            if (newline < 0) {
                // No line end in the rest of this chunk: keep what fits and
                // count all of it.
                append(view.sliced(start));
                consumed += view.size() - start;
                break;
            }
            append(view.sliced(start, newline - start));
            consumed += newline - start + 1;
            const bool keepGoing = handle(buffer, consumed, truncated);
            buffer.clear();
            consumed = 0;
            truncated = false;
            if (!keepGoing) return true;
            start = newline + 1;
        }
    }

    // A last line without a newline is the record being written right now,
    // and it is still worth trying to parse.
    if (consumed > 0) handle(buffer, consumed, truncated);
    return true;
}

// ---- Cost ---------------------------------------------------------------------

RateCard defaultRates() {
    // Claude API prices, which drift between releases; config.toml layers over
    // them so a price change doesn't need a rebuild.
    return {
        // First-party API prices as of November 2026. Keys are prefixes, so
        // each point release is listed: "claude-fable-5" alone would also
        // price claude-fable-5-2 at the older rate. Haiku 5.5's rate is for
        // prompts up to 100K tokens; longer prompts bill higher.
        {"claude-fable-5-2", {8, 40, 0.20}},
        {"claude-mythos-5-2", {8, 40, 0.20}},
        {"claude-fable-5-1", {10, 50, std::nullopt}},
        {"claude-mythos-5-1", {10, 50, std::nullopt}},
        {"claude-fable-5", {10, 50, std::nullopt}},
        {"claude-opus-5-5", {4, 20, 0.20}},
        {"claude-opus-5", {5, 25, std::nullopt}},
        {"claude-opus-4-8", {5, 25, std::nullopt}},
        {"claude-opus-4-7", {5, 25, std::nullopt}},
        {"claude-opus-4-6", {5, 25, std::nullopt}},
        {"claude-sonnet-5-5", {2, 10, 0.10}},
        {"claude-sonnet-5", {2, 10, std::nullopt}},
        {"claude-sonnet-4-6", {3, 15, std::nullopt}},
        {"claude-haiku-5-5", {0.10, 0.50, std::nullopt}},
        {"claude-haiku-4-5", {1, 5, std::nullopt}},
    };
}

RateCard withOverrides(RateCard base, const RateCard& overrides) {
    for (auto it = overrides.cbegin(); it != overrides.cend(); ++it) base.insert(it.key(), it.value());
    return base;
}

std::optional<Rate> rateForModel(const std::optional<QString>& model, const RateCard& rates) {
    if (!model) return std::nullopt;
    if (const auto exact = rates.constFind(*model); exact != rates.cend()) return exact.value();
    // The longest matching prefix lets a dated id such as
    // claude-haiku-4-5-20251001 find the claude-haiku-4-5 rate. Ties go to
    // the larger key so the answer never depends on iteration order.
    std::optional<Rate> best;
    QString bestKey;
    for (auto it = rates.cbegin(); it != rates.cend(); ++it) {
        if (!model->startsWith(it.key())) continue;
        if (!best || it.key().size() > bestKey.size() || (it.key().size() == bestKey.size() && it.key() > bestKey)) {
            best = it.value();
            bestKey = it.key();
        }
    }
    return best;
}

std::optional<double> estimatedCostUSD(const TranscriptUsage& usage, const RateCard& rates) {
    if (usage.reportedCostUSD) return usage.reportedCostUSD;
    const auto rate = rateForModel(usage.model, rates);
    if (!rate) return std::nullopt;
    const double inRate = rate->inputPerMTok / 1'000'000;
    const double outRate = rate->outputPerMTok / 1'000'000;
    const double readRate = rate->cacheReadPerMTok ? *rate->cacheReadPerMTok / 1'000'000 : 0.1 * inRate;
    return double(usage.inputTokens) * inRate + double(usage.outputTokens) * outRate +
           double(usage.cacheReadTokens) * readRate + double(usage.cacheCreation5mTokens) * 1.25 * inRate +
           double(usage.cacheCreation1hTokens) * 2.0 * inRate;
}

std::optional<double> estimatedCostUSD(const TranscriptUsage& usage) {
    return estimatedCostUSD(usage, defaultRates());
}

// ---- Context window -----------------------------------------------------------

qint64 contextWindowTokens(const std::optional<QString>& model, qint64 occupancy) {
    // Claude ids that still run the 200k window by default, matched as
    // lowercase prefixes so dated ids match too.
    static constexpr const char* kStandardPrefixes[] = {
        "claude-haiku-4-5", "claude-opus-4-5",   "claude-sonnet-4-5",    "claude-opus-4-1", "claude-opus-4-0",
        "claude-opus-4-2025", "claude-sonnet-4-0", "claude-sonnet-4-2025", "claude-3",
    };
    const QString id = model ? model->toLower() : QString();
    if (id.startsWith(QLatin1StringView("claude-"))) {
        // Every Claude model from 4.6 on runs the 1M window, including ids
        // this code has never seen, so only the listed older ones fall through.
        const bool standard = std::any_of(std::begin(kStandardPrefixes), std::end(kStandardPrefixes),
                                          [&](const char* p) { return id.startsWith(QLatin1StringView(p)); });
        if (!standard) return kExtendedContextWindow;
    }
    // Gemini models run a 1M window (Gemini 4 Neon's model card says so).
    if (id.startsWith(QLatin1StringView("gemini-"))) return kExtendedContextWindow;
    if (id.contains(QLatin1StringView("1m"))) return kExtendedContextWindow;
    // Past 200k the session must be running the extended window.
    return occupancy > kStandardContextWindow ? kExtendedContextWindow : kStandardContextWindow;
}

// ---- Formatting ---------------------------------------------------------------

QString shortModel(const QString& model) {
    QString s = model;
    if (s.startsWith(QLatin1StringView("claude-"))) s.remove(0, 7);
    // \d matches any Unicode digit in the Mac app's NSRegularExpression, so the
    // same option is set here.
    const auto unicode = QRegularExpression::UseUnicodePropertiesOption;
    s.replace(QRegularExpression(QStringLiteral("-\\d{8}$"), unicode), QString());
    s.replace(QRegularExpression(QStringLiteral("(\\d)-(\\d)"), unicode), QStringLiteral("\\1.\\2"));
    return s;
}

QString compactTokens(qint64 n) {
    // Whole thousands keep the dashboard tidy; millions carry one decimal.
    if (n >= 1'000'000) return QString::asprintf("%.1fM", double(n) / 1'000'000);
    if (n >= 1'000) return QString::number(n / 1'000) + 'k';
    return QString::number(n);
}

QString formatCost(double usd) {
    // The floor keeps a tiny but real spend from reading as free.
    if (usd <= 0) return QStringLiteral("$0.00");
    return usd < 0.01 ? QStringLiteral("<$0.01") : QString::asprintf("$%.2f", usd);
}

} // namespace telemetry
