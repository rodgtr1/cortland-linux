#pragma once

#include <QList>
#include <QString>

// Pane names, and finding a pane by name. Every control-socket request that
// targets a pane takes a pane id, or in its place a pane's name or a tab's
// title (a Linux addition; the Mac takes ids only).
namespace panenames {

struct Pane {
    QString id;        // the pane's UUID, lowercase
    QString name;      // empty when unnamed
    QString tabId;
    QString tabTitle;  // the title the tab strip shows
    QString alias;     // a task worker's id ("tk3f9.2"), checked before names
};

// A name as it will be stored: trimmed, at most 64 characters, no control
// characters, not shaped like a pane id. Empty clears a name. Sets `error`
// and returns a null string when `raw` can't be a name.
QString normalized(const QString& raw, QString* error);

// The pane `target` refers to, in this order:
//   1. a pane id (any case);
//   2. a task worker's id ("tk3f9.2"), ignoring case;
//   2. a pane's name, ignoring case;
//   3. a tab's title, ignoring case, when that tab has exactly one pane.
// Returns the pane id, or an empty string with `error` saying why: nothing
// matched, several panes matched, or the tab is split (the error lists its
// panes so the caller can pick one).
QString resolve(const QString& target, const QList<Pane>& panes, QString* error);

// The pane, other than `exceptId`, already named `name` (ignoring case), or
// an empty string.
QString holderOf(const QString& name, const QList<Pane>& panes, const QString& exceptId = {});

}  // namespace panenames
