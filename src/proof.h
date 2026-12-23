#pragma once

#include "proofask.h"

#include <QDateTime>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>
#include <QVariantMap>

#include <optional>

// Proof: what an agent shows to say its work works, and how loudly Cortland
// shows it. docs/protocol.md, "proof".
//
// The agent sends it with `cortland-ctl proof`, as JSON on stdin:
//   {
//     "summary": "Fixed the RSS dates",
//     "parts": [
//       {"asked": "dates in RFC 822", "kind": "command", "run": "./feed show 1",
//        "expect": {"contains": ["Tue, 01 Dec 2026"]}},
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
// runProofCommands), and puts its output on the card; a `result` the agent
// sends is ignored. With `"expect": {"exit": 0, "contains": [...], "lacks":
// [...]}` Cortland also judges what came out (parseExpect). A "screenshot"
// part may carry `"steps"`, a short list of what to do in a browser:
// [{"open": "/settings"}, {"click": "text=Save"}, {"type": "Ada", "into":
// "#name"}, {"wait": "text=Saved"}, {"reload": true},
// {"expect": "#name", "value": "Ada"}, {"shot": "Saved"}] (parseSteps).
// Cortland starts the site (`[proof] serve`, answering at `[proof] url`),
// drives a headless Chromium-family browser through them (proofsite.h) and
// puts the screenshots on the card.
// `want` is optional and only "card": the agent asks for a full card.
// Other keys are ignored, so later versions can add some.
//
// Three things are kept apart: where a part's proof comes from (the agent's
// words, or what Cortland ran), what came of running it (Ran), and the
// judgment (evidence()): only an expected result Cortland checked itself and
// that held makes a part "verified". A note, a command that merely exited 0,
// screenshots without an `expect`, or a part left out of the request's
// checklist never do, and the card's verdict (proofcard::verdict) says
// "Works." only when every part is verified and nothing asked for is missing.
//
// Cortland, not the agent, decides the level: nothing (no files changed), an
// inbox line (the default), or a full card when an interface file changed,
// the repository's `[proof]` says so, the request asked for proof, the risky
// change alarm flagged the change, or the agent asked. The agent can raise
// the level, never lower it.
namespace proof {

// One step of a screenshot part (parseSteps).
struct Step {
    QString action;  // open, click, type, wait, shot, reload, expect, gone
    QString value;   // open: a path on the site; click, wait, expect, gone: a
                     // selector; type: the text; shot: the caption
    QString into{};  // type: the field's selector (empty: where the focus is)
    int ms = -1;     // wait: milliseconds, when it's a number rather than a selector
    // expect: what the match must show, beyond being visible: its text
    // contains `text`; a form field's value is exactly `field` (JSON "value").
    std::optional<QString> text{};
    std::optional<QString> field{};
    bool operator==(const Step&) const = default;
};
// A step that checks the page rather than drives it: "expect" and "gone".
bool checks(const Step& step);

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
    QString output{};  // head and tail, with what was cut marked (capOutput)
    QString note;    // why it didn't run, or ran only partly; a failed step's error
    QList<Shot> shots{};  // screenshot parts: what was taken, in order
    int failedStep = -1;  // screenshot parts: the step that failed, from 0
    bool cut = false;     // command parts: `output` lost some of the middle (capOutput)
    // Command parts whose output was cut: what the process printed that was
    // kept, its head and its tail apart, without the "[… cut …]" mark that
    // `output` shows between them. Expected texts are looked for in each
    // (never across the two, nor in the mark); none kept means none found.
    QStringList kept{};
    bool operator==(const Ran&) const = default;
};

// A command part's expected result (`expect`): its exit code, text its
// output must contain, text it must not. Judged by Cortland on the output it
// kept (assertions()).
struct Expect {
    bool set = false;
    int exit = 0;
    QStringList contains;
    QStringList lacks;
    bool operator==(const Expect&) const = default;
};

struct Part {
    QString asked;
    QString proof;  // the agent's own words; empty: it claims none
    QString kind;   // test, command, note, screenshot
    QString run;    // kind "command": what Cortland runs; empty for the rest
    QList<Step> steps;  // kind "screenshot": what Cortland does in the browser
    Ran ran;
    Expect expect;  // kind "command" with `run`: what it must show
    bool operator==(const Part&) const = default;
};

// The judgment on a part, from where its proof came from and what came of
// running it (evidence()):
//   Verified   - Cortland ran it, and an expected result it checked held
//   Observed   - Cortland ran it or took screenshots and nothing failed, but
//                nothing was checked: the person has to look
//   Reported   - the agent's word only (a note, a test it says passes, a
//                command it didn't give Cortland to run)
//   Unverified - no proof at all
//   Failed     - Cortland ran it and it failed, or what it expected didn't hold
//   Blocked    - Cortland couldn't run it (no site, no browser, over the limit,
//                not allowed, restarted)
//   Pending    - running, or waiting for the checks
enum class Evidence { Verified, Observed, Reported, Unverified, Failed, Blocked, Pending };
QString evidenceName(Evidence e);  // "verified", "observed", …
Evidence evidence(const Part& part);
// Whether a part is proved: verified, and nothing less.
bool proved(const Part& part);

// One expected result of a part, for the card: what was expected and how it
// went. `state` "held", "failed", "unknown" (the output it would be in was
// cut), "notRun" or "pending". `counts` is false for one that only repeats
// what the agent put there itself (text that's in the command; a field's
// value or text read back after typing into it, or text that is part of what
// was typed, with no fresh document between: a "reload", or an "open" of
// another page, not just another #fragment): it's shown, but
// it doesn't verify the part. `why` says what was seen instead, or why it
// doesn't count.
struct Assertion {
    QString what;
    QString state;
    bool counts = true;
    QString why;
    bool operator==(const Assertion&) const = default;
};
QList<Assertion> assertions(const Part& part);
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
    // What the person asked for, from the task's request or the worker's part
    // when Cortland got it (requirementsIn): kept apart from the agent's
    // `parts`, so the card can say what's missing. Set by Cortland, never
    // read from the agent.
    QStringList asked;
    QString askedFrom;  // "request", "part", or "" (no checklist: coverage unknown)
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
// A command part's expect: texts in `contains` and `lacks`, each.
constexpr int kMaxExpectTexts = 10;

// A screenshot part's `steps`: a list of objects, each with one of
//   {"open": "/path"}            a path on the site (never another site or a file)
//   {"click": "<selector>"}      clicks the first visible match
//   {"type": "text", "into": "<selector>"}  types into the field (or where the focus is)
//   {"wait": "<selector>"}       until a match is visible; or {"wait": 500}, milliseconds
//   {"shot": "caption"}          a screenshot, captioned
//   {"reload": true}             reloads the page and waits for it to load
//   {"expect": "<selector>"}     checks a match is visible; with "text": "…" that
//                                its shown text contains it (a select's option label),
//                                with "value": "…" that the field's (input, textarea,
//                                select) value is exactly it (polls up to the step's time)
//   {"gone": "<selector>"}       checks nothing visible matches (polls likewise)
// A selector is CSS ("#save", "button.primary") or "text=Save" (the
// smallest visible element whose text is, or else contains, "Save").
// False with `error` saying what's wrong (for the agent to fix).
bool parseSteps(const QJsonValue& value, QList<Step>* out, QString* error);
// The same list back, as the agent wrote it.
QJsonArray stepsToJson(const QList<Step>& steps);
// One step for a line: "open /settings", "click text=Save", "type \"Ada\" into #name",
// "expect #name value \"Ada\"".
QString stepText(const Step& step);
// A command part's `expect`: {"exit": 0..255, "contains": "…" or ["…"],
// "lacks": "…" or ["…"]}, at least one of them. False with `error`.
bool parseExpect(const QJsonValue& value, Expect* out, QString* error);
QJsonObject expectToJson(const Expect& e);
// A command's output for the card: all of it within `cap` bytes, else its
// head and tail (cut at line ends) and a line saying how much was cut.
// `dropped` is what was discarded before (the runner keeps only so much).
QString capOutput(const QByteArray& head, const QByteArray& tail, qint64 dropped, int cap = kMaxCommandOutput);
// The process's own output that capOutput keeps: the head and the tail apart
// (one of them may be empty), or the whole output when nothing is cut.
QList<QByteArray> keptOutput(const QByteArray& head, const QByteArray& tail, qint64 dropped, int cap = kMaxCommandOutput);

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
    QString serve{};  // serve: the command that starts the site, for screenshots and Try it
    QString url{};    // url: where it answers (http or https); empty when not set or not a URL
    int serveTimeout = kDefaultServeTimeout;      // serve_timeout: seconds to wait for `url` to answer
    bool operator==(const Config&) const = default;
};
// From the `[proof]` table; entries that aren't strings are skipped, and
// numbers out of range (timeout 1..3600 s, commands 0..20, serve_timeout
// 1..600 s) keep the default; a `url` that isn't http(s) with a host is dropped.
Config configFrom(const QVariantMap& table);
// The changed files that call for a card under `config`.
QStringList cardFiles(const QStringList& changed, const Config& config);
// Why a card for `changed` has no screenshots, when that's the project's
// setup: interface files changed (cardFiles that are interfaceGlobs, so not
// ones only `always` lists), none were taken, and `[proof]` lacks `serve` or
// `url`.
bool missingSite(const Proof& p, const QStringList& changed, const Config& config);
// Every changed file is one `never` covers (and `always` doesn't): the
// repository turned off cards for this change. `never = ["**"]` turns them
// off for the repository.
bool cardsOff(const QStringList& changed, const Config& config);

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

// What the person asked for, as a checklist: the top-level items of the one
// list (- item, * item, 1. item, - [ ] item) in `text`, outside code blocks.
// Reliable only when there's exactly one such list, of 1 to kMaxParts items;
// prose, or several lists, give none (coverage unknown).
QStringList requirementsIn(const QString& text);
// The person's checklist for a worker's proof. A task's sole worker answers
// for the whole request: its items, then any of the worker's part that aren't
// already there, so a part listing less than the request never drops the
// rest. Another worker: its part's items. `from` gets "request", "part",
// "both" or "" (none: coverage unknown).
QStringList askedFor(const QString& request, const QString& part, bool soleWorker, QString* from = nullptr);
// Whether an agent's `asked` is about `requirement`: it is the requirement
// (ignoring case and punctuation, but not "+" or "#" in a word: "C" isn't
// "C++"), or it has every one of the requirement's words but "the", "a", …,
// however short, and says "not", "never", … alike. Never "most" of its
// words, and never a phrase of it.
bool covers(const QString& asked, const QString& requirement);
// For each item of `asked`, the parts that cover it. Conservative: a part
// that is an item covers only that item, not another it contains or shares
// words with ("Cancel must not save settings" leaves "Save settings"
// missing), and a match that fits more than one item (two items that read
// the same, or a partial match of several) covers none.
QList<QList<int>> coverage(const QStringList& asked, const QList<Part>& parts);

// The inbox line: the proof's summary, else the report's first line, then the
// checks ("Fixed RSS dates · checks passed").
QString line(const Proof& p, const QString& report, const QString& checks);
// The card's title: "Proof ready", or with none sent "Proof ready — no proof
// sent" (skipping proof never lowers the level).
QString cardTitle(bool proofSent);
// The card for now: the summary, then a line per part with its judgment
// ("✓ asked: proof (test) — verified", "✗ asked: not proved"); a command
// part Cortland ran shows "$ command → exit 0" (or what came of it); then
// what was asked for and is covered by no part.
QString cardText(const Proof& p);
// A judgment for a line: "verified", "seen, not checked", "the agent's word", …
QString evidenceText(Evidence e);
// Its mark on a line: ✓ verified, ~ observed or reported, … pending, ✗ the rest.
QString markOf(Evidence e);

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
// Whether two proofs are the same one, as sent: the same `at` and the same
// things for Cortland to run, whatever came of them.
bool sameProof(const Proof& a, const Proof& b);
// `again`'s results (it was run again from the card) onto `p`. False, with
// nothing changed, when it isn't the same proof (sameProof).
bool takeResults(Proof* p, const Proof& again);
// For the task log: "Run again from the proof card.", then ranLog and shotLog.
QString againLog(const Proof& p);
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

// For the agent as it sends proof (cortland-ctl prints them): each part
// that can't be verified however it runs, and why ("a note is your word
// only", "no expect", "no expect or gone step", …). Empty when every part
// that has proof could be.
QStringList hints(const Proof& p);

// What a supervising agent reads of a worker's proof (`workers[].proof` in
// `task_status`): the same judgments the card shows, as data. With `asked`
// and `askedFrom` set (as the card's row sets them):
//   {summary, at (ISO 8601), atMs, site?, outcome, counts: {parts, verified,
//    observed, reported, unverified, failed, blocked, pending, missing},
//    coverage ("known"/"unknown"), asked_from, asked: [{requirement, state
//    (verified|weak|missing), parts: [i]}], parts: [{asked, kind, source
//    ("agent"/"cortland"), claim, run?, steps?, expect?, outcome
//    (evidenceName), state? (Ran::state), status? (ranText), exit_code?,
//    duration_ms?, error?, failed_step?, assertions: [{what, state, counts,
//    why}], output?, cut?, shots?: [{label, path, failure}], covers: [i]}]}
// `outcome` is "failed" (a part failed), "pending" (one still runs),
// "verified" (every part verified, a checklist known and none of it left
// out), else "needs_a_look": with `coverage` "unknown" nothing says the parts
// are everything asked, so all of them verified is still "needs_a_look". The checks aren't in it: they're the checkout's.
QJsonObject results(const Proof& p);

// A task worker's stored proof (proof::toJson) as results(), with the
// person's checklist from the task (askedFor: its request, the worker's part,
// and whether it is the task's sole worker), as the card has it.
QJsonObject workerResults(const QJsonObject& stored, const QString& request, const QString& part, bool soleWorker);

// What makes good proof, in a few sentences: part of a worker's brief
// (taskboard::brief) and of askText. cortland-panes/SKILL.md says the same.
QString rulesText();
// The mail that asks a worker once for proof.
QString askText();
// Why `cortland-ctl proof` is refused from a queue item's worker or reviewer
// (taskboard::isQueueTask): the queue shows their work, not proof.
QString queueRefusalText();

}  // namespace proof
