#pragma once

#include <QDateTime>
#include <QJsonArray>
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
// "screenshot" ("note" when left out).
// A "command" part may carry `"run": "<shell command>"`: Cortland runs it
// itself in the agent's checkout, as the checks run (VerifyModel::
// runProofCommands), and the part is proved only when it exits 0. Its
// output goes on the card under the part; a `result` the agent sends is
// ignored. A command part without `run` is the agent's word, as any other
// part. A "screenshot" part may carry `"steps"`, a short list of what to do
// in a browser: [{"open": "/settings"}, {"click": "text=Save"},
// {"type": "Ada", "into": "#name"}, {"wait": "text=Saved"}, {"shot": "Saved"}]
// (parseSteps). Cortland starts the site (`[proof] serve`, answering at
// `[proof] url`), drives a headless Chromium-family browser through them
// (proofsite.h) and puts the screenshots on the card; the part is proved
// only when every step worked. Without `steps` it is the agent's word.
// `want` is optional and only "card": the agent asks for a full card.
// Other keys are ignored, so later versions can add some.
//
// Cortland, not the agent, decides the level: nothing (no files changed), an
// inbox line (the default), or a full card when an interface file changed,
// the repository's `[proof]` says so, the request asked for proof, the risky
// change alarm flagged the change, or the agent asked. The agent can raise
// the level, never lower it.
namespace proof {

// One step of a screenshot part (parseSteps).
struct Step {
    QString action;  // open, click, type, wait, shot
    QString value;   // open: a path on the site; click, wait: a selector;
                     // type: the text; shot: the caption
    QString into;    // type: the field's selector (empty: where the focus is)
    int ms = -1;     // wait: milliseconds, when it's a number rather than a selector
    bool operator==(const Step&) const = default;
};

// A screenshot Cortland took, saved as a PNG.
struct Shot {
    QString label;
    QString path;
    bool failure = false;  // taken when a step failed, of the page as it was
    bool operator==(const Shot&) const = default;
};

// What came of running a command part's `run`, or a screenshot part's steps.
struct Ran {
    // "" (not run yet), "waiting" (a command part, until the checkout's
    // checks finish), "running", "passed", "failed", "timedOut",
    // "skipped" (over the limit of commands), "error" (couldn't run: `note`).
    QString state;
    int exitCode = -1;
    qint64 durationMs = 0;
    int timeoutSeconds = 0;  // the limit it ran under
    QString output;  // head and tail, with what was cut marked (capOutput)
    QString note;    // why it didn't run, or ran only partly; a failed step's error
    QList<Shot> shots;    // screenshot parts: what was taken, in order
    int failedStep = -1;  // screenshot parts: the step that failed, from 0
    bool operator==(const Ran&) const = default;
};

struct Part {
    QString asked;
    QString proof;  // empty: not proved
    QString kind;   // test, command, note, screenshot
    QString run;    // kind "command": what Cortland runs; empty for the rest
    QList<Step> steps;  // kind "screenshot": what Cortland does in the browser
    Ran ran;
    bool operator==(const Part&) const = default;
};
// Whether a part is proved: a command Cortland ran that passed, or any
// other part with proof.
bool proved(const Part& part);
// A command part Cortland runs.
inline bool runs(const Part& part) { return !part.run.isEmpty(); }
// A screenshot part whose steps Cortland runs.
inline bool shoots(const Part& part) { return !part.steps.isEmpty(); }

struct Proof {
    QString summary;
    QList<Part> parts;
    bool wantCard = false;
    QDateTime at;  // when Cortland got it
    // The agent's checkout has a site ([proof] serve and url) when Cortland
    // got it: its url, for Try it on the card. Set by Cortland, never read
    // from the agent.
    QString site;
    bool operator==(const Proof&) const = default;
};

// Limits, so one message stays small.
constexpr int kMaxParts = 50;
constexpr int kMaxSummary = 500;
constexpr int kMaxField = 2000;
// Output kept from a command part: its first and last half of this many
// bytes, with what's between cut and marked.
constexpr int kMaxCommandOutput = 16 * 1024;
// [proof] defaults: seconds per command, and commands run per proof.
constexpr int kDefaultCommandTimeout = 60;
constexpr int kDefaultMaxCommands = 5;
// Screenshot parts: steps in one, parts Cortland runs per proof, how long it
// waits for the site to answer ([proof] serve_timeout), how long one step may
// take, and the longest a numeric wait may be.
constexpr int kMaxSteps = 30;
constexpr int kMaxShotParts = 5;
constexpr int kMaxStepText = 500;
constexpr int kDefaultServeTimeout = 60;
constexpr int kStepTimeoutMs = 10000;
constexpr int kMaxWaitMs = 10000;

// A screenshot part's `steps`: a list of objects, each with one of
//   {"open": "/path"}            a path on the site (never another site or a file)
//   {"click": "<selector>"}      clicks the first visible match
//   {"type": "text", "into": "<selector>"}  types into the field (or where the focus is)
//   {"wait": "<selector>"}       until a match is visible; or {"wait": 500}, milliseconds
//   {"shot": "caption"}          a screenshot, captioned
// A selector is CSS ("#save", "button.primary") or "text=Save" (the
// smallest visible element whose text is, or else contains, "Save").
// False with `error` saying what's wrong (for the agent to fix).
bool parseSteps(const QJsonValue& value, QList<Step>* out, QString* error);
// The same list back, as the agent wrote it.
QJsonArray stepsToJson(const QList<Step>& steps);
// One step for a line: "open /settings", "click text=Save", "type \"Ada\" into #name".
QString stepText(const Step& step);
// A command's output for the card: all of it within `cap` bytes, else its
// head and tail (cut at line ends) and a line saying how much was cut.
// `dropped` is what was discarded before (the runner keeps only so much).
QString capOutput(const QByteArray& head, const QByteArray& tail, qint64 dropped, int cap = kMaxCommandOutput);

// A Ran as toJson keeps it (a part's "result"), and back.
QJsonObject ranToJson(const Ran& r);
Ran ranFromJson(const QJsonObject& o);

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
    int commandTimeout = kDefaultCommandTimeout;  // command_timeout, seconds per command part
    int maxCommands = kDefaultMaxCommands;        // max_commands, run per proof; the rest are skipped
    QString serve;  // serve: the command that starts the site, for screenshots and Try it
    QString url;    // url: where it answers (http or https); empty when not set or not a URL
    int serveTimeout = kDefaultServeTimeout;      // serve_timeout: seconds to wait for `url` to answer
    bool operator==(const Config&) const = default;
};
// From the `[proof]` table; entries that aren't strings are skipped, and
// numbers out of range (timeout 1..3600 s, commands 0..20, serve_timeout
// 1..600 s) keep the default; a `url` that isn't http(s) with a host is dropped.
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
// before is stale. "Hooks" includes agents that print their status as OSC 666
// on their own terminal (Pi, agy): a token from the pane output makes the
// detector hook-authoritative too. Text heuristics never start a turn.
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
// (kind)", "✗ asked: not proved"); a command part Cortland ran shows
// "$ command → exit 0" (or what came of it).
QString cardText(const Proof& p);

// What came of a command part, for a line: "passed", "exit 2", "timed out
// after 60 s", "not run: …", "waiting for the checks", "running".
QString ranText(const Part& part);

// Before a proof's commands run: the first `config.maxCommands` command
// parts with `run` become "running" (under config.commandTimeout), the rest
// "skipped". Returns the commands to run, in order.
QStringList prepareCommands(Proof* p, const Config& config);
// How many parts prepareCommands skipped.
int skippedCommands(const Proof& p);
// Whether a part Cortland runs hasn't finished: "running" or "waiting".
bool pending(const Part& part);
// The commands wait while the checkout's checks run (`waiting`), and start
// when they finish: the parts prepareCommands made "running" become
// "waiting", or back. False when no part changed.
bool setWaiting(Proof* p, bool waiting);
// What ran, in prepareCommands' order, onto the parts still pending.
void applyRan(Proof* p, const QList<Ran>& results);
// Cortland restarted (cortlandd) while the proof's commands or screenshots
// were pending: they never finish, so they become "error", not run, with
// `why` (restartedText() when empty). False when nothing was pending.
bool abandonRuns(Proof* p, const QString& why = {});
QString restartedText();
// cortlandd had a window run a pane's commands (where its checks run), and
// the window went before answering.
QString windowGoneText();
// For the task log once they've run: "Ran its commands: ✓ $ make test → exit 0 …".
QString ranLog(const Proof& p);

// Before a proof's screenshots are taken (and for every proof: it sets
// `site`): the first kMaxShotParts screenshot
// parts with steps become "running", the rest "skipped"; with no `serve` or
// `url` in `config`, all of them "error", saying so. Returns the steps of
// the ones to run, in order.
QList<QList<Step>> prepareShots(Proof* p, const Config& config);
// The site can't start (its verify.toml isn't allowed yet): the parts
// prepareShots made "running" become "error" with `why`, and `site` is cleared
// (no Try it).
void refuseShots(Proof* p, const QString& why);
// Why: the repository's verify.toml (and so its [proof] serve) isn't allowed.
QString siteNotAllowedText();
// What was taken, in prepareShots' order, onto the parts still "running".
// Refused as not allowed (looked up after the proof came in), `site` is
// cleared too.
void applyShots(Proof* p, const QList<Ran>& results);
// For the task log: "Took the proof's screenshots: ✓ Saves settings → 2 screenshots …".
QString shotLog(const Proof& p);
// Where screenshots go: $XDG_CACHE_HOME/cortland/proof-shots (~/.cache when unset).
QString shotsDirectory();

// The mail that asks a worker once for proof.
QString askText();
// Why `cortland-ctl proof` is refused from a queue item's worker or reviewer
// (taskboard::isQueueTask): the queue shows their work, not proof.
QString queueRefusalText();

}  // namespace proof
