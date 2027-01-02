#include "agentancestry.h"

#include <QFile>

namespace agentancestry {
namespace {

constexpr int kMaxSteps = 64;

// The agent a process is, or empty. It's known by the name it was started
// under, so a script that launches one (a shim, npm's codex.js) isn't taken
// for an agent: its argv[0] is the interpreter's.
QByteArray agentOf(const Process& p) {
    if (p.argv.isEmpty()) return {};
    const QByteArray& program = p.argv.first();
    // Claude Code starts itself again by its real path, named for its version.
    if (program.contains("/claude/versions/")) return "claude";
    const QByteArray name = program.mid(program.lastIndexOf('/') + 1);
    if (name == "antigravity") return "agy";  // the same agent
    for (const char* agent : {"claude", "codex", "agy", "pi", "opencode", "gemini", "amp", "droid", "cursor-agent", "copilot", "grok"})
        if (name == agent) return name;
    return {};
}

// Whether `child`, started by `parent` itself with nothing between, is a part
// of the same agent; both are `agent`.
bool isPartOf(const Process& child, const Process& parent, const QByteArray& agent) {
    // Claude Code runs its background sessions in processes of its own. One
    // that Claude's shell tool starts has that shell between them.
    if (agent == "claude") return true;
    // Pi is one process: one right under another is a subagent.
    if (agent == "pi") return false;
    // A shell can have replaced itself with the command it ran, so the rest
    // are told apart by process group: a shell call gets its own, while a
    // launcher's child shares the terminal's. Codex's app server, which runs
    // the hooks of the Codex that started it, is a daemon with its own too.
    return child.group == parent.group || child.argv.contains("app-server");
}

QByteArray readAll(pid_t pid, const char* name, bool* ok = nullptr) {
    QFile f(QStringLiteral("/proc/%1/%2").arg(pid).arg(QLatin1StringView(name)));
    const bool opened = f.open(QIODevice::ReadOnly);
    if (ok) *ok = opened;
    return opened ? f.readAll() : QByteArray();
}

}  // namespace

std::optional<Process> readProcess(pid_t pid) {
    // "pid (comm) state ppid pgrp ...": comm may hold spaces or parentheses,
    // so read from after the last ')'.
    const QByteArray stat = readAll(pid, "stat");
    const qsizetype close = stat.lastIndexOf(')');
    if (close < 0) return std::nullopt;
    const QList<QByteArray> fields = stat.mid(close + 2).split(' ');
    if (fields.size() < 3) return std::nullopt;
    Process p;
    p.parent = pid_t(fields[1].toInt());
    p.group = pid_t(fields[2].toInt());
    p.argv = readAll(pid, "cmdline").split('\0');
    bool readable = false;
    const QByteArray environment = readAll(pid, "environ", &readable);
    if (readable) {
        p.pane = QByteArray();
        constexpr QByteArrayView key("CORTLAND_PANE_ID=");
        for (const QByteArray& entry : environment.split('\0'))
            if (entry.startsWith(key)) p.pane = entry.mid(key.size());
    }
    return p;
}

bool isNested(pid_t hookParent, const QByteArray& pane, const Lookup& lookup) {
    if (pane.isEmpty()) return false;
    Process inner;         // the agent process found last, going up
    QByteArray agent;      // which agent it is; empty until one is found
    bool between = false;  // other processes since it
    pid_t pid = hookParent;
    for (int step = 0; pid > 0 && step < kMaxSteps; ++step) {
        const std::optional<Process> p = lookup(pid);
        if (!p) return false;
        // Past the pane: its programs all have its id. Cortland itself may
        // have been started by an agent in another one.
        if (p->pane && *p->pane != pane) return false;
        const QByteArray found = agentOf(*p);
        if (found.isEmpty()) {
            between = true;
        } else {
            if (!agent.isEmpty() && (found != agent || between || !isPartOf(inner, *p, agent))) return true;
            inner = *p;
            agent = found;
            between = false;
        }
        pid = p->parent;
    }
    return false;
}

}  // namespace agentancestry
