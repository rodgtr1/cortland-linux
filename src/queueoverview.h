#pragma once

#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

#include <functional>

#include "queue.h"

// One repository in queue_overview (docs/queue.md, "Every repository"): what's
// open there and what needs the person, from its queue's files alone. No git
// and no network: what those know of accepted work comes in as `facts`, as
// cortlandd last looked. Reads files, so off the event loop.
namespace queue {

// A stack, or a loose item with its fixes, whose accepted work goes out as one
// PR.
struct OverviewUnit {
    QString id;
    QString title;
    bool loose = false;
    QString prUrl;
    StackReady ready;
    QStringList phases;  // a stack's, in order
    // What its facts are for: the branch, the accepted commit, the PR and
    // what's on it, and whether all of it is accepted. Facts with another key
    // say nothing of it as it is now.
    QString key() const;
};
QList<OverviewUnit> overviewUnits(const QString& dir, const QList<Item>& items);

// What's known of the units: {unit: {key, gone? (merged, or its branch is
// gone: no card), merged?, status, next_action, waits?, pr?: {url, number?,
// state?, checks?}, view?, at?, known?: {view, at?}, error?}}, status and
// next_action being the integration view's.
// `view`: a unit's integration view; `settled`: a loose one with no card.
// The view is kept for its next step, unless it's merged. When an open PR's only
// says to ask again (GitHub or origin can't be asked, or wasn't yet), `known`
// is the last one that said more, from `was` (the unit's fact before), and
// when that was so. `asked`: this cortlandd has asked about the PR; `seenMs`:
// when origin and GitHub last both answered, 0 for never.
QJsonObject overviewFact(const OverviewUnit& unit, const QJsonObject& view, bool merged, bool settled,
                         const QJsonObject& was = {}, bool asked = true, qint64 seenMs = 0);

struct OverviewIn {
    QList<Item> items;
    QStringList errors;  // items that couldn't be read
    QJsonObject facts;
    // What an open item's worker is at (queuetimeline.h's `now`), or {}.
    std::function<QJsonObject(const Item&)> step;
    // The PR as last known, {url, number, state?, checks?, checked_at?}, or {}.
    std::function<QJsonObject(const QString& url)> pr;
    qint64 nowMs = 0;
};
struct OverviewRepo {
    // {needs_you, items, ready?, prs?, proposals?, errors?} (docs/protocol.md,
    // queue_overview).
    QJsonObject json;
    bool open = false;     // it belongs on the list: something is open (a PR too), or needs the person
    QStringList unknown;   // accepted units, or ones with a PR, with no facts as they are now: not counted until looked at
};
OverviewRepo overviewRepo(const QString& dir, const OverviewIn& in);

// A name for each repository: its folder's, with as many of the folders above
// it as it takes to tell it from the others ("work/api", "home/api").
QHash<QString, QString> repoLabels(const QStringList& roots);

}  // namespace queue
