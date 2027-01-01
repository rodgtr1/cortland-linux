#pragma once

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

#include "queue.h"
#include "queuenext.h"
#include "taskboard.h"

// An item's steps in order, each with how long it took (docs/queue.md, "The
// timeline"): the worker's turns, checks, reviews, questions, waits, restarts
// and stops. cortlandd builds the list here, once, from what's on disk, and
// queue_show returns it as `timeline`; queue_list's items carry its current
// step as `step`. The panel, cortland-ctl and Cortland for Mac all say it
// from that, so they tell the same story.
//
// The times come from reports/<id>.timeline.jsonl, a line each time the item
// moves on (saveItem writes it), so they survive a restart. For what happened
// before that file, from the task's log and the kept checks and reviews. A
// time nothing recorded is left out, never guessed.
namespace queue {

// ---- The journal ----

QString timelinePath(const QString& dir, const QString& id);
// Where the item is now, as a line of its journal has it: {state, with?
// (agent, lead, you), kind?, task?, worker?, reviewer?, report?, reason?}.
QJsonObject timelineMark(const Item& it);
// Adds a line if the item moved on since the last one (saveItem and
// createItem call it). Nothing for a draft that never was anything else.
void noteTimeline(const QString& dir, const Item& it);
// Adds something that happened within a step: {event: "checks_started"} (they
// got their slot), "checks_held" (no window to run them in), "review_held"
// (no window to show its reviewer), "review_started" (it has one), "waited"
// (its worker's own checks waited for a slot, from `from` to `at`), or
// "tests" (its worker ran tests itself, from `from` to `at`; `unknown`: until
// when can't be told).
void noteTimelineEvent(const QString& dir, const QString& id, QJsonObject event);
QList<QJsonObject> loadTimeline(const QString& dir, const QString& id);

// ---- The timeline ----

// What a timeline is built from.
struct TimelineRecords {
    QList<QJsonObject> journal;
    QList<QJsonObject> attempts;    // loadAttempts
    QJsonArray reviews, answers;    // reports/<id>.reviews.json, .answers.json
    QList<taskboard::Task> tasks;   // its runs' tasks, oldest first
    QList<Item> after;              // the items it's after
};
// Reads them. `known`: tasks in memory, newer than their files. `deep`: an
// older item's earlier runs are looked for in the tasks folder too.
TimelineRecords timelineRecords(const QString& dir, const Item& it, const QList<Item>& items,
                                const QHash<QString, taskboard::Task>& known, bool deep);

// What only cortlandd knows, now.
struct TimelineLive {
    bool waitsForSlot = false;    // its checks wait for a checks slot
    bool waitsForWindow = false;  // … or for a window
    bool reviewWaitsForWindow = false;  // its review waits for a window to show its reviewer
    QJsonObject doing;            // what its worker is doing: {text, since} (agentactivity.h)
    bool doingOnRow = false;      // that's tests or a build: `now` says it too
    qint64 ownWaitMs = 0;         // since when its worker's own checks wait for one; 0: they don't
    qint64 ownRunMs = 0;          // since when its worker's own checks run; 0: they don't
    QJsonObject progress;         // how far the checks that run are: {passed, failed, total}, {} when not known
};

// {headline, round, began?, ended?, total_ms?, now?, steps: [step…]}, or {}
// for an item that never started and waits for nothing.
//
// `now`, the current step (none once it's done or dropped):
//   {text, round, since?, less_ms?, began?, progress?}: it has gone on for
//   now - since - less_ms, and the whole item for now - began. `progress`,
//   {passed, failed, total}, while checks run and that's known.
// A step: {key, state, text, ms?, at?, reason?, body?, checks?, who?, note?}
//   state   done, failed (sent back, failed, stopped), wait, now or next
//   ms      how long it took; absent when that wasn't recorded
//   since, less_ms   on the step going on now, as in `now`
//   worker  true on the one going on now when its worker is at it; `doing`,
//           {text, since}, is then what it's doing, if its agent says, or
//           its own checks while they run
//   tests_ms  how much of a worker's turn it ran tests, from a minute on;
//           absent when that isn't known
//   reason  why, in a line; body: the whole text (feedback, report, question
//           and answer), Markdown
//   checks  [{name, state, ms?}]
// or a fold of earlier ones: {key, state: "fold", text, ms?, steps}.
QJsonObject timeline(const Item& it, const TimelineRecords& records, const TimelineLive& live, qint64 nowMs);

// ---- Its words ----

// Checks that run: the queue's own, and what a worker is doing while its own do.
QString checksRunText();
// The step going on while a worker's own run.
QString ownChecksRunText();
QString checksWaitText();  // "Waiting for a checks slot"
// The first sentence of a text, without its markup, in one line of at most
// `max` characters.
QString firstSentence(const QString& text, int max = 180);

}  // namespace queue
