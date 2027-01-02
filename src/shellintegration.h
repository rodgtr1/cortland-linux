#pragma once

#include <QString>
#include <QStringList>

// Cortland's shell integration: scripts that report the working directory
// (OSC 7) and prompt and command marks (OSC 133), and the claude/codex
// wrappers that apply the approval mode (docs/protocol.md §8).
//
// Unlike the Mac app, which appends a line to ~/.zshrc, the scripts are
// injected when a pane starts its shell, so no rc file is ever edited: bash
// gets an --rcfile that sources ~/.bashrc first, and zsh a ZDOTDIR whose
// .zshenv hands control back to the user's own files.
namespace shellintegration {

QString baseDirectory(); // ~/.config/cortland by default; overridable for remote installs
void setBaseDirectory(const QString& dir);

// When enabled (remote-managed cortlandd only), shell integration prepends
// CORTLAND_SHIM_DIR to PATH and shims inject per-launch agent hooks from
// <baseDirectory>/agents/ pointing at helpers in `helperDir`.
bool remoteManagedMode();
void setRemoteManagedMode(bool on, const QString& helperDir = {});

QString directory();       // <baseDirectory>/shell-integration
QString shimDirectory();   // <baseDirectory>/shims
QString agentsDirectory(); // <baseDirectory>/agents
// In directory(): what sandboxed panes run in place of xdg-open and a browser,
// which can't work there. It has Cortland open web links, and nothing else.
QString linkOpener();

// Writes (or refreshes) the scripts and worker shims; called at launch so
// they always match the running app.
void install();

// Adjusts how a pane starts `program` so the integration loads: extra
// arguments and environment. Does nothing for shells it doesn't know or when
// the shell already has explicit arguments.
void prepare(const QString& program, QStringList& args, QStringList& environment);

QString bashScript();
QString zshScript();

} // namespace shellintegration
