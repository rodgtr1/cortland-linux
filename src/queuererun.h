#pragma once

#include "queue.h"

#include <QHash>
#include <QJsonArray>
#include <QJsonValue>
#include <QString>

// A PR's checks that GitHub cancelled or couldn't start (docs/queue.md, "A
// check GitHub stopped"): why, as far as GitHub says, and what came of Re-run
// CI. Such a check keeps the state "fail" (an older window knows no other),
// with `stopped` beside it: "no_runner", with `runner` when the job's labels
// name a system, or "cancelled". And what came of Update branch. Pure:
// cortlandd asks GitHub (daemonqueue_rerun.cpp, daemonqueue_update.cpp).
namespace queue {

// Why GitHub stopped a check's job.
struct StopReason {
    bool noRunner = false;
    QString system;  // macOS | Linux | Windows, from the job's labels; empty when they don't say
    bool operator==(const StopReason&) const = default;
};

// What came of asking GitHub to re-run a job: `error` is why it refused.
struct Rerun {
    qint64 at = 0;
    QString error;
};

// How long a job that was re-run counts as pending while GitHub still answers
// with its old result.
constexpr qint64 kRerunSettlingMs = 5 * 60 * 1000;

// What came of asking GitHub to update the PR's branch (Update branch) when
// it was at `head`: `error` is why it refused.
struct BranchUpdate {
    qint64 at = 0;
    QString head;
    QString error;
};
// The PR with what came of Update branch, while its head is still the one it
// was asked at.
RemotePr withBranchUpdate(RemotePr pr, const BranchUpdate& update);
// GitHub's message in gh api's failure ("gh: <message> (HTTP 422)").
QString updateRefusal(const QString& output);

// The reason, from the job (actions/jobs/<id>) and its annotations
// (check-runs/<id>/annotations). No runner only when an annotation says so
// and no step ran.
StopReason stopReason(const QByteArray& job, const QByteArray& annotations);
// Whether GitHub cancelled this check or couldn't start it.
bool isStopped(const QJsonValue& check);
// The checks with the reasons found, by check URL.
QJsonArray withStopReasons(const QJsonArray& checks, const QHash<QString, StopReason>& reasons);
// The PR with what came of Re-run CI, by check URL: a job GitHub agreed to
// re-run is pending, one it refused says why (`rerun_error`).
RemotePr withReruns(RemotePr pr, const QHash<QString, Rerun>& reruns);
// GitHub's message in gh run rerun's failure ("failed to rerun: run 7 cannot
// be rerun; <message>").
QString rerunRefusal(const QString& output);

}  // namespace queue
