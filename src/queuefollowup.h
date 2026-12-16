// A fix item compared, before it's added, with what the queue and the
// default branch already have (docs/queue.md, "Before a fix item is added").
// It goes by the tests that fail and what the spec says of them, never by
// titles: every fix of a phase inherits the phase's. Pure: cortlandd finds
// the facts (daemonqueue_followup.cpp). It decides nothing but whether an
// agent must say more first: it never drops a finding, an item or a draft.
#pragma once

#include "queue.h"

#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

namespace queue {

// Bounds, so a long spec or a busy default branch can't make it slow or long.
constexpr int kFollowUpTests = 8;    // tests and files looked for in git
constexpr int kFollowUpCommits = 5;  // commits found for each

// The tests a spec says fail ("DaemonTests::x", "test_x", or a camelCase name
// in a sentence about tests), in its order. Not what "Checked before it was
// added" lists, which names other items' tests.
QStringList testsIn(const QString& spec);
// An item's: its `tests`, which win, else those in its spec.
QStringList testsOf(const Item& item);
// "DaemonTests::x" and "x" are one test; "ATests::x" and "BTests::x" aren't.
bool sameTest(const QString& a, const QString& b);
// The source files a spec names (repository-relative, tests left out: every
// change touches those).
QStringList sourcesIn(const QString& spec);

struct FollowUp {
    QString fixOf;
    QString fromItem;  // the item its finder works on or reviews, if any
    QString spec;
    QStringList tests;  // as given (--test); empty: those in the spec
    QString distinct;   // why it isn't what was found (--distinct)
    QString uncertain;  // why that can't be told (--uncertain)
};

// A commit the default branch has and the finder's branch doesn't.
struct UpstreamCommit {
    QString commit;
    QString subject;
    QStringList tests;  // the finding's tests it names or changes lines of
    QStringList files;  // the finding's source files it changes
};

enum class FixedIn { Unknown, Branch, Target, Elsewhere };

struct FollowUpFacts {
    QString target;        // "origin/main"
    QString targetCommit;  // empty: not found
    QString branch;        // the finder's branch; empty: not known
    QHash<QString, FixedIn> fixedIn;  // accepted items, by id
    QList<UpstreamCommit> commits;
    QStringList unchecked;  // what couldn't be looked at, and why
};

struct FollowUpCheck {
    bool held = false;  // an agent must narrow it or give its reason first
    QString message;    // what was found and what to do, when there's any
    QString note;       // the spec's "Checked before it was added", or empty
    // {related: [{id, title, state, fix_of?, tests | names, where, summary}],
    //  commits: [{commit, subject, tests?, files?}], new_tests, unchecked}
    QJsonObject json;
};
FollowUpCheck checkFollowUp(const FollowUp& finding, const QList<Item>& items, const FollowUpFacts& facts);

}  // namespace queue
