#pragma once

#include <QList>
#include <QString>
#include <QStringList>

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
    bool exited = false;  // its process has ended (the pane may still be on screen)
};

// The short id people use for a pane, as shown on its tab or header without
// the "#": the last 3 characters of its id, longer only when another id in
// `allIds` ends the same way (panes saved before short ids existed).
QString shortId(const QString& id, const QStringList& allIds);

// A new pane id: a random UUID whose last 3 characters are digits that no id
// in `taken` ends with, so its short id is 3 digits and unique ("482").
QString newPaneId(const QStringList& taken);

// A name as it will be stored: trimmed, at most 64 characters, no control
// characters, not shaped like a pane id or a short id ("#482", "482"), not
// reserved (below). Empty clears a name. Sets `error` and returns a null
// string when `raw` can't be a name.
QString normalized(const QString& raw, QString* error);

// A label Cortland itself puts in a message's `from`: "the person", "Cortland"
// or "outside Cortland", in any case and with any run of spaces between words.
bool isReserved(const QString& name);

// `name`, or empty when it's reserved: a pane given the name before it was
// reserved goes by its short id instead.
QString unlessReserved(const QString& name);

// The pane `target` refers to, in this order:
//   1. a pane id (any case);
//   2. a task worker's id ("tk3f9.2"), ignoring case;
//   3. a short id, with or without its "#" ("482", "#482");
//   4. a pane's name, ignoring case;
//   5. a tab's title, ignoring case, when that tab has exactly one pane.
// A short id and a name that pick different panes is an error, not a guess.
// Returns the pane id, or an empty string with `error` saying why: nothing
// matched, several panes matched, or the tab is split (the error lists its
// panes so the caller can pick one).
QString resolve(const QString& target, const QList<Pane>& panes, QString* error);

// The pane, other than `exceptId`, that holds `name` (ignoring case), or an
// empty string. A pane whose process has exited holds no name, nor does
// `replaces` (the pane a new one stands in for, such as a queue item's
// previous worker): a new pane takes the name over from them, and the caller
// clears it there (staleHolders). The app and cortlandd both ask this, so they
// agree on what holds a name.
QString holderOf(const QString& name, const QList<Pane>& panes, const QString& exceptId = {},
                 const QString& replaces = {});

// The panes, other than `exceptId`, named `name` that don't hold it: exited,
// or `replaces`. Whoever gives the name to another pane clears it on these.
QStringList staleHolders(const QString& name, const QList<Pane>& panes, const QString& exceptId = {},
                         const QString& replaces = {});

// "Another pane is already named "qq67d" (#482)": why `name` can't be given,
// with the holder's short id so it can be found.
QString takenMessage(const QString& name, const QString& holderId, const QList<Pane>& panes);

}  // namespace panenames
