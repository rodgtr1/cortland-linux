#pragma once

#include <QString>
#include <QVariantList>

// The Agents inbox (MASTER-PLAN item 2): one row per agent session, in a
// pane or headless, sorted by what needs the person.
namespace agentinbox {

// Most urgent first.
enum Bucket {
    Asking = 0,    // the agent stopped for input
    Approval = 1,  // an edit of its waits for review
    Failed = 2,    // it exited non-zero, or a command failed unseen
    Done = 3,      // finished its turn, reported, or exited cleanly
    Working = 4,
    Quiet = 5,     // started, no state reported yet
};

// `state`: the agent state (ready, working, done, idle); `exitCode` is only
// read when `exited`.
Bucket bucketFor(const QString& state, bool approvalWaiting, bool commandFailed, bool exited, int exitCode);
QString bucketName(Bucket b);

// Sorts rows (maps with "bucket" and "sinceSeconds") by bucket, then the
// longest waiting first; rows that tie keep their order.
void sort(QVariantList& rows);

// How many rows need the person: asking or failed, except rows with
// "approvalWaiting" (the approval itself is counted).
int needsYou(const QVariantList& rows);

}  // namespace agentinbox
