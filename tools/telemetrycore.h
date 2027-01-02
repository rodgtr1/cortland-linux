#pragma once

#include <QByteArray>
#include <QByteArrayView>
#include <QJsonObject>
#include <QMap>
#include <QHash>
#include <QSet>
#include <QString>
#include <functional>
#include <limits>
#include <optional>

// Token usage, cost and context-window logic for the per-pane telemetry
// dashboard, ported from the Mac app's CortlandTelemetryCore. Both the
// `cortland-telemetry` hook helper (which parses a transcript beside the agent)
// and the app (which prices and renders the result) compile this file, so it
// depends on QtCore alone and keeps no global or static state.
// docs/protocol.md §3.24, §3.25 and §7.
namespace telemetry {

// Usage aggregated from one agent transcript. The token fields add up the
// whole session for cost, while contextTokens is only the most recent turn's
// prompt size. This is the object `report_telemetry` carries, so its JSON form
// (toJson/fromJson) has to match the Swift Codable form byte for byte in
// meaning: camelCase keys, every integer required, and the optional keys left
// out when unset.
struct TranscriptUsage {
    // The most recent assistant model id, or unset if no billed response was
    // seen.
    std::optional<QString> model;
    qint64 inputTokens = 0;
    qint64 outputTokens = 0;
    qint64 cacheReadTokens = 0;
    qint64 cacheCreation5mTokens = 0;
    qint64 cacheCreation1hTokens = 0;
    // Billed model responses. Claude's are deduplicated by message id, because
    // its transcript repeats one message across a line per content block.
    qint64 assistantResponses = 0;
    // Prompts the person typed. The dashboard shows this as "turns".
    qint64 userPrompts = 0;
    // A cost the agent worked out itself (Pi and Grok do). It takes precedence over
    // the rate card, which is what lets a model the card doesn't know still
    // show a price.
    std::optional<double> reportedCostUSD;
    // How full the context window is right now: the full input footprint of
    // the last turn. It goes down after a compaction, unlike the sums above.
    qint64 contextTokens = 0;
    // The window size the agent recorded (Codex and Grok write one). A positive
    // value overrides the estimate in contextWindowTokens().
    std::optional<qint64> reportedContextWindow;

    bool operator==(const TranscriptUsage&) const = default;

    // Cache writes of both lifetimes.
    qint64 cacheCreationTokens() const { return cacheCreation5mTokens + cacheCreation1hTokens; }
    // Fresh input plus cache writes plus cache reads.
    qint64 totalInputTokens() const { return inputTokens + cacheCreationTokens() + cacheReadTokens; }
    // Every billed token, input side and output. The per-tab roll-up sums this.
    qint64 totalTokens() const { return totalInputTokens() + outputTokens; }

    // The window the context bar reads against (see contextWindowTokens).
    qint64 contextWindow() const;
    // Occupied fraction of the window, clamped to [0, 1], or unset before the
    // first billed turn.
    std::optional<double> contextFraction() const;

    QJsonObject toJson() const;
    // Compact JSON text, the string `report_telemetry` puts in "telemetry".
    QByteArray toJsonString() const;
    // Unset when a required integer is missing or not a whole number, or an
    // optional key has the wrong type, which is when Swift's decoder throws.
    static std::optional<TranscriptUsage> fromJson(const QJsonObject& object);
    static std::optional<TranscriptUsage> fromJsonString(const QByteArray& json);
};

// When the hook behind a `report_telemetry` or `reset_telemetry` ran: now, less
// the request's age_ms. In milliseconds on this machine's monotonic clock, so
// only good for comparing with another.
qint64 askedAtMs(const QJsonObject& request);

// ---- Transcript parsing -------------------------------------------------------

enum class Agent { Claude, Codex, Pi, Agy, Grok };

// "codex", "pi", "agy" and "grok" pick their parsers. Anything else, including an empty
// string, means Claude, as the helper's argv[1] does.
Agent agentFromName(const QString& name);

// Folds a transcript in one line at a time, so a caller can stream a file of
// any size or feed a live transcript as it grows. Lines that aren't JSON
// objects, or that the agent's schema doesn't recognise, are skipped.
class TranscriptAggregator {
public:
    explicit TranscriptAggregator(Agent agent = Agent::Claude);

    // One line, without its newline.
    void addLine(QByteArrayView line);
    // Grok: what signals.json, beside the transcript, says now.
    void setGrokSignals(const QJsonObject& object) { m_grokSignals = object; }
    // Grok: whether the turn that answered this prompt has been counted.
    bool sawGrokTurn(const QString& promptId) const { return m_grokTurns.contains(promptId); }
    // The usage so far. It can be called again after more lines are added.
    TranscriptUsage result() const;

private:
    void addClaude(const QJsonObject& object);
    void addCodex(const QJsonObject& object);
    void addPi(const QJsonObject& object);
    void addAgy(const QJsonObject& object);
    void addGrok(const QJsonObject& object);

    Agent m_agent;
    TranscriptUsage m_usage;
    // Claude: message ids already billed.
    QSet<QString> m_seenMessageIds;
    // Codex: the cumulative session total and the last turn's usage. Both are
    // last-wins and only read when the result is taken.
    std::optional<QJsonObject> m_codexTotal;
    std::optional<QJsonObject> m_codexLastTurn;
    // Pi: the sum of its own per-turn costs, reported only if any turn had one.
    double m_piCost = 0;
    bool m_piSawCost = false;
    // Agy: step indexes already counted, and each model call's usage by step,
    // so a step written again replaces what it counted the first time.
    QSet<qint64> m_seenAgySteps;
    struct AgyStepUsage {
        qint64 input = 0, output = 0, cacheRead = 0;
    };
    QHash<qint64, AgyStepUsage> m_agyStepUsage;
    // Grok: the prompts whose turns were counted, the prompt being read (one
    // can come in several chunks), the turns' cost, the last turn's calls and
    // tokens, and the last line that has a context size.
    QSet<QString> m_grokTurns;
    std::optional<qint64> m_grokPrompt;
    double m_grokTicks = 0;
    bool m_grokSawCost = false;
    qint64 m_grokLastCalls = 0;
    qint64 m_grokLastTotal = 0;
    QByteArray m_grokSizeLine;
    QJsonObject m_grokSignals;
};

// Aggregates newline-separated transcript text held in memory.
TranscriptUsage aggregate(Agent agent, QByteArrayView jsonl);

// Streams the transcript at `path`, with Grok's signals.json beside it. Unset if
// the file can't be opened.
std::optional<TranscriptUsage> aggregateFile(Agent agent, const QString& path);

// The signals.json beside a Grok transcript; empty when it can't be read whole.
QJsonObject grokSignals(const QString& transcriptPath);

// Calls `handle` with each line of the file at `path`, newline excluded, reading
// 64 KiB at a time so memory stays bounded however big the file is. A final
// line without a newline is still delivered. A line longer than `maxLineBytes`
// is cut to that length: `consumed` is still its full size on disk including
// the newline, and `truncated` says bytes were dropped. Return false from
// `handle` to stop reading. Returns false only when the file can't be opened.
using LineHandler = std::function<bool(QByteArrayView line, qint64 consumed, bool truncated)>;
bool forEachLine(const QString& path, const LineHandler& handle,
                 qint64 maxLineBytes = std::numeric_limits<qint64>::max());

// ---- Cost ---------------------------------------------------------------------

// USD per million tokens. Cache writes derive from the input rate (5-minute
// writes 1.25x, 1-hour writes 2x). Cache reads are 0.1x the input rate unless
// the model has its own published read price: newer models price reads lower
// than that (Claude Opus 5.5 reads at $0.20 against $4 input).
struct Rate {
    double inputPerMTok = 0;
    double outputPerMTok = 0;
    std::optional<double> cacheReadPerMTok;
    bool operator==(const Rate&) const = default;
};

// Keyed by model id or model-id prefix.
using RateCard = QMap<QString, Rate>;

// The built-in Claude price list (protocol.md §3.24). Built fresh on every
// call rather than held in a static.
RateCard defaultRates();

// `overrides` laid over `base`, a whole entry at a time, the way config.toml's
// [telemetry.rates] layers over the defaults. Keys only in `base` are kept.
RateCard withOverrides(RateCard base, const RateCard& overrides);

// An exact key match, else the longest key that is a prefix of `model` (ties
// go to the larger key), else unset. Unset for an unset model too.
std::optional<Rate> rateForModel(const std::optional<QString>& model, const RateCard& rates);

// Unset when there is no rate for the model, so the dashboard can show tokens
// without a misleading $0.00. reportedCostUSD wins over any rate.
std::optional<double> estimatedCostUSD(const TranscriptUsage& usage, const RateCard& rates);
std::optional<double> estimatedCostUSD(const TranscriptUsage& usage);

// ---- Context window -----------------------------------------------------------

inline constexpr qint64 kStandardContextWindow = 200'000;
inline constexpr qint64 kExtendedContextWindow = 1'000'000;

// Best guess at the window size for `model` at the current occupancy. Claude
// ids default to 1M, apart from Haiku 4.5 and models older than 4.6, which
// default to 200k like most non-Claude models do. Gemini ids default to 1M. A 200k default becomes 1M when
// the id mentions "1m" or occupancy has already passed 200k.
qint64 contextWindowTokens(const std::optional<QString>& model, qint64 occupancy);

// ---- Formatting ---------------------------------------------------------------

// "claude-opus-4-8" becomes "opus-4.8": the claude- prefix and a trailing
// -YYYYMMDD snapshot go, and a dash between digits becomes a dot.
QString shortModel(const QString& model);
// 847 stays "847", 50483 is "50k", 146587198 is "146.6M".
QString compactTokens(qint64 n);
// "$0.36", with "<$0.01" for a tiny nonzero spend and "$0.00" for none.
QString formatCost(double usd);

} // namespace telemetry
