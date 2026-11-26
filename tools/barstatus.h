#pragma once

#include <QJsonObject>

// `cortland-ctl status`: the app's status_summary as one line of
// Waybar-style JSON, for the Omarchy bar widget and Waybar's custom
// modules (which read the same shape). A Linux addition.
//
//   text      "●1 ◐2": needing you (an agent waiting for input or an edit
//             waiting for review), then working; empty when neither
//   alt/class "attention" | "working" | "done" | "idle" | "off"
//   tooltip   one line per agent and the waiting edits
//   working, attention, ready, done, failed, approvals: the counts
namespace barstatus {

// `summary` is status_summary's result; nullptr-like (empty) with
// `running` false when Cortland isn't running.
QJsonObject render(const QJsonObject& summary, bool running);

} // namespace barstatus
