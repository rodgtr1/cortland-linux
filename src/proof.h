#pragma once

#include <QDateTime>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>
#include <QVariantMap>

// Proof: what an agent shows to say its work works, and how loudly Cortland
// shows it. docs/protocol.md, "proof".
//
// The agent sends it with `cortland-ctl proof`, as JSON on stdin:
//   {
//     "summary": "Fixed the RSS dates",
//     "parts": [
//       {"asked": "dates in RFC 822", "proof": "test feed_dates passes", "kind": "test"},
//       {"asked": "keep old links working", "proof": "", "kind": "note"}
//     ],
//     "want": "card"
//   }
// `summary` is one sentence. `parts` lists every part of the request in the
// person's words, each with how it is shown to work; `proof` is "" for a
// part the agent couldn't prove. `kind` is "test", "command", "note" or
// "screenshot" ("note" when left out); "command" and "screenshot" are kept as
// text for now. `want` is optional and only "card": the agent asks for a full
// card. Other keys are ignored, so later versions can add some.
//
// Cortland, not the agent, decides the level: nothing (no files changed), an
// inbox line (the default), or a full card when an interface file changed,
// the repository's `[proof]` says so, the request asked for proof, the risky
// change alarm flagged the change, or the agent asked. The agent can raise
// the level, never lower it.
namespace proof {

struct Part {
    QString asked;
    QString proof;  // empty: not proved
    QString kind;   // test, command, note, screenshot
    bool operator==(const Part&) const = default;
};

struct Proof {
    QString summary;
    QList<Part> parts;
    bool wantCard = false;
    QDateTime at;  // when Cortland got it
    bool operator==(const Proof&) const = default;
};

// Limits, so one message stays small.
constexpr int kMaxParts = 50;
constexpr int kMaxSummary = 500;
constexpr int kMaxField = 2000;

// Parses what `cortland-ctl proof` reads on stdin. False with `error` saying
// what's wrong (for the agent to fix) on bad input.
bool parse(const QByteArray& json, Proof* out, QString* error);
bool fromJson(const QJsonObject& o, Proof* out, QString* error);
// The same shape back (plus "atMs"), for the protocol and the task file.
QJsonObject toJson(const Proof& p);
// toJson's output read back, without validating; an empty Proof when `o` is.
Proof stored(const QJsonObject& o);

enum class Level { Nothing, Line, Card };
QString levelName(Level level);

// The interface files whose change calls for a card, unless `[proof]` says
// otherwise: the one list.
const QStringList& interfaceGlobs();

// Whether a repository-relative path matches a glob. `*` and `?` stay within
// a path segment, `**` crosses them; a glob without `/` matches the file's
// name in any folder ("*.qml"), one with `/` the whole path ("docs/**").
bool matches(const QString& glob, const QString& path);
bool matchesAny(const QStringList& globs, const QString& path);

// `[proof]` in .cortland/verify.toml (verify::RepoFile::proof).
struct Config {
    QStringList always;  // these files call for a card, whatever `never` says
    QStringList never;   // these don't, even when interfaceGlobs() lists them
    bool operator==(const Config&) const = default;
};
// From the `[proof]` table; entries that aren't strings are skipped.
Config configFrom(const QVariantMap& table);
// The changed files that call for a card under `config`.
QStringList cardFiles(const QStringList& changed, const Config& config);
// Every changed file is one `never` covers (and `always` doesn't): the
// repository turned off cards for this change. `never = ["**"]` turns them
// off for the repository.
bool cardsOff(const QStringList& changed, const Config& config);

// Whether the request (or a worker's part) asks for proof: "show me it
// works", "prove it", "with proof", ... (not a bare "show me").
bool asksForProof(const QString& text);

// A pane's agent began a new turn (`next` is "working", from "done", "idle"
// or no state yet, and its hooks say so): a plain pane's proof from the turn
// before is stale.
bool startsTurn(const QString& previous, const QString& next, bool hookAuthoritative);

// What Cortland knows when a task or turn finishes.
struct Signals {
    QStringList changed;        // repository-relative files changed
    Config config;              // the repository's [proof]
    bool requestAsks = false;   // asksForProof on the request or the worker's part
    bool risky = false;         // the risky change alarm flagged the change
    bool hasProof = false;      // the agent sent proof
    bool agentWantsCard = false;
};
struct Decision {
    Level level = Level::Nothing;
    QStringList why;  // what made it a card, for the row's tooltip and tests
};
Decision decide(const Signals& s);

// The inbox line: the proof's summary, else the report's first line, then the
// checks ("Fixed RSS dates · checks passed").
QString line(const Proof& p, const QString& report, const QString& checks);
// The card's title: "Proof ready", or with none sent "Proof ready — no proof
// sent" (skipping proof never lowers the level).
QString cardTitle(bool proofSent);
// The card for now: the summary, then a line per part ("✓ asked: proof
// (kind)", "✗ asked: not proved").
QString cardText(const Proof& p);

// The mail that asks a worker once for proof.
QString askText();

}  // namespace proof
