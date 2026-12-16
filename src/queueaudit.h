#pragma once

#include "queue.h"

#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

#include <functional>
#include <optional>

// The landed-work audit (docs/queue.md, "Landed work"): whether every
// accepted revision in a stack, a loose item or the whole queue reached
// origin's default branch, at one named commit of it. It goes through the
// item files themselves, never the cards or tracks, so what was dismissed, is
// under Past runs or hangs under a dropped fix is there too. Read-only, and
// about integration history: a later revert isn't looked for.
// Pure: cortlandd gathers the facts (daemonqueue_audit.cpp); the words for a
// terminal are queuenext.h's auditText.
namespace queue {

struct AuditFacts {
    QString localDefault;   // the default branch as this repository has it
    QString defaultBranch;  // as origin says now (its HEAD); empty: it didn't say
    RemoteHeads heads;      // origin's branches, asked for this audit
    // The default branch's commit on origin, asked again once everything else
    // was: the audit holds for one commit only. Empty: it couldn't be asked.
    QString targetAfter;
    bool targetHere = false;    // this repository has the default branch's commit
    bool shallow = false;       // its history is cut short: an absence proves nothing
    bool queueMoved = false;    // an item changed while the audit ran
    QHash<QString, RemotePr> prs;     // recorded PR URL → GitHub's answer
    QHash<QString, QString> before;   // merge commit → its first parent: its base before the merge
    QList<Stack> stacks;        // every stack file that could be read
    QStringList errors;         // files that couldn't be
    qint64 now = 0;
    qint64 freshMs = kIntegrationFreshMs;
    // Whether commit `a` is in commit `b`; nullopt when one isn't here.
    std::function<std::optional<bool>(const QString& a, const QString& b)> contains;
    // Whether each commit between `base` (may be empty) and `commit` has a
    // copy, by patch, in the default branch: rebased or cherry-picked there.
    std::function<bool(const QString& commit, const QString& base)> copied;
};

// The unit ("s…" or "q…") an audit of `id` covers: a stack's id as it is, an
// item's stack or loose item (the item itself when that can't be told).
// Empty: the queue has no such stack or item.
QString auditUnit(const QString& id, const QList<Item>& items, const QList<Stack>& stacks);
// The PR URLs recorded for `unit` (empty: for every unit), each once.
QStringList auditPrUrls(const QString& unit, const QList<Item>& items, const QList<Stack>& stacks);

// The audit of `unit` (auditUnit; empty: the whole queue): docs/protocol.md,
// "queue_audit". `all_clear` only when every accepted revision is proved to be
// in the default branch, nothing is unresolved, and no evidence is missing,
// stale or contradictory.
QJsonObject audit(const QString& unit, const QList<Item>& items, const AuditFacts& facts);

}  // namespace queue
