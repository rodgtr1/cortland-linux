#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <QStringList>

// How an item's work was verified (docs/queue.md, "How it was verified"):
// what Cortland ran, what the reviewer said, what the worker reported, and
// what needs a look before it's accepted. cortlandd builds it once, from what
// the item already has, and puts it on queue_list's and queue_show's items as
// `verification`, so the panel and cortland-ctl say the same. Pure: QtCore and
// JSON only, no git and no files.
namespace queue {

// `item`: the item as queue_list gives it (toJson, with checks_explain when
// it's known); as queue_show does (`whole`), also its report, reviews,
// checks_results and evidence.
// `last`: its last kept check attempt, {} for none, for how many checks passed.
// `reviewMode`: how it's reviewed (reviewModeName), empty when that isn't
// known, and then nothing is said of a review it didn't get.
//
// Returns {summary, exceptions: [text]}, and `whole` also
// groups: [{by: cortland | reviewer | worker | not_shown,
//           lines: [{mark: ok | bad | ask | note, text,
//                    open?: [checks | review | evidence | report],
//                    file?: an evidence file's name}]}].
// What the worker and the reviewer say they ran (queue::parseClaims) are lines
// of their own groups, always a "note"; what they say they didn't show is the
// group `not_shown`.
//
// summary: "5 checks passed · reviewed by Neon · 2 files"; the files only
// when `whole`, as counting them reads the evidence folder. It never says
// again what an exception says. Empty with nothing to say.
// exceptions: always shown, each said once.
QJsonObject verification(const QJsonObject& item, const QJsonObject& last, const QString& reviewMode, bool whole);

// What the person is asked of an item in review that's theirs to decide, in
// words for someone who has never seen the queue; {} while it isn't theirs
// (an agent or its lead has it), or its work isn't finished (stopped, or its
// checks failed with no review). On queue_list's and queue_show's items as
// `ask`. `reviews`: its reviews file, for the reviewer's whole text;
// `pictures`: how many pictures its worker left.
//
// Returns {kind, headline, todo?, said?, why?, full?, more?, pictures?, lead?}:
//   kind      approved, asks (the reviewer left it to the person), send_back,
//             unreviewed, or before (kept from before verdict_given was, so
//             what the reviewer said isn't known)
//   todo      what to do; send_back has none, its feedback is `full`
//   said      asks: the reviewer's own words, after `todo`
//   why       "Why you: …", only when an approval was kept from counting
//   full      the review's whole text, and `more`, what opens it
//   lead      what its lead said of the review, whole
QJsonObject reviewAsk(const QJsonObject& item, const QJsonArray& reviews, int pictures);

// The exception about its checks (failed, not cleared, none in the
// repository); empty without one. It's the first of `exceptions`.
QString checksException(const QJsonObject& item);

// A reviewer's model by its short name: "gemini-4-neon-medium" → "Neon",
// "claude-opus-5-5" → "Opus"; one without a name stays as it is ("gpt-6").
QString modelName(const QString& model);

}  // namespace queue
