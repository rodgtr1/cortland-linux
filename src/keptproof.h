#pragma once

#include "proof.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

namespace taskboard {
struct Task;
struct Worker;
}  // namespace taskboard

// Finished proof, kept once its pane closes (protocol.md, "Kept proof"). A
// lead often accepts a worker and closes its pane seconds after it reports:
// its inbox row, and with it the way to the proof card, would go with the
// pane. What the row needed is kept here instead, newest first, until the
// person dismisses it, at most kMax of them. cortlandd keeps the list and
// sends it to every window; a window without cortlandd keeps its own.
namespace keptproof {

constexpr int kMax = 20;

// The closed pane, as its session or view knew it.
struct Pane {
    QString paneId;
    QString name;      // its pane name (--name), or empty
    QString root;      // its checkout: repository root, else its directory
    QString branch;
    qint64 closedAtMs = 0;
    QStringList changed;  // a plain pane's last turn's files, when known
    QString checksText;   // agentinbox::checksText of its checks, or empty
    QString agent;        // the agent that ran in it (agentName), or empty
    QString tab;          // the title of the tab it was in, or empty
};

// Which agent runs in a pane, as its command's name ("claude", "opencode"):
// from the conversation log it reported, else the program in the foreground
// there, else what the pane was opened to run. Empty when none of them tells.
QString agentName(const QString& logPath, const QString& program, const QStringList& argv);

// The entry for a task's worker whose pane closed, or empty when there's
// nothing to keep: a queue task's worker or reviewer (the queue panel shows
// their work), one still at work or not yet looked at, and one that sent no
// proof unless Cortland called for a card anyway. `config` is the
// checkout's [proof].
QJsonObject fromWorker(const taskboard::Task& task, const taskboard::Worker& worker, const Pane& pane,
                       const proof::Config& config);
// The entry for a pane that isn't a worker, from the proof it sent (stored,
// proof::toJson), or empty when it sent none.
QJsonObject fromPane(const QJsonObject& proof, const Pane& pane);

// What an entry's inbox row and card are decided from.
struct Facts {
    proof::Proof sent;
    proof::Signals sig;  // all but config and risky
    QString report;
};
Facts facts(const QJsonObject& entry);

// Where an entry came from, in words. A task's worker: the task's title, or
// its id. Another pane: its agent and its tab ("Claude · tab Fix feeds"), as
// far as the entry says; empty for one saved before they were recorded.
QString from(const QJsonObject& entry);
// An entry's name on its lead's row: "impl · Move the button".
QString label(const QJsonObject& entry);

// Adds `entry` first, in place of one with its id, and drops the oldest past
// kMax. False for an empty entry.
bool add(QList<QJsonObject>* list, const QJsonObject& entry);
// A pane's proof was run again (proofagain.h): the entries that keep that
// proof get its new results. False when none does.
bool takeResults(QList<QJsonObject>* list, const QString& paneId, const proof::Proof& again);
// Drops the entry with `id`; false when there's none.
bool dismiss(QList<QJsonObject>* list, const QString& id);
QJsonArray toJson(const QList<QJsonObject>& list);
// At most kMax, entries without an id left out.
QList<QJsonObject> fromJson(const QJsonArray& array);

}  // namespace keptproof
