#include "config.h"

#include "pathutil.h"
#include "sandbox.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSaveFile>

#define TOML_EXCEPTIONS 0
#include <toml++/toml.hpp>

namespace {

QVariant toVariant(const toml::node& node) {
    if (auto t = node.as_table()) {
        QVariantMap map;
        for (auto&& [k, v] : *t) map.insert(QString::fromUtf8(k.str().data(), qsizetype(k.str().size())), toVariant(v));
        return map;
    }
    if (auto a = node.as_array()) {
        QVariantList list;
        for (auto&& v : *a) list << toVariant(v);
        return list;
    }
    if (auto s = node.as_string()) return QString::fromStdString(s->get());
    if (auto i = node.as_integer()) return qint64(i->get());
    if (auto f = node.as_floating_point()) return f->get();
    if (auto b = node.as_boolean()) return b->get();
    return {};
}

} // namespace

Config::Config(const QString& path, QObject* parent, bool createIfMissing)
    : QObject(parent),
      m_path(path.isEmpty() ? pathutil::configPath() : path) {
    if (createIfMissing && !QFileInfo::exists(m_path)) {
        QDir().mkpath(QFileInfo(m_path).absolutePath());
        QSaveFile f(m_path);
        if (f.open(QIODevice::WriteOnly)) {
            f.write(defaultText().toUtf8());
            f.commit();
        }
    }
    m_debounce.setSingleShot(true);
    m_debounce.setInterval(100);
    connect(&m_debounce, &QTimer::timeout, this, &Config::reload);
    connect(&m_watcher, &QFileSystemWatcher::fileChanged, this, [this] { m_debounce.start(); });
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, [this] { m_debounce.start(); });
    reload();
}

bool Config::parse(const QByteArray& text, QVariantMap& out, QString& error) {
    toml::parse_result result = toml::parse(std::string_view(text.constData(), size_t(text.size())));
    if (!result) {
        const auto& e = result.error();
        error = QStringLiteral("line %1: %2")
                    .arg(e.source().begin.line)
                    .arg(QString::fromUtf8(e.description().data(), qsizetype(e.description().size())));
        return false;
    }
    out = toVariant(result.table()).toMap();
    error.clear();
    return true;
}

void Config::watch() {
    // Editors save by replacing the file, which drops it from the watch;
    // watching the directory too re-arms it.
    const auto paths = m_watcher.files() + m_watcher.directories();
    if (!paths.isEmpty()) m_watcher.removePaths(paths);
    const QString dir = QFileInfo(m_path).absolutePath();
    if (QFileInfo::exists(dir)) m_watcher.addPath(dir);
    if (QFileInfo::exists(m_path)) m_watcher.addPath(m_path);
}

void Config::reload() {
    watch();
    QFile f(m_path);
    QVariantMap values;
    QString error;
    if (f.open(QIODevice::ReadOnly)) {
        if (!parse(f.readAll(), values, error)) {
            // Keep the last good values; say what is wrong.
            if (error != m_error) {
                m_error = error;
                emit errorChanged();
            }
            return;
        }
    }
    if (!m_error.isEmpty()) {
        m_error.clear();
        emit errorChanged();
    }
    if (values == m_values) return;
    m_values = values;
    emit changed();
}

QVariant Config::value(const QString& section, const QString& key, const QVariant& fallback) const {
    const QVariantMap s = m_values.value(section).toMap();
    return s.contains(key) ? s.value(key) : fallback;
}

QString Config::str(const char* section, const char* key, const QString& fallback) const {
    const QVariant v = value(section, key);
    return v.typeId() == QMetaType::QString ? v.toString() : fallback;
}

QString Config::span(const char* section, const char* key, const QString& fallback) const {
    const QVariant v = value(section, key);
    if (v.typeId() == QMetaType::QString) return v.toString();
    if (v.typeId() == QMetaType::Bool) return v.toBool() ? fallback : QStringLiteral("off");
    bool ok = false;
    const double n = v.toDouble(&ok);
    if (!v.isValid() || !ok) return fallback;
    return n <= 0 ? QStringLiteral("0") : QStringLiteral("%1s").arg(qint64(n));
}

qreal Config::num(const char* section, const char* key, qreal fallback) const {
    const QVariant v = value(section, key);
    bool ok = false;
    const qreal n = v.toDouble(&ok);
    return ok && v.typeId() != QMetaType::QString && v.typeId() != QMetaType::Bool ? n : fallback;
}

bool Config::flag(const char* section, const char* key, bool fallback) const {
    const QVariant v = value(section, key);
    return v.typeId() == QMetaType::Bool ? v.toBool() : fallback;
}

QStringList Config::sandboxHosts() const { return Sandbox::hostList(sandboxAllowHosts()).value_or(QStringList()); }

QStringList Config::stringList(const char* section, const char* key) const {
    QStringList out;
    for (const QVariant& v : value(section, key).toList())
        if (v.typeId() == QMetaType::QString) out << v.toString();
    return out;
}

QStringList Config::shellArgs() const {
    QStringList out;
    for (const QVariant& v : value("shell", "args").toList()) out << v.toString();
    return out;
}

QString Config::defaultText() {
    return QStringLiteral(R"(# Cortland configuration: ~/.config/cortland/config.toml
#
# Every key is listed with its default value. Changes apply live, without a
# restart. A file that fails to parse is ignored until it parses again, so a
# half-saved edit never resets your settings. The schema matches Cortland on
# macOS, so the same file works on both; keys that only apply to one
# platform are ignored on the other.

[theme]
# name: "omarchy" follows the current Omarchy theme live (colors.toml).
#   Without Omarchy, Cortland uses Tokyo Night.
name = "omarchy"

[font]
# family: any monospace font; "" uses the system monospace font (Omarchy
#   points it at the font picked with omarchy-font-set).
family = ""
# size: points.
size = 13
# bold_is_bright: true | false. Bold text uses bright palette colors.
bold_is_bright = false

[cursor]
# shape: "block" | "ibeam" | "underline". Programs can still change it.
shape = "block"
# blink: true | false
blink = true

[window]
# padding: pixels of inset around the terminal content.
padding = 14
# opacity: 0.1 to 1.0. Omarchy's Hyprland rules already make windows
#   translucent, so 1.0 avoids applying it twice.
opacity = 1.0
# ui_scale: 0.75 to 2.0. The size of the rail, sidebar, tabs, dialogs, and
#   changes pane, leaving the terminal's text as [font] size sets it.
#   Linux only (macOS has its own text size setting).
ui_scale = 1.0
# agent_avatars: true | false. Off by default. A small character at the
#   start of each pane header (task panes and panes in split tabs) that shows
#   the agent's state: working, needs you, done, failed, or idle, and pops
#   out over the pane for a moment when it turns to needs you, done, or
#   failed. It moves only while the window is active.
agent_avatars = false

[sidebar]
# font_size: points for the text in the sidebar panels (Files, Search, Git,
#   Agents, Worktrees); their smaller text and rows follow in proportion.
#   Linux only.
font_size = 13

[behavior]
# scrollback_lines: integer; -1 for unlimited.
scrollback_lines = 10000
# allow_hyperlinks: true | false. Ctrl+click opens links.
allow_hyperlinks = true
# clipboard_write: true | false. Lets programs copy to the clipboard (OSC 52).
clipboard_write = true
# restore_session: true | false. Reopens every tab, split, and directory from
#   last time, including idle shells. Off by default: sessions kept running
#   when you quit (agents, servers) come back on their own either way.
restore_session = false
# confirm_close: true | false. Asks before quitting or closing a tab or pane
#   that is running something other than the shell.
confirm_close = true
# scroll_on_output: true | false. Jumps to the bottom when new output
#   arrives while you're scrolled back.
scroll_on_output = false
# scroll_on_keystroke: true | false. Jumps to the bottom when you type.
scroll_on_keystroke = true
# mouse_autohide: true | false. Hides the pointer while typing in a pane.
mouse_autohide = true
# audible_bell: true | false. Plays the sound theme's bell on the terminal
#   bell (through libcanberra, else PipeWire or PulseAudio).
audible_bell = false

[shell]
# program: shell path; "" uses $SHELL.
program = ""
# args: array of strings passed to the shell, e.g. ["-l"].
args = []
# default_cwd: starting directory for new tabs; "~" is home.
default_cwd = "~"
# integration: true | false. Loads Cortland's shell integration into bash and
#   zsh when a pane starts (working directory, prompt and command marks, and
#   the claude/codex approval-mode wrappers) without editing your rc files.
integration = true

[diff]
# context_lines: unchanged lines shown around each change.
context_lines = 3
# font_size: points for the changes pane's diff text; unset follows
#   [editor] font_size.
# font_size = 13

[editor]
# font_size: points for the built-in editor.
font_size = 13
# show_hidden_files: true | false. Shows hidden and gitignored files, dimmed,
#   in the Files panel.
show_hidden_files = false
# file_open_mode: "terminal" | "builtin". Where files from the Files, Search,
#   and Changes panels, quick open, and Ctrl+click open: $EDITOR in a new tab, or
#   Cortland's own editor in a split beside the current pane.
file_open_mode = "terminal"
# font_family: the built-in editor's font. Empty uses the terminal's font.
font_family = ""
# word_wrap: true | false. Wraps long lines in the built-in editor.
word_wrap = true
# live_reload: true | false. Reloads an open file when something else (an
#   agent, git, another editor) changes it. A file with unsaved edits asks
#   first: Reload, or Keep Mine.
live_reload = true
# markdown_read_mode: true | false. Opens Markdown files rendered for reading.
#   Either way, Ctrl+Shift+M switches between reading and editing.
markdown_read_mode = false

[changes]
# show_on_agent_done: "split" | "tab" | "off". What happens when an agent
#   finishes a turn that changed files.
show_on_agent_done = "split"

[verify]
# Checks Cortland runs after an agent's turn that changed files, shown at the
# top of the changes pane: each command runs through `sh -c` in the repository
# (or worktree) root, one after another. Entries are a shell string, named
# after its first word, or a table naming it:
#   commands = ["cargo test", { name = "lint", run = "cargo clippy -- -D warnings" }]
# A repository can set the same keys in .cortland/verify.toml (at the top
# level or under [verify]); its commands replace these for that repository.
# A file made on this machine runs as it is; one that came from the
# repository's remote (a clone or pull) runs only after you allow it, and
# Cortland asks again whenever it changes.
commands = []
# timeout_seconds: how long one command may run before it's stopped.
timeout_seconds = 600
# auto_send: hand failures to the agent whose turn it was without asking, at
# most max_auto_rounds times in a row (reset when the checks pass).
auto_send = false
# headless_auto_send: the same for a task's worker with no pane, whose checks
# run in the background (auto_send doesn't apply to it).
headless_auto_send = true
max_auto_rounds = 2

[alarm]
# enabled: look through what each agent turn changed for leaked keys, edited git
# hooks and CI files, new install scripts and weakened tests, and say so on the
# agent's row in the Agents panel. It only warns. A project can't change this.
enabled = true

[approval]
# mode: "ask" | "auto" | "review" | "bypass". See the Mac README; applies to
#   the next agent started in a pane.
mode = "ask"
auto_allow = []
always_ask = []
worktree_auto_approve = false

[sandbox]
# Sandboxed panes (Linux only; needs bubblewrap, the `bwrap` command). A
# sandboxed pane's shell and agents see the system read-only, the pane's
# repository or worktree read-write, and a home holding only what shells and
# agents need: not ~/.ssh, ~/.aws, ~/.gnupg, or your other files, unless you
# add them below. It can still read:
#   - agents' own folders (~/.claude, ~/.codex, ...), with their logins. Of
#     Claude Code's, Pi's, Codex's and agy's conversations, only this
#     project's; of other agents', all;
#   - shell startup files and tools' settings (~/.config/git/config,
#     ~/.cargo/config.toml, ...), with any secrets in them, and a token embedded
#     in a git remote's URL. Logins those tools save in a file of their own
#     (~/.config/git/credentials, ~/.cargo/credentials.toml, ...) stay out;
#   - your user-level MCP servers' settings from ~/.claude.json, with their env
#     and headers. Your other projects' entries there stay out.
# A linked worktree shares its repository's .git: config and hooks are
# read-only, but an agent can still change other branches there.
# enabled: true | false. New panes start sandboxed. When false, ordinary panes
#   aren't sandboxed; queue workers still are, unless their item says not to.
enabled = false
# auto_approve: true | false. Agent edits inside a sandboxed pane's workspace
#   are approved without review (always_ask still asks), and agents started
#   there begin in auto mode.
auto_approve = true
# allow_network: true | false. Sandboxed panes keep network access, so an agent
#   misled by something it reads could send out anything it can read. They also
#   reach services on this machine's localhost and the local network (databases,
#   dev servers, Ollama). false stops all of this, but a cloud agent then can't
#   work.
allow_network = true
# allow_hosts: with the network on, the only hosts sandboxed panes can reach.
#   Without this key (as here) they reach any. [] allows none. Entries are
#   "example.com" (port 443), "example.com:8443" or "*.example.com" (names below
#   it, not itself), never an address. Such a pane has no localhost or local
#   network, no SSH and no plain http://: programs go through a proxy that
#   HTTPS_PROXY points to. A listed host can still receive anything the agent
#   can read, so list few. It applies to panes started from then on, and to
#   their checks. The README lists the hosts each agent needs. For example:
# allow_hosts = ["api.anthropic.com", "platform.claude.com"]
# extra_rw, extra_ro: more paths to mount read-write or read-only, e.g.
#   ["~/notes"]. ~ is your home; paths that don't exist are skipped. A saved
#   login (above) is only mounted when you name the file itself, not its folder.
#   "~/.claude/projects" shows every project's Claude Code conversations.
extra_rw = []
extra_ro = []
# env: environment variables passed in. Only an allowlist (PATH, HOME, LANG,
#   TERM, ...) gets into a sandbox, so tokens in your environment stay out;
#   name any an agent needs, e.g. ["ANTHROPIC_API_KEY"].
env = []
# Per-repository settings: a [[sandbox.profile]] for a path applies to
# sandboxed panes in that repository and its worktrees (the longest matching
# path wins). It adds extra_rw, extra_ro, env and allow_hosts (if only the
# profile has allow_hosts, that is the whole list), and allow_network = false
# keeps its panes offline. Example:
#   [[sandbox.profile]]
#   path = "~/Repos/site"
#   extra_ro = ["~/Repos/shared-assets"]
#   env = ["NETLIFY_AUTH_TOKEN"]
#   allow_network = true

[telemetry]
# Prices (USD per million tokens) for the Agents panel's cost column. The
# built-in card covers current Claude models; add an entry only to override a
# price or add a model. Keys match a model id or its prefix. cache_read is
# optional (otherwise 0.1x input); cache writes are 1.25x/2x input. Example:
#   [telemetry.rates."claude-opus-5-5"]
#   input = 4.0
#   output = 20.0
#   cache_read = 0.20

[handoff]
# "Continue in Fresh Session" (right-click a tab) asks the agent to write a
# handoff file to .cortland/handoffs/ in the pane's directory, then opens a
# fresh session of the same CLI that reads it. prompt replaces the request;
# {path} in it becomes the file's path.
# prompt = "Summarize where we are into {path}."

[notifications]
# Desktop notifications when an agent needs you or finishes. Off by default.
enabled = false
needs_input = false
finished = false
command_failed = false
long_running_command = false
long_running_threshold_seconds = 30
background_grace_seconds = 0

[remote]
# Remote HTTP API (cortland-api, Linux only), published through Tailscale Serve.
# Off by default. allowed_logins empty = the desktop's own Tailscale login.
# allowed_origins: browser origins (e.g. "https://homelab.example.ts.net").
enabled = false
allowed_logins = []
allowed_origins = []

[skills]
# Optional skills Cortland installs alongside cortland-panes for each
# integrated agent.
# delegate: hand a task to a worker agent in a split pane and review it. On by
# default; it costs nothing until you ask for it. Set false to remove the
# copies Cortland installed.
# second-opinion: have another agent in a split pane review a conclusion. On by
# default, and like delegate it only runs when you ask. Set false to remove the
# copies Cortland installed.
delegate = true
second-opinion = true

[tasks]
# headless_workers: start `cortland-ctl task spawn` workers with no pane. They
# run in cortlandd and are listed in the Agents inbox, where Enter opens one in
# a pane. --headless and --pane on task spawn override this per worker.
headless_workers = false

[queue]
# The work queue (experimental): specs in a repository's .cortland/queue/ that
# Cortland runs as agent tasks. Nothing is merged or pushed automatically.
# Preferences > Agents has enabled, max_running and review. An item's own
# worker:, review_by:, review: and timeout: win over the keys below.
# Times look like "45s", "10m" or "1h30m".
# enabled: true | false. false hides the queue panel.
enabled = true
# max_running: 1 to 16. Items worked on at once, per repository.
max_running = 2
# worker: the command that works on an item.
worker = "claude"
# reviewer: the command that reviews an item once its checks pass. "" picks one
#   at least as capable as the worker, from another installed family if any.
reviewer = ""
# review: how far the reviewer's verdict goes.
#   "suggest": shown to you; you decide.
#   "send_back": it also sends work back by itself; you accept.
#   "accept": it also accepts by itself, unless the change weakens tests.
#   "off": no reviewer.
review = "suggest"
# max_review_rounds: 0 to 20. With "send_back" or "accept", how many reviews
#   may send an item back before its lead (the planning agent), or you, decides.
max_review_rounds = 2
# followups: "draft" | "ready". What fix items added by an approving reviewer
#   start as; "ready" ones can run without you.
followups = "draft"
# lead_timeout: how long a worker's question waits for the lead before it
#   comes to you.
lead_timeout = "10m"
# idle_timeout: a worker idle this long without reporting is nudged once; idle
#   that long again, the item comes to you. "off" never does this.
idle_timeout = "15m"
# timeout: how long a worker may work in one run (not counting checks, review
#   or waiting on an answer) before it's stopped for you to look. "off": none.
timeout = "3h"
# heavy_checks: 1 to 16. Runs of the [verify] checks at once per repository;
#   the rest wait their turn.
heavy_checks = 1
# check_wait: how long checks wait for their turn before giving up. "off": no
#   limit.
check_wait = "1h"
# auto_resume: 0 to 20. Times per run a worker that went away (pane closed,
#   Cortland restarted) is resumed by itself; 0 never does.
auto_resume = 2
# retain_days: days a finished run and its reports are kept (branches are never
#   removed). 0 keeps them forever.
retain_days = 14

[sessions]
# Persistent terminal sessions (cortlandd). When true, quitting Cortland leaves
# shells and agents running in cortlandd and reattaches them on the next launch.
# Set to false to stop all sessions when quitting.
keep_running_on_quit = true
)");
}

bool Config::setString(const QString& section, const QString& key, const QString& value) {
    QString escaped = value;
    escaped.replace("\\", "\\\\").replace("\"", "\\\"");
    return setRaw(section, key, "\"" + escaped + "\"");
}

bool Config::setBool(const QString& section, const QString& key, bool value) {
    return setRaw(section, key, value ? "true" : "false");
}

bool Config::setNumber(const QString& section, const QString& key, double value) {
    const bool whole = value == double(qint64(value));
    return setRaw(section, key, whole ? QString::number(qint64(value)) : QString::number(value, 'g', 6));
}

bool Config::setStringList(const QString& section, const QString& key, const QStringList& values) {
    QStringList quoted;
    for (QString v : values) {
        v.replace("\\", "\\\\").replace("\"", "\\\"");
        quoted << "\"" + v + "\"";
    }
    return setRaw(section, key, "[" + quoted.join(", ") + "]");
}

bool Config::setRaw(const QString& section, const QString& key, const QString& value) {
    const QString line = key + " = " + value;
    QFile f(m_path);
    QStringList lines;
    if (f.open(QIODevice::ReadOnly)) lines = QString::fromUtf8(f.readAll()).split('\n');
    f.close();
    int start = -1;
    for (int i = 0; i < lines.size(); ++i)
        if (lines[i].trimmed() == "[" + section + "]") { start = i; break; }
    if (start < 0) {
        if (!lines.isEmpty() && !lines.last().isEmpty()) lines << "";
        lines << "[" + section + "]" << line << "";
    } else {
        int end = int(lines.size());
        for (int i = start + 1; i < lines.size(); ++i)
            if (lines[i].trimmed().startsWith('[')) { end = i; break; }
        const QRegularExpression keyLine("^\\s*" + QRegularExpression::escape(key) + "\\s*=");
        bool done = false;
        for (int i = start + 1; i < end && !done; ++i)
            if (keyLine.match(lines[i]).hasMatch()) { lines[i] = line; done = true; }
        if (!done) lines.insert(start + 1, line);
    }
    // Through a symlink to its target, so a dotfiles repo keeps its link.
    const QFileInfo info(m_path);
    QSaveFile out(info.isSymLink() ? info.canonicalFilePath() : m_path);
    if (!out.open(QIODevice::WriteOnly)) return false;
    out.write(lines.join('\n').toUtf8());
    if (!out.commit()) return false;
    reload();
    return true;
}

bool Config::remoteHostAlwaysUpdate(const QString& hostName) const {
    const QString target = hostName.trimmed();
    if (target.isEmpty()) return false;
    for (const QVariant& v : remoteHosts()) {
        const QVariantMap m = v.toMap();
        const QString name = m.value(QStringLiteral("name")).toString().trimmed();
        const QString host = m.value(QStringLiteral("host")).toString().trimmed();
        if (name == target || (!host.isEmpty() && host == target)) {
            return m.value(QStringLiteral("always_update")).toBool();
        }
    }
    return false;
}

bool Config::setRemoteHostAlwaysUpdate(const QString& hostName, bool enabled) {
    const QString target = hostName.trimmed();
    if (target.isEmpty()) return false;

    QFile f(m_path);
    QStringList lines;
    if (f.open(QIODevice::ReadOnly)) lines = QString::fromUtf8(f.readAll()).split('\n');
    f.close();

    QString escaped = target;
    escaped.replace(QLatin1String("\\"), QLatin1String("\\\\")).replace(QLatin1String("\""), QLatin1String("\\\""));
    const QString valLine = QStringLiteral("always_update = %1").arg(enabled ? QStringLiteral("true") : QStringLiteral("false"));
    const QRegularExpression nameRe(QStringLiteral("^\\s*(?:name|host)\\s*=\\s*\"([^\"]*)\""));
    const QRegularExpression keyRe(QStringLiteral("^\\s*always_update\\s*="));

    int matchStart = -1;
    int matchEnd = -1;
    for (int i = 0; i < lines.size(); ++i) {
        if (lines[i].trimmed() != QLatin1String("[[remote.hosts]]")) continue;
        int end = int(lines.size());
        for (int j = i + 1; j < lines.size(); ++j) {
            if (lines[j].trimmed().startsWith(QLatin1Char('['))) {
                end = j;
                break;
            }
        }
        for (int j = i + 1; j < end; ++j) {
            const auto m = nameRe.match(lines[j]);
            if (m.hasMatch() && m.captured(1) == target) {
                matchStart = i;
                matchEnd = end;
                break;
            }
        }
        if (matchStart >= 0) break;
    }

    if (matchStart >= 0) {
        bool updated = false;
        for (int j = matchStart + 1; j < matchEnd; ++j) {
            if (keyRe.match(lines[j]).hasMatch()) {
                lines[j] = valLine;
                updated = true;
                break;
            }
        }
        if (!updated) lines.insert(matchEnd, valLine);
    } else {
        if (!lines.isEmpty() && !lines.last().isEmpty()) lines << QString();
        lines << QStringLiteral("[[remote.hosts]]")
              << QStringLiteral("name = \"%1\"").arg(escaped)
              << QStringLiteral("host = \"%1\"").arg(escaped)
              << valLine
              << QString();
    }

    const QFileInfo info(m_path);
    QSaveFile out(info.isSymLink() ? info.canonicalFilePath() : m_path);
    if (!out.open(QIODevice::WriteOnly)) return false;
    out.write(lines.join(QLatin1Char('\n')).toUtf8());
    if (!out.commit()) return false;
    reload();
    return true;
}
