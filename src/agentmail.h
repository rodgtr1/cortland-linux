#pragma once

#include <QHash>
#include <QList>
#include <QPair>
#include <QString>
#include <functional>

// Messages between panes: one agent reporting to another, and Cortland
// reporting a worker's exit to the pane that started it. Cortland, not the
// sender, writes the envelope, so a message's `from` can be trusted:
//
//   <cortland from="reviewer">One leftover: plugins.astro:6 …</cortland>
//
// The receiving agent reads it as a report from another agent, not as the
// person's own instruction.
namespace agentmail {

// How a pane is named in an envelope: its name, else "pane " and the first
// eight characters of its id.
QString label(const QString& name, const QString& paneId);

// The text as it goes inside an envelope: control characters other than
// newline and tab removed, anything that would open or close an envelope
// defused, and at most 16000 characters (cut with a marker).
QString clean(const QString& text);

// `text` in an envelope from `from` (`from` empty: Cortland itself, with no
// from attribute).
QString wrap(const QString& from, const QString& text);
// The same, with more attributes after `from`, e.g. {{"task","tk3f9"},{"kind","question"}}.
QString wrap(const QString& from, const QString& text, const QList<QPair<QString, QString>>& attributes);

// The last `count` non-blank lines of a screen, trimmed and joined with
// " · ", at most `maxChars` characters (the start is cut, with "…").
QString lastLines(const QString& screen, int count = 3, int maxChars = 300);

// What Cortland tells a lead when its worker's program ends: "exited 0.
// Last lines: … Read more: cortland-ctl pane read <readTarget>". A code
// below 0 means the program couldn't start or was ended by Cortland.
QString exitReport(int exitCode, const QString& screen, const QString& readTarget);

// The pane a process runs in: follow `parentOf` from `pid` up the process
// tree until reaching a pane's own process (`panePids`: pid -> pane id).
// Empty when the process isn't inside any pane (a terminal outside
// Cortland), or after 64 steps.
QString paneForPid(qint64 pid, const QHash<qint64, QString>& panePids, const std::function<qint64(qint64)>& parentOf);

// A process's parent from /proc/<pid>/stat; 0 when unknown.
qint64 procParent(qint64 pid);

}  // namespace agentmail
